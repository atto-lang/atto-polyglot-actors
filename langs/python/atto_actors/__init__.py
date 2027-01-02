"""Python binding for the atto actor host ABI (src/include/atto/actor.h).

Pure ctypes: no compilation step. The native library is found via
$ATTO_ACTOR_LIB, else <repo>/build/libatto_actor.{dylib,so,dll}.

Python exceptions never cross into C: Runtime.run_once catches anything a
handler raises and ends the turn with ATTO_E_GUEST_FAULT.
"""
import ctypes as C
import os
import struct
import sys
import threading

ABI_MAJOR = 1

OK, IDLE = 0, 1
STATUS = {
    0: "ATTO_OK", 1: "ATTO_IDLE", -1: "ATTO_E_INVALID_ARG", -2: "ATTO_E_ABI_MISMATCH",
    -3: "ATTO_E_NO_SUCH_ACTOR", -4: "ATTO_E_STALE", -5: "ATTO_E_NOT_IN_TURN",
    -6: "ATTO_E_PROTOCOL", -7: "ATTO_E_PAYLOAD", -8: "ATTO_E_BUDGET", -9: "ATTO_E_ADMISSION",
    -10: "ATTO_E_BOUNDS", -11: "ATTO_E_MAILBOX_FULL", -12: "ATTO_E_BUFFER", -13: "ATTO_E_TICKET",
    -14: "ATTO_E_STATE", -15: "ATTO_E_GUEST_FAULT", -16: "ATTO_E_NO_MEMORY", -17: "ATTO_E_NO_REPLY",
    -18: "ATTO_E_TIMEOUT",
}
globals().update({name: code for code, name in STATUS.items()})

RUNNING, FAILED, STOPPED = 1, 2, 3
TURN_MESSAGE, TURN_MIGRATE, TURN_START, TURN_STOP = 0, 1, 2, 3
CONTROL_FAILED, CONTROL_STOPPED, CONTROL_DEAD_LETTER, CONTROL_UPGRADED, CONTROL_ROLLED_BACK = 1, 2, 3, 4, 5
HOST = 0


class AttoError(Exception):
    def __init__(self, status, what=""):
        self.status = status
        super().__init__("%s: %s" % (what, STATUS.get(status, status)))


def _find_library():
    env = os.environ.get("ATTO_ACTOR_LIB")
    if env:
        return env
    root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
    ext = {"darwin": "dylib", "win32": "dll"}.get(sys.platform, "so")
    name = "atto_actor.dll" if ext == "dll" else "libatto_actor." + ext
    return os.path.join(root, "build", name)


_lib = C.CDLL(_find_library())
u8p, u32, u64, i32, i64 = C.POINTER(C.c_uint8), C.c_uint32, C.c_uint64, C.c_int32, C.c_int64
_sys, _proto, _cs = C.c_void_p, C.c_void_p, C.c_char_p


def _fn(name, restype, *argtypes):
    f = getattr(_lib, name)
    f.restype, f.argtypes = restype, list(argtypes)
    return f


