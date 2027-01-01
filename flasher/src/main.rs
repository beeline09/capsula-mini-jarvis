//! capsula-flash — a native (macOS/Linux) flasher for the VK Capsula
//! Mini on A113X over the stock u-boot's USB burning window (`1b8e:c003`).
//!
//! The Alpine port goes down exactly as in `item_flash` of the port
//! author's flasher.sh (closed-source Linux x86-64 tool otherwise): a
//! full erase from 0x1200000 to the end of the flash, then the kernel,
//! the dtb and the UBI rootfs by raw offsets through `nand write`, then
//! the boot environment. On top of the reference: a read-back
//! verification of every written byte, a stale-byte check of the erased
//! room, a value-by-value check of the saved environment, a mandatory
//! verified backup of the same board before any erase, and a stock
//! rollback from that backup.
//!
//! Nothing below 0x1200000 is ever erased: bootloader, bbt, keys,
//! dtbrsv, ddr, tpl, misc stay as they are.

mod backup;
mod env;
mod ops;
mod plan;
mod stock;
mod ubi;
mod window;

use anyhow::{bail, ensure, Context, Result};
use clap::{Parser, Subcommand};
use plan::{humansize, Provision};
use std::io::{IsTerminal, Write};
use std::path::PathBuf;
use std::time::Duration;
use window::Session;

/// How many times a dead session may restart the current stage.
const MAX_RESTARTS: u32 = 3;

/// The DRAM round trip that precedes the erase: one write chunk wide.
const RAMTEST: usize = amlogic::store::NAND_WRITE_CHUNK;

/// The stock partitions of the rollback, in flash order.
const STOCK_PARTS: [(&str, &str); 5] = [
    ("boot_a", "boot_a.bin"),
    ("boot_b", "boot_b.bin"),
    ("system_a", "system_a.bin"),
    ("system_b", "system_b.bin"),
    ("data", "data.bin"),
];

#[derive(Parser)]
#[command(
    name = "capsula-flash",
    version,
    about = "Прошивка VK Capsula Mini (A113X) через download-окно u-boot: Alpine-порт, возврат на сток, диагностика"
)]
struct Cli {
    /// How many seconds to wait for the speaker's download window (0 = forever)
    #[arg(long, value_name = "SEC", default_value_t = 0)]
    wait: u64,
    /// Do not ask for confirmation (for scripts)
    #[arg(long)]
    yes: bool,
    /// Folder with the Alpine port images (Image, vk-mini-a113x.dtb, alpine3.24.1_rootfs.ubi)
    #[arg(long, value_name = "DIR", default_value = "fw_alpine")]
    fw: PathBuf,
    /// Override the kernel image path
    #[arg(long, value_name = "FILE")]
    image: Option<PathBuf>,
    /// Override the dtb path
    #[arg(long, value_name = "FILE")]
    dtb: Option<PathBuf>,
    /// Override the rootfs UBI path
    #[arg(long, value_name = "FILE")]
    ubi: Option<PathBuf>,
    /// Folder with the full stock backup of THIS speaker (manifest.json + SHA256SUMS.txt)
    #[arg(long, value_name = "DIR")]
    backup: Option<PathBuf>,
    /// bootdelay to save for the Alpine bootcmd, seconds (it only matters with a UART console)
    #[arg(long, value_name = "SEC", default_value_t = 0)]
    bootdelay: u32,
    /// Add earlycon=meson,0xff803000 to the kernel command line
    #[arg(long)]
    earlycon: bool,
    #[command(subcommand)]
    command: Command,
}

