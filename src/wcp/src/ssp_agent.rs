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
const OP_ADD_UUID: u16 = 0x0010;
const OP_PIN_CODE_REPLY: u16 = 0x0016;
const OP_USER_CONFIRM_REPLY: u16 = 0x001C;
const OP_USER_PASSKEY_REPLY: u16 = 0x001E;

// mgmt event codes.
const EV_PIN_CODE_REQUEST: u16 = 0x000E;
const EV_USER_CONFIRM_REQUEST: u16 = 0x000F;
const EV_USER_PASSKEY_REQUEST: u16 = 0x0010;

const IO_CAP_DISPLAY_YES_NO: u8 = 0x01;

/// The same bytes bt_bringup.rs advertises (from a real CarPlay adapter's capture), as stored in EIR.
const IAP2_SERVICE_UUID: [u8; 16] =
    [0x00, 0x00, 0x00, 0x00, 0xde, 0xca, 0xfa, 0xde, 0xde, 0xca, 0xde, 0xaf, 0xde, 0xca, 0xca, 0xff];
const CARPLAY_MARKER_UUID: [u8; 16] =
    [0xd3, 0x1f, 0xbf, 0x50, 0x5d, 0x57, 0x27, 0x97, 0xa2, 0x40, 0x41, 0xcd, 0x48, 0x43, 0x88, 0xec];

/// mgmt Add UUID parameters: the UUID as stored, then the service-class hint (none).
fn add_uuid_params(uuid: &[u8; 16]) -> Vec<u8> {
    let mut p = uuid.to_vec();
    p.push(0);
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
pub fn run(controller_index: u16, shutdown: &AtomicBool) -> std::io::Result<()> {
    let mut sock = open_mgmt_socket()?;

    for (name, opcode, params) in [
        ("SET_POWERED", OP_SET_POWERED, &[1u8][..]),
        ("SET_BONDABLE", OP_SET_BONDABLE, &[1u8][..]),
        ("SET_CONNECTABLE", OP_SET_CONNECTABLE, &[1u8][..]),
        // General discoverable, no timeout. Newer kernels reset the scan mode on SET_CONNECTABLE, undoing
        // bt_bringup's `hciconfig piscan`; on 3.14 this matches what piscan already set.
        ("SET_DISCOVERABLE", OP_SET_DISCOVERABLE, &[1u8, 0, 0][..]),
        ("SET_SSP", OP_SET_SSP, &[1u8][..]),
        ("SET_IO_CAPABILITY", OP_SET_IO_CAPABILITY, &[IO_CAP_DISPLAY_YES_NO][..]),
        ("ADD_UUID iAP2", OP_ADD_UUID, &add_uuid_params(&IAP2_SERVICE_UUID)[..]),
        ("ADD_UUID CarPlay", OP_ADD_UUID, &add_uuid_params(&CARPLAY_MARKER_UUID)[..]),
    ] {
        setup(&mut sock, controller_index, name, opcode, params);
    }

    log("pairing agent running (numeric comparison, auto-confirm; iAP2 and CarPlay UUIDs registered)");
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
                let value = if param_len >= 12 {
                    u32::from_le_bytes([params[8], params[9], params[10], params[11]])
                } else {
                    0
                };
                log(&format!("auto-confirming pairing request, code {value:06}"));
                let mut reply = Vec::with_capacity(7);
                reply.extend_from_slice(bdaddr);
                reply.push(addr_type);
                let cmd = build_cmd(OP_USER_CONFIRM_REPLY, index, &reply);
                let _ = sock.write_all(&cmd);
            }
            EV_USER_PASSKEY_REQUEST => {
                log("auto-replying passkey 0");
                let mut reply = Vec::with_capacity(11);
                reply.extend_from_slice(bdaddr);
                reply.push(addr_type);
                reply.extend_from_slice(&0u32.to_le_bytes());
                let cmd = build_cmd(OP_USER_PASSKEY_REPLY, index, &reply);
                let _ = sock.write_all(&cmd);
            }
            EV_PIN_CODE_REQUEST => {
                log("auto-replying PIN 0000");
                let pin = b"0000";
                let mut reply = Vec::with_capacity(6 + 1 + 1 + 16);
                reply.extend_from_slice(bdaddr);
                reply.push(addr_type);
                reply.push(pin.len() as u8);
                reply.extend_from_slice(pin);
                reply.resize(6 + 1 + 1 + 16, 0); // pin_code is a fixed 16-byte field, zero-padded
                let cmd = build_cmd(OP_PIN_CODE_REPLY, index, &reply);
                let _ = sock.write_all(&cmd);
            }
            _ => {}
        }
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
    fn build_cmd_with_empty_params() {
        let cmd = build_cmd(OP_SET_SSP, 2, &[]);
        assert_eq!(cmd, vec![0x0B, 0x00, 0x02, 0x00, 0x00, 0x00]);
    }
}
