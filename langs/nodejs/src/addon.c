/* N-API addon: a 1:1, exception-free wrapper over atto/actor.h.
 * Every export returns a status number or [status, ...outputs]; the JS layer
 * (index.js) turns statuses into exceptions. Ids cross as BigInt (u64). */
#include <node_api.h>
#include <stdlib.h>
#include <string.h>
#include "atto/actor.h"
#ifndef _WIN32
#  define NATIVE_IMAGES 1
#  include "atto/native_image.h"
#else
typedef void atto_native_host;
#endif

/* native: runs compiled Atto actors in s. Always destroyed before s. */
typedef struct { atto_system *s; atto_native_host *native; } sys_box;
typedef struct { atto_protocol *p; } proto_box;

#define ARGS(n) size_t argc = n; napi_value argv[n]; napi_get_cb_info(env, info, &argc, argv, NULL, NULL)

static napi_value num(napi_env env, int32_t v) { napi_value r; napi_create_int32(env, v, &r); return r; }
static napi_value big(napi_env env, uint64_t v) { napi_value r; napi_create_bigint_uint64(env, v, &r); return r; }
static uint64_t get_big(napi_env env, napi_value v) {
    uint64_t r = 0; bool lossless; napi_valuetype t; napi_typeof(env, v, &t);
    if (t == napi_bigint) napi_get_value_bigint_uint64(env, v, &r, &lossless);
    else if (t == napi_number) { int64_t i; napi_get_value_int64(env, v, &i); r = (uint64_t)i; }
    return r;
}
static uint32_t get_u32(napi_env env, napi_value v) { uint32_t r = 0; napi_get_value_uint32(env, v, &r); return r; }
static double get_f64(napi_env env, napi_value v) { double r = 0; napi_get_value_double(env, v, &r); return r; }
static char *get_str(napi_env env, napi_value v) {
    size_t n = 0;
    if (napi_get_value_string_utf8(env, v, NULL, 0, &n) != napi_ok) return NULL;
    char *s = (char *)malloc(n + 1);
    napi_get_value_string_utf8(env, v, s, n + 1, &n);
    return s;
}
/* Uint8Array/Buffer view; NULL/0 for undefined. */
static void get_bytes(napi_env env, napi_value v, uint8_t **data, uint32_t *len) {
    *data = NULL; *len = 0;
    bool is; napi_is_typedarray(env, v, &is);
    if (!is) return;
    napi_typedarray_type t; size_t n; void *d; napi_value ab; size_t off;
    napi_get_typedarray_info(env, v, &t, &n, &d, &ab, &off);
    *data = (uint8_t *)d; *len = (uint32_t)n;
}
static napi_value tuple(napi_env env, napi_value *items, uint32_t n) {
    napi_value a; napi_create_array_with_length(env, n, &a);
    for (uint32_t i = 0; i < n; i++) napi_set_element(env, a, i, items[i]);
    return a;
}
static napi_value buffer(napi_env env, const uint8_t *d, uint32_t n) {
    napi_value b; void *out; napi_create_buffer_copy(env, n, n ? (const void *)d : (const void *)"", &out, &b); return b;
}
static atto_system *SYS(napi_env env, napi_value v) { sys_box *b = NULL; napi_get_value_external(env, v, (void **)&b); return b ? b->s : NULL; }
static atto_protocol *PROTO(napi_env env, napi_value v) { proto_box *b = NULL; napi_get_value_external(env, v, (void **)&b); return b ? b->p : NULL; }

static void sys_close(sys_box *b) {
#ifdef NATIVE_IMAGES
    atto_native_host_destroy(b->native);
#endif
    b->native = NULL;
    atto_system_destroy(b->s);
    b->s = NULL;
}
static void sys_finalize(napi_env env, void *data, void *hint) { (void)env; (void)hint; sys_close(data); free(data); }
static void proto_finalize(napi_env env, void *data, void *hint) { (void)env; (void)hint; proto_box *b = data; atto_protocol_destroy(b->p); free(b); }

static napi_value f_abi_version(napi_env env, napi_callback_info info) { (void)info; napi_value r; napi_create_uint32(env, atto_abi_version(), &r); return r; }

