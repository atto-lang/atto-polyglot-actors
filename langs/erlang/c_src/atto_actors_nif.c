/* Erlang NIF over atto/actor.h and atto/native_image.h. Every core call is short and
 * non-blocking (the core holds one mutex for microseconds), so these run on normal
 * schedulers. Loading an image and running compiled actors use dirty schedulers.
 * Returns ok | {ok, ...} | {error, Status}. Ids are integers (u64), payloads binaries. */
#include <erl_nif.h>
#include <string.h>
#include "atto/actor.h"
#include "atto/native_image.h"

static ErlNifResourceType *SYS_RT, *PROTO_RT, *IMAGE_RT;
static ErlNifMutex *HOST_LOCK; /* guards creation of sys_res.native */
/* native: runs compiled Atto actors in s. Always destroyed before s. */
typedef struct { atto_system *s; atto_native_host *native; } sys_res;
typedef struct { atto_native_image *image; } image_res;
typedef struct { atto_protocol *p; } proto_res;

static ERL_NIF_TERM A_OK, A_ERROR, A_TRUE, A_FALSE, A_IDLE;

static void sys_close(sys_res *r) {
    atto_native_host_destroy(r->native); r->native = NULL;
    atto_system_destroy(r->s); r->s = NULL;
}
static void sys_dtor(ErlNifEnv *env, void *obj) { (void)env; sys_close(obj); }
static void image_dtor(ErlNifEnv *env, void *obj) { (void)env; image_res *r = obj; atto_native_image_release(r->image); }
static void proto_dtor(ErlNifEnv *env, void *obj) { (void)env; proto_res *r = obj; atto_protocol_destroy(r->p); r->p = NULL; }

static int load(ErlNifEnv *env, void **priv, ERL_NIF_TERM info) {
    (void)priv; (void)info;
    SYS_RT = enif_open_resource_type(env, NULL, "atto_system", sys_dtor, ERL_NIF_RT_CREATE, NULL);
    PROTO_RT = enif_open_resource_type(env, NULL, "atto_protocol", proto_dtor, ERL_NIF_RT_CREATE, NULL);
    IMAGE_RT = enif_open_resource_type(env, NULL, "atto_native_image", image_dtor, ERL_NIF_RT_CREATE, NULL);
    HOST_LOCK = enif_mutex_create("atto_native_host");
    A_OK = enif_make_atom(env, "ok"); A_ERROR = enif_make_atom(env, "error");
    A_TRUE = enif_make_atom(env, "true"); A_FALSE = enif_make_atom(env, "false");
    A_IDLE = enif_make_atom(env, "idle");
    return SYS_RT && PROTO_RT && IMAGE_RT && HOST_LOCK ? 0 : 1;
}

static ERL_NIF_TERM status(ErlNifEnv *env, atto_status st) {
    return st == ATTO_OK ? A_OK : enif_make_tuple2(env, A_ERROR, enif_make_int(env, st));
}
static ERL_NIF_TERM ok2(ErlNifEnv *env, ERL_NIF_TERM v) { return enif_make_tuple2(env, A_OK, v); }
static ERL_NIF_TERM u64(ErlNifEnv *env, uint64_t v) { return enif_make_uint64(env, v); }
static ERL_NIF_TERM bin(ErlNifEnv *env, const void *d, size_t n) {
    ERL_NIF_TERM t; unsigned char *p = enif_make_new_binary(env, n, &t); if (n) memcpy(p, d, n); return t;
}

static int get_sys(ErlNifEnv *env, ERL_NIF_TERM t, atto_system **out) {
    sys_res *r; if (!enif_get_resource(env, t, SYS_RT, (void **)&r) || !r->s) return 0; *out = r->s; return 1;
}
static int get_proto(ErlNifEnv *env, ERL_NIF_TERM t, atto_protocol **out) {
    proto_res *r; if (!enif_get_resource(env, t, PROTO_RT, (void **)&r) || !r->p) return 0; *out = r->p; return 1;
}
/* iolist/binary -> NUL-terminated C string in buf. */
static int get_str(ErlNifEnv *env, ERL_NIF_TERM t, char *buf, size_t cap) {
    ErlNifBinary b;
    if (!enif_inspect_iolist_as_binary(env, t, &b) || b.size + 1 > cap || memchr(b.data, 0, b.size)) return 0;
    memcpy(buf, b.data, b.size); buf[b.size] = 0; return 1;
}
#define U64(i, v) ErlNifUInt64 v; if (!enif_get_uint64(env, argv[i], &v)) return enif_make_badarg(env)
#define U32(i, v) unsigned v; if (!enif_get_uint(env, argv[i], &v)) return enif_make_badarg(env)
#define SYS(i, v) atto_system *v; if (!get_sys(env, argv[i], &v)) return enif_make_badarg(env)
#define PROTO(i, v) atto_protocol *v; if (!get_proto(env, argv[i], &v)) return enif_make_badarg(env)
#define STR(i, v) char v[512]; if (!get_str(env, argv[i], v, sizeof v)) return enif_make_badarg(env)
#define BIN(i, v) ErlNifBinary v; if (!enif_inspect_iolist_as_binary(env, argv[i], &v)) return enif_make_badarg(env)

