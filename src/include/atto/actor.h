/*
 * atto/actor.h — language-neutral actor host ABI, v1 (candidate).
 *
 * This is the C ABI that every language binding under langs/ links against.
 * It implements the "foreign-language actor" contract of
 * atto-spec/language/actor-language-host-abi-v1.md §4 on a native host:
 *
 *   protocol      -> atto_protocol_receives / atto_protocol_sends, checked on every send
 *   state schema  -> atto_protocol_state / atto_protocol_field, laid out at heap offsets
 *   capabilities  -> opaque generation-checked ids minted by the runtime, never by guests
 *   effects       -> turn-scoped heap access, transactional sends, wake tickets
 *   lifecycle     -> START (init) and STOP turns; asks settled exactly once
 *
 * ABI rules (from atto-spec/language/ffi-boundary-v1.md):
 *   - Every integer in this header has an explicit width. No size_t, long, or C int.
 *   - Booleans crossing the boundary are exactly 0 or 1; anything else is rejected.
 *   - f64 interchange is IEEE-754 binary64, little-endian, NaN canonicalised to
 *     0x7ff8000000000000.
 *   - Heap offsets (Offset32) are actor-relative and are never host pointers.
 *     Heap access is copy-only: no function returns a pointer into an actor heap.
 *   - Ids (actor, turn, ticket) are opaque. Their bit layout is NOT part of the ABI;
 *     guests must not construct, decode or do arithmetic on them. 0 is never valid
 *     (except as the "host" sender id, ATTO_HOST).
 *   - Guest-language exceptions/panics must never unwind through these functions.
 *     A binding catches them and reports ATTO_E_GUEST_FAULT through atto_turn_end.
 *   - The runtime never calls back into guest code. Bindings pull turns with
 *     atto_next_turn and run handlers in their own language (no upcalls, no
 *     reentrancy into a critical section).
 *
 * Every function is thread-safe. A given turn id may be used only until
 * atto_turn_end; an actor never has two turns at once.
 */
#ifndef ATTO_ACTOR_H
#define ATTO_ACTOR_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#  if defined(ATTO_ACTOR_BUILD)
#    define ATTO_API __declspec(dllexport)
#  else
#    define ATTO_API __declspec(dllimport)
#  endif
#else
#  define ATTO_API __attribute__((visibility("default")))
#endif

#define ATTO_ABI_MAJOR 1u
#define ATTO_ABI_MINOR 2u

/* ---------------------------------------------------------------- status */

typedef int32_t atto_status;

#define ATTO_OK                0
#define ATTO_IDLE              1   /* nothing to do: no runnable turn / empty queue      */
#define ATTO_E_INVALID_ARG    -1
#define ATTO_E_ABI_MISMATCH   -2   /* caller compiled against another ABI major          */
#define ATTO_E_NO_SUCH_ACTOR  -3
#define ATTO_E_STALE          -4   /* id names a retired incarnation / ended turn        */
#define ATTO_E_NOT_IN_TURN    -5   /* heap or send used outside the owning turn          */
#define ATTO_E_PROTOCOL       -6   /* message type not in receives/sends                 */
#define ATTO_E_PAYLOAD        -7   /* payload does not match the declared neutral type   */
#define ATTO_E_BUDGET         -8   /* actor maxHeapBytes exhausted; nothing was charged  */
#define ATTO_E_ADMISSION      -9   /* tenant aggregate budget would be exceeded          */
#define ATTO_E_BOUNDS        -10   /* heap offset/length outside the allocated extent    */
#define ATTO_E_MAILBOX_FULL  -11
#define ATTO_E_BUFFER        -12   /* caller buffer too small; required lengths written  */
#define ATTO_E_TICKET        -13   /* wake ticket unknown or already consumed            */
#define ATTO_E_STATE         -14   /* actor lifecycle state forbids the operation        */
#define ATTO_E_GUEST_FAULT   -15   /* reported by a binding when guest code threw        */
#define ATTO_E_NO_MEMORY     -16
#define ATTO_E_NO_REPLY      -17   /* an ask's turn ended OK without atto_turn_reply  */
#define ATTO_E_TIMEOUT       -18   /* an upgrade waited longer than its limit           */

/* Static string, never NULL. */
ATTO_API const char *atto_status_name(atto_status status);

/* (ATTO_ABI_MAJOR << 16) | ATTO_ABI_MINOR of the loaded library. */
ATTO_API uint32_t atto_abi_version(void);

/* ---------------------------------------------------------------- handles */

typedef struct atto_system   atto_system;    /* one tenant / runtime instance  */
typedef struct atto_protocol atto_protocol;  /* builder; copied at spawn       */

