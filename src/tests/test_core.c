/* Conformance tests for the native core (atto/actor.h).
 * Section references are to atto-spec/language/actor-language-host-abi-v1.md
 * and ffi-boundary-v1.md. */
#define _POSIX_C_SOURCE 200809L   /* nanosleep */
#include "atto/actor.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int failures = 0, checks = 0;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define EQ(st, want) do { atto_status _s = (st); checks++; if (_s != (want)) { failures++; \
    fprintf(stderr, "FAIL %s:%d: %s = %s, want %s\n", __FILE__, __LINE__, #st, \
            atto_status_name(_s), atto_status_name(want)); } } while (0)

static atto_system *new_sys(uint64_t budget) {
    atto_system *s = NULL;
    EQ(atto_system_create(ATTO_ABI_MAJOR, "native", budget, &s), ATTO_OK);
    return s;
}

/* Counter: receives Inc(i64) / Get(unit) / Boom(unit); sends Value(i64). State: count @0. */
static atto_protocol *counter_proto(void) {
    atto_protocol *p;
    atto_protocol_create(&p);
    atto_protocol_receives(p, "Inc", "i64");
    atto_protocol_receives(p, "Get", "unit");
    atto_protocol_receives(p, "Boom", "unit");
    atto_protocol_sends(p, "Value", "i64");
    atto_protocol_state(p, 1);
    atto_protocol_field(p, "count", "i64", 0);
    return p;
}

static atto_actor_id spawn_counter(atto_system *s, uint64_t heap) {
    atto_protocol *p = counter_proto();
    atto_actor_id id = 0;
    EQ(atto_actor_spawn(s, "counter", "c", p, NULL, 0, heap, 0, &id), ATTO_OK);
    atto_protocol_destroy(p);
    return id;
}

/* The guest body, written against the pull API exactly as a binding would. */
static atto_status counter_turn(atto_system *s, atto_turn_id t) {
    char type[64]; uint8_t pl[8]; uint32_t tl, pl_len; atto_actor_id sender; int32_t kind;
    if (atto_turn_info(s, t, NULL, &sender, &kind) != ATTO_OK) return ATTO_E_GUEST_FAULT;
    if (atto_turn_message(s, t, type, sizeof type, &tl, pl, sizeof pl, &pl_len) != ATTO_OK) return ATTO_E_GUEST_FAULT;
    int64_t count;
    atto_heap_get_i64(s, t, 0, &count);
    if (strcmp(type, "Inc") == 0) {
        atto_heap_set_i64(s, t, 0, count + atto_decode_i64(pl));
    } else if (strcmp(type, "Get") == 0) {
        uint8_t out[8];
        atto_encode_i64(count, out);
        atto_turn_send(s, t, sender, "Value", out, 8);
    } else if (strcmp(type, "Boom") == 0) {
        uint8_t out[8];
        atto_encode_i64(-1, out);
        atto_turn_send(s, t, sender, "Value", out, 8); /* staged, must be discarded */
        return ATTO_E_GUEST_FAULT;
    }
    return ATTO_OK;
}

static int run_all(atto_system *s) {
    int n = 0; atto_turn_id t;
    while (atto_next_turn(s, &t) == ATTO_OK) { atto_turn_end(s, t, counter_turn(s, t)); n++; }
    return n;
}

static void send_i64(atto_system *s, atto_actor_id to, const char *type, int64_t v) {
    uint8_t b[8]; atto_encode_i64(v, b);
    EQ(atto_send(s, to, type, b, 8), ATTO_OK);
}

static int64_t host_value(atto_system *s, atto_actor_id *from) {
    char type[32]; uint8_t pl[8]; uint32_t tl, plen;
    atto_status st = atto_host_recv(s, from, type, sizeof type, &tl, pl, sizeof pl, &plen);
    if (st != ATTO_OK || strcmp(type, "Value") != 0 || plen != 8) return INT64_MIN;
    return atto_decode_i64(pl);
}

static void test_abi_negotiation(void) {
    atto_system *s = NULL;
    EQ(atto_system_create(ATTO_ABI_MAJOR + 1, "native", 1 << 20, &s), ATTO_E_ABI_MISMATCH);
    CHECK(s == NULL);
    CHECK(atto_abi_version() == ((ATTO_ABI_MAJOR << 16) | ATTO_ABI_MINOR));
    EQ(atto_system_create(ATTO_ABI_MAJOR, "", 1 << 20, &s), ATTO_E_INVALID_ARG);
}

static void test_counter_roundtrip(void) {
    atto_system *s = new_sys(1 << 20);
    atto_actor_id c = spawn_counter(s, 4096);
    send_i64(s, c, "Inc", 40);
    send_i64(s, c, "Inc", 2);
    EQ(atto_send(s, c, "Get", NULL, 0), ATTO_OK);
    CHECK(run_all(s) == 3);
    atto_actor_id from = 0;
    CHECK(host_value(s, &from) == 42);
    CHECK(from == c);
    EQ(atto_host_recv(s, NULL, NULL, 0, NULL, NULL, 0, NULL), ATTO_IDLE);
    atto_system_destroy(s);
}

/* §6.1: two actors, same offset, different values. */
static void test_heap_isolation(void) {
    atto_system *s = new_sys(1 << 20);
    atto_actor_id a = spawn_counter(s, 4096), b = spawn_counter(s, 4096);
    send_i64(s, a, "Inc", 7);
    send_i64(s, b, "Inc", 1000);
    atto_send(s, a, "Get", NULL, 0);
    atto_send(s, b, "Get", NULL, 0);
    run_all(s);
    atto_actor_id f1, f2;
    int64_t v1 = host_value(s, &f1), v2 = host_value(s, &f2);
    CHECK((f1 == a && v1 == 7 && f2 == b && v2 == 1000) || (f1 == b && v1 == 1000 && f2 == a && v2 == 7));
    atto_system_destroy(s);
}

/* Neutral type contract negatives (ffi-boundary v1). */
static void test_protocol_and_payload(void) {
    atto_system *s = new_sys(1 << 20);
    atto_actor_id c = spawn_counter(s, 4096);
    uint8_t b[8] = {0};
    EQ(atto_send(s, c, "Nope", NULL, 0), ATTO_E_PROTOCOL);
    EQ(atto_send(s, c, "Inc", b, 4), ATTO_E_PAYLOAD);     /* wrong width */
    EQ(atto_send(s, c, "Get", b, 1), ATTO_E_PAYLOAD);     /* unit with bytes */
    EQ(atto_send(s, c, "$migrate", b, 8), ATTO_E_PROTOCOL);

    atto_protocol *p; atto_protocol_create(&p);
    EQ(atto_protocol_receives(p, "Flag", "bool"), ATTO_OK);
    EQ(atto_protocol_receives(p, "Text", "utf8"), ATTO_OK);
    EQ(atto_protocol_receives(p, "Flag", "bool"), ATTO_E_INVALID_ARG);   /* duplicate */
    EQ(atto_protocol_receives(p, "$x", "unit"), ATTO_E_INVALID_ARG);     /* reserved */
    EQ(atto_protocol_receives(p, "X", "int"), ATTO_E_INVALID_ARG);       /* unknown kind */
    EQ(atto_protocol_field(p, "f", "i64", 4), ATTO_E_INVALID_ARG);       /* misaligned */
    EQ(atto_protocol_field(p, "f", "utf8", 0), ATTO_E_INVALID_ARG);      /* not a field kind */
    EQ(atto_protocol_field(p, "f", "i64", 0), ATTO_OK);
    EQ(atto_protocol_field(p, "g", "bool", 0), ATTO_E_INVALID_ARG);      /* overlap */
    atto_actor_id f;
    EQ(atto_actor_spawn(s, "flags", "c", p, NULL, 0, 64, 0, &f), ATTO_OK);
    atto_protocol_destroy(p);
    uint8_t two = 2, one = 1;
    EQ(atto_send(s, f, "Flag", &two, 1), ATTO_E_PAYLOAD);                /* bool must be 0/1 */
    EQ(atto_send(s, f, "Flag", &one, 1), ATTO_OK);
    const uint8_t bad_utf8[] = {0xC3, 0x28};
    const uint8_t surrogate[] = {0xED, 0xA0, 0x80};
    const uint8_t overlong[] = {0xC0, 0xAF};
    EQ(atto_send(s, f, "Text", bad_utf8, 2), ATTO_E_PAYLOAD);
    EQ(atto_send(s, f, "Text", surrogate, 3), ATTO_E_PAYLOAD);
    EQ(atto_send(s, f, "Text", overlong, 2), ATTO_E_PAYLOAD);
    EQ(atto_send(s, f, "Text", (const uint8_t *)"h\xC3\xA9llo", 6), ATTO_OK);

    /* In-turn: sends must be declared, and the target must receive them. */
    atto_turn_id t;
    while (atto_next_turn(s, &t) == ATTO_OK) {
        atto_actor_id who; atto_turn_info(s, t, &who, NULL, NULL);
        if (who == f) {
            EQ(atto_turn_send(s, t, c, "Inc", b, 8), ATTO_E_PROTOCOL);    /* not in f's sends */
            EQ(atto_heap_set_bool(s, t, 0, 2), ATTO_E_PAYLOAD);
        }
        atto_turn_end(s, t, ATTO_OK);
    }
    atto_system_destroy(s);
}

