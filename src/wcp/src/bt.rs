//! Bluetooth pieces carplayd does not provide: remembered pairings, the last phone, and opening the
//! iAP2 link from the car. Reports from a comparable head-unit project say an iPhone waits for the
//! car to open iAP2 when the car made the Bluetooth connection.
use std::fs::{self, File};
use std::io::{self, Read, Write};
use std::mem::size_of;
use std::os::fd::{AsRawFd, FromRawFd};
use std::os::unix::fs::OpenOptionsExt;

const AF_BLUETOOTH: i32 = 31;
const BTPROTO_L2CAP: i32 = 0;
const BTPROTO_HCI: i32 = 1;
const BTPROTO_RFCOMM: i32 = 3;
const SOL_BLUETOOTH: i32 = 274;
const BT_SECURITY: i32 = 4;
const BT_SECURITY_MEDIUM: u8 = 2; // authenticated and encrypted, with the stored link key
const KEYS: &str = "/storage/data/wcp/bt-keys";
const LAST_PHONE: &str = "/storage/data/wcp/last-phone";
const OP_LOAD_LINK_KEYS: u16 = 0x0012;
const OP_UNPAIR_DEVICE: u16 = 0x001B;
const EV_NEW_LINK_KEY: u16 = 0x0009;
const KEY_SIZE: usize = 25;
const IAP2_UUID: [u8; 16] = [0, 0, 0, 0, 0xde, 0xca, 0xfa, 0xde, 0xde, 0xca, 0xde, 0xaf, 0xde, 0xca, 0xca, 0xff];
/// The phone-side iAP2 UUID (…decacafe; the accessory side is …decacaff). On the radio the iPhone answered a
/// search for the accessory UUID with an empty list (07000100050002350000), so look for this one first.
const IAP2_DEVICE_UUID: [u8; 16] = [0, 0, 0, 0, 0xde, 0xca, 0xfa, 0xde, 0xde, 0xca, 0xde, 0xaf, 0xde, 0xca, 0xca, 0xfe];

#[repr(C)]
#[derive(Clone, Copy)]
struct SockaddrRc { family: u16, bdaddr: [u8; 6], channel: u8 }
#[repr(C)]
struct SockaddrL2 { family: u16, psm: u16, bdaddr: [u8; 6], cid: u16, bdaddr_type: u8 }
#[repr(C)]
struct SockaddrHci { family: u16, dev: u16, channel: u16 }
#[repr(C)]
struct BtSecurity { level: u8, key_size: u8 }

fn log(m: &str) { println!("[bt] {m}"); }

pub fn private_write(path: &str, data: &[u8]) -> io::Result<()> {
    let tmp = format!("{path}.tmp");
    let mut f = fs::OpenOptions::new().write(true).create(true).truncate(true).mode(0o600).open(&tmp)?;
    f.write_all(data)?;
    f.sync_all()?;
    fs::rename(tmp, path)
}

fn socket(kind: i32, proto: i32) -> io::Result<File> {
    let fd = unsafe { libc::socket(AF_BLUETOOTH, kind, proto) };
    if fd < 0 { return Err(io::Error::last_os_error()); }
    Ok(unsafe { File::from_raw_fd(fd) })
}

fn connect_to<T>(s: &File, addr: &T) -> io::Result<()> {
    let r = unsafe { libc::connect(s.as_raw_fd(), addr as *const T as *const libc::sockaddr, size_of::<T>() as u32) };
    if r < 0 { Err(io::Error::last_os_error()) } else { Ok(()) }
}

pub fn peer_of(s: &File) -> Option<[u8; 6]> {
    let mut a: SockaddrRc = unsafe { std::mem::zeroed() };
    let mut n = size_of::<SockaddrRc>() as u32;
    let r = unsafe { libc::getpeername(s.as_raw_fd(), &mut a as *mut SockaddrRc as *mut libc::sockaddr, &mut n) };
    (r == 0).then_some(a.bdaddr)
}

pub fn last_phone() -> Option<[u8; 6]> {
    fs::read(LAST_PHONE).ok()?.try_into().ok()
}

/// ServiceSearchAttribute request for the iAP2 UUID, asking for every attribute.
#[cfg(test)]
pub fn sdp_request() -> Vec<u8> { sdp_request_for(&IAP2_UUID) }

