//! The SDP server: carplayd's `sdp_server.rs` (one record, any search answered with it), grown to hold the
//! Android Auto records too (android.rs) and to answer a search with the records it matches.
//!
//! - **Records:** the iAP2 "Wireless iAPv2" record first, byte for byte as carplayd serves it; then, with Android
//!   Auto on, the "AA Wireless" record (RFCOMM channel 8) and a Headset record (android.rs).
//! - **Searches:** a record matches when it holds every UUID of the search pattern, anywhere in its attributes
//!   (16- and 32-bit UUIDs read as 128-bit ones on the Bluetooth base). A search that matches nothing gets the
//!   iAP2 record, as before, so an iPhone's search is answered exactly as carplayd answered it.
//! - **Attributes:** every attribute of a record is served, whatever the request's attribute list, as carplayd
//!   does.
//! - **Continuations:** carplayd's 2-byte offset cookie into the response.
use std::io::{Read, Write};
use std::os::fd::FromRawFd;
use std::sync::atomic::{AtomicBool, Ordering};

const AF_BLUETOOTH: libc::sa_family_t = 31;
const BTPROTO_L2CAP: libc::c_int = 0;
const SDP_PSM: u16 = 0x0001;

#[repr(C)]
#[derive(Clone, Copy)]
struct SockaddrL2 {
    l2_family: libc::sa_family_t,
    l2_psm: u16,
    l2_bdaddr: [u8; 6],
    l2_cid: u16,
    l2_bdaddr_type: u8,
}

const SDP_ERROR_RSP: u8 = 0x01;
const SDP_SVC_SEARCH_REQ: u8 = 0x02;
const SDP_SVC_SEARCH_RSP: u8 = 0x03;
const SDP_SVC_ATTR_REQ: u8 = 0x04;
const SDP_SVC_ATTR_RSP: u8 = 0x05;
const SDP_SVC_SEARCH_ATTR_REQ: u8 = 0x06;
const SDP_SVC_SEARCH_ATTR_RSP: u8 = 0x07;
const SDP_E_INVALID_HANDLE: u16 = 0x0002;
const SDP_E_INVALID_SYNTAX: u16 = 0x0003;
const SDP_E_INVALID_PDU_SIZE: u16 = 0x0004;
const SDP_E_INVALID_CONTINUE: u16 = 0x0005;

pub const IAP2_HANDLE: u32 = 0x0001_0000;
/// The Bluetooth base UUID, 0000xxxx-0000-1000-8000-00805f9b34fb.
const BASE: [u8; 16] = [0, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0x80, 0x5f, 0x9b, 0x34, 0xfb];

fn log(m: &str) {
    println!("[sdp] {m}");
}

/// A request's line, once per run: phones ask the same few things at every connection, and each answer was logged
/// again (a few lines per connection, none new). Up to 64 different ones; then none.
fn log_request(m: String) {
    static SEEN: std::sync::Mutex<Vec<String>> = std::sync::Mutex::new(Vec::new());
    let mut seen = SEEN.lock().unwrap_or_else(|e| e.into_inner());
    if seen.len() >= 64 || seen.contains(&m) {
        return;
    }
    log(&format!("{m} (logged once a run)"));
    seen.push(m);
}

// ---- data elements ------------------------------------------------------------------------------------------

/// A data-element sequence around `items`.
pub fn seq(items: &[Vec<u8>]) -> Vec<u8> {
    let body: Vec<u8> = items.concat();
    let mut v = if body.len() < 256 { vec![0x35, body.len() as u8] } else { vec![0x36, (body.len() >> 8) as u8, body.len() as u8] };
    v.extend_from_slice(&body);
    v
}
pub fn u8de(x: u8) -> Vec<u8> { vec![0x08, x] }
pub fn u16de(x: u16) -> Vec<u8> { vec![0x09, (x >> 8) as u8, x as u8] }
pub fn u32de(x: u32) -> Vec<u8> { let mut v = vec![0x0a]; v.extend_from_slice(&x.to_be_bytes()); v }
pub fn uuid16(x: u16) -> Vec<u8> { vec![0x19, (x >> 8) as u8, x as u8] }
pub fn uuid128(u: &[u8; 16]) -> Vec<u8> { let mut v = vec![0x1c]; v.extend_from_slice(u); v }
pub fn text(s: &str) -> Vec<u8> { let mut v = vec![0x25, s.len() as u8]; v.extend_from_slice(s.as_bytes()); v }
pub fn boolean(b: bool) -> Vec<u8> { vec![0x28, b as u8] }

