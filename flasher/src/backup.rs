//! The full stock backup of THIS speaker: capsula-jb's `backup/<deviceid>/`
//! folder. Nothing is written to the board before it verifies.

use crate::env;
use anyhow::{ensure, Context, Result};
use sha2::{Digest, Sha256};
use std::path::{Path, PathBuf};

pub struct Backup {
    pub dir: PathBuf,
    /// The `deviceid` of the u-boot environment the backup was taken from.
    pub deviceid: String,
    /// Files whose SHA-256 was checked.
    pub checked: usize,
}

/// SHA-256 of a file as lowercase hex.
pub fn sha256_file(path: &Path) -> Result<String> {
    let mut f = std::fs::File::open(path)
        .with_context(|| format!("открытие {}", path.display()))?;
    let mut hasher = Sha256::new();
    let mut buf = vec![0u8; 1 << 20];
    loop {
        let n = std::io::Read::read(&mut f, &mut buf)?;
        if n == 0 {
            break;
        }
        hasher.update(&buf[..n]);
    }
    Ok(hex::encode(hasher.finalize()))
}

/// Check `manifest.json` (status complete) and every line of
/// `SHA256SUMS.txt`; read the deviceid from the saved environment.
pub fn verify(dir: &Path) -> Result<Backup> {
    ensure!(dir.is_dir(), "нет каталога бэкапа {}", dir.display());
    let manifest: serde_json::Value = serde_json::from_slice(
        &std::fs::read(dir.join("manifest.json")).context("manifest.json не читается")?,
    )
    .context("manifest.json — не JSON")?;
    let status = manifest
        .get("status")
        .and_then(|v| v.as_str())
        .unwrap_or("");
    ensure!(
        status == "complete",
        "бэкап в {} не завершён (status={status:?})",
        dir.display()
    );
    let sums = std::fs::read_to_string(dir.join("SHA256SUMS.txt")).context("SHA256SUMS.txt")?;
    let mut checked = 0usize;
    for line in sums.lines().filter(|l| !l.trim().is_empty()) {
        let (sum, name) = line
            .split_once(char::is_whitespace)
            .context("строка SHA256SUMS.txt без имени")?;
        let name = name.trim();
        ensure!(
            !name.is_empty() && !name.contains('/') && !name.contains(".."),
            "странное имя файла в SHA256SUMS.txt: {name:?}"
        );
        let path = dir.join(name);
        let actual = sha256_file(&path)?;
        ensure!(
            actual.eq_ignore_ascii_case(sum),
            "{}: контрольная сумма не сходится",
            path.display()
        );
        checked += 1;
    }
    ensure!(checked >= 10, "в SHA256SUMS.txt всего {checked} файлов");
    let env_text = std::fs::read_to_string(dir.join("env.txt")).context("env.txt")?;
    let deviceid = env::get(&env_text, "deviceid")
        .context("в env.txt бэкапа нет deviceid")?
        .to_string();
    log::info!(
        "бэкап проверен: {} файлов, deviceid {deviceid}",
        checked
    );
    Ok(Backup {
        dir: dir.to_path_buf(),
        deviceid,
        checked,
    })
}

impl Backup {
    /// A partition image of the backup, page-padded if needed.
    pub fn image(&self, name: &str) -> Result<Vec<u8>> {
        let mut v = std::fs::read(self.dir.join(name))
            .with_context(|| format!("чтение {}", self.dir.join(name).display()))?;
        let padded = crate::plan::round_up(v.len(), crate::plan::PAGE);
        v.resize(padded, 0xff);
        Ok(v)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sha256_of_a_known_vector() {
        let dir = std::env::temp_dir().join(format!("capsula-flash-test-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let p = dir.join("abc");
        std::fs::write(&p, b"abc").unwrap();
        assert_eq!(
            sha256_file(&p).unwrap(),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
        );
        std::fs::remove_dir_all(&dir).unwrap();
    }
}