/* §6.3 admission, budget, and turn scope. */
static void test_admission_budget_scope(void) {
    atto_system *s = new_sys(10000);
    atto_actor_id a, b;
    atto_protocol *p = counter_proto();
    EQ(atto_actor_spawn(s, "a", "c", p, NULL, 0, 8000, 0, &a), ATTO_OK);
    EQ(atto_actor_spawn(s, "b", "c", p, NULL, 0, 8000, 0, &b), ATTO_E_ADMISSION);
    uint64_t reserved; uint32_t live;
    atto_system_stats(s, &reserved, NULL, &live);
    CHECK(reserved == 8000 && live == 1);
    EQ(atto_actor_spawn(s, "big", "c", p, NULL, 0, (uint64_t)UINT32_MAX + 1, 0, &b), ATTO_E_INVALID_ARG);
    atto_protocol_destroy(p);

    send_i64(s, a, "Inc", 1);
    atto_turn_id t, stale;
    EQ(atto_next_turn(s, &t), ATTO_OK);
    uint32_t off, used;
    EQ(atto_heap_alloc(s, t, 100, &off), ATTO_OK);
    CHECK(off == 8 && off % 8 == 0);
    EQ(atto_heap_alloc(s, t, 8000, &off), ATTO_E_BUDGET);                /* over maxHeapBytes */
    atto_heap_usage(s, t, &used, NULL);
    CHECK(used == 108);                                                   /* failed alloc charged nothing */
    EQ(atto_heap_read(s, t, 100, (uint8_t[16]){0}, 16), ATTO_E_BOUNDS);
    EQ(atto_heap_get_i64(s, t, UINT32_MAX - 2, &(int64_t){0}), ATTO_E_BOUNDS);
    stale = t;
    EQ(atto_turn_end(s, t, ATTO_OK), ATTO_OK);
    EQ(atto_heap_set_i64(s, stale, 0, 1), ATTO_E_NOT_IN_TURN);           /* heap is turn-scoped */
    EQ(atto_turn_end(s, stale, ATTO_OK), ATTO_E_NOT_IN_TURN);
    EQ(atto_turn_send(s, 0, ATTO_HOST, "Value", NULL, 0), ATTO_E_NOT_IN_TURN);
    EQ(atto_next_turn(s, &t), ATTO_IDLE);
    atto_system_destroy(s);
}

/* Fault: staged sends discarded, heap scrubbed, budget refunded exactly once, CONTROL notice. */
static void test_fault_isolation(void) {
    atto_system *s = new_sys(1 << 20);
    atto_actor_id c = spawn_counter(s, 4096), other = spawn_counter(s, 4096);
    uint64_t before; atto_system_stats(s, &before, NULL, NULL);
    send_i64(s, c, "Inc", 5);
    atto_send(s, c, "Boom", NULL, 0);
    atto_send(s, c, "Get", NULL, 0);    /* queued behind the fault: dead-lettered */
    send_i64(s, other, "Inc", 9);
    atto_send(s, other, "Get", NULL, 0);
    run_all(s);
    int32_t st;
    EQ(atto_actor_state(s, c, &st), ATTO_OK);
    CHECK(st == ATTO_ACTOR_FAILED);
    uint64_t after; uint32_t live;
    atto_system_stats(s, &after, NULL, &live);
    CHECK(after == before - 4096 && live == 1);
    atto_actor_id from;
    CHECK(host_value(s, &from) == 9 && from == other);                    /* only the healthy actor replied */
    EQ(atto_host_recv(s, NULL, NULL, 0, NULL, NULL, 0, NULL), ATTO_IDLE);  /* Boom's staged Value discarded */
    atto_actor_id who; int32_t kind, detail; int failed = 0, dead = 0;
    while (atto_next_control(s, &who, &kind, &detail) == ATTO_OK) {
        if (kind == ATTO_CONTROL_FAILED && who == c && detail == ATTO_E_GUEST_FAULT) failed++;
        if (kind == ATTO_CONTROL_DEAD_LETTER && who == c) dead++;
    }
    CHECK(failed == 1 && dead == 1);
    EQ(atto_send(s, c, "Get", NULL, 0), ATTO_E_STATE);
    EQ(atto_actor_stop(s, c), ATTO_E_STALE);
    atto_system_stats(s, &after, NULL, NULL);
    CHECK(after == before - 4096);                                        /* refunded once, not twice */
    atto_system_destroy(s);
}

/* Stop requested mid-turn takes effect at turn end. */
static void test_stop(void) {
    atto_system *s = new_sys(1 << 20);
    atto_actor_id c = spawn_counter(s, 4096);
    send_i64(s, c, "Inc", 1);
    atto_turn_id t;
    EQ(atto_next_turn(s, &t), ATTO_OK);
    EQ(atto_actor_stop(s, c), ATTO_OK);
    EQ(atto_send(s, c, "Get", NULL, 0), ATTO_E_STATE);
    EQ(atto_heap_set_i64(s, t, 0, 3), ATTO_OK);                           /* turn still valid */
    EQ(atto_turn_end(s, t, ATTO_OK), ATTO_OK);
    int32_t st; atto_actor_state(s, c, &st);
    CHECK(st == ATTO_ACTOR_STOPPED);
    uint64_t reserved; atto_system_stats(s, &reserved, NULL, NULL);
    CHECK(reserved == 0);
    atto_system_destroy(s);
}

/* §2 rule 2: background work resumes the actor only via a one-shot wake ticket. */
typedef struct { atto_system *s; atto_ticket_id t; atto_status first, second; } wake_arg;
static void *waker(void *p) {
    wake_arg *w = (wake_arg *)p;
    uint8_t b[8]; atto_encode_i64(100, b);
    w->first = atto_wake(w->s, w->t, "Inc", b, 8);
    w->second = atto_wake(w->s, w->t, "Inc", b, 8);
    return NULL;
}

static void test_wake_tickets(void) {
    atto_system *s = new_sys(1 << 20);
    atto_actor_id c = spawn_counter(s, 4096);
    send_i64(s, c, "Inc", 1);
    atto_turn_id t; atto_ticket_id tk, tk2;
    EQ(atto_next_turn(s, &t), ATTO_OK);
    EQ(atto_turn_ticket(s, t, &tk), ATTO_OK);
    EQ(atto_turn_ticket(s, t, &tk2), ATTO_OK);
    uint64_t c0, c1; atto_system_stats(s, NULL, &c0, NULL);
    atto_turn_end(s, t, counter_turn(s, t));

    wake_arg w = {s, tk, 0, 0};
    pthread_t th; pthread_create(&th, NULL, waker, &w); pthread_join(th, NULL);
    EQ(w.first, ATTO_OK);
    EQ(w.second, ATTO_E_TICKET);                                          /* one-shot */
    atto_system_stats(s, NULL, &c1, NULL);
    CHECK(c1 == c0 - ATTO_TICKET_CHARGE_BYTES);                           /* charge refunded on wake */
    atto_send(s, c, "Get", NULL, 0);
    run_all(s);
    CHECK(host_value(s, NULL) == 101);

    EQ(atto_ticket_cancel(s, tk2), ATTO_OK);
    EQ(atto_ticket_cancel(s, tk2), ATTO_E_TICKET);

    /* A ticket outliving its actor cannot resurrect it. */
    send_i64(s, c, "Inc", 1);
    EQ(atto_next_turn(s, &t), ATTO_OK);
    EQ(atto_turn_ticket(s, t, &tk), ATTO_OK);
    atto_turn_end(s, t, ATTO_OK);
    atto_actor_stop(s, c);
    uint8_t b[8] = {0};
    EQ(atto_wake(s, tk, "Inc", b, 8), ATTO_E_TICKET);
    atto_system_destroy(s);
}

