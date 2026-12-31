/* Link this file into every native actor image. See atto/native_image.h.
 *
 * It defines the runtime calls compiled actors import, hidden inside the image,
 * and forwards them to the host that bound it. Before a host binds, every call
 * is refused. */
#include "atto/native_image.h"

#include <stdatomic.h>
#include <stddef.h>

#define HIDDEN __attribute__((visibility("hidden")))

static _Atomic(const atto_image_host_v1 *) bound;

__attribute__((visibility("default"))) atto_status atto_actor_image_bind_v1(const atto_image_host_v1 *host);
atto_status atto_actor_image_bind_v1(const atto_image_host_v1 *host) {
    if (!host || host->size < sizeof *host) return ATTO_E_ABI_MISMATCH;
    const atto_image_host_v1 *none = NULL;
    return atomic_compare_exchange_strong(&bound, &none, host) || none == host ? ATTO_OK : ATTO_E_STATE;
}

#define FORWARD(name, member, params, args) \
    HIDDEN int name params; \
    int name params { const atto_image_host_v1 *h = atomic_load(&bound); return h ? h->member args : 0; }

FORWARD(ores_actor_i64_heap_field_try_init, field_init,
        (void *heap, uint64_t domain, uint64_t epoch, uint64_t index, int64_t value, int writable),
        (heap, domain, epoch, index, value, writable))
FORWARD(ores_actor_i64_heap_field_try_read, field_read,
        (void *heap, uint64_t domain, uint64_t epoch, uint64_t index, int64_t *out),
        (heap, domain, epoch, index, out))
FORWARD(ores_actor_i64_heap_field_try_write, field_write,
        (void *heap, uint64_t domain, uint64_t epoch, uint64_t index, int64_t value),
        (heap, domain, epoch, index, value))
FORWARD(oreslang_source_actor_frame_push, frame_push, (void), ())
FORWARD(oreslang_source_actor_frame_store_i64, frame_store, (int64_t value), (value))
FORWARD(oreslang_source_actor_frame_load_i64, frame_load, (int64_t *out), (out))
FORWARD(oreslang_source_actor_frame_pop, frame_pop, (void), ())

HIDDEN void oreslang_source_actor_panic(void);
void oreslang_source_actor_panic(void) {
    const atto_image_host_v1 *h = atomic_load(&bound);
    if (h) h->panic();
}
