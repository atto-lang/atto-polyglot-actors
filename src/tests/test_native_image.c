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
        {"short_traits", ATTO_E_ABI_MISMATCH}, {"bad_traits", ATTO_E_ABI_MISMATCH},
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

/* Files the compilers wrote for actors with the same shape as these images. */
static uint32_t read_abi(const char *name, char out[2048]) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s.attoabi", dir, name);
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "cannot read %s\n", path); exit(1); }
    size_t n = fread(out, 1, 2048, f);
    fclose(f);
    CHECK(n > 0 && n < 2048);
    return (uint32_t)n;
}
static atto_native_image *described(const char *name, const char *abi) {
    char text[2048];
    uint32_t n = read_abi(abi, text);
    atto_native_image *image = load(name);
    EQ(atto_native_image_describe(image, text, n), ATTO_OK);
    return image;
}

static void test_attoabi(void) {
    static const char *const names[] = {"adds_field", "rescales", "frozen"};
    char text[2049];
    for (size_t i = 0; i < sizeof names / sizeof *names; ++i) {
        uint32_t n = read_abi(names[i], text);
        atto_native_image *image = load(names[i]);
        int accepted = 0;
        for (uint32_t at = 0; at < n; ++at) {              /* exact-size copies let ASan see an overread */
            char *part = malloc(n);
            memcpy(part, text, n);
            for (int bit = 0; bit < 8; ++bit) {
                part[at] = (char)(text[at] ^ 1 << bit);
                accepted += atto_native_image_describe(image, part, n) != ATTO_E_ABI_MISMATCH;
            }
            free(part);
            part = malloc(at ? at : 1);
            memcpy(part, text, at);
            accepted += atto_native_image_describe(image, part, at) != ATTO_E_ABI_MISMATCH;
            free(part);
        }
        text[n] = '\n';
        accepted += atto_native_image_describe(image, text, n + 1) != ATTO_E_ABI_MISMATCH;
        EQ(accepted, 0);
        for (size_t j = 0; j < sizeof names / sizeof *names; ++j) {
            char other[2048];
            if (j == i) continue;
            uint32_t m = read_abi(names[j], other);
            EQ(atto_native_image_describe(image, other, m), ATTO_E_ABI_MISMATCH);
        }
        EQ(atto_native_image_describe(image, text, n), ATTO_OK);
        EQ(atto_native_image_describe(image, text, n), ATTO_E_INVALID_ARG);
        atto_native_image_release(image);
    }

    /* The file says that the actor replies, so the caller need not. */
    world w = begin();
    atto_native_image *adds = described("adds_field", "adds_field"), *silent = described("v1", "silent"),
                      *v1 = load("v1"), *quiet_doubles = described("doubles", "silent");
    atto_actor_id a = 0, b = 0;
    atto_ask_id k;
    char json[1024], type[16];
    uint8_t bytes[8];
    uint32_t n;
    int32_t outcome = 1;
    EQ(atto_native_spawn(w.host, adds, "a", NULL, &a), ATTO_OK);
    EQ(atto_actor_abi_json(w.sys, a, json, sizeof json, &n), ATTO_OK);
    CHECK(strstr(json, "\"Message\":\"i64\"") && strstr(json, "\"Reply\":\"i64\"") && strstr(json, "\"seen\""));
    atto_encode_i64(3, bytes);
    EQ(atto_ask(w.sys, a, "Message", bytes, 8, &k), ATTO_OK);
    pump(w);
    EQ(atto_ask_poll(w.sys, k, &outcome, type, sizeof type, NULL, bytes, sizeof bytes, NULL), ATTO_OK);
    EQ(outcome, ATTO_OK);
    CHECK(strcmp(type, "Reply") == 0);
    EQ(atto_decode_i64(bytes), 3006);

    /* One that never sends cannot be given a reply, and never makes one up. */
    EQ(atto_native_spawn(w.host, silent, "b", &REPLIES, &b), ATTO_E_INVALID_ARG);
    atto_native_options o = REPLIES;
    o.reply_type = NULL;
    EQ(atto_native_spawn(w.host, silent, "b", &o, &b), ATTO_OK);
    int64_t reply = 0;
    EQ(ask(w, b, 1, &reply), ATTO_E_NO_REPLY);

    /* New code that no longer replies: the state moves on, the ask says so. */
    atto_actor_id c = spawn(w, v1);
    EQ(total(w, c, 5), 5);
    EQ(atto_native_publish(w.host, c, quiet_doubles), ATTO_OK);
    EQ(ask(w, c, 5, &reply), ATTO_E_NO_REPLY);
    EQ(state(w, c), ATTO_ACTOR_RUNNING);
    EQ(atto_native_publish(w.host, c, v1), ATTO_OK);
    EQ(total(w, c, 0), 15);
    end(w);
    atto_native_image_release(adds);
    atto_native_image_release(silent);
    atto_native_image_release(v1);
    atto_native_image_release(quiet_doubles);
}