_status_name = _fn("atto_status_name", _cs, i32)
abi_version = _fn("atto_abi_version", u32)
_system_create = _fn("atto_system_create", i32, u32, _cs, u64, C.POINTER(_sys))
_system_destroy = _fn("atto_system_destroy", None, _sys)
_system_stats = _fn("atto_system_stats", i32, _sys, C.POINTER(u64), C.POINTER(u64), C.POINTER(u32))
_protocol_create = _fn("atto_protocol_create", i32, C.POINTER(_proto))
_protocol_destroy = _fn("atto_protocol_destroy", None, _proto)
_protocol_receives = _fn("atto_protocol_receives", i32, _proto, _cs, _cs)
_protocol_sends = _fn("atto_protocol_sends", i32, _proto, _cs, _cs)
_protocol_answers = _fn("atto_protocol_answers", i32, _proto, _cs, _cs)
_protocol_state = _fn("atto_protocol_state", i32, _proto, u32)
_protocol_field = _fn("atto_protocol_field", i32, _proto, _cs, _cs, u32)
_protocol_on_start = _fn("atto_protocol_on_start", i32, _proto, _cs)
_protocol_on_stop = _fn("atto_protocol_on_stop", i32, _proto)
_value_validate = _fn("atto_value_validate", i32, u8p, u32)
_actor_spawn = _fn("atto_actor_spawn", i32, _sys, _cs, _cs, _proto, u8p, u32, u64, u32, C.POINTER(u64))
_ask = _fn("atto_ask", i32, _sys, u64, _cs, u8p, u32, C.POINTER(u64))
_ask_poll = _fn("atto_ask_poll", i32, _sys, u64, C.POINTER(i32), C.c_char_p, u32, C.POINTER(u32), u8p, u32, C.POINTER(u32))
_ask_kind = _fn("atto_ask_kind", _cs, _sys, u64)
_ask_cancel = _fn("atto_ask_cancel", i32, _sys, u64)
_turn_reply = _fn("atto_turn_reply", i32, _sys, u64, _cs, u8p, u32)
_actor_stop = _fn("atto_actor_stop", i32, _sys, u64)
_actor_state = _fn("atto_actor_state", i32, _sys, u64, C.POINTER(i32))
_actor_upgrade = _fn("atto_actor_upgrade", i32, _sys, u64, _proto)
_actor_upgrade_limit = _fn("atto_actor_upgrade_limit", i32, _sys, u64, i64)
_actor_abi_json = _fn("atto_actor_abi_json", i32, _sys, u64, C.c_char_p, u32, C.POINTER(u32))
_send = _fn("atto_send", i32, _sys, u64, _cs, u8p, u32)
_next_turn = _fn("atto_next_turn", i32, _sys, C.POINTER(u64))
_turn_info = _fn("atto_turn_info", i32, _sys, u64, C.POINTER(u64), C.POINTER(u64), C.POINTER(i32))
_turn_message = _fn("atto_turn_message", i32, _sys, u64, C.c_char_p, u32, C.POINTER(u32), u8p, u32, C.POINTER(u32))
_turn_send = _fn("atto_turn_send", i32, _sys, u64, u64, _cs, u8p, u32)
_turn_end = _fn("atto_turn_end", i32, _sys, u64, i32)
_host_recv = _fn("atto_host_recv", i32, _sys, C.POINTER(u64), C.c_char_p, u32, C.POINTER(u32), u8p, u32, C.POINTER(u32))
_next_control = _fn("atto_next_control", i32, _sys, C.POINTER(u64), C.POINTER(i32), C.POINTER(i32))
_heap_alloc = _fn("atto_heap_alloc", i32, _sys, u64, u32, C.POINTER(u32))
_heap_read = _fn("atto_heap_read", i32, _sys, u64, u32, u8p, u32)
_heap_write = _fn("atto_heap_write", i32, _sys, u64, u32, u8p, u32)
_heap_get_i64 = _fn("atto_heap_get_i64", i32, _sys, u64, u32, C.POINTER(i64))
_heap_set_i64 = _fn("atto_heap_set_i64", i32, _sys, u64, u32, i64)
_heap_get_f64 = _fn("atto_heap_get_f64", i32, _sys, u64, u32, C.POINTER(C.c_double))
_heap_set_f64 = _fn("atto_heap_set_f64", i32, _sys, u64, u32, C.c_double)
_heap_get_bool = _fn("atto_heap_get_bool", i32, _sys, u64, u32, u8p)
_heap_set_bool = _fn("atto_heap_set_bool", i32, _sys, u64, u32, C.c_uint8)
_turn_ticket = _fn("atto_turn_ticket", i32, _sys, u64, C.POINTER(u64))
_wake = _fn("atto_wake", i32, _sys, u64, _cs, u8p, u32)
_ticket_cancel = _fn("atto_ticket_cancel", i32, _sys, u64)


def _check(status, what):
    if status != OK:
        raise AttoError(status, what)


def _buf(data):
    data = bytes(data or b"")
    return (C.c_uint8 * len(data)).from_buffer_copy(data) if data else None, len(data)


# ---- canonical scalar codecs (ffi-boundary v1) ---------------------------------