/// A record: its handle and its attribute list (a sequence of id, value pairs; attribute 0 the handle).
#[derive(Clone, Debug, PartialEq)]
pub struct Record {
    pub handle: u32,
    pub attrs: Vec<u8>,
}

impl Record {
    /// `pairs` without the handle, which comes first.
    pub fn new(handle: u32, pairs: &[(u16, Vec<u8>)]) -> Record {
        let mut items = vec![u16de(0), u32de(handle)];
        for (id, v) in pairs {
            items.push(u16de(*id));
            items.push(v.clone());
        }
        Record { handle, attrs: seq(&items) }
    }

    /// Every UUID in the record, as 128-bit ones.
    pub fn uuids(&self) -> Vec<[u8; 16]> {
        let mut out = Vec::new();
        walk(&self.attrs, &mut out);
        out
    }
}

/// One data element's header: (header length, data length).
fn de_parse(p: &[u8]) -> Option<(usize, usize)> {
    let desc = *p.first()?;
    let (typ, siz) = (desc >> 3, desc & 0x07);
    let (hl, dl) = match siz {
        0 => (1, if typ == 0 { 0 } else { 1 }),
        1 => (1, 2),
        2 => (1, 4),
        3 => (1, 8),
        4 => (1, 16),
        5 => (2, *p.get(1)? as usize),
        6 => (3, ((*p.get(1)? as usize) << 8) | *p.get(2)? as usize),
        7 => (5, u32::from_be_bytes(p.get(1..5)?.try_into().ok()?) as usize),
        _ => return None,
    };
    (hl + dl <= p.len()).then_some((hl, dl))
}

fn to128(d: &[u8]) -> Option<[u8; 16]> {
    let mut u = BASE;
    match d.len() {
        2 => u[2..4].copy_from_slice(d),
        4 => u[..4].copy_from_slice(d),
        16 => u.copy_from_slice(d),
        _ => return None,
    }
    Some(u)
}

/// The UUIDs in a run of data elements, into sequences and alternatives.
fn walk(mut p: &[u8], out: &mut Vec<[u8; 16]>) {
    while let Some((hl, dl)) = de_parse(p) {
        let typ = p[0] >> 3;
        let d = &p[hl..hl + dl];
        match typ {
            3 => out.extend(to128(d)),
            6 | 7 => walk(d, out),
            _ => {}
        }
        p = &p[hl + dl..];
    }
}

/// The records a search pattern (a sequence of UUIDs) selects, in order; the first record when none matches.
pub fn select<'a>(records: &'a [Record], pattern: &[u8]) -> Vec<&'a Record> {
    let mut want = Vec::new();
    walk(pattern, &mut want);
    let hits: Vec<&Record> = records.iter().filter(|r| { let have = r.uuids(); want.iter().all(|u| have.contains(u)) }).collect();
    if hits.is_empty() { records.iter().take(1).collect() } else { hits }
}

// ---- requests -----------------------------------------------------------------------------------------------

struct Cur<'a> {
    p: &'a [u8],
    off: usize,
}