/* An image that records whether its actor replies needs no file to say so, and
 * a file that says otherwise does not describe it. */
static void test_traits(void) {
    char no[2048], yes[2048];
    uint32_t n = read_abi("silent", no), at;
    no[n] = 0;
    const char *value = strstr(no, "\"replies\":false");
    CHECK(value != NULL);
    if (!value) return;
    at = (uint32_t)(value - no) + (uint32_t)strlen("\"replies\":");
    memcpy(yes, no, at);
    memcpy(yes + at, "true", 4);
    memcpy(yes + at + 4, no + at + 5, n - at - 5);

    world w = begin();
    atto_native_image *replies = load("says_replies"), *silent = load("says_silent"), *v1 = load("v1");
    atto_actor_id a = 0, b = 0;
    char json[1024];
    uint32_t length;
    int64_t reply = 0;
    for (int described = 0; described < 2; ++described) {
        EQ(atto_native_spawn(w.host, replies, "a", NULL, &a), ATTO_OK);
        EQ(atto_actor_abi_json(w.sys, a, json, sizeof json, &length), ATTO_OK);
        CHECK(strstr(json, "\"Reply\":\"i64\"") != NULL);
        EQ(atto_native_spawn(w.host, silent, "b", &REPLIES, &b), ATTO_E_INVALID_ARG);
        if (described) break;
        EQ(atto_native_image_describe(replies, no, n), ATTO_E_ABI_MISMATCH);
        EQ(atto_native_image_describe(silent, yes, n - 1), ATTO_E_ABI_MISMATCH);
        EQ(atto_native_image_describe(replies, yes, n - 1), ATTO_OK);
        EQ(atto_native_image_describe(silent, no, n), ATTO_OK);
    }
    /* New code that no longer replies, known from the image alone. */
    atto_native_image *undescribed = load("says_silent");
    atto_actor_id c = spawn(w, v1);
    EQ(total(w, c, 5), 5);
    EQ(atto_native_publish(w.host, c, undescribed), ATTO_OK);
    EQ(ask(w, c, 5, &reply), ATTO_E_NO_REPLY);
    EQ(atto_native_publish(w.host, c, replies), ATTO_OK);
    EQ(total(w, c, 1), 11);
    end(w);
    atto_native_image_release(undescribed);
    atto_native_image_release(replies);
    atto_native_image_release(silent);
    atto_native_image_release(v1);
}

/* Tables found in a library the image links to are not the image's. */
static void test_foreign_tables(void) {
    world w = begin();
    atto_native_image *image = load("links_foreign");
    EQ(total(w, spawn(w, image), 5), 5);
    end(w);
    atto_native_image_release(image);
}

/* Ask under the reply name an actor gets when an upgrade adds its first reply. */
static int32_t ask_reply(world w, atto_actor_id id, int64_t value, int64_t *reply) {
    uint8_t b[8], out[8];
    char type[16];
    atto_ask_id k;
    int32_t outcome = 1;
    atto_encode_i64(value, b);
    EQ(atto_ask(w.sys, id, "Add", b, 8, &k), ATTO_OK);
    pump(w);
    EQ(atto_ask_poll(w.sys, k, &outcome, type, sizeof type, NULL, out, sizeof out, NULL), ATTO_OK);
    if (outcome == ATTO_OK) { CHECK(strcmp(type, "Reply") == 0); *reply = atto_decode_i64(out); }
    return outcome;
}