def enc_i64(v):
    return struct.pack("<q", v)


def dec_i64(b):
    return struct.unpack("<q", bytes(b))[0]


def enc_f64(v):
    return struct.pack("<d", v)  # the core canonicalises NaN on delivery


def dec_f64(b):
    return struct.unpack("<d", bytes(b))[0]


def enc_bool(v):
    if v not in (True, False, 0, 1):
        raise AttoError(ATTO_E_PAYLOAD, "enc_bool")
    return b"\x01" if v else b"\x00"


def enc_utf8(s):
    return s.encode("utf-8")


# ---- structured values ("value" kind; canonical encoding in actor.h) -----------

class ActorRef(int):
    """An actor id carried inside a structured value. An address, not authority."""

    def __repr__(self):
        return "ActorRef(%d)" % int(self)


def enc_value(v):
    out = bytearray()

    def w(x):
        if x is None:
            out.append(0x00)
        elif isinstance(x, bool):
            out.extend(b"\x01" + (b"\x01" if x else b"\x00"))
        elif isinstance(x, ActorRef):
            out.extend(b"\x08" + struct.pack("<Q", int(x)))
        elif isinstance(x, int):
            out.extend(b"\x02" + struct.pack("<q", x))  # struct raises on out-of-range ints
        elif isinstance(x, float):
            out.extend(b"\x03" + struct.pack("<d", x))
        elif isinstance(x, str):
            b = x.encode("utf-8")
            out.extend(b"\x04" + struct.pack("<I", len(b)) + b)
        elif isinstance(x, (bytes, bytearray, memoryview)):
            b = bytes(x)
            out.extend(b"\x05" + struct.pack("<I", len(b)) + b)
        elif isinstance(x, (list, tuple)):
            out.extend(b"\x06" + struct.pack("<I", len(x)))
            for item in x:
                w(item)
        elif isinstance(x, dict):
            items = sorted(((k.encode("utf-8"), val) for k, val in x.items()), key=lambda kv: kv[0])
            out.extend(b"\x07" + struct.pack("<I", len(items)))
            for kb, val in items:
                out.extend(struct.pack("<I", len(kb)) + kb)
                w(val)
        else:
            raise TypeError("cannot encode %r as an atto value" % (type(x),))

    w(v)
    return bytes(out)


def dec_value(b):
    b = bytes(b)
    buf, n = _buf(b)
    _check(_value_validate(buf, n), "value")   # the core is the validator
    pos = 0

    def r():
        nonlocal pos
        tag = b[pos]
        pos += 1
        if tag == 0x00:
            return None
        if tag == 0x01:
            pos += 1
            return b[pos - 1] == 1
        if tag in (0x02, 0x03, 0x08):
            raw = b[pos:pos + 8]
            pos += 8
            return {0x02: lambda: struct.unpack("<q", raw)[0], 0x03: lambda: struct.unpack("<d", raw)[0],
                    0x08: lambda: ActorRef(struct.unpack("<Q", raw)[0])}[tag]()
        (ln,) = struct.unpack("<I", b[pos:pos + 4])
        pos += 4
        if tag in (0x04, 0x05):
            raw = b[pos:pos + ln]
            pos += ln
            return raw.decode("utf-8") if tag == 0x04 else raw
        if tag == 0x06:
            return [r() for _ in range(ln)]
        out = {}
        for _ in range(ln):
            (kl,) = struct.unpack("<I", b[pos:pos + 4])
            pos += 4
            k = b[pos:pos + kl].decode("utf-8")
            pos += kl
            out[k] = r()
        return out

    return r()


ENCODERS = {"unit": lambda v=None: b"", "bool": enc_bool, "i64": enc_i64, "f64": enc_f64,
            "utf8": enc_utf8, "bytes": bytes, "value": enc_value}
DECODERS = {"unit": lambda b: None, "bool": lambda b: b == b"\x01", "i64": dec_i64, "f64": dec_f64,
            "utf8": lambda b: bytes(b).decode("utf-8"), "bytes": bytes, "value": dec_value}


