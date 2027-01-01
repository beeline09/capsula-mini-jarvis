//! The flash operations of one burning session, generic over the
//! transport (the tests drive them over `amlogic::MockTransport`).
//!
//! Every operation is restartable from scratch: a dead session leaves a
//! chunk's flash state undefined, and reprogramming a partially
//! programmed page corrupts it — so a retry ALWAYS starts with the full
//! erase and writes from zero (the same rule as capsula-jb's
//! `write_data_pass`).

use crate::env;
use crate::plan::{self, Plan, ALPINE_VARS};
use amlogic::store::NAND_WRITE_CHUNK;
use amlogic::{AmlogicSession, Error, Transport};
use anyhow::{bail, ensure, Context, Result};
use std::collections::BTreeMap;
use std::io::{self, Write};

/// Erase commands are split at this size with an identify keepalive
/// between the pieces: a single command keeps the USB stack silent for
/// its whole duration, and the proven silence is that of the capture's
/// 8 MiB stages and the data-partition erase (64 MiB).
pub const ERASE_CHUNK: u32 = 0x0400_0000;

/// One image to lay down: bytes, logical NAND offset, RAM staging address.
pub struct Region<'a> {
    pub name: &'a str,
    pub image: &'a [u8],
    pub off: u32,
    pub ram: u32,
}

/// `(offset, len)` pieces of at most [`ERASE_CHUNK`].
pub fn split_range(start: u32, end: u32) -> Vec<(u32, u32)> {
    let mut v = Vec::new();
    let mut off = start;
    while off < end {
        let len = ERASE_CHUNK.min(end - off);
        v.push((off, len));
        off += len;
    }
    v
}

impl Plan {
    /// The images in the order flasher.sh writes them: kernel, dtb, rootfs.
    pub fn regions(&self) -> Vec<Region<'_>> {
        let mut r = vec![
            Region {
                name: "ядро",
                image: &self.kernel,
                off: plan::KERNEL_OFF,
                ram: plan::KERNEL_ADDR,
            },
            Region {
                name: "dtb",
                image: &self.dtb,
                off: plan::DTB_OFF,
                ram: plan::DTB_ADDR,
            },
        ];
        if let Some(ubi) = &self.ubi {
            r.push(Region {
                name: "рутфс",
                image: ubi,
                off: plan::UBI_OFF,
                ram: plan::KERNEL_ADDR,
            });
        }
        r
    }

    /// What the flash erases: from KERNEL_OFF to the end of the images.
    pub fn erase_ranges(&self) -> Vec<(u32, u32)> {
        split_range(plan::KERNEL_OFF, self.erase_end())
    }

    /// What must read back as erased 0xFF: the erased room not covered
    /// by the images. Stale erase headers there (an old UBI image
    /// sequence number) would make UBI refuse the whole partition.
    pub fn blank_ranges(&self) -> Vec<(u32, u32)> {
        let mut v = Vec::new();
        let mut push = |off: u32, end: u32| {
            if off < end {
                v.push((off, end - off));
            }
        };
        push(plan::KERNEL_OFF + self.kernel.len() as u32, plan::DTB_OFF);
        push(plan::DTB_OFF + self.dtb.len() as u32, plan::UBI_OFF);
        if let Some(ubi) = &self.ubi {
            push(plan::UBI_OFF + ubi.len() as u32, plan::FLASH_END);
        }
        v
    }
}

/// `nand erase` the pieces. In this u-boot the erase takes a PHYSICAL
/// range (bad blocks are skipped on the way, the length is not
/// stretched) — so the caller always erases the full physical room, not
/// just the image size.
pub fn erase<T: Transport>(s: &mut AmlogicSession<T>, ranges: &[(u32, u32)]) -> Result<()> {
    for (off, len) in ranges {
        // keepalive: the session dies on a few hundred ms of device-side
        // idle while the gadget is in its poll loop
        s.identify().context("identify-keepalive")?;
        s.nand_erase(*off, *len)
            .with_context(|| format!("nand erase {off:#x}+{len:#x}"))?;
        log::info!("стёрто {off:#x}+{len:#x}");
    }
    Ok(())
}

/// Write one image at its logical offset: per 1 MiB chunk an identify
/// keepalive, `download mem` into RAM (the TPL channel), media packets,
/// `download get_status`, and one `nand write` at the logical offset
/// (u-boot skips bad blocks itself).
pub fn write_image<T: Transport>(s: &mut AmlogicSession<T>, r: &Region) -> Result<()> {
    ensure!(
        !r.image.is_empty() && r.image.len().is_multiple_of(plan::PAGE),
        "{}: размер образа {:#x} не кратен странице",
        r.name,
        r.image.len()
    );
    let total = r.image.len();
    log::info!(
        "пишу {} → {:#x}: {}, {} кусок(ов) по ≤ {}",
        r.name,
        r.off,
        plan::humansize(total),
        total.div_ceil(NAND_WRITE_CHUNK),
        plan::humansize(NAND_WRITE_CHUNK)
    );
    let mut pos = 0;
    let mut next_report = 8usize << 20;
    while pos < total {
        s.identify().context("identify-keepalive")?;
        let n = (total - pos).min(NAND_WRITE_CHUNK);
        let mut cursor = std::io::Cursor::new(&r.image[pos..pos + n]);
        s.write_nand_chunk(r.ram, r.off + pos as u32, n, &mut cursor)
            .with_context(|| format!("кусок {} на {:#x}", r.name, r.off + pos as u32))?;
        pos += n;
        if pos >= next_report || pos == total {
            log::info!("  {}: {} из {}", r.name, plan::humansize(pos), plan::humansize(total));
            next_report += 8 << 20;
        }
    }
    Ok(())
}

/// Verify a written UBI image the way the flash really lays it out: `nand write`
/// skips bad blocks, so after the first one the bytes sit further than in the
/// image and a byte-exact comparison by offset fails — although every block is
/// in place. The stock `data` partition has two bad blocks (0xc100000,
/// 0xc120000 on the owner's board), so [`verify_exact`] could never pass for it
/// and `restore-stock` died before the stock boot command.
///
/// Here the partition is read back erase block by erase block and every block
/// with a valid VID header is compared with the image block that carries the
/// same (volume, LEB) — wherever it lies. Requirements: every UBI block of the
/// image is present with identical data; no unknown block; the volume table is
/// in place. A block the bootloader refuses to read is a failure (the image
/// block it should hold is then missing).
pub fn verify_ubi<T: Transport>(
    s: &mut AmlogicSession<T>,
    r: &Region,
    blk: usize,
    physical: u32,
) -> Result<()> {
    ensure!(
        r.image.len().is_multiple_of(blk),
        "{}: образ UBI не кратен блоку стирания",
        r.name
    );
    let want = ubi_blocks(r.image, 0);
    ensure!(!want.is_empty(), "{}: в образе нет блоков UBI", r.name);
    // the whole PHYSICAL room of the partition: blocks pushed past the image
    // size by the skipped bad ones lie there
    let nblk = physical as usize / blk;
    ensure!(
        nblk * blk >= r.image.len(),
        "{}: раздел {physical:#x} меньше образа",
        r.name
    );
    let mut buf: Vec<u8> = vec![0u8; blk];
    let mut found: BTreeMap<(u32, u32), Vec<Vec<u8>>> = BTreeMap::new();
    let mut skipped: Vec<u32> = Vec::new();
    let mut rejected: Vec<u32> = Vec::new();
    for i in 0..nblk {
        let at = r.off + (i * blk) as u32;
        // the crate identifies before every stage itself (read_nand_range)
        buf.fill(0);
        // a `failed:` from a skipped bad block is not an error here: the
        // gadget still streams the whole block
        let got = match s.read_nand_range(at, blk as u32, false, &mut buf.as_mut_slice(), &|_| {}) {
            Ok(n) => n,
            Err(amlogic::Error::CommandFailed(_)) => {
                rejected.push(at);
                continue;
            }
            Err(e) => return Err(e).with_context(|| format!("чтение обратно {} на {at:#x}", r.name)),
        };
        ensure!(got == blk, "{}: блок {at:#x} прочитан не полностью", r.name);
        match ubi_blocks(&buf, at).into_iter().next() {
            Some((key, data)) => {
                found.entry(key).or_default().push(data);
            }
            None => {
                // only an EC header or blank: erased room (the tail of the partition
                // after the image's blocks are placed) — not part of the image
                skipped.push(at);
            }
        }
    }
    let mut bad: Vec<String> = Vec::new();
    for ((vol, lnum), data) in &want {
        match found.remove(&(*vol, *lnum)) {
            None => bad.push(format!("нет блока тома {vol} LEB {lnum}")),
            Some(copies) if copies.iter().any(|c| c == data) => {}
            Some(_) => bad.push(format!("блок тома {vol} LEB {lnum} отличается от образа")),
        }
    }
    for ((vol, lnum), _) in &found {
        bad.push(format!("лишний блок в томе {vol} LEB {lnum}"));
    }
    ensure!(
        bad.is_empty(),
        "{}: сверка по блокам UBI не сошлась: {}",
        r.name,
        bad.iter().take(6).cloned().collect::<Vec<_>>().join("; ")
    );
    log::info!(
        "сверка {} по блокам UBI: сошлась ({} блоков тома и таблицы, пропуск плохих: {}, всего чистых/пустых: {})",
        r.name,
        want.len(),
        rejected.len(),
        skipped.len()
    );
    Ok(())
}

