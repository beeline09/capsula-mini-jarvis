//! Стоковые звуковые библиотеки — из бэкапа ЭТОЙ же колонки.
//!
//! Штатная обработка микрофона VK Capsula Mini (формирователь диаграммы и эхоподавление
//! `libathena`, glibc-версия libasound с её плагинами, стоковый arecord) нужна Jarvis на
//! Alpine-порте, а в образе порта её нет. Эти файлы — часть прошивки ВК. Комплект возит их
//! с собой (`vendor/stock/`); эта команда — способ получить тот же набор из любого
//! бэкапа и сверить: `system_a.bin` в бэкапе — это UBI с одним томом UBIFS.
//!
//! Из дерева берутся «семена» (arecord, каталог плагинов ALSA, libathena, загрузчик glibc,
//! конфигурация ALSA), затем замыкание по зависимостям: у каждого ELF читаются `DT_NEEDED`
//! и `DT_RUNPATH`, недостающие библиотеки ищутся в стоковых каталогах — так набор не
//! зависит от версии прошивки.

use anyhow::{anyhow, bail, Context, Result};
use std::collections::{BTreeMap, BTreeSet};
use std::path::Path;
use crate::ubi::parse_dump;
use ubifs::reader::Ubifs;
use ubifs::tree::{Inode, Kind};

/// Что берётся из стоковой системы и куда кладётся относительно выходного каталога
/// (на колонке он становится /opt/stock): (путь в стоке, назначение, обязателен).
const SEEDS: [(&str, &str, bool); 6] = [
    ("usr/bin/arecord", "bin/arecord", true),
    ("usr/lib/alsa-lib", "lib/alsa-lib", true),
    ("usr/lib/libathena.so", "lib/libathena.so", true),
    ("lib/ld-linux-aarch64.so.1", "lib/ld-linux-aarch64.so.1", false),
    ("usr/lib/ld-linux-aarch64.so.1", "lib/ld-linux-aarch64.so.1", false),
    ("usr/share/alsa", "share/alsa", true),
];

/// Где стоковые бинарники ищут свои библиотеки, если RUNPATH не задан.
const LIB_DIRS: [&str; 2] = ["lib", "usr/lib"];

#[derive(Clone)]
enum Entry {
    File(Vec<u8>, u32),
    Link(String),
    Dir,
}

/// Плоская карта стоковой системы: путь без ведущего `/` → объект.
type Tree = BTreeMap<String, Entry>;

fn flatten(tree: &mut Tree, prefix: &str, node: &Inode) {
    if let Kind::Dir(children) = &node.kind {
        for (name, child) in children {
            let path = if prefix.is_empty() { name.clone() } else { format!("{prefix}/{name}") };
            match &child.kind {
                Kind::File(data) => {
                    tree.insert(path, Entry::File(data.clone(), child.mode & 0o777));
                }
                Kind::Symlink(target) => {
                    tree.insert(path, Entry::Link(String::from_utf8_lossy(target).into_owned()));
                }
                Kind::Dir(_) => {
                    tree.insert(path.clone(), Entry::Dir);
                    flatten(tree, &path, child);
                }
                _ => {}
            }
        }
    }
}

fn is_elf(bytes: &[u8]) -> bool {
    bytes.len() >= 64 && &bytes[0..4] == b"\x7fELF" && bytes[4] == 2 && bytes[5] == 1
}

fn u16_at(b: &[u8], at: usize) -> Result<u16> {
    Ok(u16::from_le_bytes(b.get(at..at + 2).context("обрезанный ELF")?.try_into().unwrap()))
}

fn u64_at(b: &[u8], at: usize) -> Result<u64> {
    Ok(u64::from_le_bytes(b.get(at..at + 8).context("обрезанный ELF")?.try_into().unwrap()))
}

fn c_string_at(b: &[u8], at: usize) -> Result<String> {
    let rest = b.get(at..).context("строка за пределами файла")?;
    let end = rest.iter().position(|&c| c == 0).unwrap_or(rest.len());
    Ok(String::from_utf8_lossy(&rest[..end]).into_owned())
}