#[derive(Subcommand)]
enum Command {
    /// Validate the images and print the plan (no USB)
    Plan,
    /// Catch the window and show the board: identity, boot command, environment
    Info {
        /// Print the whole environment
        #[arg(long)]
        full: bool,
        /// Also round-trip a pattern through DRAM (flash untouched)
        #[arg(long)]
        ramtest: bool,
    },
    /// DRAM round trip (download a pattern, read it back); flash untouched
    Ramtest {
        /// Bytes to round-trip
        #[arg(long, value_name = "HEX", default_value = "0x100000", value_parser = parse_hex)]
        size: usize,
    },
    /// Flash the Alpine port (erases boot_a, boot_b, system_a, system_b, data).
    ///
    /// The first boot takes the installer's answers from the environment
    /// variables CAPSULA_WIFI_SSID, CAPSULA_WIFI_PSK (empty: an open network),
    /// CAPSULA_WIFI_HIDDEN=1 and CAPSULA_TZ (Area/City); none of them — nothing.
    Flash {
        /// Kernel and dtb only: the rootfs on the board stays as it is
        #[arg(long)]
        no_ubi: bool,
        /// Skip the read-back verification (not recommended)
        #[arg(long)]
        no_verify: bool,
        /// Skip the DRAM round trip before the erase
        #[arg(long)]
        no_ramtest: bool,
        /// Skip the rehearsal on the inactive slot B before the destructive erase
        #[arg(long)]
        no_rehearse: bool,
    },
    /// Stock boot command back, the Alpine variables removed (the flash is untouched)
    RestoreEnv,
    /// The stock firmware back from the verified backup
    RestoreStock,
    /// Reboot the board out of download mode (u-boot reset; a warm reset raises no new window)
    Reboot,
    /// Only the Alpine boot environment (the flash is left as it is): the ten variables,
    /// saveenv, a read-back check, a reset
    AlpineEnv,
    /// Диагностика: прочитать сырой диапазон NAND в файл (по блокам стирания, не останавливаясь
    /// на отказе загрузчика; ничего не записывается)
    NandDump {
        /// Смещение в NAND (hex)
        #[arg(long, value_name = "HEX", value_parser = parse_hex)]
        off: usize,
        /// Длина (hex)
        #[arg(long, value_name = "HEX", value_parser = parse_hex)]
        len: usize,
        /// Выходной файл
        #[arg(long, value_name = "FILE")]
        out: PathBuf,
    },
    /// Репетиция шага первой загрузки на настоящем u-boot — только в ОЗУ, без saveenv:
    /// переменные kr/cw/wa/wb/wc и ответы выполняются, результат сверяется чтением,
    /// затем перезагрузка (сохранённое окружение не трогается)
    EnvDryRun,
    /// Check the backup folder
    CheckBackup,
    /// Стоковые звуковые библиотеки из бэкапа этой колонки (system_a.bin) — каталог будущего /opt/stock
    ExtractStock {
        /// Куда записать результат
        #[arg(long, value_name = "DIR")]
        out: PathBuf,
    },
}

fn parse_hex(s: &str) -> std::result::Result<usize, String> {
    usize::from_str_radix(s.trim_start_matches("0x"), 16).map_err(|e| e.to_string())
}

fn main() -> anyhow::Result<()> {
    let mut builder =
        env_logger::Builder::from_env(env_logger::Env::default().default_filter_or("info"));
    if std::env::var_os("RUST_LOG").is_none() {
        // nusb narrates its event loop at INFO; the log is for the board
        builder.filter_module("nusb", log::LevelFilter::Warn);
    }
    builder
        .format(|buf, record| {
            writeln!(buf, "{} {:<5} {}", ts(), record.level(), record.args())
        })
        .target(env_logger::Target::Stdout)
        .init();
    let cli = Cli::parse();
    let wait = if cli.wait == 0 {
        None
    } else {
        Some(Duration::from_secs(cli.wait))
    };
    // The logger is already up: a failure is logged here and the process
    // exits with status 1 instead of a second untimestamped message.
    let result = run(&cli, wait);
    if let Err(e) = &result {
        log::error!("{e:#}");
    }
    match result {
        Ok(()) => Ok(()),
        Err(_) => std::process::exit(1),
    }
}