static ERL_NIF_TERM n_abi_version(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; (void)argv; return enif_make_uint(env, atto_abi_version());
}
static ERL_NIF_TERM n_system_create(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; U32(0, abi); STR(1, sub); U64(2, budget);
    atto_system *s = NULL;
    atto_status st = atto_system_create(abi, sub, budget, &s);
    if (st != ATTO_OK) return status(env, st);
    sys_res *r = enif_alloc_resource(SYS_RT, sizeof *r); r->s = s; r->native = NULL;
    ERL_NIF_TERM t = enif_make_resource(env, r); enif_release_resource(r);
    return ok2(env, t);
}
static ERL_NIF_TERM n_system_destroy(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; sys_res *r;
    if (!enif_get_resource(env, argv[0], SYS_RT, (void **)&r)) return enif_make_badarg(env);
    sys_close(r);
    return A_OK;
}
static ERL_NIF_TERM n_system_stats(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); uint64_t res = 0, com = 0; uint32_t live = 0;
    atto_status st = atto_system_stats(s, &res, &com, &live);
    return st ? status(env, st) : enif_make_tuple4(env, A_OK, u64(env, res), u64(env, com), enif_make_uint(env, live));
}
static ERL_NIF_TERM n_protocol_create(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; (void)argv; atto_protocol *p = NULL;
    atto_status st = atto_protocol_create(&p);
    if (st != ATTO_OK) return status(env, st);
    proto_res *r = enif_alloc_resource(PROTO_RT, sizeof *r); r->p = p;
    ERL_NIF_TERM t = enif_make_resource(env, r); enif_release_resource(r);
    return ok2(env, t);
}
static ERL_NIF_TERM n_protocol_receives(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; PROTO(0, p); STR(1, ty); STR(2, k); return status(env, atto_protocol_receives(p, ty, k));
}
static ERL_NIF_TERM n_protocol_sends(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; PROTO(0, p); STR(1, ty); STR(2, k); return status(env, atto_protocol_sends(p, ty, k));
}
static ERL_NIF_TERM n_protocol_answers(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; PROTO(0, p); STR(1, request); STR(2, answer); return status(env, atto_protocol_answers(p, request, answer));
}
static ERL_NIF_TERM n_protocol_state(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; PROTO(0, p); U32(1, v); return status(env, atto_protocol_state(p, v));
}
static ERL_NIF_TERM n_protocol_field(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; PROTO(0, p); STR(1, n); STR(2, k); U32(3, off); return status(env, atto_protocol_field(p, n, k, off));
}
static ERL_NIF_TERM n_protocol_on_start(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; PROTO(0, p); STR(1, k); return status(env, atto_protocol_on_start(p, k));
}
static ERL_NIF_TERM n_protocol_on_stop(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; PROTO(0, p); return status(env, atto_protocol_on_stop(p));
}
static ERL_NIF_TERM n_value_validate(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; BIN(0, b); return status(env, atto_value_validate(b.data, (uint32_t)b.size));
}
/* actor_spawn(Sys, Name, Proto, Init, MaxHeap, Mailbox) */
static ERL_NIF_TERM n_actor_spawn(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); STR(1, name); PROTO(2, p); BIN(3, init); U64(4, heap); U32(5, mbox);
    atto_actor_id id = 0;
    atto_status st = atto_actor_spawn(s, name, "erlang", p, init.data, (uint32_t)init.size, heap, mbox, &id);
    return st ? status(env, st) : ok2(env, u64(env, id));
}
static ERL_NIF_TERM n_actor_stop(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, a); return status(env, atto_actor_stop(s, a));
}
static ERL_NIF_TERM n_actor_state(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, a); int32_t v = 0;
    atto_status st = atto_actor_state(s, a, &v);
    return st ? status(env, st) : ok2(env, enif_make_int(env, v));
}
static ERL_NIF_TERM n_actor_upgrade(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, a); PROTO(2, p); return status(env, atto_actor_upgrade(s, a, p));
}
static ERL_NIF_TERM n_actor_upgrade_limit(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, a);
    ErlNifSInt64 wait_ms; if (!enif_get_int64(env, argv[2], &wait_ms)) return enif_make_badarg(env);
    return status(env, atto_actor_upgrade_limit(s, a, wait_ms));
}
static ERL_NIF_TERM n_actor_abi_json(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, a); uint32_t n = 0;
    atto_status st = atto_actor_abi_json(s, a, NULL, 0, &n);
    if (st != ATTO_E_BUFFER) return status(env, st);
    ERL_NIF_TERM t; unsigned char *p = enif_make_new_binary(env, n + 1, &t);
    st = atto_actor_abi_json(s, a, (char *)p, n + 1, &n);
    if (st != ATTO_OK) return status(env, st);
    return ok2(env, enif_make_sub_binary(env, t, 0, n));
}
static ERL_NIF_TERM n_send(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, to); STR(2, ty); BIN(3, b);
    return status(env, atto_send(s, to, ty, b.data, (uint32_t)b.size));
}
static ERL_NIF_TERM n_ask(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, to); STR(2, ty); BIN(3, b); atto_ask_id k = 0;
    atto_status st = atto_ask(s, to, ty, b.data, (uint32_t)b.size, &k);
    return st ? status(env, st) : ok2(env, u64(env, k));
}
/* pending | {ok, Outcome} | {ok, Type, Payload, Kind} | {error, Status} */
static ERL_NIF_TERM n_ask_poll(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, k); int32_t outcome = 0; uint32_t tl = 0, pl = 0;
    atto_status st = atto_ask_poll(s, k, &outcome, NULL, 0, &tl, NULL, 0, &pl);
    if (st == ATTO_IDLE) return enif_make_atom(env, "pending");
    if (st == ATTO_OK) return enif_make_tuple2(env, A_OK, enif_make_int(env, outcome));
    if (st != ATTO_E_BUFFER) return status(env, st);
    const char *kind = atto_ask_kind(s, k);
    if (!kind) kind = "bytes";
    char *tb = enif_alloc(tl + 1);
    ERL_NIF_TERM payload; unsigned char *pb = enif_make_new_binary(env, pl, &payload);
    st = atto_ask_poll(s, k, &outcome, tb, tl + 1, &tl, pl ? pb : NULL, pl, &pl);
    ERL_NIF_TERM type = bin(env, tb, tl);
    enif_free(tb);
    if (st) return status(env, st);
    return enif_make_tuple4(env, A_OK, type, payload, bin(env, kind, strlen(kind)));
}
static ERL_NIF_TERM n_ask_cancel(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, k); return status(env, atto_ask_cancel(s, k));
}
static ERL_NIF_TERM n_turn_reply(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, t); STR(2, ty); BIN(3, b);
    return status(env, atto_turn_reply(s, t, ty, b.data, (uint32_t)b.size));
}
static ERL_NIF_TERM n_next_turn(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); atto_turn_id t = 0;
    atto_status st = atto_next_turn(s, &t);
    if (st == ATTO_IDLE) return A_IDLE;
    return st ? status(env, st) : ok2(env, u64(env, t));
}
/* {ok, Actor, Sender, Kind, Type, Payload} */
static ERL_NIF_TERM n_turn_open(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, t);
    atto_actor_id actor, sender; int32_t kind; uint32_t tl, pl;
    atto_status st = atto_turn_info(s, t, &actor, &sender, &kind);
    if (!st) st = atto_turn_message(s, t, NULL, 0, &tl, NULL, 0, &pl);
    if (st) return status(env, st);
    char *tb = enif_alloc(tl + 1);
    ERL_NIF_TERM payload; unsigned char *pb = enif_make_new_binary(env, pl, &payload);
    st = atto_turn_message(s, t, tb, tl + 1, &tl, pl ? pb : NULL, pl, &pl);
    ERL_NIF_TERM type = bin(env, tb, tl);
    enif_free(tb);
    if (st) return status(env, st);
    ERL_NIF_TERM items[6] = {A_OK, u64(env, actor), u64(env, sender), enif_make_int(env, kind), type, payload};
    return enif_make_tuple_from_array(env, items, 6);
}
static ERL_NIF_TERM n_turn_send(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, t); U64(2, to); STR(3, ty); BIN(4, b);
    return status(env, atto_turn_send(s, t, to, ty, b.data, (uint32_t)b.size));
}
static ERL_NIF_TERM n_turn_end(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, t); int o; if (!enif_get_int(env, argv[2], &o)) return enif_make_badarg(env);
    return status(env, atto_turn_end(s, t, o));
}
static ERL_NIF_TERM n_host_recv(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); atto_actor_id sender = 0; uint32_t tl = 0, pl = 0;
    atto_status st = atto_host_recv(s, &sender, NULL, 0, &tl, NULL, 0, &pl);
    if (st == ATTO_IDLE) return A_IDLE;
    if (st != ATTO_E_BUFFER) return status(env, st);
    char *tb = enif_alloc(tl + 1);
    ERL_NIF_TERM payload; unsigned char *pb = enif_make_new_binary(env, pl, &payload);
    st = atto_host_recv(s, &sender, tb, tl + 1, &tl, pl ? pb : NULL, pl, &pl);
    ERL_NIF_TERM type = bin(env, tb, tl);
    enif_free(tb);
    if (st) return status(env, st);
    return enif_make_tuple4(env, A_OK, u64(env, sender), type, payload);
}
static ERL_NIF_TERM n_next_control(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); atto_actor_id a; int32_t k, d;
    atto_status st = atto_next_control(s, &a, &k, &d);
    if (st == ATTO_IDLE) return A_IDLE;
    return st ? status(env, st) : enif_make_tuple4(env, A_OK, u64(env, a), enif_make_int(env, k), enif_make_int(env, d));
}
static ERL_NIF_TERM n_heap_get(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, t); U32(2, off); U32(3, which);
    atto_status st;
    if (which == 0) { int64_t v; st = atto_heap_get_i64(s, t, off, &v); return st ? status(env, st) : ok2(env, enif_make_int64(env, v)); }
    if (which == 1) { double v; st = atto_heap_get_f64(s, t, off, &v); return st ? status(env, st) : ok2(env, enif_make_double(env, v)); }
    uint8_t v; st = atto_heap_get_bool(s, t, off, &v);
    return st ? status(env, st) : ok2(env, v ? A_TRUE : A_FALSE);
}
static ERL_NIF_TERM n_heap_set(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, t); U32(2, off); U32(3, which);
    if (which == 0) { ErlNifSInt64 v; if (!enif_get_int64(env, argv[4], &v)) return enif_make_badarg(env); return status(env, atto_heap_set_i64(s, t, off, v)); }
    if (which == 1) {
        double v; long iv;
        if (!enif_get_double(env, argv[4], &v)) { if (!enif_get_long(env, argv[4], &iv)) return enif_make_badarg(env); v = (double)iv; }
        return status(env, atto_heap_set_f64(s, t, off, v));
    }
    return status(env, atto_heap_set_bool(s, t, off, enif_is_identical(argv[4], A_TRUE) ? 1 : 0));
}
static ERL_NIF_TERM n_turn_ticket(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, t); atto_ticket_id k = 0;
    atto_status st = atto_turn_ticket(s, t, &k);
    return st ? status(env, st) : ok2(env, u64(env, k));
}
static ERL_NIF_TERM n_wake(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, k); STR(2, ty); BIN(3, b);
    return status(env, atto_wake(s, k, ty, b.data, (uint32_t)b.size));
}
static ERL_NIF_TERM n_ticket_cancel(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; SYS(0, s); U64(1, k); return status(env, atto_ticket_cancel(s, k));
}