pub fn sdp_request_for(uuid: &[u8; 16]) -> Vec<u8> {
    let mut p = vec![0x35, 0x11, 0x1c];
    p.extend_from_slice(uuid);
    p.extend_from_slice(&[0x04, 0x00, 0x35, 0x05, 0x0a, 0x00, 0x00, 0xff, 0xff, 0x00]);
    let mut pdu = vec![0x06, 0x00, 0x01, 0, p.len() as u8];
    pdu.extend_from_slice(&p);
    pdu
}

/// The RFCOMM channel in an SDP reply: UUID16 0x0003 followed by a uint8.
pub fn rfcomm_channel(reply: &[u8]) -> Option<u8> {
    if reply.first() != Some(&0x07) { return None; }
    reply.windows(5).find(|w| w[..4] == [0x19, 0x00, 0x03, 0x08]).map(|w| w[4]).filter(|c| (1..=30).contains(c))
}

/// Find the phone's iAP2 service and open RFCOMM to it.
pub fn connect_phone(addr: [u8; 6]) -> io::Result<File> {
    let mut s = socket(libc::SOCK_SEQPACKET, BTPROTO_L2CAP)?;
    let timeout = libc::timeval { tv_sec: 8, tv_usec: 0 };
    unsafe { libc::setsockopt(s.as_raw_fd(), libc::SOL_SOCKET, libc::SO_RCVTIMEO, &timeout as *const _ as *const libc::c_void, size_of::<libc::timeval>() as u32) };
    connect_to(&s, &SockaddrL2 { family: AF_BLUETOOTH as u16, psm: 1, bdaddr: addr, cid: 0, bdaddr_type: 0 })?;
    let mut b = [0u8; 1024];
    let mut channel = None;
    let mut replies = Vec::new();
    for (i, uuid) in [IAP2_DEVICE_UUID, IAP2_UUID].iter().enumerate() {
        let mut req = sdp_request_for(uuid);
        req[2] = i as u8 + 1; // transaction ID
        s.write_all(&req)?;
        let n = s.read(&mut b)?;
        replies.push(crate::control::hex(&b[..n.min(96)]));
        channel = rfcomm_channel(&b[..n]);
        if channel.is_some() { break; }
    }
    drop(s);
    // The radio has needed a manual Bluetooth connect each start: keep the phone's replies to see why.
    // NotFound: the phone answers but has no iAP2 service, so it is no iPhone (android.rs tries it next).
    let channel = channel.ok_or_else(|| {
        io::Error::new(io::ErrorKind::NotFound, format!("phone has no iAP2 service record (replies {})", replies.join(" / ")))
    })?;
    log(&format!("phone's iAP2 service is on RFCOMM channel {channel}"));
    let c = socket(libc::SOCK_STREAM, BTPROTO_RFCOMM)?;
    connect_to(&c, &SockaddrRc { family: AF_BLUETOOTH as u16, bdaddr: addr, channel })?;
    Ok(c)
}

/// ServiceSearchAttribute for a 16-bit service class, asking for every attribute.
pub fn sdp_request_for16(uuid: u16) -> Vec<u8> {
    let mut p = vec![0x35, 0x03, 0x19, (uuid >> 8) as u8, uuid as u8];
    p.extend_from_slice(&[0x04, 0x00, 0x35, 0x05, 0x0a, 0x00, 0x00, 0xff, 0xff, 0x00]);
    let mut pdu = vec![0x06, 0x00, 0x01, 0, p.len() as u8];
    pdu.extend_from_slice(&p);
    pdu
}

/// The RFCOMM channel of the phone's service `uuid`, from its SDP server. NotFound when it has none.
pub fn find_channel16(addr: [u8; 6], uuid: u16) -> io::Result<u8> {
    let mut s = socket(libc::SOCK_SEQPACKET, BTPROTO_L2CAP)?;
    let timeout = libc::timeval { tv_sec: 8, tv_usec: 0 };
    unsafe { libc::setsockopt(s.as_raw_fd(), libc::SOL_SOCKET, libc::SO_RCVTIMEO, &timeout as *const _ as *const libc::c_void, size_of::<libc::timeval>() as u32) };
    connect_to(&s, &SockaddrL2 { family: AF_BLUETOOTH as u16, psm: 1, bdaddr: addr, cid: 0, bdaddr_type: 0 })?;
    s.write_all(&sdp_request_for16(uuid))?;
    let mut b = [0u8; 1024];
    let n = s.read(&mut b)?;
    rfcomm_channel(&b[..n]).ok_or_else(|| {
        io::Error::new(io::ErrorKind::NotFound, format!("no 0x{uuid:04X} service (reply {})", crate::control::hex(&b[..n.min(48)])))
    })
}