typedef uint64_t atto_actor_id;
typedef uint64_t atto_turn_id;
typedef uint64_t atto_ticket_id;
typedef uint64_t atto_ask_id;

#define ATTO_HOST ((atto_actor_id)0)  /* sender id of host-injected mail; target id of the host outbox */

/* Actor lifecycle states (atto_actor_state). */
#define ATTO_ACTOR_RUNNING  1
#define ATTO_ACTOR_FAILED   2
#define ATTO_ACTOR_STOPPED  3

/* Turn kinds (atto_turn_info). */
#define ATTO_TURN_MESSAGE   0
#define ATTO_TURN_MIGRATE   1   /* hot upgrade: message type "$migrate", payload i64 old schema version */
#define ATTO_TURN_START     2   /* first turn: type "$start", payload = spawn init (declared kind)      */
#define ATTO_TURN_STOP      3   /* graceful stop: type "$stop", unit; sends commit, then retirement     */

/* Supervisor CONTROL notices (atto_next_control). Kept apart from application mail. */
#define ATTO_CONTROL_FAILED        1  /* detail = outcome status of the failing turn     */
#define ATTO_CONTROL_STOPPED       2
#define ATTO_CONTROL_DEAD_LETTER   3  /* detail = reason status (MAILBOX_FULL, PROTOCOL, STALE) */
#define ATTO_CONTROL_UPGRADED      4  /* detail = new schema version                     */
#define ATTO_CONTROL_ROLLED_BACK   5  /* detail = outcome status of the migrate turn, or BUDGET
                                       * or TIMEOUT if it never started                  */

/* Fixed budget charge for each outstanding wake ticket (§2 rule 2). */
#define ATTO_TICKET_CHARGE_BYTES 64u

/* ---------------------------------------------------------------- system */

/*
 * abi_major must be ATTO_ABI_MAJOR as the caller was compiled; a mismatch is
 * rejected before anything is created. substrate names the language-host
 * substrate (e.g. "native", "cpython", "node", "jvm", "beam"); it is recorded
 * in the actor description and confers no authority. tenant_budget_bytes is
 * the aggregate heap budget every actor's maxHeapBytes is reserved against.
 */
ATTO_API atto_status atto_system_create(uint32_t abi_major, const char *substrate,
                                        uint64_t tenant_budget_bytes, atto_system **out);
/* Retires every actor (scrubbing heaps) and frees the system. NULL is a no-op. */
ATTO_API void atto_system_destroy(atto_system *sys);
/* Any out pointer may be NULL. reserved = sum of admitted maxHeapBytes;
 * committed = bytes actually backing actor heaps + outstanding ticket charges. */
ATTO_API atto_status atto_system_stats(atto_system *sys, uint64_t *reserved_bytes,
                                       uint64_t *committed_bytes, uint32_t *live_actors);

/* ---------------------------------------------------------------- protocol */

/*
 * Payload kinds (the v1 neutral type contract):
 *   "unit"  0 bytes
 *   "bool"  1 byte, exactly 0 or 1
 *   "i64"   8 bytes, little-endian two's complement
 *   "f64"   8 bytes, little-endian binary64 (NaN canonicalised on delivery)
 *   "utf8"  well-formed UTF-8 (structured data: JSON text inside utf8)
 *   "bytes" opaque
 *   "value" a structured value in the canonical encoding below
 * Message type names: [A-Za-z_][A-Za-z0-9_.]{0,127}. Names starting with '$'
 * are reserved for the runtime.
 * Field kinds: "bool" (1 byte), "i64", "f64" (8 bytes); offsets 8-byte aligned,
 * non-overlapping. Declared fields are zero-initialised at spawn.
 */
ATTO_API atto_status atto_protocol_create(atto_protocol **out);
ATTO_API void        atto_protocol_destroy(atto_protocol *proto);
ATTO_API atto_status atto_protocol_receives(atto_protocol *proto, const char *type, const char *payload_kind);
ATTO_API atto_status atto_protocol_sends(atto_protocol *proto, const char *type, const char *payload_kind);
/*
 * Declares that `request` (already in receives) is answered with `answer` (already
 * in sends). Call it once for each possible answer. It has two effects:
 *  - atto_turn_reply to that request takes only its declared answers;
 *  - an upgrade that changes the answers, or a payload kind of one, makes the
 *    request old mail, so the code that was asked also answers (atto_actor_upgrade).
 * A request without a declaration behaves as before: the runtime cannot tell that
 * its answer changed. Declaring one for the first time counts as a change.
 */