/* §6.5 / chapter 27 §3: migrate declared state, refuse mail only one protocol reads, roll back on failure. */
static void test_hot_upgrade(void) {
    atto_system *s = new_sys(1 << 20);
    atto_actor_id c = spawn_counter(s, 4096);
    send_i64(s, c, "Inc", 21);
    run_all(s);

    /* v2: count becomes f64 "total" at offset 8; Inc now takes f64, so an i64 Inc is old mail. */
    atto_protocol *v2; atto_protocol_create(&v2);
    atto_protocol_receives(v2, "Inc", "f64");
    atto_protocol_receives(v2, "Get", "unit");
    atto_protocol_sends(v2, "Value", "i64");
    atto_protocol_state(v2, 2);
    atto_protocol_field(v2, "count", "i64", 0);
    atto_protocol_field(v2, "total", "f64", 8);

    atto_protocol *v1 = counter_proto();
    EQ(atto_actor_upgrade(s, c, v1), ATTO_E_INVALID_ARG);                 /* version must increase */
    atto_protocol_destroy(v1);

    /* First attempt: migration faults -> heap restored byte-for-byte, v1 kept. */
    EQ(atto_actor_upgrade(s, c, v2), ATTO_OK);
    EQ(atto_actor_upgrade(s, c, v2), ATTO_E_STATE);                       /* one pending upgrade */
    uint8_t one[8]; atto_encode_i64(1, one);
    EQ(atto_send(s, c, "Inc", one, 8), ATTO_E_PROTOCOL);                  /* v2 could not read it */
    atto_turn_id t; int32_t kind;
    EQ(atto_next_turn(s, &t), ATTO_OK);
    atto_turn_info(s, t, NULL, NULL, &kind);
    CHECK(kind == ATTO_TURN_MIGRATE);
    char type[16]; uint8_t pl[8]; uint32_t tl, plen;
    EQ(atto_turn_message(s, t, type, sizeof type, &tl, pl, sizeof pl, &plen), ATTO_OK);
    CHECK(strcmp(type, "$migrate") == 0 && atto_decode_i64(pl) == 1);
    EQ(atto_turn_send(s, t, ATTO_HOST, "Value", pl, 8), ATTO_E_STATE);    /* no mail during migration */
    atto_heap_set_i64(s, t, 0, 999);
    atto_heap_set_f64(s, t, 8, 1.5);
    EQ(atto_turn_end(s, t, ATTO_E_GUEST_FAULT), ATTO_OK);
    int32_t st; atto_actor_state(s, c, &st);
    CHECK(st == ATTO_ACTOR_RUNNING);
    send_i64(s, c, "Inc", 1);                                             /* v1 again: accepted */
    run_all(s);
    atto_send(s, c, "Get", NULL, 0);
    run_all(s);
    CHECK(host_value(s, NULL) == 22);                                     /* 999 was rolled back */

    /* Second attempt commits. */
    EQ(atto_actor_upgrade(s, c, v2), ATTO_OK);
    EQ(atto_next_turn(s, &t), ATTO_OK);
    uint32_t used; atto_heap_usage(s, t, &used, NULL);
    CHECK(used == 16);                                                    /* new declared field committed */
    int64_t count; atto_heap_get_i64(s, t, 0, &count);
    EQ(atto_heap_set_f64(s, t, 8, (double)count), ATTO_OK);
    EQ(atto_turn_end(s, t, ATTO_OK), ATTO_OK);
    EQ(atto_next_turn(s, &t), ATTO_IDLE);
    uint8_t f[8]; atto_encode_f64(0.5, f);
    EQ(atto_send(s, c, "Inc", f, 8), ATTO_OK);
    atto_actor_id who; int32_t detail; int upgraded = 0, rolled = 0, dead = 0;
    while (atto_next_control(s, &who, &kind, &detail) == ATTO_OK) {
        if (kind == ATTO_CONTROL_UPGRADED && detail == 2) upgraded++;
        if (kind == ATTO_CONTROL_ROLLED_BACK && detail == ATTO_E_GUEST_FAULT) rolled++;
        if (kind == ATTO_CONTROL_DEAD_LETTER && detail == ATTO_E_PROTOCOL) dead++;
    }
    CHECK(upgraded == 1 && rolled == 1 && dead == 0);
    atto_protocol_destroy(v2);
    atto_system_destroy(s);
}

/* v2 of the counter: no Inc, a new Dec, and Value is an f64. */
static atto_protocol *counter_v2(void) {
    atto_protocol *p;
    atto_protocol_create(&p);
    atto_protocol_receives(p, "Get", "unit");
    atto_protocol_receives(p, "Dec", "unit");
    atto_protocol_sends(p, "Value", "f64");
    atto_protocol_state(p, 2);
    atto_protocol_field(p, "count", "i64", 0);
    atto_protocol_field(p, "half", "f64", 8);
    return p;
}

/* Starts the next turn and returns its kind; its message type goes to `type`. */
static int32_t open_turn(atto_system *s, atto_turn_id *t, char type[16]) {
    int32_t kind = -1; uint32_t tl, pl; uint8_t payload[8];
    type[0] = 0;
    if (atto_next_turn(s, t) != ATTO_OK) return -1;
    EQ(atto_turn_info(s, *t, NULL, NULL, &kind), ATTO_OK);
    EQ(atto_turn_message(s, *t, type, 16, &tl, payload, sizeof payload, &pl), ATTO_OK);
    return kind;
}

/* Runs one v1 message turn and checks its type. */
static void v1_turn(atto_system *s, const char *want) {
    atto_turn_id t; char type[16];
    CHECK(open_turn(s, &t, type) == ATTO_TURN_MESSAGE && strcmp(type, want) == 0);
    atto_turn_end(s, t, counter_turn(s, t));
}

static int count_controls(atto_system *s, int32_t want) {
    atto_actor_id who; int32_t kind, detail; int n = 0;
    while (atto_next_control(s, &who, &kind, &detail) == ATTO_OK) n += kind == want;
    return n;
}

/* Chapter 27 rule 19: mail only the old protocol reads finishes there, in order. */
static void test_upgrade_finishes_old_mail(void) {
    for (int commit = 0; commit < 2; commit++) {
        atto_system *s = new_sys(1 << 20);
        atto_actor_id c = spawn_counter(s, 4096);
        atto_turn_id t; char type[16];
        send_i64(s, c, "Inc", 5);
        EQ(atto_send(s, c, "Get", NULL, 0), ATTO_OK);                     /* before the last old one: v1 */
        send_i64(s, c, "Inc", 2);
        EQ(atto_send(s, c, "Get", NULL, 0), ATTO_OK);                     /* behind it: v2 */
        atto_protocol *v2 = counter_v2();
        EQ(atto_actor_upgrade(s, c, v2), ATTO_OK);
        atto_protocol_destroy(v2);

        uint8_t one[8]; atto_encode_i64(1, one);
        EQ(atto_send(s, c, "Inc", one, 8), ATTO_E_PROTOCOL);              /* only v1 reads it */
        EQ(atto_send(s, c, "Dec", NULL, 0), ATTO_E_MAILBOX_FULL);         /* only v2 reads it */
        EQ(atto_send(s, c, "Nope", NULL, 0), ATTO_E_PROTOCOL);

        v1_turn(s, "Inc"); v1_turn(s, "Get"); v1_turn(s, "Inc");
        CHECK(host_value(s, NULL) == 5);
        CHECK(open_turn(s, &t, type) == ATTO_TURN_MIGRATE);
        EQ(atto_turn_end(s, t, commit ? ATTO_OK : ATTO_E_GUEST_FAULT), ATTO_OK);
        if (commit) {
            CHECK(open_turn(s, &t, type) == ATTO_TURN_MESSAGE && strcmp(type, "Get") == 0);
            uint8_t f[8]; atto_encode_f64(3.5, f);
            EQ(atto_turn_reply(s, t, "Value", f, 8), ATTO_OK);            /* v2 sends f64 */
            EQ(atto_turn_end(s, t, ATTO_OK), ATTO_OK);
            EQ(atto_send(s, c, "Dec", NULL, 0), ATTO_OK);
            CHECK(count_controls(s, ATTO_CONTROL_DEAD_LETTER) == 0);
        } else {
            v1_turn(s, "Get");                                            /* v1 kept its mail */
            CHECK(host_value(s, NULL) == 7);
            EQ(atto_send(s, c, "Inc", one, 8), ATTO_OK);
            CHECK(count_controls(s, ATTO_CONTROL_DEAD_LETTER) == 0);
        }
        atto_system_destroy(s);
    }
}

/* The switch waits for mail whose sender's turn has not ended. */
static void test_upgrade_waits_for_staged_mail(void) {
    for (int commit = 0; commit < 2; commit++) {
        atto_system *s = new_sys(1 << 20);
        atto_actor_id c = spawn_counter(s, 4096), from;
        atto_protocol *p; atto_protocol_create(&p);
        atto_protocol_receives(p, "Go", "unit");
        atto_protocol_sends(p, "Inc", "i64");
        EQ(atto_actor_spawn(s, "sender", "c", p, NULL, 0, 4096, 0, &from), ATTO_OK);
        atto_protocol_destroy(p);

        atto_turn_id sending, t; char type[16]; uint8_t nine[8]; atto_encode_i64(9, nine);
        EQ(atto_send(s, from, "Go", NULL, 0), ATTO_OK);
        EQ(atto_next_turn(s, &sending), ATTO_OK);
        EQ(atto_turn_send(s, sending, c, "Inc", nine, 8), ATTO_OK);
        atto_protocol *v2 = counter_v2();
        EQ(atto_actor_upgrade(s, c, v2), ATTO_OK);
        atto_protocol_destroy(v2);
        EQ(atto_turn_send(s, sending, c, "Inc", nine, 8), ATTO_E_PROTOCOL);
        EQ(atto_next_turn(s, &t), ATTO_IDLE);                             /* no MIGRATE yet */
        EQ(atto_turn_end(s, sending, commit ? ATTO_OK : ATTO_E_GUEST_FAULT), ATTO_OK);
        if (commit) v1_turn(s, "Inc");
        CHECK(open_turn(s, &t, type) == ATTO_TURN_MIGRATE);
        int64_t count; EQ(atto_heap_get_i64(s, t, 0, &count), ATTO_OK);
        CHECK(count == (commit ? 9 : 0));
        EQ(atto_turn_end(s, t, ATTO_OK), ATTO_OK);
        CHECK(count_controls(s, ATTO_CONTROL_DEAD_LETTER) == 0);
        atto_system_destroy(s);
    }
}