def _encode(kind, value):
    """Encode value per a declared kind. Undeclared types pass raw bytes through so
    the core, not the binding, is what rejects them (ATTO_E_PROTOCOL)."""
    if kind is None:
        return bytes(value or b"")
    if kind == "unit":
        return b""
    return ENCODERS[kind](value)


# ---- protocol -----------------------------------------------------------------

class Protocol:
    """Language-neutral actor protocol + state schema. Copied by the runtime at spawn."""

    def __init__(self, receives=None, sends=None, state_version=1, fields=None, on_start=None, on_stop=False,
                 answers=None):
        p = _proto()
        _check(_protocol_create(C.byref(p)), "atto_protocol_create")
        self._p = p
        self.receives_kinds, self.sends_kinds, self.offsets = {}, {}, {}
        for t, k in (receives or {}).items():
            self.receives(t, k)
        for t, k in (sends or {}).items():
            self.sends(t, k)
        for request, types in (answers or {}).items():
            self.answers(request, *([types] if isinstance(types, str) else types))
        self.state(state_version)
        for name, (kind, off) in (fields or {}).items():
            self.field(name, kind, off)
        self.start_kind = None
        if on_start:
            self.on_start(on_start)
        if on_stop:
            self.on_stop()

    def on_start(self, init_kind):
        """First turn is a START turn carrying the spawn init (checked against init_kind)."""
        _check(_protocol_on_start(self._p, init_kind.encode()), "on_start")
        self.start_kind = init_kind
        return self

    def on_stop(self):
        """stop() runs a final STOP turn whose sends are committed."""
        _check(_protocol_on_stop(self._p), "on_stop")
        return self

    def receives(self, type_, kind):
        _check(_protocol_receives(self._p, type_.encode(), kind.encode()), "receives " + type_)
        self.receives_kinds[type_] = kind
        return self

    def sends(self, type_, kind):
        _check(_protocol_sends(self._p, type_.encode(), kind.encode()), "sends " + type_)
        self.sends_kinds[type_] = kind
        return self

    def answers(self, request, *types):
        """Declares the possible answers of a request. A reply of another type is refused, and an
        upgrade that changes the answers lets the old handler finish the requests it was sent."""
        for t in types:
            _check(_protocol_answers(self._p, request.encode(), t.encode()), "answers %s -> %s" % (request, t))
        return self

    def state(self, version):
        _check(_protocol_state(self._p, version), "state")
        return self

    def field(self, name, kind, offset):
        _check(_protocol_field(self._p, name.encode(), kind.encode(), offset), "field " + name)
        self.offsets[name] = (kind, offset)
        return self

    def __del__(self):
        if getattr(self, "_p", None):
            _protocol_destroy(self._p)
            self._p = None


# ---- turn ---------------------------------------------------------------------

