//! Raw declarations of src/include/atto/actor.h. Every width is explicit.
#![allow(non_camel_case_types)]

use std::os::raw::c_char;

pub type atto_status = i32;
#[repr(C)]
pub struct atto_system {
    _private: [u8; 0],
}
#[repr(C)]
pub struct atto_protocol {
    _private: [u8; 0],
}

pub const ATTO_ABI_MAJOR: u32 = 1;

extern "C" {
    pub fn atto_status_name(status: atto_status) -> *const c_char;
    pub fn atto_abi_version() -> u32;
    pub fn atto_system_create(abi_major: u32, substrate: *const c_char, tenant_budget: u64, out: *mut *mut atto_system) -> atto_status;
    pub fn atto_system_destroy(sys: *mut atto_system);
    pub fn atto_system_stats(sys: *mut atto_system, reserved: *mut u64, committed: *mut u64, live: *mut u32) -> atto_status;
    pub fn atto_protocol_create(out: *mut *mut atto_protocol) -> atto_status;
    pub fn atto_protocol_destroy(p: *mut atto_protocol);
    pub fn atto_protocol_receives(p: *mut atto_protocol, ty: *const c_char, kind: *const c_char) -> atto_status;
    pub fn atto_protocol_sends(p: *mut atto_protocol, ty: *const c_char, kind: *const c_char) -> atto_status;
    pub fn atto_protocol_state(p: *mut atto_protocol, version: u32) -> atto_status;
    pub fn atto_protocol_field(p: *mut atto_protocol, name: *const c_char, kind: *const c_char, offset: u32) -> atto_status;
    pub fn atto_actor_spawn(sys: *mut atto_system, name: *const c_char, lang: *const c_char, p: *const atto_protocol,
                            init: *const u8, init_len: u32, max_heap: u64, mailbox: u32, out: *mut u64) -> atto_status;
    pub fn atto_protocol_on_start(p: *mut atto_protocol, kind: *const c_char) -> atto_status;
    pub fn atto_protocol_on_stop(p: *mut atto_protocol) -> atto_status;
    pub fn atto_value_validate(buf: *const u8, len: u32) -> atto_status;
    pub fn atto_ask(sys: *mut atto_system, to: u64, ty: *const c_char, payload: *const u8, len: u32, out: *mut u64) -> atto_status;
    pub fn atto_ask_poll(sys: *mut atto_system, ask: u64, outcome: *mut i32, tb: *mut c_char, tcap: u32, tlen: *mut u32,
                         pb: *mut u8, pcap: u32, plen: *mut u32) -> atto_status;
    pub fn atto_ask_cancel(sys: *mut atto_system, ask: u64) -> atto_status;
    pub fn atto_turn_reply(sys: *mut atto_system, turn: u64, ty: *const c_char, payload: *const u8, len: u32) -> atto_status;
    pub fn atto_actor_stop(sys: *mut atto_system, actor: u64) -> atto_status;
    pub fn atto_actor_state(sys: *mut atto_system, actor: u64, out: *mut i32) -> atto_status;
    pub fn atto_actor_upgrade(sys: *mut atto_system, actor: u64, next: *const atto_protocol) -> atto_status;
    pub fn atto_actor_abi_json(sys: *mut atto_system, actor: u64, buf: *mut c_char, cap: u32, len: *mut u32) -> atto_status;
    pub fn atto_send(sys: *mut atto_system, to: u64, ty: *const c_char, payload: *const u8, len: u32) -> atto_status;
    pub fn atto_next_turn(sys: *mut atto_system, out: *mut u64) -> atto_status;
    pub fn atto_turn_info(sys: *mut atto_system, turn: u64, actor: *mut u64, sender: *mut u64, kind: *mut i32) -> atto_status;
    pub fn atto_turn_message(sys: *mut atto_system, turn: u64, tb: *mut c_char, tcap: u32, tlen: *mut u32,
                             pb: *mut u8, pcap: u32, plen: *mut u32) -> atto_status;
    pub fn atto_turn_send(sys: *mut atto_system, turn: u64, to: u64, ty: *const c_char, payload: *const u8, len: u32) -> atto_status;
    pub fn atto_turn_end(sys: *mut atto_system, turn: u64, outcome: atto_status) -> atto_status;
    pub fn atto_host_recv(sys: *mut atto_system, sender: *mut u64, tb: *mut c_char, tcap: u32, tlen: *mut u32,
                          pb: *mut u8, pcap: u32, plen: *mut u32) -> atto_status;
    pub fn atto_next_control(sys: *mut atto_system, actor: *mut u64, kind: *mut i32, detail: *mut i32) -> atto_status;
    pub fn atto_heap_alloc(sys: *mut atto_system, turn: u64, size: u32, out: *mut u32) -> atto_status;
    pub fn atto_heap_read(sys: *mut atto_system, turn: u64, off: u32, buf: *mut u8, len: u32) -> atto_status;
    pub fn atto_heap_write(sys: *mut atto_system, turn: u64, off: u32, buf: *const u8, len: u32) -> atto_status;
    pub fn atto_heap_get_i64(sys: *mut atto_system, turn: u64, off: u32, out: *mut i64) -> atto_status;
    pub fn atto_heap_set_i64(sys: *mut atto_system, turn: u64, off: u32, v: i64) -> atto_status;
    pub fn atto_heap_get_f64(sys: *mut atto_system, turn: u64, off: u32, out: *mut f64) -> atto_status;
    pub fn atto_heap_set_f64(sys: *mut atto_system, turn: u64, off: u32, v: f64) -> atto_status;
    pub fn atto_heap_get_bool(sys: *mut atto_system, turn: u64, off: u32, out: *mut u8) -> atto_status;
    pub fn atto_heap_set_bool(sys: *mut atto_system, turn: u64, off: u32, v: u8) -> atto_status;
    pub fn atto_turn_ticket(sys: *mut atto_system, turn: u64, out: *mut u64) -> atto_status;
    pub fn atto_wake(sys: *mut atto_system, ticket: u64, ty: *const c_char, payload: *const u8, len: u32) -> atto_status;
    pub fn atto_ticket_cancel(sys: *mut atto_system, ticket: u64) -> atto_status;
}
