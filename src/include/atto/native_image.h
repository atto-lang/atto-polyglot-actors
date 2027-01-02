/*
 * atto/native_image.h — run actors compiled by atto-source.llvm or
 * atto-source.cranelift in an atto_system, next to actors in other languages.
 *
 * A native image is a shared library holding one compiled actor: int state and
 * int mail. It imports eight runtime functions by name. Link native_image_stub.c
 * into each image, so that those calls reach the host that loaded it and never
 * another runtime in the same process:
 *
 *   cc -shared -fPIC counter.o native_image_stub.c -Isrc/include -o counter.so
 *
 * This layer is a binding like any other. It pulls turns and runs them; the
 * core still never calls guest code. POSIX only.
 *
 * Native code is trusted. The digest check says which file was loaded. It does
 * not make the code safe: a crash in an image takes the process down, and a
 * library's constructors run while it loads.
 */
#ifndef ATTO_NATIVE_IMAGE_H
#define ATTO_NATIVE_IMAGE_H

#include "atto/actor.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- image side */

/* The calls an image makes, supplied by its host. Append only: a host sets
 * size to what it provides, and a stub refuses a table smaller than it needs.
 * Every int returns 0 when the host refuses the call. */
typedef struct {
    uint64_t size;
    int (*field_init)(void *heap, uint64_t domain, uint64_t epoch, uint64_t index, int64_t value, int writable);
    int (*field_read)(void *heap, uint64_t domain, uint64_t epoch, uint64_t index, int64_t *out);
    int (*field_write)(void *heap, uint64_t domain, uint64_t epoch, uint64_t index, int64_t value);
    int (*frame_push)(void);
    int (*frame_store)(int64_t value);
    int (*frame_load)(int64_t *out);
    int (*frame_pop)(void);
    void (*panic)(void);
} atto_image_host_v1;

/* Defined by native_image_stub.c inside every image. Returns ATTO_OK, or
 * ATTO_E_STATE if the image already belongs to another host. */
#define ATTO_IMAGE_BIND_SYMBOL "atto_actor_image_bind_v1"
typedef atto_status (*atto_image_bind_fn)(const atto_image_host_v1 *host);

/* ---------------------------------------------------------------- host side */

typedef struct atto_native_image atto_native_image;
typedef struct atto_native_host  atto_native_host;

/*
 * Load one image. If sha256 is not NULL, a file with any other digest is
 * refused before any of its code runs. Take the digest from a trusted release
 * record, never from the file itself. A private copy of the checked bytes is
 * loaded, so replacing the file later changes nothing.
 *
 * ATTO_E_INVALID_ARG   unreadable file, wrong digest or bad name
 * ATTO_E_ABI_MISMATCH  not a v1 image, not linked with the stub, or a shape
 *                      this host does not run
 * ATTO_E_PROTOCOL      the actor does not take int mail
 *
 * Images stay mapped for the life of the process: unloading native code is
 * not reliable on every platform. Release only drops the caller's handle.
 */
ATTO_API atto_status atto_native_image_load(const char *path, const uint8_t sha256[32],
                                            const char *actor_type, atto_native_image **out);
ATTO_API void        atto_native_image_release(atto_native_image *image);

/*
 * Give an image its real field names, from a file its compiler wrote:
 *
 *   .attoabi        also says whether the actor replies. oreslang-llvmc
 *                   --actor-abi=PATH, or orescranelift
 *                   emit-native-actor-interface-v1.
 *   state manifest  names only. oreslang-llvmc --actor-state-manifest=PATH, or
 *                   the third argument of emit-native-actor-image-v1.
 *
 * Call it once, right after loading. ATTO_E_ABI_MISMATCH if the text does not
 * describe this image exactly; the image then stays usable without it. All of
 * the text is checked against the image. Only an image from before the traits
 * table does not record "replies", so there the file is believed.
 */
ATTO_API atto_status atto_native_image_describe(atto_native_image *image, const char *text, uint32_t length);

/* Runs native actors in sys. Destroy it before sys. */
ATTO_API atto_status atto_native_host_create(atto_system *sys, atto_native_host **out);
ATTO_API void        atto_native_host_destroy(atto_native_host *host);

/*
 * An image holds hashes, not names, so the caller supplies the names other
 * actors and the actor description should see.
 *
 * reply_type: an image returns 0 both for "sent 0" and "sent nothing". If it has
 * a traits table, or was described with an .attoabi file, the host knows which:
 * NULL means "Reply" when the actor replies, and naming a reply for one that does
 * not is ATTO_E_INVALID_ARG. Otherwise the caller has to say: NULL means that the
 * actor never sends, and an ask settles as ATTO_E_NO_REPLY.
 */
typedef struct atto_native_options {
    uint32_t size;                   /* sizeof(atto_native_options) */
    uint32_t mailbox_capacity;       /* 0 = runtime default */
    uint64_t max_heap_bytes;         /* 0 = 64 KiB */
    const char *message_type;        /* NULL = "Message" */
    const char *reply_type;
    const char *const *field_names;  /* in field order, checked against the image. NULL = those the
                                      * image was described with, else generated */
} atto_native_options;

ATTO_API atto_status atto_native_spawn(atto_native_host *host, atto_native_image *image, const char *name,
                                       const atto_native_options *options, atto_actor_id *out);

/*
 * Give a live actor new code between two of its turns. State, mailbox and
 * identity stay.
 *
 * With the same state schema, the next turn normally runs the new code. Otherwise
 * a MIGRATE turn converts the state first. An `upgrade from` block in the new
 * image wins, then a `downgrade to` block in the old one, then the derived
 * rule: carry fields with the same name, and start new ones from their
 * constant. If the conversion fails, the actor keeps its old state and code
 * (ATTO_CONTROL_ROLLED_BACK). atto_actor_upgrade_limit limits the wait for that turn.
 *
 * The actor keeps the message and reply names it was spawned with. If the next
 * image, or its .attoabi, says that it does not reply, later asks settle as
 * ATTO_E_NO_REPLY. So they do if neither says, unless the caller named a
 * reply_type at spawn. Fields that stay keep their names.
 *
 * An actor without a reply name gets "Reply" from the first image that is known
 * to reply, by its traits table or .attoabi. That takes a MIGRATE turn even if
 * the state schema is the same. Asks already in the mailbox are answered too.
 *
 * ATTO_E_PROTOCOL  another actor type, message protocol or supervisor contract
 * ATTO_E_STATE     no rule converts the state, or a migration is still pending
 */
ATTO_API atto_status atto_native_publish(atto_native_host *host, atto_actor_id actor, atto_native_image *next);

/*
 * Run a turn from atto_next_turn, and end it. Returns ATTO_E_NO_SUCH_ACTOR and
 * leaves the turn alone if this host did not spawn its actor, so one pump can
 * serve native actors and its own. A failed turn is still ATTO_OK here: the
 * actor fails and CONTROL reports it.
 */
ATTO_API atto_status atto_native_run_turn(atto_native_host *host, atto_turn_id turn);

#ifdef __cplusplus
}
#endif
#endif
