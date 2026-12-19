//! Bluetooth Secure Simple Pairing auto-accept agent -- a port of `carlink_linux`'s proven
//! `ssp_agent.c` (live-verified against a real iPhone by that project). Talks directly to BlueZ's
//! kernel mgmt control channel over a raw `AF_BLUETOOTH`/`BTPROTO_HCI` socket, hand-rolling the
//! wire structs exactly as the C reference does specifically to avoid a `libbluetooth`/`bluer`
//! dependency for this phase (`bluer` is deferred per the reference project's own docs).
//!
//! rcd330-wireless-carplay copy of carplayd's ssp_agent.rs (public domain), changed after testing with a
//! current iPhone and the W69 RTL8821CU dongle (found on the radio's own kernel in vw-rcd330-desay-b-version-qemu, 20 November 2026):
//! - IO capability DisplayYesNo instead of NoInputNoOutput. iOS stalled on Just Works and paired with
//!   numeric comparison: the iPhone shows a code and the user taps Pair; every confirmation here is
//!   answered yes, as before.
//! - The iAP2 and CarPlay marker UUIDs are registered with the kernel (mgmt Add UUID). With the mgmt
//!   interface in use the kernel rebuilds the inquiry response (EIR) itself and dropped the ones written
//!   with `hciconfig inqdata`; registered UUIDs are part of every EIR it builds. Without the marker UUID
//!   the iPhone does not offer the radio as a CarPlay car.
//! - Discoverable is also set through mgmt, which keeps the dongle visible on newer kernels.
//! - desay-aa, 2026-12-12: new pairings only while they are wanted (`gate`: the pairing window from App-Connect's Add
//!   phone, or no phone known yet); a passkey or PIN 0000 never. A confirmation the phone shows no code for ("Just
//!   Works") is accepted inside the window: the user opened it on the car's screen, which is the consent that matters,
//!   and which phones pair that way is not known yet (each request is logged with it). Bondable is on only while the
//!   gate is open, so the kernel itself refuses a bonding outside it. The UUIDs are cleared before they are added, as
//!   each start of wcpd added them again. The class of device is left as it was in every drive (mgmt rebuilds it:
//!   0x000000); a hands-free class, tried once, was never driven, beside a Headset record.
//! - Setup commands are sent one at a time and their answers checked: on the radio's 3.14 kernel the
//!   second Add UUID got Busy while the first was still being applied, and the CarPlay UUID was lost.
//!
//! ⚠️ Exact mgmt event/command parameter byte layouts below follow the standard documented BlueZ
//! mgmt API and the reference's own confirmed opcodes, but (like all of this phase's raw HCI work)
//! this is inherently live-hardware integration -- see docs/testing.md. Byte offsets
//! here should be treated as the best-effort starting point to test against the real Pi, not as
//! independently re-derived/verified in this pass.

use std::fs::File;
use std::io::{Read, Write};
use std::os::fd::FromRawFd;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;

const AF_BLUETOOTH: libc::sa_family_t = 31;
const BTPROTO_HCI: libc::c_int = 1;
const HCI_DEV_NONE: u16 = 0xffff;
const HCI_CHANNEL_CONTROL: u16 = 3;

#[repr(C)]
struct SockaddrHci {
    hci_family: libc::sa_family_t,
    hci_dev: u16,
    hci_channel: u16,
}

// mgmt command opcodes (BlueZ kernel mgmt API).
const OP_SET_POWERED: u16 = 0x0005;
const OP_SET_CONNECTABLE: u16 = 0x0007;
const OP_SET_DISCOVERABLE: u16 = 0x0006;
const OP_SET_BONDABLE: u16 = 0x0009;
const OP_SET_SSP: u16 = 0x000B;
const OP_SET_IO_CAPABILITY: u16 = 0x0018;
/// 0x0008 (0x0019 is Pair Device: before this fix the kernel refused it as one with bad parameters, so fast connectable
/// was never on).
const OP_SET_FAST_CONNECTABLE: u16 = 0x0008;
const OP_ADD_UUID: u16 = 0x0010;
const OP_REMOVE_UUID: u16 = 0x0011;
const OP_PIN_CODE_NEG_REPLY: u16 = 0x0017;
const OP_USER_CONFIRM_REPLY: u16 = 0x001C;
const OP_USER_CONFIRM_NEG_REPLY: u16 = 0x001D;
const OP_USER_PASSKEY_NEG_REPLY: u16 = 0x001F;

