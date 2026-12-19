/* atto_abi.c — Ruby C extension binding for the atto actor ABI.
 *
 * Links libatto_abi statically (same as node/erlang); the ffi gem would
 * also work but a C extension keeps one linkage story across languages.
 */
#include <ruby.h>

#include <stdlib.h>
#include <string.h>

#include "atto/abi.h"

/* ---------------------------------------------------------- Ruby types */

typedef struct {
  uint64_t pid;
  VALUE block; /* the user's reply proc; kept alive with the actor */
  atto_actor_ops_t ops;
} actor_state_t;

static void actor_state_free(void* p) {
  free(p); /* ops/ctx are heap-owned */
}
static const rb_data_type_t actor_state_type = {"AttoActor",
                                                NULL,
                                                actor_state_free,
                                                NULL,
                                                0, 0, 0};

/* Convert an atto_value_t into a Ruby object (fail closed -> nil). */
static VALUE atto_to_ruby(atto_value_t v) {
  switch (v.tag) {
    case ATTO_NIL:
      return Qnil;
    case ATTO_BOOL:
      return v.u.b ? Qtrue : Qfalse;
    case ATTO_I64:
      return LL2NUM(v.u.i);
    case ATTO_F64:
      return rb_float_new(v.u.f);
    case ATTO_PID:
      return ULL2NUM(v.u.pid);
    case ATTO_STRING: {
      uint32_t len = 0;
      const char* s = atto_as_string(&v, &len);
      return s ? rb_str_new(s, (long)len) : Qnil;
    }
    case ATTO_LIST: {
      atto_list_t view;
      if (!atto_as_list(&v, &view)) return Qnil;
      VALUE arr = rb_ary_new_capa((long)view.len);
      for (uint32_t i = 0; i < view.len; i++)
        rb_ary_push(arr, atto_to_ruby(view.items[i]));
      return arr;
    }
    case ATTO_MAP: {
      atto_map_t view;
      if (!atto_as_map(&v, &view)) return Qnil;
      VALUE h = rb_hash_new();
      for (uint32_t i = 0; i < view.len; i++) {
        const atto_pair_t* p = &view.pairs[i];
        VALUE key = rb_str_new(p->key, (long)p->key_len);
        rb_hash_aset(h, key, atto_to_ruby(p->value));
      }
      return h;
    }
  }
  return Qnil;
}

static VALUE keepalive_push(VALUE ary, const void* ptr, long len) {
  if (ptr) rb_ary_push(ary, rb_str_new((const char*)ptr, len));
  return Qnil;
}

/* Convert a Ruby object into an atto_value_t. The backing C string/list/
 * hash storage is owned by Ruby; keepalive pins it against GC for the
 * duration of one message. */
static VALUE g_keepalive; /* set per call in at_send */

/* Backing blocks (atto_list/atto_map element + pair arrays) are borrowed
 * by the value, so they must outlive the whole host->send round trip.
 * They are freed at the next at_send instead of at construction time. */
static void** g_blocks;
static int g_nblocks;

static void* block_alloc(size_t bytes) {
  void** regs = realloc(g_blocks, sizeof(void*) * (g_nblocks + 1));
  if (!regs) return NULL;
  g_blocks = regs;
  void* p = calloc(1, bytes);
  if (p) g_blocks[g_nblocks++] = p;
  return p;
}

static void block_reset(void) {
  for (int i = 0; i < g_nblocks; i++) free(g_blocks[i]);
  g_nblocks = 0;
}

static atto_value_t ruby_to_atto(VALUE v);

typedef struct {
  atto_pair_t* pairs;
  uint32_t cap;
  uint32_t n;
} hash_collect_t;

static int hash_collect_i(VALUE key, VALUE val, VALUE data) {
  hash_collect_t* hc = (hash_collect_t*)data;
  if (hc->n < hc->cap) {
    atto_value_t kv = ruby_to_atto(key);
    uint32_t klen = 0;
    const char* kdata = atto_as_string(&kv, &klen);
    if (kdata) { /* non-string keys fail closed: skipped */
      hc->pairs[hc->n].key = kdata;
      hc->pairs[hc->n].key_len = klen;
      hc->pairs[hc->n].value = ruby_to_atto(val);
      hc->n++;
    }
  }
  return ST_CONTINUE;
}

