// Preprocessor-free copy of src/include/atto/native_image.h, read after atto_actor.ffi.h.
// scripts/check-ffi-headers.sh verifies it stays in sync with the real header.
typedef struct atto_native_image atto_native_image;
typedef struct atto_native_host atto_native_host;
typedef struct atto_native_options atto_native_options;
// The fields of atto_native_options. PHP fills this in and casts its address.
typedef struct {
  uint32_t size;
  uint32_t mailbox_capacity;
  uint64_t max_heap_bytes;
  char *message_type;
  char *reply_type;
  void *field_names;
} atto_native_options_fields;
atto_status atto_native_image_load(const char *path, const uint8_t *sha256, const char *actor_type, atto_native_image **out);
void atto_native_image_release(atto_native_image *image);
atto_status atto_native_image_describe(atto_native_image *image, const char *manifest, uint32_t length);
atto_status atto_native_host_create(atto_system *sys, atto_native_host **out);
void atto_native_host_destroy(atto_native_host *host);
atto_status atto_native_spawn(atto_native_host *host, atto_native_image *image, const char *name, const atto_native_options *options, atto_actor_id *out);
atto_status atto_native_publish(atto_native_host *host, atto_actor_id actor, atto_native_image *next);
atto_status atto_native_run_turn(atto_native_host *host, atto_turn_id turn);