/// `HH:MM:SS.mmm` in local time.
fn ts() -> String {
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default();
    // SAFETY: localtime_r writes into the zeroed tm and touches nothing else.
    let tm = unsafe {
        let t = now.as_secs() as libc::time_t;
        let mut tm: libc::tm = std::mem::zeroed();
        libc::localtime_r(&t, &mut tm);
        tm
    };
    format!(
        "{:02}:{:02}:{:02}.{:03}",
        tm.tm_hour,
        tm.tm_min,
        tm.tm_sec,
        now.subsec_millis()
    )
}

fn run(cli: &Cli, wait: Option<Duration>) -> Result<()> {
    match &cli.command {
        Command::Plan => {
            let p = plan::load(&images_of(cli), cli.bootdelay, cli.earlycon, true, Provision::from_env()?)?;
            print_plan(&p);
            Ok(())
        }
        Command::CheckBackup => {
            let b = backup::verify(&backup_dir(cli)?)?;
            log::info!(
                "OK: {} — {} файлов, deviceid {}",
                b.dir.display(),
                b.checked,
                b.deviceid
            );
            Ok(())
        }
        Command::Info {
            full,
            ramtest,
        } => {
            let mut s = window::catch_window(wait)?;
            info(&mut s, *full)?;
            if *ramtest {
                ops::ramtest(&mut s, RAMTEST)?;
            }
            log::info!("{LEFT_IN_DOWNLOAD}");
            Ok(())
        }
        Command::Ramtest { size } => {
            let mut s = window::catch_window(wait)?;
            ops::ramtest(&mut s, *size)?;
            log::info!("{LEFT_IN_DOWNLOAD}");
            Ok(())
        }
        Command::Flash {
            no_ubi,
            no_verify,
            no_ramtest,
            no_rehearse,
        } => flash(cli, wait, *no_ubi, *no_verify, *no_ramtest, *no_rehearse),
        Command::RestoreEnv => restore_env(cli, wait),
        Command::RestoreStock => restore_stock(cli, wait),
        Command::AlpineEnv => alpine_env(cli, wait),
        Command::EnvDryRun => env_dry_run_cmd(cli, wait),
        Command::NandDump { off, len, out } => {
            log::info!("ДИАГОСТИКА: читаю NAND {off:#x}+{len:#x} в файл; ничего не записывается");
            let mut s = window::catch_window(wait)?;
            info(&mut s, false)?;
            let bad = ops::nand_dump(&mut s, *off as u32, *len as u32, plan::ERASE_BLOCK as u32, out)?;
            for at in &bad {
                log::warn!("  нечитаемый блок: {at:#x}");
            }
            log::info!("{LEFT_IN_DOWNLOAD}");
            Ok(())
        }
        Command::ExtractStock { out } => {
            let b = backup::verify(&backup_dir(cli)?)?;
            log::info!("читаю стоковую систему из {}", b.dir.join("system_a.bin").display());
            let r = stock::extract(&b.dir.join("system_a.bin"), out)?;
            log::info!(
                "готово: {} файлов из {} мест стока, {} → {} (список — в MANIFEST.txt)",
                r.files,
                r.map.len(),
                humansize(r.bytes),
                out.display()
            );
            Ok(())
        }
        Command::Reboot => {
            let mut s = window::catch_window(wait)?;
            info(&mut s, false)?;
            log::info!("перезагружаю колонку из download-режима...");
            reboot(s);
            log::info!("колонка перезагружена: тёплый reset не открывает нового окна, грузится bootcmd");
            Ok(())
        }
    }
}

/// A session that ends without a reset leaves the gadget in download
/// mode — the board does not go on booting by itself.
const LEFT_IN_DOWNLOAD: &str = "колонка остаётся в download-режиме: `capsula-flash reboot` \
                                (или передёрните питание, чтобы она загрузилась)";

fn images_of(cli: &Cli) -> plan::Images {
    let d = plan::Images::in_dir(&cli.fw);
    plan::Images {
        kernel: cli.image.clone().unwrap_or(d.kernel),
        dtb: cli.dtb.clone().unwrap_or(d.dtb),
        ubi: cli.ubi.clone().unwrap_or(d.ubi),
    }
}

