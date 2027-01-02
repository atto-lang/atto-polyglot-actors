//! Rust binding for the atto actor host ABI (`src/include/atto/actor.h`).
//!
//! Handlers run on the thread that calls [`Runtime::run`]. A handler that
//! returns `Err` or panics ends its turn with `ATTO_E_GUEST_FAULT`; panics are
//! caught here and never unwind into C.

#[cfg(unix)]
mod native;
pub mod sys;

#[cfg(unix)]
pub use native::{NativeImage, NativeOptions};

use std::collections::{BTreeMap, HashMap, HashSet};
use std::ffi::{CStr, CString};
use std::fmt;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;
use std::sync::Arc;

pub type ActorId = u64;
pub const HOST: ActorId = 0;

/// `atto_status` codes.
pub mod status {
    pub const OK: i32 = 0;
    pub const IDLE: i32 = 1;
    pub const INVALID_ARG: i32 = -1;
    pub const ABI_MISMATCH: i32 = -2;
    pub const NO_SUCH_ACTOR: i32 = -3;
    pub const STALE: i32 = -4;
    pub const NOT_IN_TURN: i32 = -5;
    pub const PROTOCOL: i32 = -6;
    pub const PAYLOAD: i32 = -7;
    pub const BUDGET: i32 = -8;
    pub const ADMISSION: i32 = -9;
    pub const BOUNDS: i32 = -10;
    pub const MAILBOX_FULL: i32 = -11;
    pub const BUFFER: i32 = -12;
    pub const TICKET: i32 = -13;
    pub const STATE: i32 = -14;
    pub const GUEST_FAULT: i32 = -15;
    pub const NO_MEMORY: i32 = -16;
    pub const NO_REPLY: i32 = -17;
    pub const TIMEOUT: i32 = -18;
}

pub mod actor_state {
    pub const RUNNING: i32 = 1;
    pub const FAILED: i32 = 2;
    pub const STOPPED: i32 = 3;
}

pub mod control {
    pub const FAILED: i32 = 1;
    pub const STOPPED: i32 = 2;
    pub const DEAD_LETTER: i32 = 3;
    pub const UPGRADED: i32 = 4;
    pub const ROLLED_BACK: i32 = 5;
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Error {
    pub status: i32,
    pub what: String,
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let name = unsafe { CStr::from_ptr(sys::atto_status_name(self.status)) };
        write!(f, "{}: {}", self.what, name.to_string_lossy())
    }
}

impl std::error::Error for Error {}

pub type Result<T> = std::result::Result<T, Error>;

fn check(st: i32, what: &str) -> Result<()> {
    if st == status::OK {
        Ok(())
    } else {
        Err(Error { status: st, what: what.to_string() })
    }
}

fn cstr(s: &str) -> Result<CString> {
    CString::new(s).map_err(|_| Error { status: status::INVALID_ARG, what: format!("NUL in {s:?}") })
}

/// A structured value (the `"value"` kind). `BTreeMap<String, _>` orders keys by
/// bytes, which is exactly the canonical map order, so encoding is canonical.
#[derive(Debug, Clone, PartialEq)]
pub enum Data {
    Nil,
    Bool(bool),
    I64(i64),
    F64(f64),
    Str(String),
    Bytes(Vec<u8>),
    List(Vec<Data>),
    Map(BTreeMap<String, Data>),
    /// An actor id: an address for mail, not authority.
    Actor(ActorId),
}

impl Data {
    pub fn encode(&self) -> Vec<u8> {
        let mut o = Vec::new();
        self.write(&mut o);
        o
    }

    fn write(&self, o: &mut Vec<u8>) {
        let u32le = |o: &mut Vec<u8>, n: usize| o.extend_from_slice(&(n as u32).to_le_bytes());
        match self {
            Data::Nil => o.push(0),
            Data::Bool(b) => o.extend_from_slice(&[1, *b as u8]),
            Data::I64(v) => { o.push(2); o.extend_from_slice(&v.to_le_bytes()); }
            Data::F64(v) => { o.push(3); o.extend_from_slice(&v.to_le_bytes()); }
            Data::Str(s) => { o.push(4); u32le(o, s.len()); o.extend_from_slice(s.as_bytes()); }
            Data::Bytes(b) => { o.push(5); u32le(o, b.len()); o.extend_from_slice(b); }
            Data::List(l) => { o.push(6); u32le(o, l.len()); for d in l { d.write(o); } }
            Data::Map(m) => {
                o.push(7);
                u32le(o, m.len());
                for (k, d) in m { u32le(o, k.len()); o.extend_from_slice(k.as_bytes()); d.write(o); }
            }
            Data::Actor(id) => { o.push(8); o.extend_from_slice(&id.to_le_bytes()); }
        }
    }

