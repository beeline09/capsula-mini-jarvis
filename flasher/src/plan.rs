//! The Alpine layout of the A113X Capsula Mini — flasher.sh `item_flash`
//! of the debianlive.ru port, reproduced command for command — and the
//! validation of the three images before anything touches USB.
//!
//! Kernel and dtb are written by RAW offsets (`nand write`), not by
//! partition name; the kernel's own device tree carries the matching
//! fixed-partition table (checked in [`load`]).

use crate::ubi;
use anyhow::{bail, ensure, Context, Result};
use std::path::{Path, PathBuf};

/// Where the kernel goes; the Alpine bootcmd reads it back from here.
pub const KERNEL_OFF: u32 = 0x0120_0000;
/// The dtb area (1 MiB hole of the vendor table).
pub const DTB_OFF: u32 = 0x02b0_0000;
/// The UBI rootfs, up to the end of the flash.
pub const UBI_OFF: u32 = 0x02c0_0000;
pub const FLASH_END: u32 = amlogic::nand::NAND_SIZE;
/// RAM staging addresses — the very ones the Alpine bootcmd reads into.
pub const KERNEL_ADDR: u32 = 0x0108_0000;
pub const DTB_ADDR: u32 = 0x0100_0000;
pub const PAGE: usize = amlogic::nand::PAGE_SIZE as usize;
/// The u-boot erase block of this NAND (the flasher's ERASE_BLOCK).
pub const ERASE_BLOCK: usize = 0x2_0000;

/// The environment variables the Alpine boot adds to the stock ones.
pub const ALPINE_VARS: [&str; 8] = ["ba", "kf", "kg", "kp", "ka", "kb", "kc", "kd"];
/// The variables of the kit's first-boot step ([`Provision`]): they go
/// together with the Alpine ones when the stock boot comes back.
pub const KIT_VARS: [&str; 7] = ["kr", "cw", "wa", "wb", "wc", "wx", "wz"];

/// The boot command. The kernel is booted by the second half even when the
/// provisioning step of the first half fails — a speaker must never stay
/// silent in u-boot over a bad Wi-Fi answer.
pub const BOOTCMD: &str = "run kb kf kg ka kr;run kc kd";

/// The kernel command line token with the Wi-Fi answer:
/// `cwifi=<mode>.<hex SSID>.<hex passphrase>`; the modes: `w` WPA-PSK,
/// `h` hidden WPA-PSK, `o` open, `k` hidden open.
pub const WIFI_TOKEN: &str = "cwifi";
/// The kernel command line token with the time zone: `ctz=<Area/City>`.
pub const TZ_TOKEN: &str = "ctz";

pub fn round_up(v: usize, to: usize) -> usize {
    v.div_ceil(to) * to
}

pub fn humansize(n: usize) -> String {
    const MIB: usize = 1 << 20;
    const KIB: usize = 1 << 10;
    if n >= MIB {
        format!("{:.1} МиБ", n as f64 / MIB as f64)
    } else if n >= 100 * KIB {
        format!("{} КиБ", n / KIB)
    } else if n >= KIB {
        format!("{:.1} КиБ", n as f64 / KIB as f64)
    } else {
        format!("{n} Б")
    }
}

/// How the first boot learns the installer's answers (Wi-Fi, time zone).
///
/// The Wi-Fi password must reach the speaker before it has a network and
/// must not stay in the flash afterwards. u-boot keeps the answers in its
/// environment for exactly one boot: while `cw` is 1, the step `kr` appends
/// them to the kernel command line (`cwifi=…`, `ctz=…`) and erases them from
/// the environment before the kernel starts (`saveenv`, `cw` back to 0); a
/// boot without answers skips the step and writes nothing. Linux could not
/// clean the environment itself: the kernel's device tree marks that
/// partition read-only. The constructs are those of the stock scripts of
/// this very u-boot (`if test ${boot_part} = data; then …; fi`,
/// `setenv bootargs ${bootargs} …`).
#[derive(Clone, Default, PartialEq, Eq, Debug)]
pub struct Provision {
    /// (hidden, SSID, passphrase — empty for an open network)
    pub wifi: Option<(bool, String, String)>,
    /// `Area/City` for the speaker's clock; empty leaves the image as it is.
    pub timezone: String,
}