/* Takes the next notice, which must be a rollback because the time was over. */
static void timed_out(atto_system *s, atto_actor_id actor) {
    atto_actor_id who = 0; int32_t kind = 0, detail = 0;
    EQ(atto_next_control(s, &who, &kind, &detail), ATTO_OK);
    CHECK(who == actor && kind == ATTO_CONTROL_ROLLED_BACK && detail == ATTO_E_TIMEOUT);
}

static void upgrade_to_v2(atto_system *s, atto_actor_id c) {
    atto_protocol *v2 = counter_v2();
    EQ(atto_actor_upgrade(s, c, v2), ATTO_OK);
    atto_protocol_destroy(v2);
}

static void nap_ms(long ms) { struct timespec t = {0, ms * 1000000}; nanosleep(&t, NULL); }

/* Chapter 27 rule 12: a wait that is too long ends, and the old protocol keeps all mail. */
static void test_upgrade_limit(void) {
    atto_actor_id who; int32_t kind, detail;
    for (int by_time = 0; by_time < 2; by_time++) {
        atto_system *s = new_sys(1 << 20);
        atto_actor_id c = spawn_counter(s, 4096);
        uint8_t one[8]; atto_encode_i64(1, one);
        EQ(atto_actor_upgrade_limit(NULL, c, 0), ATTO_E_INVALID_ARG);
        EQ(atto_actor_upgrade_limit(s, c + 1, 0), ATTO_E_STALE);
        EQ(atto_actor_upgrade_limit(s, c, 0), ATTO_E_STATE);              /* nothing waits */

        send_i64(s, c, "Inc", 5); send_i64(s, c, "Inc", 2);
        EQ(atto_send(s, c, "Get", NULL, 0), ATTO_OK);
        upgrade_to_v2(s, c);
        EQ(atto_actor_upgrade_limit(s, c, INT64_MAX), ATTO_OK);
        v1_turn(s, "Inc");
        EQ(atto_send(s, c, "Inc", one, 8), ATTO_E_PROTOCOL);              /* still waits */
        EQ(atto_next_control(s, &who, &kind, &detail), ATTO_IDLE);
        EQ(atto_actor_upgrade_limit(s, c, by_time ? 1 : 0), ATTO_OK);     /* replaces the limit */
        if (by_time) nap_ms(5);
        EQ(atto_send(s, c, "Inc", one, 8), ATTO_OK);                      /* v1 reads it again */
        EQ(atto_send(s, c, "Dec", NULL, 0), ATTO_E_PROTOCOL);             /* no longer "try again" */
        timed_out(s, c);
        EQ(atto_next_control(s, &who, &kind, &detail), ATTO_IDLE);        /* reported once */
        EQ(atto_actor_upgrade_limit(s, c, 0), ATTO_E_STATE);
        v1_turn(s, "Inc"); v1_turn(s, "Get"); v1_turn(s, "Inc");          /* all mail, in order */
        CHECK(host_value(s, NULL) == 7);

        upgrade_to_v2(s, c);                                              /* a new upgrade has no limit */
        nap_ms(2);
        atto_turn_id t; char type[16];
        CHECK(open_turn(s, &t, type) == ATTO_TURN_MIGRATE);
        int64_t count; EQ(atto_heap_get_i64(s, t, 0, &count), ATTO_OK);
        CHECK(count == 8);
        EQ(atto_turn_end(s, t, ATTO_OK), ATTO_OK);
        CHECK(count_controls(s, ATTO_CONTROL_UPGRADED) == 1);
        atto_system_destroy(s);
    }
}

/* Each call that depends on a waiting upgrade notices by itself that the time is over. */
static void test_upgrade_limit_is_seen_everywhere(void) {
    for (int by = 0; by < 7; by++) {
        atto_system *s = new_sys(1 << 20);
        atto_actor_id c = spawn_counter(s, 4096), from;
        atto_protocol *p; atto_protocol_create(&p);
        atto_protocol_receives(p, "Go", "unit");
        atto_protocol_sends(p, "Inc", "i64");
        EQ(atto_actor_spawn(s, "sender", "c", p, NULL, 0, 4096, 0, &from), ATTO_OK);
        atto_protocol_destroy(p);
        atto_turn_id sending, own, t; atto_ticket_id ticket; atto_ask_id ask; char type[16];
        uint8_t one[8]; atto_encode_i64(1, one);

        EQ(atto_send(s, from, "Go", NULL, 0), ATTO_OK);
        EQ(atto_next_turn(s, &sending), ATTO_OK);
        EQ(atto_turn_send(s, sending, c, "Inc", one, 8), ATTO_OK);        /* old mail that is not queued yet */
        send_i64(s, c, "Inc", 1);
        EQ(atto_next_turn(s, &own), ATTO_OK);                             /* and the actor is busy */
        EQ(atto_turn_ticket(s, own, &ticket), ATTO_OK);
        upgrade_to_v2(s, c);
        EQ(atto_actor_upgrade_limit(s, c, 1), ATTO_OK);
        nap_ms(3);
        int64_t want = 2;
        switch (by) {
        case 0: EQ(atto_next_turn(s, &t), ATTO_IDLE); break;
        case 1: break;                                                    /* atto_next_control, below */
        case 2: send_i64(s, c, "Inc", 1); want++; break;
        case 3: EQ(atto_turn_send(s, sending, c, "Inc", one, 8), ATTO_OK); want++; break;
        case 4: EQ(atto_wake(s, ticket, "Inc", one, 8), ATTO_OK); want++; break;
        case 5: EQ(atto_ask(s, c, "Inc", one, 8, &ask), ATTO_OK); want++; break;
        case 6: upgrade_to_v2(s, c); EQ(atto_actor_upgrade_limit(s, c, -1), ATTO_OK); timed_out(s, c); break;
        }
        timed_out(s, c);
        EQ(atto_turn_end(s, own, counter_turn(s, own)), ATTO_OK);         /* neither turn was disturbed */
        EQ(atto_turn_end(s, sending, ATTO_OK), ATTO_OK);
        run_all(s);
        EQ(atto_send(s, c, "Get", NULL, 0), ATTO_OK);
        run_all(s);
        CHECK(host_value(s, NULL) == want);
        CHECK(count_controls(s, ATTO_CONTROL_DEAD_LETTER) == 0);

        /* The limit covers the wait, not the MIGRATE turn. */
        upgrade_to_v2(s, c);
        EQ(atto_actor_upgrade_limit(s, c, 1000000), ATTO_OK);
        CHECK(open_turn(s, &t, type) == ATTO_TURN_MIGRATE);
        EQ(atto_actor_upgrade_limit(s, c, 0), ATTO_E_STATE);
        EQ(atto_turn_end(s, t, ATTO_OK), ATTO_OK);
        CHECK(count_controls(s, ATTO_CONTROL_UPGRADED) == 1);
        atto_system_destroy(s);
    }
}

/* So does a plain reply. Here an actor answers itself: a wake comes from the actor. */
static void test_reply_sees_the_upgrade_limit(void) {
    atto_system *s = new_sys(1 << 20);
    atto_protocol *v1, *v2;
    atto_protocol_create(&v1); atto_protocol_create(&v2);
    atto_protocol_receives(v1, "Ping", "unit");
    atto_protocol_sends(v1, "Ping", "unit");
    atto_protocol_state(v2, 2);
    atto_actor_id a; atto_turn_id t; atto_ticket_id ticket;
    EQ(atto_actor_spawn(s, "a", "c", v1, NULL, 0, 4096, 0, &a), ATTO_OK);
    EQ(atto_send(s, a, "Ping", NULL, 0), ATTO_OK);
    EQ(atto_next_turn(s, &t), ATTO_OK);
    EQ(atto_turn_ticket(s, t, &ticket), ATTO_OK);
    EQ(atto_wake(s, ticket, "Ping", NULL, 0), ATTO_OK);
    EQ(atto_turn_end(s, t, ATTO_OK), ATTO_OK);
    EQ(atto_next_turn(s, &t), ATTO_OK);
    EQ(atto_actor_upgrade(s, a, v2), ATTO_OK);
    EQ(atto_turn_reply(s, t, "Ping", NULL, 0), ATTO_E_PROTOCOL);          /* v2 cannot read it */
    EQ(atto_actor_upgrade_limit(s, a, 1), ATTO_OK);
    nap_ms(3);
    EQ(atto_turn_reply(s, t, "Ping", NULL, 0), ATTO_OK);
    timed_out(s, a);
    atto_protocol_destroy(v1); atto_protocol_destroy(v2);
    atto_system_destroy(s);
}

/* A limit that is over ends only its own upgrade, and a dead actor has none. The order
 * holds however slow the machine is: notices of one sweep come in the order of the slots. */
static void test_upgrade_limits_of_several_actors(void) {
    atto_system *s = new_sys(1 << 20);
    atto_actor_id c[4];
    for (int i = 0; i < 4; i++) {
        c[i] = spawn_counter(s, 4096);
        send_i64(s, c[i], "Inc", 1);
        upgrade_to_v2(s, c[i]);
    }
    /* First, because count_controls takes every notice there is. */
    EQ(atto_actor_upgrade_limit(s, c[3], 1), ATTO_OK);
    EQ(atto_actor_stop(s, c[3]), ATTO_OK);
    CHECK(count_controls(s, ATTO_CONTROL_STOPPED) == 1);
    EQ(atto_actor_upgrade_limit(s, c[2], 600000), ATTO_OK);
    EQ(atto_actor_upgrade_limit(s, c[0], 1), ATTO_OK);
    EQ(atto_actor_upgrade_limit(s, c[1], 40), ATTO_OK);
    nap_ms(3);
    timed_out(s, c[0]);
    nap_ms(50);
    timed_out(s, c[1]);
    CHECK(count_controls(s, ATTO_CONTROL_ROLLED_BACK) == 0);
    EQ(atto_actor_upgrade_limit(s, c[2], 0), ATTO_OK);                    /* this one still waited */
    timed_out(s, c[2]);
    atto_system_destroy(s);
}