    /// Validates with the core, then decodes.
    pub fn decode(b: &[u8]) -> Result<Data> {
        check(unsafe { sys::atto_value_validate(b.as_ptr(), b.len() as u32) }, "value")?;
        let mut p = 0usize;
        Ok(Self::read(b, &mut p))
    }

    fn read(b: &[u8], p: &mut usize) -> Data {  // input already validated by the core
        let tag = b[*p];
        *p += 1;
        let take = |p: &mut usize, n: usize| { let s = *p; *p += n; s..s + n };
        let rd8 = |p: &mut usize| -> [u8; 8] { b[take(p, 8)].try_into().unwrap() };
        let rd32 = |p: &mut usize| -> usize { u32::from_le_bytes(b[take(p, 4)].try_into().unwrap()) as usize };
        match tag {
            0 => Data::Nil,
            1 => { let v = b[*p] == 1; *p += 1; Data::Bool(v) }
            2 => Data::I64(i64::from_le_bytes(rd8(p))),
            3 => Data::F64(f64::from_le_bytes(rd8(p))),
            8 => Data::Actor(u64::from_le_bytes(rd8(p))),
            4 => { let n = rd32(p); Data::Str(String::from_utf8(b[take(p, n)].to_vec()).unwrap()) }
            5 => { let n = rd32(p); Data::Bytes(b[take(p, n)].to_vec()) }
            6 => { let n = rd32(p); Data::List((0..n).map(|_| Self::read(b, p)).collect()) }
            _ => {
                let n = rd32(p);
                let mut m = BTreeMap::new();
                for _ in 0..n {
                    let kl = rd32(p);
                    let k = String::from_utf8(b[take(p, kl)].to_vec()).unwrap();
                    m.insert(k, Self::read(b, p));
                }
                Data::Map(m)
            }
        }
    }
}

/// A value of the v1 neutral type contract.
#[derive(Debug, Clone, PartialEq)]
pub enum Value {
    Unit,
    Bool(bool),
    I64(i64),
    F64(f64),
    Utf8(String),
    Bytes(Vec<u8>),
    Data(Data),
}

impl Value {
    /// Canonical interchange bytes (little-endian; bool is exactly 0/1).
    pub fn encode(&self) -> Vec<u8> {
        match self {
            Value::Unit => Vec::new(),
            Value::Bool(b) => vec![*b as u8],
            Value::I64(v) => v.to_le_bytes().to_vec(),
            Value::F64(v) => v.to_le_bytes().to_vec(),
            Value::Utf8(s) => s.as_bytes().to_vec(),
            Value::Bytes(b) => b.clone(),
            Value::Data(d) => d.encode(),
        }
    }

    pub fn decode(kind: &str, b: &[u8]) -> Result<Value> {
        let bad = || Error { status: status::PAYLOAD, what: format!("decode {kind}") };
        Ok(match kind {
            "unit" => Value::Unit,
            "bool" => Value::Bool(*b.first().ok_or_else(bad)? == 1),
            "i64" => Value::I64(i64::from_le_bytes(b.try_into().map_err(|_| bad())?)),
            "f64" => Value::F64(f64::from_le_bytes(b.try_into().map_err(|_| bad())?)),
            "utf8" => Value::Utf8(String::from_utf8(b.to_vec()).map_err(|_| bad())?),
            "value" => Value::Data(Data::decode(b)?),
            _ => Value::Bytes(b.to_vec()),
        })
    }

    pub fn as_i64(&self) -> Option<i64> {
        if let Value::I64(v) = self { Some(*v) } else { None }
    }

    pub fn as_f64(&self) -> Option<f64> {
        if let Value::F64(v) = self { Some(*v) } else { None }
    }
}

/// Language-neutral protocol and state schema. Copied by the runtime at spawn.
pub struct Protocol {
    raw: *mut sys::atto_protocol,
    receives: HashMap<String, String>,
    sends: HashMap<String, String>,
    fields: HashMap<String, u32>,
    start_kind: Option<String>,
}