ATTO_API atto_status atto_protocol_answers(atto_protocol *proto, const char *request, const char *answer);
ATTO_API atto_status atto_protocol_state(atto_protocol *proto, uint32_t schema_version);
ATTO_API atto_status atto_protocol_field(atto_protocol *proto, const char *name, const char *kind, uint32_t offset);
/* Lifecycle. on_start: the actor's first turn is a START turn whose payload is
 * the spawn init, checked against init_kind at spawn (a bad init admits nothing).
 * A START fault fails the actor. on_stop: atto_actor_stop schedules a final STOP
 * turn; mail still queued is dead-lettered, sends staged in it are committed. */
ATTO_API atto_status atto_protocol_on_start(atto_protocol *proto, const char *init_kind);
ATTO_API atto_status atto_protocol_on_stop(atto_protocol *proto);

/* ---------------------------------------------------------------- structured values ("value" kind)
 *
 * Canonical, self-describing, copy-only. Every multi-byte integer is little-endian.
 *   NIL   0x00
 *   BOOL  0x01 u8 (0|1)
 *   I64   0x02 i64
 *   F64   0x03 f64 (NaN canonicalised on delivery)
 *   STR   0x04 u32 len, UTF-8 bytes
 *   BYTES 0x05 u32 len, bytes
 *   LIST  0x06 u32 count, values
 *   MAP   0x07 u32 count, (u32 key len, UTF-8 key, value)*, keys strictly ascending by bytes
 *   ACTOR 0x08 u64 actor id (an address for mail; confers nothing the protocol does not)
 * Equal values have equal encodings. Nesting deeper than ATTO_VALUE_MAX_DEPTH,
 * trailing bytes, bad UTF-8, unsorted or duplicate keys are ATTO_E_PAYLOAD. */
#define ATTO_VALUE_NIL   0x00
#define ATTO_VALUE_BOOL  0x01
#define ATTO_VALUE_I64   0x02
#define ATTO_VALUE_F64   0x03
#define ATTO_VALUE_STR   0x04
#define ATTO_VALUE_BYTES 0x05
#define ATTO_VALUE_LIST  0x06
#define ATTO_VALUE_MAP   0x07
#define ATTO_VALUE_ACTOR 0x08
#define ATTO_VALUE_MAX_DEPTH 64
ATTO_API atto_status atto_value_validate(const uint8_t *buf, uint32_t len);

/* ---------------------------------------------------------------- actors */

/*
 * Admission: max_heap_bytes (<= 4 GiB, Offset32 domain) is reserved against
 * the tenant budget; exceeding it returns ATTO_E_ADMISSION and admits nothing.
 * init/init_len: the START payload when the protocol declares on_start, else empty.
 * guest_language names the language the actor body is written in.
 * mailbox_capacity 0 means the runtime default (1024).
 */
ATTO_API atto_status atto_actor_spawn(atto_system *sys, const char *name, const char *guest_language,
                                      const atto_protocol *proto, const uint8_t *init, uint32_t init_len,
                                      uint64_t max_heap_bytes, uint32_t mailbox_capacity, atto_actor_id *out);
/* Graceful stop (idempotent). Runs the STOP turn if declared; if the actor is
 * in a turn, the STOP turn or retirement follows when that turn ends. */
ATTO_API atto_status atto_actor_stop(atto_system *sys, atto_actor_id actor);
/* ATTO_ACTOR_RUNNING / FAILED / STOPPED until the slot is reused, then ATTO_E_STALE. */
ATTO_API atto_status atto_actor_state(atto_system *sys, atto_actor_id actor, int32_t *out_state);
/*
 * Hot upgrade (chapter 27 §3). next.schema_version must be greater than the
 * current one. An upgrade never discards mail that only the current
 * protocol can read. A request whose declared answers changed counts as such:
 *  - queued messages run on the current protocol up to and including the last
 *    such message, also one sent by a turn that had not ended yet;
 *  - then comes a MIGRATE turn, and the mail behind it runs on the next one.
 * Meanwhile a send or wake is accepted only if both protocols can read it.
 * Otherwise it returns ATTO_E_PROTOCOL if the next one cannot, and
 * ATTO_E_MAILBOX_FULL if only the next one can: try again after the upgrade.
 * So a host must keep using the current handler until the MIGRATE turn.
 * That handler can get these errors too, also when it sends to its own actor.
 * A binding that turns them into an uncaught exception fails the actor.
 * The upgrade does not wait for wake tickets: a wake whose type the next
 * protocol cannot read returns ATTO_E_PROTOCOL, and the ticket stays live.
 * Ending that turn with ATTO_OK commits the new protocol; any other outcome
 * restores the heap byte-for-byte and keeps the old protocol and all mail.
 * The wait has no time limit unless atto_actor_upgrade_limit sets one.
 */