/// `DT_NEEDED` (soname) и `DT_RUNPATH`/`DT_RPATH` (каталоги) ELF64 little-endian.
fn elf_needed(bytes: &[u8]) -> Result<(Vec<String>, Vec<String>)> {
    let phoff = u64_at(bytes, 0x20)? as usize;
    let phentsize = u16_at(bytes, 0x36)? as usize;
    let phnum = u16_at(bytes, 0x38)? as usize;
    let mut loads: Vec<(u64, u64, u64)> = Vec::new(); // vaddr, offset, filesz
    let mut dynamic = None;
    for i in 0..phnum {
        let at = phoff + i * phentsize;
        let ph = bytes.get(at..at + 56).context("заголовок программы за пределами файла")?;
        match u16_at(ph, 0)? {
            1 => loads.push((u64_at(ph, 16)?, u64_at(ph, 8)?, u64_at(ph, 32)?)),
            2 => dynamic = Some(u64_at(ph, 8)? as usize),
            _ => {}
        }
    }
    // p_type — u32; u16_at(0) достаточно для 1 и 2 (little-endian, старшая половина нулевая)
    let Some(dyn_off) = dynamic else { return Ok((Vec::new(), Vec::new())) };
    let vaddr_to_offset = |vaddr: u64| -> Option<usize> {
        loads
            .iter()
            .find(|(start, _, size)| vaddr >= *start && vaddr < start + size)
            .map(|(start, offset, _)| (vaddr - start + offset) as usize)
    };
    // Первый проход — адрес таблицы строк: DT_STRTAB может идти после DT_NEEDED.
    let mut strtab = None;
    let mut pos = dyn_off;
    while let Some(e) = bytes.get(pos..pos + 16) {
        let tag = i64::from_le_bytes(e[0..8].try_into().unwrap());
        let val = u64::from_le_bytes(e[8..16].try_into().unwrap());
        pos += 16;
        if tag == 0 {
            break;
        }
        if tag == 5 {
            strtab = vaddr_to_offset(val);
        }
    }
    let strtab = strtab.context("в ELF нет таблицы строк (DT_STRTAB)")?;
    let text = |val: u64| c_string_at(bytes, strtab + val as usize);
    let mut needed = Vec::new();
    let mut paths = Vec::new();
    let mut pos = dyn_off;
    while let Some(e) = bytes.get(pos..pos + 16) {
        let tag = i64::from_le_bytes(e[0..8].try_into().unwrap());
        let val = u64::from_le_bytes(e[8..16].try_into().unwrap());
        pos += 16;
        match tag {
            0 => break,
            1 => needed.push(text(val)?),
            29 | 15 => paths.extend(text(val)?.split(':').filter(|s| !s.is_empty()).map(str::to_owned)),
            _ => {}
        }
    }
    Ok((needed, paths))
}

/// Идёт по символическим ссылкам внутри дерева (сегменты «..» — от корня).
fn resolve<'a>(tree: &'a Tree, path: &str) -> Option<&'a Entry> {
    let mut current = path.to_owned();
    for _ in 0..8 {
        match tree.get(&current)? {
            Entry::Link(target) => {
                let joined = if target.starts_with('/') {
                    target.clone()
                } else {
                    let dir = current.rsplit_once('/').map_or("", |(d, _)| d);
                    if dir.is_empty() { target.clone() } else { format!("{dir}/{target}") }
                };
                let mut stack: Vec<&str> = Vec::new();
                for seg in joined.split('/') {
                    match seg {
                        "" | "." => {}
                        ".." => {
                            stack.pop();
                        }
                        s => stack.push(s),
                    }
                }
                current = stack.join("/");
            }
            entry => return Some(entry),
        }
    }
    None
}

/// Каталоги поиска для бинарника по пути `path`: RUNPATH (с `$ORIGIN`), затем штатные.
fn search_dirs(tree_path: &str, runpath: &[String]) -> Vec<String> {
    let origin = tree_path.rsplit_once('/').map_or("", |(d, _)| d).to_owned();
    let mut dirs: Vec<String> = Vec::new();
    for raw in runpath {
        for dir in raw.split(':').filter(|s| !s.is_empty()) {
            let dir = if let Some(rest) = dir.strip_prefix("$ORIGIN") {
                format!("{origin}{rest}")
            } else {
                dir.trim_matches('/').to_owned()
            };
            if !dirs.iter().any(|d| d == &dir) {
                dirs.push(dir);
            }
        }
    }
    for d in LIB_DIRS {
        if !dirs.iter().any(|x| x == d) {
            dirs.push(d.to_owned());
        }
    }
    dirs
}

