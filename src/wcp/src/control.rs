//! Client for the control socket served by libwcp-carplay.so inside carplayservice.
use crate::proto::AirPlayInfo;
use crate::session::Platform;
use std::io::{BufRead, BufReader, Write};
use std::os::unix::net::UnixStream;
use std::sync::mpsc::{channel, Receiver, Sender};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

#[derive(Clone)]
pub struct Control {
    inner: Arc<Mutex<(UnixStream, Receiver<String>)>>,
}

pub fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
}

pub fn unhex(s: &str) -> Option<Vec<u8>> {
    if s.len() % 2 != 0 || !s.is_ascii() {
        return None;
    }
    (0..s.len()).step_by(2).map(|i| u8::from_str_radix(&s[i..i + 2], 16).ok()).collect()
}

pub fn parse_info(line: &str) -> Option<AirPlayInfo> {
    let mut port = None;
    let (mut device_id, mut public_key, mut source_version) = (None, None, None);
    for kv in line.strip_prefix("ok ")?.split(' ') {
        match kv.split_once('=')? {
            ("port", v) => port = v.parse().ok(),
            ("deviceid", v) => device_id = Some(v.to_string()),
            ("pk", v) => public_key = Some(v.to_string()),
            ("srcvers", v) => source_version = Some(v.to_string()),
            ("name", _) => break, // the name is last and may contain spaces
            _ => {}
        }
    }
    let (device_id, public_key) = (device_id?, public_key?);
    if device_id.is_empty() || public_key.is_empty() {
        return None;
    }
    Some(AirPlayInfo { port: port?, device_id, public_key, source_version: source_version.filter(|s| !s.is_empty()).unwrap_or_else(|| "280.33.11".into()) })
}

impl Control {
    /// Wait for carplayservice to create the socket; `events` receives the Wi-Fi iAP on/off state.
    pub fn connect(path: &str, wait: Duration, events: Sender<bool>) -> Result<Control, String> {
        let start = Instant::now();
        let s = loop {
            match UnixStream::connect(path) {
                Ok(s) => break s,
                Err(e) if start.elapsed() > wait => return Err(format!("{path}: {e}")),
                Err(_) => std::thread::sleep(Duration::from_millis(500)),
            }
        };
        let r = s.try_clone().map_err(|e| e.to_string())?;
        let (tx, rx) = channel();
        std::thread::spawn(move || {
            for line in BufReader::new(r).lines() {
                let Ok(line) = line else { break };
                match line.strip_prefix("event iap ") {
                    Some(v) => { let _ = events.send(v == "1"); }
                    None => { if tx.send(line).is_err() { break; } }
                }
            }
            // carplayservice is gone. Exit so wcp-init restarts us against the new socket.
            println!("[wcpd] control socket closed");
            std::process::exit(5);
        });
        Ok(Control { inner: Arc::new(Mutex::new((s, rx))) })
    }

    pub fn request(&self, cmd: &str) -> Result<String, String> {
        let mut g = self.inner.lock().map_err(|_| "control lock poisoned")?;
        g.0.write_all(format!("{cmd}\n").as_bytes()).map_err(|e| e.to_string())?;
        g.1.recv_timeout(Duration::from_secs(20)).map_err(|e| format!("{cmd}: {e}"))
    }

    fn hex_reply(&self, cmd: &str) -> Result<Vec<u8>, String> {
        let r = self.request(cmd)?;
        r.strip_prefix("ok ").and_then(unhex).ok_or(r)
    }
}

impl Platform for Control {
    fn certificate(&mut self) -> Result<Vec<u8>, String> {
        self.hex_reply("mfi-cert")
    }
    fn sign(&mut self, challenge: &[u8]) -> Result<Vec<u8>, String> {
        if challenge.len() != 20 {
            return Err(format!("radio MFi chip path signs 20-byte challenges, got {}", challenge.len()));
        }
        self.hex_reply(&format!("mfi-sign {}", hex(challenge)))
    }
    fn start_airplay(&mut self) -> Result<AirPlayInfo, String> {
        let r = self.request("start")?;
        if r != "ok" {
            return Err(r);
        }
        for _ in 0..40 {
            if let Some(i) = parse_info(&self.request("info")?) {
                return Ok(i);
            }
            std::thread::sleep(Duration::from_millis(500));
        }
        Err("AirPlay receiver did not advertise".into())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn hex_round_trip() {
        assert_eq!(unhex(&hex(&[0, 1, 254])).unwrap(), vec![0, 1, 254]);
        assert!(unhex("abc").is_none());
    }
    #[test]
    fn info_parser_handles_spaces_in_name() {
        let i = parse_info("ok port=7000 deviceid=AA:BB pk=00ff srcvers=280.33.11 features=0x1 name=My Car").unwrap();
        assert_eq!((i.port, i.device_id.as_str(), i.public_key.as_str()), (7000, "AA:BB", "00ff"));
        assert!(parse_info("err not-advertised").is_none());
    }
}
