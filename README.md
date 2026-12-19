# atto-polyglot-actors

A native C undergirding library plus per-language bindings that let an atto
actor host other languages inside the actor heap. Implements the ABI proposed
in [`atto-spec/language/actor-language-host-abi-v1.md`](https://github.com/atto-lang/atto-spec/pull/927).

## Layout

- `src/` — the C core:
  - `include/atto/abi.h` — the ABI authority (16-byte `atto_value_t`,
    fail-closed accessors, actor vtables, console host).
  - `atto_value.c` — value constructors/accessors.
  - `atto_host_console.c` — synchronous console host with a fixed 256-slot
    actor registry (stands in for the real chapter-27 TenantVM host until
    backends land).
- `tests/` — C conformance tests (`ctest`).
- `langs/` — per-language bindings; each spawns an echo actor over the ABI:
  | language | linkage | status |
  |----------|---------|--------|
  | python   | ctypes (dlopen shared lib) | tested |
  | nodejs   | N-API (static link)        | source, build pending |
  | ruby     | C extension (static link)  | tested |
  | erlang   | NIF (static link)          | tested |
  | rust     | cargo + cc (static link)   | pending |
  | java     | JNI                        | source-only (no runtime on this machine) |
  | php      | ext skeleton               | source-only (no runtime on this machine) |

## Build & test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build          # C core conformance
```

### Per-language demos

```sh
# python (from langs/python)
python3 demo.py

# ruby (from langs/ruby)
ruby ext/extconf.rb && make -f Makefile && ruby demo.rb

# erlang (from langs/erlang)
make demo
```

## ABI summary

- `atto_value_t` is a true 16-byte POD: `tag(1) + 3 pad + uint32 len +
  union{bool/i64/f64/const void*/uint64 pid}`. STRING/LIST/MAP carry
  byte/element counts in `len` and the backing pointer in `u.ptr`.
- Collections are **borrowed views**: `bool atto_as_list(const atto_value_t*,
  atto_list_t* out)` and `atto_as_map` fail closed; the backing storage is
  owned by the sender and must outlive the message turn.
- `on_message` is out-param style (`void (*on_message)(void* ctx, uint64_t
  actor, atto_value_t msg, atto_value_t* out)`) — forced by CPython
  gh-49960 (ctypes callbacks cannot return a struct before 3.16) and applied
  uniformly across the header, host, tests, and bindings.

Status: scaffold implementing the PROPOSAL spec; not yet compiler-verified
against the real atto runtime.