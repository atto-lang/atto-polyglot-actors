# atto-polyglot-actors

Write atto actors in languages other than AttoLang. A small native core in C
implements the language-neutral actor host ABI, and thin bindings let Python,
Node.js, Ruby, Java, Rust, .NET, PHP, Erlang and Go actors run against it with
the same guarantees as compiled AttoLang actors.

This implements the **candidate** in-process contract in
[actor-language-host-abi-v1](https://github.com/atto-lang/atto-spec/blob/main/language/actor-language-host-abi-v1.md)
§4 ("foreign-language actors"), under the rules of
[ffi-boundary-v1](https://github.com/atto-lang/atto-spec/blob/main/language/ffi-boundary-v1.md)
and [polyglot-actor-guest-contract-v1](https://github.com/atto-lang/atto-spec/blob/main/architecture/polyglot-actor-guest-contract-v1.md).
It is a reference host, not conformance certification of any atto backend.

### Related repositories in the foreign-actor stack

- **[atto-actor-abi.c](https://github.com/atto-lang/atto-actor-abi.c)** (`<atto/actor_abi.h>`): stateless C17 actor image/manifest descriptors, 10-bit extension negotiation (`ATTO_ACTOR_POLYGLOT_V1`, `ATTO_ACTOR_PROXY_V1`, `ATTO_ACTOR_HOTLOAD_V1`, `ATTO_ACTOR_DURABLE_V1`; see [actor-extension-negotiation-v1](https://github.com/atto-lang/atto-spec/blob/main/language/actor-extension-negotiation-v1.md)), upgrade compatibility checks, and fenced durable-turn proposal validation. `atto-actor-abi.c/tests/host.c` exercises `<atto/actor_abi.h>` directly against this repository's `<atto/actor.h>` runtime.
- **[atto-proxy-workers](https://github.com/atto-lang/atto-proxy-workers)**: out-of-process cross-language actor worker SDKs (C++, Go, Java, Scala, Erlang, Rust) and fenced durable listener delivery over `stdio`, `unix-socket`, `tcp`, and `shared-memory` (`ATTO_ACTOR_PROXY_V1`). Use `atto-polyglot-actors` for low-latency in-process FFI turns inside a trusted host process, and `atto-proxy-workers` when guest runtimes require OS process isolation and independent memory/CPU confinement.
- **[atto-native-hotload.c](https://github.com/atto-lang/atto-native-hotload.c)**: native shared-library hot loading and generation lease lifetimes (`ATTO_ACTOR_HOTLOAD_V1`).

```
atto-polyglot-actors/
├── src/                      # the native core: C11, no dependencies
│   ├── include/atto/actor.h  #   the C ABI every binding links against
│   ├── include/atto/actor.hpp#   header-only C++17 RAII layer
│   ├── actor.c               #   actors, heaps and mailboxes
│   ├── native_image.c        #   runs compiled Atto actors
│   ├── native_image_stub.c   #   linked into each compiled actor
│   └── tests/                #   C + C++ conformance suites (also run under ASan/UBSan)
├── langs/
│   ├── python/   ctypes                     (no compile step)
│   ├── nodejs/   N-API addon                (src/addon.c)
│   ├── ruby/     Fiddle                     (no compile step)
│   ├── java/     java.lang.foreign (FFM)    (no JNI glue, JDK 22+)
│   ├── rust/     extern "C" + build.rs      (no crate dependencies)
│   ├── dotnet/   LibraryImport P/Invoke     (NativeAOT-safe; C#, F#, VB)
│   ├── php/      ext-ffi                    (no compile step)
│   ├── erlang/   NIF                        (c_src/atto_actors_nif.c)
│   └── go/       cgo                        (compiles the core in-package)
├── docs/ABI.md               # the contract, clause by clause
├── docs/NATIVE_IMAGES.md     # compiled Atto actors
└── scripts/                  # test-langs.sh, test-native-images.sh, check-ffi-headers.sh
```

## Why a C core under everything

Every language here can call a C ABI, and none of them can share an actor
heap, protocol checker or scheduler with each other unless one exists below
them all. So the core is the only implementation of the contract:

- **Protocol**: `receives`/`sends` with neutral payload kinds (`unit`, `bool`,
  `i64`, `f64`, `utf8`, `bytes`), checked on every send. A bool byte of `2`, a
  4-byte `i64`, an overlong UTF-8 sequence or an undeclared type is rejected by
  the core, not by the binding.
- **State schema**: declared fields live at fixed offsets in an actor-private
  heap, addressed by `Offset32`, charged to `maxHeapBytes`, scrubbed on retirement.
  Heap access is copy-only and turn-scoped: no pointer into a heap ever crosses the ABI.
- **Admission**: each actor's budget is reserved against the tenant budget at
  spawn; over-budget spawns fail with `ATTO_E_ADMISSION` and admit nothing.
- **Faults**: a turn ends with an outcome. A guest-language exception or panic
  becomes `ATTO_E_GUEST_FAULT`. The actor fails, its staged sends are discarded,
  its heap is scrubbed, its budget is refunded exactly once, and a supervisor
  CONTROL notice is queued. Nothing unwinds across the boundary.
- **No upcalls**: the runtime never calls into guest code. Bindings *pull* turns
  (`atto_next_turn`) and run handlers in their own language on their own
  thread. That avoids reentrancy and GIL/scheduler hazards, and matches
  ffi-boundary v1's "callbacks unsupported" rule.
- **Wake tickets**: background work (threads, timers, I/O callbacks, BEAM
  processes) resumes an actor only by one-shot mail, never by touching its heap.
- **Hot upgrade**: an upgrade never discards mail that only the old protocol can read.
  The old handler runs queued mail up to the last such message. Then comes a
  MIGRATE turn, and the new handler takes over. Meanwhile, a send that only one of the
  two protocols can read returns an error. If the MIGRATE turn fails, the heap is
  restored byte-for-byte, and the old handler and its mail stay.
- **Time limit for an upgrade**: `upgrade_limit` says how long an upgrade may wait for
  its MIGRATE turn. Then it is rolled back: the old handler stays, no mail is lost, and
  `controls` reports `ATTO_E_TIMEOUT`. A limit of 0 gives the upgrade up at once.
- **Declared answers**: a protocol can say which messages answer a request
  (`answers`). Then the actor can reply to it with nothing else. If an upgrade changes
  the answers, the old handler finishes the requests that it was sent, so a caller
  never gets the new type for an old question. Without the declaration, the runtime
  cannot see that change.
- **Actor description**: `atto_actor_abi_json` describes a running actor as JSON
  (substrate, guest language, quota, protocol, state schema, lifecycle). Its format
  is `atto-actor-host-v1`. An `.attoabi` file is something else: a compiler writes
  it for a [native image](docs/NATIVE_IMAGES.md).
- **Structured values**: the `"value"` payload kind carries nil, bool, i64,
  f64, string, bytes, list, map and actor references in one canonical,
  length-prefixed encoding. The core validates every byte: depth limit, UTF-8,
  strictly sorted unique map keys (so equal values have equal bytes) and
  canonical NaN. Nothing is borrowed across the boundary.
- **Request/reply**: `atto_ask` attaches a one-shot reply ticket. The actor's
  `reply` settles it exactly once, and a fault, a missing reply
  (`ATTO_E_NO_REPLY`) or a dead letter settles it too. Every binding has a
  blocking `call()`.
- **Lifecycle turns**: a protocol can declare `on_start(kind)`, which gives the
  actor a START turn carrying the spawn init (checked at spawn). `on_stop()`
  gives a final STOP turn whose sends commit before retirement.

The structured values, request/reply and lifecycle hooks adapt ideas from the
console scaffold from [PR #1](https://github.com/atto-lang/atto-polyglot-actors/pull/1) (`atto/abi.h`: tagged values, synchronous send/reply,
`on_spawn`/`on_terminate`). They are rebuilt as serialized values, reply
tickets and turns, so they keep the copy-only, no-upcall rules above.

## Quick start

```sh
make            # build/libatto_actor.{a,so|dylib}
make test       # C + C++ conformance
make test-asan  # same suite under AddressSanitizer + UBSan
make test-langs # every binding whose toolchain is installed
```

A counter actor in Python:

```python
import atto_actors as atto

def counter(t):
    if t.type == "Inc":
        t.set_i64("count", t.get_i64("count") + t.value)
    elif t.type == "Get":
        t.reply("Value", t.get_i64("count"))

with atto.Runtime() as rt:
    proto = atto.Protocol(receives={"Inc": "i64", "Get": "unit"},
                          sends={"Value": "i64"},
                          fields={"count": ("i64", 0)})
    c = rt.spawn("counter", proto, counter)
    rt.send(c, "Inc", 41); rt.send(c, "Inc", 1); rt.send(c, "Get")
    rt.run()
    sender, type_, payload = rt.recv()      # (c, "Value", 8 bytes)
    print(atto.dec_i64(payload))
```

The same actor looks the same in every binding: `spawn(name, protocol, handler)`,
`send`, `run`, `recv`, `controls`, `upgrade`, `upgrade_limit`, and inside a handler `type`,
`value`, `reply`/`send`, `get_*`/`set_*` on declared fields, and `ticket`.

## Status

**Compiled Atto actors.** `atto/native_image.h` runs actors compiled by
[atto-source.llvm](https://github.com/atto-lang/atto-source.llvm) or
[atto-source.cranelift](https://github.com/atto-lang/atto-source.cranelift) in the
same system as Python, Go or Java actors, and swaps their code while they are
live. See [docs/NATIVE_IMAGES.md](docs/NATIVE_IMAGES.md).

Each binding runs the same conformance scenario: round trip, heap isolation at
the same offset, neutral-type negatives, guest fault containment with refund,
admission denial, a wake ticket from another thread/goroutine/process, hot
upgrade with rollback and with a time limit, the actor description, PR #1's echo actor over `call()`
with nested structured values (plus no-reply and malformed-value negatives),
and START/STOP lifecycle turns.

Each binding also loads, runs and upgrades native actor images. Those tests use
small images written by hand in C.

CI runs every suite below on each pull request and each push to `main`. A missing
toolchain fails the job instead of skipping it.

| Binding | Mechanism | CI |
| --- | --- | --- |
| C / C++ | direct | Ubuntu and macOS, with `-Werror`, ASan, UBSan and CMake; TSan for native images on Ubuntu |
| Python | ctypes | Ubuntu, 3.12 |
| Node.js | N-API | Ubuntu, 22 |
| Ruby | Fiddle | Ubuntu, 3.3 |
| Java | FFM | Ubuntu, 25 |
| Rust | extern "C" | Ubuntu, stable |
| .NET | LibraryImport | Ubuntu, 8 |
| PHP | ext-ffi | Ubuntu, 8.3 |
| Erlang | NIF | Ubuntu, OTP 27 |
| Go | cgo | Ubuntu, 1.22 |

A separate workflow builds actors with the LLVM and Cranelift compilers. It
hot-swaps every pairing of the two in C, and runs each compiler's images from Python.

What this does **not** claim: confinement of the embedded runtimes themselves
(spec §2 rule 3: CPython/V8/JVM memory is not charged to `maxHeapBytes`; only
actor heap state and ticket charges are), certification of any atto backend, or
cross-backend parity of the actor description. See [docs/ABI.md](docs/ABI.md#gaps).

### Console host demos

CMake 3.20+ builds both the actor core and the separate console scaffold
(`atto/abi.h`, `libatto_abi`). Run `cmake -S . -B build && cmake --build build`
from the repository root, then `ctest --test-dir build` to test both.

The default Node build uses only the actor core. To also run the synchronous
console demo after the CMake build, run these commands in `langs/nodejs`
with node-gyp installed. The console registry is process-global and intended
for a single Node environment without worker threads.

```sh
npm install --no-save --ignore-scripts node-addon-api@8
GYP_DEFINES=with_console_abi=1 node-gyp rebuild
node demo.js
```