class Turn:
    """One turn of one actor. Only valid inside the handler it is passed to."""

    def __init__(self, rt, turn_id):
        self._s, self._t, self._rt = rt._s, turn_id, rt
        actor, sender, kind = u64(), u64(), i32()
        _check(_turn_info(self._s, turn_id, C.byref(actor), C.byref(sender), C.byref(kind)), "turn_info")
        self.self_id, self.sender, self.kind = actor.value, sender.value, kind.value
        tl, pl = u32(), u32()
        _check(_turn_message(self._s, turn_id, None, 0, C.byref(tl), None, 0, C.byref(pl)), "turn_message")
        tb = C.create_string_buffer(tl.value + 1)
        pb = (C.c_uint8 * max(pl.value, 1))()
        _check(_turn_message(self._s, turn_id, tb, tl.value + 1, C.byref(tl), pb, pl.value, C.byref(pl)), "turn_message")
        self.type = tb.value.decode()
        self.payload = bytes(pb[:pl.value])
        if self.is_migration:
            rt._begin_migration(self.self_id)
        self.proto = rt._protocols.get(self.self_id)

    @property
    def is_migration(self):
        return self.kind == TURN_MIGRATE

    @property
    def is_start(self):
        return self.kind == TURN_START

    @property
    def is_stop(self):
        return self.kind == TURN_STOP

    @property
    def value(self):
        """Payload decoded per the declared kind (receives, START init, MIGRATE version)."""
        kind = {TURN_MIGRATE: "i64", TURN_START: self.proto.start_kind, TURN_STOP: "unit"}.get(
            self.kind) or self.proto.receives_kinds[self.type]
        return DECODERS[kind](self.payload)

    def send(self, to, type_, value=None):
        b, n = _buf(_encode(self.proto.sends_kinds.get(type_), value))
        _check(_turn_send(self._s, self._t, to, type_.encode(), b, n), "turn_send " + type_)

    def reply(self, type_, value=None):
        """Answer an ask (at most once), or send back to the sender for ordinary mail."""
        b, n = _buf(_encode(self.proto.sends_kinds.get(type_), value))
        _check(_turn_reply(self._s, self._t, type_.encode(), b, n), "turn_reply " + type_)

    # Heap: copy-only, turn-scoped. Field names resolve via the protocol's schema.
    def _off(self, where):
        return self.proto.offsets[where][1] if isinstance(where, str) else where

    def get_i64(self, where):
        v = i64()
        _check(_heap_get_i64(self._s, self._t, self._off(where), C.byref(v)), "heap_get_i64")
        return v.value

    def set_i64(self, where, value):
        _check(_heap_set_i64(self._s, self._t, self._off(where), value), "heap_set_i64")

    def get_f64(self, where):
        v = C.c_double()
        _check(_heap_get_f64(self._s, self._t, self._off(where), C.byref(v)), "heap_get_f64")
        return v.value

    def set_f64(self, where, value):
        _check(_heap_set_f64(self._s, self._t, self._off(where), value), "heap_set_f64")

    def get_bool(self, where):
        v = C.c_uint8()
        _check(_heap_get_bool(self._s, self._t, self._off(where), C.byref(v)), "heap_get_bool")
        return bool(v.value)

    def set_bool(self, where, value):
        _check(_heap_set_bool(self._s, self._t, self._off(where), 1 if value else 0), "heap_set_bool")

    def alloc(self, size):
        o = u32()
        _check(_heap_alloc(self._s, self._t, size, C.byref(o)), "heap_alloc")
        return o.value

    def read(self, offset, length):
        b = (C.c_uint8 * max(length, 1))()
        _check(_heap_read(self._s, self._t, offset, b, length), "heap_read")
        return bytes(b[:length])

    def write(self, offset, data):
        b, n = _buf(data)
        _check(_heap_write(self._s, self._t, offset, b, n), "heap_write")

    def ticket(self):
        """One-shot wake ticket: lets another thread resume this actor by mail."""
        k = u64()
        _check(_turn_ticket(self._s, self._t, C.byref(k)), "turn_ticket")
        return Ticket(self._rt, k.value, self.proto)


class Ticket:
    def __init__(self, rt, ticket_id, proto):
        self._rt, self.id, self._proto = rt, ticket_id, proto

    def wake(self, type_, value=None):
        b, n = _buf(_encode(self._proto.receives_kinds.get(type_), value))
        _check(_wake(self._rt._s, self.id, type_.encode(), b, n), "wake " + type_)

    def cancel(self):
        _check(_ticket_cancel(self._rt._s, self.id), "ticket_cancel")


# ---- runtime ------------------------------------------------------------------

class Ask:
    def __init__(self, rt, ask_id):
        self._rt, self.id = rt, ask_id

    def poll(self):
        """None while pending; (type, value) once replied; raises AttoError on any other outcome."""
        s = self._rt._s
        outcome, tl, pl = i32(), u32(), u32()
        st = _ask_poll(s, self.id, C.byref(outcome), None, 0, C.byref(tl), None, 0, C.byref(pl))
        if st == IDLE:
            return None
        if st == ATTO_E_BUFFER:
            tb = C.create_string_buffer(tl.value + 1)
            pb = (C.c_uint8 * max(pl.value, 1))()
            kind = (_ask_kind(s, self.id) or b"bytes").decode()  # the actor may have been upgraded since
            st = _ask_poll(s, self.id, C.byref(outcome), tb, tl.value + 1, C.byref(tl), pb, pl.value, C.byref(pl))
            _check(st, "ask_poll")
            type_ = tb.value.decode()
            return type_, DECODERS[kind](bytes(pb[:pl.value]))
        _check(st, "ask_poll")
        _check(outcome.value, "ask")
        return None, None

    def cancel(self):
        _check(_ask_cancel(self._rt._s, self.id), "ask_cancel")


