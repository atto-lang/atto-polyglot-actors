# Actor host ABI v1 (candidate): contract, implementation, evidence

The ABI is [`src/include/atto/actor.h`](../src/include/atto/actor.h). This page
maps each obligation in the atto spec to the function that implements it and to
the test that executes it. "Spec" below means
[actor-language-host-abi-v1](https://github.com/atto-lang/atto-spec/blob/main/language/actor-language-host-abi-v1.md)
unless another document is named.

## Boundary rules

| Rule | Source | How the ABI holds it |
| --- | --- | --- |
| Explicit widths only; no `size_t`, `long`, C `int`, varargs | ffi-boundary v1 §Representation | Every parameter is `int32_t`/`uint32_t`/`int64_t`/`uint64_t`/`double`/pointer |
| `bool` is exactly 0 or 1 | ffi-boundary v1 | `"bool"` payloads and `atto_heap_set_bool` reject other bytes (`ATTO_E_PAYLOAD`) |
| `f64` LE, NaN canonicalised to `0x7ff8000000000000` | ffi-boundary v1 | `atto_encode_f64`; the core re-canonicalises every delivered `f64` payload |
| `int` is signed i64, LE | ffi-boundary v1 | `atto_encode_i64`/`atto_decode_i64` |
| No unwinding across the boundary | ffi-boundary v1, generated-header-profiles v1 | Bindings catch everything and report `ATTO_E_GUEST_FAULT` via `atto_turn_end` |
| Callbacks unsupported in v1 | ffi-boundary v1 §Authority | The runtime makes no upcalls; bindings pull with `atto_next_turn` |
| Version negotiated before anything runs | ffi-boundary v1 §Promotion gate | `atto_system_create(abi_major, …)` rejects a mismatch with `ATTO_E_ABI_MISMATCH` and creates nothing |
| Offsets are not pointers; copy-only buffers | chapter 27 §1.2, hybrid-actor-memory v1 | Heap API takes `Offset32` and copies; no function returns an interior pointer |
| Ids are opaque, never forged into authority | ffi-boundary v1 §Authority | Actor/turn/ticket ids carry a generation; reuse bumps it, a wrapping generation retires the slot |

## Spec §4: foreign-language actors

| Clause | API | Evidence |
| --- | --- | --- |
| 4.1 Protocol in the neutral type contract | `atto_protocol_receives/sends`; checked by `atto_send`, `atto_turn_send`, `atto_wake` | `test_protocol_and_payload`; `neutral_type_contract` in every binding |
| 4.2 State in the actor heap at declared offsets | `atto_protocol_field`, `atto_heap_*` | `test_heap_isolation` (§6.1: two actors, same offset, own values) |
| 4.3 Registration and capabilities through the runtime | `atto_actor_spawn` (admission against tenant budget); ids minted only by the core | `test_admission_budget_scope` (§6.3) |
| 4.4 Machine-readable ABI export | `atto_actor_abi_json` (`.attoabi` with language-host profile, spec §5.3) | `test_abi_json_and_scalars`; `attoabi_descriptor` per binding |
| 4.5 Same conformance as Atto-source actors | the per-binding conformance suites | `make test-langs`, CI matrix |

## Spec §2: embedded language runtimes

| Rule | What this repo does |
| --- | --- |
| 1 Charge | Actor heap state (declared fields + `atto_heap_alloc`) and every outstanding wake ticket (`ATTO_TICKET_CHARGE_BYTES`) are charged to `maxHeapBytes`. Scrubbed and refunded exactly once on failure/stop/destroy (`test_fault_isolation`, `test_stop`). **Gap:** the host runtime's own heap (CPython objects, V8 heap, JVM heap) is not charged. See [Gaps](#gaps). |
| 2 Turn scope | Heap and send calls need the live turn id; after `atto_turn_end` they fail with `ATTO_E_NOT_IN_TURN`. Background work resumes the actor only through `atto_wake` (`test_wake_tickets`, and a thread/goroutine/process wake in each binding). |
| 3 Confinement, fail closed | Not provided. This host trusts its process. |
| 4 No authority | Guests name no library, symbol or runtime; the supervisor (host program) creates the system and spawns actors. |
| 5 Upgrade semantics | `atto_actor_upgrade` drains via a MIGRATE turn that runs before queued mail; a commit dead-letters unconvertible mail; a failure restores the heap byte-for-byte (`test_hot_upgrade`, §6.5). |

## Turn lifecycle

```
host                       core                               binding (guest language)
atto_send ───────────────► mailbox (checked: receives, payload)
                           atto_next_turn ──────────────────► turn id (actor now busy)
                                                              atto_turn_info / atto_turn_message
                                                              atto_heap_* (copy-only)
                                                              atto_turn_send  → staged
                                                              atto_turn_ticket → one-shot wake
                           atto_turn_end(ATTO_OK) ◄────────── commit staged sends
                           atto_turn_end(fault)   ◄────────── discard staged, fail actor,
                                                              scrub + refund, CONTROL_FAILED
atto_host_recv ◄────────── mail sent to ATTO_HOST
atto_next_control ◄─────── FAILED / STOPPED / DEAD_LETTER / UPGRADED / ROLLED_BACK
```

Several threads may call `atto_next_turn` at once. The core never gives one
actor two concurrent turns (`test_concurrent_pumps`: 4 pumps, 8 actors,
4000 increments, no lost updates).

## Buffer protocol

Calls that return strings or bytes write lengths first. A NULL buffer is a
length query. A buffer that is too small returns `ATTO_E_BUFFER` with the
required lengths and consumes nothing, so the caller can allocate and retry.
Type strings are NUL-terminated and their lengths exclude the NUL.

## Gaps

These are deliberately out of scope for this candidate and must not be read as satisfied:

1. **Host-runtime memory is not charged** (spec §2 rule 1 is met only for actor heap state).
2. **No confinement evidence** (spec §2 rule 3): CPU/memory bounds of the guest runtime are the embedding process's problem.
3. **No free/compaction in the heap**: `atto_heap_alloc` is a bump allocator. Freed space is reclaimed only on retirement.
4. **`utf8` validation only**: the core does not parse JSON carried inside `utf8`.
5. **One mutex per system**: correct, not scalable. Sharding comes later.
6. **No cross-backend `.attoabi` parity claim**: the descriptor's shape is this repo's proposal for spec §5.3.
