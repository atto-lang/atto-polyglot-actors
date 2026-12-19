/* atto_nif.c — Erlang/NIF binding for the atto actor ABI.
 *
 * Design note: OTP 29's NIF API has no enif_receive/enif_apply, so the
 * request crosses into Erlang through a per-actor helper process and the
 * reply travels back as a plain {nif_reply, Ref, V} message:
 *
 *   send(Pid, Msg)  ->  NIF: term_to_atto, host->send
 *                        ->  on_message: enif_send(helper, {nif_call,...})
 *   helper process  ->  applies the user's fun, sends {nif_reply, Ref, V}
 *   wrapper         ->  receive picks the reply up (synchronous from the
 *                       caller's point of view).
 *
 * The console host is single-threaded and synchronous, so the current
 * env/ref ride in globals for the duration of one host->send call. The
 * real chapter-27 host carries the turn env explicitly.
 */
#include <erl_nif.h>

#include <stdlib.h>
#include <string.h>

#include "atto/abi.h"

#define ATTO_MAX_ACTORS 256

static ErlNifEnv* g_env;           /* env of the in-flight nif_send      */
static ERL_NIF_TERM g_pending_ref; /* the caller's correlation ref       */

typedef struct {
  ErlNifPid helper; /* process that applies the user's fun */
} actor_state_t;

/* Side table: the console host keys actors by pid 1..256; mirror that. */
static actor_state_t* g_states[ATTO_MAX_ACTORS];

/* ------------------------------------------------------- value conversion */

static ERL_NIF_TERM string_term(ErlNifEnv* env, const char* p,
                                uint32_t len) {
  ErlNifBinary bin;
  if (!enif_alloc_binary(len, &bin)) return enif_make_atom(env, "undefined");
  memcpy(bin.data, p, len);
  return enif_make_binary(env, &bin);
}

static ERL_NIF_TERM atto_to_term(ErlNifEnv* env, atto_value_t v) {
  switch (v.tag) {
    case ATTO_NIL:
      return enif_make_atom(env, "nil");
    case ATTO_BOOL:
      return enif_make_atom(env, v.u.b ? "true" : "false");
    case ATTO_I64:
      return enif_make_int64(env, v.u.i);
    case ATTO_F64:
      return enif_make_double(env, v.u.f);
    case ATTO_PID:
      return enif_make_uint64(env, v.u.pid);
    case ATTO_STRING: {
      uint32_t len = 0;
      const char* s = atto_as_string(&v, &len);
      return s ? string_term(env, s, len) : enif_make_atom(env, "undefined");
    }
    case ATTO_LIST: {
      atto_list_t view;
      if (!atto_as_list(&v, &view)) return enif_make_atom(env, "undefined");
      ERL_NIF_TERM* arr =
          malloc(sizeof(ERL_NIF_TERM) * (view.len ? view.len : 1));
      for (uint32_t i = 0; i < view.len; i++)
        arr[i] = atto_to_term(env, view.items[i]);
      ERL_NIF_TERM out = enif_make_list_from_array(env, arr, view.len);
      free(arr);
      return out;
    }
    case ATTO_MAP: {
      atto_map_t view;
      if (!atto_as_map(&v, &view)) return enif_make_atom(env, "undefined");
      ERL_NIF_TERM map = enif_make_new_map(env);
      for (uint32_t i = 0; i < view.len; i++) {
        const atto_pair_t* p = &view.pairs[i];
        ERL_NIF_TERM key = string_term(env, p->key, p->key_len);
        ERL_NIF_TERM val = atto_to_term(env, p->value);
        ERL_NIF_TERM next;
        if (enif_make_map_put(env, map, key, val, &next)) map = next;
      }
      return map;
    }
  }
  return enif_make_atom(env, "undefined");
}