static napi_value f_system_create(napi_env env, napi_callback_info info) {
    ARGS(3);
    char *sub = get_str(env, argv[1]);
    atto_system *s = NULL;
    atto_status st = atto_system_create(get_u32(env, argv[0]), sub, get_big(env, argv[2]), &s);
    free(sub);
    napi_value out[2] = {num(env, st), NULL};
    napi_get_null(env, &out[1]);
    if (st == ATTO_OK) {
        sys_box *b = calloc(1, sizeof *b); b->s = s;
        napi_create_external(env, b, sys_finalize, NULL, &out[1]);
    }
    return tuple(env, out, 2);
}
static napi_value f_system_destroy(napi_env env, napi_callback_info info) {
    ARGS(1);
    sys_box *b = NULL; napi_get_value_external(env, argv[0], (void **)&b);
    if (b) sys_close(b);
    return NULL;
}
static napi_value f_system_stats(napi_env env, napi_callback_info info) {
    ARGS(1);
    uint64_t r = 0, c = 0; uint32_t n = 0;
    atto_status st = atto_system_stats(SYS(env, argv[0]), &r, &c, &n);
    napi_value out[4] = {num(env, st), big(env, r), big(env, c), num(env, (int32_t)n)};
    return tuple(env, out, 4);
}
static napi_value f_protocol_create(napi_env env, napi_callback_info info) {
    (void)info;
    proto_box *b = malloc(sizeof *b);
    atto_status st = atto_protocol_create(&b->p);
    napi_value out[2] = {num(env, st), NULL};
    napi_create_external(env, b, proto_finalize, NULL, &out[1]);
    return tuple(env, out, 2);
}
static napi_value f_protocol_entry(napi_env env, napi_callback_info info, int which) {
    ARGS(4);
    char *a = get_str(env, argv[1]), *k = get_str(env, argv[2]);
    atto_status st;
    if (which == 0) st = atto_protocol_receives(PROTO(env, argv[0]), a, k);
    else if (which == 1) st = atto_protocol_sends(PROTO(env, argv[0]), a, k);
    else if (which == 2) st = atto_protocol_answers(PROTO(env, argv[0]), a, k);
    else st = atto_protocol_field(PROTO(env, argv[0]), a, k, get_u32(env, argv[3]));
    free(a); free(k);
    return num(env, st);
}
static napi_value f_protocol_receives(napi_env env, napi_callback_info info) { return f_protocol_entry(env, info, 0); }
static napi_value f_protocol_sends(napi_env env, napi_callback_info info) { return f_protocol_entry(env, info, 1); }
static napi_value f_protocol_answers(napi_env env, napi_callback_info info) { return f_protocol_entry(env, info, 2); }
static napi_value f_protocol_field(napi_env env, napi_callback_info info) { return f_protocol_entry(env, info, 3); }
static napi_value f_protocol_state(napi_env env, napi_callback_info info) {
    ARGS(2);
    return num(env, atto_protocol_state(PROTO(env, argv[0]), get_u32(env, argv[1])));
}
static napi_value f_protocol_on_start(napi_env env, napi_callback_info info) {
    ARGS(2);
    char *k = get_str(env, argv[1]);
    atto_status st = atto_protocol_on_start(PROTO(env, argv[0]), k);
    free(k);
    return num(env, st);
}
static napi_value f_protocol_on_stop(napi_env env, napi_callback_info info) {
    ARGS(1); return num(env, atto_protocol_on_stop(PROTO(env, argv[0])));
}
static napi_value f_value_validate(napi_env env, napi_callback_info info) {
    ARGS(1); uint8_t *d; uint32_t n; get_bytes(env, argv[0], &d, &n);
    return num(env, atto_value_validate(d, n));
}
/* (sys, name, lang, proto, init, maxHeap, mailbox) */
static napi_value f_actor_spawn(napi_env env, napi_callback_info info) {
    ARGS(7);
    char *name = get_str(env, argv[1]), *lang = get_str(env, argv[2]);
    uint8_t *init; uint32_t init_len; get_bytes(env, argv[4], &init, &init_len);
    atto_actor_id id = 0;
    atto_status st = atto_actor_spawn(SYS(env, argv[0]), name, lang, PROTO(env, argv[3]), init, init_len,
                                      get_big(env, argv[5]), get_u32(env, argv[6]), &id);
    free(name); free(lang);
    napi_value out[2] = {num(env, st), big(env, id)};
    return tuple(env, out, 2);
}
static napi_value f_actor_stop(napi_env env, napi_callback_info info) {
    ARGS(2); return num(env, atto_actor_stop(SYS(env, argv[0]), get_big(env, argv[1])));
}
static napi_value f_actor_state(napi_env env, napi_callback_info info) {
    ARGS(2); int32_t s = 0;
    atto_status st = atto_actor_state(SYS(env, argv[0]), get_big(env, argv[1]), &s);
    napi_value out[2] = {num(env, st), num(env, s)};
    return tuple(env, out, 2);
}
static napi_value f_actor_upgrade(napi_env env, napi_callback_info info) {
    ARGS(3); return num(env, atto_actor_upgrade(SYS(env, argv[0]), get_big(env, argv[1]), PROTO(env, argv[2])));
}
static napi_value f_actor_upgrade_limit(napi_env env, napi_callback_info info) {
    ARGS(3); return num(env, atto_actor_upgrade_limit(SYS(env, argv[0]), get_big(env, argv[1]), (int64_t)get_big(env, argv[2])));
}
static napi_value f_actor_abi_json(napi_env env, napi_callback_info info) {
    ARGS(2);
    atto_system *s = SYS(env, argv[0]); atto_actor_id id = get_big(env, argv[1]);
    uint32_t n = 0;
    atto_status st = atto_actor_abi_json(s, id, NULL, 0, &n);
    napi_value out[2] = {num(env, st), NULL};
    napi_get_null(env, &out[1]);
    if (st == ATTO_E_BUFFER) {
        char *b = malloc(n + 1);
        st = atto_actor_abi_json(s, id, b, n + 1, &n);
        out[0] = num(env, st);
        if (st == ATTO_OK) napi_create_string_utf8(env, b, n, &out[1]);
        free(b);
    }
    return tuple(env, out, 2);
}
static napi_value f_send(napi_env env, napi_callback_info info) {
    ARGS(4);
    char *type = get_str(env, argv[2]); uint8_t *d; uint32_t n; get_bytes(env, argv[3], &d, &n);
    atto_status st = atto_send(SYS(env, argv[0]), get_big(env, argv[1]), type, d, n);
    free(type);
    return num(env, st);
}
static napi_value f_ask(napi_env env, napi_callback_info info) {
    ARGS(4);
    char *type = get_str(env, argv[2]); uint8_t *d; uint32_t n; get_bytes(env, argv[3], &d, &n);
    atto_ask_id k = 0;
    atto_status st = atto_ask(SYS(env, argv[0]), get_big(env, argv[1]), type, d, n, &k);
    free(type);
    napi_value out[2] = {num(env, st), big(env, k)};
    return tuple(env, out, 2);
}
/* [status, outcome, type|null, payload|null, payload kind|null] */
static napi_value f_ask_poll(napi_env env, napi_callback_info info) {
    ARGS(2);
    atto_system *s = SYS(env, argv[0]); atto_ask_id k = get_big(env, argv[1]);
    int32_t outcome = 0; uint32_t tl = 0, pl = 0;
    atto_status st = atto_ask_poll(s, k, &outcome, NULL, 0, &tl, NULL, 0, &pl);
    napi_value out[5] = {num(env, st), num(env, outcome), NULL, NULL, NULL};
    napi_get_null(env, &out[2]); napi_get_null(env, &out[3]); napi_get_null(env, &out[4]);
    if (st == ATTO_E_BUFFER) {
        const char *kind = atto_ask_kind(s, k);
        char *tb = malloc(tl + 1); uint8_t *pb = malloc(pl ? pl : 1);
        st = atto_ask_poll(s, k, &outcome, tb, tl + 1, &tl, pb, pl, &pl);
        out[0] = num(env, st); out[1] = num(env, outcome);
        if (st == ATTO_OK) {
            napi_create_string_utf8(env, tb, tl, &out[2]); out[3] = buffer(env, pb, pl);
            napi_create_string_utf8(env, kind ? kind : "bytes", NAPI_AUTO_LENGTH, &out[4]);
        }
        free(tb); free(pb);
    }
    return tuple(env, out, 5);
}
static napi_value f_ask_cancel(napi_env env, napi_callback_info info) {
    ARGS(2); return num(env, atto_ask_cancel(SYS(env, argv[0]), get_big(env, argv[1])));
}
static napi_value f_turn_reply(napi_env env, napi_callback_info info) {
    ARGS(4);
    char *type = get_str(env, argv[2]); uint8_t *d; uint32_t n; get_bytes(env, argv[3], &d, &n);
    atto_status st = atto_turn_reply(SYS(env, argv[0]), get_big(env, argv[1]), type, d, n);
    free(type);
    return num(env, st);
}
static napi_value f_next_turn(napi_env env, napi_callback_info info) {
    ARGS(1); atto_turn_id t = 0;
    atto_status st = atto_next_turn(SYS(env, argv[0]), &t);
    napi_value out[2] = {num(env, st), big(env, t)};
    return tuple(env, out, 2);
}
/* [status, actor, sender, kind, type, payload] in one crossing. */
static napi_value f_turn_open(napi_env env, napi_callback_info info) {
    ARGS(2);
    atto_system *s = SYS(env, argv[0]); atto_turn_id t = get_big(env, argv[1]);
    atto_actor_id actor = 0, sender = 0; int32_t kind = 0; uint32_t tl = 0, pl = 0;
    atto_status st = atto_turn_info(s, t, &actor, &sender, &kind);
    if (st == ATTO_OK) st = atto_turn_message(s, t, NULL, 0, &tl, NULL, 0, &pl);
    char *tb = malloc(tl + 1); uint8_t *pb = malloc(pl ? pl : 1);
    if (st == ATTO_OK) st = atto_turn_message(s, t, tb, tl + 1, &tl, pb, pl, &pl);
    napi_value out[6] = {num(env, st), big(env, actor), big(env, sender), num(env, kind), NULL, NULL};
    napi_create_string_utf8(env, st == ATTO_OK ? tb : "", st == ATTO_OK ? tl : 0, &out[4]);
    out[5] = buffer(env, pb, st == ATTO_OK ? pl : 0);
    free(tb); free(pb);
    return tuple(env, out, 6);
}
static napi_value f_turn_send(napi_env env, napi_callback_info info) {
    ARGS(5);
    char *type = get_str(env, argv[3]); uint8_t *d; uint32_t n; get_bytes(env, argv[4], &d, &n);
    atto_status st = atto_turn_send(SYS(env, argv[0]), get_big(env, argv[1]), get_big(env, argv[2]), type, d, n);
    free(type);
    return num(env, st);
}
static napi_value f_turn_end(napi_env env, napi_callback_info info) {
    ARGS(3); int32_t o = 0; napi_get_value_int32(env, argv[2], &o);
    return num(env, atto_turn_end(SYS(env, argv[0]), get_big(env, argv[1]), o));
}
static napi_value f_host_recv(napi_env env, napi_callback_info info) {
    ARGS(1);
    atto_system *s = SYS(env, argv[0]);
    atto_actor_id sender = 0; uint32_t tl = 0, pl = 0;
    atto_status st = atto_host_recv(s, &sender, NULL, 0, &tl, NULL, 0, &pl);
    napi_value out[4] = {num(env, st), big(env, 0), NULL, NULL};
    napi_get_null(env, &out[2]); napi_get_null(env, &out[3]);
    if (st == ATTO_E_BUFFER) {
        char *tb = malloc(tl + 1); uint8_t *pb = malloc(pl ? pl : 1);
        st = atto_host_recv(s, &sender, tb, tl + 1, &tl, pb, pl, &pl);
        out[0] = num(env, st); out[1] = big(env, sender);
        if (st == ATTO_OK) { napi_create_string_utf8(env, tb, tl, &out[2]); out[3] = buffer(env, pb, pl); }
        free(tb); free(pb);
    }
    return tuple(env, out, 4);
}
static napi_value f_next_control(napi_env env, napi_callback_info info) {
    ARGS(1); atto_actor_id a = 0; int32_t k = 0, d = 0;
    atto_status st = atto_next_control(SYS(env, argv[0]), &a, &k, &d);
    napi_value out[4] = {num(env, st), big(env, a), num(env, k), num(env, d)};
    return tuple(env, out, 4);
}
static napi_value f_heap_get(napi_env env, napi_callback_info info) {
    ARGS(4);
    atto_system *s = SYS(env, argv[0]); atto_turn_id t = get_big(env, argv[1]); uint32_t off = get_u32(env, argv[2]);
    int32_t which = 0; napi_get_value_int32(env, argv[3], &which);
    napi_value out[2]; atto_status st;
    if (which == 0) { int64_t v = 0; st = atto_heap_get_i64(s, t, off, &v); napi_create_bigint_int64(env, v, &out[1]); }
    else if (which == 1) { double v = 0; st = atto_heap_get_f64(s, t, off, &v); napi_create_double(env, v, &out[1]); }
    else { uint8_t v = 0; st = atto_heap_get_bool(s, t, off, &v); napi_get_boolean(env, v != 0, &out[1]); }
    out[0] = num(env, st);
    return tuple(env, out, 2);
}
static napi_value f_heap_set(napi_env env, napi_callback_info info) {
    ARGS(5);
    atto_system *s = SYS(env, argv[0]); atto_turn_id t = get_big(env, argv[1]); uint32_t off = get_u32(env, argv[2]);
    int32_t which = 0; napi_get_value_int32(env, argv[3], &which);
    if (which == 0) {
        int64_t v = 0; bool lossless; napi_valuetype ty; napi_typeof(env, argv[4], &ty);
        if (ty == napi_bigint) napi_get_value_bigint_int64(env, argv[4], &v, &lossless);
        else napi_get_value_int64(env, argv[4], &v);
        return num(env, atto_heap_set_i64(s, t, off, v));
    }
    if (which == 1) return num(env, atto_heap_set_f64(s, t, off, get_f64(env, argv[4])));
    uint32_t b = 0; napi_get_value_uint32(env, argv[4], &b);
    return num(env, atto_heap_set_bool(s, t, off, b > 255 ? 255 : (uint8_t)b));
}
static napi_value f_heap_alloc(napi_env env, napi_callback_info info) {
    ARGS(3); uint32_t o = 0;
    atto_status st = atto_heap_alloc(SYS(env, argv[0]), get_big(env, argv[1]), get_u32(env, argv[2]), &o);
    napi_value out[2] = {num(env, st), num(env, (int32_t)o)};
    return tuple(env, out, 2);
}
static napi_value f_heap_read(napi_env env, napi_callback_info info) {
    ARGS(4); uint32_t n = get_u32(env, argv[3]); uint8_t *b = malloc(n ? n : 1);
    atto_status st = atto_heap_read(SYS(env, argv[0]), get_big(env, argv[1]), get_u32(env, argv[2]), b, n);
    napi_value out[2] = {num(env, st), buffer(env, b, st == ATTO_OK ? n : 0)};
    free(b);
    return tuple(env, out, 2);
}
static napi_value f_heap_write(napi_env env, napi_callback_info info) {
    ARGS(4); uint8_t *d; uint32_t n; get_bytes(env, argv[3], &d, &n);
    return num(env, atto_heap_write(SYS(env, argv[0]), get_big(env, argv[1]), get_u32(env, argv[2]), d, n));
}
static napi_value f_turn_ticket(napi_env env, napi_callback_info info) {
    ARGS(2); atto_ticket_id k = 0;
    atto_status st = atto_turn_ticket(SYS(env, argv[0]), get_big(env, argv[1]), &k);
    napi_value out[2] = {num(env, st), big(env, k)};
    return tuple(env, out, 2);
}
static napi_value f_wake(napi_env env, napi_callback_info info) {
    ARGS(4);
    char *type = get_str(env, argv[2]); uint8_t *d; uint32_t n; get_bytes(env, argv[3], &d, &n);
    atto_status st = atto_wake(SYS(env, argv[0]), get_big(env, argv[1]), type, d, n);
    free(type);
    return num(env, st);
}
static napi_value f_ticket_cancel(napi_env env, napi_callback_info info) {
    ARGS(2); return num(env, atto_ticket_cancel(SYS(env, argv[0]), get_big(env, argv[1])));
}

