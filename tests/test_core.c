/* test_core.c — drives the echo actor through the console host.
 *
 * Proves the C core end to end: value constructors/accessors, fail-closed
 * access, spawn registry, synchronous send/reply. Every language binding
 * replicates this shape against the same ABI.
 */
#include "atto/abi.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static int g_spawn_count = 0;
static int g_terminate_count = 0;

static int echo_on_spawn(void* ctx, uint64_t actor, atto_value_t init) {
  (void)ctx;
  (void)actor;
  (void)init;
  g_spawn_count++;
  return 0;
}

/** Reply: { "echoed": <msg> }. Pairs are borrowed views, so the backing
 *  storage must outlive the call — a static slot is the C binding's way of
 *  saying "the actor heap owns this". Real backends charge it to the heap
 *  instead of leaking it into statics. */
static atto_pair_t g_echo_pair;

static void echo_on_message(void* ctx, uint64_t actor, atto_value_t msg,
                            atto_value_t* out) {
  (void)ctx;
  (void)actor;
  g_echo_pair.key = "echoed";
  g_echo_pair.key_len = 6;
  g_echo_pair.value = msg;
  *out = atto_map(&g_echo_pair, 1);
}

static void echo_on_terminate(void* ctx, uint64_t actor) {
  (void)ctx;
  (void)actor;
  g_terminate_count++;
}

int main(void) {
  /* The value model is a 16-byte POD on every supported ABI. */
  assert(sizeof(atto_value_t) == 16);

  /* Value model. */
  atto_value_t v_nil = atto_nil();
  atto_value_t v_true = atto_bool(true);
  atto_value_t v_i = atto_i64(-42);
  atto_value_t v_f = atto_f64(2.5);
  atto_value_t v_s = atto_string_z("hi");
  assert(atto_tag(&v_nil) == ATTO_NIL);
  assert(atto_as_bool(&v_true) == true);
  assert(atto_as_i64(&v_i) == -42);
  assert(atto_as_f64(&v_f) == 2.5);

  uint32_t len = 0;
  const char* s = atto_as_string(&v_s, &len);
  assert(s != NULL && len == 2 && memcmp(s, "hi", 2) == 0);

  /* Fail closed: wrong-tag accessors yield zero values. */
  assert(atto_as_i64(&v_true) == 0);
  assert(atto_as_string(&v_i, NULL) == NULL);
  assert(atto_map_get(&v_i, "x") == NULL);

  /* Map lookup. */
  atto_value_t items[2];
  items[0] = atto_string_z("a");
  items[1] = atto_string_z("b");
  atto_value_t lst = atto_list(items, 2);
  atto_list_t lst_view;
  assert(atto_as_list(&lst, &lst_view));
  assert(lst_view.len == 2 && lst_view.items == items);
  atto_map_t map_view;
  assert(!atto_as_map(&lst, &map_view)); /* wrong tag fails closed */

  /* Spawn + synchronous request/reply through the console host. */
  const atto_actor_ops_t ops = {
      .ctx = NULL,
      .on_spawn = echo_on_spawn,
      .on_message = echo_on_message,
      .on_terminate = echo_on_terminate,
  };
  uint64_t pid = atto_actor_spawn(atto_console_host(), &ops, atto_nil());
  assert(pid != 0);
  assert(g_spawn_count == 1);

  const atto_host_t* host = atto_console_host();
  atto_value_t reply = host->send(host->ctx, pid, atto_i64(42));
  assert(atto_tag(&reply) == ATTO_MAP);
  const atto_value_t* echoed = atto_map_get(&reply, "echoed");
  assert(echoed != NULL);
  assert(atto_as_i64(echoed) == 42);

  /* Unknown pid fails closed to nil. */
  atto_value_t missing = host->send(host->ctx, 9999, atto_i64(1));
  assert(atto_tag(&missing) == ATTO_NIL);

  /* NULL on_message vtable fails closed at spawn. */
  const atto_actor_ops_t broken = {0};
  assert(atto_actor_spawn(host, &broken, atto_nil()) == 0);

  printf("test_core: PASS\n");
  return 0;
}