// mgmt event codes.
const EV_PIN_CODE_REQUEST: u16 = 0x000E;
const EV_USER_CONFIRM_REQUEST: u16 = 0x000F;
const EV_USER_PASSKEY_REQUEST: u16 = 0x0010;
// The Bluetooth links (mgmt events every control socket gets): logged to see who calls whom. Car, 2026-12-12: one
// iPhone never answered the car's call (page timeout, "Host is down") and connected only when it called the car itself.
const EV_DEVICE_CONNECTED: u16 = 0x000B;
const EV_DEVICE_DISCONNECTED: u16 = 0x000C;
const EV_CONNECT_FAILED: u16 = 0x000D;

const IO_CAP_DISPLAY_YES_NO: u8 = 0x01;

/// The same bytes bt_bringup.rs advertises (from a real CarPlay adapter's capture), as stored in EIR.
const IAP2_SERVICE_UUID: [u8; 16] =
    [0x00, 0x00, 0x00, 0x00, 0xde, 0xca, 0xfa, 0xde, 0xde, 0xca, 0xde, 0xaf, 0xde, 0xca, 0xca, 0xff];
const CARPLAY_MARKER_UUID: [u8; 16] =
    [0xd3, 0x1f, 0xbf, 0x50, 0x5d, 0x57, 0x27, 0x97, 0xa2, 0x40, 0x41, 0xcd, 0x48, 0x43, 0x88, 0xec];

/// mgmt Add UUID parameters: the UUID as stored, then the service-class hint (the class of device's service bits
/// 16-23: 0x20 is Audio).
fn add_uuid_params(uuid: &[u8; 16], hint: u8) -> Vec<u8> {
    let mut p = uuid.to_vec();
    p.push(hint);
    p
}


fn log(m: &str) {
    println!("[ssp-agent] {m}");
}

const EV_CMD_COMPLETE: u16 = 0x0001;
const EV_CMD_STATUS: u16 = 0x0002;
const STATUS_BUSY: u8 = 0x0a;

/// The status in a mgmt Command Complete/Status event for `opcode`, if `frame` is one.
fn reply_status(frame: &[u8], opcode: u16) -> Option<u8> {
    if frame.len() < 9 {
        return None;
    }
    let event = u16::from_le_bytes([frame[0], frame[1]]);
    if (event != EV_CMD_COMPLETE && event != EV_CMD_STATUS) || u16::from_le_bytes([frame[6], frame[7]]) != opcode {
        return None;
    }
    Some(frame[8])
}

/// Send one setup command and wait for the kernel's answer. The radio's 3.14 kernel answers Busy to a
/// second Add UUID while the first is still updating the EIR, so commands go one at a time and Busy is
/// retried. Failures are logged with the mgmt status code.
fn setup(sock: &mut File, index: u16, name: &str, opcode: u16, params: &[u8]) {
    for attempt in 0..20 {
        if let Err(e) = sock.write_all(&build_cmd(opcode, index, params)) {
            log(&format!("{name} failed (non-fatal): {e}"));
            return;
        }
        let mut buf = [0u8; 512];
        let mut status = None;
        for _ in 0..20 {
            match sock.read(&mut buf) {
                Ok(n) => {
                    status = reply_status(&buf[..n], opcode);
                    if status.is_some() {
                        break;
                    }
                }
                Err(_) => break, // read timeout (1 s): no answer
            }
        }
        match status {
            Some(0) => return,
            Some(STATUS_BUSY) if attempt < 19 => std::thread::sleep(std::time::Duration::from_millis(200)),
            Some(st) => {
                log(&format!("{name} failed (non-fatal): mgmt status 0x{st:02x}"));
                return;
            }
            None => {
                log(&format!("{name}: no answer from the kernel"));
                return;
            }
        }
    }
}