/* Old mail can use up the heap the new fields need: the upgrade is dropped and mail goes on. */
static void test_upgrade_dropped_for_budget(void) {
    atto_system *s = new_sys(1 << 20);
    atto_actor_id c = spawn_counter(s, 8 + ATTO_TICKET_CHARGE_BYTES);
    send_i64(s, c, "Inc", 4);
    EQ(atto_send(s, c, "Get", NULL, 0), ATTO_OK);
    atto_protocol *v2 = counter_v2();
    EQ(atto_actor_upgrade(s, c, v2), ATTO_OK);
    atto_protocol_destroy(v2);
    atto_turn_id t; atto_ticket_id k; char type[16];
    CHECK(open_turn(s, &t, type) == ATTO_TURN_MESSAGE);
    EQ(atto_turn_ticket(s, t, &k), ATTO_OK);
    EQ(atto_turn_end(s, t, counter_turn(s, t)), ATTO_OK);
    v1_turn(s, "Get");                                                    /* not ATTO_IDLE */
    CHECK(host_value(s, NULL) == 4);
    CHECK(count_controls(s, ATTO_CONTROL_ROLLED_BACK) == 1);
    atto_system_destroy(s);
}

/* A protocol with one entry, and an actor that only sends. */
static atto_protocol *one_entry(const char *recv, const char *rkind, const char *send, const char *skind, int version) {
    atto_protocol *p; atto_protocol_create(&p);
    atto_protocol_receives(p, recv, rkind);
    if (send) atto_protocol_sends(p, send, skind);
    atto_protocol_state(p, (uint32_t)version);
    return p;
}

static atto_actor_id spawn_one(atto_system *s, atto_protocol *p) {
    atto_actor_id id = 0;
    EQ(atto_actor_spawn(s, "one", "c", p, NULL, 0, 4096, 0, &id), ATTO_OK);
    atto_protocol_destroy(p);
    return id;
}

/* While an upgrade waits, an actor's send is refused by the kind it declares. */
static void test_upgrade_refusal_looks_at_the_kind(void) {
    uint8_t eight[8] = {0};
    for (int only_next = 0; only_next < 2; only_next++) {
        atto_system *s = new_sys(1 << 20);
        atto_actor_id a = spawn_one(s, one_entry("Inc", "i64", NULL, NULL, 1));
        atto_actor_id from = spawn_one(s, one_entry("Go", "unit", "Inc", "f64", 1));
        atto_turn_id old, sending;
        EQ(atto_send(s, a, "Inc", eight, 8), ATTO_OK);
        EQ(atto_send(s, from, "Go", NULL, 0), ATTO_OK);
        atto_protocol *v2 = one_entry("Inc", only_next ? "f64" : "unit", NULL, NULL, 2);
        EQ(atto_actor_upgrade(s, a, v2), ATTO_OK);
        atto_protocol_destroy(v2);
        EQ(atto_next_turn(s, &old), ATTO_OK);
        EQ(atto_next_turn(s, &sending), ATTO_OK);
        EQ(atto_turn_send(s, sending, a, "Inc", eight, 8), only_next ? ATTO_E_MAILBOX_FULL : ATTO_E_PROTOCOL);
        EQ(atto_turn_end(s, old, ATTO_OK), ATTO_OK);
        char type[16];
        CHECK(open_turn(s, &old, type) == ATTO_TURN_MIGRATE);
        EQ(atto_turn_end(s, old, ATTO_OK), ATTO_OK);
        EQ(atto_turn_send(s, sending, a, "Inc", eight, 8), only_next ? ATTO_OK : ATTO_E_PROTOCOL);
        atto_system_destroy(s);
    }
}

/* Three turns have sent old mail. MIGRATE comes after the last one ends, in
 * whatever order they end, and mail for a stopped actor does not hold back another. */
static void test_upgrade_waits_for_every_sender(void) {
    static const int order[6][3] = {{0,1,2},{0,2,1},{1,0,2},{1,2,0},{2,0,1},{2,1,0}};
    uint8_t eight[8] = {0};
    for (int o = 0; o < 6; o++) for (int stop = 0; stop < 2; stop++) {
        atto_system *s = new_sys(1 << 20);
        atto_turn_id sending[3], t; char type[16];
        atto_actor_id from[3];
        for (int i = 0; i < 3; i++) {
            from[i] = spawn_one(s, one_entry("Go", "unit", "Inc", "i64", 1));
            EQ(atto_send(s, from[i], "Go", NULL, 0), ATTO_OK);
            EQ(atto_next_turn(s, &sending[i]), ATTO_OK);
        }
        atto_actor_id a = spawn_one(s, one_entry("Inc", "i64", NULL, NULL, 1));
        atto_actor_id other = spawn_one(s, one_entry("Inc", "i64", NULL, NULL, 1));
        for (int i = 0; i < 3; i++) {
            EQ(atto_turn_send(s, sending[i], a, "Inc", eight, 8), ATTO_OK);
            EQ(atto_turn_send(s, sending[i], a, "Inc", eight, 8), ATTO_OK);
        }
        atto_protocol *v2 = one_entry("Get", "unit", NULL, NULL, 2);
        EQ(atto_actor_upgrade(s, a, v2), ATTO_OK);
        if (stop) EQ(atto_actor_stop(s, a), ATTO_OK);
        EQ(atto_actor_upgrade(s, other, v2), ATTO_OK);
        atto_protocol_destroy(v2);
        CHECK(open_turn(s, &t, type) == ATTO_TURN_MIGRATE);               /* `other` waits for nobody */
        EQ(atto_turn_end(s, t, ATTO_OK), ATTO_OK);
        int messages = 0;
        for (int i = 0; i < 3; i++) {
            EQ(atto_next_turn(s, &t), ATTO_IDLE);
            int faults = i == 1;                                          /* a failed turn sends nothing */
            EQ(atto_turn_end(s, sending[order[o][i]], faults ? ATTO_E_GUEST_FAULT : ATTO_OK), ATTO_OK);
            for (int m = 0; m < (stop || faults ? 0 : 2); m++, messages++) {
                CHECK(open_turn(s, &t, type) == ATTO_TURN_MESSAGE);
                EQ(atto_turn_end(s, t, ATTO_OK), ATTO_OK);
            }
        }
        CHECK(messages == (stop ? 0 : 4));
        if (stop) EQ(atto_next_turn(s, &t), ATTO_IDLE);
        else CHECK(open_turn(s, &t, type) == ATTO_TURN_MIGRATE);
        atto_system_destroy(s);
    }
}

/* Get(unit), Put(i64); sends Value(kind), Gone(unit). `answers` is a list of
 * "request answer" pairs that ends with NULL. */
static atto_protocol *answering(const char *kind, const char *const *answers, int version) {
    atto_protocol *p; atto_protocol_create(&p);
    atto_protocol_receives(p, "Get", "unit");
    atto_protocol_receives(p, "Put", "i64");
    atto_protocol_sends(p, "Value", kind);
    atto_protocol_sends(p, "Gone", "unit");
    for (; answers[0]; answers += 2) EQ(atto_protocol_answers(p, answers[0], answers[1]), ATTO_OK);
    atto_protocol_state(p, (uint32_t)version);
    return p;
}