impl<'a> Cur<'a> {
    fn u16(&mut self) -> Option<u16> {
        let v = u16::from_be_bytes(self.p.get(self.off..self.off + 2)?.try_into().ok()?);
        self.off += 2;
        Some(v)
    }
    fn u32(&mut self) -> Option<u32> {
        let v = u32::from_be_bytes(self.p.get(self.off..self.off + 4)?.try_into().ok()?);
        self.off += 4;
        Some(v)
    }
    /// One whole data element.
    fn de(&mut self) -> Option<&'a [u8]> {
        let (hl, dl) = de_parse(self.p.get(self.off..)?)?;
        let d = &self.p[self.off..self.off + hl + dl];
        self.off += hl + dl;
        Some(d)
    }
    fn continuation(&mut self) -> Option<usize> {
        let info = *self.p.get(self.off)?;
        self.off += 1;
        if self.off + info as usize > self.p.len() {
            return None;
        }
        match info {
            0 => Some(0),
            2 => {
                let v = u16::from_be_bytes(self.p.get(self.off..self.off + 2)?.try_into().ok()?);
                self.off += 2;
                Some(v as usize)
            }
            _ => None,
        }
    }
}

fn pdu(id: u8, tid: u16, params: &[u8]) -> Vec<u8> {
    let mut b = vec![id];
    b.extend_from_slice(&tid.to_be_bytes());
    b.extend_from_slice(&(params.len() as u16).to_be_bytes());
    b.extend_from_slice(params);
    b
}

fn error(tid: u16, code: u16) -> Vec<u8> {
    log(&format!("error response code=0x{code:04x}"));
    pdu(SDP_ERROR_RSP, tid, &code.to_be_bytes())
}

/// An attribute-list response: ByteCount, a chunk of `blob` from `offset`, the continuation state.
fn attr_blob(resp: u8, tid: u16, blob: &[u8], offset: usize, maxbytes: u16) -> Vec<u8> {
    if offset > blob.len() {
        return error(tid, SDP_E_INVALID_CONTINUE);
    }
    let remaining = blob.len() - offset;
    let mut chunk = remaining;
    if maxbytes != 0 && chunk > maxbytes as usize {
        chunk = maxbytes as usize;
    }
    if chunk == 0 && remaining > 0 {
        chunk = 1;
    }
    let next = offset + chunk;
    let mut p = (chunk as u16).to_be_bytes().to_vec();
    p.extend_from_slice(&blob[offset..next]);
    if next < blob.len() {
        p.push(0x02);
        p.extend_from_slice(&(next as u16).to_be_bytes());
    } else {
        p.push(0x00);
    }
    pdu(resp, tid, &p)
}

