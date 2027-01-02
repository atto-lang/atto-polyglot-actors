/*
 * Random steps on four actors, checked against a simple model after each step.
 *
 * Checked: messages run in order, on a protocol that reads them and has the
 * answers declared when they were sent; MIGRATE comes
 * neither before the last old message nor later than needed; every send returns
 * the right status; ATTO_IDLE never hides waiting mail; an upgrade that waits
 * longer than its limit is rolled back in time, once, and keeps all mail.
 *
 *   test_upgrade_random <first seed> <end seed>
 *
 * It brings its own clock (NOW_MS). The Makefile also builds it with REUSE_THRESHOLD=4, so that actor slots are
 * reused while mail for the old actor is still staged.
 */
#include "atto/actor.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { TYPES = 5, ACTORS = 4, STEPS = 400, QUEUE = 4096, STAGED = 64 };
enum { NONE, I64, F64, BYTES };   /* payload kinds, as in KIND */
static const char *const KIND[] = {"", "i64", "f64", "bytes"};

typedef struct { int recv[TYPES], answers[TYPES]; int fields, version; } proto_t;   /* answers: a bit per type */
typedef struct { int type, kind; long serial; int to; } mail_t;
typedef struct {
    atto_actor_id id;
    int alive, stopping, upgrading;
    uint64_t deadline;   /* of the waiting upgrade; 0 = none */
    int late;            /* its rollback has not been reported yet */
    proto_t now, next;
    mail_t queue[QUEUE]; int head, tail;
    atto_turn_id turn; int turn_kind;
    mail_t staged[STAGED]; int nstaged;
} model_t;

static model_t actors[ACTORS];
static atto_system *sys;
static unsigned seed;
static int step;
static unsigned long long rng;
static long ran, migrated, rolled_back, dropped, given_up;

static uint64_t clock_ms;
uint64_t test_now_ms(void);
uint64_t test_now_ms(void) { return clock_ms; }

#define FAIL(...) do { \
    printf("seed %u step %d: ", seed, step); printf(__VA_ARGS__); printf("\n"); exit(1); \
} while (0)

static int pick(unsigned n) {
    rng = rng * 6364136223846793005ull + 1442695040888963407ull;
    return (int)((unsigned)(rng >> 33) % n);
}

static int sent_kind(int type) { return 1 + type % 3; }   /* the kind actors declare when they send */
static const char *type_name(int type) { static char s[3] = "T0"; s[1] = (char)('0' + type); return s; }

static void random_proto(proto_t *p, int version, int fields) {
    for (int t = 0; t < TYPES; t++) {
        p->recv[t] = !pick(4) ? NONE : pick(3) ? sent_kind(t) : 1 + pick(3);
        p->answers[t] = p->recv[t] && !pick(3) ? 1 + pick(3) : 0;
    }
    p->version = version;
    p->fields = fields;
}

static atto_protocol *build(const proto_t *p) {
    atto_protocol *out;
    atto_protocol_create(&out);
    for (int t = 0; t < TYPES; t++) {
        if (p->recv[t]) atto_protocol_receives(out, type_name(t), KIND[p->recv[t]]);
        atto_protocol_sends(out, type_name(t), KIND[sent_kind(t)]);
    }
    for (int t = 0; t < TYPES; t++) for (int i = 0; i < TYPES; i++) {
        int answer = (i + p->version) % TYPES;   /* the order does not matter */
        char request[3]; strcpy(request, type_name(t));
        if (p->answers[t] >> answer & 1 && atto_protocol_answers(out, request, type_name(answer))) FAIL("answers");
    }
    atto_protocol_state(out, (uint32_t)p->version);
    for (int f = 0; f < p->fields; f++) {
        char name[3] = "f0"; name[1] = (char)('0' + f);
        atto_protocol_field(out, name, "i64", (uint32_t)(8 * f));
    }
    return out;
}

static void encode(int kind, long v, uint8_t out[8]) {
    if (kind == F64) atto_encode_f64((double)v, out); else atto_encode_i64(v, out);
}
static long decode(int kind, const uint8_t in[8]) {
    return kind == F64 ? (long)atto_decode_f64(in) : (long)atto_decode_i64(in);
}

static int is_old(const model_t *to, const mail_t *m) {
    return to->next.recv[m->type] != m->kind || to->next.answers[m->type] != to->now.answers[m->type];
}

/* Is there mail for actor i that only its current protocol reads? */
static int old_queued(int i) {
    for (int q = actors[i].head; q < actors[i].tail; q++) if (is_old(&actors[i], &actors[i].queue[q])) return 1;
    return 0;
}
static int old_staged(int i) {
    for (int j = 0; j < ACTORS; j++)
        for (int q = 0; q < actors[j].nstaged; q++)
            if (actors[j].staged[q].to == i && is_old(&actors[i], &actors[j].staged[q])) return 1;
    return 0;
}