fn backup_dir(cli: &Cli) -> Result<PathBuf> {
    cli.backup
        .clone()
        .context("укажите --backup DIR — каталог полного бэкапа этой колонки (в нём manifest.json и SHA256SUMS.txt)")
}

fn print_plan(p: &plan::Plan) {
    log::info!("ПЛАН ПРОШИВКИ (item_flash автора Alpine-порта):");
    for r in p.regions() {
        log::info!(
            "  {:<6} {:>12} → {:#x} (через ОЗУ {:#x})",
            r.name,
            humansize(r.image.len()),
            r.off,
            r.ram
        );
    }
    log::info!(
        "  стирание {:#x}..{:#x} — boot_a, boot_b, system_a, system_b, data",
        plan::KERNEL_OFF,
        p.erase_end()
    );
    log::info!("  не трогаются: bootloader, bbt, env (кроме переменных), keys, dtbrsv, ddr, tpl, misc");
    log::info!(
        "  bootcmd читает ядро {:#x} и dtb {:#x} (с округлением до блоков стирания)",
        p.kread,
        p.dread
    );
    log::info!("ОКРУЖЕНИЕ:");
    for var in p.env() {
        log::info!("  {}={}", var.name, var.shown());
    }
    if p.provision.is_set() {
        log::info!("В ПЕРВУЮ ЗАГРУЗКУ: {}", p.provision.describe());
    }
}

/// The board on the bus must be the one the backup was taken from.
fn check_device(s: &mut Session, deviceid: &str) -> Result<()> {
    let text = env::capture(s)?;
    let live = env::get(&text, "deviceid").unwrap_or("");
    ensure!(
        live == deviceid || live.is_empty(),
        "на шине другая колонка: deviceid {live:?}, бэкап снят с {deviceid:?} — ничего не записано"
    );
    // deviceid is not a saved variable: the stock preboot reads it from
    // the keys through `keyman`, which fails after a WARM reset. A cold
    // power-on always has it; an empty one is that warm-boot case.
    if live.is_empty() {
        log::warn!(
            "deviceid в окружении нет (тёплая загрузка) — сверить серийник нельзя, \
             продолжаю (на шине одно устройство)"
        );
    }
    log::info!(
        "колонка {}, bootcmd={:?}",
        if live.is_empty() { "<deviceid недоступен>" } else { live },
        env::get(&text, "bootcmd").unwrap_or("<нет>")
    );
    Ok(())
}

fn info(s: &mut Session, full: bool) -> Result<()> {
    let soc = s.identify()?;
    let text = env::capture(s)?;
    log::info!("плата: {soc}");
    for key in [
        "deviceid",
        "serial",
        "bootloader_version",
        "bootcmd",
        "bootdelay",
        "boot_part",
        "active_slot",
        "firstboot",
        "reboot_mode",
        "try_auto_burn",
        "cw",
    ] {
        log::info!("  {key}={}", env::get(&text, key).unwrap_or("<нет>"));
    }
    match env::get(&text, "bootcmd") {
        Some("run storeboot") => log::info!("окружение стоковое (bootcmd=run storeboot)"),
        Some("run kb kf kg ka kc kd") => log::info!("окружение Alpine-порта"),
        other => log::warn!("неизвестный bootcmd: {other:?}"),
    }
    if full {
        for line in text.lines() {
            log::info!("  {line}");
        }
    }
    Ok(())
}

/// The confirmation of a write (skipped with --yes). A non-interactive
/// stdin never gets a prompt nobody can answer.
fn confirm(yes: bool, what: &str) -> Result<()> {
    if yes {
        return Ok(());
    }
    log::info!("{what}");
    log::info!("продолжить? [y/N]");
    std::io::stdout().flush().ok();
    if !std::io::stdin().is_terminal() {
        bail!(
            "нужно подтверждение записи, но stdin не интерактивен; ничего не записано. \
             Согласуйте запись и перезапустите с --yes"
        );
    }
    let mut ans = String::new();
    std::io::stdin().read_line(&mut ans)?;
    let ans = ans.trim().to_lowercase();
    if ans != "y" && ans != "yes" {
        bail!("прервано пользователем");
    }
    Ok(())
}