impl Protocol {
    pub fn new() -> Result<Self> {
        let mut raw = ptr::null_mut();
        check(unsafe { sys::atto_protocol_create(&mut raw) }, "protocol_create")?;
        Ok(Protocol { raw, receives: HashMap::new(), sends: HashMap::new(), fields: HashMap::new(), start_kind: None })
    }

    pub fn receives(mut self, ty: &str, kind: &str) -> Result<Self> {
        check(unsafe { sys::atto_protocol_receives(self.raw, cstr(ty)?.as_ptr(), cstr(kind)?.as_ptr()) }, ty)?;
        self.receives.insert(ty.into(), kind.into());
        Ok(self)
    }

    pub fn sends(mut self, ty: &str, kind: &str) -> Result<Self> {
        check(unsafe { sys::atto_protocol_sends(self.raw, cstr(ty)?.as_ptr(), cstr(kind)?.as_ptr()) }, ty)?;
        self.sends.insert(ty.into(), kind.into());
        Ok(self)
    }

    /// Declares a possible answer of a request. A reply of another type is refused, and an upgrade
    /// that changes the answers lets the old handler finish the requests it was sent.
    pub fn answers(self, request: &str, answer: &str) -> Result<Self> {
        check(unsafe { sys::atto_protocol_answers(self.raw, cstr(request)?.as_ptr(), cstr(answer)?.as_ptr()) }, request)?;
        Ok(self)
    }

    pub fn state(self, version: u32) -> Result<Self> {
        check(unsafe { sys::atto_protocol_state(self.raw, version) }, "state")?;
        Ok(self)
    }

    /// First turn is a START turn carrying the spawn init (checked against `kind`).
    pub fn on_start(mut self, kind: &str) -> Result<Self> {
        check(unsafe { sys::atto_protocol_on_start(self.raw, cstr(kind)?.as_ptr()) }, "on_start")?;
        self.start_kind = Some(kind.into());
        Ok(self)
    }

    /// `stop()` runs a final STOP turn whose sends are committed.
    pub fn on_stop(self) -> Result<Self> {
        check(unsafe { sys::atto_protocol_on_stop(self.raw) }, "on_stop")?;
        Ok(self)
    }

    pub fn field(mut self, name: &str, kind: &str, offset: u32) -> Result<Self> {
        check(unsafe { sys::atto_protocol_field(self.raw, cstr(name)?.as_ptr(), cstr(kind)?.as_ptr(), offset) }, name)?;
        self.fields.insert(name.into(), offset);
        Ok(self)
    }
}

impl Drop for Protocol {
    fn drop(&mut self) {
        unsafe { sys::atto_protocol_destroy(self.raw) }
    }
}

/// Owns the native system; shared by the runtime and any outstanding tickets.
struct SysHandle(*mut sys::atto_system);
// The C core is fully thread-safe (one mutex per system).
unsafe impl Send for SysHandle {}
unsafe impl Sync for SysHandle {}
impl Drop for SysHandle {
    fn drop(&mut self) {
        unsafe { sys::atto_system_destroy(self.0) }
    }
}

/// One turn of one actor. Borrowed for the duration of the handler only.
pub struct Turn<'a> {
    s: *mut sys::atto_system,
    t: u64,
    sys: &'a Arc<SysHandle>,
    pub self_id: ActorId,
    pub sender: ActorId,
    pub kind: i32,
    pub ty: String,
    pub payload: Vec<u8>,
    protocol: &'a Protocol,
}

impl<'a> Turn<'a> {
    pub fn is_migration(&self) -> bool {
        self.kind == 1
    }

    pub fn is_start(&self) -> bool {
        self.kind == 2
    }

    pub fn is_stop(&self) -> bool {
        self.kind == 3
    }

    /// The payload decoded per the declared kind (receives, START init, MIGRATE version).
    pub fn value(&self) -> Result<Value> {
        let kind = match self.kind {
            1 => "i64",
            2 => self.protocol.start_kind.as_deref().unwrap_or("bytes"),
            3 => "unit",
            _ => self.protocol.receives.get(&self.ty).map(String::as_str).unwrap_or("bytes"),
        };
        Value::decode(kind, &self.payload)
    }