#ifdef NATIVE_IMAGES
static void image_finalize(napi_env env, void *data, void *hint) { (void)env; (void)hint; atto_native_image_release(data); }
static atto_native_image *IMAGE(napi_env env, napi_value v) { void *p = NULL; napi_get_value_external(env, v, &p); return p; }

/* (path, sha256 | undefined, actorType) -> [status, image] */
static napi_value f_native_image_load(napi_env env, napi_callback_info info) {
    ARGS(3);
    char *path = get_str(env, argv[0]), *type = get_str(env, argv[2]);
    uint8_t *digest; uint32_t n; get_bytes(env, argv[1], &digest, &n);
    atto_native_image *image = NULL;
    atto_status st = digest && n != 32 ? ATTO_E_INVALID_ARG : atto_native_image_load(path, digest, type, &image);
    free(path); free(type);
    napi_value out[2] = {num(env, st), NULL};
    napi_get_null(env, &out[1]);
    if (st == ATTO_OK) napi_create_external(env, image, image_finalize, NULL, &out[1]);
    return tuple(env, out, 2);
}
static napi_value f_native_image_describe(napi_env env, napi_callback_info info) {
    ARGS(2); uint8_t *d; uint32_t n; get_bytes(env, argv[1], &d, &n);
    return num(env, atto_native_image_describe(IMAGE(env, argv[0]), (const char *)d, n));
}
/* (sys, image, name, message, reply | null, maxHeap, mailbox) -> [status, id] */
static napi_value f_native_spawn(napi_env env, napi_callback_info info) {
    ARGS(7);
    sys_box *b = NULL; napi_get_value_external(env, argv[0], (void **)&b);
    char *name = get_str(env, argv[2]), *message = get_str(env, argv[3]), *reply = get_str(env, argv[4]);
    const atto_native_options o = {.size = sizeof o, .mailbox_capacity = get_u32(env, argv[6]),
                                   .max_heap_bytes = get_big(env, argv[5]), .message_type = message, .reply_type = reply};
    atto_actor_id id = 0;
    atto_status st = !b || !b->s ? ATTO_E_INVALID_ARG : b->native ? ATTO_OK : atto_native_host_create(b->s, &b->native);
    if (st == ATTO_OK) st = atto_native_spawn(b->native, IMAGE(env, argv[1]), name, &o, &id);
    free(name); free(message); free(reply);
    napi_value out[2] = {num(env, st), big(env, id)};
    return tuple(env, out, 2);
}
static napi_value f_native_publish(napi_env env, napi_callback_info info) {
    ARGS(3); sys_box *b = NULL; napi_get_value_external(env, argv[0], (void **)&b);
    return num(env, atto_native_publish(b ? b->native : NULL, get_big(env, argv[1]), IMAGE(env, argv[2])));
}
static napi_value f_native_run_turn(napi_env env, napi_callback_info info) {
    ARGS(2); sys_box *b = NULL; napi_get_value_external(env, argv[0], (void **)&b);
    return num(env, atto_native_run_turn(b ? b->native : NULL, get_big(env, argv[1])));
}
#endif