# ---- actors compiled from Atto source (atto/native_image.h) --------------------

class _NativeOptions(C.Structure):
    _fields_ = [("size", u32), ("mailbox_capacity", u32), ("max_heap_bytes", u64),
                ("message_type", _cs), ("reply_type", _cs), ("field_names", C.c_void_p)]


# The native layer is POSIX only, so a library may lack it.
NATIVE_IMAGES = hasattr(_lib, "atto_native_image_load")
if NATIVE_IMAGES:
    _image, _host = C.c_void_p, C.c_void_p
    _native_image_load = _fn("atto_native_image_load", i32, _cs, C.c_char_p, _cs, C.POINTER(_image))
    _native_image_release = _fn("atto_native_image_release", None, _image)
    _native_image_describe = _fn("atto_native_image_describe", i32, _image, _cs, u32)
    _native_host_create = _fn("atto_native_host_create", i32, _sys, C.POINTER(_host))
    _native_host_destroy = _fn("atto_native_host_destroy", None, _host)
    _native_spawn = _fn("atto_native_spawn", i32, _host, _image, _cs, C.POINTER(_NativeOptions), C.POINTER(u64))
    _native_publish = _fn("atto_native_publish", i32, _host, u64, _image)
    _native_run_turn = _fn("atto_native_run_turn", i32, _host, u64)


class NativeImage:
    """One actor compiled by atto-source.llvm or atto-source.cranelift and linked
    with native_image_stub.c. Any number of actors and runtimes can use it.

    sha256 (hex or 32 bytes) refuses a file with any other digest before its code
    runs; take it from a trusted release record. manifest is the path of a file the
    compiler wrote next to the image. Either kind gives the real field names, and an
    .attoabi file also says whether the actor replies.

    Native code is trusted: a crash in it takes this process down.
    """

    def __init__(self, path, actor_type, sha256=None, manifest=None):
        self._p = None
        if not NATIVE_IMAGES:
            raise RuntimeError("this build of the atto actor library cannot run native images")
        path = os.fspath(path)
        digest = bytes.fromhex(sha256) if isinstance(sha256, str) else sha256
        if digest is not None and len(digest) != 32:
            raise ValueError("sha256 must be 64 hex digits or 32 bytes")
        with open(path, "rb"):  # a missing file is Python's error to raise
            pass
        p = _image()
        _check(_native_image_load(os.fsencode(path), digest, actor_type.encode(), C.byref(p)), "load_image " + path)
        self._p, self.actor_type = p, actor_type
        if manifest is not None:
            with open(manifest, "rb") as f:
                text = f.read()
            _check(_native_image_describe(p, text, len(text)), "manifest %s does not describe %s" % (manifest, path))

    def __del__(self):
        if getattr(self, "_p", None):
            _native_image_release(self._p)
            self._p = None


class _NativeKinds:
    """What send, ask and call need to know about a native actor's messages."""
    start_kind = None

    def __init__(self, message, reply):
        self.receives_kinds = {message: "i64"}
        self.sends_kinds = {reply or "Reply": "i64"}


