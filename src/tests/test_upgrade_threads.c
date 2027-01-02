/*
 * Four threads run turns while two others send, upgrade, limit or give up
 * upgrades, stop and respawn the actors. Every accepted message must run once or be reported as a dead letter,
 * and it must never run on a protocol that cannot read it.
 *
 *   test_upgrade_threads <seconds>
 *
 * Odd versions read Odd, even versions read Even, and all read Both.
 */
#define _POSIX_C_SOURCE 200809L   /* nanosleep */
#include "atto/actor.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

enum { ACTORS = 12, PUMPS = 4, HOSTS = 2, VERSIONS = 64 };
static const char *const TYPES[] = {"Both", "Odd", "Even"};

static atto_system *sys;
static atomic_ullong ids[ACTORS];
static atomic_long accepted, ran, migrations, refused, wrong, limited;
static atomic_int done;

/* A small generator per thread; rand_r is not in C11. */
static unsigned pick(unsigned *state, unsigned n) {
    *state = *state * 1103515245u + 12345u;
    return (*state >> 16) % n;
}

static void nap(long ns) { struct timespec t = {0, ns}; nanosleep(&t, NULL); }

static atto_protocol *version(int v) {
    atto_protocol *p;
    atto_protocol_create(&p);
    atto_protocol_receives(p, "Both", "i64");
    atto_protocol_receives(p, v % 2 ? "Odd" : "Even", "i64");
    for (int i = 0; i < 3; i++) atto_protocol_sends(p, TYPES[i], "i64");
    atto_protocol_state(p, (uint32_t)v);
    atto_protocol_field(p, "version", "i64", 0);
    return p;
}

static void spawn(int i) {
    atto_protocol *p = version(1);
    atto_actor_id id;
    if (atto_actor_spawn(sys, "a", "c", p, NULL, 0, 4096, 1000000, &id) == ATTO_OK) atomic_store(&ids[i], id);
    else atomic_fetch_add(&wrong, 1);
    atto_protocol_destroy(p);
}

static void run_turn(atto_turn_id t, unsigned *rng) {
    int32_t kind; int64_t upgrades = 0;
    atto_turn_info(sys, t, NULL, NULL, &kind);
    atto_heap_get_i64(sys, t, 0, &upgrades);
    if (kind == ATTO_TURN_MIGRATE) {
        int ok = pick(rng, 4) != 0;
        if (ok) atto_heap_set_i64(sys, t, 0, upgrades + 1);
        atto_turn_end(sys, t, ok ? ATTO_OK : ATTO_E_GUEST_FAULT);
        atomic_fetch_add(&migrations, 1);
        return;
    }
    char type[8]; uint8_t b[8]; uint32_t tl, pl;
    atto_turn_message(sys, t, type, sizeof type, &tl, b, sizeof b, &pl);
    /* Versions go up by one, so the number of upgrades tells which one runs. */
    int odd = upgrades % 2 == 0;
    if ((type[0] == 'O' && !odd) || (type[0] == 'E' && odd)) atomic_fetch_add(&wrong, 1);
    atomic_fetch_add(&ran, 1);
    int fails = pick(rng, 400) == 0, sent = 0;
    if (!atomic_load(&done))
        for (unsigned n = pick(rng, 4); n > 0; n--) {
            atto_actor_id to = atomic_load(&ids[pick(rng, ACTORS)]);
            if (atto_turn_send(sys, t, to, TYPES[pick(rng, 3)], b, 8) == ATTO_OK) sent++;
            else atomic_fetch_add(&refused, 1);
        }
    if (pick(rng, 8) == 0) nap(20000);
    if (!fails) atomic_fetch_add(&accepted, sent);   /* a failed turn sends nothing */
    atto_turn_end(sys, t, fails ? ATTO_E_GUEST_FAULT : ATTO_OK);
}

static void *pump(void *arg) {
    unsigned rng = (unsigned)(uintptr_t)arg + 1;
    atto_turn_id t;
    while (!atomic_load(&done)) if (atto_next_turn(sys, &t) == ATTO_OK) run_turn(t, &rng);
    return NULL;
}

static void *host(void *arg) {
    unsigned rng = (unsigned)(uintptr_t)arg + 100;
    uint8_t b[8] = {0};
    atto_protocol *versions[VERSIONS];
    for (int v = 2; v < VERSIONS; v++) versions[v] = version(v);
    while (!atomic_load(&done)) {
        atto_actor_id a = atomic_load(&ids[pick(&rng, ACTORS)]);
        if (atto_send(sys, a, TYPES[pick(&rng, 3)], b, 8) == ATTO_OK) atomic_fetch_add(&accepted, 1);
        if (pick(&rng, 3) == 0)   /* the first version that is not too old is the next one */
            for (int v = 2; v < VERSIONS && atto_actor_upgrade(sys, a, versions[v]) == ATTO_E_INVALID_ARG; v++) {}
        if (pick(&rng, 3) == 0 && atto_actor_upgrade_limit(sys, a, pick(&rng, 3)) == ATTO_OK) atomic_fetch_add(&limited, 1);
        if (pick(&rng, 500) == 0) atto_actor_stop(sys, a);
        if (arg == 0)   /* one thread replaces the actors that stopped or failed */
            for (int i = 0; i < ACTORS; i++) {
                int32_t state;
                if (atto_actor_state(sys, atomic_load(&ids[i]), &state) != ATTO_OK || state != ATTO_ACTOR_RUNNING) spawn(i);
            }
        nap(30000);
    }
    for (int v = 2; v < VERSIONS; v++) atto_protocol_destroy(versions[v]);
    return NULL;
}

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 2;
    if (atto_system_create(ATTO_ABI_MAJOR, "threads", 1ull << 40, &sys)) return 1;
    for (int i = 0; i < ACTORS; i++) spawn(i);
    pthread_t threads[PUMPS + HOSTS];
    for (int i = 0; i < PUMPS + HOSTS; i++)
        pthread_create(&threads[i], NULL, i < PUMPS ? pump : host, (void *)(uintptr_t)(i < PUMPS ? i : i - PUMPS));
    struct timespec t = {seconds, 0};
    nanosleep(&t, NULL);
    atomic_store(&done, 1);
    for (int i = 0; i < PUMPS + HOSTS; i++) pthread_join(threads[i], NULL);

    unsigned rng = 7;
    atto_turn_id turn;
    while (atto_next_turn(sys, &turn) == ATTO_OK) run_turn(turn, &rng);
    long dead = 0, dead_for_protocol = 0, given_up = 0;
    atto_actor_id who; int32_t kind, detail;
    while (atto_next_control(sys, &who, &kind, &detail) == ATTO_OK)
        if (kind == ATTO_CONTROL_DEAD_LETTER) { dead++; dead_for_protocol += detail == ATTO_E_PROTOCOL; }
        else if (kind == ATTO_CONTROL_ROLLED_BACK) given_up += detail == ATTO_E_TIMEOUT;
    atto_system_destroy(sys);
    int ok = accepted == ran + dead && !wrong && !dead_for_protocol && ran && migrations && refused && given_up && given_up <= limited;
    printf("threaded upgrades: %s (%ld accepted, %ld ran, %ld dead, %ld for the wrong protocol, %ld migrations, %ld given up, %ld refused, %ld wrong)\n",
           ok ? "ok" : "FAILED", (long)accepted, (long)ran, dead, dead_for_protocol, (long)migrations, given_up, (long)refused, (long)wrong);
    return !ok;
}
