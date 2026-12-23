/* atto_host_console.c — scaffold actor registry + demo host.
 *
 * Stands in for the real chapter-27 host (actor heap behind a TenantVM)
 * until backend implementations land. The registry is process-global and
 * fixed-size by design: fail closed when full, never grow silently.
 */
#include "atto/abi.h"

#include <stdio.h>
#include <stdlib.h>

#define ATTO_MAX_ACTORS 256

static atto_actor_ops_t* g_actors[ATTO_MAX_ACTORS];
static uint64_t g_actor_count = 0;

uint64_t atto_actor_spawn(const atto_host_t* host,
                          const atto_actor_ops_t* ops, atto_value_t init) {
  if (host == NULL || ops == NULL || ops->on_message == NULL) return 0;
  if (g_actor_count >= ATTO_MAX_ACTORS) return 0;

  uint64_t pid = ++g_actor_count;
  /* The registry owns a copy of the vtable: bindings may pass a stack or
   * temporary struct, and the actor outlives the spawn() call. Slots are
   * never reclaimed in this scaffold (no stop API yet), so the copy is
   * process-lifetime by design. */
  atto_actor_ops_t* copy = malloc(sizeof(*copy));
  if (copy == NULL) return 0;
  *copy = *ops;
  g_actors[pid - 1] = copy;

  if (ops->on_spawn != NULL) {
    if (ops->on_spawn(ops->ctx, pid, init) != 0) {
      g_actors[pid - 1] = NULL; /* fail closed: retract the slot */
      return 0;
    }
  }
  return pid;
}

static atto_value_t console_send(void* ctx, uint64_t pid, atto_value_t msg) {
  (void)ctx;
  atto_value_t out = atto_nil();
  if (pid == 0 || pid > g_actor_count) return out;
  const atto_actor_ops_t* ops = g_actors[pid - 1];
  if (ops == NULL) return out;
  ops->on_message(ops->ctx, pid, msg, &out);
  return out;
}

static int console_reply(void* ctx, uint64_t actor, atto_value_t reply) {
  (void)ctx;
  fprintf(stderr, "[atto] actor %llu reply tag=%u\n",
          (unsigned long long)actor, (unsigned)reply.tag);
  return 0;
}

static void console_log(void* ctx, const char* msg) {
  (void)ctx;
  fprintf(stderr, "[atto] %s\n", msg != NULL ? msg : "(null)");
}

static const atto_host_t g_console_host = {
    .ctx = NULL,
    .send = console_send,
    .reply = console_reply,
    .log = console_log,
};

const atto_host_t* atto_console_host(void) { return &g_console_host; }