/// Reboot through u-boot: the gadget dies mid-status, that is expected.
fn reboot(mut s: Session) {
    let _ = s.bulk_cmd("reset");
    if !window::wait_gone(Duration::from_secs(30)) {
        log::warn!("колонка не ушла с шины за 30 с — проверьте её состояние");
    }
}

fn flash(
    cli: &Cli,
    wait: Option<Duration>,
    no_ubi: bool,
    no_verify: bool,
    no_ramtest: bool,
    no_rehearse: bool,
) -> Result<()> {
    let p = plan::load(&images_of(cli), cli.bootdelay, cli.earlycon, !no_ubi, Provision::from_env()?)?;
    print_plan(&p);
    let backup = backup::verify(&backup_dir(cli)?)?;
    confirm(
        cli.yes,
        "ЗАПИСЬ В КОЛОНКУ: сначала репетиция — неактивный слот B (boot_b, system_b) \
         перезаписывается его же содержимым из бэкапа и сверяется чтением; затем стираются \
         boot_a, boot_b, system_a, system_b, data (сток 44.90 с этой колонки исчезает; \
         путь назад — restore-stock из бэкапа)",
    )?;
    let rehearsal: Vec<Vec<u8>> = if no_rehearse {
        Vec::new()
    } else {
        let mut v = Vec::new();
        for part in ops::REHEARSAL_PARTS {
            v.push(backup.image(&format!("{part}.bin"))?);
        }
        v
    };
    let rehearsal: Vec<ops::StockImage> = ops::REHEARSAL_PARTS
        .iter()
        .zip(&rehearsal)
        .map(|(part, image)| ops::StockImage { part, image })
        .collect();
    let mut s = window::catch_window(wait)?;
    check_device(&mut s, &backup.deviceid)?;
    let mut restarts = 0u32;
    // A dead session restarts from the erase; a rehearsal that has
    // passed once is not repeated.
    let mut state = ops::FlashState::default();
    loop {
        let rehearsal = if rehearsal.is_empty() {
            None
        } else {
            Some(rehearsal.as_slice())
        };
        match ops::flash_session(
            &mut s,
            &p,
            rehearsal,
            !no_verify,
            !no_ramtest,
            &mut state,
        ) {
            Ok(()) => break,
            Err(e) => {
                restarts += 1;
                if restarts > MAX_RESTARTS {
                    bail!("не получилось за {MAX_RESTARTS} перезахода: {e:#}");
                }
                log::error!("сессия прервалась: {e:#}");
                drop(s);
                s = window::reconnect(wait)?;
                check_device(&mut s, &backup.deviceid)?;
                log::info!("повторяю с начала ({restarts} из {MAX_RESTARTS})");
            }
        }
    }
    log::info!("готово: Alpine прошит и сверян. Перезагружаю колонку...");
    reboot(s);
    log::info!(
        "Alpine поднимется через несколько секунд: на USB появится последовательный гаджет \
         (picocom -b 115200 /dev/tty.usbmodem*) и сеть по тому же кабелю — \
         ssh root@192.168.14.14 (пароль 1). Download-окно u-boot остаётся при каждом \
         холодном включении — это путь назад."
    );
    Ok(())
}