static atto_value_t ruby_to_atto(VALUE v) {
  switch (rb_type(v)) {
    case RUBY_T_NIL:
      return atto_nil();
    case RUBY_T_TRUE:
      return atto_bool(true);
    case RUBY_T_FALSE:
      return atto_bool(false);
    default:
      break;
  }
  if (RB_TYPE_P(v, T_FIXNUM) || RB_TYPE_P(v, T_BIGNUM))
    return atto_i64((int64_t)NUM2LL(v));
  if (RB_TYPE_P(v, T_FLOAT)) return atto_f64(RFLOAT_VALUE(v));

  if (RB_TYPE_P(v, T_STRING)) {
    long len;
    const char* p = StringValueCStr(v); /* also ensures encoding sanity */
    len = (long)RSTRING_LEN(v);
    p = RSTRING_PTR(v);
    keepalive_push(g_keepalive, p, len);
    return atto_string(p, (uint32_t)len);
  }
  if (RB_TYPE_P(v, T_ARRAY)) {
    long len = RARRAY_LEN(v);
    atto_value_t* items = block_alloc(sizeof(atto_value_t) * (len > 0 ? len : 1));
    for (long i = 0; i < len; i++) items[i] = ruby_to_atto(rb_ary_entry(v, i));
    return atto_list(items, (uint32_t)len);
  }
  if (RB_TYPE_P(v, T_HASH)) {
    long n = RHASH_SIZE(v);
    atto_pair_t* pairs = block_alloc(sizeof(atto_pair_t) * (n > 0 ? n : 1));
    hash_collect_t hc = {pairs, (uint32_t)(n > 0 ? n : 1), 0};
    rb_hash_foreach(v, hash_collect_i, (VALUE)&hc);
    return atto_map(pairs, hc.n);
  }
  return atto_nil(); /* anything else fails closed */
}

/* ------------------------------------------------------------- vtable */

static void ruby_on_message(void* ctx, uint64_t actor, atto_value_t msg,
                            atto_value_t* out) {
  VALUE block = (VALUE)ctx;
  /* Block-style: the proc receives (actor, message) and returns the reply. */
  VALUE args =
      rb_ary_new_capa(2); /* ULL2NUM keeps the pid exactly 64 bits */
  rb_ary_push(args, ULL2NUM(actor));
  rb_ary_push(args, atto_to_ruby(msg));
  VALUE reply = rb_proc_call(block, args);
  *out = ruby_to_atto(reply);
}

/* --------------------------------------------------------------- module */

static VALUE at_spawn(int argc, VALUE* argv, VALUE self) {
  VALUE block;
  rb_scan_args(argc, argv, "01", &block);
  if (!rb_block_given_p()) rb_raise(rb_eArgError, "spawn requires a block");
  block = rb_block_proc();

  actor_state_t* st = ruby_xmalloc(sizeof(actor_state_t));
  st->ops.on_message = ruby_on_message;
  st->ops.ctx = (void*)block;
  st->block = block; /* keep the proc alive */

  uint64_t pid = atto_actor_spawn(atto_console_host(), &st->ops, atto_nil());
  st->pid = pid;
  VALUE obj = TypedData_Wrap_Struct(self, &actor_state_type, st);
  rb_ivar_set(obj, rb_intern("@pid"), ULL2NUM(pid));
  return obj;
}

static VALUE at_send(VALUE self, VALUE msg) {
  actor_state_t* st = RTYPEDDATA_DATA(self);
  if (!g_keepalive) g_keepalive = rb_ary_new();
  VALUE keep = g_keepalive;
  rb_ary_clear(keep);
  block_reset();

  atto_value_t m = ruby_to_atto(msg);
  atto_value_t reply =
      atto_console_host()->send(NULL, st->pid, m);
  VALUE out = atto_to_ruby(reply);
  rb_ary_clear(keep);
  block_reset();
  return out;
}

static VALUE at_pid(VALUE self) {
  actor_state_t* st = RTYPEDDATA_DATA(self);
  return ULL2NUM(st->pid);
}

void Init_atto_abi(void) {
  VALUE mAtto = rb_define_module("Atto");
  VALUE cActor = rb_define_class_under(mAtto, "Actor", rb_cObject);
  rb_define_singleton_method(cActor, "spawn", at_spawn, -1);
  rb_define_method(cActor, "send", at_send, 1);
  rb_define_method(cActor, "pid", at_pid, 0);
  rb_undef_alloc_func(cActor); /* constructed only via Atto::Actor.spawn */
}