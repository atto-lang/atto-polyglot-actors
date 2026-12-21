"""atto ABI binding for Python via ctypes (dlopen, no build step).

Reproduces the 16-byte value layout of src/include/atto/abi.h exactly and
loads build/libatto_abi.{dylib,so}. Fail-closed accessors come free: they
are the C library's.
"""
from __future__ import annotations

import ctypes
import os
import sys
from pathlib import Path

# ---------------------------------------------------------------- value model

ATTO_NIL, ATTO_BOOL, ATTO_I64, ATTO_F64 = 0, 1, 2, 3
ATTO_STRING, ATTO_LIST, ATTO_MAP, ATTO_PID = 4, 5, 6, 7


class AttoValue(ctypes.Structure):
    """16-byte POD: tag + 3 pad + u32 len + 8-byte payload."""
    _fields_ = [("tag", ctypes.c_uint8),
                ("pad0", ctypes.c_uint8),
                ("pad1", ctypes.c_uint8),
                ("pad2", ctypes.c_uint8),
                ("len", ctypes.c_uint32),
                ("u", ctypes.c_uint64)]  # opaque payload view (i64/f64/ptr/pid)


class AttoList(ctypes.Structure):
    _fields_ = [("items", ctypes.POINTER(AttoValue)),
                ("len", ctypes.c_uint32)]


class AttoPair(ctypes.Structure):
    _fields_ = [("key", ctypes.c_char_p),
                ("key_len", ctypes.c_uint32),
                ("value", AttoValue)]


class AttoMap(ctypes.Structure):
    _fields_ = [("pairs", ctypes.POINTER(AttoPair)),
                ("len", ctypes.c_uint32)]


class AttoHost(ctypes.Structure):
    _fields_ = [("ctx", ctypes.c_void_p),
                ("send", ctypes.c_void_p),
                ("reply", ctypes.c_void_p),
                ("log", ctypes.c_void_p)]


class AttoActorOps(ctypes.Structure):
    _fields_ = [("ctx", ctypes.c_void_p),
                ("on_spawn", ctypes.c_void_p),
                ("on_message", ctypes.c_void_p),
                ("on_terminate", ctypes.c_void_p)]


assert ctypes.sizeof(AttoValue) == 16


# ---------------------------------------------------------------- library load


def _find_library() -> str:
    here = Path(__file__).resolve().parent
    default_name = ("libatto_abi.dylib" if sys.platform == "darwin"
                    else "libatto_abi.so")
    candidates = [
        os.environ.get("ATTO_ABI_LIB"),
        str(here / ".." / ".." / "build" / default_name),
    ]
    for c in candidates:
        if c and Path(c).exists():
            return str(c)
    raise FileNotFoundError(
        "libatto_abi not found; build it with `cmake -S . -B build && "
        "cmake --build build`")


_lib = ctypes.CDLL(_find_library())

# ---------------------------------------------------------------- constructors

# Scaffold keep-alive: C values point into Python-owned buffers, and a
# 16-byte value carries no _objects tracking, so every backing allocation
# must outlive the call that created it. The real chapter-27 host charges
# these to the actor heap; the console host leaks them into this list.
_KEEPALIVE: list = []


def nil() -> AttoValue:
    return _lib.atto_nil()


def boolean(b: bool) -> AttoValue:
    return _lib.atto_bool(ctypes.c_bool(b))


def i64(i: int) -> AttoValue:
    return _lib.atto_i64(ctypes.c_int64(i))


def f64(d: float) -> AttoValue:
    return _lib.atto_f64(ctypes.c_double(d))


def string(s: str) -> AttoValue:
    b = s.encode("utf-8")
    v = _lib.atto_string(ctypes.c_char_p(b), ctypes.c_uint32(len(b)))
    _KEEPALIVE.append(b)
    return v


def pid(p: int) -> AttoValue:
    return _lib.atto_pid(ctypes.c_uint64(p))


def list_of(values: list[AttoValue]) -> AttoValue:
    n = len(values)
    arr = (AttoValue * max(n, 1))(*values)
    v = _lib.atto_list(arr, ctypes.c_uint32(n))
    _KEEPALIVE.append(arr)
    return v


def map_of(pairs: list[tuple[str, AttoValue]]) -> AttoValue:
    n = len(pairs)
    ps = (AttoPair * max(n, 1))()
    for i, (k, v) in enumerate(pairs):
        kb = k.encode("utf-8")
        ps[i].key = kb
        ps[i].key_len = len(kb)
        ps[i].value = v
        _KEEPALIVE.append(kb)
    v = _lib.atto_map(ps, ctypes.c_uint32(n))
    _KEEPALIVE.append(ps)
    return v


# ---------------------------------------------------------------- accessors


def tag(v: AttoValue) -> int:
    return _lib.atto_tag(ctypes.byref(v))


def as_bool(v: AttoValue) -> bool:
    return bool(_lib.atto_as_bool(ctypes.byref(v)))


def as_i64(v: AttoValue) -> int:
    return _lib.atto_as_i64(ctypes.byref(v))


def as_f64(v: AttoValue) -> float:
    return _lib.atto_as_f64(ctypes.byref(v))


def as_string(v: AttoValue) -> str | None:
    length = ctypes.c_uint32(0)
    p = _lib.atto_as_string(ctypes.byref(v), ctypes.byref(length))
    if p is None:
        return None
    return ctypes.string_at(p, length.value).decode("utf-8")


def as_list(v: AttoValue) -> list[AttoValue] | None:
    view = AttoList()
    if not _lib.atto_as_list(ctypes.byref(v), ctypes.byref(view)):
        return None
    return [view.items[i] for i in range(view.len)]