/// The UBI blocks of a buffer: (volume id, LEB) → the data area of the PEB.
/// Blocks without a VID header (erased, EC-only, layout-volume records) are
/// not listed.
fn ubi_blocks(buf: &[u8], _base: u32) -> BTreeMap<(u32, u32), Vec<u8>> {
    let blk = buf.len();
    let mut out = BTreeMap::new();
    let mut base = 0usize;
    while base + crate::ubi::PEB_SIZE as usize <= blk {
        let b = &buf[base..base + crate::ubi::PEB_SIZE as usize];
        base += crate::ubi::PEB_SIZE as usize;
        if let Ok(Some((vol, lnum, data))) = ubi_peb(b) {
            out.insert((vol, lnum), data);
        }
    }
    out
}

/// One PEB with a valid VID header: (volume id, LEB, data area).
fn ubi_peb(b: &[u8]) -> Result<Option<(u32, u32, Vec<u8>)>> {
    use ubifs::ubi::{UBI_VID_HDR_SIZE, VidHeader};
    if b.len() < crate::ubi::PEB_SIZE as usize {
        return Ok(None);
    }
    // the VID header sits in the first min I/O unit after the EC header
    let v = &b[crate::ubi::MIN_IO_SIZE as usize..crate::ubi::MIN_IO_SIZE as usize + UBI_VID_HDR_SIZE];
    let Ok(vh) = VidHeader::parse(v) else {
        return Ok(None);
    };
    let data = b[2 * crate::ubi::MIN_IO_SIZE as usize..].to_vec();
    Ok(Some((vh.vol_id, vh.lnum, data)))
}

/// Counts the bytes of a read-back that differ from the expected image.
struct Compare<'a> {
    expected: &'a [u8],
    pos: usize,
    bad: usize,
    first_bad: Option<(usize, u8, u8)>,
}

impl Write for Compare<'_> {
    fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
        for (i, &got) in buf.iter().enumerate() {
            let at = self.pos + i;
            let Some(&want) = self.expected.get(at) else {
                self.bad += buf.len() - i;
                break;
            };
            if got != want {
                self.bad += 1;
                if self.first_bad.is_none() {
                    self.first_bad = Some((at, want, got));
                }
            }
        }
        self.pos += buf.len();
        Ok(buf.len())
    }
    fn flush(&mut self) -> io::Result<()> {
        Ok(())
    }
}

/// Read a written image back (logical `nand read`, ECC-corrected) and
/// require an exact match with the image.
pub fn verify_exact<T: Transport>(s: &mut AmlogicSession<T>, r: &Region) -> Result<()> {
    let mut sink = Compare {
        expected: r.image,
        pos: 0,
        bad: 0,
        first_bad: None,
    };
    let got = s
        .read_nand_range(r.off, r.image.len() as u32, false, &mut sink, &|_| {})
        .with_context(|| format!("чтение обратно {}", r.name))?;
    ensure!(
        got == r.image.len(),
        "{}: прочитано {got:#x} из {:#x} байт",
        r.name,
        r.image.len()
    );
    match sink.first_bad {
        None => {}
        Some((at, want, read)) => bail!(
            "{}: {} байт не совпали с образом, первый на {:#x} (в NAND {read:#04x}, \
             в образе {want:#04x})",
            r.name,
            sink.bad,
            r.off as usize + at
        ),
    }
    log::info!(
        "сверка {}: сошлась ({})",
        r.name,
        plan::humansize(r.image.len())
    );
    Ok(())
}

/// What a scan of an erased range saw.
pub struct Blank {
    /// Bytes actually read.
    pub read: usize,
    /// Bytes that are not 0xFF.
    pub non_ff: usize,
    pub first_non_ff: Option<u32>,
}

/// The marker of a scan that stopped itself: the verdict is made at the
/// first byte that is not erased, reading the rest is a waste of time.
const STALE_MARK: &str = "capsula-flash: не стёрто";

struct BlankSink {
    off: u32,
    inner: Blank,
}

impl Write for BlankSink {
    fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
        if let Some(i) = buf.iter().position(|&b| b != 0xff) {
            if self.inner.first_non_ff.is_none() {
                self.inner.first_non_ff = Some(self.off + (self.inner.read + i) as u32);
            }
            self.inner.non_ff += buf.iter().filter(|&&b| b != 0xff).count();
            return Err(io::Error::new(io::ErrorKind::Other, STALE_MARK));
        }
        self.inner.read += buf.len();
        Ok(buf.len())
    }
    fn flush(&mut self) -> io::Result<()> {
        Ok(())
    }
}

/// Read a range that should be erased and count the bytes that are not
/// 0xFF. The scan stops at the first stale byte. Erased pages do not
/// always read back (no ECC on a blank page), so a read that fails only
/// shortens the scan — whatever was read is still checked.
pub fn scan_blank<T: Transport>(s: &mut AmlogicSession<T>, off: u32, len: u32) -> Result<Blank> {
    let mut sink = BlankSink {
        off,
        inner: Blank {
            read: 0,
            non_ff: 0,
            first_non_ff: None,
        },
    };
    match s.read_nand_range(off, len, false, &mut sink, &|_| {}) {
        Ok(read) => Ok(Blank { read, ..sink.inner }),
        Err(Error::Io(e)) if e.to_string().contains(STALE_MARK) => Ok(sink.inner),
        Err(e @ (Error::CommandFailed(_) | Error::InvalidResponse(_))) => {
            log::warn!(
                "диапазон {off:#x}+{len:#x} прочитан не полностью: {e} — проверено {:#x} байт",
                sink.inner.read
            );
            Ok(sink.inner)
        }
        Err(e) => Err(e.into()),
    }
}

/// Verify the whole layout: every image byte-exact, every leftover byte
/// erased.
pub fn verify_flash<T: Transport>(s: &mut AmlogicSession<T>, plan: &Plan) -> Result<()> {
    for r in plan.regions() {
        verify_exact(s, &r)?;
    }
    for (off, len) in plan.blank_ranges() {
        let b = scan_blank(s, off, len)?;
        ensure!(
            b.non_ff == 0,
            "за образом на {off:#x}+{len:#x} осталось {} нестёртых байт (первый на {:#x})",
            b.non_ff,
            b.first_non_ff.unwrap_or(0)
        );
    }
    log::info!("сверка flash пройдена");
    Ok(())
}

/// The whole flash part in one session: erase, write, (verify).
pub fn flash_flash<T: Transport>(s: &mut AmlogicSession<T>, plan: &Plan, verify: bool) -> Result<()> {
    let ranges = plan.erase_ranges();
    let total: u32 = ranges.iter().map(|(_, l)| l).sum();
    log::info!(
        "стираю {:#x}..{:#x} ({}), {} команд(ы)",
        plan::KERNEL_OFF,
        plan.erase_end(),
        plan::humansize(total as usize),
        ranges.len()
    );
    erase(s, &ranges)?;
    let regions = plan.regions();
    for r in &regions {
        write_image(s, r)?;
    }
    if verify {
        verify_flash(s, plan)?;
    }
    Ok(())
}

/// The boot environment of the Alpine port: the variables + saveenv,
/// then read back and compared value by value (flasher.sh does the same:
/// a saved environment that differs means the board will not boot).
pub fn flash_env<T: Transport>(s: &mut AmlogicSession<T>, plan: &Plan) -> Result<()> {
    for var in plan.env() {
        if var.chunked {
            env::set_chunked(s, var.name, &var.value)?;
        } else if var.long {
            env::set_long_var(s, var.name, &var.value)?;
        } else {
            env::set_var(s, var.name, &var.value)?;
        }
    }
    env::ub(s, "saveenv").context("saveenv")?;
    let text = env::capture(s)?;
    let expected: Vec<(&str, String)> =
        plan.env().iter().map(|v| (v.name, v.value.clone())).collect();
    let bad = env::mismatched(&text, &expected);
    ensure!(
        bad.is_empty(),
        "окружение не совпало по переменным: {}",
        bad.join(", ")
    );
    log::info!(
        "окружение сохранено и сверено: {}",
        expected.iter().map(|(k, _)| *k).collect::<Vec<_>>().join(", ")
    );
    if plan.provision.is_set() {
        log::info!(
            "ответы переданы в первую загрузку: {} (u-boot уберет их из окружения, \
             как только ядро стартует)",
            plan.provision.describe()
        );
    }
    Ok(())
}