/// Build one mgmt command frame: `[opcode LE16][controller index LE16][param len LE16][params]`.
fn build_cmd(opcode: u16, index: u16, params: &[u8]) -> Vec<u8> {
    let mut buf = Vec::with_capacity(6 + params.len());
    buf.extend_from_slice(&opcode.to_le_bytes());
    buf.extend_from_slice(&index.to_le_bytes());
    buf.extend_from_slice(&(params.len() as u16).to_le_bytes());
    buf.extend_from_slice(params);
    buf
}

fn open_mgmt_socket() -> std::io::Result<File> {
    let fd = unsafe { libc::socket(AF_BLUETOOTH as libc::c_int, libc::SOCK_RAW, BTPROTO_HCI) };
    if fd < 0 {
        return Err(std::io::Error::last_os_error());
    }
    let addr =
        SockaddrHci { hci_family: AF_BLUETOOTH, hci_dev: HCI_DEV_NONE, hci_channel: HCI_CHANNEL_CONTROL };
    let ret = unsafe {
        libc::bind(
            fd,
            &addr as *const SockaddrHci as *const libc::sockaddr,
            std::mem::size_of::<SockaddrHci>() as libc::socklen_t,
        )
    };
    if ret < 0 {
        let e = std::io::Error::last_os_error();
        unsafe { libc::close(fd) };
        return Err(e);
    }
    // A receive timeout (rather than a blocking read with no way to interrupt it) so `run`'s
    // shutdown check actually gets a chance to fire promptly -- mirrors this project's established
    // discipline around not trusting a single blocking syscall to eventually return (see
    // rust/carplayd/src/iap2/driver.rs's `write_interruptible` doc for the exact incident that
    // discipline comes from).
    let timeout = libc::timeval { tv_sec: 1, tv_usec: 0 };
    let ret = unsafe {
        libc::setsockopt(
            fd,
            libc::SOL_SOCKET,
            libc::SO_RCVTIMEO,
            &timeout as *const libc::timeval as *const libc::c_void,
            std::mem::size_of::<libc::timeval>() as libc::socklen_t,
        )
    };
    if ret < 0 {
        let e = std::io::Error::last_os_error();
        unsafe { libc::close(fd) };
        return Err(e);
    }
    // SAFETY: fd is a freshly opened, bound, exclusively-owned raw socket descriptor -- File takes
    // ownership and will close it on drop.
    Ok(unsafe { File::from_raw_fd(fd) })
}