impl Provision {
    /// The installer's answers from the environment of the process (a
    /// password on a command line would be read by every `ps` on the Mac).
    pub fn from_env() -> Result<Self> {
        let var = |name: &str| std::env::var(name).ok().filter(|v| !v.is_empty());
        let hidden = matches!(std::env::var("CAPSULA_WIFI_HIDDEN").as_deref(), Ok("1" | "true" | "yes"));
        let wifi = match (var("CAPSULA_WIFI_SSID"), var("CAPSULA_WIFI_PSK")) {
            (Some(ssid), psk) => Some((hidden, ssid, psk.unwrap_or_default())),
            (None, Some(_)) => bail!("CAPSULA_WIFI_PSK задан без CAPSULA_WIFI_SSID"),
            (None, None) => None,
        };
        Ok(Provision { wifi, timezone: var("CAPSULA_TZ").unwrap_or_default() })
    }

    pub fn is_set(&self) -> bool {
        self.wifi.is_some() || !self.timezone.is_empty()
    }

    /// The Wi-Fi answer as it travels: bytes of the SSID and of the
    /// passphrase in hex (the environment takes no odd characters).
    fn wifi_token(&self) -> Option<String> {
        let (hidden, ssid, pass) = self.wifi.as_ref()?;
        let mode = match (hidden, pass.is_empty()) {
            (false, false) => 'w',
            (true, false) => 'h',
            (false, true) => 'o',
            (true, true) => 'k',
        };
        Some(format!(
            "{WIFI_TOKEN}={mode}.{}.{}",
            hex::encode(ssid.as_bytes()),
            hex::encode(pass.as_bytes())
        ))
    }

    fn tz_token(&self) -> Option<String> {
        (!self.timezone.is_empty()).then(|| format!("{TZ_TOKEN}={}", self.timezone))
    }

    /// For logs and the screen: the network name, never the password.
    pub fn describe(&self) -> String {
        let mut v = Vec::new();
        if let Some((hidden, ssid, pass)) = &self.wifi {
            v.push(format!(
                "Wi-Fi «{ssid}» ({}, {})",
                if pass.is_empty() { "открытая сеть" } else { "WPA/WPA2, пароль скрыт" },
                if *hidden { "скрытая" } else { "видимая" }
            ));
        }
        if !self.timezone.is_empty() {
            v.push(format!("часовой пояс {}", self.timezone));
        }
        v.join(", ")
    }

    pub fn validate(&self) -> Result<()> {
        if let Some((_, ssid, pass)) = &self.wifi {
            ensure!(!ssid.is_empty() && ssid.len() <= 32, "имя сети: 1..32 байта (сейчас {})", ssid.len());
            ensure!(
                pass.is_empty() || (8..=63).contains(&pass.len()),
                "пароль Wi-Fi: пустой (открытая сеть) либо 8..63 знака (сейчас {})",
                pass.len()
            );
            ensure!(
                ssid.bytes().all(|b| b != 0),
                "имя сети содержит нулевой байт"
            );
        }
        if !self.timezone.is_empty() {
            ensure!(
                self.timezone.len() <= 40
                    && self.timezone.split('/').all(|part| !part.is_empty()
                        && part.bytes().all(|b| b.is_ascii_alphanumeric() || b"._+-".contains(&b))),
                "часовой пояс {:?} не похож на Area/City",
                self.timezone
            );
            // the name must be one of the zoneinfo database the speaker carries too
            let known = ["/usr/share/zoneinfo", "/etc/zoneinfo"]
                .iter()
                .any(|root| Path::new(root).join(&self.timezone).is_file());
            ensure!(known, "часовой пояс {:?} нет в базе zoneinfo", self.timezone);
        }
        Ok(())
    }
}

/// One variable of the boot environment and how it is sent.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct EnvVar {
    pub name: &'static str,
    pub value: String,
    /// Not for the screen: the Wi-Fi answer.
    pub secret: bool,
    /// A long value assembled word by word (`env::set_long_var`).
    pub long: bool,
    /// A long value assembled without spaces (`env::set_chunked`).
    pub chunked: bool,
}