    pub fn send(&mut self, to: ActorId, ty: &str, v: Value) -> Result<()> {
        let b = v.encode();
        check(unsafe { sys::atto_turn_send(self.s, self.t, to, cstr(ty)?.as_ptr(), b.as_ptr(), b.len() as u32) }, ty)
    }

    /// Answers an ask (at most once), or sends back to the sender for ordinary mail.
    pub fn reply(&mut self, ty: &str, v: Value) -> Result<()> {
        let b = v.encode();
        check(unsafe { sys::atto_turn_reply(self.s, self.t, cstr(ty)?.as_ptr(), b.as_ptr(), b.len() as u32) }, ty)
    }

    fn off(&self, field: &str) -> Result<u32> {
        self.protocol.fields.get(field).copied().ok_or_else(|| Error { status: status::INVALID_ARG, what: format!("no field {field}") })
    }

    pub fn get_i64(&self, field: &str) -> Result<i64> {
        let mut v = 0;
        check(unsafe { sys::atto_heap_get_i64(self.s, self.t, self.off(field)?, &mut v) }, "heap_get_i64")?;
        Ok(v)
    }

    pub fn set_i64(&mut self, field: &str, v: i64) -> Result<()> {
        check(unsafe { sys::atto_heap_set_i64(self.s, self.t, self.off(field)?, v) }, "heap_set_i64")
    }

    pub fn get_f64(&self, field: &str) -> Result<f64> {
        let mut v = 0.0;
        check(unsafe { sys::atto_heap_get_f64(self.s, self.t, self.off(field)?, &mut v) }, "heap_get_f64")?;
        Ok(v)
    }

    pub fn set_f64(&mut self, field: &str, v: f64) -> Result<()> {
        check(unsafe { sys::atto_heap_set_f64(self.s, self.t, self.off(field)?, v) }, "heap_set_f64")
    }

    pub fn get_bool(&self, field: &str) -> Result<bool> {
        let mut v = 0u8;
        check(unsafe { sys::atto_heap_get_bool(self.s, self.t, self.off(field)?, &mut v) }, "heap_get_bool")?;
        Ok(v == 1)
    }

    pub fn set_bool(&mut self, field: &str, v: bool) -> Result<()> {
        check(unsafe { sys::atto_heap_set_bool(self.s, self.t, self.off(field)?, v as u8) }, "heap_set_bool")
    }

    pub fn alloc(&mut self, size: u32) -> Result<u32> {
        let mut o = 0;
        check(unsafe { sys::atto_heap_alloc(self.s, self.t, size, &mut o) }, "heap_alloc")?;
        Ok(o)
    }

    pub fn read(&self, off: u32, len: u32) -> Result<Vec<u8>> {
        let mut b = vec![0u8; len as usize];
        check(unsafe { sys::atto_heap_read(self.s, self.t, off, b.as_mut_ptr(), len) }, "heap_read")?;
        Ok(b)
    }

    pub fn write(&mut self, off: u32, data: &[u8]) -> Result<()> {
        check(unsafe { sys::atto_heap_write(self.s, self.t, off, data.as_ptr(), data.len() as u32) }, "heap_write")
    }

    /// One-shot wake ticket. The returned [`Ticket`] is `Send`.
    pub fn ticket(&mut self) -> Result<Ticket> {
        let mut k = 0;
        check(unsafe { sys::atto_turn_ticket(self.s, self.t, &mut k) }, "turn_ticket")?;
        Ok(Ticket { sys: Arc::clone(self.sys), id: k })
    }
}

/// Resumes an actor by mail from any thread, exactly once.
pub struct Ticket {
    sys: Arc<SysHandle>,
    pub id: u64,
}

impl Ticket {
    pub fn wake(&self, ty: &str, v: Value) -> Result<()> {
        let b = v.encode();
        check(unsafe { sys::atto_wake(self.sys.0, self.id, cstr(ty)?.as_ptr(), b.as_ptr(), b.len() as u32) }, "wake")
    }

    pub fn cancel(&self) -> Result<()> {
        check(unsafe { sys::atto_ticket_cancel(self.sys.0, self.id) }, "ticket_cancel")
    }
}

pub type Handler = Box<dyn FnMut(&mut Turn) -> std::result::Result<(), Box<dyn std::error::Error>>>;

/// A one-shot reply ticket, settled exactly once by the core.
#[derive(Debug, Clone, Copy)]
pub struct Ask {
    pub id: u64,
}