/// The response to one request PDU.
pub fn answer(records: &[Record], req: &[u8]) -> Option<Vec<u8>> {
    if req.len() < 5 {
        log(&format!("runt PDU ({} bytes)", req.len()));
        return None;
    }
    let (id, tid) = (req[0], u16::from_be_bytes([req[1], req[2]]));
    let plen = u16::from_be_bytes([req[3], req[4]]) as usize;
    if plen + 5 > req.len() {
        return Some(error(tid, SDP_E_INVALID_PDU_SIZE));
    }
    let mut c = Cur { p: &req[5..5 + plen], off: 0 };
    let bad = || Some(error(tid, SDP_E_INVALID_SYNTAX));
    match id {
        SDP_SVC_SEARCH_REQ => {
            let Some(pattern) = c.de() else { return bad() };
            let Some(max) = c.u16() else { return bad() };
            if c.continuation().is_none() {
                return Some(error(tid, SDP_E_INVALID_CONTINUE));
            }
            let hits: Vec<&Record> = select(records, pattern).into_iter().take(max.max(1) as usize).collect();
            log_request(format!("ServiceSearchRequest -> {:08x?}", hits.iter().map(|r| r.handle).collect::<Vec<_>>()));
            let mut p = (hits.len() as u16).to_be_bytes().to_vec();
            p.extend_from_slice(&(hits.len() as u16).to_be_bytes());
            for r in &hits {
                p.extend_from_slice(&r.handle.to_be_bytes());
            }
            p.push(0);
            Some(pdu(SDP_SVC_SEARCH_RSP, tid, &p))
        }
        SDP_SVC_ATTR_REQ => {
            let Some(handle) = c.u32() else { return bad() };
            let Some(maxbytes) = c.u16() else { return bad() };
            if c.de().is_none() {
                return bad();
            }
            let Some(resume) = c.continuation() else { return Some(error(tid, SDP_E_INVALID_CONTINUE)) };
            log_request(format!("ServiceAttributeRequest handle=0x{handle:08x} maxbytes={maxbytes} resume={resume}"));
            match records.iter().find(|r| r.handle == handle) {
                Some(r) => Some(attr_blob(SDP_SVC_ATTR_RSP, tid, &r.attrs, resume, maxbytes)),
                None => Some(error(tid, SDP_E_INVALID_HANDLE)),
            }
        }
        SDP_SVC_SEARCH_ATTR_REQ => {
            let Some(pattern) = c.de() else { return bad() };
            let Some(maxbytes) = c.u16() else { return bad() };
            if c.de().is_none() {
                return bad();
            }
            let Some(resume) = c.continuation() else { return Some(error(tid, SDP_E_INVALID_CONTINUE)) };
            let hits = select(records, pattern);
            log_request(format!("ServiceSearchAttributeRequest -> {:08x?} maxbytes={maxbytes} resume={resume}",
                hits.iter().map(|r| r.handle).collect::<Vec<_>>()));
            let lists: Vec<Vec<u8>> = hits.iter().map(|r| r.attrs.clone()).collect();
            Some(attr_blob(SDP_SVC_SEARCH_ATTR_RSP, tid, &seq(&lists), resume, maxbytes))
        }
        _ => {
            log(&format!("unsupported pdu 0x{id:02x}"));
            bad()
        }
    }
}

fn serve_client(stream: &mut std::fs::File, records: &[Record]) {
    let mut buf = [0u8; 4096];
    loop {
        let n = match stream.read(&mut buf) {
            Ok(0) => return,
            Ok(n) => n,
            Err(e) => {
                log(&format!("recv: {e}"));
                return;
            }
        };
        if let Some(r) = answer(records, &buf[..n]) {
            if let Err(e) = stream.write_all(&r) {
                log(&format!("send: {e}"));
                return;
            }
        }
    }
}

/// Serve `records` on PSM 1 until `shutdown`, one client at a time.
pub fn run(records: Vec<Record>, shutdown: &AtomicBool) -> std::io::Result<()> {
    let fd = unsafe { libc::socket(AF_BLUETOOTH as libc::c_int, libc::SOCK_SEQPACKET, BTPROTO_L2CAP) };
    if fd < 0 {
        return Err(std::io::Error::last_os_error());
    }
    let _listener = unsafe { std::fs::File::from_raw_fd(fd) }; // closes the socket on return
    let addr = SockaddrL2 { l2_family: AF_BLUETOOTH, l2_psm: SDP_PSM.to_le(), l2_bdaddr: [0; 6], l2_cid: 0, l2_bdaddr_type: 0 };
    let sz = std::mem::size_of::<SockaddrL2>() as libc::socklen_t;
    if unsafe { libc::bind(fd, &addr as *const SockaddrL2 as *const libc::sockaddr, sz) } < 0 {
        return Err(std::io::Error::last_os_error());
    }
    if unsafe { libc::listen(fd, 4) } < 0 {
        return Err(std::io::Error::last_os_error());
    }
    let timeout = libc::timeval { tv_sec: 1, tv_usec: 0 };
    unsafe {
        libc::setsockopt(fd, libc::SOL_SOCKET, libc::SO_RCVTIMEO, &timeout as *const libc::timeval as *const libc::c_void,
            std::mem::size_of::<libc::timeval>() as libc::socklen_t)
    };
    log(&format!("serving {} record(s) on PSM 1: {:08x?}", records.len(), records.iter().map(|r| r.handle).collect::<Vec<_>>()));
    let records = std::sync::Arc::new(records);
    while !shutdown.load(Ordering::Relaxed) {
        let c = unsafe { libc::accept(fd, std::ptr::null_mut(), std::ptr::null_mut()) };
        if c < 0 {
            let e = std::io::Error::last_os_error();
            if matches!(e.raw_os_error(), Some(libc::EAGAIN) | Some(libc::EINTR)) {
                continue;
            }
            return Err(e);
        }
        // One thread per client, each read given 5 s: a phone that kept its SDP channel open and silent held up the
        // next phone's discovery.
        let mut s = unsafe { std::fs::File::from_raw_fd(c) };
        let timeout = libc::timeval { tv_sec: 5, tv_usec: 0 };
        unsafe {
            libc::setsockopt(c, libc::SOL_SOCKET, libc::SO_RCVTIMEO, &timeout as *const libc::timeval as *const libc::c_void,
                std::mem::size_of::<libc::timeval>() as libc::socklen_t)
        };
        let records = records.clone();
        std::thread::spawn(move || serve_client(&mut s, &records));
    }
    Ok(())
}