static void test_answers_are_declared(void) {
    atto_protocol *p = answering("i64", (const char *const[]){"Get", "Value", "Get", "Gone", NULL}, 1);
    EQ(atto_protocol_answers(p, "Get", "Value"), ATTO_E_INVALID_ARG);     /* duplicate */
    EQ(atto_protocol_answers(p, "Nope", "Value"), ATTO_E_INVALID_ARG);
    EQ(atto_protocol_answers(p, "Get", "Nope"), ATTO_E_INVALID_ARG);
    EQ(atto_protocol_answers(p, "Value", "Get"), ATTO_E_INVALID_ARG);
    EQ(atto_protocol_answers(p, "Get", NULL), ATTO_E_INVALID_ARG);
    atto_protocol_sends(p, "Other", "i64");
    atto_system *s = new_sys(1 << 20);
    atto_actor_id a = spawn_one(s, p);
    char json[1024], type[16]; uint32_t len;
    EQ(atto_actor_abi_json(s, a, json, sizeof json, &len), ATTO_OK);
    CHECK(strstr(json, "\"answers\":{\"Get\":[\"Value\",\"Gone\"]},\"lifecycle\"") != NULL);

    uint8_t eight[8] = {0}; atto_turn_id t; atto_ask_id k;
    EQ(atto_ask(s, a, "Get", NULL, 0, &k), ATTO_OK);
    CHECK(atto_ask_kind(s, k) == NULL);                                   /* no reply yet */
    CHECK(open_turn(s, &t, type) == ATTO_TURN_MESSAGE);
    EQ(atto_turn_reply(s, t, "Other", eight, 8), ATTO_E_PROTOCOL);        /* sent by the actor, but no answer to Get */
    EQ(atto_turn_reply(s, t, "Value", eight, 8), ATTO_OK);                /* the refused one did not count */
    EQ(atto_turn_end(s, t, ATTO_OK), ATTO_OK);
    CHECK(atto_ask_kind(s, k) && strcmp(atto_ask_kind(s, k), "i64") == 0);
    int32_t outcome; uint32_t tl, pl;
    EQ(atto_ask_poll(s, k, &outcome, type, sizeof type, &tl, eight, 8, &pl), ATTO_OK);
    CHECK(atto_ask_kind(s, k) == NULL && atto_ask_kind(s, 0) == NULL && atto_ask_kind(NULL, k) == NULL);
    /* The same rule for a request that was sent, not asked. Put declares no answer. */
    EQ(atto_send(s, a, "Get", NULL, 0), ATTO_OK);
    CHECK(open_turn(s, &t, type) == ATTO_TURN_MESSAGE);
    EQ(atto_turn_reply(s, t, "Other", eight, 8), ATTO_E_PROTOCOL);
    EQ(atto_turn_reply(s, t, "Gone", NULL, 0), ATTO_OK);
    EQ(atto_turn_end(s, t, ATTO_OK), ATTO_OK);
    send_i64(s, a, "Put", 1);
    CHECK(open_turn(s, &t, type) == ATTO_TURN_MESSAGE);
    EQ(atto_turn_reply(s, t, "Other", eight, 8), ATTO_OK);
    EQ(atto_turn_end(s, t, ATTO_OK), ATTO_OK);
    atto_system_destroy(s);
}

/* A request whose answers changed is old mail: the protocol that was asked answers it. */
static void test_changed_answers_are_old_mail(void) {
    static const char *const none[] = {NULL}, *const value[] = {"Get", "Value", NULL}, *const gone[] = {"Get", "Gone", NULL},
        *const both[] = {"Get", "Value", "Get", "Gone", NULL}, *const swapped[] = {"Get", "Gone", "Get", "Value", NULL},
        *const put[] = {"Get", "Value", "Put", "Value", NULL};
    static const struct { const char *const *was, *const *is; const char *kind; int old; } cases[] = {
        {value, value, "i64", 0}, {both, swapped, "i64", 0}, {value, put, "i64", 0}, {none, none, "i64", 0},
        {value, value, "f64", 1}, {value, gone, "i64", 1}, {value, both, "i64", 1}, {both, value, "i64", 1},
        {none, value, "i64", 1}, {value, none, "i64", 1}, {none, none, "f64", 0},   /* undeclared: nobody can tell */
    };
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) for (int staged = 0; staged < 2; staged++) {
        atto_system *s = new_sys(1 << 20);
        atto_actor_id a = spawn_one(s, answering("i64", cases[c].was, 1));
        atto_actor_id from = spawn_one(s, one_entry("Go", "unit", "Get", "unit", 1));
        atto_turn_id t, sending = 0; atto_ask_id k = 0, refused; char type[16];
        if (staged) {
            EQ(atto_send(s, from, "Go", NULL, 0), ATTO_OK);
            EQ(atto_next_turn(s, &sending), ATTO_OK);
            EQ(atto_turn_send(s, sending, a, "Get", NULL, 0), ATTO_OK);
        } else {
            EQ(atto_ask(s, a, "Get", NULL, 0, &k), ATTO_OK);
        }
        atto_protocol *v2 = answering(cases[c].kind, cases[c].is, 2);
        EQ(atto_actor_upgrade(s, a, v2), ATTO_OK);
        atto_protocol_destroy(v2);
        EQ(atto_ask(s, a, "Get", NULL, 0, &refused), cases[c].old ? ATTO_E_PROTOCOL : ATTO_OK);
        if (staged) {
            if (cases[c].old) EQ(atto_next_turn(s, &t), ATTO_IDLE);       /* the mail is not there yet */
            EQ(atto_turn_end(s, sending, ATTO_OK), ATTO_OK);
        }
        if (cases[c].old) {
            CHECK(open_turn(s, &t, type) == ATTO_TURN_MESSAGE && strcmp(type, "Get") == 0);
            uint8_t v[8]; atto_encode_i64(5, v);
            if (!staged) EQ(atto_turn_reply(s, t, "Value", v, 8), ATTO_OK);
            EQ(atto_turn_end(s, t, ATTO_OK), ATTO_OK);
        }
        CHECK(open_turn(s, &t, type) == ATTO_TURN_MIGRATE);
        EQ(atto_turn_end(s, t, ATTO_OK), ATTO_OK);
        if (cases[c].old && !staged) {                                    /* polled after the switch */
            int32_t outcome; uint32_t tl, pl; uint8_t v[8];
            CHECK(atto_ask_kind(s, k) && strcmp(atto_ask_kind(s, k), "i64") == 0);
            EQ(atto_ask_poll(s, k, &outcome, type, sizeof type, &tl, v, 8, &pl), ATTO_OK);
            CHECK(outcome == ATTO_OK && atto_decode_i64(v) == 5);
        }
        atto_system_destroy(s);
    }
}

static void test_abi_json_and_scalars(void) {
    atto_system *s = new_sys(1 << 20);
    atto_actor_id c = spawn_counter(s, 4096);
    uint32_t len = 0;
    EQ(atto_actor_abi_json(s, c, NULL, 0, &len), ATTO_E_BUFFER);
    char *buf = (char *)malloc(len + 1);
    EQ(atto_actor_abi_json(s, c, buf, len + 1, &len), ATTO_OK);
    CHECK(strncmp(buf, "{\"format\":\"atto-actor-host-v1\",", 31) == 0);
    CHECK(strstr(buf, "attoabi") == NULL); /* that name belongs to the compilers' files */
    CHECK(strstr(buf, "\"profile\":\"language-host\"") != NULL);
    CHECK(strstr(buf, "\"substrate\":\"native\"") != NULL);
    CHECK(strstr(buf, "\"max_heap_bytes\":\"4096\"") != NULL);
    CHECK(strstr(buf, "\"receives\":{\"Inc\":\"i64\",\"Get\":\"unit\",\"Boom\":\"unit\"}") != NULL);
    CHECK(strstr(buf, "{\"name\":\"count\",\"kind\":\"i64\",\"offset\":\"0\"}") != NULL);
    free(buf);

    uint8_t b[8];
    atto_encode_f64(-0.0, b);
    CHECK(b[7] == 0x80 && signbit(atto_decode_f64(b)));
    atto_encode_f64(INFINITY, b);
    CHECK(isinf(atto_decode_f64(b)));
    uint64_t weird_nan = 0x7ff0000000000123ull; double d; memcpy(&d, &weird_nan, 8);
    atto_encode_f64(d, b);
    CHECK(b[7] == 0x7f && b[6] == 0xf8 && b[0] == 0);
    atto_encode_i64(INT64_MIN, b);
    CHECK(atto_decode_i64(b) == INT64_MIN && b[7] == 0x80 && b[0] == 0);

    /* Buffer protocol: too-small buffers consume nothing. */
    atto_send(s, c, "Get", NULL, 0);
    run_all(s);
    char small[2]; uint32_t tl, plen;
    EQ(atto_host_recv(s, NULL, small, sizeof small, &tl, NULL, 0, &plen), ATTO_E_BUFFER);
    CHECK(tl == 5 && plen == 8);
    tl = plen = 0;
    EQ(atto_host_recv(s, NULL, NULL, 0, &tl, NULL, 0, &plen), ATTO_E_BUFFER);  /* length query */
    CHECK(tl == 5 && plen == 8);
    CHECK(host_value(s, NULL) == 0);                                      /* still queued */
    CHECK(strcmp(atto_status_name(ATTO_E_TICKET), "ATTO_E_TICKET") == 0);
    atto_system_destroy(s);
}

/* Concurrent pumps never give one actor two turns at once. */
typedef struct { atto_system *s; int turns; } pump_arg;
static void *pump(void *p) {
    pump_arg *a = (pump_arg *)p;
    atto_turn_id t;
    for (int idle = 0; idle < 1000;) {
        if (atto_next_turn(a->s, &t) == ATTO_OK) { atto_turn_end(a->s, t, counter_turn(a->s, t)); a->turns++; idle = 0; }
        else idle++;
    }
    return NULL;
}

static void test_concurrent_pumps(void) {
    atto_system *s = new_sys(1 << 24);
    enum { ACTORS = 8, MSGS = 500, THREADS = 4 };
    atto_actor_id ids[ACTORS];
    for (int i = 0; i < ACTORS; i++) {
        atto_protocol *p = counter_proto();
        atto_actor_spawn(s, "c", "c", p, NULL, 0, 4096, MSGS + 1, &ids[i]);
        atto_protocol_destroy(p);
        for (int m = 0; m < MSGS; m++) send_i64(s, ids[i], "Inc", 1);
    }
    pthread_t th[THREADS]; pump_arg args[THREADS];
    for (int i = 0; i < THREADS; i++) { args[i].s = s; args[i].turns = 0; pthread_create(&th[i], NULL, pump, &args[i]); }
    int total = 0;
    for (int i = 0; i < THREADS; i++) { pthread_join(th[i], NULL); total += args[i].turns; }
    CHECK(total == ACTORS * MSGS);
    for (int i = 0; i < ACTORS; i++) atto_send(s, ids[i], "Get", NULL, 0);
    run_all(s);
    int ok = 0;
    for (int i = 0; i < ACTORS; i++) if (host_value(s, NULL) == MSGS) ok++;
    CHECK(ok == ACTORS);  /* no lost updates => no overlapping turns */
    atto_system_destroy(s);
}

