// SPDX-License-Identifier: GPL-3.0-or-later
//
// The MCU's messages for the bridge. canservice passes MCU messages 0x73E1..0x73FE through to its
// listeners as SVP_CanListener::OnCanServiceMessage(id, bytes); no stock program uses them. This holds
// that subscription (as the stock clients subscribe: libcan SVPCanService_Client::InitListener) and
// hands the bridge's (0x73F0..0x73FF) to mcubridge.rs. Subscribed again when it is lost, at most every
// 10 s, and only while canservice's publisher port answers.

use std::sync::{Arc, Condvar, Mutex};
use std::thread::JoinHandle;
use std::time::Duration;

use rcf_lite::{Reader, Subscription};

use crate::config::{errstr, tcp_reachable, Config};
use crate::idl::can;
use crate::mcubridge::McuBridge;
use crate::{logi, logw};

pub struct CanListen {
    stop: Arc<(Mutex<bool>, Condvar)>,
    worker: Mutex<Option<JoinHandle<()>>>,
}

impl CanListen {
    pub fn start(cfg: Arc<Config>, mcu: Arc<McuBridge>) -> Option<Arc<CanListen>> {
        if cfg.can_listen_port <= 0 {
            logi!("can: no publisher port (WCP_CAN_LISTEN_PORT=0): the MCU's answers are not heard");
            return None;
        }
        let stop: Arc<(Mutex<bool>, Condvar)> = Arc::default();
        let s2 = stop.clone();
        let worker = std::thread::spawn(move || run(cfg, mcu, s2));
        Some(Arc::new(CanListen { stop, worker: Mutex::new(Some(worker)) }))
    }

    pub fn stop(&self) {
        *self.stop.0.lock().unwrap() = true;
        self.stop.1.notify_all();
        if let Some(t) = self.worker.lock().unwrap().take() {
            let _ = t.join();
        }
    }
}

fn on_event(mcu: &McuBridge, fn_id: i32, a: &[u8]) {
    if fn_id != can::CAN_LISTENER_ON_CAN_SERVICE_MESSAGE {
        return;
    }
    let mut r = Reader::new(a);
    let (Ok(id), Ok(data)) = (r.get::<u16>(), r.get::<Vec<u8>>()) else { return };
    if (0x73F0..=0x73FF).contains(&id) {
        mcu.on_service_message(id, data);
    }
}

fn run(cfg: Arc<Config>, mcu: Arc<McuBridge>, stop: Arc<(Mutex<bool>, Condvar)>) {
    let (host, port) = (cfg.can_host.clone(), cfg.can_listen_port);
    let mut sub: Option<Subscription> = None;
    let mut failing = false;
    loop {
        if !sub.as_ref().is_some_and(|s| s.is_connected()) {
            if let Some(s) = sub.take() {
                logw!("can: the MCU subscription was lost; subscribing again");
                s.close();
            }
            if tcp_reachable(&host, port, 1000) {
                let m = mcu.clone();
                match Subscription::create(
                    (host.as_str(), port as u16),
                    can::CAN_LISTENER,
                    rcf_lite::client::DEFAULT_CONNECT_TIMEOUT,
                    rcf_lite::client::DEFAULT_CALL_TIMEOUT,
                    move |fn_id, a| on_event(&m, fn_id, a),
                ) {
                    Ok(s) => {
                        sub = Some(s);
                        failing = false;
                        logi!("can: subscribed to canservice's publisher ({}:{}) for the MCU's messages", host, port);
                    }
                    Err(e) => {
                        if !failing {
                            logw!("can: subscription on {}:{} failed: {}", host, port, errstr(&e));
                        }
                        failing = true;
                    }
                }
            } else {
                if !failing {
                    logw!("can: no canservice publisher on {}:{} yet", host, port);
                }
                failing = true;
            }
        }
        let g = stop.0.lock().unwrap();
        let (g, _) = stop.1.wait_timeout_while(g, Duration::from_secs(10), |s| !*s).unwrap();
        if *g {
            break;
        }
    }
    if let Some(s) = sub.take() {
        s.close();
    }
}