/// The iAP2 record for `channel`, byte for byte as carplayd builds it.
pub fn iap2_record(channel: u8) -> Record {
    const IAP2: [u8; 16] = [0, 0, 0, 0, 0xde, 0xca, 0xfa, 0xde, 0xde, 0xca, 0xde, 0xaf, 0xde, 0xca, 0xca, 0xff];
    Record::new(IAP2_HANDLE, &[
        (0x0001, seq(&[uuid128(&IAP2)])),
        (0x0004, seq(&[seq(&[uuid16(0x0100)]), seq(&[uuid16(0x0003), u8de(channel)])])),
        (0x0005, seq(&[uuid16(0x1002)])),
        (0x0009, seq(&[seq(&[uuid16(0x1101), u16de(0x0100)])])),
        (0x0100, text("Wireless iAPv2")),
    ])
}

#[cfg(test)]
mod tests {
    use super::*;

    /// carplayd's RECORD_TEMPLATE (sdp_server.rs), channel 1.
    #[rustfmt::skip]
    const CARPLAYD: [u8; 89] = [
        0x35, 0x57,
        0x09, 0x00, 0x00,  0x0a, 0x00, 0x01, 0x00, 0x00,
        0x09, 0x00, 0x01,  0x35, 0x11, 0x1c,
            0x00, 0x00, 0x00, 0x00, 0xde, 0xca, 0xfa, 0xde, 0xde, 0xca, 0xde, 0xaf, 0xde, 0xca, 0xca, 0xff,
        0x09, 0x00, 0x04,  0x35, 0x0c,  0x35, 0x03, 0x19, 0x01, 0x00,  0x35, 0x05, 0x19, 0x00, 0x03, 0x08, 0x01,
        0x09, 0x00, 0x05,  0x35, 0x03, 0x19, 0x10, 0x02,
        0x09, 0x00, 0x09,  0x35, 0x08, 0x35, 0x06, 0x19, 0x11, 0x01, 0x09, 0x01, 0x00,
        0x09, 0x01, 0x00,  0x25, 0x0e,
            0x57, 0x69, 0x72, 0x65, 0x6c, 0x65, 0x73, 0x73, 0x20, 0x69, 0x41, 0x50, 0x76, 0x32,
    ];

    fn other() -> Record {
        Record::new(0x0001_0001, &[(0x0001, seq(&[uuid16(0x1108), uuid16(0x1203)])), (0x0004, seq(&[seq(&[uuid16(0x0100)])]))])
    }

    #[test]
    fn the_iap2_record_is_carplayds() {
        assert_eq!(iap2_record(1).attrs, CARPLAYD.to_vec());
        assert_eq!(iap2_record(5).attrs[48], 5);
    }

