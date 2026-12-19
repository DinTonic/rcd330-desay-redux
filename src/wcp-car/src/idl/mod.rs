// SPDX-License-Identifier: GPL-3.0-or-later
//
#![allow(dead_code)] // the full tables and enums, as documentation

// The stock RCF interfaces wcp-car calls (SW0317): their names, method numbers, ports and types,
// as the stock clients use them (each table says where its numbers come from). Enums travel as
// int32, so their values are plain i32 constants here.

pub mod bt;
pub mod can;
pub mod rmt;
pub mod source;


/// One method: its fnId, its name, and its parameter types.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Method {
    pub id: i32,
    pub name: &'static str,
    pub sig: &'static str,
}

/// Every interface: its RCF name and its methods.
pub const TABLES: &[(&str, &[Method])] = &[
    (bt::BT_SERVICE, bt::BT_SERVICE_METHODS),
    (bt::BT_LISTENER, bt::BT_LISTENER_METHODS),
    (can::CAN_SERVICE, can::CAN_SERVICE_METHODS),
    (can::CAN_LISTENER, can::CAN_LISTENER_METHODS),
    (rmt::RMT_SERVICE, rmt::RMT_SERVICE_METHODS),
    (rmt::RMT_CALLBACK, rmt::RMT_CALLBACK_METHODS),
    (source::SOURCE_SERVICE, source::SOURCE_SERVICE_METHODS),
    (source::SOURCE_CALLBACK, source::SOURCE_CALLBACK_METHODS),
    (source::SOURCE_LISTENER, source::SOURCE_LISTENER_METHODS),
];

// ---- source_idl.hpp ----------------------------------------------------------------------
pub const SOURCE_SERVICE_PORT: i32 = 30205;
pub const SOURCE_LISTENER_PORT: i32 = 30206;
// SourceStatus ordinals (libsource's SVPSource::ToString table).
pub const SS_ATTACHED: i32 = 1;
pub const SS_VALID: i32 = 2;
pub const SS_ACTIVED: i32 = 4;
pub const SS_DETACHED: i32 = 6;
pub const SS_RESTORED: i32 = 7;
pub const SS_INBACKGROUND: i32 = 8;
// SourceOp (SVPSourceService_Client::cbSourceOp's dispatch).
pub const OP_PLAY: i32 = 0;
pub const OP_PAUSE: i32 = 1;
pub const OP_STOP: i32 = 2;
// libsource's SVPSource::ToString(SourceID) table: CarLife's media (the Android Auto add-on's), a main
// source as the radio's own are.
pub const SID_CARLIFE_MEDIA: i32 = 34;

// ---- can_idl.hpp -------------------------------------------------------------------------
pub const CAN_SERVICE_PORT: i32 = 30705; // RcfClient<SVP_CanService>
pub const CAN_LISTENER_PUBLISHER_PORT: i32 = 30706; // SubscriptionParms::setPublisherEndpoint

// ---- bt_idl.hpp --------------------------------------------------------------------------
pub const BT_SERVICE_PORT: i32 = 30315; // RcfClient<SVP_BtService>
pub const BT_LISTENER_PORT: i32 = 30316; // SVP_BtListener publisher (127.0.0.1)
