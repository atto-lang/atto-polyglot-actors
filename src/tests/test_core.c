/* Conformance tests for the native core (atto/actor.h).
 * Section references are to atto-spec/language/actor-language-host-abi-v1.md
 * and ffi-boundary-v1.md. */
#include "atto/actor.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    EQ(atto_actor_spawn(s, "counter", "c", p, heap, 0, &id), ATTO_OK);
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
    EQ(atto_actor_spawn(s, "flags", "c", p, 64, 0, &f), ATTO_OK);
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
    EQ(atto_actor_spawn(s, "a", "c", p, 8000, 0, &a), ATTO_OK);
    EQ(atto_actor_spawn(s, "b", "c", p, 8000, 0, &b), ATTO_E_ADMISSION);
    uint64_t reserved; uint32_t live;
    atto_system_stats(s, &reserved, NULL, &live);
    CHECK(reserved == 8000 && live == 1);
    EQ(atto_actor_spawn(s, "big", "c", p, (uint64_t)UINT32_MAX + 1, 0, &b), ATTO_E_INVALID_ARG);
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

/* §6.5 / chapter 27 §3: drain, migrate declared state, reject unconvertible mail, roll back on failure. */
static void test_hot_upgrade(void) {
    atto_system *s = new_sys(1 << 20);
    atto_actor_id c = spawn_counter(s, 4096);
    send_i64(s, c, "Inc", 21);
    run_all(s);

    /* v2: count becomes f64 "total" at offset 8; Inc now takes f64, so queued i64 Inc is unconvertible. */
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
    send_i64(s, c, "Inc", 1);                                             /* queued behind the upgrade */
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
    run_all(s);                                                           /* the queued v1 Inc(1) */
    atto_send(s, c, "Get", NULL, 0);
    run_all(s);
    CHECK(host_value(s, NULL) == 22);                                     /* 999 was rolled back */

    /* Second attempt commits. */
    EQ(atto_actor_upgrade(s, c, v2), ATTO_OK);
    send_i64(s, c, "Inc", 1);                                             /* i64 Inc: dead-lettered by v2 */
    EQ(atto_next_turn(s, &t), ATTO_OK);
    uint32_t used; atto_heap_usage(s, t, &used, NULL);
    CHECK(used == 16);                                                    /* new declared field committed */
    int64_t count; atto_heap_get_i64(s, t, 0, &count);
    EQ(atto_heap_set_f64(s, t, 8, (double)count), ATTO_OK);
    EQ(atto_turn_end(s, t, ATTO_OK), ATTO_OK);
    EQ(atto_next_turn(s, &t), ATTO_IDLE);                                 /* old Inc did not run */
    uint8_t f[8]; atto_encode_f64(0.5, f);
    EQ(atto_send(s, c, "Inc", f, 8), ATTO_OK);
    atto_actor_id who; int32_t detail; int upgraded = 0, rolled = 0, dead = 0;
    while (atto_next_control(s, &who, &kind, &detail) == ATTO_OK) {
        if (kind == ATTO_CONTROL_UPGRADED && detail == 2) upgraded++;
        if (kind == ATTO_CONTROL_ROLLED_BACK && detail == ATTO_E_GUEST_FAULT) rolled++;
        if (kind == ATTO_CONTROL_DEAD_LETTER && detail == ATTO_E_PROTOCOL) dead++;
    }
    CHECK(upgraded == 1 && rolled == 1 && dead == 1);
    atto_protocol_destroy(v2);
    atto_system_destroy(s);
}

static void test_abi_json_and_scalars(void) {
    atto_system *s = new_sys(1 << 20);
    atto_actor_id c = spawn_counter(s, 4096);
    uint32_t len = 0;
    EQ(atto_actor_abi_json(s, c, NULL, 0, &len), ATTO_E_BUFFER);
    char *buf = (char *)malloc(len + 1);
    EQ(atto_actor_abi_json(s, c, buf, len + 1, &len), ATTO_OK);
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
        atto_actor_spawn(s, "c", "c", p, 4096, MSGS + 1, &ids[i]);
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
    test_abi_json_and_scalars();
    test_concurrent_pumps();
    printf("core: %d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