ATTO_API atto_status atto_actor_upgrade(atto_system *sys, atto_actor_id actor, const atto_protocol *next);
/*
 * Gives a waiting upgrade wait_ms milliseconds from now. If its MIGRATE turn has
 * not started by then, the upgrade is rolled back (chapter 27 rule 12): the
 * current protocol stays, no mail is lost, sends are accepted as before the
 * upgrade, and CONTROL_ROLLED_BACK reports ATTO_E_TIMEOUT. A new upgrade may follow.
 *  - 0 or less gives the upgrade up before this call returns.
 *  - Another call replaces the limit.
 *  - ATTO_E_STATE: no upgrade waits. It may have ended, or its MIGRATE turn runs.
 * The core has no timer. It looks at the clock in atto_next_turn, in
 * atto_next_control, in an upgrade call, and in every send, ask, reply and wake.
 * The limit never interrupts a turn: one that runs goes on with its protocol.
 */
ATTO_API atto_status atto_actor_upgrade_limit(atto_system *sys, atto_actor_id actor, int64_t wait_ms);
/*
 * Describes a running actor as JSON, format "atto-actor-host-v1": substrate,
 * guest language, quota, protocol and state schema. This is not the .attoabi file
 * a compiler writes for a native image. u64 values are decimal strings. On ATTO_E_BUFFER, *len is the required size excluding NUL.
 */
ATTO_API atto_status atto_actor_abi_json(atto_system *sys, atto_actor_id actor,
                                         char *buf, uint32_t cap, uint32_t *len);

/* ---------------------------------------------------------------- mail */

/* Host -> actor. Checked against the target's receives. */
ATTO_API atto_status atto_send(atto_system *sys, atto_actor_id to, const char *type,
                               const uint8_t *payload, uint32_t len);

/*
 * Asks: host -> actor request with a one-shot reply ticket, settled exactly once:
 * the actor's atto_turn_reply (outcome ATTO_OK), ATTO_E_NO_REPLY if its turn
 * ended OK without replying, the turn's fault status, or ATTO_E_STALE /
 * ATTO_E_PROTOCOL if the message was dead-lettered. atto_ask_poll returns
 * ATTO_IDLE while pending; ATTO_OK once settled (then consumed, *outcome set,
 * reply copied when outcome is ATTO_OK). Buffer protocol as atto_host_recv.
 * A cancelled ask settles silently; polling it is ATTO_E_TICKET.
 * atto_ask_kind names the payload kind of a reply that waits to be polled, or is
 * NULL if there is none. Call it before the poll that takes the reply. Do not look
 * the kind up in the actor's protocol: the actor may have been upgraded since.
 */
ATTO_API atto_status atto_ask(atto_system *sys, atto_actor_id to, const char *type,
                              const uint8_t *payload, uint32_t len, atto_ask_id *out);
ATTO_API atto_status atto_ask_poll(atto_system *sys, atto_ask_id ask, int32_t *outcome,
                                   char *type_buf, uint32_t type_cap, uint32_t *type_len,
                                   uint8_t *payload_buf, uint32_t payload_cap, uint32_t *payload_len);
ATTO_API const char *atto_ask_kind(atto_system *sys, atto_ask_id ask);
ATTO_API atto_status atto_ask_cancel(atto_system *sys, atto_ask_id ask);

/*
 * Turns. atto_next_turn claims the next runnable actor and returns ATTO_IDLE
 * when there is none. Type strings are written NUL-terminated (cap must
 * include the NUL); lengths exclude it. On ATTO_E_BUFFER nothing is consumed
 * and the required lengths are written, so callers may retry. Any length or
 * buffer pointer may be NULL when the caller does not need it.
 */
ATTO_API atto_status atto_next_turn(atto_system *sys, atto_turn_id *out);
ATTO_API atto_status atto_turn_info(atto_system *sys, atto_turn_id turn, atto_actor_id *actor,
                                    atto_actor_id *sender, int32_t *kind);
ATTO_API atto_status atto_turn_message(atto_system *sys, atto_turn_id turn,
                                       char *type_buf, uint32_t type_cap, uint32_t *type_len,
                                       uint8_t *payload_buf, uint32_t payload_cap, uint32_t *payload_len);
/* Staged: published only if the turn ends with ATTO_OK. Checked against the
 * sender's sends and the target's receives (to == ATTO_HOST: sends only). */
ATTO_API atto_status atto_turn_send(atto_system *sys, atto_turn_id turn, atto_actor_id to,
                                    const char *type, const uint8_t *payload, uint32_t len);