fn find_lib(tree: &Tree, soname: &str, dirs: &[String]) -> Option<String> {
    dirs.iter().map(|d| format!("{d}/{soname}")).find(|p| tree.contains_key(p))
}

pub struct Extracted {
    pub files: usize,
    pub bytes: usize,
    /// Откуда в стоке → куда в /opt/stock.
    pub map: Vec<(String, String)>,
}

/// Читает `system_a.bin` и собирает выходной каталог (будущий /opt/stock).
pub fn extract(system_image: &Path, out: &Path) -> Result<Extracted> {
    let raw = std::fs::read(system_image).context("чтение system_a.bin")?;
    let dump = parse_dump(&raw).map_err(|e| anyhow!("system_a.bin не читается как UBI: {e}"))?;
    let (vol_id, vol_name) = dump
        .volumes()
        .first()
        .map(|(id, name, _)| (*id, name.clone()))
        .context("в system_a.bin нет томов UBI")?;
    let fs = Ubifs::new(dump.volume_lebs(vol_id))
        .map_err(|e| anyhow!("том UBIFS {vol_name:?} не читается: {e}"))?;
    let mut tree = Tree::new();
    flatten(&mut tree, "", &fs.extract().map_err(|e| anyhow!("дерево UBIFS не читается: {e}"))?);
    log::info!("стоковая система прочитана: том {vol_name:?}, {} объектов", tree.len());

    // Что попадёт на выход: назначение → объект; и журнал соответствия.
    let mut out_entries: BTreeMap<String, Entry> = BTreeMap::new();
    let mut map: Vec<(String, String)> = Vec::new();
    // ELF-файлы, чьи зависимости ещё надо собрать: (путь в дереве, RUNPATH)
    let mut scan: Vec<(String, Vec<String>)> = Vec::new();
    let take_dir = |src: &str, dst: &str, out_entries: &mut BTreeMap<String, Entry>, map: &mut Vec<(String, String)>, scan: &mut Vec<(String, Vec<String>)>| {
        let prefix = format!("{src}/");
        for (path, entry) in tree.range(src.to_owned()..) {
            // сама запись каталога идёт первой — её не берём
            if path.as_str() == src {
                continue;
            }
            if !path.starts_with(&prefix) {
                break;
            }
            let dest = format!("{dst}/{}", &path[prefix.len()..]);
            if let Entry::File(b, _) = entry {
                if is_elf(b) {
                    scan.push((path.clone(), Vec::new()));
                }
            }
            out_entries.insert(dest.clone(), entry.clone());
            map.push((path.clone(), dest));
        }
    };
    let have_loader = SEEDS
        .iter()
        .any(|(src, _, _)| src.ends_with("ld-linux-aarch64.so.1") && tree.contains_key(*src));
    for (src, dst, required) in SEEDS {
        match tree.get(src) {
            Some(Entry::Dir) => take_dir(src, dst, &mut out_entries, &mut map, &mut scan),
            Some(_) => {
                let file = resolve(&tree, src).and_then(|e| match e {
                    Entry::File(b, _) => Some(b.clone()),
                    _ => None,
                });
                let Some(bytes) = file else { bail!("/{src} — не обычный файл") };
                if is_elf(&bytes) {
                    scan.push((src.to_owned(), Vec::new()));
                }
                out_entries.insert(dst.to_owned(), Entry::File(bytes, 0o755));
                map.push((src.to_owned(), dst.to_owned()));
            }
            None if !required && src.contains("ld-linux") && have_loader => continue,
            None => bail!("в стоковой системе нет /{src} — это не прошивка VK Capsula Mini"),
        }
    }

    // Замыкание по зависимостям: каждая недостающая библиотека ложится в lib/ под своим soname.
    let mut scanned: BTreeSet<String> = BTreeSet::new();
    let mut placed: BTreeSet<String> = BTreeSet::new();
    let mut missing: BTreeSet<String> = BTreeSet::new();
    while let Some((path, runpath)) = scan.pop() {
        if !scanned.insert(path.clone()) {
            continue;
        }
        let Some(Entry::File(bytes, _)) = resolve(&tree, &path) else { continue };
        let bytes = bytes.clone();
        let (needed, runpath_own) = elf_needed(&bytes).with_context(|| format!("/{path}: ELF не разобрался"))?;
        let dirs = search_dirs(&path, &runpath.iter().chain(runpath_own.iter()).cloned().collect::<Vec<_>>());
        for soname in needed {
            if placed.contains(&soname) || missing.contains(&soname) {
                continue;
            }
            match find_lib(&tree, &soname, &dirs) {
                Some(found) => {
                    let Some(Entry::File(lib, mode)) = resolve(&tree, &found) else {
                        missing.insert(soname);
                        continue;
                    };
                    placed.insert(soname.clone());
                    let mode = if mode & 0o111 != 0 { *mode } else { 0o644 };
                    out_entries.insert(format!("lib/{soname}"), Entry::File(lib.clone(), mode));
                    map.push((found.clone(), format!("lib/{soname}")));
                    scan.push((found, Vec::new()));
                }
                None => {
                    log::warn!("/{path}: зависимость {soname} в стоковой системе не найдена");
                    missing.insert(soname);
                }
            }
        }
    }

    if out.exists() {
        std::fs::remove_dir_all(out).with_context(|| format!("очистка {}", out.display()))?;
    }
    let mut files = 0usize;
    let mut total = 0usize;
    for (dest, entry) in &out_entries {
        let path = out.join(dest);
        match entry {
            Entry::File(bytes, mode) => {
                if let Some(parent) = path.parent() {
                    std::fs::create_dir_all(parent)?;
                }
                std::fs::write(&path, bytes)?;
                let mode = if dest.starts_with("bin/") { 0o755 } else { *mode };
                set_mode(&path, mode);
                files += 1;
                total += bytes.len();
            }
            Entry::Link(target) => {
                if let Some(parent) = path.parent() {
                    std::fs::create_dir_all(parent)?;
                }
                symlink(target, &path)?;
                files += 1;
            }
            Entry::Dir => std::fs::create_dir_all(&path)?,
        }
    }
    let mut manifest = String::from(
        "# Стоковые звуковые библиотеки VK Capsula Mini — извлечены из бэкапа этой же колонки\n# куда (в /opt/stock)\tоткуда (в стоковой системе)\tразмер\tsha256\n",
    );
    map.sort();
    map.dedup();
    for (src, dest) in &map {
        let path = out.join(dest);
        if path.is_file() {
            manifest.push_str(&format!(
                "{dest}\t/{src}\t{}\t{}\n",
                std::fs::metadata(&path)?.len(),
                crate::backup::sha256_file(&path)?
            ));
        }
    }
    std::fs::write(out.join("MANIFEST.txt"), manifest)?;
    Ok(Extracted { files, bytes: total, map })
}

