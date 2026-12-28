//! The u-boot environment: reading it over USB (flasher.sh
//! `capture_env`) and setting values through burning commands.

use amlogic::{AmlogicSession, Transport};
use anyhow::{ensure, Result};

/// The flasher's "echo; " prefix: the first bulkcmd of a session loses
/// its leading bytes, and the prefix absorbs that.
pub const UB_PREFIX: &str = "echo; ";

/// The environment as text (`env export -t` into DRAM, read back over
/// USB). bulkcmd replies go to the serial console, not to the host.
pub fn capture<T: Transport>(s: &mut AmlogicSession<T>) -> Result<String> {
    s.bulk_cmd(&format!(
        "{UB_PREFIX}mw.b {:#x} 0 {:#x}",
        amlogic::ENV_ADDR,
        amlogic::ENV_SIZE
    ))?;
    s.bulk_cmd(&format!("{UB_PREFIX}env export -t {:#x}", amlogic::ENV_ADDR))?;
    let buf = s.read_dram(amlogic::ENV_ADDR, amlogic::ENV_SIZE, &|_| {})?;
    let end = buf
        .iter()
        .position(|&b| b == 0)
        .unwrap_or(buf.len());
    Ok(String::from_utf8_lossy(&buf[..end]).trim_end().to_string())
}

/// The value of `key` in an environment text, None when unset.
pub fn get<'a>(env: &'a str, key: &str) -> Option<&'a str> {
    let prefix = format!("{key}=");
    env.lines()
        .find_map(|l| l.strip_prefix(prefix.as_str()))
}

/// The names of `expected` whose line is missing or differs.
pub fn mismatched(env: &str, expected: &[(&str, String)]) -> Vec<String> {
    expected
        .iter()
        .filter(|(k, v)| get(env, k) != Some(v.as_str()))
        .map(|(k, _)| k.to_string())
        .collect()
}

/// One burning command with the flasher's prefix.
pub fn ub<T: Transport>(s: &mut AmlogicSession<T>, cmd: &str) -> amlogic::Result<String> {
    s.bulk_cmd(&format!("{UB_PREFIX}{cmd}"))
}

/// `setenv <var> '<value>'` — the quotes keep `||` and `${...}` literal.
pub fn set_var<T: Transport>(s: &mut AmlogicSession<T>, var: &str, value: &str) -> Result<()> {
    let cmd = format!("setenv {var} '{value}'");
    ub(s, &cmd)?;
    Ok(())
}

/// Delete a variable (`setenv x` without a value errors when there is
/// nothing to delete — that is not a failure).
pub fn del_var<T: Transport>(s: &mut AmlogicSession<T>, var: &str) {
    if let Err(e) = ub(s, &format!("setenv {var}")) {
        log::debug!("setenv {var} (удаление): {e}");
    }
}

/// Assemble a long value word by word (flasher.sh `set_long_var`): the
/// bulkcmd payload is capped at 63 bytes and u-boot reads a truncated
/// string as a syntax error nobody reports. `setenv x ${x} more` cannot
/// build a value with a semicolon (u-boot expands the variable while
/// parsing) — the bootargs have none.
pub fn set_long_var<T: Transport>(s: &mut AmlogicSession<T>, var: &str, value: &str) -> Result<()> {
    for cmd in split_long_var(var, value)? {
        ub(s, &cmd)?;
    }
    Ok(())
}

/// The pieces of [`set_long_var`]: the first assigns, the rest append.
/// Each fits the bulkcmd cap together with the prefix.
pub fn split_long_var(var: &str, value: &str) -> Result<Vec<String>> {
    // the room left for the command itself under the prefix
    let room = amlogic::BULKCMD_MAX - UB_PREFIX.len();
    let assign = format!("setenv {var} ");
    let append = format!("setenv {var} ${{{var}}} ");
    let mut out: Vec<String> = Vec::new();
    let mut acc: Vec<&str> = Vec::new();
    let mut acc_len = 0usize; // words joined by single spaces
    for word in value.split_whitespace() {
        let prefix = if out.is_empty() { &assign } else { &append };
        let joined = if acc.is_empty() { word.len() } else { acc_len + 1 + word.len() };
        if !acc.is_empty() && prefix.len() + joined > room {
            out.push(format!("{prefix}{}", acc.join(" ")));
            acc = vec![word];
            acc_len = word.len();
        } else {
            ensure!(
                prefix.len() + joined <= room,
                "слово {word:?} не влезает в bulkcmd для {var}"
            );
            acc.push(word);
            acc_len = joined;
        }
    }
    if !acc.is_empty() {
        let prefix = if out.is_empty() { &assign } else { &append };
        out.push(format!("{prefix}{}", acc.join(" ")));
    }
    Ok(out)
}