/* native_image_load(Path, Sha256 | <<>>, ActorType) */
static ERL_NIF_TERM n_native_image_load(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; BIN(1, digest); STR(2, type);
    char path[4096]; if (!get_str(env, argv[0], path, sizeof path)) return enif_make_badarg(env);
    if (digest.size != 0 && digest.size != 32) return enif_make_badarg(env);
    atto_native_image *image = NULL;
    atto_status st = atto_native_image_load(path, digest.size ? digest.data : NULL, type, &image);
    if (st != ATTO_OK) return status(env, st);
    image_res *r = enif_alloc_resource(IMAGE_RT, sizeof *r); r->image = image;
    ERL_NIF_TERM t = enif_make_resource(env, r); enif_release_resource(r);
    return ok2(env, t);
}
#define IMAGE(i, v) image_res *v; if (!enif_get_resource(env, argv[i], IMAGE_RT, (void **)&v)) return enif_make_badarg(env)
#define OPEN_SYS(i, v) sys_res *v; if (!enif_get_resource(env, argv[i], SYS_RT, (void **)&v) || !v->s) return enif_make_badarg(env)
static ERL_NIF_TERM n_native_image_describe(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; IMAGE(0, image); BIN(1, text);
    return status(env, atto_native_image_describe(image->image, (const char *)text.data, (uint32_t)text.size));
}
/* native_spawn(Sys, Image, Name, Message, Reply | <<>>, MaxHeap, Mailbox) */
static ERL_NIF_TERM n_native_spawn(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; OPEN_SYS(0, r); IMAGE(1, image); STR(2, name); STR(3, message); STR(4, reply); U64(5, heap); U32(6, mbox);
    const atto_native_options o = {.size = sizeof o, .mailbox_capacity = mbox, .max_heap_bytes = heap,
                                   .message_type = message, .reply_type = reply[0] ? reply : NULL};
    enif_mutex_lock(HOST_LOCK);
    atto_status st = r->native ? ATTO_OK : atto_native_host_create(r->s, &r->native);
    enif_mutex_unlock(HOST_LOCK);
    atto_actor_id id = 0;
    if (st == ATTO_OK) st = atto_native_spawn(r->native, image->image, name, &o, &id);
    return st ? status(env, st) : ok2(env, u64(env, id));
}
static ERL_NIF_TERM n_native_publish(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; OPEN_SYS(0, r); U64(1, a); IMAGE(2, image);
    return status(env, atto_native_publish(r->native, a, image->image));
}
static ERL_NIF_TERM n_native_run_turn(ErlNifEnv *env, int argc, const ERL_NIF_TERM argv[]) {
    (void)argc; OPEN_SYS(0, r); U64(1, t);
    return status(env, atto_native_run_turn(r->native, t));
}