/* ---- merged from PR #1: structured values, lifecycle hooks, request/reply ---- */

/* Tiny encoder for tests (bindings each have an idiomatic one). */
typedef struct { uint8_t b[512]; uint32_t n; } vbuf;
static void vb_u8(vbuf *v, uint8_t x) { v->b[v->n++] = x; }
static void vb_u32(vbuf *v, uint32_t x) { for (int i = 0; i < 4; i++) vb_u8(v, (uint8_t)(x >> (8 * i))); }
static void vb_raw(vbuf *v, const void *p, uint32_t n) { memcpy(v->b + v->n, p, n); v->n += n; }
static void vb_str(vbuf *v, const char *s) { vb_u8(v, ATTO_VALUE_STR); vb_u32(v, (uint32_t)strlen(s)); vb_raw(v, s, (uint32_t)strlen(s)); }
static void vb_i64(vbuf *v, int64_t x) { uint8_t e[8]; atto_encode_i64(x, e); vb_u8(v, ATTO_VALUE_I64); vb_raw(v, e, 8); }
static void vb_key(vbuf *v, const char *k) { vb_u32(v, (uint32_t)strlen(k)); vb_raw(v, k, (uint32_t)strlen(k)); }

static void test_value_codec(void) {
    vbuf v = {{0}, 0};
    /* {"a": [1, "x", nil, true], "b": {"c": actor 7}} */
    vb_u8(&v, ATTO_VALUE_MAP); vb_u32(&v, 2);
    vb_key(&v, "a"); vb_u8(&v, ATTO_VALUE_LIST); vb_u32(&v, 4);
    vb_i64(&v, 1); vb_str(&v, "x"); vb_u8(&v, ATTO_VALUE_NIL); vb_u8(&v, ATTO_VALUE_BOOL); vb_u8(&v, 1);
    vb_key(&v, "b"); vb_u8(&v, ATTO_VALUE_MAP); vb_u32(&v, 1);
    vb_key(&v, "c"); vb_u8(&v, ATTO_VALUE_ACTOR); vb_raw(&v, "\x07\0\0\0\0\0\0\0", 8);
    EQ(atto_value_validate(v.b, v.n), ATTO_OK);
    EQ(atto_value_validate(v.b, v.n - 1), ATTO_E_PAYLOAD);              /* truncated */
    uint8_t trailing[600]; memcpy(trailing, v.b, v.n); trailing[v.n] = 0;
    EQ(atto_value_validate(trailing, v.n + 1), ATTO_E_PAYLOAD);         /* trailing bytes */
    EQ(atto_value_validate(NULL, 0), ATTO_E_PAYLOAD);
    EQ(atto_value_validate((const uint8_t *)"\x09", 1), ATTO_E_PAYLOAD); /* unknown tag */
    EQ(atto_value_validate((const uint8_t *)"\x01\x02", 2), ATTO_E_PAYLOAD); /* bool 2 */

    vbuf u = {{0}, 0};  /* unsorted keys */
    vb_u8(&u, ATTO_VALUE_MAP); vb_u32(&u, 2);
    vb_key(&u, "b"); vb_u8(&u, ATTO_VALUE_NIL); vb_key(&u, "a"); vb_u8(&u, ATTO_VALUE_NIL);
    EQ(atto_value_validate(u.b, u.n), ATTO_E_PAYLOAD);
    vbuf d = {{0}, 0};  /* duplicate keys */
    vb_u8(&d, ATTO_VALUE_MAP); vb_u32(&d, 2);
    vb_key(&d, "a"); vb_u8(&d, ATTO_VALUE_NIL); vb_key(&d, "a"); vb_u8(&d, ATTO_VALUE_NIL);
    EQ(atto_value_validate(d.b, d.n), ATTO_E_PAYLOAD);
    vbuf pfx = {{0}, 0}; /* "a" < "ab": prefix sorts first */
    vb_u8(&pfx, ATTO_VALUE_MAP); vb_u32(&pfx, 2);
    vb_key(&pfx, "a"); vb_u8(&pfx, ATTO_VALUE_NIL); vb_key(&pfx, "ab"); vb_u8(&pfx, ATTO_VALUE_NIL);
    EQ(atto_value_validate(pfx.b, pfx.n), ATTO_OK);
    vbuf bad = {{0}, 0}; /* invalid UTF-8 inside a nested string */
    vb_u8(&bad, ATTO_VALUE_LIST); vb_u32(&bad, 1); vb_u8(&bad, ATTO_VALUE_STR); vb_u32(&bad, 1); vb_u8(&bad, 0xFF);
    EQ(atto_value_validate(bad.b, bad.n), ATTO_E_PAYLOAD);
    vbuf big = {{0}, 0}; /* a list claiming 2^32-1 items in 5 bytes */
    vb_u8(&big, ATTO_VALUE_LIST); vb_u32(&big, UINT32_MAX);
    EQ(atto_value_validate(big.b, big.n), ATTO_E_PAYLOAD);
    vbuf deep = {{0}, 0}; /* depth 65 */
    for (int i = 0; i <= ATTO_VALUE_MAX_DEPTH; i++) { vb_u8(&deep, ATTO_VALUE_LIST); vb_u32(&deep, 1); }
    vb_u8(&deep, ATTO_VALUE_NIL);
    EQ(atto_value_validate(deep.b, deep.n), ATTO_E_PAYLOAD);
    vbuf ok64 = {{0}, 0}; /* depth 64 is fine */
    for (int i = 0; i < ATTO_VALUE_MAX_DEPTH; i++) { vb_u8(&ok64, ATTO_VALUE_LIST); vb_u32(&ok64, 1); }
    vb_u8(&ok64, ATTO_VALUE_NIL);
    EQ(atto_value_validate(ok64.b, ok64.n), ATTO_OK);
}

/* PR #1's echo actor, over asks: reply {"echoed": msg}. */
static atto_actor_id spawn_echo(atto_system *s) {
    atto_protocol *p; atto_protocol_create(&p);
    atto_protocol_receives(p, "Echo", "value");
    atto_protocol_receives(p, "Ignore", "unit");
    atto_protocol_receives(p, "Crash", "unit");
    atto_protocol_sends(p, "Echoed", "value");
    atto_actor_id id = 0;
    EQ(atto_actor_spawn(s, "echo", "c", p, NULL, 0, 4096, 0, &id), ATTO_OK);
    atto_protocol_destroy(p);
    return id;
}

static atto_status echo_turn(atto_system *s, atto_turn_id t) {
    char type[16]; uint8_t pl[512]; uint32_t tl, plen;
    if (atto_turn_message(s, t, type, sizeof type, &tl, pl, sizeof pl, &plen) != ATTO_OK) return ATTO_E_GUEST_FAULT;
    if (strcmp(type, "Crash") == 0) return ATTO_E_GUEST_FAULT;
    if (strcmp(type, "Echo") != 0) return ATTO_OK;           /* Ignore: no reply */
    vbuf r = {{0}, 0};
    vb_u8(&r, ATTO_VALUE_MAP); vb_u32(&r, 1); vb_key(&r, "echoed"); vb_raw(&r, pl, plen);
    if (atto_turn_reply(s, t, "Echoed", r.b, r.n) != ATTO_OK) return ATTO_E_GUEST_FAULT;
    if (atto_turn_reply(s, t, "Echoed", r.b, r.n) != ATTO_E_STATE) return ATTO_E_GUEST_FAULT; /* at most once */
    return ATTO_OK;
}

