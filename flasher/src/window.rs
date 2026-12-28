//! Catching the download window of the stock u-boot (`1b8e:c003`): the
//! gadget is raised at every COLD power-on for well under a second, but
//! a session caught in time lives as long as the work goes on. A warm
//! reboot does not re-raise it — re-entry means a power cycle.

use amlogic::{AmlogicSession, Error, NusbTransport, Stage};
use anyhow::{bail, Result};
use std::thread::sleep;
use std::time::{Duration, Instant};

/// The bus poll cadence (the window is a few hundred ms).
const POLL_INTERVAL: Duration = Duration::from_millis(50);
/// The pause between open attempts in the hot loop.
const RETRY_PAUSE: Duration = Duration::from_millis(10);
/// Consecutive failed open/identify attempts before a persistent
/// problem (usually a driver or a cable) is declared.
const MAX_OPEN_FAILURES: u32 = 10;

pub type Session = AmlogicSession<NusbTransport>;

fn require_tpl(soc: &amlogic::SocId) -> Result<()> {
    if soc.stage() != Stage::Tpl {
        bail!(
            "устройство в стадии {} — storage-команды есть только у u-boot-гаджета; \
             передёрните питание колонки",
            soc.stage().label()
        );
    }
    Ok(())
}

/// Catch the window: open the device on every pass (one enumeration per
/// attempt), identify at once (it also keeps the session alive), prime
/// with a sacrificial command, require the TPL stage. "No device" is an
/// empty bus; other errors accumulate into a budget.
pub fn catch_window(deadline: Option<Duration>) -> Result<Session> {
    let start = Instant::now();
    let mut open_failures = 0u32;
    let mut seen = false;
    let mut hint_shown = false;
    log::info!("жду колонку в download-окне (1b8e:c003)...");
    loop {
        match AmlogicSession::open() {
            Ok(mut s) => {
                if !seen {
                    log::info!("usb: 1b8e:c003 появился (+{}мс)", start.elapsed().as_millis());
                    seen = true;
                }
                match s.identify_and_prime() {
                    Ok(soc) => {
                        require_tpl(&soc)?;
                        log::info!(
                            "окно поймано: {soc} (+{}мс)",
                            start.elapsed().as_millis()
                        );
                        return Ok(s);
                    }
                    Err(e) => {
                        open_failures += 1;
                        if open_failures >= MAX_OPEN_FAILURES {
                            bail!(
                                "устройство Amlogic на шине есть, но не открывается: {e}.\n  \
                                 проверьте кабель (лучше USB 2.0 через хаб) и права доступа"
                            );
                        }
                        log::warn!(
                            "open/identify не удался ({e}) (+{}мс); пробую ещё",
                            start.elapsed().as_millis()
                        );
                    }
                }
            }
            Err(Error::DeviceNotFound) => {
                if seen {
                    log::info!("usb: 1b8e:c003 пропал (+{}мс)", start.elapsed().as_millis());
                    seen = false;
                    if !hint_shown {
                        log::info!(
                            "окно download-режима закрылось — выключите и снова включите \
                             подключённую колонку, я поймаю следующее"
                        );
                        hint_shown = true;
                    }
                }
                sleep(RETRY_PAUSE);
            }
            Err(Error::MultipleDevices) => bail!("на шине несколько 1b8e:c003: подключите ровно одну колонку"),
            Err(e) => {
                open_failures += 1;
                if open_failures >= MAX_OPEN_FAILURES {
                    bail!("устройство Amlogic на шине есть, но не открывается: {e}");
                }
                log::warn!("open не удался ({e}); пробую ещё");
            }
        }
        if let Some(d) = deadline {
            if start.elapsed() >= d {
                bail!("колонка Amlogic не появилась на шине (--wait {} с)", d.as_secs());
            }
        }
        sleep(POLL_INTERVAL);
    }
}

/// Wait until the board leaves the bus; false on timeout.
pub fn wait_gone(timeout: Duration) -> bool {
    let start = Instant::now();
    while amlogic::present().unwrap_or(false) {
        if start.elapsed() >= timeout {
            return false;
        }
        sleep(POLL_INTERVAL);
    }
    true
}

/// Re-enter the window after a dead session. If the gadget still hangs
/// on the bus, one plain re-open is tried; otherwise — a power cycle by
/// hand (a warm cycle does not re-raise the gadget).
pub fn reconnect(deadline: Option<Duration>) -> Result<Session> {
    if amlogic::present().unwrap_or(false) {
        if let Ok(mut s) = AmlogicSession::open() {
            if let Ok(soc) = s.identify_and_prime() {
                if require_tpl(&soc).is_ok() {
                    log::info!("сессия переоткрыта без передёркивания");
                    return Ok(s);
                }
            }
        }
    }
    log::info!(
        "Выключите и снова включите питание колонки — USB-кабель не трогайте; \
         я поймаю её на шине."
    );
    let mut reminder = Instant::now();
    while amlogic::present().unwrap_or(false) {
        if reminder.elapsed() >= Duration::from_secs(30) {
            log::warn!("...плата всё ещё на шине: выдерните питание колонки и вставьте обратно");
            reminder = Instant::now();
        }
        sleep(POLL_INTERVAL);
    }
    catch_window(deadline.or(Some(Duration::from_secs(3600))))
}