class Runtime:
    def __init__(self, substrate="cpython", tenant_budget=64 << 20):
        s = _sys()
        _check(_system_create(ABI_MAJOR, substrate.encode(), tenant_budget, C.byref(s)), "atto_system_create")
        self._s = s
        self._handlers, self._protocols = {}, {}
        self._native = None  # created with the first native actor
        self._pending = {}  # actor -> (handler, protocol) that waits for its MIGRATE turn
        self._upgrading = threading.Lock()  # another thread may take the MIGRATE turn at once
        self._previous = {}  # actor -> (handler, protocol) to restore if a migration rolls back

    def close(self):
        if getattr(self, "_native", None):
            _native_host_destroy(self._native)
            self._native = None
        if getattr(self, "_s", None):
            _system_destroy(self._s)
            self._s = None

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def __del__(self):
        self.close()

    def spawn(self, name, protocol, handler, max_heap=64 << 10, mailbox=0, init=None):
        """handler(turn) runs once per turn, in Python, on the thread calling run().
        init is the START payload when the protocol declares on_start."""
        out = u64()
        b, n = _buf(_encode(protocol.start_kind, init) if protocol.start_kind else b"")
        _check(_actor_spawn(self._s, name.encode(), b"python", protocol._p, b, n, max_heap, mailbox, C.byref(out)),
               "spawn " + name)
        self._handlers[out.value], self._protocols[out.value] = handler, protocol
        return out.value

    load_image = staticmethod(NativeImage)

    def spawn_native(self, name, image, message="Message", reply=None, max_heap=64 << 10, mailbox=0):
        """Run an actor compiled from Atto source. It takes int messages of type
        `message` and answers with ints of type `reply`. An image loaded with its
        .attoabi file knows whether its actor answers, and reply is then "Reply"
        unless you name it. Without that file, leave reply out if the actor never
        sends: a call then raises ATTO_E_NO_REPLY instead of returning a made-up 0."""
        if self._native is None:
            h = _host()
            _check(_native_host_create(self._s, C.byref(h)), "native_host_create")
            self._native = h
        options = _NativeOptions(C.sizeof(_NativeOptions), mailbox, max_heap, message.encode(),
                                 reply.encode() if reply else None, None)
        out = u64()
        _check(_native_spawn(self._native, image._p, name.encode(), C.byref(options), C.byref(out)),
               "spawn_native " + name)
        self._protocols[out.value] = _NativeKinds(message, reply)
        return out.value

    def publish(self, actor, image):
        """Give a live native actor new code between two of its turns. State, mailbox
        and id stay. If the state layout changed, the next turn migrates it, and a
        failed migration keeps the old state and code (CONTROL_ROLLED_BACK).
        Raises ATTO_E_STATE if no rule can convert the state, or while an earlier
        migration is still waiting to run."""
        if not isinstance(self._protocols.get(actor), _NativeKinds):
            raise AttoError(ATTO_E_NO_SUCH_ACTOR, "publish: not a native actor of this runtime")
        _check(_native_publish(self._native, actor, image._p), "publish")

    def upgrade(self, actor, protocol, handler):
        """Hot upgrade. The old handler first finishes mail that only the old protocol can read.
        Then handler gets the MIGRATE turn (turn.is_migration) and all later mail. Until then,
        a send that only one of the two protocols can read raises AttoError."""
        if isinstance(self._protocols.get(actor), _NativeKinds):
            raise AttoError(ATTO_E_STATE, "upgrade: use publish() for a native actor")
        with self._upgrading:
            _check(_actor_upgrade(self._s, actor, protocol._p), "upgrade")
            self._pending[actor] = (handler, protocol)

    def upgrade_limit(self, actor, wait_ms):
        """Roll a waiting upgrade back if its MIGRATE turn has not started in wait_ms from now, or at
        once for 0. The old handler keeps all mail, and controls() reports CONTROL_ROLLED_BACK with
        ATTO_E_TIMEOUT. Raises ATTO_E_STATE if no upgrade waits."""
        _check(_actor_upgrade_limit(self._s, actor, wait_ms), "upgrade_limit")

    def _begin_migration(self, actor):
        with self._upgrading:
            pending = self._pending.pop(actor, None)
        if pending:
            self._previous[actor] = (self._handlers[actor], self._protocols[actor])
            self._handlers[actor], self._protocols[actor] = pending

    def send(self, to, type_, value=None):
        proto = self._protocols.get(to)
        b, n = _buf(_encode(proto.receives_kinds.get(type_) if proto else None, value))
        _check(_send(self._s, to, type_.encode(), b, n), "send " + type_)

    def ask(self, to, type_, value=None):
        """Request with a one-shot reply ticket. Returns an Ask; see call() for the blocking form."""
        proto = self._protocols.get(to)
        b, n = _buf(_encode(proto.receives_kinds.get(type_) if proto else None, value))
        k = u64()
        _check(_ask(self._s, to, type_.encode(), b, n, C.byref(k)), "ask " + type_)
        return Ask(self, k.value)

    def call(self, to, type_, value=None):
        """ask() then run turns on this thread until it settles. Returns (type, decoded value);
        raises AttoError with the outcome (e.g. ATTO_E_NO_REPLY, ATTO_E_GUEST_FAULT) otherwise."""
        a = self.ask(to, type_, value)
        while True:
            r = a.poll()
            if r is not None:
                return r
            if not self.run_once():
                raise AttoError(ATTO_E_STATE, "call: idle before the ask settled")

    def send_raw(self, to, type_, data):
        b, n = _buf(data)
        _check(_send(self._s, to, type_.encode(), b, n), "send " + type_)

    def stop(self, actor):
        _check(_actor_stop(self._s, actor), "stop")

    def state(self, actor):
        v = i32()
        _check(_actor_state(self._s, actor, C.byref(v)), "state")
        return v.value

    def run_once(self):
        t = u64()
        st = _next_turn(self._s, C.byref(t))
        if st == IDLE:
            return False
        _check(st, "next_turn")
        if self._native is not None:
            st = _native_run_turn(self._native, t.value)
            if st != ATTO_E_NO_SUCH_ACTOR:  # that one means the actor is ours
                _check(st, "native_run_turn")
                return True
        outcome, actor, migrating = OK, None, False
        try:
            turn = Turn(self, t.value)
            actor, migrating = turn.self_id, turn.is_migration
            self._handlers[actor](turn)
        except Exception:  # guest fault: never unwind into C
            outcome = ATTO_E_GUEST_FAULT
        _check(_turn_end(self._s, t.value, outcome), "turn_end")
        if migrating:
            previous = self._previous.pop(actor, None)
            if outcome != OK and previous:  # the core rolled the heap back; roll the code back too
                self._handlers[actor], self._protocols[actor] = previous
        return True

    def run(self):
        n = 0
        while self.run_once():
            n += 1
        return n

    def recv(self):
        """Next message actors sent to HOST as (sender, type, raw payload bytes), or None."""
        sender, tl, pl = u64(), u32(), u32()
        st = _host_recv(self._s, C.byref(sender), None, 0, C.byref(tl), None, 0, C.byref(pl))
        if st == IDLE:
            return None
        if st != ATTO_E_BUFFER:
            _check(st, "host_recv")
        tb = C.create_string_buffer(tl.value + 1)
        pb = (C.c_uint8 * max(pl.value, 1))()
        _check(_host_recv(self._s, C.byref(sender), tb, tl.value + 1, C.byref(tl), pb, pl.value, C.byref(pl)),
               "host_recv")
        return sender.value, tb.value.decode(), bytes(pb[:pl.value])

    def controls(self):
        out = []
        a, k, d = u64(), i32(), i32()
        while _next_control(self._s, C.byref(a), C.byref(k), C.byref(d)) == OK:
            out.append((a.value, k.value, d.value))
        return out

    def stats(self):
        r, c, n = u64(), u64(), u32()
        _check(_system_stats(self._s, C.byref(r), C.byref(c), C.byref(n)), "stats")
        return {"reserved": r.value, "committed": c.value, "live": n.value}

    def abi_json(self, actor):
        n = u32()
        st = _actor_abi_json(self._s, actor, None, 0, C.byref(n))
        if st != ATTO_E_BUFFER:
            _check(st, "abi_json")
        b = C.create_string_buffer(n.value + 1)
        _check(_actor_abi_json(self._s, actor, b, n.value + 1, C.byref(n)), "abi_json")
        return b.value.decode()


__all__ = ["Runtime", "Protocol", "Turn", "Ticket", "Ask", "ActorRef", "NativeImage", "NATIVE_IMAGES", "AttoError", "HOST", "abi_version",
           "enc_value", "dec_value",
           "enc_i64", "dec_i64", "enc_f64", "dec_f64", "enc_bool", "enc_utf8"]