impl EnvVar {
    fn plain(name: &'static str, value: impl Into<String>) -> Self {
        EnvVar { name, value: value.into(), secret: false, long: false, chunked: false }
    }
    fn long(name: &'static str, value: impl Into<String>) -> Self {
        EnvVar { long: true, ..Self::plain(name, value) }
    }
    fn secret_chunked(name: &'static str, value: impl Into<String>) -> Self {
        EnvVar { secret: true, chunked: true, ..Self::plain(name, value) }
    }

    /// The value as logs show it.
    pub fn shown(&self) -> String {
        if self.secret { "<скрыто>".into() } else { self.value.clone() }
    }
}

/// A validated flashing plan: the images (page-padded) and the boot
/// environment they need.
pub struct Plan {
    pub kernel: Vec<u8>,
    /// What the bootcmd reads back: the kernel rounded up to erase blocks
    /// (less would cut the kernel).
    pub kread: u32,
    pub dtb: Vec<u8>,
    pub dread: u32,
    pub ubi: Option<Vec<u8>>,
    pub bootargs: String,
    pub bootdelay: u32,
    pub provision: Provision,
}

impl Plan {
    pub fn with_ubi(&self) -> bool {
        self.ubi.is_some()
    }

    /// The environment the Alpine boot needs, as `env export -t` prints
    /// it. bootargs is set inside bootcmd (`ka`): preboot ends with
    /// `run storeargs`, which rebuilds it on every boot.
    pub fn env(&self) -> Vec<EnvVar> {
        let mut v = vec![
            EnvVar::plain("kf", "keyman init 0x1234 || echo"),
            EnvVar::plain("kg", "keyman read factory ${loadaddr} str || echo"),
            EnvVar::plain("kp", "vk_capsula_mini_prober.factory="),
            EnvVar::plain("ka", "setenv bootargs ${ba} ${kp}${factory}"),
            EnvVar::plain(
                "kb",
                format!("nand read {DTB_ADDR:#x} {DTB_OFF:#x} {:#x}", self.dread),
            ),
            EnvVar::plain(
                "kc",
                format!("nand read {KERNEL_ADDR:#x} {KERNEL_OFF:#x} {:#x}", self.kread),
            ),
            EnvVar::plain("kd", format!("booti {KERNEL_ADDR:#x} - {DTB_ADDR:#x}")),
            EnvVar::plain("bootcmd", BOOTCMD),
            EnvVar::plain("bootdelay", self.bootdelay.to_string()),
            EnvVar::long("ba", self.bootargs.clone()),
            // The first-boot step: nothing to hand over — nothing happens (an unset
            // `cw` reads as empty and fails the test just the same).
            EnvVar::plain("kr", "if test ${cw} = 1; then run wa wb wc; fi"),
            EnvVar::plain("cw", if self.provision.is_set() { "1" } else { "0" }),
            EnvVar::plain("wa", format!("setenv bootargs ${{bootargs}} ${{wx}}")),
            EnvVar::plain("wb", format!("setenv bootargs ${{bootargs}} ${{wz}}")),
            EnvVar::plain("wc", "setenv wx;setenv wz;setenv cw 0;saveenv"),
        ];
        if let Some(token) = self.provision.wifi_token() {
            v.push(EnvVar::secret_chunked("wx", token));
        }
        if let Some(token) = self.provision.tz_token() {
            v.push(EnvVar::plain("wz", token));
        }
        v
    }

    /// Everything below KERNEL_OFF stays vendor and untouched. Without a
    /// rootfs image the erase stops at UBI_OFF.
    pub fn erase_end(&self) -> u32 {
        if self.with_ubi() { FLASH_END } else { UBI_OFF }
    }
}

/// Where the images of a port folder live.
pub struct Images {
    pub kernel: PathBuf,
    pub dtb: PathBuf,
    pub ubi: PathBuf,
}

impl Images {
    /// The file names of the author's `fw_alpine/` folder.
    pub fn in_dir(dir: &Path) -> Self {
        Images {
            kernel: dir.join("Image"),
            dtb: dir.join("vk-mini-a113x.dtb"),
            ubi: dir.join("alpine3.24.1_rootfs.ubi"),
        }
    }
}

