# Actor host ABI v1 (candidate): contract, implementation, evidence

The ABI is [`src/include/atto/actor.h`](../src/include/atto/actor.h). This page
maps each obligation in the atto spec to the function that implements it and to
the test that executes it. "Spec" below means
[actor-language-host-abi-v1](https://github.com/atto-lang/atto-spec/blob/main/language/actor-language-host-abi-v1.md)
unless another document is named.

See also the sibling repositories in the foreign-actor architecture:
- **[atto-actor-abi.c](https://github.com/atto-lang/atto-actor-abi.c)** (`<atto/actor_abi.h>`): stateless C17 manifest admission, extension negotiation (`ATTO_ACTOR_POLYGLOT_V1`, `ATTO_ACTOR_PROXY_V1`, `ATTO_ACTOR_HOTLOAD_V1`, `ATTO_ACTOR_DURABLE_V1`), upgrade compatibility, and fenced durable proposal checks ([actor-extension-negotiation-v1](https://github.com/atto-lang/atto-spec/blob/main/language/actor-extension-negotiation-v1.md)).
- **[atto-proxy-workers](https://github.com/atto-lang/atto-proxy-workers)**: out-of-process IPC actor workers (`ATTO_ACTOR_PROXY_V1`) providing process-boundary confinement where in-process embedded runtimes leave [Gaps #1 and #2](#gaps) open.
- **[atto-native-hotload.c](https://github.com/atto-lang/atto-native-hotload.c)**: native image loading and generation lease management (`ATTO_ACTOR_HOTLOAD_V1`).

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
| 4.1 Protocol in the neutral type contract | `atto_protocol_receives/sends/answers`; checked by `atto_send`, `atto_turn_send`, `atto_wake` | `test_protocol_and_payload`; `neutral_type_contract` in every binding |
| 4.2 State in the actor heap at declared offsets | `atto_protocol_field`, `atto_heap_*` | `test_heap_isolation` (§6.1: two actors, same offset, own values) |
| 4.3 Registration and capabilities through the runtime | `atto_actor_spawn` (admission against tenant budget); ids minted only by the core | `test_admission_budget_scope` (§6.3) |
| 4.4 Machine-readable ABI export | `atto_actor_abi_json` (JSON, format `atto-actor-host-v1`, for spec §5.3) | `test_abi_json_and_scalars`; `actor_description` per binding |
| 4.5 Same conformance as Atto-source actors | the per-binding conformance suites | `make test-langs`, CI matrix |

## Spec §2: embedded language runtimes

| Rule | What this repo does |
| --- | --- |
| 1 Charge | Actor heap state (declared fields + `atto_heap_alloc`) and every outstanding wake ticket (`ATTO_TICKET_CHARGE_BYTES`) are charged to `maxHeapBytes`. Scrubbed and refunded exactly once on failure/stop/destroy (`test_fault_isolation`, `test_stop`). **Gap:** the host runtime's own heap (CPython objects, V8 heap, JVM heap) is not charged. See [Gaps](#gaps). |
| 2 Turn scope | Heap and send calls need the live turn id; after `atto_turn_end` they fail with `ATTO_E_NOT_IN_TURN`. Background work resumes the actor only through `atto_wake` (`test_wake_tickets`, and a thread/goroutine/process wake in each binding). |
| 3 Confinement, fail closed | Not provided. This host trusts its process. |
| 4 No authority | Guests name no library, symbol or runtime; the supervisor (host program) creates the system and spawns actors. |
| 5 Upgrade semantics | Mail that only the old protocol can read, or a request whose declared answers changed, runs on it first, also if its sender's turn had not ended. Then a MIGRATE turn switches; a failure restores the heap byte-for-byte and keeps the mail. Meanwhile a send that only one protocol can read is refused: `ATTO_E_PROTOCOL` if the next one cannot, `ATTO_E_MAILBOX_FULL` if only the next one can (`test_hot_upgrade`, `test_upgrade_finishes_old_mail`, `test_upgrade_waits_for_staged_mail`, §6.5). `atto_actor_upgrade_limit` limits the wait ([below](#time-limit-of-an-upgrade), `test_upgrade_limit`). **Gap:** the wait does not include wake tickets: background work that the old code started can only report back with mail the next protocol reads. Chapter 27 rule 19 also counts a request as old mail if only its answer type changed. That works here for a request that declares its answers with `atto_protocol_answers` (`test_changed_answers_are_old_mail`). Without a declaration the next protocol may answer it, with its own type. Native images do not declare answers. |

## Structured values, request/reply, lifecycle

These adapt ideas from the console scaffold ([PR #1](https://github.com/atto-lang/atto-polyglot-actors/pull/1), `atto/abi.h`) to this ABI's rules:

| PR #1 idea | Here | Why it changed shape |
| --- | --- | --- |
| 16-byte tagged `atto_value_t` with borrowed list/map views | `"value"` payload kind: a serialized, length-prefixed canonical encoding (`ATTO_VALUE_*` tags in actor.h), validated by `atto_value_validate` and on every send | A borrowed pointer crossing the boundary breaks copy-only transport (ffi-boundary v1, hybrid-actor-memory v1: no `Pointer<T>`/view becomes mail). Canonical map order makes byte equality mean value equality |
| `ATTO_PID` value | `ATTO_VALUE_ACTOR` | Carries an address only; sends are still checked against protocols, so it confers no authority |
| Synchronous `send` that returns the reply | `atto_ask` + `atto_turn_reply` + `atto_ask_kind`/`atto_ask_poll`/`atto_ask_cancel`; bindings add `call()` | ffi-boundary v1's FFI-actor gate: a unary reply goes through one scheduler-owned ticket that is replied, cancelled or failed exactly once. Outcomes: `ATTO_OK`, `ATTO_E_NO_REPLY`, the turn's fault, `ATTO_E_STALE`/`ATTO_E_PROTOCOL` for dead letters |
| `on_spawn(init)` returning non-zero to reject | `atto_protocol_on_start(kind)`: the init is checked at spawn (a bad init admits nothing), the START turn runs before any mail, and a START fault fails the actor | Runs as a turn (heap access, transactional sends), not an upcall |
| `on_terminate` | `atto_protocol_on_stop()`: `atto_actor_stop` schedules a STOP turn; queued mail is dead-lettered and the turn's sends commit before retirement | Same: a turn with normal commit/fault semantics |

Evidence: `test_value_codec` (truncation, trailing bytes, unknown tag, bool 2,
unsorted/duplicate keys, prefix ordering, bad nested UTF-8, an oversized count,
depth 64 versus 65), `test_asks` and `test_lifecycle` in the C suite. Each
binding's echo and lifecycle tests also cover these.

## Turn lifecycle

```
host                       core                               binding (guest language)
atto_send ───────────────► mailbox (checked: receives, payload)
                           atto_next_turn ──────────────────► turn id (actor now busy)
                           (START first, then STOP, then old mail, MIGRATE, other mail)
                                                              atto_turn_info / atto_turn_message
                                                              atto_heap_* (copy-only)
                                                              atto_turn_send  → staged
                                                              atto_turn_reply → settles an ask (once)
                                                              atto_turn_ticket → one-shot wake
                           atto_turn_end(ATTO_OK) ◄────────── commit staged sends
                           atto_turn_end(fault)   ◄────────── discard staged, fail actor,
                                                              scrub + refund, CONTROL_FAILED
atto_host_recv ◄────────── mail sent to ATTO_HOST
atto_next_control ◄─────── FAILED / STOPPED / DEAD_LETTER / UPGRADED / ROLLED_BACK
```

Several threads may call `atto_next_turn` at once. The core never gives one
actor two concurrent turns (`test_concurrent_pumps`: 4 pumps, 8 actors,
4000 increments, no lost updates). A `Runtime` of the C++ and .NET bindings is
not synchronized: run its turns and call `upgrade` from one thread at a time.

## Time limit of an upgrade

Chapter 27 rule 12 gives the wait for old mail and running turns one deadline, and a
policy for when it expires. `atto_actor_upgrade_limit(sys, actor, wait_ms)` sets that
deadline for an upgrade that already waits. The only policy here is **roll back**:

- The current protocol stays, and no mail is lost: queued mail runs in order, and mail
  that a running turn has sent still arrives when that turn commits.
- Sends are checked as before the upgrade.
- `atto_next_control` reports `ATTO_CONTROL_ROLLED_BACK` with `ATTO_E_TIMEOUT`, once.
- The host may call `atto_actor_upgrade` again. That upgrade has no limit until it gets one.

What counts is the start of the MIGRATE turn. If no thread has taken it in time, the
upgrade is rolled back, even if all old mail is done. Once the MIGRATE turn runs, the
limit is over: the host ends that turn itself.

The core has no timer thread and makes no upcalls. It compares the clock in every call
whose result depends on a waiting upgrade: `atto_next_turn`, `atto_next_control`, the
upgrade calls, and every send, ask, reply and wake. So no caller sees an upgrade that is
late, but a host that only waits for a notice has to poll `atto_next_control`.

The policy **cancel** is not offered. It would cancel the turns that hold the upgrade
back, and the core cannot: a turn is a handler that runs in the host's language, and it
ends when the host calls `atto_turn_end`. Giving up only the old mail in the queue would be
possible, but a handler that never returns would still block the switch. A host that
wants to cancel has to make its handler return, for example with a flag that it checks.

Evidence: `test_upgrade_limit`, `test_upgrade_limit_is_seen_everywhere`,
`test_upgrade_limits_of_several_actors`, `test_publish` for native images, and random
limits in `test_upgrade_random.c` and `test_upgrade_threads.c`. Each binding tests it too.

## Buffer protocol

Calls that return strings or bytes write lengths first. A NULL buffer is a
length query. A buffer that is too small returns `ATTO_E_BUFFER` with the
required lengths and consumes nothing, so the caller can allocate and retry.
Type strings are NUL-terminated and their lengths exclude the NUL.

## Gaps

These are deliberately out of scope for this candidate and must not be read as satisfied:

1. **Host-runtime memory is not charged** (spec §2 rule 1 is met only for actor heap state).
2. **No confinement evidence** (spec §2 rule 3): CPU/memory bounds of the guest runtime are the embedding process's problem; untrusted or resource-capped foreign runtimes should run out-of-process via [atto-proxy-workers](https://github.com/atto-lang/atto-proxy-workers).
3. **No free/compaction in the heap**: `atto_heap_alloc` is a bump allocator. Freed space is reclaimed only on retirement.
4. **`utf8` validation only**: the core does not parse JSON carried inside `utf8`; use the `value` kind for structured data.
5. **One mutex per system**: correct, not scalable. Sharding comes later.
6. **No cross-backend parity claim** for the actor description: its shape is this repo's proposal for spec §5.3. It is not an `.attoabi` file, which a compiler writes for a native image.
7. **Asks are host-initiated**: actor-to-actor asks are not in this revision. Actors use plain sends and reply-by-sender.
