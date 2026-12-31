/* Two private copies of libatto_actor in one process, as two language bindings
 * would load them. Both open the same image file. Each image must call back
 * into the host that loaded it.
 * argv: host library, second copy of it, image. */
#include "atto/native_image.h"

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#define HOST_API(X) X(atto_system_create) X(atto_native_host_create) X(atto_native_image_load) X(atto_native_spawn) \
    X(atto_next_turn) X(atto_native_run_turn) X(atto_send) X(atto_host_recv)
typedef struct {
#define MEMBER(f) __typeof__(&f) f;
    HOST_API(MEMBER)
} api;

static int run(api *a, const char *image_path, int64_t first, int64_t want) {
    atto_system *sys;
    atto_native_host *host;
    atto_native_image *image;
    atto_actor_id id;
    const atto_native_options o = {.size = sizeof o, .message_type = "Add", .reply_type = "Total"};
    atto_status st = a->atto_native_image_load(image_path, NULL, "Counter", &image);
    if (st != ATTO_OK) { fprintf(stderr, "load: %d\n", st); return 1; }
    if (a->atto_system_create(ATTO_ABI_MAJOR, "native", 1 << 20, &sys) != ATTO_OK
        || a->atto_native_host_create(sys, &host) != ATTO_OK
        || a->atto_native_spawn(host, image, "counter", &o, &id) != ATTO_OK) return 1;
    uint8_t value[8] = {0}, out[8];
    char type[16];
    value[0] = (uint8_t)first;
    for (int i = 0; i < 2; ++i) if (a->atto_send(sys, id, "Add", value, 8) != ATTO_OK) return 1;
    for (atto_turn_id t; a->atto_next_turn(sys, &t) == ATTO_OK;)
        if (a->atto_native_run_turn(host, t) != ATTO_OK) return 1;
    for (int i = 0; i < 2; ++i)
        if (a->atto_host_recv(sys, NULL, type, sizeof type, NULL, out, sizeof out, NULL) != ATTO_OK) return 1;
    return out[0] != want;
}

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    api hosts[2];
    for (int i = 0; i < 2; ++i) {
        void *library = dlopen(argv[1 + i], RTLD_NOW | RTLD_LOCAL);
        if (!library) { fprintf(stderr, "%s\n", dlerror()); return 1; }
#define RESOLVE(f) { void *p = dlsym(library, #f); if (!p) return 1; memcpy(&hosts[i].f, &p, sizeof p); }
        HOST_API(RESOLVE)
    }
    if (hosts[0].atto_native_spawn == hosts[1].atto_native_spawn) { fprintf(stderr, "one host, loaded twice\n"); return 1; }
    int failed = run(&hosts[0], argv[3], 3, 6) + run(&hosts[1], argv[3], 5, 10);
    printf("two image hosts: %s\n", failed ? "FAIL" : "ok");
    return failed;
}