/// Validate the three images and build the plan.
pub fn load(
    images: &Images,
    bootdelay: u32,
    earlycon: bool,
    need_ubi: bool,
    provision: Provision,
) -> Result<Plan> {
    // ---- kernel ----
    let raw = std::fs::read(&images.kernel)
        .with_context(|| format!("чтение {}", images.kernel.display()))?;
    ensure!(raw.len() >= 64, "ядро короче заголовка Image");
    ensure!(&raw[56..60] == b"ARM\x64", "нет магии ARM64 Image");
    // Linux writes text_offset=0, but this booti takes the destination as
    // SDRAM_BASE + text_offset unconditionally: an untouched Image would
    // be moved to physical zero ("Bad Linux ARM64 Image magic!").
    let text_offset = u64::from_le_bytes(raw[8..16].try_into().unwrap());
    let image_size = u64::from_le_bytes(raw[16..24].try_into().unwrap());
    ensure!(
        text_offset == KERNEL_ADDR as u64,
        "заголовок ядра не подготовлен для этого booti: text_offset {text_offset:#x}, \
         ожидался {KERNEL_ADDR:#x}"
    );
    ensure!(
        raw.len() <= (DTB_OFF - KERNEL_OFF) as usize,
        "ядро {} не влезает в раздел {}",
        humansize(raw.len()),
        humansize((DTB_OFF - KERNEL_OFF) as usize)
    );
    log::info!(
        "ядро: {} (image_size {:#x} — с BSS, которая не в файле)",
        humansize(raw.len()),
        image_size
    );
    let kread = round_up(raw.len(), ERASE_BLOCK) as u32;

    // ---- dtb ----
    let dtb_raw = std::fs::read(&images.dtb)
        .with_context(|| format!("чтение {}", images.dtb.display()))?;
    ensure!(dtb_raw.len() >= 40, "dtb короче заголовка");
    let total = u32::from_be_bytes(dtb_raw[4..8].try_into().unwrap()) as usize;
    ensure!(
        total >= 40 && total <= dtb_raw.len(),
        "dtb: totalsize {total:#x} не сходится с файлом {:#x}",
        dtb_raw.len()
    );
    let dtb = dtb_raw[..total].to_vec();
    ensure!(
        dtb.len() <= (UBI_OFF - DTB_OFF) as usize,
        "dtb {} не влезает в свой раздел",
        humansize(dtb.len())
    );
    check_partition_table(&dtb)?;
    log::info!("dtb: {}", humansize(dtb.len()));
    let dread = round_up(dtb.len(), ERASE_BLOCK) as u32;

    // ---- rootfs ----
    let ubi = if images.ubi.is_file() {
        let ubi = std::fs::read(&images.ubi)
            .with_context(|| format!("чтение {}", images.ubi.display()))?;
        ensure!(ubi.starts_with(b"UBI#"), "рутфс: нет магии UBI#");
        ensure!(
            ubi.len() <= (FLASH_END - UBI_OFF) as usize,
            "образ рутфса {} не влезает в раздел {}",
            humansize(ubi.len()),
            humansize((FLASH_END - UBI_OFF) as usize)
        );
        // every erase block of a UBI image opens with an EC header or is
        // blank — anything else is not an image for this geometry
        for (i, blk) in ubi.chunks(ERASE_BLOCK).enumerate() {
            ensure!(
                blk.starts_with(b"UBI#") || blk.iter().all(|&b| b == 0xff),
                "рутфс: блок {i} не начинается с EC-заголовка UBI"
            );
        }
        if !ubi.len().is_multiple_of(ERASE_BLOCK) {
            log::warn!(
                "рутфс: размер не кратен блоку стирания ({}), хвост блока будет дописан 0xFF",
                humansize(ubi.len())
            );
        }
        // the volume table: one volume named as the bootargs expect it
        let dump = ubi::parse_dump(&ubi).context("рутфс не читается как UBI")?;
        let vols = dump.volumes();
        let ok = vols.len() == 1 && vols[0].1 == "rootfs";
        ensure!(ok, "рутфс: тома UBI {vols:?}, ожидался один том \"rootfs\"");
        log::info!(
            "рутфс: {} UBI, том \"rootfs\" ({}), image_seq {}",
            humansize(ubi.len()),
            if vols[0].2 == ubifs::ubi::UBI_VID_DYNAMIC { "dynamic" } else { "static" },
            dump.image_seq().unwrap_or(0)
        );
        Some(pad_page(ubi))
    } else {
        ensure!(
            !need_ubi,
            "нет образа рутфса {}",
            images.ubi.display()
        );
        None
    };

    provision.validate()?;

    let early = if earlycon { "earlycon=meson,0xff803000 " } else { "" };
    let bootargs = format!(
        "ubi.mtd=ubi root=ubi0:rootfs rootfstype=ubifs rootwait rw \
         {early}console=ttyAML0,115200n8 console=ttyGS0,115200 loglevel=8"
    );

    Ok(Plan {
        kernel: pad_page(raw),
        kread,
        dtb: pad_page(dtb),
        dread,
        ubi,
        bootargs,
        bootdelay,
        provision,
    })
}

