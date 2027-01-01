/* Images from real compilers in the polyglot host. See scripts/test-native-images.sh.
 * Prints one unterminated word when everything passed.
 * argv: directory of the running compiler's images, directory of the upgrade's. */
#include "atto/native_image.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static atto_system *sys;
static atto_native_host *host;
static atto_native_image *loaded[16];
static int loaded_count;

#define NEED(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static atto_native_image *load_only(const char *dir, const char *name) {
    char path[1024];
    atto_native_image *image = NULL;
    snprintf(path, sizeof path, "%s/%s.image", dir, name);
    atto_status st = atto_native_image_load(path, NULL, "Counter", &image);
    if (st != ATTO_OK) { fprintf(stderr, "%s: %s\n", path, atto_status_name(st)); exit(1); }
    NEED(loaded_count < 16);
    return loaded[loaded_count++] = image;
}
static atto_native_image *load(const char *dir, const char *name) {
    /* Each image comes with both files its compiler wrote. Use them in turn. */
    char path[1024], manifest[4096];
    const int use_manifest = loaded_count % 2;
    atto_native_image *image = load_only(dir, name);
    snprintf(path, sizeof path, "%s/%s.%s", dir, name, use_manifest ? "manifest" : "attoabi");
    FILE *f = fopen(path, "r");
    NEED(f != NULL);
    size_t n = fread(manifest, 1, sizeof manifest, f);
    fclose(f);
    NEED(atto_native_image_describe(image, manifest, (uint32_t)n) == ATTO_OK);
    return image;
}
static atto_actor_id spawn(atto_native_image *image) {
    const atto_native_options o = {.size = sizeof o, .message_type = "Add", .reply_type = "Total"};
    atto_actor_id id = 0;
    NEED(atto_native_spawn(host, image, "counter", &o, &id) == ATTO_OK);
    return id;
}
static int32_t ask(atto_actor_id id, int64_t value, int64_t *reply) {
    uint8_t b[8], out[8] = {0};
    char type[16];
    atto_ask_id k;
    int32_t outcome = 1;
    atto_encode_i64(value, b);
    NEED(atto_ask(sys, id, "Add", b, 8, &k) == ATTO_OK);
    for (atto_turn_id t; atto_next_turn(sys, &t) == ATTO_OK;) NEED(atto_native_run_turn(host, t) == ATTO_OK);
    NEED(atto_ask_poll(sys, k, &outcome, type, sizeof type, NULL, out, sizeof out, NULL) == ATTO_OK);
    *reply = atto_decode_i64(out);
    return outcome;
}
static int64_t total(atto_actor_id id, int64_t value) {
    int64_t reply;
    NEED(ask(id, value, &reply) == ATTO_OK);
    return reply;
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    const char *running = argv[1], *upgrade = argv[2];
    NEED(atto_system_create(ATTO_ABI_MAJOR, "native", 1 << 24, &sys) == ATTO_OK);
    NEED(atto_native_host_create(sys, &host) == ATTO_OK);
    int64_t reply;

    /* Code swap and back, then a derived migration. */
    atto_native_image *v1 = load(running, "counter-v1"), *v2 = load(upgrade, "counter-v2");
    atto_actor_id a = spawn(v1);
    NEED(total(a, 5) == 5);
    NEED(atto_native_publish(host, a, v2) == ATTO_OK);
    NEED(total(a, 5) == 15);
    NEED(atto_native_publish(host, a, v1) == ATTO_OK);
    NEED(total(a, 1) == 16);
    NEED(atto_native_publish(host, a, load(upgrade, "counter-v5-renamed")) == ATTO_E_STATE);
    NEED(atto_native_publish(host, a, load(upgrade, "counter-v4-schema")) == ATTO_OK);
    NEED(total(a, 1) == 17001);
    char json[1024];
    uint32_t length;
    NEED(atto_actor_abi_json(sys, a, json, sizeof json, &length) == ATTO_OK);
    NEED(strstr(json, "\"total\"") && strstr(json, "\"seen\""));

    /* Written blocks. v1 replies total*1000 + count*10 + scratch; v2 keeps the
     * sum and an average, and can go back. */
    atto_native_image *m1 = load(running, "v1"), *m2 = load(upgrade, "v2");
    atto_actor_id b = spawn(m1), untouched = spawn(m1);
    for (int i = 0; i < 3; ++i) NEED(total(b, 4) == total(untouched, 4));
    NEED(atto_native_publish(host, b, m2) == ATTO_OK);
    NEED(total(b, 6) != 0);
    NEED(atto_native_publish(host, b, m1) == ATTO_OK);
    (void)total(b, 0);
    (void)total(untouched, 6);
    NEED(total(b, 1) / 1000 == total(untouched, 1) / 1000); /* the total survived both ways */

    /* v4 divides by total - 13: that migration fails and changes nothing. */
    atto_actor_id c = spawn(m1);
    int64_t before = total(c, 13);
    NEED(atto_native_publish(host, c, load(upgrade, "v4-may-fail")) == ATTO_OK);
    NEED(total(c, 0) / 1000 == before / 1000);
    int32_t kind, rolled_back = 0;
    while (atto_next_control(sys, NULL, &kind, NULL) == ATTO_OK) rolled_back += kind == ATTO_CONTROL_ROLLED_BACK;
    NEED(rolled_back == 1);

    /* on_start runs for a new actor of the upgrade image, not for an upgraded one. */
    atto_native_image *started = load(upgrade, "v5-on-start");
    atto_actor_id fresh = spawn(started), upgraded = spawn(m1);
    (void)total(upgraded, 1);
    NEED(atto_native_publish(host, upgraded, started) == ATTO_OK);
    (void)total(fresh, 1);
    (void)total(upgraded, 0);
    int32_t state;
    NEED(atto_actor_state(sys, upgraded, &state) == ATTO_OK && state == ATTO_ACTOR_RUNNING);

    /* The image alone says that its actor replies: no file, no reply_type. */
    atto_actor_id alone = 0;
    const atto_native_options bare = {.size = sizeof bare, .message_type = "Add"};
    NEED(atto_native_spawn(host, load_only(upgrade, "counter-v1"), "counter", &bare, &alone) == ATTO_OK);
    NEED(total(alone, 5) == 5);

    /* Code without self.send, then an upgrade that has it: the actor starts to
     * reply and keeps its state. */
    atto_actor_id quiet = 0;
    NEED(atto_native_spawn(host, load(running, "counter-silent"), "counter", &bare, &quiet) == ATTO_OK);
    NEED(ask(quiet, 5, &reply) == ATTO_E_NO_REPLY);
    NEED(atto_native_publish(host, quiet, load_only(upgrade, "counter-v1")) == ATTO_OK);
    NEED(total(quiet, 2) == 7);

    /* Both compilers check arithmetic. */
    atto_actor_id d = spawn(v1);
    (void)total(d, INT64_MAX);
    NEED(ask(d, 1, &reply) == ATTO_E_GUEST_FAULT);
    printf("COMPILED_IMAGE_PASS");
    atto_native_host_destroy(host);
    while (loaded_count) atto_native_image_release(loaded[--loaded_count]);
    atto_system_destroy(sys);
    return 0;
}