#[derive(Debug, Clone, PartialEq)]
pub struct Reply {
    pub ty: String,
    pub value: Value,
}

#[derive(Debug, Clone, PartialEq)]
pub struct Message {
    pub sender: ActorId,
    pub ty: String,
    pub payload: Vec<u8>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Control {
    pub actor: ActorId,
    pub kind: i32,
    pub detail: i32,
}

struct Slot {
    handler: Handler,
    protocol: Protocol,
    /// Waits for its MIGRATE turn.
    pending: Option<(Handler, Protocol)>,
}

pub struct Runtime {
    /// Dropped before `sys`, as its C contract requires.
    #[cfg(unix)]
    native: Option<native::Host>,
    /// Ids of compiled actors. Their messages are all `i64`.
    native_actors: HashSet<ActorId>,
    sys: Arc<SysHandle>,
    actors: HashMap<ActorId, Slot>,
}

impl Runtime {
    pub fn new(substrate: &str, tenant_budget: u64) -> Result<Self> {
        let mut s = ptr::null_mut();
        check(unsafe { sys::atto_system_create(sys::ATTO_ABI_MAJOR, cstr(substrate)?.as_ptr(), tenant_budget, &mut s) }, "system_create")?;
        Ok(Runtime {
            #[cfg(unix)]
            native: None,
            native_actors: HashSet::new(),
            sys: Arc::new(SysHandle(s)),
            actors: HashMap::new(),
        })
    }

    pub fn abi_version() -> u32 {
        unsafe { sys::atto_abi_version() }
    }

    fn raw(&self) -> *mut sys::atto_system {
        self.sys.0
    }

    pub fn spawn<F>(&mut self, name: &str, protocol: Protocol, max_heap: u64, handler: F) -> Result<ActorId>
    where
        F: FnMut(&mut Turn) -> std::result::Result<(), Box<dyn std::error::Error>> + 'static,
    {
        self.spawn_with_init(name, protocol, max_heap, Value::Unit, handler)
    }

    /// `init` is the START payload when the protocol declares `on_start`.
    pub fn spawn_with_init<F>(&mut self, name: &str, protocol: Protocol, max_heap: u64, init: Value, handler: F) -> Result<ActorId>
    where
        F: FnMut(&mut Turn) -> std::result::Result<(), Box<dyn std::error::Error>> + 'static,
    {
        let mut id = 0;
        let ib = init.encode();
        check(unsafe { sys::atto_actor_spawn(self.raw(), cstr(name)?.as_ptr(), c"rust".as_ptr(), protocol.raw,
                                             ib.as_ptr(), ib.len() as u32, max_heap, 0, &mut id) }, name)?;
        self.actors.insert(id, Slot { handler: Box::new(handler), protocol, pending: None });
        Ok(id)
    }

    /// Hot upgrade. The old handler first finishes mail that only the old protocol can read.
    /// Then `handler` receives the MIGRATE turn and all later mail. Until then, a send that only
    /// one of the two protocols can read fails. If the MIGRATE turn fails, the core restores the
    /// heap and this binding restores the previous handler/protocol.
    pub fn upgrade<F>(&mut self, actor: ActorId, protocol: Protocol, handler: F) -> Result<()>
    where
        F: FnMut(&mut Turn) -> std::result::Result<(), Box<dyn std::error::Error>> + 'static,
    {
        if self.native_actors.contains(&actor) {
            return Err(Error { status: status::STATE, what: "upgrade: use publish for a native actor".into() });
        }
        check(unsafe { sys::atto_actor_upgrade(self.raw(), actor, protocol.raw) }, "upgrade")?;
        let slot = self.actors.get_mut(&actor).ok_or(Error { status: status::NO_SUCH_ACTOR, what: "upgrade".into() })?;
        slot.pending = Some((Box::new(handler), protocol));
        Ok(())
    }

    /// Rolls a waiting upgrade back if its MIGRATE turn has not started in `wait_ms` from now, or at
    /// once for 0. The old handler keeps all mail, and [`Runtime::controls`] reports `ROLLED_BACK`
    /// with `TIMEOUT`. Fails with `STATE` if no upgrade waits.
    pub fn upgrade_limit(&self, actor: ActorId, wait_ms: i64) -> Result<()> {
        check(unsafe { sys::atto_actor_upgrade_limit(self.raw(), actor, wait_ms) }, "upgrade_limit")
    }