static void test_first_reply(void) {
    atto_native_image *silent = load("says_silent"), *v1 = load("v1"), *replies = load("says_replies");
    atto_native_image *converts = load("replies_converts"), *same = load("replies_same_state");
    const atto_native_options options = {.size = sizeof options, .message_type = "Add"};
    int64_t reply = 0;

    /* From code known to be silent, and from an older image that does not say. */
    for (int older = 0; older < 2; ++older) {
        world w = begin();
        atto_actor_id a = 0;
        EQ(atto_native_spawn(w.host, older ? v1 : silent, "a", &options, &a), ATTO_OK);
        EQ(ask_reply(w, a, 5, &reply), ATTO_E_NO_REPLY);

        /* An ask that is already waiting is answered by the new code. */
        uint8_t b[8], out[8] = {0};
        char type[16];
        atto_ask_id waiting;
        int32_t outcome = 1;
        atto_encode_i64(2, b);
        EQ(atto_ask(w.sys, a, "Add", b, 8, &waiting), ATTO_OK);
        EQ(atto_native_publish(w.host, a, replies), ATTO_OK);
        EQ(atto_native_publish(w.host, a, replies), ATTO_E_STATE); /* still pending */
        pump(w);
        EQ(atto_ask_poll(w.sys, waiting, &outcome, type, sizeof type, NULL, out, sizeof out, NULL), ATTO_OK);
        EQ(outcome, ATTO_OK);
        EQ(atto_decode_i64(out), 7);

        char json[1024];
        uint32_t length;
        EQ(atto_actor_abi_json(w.sys, a, json, sizeof json, &length), ATTO_OK);
        CHECK(strstr(json, "\"Reply\":\"i64\"") != NULL);

        /* Silent and back: the reply stays declared, so these only swap code. */
        EQ(atto_native_publish(w.host, a, silent), ATTO_OK);
        EQ(ask_reply(w, a, 1, &reply), ATTO_E_NO_REPLY);
        EQ(atto_native_publish(w.host, a, replies), ATTO_OK);
        EQ(ask_reply(w, a, 1, &reply), ATTO_OK);
        EQ(reply, 9);

        /* Back to an image that does not say: its value may be a filler 0. */
        EQ(atto_native_publish(w.host, a, v1), ATTO_OK);
        EQ(ask_reply(w, a, 1, &reply), ATTO_E_NO_REPLY);
        EQ(atto_native_publish(w.host, a, replies), ATTO_OK);
        EQ(ask_reply(w, a, 1, &reply), ATTO_OK);
        EQ(reply, 11);
        end(w);
    }

    /* Names given at spawn stay, over a first reply and over new fields. */
    {
        world w = begin();
        const atto_native_options named = {.size = sizeof named, .message_type = "Add",
                                           .field_names = (const char *const[]){"total"}};
        atto_native_image *adds = load("adds_field");
        atto_actor_id a = 0;
        char json[1024];
        uint32_t length;
        EQ(atto_native_spawn(w.host, silent, "a", &named, &a), ATTO_OK);
        for (int step = 0; step < 2; ++step) {
            EQ(atto_native_publish(w.host, a, step ? adds : replies), ATTO_OK);
            pump(w);
            EQ(atto_actor_abi_json(w.sys, a, json, sizeof json, &length), ATTO_OK);
            CHECK(strstr(json, "\"total\"") != NULL);
            CHECK(!strstr(json, "field_2cfadb18d3ecd12a") == !step); /* the new one has no known name */
        }
        end(w);
        atto_native_image_release(adds);
    }

    /* The same state never runs a block, even if one names the same fields. */
    world w = begin();
    atto_actor_id a = 0, b = 0;
    EQ(atto_native_spawn(w.host, silent, "a", &options, &a), ATTO_OK);
    EQ(ask_reply(w, a, 5, &reply), ATTO_E_NO_REPLY);
    EQ(atto_native_publish(w.host, a, same), ATTO_OK);
    EQ(ask_reply(w, a, 1, &reply), ATTO_OK);
    EQ(reply, 6);

    /* With new state the block runs, and if it fails the actor stays silent. */
    EQ(atto_native_spawn(w.host, silent, "b", &options, &b), ATTO_OK);
    EQ(ask_reply(w, b, 13, &reply), ATTO_E_NO_REPLY);
    EQ(atto_native_publish(w.host, b, converts), ATTO_OK);
    EQ(ask_reply(w, b, 1, &reply), ATTO_E_NO_REPLY); /* rolled back: 13 is refused */
    EQ(atto_native_publish(w.host, b, converts), ATTO_OK);
    EQ(ask_reply(w, b, 1, &reply), ATTO_OK);
    EQ(reply, 1401);

    /* Stopping before the turn runs releases what was pending. */
    atto_actor_id c = 0;
    EQ(atto_native_spawn(w.host, silent, "c", &options, &c), ATTO_OK);
    pump(w);
    EQ(atto_native_publish(w.host, c, replies), ATTO_OK);
    end(w);
    atto_native_image_release(silent);
    atto_native_image_release(v1);
    atto_native_image_release(replies);
    atto_native_image_release(converts);
    atto_native_image_release(same);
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

    atto_actor_id e = spawn(w, v1);                            /* an upgrade that is given up leaves no trace */
    EQ(total(w, e, 3), 3);
    controls(w, 0);
    for (int i = 0; i < 2; ++i) {
        EQ(atto_native_publish(w.host, e, adds), ATTO_OK);
        EQ(atto_native_publish(w.host, e, v1), ATTO_E_STATE);
        EQ(atto_actor_upgrade_limit(w.sys, e, 0), ATTO_OK);
        EQ(total(w, e, 1), 4 + i);                             /* still the old code and state */
        EQ(controls(w, ATTO_CONTROL_ROLLED_BACK), 1);
    }
    EQ(atto_native_publish(w.host, e, doubles), ATTO_OK);      /* a code swap is possible again */
    EQ(total(w, e, 1), 7);
    EQ(atto_native_publish(w.host, e, adds), ATTO_OK);
    EQ(total(w, e, 1), 8 * 1000 + 6);
    EQ(controls(w, ATTO_CONTROL_UPGRADED), 1);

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
    test_attoabi();
    test_traits();
    test_foreign_tables();
    test_first_reply();
    test_messages_and_names();
    test_faults();
    test_publish();
    test_other_actors_keep_their_turns();
    test_publish_while_pumping();
    test_stopped_actors_are_forgotten();
    printf("native images: %d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