#define EXPORT(name, fn) { name, 0, fn, 0, 0, 0, napi_default, 0 }
static napi_value init(napi_env env, napi_value exports) {
    napi_property_descriptor d[] = {
        EXPORT("abiVersion", f_abi_version), EXPORT("systemCreate", f_system_create),
        EXPORT("systemDestroy", f_system_destroy), EXPORT("systemStats", f_system_stats),
        EXPORT("protocolCreate", f_protocol_create), EXPORT("protocolReceives", f_protocol_receives),
        EXPORT("protocolSends", f_protocol_sends), EXPORT("protocolAnswers", f_protocol_answers), EXPORT("protocolState", f_protocol_state),
        EXPORT("protocolField", f_protocol_field), EXPORT("actorSpawn", f_actor_spawn),
        EXPORT("actorStop", f_actor_stop), EXPORT("actorState", f_actor_state),
        EXPORT("actorUpgrade", f_actor_upgrade), EXPORT("actorUpgradeLimit", f_actor_upgrade_limit), EXPORT("actorAbiJson", f_actor_abi_json),
        EXPORT("send", f_send), EXPORT("nextTurn", f_next_turn), EXPORT("turnOpen", f_turn_open),
        EXPORT("turnSend", f_turn_send), EXPORT("turnEnd", f_turn_end), EXPORT("hostRecv", f_host_recv),
        EXPORT("nextControl", f_next_control), EXPORT("heapGet", f_heap_get), EXPORT("heapSet", f_heap_set),
        EXPORT("heapAlloc", f_heap_alloc), EXPORT("heapRead", f_heap_read), EXPORT("heapWrite", f_heap_write),
        EXPORT("turnTicket", f_turn_ticket), EXPORT("wake", f_wake), EXPORT("ticketCancel", f_ticket_cancel),
        EXPORT("protocolOnStart", f_protocol_on_start), EXPORT("protocolOnStop", f_protocol_on_stop),
        EXPORT("valueValidate", f_value_validate), EXPORT("ask", f_ask), EXPORT("askPoll", f_ask_poll),
        EXPORT("askCancel", f_ask_cancel), EXPORT("turnReply", f_turn_reply),
#ifdef NATIVE_IMAGES
        EXPORT("nativeImageLoad", f_native_image_load), EXPORT("nativeImageDescribe", f_native_image_describe),
        EXPORT("nativeSpawn", f_native_spawn), EXPORT("nativePublish", f_native_publish),
        EXPORT("nativeRunTurn", f_native_run_turn),
#endif
    };
    napi_define_properties(env, exports, sizeof d / sizeof d[0], d);
    return exports;
}
NAPI_MODULE(NODE_GYP_MODULE_NAME, init)
