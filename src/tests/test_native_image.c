/* Native images in an atto_system. argv[1] holds the images the Makefile built
 * from native_image_fixture.c. */
#include "atto/native_image.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ADDS_FIELD_SCHEMA "13884b6cfd702866" /* STATE_SEEN in the fixture */

static int failures, checks;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define EQ(got, want) do { long long g_ = (long long)(got), w_ = (long long)(want); checks++; if (g_ != w_) { failures++; \
    fprintf(stderr, "FAIL %s:%d: %s = %lld, want %lld\n", __FILE__, __LINE__, #got, g_, w_); } } while (0)

static const char *dir;
static const atto_native_options REPLIES = {.size = sizeof REPLIES, .message_type = "Add", .reply_type = "Total",
                                            .field_names = (const char *const[]){"total"}};

static atto_status try_load(const char *name, const uint8_t *digest, atto_native_image **out) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s.image", dir, name);
    return atto_native_image_load(path, digest, "Counter", out);
}
static atto_native_image *load(const char *name) {
    atto_native_image *image = NULL;
    atto_status st = try_load(name, NULL, &image);
    if (st != ATTO_OK) { fprintf(stderr, "cannot load %s: %s\n", name, atto_status_name(st)); exit(1); }
    return image;
}

typedef struct { atto_system *sys; atto_native_host *host; } world;
static world begin(void) {
    world w;
    EQ(atto_system_create(ATTO_ABI_MAJOR, "native", 1 << 24, &w.sys), ATTO_OK);
    EQ(atto_native_host_create(w.sys, &w.host), ATTO_OK);
    return w;
}
static void end(world w) { atto_native_host_destroy(w.host); atto_system_destroy(w.sys); }
static atto_actor_id spawn(world w, atto_native_image *image) {
    atto_actor_id id = 0;
    EQ(atto_native_spawn(w.host, image, "counter", &REPLIES, &id), ATTO_OK);
    return id;
}
static int pump(world w) {
    int n = 0;
    for (atto_turn_id t; atto_next_turn(w.sys, &t) == ATTO_OK; ++n) EQ(atto_native_run_turn(w.host, t), ATTO_OK);
    return n;
}
static atto_status post(world w, atto_actor_id id, int64_t value) {
    uint8_t b[8];
    atto_encode_i64(value, b);
    return atto_send(w.sys, id, "Add", b, 8);
}
/* Ask, run, and return the outcome. */
static int32_t ask(world w, atto_actor_id id, int64_t value, int64_t *reply) {
    uint8_t b[8], out[8];
    char type[16];
    atto_ask_id k;
    int32_t outcome = 1;
    atto_encode_i64(value, b);
    if (atto_ask(w.sys, id, "Add", b, 8, &k) != ATTO_OK) return ATTO_E_STATE;
    pump(w);
    EQ(atto_ask_poll(w.sys, k, &outcome, type, sizeof type, NULL, out, sizeof out, NULL), ATTO_OK);
    if (outcome == ATTO_OK) { CHECK(strcmp(type, "Total") == 0); *reply = atto_decode_i64(out); }
    return outcome;
}
static int64_t total(world w, atto_actor_id id, int64_t value) {
    int64_t reply = INT64_MIN;
    EQ(ask(w, id, value, &reply), ATTO_OK);
    return reply;
}
static int32_t state(world w, atto_actor_id id) {
    int32_t s = 0;
    EQ(atto_actor_state(w.sys, id, &s), ATTO_OK);
    return s;
}
static int controls(world w, int32_t want) {
    int n = 0;
    for (int32_t kind; atto_next_control(w.sys, NULL, &kind, NULL) == ATTO_OK;) n += kind == want;
    return n;
}

static void test_loading(void) {
    static const struct { const char *name; atto_status want; } refused[] = {
        {"missing", ATTO_E_INVALID_ARG}, {"bad_magic", ATTO_E_ABI_MISMATCH}, {"bad_version", ATTO_E_ABI_MISMATCH},
        {"bad_flags", ATTO_E_ABI_MISMATCH}, {"extra_slots", ATTO_E_ABI_MISMATCH}, {"bad_blocks", ATTO_E_ABI_MISMATCH},
        {"text_mail", ATTO_E_PROTOCOL}, {"unstubbed", ATTO_E_ABI_MISMATCH},
    };
    for (size_t i = 0; i < sizeof refused / sizeof *refused; ++i) {
        atto_native_image *image = NULL;
        atto_status st = try_load(refused[i].name, NULL, &image);
        if (st != refused[i].want) fprintf(stderr, "%s:\n", refused[i].name);
        EQ(st, refused[i].want);
        CHECK(!image);
    }
    atto_native_image *image = NULL;
    char path[1024];
    snprintf(path, sizeof path, "%s/v1.image", dir);
    EQ(atto_native_image_load(path, NULL, "Gauge", &image), ATTO_E_ABI_MISMATCH);
    EQ(atto_native_image_load(path, NULL, "../x", &image), ATTO_E_INVALID_ARG);

    /* The Makefile wrote the digest with the system's own tool. */
    uint8_t digest[32];
    snprintf(path, sizeof path, "%s/v1.sha256", dir);
    FILE *f = fopen(path, "r");
    CHECK(f != NULL);
    for (int i = 0; f && i < 32; ++i) { unsigned byte = 0; EQ(fscanf(f, "%2x", &byte), 1); digest[i] = (uint8_t)byte; }
    if (f) fclose(f);
    EQ(try_load("v1", digest, &image), ATTO_OK);
    atto_native_image_release(image);
    digest[31] ^= 1;
    image = NULL;
    EQ(try_load("v1", digest, &image), ATTO_E_INVALID_ARG);
    CHECK(!image);
}

/* The text a compiler writes for the adds_field image, built from its parts so
 * that each part can be damaged. */
static uint32_t manifest(char out[1024], const char *head, const char *protocol, const char *fields) {
    return (uint32_t)snprintf(out, 1024, "atto.actor.state-manifest.v1\n%s\nprotocol atto.actor.protocol.v1|Counter|%s\n"
        "control atto.actor.control.v1|parent=runtime-root|child=Counter|emits=ready,stopped,panic|accepts=init,stop"
        "|restart=new-incarnation\n%send\n", head, protocol, fields);
}

static void test_manifest(void) {
    const char *head = "actor Counter 0 " ADDS_FIELD_SCHEMA " 2", *protocol = "on_message(int)->void",
               *fields = "field total int mut const 0\nfield seen int mut const 5\n";
    char text[1024];
    atto_native_image *adds = load("adds_field");
    static const struct { const char *head, *protocol, *fields; } wrong[] = {
        {"actor Gauge 0 " ADDS_FIELD_SCHEMA " 2", NULL, NULL}, {"actor Counter 1 " ADDS_FIELD_SCHEMA " 2", NULL, NULL},
        {"actor Counter 0 0000000000000000 2", NULL, NULL}, {"actor Counter 0 " ADDS_FIELD_SCHEMA " 1", NULL, NULL},
        {NULL, "on_message(int)->int", NULL},
        {NULL, NULL, "field total int mut const 0\nfield saw int mut const 5\n"},
        {NULL, NULL, "field seen int mut const 5\nfield total int mut const 0\n"},
        {NULL, NULL, "field total int let const 0\nfield seen int mut const 5\n"},
        {NULL, NULL, "field total int mut const 0\nfield seen int mut const 6\n"},
        {NULL, NULL, "field total int mut const 0\nfield seen int mut computed\n"},
        {NULL, NULL, "field total int mut const 0\n"},
    };
    for (size_t i = 0; i < sizeof wrong / sizeof *wrong; ++i) {
        uint32_t n = manifest(text, wrong[i].head ? wrong[i].head : head, wrong[i].protocol ? wrong[i].protocol : protocol,
                              wrong[i].fields ? wrong[i].fields : fields);
        EQ(atto_native_image_describe(adds, text, n), ATTO_E_ABI_MISMATCH);
    }
    uint32_t n = manifest(text, head, protocol, fields), last_field = n - (uint32_t)strlen("end\n");
    for (uint32_t cut = 0; cut < last_field; ++cut) {      /* exact-size copies let ASan see an overread */
        char *part = malloc(cut ? cut : 1);
        memcpy(part, text, cut);
        EQ(atto_native_image_describe(adds, part, cut), ATTO_E_ABI_MISMATCH);
        free(part);
    }
    EQ(atto_native_image_describe(adds, text, n), ATTO_OK);
    EQ(atto_native_image_describe(adds, text, n), ATTO_E_INVALID_ARG);

    /* Names survive a migration into a described image. */
    world w = begin();
    atto_native_image *v1 = load("v1");
    atto_actor_id a = spawn(w, v1);
    char json[1024];
    EQ(total(w, a, 2), 2);
    EQ(atto_native_publish(w.host, a, adds), ATTO_OK);
    EQ(total(w, a, 0), 2006);
    EQ(atto_actor_abi_json(w.sys, a, json, sizeof json, &n), ATTO_OK);
    CHECK(strstr(json, "\"total\"") && strstr(json, "\"seen\"") && !strstr(json, "field_"));
    end(w);
    atto_native_image_release(v1);
    atto_native_image_release(adds);
}

static void test_messages_and_names(void) {
    world w = begin();
    atto_native_image *v1 = load("v1");
    atto_actor_id a = spawn(w, v1), b = spawn(w, v1);
    EQ(total(w, a, 5), 5);
    EQ(total(w, b, 100), 100);
    EQ(total(w, a, 2), 7);
    EQ(total(w, a, 0), 7);

    char json[1024];
    uint32_t n;
    EQ(atto_actor_abi_json(w.sys, a, json, sizeof json, &n), ATTO_OK);
    CHECK(strstr(json, "\"guest_language\":\"atto\"") && strstr(json, "\"Add\":\"i64\"") && strstr(json, "\"total\""));

    /* Wrong names are refused. Without names they are generated. */
    atto_native_options o = REPLIES;
    atto_actor_id c = 0;
    o.field_names = (const char *const[]){"count"};
    EQ(atto_native_spawn(w.host, v1, "c", &o, &c), ATTO_E_INVALID_ARG);
    /* Without a reply type nobody mistakes "sent nothing" for a zero. */
    EQ(atto_native_spawn(w.host, v1, "c", NULL, &c), ATTO_OK);
    EQ(atto_actor_abi_json(w.sys, c, json, sizeof json, &n), ATTO_OK);
    CHECK(strstr(json, "\"field_") != NULL);
    uint8_t bytes[8] = {1};
    atto_ask_id k;
    int32_t outcome = 0;
    EQ(atto_ask(w.sys, c, "Message", bytes, 8, &k), ATTO_OK);
    pump(w);
    EQ(atto_ask_poll(w.sys, k, &outcome, NULL, 0, NULL, NULL, 0, NULL), ATTO_OK);
    EQ(outcome, ATTO_E_NO_REPLY);
    atto_native_image_release(v1);
    end(w);
}

static void test_faults(void) {
    atto_native_image *v1 = load("v1"), *frozen = load("frozen");
    for (int64_t bad = -1; bad >= -6; --bad) {
        world w = begin();
        atto_actor_id a = spawn(w, v1), sibling = spawn(w, v1);
        int64_t reply = 0;
        EQ(total(w, a, 4), 4);
        EQ(ask(w, a, bad, &reply), ATTO_E_GUEST_FAULT);
        EQ(state(w, a), ATTO_ACTOR_FAILED);
        EQ(controls(w, ATTO_CONTROL_FAILED), 1);
        EQ(total(w, sibling, 3), 3); /* the next turn on this thread starts clean */
        EQ(atto_native_publish(w.host, a, v1), ATTO_E_NO_SUCH_ACTOR);
        end(w);
    }
    /* A write to a val field is refused. The image ignores that, the host does not. */
    world w = begin();
    atto_actor_id a = spawn(w, frozen);
    int64_t reply = 0;
    EQ(ask(w, a, 1, &reply), ATTO_E_GUEST_FAULT);
    end(w);
    atto_native_image_release(v1);
    atto_native_image_release(frozen);
}

static void test_publish(void) {
    world w = begin();
    atto_native_image *v1 = load("v1"), *doubles = load("doubles"), *adds = load("adds_field"),
                      *renames = load("renames"), *converts = load("converts"), *rescales = load("rescales");
    atto_actor_id a = spawn(w, v1);
    EQ(total(w, a, 5), 5);
    EQ(atto_native_publish(w.host, a, doubles), ATTO_OK);   /* same schema: code only */
    EQ(total(w, a, 5), 15);
    EQ(atto_native_publish(w.host, a, v1), ATTO_OK);
    EQ(total(w, a, 1), 16);
    EQ(controls(w, ATTO_CONTROL_UPGRADED), 0);

    EQ(atto_native_publish(w.host, a, renames), ATTO_E_STATE); /* a rename is never guessed */
    EQ(total(w, a, 0), 16);
    EQ(atto_native_publish(w.host, a, adds), ATTO_OK);
    EQ(atto_native_publish(w.host, a, v1), ATTO_E_STATE);      /* one at a time */
    EQ(post(w, a, 1), ATTO_OK);                                /* waits behind the migration */
    EQ(pump(w), 2);
    EQ(total(w, a, 1), 18 * 1000 + 7);                         /* carried 16; `seen` began at 5 */
    EQ(controls(w, ATTO_CONTROL_UPGRADED), 1);
    EQ(atto_native_publish(w.host, a, v1), ATTO_E_STATE);      /* would lose `seen` */

    atto_actor_id b = spawn(w, v1);                            /* written blocks, both directions */
    EQ(total(w, b, 7), 7);
    EQ(atto_native_publish(w.host, b, converts), ATTO_OK);
    EQ(total(w, b, 1), 701);
    EQ(atto_native_publish(w.host, b, v1), ATTO_OK);
    EQ(total(w, b, 1), 8);
    EQ(atto_native_publish(w.host, b, converts), ATTO_OK);
    EQ(total(w, b, 0), 800);
    /* A block that rescales a field both versions have must beat the derived carry. */
    atto_actor_id c = spawn(w, v1);
    EQ(total(w, c, 3), 3);
    EQ(atto_native_publish(w.host, c, rescales), ATTO_OK);
    EQ(total(w, c, 0), 300);

    atto_actor_id d = spawn(w, v1);                            /* a failed block changes nothing */
    EQ(total(w, d, 13), 13);
    controls(w, 0);
    EQ(atto_native_publish(w.host, d, converts), ATTO_OK);
    EQ(total(w, d, 0), 13);
    EQ(controls(w, ATTO_CONTROL_ROLLED_BACK), 1);
    EQ(total(w, d, 1), 14);
    EQ(atto_native_publish(w.host, d, converts), ATTO_OK);     /* and may be tried again */
    EQ(total(w, d, 0), 1400);

    EQ(atto_actor_stop(w.sys, d), ATTO_OK);
    EQ(atto_native_publish(w.host, d, v1), ATTO_E_STALE);
    end(w);
    atto_native_image *all[] = {v1, doubles, adds, renames, converts, rescales};
    for (size_t i = 0; i < 6; ++i) atto_native_image_release(all[i]);
}

/* A binding's own actors share the system and the pump. */
static void test_other_actors_keep_their_turns(void) {
    world w = begin();
    atto_native_image *v1 = load("v1");
    atto_actor_id native = spawn(w, v1), other = 0;
    atto_protocol *p;
    atto_protocol_create(&p);
    atto_protocol_receives(p, "Go", "unit");
    atto_protocol_sends(p, "Add", "i64");
    EQ(atto_actor_spawn(w.sys, "other", "c", p, NULL, 0, 4096, 0, &other), ATTO_OK);
    atto_protocol_destroy(p);
    EQ(atto_send(w.sys, other, "Go", NULL, 0), ATTO_OK);
    int mine = 0;
    for (atto_turn_id t; atto_next_turn(w.sys, &t) == ATTO_OK;) {
        atto_status st = atto_native_run_turn(w.host, t);
        if (st == ATTO_OK) continue;
        EQ(st, ATTO_E_NO_SUCH_ACTOR);
        uint8_t nine[8];
        atto_encode_i64(9, nine);
        EQ(atto_turn_send(w.sys, t, native, "Add", nine, 8), ATTO_OK);
        EQ(atto_turn_end(w.sys, t, ATTO_OK), ATTO_OK);
        mine++;
    }
    EQ(mine, 1);
    EQ(state(w, native), ATTO_ACTOR_RUNNING); /* `other` takes no replies: that is not a fault */
    EQ(total(w, native, 1), 10);
    atto_native_image_release(v1);
    end(w);
}

typedef struct { world w; atomic_int *stop; } worker;
static void *pump_until(void *p) {
    worker *k = p;
    while (!atomic_load(k->stop))
        for (atto_turn_id t; atto_next_turn(k->w.sys, &t) == ATTO_OK;) atto_native_run_turn(k->w.host, t);
    return NULL;
}

static void test_publish_while_pumping(void) {
    enum { ACTORS = 8, ROUNDS = 100, THREADS = 4 };
    world w = begin();
    atto_native_image *v1 = load("v1"), *converts = load("converts");
    atto_native_options quiet = REPLIES;
    quiet.reply_type = NULL;
    atto_actor_id id[ACTORS];
    for (int i = 0; i < ACTORS; ++i) EQ(atto_native_spawn(w.host, v1, "counter", &quiet, &id[i]), ATTO_OK);
    atomic_int stop = 0;
    worker k = {w, &stop};
    pthread_t threads[THREADS];
    for (int i = 0; i < THREADS; ++i) pthread_create(&threads[i], NULL, pump_until, &k);
    /* Every swap migrates, so each one has to wait for the last to finish. */
    for (int r = 0; r < ROUNDS; ++r)
        for (int i = 0; i < ACTORS; ++i) {
            while (post(w, id[i], 0) == ATTO_E_MAILBOX_FULL) sched_yield();
            atto_status st;
            while ((st = atto_native_publish(w.host, id[i], r % 2 ? v1 : converts)) == ATTO_E_STATE) sched_yield();
            EQ(st, ATTO_OK);
        }
    for (int i = 0; i < ACTORS; ++i) while (post(w, id[i], 0) == ATTO_E_MAILBOX_FULL) sched_yield();
    for (atto_turn_id t; atto_next_turn(w.sys, &t) == ATTO_OK;) atto_native_run_turn(w.host, t);
    atomic_store(&stop, 1);
    for (int i = 0; i < THREADS; ++i) pthread_join(threads[i], NULL);
    pump(w);
    EQ(controls(w, ATTO_CONTROL_UPGRADED), ACTORS * ROUNDS);
    for (int i = 0; i < ACTORS; ++i) EQ(state(w, id[i]), ATTO_ACTOR_RUNNING);
    atto_native_image_release(v1);
    atto_native_image_release(converts);
    end(w);
}

static void test_stopped_actors_are_forgotten(void) {
    world w = begin();
    atto_native_image *v1 = load("v1");
    for (int i = 0; i < 500; ++i) {
        atto_actor_id id = spawn(w, v1);
        EQ(atto_actor_stop(w.sys, id), ATTO_OK);
    }
    atto_actor_id live = spawn(w, v1);
    EQ(total(w, live, 2), 2);
    atto_native_image_release(v1);
    end(w);
}

int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: %s <image directory>\n", argv[0]); return 2; }
    dir = argv[1];
    test_loading();
    test_manifest();
    test_messages_and_names();
    test_faults();
    test_publish();
    test_other_actors_keep_their_turns();
    test_publish_while_pumping();
    test_stopped_actors_are_forgotten();
    printf("native images: %d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