fn set_mode(path: &Path, mode: u32) {
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let _ = std::fs::set_permissions(path, std::fs::Permissions::from_mode(mode & 0o777));
    }
}

#[cfg(unix)]
fn symlink(target: &str, path: &Path) -> Result<()> {
    std::os::unix::fs::symlink(target, path)?;
    Ok(())
}

#[cfg(not(unix))]
fn symlink(_target: &str, _path: &Path) -> Result<()> {
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn non_elf_is_not_parsed() {
        assert!(!is_elf(b"hello world, this is not an elf file at all ............"));
        assert!(is_elf(&[0x7f, b'E', b'L', b'F', 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]));
    }

    #[test]
    fn search_dirs_origin_and_defaults() {
        let dirs = search_dirs("usr/lib/alsa-lib/x.so", &["$ORIGIN/../lib".to_owned(), "/opt/nowhere".to_owned()]);
        assert_eq!(dirs[0], "usr/lib/alsa-lib/../lib");
        assert!(dirs.contains(&"/opt/nowhere".trim_matches('/').to_owned()));
        assert!(dirs.contains(&"lib".to_owned()) && dirs.contains(&"usr/lib".to_owned()));
    }

    #[test]
    fn symlink_resolution_follows_links() {
        let mut tree = Tree::new();
        tree.insert("usr/lib/liba.so.1".into(), Entry::File(vec![1], 0o644));
        tree.insert("usr/lib/liba.so".into(), Entry::Link("liba.so.1".into()));
        tree.insert("usr/lib/sub/link.so".into(), Entry::Link("../liba.so".into()));
        assert!(matches!(resolve(&tree, "usr/lib/sub/link.so"), Some(Entry::File(_, _))));
    }
}