static atto_value_t term_to_atto(ErlNifEnv* env, ERL_NIF_TERM t) {
  if (enif_is_atom(env, t)) {
    char buf[8];
    if (enif_get_atom(env, t, buf, sizeof(buf), ERL_NIF_LATIN1)) {
      if (strcmp(buf, "true") == 0) return atto_bool(true);
      if (strcmp(buf, "false") == 0) return atto_bool(false);
    }
    return atto_nil(); /* other atoms fail closed to nil */
  }
  ErlNifSInt64 i;
  if (enif_get_int64(env, t, &i)) return atto_i64(i);
  double d;
  if (enif_get_double(env, t, &d)) return atto_f64(d);
  ErlNifBinary bin;
  if (enif_inspect_binary(env, t, &bin))
    return atto_string((const char*)bin.data, bin.size);
  unsigned len;
  if (enif_get_list_length(env, t, &len)) {
    atto_value_t* items = calloc(len ? len : 1, sizeof(atto_value_t));
    ERL_NIF_TERM cur = t;
    for (unsigned n = 0; n < len; n++) {
      ERL_NIF_TERM head, tail;
      if (!enif_get_list_cell(env, cur, &head, &tail)) break;
      items[n] = term_to_atto(env, head);
      cur = tail;
    }
    atto_value_t v = atto_list(items, len);
    free(items);
    return v;
  }
  size_t msize;
  if (enif_get_map_size(env, t, &msize)) {
    ErlNifMapIterator iter;
    if (enif_map_iterator_create(env, t, &iter,
                                 ERL_NIF_MAP_ITERATOR_FIRST)) {
      atto_pair_t* pairs = calloc(msize ? msize : 1, sizeof(atto_pair_t));
      uint32_t n = 0;
      do {
        ERL_NIF_TERM k, val;
        enif_map_iterator_get_pair(env, &iter, &k, &val);
        atto_value_t kv = term_to_atto(env, k);
        uint32_t klen = 0;
        const char* kdata = atto_as_string(&kv, &klen);
        if (kdata) { /* non-string keys fail closed: skipped */
          pairs[n].key = kdata;
          pairs[n].key_len = klen;
          pairs[n].value = term_to_atto(env, val);
          n++;
        }
      } while (enif_map_iterator_next(env, &iter));
      enif_map_iterator_destroy(env, &iter);
      atto_value_t v = atto_map(pairs, n);
      free(pairs);
      return v;
    }
  }
  return atto_nil();
}

/* ------------------------------------------------------------- actor ops */

static void nif_on_message(void* ctx, uint64_t actor, atto_value_t msg,
                           atto_value_t* out) {
  actor_state_t* st = ctx;
  ErlNifEnv* menv = enif_alloc_env();
  ERL_NIF_TERM call = enif_make_tuple4(menv, enif_make_atom(menv, "nif_call"),
                                       g_pending_ref,
                                       enif_make_uint64(menv, actor),
                                       atto_to_term(menv, msg));
  enif_send(g_env, &st->helper, menv, call);
  enif_free_env(menv);
  /* The real reply arrives at the caller as {nif_reply, Ref, V}; the
   * synchronous console-host return value is nil for this binding. */
  *out = atto_nil();
}

/* --------------------------------------------------------------- NIFs */

static ERL_NIF_TERM nif_spawn(ErlNifEnv* env, int argc,
                              const ERL_NIF_TERM argv[]) {
  (void)argc; /* argv[0] = user fun (held by the helper closure),
                 argv[1] = helper pid */
  actor_state_t* st = calloc(1, sizeof(*st));
  if (!st) return enif_make_badarg(env);
  if (!enif_get_local_pid(env, argv[1], &st->helper)) {
    free(st);
    return enif_make_badarg(env);
  }
  atto_actor_ops_t* ops = calloc(1, sizeof(*ops));
  if (!ops) {
    free(st);
    return enif_make_badarg(env);
  }
  ops->on_message = nif_on_message;
  ops->ctx = st;

  uint64_t pid = atto_actor_spawn(atto_console_host(), ops, atto_nil());
  if (pid == 0 || pid > ATTO_MAX_ACTORS) return enif_make_uint64(env, 0);
  g_states[pid - 1] = st;
  return enif_make_uint64(env, pid);
}

static ERL_NIF_TERM nif_send(ErlNifEnv* env, int argc,
                             const ERL_NIF_TERM argv[]) {
  (void)argc;
  ErlNifUInt64 pid_u;
  if (!enif_get_uint64(env, argv[0], &pid_u)) return enif_make_badarg(env);
  uint64_t pid = (uint64_t)pid_u;
  if (pid == 0 || pid > ATTO_MAX_ACTORS || !g_states[pid - 1])
    return enif_make_badarg(env);

  g_env = env;
  g_pending_ref = argv[1];
  atto_value_t reply =
      atto_console_host()->send(NULL, pid, term_to_atto(env, argv[2]));
  g_env = NULL;
  return atto_to_term(env, reply);
}

static ErlNifFunc nif_funcs[] = {
    {"nif_spawn", 2, nif_spawn, 0},
    {"nif_send", 3, nif_send, 0},
};

ERL_NIF_INIT(atto_nif, nif_funcs, NULL, NULL, NULL, NULL)