/* Reply to the current message. For an ask: stages the one reply (a second
 * call is ATTO_E_STATE), delivered to the asker only if the turn ends ATTO_OK.
 * Otherwise: identical to atto_turn_send to the message's sender. */
ATTO_API atto_status atto_turn_reply(atto_system *sys, atto_turn_id turn, const char *type,
                                     const uint8_t *payload, uint32_t len);
/* outcome ATTO_OK commits staged sends. Any other outcome on a MESSAGE turn
 * fails the actor: staged sends are discarded, the heap is scrubbed and its
 * budget refunded exactly once, and a CONTROL_FAILED notice is queued. */
ATTO_API atto_status atto_turn_end(atto_system *sys, atto_turn_id turn, atto_status outcome);

/* Host outbox: mail actors sent to ATTO_HOST. Same buffer protocol as turns,
 * except that a message is dequeued only when type_buf (and, for a non-empty
 * payload, payload_buf) are given and large enough; otherwise ATTO_E_BUFFER
 * reports the lengths and the message stays queued. */
ATTO_API atto_status atto_host_recv(atto_system *sys, atto_actor_id *sender,
                                    char *type_buf, uint32_t type_cap, uint32_t *type_len,
                                    uint8_t *payload_buf, uint32_t payload_cap, uint32_t *payload_len);
/* Supervisor CONTROL queue. ATTO_IDLE when empty. */
ATTO_API atto_status atto_next_control(atto_system *sys, atto_actor_id *actor, int32_t *kind, int32_t *detail);

/* ---------------------------------------------------------------- actor heap (turn-scoped, copy-only) */

/* 8-byte-aligned bump allocation; zeroed. Charged to maxHeapBytes. */
ATTO_API atto_status atto_heap_alloc(atto_system *sys, atto_turn_id turn, uint32_t size, uint32_t *out_offset);
ATTO_API atto_status atto_heap_read(atto_system *sys, atto_turn_id turn, uint32_t offset, uint8_t *buf, uint32_t len);
ATTO_API atto_status atto_heap_write(atto_system *sys, atto_turn_id turn, uint32_t offset, const uint8_t *buf, uint32_t len);
ATTO_API atto_status atto_heap_get_i64(atto_system *sys, atto_turn_id turn, uint32_t offset, int64_t *out);
ATTO_API atto_status atto_heap_set_i64(atto_system *sys, atto_turn_id turn, uint32_t offset, int64_t value);
ATTO_API atto_status atto_heap_get_f64(atto_system *sys, atto_turn_id turn, uint32_t offset, double *out);
ATTO_API atto_status atto_heap_set_f64(atto_system *sys, atto_turn_id turn, uint32_t offset, double value);
ATTO_API atto_status atto_heap_get_bool(atto_system *sys, atto_turn_id turn, uint32_t offset, uint8_t *out);
ATTO_API atto_status atto_heap_set_bool(atto_system *sys, atto_turn_id turn, uint32_t offset, uint8_t value);
/* used = allocated extent incl. declared fields; budget = maxHeapBytes. */
ATTO_API atto_status atto_heap_usage(atto_system *sys, atto_turn_id turn, uint32_t *used, uint64_t *budget);

/* ---------------------------------------------------------------- wake tickets */

/*
 * A one-shot ticket lets work outside the turn (a host-language thread, timer
 * or I/O callback) resume the actor by mail, never by touching its heap.
 * Each outstanding ticket charges ATTO_TICKET_CHARGE_BYTES to the actor's
 * budget, refunded exactly once on wake, cancel or retirement.
 * atto_wake may be called from any thread. The woken message's sender is the
 * actor itself (a self-resume), so reply targets must be carried in state.
 */
ATTO_API atto_status atto_turn_ticket(atto_system *sys, atto_turn_id turn, atto_ticket_id *out);
ATTO_API atto_status atto_wake(atto_system *sys, atto_ticket_id ticket, const char *type,
                               const uint8_t *payload, uint32_t len);
ATTO_API atto_status atto_ticket_cancel(atto_system *sys, atto_ticket_id ticket);

/* ---------------------------------------------------------------- canonical scalar interchange */

/* Encode/decode the v1 scalar payloads. Pure functions; no system needed. */
ATTO_API void        atto_encode_i64(int64_t value, uint8_t out[8]);
ATTO_API int64_t     atto_decode_i64(const uint8_t in[8]);
ATTO_API void        atto_encode_f64(double value, uint8_t out[8]);
ATTO_API double      atto_decode_f64(const uint8_t in[8]);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* ATTO_ACTOR_H */