/* Mail staged for an actor that is gone must not reach the next one in its place. */
static void forget_mail_to(int i) {
    for (int j = 0; j < ACTORS; j++) {
        int kept = 0;
        for (int q = 0; q < actors[j].nstaged; q++)
            if (actors[j].staged[q].to != i) actors[j].staged[kept++] = actors[j].staged[q];
        actors[j].nstaged = kept;
    }
}
static void died(int i) { actors[i].alive = 0; actors[i].nstaged = 0; forget_mail_to(i); }

static atto_status expected(const model_t *a, int type, int kind) {
    int now = a->now.recv[type] != NONE && (kind == NONE || a->now.recv[type] == kind);
    int next = a->upgrading && a->next.recv[type] != NONE && (kind == NONE || a->next.recv[type] == kind);
    if (!now) return next ? ATTO_E_MAILBOX_FULL : ATTO_E_PROTOCOL;
    int same = a->next.recv[type] == a->now.recv[type] && a->next.answers[type] == a->now.answers[type];
    return a->upgrading && !same ? ATTO_E_PROTOCOL : ATTO_OK;
}

static void spawn(int i) {
    model_t *a = &actors[i];
    memset(a, 0, sizeof *a);
    random_proto(&a->now, 1, 1);
    atto_protocol *p = build(&a->now);
    /* Room for two tickets, so that some upgrades no longer fit when they start. */
    if (atto_actor_spawn(sys, "a", "c", p, NULL, 0, 8 + 2 * ATTO_TICKET_CHARGE_BYTES, 0, &a->id)) FAIL("spawn");
    atto_protocol_destroy(p);
    a->alive = 1;
}

static void host_send(int i, long serial) {
    model_t *a = &actors[i];
    if (a->tail - a->head >= 900) return;   /* stay below the mailbox capacity */
    int type = pick(TYPES), kind = a->now.recv[type];
    uint8_t b[8]; encode(kind, serial, b);
    atto_status got = atto_send(sys, a->id, type_name(type), b, 8);
    atto_status want = a->stopping ? ATTO_E_STATE : expected(a, type, NONE);
    if (got != want) FAIL("send returned %s, not %s", atto_status_name(got), atto_status_name(want));
    if (got == ATTO_OK) a->queue[a->tail++] = (mail_t){type, kind, serial, i};
}

static void actor_send(int i, long serial) {
    model_t *a = &actors[i];
    int j = pick(ACTORS), type = pick(TYPES), kind = sent_kind(type);
    if (!a->turn || a->turn_kind != ATTO_TURN_MESSAGE || a->nstaged >= STAGED - 4 || !actors[j].alive) return;
    uint8_t b[8]; encode(kind, serial, b);
    atto_status got = atto_turn_send(sys, a->turn, actors[j].id, type_name(type), b, 8);
    atto_status want = expected(&actors[j], type, kind);
    if (got != want) FAIL("turn_send returned %s, not %s", atto_status_name(got), atto_status_name(want));
    if (got == ATTO_OK) a->staged[a->nstaged++] = (mail_t){type, kind, serial, j};
}

static void upgrade(int i) {
    model_t *a = &actors[i];
    if (a->upgrading) return;
    random_proto(&a->next, a->now.version + 1, 1 + pick(4) / 2);
    atto_protocol *p = build(&a->next);
    atto_status st = atto_actor_upgrade(sys, a->id, p);
    atto_protocol_destroy(p);
    if (st) FAIL("upgrade returned %s", atto_status_name(st));
    a->upgrading = 1;
    a->deadline = 0;
}

static void give_up(model_t *a) { a->upgrading = 0; a->deadline = 0; a->late = 1; given_up++; }
static int migrating(const model_t *a) { return a->turn && a->turn_kind == ATTO_TURN_MIGRATE; }

static void limit(int i) {
    model_t *a = &actors[i];
    int wait = pick(4) ? 1 + pick(60) : -pick(2);
    atto_status got = atto_actor_upgrade_limit(sys, a->id, wait);
    atto_status want = a->upgrading && !migrating(a) ? ATTO_OK : ATTO_E_STATE;
    if (got != want) FAIL("upgrade_limit returned %s, not %s", atto_status_name(got), atto_status_name(want));
    if (got) return;
    if (wait <= 0) give_up(a); else a->deadline = clock_ms + (uint64_t)wait;
}

static void pass_time(void) {
    clock_ms += (uint64_t)(pick(4) ? pick(3) : pick(40));
    for (int i = 0; i < ACTORS; i++)
        if (actors[i].alive && actors[i].deadline && actors[i].deadline <= clock_ms) give_up(&actors[i]);
}

static void read_notices(void) {
    atto_actor_id who; int32_t kind, detail;
    while (atto_next_control(sys, &who, &kind, &detail) == ATTO_OK) {
        if (kind != ATTO_CONTROL_ROLLED_BACK) continue;
        for (int i = 0; i < ACTORS; i++) if (actors[i].alive && actors[i].id == who) {
            if (detail == ATTO_E_TIMEOUT) {
                if (!actors[i].late) FAIL("the upgrade was given up too early or twice");
                actors[i].late = 0;
            } else if (detail == ATTO_E_BUDGET) {
                if (old_queued(i) || old_staged(i)) FAIL("the upgrade was dropped before the old mail was done");
                actors[i].upgrading = 0;
                actors[i].deadline = 0;
                dropped++;
            }
        }
    }
    for (int i = 0; i < ACTORS; i++) if (actors[i].alive && actors[i].late) FAIL("the upgrade still waits after its limit");
}