static ErlNifFunc funcs[] = {
    {"native_image_load", 3, n_native_image_load, ERL_NIF_DIRTY_JOB_IO_BOUND},
    {"native_image_describe", 2, n_native_image_describe, 0},
    {"native_spawn", 7, n_native_spawn, ERL_NIF_DIRTY_JOB_CPU_BOUND},
    {"native_publish", 3, n_native_publish, 0},
    {"native_run_turn", 2, n_native_run_turn, ERL_NIF_DIRTY_JOB_CPU_BOUND},
    {"abi_version", 0, n_abi_version, 0}, {"system_create", 3, n_system_create, 0},
    {"system_destroy", 1, n_system_destroy, 0}, {"system_stats", 1, n_system_stats, 0},
    {"protocol_create", 0, n_protocol_create, 0}, {"protocol_receives", 3, n_protocol_receives, 0},
    {"protocol_sends", 3, n_protocol_sends, 0}, {"protocol_state", 2, n_protocol_state, 0},
    {"protocol_answers", 3, n_protocol_answers, 0},
    {"protocol_field", 4, n_protocol_field, 0}, {"actor_spawn", 6, n_actor_spawn, 0},
    {"protocol_on_start", 2, n_protocol_on_start, 0}, {"protocol_on_stop", 1, n_protocol_on_stop, 0},
    {"value_validate", 1, n_value_validate, 0}, {"ask", 4, n_ask, 0}, {"ask_poll", 2, n_ask_poll, 0},
    {"ask_cancel", 2, n_ask_cancel, 0}, {"turn_reply", 4, n_turn_reply, 0},
    {"actor_stop", 2, n_actor_stop, 0}, {"actor_state", 2, n_actor_state, 0},
    {"actor_upgrade", 3, n_actor_upgrade, 0}, {"actor_upgrade_limit", 3, n_actor_upgrade_limit, 0},
    {"actor_abi_json", 2, n_actor_abi_json, 0},
    {"send", 4, n_send, 0}, {"next_turn", 1, n_next_turn, 0}, {"turn_open", 2, n_turn_open, 0},
    {"turn_send", 5, n_turn_send, 0}, {"turn_end", 3, n_turn_end, 0}, {"host_recv", 1, n_host_recv, 0},
    {"next_control", 1, n_next_control, 0}, {"heap_get", 4, n_heap_get, 0}, {"heap_set", 5, n_heap_set, 0},
    {"turn_ticket", 2, n_turn_ticket, 0}, {"wake", 4, n_wake, 0}, {"ticket_cancel", 2, n_ticket_cancel, 0},
};

ERL_NIF_INIT(atto_actors_nif, funcs, load, NULL, NULL, NULL)