/// Android Auto's nudge (android.rs): RFCOMM to the phone's Headset Audio Gateway, encrypted, closed at once.
/// Returns its channel.
/// The phone's headset gateway, opened: the link (the caller holds it, android.rs) and its channel.
pub fn nudge_headset(addr: [u8; 6]) -> io::Result<(File, u8)> {
    let channel = find_channel16(addr, crate::android::HSP_AG)?;
    let c = socket(libc::SOCK_STREAM, BTPROTO_RFCOMM)?;
    let sec = BtSecurity { level: BT_SECURITY_MEDIUM, key_size: 0 };
    unsafe { libc::setsockopt(c.as_raw_fd(), SOL_BLUETOOTH, BT_SECURITY, &sec as *const BtSecurity as *const libc::c_void, size_of::<BtSecurity>() as u32) };
    connect_to(&c, &SockaddrRc { family: AF_BLUETOOTH as u16, bdaddr: addr, channel })?;
    Ok((c, channel))
}

/// An RFCOMM listener on `channel` that accepts only authenticated, encrypted links (BT_SECURITY medium, set on the
/// listening socket so every accepted one inherits it): a device that never paired with the car, even one without
/// Secure Simple Pairing, has to pair first, and the pairing agent refuses that outside the pairing window. With the
/// default (low) security such a device connected with no pairing at all and was handed the Wi-Fi password.
/// The listener stays open across accepts (a new one per accept left moments when a phone's call was refused).
pub fn listen(channel: u8) -> io::Result<File> {
    let s = socket(libc::SOCK_STREAM, BTPROTO_RFCOMM)?;
    let sec = BtSecurity { level: BT_SECURITY_MEDIUM, key_size: 0 };
    if unsafe { libc::setsockopt(s.as_raw_fd(), SOL_BLUETOOTH, BT_SECURITY, &sec as *const BtSecurity as *const libc::c_void, size_of::<BtSecurity>() as u32) } < 0 {
        return Err(io::Error::last_os_error());
    }
    let a = SockaddrRc { family: AF_BLUETOOTH as u16, bdaddr: [0; 6], channel };
    if unsafe { libc::bind(s.as_raw_fd(), &a as *const SockaddrRc as *const libc::sockaddr, size_of::<SockaddrRc>() as u32) } < 0 {
        return Err(io::Error::last_os_error());
    }
    if unsafe { libc::listen(s.as_raw_fd(), 4) } < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(s)
}

/// The next link on a listener from `listen`, with its phone's address.
pub fn accept(listener: &File) -> io::Result<(File, Option<[u8; 6]>)> {
    loop {
        let c = unsafe { libc::accept(listener.as_raw_fd(), std::ptr::null_mut(), std::ptr::null_mut()) };
        if c >= 0 {
            let f = unsafe { File::from_raw_fd(c) };
            let peer = peer_of(&f);
            return Ok((f, peer));
        }
        let e = io::Error::last_os_error();
        if e.kind() != io::ErrorKind::Interrupted {
            return Err(e);
        }
    }
}

fn mgmt_socket() -> io::Result<File> {
    let s = socket(libc::SOCK_RAW, BTPROTO_HCI)?;
    let a = SockaddrHci { family: AF_BLUETOOTH as u16, dev: 0xffff, channel: 3 };
    let r = unsafe { libc::bind(s.as_raw_fd(), &a as *const SockaddrHci as *const libc::sockaddr, size_of::<SockaddrHci>() as u32) };
    if r < 0 { return Err(io::Error::last_os_error()); }
    Ok(s)
}

pub fn load_keys_command(index: u16, keys: &[u8]) -> Vec<u8> {
    let usable = keys.len() - keys.len() % KEY_SIZE;
    let mut c = OP_LOAD_LINK_KEYS.to_le_bytes().to_vec();
    c.extend_from_slice(&index.to_le_bytes());
    c.extend_from_slice(&((3 + usable) as u16).to_le_bytes());
    c.push(0);
    c.extend_from_slice(&((usable / KEY_SIZE) as u16).to_le_bytes());
    c.extend_from_slice(&keys[..usable]);
    c
}