/// The first-boot step on the REAL bootloader, in RAM only — never `saveenv`:
/// proves that this u-boot's shell understands `kr`, `wa`, `wb` and the erase part
/// of `wc` exactly as [`flash_env`] saves them. The answers are the plan's own (or a
/// sample when there are none), and they are masked in the log. A reset afterwards
/// drops the RAM environment; the saved one is not touched.
pub fn env_dry_run<T: Transport>(s: &mut AmlogicSession<T>, plan: &Plan) -> Result<()> {
    let vars = plan.env();
    let value = |k: &str| vars.iter().find(|v| v.name == k).map(|v| v.value.clone());
    let wx = value("wx").unwrap_or_else(|| "cwifi=w.44656d6f.44656d6f".into());
    let wz = value("wz").unwrap_or_else(|| "ctz=Europe/Moscow".into());
    let words = |t: &str, k: &str| -> Vec<String> {
        env::get(t, k).unwrap_or("").split_whitespace().map(str::to_owned).collect()
    };
    let kr = value("kr").context("в плане нет kr")?;
    let wa = value("wa").context("в плане нет wa")?;
    let wb = value("wb").context("в плане нет wb")?;

    env::set_var(s, "kr", &kr)?;
    env::set_var(s, "cw", "1")?;
    env::set_var(s, "wa", &wa)?;
    env::set_var(s, "wb", &wb)?;
    env::set_chunked(s, "wx", &wx)?;
    env::set_var(s, "wz", &wz)?;
    // репетиция: та же цепочка, что сохранит прошивка, но без saveenv
    env::set_var(s, "wc", "setenv wx;setenv wz;setenv cw 0")?;
    let text = env::capture(s)?;
    let before = words(&text, "bootargs");
    ensure!(
        value("wx").is_none() || env::get(&text, "wx") == Some(wx.as_str()),
        "репетиция: wx в окружении не совпало"
    );

    // 1. шаг целиком, пока есть ответы: bootargs += cwifi=… ctz=…, ответы стёрты, cw=0
    env::ub(s, "run kr").context("run kr")?;
    let text = env::capture(s)?;
    let mut expected = before.clone();
    expected.extend(wx.split_whitespace().map(str::to_owned));
    expected.extend(wz.split_whitespace().map(str::to_owned));
    ensure!(
        words(&text, "bootargs") == expected,
        "репетиция: после «run kr» bootargs не такой, как ожидалось: {:?}",
        env::get(&text, "bootargs")
    );
    ensure!(
        env::get(&text, "wx").is_none() && env::get(&text, "wz").is_none(),
        "репетиция: после «run kr» ответы не стёрлись из окружения"
    );
    ensure!(env::get(&text, "cw") == Some("0"), "репетиция: после «run kr» cw={:?}", env::get(&text, "cw"));
    log::info!("репетиция: «run kr» при cw=1 — ответы дописаны в bootargs и стёрты из окружения, cw=0");

    // 2. шаг без ответов: ничего не происходит
    let after = words(&text, "bootargs");
    env::ub(s, "run kr").context("run kr (cw=0)")?;
    let text = env::capture(s)?;
    ensure!(
        words(&text, "bootargs") == after && env::get(&text, "cw") == Some("0"),
        "репетиция: при cw=0 шаг что-то изменил"
    );
    log::info!("репетиция: «run kr» при cw=0 — ничего не меняет");
    Ok(())
}

/// Diagnostic: read a raw NAND range into a file, block by erase block, and never stop on
/// a rejected command — the blocks that could not be read are recorded as 0x00-filled
/// and listed. Nothing is written to the flash. For the owner's analysis of a partition
/// with bad blocks (the stock `data` has two: the read-back comparison of
/// [`verify_exact`] does not skip them).
pub fn nand_dump<T: Transport>(
    s: &mut AmlogicSession<T>,
    off: u32,
    len: u32,
    blk: u32,
    out: &std::path::Path,
) -> Result<Vec<u32>> {
    use std::io::Write;
    let mut f = std::fs::File::create(out).with_context(|| format!("создание {}", out.display()))?;
    let mut unreadable = Vec::new();
    let mut done = 0u32;
    while done < len {
        let n = blk.min(len - done);
        let at = off + done;
        s.identify().context("identify-keepalive")?;
        let mut buf: Vec<u8> = vec![0u8; n as usize];
        let mut ok = true;
        let r = s
            .read_nand_range(at, n, false, &mut buf.as_mut_slice(), &|_| {})
            .with_context(|| format!("чтение {at:#x}+{n:#x}"));
        match r {
            Ok(got) if got == n as usize => {}
            other => {
                log::warn!("блок {at:#x}+{n:#x} не прочитан: {other:?}");
                for b in buf.iter_mut() { *b = 0; }
                ok = false;
            }
        }
        f.write_all(&buf)?;
        if !ok {
            unreadable.push(at);
        }
        done += n;
    }
    f.flush()?;
    log::info!(
        "прочитано {:#x}..{:#x} → {}; нечитаемых блоков: {}",
        off,
        off + len,
        out.display(),
        unreadable.len()
    );
    Ok(unreadable)
}

/// The stock boot command of fw 44.90.
pub const STOCK_BOOTCMD: &str = "run storeboot";

/// Back to the stock boot: bootcmd restored, the Alpine and kit variables
/// and bootdelay (absent in stock) removed, saved and read back.
pub fn stock_env<T: Transport>(s: &mut AmlogicSession<T>) -> Result<()> {
    env::set_var(s, "bootcmd", STOCK_BOOTCMD)?;
    for v in ALPINE_VARS.into_iter().chain(plan::KIT_VARS) {
        env::del_var(s, v);
    }
    env::del_var(s, "bootdelay");
    env::ub(s, "saveenv").context("saveenv")?;
    let text = env::capture(s)?;
    ensure!(
        env::get(&text, "bootcmd") == Some(STOCK_BOOTCMD),
        "bootcmd не вернулся: {:?}",
        env::get(&text, "bootcmd")
    );
    let left: Vec<&str> = ALPINE_VARS
        .into_iter()
        .chain(plan::KIT_VARS)
        .filter(|v| env::get(&text, v).is_some())
        .collect();
    ensure!(left.is_empty(), "не удалились переменные: {}", left.join(", "));
    log::info!("окружение стока восстановлено и сверено (bootcmd={STOCK_BOOTCMD})");
    Ok(())
}

/// One partition image of the stock backup.
pub struct StockImage<'a> {
    pub part: &'a str,
    pub image: &'a [u8],
}