static void test_asks(void) {
    atto_system *s = new_sys(1 << 20);
    atto_actor_id e = spawn_echo(s);
    vbuf msg = {{0}, 0}; vb_str(&msg, "hello from c");
    atto_ask_id k1, k2, k3, k4;
    EQ(atto_ask(s, e, "Echo", msg.b, msg.n, &k1), ATTO_OK);
    EQ(atto_ask(s, e, "Ignore", NULL, 0, &k2), ATTO_OK);
    int32_t outcome = 99; char type[16]; uint8_t pl[512]; uint32_t tl, plen;
    EQ(atto_ask_poll(s, k1, &outcome, type, sizeof type, &tl, pl, sizeof pl, &plen), ATTO_IDLE);
    atto_turn_id t;
    while (atto_next_turn(s, &t) == ATTO_OK) atto_turn_end(s, t, echo_turn(s, t));
    EQ(atto_ask_poll(s, k1, &outcome, NULL, 0, &tl, NULL, 0, &plen), ATTO_E_BUFFER);   /* length query keeps it */
    EQ(atto_ask_poll(s, k1, &outcome, type, sizeof type, &tl, pl, sizeof pl, &plen), ATTO_OK);
    CHECK(outcome == ATTO_OK && strcmp(type, "Echoed") == 0);
    vbuf want = {{0}, 0}; vb_u8(&want, ATTO_VALUE_MAP); vb_u32(&want, 1); vb_key(&want, "echoed"); vb_raw(&want, msg.b, msg.n);
    CHECK(plen == want.n && memcmp(pl, want.b, want.n) == 0);
    EQ(atto_ask_poll(s, k1, &outcome, type, sizeof type, &tl, pl, sizeof pl, &plen), ATTO_E_TICKET);  /* consumed */
    EQ(atto_ask_poll(s, k2, &outcome, type, sizeof type, &tl, pl, sizeof pl, &plen), ATTO_OK);
    CHECK(outcome == ATTO_E_NO_REPLY && plen == 0);
    EQ(atto_host_recv(s, NULL, NULL, 0, NULL, NULL, 0, NULL), ATTO_IDLE);     /* replies never hit the outbox */

    /* Not an ask: turn_reply is a plain send to the sender (host outbox). */
    EQ(atto_send(s, e, "Echo", msg.b, msg.n), ATTO_OK);
    while (atto_next_turn(s, &t) == ATTO_OK) {
        char ty[16]; uint8_t p2[512]; uint32_t a, b;
        atto_turn_message(s, t, ty, sizeof ty, &a, p2, sizeof p2, &b);
        vbuf r = {{0}, 0}; vb_u8(&r, ATTO_VALUE_MAP); vb_u32(&r, 1); vb_key(&r, "echoed"); vb_raw(&r, p2, b);
        EQ(atto_turn_reply(s, t, "Echoed", r.b, r.n), ATTO_OK);
        atto_turn_end(s, t, ATTO_OK);
    }
    EQ(atto_host_recv(s, NULL, type, sizeof type, &tl, pl, sizeof pl, &plen), ATTO_OK);

    /* Fault settles with the fault; queued asks behind it settle STALE. Cancelled asks vanish. */
    EQ(atto_ask(s, e, "Crash", NULL, 0, &k3), ATTO_OK);
    EQ(atto_ask(s, e, "Echo", msg.b, msg.n, &k4), ATTO_OK);
    atto_ask_id k5;
    EQ(atto_ask(s, e, "Echo", msg.b, msg.n, &k5), ATTO_OK);
    EQ(atto_ask_cancel(s, k5), ATTO_OK);
    while (atto_next_turn(s, &t) == ATTO_OK) atto_turn_end(s, t, echo_turn(s, t));
    EQ(atto_ask_poll(s, k3, &outcome, type, sizeof type, &tl, pl, sizeof pl, &plen), ATTO_OK);
    CHECK(outcome == ATTO_E_GUEST_FAULT);
    EQ(atto_ask_poll(s, k4, &outcome, type, sizeof type, &tl, pl, sizeof pl, &plen), ATTO_OK);
    CHECK(outcome == ATTO_E_STALE);
    EQ(atto_ask_poll(s, k5, &outcome, type, sizeof type, &tl, pl, sizeof pl, &plen), ATTO_E_TICKET);
    atto_ask_id k6;
    EQ(atto_ask(s, e, "Echo", msg.b, msg.n, &k6), ATTO_E_STATE);            /* actor failed */
    while (atto_next_control(s, NULL, NULL, NULL) == ATTO_OK) {}
    atto_system_destroy(s);
}

/* PR #1's on_spawn(init)/on_terminate, as START and STOP turns. */
static void test_lifecycle(void) {
    atto_system *s = new_sys(1 << 20);
    atto_protocol *p; atto_protocol_create(&p);
    atto_protocol_receives(p, "Inc", "i64");
    atto_protocol_sends(p, "Bye", "i64");
    atto_protocol_field(p, "count", "i64", 0);
    EQ(atto_protocol_on_start(p, "i64"), ATTO_OK);
    EQ(atto_protocol_on_stop(p), ATTO_OK);
    EQ(atto_protocol_on_start(p, "nope"), ATTO_E_INVALID_ARG);
    uint8_t init[8]; atto_encode_i64(100, init);
    atto_actor_id c, bad;
    EQ(atto_actor_spawn(s, "c", "c", p, init, 4, 4096, 0, &bad), ATTO_E_PAYLOAD);     /* init checked at spawn */
    uint64_t reserved; atto_system_stats(s, &reserved, NULL, NULL);
    CHECK(reserved == 0);                                                            /* nothing admitted */
    EQ(atto_actor_spawn(s, "c", "c", p, init, 8, 4096, 0, &c), ATTO_OK);
    char *json = (char *)malloc(1024); uint32_t jl;
    EQ(atto_actor_abi_json(s, c, json, 1024, &jl), ATTO_OK);
    CHECK(strstr(json, "\"lifecycle\":{\"start\":\"i64\",\"stop\":true}") != NULL);
    free(json);
    send_i64(s, c, "Inc", 5);                       /* queued before START ran: START still goes first */
    atto_turn_id t; int32_t kind; char type[16]; uint8_t pl[8]; uint32_t tl, plen;
    EQ(atto_next_turn(s, &t), ATTO_OK);
    atto_turn_info(s, t, NULL, NULL, &kind);
    atto_turn_message(s, t, type, sizeof type, &tl, pl, sizeof pl, &plen);
    CHECK(kind == ATTO_TURN_START && strcmp(type, "$start") == 0 && atto_decode_i64(pl) == 100);
    atto_heap_set_i64(s, t, 0, atto_decode_i64(pl));
    atto_turn_end(s, t, ATTO_OK);
    EQ(atto_next_turn(s, &t), ATTO_OK);
    atto_turn_info(s, t, NULL, NULL, &kind);
    CHECK(kind == ATTO_TURN_MESSAGE);
    int64_t count; atto_heap_get_i64(s, t, 0, &count);
    atto_heap_set_i64(s, t, 0, count + 5);
    EQ(atto_actor_stop(s, c), ATTO_OK);             /* mid-turn: STOP follows this turn */
    EQ(atto_actor_stop(s, c), ATTO_OK);             /* idempotent */
    atto_turn_end(s, t, ATTO_OK);
    int32_t st; atto_actor_state(s, c, &st);
    CHECK(st == ATTO_ACTOR_RUNNING);
    EQ(atto_next_turn(s, &t), ATTO_OK);
    atto_turn_info(s, t, NULL, NULL, &kind);
    CHECK(kind == ATTO_TURN_STOP);
    atto_ticket_id tk;
    EQ(atto_turn_ticket(s, t, &tk), ATTO_E_STATE);
    atto_heap_get_i64(s, t, 0, &count);
    uint8_t bye[8]; atto_encode_i64(count, bye);
    EQ(atto_turn_send(s, t, ATTO_HOST, "Bye", bye, 8), ATTO_OK);
    atto_turn_end(s, t, ATTO_OK);
    atto_actor_state(s, c, &st);
    CHECK(st == ATTO_ACTOR_STOPPED);
    EQ(atto_host_recv(s, NULL, type, sizeof type, &tl, pl, sizeof pl, &plen), ATTO_OK);
    CHECK(strcmp(type, "Bye") == 0 && atto_decode_i64(pl) == 105);   /* farewell committed */

    /* A START fault fails closed (PR #1: on_spawn != 0 rejects the actor). */
    atto_actor_id f;
    EQ(atto_actor_spawn(s, "f", "c", p, init, 8, 4096, 0, &f), ATTO_OK);
    EQ(atto_next_turn(s, &t), ATTO_OK);
    atto_turn_end(s, t, ATTO_E_GUEST_FAULT);
    atto_actor_state(s, f, &st);
    CHECK(st == ATTO_ACTOR_FAILED);
    /* Stopped before START ran: retired without any turn. */
    EQ(atto_actor_spawn(s, "g", "c", p, init, 8, 4096, 0, &f), ATTO_OK);
    EQ(atto_actor_stop(s, f), ATTO_OK);
    EQ(atto_next_turn(s, &t), ATTO_IDLE);
    /* init without on_start is rejected. */
    atto_protocol *q; atto_protocol_create(&q);
    EQ(atto_actor_spawn(s, "h", "c", q, init, 8, 4096, 0, &f), ATTO_E_INVALID_ARG);
    atto_protocol_destroy(q);
    atto_protocol_destroy(p);
    atto_system_destroy(s);
}

int main(void) {
    test_abi_negotiation();
    test_counter_roundtrip();
    test_heap_isolation();
    test_protocol_and_payload();
    test_admission_budget_scope();
    test_fault_isolation();
    test_stop();
    test_wake_tickets();
    test_hot_upgrade();
    test_upgrade_finishes_old_mail();
    test_upgrade_waits_for_staged_mail();
    test_upgrade_dropped_for_budget();
    test_upgrade_limit();
    test_upgrade_limit_is_seen_everywhere();
    test_reply_sees_the_upgrade_limit();
    test_upgrade_limits_of_several_actors();
    test_upgrade_refusal_looks_at_the_kind();
    test_upgrade_waits_for_every_sender();
    test_answers_are_declared();
    test_changed_answers_are_old_mail();
    test_abi_json_and_scalars();
    test_concurrent_pumps();
    test_value_codec();
    test_asks();
    test_lifecycle();
    printf("core: %d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