/// Bring `controller_index` (typically 0 for `hci0`) up with SSP enabled, IO capability DisplayYesNo and
/// the CarPlay UUIDs registered, then poll forever auto-accepting every pairing confirmation/passkey/PIN
/// request until `shutdown` is set. Best-effort: each setup command's failure is logged, not fatal
/// -- `bt_bringup::bring_up`'s own `hciconfig` calls may have already configured some of this.
/// `on_pairing` hears each phone that starts pairing, with the code it shows (numeric comparison), for the Pair
/// screen's status line (ui.rs `pairing_seen`).
pub fn run(
    controller_index: u16,
    shutdown: &AtomicBool,
    open: bool,
    gate: Arc<AtomicBool>,
    on_pairing: impl Fn([u8; 6], Option<u32>),
) -> std::io::Result<()> {
    let mut sock = open_mgmt_socket()?;
    let on = open as u8;
    for (name, opcode, params) in [
        ("SET_POWERED", OP_SET_POWERED, &[1u8][..]),
        ("SET_BONDABLE", OP_SET_BONDABLE, &[on][..]),
        ("SET_CONNECTABLE", OP_SET_CONNECTABLE, &[1u8][..]),
        // Phones calling the car are answered sooner (page scan every 160 ms instead of 1.28 s): some iPhones only
        // ever connect by calling the car (car, 2026-12-12).
        ("SET_FAST_CONNECTABLE", OP_SET_FAST_CONNECTABLE, &[1u8][..]),
        // General discoverable, no timeout, while new pairings are wanted. Newer kernels reset the scan mode on
        // SET_CONNECTABLE, undoing bt_bringup's `hciconfig piscan`; on 3.14 this matches what piscan already set.
        ("SET_DISCOVERABLE", OP_SET_DISCOVERABLE, &[on, 0, 0][..]),
        ("SET_SSP", OP_SET_SSP, &[1u8][..]),
        ("SET_IO_CAPABILITY", OP_SET_IO_CAPABILITY, &[IO_CAP_DISPLAY_YES_NO][..]),
        ("REMOVE_UUID all", OP_REMOVE_UUID, &[0u8; 16][..]),
        ("ADD_UUID iAP2", OP_ADD_UUID, &add_uuid_params(&IAP2_SERVICE_UUID, 0)[..]),
        ("ADD_UUID CarPlay", OP_ADD_UUID, &add_uuid_params(&CARPLAY_MARKER_UUID, 0)[..]),
    ] {
        setup(&mut sock, controller_index, name, opcode, params);
    }

    log(&format!("pairing agent running (numeric comparison only, in the pairing window; open now: {open})"));
    let mut buf = [0u8; 512];
    loop {
        if shutdown.load(Ordering::Relaxed) {
            return Ok(());
        }
        let n = match sock.read(&mut buf) {
            Ok(n) => n,
            Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => continue,
            Err(e) => return Err(e),
        };
        if n < 6 {
            continue;
        }
        let event = u16::from_le_bytes([buf[0], buf[1]]);
        let index = u16::from_le_bytes([buf[2], buf[3]]);
        let param_len = u16::from_le_bytes([buf[4], buf[5]]) as usize;
        if n < 6 + param_len || param_len < 6 {
            continue; // truncated or too short to contain a bdaddr -- ignore rather than panic
        }
        let params = &buf[6..6 + param_len];
        let bdaddr = &params[0..6];
        let addr_type = params[6.min(param_len - 1)];

        match event {
            EV_USER_CONFIRM_REQUEST => {
                let (hint, value) = if param_len >= 12 {
                    (params[7], u32::from_le_bytes([params[8], params[9], params[10], params[11]]))
                } else {
                    (1, 0)
                };
                let mut reply = Vec::with_capacity(7);
                reply.extend_from_slice(bdaddr);
                reply.push(addr_type);
                let who = <[u8; 6]>::try_from(bdaddr).map(|a| crate::phones::fmt_addr(&a)).unwrap_or_default();
                log(&format!("{who}: pairing request, code {value:06}, the phone shows it: {}", if hint == 0 { "yes" } else { "no (Just Works)" }));
                let op = match confirm(gate.load(Ordering::Relaxed), hint) {
                    Ok(()) => {
                        log(&format!("{who}: confirming pairing, code {value:06}"));
                        if let Ok(a) = bdaddr.try_into() { on_pairing(a, Some(value)); }
                        OP_USER_CONFIRM_REPLY
                    }
                    Err(why) => {
                        log(&format!("{who}: pairing refused: {why}"));
                        OP_USER_CONFIRM_NEG_REPLY
                    }
                };
                let _ = sock.write_all(&build_cmd(op, index, &reply));
            }
            // We show a code and ask for a yes (DisplayYesNo): a passkey or a PIN means a device that cannot show the
            // code, or an old one. Never accepted.
            EV_USER_PASSKEY_REQUEST | EV_PIN_CODE_REQUEST => {
                let mut reply = Vec::with_capacity(7);
                reply.extend_from_slice(bdaddr);
                reply.push(addr_type);
                let who = <[u8; 6]>::try_from(bdaddr).map(|a| crate::phones::fmt_addr(&a)).unwrap_or_default();
                log(&format!("{who}: pairing refused: {} pairing is not accepted", if event == EV_PIN_CODE_REQUEST { "PIN" } else { "passkey" }));
                let op = if event == EV_PIN_CODE_REQUEST { OP_PIN_CODE_NEG_REPLY } else { OP_USER_PASSKEY_NEG_REPLY };
                let _ = sock.write_all(&build_cmd(op, index, &reply));
            }
            EV_DEVICE_CONNECTED | EV_DEVICE_DISCONNECTED | EV_CONNECT_FAILED => {
                if let Ok(a) = <[u8; 6]>::try_from(bdaddr) {
                    // A failed link once per run of the same status (each page of a phone away from the car failed
                    // so); a link up or down always, which ends the run.
                    let code = params.get(7).copied();
                    let what = (event == EV_CONNECT_FAILED).then(|| format!("{:02x}", code.unwrap_or(0xff)));
                    let line = LINKS_SAID.lock().unwrap_or_else(|e| e.into_inner()).line(&a, "link", what.as_deref(), link_event(event, a, code));
                    if let Some(l) = line { println!("[bt] {l}"); }
                }
            }
            _ => {}
        }
    }
}