static void stop(int i) {
    model_t *a = &actors[i];
    if (pick(12) || a->stopping) return;
    atto_actor_stop(sys, a->id);
    if (a->turn) a->stopping = 1; else died(i);
}

static void next_turn(void) {
    atto_turn_id t; atto_actor_id who; int32_t kind;
    atto_status st = atto_next_turn(sys, &t);
    read_notices();
    if (st == ATTO_IDLE) {
        for (int i = 0; i < ACTORS; i++) {
            const model_t *a = &actors[i];
            if (!a->alive || a->turn) continue;
            if (a->head < a->tail) FAIL("idle with mail waiting");
            if (a->upgrading && !old_staged(i)) FAIL("idle although MIGRATE is due");
        }
        return;
    }
    if (st) FAIL("next_turn returned %s", atto_status_name(st));
    atto_turn_info(sys, t, &who, NULL, &kind);
    int i = 0;
    while (i < ACTORS && !(actors[i].alive && actors[i].id == who)) i++;
    if (i == ACTORS) FAIL("a turn for an unknown actor");
    model_t *a = &actors[i];
    if (a->turn) FAIL("two turns at once for one actor");
    a->turn = t;
    a->turn_kind = kind;
    int old = a->upgrading && (old_queued(i) || old_staged(i));
    if (kind == ATTO_TURN_MIGRATE) {
        if (!a->upgrading) FAIL("MIGRATE without an upgrade");
        if (old) FAIL("MIGRATE before the old mail was done");
        a->deadline = 0;
        migrated++;
        return;
    }
    if (a->upgrading && !old) FAIL("MIGRATE is late");
    if (a->head == a->tail) FAIL("a message nobody sent");
    mail_t m = a->queue[a->head++];
    char type[8]; uint8_t b[8]; uint32_t tl, pl;
    if (atto_turn_message(sys, t, type, sizeof type, &tl, b, sizeof b, &pl)) FAIL("turn_message");
    if (strcmp(type, type_name(m.type)) || decode(m.kind, b) != m.serial) FAIL("out of order");
    if (a->now.recv[m.type] != m.kind) FAIL("on a protocol that cannot read it");
    ran++;
}

static void end_turn(int i) {
    model_t *a = &actors[i];
    if (!a->turn) return;
    int ok = pick(a->turn_kind == ATTO_TURN_MIGRATE ? 2 : 15) != 0;
    if (atto_turn_end(sys, a->turn, ok ? ATTO_OK : ATTO_E_GUEST_FAULT)) FAIL("turn_end");
    a->turn = 0;
    if (a->turn_kind == ATTO_TURN_MIGRATE) {
        if (ok) a->now = a->next; else rolled_back++;
        a->upgrading = 0;
    } else if (!ok) {
        died(i);
        return;
    } else {
        for (int q = 0; q < a->nstaged; q++) {
            model_t *to = &actors[a->staged[q].to];
            if (!to->stopping) to->queue[to->tail++] = a->staged[q];
        }
        a->nstaged = 0;
    }
    if (a->stopping) died(i);
}

int main(int argc, char **argv) {
    unsigned first = argc > 2 ? (unsigned)atoi(argv[1]) : 0, end = argc > 2 ? (unsigned)atoi(argv[2]) : 500;
    for (seed = first; seed < end; seed++) {
        rng = seed * 7919ull + 1;
        memset(actors, 0, sizeof actors);
        clock_ms = 1;
        if (atto_system_create(ATTO_ABI_MAJOR, "random", 1ull << 30, &sys)) return 1;
        for (step = 0; step < STEPS; step++) {
            int i = pick(ACTORS);
            if (!actors[i].alive) { spawn(i); continue; }
            pass_time();
            int what = pick(13);
            /* An actor that ends takes its notice along. Else let the step itself find out. */
            if (what == 5 || what > 10 || pick(2)) read_notices();
            switch (what) {
            case 0: case 1: case 2: case 3: host_send(i, step + 1); break;
            case 4: upgrade(i); break;
            case 5: stop(i); break;
            case 6: actor_send(i, step + 1); break;
            case 7: { atto_ticket_id k; if (actors[i].turn && actors[i].turn_kind == ATTO_TURN_MESSAGE) atto_turn_ticket(sys, actors[i].turn, &k); break; }
            case 8: case 9: next_turn(); break;
            case 10: limit(i); break;
            default: end_turn(i);
            }
            read_notices();
        }
        atto_system_destroy(sys);
    }
    printf("random upgrades: ok (%ld messages, %ld migrations, %ld failed, %ld dropped, %ld given up)\n",
           ran, migrated, rolled_back, dropped, given_up);
    return !(ran && migrated && rolled_back && dropped && given_up);   /* a run that reached nothing proves nothing */
}