/// Replace any stored key for the same phone, keeping at most eight phones.
pub fn merge_key(keys: &[u8], new: &[u8]) -> Vec<u8> {
    let mut out: Vec<u8> = keys.chunks_exact(KEY_SIZE).filter(|k| k[..6] != new[..6]).flatten().copied().collect();
    out.extend_from_slice(new);
    let extra = out.len().saturating_sub(8 * KEY_SIZE);
    out.drain(..extra);
    out
}

/// The stored keys without this phone's.
pub fn drop_key(keys: &[u8], addr: &[u8; 6]) -> Vec<u8> {
    keys.chunks_exact(KEY_SIZE).filter(|k| k[..6] != addr[..]).flatten().copied().collect()
}

/// mgmt Unpair Device: BR/EDR address, and drop the link if it is up.
pub fn unpair_command(index: u16, addr: &[u8; 6]) -> Vec<u8> {
    let mut c = OP_UNPAIR_DEVICE.to_le_bytes().to_vec();
    c.extend_from_slice(&index.to_le_bytes());
    c.extend_from_slice(&8u16.to_le_bytes());
    c.extend_from_slice(addr);
    c.push(0); // BR/EDR
    c.push(1); // disconnect
    c
}

/// Forget a phone's pairing: in the saved keys, the kernel's copy and the last-phone note.
pub fn forget(index: u16, addr: &[u8; 6]) {
    let keys = fs::read(KEYS).unwrap_or_default();
    let left = drop_key(&keys, addr);
    if left.len() != keys.len() {
        match private_write(KEYS, &left) {
            Ok(()) => log("removed pairing"),
            Err(e) => log(&format!("cannot remove pairing: {e}")),
        }
    }
    if last_phone().as_ref() == Some(addr) { let _ = fs::remove_file(LAST_PHONE); }
    match mgmt_socket().and_then(|mut s| s.write_all(&unpair_command(index, addr))) {
        Ok(()) => log("unpaired in the kernel"),
        Err(e) => log(&format!("cannot unpair in the kernel: {e}")),
    }
}

/// Phones with a stored pairing.
pub fn paired_phones() -> Vec<[u8; 6]> {
    fs::read(KEYS).unwrap_or_default().chunks_exact(KEY_SIZE).filter_map(|k| k[..6].try_into().ok()).collect()
}

/// Restore pairings, then keep saving new ones. Without this a phone must pair again every boot.
/// `allow` says whether a key for that phone may be kept (a phone the car knows, or new pairings open); `on_new`
/// hears each newly paired phone.
/// How a pairing went, from its link key's type (HCI Link Key Notification). The kernel answers a Just Works pairing
/// by itself, without asking the pairing agent, when neither side asks for protection against an eavesdropper; so
/// the key's type is the only record of whether the phone showed a code (an iPhone paired with no agent request,
/// car 2026-12-13).
pub fn key_kind(t: u8) -> &'static str {
    match t {
        0x04 | 0x07 => "Just Works: no code was shown",
        0x05 | 0x08 => "a code was compared",
        0x00 => "a PIN (legacy pairing)",
        _ => "another kind of key",
    }
}