    #[test]
    fn a_search_answered_as_carplayd_with_the_iap2_record_alone() {
        // ServiceSearchAttribute for the iAP2 UUID, all attributes, as bt.rs sends it to a phone
        let req = crate::bt::sdp_request();
        let r = answer(&[iap2_record(1)], &req).unwrap();
        let mut want = vec![0x07, 0x00, 0x01, 0x00, 0x5e, 0x00, 0x5b, 0x35, 0x59];
        want.extend_from_slice(&CARPLAYD);
        want.push(0);
        assert_eq!(r, want);
    }

    #[test]
    fn searches_select_the_records_with_every_uuid() {
        let recs = [iap2_record(1), other()];
        let pat = |u: u16| seq(&[uuid16(u)]);
        assert_eq!(select(&recs, &pat(0x1108)).iter().map(|r| r.handle).collect::<Vec<_>>(), vec![0x0001_0001]);
        assert_eq!(select(&recs, &pat(0x0100)).len(), 2, "L2CAP is in both");
        assert_eq!(select(&recs, &pat(0x1002)).iter().map(|r| r.handle).collect::<Vec<_>>(), vec![IAP2_HANDLE]);
        assert_eq!(select(&recs, &pat(0x110b)).iter().map(|r| r.handle).collect::<Vec<_>>(), vec![IAP2_HANDLE], "nothing: iAP2");
        let both = seq(&[uuid16(0x1108), uuid16(0x0100)]);
        assert_eq!(select(&recs, &both).len(), 1);
        // a 128-bit pattern for a 16-bit UUID matches too
        let mut u = BASE;
        u[2..4].copy_from_slice(&[0x11, 0x08]);
        assert_eq!(select(&recs, &seq(&[uuid128(&u)]))[0].handle, 0x0001_0001);
    }

    #[test]
    fn service_search_lists_handles_and_attribute_request_finds_one() {
        let recs = [iap2_record(1), other()];
        let mut req = vec![0x02, 0x00, 0x07, 0x00, 0x08];
        req.extend_from_slice(&seq(&[uuid16(0x0100)]));
        req.extend_from_slice(&[0x00, 0x10, 0x00]);
        assert_eq!(answer(&recs, &req).unwrap(), vec![0x03, 0x00, 0x07, 0x00, 0x0d, 0, 2, 0, 2, 0, 1, 0, 0, 0, 1, 0, 1, 0]);
        let mut req = vec![0x04, 0x00, 0x08, 0x00, 0x0e, 0x00, 0x01, 0x00, 0x01, 0x01, 0x00];
        req.extend_from_slice(&[0x35, 0x05, 0x0a, 0x00, 0x00, 0xff, 0xff, 0x00]);
        let r = answer(&recs, &req).unwrap();
        assert_eq!(r[0], 0x05);
        assert_eq!(&r[7..7 + other().attrs.len()], other().attrs.as_slice());
        req[8] = 9; // handle 0x00010009
        assert_eq!(answer(&recs, &req).unwrap()[0], SDP_ERROR_RSP);
    }

    #[test]
    fn long_answers_continue() {
        let recs = [iap2_record(1), other()];
        let mut req = vec![0x06, 0x00, 0x01, 0x00, 0x0f];
        req.extend_from_slice(&seq(&[uuid16(0x0100)]));
        req.extend_from_slice(&[0x00, 0x20, 0x35, 0x05, 0x0a, 0x00, 0x00, 0xff, 0xff, 0x00]);
        let first = answer(&recs, &req).unwrap();
        assert_eq!(&first[5..7], &[0, 0x20]);
        assert_eq!(&first[first.len() - 3..], &[0x02, 0x00, 0x20], "the next offset");
        let mut next = req.clone();
        next.truncate(next.len() - 1);
        next.extend_from_slice(&[0x02, 0x00, 0x20]);
        next[4] += 2;
        assert_eq!(&answer(&recs, &next).unwrap()[5..7], &[0, 0x20]);
    }
}
