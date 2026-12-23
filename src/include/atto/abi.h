/**
 * atto/abi.h — language-neutral actor ABI (scaffold v1).
 *
 * Implements the wire contract described by the atto-spec proposals:
 *   - language/ffi-boundary-v1.md            scalar-only surface, explicit layout
 *   - language/actor-language-host-abi-v1.md embedded language hosts, fail-closed
 *   - spec/27-actor-heaps-stacks-and-hot-upgrade.md  actor-relative identity
 *
 * Rules for every language binding:
 *   1. Values are 16-byte POD structs passed BY VALUE. No bitfields, no
 *      platform-dependent integer widths, no callbacks stored in values.
 *   2. Collections (lists, maps) are borrowed views: the language binding
 *      owns the backing storage for the duration of the call.
 *   3. Scalars are int64_t / double / bool only (ffi-boundary v1 AOT-safe
 *      scalar set). Strings are UTF-8 byte spans, NUL-terminated only at the
 *      convenience-constructor level.
 *   4. Fail closed: accessors on a mismatched tag return the zero value of
 *      their type; host/actor vtables reject NULL entries at spawn.
 *
 * This header is the single ABI authority. Everything under src/ is built
 * from it; every binding under langs/ links against it or dlopen's the
 * shared build and declares these same declarations.
 */
#ifndef ATTO_ABI_H
#define ATTO_ABI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Values                                                              */
/* ------------------------------------------------------------------ */

typedef enum {
  ATTO_NIL = 0,
  ATTO_BOOL = 1,
  ATTO_I64 = 2,
  ATTO_F64 = 3,
  ATTO_STRING = 4,
  ATTO_LIST = 5,
  ATTO_MAP = 6,
  ATTO_PID = 7
} atto_tag_t;

typedef struct atto_value atto_value_t;

/** Borrowed view of a LIST value (returned by atto_as_list). */
typedef struct {
  const atto_value_t* items;
  uint32_t len;
} atto_list_t;

/** Borrowed view of a MAP value (returned by atto_as_map). */
typedef struct {
  const struct atto_pair* pairs;
  uint32_t len;
} atto_map_t;

/**
 * 16 bytes on every supported ABI: tag (1) + 3 pad + length (4) + payload (8).
 * STRING/LIST/MAP carry their byte/element count in `len` and the backing
 * storage pointer in `u.ptr`; scalars use the payload directly and ignore
 * `len`. No bitfields, no nested structs in the union — every binding can
 * reproduce this layout exactly.
 */
struct atto_value {
  uint8_t tag;
  uint8_t pad0;
  uint8_t pad1;
  uint8_t pad2;
  uint32_t len; /* element/byte length for STRING/LIST/MAP; unused otherwise */
  union {
    bool b;
    int64_t i;
    double f;
    const void* ptr; /* string data / list items / map pairs */
    uint64_t pid;
  } u;
};

typedef struct atto_pair {
  const char* key; /* UTF-8, key_len bytes */
  uint32_t key_len;
  atto_value_t value;
} atto_pair_t;

/* Constructors */
atto_value_t atto_nil(void);
atto_value_t atto_bool(bool b);
atto_value_t atto_i64(int64_t i);
atto_value_t atto_f64(double d);
atto_value_t atto_string(const char* p, uint32_t len);
atto_value_t atto_string_z(const char* z); /* strlen; NULL -> nil */
atto_value_t atto_list(const atto_value_t* items, uint32_t len);
atto_value_t atto_map(const atto_pair_t* pairs, uint32_t len);
atto_value_t atto_pid(uint64_t pid);

/* Accessors (fail closed: zero value of the result type on tag mismatch) */
uint8_t atto_tag(const atto_value_t* v);
bool atto_is(const atto_value_t* v, uint8_t tag);
bool atto_as_bool(const atto_value_t* v);
int64_t atto_as_i64(const atto_value_t* v);
double atto_as_f64(const atto_value_t* v);
const char* atto_as_string(const atto_value_t* v, uint32_t* len);
/** False on tag mismatch; otherwise fills *out with the borrowed view. */
bool atto_as_list(const atto_value_t* v, atto_list_t* out);
bool atto_as_map(const atto_value_t* v, atto_map_t* out);
uint64_t atto_as_pid(const atto_value_t* v);

/** Linear-scan lookup; NULL when absent or not a map. */
const atto_value_t* atto_map_get(const atto_value_t* v, const char* key);

/* ------------------------------------------------------------------ */
/* Host vtable — supplied by the actor host (TenantVM / demo hosts)    */
/* ------------------------------------------------------------------ */

typedef struct atto_host {
  void* ctx;
  /** Deliver msg to actor pid; returns the actor's reply value. */
  atto_value_t (*send)(void* ctx, uint64_t pid, atto_value_t msg);
  /** Asynchronous reply/continue from inside on_message. 0 = ok. */
  int (*reply)(void* ctx, uint64_t actor, atto_value_t reply);
  /** Structured log line. */
  void (*log)(void* ctx, const char* msg);
} atto_host_t;

/* ------------------------------------------------------------------ */
/* Actor vtable — supplied by each language binding                    */
/* ------------------------------------------------------------------ */

typedef struct atto_actor_ops {
  void* ctx;
  /** Called once after the pid is assigned. init may be nil. 0 = ok. */
  int (*on_spawn)(void* ctx, uint64_t actor, atto_value_t init);
  /** Synchronous request/reply body. Required. Writes the reply to *out
   *  (out-param style: ctypes on Python < 3.16 cannot return a struct from a
   *  callback, gh-49960; every other binding handles this shape equally). */
  void (*on_message)(void* ctx, uint64_t actor, atto_value_t msg,
                     atto_value_t* out);
  /** Called at retirement; state below this call is charged to the heap. */
  void (*on_terminate)(void* ctx, uint64_t actor);
} atto_actor_ops_t;

/* ------------------------------------------------------------------ */
/* Console demo host + scaffold registry                               */
/*                                                                     */
/* The real host is the chapter-27 actor heap behind a TenantVM;       */
/* this in-process stand-in exists so every language binding has a     */
/* runnable end-to-end demo before real backends land. It is           */
/* deliberately synchronous: send() dispatches straight into           */
/* on_message() and returns its value.                                 */
/* ------------------------------------------------------------------ */

/** Spawn an actor; returns its pid, or 0 when the table is full or the
 *  vtable fails closed (missing on_message, or on_spawn returned != 0).
 *  The registry copies `ops`; the caller need not keep it alive. */
uint64_t atto_actor_spawn(const atto_host_t* host, const atto_actor_ops_t* ops,
                          atto_value_t init);

/** Singleton host: logs to stderr, send() dispatches synchronously. */
const atto_host_t* atto_console_host(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* ATTO_ABI_H */