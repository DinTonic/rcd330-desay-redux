// SPDX-License-Identifier: GPL-3.0-or-later
//
// wcp-car: the car side of the radio, for as long as it runs (docs/cluster-and-rds.md).
//   * The radio MCU's CAN bridge (mcubridge.rs), on a radio with the patched radio.bin
//     (docs/radio-mcu.md, WCP_MCU_BRIDGE=1, which the build sets with that radio.bin):
//       - route guidance in the instrument cluster (navsd.rs: VW BAP NavSD on CAN 0x67D), from CarPlay
//         (cpnav.rs: wcpd's wireless sessions and libwcp-cpnav's wired ones send it here);
//       - the station's RDS (rds.rs), decoded from the raw bits the MCU forwards, for the stock radio
//         app's RadioText line (rdsfile.rs, which libwcp-radio reads) and the cluster;
//       - the car's own frames (carframes.rs): fuel, range, odometer, outside temperature, rpm
//         (carfile.rs);
//       - the playing source's track on the cluster's AUDIO page (kombi.rs).
//   * Nothing else: without the bridge it only logs what CarPlay sends.
// Started by wcp-init once per boot (WCP_CAR=1), again after each exit.
//
// usage: wcp-car                  run (settings from the environment)
//        wcp-car --mcu-probe [S]  talk to the MCU bridge for S seconds (default 20) and log it all
//        wcp-car --kombi <mode> [text1 [text2]]   one cluster audio frame, for a test in the car

mod bap;
mod btmusic;
mod canlisten;
mod carfile;
mod carframes;
mod config;
mod cpnav;
mod fold;
mod idl;
mod kombi;
mod log;
mod mcubridge;
mod miniplayer;
mod navsd;
mod rds;
mod rdsfile;
mod speakers;
mod wcpstate;

use std::sync::Arc;

use config::{env_int, env_or, Config};

fn usage() -> i32 {
    eprintln!("usage: wcp-car [--mcu-probe [SECONDS] | --kombi <mode> [text1 [text2]]]");
    2
}

/// Blocks until SIGTERM, SIGINT or SIGHUP.
fn wait_for_signal() {
    unsafe {
        let mut set: libc::sigset_t = std::mem::zeroed();
        libc::sigemptyset(&mut set);
        for s in [libc::SIGTERM, libc::SIGINT, libc::SIGHUP] {
            libc::sigaddset(&mut set, s);
        }
        libc::pthread_sigmask(libc::SIG_BLOCK, &set, std::ptr::null_mut());
        let mut sig = 0;
        libc::sigwait(&set, &mut sig);
        logi!("signal {}: stopping", sig);
    }
}

fn main() {
    // The signals wait_for_signal takes are blocked before any thread starts, so every thread inherits that.
    unsafe {
        let mut set: libc::sigset_t = std::mem::zeroed();
        libc::sigemptyset(&mut set);
        for s in [libc::SIGTERM, libc::SIGINT, libc::SIGHUP] {
            libc::sigaddset(&mut set, s);
        }
        libc::pthread_sigmask(libc::SIG_BLOCK, &set, std::ptr::null_mut());
        libc::signal(libc::SIGPIPE, libc::SIG_IGN);
    }
    log::set_verbose(env_int("WCP_CAR_VERBOSE", 0, 0, 1) != 0);
    let args: Vec<String> = std::env::args().collect();
    match args.get(1).map(String::as_str) {
        None => {}
        Some("--kombi") => std::process::exit(kombi::one_shot(&args[2..])),
        Some("--mcu-probe") => {
            let secs = match args.get(2) {
                None => 20,
                Some(s) => match s.parse::<u64>() {
                    Ok(n) if (1..=3600).contains(&n) => n,
                    _ => std::process::exit(usage()),
                },
            };
            let mut cfg = Config::from_env();
            cfg.mcu_bridge = true;
            cfg.mcu_probe = true;
            std::process::exit(mcubridge::probe(Arc::new(cfg), secs));
        }
        Some(_) => std::process::exit(usage()),
    }

    let cfg = Arc::new(Config::from_env());
    fold::start_ticker(); // repeated lines summed up once a minute
    logi!(
        "start: MCU bridge {}, cluster route guidance {}, RDS {}, car data {}; CarPlay on {}",
        if cfg.mcu_bridge { "on" } else { "off (stock radio.bin)" },
        cfg.cluster_nav,
        cfg.rds,
        cfg.car_data,
        if cfg.cluster_sock.is_empty() { "-" } else { cfg.cluster_sock.as_str() }
    );

    // A call has the cluster's display (the Bluetooth app shows it); btservice says when.
    let bt = btmusic::BtMusic::start(cfg.clone());
    let b = bt.clone();
    let kombi = kombi::Kombi::new(Box::new(move || b.as_ref().map(|b| b.call_state()).unwrap_or((0, None))), cfg.mcu_bridge);
    if let Some(b) = &bt {
        if kombi.wants(kombi::Src::Bt) {
            let k = kombi.clone();
            b.on_track(Box::new(move |m| k.track(kombi::Src::Bt, m)));
        }
    }

    let car = Arc::new(carfile::CarFile::new(if cfg.car_data { &cfg.car_file } else { "" }));
    let c = car.clone();
    let mcu = mcubridge::McuBridge::new(cfg.clone(), Box::new(move |l| c.line(l)));
    let listen = mcu.as_ref().and_then(|m| canlisten::CanListen::start(cfg.clone(), m.clone()));
    let rdsfile = (!cfg.rds_file.is_empty()).then(|| Arc::new(rdsfile::RdsFile::new(&cfg.rds_file)));
    if let Some(f) = &rdsfile {
        f.update(None);
    }
    if let Some(m) = &mcu {
        let k = kombi.clone();
        m.on_features(Box::new(move |f| k.audio_page(f & mcubridge::FEAT_AUDIO_SOURCE != 0)));
        let k = kombi.clone();
        m.on_station(Box::new(move |st| k.fm(st)));
        if let Some(f) = &rdsfile {
            let f = f.clone();
            m.on_station(Box::new(move |st| f.update(st)));
        }
    }

    // CarPlay's route guidance and now playing, from wcpd (wireless) and libwcp-cpnav (wired).
    let cpnav = if cfg.cluster_sock.is_empty() {
        None
    } else {
        if mcu.is_none() {
            logi!("cluster: no MCU bridge: CarPlay's guidance is logged, not shown");
        }
        let m = mcu.clone();
        let k = kombi.clone();
        cpnav::CpNav::start(
            &cfg.cluster_sock,
            wcpstate::PATH,
            Box::new(move |n| {
                if let Some(m) = &m {
                    m.nav(n);
                }
            }),
            Box::new(move |t| k.track(kombi::Src::CarPlay, t)),
        )
    };

    // The media player's USB and SD tracks, through miniplayerservice.
    let miniplayer = (kombi.wants(kombi::Src::Usb) || kombi.wants(kombi::Src::Sd)).then(|| {
        let k = kombi.clone();
        miniplayer::MiniPlayer::start(env_or("WCP_MINIPLAYER_HOST", "127.0.0.1"), Box::new(move |src, m| k.track(src, Some(m))))
    });

    wait_for_signal();
    if let Some(c) = cpnav {
        c.stop();
    }
    if let Some(m) = miniplayer {
        m.stop();
    }
    if let Some(l) = listen {
        l.stop();
    }
    kombi.stop();
    if let Some(m) = mcu {
        m.stop();
    }
    if let Some(b) = bt {
        b.stop();
    }
    if let Some(f) = rdsfile {
        f.update(None);
    }
    fold::flush_all(true);
    logi!("stopped");
}