/// One long word without spaces (the Wi-Fi answer `cwifi=<hex>…`): the
/// first piece assigns, the rest append with `setenv x ${x}<piece>` —
/// the expansion is followed by literal text, so nothing is inserted.
pub fn set_chunked<T: Transport>(s: &mut AmlogicSession<T>, var: &str, value: &str) -> Result<()> {
    for cmd in split_chunked(var, value)? {
        ub(s, &cmd)?;
    }
    Ok(())
}

/// The pieces of [`set_chunked`]: plain letters, digits and `=._-` only,
/// so that the shell never sees a quote, a space or a dollar.
pub fn split_chunked(var: &str, value: &str) -> Result<Vec<String>> {
    ensure!(
        !value.is_empty()
            && value.bytes().all(|b| b.is_ascii_alphanumeric() || b"=._-".contains(&b)),
        "{var}: значение содержит недопустимые знаки"
    );
    let room = amlogic::BULKCMD_MAX - UB_PREFIX.len();
    let assign = format!("setenv {var} ");
    let append = format!("setenv {var} ${{{var}}}");
    let first = room - assign.len();
    let next = room - append.len();
    ensure!(first >= 16 && next >= 16, "{var}: имя слишком длинное для bulkcmd");
    let mut out = Vec::new();
    let mut rest = value;
    let mut limit = first;
    while !rest.is_empty() {
        let n = limit.min(rest.len());
        let prefix = if out.is_empty() { &assign } else { &append };
        out.push(format!("{prefix}{}", &rest[..n]));
        rest = &rest[n..];
        limit = next;
    }
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn env_lookup_is_line_exact() {
        let env = "a=1\nboot_part=boot_a\nbootcmd=run storeboot\n";
        assert_eq!(get(env, "bootcmd"), Some("run storeboot"));
        assert_eq!(get(env, "boot_part"), Some("boot_a"));
        // `boot` must not match `boot_part`
        assert_eq!(get(env, "boot"), None);
        assert_eq!(get(env, "zzz"), None);
    }

    #[test]
    fn long_values_split_and_rejoin() {
        let pieces = split_long_var("x", "aa bb cc").unwrap();
        assert_eq!(pieces, vec!["setenv x aa bb cc"]);
        let long = "w1 w2 w3 w4 w5 w6 w7 w8 w9 w10 w11 w12 w13 w14 w15 w16 w17 w18";
        let pieces = split_long_var("x", long).unwrap();
        assert!(pieces.len() > 1, "{pieces:?}");
        assert!(pieces[0].starts_with("setenv x "));
        for p in &pieces[1..] {
            assert!(p.starts_with("setenv x ${x} "), "{p}");
        }
        for p in &pieces {
            assert!(p.len() + UB_PREFIX.len() <= amlogic::BULKCMD_MAX, "{p}");
        }
        // the words come back in order, single-spaced
        let rejoined: Vec<&str> = pieces
            .iter()
            .flat_map(|p| p.split(' ').skip(2 + usize::from(p.contains("${x}"))).collect::<Vec<_>>())
            .collect();
        assert_eq!(rejoined.join(" "), long);
    }

    #[test]
    fn mismatched_lists_only_the_wrong_names() {
        let env = "ba=x\nkf=v\nbootcmd=run kb kf kg ka kc kd\n";
        let expected = vec![
            ("ba", "x".to_string()),
            ("kf", "other".to_string()),
            ("bootcmd", "run kb kf kg ka kc kd".to_string()),
            ("kd", "booti".to_string()),
        ];
        assert_eq!(mismatched(env, &expected), vec!["kf".to_string(), "kd".to_string()]);
    }

    #[test]
    fn chunked_pieces_fit_and_rejoin_without_spaces() {
        // the longest real answer: cwifi=h.<64 hex>.<126 hex>
        let value = format!("cwifi=h.{}.{}", "a".repeat(64), "0123456789abcdef".repeat(7) + "12");
        let pieces = split_chunked("wx", &value).unwrap();
        assert!(pieces.len() >= 4, "{pieces:?}");
        assert!(pieces[0].starts_with("setenv wx cwifi="));
        for p in &pieces[1..] {
            assert!(p.starts_with("setenv wx ${wx}"), "{p}");
        }
        for p in &pieces {
            assert!(p.len() + UB_PREFIX.len() <= amlogic::BULKCMD_MAX, "{p}");
        }
        let rejoined: String = pieces
            .iter()
            .map(|p| p.rsplit_once("${wx}").map_or_else(|| &p["setenv wx ".len()..], |(_, t)| t))
            .collect();
        assert_eq!(rejoined, value);
        assert_eq!(split_chunked("wx", "cwifi=w.6e6574.70617373").unwrap(), vec!["setenv wx cwifi=w.6e6574.70617373"]);
        // quotes, spaces, dollars and an empty value are refused
        for bad in ["", "a b", "a'b", "a$b", "a;b"] {
            assert!(split_chunked("wx", bad).is_err(), "{bad:?}");
        }
    }
}