pub fn keep_link_keys(index: u16, allow: impl Fn(&[u8; 6]) -> bool + Send + 'static, on_new: impl Fn([u8; 6]) + Send + 'static) -> io::Result<()> {
    let mut s = mgmt_socket()?;
    let keys = fs::read(KEYS).unwrap_or_default();
    s.write_all(&load_keys_command(index, &keys))?;
    // The kernel's answer: if it refuses the keys, every phone would have to pair again, so say so.
    let set_timeout = |s: &File, on: bool| {
        let t = libc::timeval { tv_sec: if on { 2 } else { 0 }, tv_usec: 0 };
        unsafe { libc::setsockopt(s.as_raw_fd(), libc::SOL_SOCKET, libc::SO_RCVTIMEO, &t as *const _ as *const libc::c_void, size_of::<libc::timeval>() as u32) };
    };
    set_timeout(&s, true);
    let mut status = None;
    let mut b = [0u8; 512];
    for _ in 0..10 {
        let Ok(n) = s.read(&mut b) else { break };
        let ev = u16::from_le_bytes([b[0], b[1]]);
        if n >= 9 && (ev == 0x0001 || ev == 0x0002) && u16::from_le_bytes([b[6], b[7]]) == OP_LOAD_LINK_KEYS {
            status = Some(b[8]);
            break;
        }
    }
    set_timeout(&s, false);
    match status {
        Some(0) => log(&format!("restored {} paired phone(s)", keys.len() / KEY_SIZE)),
        Some(st) => log(&format!("the kernel refused the {} stored pairing(s): mgmt status 0x{st:02x}", keys.len() / KEY_SIZE)),
        None => log(&format!("{} stored pairing(s) sent; no answer from the kernel", keys.len() / KEY_SIZE)),
    }
    std::thread::spawn(move || {
        let mut b = [0u8; 512];
        while let Ok(n) = s.read(&mut b) {
            if n >= 6 + 1 + KEY_SIZE && u16::from_le_bytes([b[0], b[1]]) == EV_NEW_LINK_KEY && u16::from_le_bytes([b[2], b[3]]) == index {
                let Ok(a) = <[u8; 6]>::try_from(&b[7..13]) else { continue };
                // The kernel's own word: a key not meant to be stored (a pairing without bonding) is not.
                if b[6] == 0 {
                    log(&format!("{}: a link key not to be stored (no bonding)", crate::phones::fmt_addr(&a)));
                    continue;
                }
                if !allow(&a) {
                    log(&format!("{}: a new link key outside the pairing window, for a phone the car does not know: not kept", crate::phones::fmt_addr(&a)));
                    continue;
                }
                // From the file, not memory: a phone may have been forgotten since (forget).
                let keys = merge_key(&fs::read(KEYS).unwrap_or_default(), &b[7..7 + KEY_SIZE]);
                match private_write(KEYS, &keys) {
                    Ok(()) => log(&format!("saved pairing: {} ({})", crate::phones::fmt_addr(&a), key_kind(b[14]))),
                    Err(e) => log(&format!("cannot save pairing: {e}")),
                }
                on_new(a);
            }
        }
    });
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn sdp_request_lengths_are_consistent() {
        let r = sdp_request();
        assert_eq!(r[0], 6);
        assert_eq!(r[4] as usize, r.len() - 5);
        assert_eq!(&r[8..24], &IAP2_UUID);
    }
    #[test]
    fn a_16_bit_search_for_the_headset_gateway() {
        let r = sdp_request_for16(0x1112);
        assert_eq!(&r[..5], &[0x06, 0x00, 0x01, 0x00, 0x0f]);
        assert_eq!(&r[5..10], &[0x35, 0x03, 0x19, 0x11, 0x12]);
        assert_eq!(r[4] as usize, r.len() - 5);
    }
    #[test]
    fn finds_channel_in_reply() {
        let r = [7, 0, 1, 0, 9, 0x35, 5, 0x19, 0, 3, 8, 12, 0];
        assert_eq!(rfcomm_channel(&r), Some(12));
        assert_eq!(rfcomm_channel(&[1, 0, 1]), None);
    }
    #[test]
    fn link_keys_are_replaced_and_limited() {
        let k = |a: u8, v: u8| { let mut x = vec![v; KEY_SIZE]; x[..6].fill(a); x };
        let mut s = merge_key(&k(1, 1), &k(2, 2));
        s = merge_key(&s, &k(1, 3));
        assert_eq!(s.len(), 2 * KEY_SIZE);
        assert_eq!(s[KEY_SIZE + 6], 3);
        for i in 3..20 { s = merge_key(&s, &k(i, i)); }
        assert_eq!(s.len(), 8 * KEY_SIZE);
    }
    #[test]
    fn forgotten_key_is_dropped() {
        let k = |a: u8| { let mut x = vec![a; KEY_SIZE]; x[..6].fill(a); x };
        let s = [k(1), k(2), k(3)].concat();
        let left = drop_key(&s, &[2; 6]);
        assert_eq!(left, [k(1), k(3)].concat());
        assert_eq!(drop_key(&left, &[9; 6]), left);
    }
    #[test]
    fn unpair_command_layout() {
        let c = unpair_command(0, &[1, 2, 3, 4, 5, 6]);
        assert_eq!(&c[..2], &[0x1b, 0]);
        assert_eq!(u16::from_le_bytes([c[4], c[5]]), 8);
        assert_eq!(&c[6..], &[1, 2, 3, 4, 5, 6, 0, 1]);
    }
    #[test]
    fn load_command_header() {
        let c = load_keys_command(0, &[0; KEY_SIZE]);
        assert_eq!(&c[..2], &[0x12, 0]);
        assert_eq!(u16::from_le_bytes([c[4], c[5]]) as usize, 3 + KEY_SIZE);
        assert_eq!(&c[7..9], &[1, 0]);
    }
}