/// May a confirmation be given? Only while new pairings are wanted (`open`: the pairing window, or no phone known),
/// whether the phone shows the code (`hint` 0) or not (1, Just Works).
fn confirm(open: bool, _hint: u8) -> Result<(), &'static str> {
    if !open {
        return Err("not in the pairing window (Add phone on the Phones screen)");
    }
    Ok(())
}

/// Bondable and discoverable on or off (ui.rs: the pairing window opening or closing). Outside the window the kernel
/// itself refuses a phone that asks to bond.
pub fn set_bondable(index: u16, on: bool) {
    match open_mgmt_socket() {
        Ok(mut s) => {
            setup(&mut s, index, "SET_BONDABLE", OP_SET_BONDABLE, &[on as u8]);
            setup(&mut s, index, "SET_DISCOVERABLE", OP_SET_DISCOVERABLE, &[on as u8, 0, 0]);
        }
        Err(e) => log(&format!("pairing: no mgmt socket: {e}")),
    }
}

/// The link lines said again, counted rather than logged (crate::phones::Repeats).
static LINKS_SAID: std::sync::Mutex<crate::phones::Repeats> = std::sync::Mutex::new(crate::phones::Repeats::new());

/// A link event's log line. `code`: the disconnect reason (mgmt: 0 unknown, 1 timeout, 2 this side, 3 the phone) or
/// the failed connect's mgmt status (0x04 connect failed: a page timeout among others).
fn link_event(event: u16, addr: [u8; 6], code: Option<u8>) -> String {
    let who = crate::phones::fmt_addr(&addr);
    let code = code.unwrap_or(0xff);
    match event {
        EV_DEVICE_CONNECTED => format!("link up: {who}"),
        EV_DEVICE_DISCONNECTED => format!("link down: {who} ({})", match code {
            1 => "timeout", 2 => "ended by the car", 3 => "ended by the phone", _ => "reason unknown",
        }),
        _ => format!("link to {who} failed (mgmt status 0x{code:02x})"),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reply_status_reads_command_complete_for_the_right_opcode() {
        // Command Complete (0x0001), index 0, len 3, opcode 0x0010 (Add UUID), status 0x0a (Busy)
        let f = [0x01, 0x00, 0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x0a];
        assert_eq!(reply_status(&f, OP_ADD_UUID), Some(STATUS_BUSY));
        assert_eq!(reply_status(&f, OP_SET_POWERED), None);
        assert_eq!(reply_status(&f[..8], OP_ADD_UUID), None);
    }

    #[test]
    fn build_cmd_matches_mgmt_header_layout() {
        let cmd = build_cmd(OP_SET_POWERED, 0, &[1]);
        assert_eq!(cmd, vec![0x05, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01]);
    }

    #[test]
    fn link_events_read_as_log_lines() {
        let a = [0x03, 0x00, 0x00, 0x00, 0x0a, 0x02]; // kernel order: 02:0A:00:00:00:03 (made up)
        assert_eq!(link_event(EV_DEVICE_CONNECTED, a, Some(0)), "link up: 02:0A:00:00:00:03");
        assert_eq!(link_event(EV_DEVICE_DISCONNECTED, a, Some(3)), "link down: 02:0A:00:00:00:03 (ended by the phone)");
        assert_eq!(link_event(EV_CONNECT_FAILED, a, Some(4)), "link to 02:0A:00:00:00:03 failed (mgmt status 0x04)");
    }

    #[test]
    fn pairing_only_in_the_window_and_only_with_a_code() {
        assert!(confirm(true, 0).is_ok());
        assert!(confirm(false, 0).is_err(), "outside the pairing window");
        assert!(confirm(true, 1).is_ok(), "Just Works, inside the window");
        assert!(confirm(false, 1).is_err());
        assert_eq!(add_uuid_params(&IAP2_SERVICE_UUID, 0)[16], 0);
    }

    #[test]
    fn build_cmd_with_empty_params() {
        let cmd = build_cmd(OP_SET_SSP, 2, &[]);
        assert_eq!(cmd, vec![0x0B, 0x00, 0x02, 0x00, 0x00, 0x00]);
    }
}