    pub fn send(&self, to: ActorId, ty: &str, v: Value) -> Result<()> {
        self.send_raw(to, ty, &v.encode())
    }

    /// Request with a one-shot reply ticket. See [`Runtime::call`] for the blocking form.
    pub fn ask(&self, to: ActorId, ty: &str, v: Value) -> Result<Ask> {
        let b = v.encode();
        let mut k = 0;
        check(unsafe { sys::atto_ask(self.raw(), to, cstr(ty)?.as_ptr(), b.as_ptr(), b.len() as u32, &mut k) }, ty)?;
        Ok(Ask { id: k })
    }

    /// `Ok(None)` while pending; `Ok(Some(reply))` once replied; `Err` with the outcome otherwise
    /// (`NO_REPLY`, `GUEST_FAULT`, `STALE`, ...).
    pub fn poll(&self, ask: &Ask) -> Result<Option<Reply>> {
        let (mut outcome, mut tl, mut pl) = (0i32, 0u32, 0u32);
        let st = unsafe { sys::atto_ask_poll(self.raw(), ask.id, &mut outcome, ptr::null_mut(), 0, &mut tl, ptr::null_mut(), 0, &mut pl) };
        if st == status::IDLE {
            return Ok(None);
        }
        if st == status::BUFFER {
            let mut tb = vec![0u8; tl as usize + 1];
            let mut payload = vec![0u8; pl as usize];
            // The actor may have been upgraded since. The name is a static string.
            let kind = unsafe { sys::atto_ask_kind(self.raw(), ask.id) };
            let kind = if kind.is_null() { "bytes" } else { unsafe { CStr::from_ptr(kind) }.to_str().unwrap_or("bytes") };
            check(unsafe { sys::atto_ask_poll(self.raw(), ask.id, &mut outcome, tb.as_mut_ptr().cast(), tl + 1, &mut tl,
                                              payload.as_mut_ptr(), pl, &mut pl) }, "ask_poll")?;
            tb.truncate(tl as usize);
            let ty = String::from_utf8(tb).unwrap_or_default();
            let value = Value::decode(kind, &payload)?;
            return Ok(Some(Reply { ty, value }));
        }
        check(st, "ask_poll")?;
        check(outcome, "ask")?;
        Ok(Some(Reply { ty: String::new(), value: Value::Unit }))
    }

    pub fn cancel(&self, ask: &Ask) -> Result<()> {
        check(unsafe { sys::atto_ask_cancel(self.raw(), ask.id) }, "ask_cancel")
    }

    /// `ask` then run turns on this thread until it settles.
    pub fn call(&mut self, to: ActorId, ty: &str, v: Value) -> Result<Reply> {
        let ask = self.ask(to, ty, v)?;
        loop {
            if let Some(r) = self.poll(&ask)? {
                return Ok(r);
            }
            if !self.run_once()? {
                return Err(Error { status: status::STATE, what: "call: idle before the ask settled".into() });
            }
        }
    }

    pub fn send_raw(&self, to: ActorId, ty: &str, b: &[u8]) -> Result<()> {
        check(unsafe { sys::atto_send(self.raw(), to, cstr(ty)?.as_ptr(), b.as_ptr(), b.len() as u32) }, ty)
    }

    pub fn stop(&self, actor: ActorId) -> Result<()> {
        check(unsafe { sys::atto_actor_stop(self.raw(), actor) }, "stop")
    }

    pub fn state(&self, actor: ActorId) -> Result<i32> {
        let mut v = 0;
        check(unsafe { sys::atto_actor_state(self.raw(), actor, &mut v) }, "state")?;
        Ok(v)
    }