/// `nand write` takes whole pages: pad the tail with the erased byte.
fn pad_page(mut v: Vec<u8>) -> Vec<u8> {
    let padded = round_up(v.len(), PAGE);
    v.resize(padded, 0xff);
    v
}

/// The kernel's own partition table must name the three areas exactly
/// where the flasher writes them — otherwise the kernel would mount the
/// wrong bytes as rootfs.
fn check_partition_table(dtb: &[u8]) -> Result<()> {
    let root = amlogic::fdt::parse(dtb).context("dtb не разбирается как FDT")?;
    let mut table: Vec<(String, u32, u32)> = Vec::new();
    for n in root.find_all(&|n| n.prop("label").is_some() && n.prop("reg").is_some()) {
        let label = String::from_utf8_lossy(n.prop("label").unwrap())
            .trim_end_matches('\0')
            .to_string();
        let reg = n.prop("reg").unwrap();
        if reg.len() == 8 {
            table.push((label, amlogic::fdt::be_u32(reg).unwrap(), amlogic::fdt::be_u32(&reg[4..]).unwrap()));
        }
    }
    for (label, off) in [("kernel", KERNEL_OFF), ("dtb", DTB_OFF), ("ubi", UBI_OFF)] {
        match table.iter().find(|(l, _, _)| l == label) {
            Some((_, o, _)) if *o == off => {}
            Some((_, o, size)) => bail!(
                "dtb: раздел \"{label}\" в дереве на {o:#x}+{size:#x}, а прошивка пишет на {off:#x}"
            ),
            None => bail!("dtb: в дереве нет раздела \"{label}\""),
        }
    }
    for (label, off, size) in &table {
        log::info!("dtb: раздел {label:<10} {off:#010x} + {size:#x}");
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sizes_round_to_pages_and_blocks() {
        assert_eq!(round_up(0, PAGE), 0);
        assert_eq!(round_up(1, PAGE), PAGE);
        assert_eq!(round_up(PAGE, PAGE), PAGE);
        assert_eq!(round_up(16920584, ERASE_BLOCK), 0x1040000);
        assert_eq!(round_up(42435, ERASE_BLOCK), 0x20000);
    }

    #[test]
    fn padding_uses_the_erased_byte() {
        assert_eq!(pad_page(vec![1, 2, 3]), {
            let mut v = vec![0xff; PAGE];
            v[..3].copy_from_slice(&[1, 2, 3]);
            v
        });
    }

    fn plan(provision: Provision) -> Plan {
        Plan {
            kernel: vec![],
            kread: 0,
            dtb: vec![],
            dread: 0,
            ubi: None,
            bootargs: "ubi.mtd=ubi root=ubi0:rootfs rootfstype=ubifs rootwait rw console=ttyAML0,115200n8 console=ttyGS0,115200 loglevel=8".into(),
            bootdelay: 0,
            provision,
        }
    }

    #[test]
    fn bootargs_split_into_bulkcmd_sized_pieces() {
        let p = plan(Provision::default());
        let pieces = crate::env::split_long_var("ba", &p.bootargs).unwrap();
        assert_eq!(
            pieces,
            vec![
                "setenv ba ubi.mtd=ubi root=ubi0:rootfs rootfstype=ubifs",
                "setenv ba ${ba} rootwait rw console=ttyAML0,115200n8",
                "setenv ba ${ba} console=ttyGS0,115200 loglevel=8",
            ]
        );
        for piece in &pieces {
            assert!(piece.len() + 6 <= amlogic::BULKCMD_MAX, "{piece}");
        }
    }

    /// Every variable of the plan must go out in a command that fits the
    /// bulkcmd cap — the long ones through their splitting helpers.
    #[test]
    fn every_environment_command_fits_the_bulkcmd_cap() {
        let long_pass = "p".repeat(63);
        let wifi = Some((false, "С".repeat(32), long_pass));
        for provision in [
            Provision::default(),
            Provision { wifi: None, timezone: "Europe/Moscow".into() },
            Provision { wifi: wifi.clone(), timezone: "Europe/Moscow".into() },
        ] {
            let p = plan(provision);
            for var in p.env() {
                let cmds: Vec<String> = if var.chunked {
                    crate::env::split_chunked(var.name, &var.value).unwrap()
                } else if var.long {
                    crate::env::split_long_var(var.name, &var.value).unwrap()
                } else {
                    vec![format!("setenv {} '{}'", var.name, var.value)]
                };
                for c in &cmds {
                    assert!(
                        c.len() + crate::env::UB_PREFIX.len() <= amlogic::BULKCMD_MAX,
                        "{c} ({} байт)",
                        c.len() + crate::env::UB_PREFIX.len()
                    );
                }
            }
        }
    }

    #[test]
    fn without_answers_the_step_is_a_no_op() {
        let env = plan(Provision::default()).env();
        let get = |k: &str| env.iter().find(|v| v.name == k).map(|v| v.value.as_str());
        assert_eq!(get("bootcmd"), Some("run kb kf kg ka kr;run kc kd"));
        assert_eq!(get("cw"), Some("0"));
        assert_eq!(get("kr"), Some("if test ${cw} = 1; then run wa wb wc; fi"));
        assert_eq!(get("wc").map(|v| v.to_string()), Some("setenv wx;setenv wz;setenv cw 0;saveenv".into()));
        // nothing to hand over: no payload variables at all
        assert!(get("wx").is_none() && get("wz").is_none());
        assert!(env.iter().all(|v| !v.secret));
    }

    #[test]
    fn answers_travel_in_hex_and_stay_out_of_the_shown_values() {
        let p = plan(Provision {
            wifi: Some((true, "Моя сеть".into(), "пароль-123".into())),
            timezone: "Asia/Tbilisi".into(),
        });
        let env = p.env();
        let get = |k: &str| env.iter().find(|v| v.name == k).unwrap();
        assert_eq!(get("cw").value, "1");
        let wx = get("wx");
        assert!(wx.secret && wx.chunked);
        assert_eq!(
            wx.value,
            format!(
                "cwifi=h.{}.{}",
                hex::encode("Моя сеть".as_bytes()),
                hex::encode("пароль-123".as_bytes())
            )
        );
        assert_eq!(wx.shown(), "<скрыто>");
        assert_eq!(get("wz").value, "ctz=Asia/Tbilisi");
        assert!(!get("wz").secret);
        let d = p.provision.describe();
        assert!(d.contains("Моя сеть") && !d.contains("пароль-123") && d.contains("Asia/Tbilisi"), "{d}");
    }

    #[test]
    fn open_network_modes_and_validation() {
        let tok = |hidden: bool, pass: &str| {
            Provision { wifi: Some((hidden, "net".into(), pass.into())), timezone: String::new() }
                .wifi_token()
                .unwrap()
        };
        assert!(tok(false, "12345678").starts_with("cwifi=w."));
        assert!(tok(true, "12345678").starts_with("cwifi=h."));
        assert!(tok(false, "").starts_with("cwifi=o."));
        assert!(tok(true, "").starts_with("cwifi=k."));
        assert!(Provision { wifi: Some((false, "net".into(), "short".into())), timezone: String::new() }
            .validate()
            .is_err());
        assert!(Provision { wifi: Some((false, "n".repeat(33), "12345678".into())), timezone: String::new() }
            .validate()
            .is_err());
        assert!(Provision { wifi: None, timezone: "Europe/Nowhere".into() }.validate().is_err());
        assert!(Provision { wifi: None, timezone: "Europe/Moscow".into() }.validate().is_ok());
        assert!(Provision { wifi: Some((true, "net".into(), String::new())), timezone: String::new() }
            .validate()
            .is_ok());
    }
}