/// Lay the partition images down, the vendor way: per partition — the
/// FULL physical erase (the erase arithmetic is physical, the write one
/// is logical: after the write every physical block is either the image
/// or clean 0xFF), the image in 1 MiB chunks at logical offsets, a
/// read-back.
pub fn write_partitions<T: Transport>(
    s: &mut AmlogicSession<T>,
    images: &[StockImage<'_>],
    verify: bool,
) -> Result<()> {
    for img in images {
        let (_, off, physical) = amlogic::partition(img.part)
            .ok_or_else(|| anyhow::anyhow!("в карте разделов нет {}", img.part))?;
        ensure!(
            img.image.len().is_multiple_of(plan::PAGE) && img.image.len() <= physical as usize,
            "{}: размер образа {:#x} не подходит к разделу {:#x}",
            img.part,
            img.image.len(),
            physical
        );
        log::info!(
            "{} → {:#x}: {}, стираю весь раздел {:#x}",
            img.part,
            off,
            plan::humansize(img.image.len()),
            physical
        );
        erase(s, &[(off, physical)])?;
        let r = Region {
            name: img.part,
            image: img.image,
            off,
            ram: amlogic::RAM_SCRATCH,
        };
        write_image(s, &r)?;
        if verify {
            // a UBI image (the stock `data`) is laid out around bad blocks: compare
            // by UBI block, not by offset
            if is_ubi_image(img.image) {
                verify_ubi(s, &r, plan::ERASE_BLOCK, physical)?;
            } else {
                verify_exact(s, &r)?;
            }
        }
    }
    Ok(())
}

/// Whether a partition image starts with a UBI erase-counter header.
fn is_ubi_image(image: &[u8]) -> bool {
    image.len() >= crate::ubi::PEB_SIZE as usize * 2
        && crate::ubi::parse_dump(image).is_ok()
}

/// The stock rollback: the five stock partitions from the backup, then
/// the stock boot command.
pub fn restore_stock<T: Transport>(
    s: &mut AmlogicSession<T>,
    images: &[StockImage<'_>],
    verify: bool,
) -> Result<()> {
    write_partitions(s, images, verify)?;
    stock_env(s)
}

/// The rehearsal before the first destructive erase: the INACTIVE slot
/// B (`boot_b`, `system_b`) is rewritten with its own contents from the
/// backup and read back. It exercises the whole write path — erase,
/// chunked write, ECC read-back — on partitions the running stock does
/// not boot from (fw 44.90 runs slot A): a broken path is caught before
/// anything vital is gone, and the worst case is an inactive slot that
/// `restore-stock` rewrites later.
pub const REHEARSAL_PARTS: [&str; 2] = ["boot_b", "system_b"];

pub fn rehearse<T: Transport>(s: &mut AmlogicSession<T>, images: &[StockImage<'_>]) -> Result<()> {
    ensure!(
        images.iter().map(|i| i.part).eq(REHEARSAL_PARTS),
        "репетиция пишет только неактивный слот: boot_b, system_b"
    );
    log::info!("РЕПЕТИЦИЯ записи: перезаписываю неактивный слот B его же содержимым");
    write_partitions(s, images, true)?;
    log::info!("репетиция пройдена: путь записи (erase → nand write → чтение) сверен на месте");
    Ok(())
}

/// What survives a session death: a rehearsal that has passed once
/// stays proven (the write path does not depend on the session).
#[derive(Default)]
pub struct FlashState {
    pub rehearsed: bool,
}

/// The whole flashing session in order: the DRAM round trip, the
/// (optional, once) rehearsal on the inactive slot, the
/// erase/write/verify, then the boot environment. One function, so the
/// order cannot be shortcut by the caller.
pub fn flash_session<T: Transport>(
    s: &mut AmlogicSession<T>,
    plan: &Plan,
    rehearsal: Option<&[StockImage<'_>]>,
    verify: bool,
    with_ramtest: bool,
    st: &mut FlashState,
) -> Result<()> {
    if with_ramtest {
        ramtest(s, NAND_WRITE_CHUNK)?;
    }
    if let (Some(images), false) = (rehearsal, st.rehearsed) {
        rehearse(s, images)?;
        st.rehearsed = true;
    }
    flash_flash(s, plan, verify)?;
    flash_env(s, plan)
}

/// A round trip through DRAM only (flash untouched): `download mem` a
/// known pattern, read it back with `upload mem`, compare. Proves the
/// media download flow of this session reaches DRAM intact.
pub fn ramtest<T: Transport>(s: &mut AmlogicSession<T>, size: usize) -> Result<()> {
    ensure!(size > 0 && size <= 0x80_0000, "размер теста 1..=0x800000");
    let armed = s.tpl_cmd(&format!(
        "download mem {:#x} normal {size:#x}",
        amlogic::RAM_SCRATCH
    ))?;
    log::info!("download mem {size:#x}: {armed}");
    // no all-zero runs: zeroed memory must not pass as written
    let data: Vec<u8> = (0..size).map(|i| ((i % 251) + 1) as u8).collect();
    s.write_media_all(&data)
        .context("media-поток не принят")?;
    let st = s.bulk_cmd("download get_status")?;
    log::info!("download get_status: {st}");
    let back = s
        .upload_read(amlogic::RAM_SCRATCH, size)
        .context("обратное чтение из DRAM")?;
    let diff = back.iter().zip(&data).filter(|(a, b)| a != b).count();
    ensure!(
        diff == 0 && back.len() == size,
        "сверка НЕ сошлась: {diff} байт отличаются, прочитано {:#x} из {size:#x}",
        back.len()
    );
    log::info!("RAM-тест {size:#x}: сверка сошлась, все байты на месте");
    Ok(())
}


#[cfg(test)]
mod tests {
    use super::*;
    use amlogic::req;
    use amlogic::{MockTransport, Step};

    const EP_IN: u8 = 0x81;
    const EP_OUT: u8 = 0x02;
    const STAGE: usize = 8 << 20;

    fn command(text: &str) -> Vec<u8> {
        let mut payload = vec![0u8; 64];
        payload[..text.len()].copy_from_slice(text.as_bytes());
        payload
    }

    fn ok64() -> Vec<u8> {
        let mut r = vec![0u8; 64];
        r[..7].copy_from_slice(b"success");
        r
    }

    fn ok() -> Step {
        Step::BulkIn(b"success\0".to_vec())
    }

    fn identify() -> Step {
        Step::ControlIn(req::IDENTIFY_HOST, 0, 0, vec![0, 7, 0, 16])
    }

    fn bulkcmd(text: &str) -> Vec<Step> {
        vec![Step::ControlOut(req::BULKCMD, 0, 2, command(text)), ok()]
    }

    fn media_head(len: usize, seq: u32, sum: u32) -> Vec<u8> {
        let mut head = vec![0u8; 0x20];
        head[0..4].copy_from_slice(&0u32.to_le_bytes());
        head[4..8].copy_from_slice(&(len as u32).to_le_bytes());
        head[8..12].copy_from_slice(&seq.to_le_bytes());
        head[12..16].copy_from_slice(&sum.to_le_bytes());
        head[16..18].copy_from_slice(&0x00efu16.to_le_bytes());
        head[18..20].copy_from_slice(&0x0100u16.to_le_bytes());
        head
    }

    /// The wire steps of one `write_nand_chunk` (see store.rs tests):
    /// media packets of 64 KiB, the last one may be short.
    fn chunk_steps(image: &[u8], ram: u32, off: u32, total: usize) -> Vec<Step> {
        let mut steps = vec![
            identify(),
            Step::ControlOut(
                req::TPL_CMD,
                0,
                1,
                command(&format!("download mem {ram:#x} normal {total:#x}")),
            ),
            Step::ControlIn(req::TPL_STAT, 0, 0, ok64()),
        ];
        for (seq, part) in image.chunks(amlogic::MEDIA_CHUNK).enumerate() {
            steps.push(Step::ControlOut(
                req::WRITE_MEDIA,
                1,
                0xffff,
                media_head(part.len(), seq as u32, amlogic::add_sum(part)),
            ));
            steps.push(Step::BulkOut(part.to_vec()));
            steps.push(Step::BulkIn(b"OK!!\0".to_vec()));
        }
        steps.push(Step::ControlOut(
            req::BULKCMD,
            0,
            2,
            command("download get_status"),
        ));
        steps.push(ok());
        steps.extend(bulkcmd(&format!(
            "echo; nand write {ram:#x} {off:#x} {total:#x}"
        )));
        steps
    }

    /// The wire steps of an upload stream carrying `data`: device-paced
    /// bursts of at most UPLOAD_SLOT (64 KiB), each announced by a
    /// 16-byte EP0 head.
    fn upload_steps(data: &[u8]) -> Vec<Step> {
        let mut steps = Vec::new();
        for burst in data.chunks(amlogic::UPLOAD_SLOT) {
            let mut head = [0u8; 16];
            head[4..8].copy_from_slice(&(burst.len() as u32).to_le_bytes());
            steps.push(Step::ControlIn(
                req::READ_MEDIA,
                0x1000,
                burst.len().div_ceil(0x1000) as u16,
                head.to_vec(),
            ));
            steps.push(Step::BulkIn(burst.to_vec()));
        }
        steps
    }

    /// The wire steps of one read stage of `read_nand_range` that
    /// returns `data` from NAND offset `off`.
    fn read_stage_steps(off: u32, data: &[u8]) -> Vec<Step> {
        let mut steps = vec![identify()];
        steps.extend(bulkcmd(&format!(
            "echo; mw.b {:#x} 0xa5 {:#x}",
            amlogic::RAM_SCRATCH,
            data.len()
        )));
        steps.extend(bulkcmd(&format!(
            "echo; nand read {:#x} {off:#x} {:#x}",
            amlogic::RAM_SCRATCH,
            data.len()
        )));
        steps.extend(bulkcmd(&format!(
            "upload mem {:#x} normal {:#x}",
            amlogic::RAM_SCRATCH,
            data.len()
        )));
        steps.extend(upload_steps(data));
        steps
    }

    /// The wire steps of a whole-range scan reading `fill` everywhere.
    fn scan_steps(off: u32, len: u32, fill: u8) -> Vec<Step> {
        let mut steps = Vec::new();
        let mut done = 0u32;
        while done < len {
            let n = (len - done).min(STAGE as u32);
            steps.extend(read_stage_steps(off + done, &vec![fill; n as usize]));
            done += n;
        }
        steps
    }

    /// The wire steps of `env::capture` returning `text` (NUL-padded to ENV_SIZE).
    fn env_capture_steps(text: &str) -> Vec<Step> {
        let mut data = vec![0u8; amlogic::ENV_SIZE];
        data[..text.len()].copy_from_slice(text.as_bytes());
        let mut steps = Vec::new();
        steps.extend(bulkcmd(&format!(
            "echo; mw.b {:#x} 0 {:#x}",
            amlogic::ENV_ADDR,
            amlogic::ENV_SIZE
        )));
        steps.extend(bulkcmd(&format!(
            "echo; env export -t {:#x}",
            amlogic::ENV_ADDR
        )));
        steps.extend(bulkcmd(&format!(
            "upload mem {:#x} normal {:#x}",
            amlogic::ENV_ADDR,
            amlogic::ENV_SIZE
        )));
        steps.extend(upload_steps(&data));
        steps
    }

    fn tiny_plan() -> Plan {
        Plan {
            kernel: vec![0x11; 2 * plan::PAGE],
            kread: plan::ERASE_BLOCK as u32,
            dtb: vec![0x22; plan::PAGE],
            dread: plan::ERASE_BLOCK as u32,
            ubi: Some(vec![0x33; 3 * plan::PAGE]),
            bootargs: "ubi.mtd=ubi root=ubi0:rootfs rootfstype=ubifs rootwait rw".into(),
            bootdelay: 0,
            provision: plan::Provision::default(),
        }
    }

    /// Erase commands + the image writes, no read-back.
    fn write_steps(p: &Plan) -> Vec<Step> {
        let mut steps = Vec::new();
        for (off, len) in p.erase_ranges() {
            steps.push(identify());
            steps.extend(bulkcmd(&format!("echo; nand erase {off:#x} {len:#x}")));
        }
        for r in p.regions() {
            steps.extend(chunk_steps(r.image, r.ram, r.off, r.image.len()));
        }
        steps
    }

    /// Read-back of the images, exact.
    fn image_readback_steps(p: &Plan) -> Vec<Step> {
        let mut steps = Vec::new();
        for r in p.regions() {
            steps.extend(read_stage_steps(r.off, r.image));
        }
        steps
    }

    /// Drive the scenario: on success the function must have consumed
    /// every step; its result is passed through.
    fn run(
        steps: Vec<Step>,
        f: impl FnOnce(&mut AmlogicSession<MockTransport>) -> Result<()>,
    ) -> Result<()> {
        let mut s = AmlogicSession::new(MockTransport::new(steps), EP_IN, EP_OUT);
        let r = f(&mut s);
        let used = s.transport().pos;
        let total = s.transport().steps.len();
        if r.is_ok() {
            assert_eq!(used, total, "scenario not fully consumed: {used} of {total}");
        }
        r
    }

    #[test]
    fn ranges_split_without_gaps_or_overlaps() {
        let v = split_range(plan::KERNEL_OFF, plan::FLASH_END);
        assert_eq!(v.first(), Some(&(plan::KERNEL_OFF, ERASE_CHUNK)));
        assert_eq!(v.last(), Some(&(0xd20_0000u32, 0x2e0_0000u32)));
        assert_eq!(v.iter().map(|(_, l)| l).sum::<u32>(), plan::FLASH_END - plan::KERNEL_OFF);
        assert!(v.windows(2).all(|w| w[0].0 + w[0].1 == w[1].0));
        assert_eq!(split_range(10, 10), Vec::<(u32, u32)>::new());
        assert_eq!(split_range(0, 5), vec![(0, 5)]);
    }

    #[test]
    fn flash_sends_the_flasher_sequence() {
        let p = tiny_plan();
        // the whole room from the kernel to the end of the flash
        assert_eq!(
            p.erase_ranges().iter().map(|(_, l)| l).sum::<u32>(),
            plan::FLASH_END - plan::KERNEL_OFF
        );
        // the leftover room the verify scans
        let ubi_len = p.ubi.as_ref().unwrap().len() as u32;
        assert_eq!(
            p.blank_ranges(),
            vec![
                (
                    plan::KERNEL_OFF + p.kernel.len() as u32,
                    plan::DTB_OFF - plan::KERNEL_OFF - p.kernel.len() as u32
                ),
                (
                    plan::DTB_OFF + p.dtb.len() as u32,
                    plan::UBI_OFF - plan::DTB_OFF - p.dtb.len() as u32
                ),
                (
                    plan::UBI_OFF + ubi_len,
                    plan::FLASH_END - plan::UBI_OFF - ubi_len
                ),
            ]
        );
        run(write_steps(&p), |s| flash_flash(s, &p, false)).unwrap();
    }

    /// The kernel + dtb variant (no rootfs image): the erase stops at
    /// UBI_OFF and the whole verification — the images, then the erased
    /// room — passes end to end.
    #[test]
    fn kernel_only_flash_verifies_end_to_end() {
        let mut p = tiny_plan();
        p.ubi = None;
        assert_eq!(p.erase_end(), plan::UBI_OFF);
        assert_eq!(p.erase_ranges().len(), 1);
        let mut steps = write_steps(&p);
        steps.extend(image_readback_steps(&p));
        for (off, len) in p.blank_ranges() {
            assert!(off + len <= plan::UBI_OFF, "nothing past UBI_OFF is erased");
            steps.extend(scan_steps(off, len, 0xff));
        }
        run(steps, |s| flash_flash(s, &p, true)).unwrap();
    }

    #[test]
    fn verify_rejects_a_corrupted_image() {
        let p = tiny_plan();
        let regions = p.regions();
        let r = &regions[1];
        let mut data = r.image.to_vec();
        // one flipped byte inside the dtb
        data[5] ^= 0x01;
        let steps = read_stage_steps(plan::DTB_OFF, &data);
        let err = run(steps, |s| verify_exact(s, r)).unwrap_err().to_string();
        assert!(err.contains("dtb") && err.contains("1 байт"), "{err}");
        assert!(err.contains(&format!("{:#x}", plan::DTB_OFF as usize + 5)), "{err}");
    }

    #[test]
    fn verify_rejects_a_short_read() {
        let mut p = tiny_plan();
        // an image of three upload bursts, the stream dies after two
        p.kernel = vec![0x11; 3 * amlogic::UPLOAD_SLOT];
        let regions = p.regions();
        let r = &regions[0];
        let mut steps = vec![identify()];
        steps.extend(bulkcmd(&format!(
            "echo; mw.b {:#x} 0xa5 {:#x}",
            amlogic::RAM_SCRATCH,
            r.image.len()
        )));
        steps.extend(bulkcmd(&format!(
            "echo; nand read {:#x} {:#x} {:#x}",
            amlogic::RAM_SCRATCH,
            r.off,
            r.image.len()
        )));
        steps.extend(bulkcmd(&format!(
            "upload mem {:#x} normal {:#x}",
            amlogic::RAM_SCRATCH,
            r.image.len()
        )));
        steps.extend(upload_steps(&r.image[..2 * amlogic::UPLOAD_SLOT]));
        // the next head announces nothing: the stream ended early
        let zero_head = [0u8; 16];
        steps.push(Step::ControlIn(req::READ_MEDIA, 0x1000, 0x10, zero_head.to_vec()));
        let err = run(steps, |s| verify_exact(s, r)).unwrap_err().to_string();
        assert!(err.contains("прочитано"), "{err}");
    }

    #[test]
    fn verify_rejects_stale_bytes_beyond_the_images() {
        let p = tiny_plan();
        let (off, _) = p.blank_ranges()[2].clone();
        let mut data = vec![0xffu8; STAGE];
        data[0x1234] = 0x00;
        data[0x1234 + amlogic::UPLOAD_SLOT] = 0x7e;
        let steps = read_stage_steps(off, &data);
        let mut s = AmlogicSession::new(MockTransport::new(steps), EP_IN, EP_OUT);
        let blank = scan_blank(&mut s, off, 16 << 20).unwrap();
        // the scan stopped in the first stage: nothing counts as blank
        assert_eq!(blank.read, 0);
        assert_eq!(blank.non_ff, 2);
        assert_eq!(blank.first_non_ff, Some(off + 0x1234));
        assert_eq!(s.transport().pos, s.transport().steps.len());
    }

    #[test]
    fn verify_flash_refuses_the_stale_tail() {
        let p = tiny_plan();
        let (ko, klen) = p.blank_ranges()[0].clone();
        let (d_off, d_len) = p.blank_ranges()[1].clone();
        let (u_off, _) = p.blank_ranges()[2].clone();
        // the images read back fine, the erased kernel and dtb rooms
        // are blank, then the rootfs tail shows a stale byte
        let mut steps = image_readback_steps(&p);
        steps.extend(scan_steps(ko, klen, 0xff));
        steps.extend(scan_steps(d_off, d_len, 0xff));
        let mut stale = vec![0xffu8; STAGE];
        stale[7] = 0x5a;
        steps.extend(read_stage_steps(u_off, &stale));
        let err = run(steps, |s| verify_flash(s, &p)).unwrap_err().to_string();
        assert!(
            err.contains("нестёртых байт") && err.contains(&format!("{:#x}", u_off + 7)),
            "{err}"
        );
    }

    /// A blank range whose read fails at once (erased pages do not
    /// always read back): the scan reports zero bytes and is not an
    /// error — the images are what the verdict is about.
    #[test]
    fn a_failed_blank_read_is_only_a_warning() {
        let off = plan::UBI_OFF;
        let mut steps = vec![identify()];
        steps.extend(bulkcmd(&format!(
            "echo; mw.b {:#x} 0xa5 {:#x}",
            amlogic::RAM_SCRATCH,
            STAGE
        )));
        steps.push(Step::ControlOut(
            req::BULKCMD,
            0,
            2,
            command(&format!(
                "echo; nand read {:#x} {off:#x} {STAGE:#x}",
                amlogic::RAM_SCRATCH
            )),
        ));
        // the device answers "failed:" ...
        steps.push(Step::BulkIn(b"failed:\0".to_vec()));
        steps.extend(bulkcmd(&format!(
            "upload mem {:#x} normal {STAGE:#x}",
            amlogic::RAM_SCRATCH
        )));
        // ... and the staging buffer is still the untouched sentinel
        steps.extend(upload_steps(&vec![0xa5u8; STAGE]));
        let mut s = AmlogicSession::new(MockTransport::new(steps), EP_IN, EP_OUT);
        let blank = scan_blank(&mut s, off, 16 << 20).unwrap();
        assert_eq!(blank.read, 0);
        assert_eq!(blank.non_ff, 0);
    }

    #[test]
    fn env_stage_sets_saves_and_checks() {
        let p = tiny_plan();
        let (steps, _) = env_steps(&p);
        run(steps, |s| flash_env(s, &p)).unwrap();
    }

    #[test]
    fn env_stage_refuses_an_unsaved_environment() {
        let p = tiny_plan();
        let (steps, _) = env_steps(&p);
        // the last read-back shows the stock boot command instead
        let mut steps = steps;
        let cut = steps.len() - env_capture_steps("").len();
        steps.truncate(cut);
        let text = "bootcmd=run storeboot\n".to_string();
        steps.extend(env_capture_steps(&text));
        let err = run(steps, |s| flash_env(s, &p)).unwrap_err().to_string();
        assert!(err.contains("bootcmd") && err.contains("ba"), "{err}");
    }

    #[test]
    fn stock_env_restores_bootcmd_and_drops_alpine_vars() {
        let mut steps = stock_env_steps();
        steps.extend(bulkcmd("echo; saveenv"));
        steps.extend(env_capture_steps("bootcmd=run storeboot\npreboot=x\n"));
        run(steps, |s| stock_env(s)).unwrap();
        assert_eq!(STOCK_BOOTCMD, "run storeboot");
    }

    #[test]
    fn stock_env_refuses_a_leftover_alpine_variable() {
        let mut steps = stock_env_steps();
        steps.extend(bulkcmd("echo; saveenv"));
        // the read-back still lists `kd` and the Wi-Fi answer
        let text = format!(
            "bootcmd=run storeboot\nkd=booti 0x1080000 - 0x1000000\nwx=cwifi=w.6e6574.70617373776f7264\n"
        );
        steps.extend(env_capture_steps(&text));
        let err = run(steps, |s| stock_env(s)).unwrap_err().to_string();
        assert!(err.contains("kd") && err.contains("wx"), "{err}");
    }

    #[test]
    fn env_dry_run_rehearses_the_step_in_ram_only() {
        let p = tiny_plan();
        let wx = "cwifi=w.44656d6f.44656d6f";
        let wz = "ctz=Europe/Moscow";
        let mut steps = Vec::new();
        for (k, v) in [
            ("kr", "if test ${cw} = 1; then run wa wb wc; fi"),
            ("cw", "1"),
            ("wa", "setenv bootargs ${bootargs} ${wx}"),
            ("wb", "setenv bootargs ${bootargs} ${wz}"),
        ] {
            steps.extend(bulkcmd(&format!("echo; setenv {k} '{v}'")));
        }
        steps.extend(bulkcmd(&format!("echo; setenv wx {wx}")));
        steps.extend(bulkcmd(&format!("echo; setenv wz '{wz}'")));
        steps.extend(bulkcmd("echo; setenv wc 'setenv wx;setenv wz;setenv cw 0'"));
        steps.extend(env_capture_steps(&format!("bootargs=ubi.mtd=ubi\ncw=1\nwx={wx}\nwz={wz}\n")));
        steps.extend(bulkcmd("echo; run kr"));
        steps.extend(env_capture_steps("bootargs=ubi.mtd=ubi cwifi=w.44656d6f.44656d6f ctz=Europe/Moscow\ncw=0\n"));
        steps.extend(bulkcmd("echo; run kr"));
        steps.extend(env_capture_steps("bootargs=ubi.mtd=ubi cwifi=w.44656d6f.44656d6f ctz=Europe/Moscow\ncw=0\n"));
        run(steps, |s| env_dry_run(s, &p)).unwrap();
        // сценарий выше не содержит saveenv — репетиция ничего не сохраняет. А если бы
        // оболочка не поняла «if», bootargs остался бы прежним — и сверка это ловит:
        let mut steps = Vec::new();
        for (k, v) in [
            ("kr", "if test ${cw} = 1; then run wa wb wc; fi"),
            ("cw", "1"),
            ("wa", "setenv bootargs ${bootargs} ${wx}"),
            ("wb", "setenv bootargs ${bootargs} ${wz}"),
        ] {
            steps.extend(bulkcmd(&format!("echo; setenv {k} '{v}'")));
        }
        steps.extend(bulkcmd(&format!("echo; setenv wx {wx}")));
        steps.extend(bulkcmd(&format!("echo; setenv wz '{wz}'")));
        steps.extend(bulkcmd("echo; setenv wc 'setenv wx;setenv wz;setenv cw 0'"));
        steps.extend(env_capture_steps("bootargs=ubi.mtd=ubi\ncw=1\nwx=x\nwz=y\n"));
        steps.extend(bulkcmd("echo; run kr"));
        // the shell ignored the step: nothing changed
        steps.extend(env_capture_steps("bootargs=ubi.mtd=ubi\ncw=1\nwx=x\nwz=y\n"));
        let err = run(steps, |s| env_dry_run(s, &p)).err().unwrap().to_string();
        assert!(err.contains("bootargs"), "{err}");
    }

    /// The steps `verify_ubi` consumes: it identifies itself, then reads each erase block
    /// through the crate's stage (mw.b sentinel, nand read, upload, bursts).
    fn ubi_readback_steps(off: u32, flash: &[u8]) -> Vec<Step> {
        let mut steps = Vec::new();
        for (i, b) in flash.chunks(plan::ERASE_BLOCK).enumerate() {
            steps.extend(read_stage_steps(off + (i * plan::ERASE_BLOCK) as u32, b));
        }
        steps
    }

    /// A UBI image whose second data block could not be written at its offset:
    /// the bootloader skipped a bad block, so LEB 1 sits one erase block further.
    /// The exact-by-offset comparison fails; the block comparison must pass.
    #[test]
    fn ubi_verification_follows_bad_block_skips() {
        use ubifs::ubi::{UBI_VID_DYNAMIC, UBI_VID_STATIC, VidHeader};
        let peb = |vol: u32, lnum: u32, fill: u8, vt: u8| {
            let mut b = vec![0xffu8; plan::ERASE_BLOCK];
            let ec = ubifs::ubi::EcHeader { ec: 1, vid_hdr_offset: 2048, data_offset: 4096, image_seq: 7 };
            b[..64].copy_from_slice(&ec.to_bytes());
            let vh = VidHeader { vol_type: vt, copy_flag: 0, compat: 0, vol_id: vol, lnum, data_size: 0, used_ebs: 0, data_pad: 0, data_crc: 0 };
            b[2048..2048 + 64].copy_from_slice(&vh.to_bytes());
            b[4096..].fill(fill);
            b
        };
        let table = peb(0x7fff_efff, 0, 0x00, UBI_VID_STATIC);
        // image: table, LEB0 (0xAA), LEB1 (0xBB), LEB2 (0xCC)
        let image: Vec<u8> = [table.clone(), peb(0, 0, 0xAA, UBI_VID_DYNAMIC), peb(0, 1, 0xBB, UBI_VID_DYNAMIC), peb(0, 2, 0xCC, UBI_VID_DYNAMIC)].concat();
        // on flash: LEB1 is one block further (a bad block was skipped there)
        let erased = vec![0xffu8; plan::ERASE_BLOCK];
        let flash: Vec<u8> = [table, peb(0, 0, 0xAA, UBI_VID_DYNAMIC), erased.clone(), peb(0, 1, 0xBB, UBI_VID_DYNAMIC), peb(0, 2, 0xCC, UBI_VID_DYNAMIC)].concat();
        assert_ne!(image, flash[..image.len()]);
        assert!(is_ubi_image(&image));

        // the partition is physically one block longer than the image (a bad block was skipped)
        let physical = 5 * plan::ERASE_BLOCK as u32;
        let off = 0x0b20_0000u32;

        // the exact comparison of the shifted flash notices the shift
        let mut sink = Compare { expected: &image, pos: 0, bad: 0, first_bad: None };
        sink.write_all(&flash[..image.len()]).unwrap();
        assert!(sink.first_bad.is_some(), "exact comparison should notice the shift");

        // …while the block comparison passes
        run(ubi_readback_steps(off, &flash), |s| {
            verify_ubi(s, &Region { name: "data", image: &image, off, ram: amlogic::RAM_SCRATCH }, plan::ERASE_BLOCK, physical)
        })
        .unwrap();

        // a missing block (LEB 1 never arrived) is caught
        let broken: Vec<u8> = [peb(0x7fff_efff, 0, 0x00, UBI_VID_STATIC), peb(0, 0, 0xAA, UBI_VID_DYNAMIC), erased.clone(), peb(0, 2, 0xCC, UBI_VID_DYNAMIC), erased.clone()].concat();
        let err = run(ubi_readback_steps(off, &broken), |s| {
            verify_ubi(s, &Region { name: "data", image: &image, off, ram: amlogic::RAM_SCRATCH }, plan::ERASE_BLOCK, physical)
        })
        .err()
        .unwrap()
        .to_string();
        assert!(err.contains("LEB 1"), "{err}");

        // a corrupted block is caught too
        let mut corrupted = flash.clone();
        corrupted[3 * plan::ERASE_BLOCK + 4096 + 100] ^= 0x01;
        let err = run(ubi_readback_steps(off, &corrupted), |s| {
            verify_ubi(s, &Region { name: "data", image: &image, off, ram: amlogic::RAM_SCRATCH }, plan::ERASE_BLOCK, physical)
        })
        .err()
        .unwrap()
        .to_string();
        assert!(err.contains("отличается"), "{err}");
    }

    /// `verify_ubi` on the REAL stock `data` image with its two factory bad blocks. The
    /// image is secret (account tokens) and never enters the repository: the test reads
    /// it from CAPSULA_TEST_DATA_IMAGE and builds the on-flash layout itself (bad blocks
    /// at physical positions 120 and 121 — as on the owner's board, 2027-01-01). Without
    /// the variable the test is skipped.
    #[test]
    fn verify_ubi_passes_on_the_real_stock_data_image() {
        let Ok(p) = std::env::var("CAPSULA_TEST_DATA_IMAGE") else {
            eprintln!("пропущен: нет CAPSULA_TEST_DATA_IMAGE");
            return;
        };
        let img = std::fs::read(std::path::PathBuf::from(p)).unwrap();
        assert!(is_ubi_image(&img));
        let blk = plan::ERASE_BLOCK;
        let n = img.len() / blk;
        let bad = [120usize, 121usize];
        let erased = vec![0xffu8; blk];
        let mut flash: Vec<u8> = Vec::with_capacity((n + bad.len()) * blk);
        let mut li = 0usize;
        for pi in 0..n + bad.len() {
            if bad.contains(&pi) {
                flash.extend_from_slice(&erased);
            } else {
                flash.extend_from_slice(&img[li * blk..(li + 1) * blk]);
                li += 1;
            }
        }
        assert_eq!(li, n);
        // what restore-stock hit: the exact-by-offset comparison of this layout fails
        let mut sink = Compare { expected: &img, pos: 0, bad: 0, first_bad: None };
        sink.write_all(&flash[..img.len()]).unwrap();
        assert!(sink.first_bad.is_some());

        let off = 0x0b20_0000u32;
        let steps = ubi_readback_steps(off, &flash);
        let total = steps.len();
        let mut s = AmlogicSession::new(MockTransport::new(steps), EP_IN, EP_OUT);
        verify_ubi(
            &mut s,
            &Region { name: "data", image: &img, off, ram: amlogic::RAM_SCRATCH },
            blk,
            flash.len() as u32,
        )
        .unwrap();
        assert_eq!(s.transport().pos, total);
    }

    #[test]
    fn the_wi_fi_answer_goes_out_in_fitting_pieces_and_is_checked_by_read_back() {
        let mut p = tiny_plan();
        // «passwordpassword1» in hex is 34 signs: with the SSID the answer is 49 signs —
        // one piece too long for a single bulkcmd
        p.provision = plan::Provision {
            wifi: Some((false, "net".into(), "passwordpassword1".into())),
            timezone: "Europe/Moscow".into(),
        };
        let full = "cwifi=w.6e6574.70617373776f726470617373776f726431";
        let (steps, _) = env_steps(&p);
        let texts: Vec<String> = steps
            .iter()
            .filter_map(|s| match s {
                Step::ControlOut(req::BULKCMD, _, _, payload) => {
                    Some(String::from_utf8_lossy(payload).trim_end_matches('\0').to_string())
                }
                _ => None,
            })
            .collect();
        // the answer is one word in two pieces, the second one appends without a space
        assert!(texts.contains(&"echo; setenv wx cwifi=w.6e6574.70617373776f726470617373776f7264".to_string()), "{texts:?}");
        assert!(texts.contains(&"echo; setenv wx ${wx}31".to_string()), "{texts:?}");
        assert!(texts.contains(&"echo; setenv cw '1'".to_string()), "{texts:?}");
        assert!(texts.contains(&"echo; setenv wz 'ctz=Europe/Moscow'".to_string()), "{texts:?}");
        for t in &texts {
            assert!(t.len() <= amlogic::BULKCMD_MAX, "{t:?}");
        }
        run(steps, |s| flash_env(s, &p)).unwrap();

        // a read-back without the answer is refused
        let (steps, text) = env_steps(&p);
        let cut = steps.len() - env_capture_steps("").len();
        let mut steps = steps;
        steps.truncate(cut);
        steps.extend(env_capture_steps(&text.replace(&format!("wx={full}\n"), "")));
        let err = run(steps, |s| flash_env(s, &p)).unwrap_err().to_string();
        assert!(err.contains("wx"), "{err}");
    }

    #[test]
    fn restore_stock_writes_each_partition_then_the_stock_env() {
        let a = vec![0x44; plan::PAGE];
        let b = vec![0x55; 2 * plan::PAGE];
        let images = [
            StockImage {
                part: "boot_a",
                image: &a,
            },
            StockImage {
                part: "data",
                image: &b,
            },
        ];
        let mut steps = Vec::new();
        for img in &images {
            let (_, off, physical) = amlogic::partition(img.part).unwrap();
            steps.push(identify());
            steps.extend(bulkcmd(&format!(
                "echo; nand erase {off:#x} {physical:#x}"
            )));
            steps.extend(chunk_steps(img.image, amlogic::RAM_SCRATCH, off, img.image.len()));
            steps.extend(read_stage_steps(off, img.image));
        }
        steps.extend(stock_env_steps());
        steps.extend(bulkcmd("echo; saveenv"));
        steps.extend(env_capture_steps("bootcmd=run storeboot\n"));
        run(steps, |s| restore_stock(s, &images, true)).unwrap();
        // without verification the read-backs are not there
        let mut steps = Vec::new();
        for img in &images {
            let (_, off, physical) = amlogic::partition(img.part).unwrap();
            steps.push(identify());
            steps.extend(bulkcmd(&format!(
                "echo; nand erase {off:#x} {physical:#x}"
            )));
            steps.extend(chunk_steps(img.image, amlogic::RAM_SCRATCH, off, img.image.len()));
        }
        steps.extend(stock_env_steps());
        steps.extend(bulkcmd("echo; saveenv"));
        steps.extend(env_capture_steps("bootcmd=run storeboot\n"));
        run(steps, |s| restore_stock(s, &images, false)).unwrap();
    }

    #[test]
    fn rehearsal_rewrites_only_slot_b_and_checks_the_list() {
        let b = vec![0x77; plan::PAGE];
        let wrong = [StockImage {
            part: "boot_a",
            image: &b,
        }];
        let mut s = AmlogicSession::new(MockTransport::new(vec![]), EP_IN, EP_OUT);
        let err = rehearse(&mut s, &wrong).unwrap_err().to_string();
        assert!(err.contains("неактивный слот"), "{err}");
        assert_eq!(s.transport().pos, 0);

        let boot = vec![0x77; plan::PAGE];
        let system = vec![0x88; 2 * plan::PAGE];
        let images = [
            StockImage {
                part: "boot_b",
                image: &boot,
            },
            StockImage {
                part: "system_b",
                image: &system,
            },
        ];
        let mut steps = Vec::new();
        for img in &images {
            let (_, off, physical) = amlogic::partition(img.part).unwrap();
            steps.push(identify());
            steps.extend(bulkcmd(&format!(
                "echo; nand erase {off:#x} {physical:#x}"
            )));
            steps.extend(chunk_steps(img.image, amlogic::RAM_SCRATCH, off, img.image.len()));
            steps.extend(read_stage_steps(off, img.image));
        }
        run(steps, |s| rehearse(s, &images)).unwrap();
    }

    #[test]
    fn restore_stock_refuses_an_oversized_image() {
        let too_big = vec![0x44; amlogic::partition("misc").unwrap().2 as usize + plan::PAGE];
        let images = [StockImage {
            part: "misc",
            image: &too_big,
        }];
        let mut s = AmlogicSession::new(MockTransport::new(vec![]), EP_IN, EP_OUT);
        assert!(restore_stock(&mut s, &images, true).is_err());
        assert_eq!(s.transport().pos, 0);
    }

    /// The wire steps of the 1 MiB DRAM round trip.
    fn ramtest_steps() -> Vec<Step> {
        let size = NAND_WRITE_CHUNK;
        let data: Vec<u8> = (0..size).map(|i| ((i % 251) + 1) as u8).collect();
        let mut steps = vec![
            Step::ControlOut(
                req::TPL_CMD,
                0,
                1,
                command(&format!(
                    "download mem {:#x} normal {size:#x}",
                    amlogic::RAM_SCRATCH
                )),
            ),
            Step::ControlIn(req::TPL_STAT, 0, 0, ok64()),
        ];
        for (seq, part) in data.chunks(amlogic::MEDIA_CHUNK).enumerate() {
            steps.push(Step::ControlOut(
                req::WRITE_MEDIA,
                1,
                0xffff,
                media_head(part.len(), seq as u32, amlogic::add_sum(part)),
            ));
            steps.push(Step::BulkOut(part.to_vec()));
            steps.push(Step::BulkIn(b"OK!!\0".to_vec()));
        }
        steps.push(Step::ControlOut(
            req::BULKCMD,
            0,
            2,
            command("download get_status"),
        ));
        steps.push(ok());
        steps.extend(bulkcmd(&format!(
            "upload mem {:#x} normal {size:#x}",
            amlogic::RAM_SCRATCH
        )));
        steps.extend(upload_steps(&data));
        steps
    }

    /// ramtest → rehearsal → erase → writes → (no read-back) → the
    /// environment, in exactly this order.
    #[test]
    fn flash_session_runs_every_stage_in_order() {
        let p = tiny_plan();
        let boot = vec![0x77; plan::PAGE];
        let system = vec![0x88; 2 * plan::PAGE];
        let rehearsal = [
            StockImage {
                part: "boot_b",
                image: &boot,
            },
            StockImage {
                part: "system_b",
                image: &system,
            },
        ];
        let mut steps = ramtest_steps();
        for img in &rehearsal {
            let (_, off, physical) = amlogic::partition(img.part).unwrap();
            steps.push(identify());
            steps.extend(bulkcmd(&format!(
                "echo; nand erase {off:#x} {physical:#x}"
            )));
            steps.extend(chunk_steps(img.image, amlogic::RAM_SCRATCH, off, img.image.len()));
            steps.extend(read_stage_steps(off, img.image));
        }
        steps.extend(write_steps(&p));
        let (env, _) = env_steps(&p);
        steps.extend(env);
        let mut st = FlashState::default();
        run(steps, |s| {
            flash_session(s, &p, Some(&rehearsal), false, true, &mut st)
        })
        .unwrap();
        assert!(st.rehearsed);

        // a restart after a passed rehearsal: ramtest, no rehearsal,
        // the erase again, the environment
        let mut steps = ramtest_steps();
        steps.extend(write_steps(&p));
        let (env, _) = env_steps(&p);
        steps.extend(env);
        run(steps, |s| {
            flash_session(s, &p, Some(&rehearsal), false, true, &mut st)
        })
        .unwrap();

        // no ramtest, no rehearsal given: straight to the erase
        let mut steps = write_steps(&p);
        let (env, _) = env_steps(&p);
        steps.extend(env);
        let mut st = FlashState::default();
        run(steps, |s| flash_session(s, &p, None, false, false, &mut st)).unwrap();
        assert!(!st.rehearsed);
    }

    #[test]
    fn ramtest_round_trips_the_pattern() {
        let size = 2 * amlogic::MEDIA_CHUNK + 100;
        let data: Vec<u8> = (0..size).map(|i| ((i % 251) + 1) as u8).collect();
        let mut steps = vec![
            Step::ControlOut(
                req::TPL_CMD,
                0,
                1,
                command(&format!(
                    "download mem {:#x} normal {size:#x}",
                    amlogic::RAM_SCRATCH
                )),
            ),
            Step::ControlIn(req::TPL_STAT, 0, 0, ok64()),
        ];
        for (seq, part) in data.chunks(amlogic::MEDIA_CHUNK).enumerate() {
            steps.push(Step::ControlOut(
                req::WRITE_MEDIA,
                1,
                0xffff,
                media_head(part.len(), seq as u32, amlogic::add_sum(part)),
            ));
            steps.push(Step::BulkOut(part.to_vec()));
            steps.push(Step::BulkIn(b"OK!!\0".to_vec()));
        }
        steps.push(Step::ControlOut(
            req::BULKCMD,
            0,
            2,
            command("download get_status"),
        ));
        steps.push(ok());
        steps.extend(bulkcmd(&format!(
            "upload mem {:#x} normal {size:#x}",
            amlogic::RAM_SCRATCH
        )));
        steps.extend(upload_steps(&data));
        run(steps, |s| ramtest(s, size)).unwrap();
    }

    #[test]
    fn write_image_chunks_by_a_mib() {
        let image = vec![0x66u8; NAND_WRITE_CHUNK + plan::PAGE];
        let r = Region {
            name: "big",
            image: &image,
            off: plan::UBI_OFF,
            ram: plan::KERNEL_ADDR,
        };
        // The first arm must be exactly one chunk wide; the mock stops
        // the run right after it.
        let counting = vec![
            identify(),
            Step::ControlOut(
                req::TPL_CMD,
                0,
                1,
                command(&format!(
                    "download mem {:#x} normal {NAND_WRITE_CHUNK:#x}",
                    plan::KERNEL_ADDR
                )),
            ),
            Step::ControlIn(req::TPL_STAT, 0, 0, ok64()),
            Step::BulkError("stop after the first arm".into()),
        ];
        let mut s = AmlogicSession::new(MockTransport::new(counting), EP_IN, EP_OUT);
        assert!(write_image(&mut s, &r).is_err());
        assert_eq!(s.transport().pos, 4);

        // A whole-chunk image is one arm ...
        let aligned = Region {
            name: "aligned",
            image: &image[..NAND_WRITE_CHUNK],
            off: plan::UBI_OFF,
            ram: plan::KERNEL_ADDR,
        };
        let steps = chunk_steps(aligned.image, aligned.ram, aligned.off, aligned.image.len());
        run(steps, |s| write_image(s, &aligned)).unwrap();

        // ... and a page-misaligned image is refused before USB
        let misaligned = Region {
            name: "misaligned",
            image: &image[..NAND_WRITE_CHUNK + 1],
            off: plan::UBI_OFF,
            ram: plan::KERNEL_ADDR,
        };
        let mut s = AmlogicSession::new(MockTransport::new(vec![]), EP_IN, EP_OUT);
        assert!(write_image(&mut s, &misaligned).is_err());
        assert_eq!(s.transport().pos, 0);
    }

    /// Every setenv the environment stage sends, then saveenv and the
    /// read-back with the saved text.
    fn env_steps(p: &Plan) -> (Vec<Step>, String) {
        let mut steps = Vec::new();
        let mut text = String::from("deviceid=FEDCBA9876543210\npreboot=run bcb_cmd\n");
        for var in p.env() {
            let cmds: Vec<String> = if var.chunked {
                env::split_chunked(var.name, &var.value).unwrap()
            } else if var.long {
                env::split_long_var(var.name, &var.value).unwrap()
            } else {
                vec![format!("setenv {} '{}'", var.name, var.value)]
            };
            for c in &cmds {
                steps.extend(bulkcmd(&format!("echo; {c}")));
            }
            text.push_str(&format!("{}={}\n", var.name, var.value));
        }
        steps.extend(bulkcmd("echo; saveenv"));
        steps.extend(env_capture_steps(&text));
        (steps, text)
    }

    /// The setenv commands of the stock environment: bootcmd, every
    /// Alpine and kit variable, bootdelay.
    fn stock_env_steps() -> Vec<Step> {
        let mut steps = bulkcmd("echo; setenv bootcmd 'run storeboot'");
        for v in ALPINE_VARS.into_iter().chain(plan::KIT_VARS) {
            steps.extend(bulkcmd(&format!("echo; setenv {v}")));
        }
        steps.extend(bulkcmd("echo; setenv bootdelay"));
        steps
    }
}