    pub fn run_once(&mut self) -> Result<bool> {
        let s = self.raw();
        let mut t = 0;
        let st = unsafe { sys::atto_next_turn(s, &mut t) };
        if st == status::IDLE {
            return Ok(false);
        }
        check(st, "next_turn")?;
        #[cfg(unix)]
        if let Some(ran) = self.native.as_ref().and_then(|host| host.run_turn(t)) {
            return ran.map(|()| true);
        }
        let (mut actor, mut kind, mut sender) = (0u64, 0i32, 0u64);
        check(unsafe { sys::atto_turn_info(s, t, &mut actor, &mut sender, &mut kind) }, "turn_info")?;
        let (mut tl, mut pl) = (0u32, 0u32);
        check(unsafe { sys::atto_turn_message(s, t, ptr::null_mut(), 0, &mut tl, ptr::null_mut(), 0, &mut pl) }, "turn_message")?;
        let mut tb = vec![0u8; tl as usize + 1];
        let mut payload = vec![0u8; pl as usize];
        check(unsafe { sys::atto_turn_message(s, t, tb.as_mut_ptr().cast(), tl + 1, &mut tl, payload.as_mut_ptr(), pl, &mut pl) }, "turn_message")?;
        tb.truncate(tl as usize);
        let ty = String::from_utf8(tb).unwrap_or_default();

        let mut previous = None;
        if kind == 1 {
            if let Some(slot) = self.actors.get_mut(&actor) {
                if let Some((h, p)) = slot.pending.take() {
                    previous = Some((std::mem::replace(&mut slot.handler, h), std::mem::replace(&mut slot.protocol, p)));
                }
            }
        }

        let sys_arc = &self.sys;
        let outcome = match self.actors.get_mut(&actor) {
            None => status::GUEST_FAULT,
            Some(slot) => {
                let mut turn = Turn { s, t, sys: sys_arc, self_id: actor, sender, kind, ty, payload, protocol: &slot.protocol };
                let handler = &mut slot.handler;
                match catch_unwind(AssertUnwindSafe(|| handler(&mut turn))) {
                    Ok(Ok(())) => status::OK,
                    _ => status::GUEST_FAULT,
                }
            }
        };
        check(unsafe { sys::atto_turn_end(s, t, outcome) }, "turn_end")?;
        if outcome != status::OK {
            if let (Some((h, p)), Some(slot)) = (previous, self.actors.get_mut(&actor)) {
                slot.handler = h;
                slot.protocol = p;
            }
        }
        Ok(true)
    }

    pub fn run(&mut self) -> Result<usize> {
        let mut n = 0;
        while self.run_once()? {
            n += 1;
        }
        Ok(n)
    }

    pub fn recv(&self) -> Result<Option<Message>> {
        let (mut sender, mut tl, mut pl) = (0u64, 0u32, 0u32);
        let st = unsafe { sys::atto_host_recv(self.raw(), &mut sender, ptr::null_mut(), 0, &mut tl, ptr::null_mut(), 0, &mut pl) };
        if st == status::IDLE {
            return Ok(None);
        }
        if st != status::BUFFER {
            check(st, "host_recv")?;
        }
        let mut tb = vec![0u8; tl as usize + 1];
        let mut payload = vec![0u8; pl as usize];
        check(unsafe { sys::atto_host_recv(self.raw(), &mut sender, tb.as_mut_ptr().cast(), tl + 1, &mut tl, payload.as_mut_ptr(), pl, &mut pl) }, "host_recv")?;
        tb.truncate(tl as usize);
        Ok(Some(Message { sender, ty: String::from_utf8(tb).unwrap_or_default(), payload }))
    }

    pub fn controls(&self) -> Vec<Control> {
        let mut out = Vec::new();
        let (mut a, mut k, mut d) = (0u64, 0i32, 0i32);
        while unsafe { sys::atto_next_control(self.raw(), &mut a, &mut k, &mut d) } == status::OK {
            out.push(Control { actor: a, kind: k, detail: d });
        }
        out
    }

    /// (reserved, committed, live actors)
    pub fn stats(&self) -> Result<(u64, u64, u32)> {
        let (mut r, mut c, mut n) = (0, 0, 0);
        check(unsafe { sys::atto_system_stats(self.raw(), &mut r, &mut c, &mut n) }, "stats")?;
        Ok((r, c, n))
    }

    pub fn abi_json(&self, actor: ActorId) -> Result<String> {
        let mut n = 0u32;
        let st = unsafe { sys::atto_actor_abi_json(self.raw(), actor, ptr::null_mut(), 0, &mut n) };
        if st != status::BUFFER {
            check(st, "abi_json")?;
        }
        let mut b = vec![0u8; n as usize + 1];
        check(unsafe { sys::atto_actor_abi_json(self.raw(), actor, b.as_mut_ptr().cast(), n + 1, &mut n) }, "abi_json")?;
        b.truncate(n as usize);
        Ok(String::from_utf8(b).unwrap_or_default())
    }
}