/// The environment stage on its own: for a board whose flash already
/// holds the verified Alpine images but whose boot command is not the
/// Alpine one yet.
fn alpine_env(cli: &Cli, wait: Option<Duration>) -> Result<()> {
    let p = plan::load(&images_of(cli), cli.bootdelay, cli.earlycon, true, Provision::from_env()?)?;
    log::info!("ОКРУЖЕНИЕ Alpine (flash не трогается):");
    for var in p.env() {
        log::info!("  {}={}", var.name, var.shown());
    }
    confirm(
        cli.yes,
        "ОКРУЖЕНИЕ u-boot: bootcmd → 'run kb kf kg ka kc kd' + переменные Alpine, saveenv, \
         перезагрузка (загрузится то, что записано во flash)",
    )?;
    let mut s = window::catch_window(wait)?;
    info(&mut s, false)?;
    let mut restarts = 0u32;
    loop {
        match ops::flash_env(&mut s, &p) {
            Ok(()) => break,
            Err(e) => {
                restarts += 1;
                if restarts > MAX_RESTARTS {
                    bail!("не получилось за {MAX_RESTARTS} перезахода: {e:#}");
                }
                log::error!("сессия прервалась: {e:#}");
                drop(s);
                s = window::reconnect(wait)?;
            }
        }
    }
    reboot(s);
    Ok(())
}

fn env_dry_run_cmd(cli: &Cli, wait: Option<Duration>) -> Result<()> {
    let p = plan::load(&images_of(cli), cli.bootdelay, cli.earlycon, false, Provision::from_env()?)?;
    log::info!("РЕПЕТИЦИЯ шага первой загрузки: окружение u-boot меняется только в ОЗУ, saveenv не выполняется");
    let mut s = window::catch_window(wait)?;
    info(&mut s, false)?;
    ops::env_dry_run(&mut s, &p)?;
    log::info!("репетиция пройдена. Перезагружаю колонку: ОЗУ-окружение сбросится, сохранённое не тронуто");
    reboot(s);
    Ok(())
}

fn restore_env(cli: &Cli, wait: Option<Duration>) -> Result<()> {
    confirm(
        cli.yes,
        "ОКРУЖЕНИЕ: bootcmd → 'run storeboot', переменные Alpine (ba, kf, kg, kp, ka, kb, kc, kd) \
         и bootdelay удаляются; flash не трогается",
    )?;
    let mut s = window::catch_window(wait)?;
    let mut restarts = 0u32;
    loop {
        match ops::stock_env(&mut s) {
            Ok(()) => break,
            Err(e) => {
                restarts += 1;
                if restarts > MAX_RESTARTS {
                    bail!("не получилось за {MAX_RESTARTS} перезахода: {e:#}");
                }
                log::error!("сессия прервалась: {e:#}");
                drop(s);
                s = window::reconnect(wait)?;
            }
        }
    }
    reboot(s);
    Ok(())
}

fn restore_stock(cli: &Cli, wait: Option<Duration>) -> Result<()> {
    let backup = backup::verify(&backup_dir(cli)?)?;
    let mut data = Vec::new();
    for (part, file) in STOCK_PARTS {
        let image = backup.image(file)?;
        log::info!("{part:<9} {}", humansize(image.len()));
        data.push(image);
    }
    let images: Vec<ops::StockImage> = STOCK_PARTS
        .iter()
        .zip(&data)
        .map(|((part, _), image)| ops::StockImage { part, image })
        .collect();
    confirm(
        cli.yes,
        "ЗАПИСЬ В КОЛОНКУ: стоковые boot_a, boot_b, system_a, system_b, data из бэкапа \
         (всё, что записано после бэкапа, будет затёрто) и стоковый bootcmd",
    )?;
    let mut s = window::catch_window(wait)?;
    check_device(&mut s, &backup.deviceid)?;
    let mut restarts = 0u32;
    loop {
        match ops::restore_stock(&mut s, &images, true) {
            Ok(()) => break,
            Err(e) => {
                restarts += 1;
                if restarts > MAX_RESTARTS {
                    bail!("не получилось за {MAX_RESTARTS} перезахода: {e:#}");
                }
                log::error!("сессия прервалась: {e:#}");
                drop(s);
                s = window::reconnect(wait)?;
                check_device(&mut s, &backup.deviceid)?;
            }
        }
    }
    log::info!("готово: сток возвращён из бэкапа и сверян. Перезагружаю колонку...");
    reboot(s);
    Ok(())
}