def as_map(v: AttoValue) -> dict[str, AttoValue] | None:
    view = AttoMap()
    if not _lib.atto_as_map(ctypes.byref(v), ctypes.byref(view)):
        return None
    out: dict[str, AttoValue] = {}
    for i in range(view.len):
        pair = view.pairs[i]
        out[ctypes.string_at(pair.key, pair.key_len).decode("utf-8")] = pair.value
    return out


def as_pid(v: AttoValue) -> int:
    return _lib.atto_as_pid(ctypes.byref(v))


def map_get(v: AttoValue, key: str) -> AttoValue | None:
    p = _lib.atto_map_get(ctypes.byref(v), key.encode("utf-8"))
    return None if p is None else p.contents


_lib.atto_nil.restype = AttoValue
_lib.atto_bool.restype = AttoValue
_lib.atto_i64.restype = AttoValue
_lib.atto_f64.restype = AttoValue
_lib.atto_string.restype = AttoValue
_lib.atto_string.argtypes = [ctypes.c_char_p, ctypes.c_uint32]
_lib.atto_pid.restype = AttoValue
_lib.atto_list.restype = AttoValue
_lib.atto_list.argtypes = [ctypes.POINTER(AttoValue), ctypes.c_uint32]
_lib.atto_map.restype = AttoValue
_lib.atto_map.argtypes = [ctypes.POINTER(AttoPair), ctypes.c_uint32]

_lib.atto_tag.restype = ctypes.c_uint8
_lib.atto_tag.argtypes = [ctypes.POINTER(AttoValue)]
_lib.atto_as_bool.restype = ctypes.c_bool
_lib.atto_as_bool.argtypes = [ctypes.POINTER(AttoValue)]
_lib.atto_as_i64.restype = ctypes.c_int64
_lib.atto_as_i64.argtypes = [ctypes.POINTER(AttoValue)]
_lib.atto_as_f64.restype = ctypes.c_double
_lib.atto_as_f64.argtypes = [ctypes.POINTER(AttoValue)]
_lib.atto_as_string.restype = ctypes.c_char_p
_lib.atto_as_string.argtypes = [ctypes.POINTER(AttoValue),
                                ctypes.POINTER(ctypes.c_uint32)]
_lib.atto_as_list.restype = ctypes.c_bool
_lib.atto_as_list.argtypes = [ctypes.POINTER(AttoValue),
                              ctypes.POINTER(AttoList)]
_lib.atto_as_map.restype = ctypes.c_bool
_lib.atto_as_map.argtypes = [ctypes.POINTER(AttoValue),
                             ctypes.POINTER(AttoMap)]
_lib.atto_as_pid.restype = ctypes.c_uint64
_lib.atto_as_pid.argtypes = [ctypes.POINTER(AttoValue)]
_lib.atto_map_get.restype = ctypes.POINTER(AttoValue)
_lib.atto_map_get.argtypes = [ctypes.POINTER(AttoValue), ctypes.c_char_p]

# ---------------------------------------------------------------- vtables


CB_ON_SPAWN = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p,
                               ctypes.c_uint64, AttoValue)
# Out-param style: ctypes < 3.16 cannot return a struct from a callback
# (cpython gh-49960), so on_message writes its reply through `out`.
CB_ON_MESSAGE = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_uint64,
                                 AttoValue,
                                 ctypes.POINTER(AttoValue))
CB_ON_TERMINATE = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_uint64)

_lib.atto_console_host.restype = ctypes.POINTER(AttoHost)
_lib.atto_actor_spawn.restype = ctypes.c_uint64
_lib.atto_actor_spawn.argtypes = [ctypes.POINTER(AttoHost),
                                  ctypes.POINTER(AttoActorOps), AttoValue]


def console_host() -> AttoHost:
    """Singleton console host from the C library (logs to stderr)."""
    return _lib.atto_console_host().contents


# The C registry stores the ops *pointer*, so every callback and the ops
# struct itself must outlive the spawn call. Keep them alive here.
_ALIVE: list = []


def spawn(on_message, on_spawn=None, on_terminate=None, ctx=None) -> int:
    """Spawn an actor against the console host; returns its pid (0 = fail).

    on_message(ctx, actor, msg, out) -> None (required; sets out[0])
    on_spawn(ctx, actor, init) -> int (optional, 0 = ok)
    on_terminate(ctx, actor) (optional)
    """
    cb_msg = CB_ON_MESSAGE(on_message)
    cb_spawn = CB_ON_SPAWN(on_spawn) if on_spawn else None
    cb_term = CB_ON_TERMINATE(on_terminate) if on_terminate else None
    ops = AttoActorOps(ctx=ctx,
                       on_spawn=ctypes.cast(cb_spawn, ctypes.c_void_p)
                       if cb_spawn else None,
                       on_message=ctypes.cast(cb_msg, ctypes.c_void_p),
                       on_terminate=ctypes.cast(cb_term, ctypes.c_void_p)
                       if cb_term else None)
    p = _lib.atto_actor_spawn(ctypes.byref(console_host()),
                              ctypes.byref(ops), nil())
    if p != 0:
        _ALIVE.append((cb_msg, cb_spawn, cb_term, ops))
    return p


def send(pid: int, msg: AttoValue) -> AttoValue:
    """Synchronous request/reply through the singleton console host."""
    host = console_host()
    fn = ctypes.CFUNCTYPE(AttoValue, ctypes.c_void_p,
                          ctypes.c_uint64, AttoValue)(host.send)
    return fn(host.ctx, pid, msg)