/*
 * actor.c — reference native implementation of atto/actor.h (ABI v1 candidate).
 *
 * Design notes
 *   - One mutex per system guards everything. Correct first; sharding later.
 *   - Actors live in slots. Ids carry (slot+1, generation); a reused slot bumps
 *     the generation so old ids fail with ATTO_E_STALE. A generation that would
 *     wrap retires the slot permanently (no ABA).
 *   - Each actor owns a private heap: a byte arena committed on demand up to
 *     max_heap_bytes, addressed by Offset32. It is scrubbed before it is freed.
 *   - Turns are pulled by bindings (atto_next_turn); the runtime never calls
 *     guest code. Sends inside a turn are staged and published on ATTO_OK only.
 */
#define ATTO_ACTOR_BUILD 1
#ifndef _POSIX_C_SOURCE
#  define _POSIX_C_SOURCE 200809L   /* clock_gettime */
#endif
#include "atto/actor.h"

#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  include <windows.h>
typedef SRWLOCK atto_mutex;
#  define MUTEX_INIT(m)    InitializeSRWLock(m)
#  define MUTEX_LOCK(m)    AcquireSRWLockExclusive(m)
#  define MUTEX_UNLOCK(m)  ReleaseSRWLockExclusive(m)
#  define MUTEX_DESTROY(m) ((void)0)
#else
#  include <pthread.h>
#  include <time.h>
typedef pthread_mutex_t atto_mutex;
#  define MUTEX_INIT(m)    pthread_mutex_init((m), NULL)
#  define MUTEX_LOCK(m)    pthread_mutex_lock(m)
#  define MUTEX_UNLOCK(m)  pthread_mutex_unlock(m)
#  define MUTEX_DESTROY(m) pthread_mutex_destroy(m)
#endif

#define DEFAULT_MAILBOX   1024u
#define MAX_SLOTS         ((1u << 24) - 1u)
#ifndef REUSE_THRESHOLD                  /* tests lower it */
#  define REUSE_THRESHOLD 4096u          /* keep tombstones observable until this many slots */
#endif
#define MAX_TYPE_NAME     128u
#define MAX_LABEL         256u
#define TURN_SEQ_MASK     ((((uint64_t)1) << 40) - 1u)

/* ------------------------------------------------------------------ utils */

/* Milliseconds on a clock that never goes back. */
#ifdef NOW_MS                            /* a test brings its own clock */
uint64_t NOW_MS(void);
#else
#  define NOW_MS now_ms
static uint64_t now_ms(void) {
#  if defined(_WIN32)
    return GetTickCount64();
#  else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
#  endif
}
#endif

static void scrub(void *p, size_t n) {
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (n--) *v++ = 0;
}

static char *dupstr(const char *s) {
    size_t n = strlen(s) + 1;
    char *d = (char *)malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

static int utf8_valid(const uint8_t *s, uint32_t n) {
    uint32_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        uint32_t need; uint32_t cp;
        if (c < 0x80) { i++; continue; }
        else if ((c & 0xE0) == 0xC0) { need = 1; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { need = 2; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { need = 3; cp = c & 0x07; }
        else return 0;
        if ((uint64_t)i + need >= (uint64_t)n) return 0; /* truncated sequence */
        for (uint32_t k = 1; k <= need; k++) {
            if ((s[i + k] & 0xC0) != 0x80) return 0;
            cp = (cp << 6) | (s[i + k] & 0x3F);
        }
        if ((need == 1 && cp < 0x80) || (need == 2 && cp < 0x800) || (need == 3 && cp < 0x10000)) return 0;
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
        i += need + 1;
    }
    return 1;
}

static int label_valid(const char *s) {
    if (!s) return 0;
    size_t n = strlen(s);
    return n > 0 && n <= MAX_LABEL && utf8_valid((const uint8_t *)s, (uint32_t)n);
}

static int ident_valid(const char *s) {
    if (!s || !*s) return 0;
    size_t n = strlen(s);
    if (n > MAX_TYPE_NAME) return 0;
    char c = s[0];
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_')) return 0;
    for (size_t i = 1; i < n; i++) {
        c = s[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.'))
            return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ scalar interchange */

void atto_encode_i64(int64_t value, uint8_t out[8]) {
    uint64_t u = (uint64_t)value;
    for (int i = 0; i < 8; i++) out[i] = (uint8_t)(u >> (8 * i));
}

int64_t atto_decode_i64(const uint8_t in[8]) {
    uint64_t u = 0;
    for (int i = 0; i < 8; i++) u |= (uint64_t)in[i] << (8 * i);
    return (int64_t)u;
}

static uint64_t f64_bits(double v) {
    uint64_t u;
    memcpy(&u, &v, 8);
    if ((u & 0x7ff0000000000000ull) == 0x7ff0000000000000ull && (u & 0x000fffffffffffffull))
        u = 0x7ff8000000000000ull; /* canonical NaN */
    return u;
}

void atto_encode_f64(double value, uint8_t out[8]) {
    uint64_t u = f64_bits(value);
    for (int i = 0; i < 8; i++) out[i] = (uint8_t)(u >> (8 * i));
}

double atto_decode_f64(const uint8_t in[8]) {
    uint64_t u = 0;
    for (int i = 0; i < 8; i++) u |= (uint64_t)in[i] << (8 * i);
    if ((u & 0x7ff0000000000000ull) == 0x7ff0000000000000ull && (u & 0x000fffffffffffffull))
        u = 0x7ff8000000000000ull;
    double d;
    memcpy(&d, &u, 8);
    return d;
}

/* ------------------------------------------------------------------ status */

const char *atto_status_name(atto_status s) {
    switch (s) {
    case ATTO_OK: return "ATTO_OK";
    case ATTO_IDLE: return "ATTO_IDLE";
    case ATTO_E_INVALID_ARG: return "ATTO_E_INVALID_ARG";
    case ATTO_E_ABI_MISMATCH: return "ATTO_E_ABI_MISMATCH";
    case ATTO_E_NO_SUCH_ACTOR: return "ATTO_E_NO_SUCH_ACTOR";
    case ATTO_E_STALE: return "ATTO_E_STALE";
    case ATTO_E_NOT_IN_TURN: return "ATTO_E_NOT_IN_TURN";
    case ATTO_E_PROTOCOL: return "ATTO_E_PROTOCOL";
    case ATTO_E_PAYLOAD: return "ATTO_E_PAYLOAD";
    case ATTO_E_BUDGET: return "ATTO_E_BUDGET";
    case ATTO_E_ADMISSION: return "ATTO_E_ADMISSION";
    case ATTO_E_BOUNDS: return "ATTO_E_BOUNDS";
    case ATTO_E_MAILBOX_FULL: return "ATTO_E_MAILBOX_FULL";
    case ATTO_E_BUFFER: return "ATTO_E_BUFFER";
    case ATTO_E_TICKET: return "ATTO_E_TICKET";
    case ATTO_E_STATE: return "ATTO_E_STATE";
    case ATTO_E_GUEST_FAULT: return "ATTO_E_GUEST_FAULT";
    case ATTO_E_NO_MEMORY: return "ATTO_E_NO_MEMORY";
    case ATTO_E_NO_REPLY: return "ATTO_E_NO_REPLY";
    case ATTO_E_TIMEOUT: return "ATTO_E_TIMEOUT";
    default: return "ATTO_E_UNKNOWN";
    }
}

uint32_t atto_abi_version(void) { return (ATTO_ABI_MAJOR << 16) | ATTO_ABI_MINOR; }

/* ------------------------------------------------------------------ protocol */

enum { K_UNIT, K_BOOL, K_I64, K_F64, K_UTF8, K_BYTES, K_VALUE, K_COUNT };
static const char *const KIND_NAMES[] = {"unit", "bool", "i64", "f64", "utf8", "bytes", "value"};

static int kind_parse(const char *s) {
    if (!s) return -1;
    for (int i = 0; i < K_COUNT; i++) if (strcmp(s, KIND_NAMES[i]) == 0) return i;
    return -1;
}

/* ------------------------------------------------------------------ structured values
 * Canonical, self-describing, copy-only encoding (see ATTO_VALUE_* in actor.h):
 *   tag u8, then: nil -; bool u8 (0|1); i64/f64/actor 8 bytes LE;
 *   str/bytes u32 LE length + bytes (str is UTF-8); list u32 count + items;
 *   map u32 count + (u32 key length, UTF-8 key, value)*, keys strictly ascending
 *   by bytes, so equal values have equal encodings. Depth <= ATTO_VALUE_MAX_DEPTH.
 * Validation walks every byte; f64 NaNs are canonicalised in the delivered copy. */

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int value_walk(const uint8_t *p, uint8_t *w, uint32_t n, uint32_t *pos, int depth) {
    if (depth > ATTO_VALUE_MAX_DEPTH || *pos >= n) return 0;
    uint8_t tag = p[(*pos)++];
    uint32_t len;
    switch (tag) {
    case ATTO_VALUE_NIL:
        return 1;
    case ATTO_VALUE_BOOL:
        if (n - *pos < 1 || p[*pos] > 1) return 0;
        (*pos)++;
        return 1;
    case ATTO_VALUE_I64:
    case ATTO_VALUE_ACTOR:
        if (n - *pos < 8) return 0;
        *pos += 8;
        return 1;
    case ATTO_VALUE_F64:
        if (n - *pos < 8) return 0;
        if (w) atto_encode_f64(atto_decode_f64(p + *pos), w + *pos);
        *pos += 8;
        return 1;
    case ATTO_VALUE_STR:
    case ATTO_VALUE_BYTES:
        if (n - *pos < 4) return 0;
        len = rd32(p + *pos);
        *pos += 4;
        if (n - *pos < len) return 0;
        if (tag == ATTO_VALUE_STR && !utf8_valid(p + *pos, len)) return 0;
        *pos += len;
        return 1;
    case ATTO_VALUE_LIST:
        if (n - *pos < 4) return 0;
        len = rd32(p + *pos);
        *pos += 4;
        for (uint32_t i = 0; i < len; i++)          /* each item consumes >= 1 byte: bounded by n */
            if (!value_walk(p, w, n, pos, depth + 1)) return 0;
        return 1;
    case ATTO_VALUE_MAP: {
        if (n - *pos < 4) return 0;
        len = rd32(p + *pos);
        *pos += 4;
        const uint8_t *prev = NULL;
        uint32_t prev_len = 0;
        for (uint32_t i = 0; i < len; i++) {
            if (n - *pos < 4) return 0;
            uint32_t kl = rd32(p + *pos);
            *pos += 4;
            if (n - *pos < kl || !utf8_valid(p + *pos, kl)) return 0;
            const uint8_t *k = p + *pos;
            if (prev) {
                int c = memcmp(prev, k, prev_len < kl ? prev_len : kl);
                if (c > 0 || (c == 0 && prev_len >= kl)) return 0;   /* unsorted or duplicate key */
            }
            prev = k;
            prev_len = kl;
            *pos += kl;
            if (!value_walk(p, w, n, pos, depth + 1)) return 0;
        }
        return 1;
    }
    default:
        return 0;
    }
}

static int value_valid(const uint8_t *p, uint8_t *w, uint32_t n) {
    uint32_t pos = 0;
    return p && value_walk(p, w, n, &pos, 0) && pos == n;
}

atto_status atto_value_validate(const uint8_t *buf, uint32_t len) {
    return value_valid(buf, NULL, len) ? ATTO_OK : ATTO_E_PAYLOAD;
}

typedef struct { char *name; int kind; } entry_t;
typedef struct { char *name; int kind; uint32_t offset; } field_t;

typedef struct { entry_t *v; uint32_t n, cap; } entries_t;

typedef struct { uint32_t request, answer; } answer_t;   /* indexes into recv and send */

struct atto_protocol {
    entries_t recv, send;
    answer_t *answers;
    uint32_t nanswers, capanswers;
    uint32_t schema_version;
    int has_start, start_kind, has_stop;
    field_t *fields;
    uint32_t nfields, capfields;
};

static const entry_t *entries_find(const entries_t *e, const char *name) {
    for (uint32_t i = 0; i < e->n; i++) if (strcmp(e->v[i].name, name) == 0) return &e->v[i];
    return NULL;
}

static atto_status entries_add(entries_t *e, const char *name, int kind) {
    if (entries_find(e, name)) return ATTO_E_INVALID_ARG;
    if (e->n == e->cap) {
        uint32_t nc = e->cap ? e->cap * 2 : 4;
        entry_t *nv = (entry_t *)realloc(e->v, nc * sizeof(entry_t));
        if (!nv) return ATTO_E_NO_MEMORY;
        e->v = nv; e->cap = nc;
    }
    char *d = dupstr(name);
    if (!d) return ATTO_E_NO_MEMORY;
    e->v[e->n].name = d;
    e->v[e->n].kind = kind;
    e->n++;
    return ATTO_OK;
}

static void entries_free(entries_t *e) {
    for (uint32_t i = 0; i < e->n; i++) free(e->v[i].name);
    free(e->v);
    e->v = NULL; e->n = e->cap = 0;
}

atto_status atto_protocol_create(atto_protocol **out) {
    if (!out) return ATTO_E_INVALID_ARG;
    atto_protocol *p = (atto_protocol *)calloc(1, sizeof *p);
    if (!p) return ATTO_E_NO_MEMORY;
    p->schema_version = 1;
    *out = p;
    return ATTO_OK;
}

void atto_protocol_destroy(atto_protocol *p) {
    if (!p) return;
    entries_free(&p->recv);
    entries_free(&p->send);
    free(p->answers);
    for (uint32_t i = 0; i < p->nfields; i++) free(p->fields[i].name);
    free(p->fields);
    free(p);
}

static atto_status protocol_entry(entries_t *e, const char *type, const char *kind) {
    if (!ident_valid(type)) return ATTO_E_INVALID_ARG;
    int k = kind_parse(kind);
    if (k < 0) return ATTO_E_INVALID_ARG;
    return entries_add(e, type, k);
}

atto_status atto_protocol_receives(atto_protocol *p, const char *type, const char *kind) {
    if (!p) return ATTO_E_INVALID_ARG;
    return protocol_entry(&p->recv, type, kind);
}

atto_status atto_protocol_sends(atto_protocol *p, const char *type, const char *kind) {
    if (!p) return ATTO_E_INVALID_ARG;
    return protocol_entry(&p->send, type, kind);
}

static int answers(const atto_protocol *p, const entry_t *request, const entry_t *answer) {
    for (uint32_t i = 0; i < p->nanswers; i++)
        if (&p->recv.v[p->answers[i].request] == request && &p->send.v[p->answers[i].answer] == answer) return 1;
    return 0;
}

static uint32_t count_answers(const atto_protocol *p, const entry_t *request) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < p->nanswers; i++) n += &p->recv.v[p->answers[i].request] == request;
    return n;
}

atto_status atto_protocol_answers(atto_protocol *p, const char *request, const char *answer) {
    if (!p || !request || !answer) return ATTO_E_INVALID_ARG;
    const entry_t *r = entries_find(&p->recv, request), *s = entries_find(&p->send, answer);
    if (!r || !s || answers(p, r, s)) return ATTO_E_INVALID_ARG;
    if (p->nanswers == p->capanswers) {
        uint32_t nc = p->capanswers ? p->capanswers * 2 : 4;
        answer_t *nv = (answer_t *)realloc(p->answers, nc * sizeof(answer_t));
        if (!nv) return ATTO_E_NO_MEMORY;
        p->answers = nv; p->capanswers = nc;
    }
    p->answers[p->nanswers].request = (uint32_t)(r - p->recv.v);
    p->answers[p->nanswers].answer = (uint32_t)(s - p->send.v);
    p->nanswers++;
    return ATTO_OK;
}

atto_status atto_protocol_state(atto_protocol *p, uint32_t version) {
    if (!p || version == 0) return ATTO_E_INVALID_ARG;
    p->schema_version = version;
    return ATTO_OK;
}

atto_status atto_protocol_field(atto_protocol *p, const char *name, const char *kind, uint32_t offset) {
    if (!p || !ident_valid(name)) return ATTO_E_INVALID_ARG;
    int k = kind_parse(kind);
    if (k != K_BOOL && k != K_I64 && k != K_F64) return ATTO_E_INVALID_ARG;
    if (offset % 8 != 0 || offset > UINT32_MAX - 8) return ATTO_E_INVALID_ARG;
    for (uint32_t i = 0; i < p->nfields; i++) {
        /* every field owns one 8-byte cell */
        if (strcmp(p->fields[i].name, name) == 0 || p->fields[i].offset == offset) return ATTO_E_INVALID_ARG;
    }
    if (p->nfields == p->capfields) {
        uint32_t nc = p->capfields ? p->capfields * 2 : 4;
        field_t *nv = (field_t *)realloc(p->fields, nc * sizeof(field_t));
        if (!nv) return ATTO_E_NO_MEMORY;
        p->fields = nv; p->capfields = nc;
    }
    char *d = dupstr(name);
    if (!d) return ATTO_E_NO_MEMORY;
    p->fields[p->nfields].name = d;
    p->fields[p->nfields].kind = k;
    p->fields[p->nfields].offset = offset;
    p->nfields++;
    return ATTO_OK;
}

atto_status atto_protocol_on_start(atto_protocol *p, const char *init_kind) {
    int k = kind_parse(init_kind);
    if (!p || k < 0) return ATTO_E_INVALID_ARG;
    p->has_start = 1;
    p->start_kind = k;
    return ATTO_OK;
}

atto_status atto_protocol_on_stop(atto_protocol *p) {
    if (!p) return ATTO_E_INVALID_ARG;
    p->has_stop = 1;
    return ATTO_OK;
}

static uint64_t protocol_fields_end(const atto_protocol *p) {
    uint64_t end = 0;
    for (uint32_t i = 0; i < p->nfields; i++) {
        uint64_t e = (uint64_t)p->fields[i].offset + 8;
        if (e > end) end = e;
    }
    return end;
}

static atto_protocol *protocol_clone(const atto_protocol *src) {
    atto_protocol *p;
    if (atto_protocol_create(&p) != ATTO_OK) return NULL;
    p->schema_version = src->schema_version;
    p->has_start = src->has_start;
    p->start_kind = src->start_kind;
    p->has_stop = src->has_stop;
    for (uint32_t i = 0; i < src->recv.n; i++)
        if (entries_add(&p->recv, src->recv.v[i].name, src->recv.v[i].kind) != ATTO_OK) goto fail;
    for (uint32_t i = 0; i < src->send.n; i++)
        if (entries_add(&p->send, src->send.v[i].name, src->send.v[i].kind) != ATTO_OK) goto fail;
    for (uint32_t i = 0; i < src->nanswers; i++)
        if (atto_protocol_answers(p, src->recv.v[src->answers[i].request].name,
                                  src->send.v[src->answers[i].answer].name) != ATTO_OK) goto fail;
    for (uint32_t i = 0; i < src->nfields; i++)
        if (atto_protocol_field(p, src->fields[i].name, KIND_NAMES[src->fields[i].kind], src->fields[i].offset) != ATTO_OK)
            goto fail;
    return p;
fail:
    atto_protocol_destroy(p);
    return NULL;
}

/* ------------------------------------------------------------------ messages */

typedef struct msg {
    struct msg *next;
    struct msg *to_next, **to_at;   /* while staged: place in the target's `incoming` list */
    char *type;
    uint8_t *payload;
    uint32_t len;
    int kind;
    atto_actor_id sender;
    atto_actor_id to;
    atto_ask_id ask;          /* 0, or the host ask this message must settle */
} msg_t;

typedef struct { msg_t *head, *tail; uint32_t count; } queue_t;

static void msg_free(msg_t *m) {
    if (!m) return;
    free(m->type);
    free(m->payload);
    free(m);
}

static void q_push(queue_t *q, msg_t *m) {
    m->next = NULL;
    if (q->tail) q->tail->next = m; else q->head = m;
    q->tail = m;
    q->count++;
}

static msg_t *q_pop(queue_t *q) {
    msg_t *m = q->head;
    if (!m) return NULL;
    q->head = m->next;
    if (!q->head) q->tail = NULL;
    q->count--;
    m->next = NULL;
    return m;
}

static atto_status payload_check(int kind, const uint8_t *payload, uint32_t len) {
    if (len > 0 && !payload) return ATTO_E_INVALID_ARG;
    switch (kind) {
    case K_UNIT:  return len == 0 ? ATTO_OK : ATTO_E_PAYLOAD;
    case K_BOOL:  return (len == 1 && (payload[0] == 0 || payload[0] == 1)) ? ATTO_OK : ATTO_E_PAYLOAD;
    case K_I64:
    case K_F64:   return len == 8 ? ATTO_OK : ATTO_E_PAYLOAD;
    case K_UTF8:  return utf8_valid(payload, len) ? ATTO_OK : ATTO_E_PAYLOAD;
    case K_BYTES: return ATTO_OK;
    case K_VALUE: return value_valid(payload, NULL, len) ? ATTO_OK : ATTO_E_PAYLOAD;
    default:      return ATTO_E_PAYLOAD;
    }
}

/* Copies type and payload; canonicalises f64 NaN. */
static msg_t *msg_new(const char *type, int kind, const uint8_t *payload, uint32_t len,
                      atto_actor_id sender, atto_actor_id to) {
    msg_t *m = (msg_t *)calloc(1, sizeof *m);
    if (!m) return NULL;
    m->type = dupstr(type);
    if (len) m->payload = (uint8_t *)malloc(len);
    if (!m->type || (len && !m->payload)) { msg_free(m); return NULL; }
    if (len) memcpy(m->payload, payload, len);
    if (kind == K_F64) atto_encode_f64(atto_decode_f64(m->payload), m->payload);
    if (kind == K_VALUE) value_valid(m->payload, m->payload, len);   /* canonicalise NaNs in the copy */
    m->len = len;
    m->kind = kind;
    m->sender = sender;
    m->to = to;
    return m;
}

/* ------------------------------------------------------------------ actors, tickets, system */

typedef struct actor {
    uint32_t generation;
    int32_t state;            /* 0 = never used */
    int retired;              /* resources released (tombstone) */
    int reserved_held;        /* tenant reservation not yet refunded */
    char *name, *lang;
    atto_protocol *proto, *pending;
    uint64_t deadline;        /* while pending waits: give it up at this time; 0 = no limit */
    uint32_t old_mail;        /* while pending: queued messages up to the last one only proto can read */
    uint32_t old_staged;      /* while pending: messages in `incoming` that only proto can read */
    msg_t *incoming;          /* mail for this actor from turns that have not ended */
    uint8_t *heap;
    uint32_t heap_cap, heap_used;
    uint64_t max_heap;
    uint64_t ticket_charge;
    queue_t mailbox;
    uint32_t mailbox_capacity;
    atto_turn_id turn;        /* 0 = not in a turn */
    int turn_kind;
    msg_t *turn_msg;
    queue_t staged;
    int stop_requested;
    int start_pending, stop_pending;   /* lifecycle turns owed (START first, then STOP) */
    msg_t *start_msg;
    msg_t *reply_msg;                  /* staged reply to the current turn's ask */
    uint8_t *snap;
    uint32_t snap_used;
} actor_t;

typedef struct {
    uint32_t generation;
    int live;
    atto_actor_id actor;
} ticket_t;

typedef struct { atto_actor_id actor; int32_t kind, detail; } control_t;

enum { ASK_FREE, ASK_PENDING, ASK_SETTLED, ASK_CANCELLED };
typedef struct {
    uint32_t generation;
    int state;
    int32_t outcome;
    msg_t *reply;
} ask_t;

struct atto_system {
    atto_mutex mu;
    char *substrate;
    uint64_t tenant_budget, reserved;
    actor_t **slots;
    uint32_t nslots, capslots;
    uint32_t *free_slots;
    uint32_t nfree, capfree;
    uint32_t rr;
    uint64_t turn_seq;
    uint64_t next_deadline;   /* no actor's deadline is earlier; 0 = none has one */
    queue_t outbox;
    control_t *controls;
    uint32_t ctl_head, ctl_n, ctl_cap;
    ticket_t *tickets;
    uint32_t ntickets, captickets;
    uint32_t *free_tickets;
    uint32_t nfree_tickets, capfree_tickets;
    ask_t *asks;
    uint32_t nasks, capasks;
    uint32_t *free_asks;
    uint32_t nfree_asks, capfree_asks;
};

static atto_actor_id make_id(uint32_t slot, uint32_t gen) { return ((uint64_t)(slot + 1) << 32) | gen; }

static int push_u32(uint32_t **arr, uint32_t *n, uint32_t *cap, uint32_t v) {
    if (*n == *cap) {
        uint32_t nc = *cap ? *cap * 2 : 16;
        uint32_t *na = (uint32_t *)realloc(*arr, nc * sizeof(uint32_t));
        if (!na) return 0;
        *arr = na; *cap = nc;
    }
    (*arr)[(*n)++] = v;
    return 1;
}

static void control_push(atto_system *sys, atto_actor_id actor, int32_t kind, int32_t detail) {
    if (sys->ctl_n == sys->ctl_cap) {
        uint32_t nc = sys->ctl_cap ? sys->ctl_cap * 2 : 16;
        control_t *nv = (control_t *)malloc(nc * sizeof(control_t));
        if (!nv) return; /* notices are best-effort under OOM */
        for (uint32_t i = 0; i < sys->ctl_n; i++) nv[i] = sys->controls[(sys->ctl_head + i) % sys->ctl_cap];
        free(sys->controls);
        sys->controls = nv; sys->ctl_cap = nc; sys->ctl_head = 0;
    }
    control_t *c = &sys->controls[(sys->ctl_head + sys->ctl_n) % sys->ctl_cap];
    c->actor = actor; c->kind = kind; c->detail = detail;
    sys->ctl_n++;
}

/* ------------------------------------------------------------------ asks (one-shot reply tickets) */

static ask_t *ask_lookup(atto_system *sys, atto_ask_id id, uint32_t *idx) {
    uint64_t hi = id >> 32;
    if (hi == 0 || hi > sys->nasks) return NULL;
    ask_t *k = &sys->asks[hi - 1];
    if (k->state == ASK_FREE || k->generation != (uint32_t)id) return NULL;
    *idx = (uint32_t)(hi - 1);
    return k;
}

static void ask_release(atto_system *sys, uint32_t idx) {
    ask_t *k = &sys->asks[idx];
    msg_free(k->reply);
    k->reply = NULL;
    k->state = ASK_FREE;
    if (k->generation != UINT32_MAX) push_u32(&sys->free_asks, &sys->nfree_asks, &sys->capfree_asks, idx);
}

/* Settle exactly once. Takes ownership of reply. Later settles are no-ops. */
static void ask_settle(atto_system *sys, atto_ask_id id, int32_t outcome, msg_t *reply) {
    uint32_t idx;
    ask_t *k = id ? ask_lookup(sys, id, &idx) : NULL;
    if (k && k->state == ASK_PENDING) {
        k->state = ASK_SETTLED;
        k->outcome = outcome;
        k->reply = reply;
        return;
    }
    if (k && k->state == ASK_CANCELLED) ask_release(sys, idx);
    msg_free(reply);
}

/* Drop a message that will never run, settling its ask. */
static void msg_drop(atto_system *sys, msg_t *m, int32_t reason) {
    if (!m) return;
    if (m->ask) ask_settle(sys, m->ask, reason, NULL);
    msg_free(m);
}

/* Live (non-retired) actor by id, or NULL with *err set. */
static actor_t *actor_lookup(atto_system *sys, atto_actor_id id, atto_status *err, int allow_tombstone) {
    uint64_t hi = id >> 32;
    uint32_t gen = (uint32_t)id;
    if (hi == 0 || hi > sys->nslots) { *err = ATTO_E_NO_SUCH_ACTOR; return NULL; }
    actor_t *a = sys->slots[hi - 1];
    if (a->state == 0 || a->generation != gen) { *err = ATTO_E_STALE; return NULL; }
    if (a->retired && !allow_tombstone) { *err = ATTO_E_STALE; return NULL; }
    return a;
}

static void heap_release(actor_t *a) {
    if (a->heap) { scrub(a->heap, a->heap_cap); free(a->heap); }
    if (a->snap) { scrub(a->snap, a->snap_used); free(a->snap); }
    a->heap = NULL; a->heap_cap = a->heap_used = 0;
    a->snap = NULL; a->snap_used = 0;
}

static void ticket_release(atto_system *sys, uint32_t idx) {
    sys->tickets[idx].live = 0;
    push_u32(&sys->free_tickets, &sys->nfree_tickets, &sys->capfree_tickets, idx);
}

/* Is this message the same one in the pending protocol: same payload kind, same
 * answers? Otherwise it is old mail, and the current protocol handles it. */
static int next_reads(const actor_t *a, const char *type, int kind) {
    const atto_protocol *now = a->proto, *next = a->pending;
    const entry_t *e = entries_find(&now->recv, type), *n = entries_find(&next->recv, type);
    if (!n || n->kind != kind) return 0;
    if (!e) return 1;
    if (count_answers(now, e) != count_answers(next, n)) return 0;
    for (uint32_t i = 0; i < now->nanswers; i++) {
        if (&now->recv.v[now->answers[i].request] != e) continue;
        const entry_t *was = &now->send.v[now->answers[i].answer], *is = entries_find(&next->send, was->name);
        if (!is || is->kind != was->kind || !answers(next, n, is)) return 0;
    }
    return 1;
}

/* A staged message enters and leaves its target's `incoming` list in constant
 * time, so a waiting upgrade never has to search the other actors. */
static void incoming_add(actor_t *t, msg_t *m) {
    m->to_next = t->incoming;
    m->to_at = &t->incoming;
    if (m->to_next) m->to_next->to_at = &m->to_next;
    t->incoming = m;
}

/* No effect on mail for the host, or for an actor that has retired. */
static void incoming_remove(atto_system *sys, msg_t *m) {
    if (!m->to_at) return;
    actor_t *t = sys->slots[(m->to >> 32) - 1];
    if (t->pending && !next_reads(t, m->type, m->kind)) t->old_staged--;
    *m->to_at = m->to_next;
    if (m->to_next) m->to_next->to_at = m->to_at;
    m->to_next = NULL; m->to_at = NULL;
}

/* End an upgrade without switching. The current protocol and all mail stay. */
static void drop_upgrade(atto_system *sys, uint32_t slot, int32_t reason) {
    actor_t *a = sys->slots[slot];
    atto_protocol_destroy(a->pending);
    a->pending = NULL;
    a->deadline = 0;
    control_push(sys, make_id(slot, a->generation), ATTO_CONTROL_ROLLED_BACK, reason);
}

/* Give up the upgrades whose time is over. Every call that depends on whether an
 * upgrade waits starts with this. It reads no clock while none has a limit. */
static void drop_late_upgrades(atto_system *sys) {
    if (!sys->next_deadline) return;
    uint64_t now = NOW_MS(), next = 0;
    if (now < sys->next_deadline) return;
    for (uint32_t i = 0; i < sys->nslots; i++) {
        uint64_t d = sys->slots[i]->deadline;
        if (!d) continue;
        if (d <= now) drop_upgrade(sys, i, ATTO_E_TIMEOUT);
        else if (!next || d < next) next = d;
    }
    sys->next_deadline = next;
}

/* Retire an incarnation: scrub, refund exactly once, revoke tickets, drop mail. */
static void actor_retire(atto_system *sys, uint32_t slot, int32_t final_state, int32_t control_kind, int32_t detail) {
    actor_t *a = sys->slots[slot];
    if (a->retired) return;
    atto_actor_id id = make_id(slot, a->generation);
    a->state = final_state;
    a->retired = 1;
    heap_release(a);
    if (a->reserved_held) { sys->reserved -= a->max_heap; a->reserved_held = 0; }
    for (uint32_t i = 0; i < sys->ntickets; i++)
        if (sys->tickets[i].live && sys->tickets[i].actor == id) ticket_release(sys, i);
    a->ticket_charge = 0;
    msg_t *m;
    while ((m = q_pop(&a->mailbox)) != NULL) { control_push(sys, id, ATTO_CONTROL_DEAD_LETTER, ATTO_E_STALE); msg_drop(sys, m, ATTO_E_STALE); }
    while ((m = q_pop(&a->staged)) != NULL) { incoming_remove(sys, m); msg_free(m); }
    while (a->incoming) incoming_remove(sys, a->incoming);   /* the slot may be reused before those turns end */
    msg_drop(sys, a->turn_msg, ATTO_E_STALE); a->turn_msg = NULL;
    msg_free(a->start_msg); a->start_msg = NULL;
    msg_free(a->reply_msg); a->reply_msg = NULL;
    a->start_pending = a->stop_pending = 0;
    a->turn = 0;
    atto_protocol_destroy(a->proto); a->proto = NULL;
    atto_protocol_destroy(a->pending); a->pending = NULL; a->deadline = 0;
    if (control_kind) control_push(sys, id, control_kind, detail);
    if (a->generation != UINT32_MAX)  /* wrapping would re-admit an old id: retire the slot forever instead */
        push_u32(&sys->free_slots, &sys->nfree, &sys->capfree, slot);
}

/* Commit backing for [0, need). Caller has already checked the budget. */
static atto_status heap_commit(actor_t *a, uint64_t need) {
    if (need <= a->heap_cap) return ATTO_OK;
    uint64_t nc = a->heap_cap ? a->heap_cap : 4096;
    while (nc < need) nc *= 2;
    if (nc > a->max_heap) nc = a->max_heap;
    uint8_t *nh = (uint8_t *)calloc(1, (size_t)nc);
    if (!nh) return ATTO_E_NO_MEMORY;
    if (a->heap) { memcpy(nh, a->heap, a->heap_used); scrub(a->heap, a->heap_cap); free(a->heap); }
    a->heap = nh;
    a->heap_cap = (uint32_t)nc;
    return ATTO_OK;
}

atto_status atto_system_create(uint32_t abi_major, const char *substrate, uint64_t tenant_budget, atto_system **out) {
    if (abi_major != ATTO_ABI_MAJOR) return ATTO_E_ABI_MISMATCH;
    if (!out || !label_valid(substrate) || tenant_budget == 0) return ATTO_E_INVALID_ARG;
    atto_system *s = (atto_system *)calloc(1, sizeof *s);
    if (!s) return ATTO_E_NO_MEMORY;
    s->substrate = dupstr(substrate);
    if (!s->substrate) { free(s); return ATTO_E_NO_MEMORY; }
    s->tenant_budget = tenant_budget;
    MUTEX_INIT(&s->mu);
    *out = s;
    return ATTO_OK;
}

void atto_system_destroy(atto_system *sys) {
    if (!sys) return;
    MUTEX_LOCK(&sys->mu);
    for (uint32_t i = 0; i < sys->nslots; i++) {
        actor_t *a = sys->slots[i];
        actor_retire(sys, i, ATTO_ACTOR_STOPPED, 0, 0);
        free(a->name); free(a->lang); free(a);
    }
    msg_t *m;
    while ((m = q_pop(&sys->outbox)) != NULL) msg_free(m);
    free(sys->slots); free(sys->free_slots); free(sys->controls);
    free(sys->tickets); free(sys->free_tickets); free(sys->substrate);
    for (uint32_t i = 0; i < sys->nasks; i++) msg_free(sys->asks[i].reply);
    free(sys->asks); free(sys->free_asks);
    MUTEX_UNLOCK(&sys->mu);
    MUTEX_DESTROY(&sys->mu);
    free(sys);
}

atto_status atto_system_stats(atto_system *sys, uint64_t *reserved, uint64_t *committed, uint32_t *live) {
    if (!sys) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    uint64_t c = 0; uint32_t n = 0;
    for (uint32_t i = 0; i < sys->nslots; i++) {
        actor_t *a = sys->slots[i];
        if (a->state == 0 || a->retired) continue;
        n++;
        c += a->heap_cap + a->ticket_charge + a->snap_used;
    }
    if (reserved) *reserved = sys->reserved;
    if (committed) *committed = c;
    if (live) *live = n;
    MUTEX_UNLOCK(&sys->mu);
    return ATTO_OK;
}

/* ------------------------------------------------------------------ lifecycle */

atto_status atto_actor_spawn(atto_system *sys, const char *name, const char *lang, const atto_protocol *proto,
                             const uint8_t *init, uint32_t init_len,
                             uint64_t max_heap, uint32_t mailbox_capacity, atto_actor_id *out) {
    if (!sys || !proto || !out || !label_valid(name) || !label_valid(lang)) return ATTO_E_INVALID_ARG;
    if (max_heap == 0 || max_heap > UINT32_MAX) return ATTO_E_INVALID_ARG;
    if (proto->has_start) {
        atto_status pst = payload_check(proto->start_kind, init, init_len);
        if (pst != ATTO_OK) return pst;
    } else if (init_len != 0) {
        return ATTO_E_INVALID_ARG;   /* init given but the protocol declares no START turn */
    }
    uint64_t fields_end = protocol_fields_end(proto);
    if (fields_end > max_heap) return ATTO_E_BUDGET;

    MUTEX_LOCK(&sys->mu);
    atto_status st = ATTO_OK;
    if (sys->reserved + max_heap > sys->tenant_budget || sys->reserved + max_heap < sys->reserved) {
        st = ATTO_E_ADMISSION;
        goto out;
    }
    uint32_t slot;
    actor_t *a;
    if (sys->nfree > 0 && sys->nslots >= REUSE_THRESHOLD) {
        slot = sys->free_slots[--sys->nfree];
        a = sys->slots[slot];
        free(a->name); free(a->lang);
        uint32_t gen = a->generation + 1;
        memset(a, 0, sizeof *a);
        a->generation = gen;
    } else {
        if (sys->nslots >= MAX_SLOTS) { st = ATTO_E_ADMISSION; goto out; }
        if (sys->nslots == sys->capslots) {
            uint32_t nc = sys->capslots ? sys->capslots * 2 : 16;
            actor_t **ns = (actor_t **)realloc(sys->slots, nc * sizeof(actor_t *));
            if (!ns) { st = ATTO_E_NO_MEMORY; goto out; }
            sys->slots = ns; sys->capslots = nc;
        }
        a = (actor_t *)calloc(1, sizeof *a);
        if (!a) { st = ATTO_E_NO_MEMORY; goto out; }
        a->generation = 1;
        slot = sys->nslots;
        sys->slots[sys->nslots++] = a;
    }
    a->name = dupstr(name);
    a->lang = dupstr(lang);
    a->proto = protocol_clone(proto);
    a->max_heap = max_heap;
    a->mailbox_capacity = mailbox_capacity ? mailbox_capacity : DEFAULT_MAILBOX;
    if (proto->has_start) {
        a->start_msg = msg_new("$start", proto->start_kind, init, init_len, ATTO_HOST, make_id(slot, a->generation));
        a->start_pending = a->start_msg != NULL;
    }
    if (!a->name || !a->lang || !a->proto || (proto->has_start && !a->start_msg) || heap_commit(a, fields_end) != ATTO_OK) {
        /* leave a clean tombstone; nothing was charged */
        a->state = ATTO_ACTOR_FAILED;
        actor_retire(sys, slot, ATTO_ACTOR_FAILED, 0, 0);
        st = ATTO_E_NO_MEMORY;
        goto out;
    }
    a->heap_used = (uint32_t)fields_end;
    a->state = ATTO_ACTOR_RUNNING;
    a->reserved_held = 1;
    sys->reserved += max_heap;
    *out = make_id(slot, a->generation);
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_actor_stop(atto_system *sys, atto_actor_id id) {
    if (!sys) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    atto_status st = ATTO_OK;
    actor_t *a = actor_lookup(sys, id, &st, 0);
    if (a && !a->stop_requested) {
        uint32_t slot = (uint32_t)((id >> 32) - 1);
        a->stop_requested = 1;
        if (a->start_pending)                 /* never started: no STOP turn owed */
            actor_retire(sys, slot, ATTO_ACTOR_STOPPED, ATTO_CONTROL_STOPPED, 0);
        else if (a->proto->has_stop)
            a->stop_pending = 1;              /* runs as its own turn, after any current one */
        else if (!a->turn)
            actor_retire(sys, slot, ATTO_ACTOR_STOPPED, ATTO_CONTROL_STOPPED, 0);
    }
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_actor_state(atto_system *sys, atto_actor_id id, int32_t *out) {
    if (!sys || !out) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    atto_status st = ATTO_OK;
    actor_t *a = actor_lookup(sys, id, &st, 1);
    if (a) *out = a->state;
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_actor_upgrade(atto_system *sys, atto_actor_id id, const atto_protocol *next) {
    if (!sys || !next) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    drop_late_upgrades(sys);
    atto_status st = ATTO_OK;
    actor_t *a = actor_lookup(sys, id, &st, 0);
    if (!a) goto out;
    if (a->pending) { st = ATTO_E_STATE; goto out; }
    if (next->schema_version <= a->proto->schema_version) { st = ATTO_E_INVALID_ARG; goto out; }
    if (protocol_fields_end(next) > a->max_heap) { st = ATTO_E_BUDGET; goto out; }
    a->pending = protocol_clone(next);
    if (!a->pending) { st = ATTO_E_NO_MEMORY; goto out; }
    a->old_mail = 0;
    uint32_t at = 0;
    for (const msg_t *m = a->mailbox.head; m; m = m->next) {
        at++;
        if (!next_reads(a, m->type, m->kind)) a->old_mail = at;
    }
    a->old_staged = 0;   /* a turn that has not ended may have sent old mail: its send returned ATTO_OK */
    for (const msg_t *m = a->incoming; m; m = m->to_next)
        if (!next_reads(a, m->type, m->kind)) a->old_staged++;
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_actor_upgrade_limit(atto_system *sys, atto_actor_id id, int64_t wait_ms) {
    if (!sys) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    drop_late_upgrades(sys);
    atto_status st = ATTO_OK;
    actor_t *a = actor_lookup(sys, id, &st, 0);
    if (!a) goto out;
    if (!a->pending || (a->turn && a->turn_kind == ATTO_TURN_MIGRATE)) { st = ATTO_E_STATE; goto out; }
    if (wait_ms <= 0) { drop_upgrade(sys, (uint32_t)((id >> 32) - 1), ATTO_E_TIMEOUT); goto out; }
    a->deadline = NOW_MS() + (uint64_t)wait_ms;
    if (!sys->next_deadline || a->deadline < sys->next_deadline) sys->next_deadline = a->deadline;
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

/* -------------------------------------------------------------- description */

typedef struct { char *p; uint32_t n, cap; int oom; } sbuf;

static void sb_putn(sbuf *b, const char *s, uint32_t n) {
    if (b->oom) return;
    if (b->n + n + 1 > b->cap) {
        uint32_t nc = b->cap ? b->cap : 256;
        while (nc < b->n + n + 1) nc *= 2;
        char *np = (char *)realloc(b->p, nc);
        if (!np) { b->oom = 1; return; }
        b->p = np; b->cap = nc;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}
static void sb_put(sbuf *b, const char *s) { sb_putn(b, s, (uint32_t)strlen(s)); }
static void sb_str(sbuf *b, const char *s) {
    sb_put(b, "\"");
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { char e[2] = {'\\', (char)c}; sb_putn(b, e, 2); }
        else if (c < 0x20) { char e[7]; const char *hx = "0123456789abcdef";
            e[0]='\\'; e[1]='u'; e[2]='0'; e[3]='0'; e[4]=hx[c>>4]; e[5]=hx[c&15]; e[6]=0; sb_put(b, e); }
        else sb_putn(b, (const char *)&c, 1);
    }
    sb_put(b, "\"");
}
static void sb_u64(sbuf *b, uint64_t v) {
    char t[24]; int i = 23; t[i] = 0;
    do { t[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    sb_put(b, t + i);
}
static void sb_entries(sbuf *b, const entries_t *e) {
    sb_put(b, "{");
    for (uint32_t i = 0; i < e->n; i++) {
        if (i) sb_put(b, ",");
        sb_str(b, e->v[i].name); sb_put(b, ":"); sb_str(b, KIND_NAMES[e->v[i].kind]);
    }
    sb_put(b, "}");
}

static void sb_answers(sbuf *b, const atto_protocol *p) {
    int first = 1;
    sb_put(b, "{");
    for (uint32_t r = 0; r < p->recv.n; r++) {
        if (!count_answers(p, &p->recv.v[r])) continue;
        if (!first) sb_put(b, ",");
        first = 0;
        sb_str(b, p->recv.v[r].name); sb_put(b, ":[");
        uint32_t n = 0;
        for (uint32_t i = 0; i < p->nanswers; i++) {
            if (p->answers[i].request != r) continue;
            if (n++) sb_put(b, ",");
            sb_str(b, p->send.v[p->answers[i].answer].name);
        }
        sb_put(b, "]");
    }
    sb_put(b, "}");
}

atto_status atto_actor_abi_json(atto_system *sys, atto_actor_id id, char *buf, uint32_t cap, uint32_t *len) {
    if (!sys || !len) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    atto_status st = ATTO_OK;
    sbuf b = {0};
    actor_t *a = actor_lookup(sys, id, &st, 0);
    if (!a) goto out;
    sb_put(&b, "{\"format\":\"atto-actor-host-v1\",\"abi_version\":");
    sb_str(&b, "1.2");
    sb_put(&b, ",\"profile\":\"language-host\",\"substrate\":"); sb_str(&b, sys->substrate);
    sb_put(&b, ",\"guest_language\":"); sb_str(&b, a->lang);
    sb_put(&b, ",\"actor\":"); sb_str(&b, a->name);
    sb_put(&b, ",\"quota\":{\"max_heap_bytes\":\""); sb_u64(&b, a->max_heap);
    sb_put(&b, "\",\"mailbox_capacity\":\""); sb_u64(&b, a->mailbox_capacity);
    sb_put(&b, "\"},\"receives\":"); sb_entries(&b, &a->proto->recv);
    sb_put(&b, ",\"sends\":"); sb_entries(&b, &a->proto->send);
    sb_put(&b, ",\"answers\":"); sb_answers(&b, a->proto);
    sb_put(&b, ",\"lifecycle\":{\"start\":");
    if (a->proto->has_start) sb_str(&b, KIND_NAMES[a->proto->start_kind]); else sb_put(&b, "null");
    sb_put(&b, a->proto->has_stop ? ",\"stop\":true}" : ",\"stop\":false}");
    sb_put(&b, ",\"state_schema\":{\"version\":\""); sb_u64(&b, a->proto->schema_version);
    sb_put(&b, "\",\"fields\":[");
    for (uint32_t i = 0; i < a->proto->nfields; i++) {
        if (i) sb_put(&b, ",");
        sb_put(&b, "{\"name\":"); sb_str(&b, a->proto->fields[i].name);
        sb_put(&b, ",\"kind\":"); sb_str(&b, KIND_NAMES[a->proto->fields[i].kind]);
        sb_put(&b, ",\"offset\":\""); sb_u64(&b, a->proto->fields[i].offset);
        sb_put(&b, "\"}");
    }
    sb_put(&b, "]}}");
    if (b.oom) { st = ATTO_E_NO_MEMORY; goto out; }
    *len = b.n;
    if (!buf || cap < b.n + 1) { st = ATTO_E_BUFFER; goto out; }
    memcpy(buf, b.p, b.n + 1);
out:
    free(b.p);
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

/* ------------------------------------------------------------------ mail */

/* The entry a new message must match, or NULL and the reason. `kind` is the
 * sender's kind, or ANY_KIND if the sender declares none. While an upgrade
 * waits, only mail both protocols can read is taken, so the wait ends. */
#define ANY_KIND (-1)
static const entry_t *admit(const actor_t *a, const char *type, int kind, atto_status *st) {
    const entry_t *e = entries_find(&a->proto->recv, type);
    const entry_t *next = a->pending ? entries_find(&a->pending->recv, type) : NULL;
    if (!e || (kind != ANY_KIND && e->kind != kind)) {
        /* Only the next protocol reads it: the sender may try again. */
        *st = next && (kind == ANY_KIND || next->kind == kind) ? ATTO_E_MAILBOX_FULL : ATTO_E_PROTOCOL;
        return NULL;
    }
    if (a->pending && !next_reads(a, type, e->kind)) { *st = ATTO_E_PROTOCOL; return NULL; }
    return e;
}

static atto_status copy_msg(const msg_t *m, char *tb, uint32_t tcap, uint32_t *tlen,
                            uint8_t *pb, uint32_t pcap, uint32_t *plen);

static atto_status host_send(atto_system *sys, atto_actor_id to, const char *type, const uint8_t *payload,
                             uint32_t len, atto_ask_id *ask_out) {
    if (!sys || !type) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    drop_late_upgrades(sys);
    atto_status st = ATTO_OK;
    actor_t *a = actor_lookup(sys, to, &st, 1);
    if (!a) goto out;
    if (a->retired || a->state != ATTO_ACTOR_RUNNING || a->stop_requested) { st = ATTO_E_STATE; goto out; }
    const entry_t *e = admit(a, type, ANY_KIND, &st);
    if (!e) goto out;
    if ((st = payload_check(e->kind, payload, len)) != ATTO_OK) goto out;
    if (a->mailbox.count >= a->mailbox_capacity) { st = ATTO_E_MAILBOX_FULL; goto out; }
    msg_t *m = msg_new(type, e->kind, payload, len, ATTO_HOST, to);
    if (!m) { st = ATTO_E_NO_MEMORY; goto out; }
    if (ask_out) {
        uint32_t idx;
        if (sys->nfree_asks) {
            idx = sys->free_asks[--sys->nfree_asks];
            sys->asks[idx].generation++;
        } else {
            if (sys->nasks == sys->capasks) {
                uint32_t nc = sys->capasks ? sys->capasks * 2 : 16;
                ask_t *na = (ask_t *)realloc(sys->asks, nc * sizeof(ask_t));
                if (!na) { msg_free(m); st = ATTO_E_NO_MEMORY; goto out; }
                sys->asks = na; sys->capasks = nc;
            }
            idx = sys->nasks++;
            sys->asks[idx].generation = 1;
        }
        sys->asks[idx].state = ASK_PENDING;
        sys->asks[idx].outcome = 0;
        sys->asks[idx].reply = NULL;
        m->ask = make_id(idx, sys->asks[idx].generation);
        *ask_out = m->ask;
    }
    q_push(&a->mailbox, m);
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_send(atto_system *sys, atto_actor_id to, const char *type, const uint8_t *payload, uint32_t len) {
    return host_send(sys, to, type, payload, len, NULL);
}

atto_status atto_ask(atto_system *sys, atto_actor_id to, const char *type, const uint8_t *payload, uint32_t len,
                     atto_ask_id *out) {
    if (!out) return ATTO_E_INVALID_ARG;
    return host_send(sys, to, type, payload, len, out);
}

atto_status atto_ask_poll(atto_system *sys, atto_ask_id ask, int32_t *outcome,
                          char *tb, uint32_t tcap, uint32_t *tlen, uint8_t *pb, uint32_t pcap, uint32_t *plen) {
    if (!sys || !outcome) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    atto_status st = ATTO_OK;
    uint32_t idx;
    ask_t *k = ask_lookup(sys, ask, &idx);
    if (!k || k->state == ASK_CANCELLED) { st = ATTO_E_TICKET; goto out; }
    if (k->state == ASK_PENDING) { st = ATTO_IDLE; goto out; }
    *outcome = k->outcome;
    if (k->reply) {
        if (!tb || (k->reply->len && !pb)) {        /* length query: keep it */
            if (tlen) *tlen = (uint32_t)strlen(k->reply->type);
            if (plen) *plen = k->reply->len;
            st = ATTO_E_BUFFER;
            goto out;
        }
        if ((st = copy_msg(k->reply, tb, tcap, tlen, pb, pcap, plen)) != ATTO_OK) goto out;
    } else {
        if (tlen) *tlen = 0;
        if (plen) *plen = 0;
        if (tb && tcap) tb[0] = 0;
    }
    ask_release(sys, idx);
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

const char *atto_ask_kind(atto_system *sys, atto_ask_id ask) {
    if (!sys) return NULL;
    MUTEX_LOCK(&sys->mu);
    uint32_t idx;
    const ask_t *k = ask_lookup(sys, ask, &idx);
    const char *kind = k && k->reply ? KIND_NAMES[k->reply->kind] : NULL;
    MUTEX_UNLOCK(&sys->mu);
    return kind;
}

atto_status atto_ask_cancel(atto_system *sys, atto_ask_id ask) {
    if (!sys) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    atto_status st = ATTO_OK;
    uint32_t idx;
    ask_t *k = ask_lookup(sys, ask, &idx);
    if (!k || k->state == ASK_CANCELLED) st = ATTO_E_TICKET;
    else if (k->state == ASK_SETTLED) ask_release(sys, idx);   /* result discarded */
    else k->state = ASK_CANCELLED;                              /* settles silently later */
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

static actor_t *turn_lookup(atto_system *sys, atto_turn_id turn, uint32_t *slot_out) {
    uint64_t hi = turn >> 40;
    if (turn == 0 || hi == 0 || hi > sys->nslots) return NULL;
    actor_t *a = sys->slots[hi - 1];
    if (a->retired || a->turn != turn) return NULL;
    if (slot_out) *slot_out = (uint32_t)(hi - 1);
    return a;
}

atto_status atto_next_turn(atto_system *sys, atto_turn_id *out) {
    if (!sys || !out) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    drop_late_upgrades(sys);
    atto_status st = ATTO_IDLE;
    for (uint32_t k = 0; k < sys->nslots; k++) {
        uint32_t slot = (sys->rr + k) % sys->nslots;
        actor_t *a = sys->slots[slot];
        if (a->state != ATTO_ACTOR_RUNNING || a->retired || a->turn) continue;
        if (!a->pending && a->mailbox.count == 0 && !a->start_pending && !a->stop_pending) continue;
        /* Old mail finishes on the old protocol first (chapter 27 rule 19). */
        int migrate = a->pending && !a->old_mail && !a->old_staged;
        if (a->pending && !migrate && a->mailbox.count == 0 && !a->start_pending && !a->stop_pending) continue;
        if (a->start_pending) {
            a->turn_kind = ATTO_TURN_START;
            a->turn_msg = a->start_msg;
            a->start_msg = NULL;
            a->start_pending = 0;
        } else if (a->stop_pending) {
            msg_t *m = msg_new("$stop", K_UNIT, NULL, 0, ATTO_HOST, make_id(slot, a->generation));
            if (!m) { st = ATTO_E_NO_MEMORY; break; }
            atto_actor_id id = make_id(slot, a->generation);
            msg_t *q;
            while ((q = q_pop(&a->mailbox)) != NULL) {   /* graceful stop: undelivered mail is dead */
                control_push(sys, id, ATTO_CONTROL_DEAD_LETTER, ATTO_E_STALE);
                msg_drop(sys, q, ATTO_E_STALE);
            }
            a->stop_pending = 0;
            a->turn_kind = ATTO_TURN_STOP;
            a->turn_msg = m;
        } else if (migrate) {
            /* MIGRATE turn: snapshot, then extend the heap to the new declared fields. */
            uint64_t need = protocol_fields_end(a->pending);
            uint8_t ver[8];
            atto_encode_i64((int64_t)a->proto->schema_version, ver);
            msg_t *m = msg_new("$migrate", K_I64, ver, 8, ATTO_HOST, make_id(slot, a->generation));
            uint8_t *snap = a->heap_used ? (uint8_t *)malloc(a->heap_used) : NULL;
            if (!m || (a->heap_used && !snap)) { msg_free(m); free(snap); st = ATTO_E_NO_MEMORY; break; }
            if (a->heap_used) memcpy(snap, a->heap, a->heap_used);
            if (need > a->heap_used) {
                if (need + a->ticket_charge > a->max_heap || heap_commit(a, need) != ATTO_OK) {
                    msg_free(m); free(snap);
                    drop_upgrade(sys, slot, ATTO_E_BUDGET);
                    k--;   /* same actor again: its mail still waits */
                    continue;
                }
                memset(a->heap + a->heap_used, 0, (size_t)(need - a->heap_used));
            }
            a->snap = snap;
            a->snap_used = a->heap_used;
            if (need > a->heap_used) a->heap_used = (uint32_t)need;
            a->turn_kind = ATTO_TURN_MIGRATE;
            a->deadline = 0;   /* the wait is over */
            a->turn_msg = m;
        } else {
            a->turn_kind = ATTO_TURN_MESSAGE;
            a->turn_msg = q_pop(&a->mailbox);
            if (a->old_mail) a->old_mail--;
        }
        sys->turn_seq = (sys->turn_seq + 1) & TURN_SEQ_MASK;
        if (sys->turn_seq == 0) sys->turn_seq = 1;
        a->turn = ((uint64_t)(slot + 1) << 40) | sys->turn_seq;
        *out = a->turn;
        sys->rr = slot + 1;
        st = ATTO_OK;
        break;
    }
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_turn_info(atto_system *sys, atto_turn_id turn, atto_actor_id *actor, atto_actor_id *sender, int32_t *kind) {
    if (!sys) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    atto_status st = ATTO_OK;
    uint32_t slot;
    actor_t *a = turn_lookup(sys, turn, &slot);
    if (!a) st = ATTO_E_NOT_IN_TURN;
    else {
        if (actor) *actor = make_id(slot, a->generation);
        if (sender) *sender = a->turn_msg->sender;
        if (kind) *kind = a->turn_kind;
    }
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

static atto_status copy_msg(const msg_t *m, char *tb, uint32_t tcap, uint32_t *tlen,
                            uint8_t *pb, uint32_t pcap, uint32_t *plen) {
    uint32_t tl = (uint32_t)strlen(m->type);
    if (tlen) *tlen = tl;
    if (plen) *plen = m->len;
    if ((tb && tcap < tl + 1) || (pb && pcap < m->len)) return ATTO_E_BUFFER;
    if (tb) memcpy(tb, m->type, tl + 1);
    if (pb && m->len) memcpy(pb, m->payload, m->len);
    return ATTO_OK;
}

atto_status atto_turn_message(atto_system *sys, atto_turn_id turn, char *tb, uint32_t tcap, uint32_t *tlen,
                              uint8_t *pb, uint32_t pcap, uint32_t *plen) {
    if (!sys) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    actor_t *a = turn_lookup(sys, turn, NULL);
    atto_status st = a ? copy_msg(a->turn_msg, tb, tcap, tlen, pb, pcap, plen) : ATTO_E_NOT_IN_TURN;
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

/* Caller holds the mutex and has validated the turn. */
static atto_status turn_send_locked(atto_system *sys, actor_t *a, uint32_t slot, atto_actor_id to, const char *type,
                                    const uint8_t *payload, uint32_t len) {
    atto_status st = ATTO_OK;
    actor_t *target = NULL;
    if (a->turn_kind == ATTO_TURN_MIGRATE) return ATTO_E_STATE;
    const entry_t *e = entries_find(&a->proto->send, type);
    if (!e) { st = ATTO_E_PROTOCOL; goto out; }
    if ((st = payload_check(e->kind, payload, len)) != ATTO_OK) goto out;
    if (to != ATTO_HOST) {
        actor_t *t = actor_lookup(sys, to, &st, 0);
        if (!t) goto out;
        if (!admit(t, type, e->kind, &st)) goto out;
        target = t;
    }
    msg_t *m = msg_new(type, e->kind, payload, len, make_id(slot, a->generation), to);
    if (!m) { st = ATTO_E_NO_MEMORY; goto out; }
    q_push(&a->staged, m);
    if (target) incoming_add(target, m);
out:
    return st;
}

atto_status atto_turn_send(atto_system *sys, atto_turn_id turn, atto_actor_id to, const char *type,
                           const uint8_t *payload, uint32_t len) {
    if (!sys || !type) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    drop_late_upgrades(sys);
    uint32_t slot;
    actor_t *a = turn_lookup(sys, turn, &slot);
    atto_status st = a ? turn_send_locked(sys, a, slot, to, type, payload, len) : ATTO_E_NOT_IN_TURN;
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_turn_reply(atto_system *sys, atto_turn_id turn, const char *type, const uint8_t *payload, uint32_t len) {
    if (!sys || !type) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    drop_late_upgrades(sys);
    atto_status st = ATTO_OK;
    uint32_t slot;
    actor_t *a = turn_lookup(sys, turn, &slot);
    if (!a) { st = ATTO_E_NOT_IN_TURN; goto out; }
    if (a->turn_kind == ATTO_TURN_MESSAGE) {   /* a declared request takes only its declared answers */
        const entry_t *r = entries_find(&a->proto->recv, a->turn_msg->type);
        const entry_t *s = entries_find(&a->proto->send, type);
        if (r && count_answers(a->proto, r) && (!s || !answers(a->proto, r, s))) { st = ATTO_E_PROTOCOL; goto out; }
    }
    if (!a->turn_msg->ask) {   /* not an ask: an ordinary send back to the sender */
        st = turn_send_locked(sys, a, slot, a->turn_msg->sender, type, payload, len);
        goto out;
    }
    if (a->turn_kind == ATTO_TURN_MIGRATE || a->reply_msg) { st = ATTO_E_STATE; goto out; }  /* at most once */
    const entry_t *e = entries_find(&a->proto->send, type);
    if (!e) { st = ATTO_E_PROTOCOL; goto out; }
    if ((st = payload_check(e->kind, payload, len)) != ATTO_OK) goto out;
    a->reply_msg = msg_new(type, e->kind, payload, len, make_id(slot, a->generation), ATTO_HOST);
    if (!a->reply_msg) st = ATTO_E_NO_MEMORY;
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

static void publish(atto_system *sys, msg_t *m) {
    incoming_remove(sys, m);
    if (m->to == ATTO_HOST) { q_push(&sys->outbox, m); return; }
    atto_status st = ATTO_OK;
    actor_t *t = actor_lookup(sys, m->to, &st, 0);
    if (t && (t->state != ATTO_ACTOR_RUNNING || t->stop_requested)) { t = NULL; st = ATTO_E_STALE; }
    if (t) {
        const entry_t *te = entries_find(&t->proto->recv, m->type);
        if (!te || te->kind != m->kind) { t = NULL; st = ATTO_E_PROTOCOL; }  /* target upgraded mid-turn */
    }
    if (t && t->mailbox.count >= t->mailbox_capacity) { t = NULL; st = ATTO_E_MAILBOX_FULL; }
    if (!t) { control_push(sys, m->to, ATTO_CONTROL_DEAD_LETTER, st); msg_free(m); return; }
    q_push(&t->mailbox, m);
    if (t->pending && !next_reads(t, m->type, m->kind)) t->old_mail = t->mailbox.count;
}

atto_status atto_turn_end(atto_system *sys, atto_turn_id turn, atto_status outcome) {
    if (!sys) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    atto_status st = ATTO_OK;
    uint32_t slot;
    actor_t *a = turn_lookup(sys, turn, &slot);
    if (!a) { st = ATTO_E_NOT_IN_TURN; goto out; }
    atto_actor_id id = make_id(slot, a->generation);
    msg_t *m;
    if (a->turn_kind == ATTO_TURN_MIGRATE) {
        if (outcome == ATTO_OK) {
            atto_protocol_destroy(a->proto);
            a->proto = a->pending;
            a->pending = NULL;
            control_push(sys, id, ATTO_CONTROL_UPGRADED, (int32_t)a->proto->schema_version);
        } else {
            /* Failure-atomic rollback: restore the heap byte-for-byte. */
            if (a->heap_used > a->snap_used) memset(a->heap + a->snap_used, 0, a->heap_used - a->snap_used);
            if (a->snap_used) memcpy(a->heap, a->snap, a->snap_used);
            a->heap_used = a->snap_used;
            drop_upgrade(sys, slot, outcome);
        }
        if (a->snap) { scrub(a->snap, a->snap_used); free(a->snap); }
        a->snap = NULL; a->snap_used = 0;
    } else if (outcome == ATTO_OK) {
        while ((m = q_pop(&a->staged)) != NULL) publish(sys, m);
        if (a->turn_msg->ask) {   /* exactly once: the reply, or NO_REPLY */
            ask_settle(sys, a->turn_msg->ask, a->reply_msg ? ATTO_OK : ATTO_E_NO_REPLY, a->reply_msg);
            a->reply_msg = NULL;
            a->turn_msg->ask = 0;
        }
        if (a->turn_kind == ATTO_TURN_STOP) {
            actor_retire(sys, slot, ATTO_ACTOR_STOPPED, ATTO_CONTROL_STOPPED, 0);
            goto out;
        }
    } else {
        if (a->turn_msg->ask) { ask_settle(sys, a->turn_msg->ask, outcome, NULL); a->turn_msg->ask = 0; }
        actor_retire(sys, slot, ATTO_ACTOR_FAILED, ATTO_CONTROL_FAILED, outcome);
        goto out;
    }
    msg_free(a->turn_msg);
    a->turn_msg = NULL;
    a->turn = 0;
    if (a->stop_requested && !a->stop_pending) actor_retire(sys, slot, ATTO_ACTOR_STOPPED, ATTO_CONTROL_STOPPED, 0);
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_host_recv(atto_system *sys, atto_actor_id *sender, char *tb, uint32_t tcap, uint32_t *tlen,
                           uint8_t *pb, uint32_t pcap, uint32_t *plen) {
    if (!sys) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    atto_status st = ATTO_IDLE;
    msg_t *m = sys->outbox.head;
    if (m) {
        if (sender) *sender = m->sender;
        /* Dequeue only when the caller can take the whole message: a NULL type
         * buffer (or NULL payload buffer for a non-empty payload) is a length query. */
        if (!tb || (m->len && !pb)) {
            if (tlen) *tlen = (uint32_t)strlen(m->type);
            if (plen) *plen = m->len;
            st = ATTO_E_BUFFER;
        } else {
            st = copy_msg(m, tb, tcap, tlen, pb, pcap, plen);
            if (st == ATTO_OK) msg_free(q_pop(&sys->outbox));
        }
    }
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_next_control(atto_system *sys, atto_actor_id *actor, int32_t *kind, int32_t *detail) {
    if (!sys) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    drop_late_upgrades(sys);
    atto_status st = ATTO_IDLE;
    if (sys->ctl_n) {
        control_t c = sys->controls[sys->ctl_head];
        sys->ctl_head = (sys->ctl_head + 1) % sys->ctl_cap;
        sys->ctl_n--;
        if (actor) *actor = c.actor;
        if (kind) *kind = c.kind;
        if (detail) *detail = c.detail;
        st = ATTO_OK;
    }
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

/* ------------------------------------------------------------------ heap */

#define HEAP_PROLOGUE                                       \
    if (!sys) return ATTO_E_INVALID_ARG;                    \
    MUTEX_LOCK(&sys->mu);                                   \
    atto_status st = ATTO_OK;                               \
    actor_t *a = turn_lookup(sys, turn, NULL);              \
    if (!a) { st = ATTO_E_NOT_IN_TURN; goto out; }

static int in_bounds(const actor_t *a, uint32_t off, uint32_t len) {
    return (uint64_t)off + len <= a->heap_used;
}

atto_status atto_heap_alloc(atto_system *sys, atto_turn_id turn, uint32_t size, uint32_t *out_off) {
    HEAP_PROLOGUE
    if (size == 0 || !out_off) { st = ATTO_E_INVALID_ARG; goto out; }
    {
        uint64_t start = ((uint64_t)a->heap_used + 7) & ~(uint64_t)7;
        uint64_t end = start + size;
        if (end + a->ticket_charge > a->max_heap) { st = ATTO_E_BUDGET; goto out; }
        if ((st = heap_commit(a, end)) != ATTO_OK) goto out;
        memset(a->heap + a->heap_used, 0, (size_t)(end - a->heap_used));
        a->heap_used = (uint32_t)end;
        *out_off = (uint32_t)start;
    }
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_heap_read(atto_system *sys, atto_turn_id turn, uint32_t off, uint8_t *buf, uint32_t len) {
    HEAP_PROLOGUE
    if (len && !buf) { st = ATTO_E_INVALID_ARG; goto out; }
    if (!in_bounds(a, off, len)) { st = ATTO_E_BOUNDS; goto out; }
    if (len) memcpy(buf, a->heap + off, len);
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_heap_write(atto_system *sys, atto_turn_id turn, uint32_t off, const uint8_t *buf, uint32_t len) {
    HEAP_PROLOGUE
    if (len && !buf) { st = ATTO_E_INVALID_ARG; goto out; }
    if (!in_bounds(a, off, len)) { st = ATTO_E_BOUNDS; goto out; }
    if (len) memcpy(a->heap + off, buf, len);
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_heap_get_i64(atto_system *sys, atto_turn_id turn, uint32_t off, int64_t *v) {
    HEAP_PROLOGUE
    if (!v) { st = ATTO_E_INVALID_ARG; goto out; }
    if (!in_bounds(a, off, 8)) { st = ATTO_E_BOUNDS; goto out; }
    *v = atto_decode_i64(a->heap + off);
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_heap_set_i64(atto_system *sys, atto_turn_id turn, uint32_t off, int64_t v) {
    HEAP_PROLOGUE
    if (!in_bounds(a, off, 8)) { st = ATTO_E_BOUNDS; goto out; }
    atto_encode_i64(v, a->heap + off);
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_heap_get_f64(atto_system *sys, atto_turn_id turn, uint32_t off, double *v) {
    HEAP_PROLOGUE
    if (!v) { st = ATTO_E_INVALID_ARG; goto out; }
    if (!in_bounds(a, off, 8)) { st = ATTO_E_BOUNDS; goto out; }
    *v = atto_decode_f64(a->heap + off);
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_heap_set_f64(atto_system *sys, atto_turn_id turn, uint32_t off, double v) {
    HEAP_PROLOGUE
    if (!in_bounds(a, off, 8)) { st = ATTO_E_BOUNDS; goto out; }
    atto_encode_f64(v, a->heap + off);
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_heap_get_bool(atto_system *sys, atto_turn_id turn, uint32_t off, uint8_t *v) {
    HEAP_PROLOGUE
    if (!v) { st = ATTO_E_INVALID_ARG; goto out; }
    if (!in_bounds(a, off, 1)) { st = ATTO_E_BOUNDS; goto out; }
    if (a->heap[off] > 1) { st = ATTO_E_PAYLOAD; goto out; }
    *v = a->heap[off];
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_heap_set_bool(atto_system *sys, atto_turn_id turn, uint32_t off, uint8_t v) {
    HEAP_PROLOGUE
    if (v > 1) { st = ATTO_E_PAYLOAD; goto out; }
    if (!in_bounds(a, off, 1)) { st = ATTO_E_BOUNDS; goto out; }
    a->heap[off] = v;
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_heap_usage(atto_system *sys, atto_turn_id turn, uint32_t *used, uint64_t *budget) {
    HEAP_PROLOGUE
    if (used) *used = a->heap_used;
    if (budget) *budget = a->max_heap;
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

/* ------------------------------------------------------------------ wake tickets */

atto_status atto_turn_ticket(atto_system *sys, atto_turn_id turn, atto_ticket_id *out) {
    if (!sys || !out) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    atto_status st = ATTO_OK;
    uint32_t slot;
    actor_t *a = turn_lookup(sys, turn, &slot);
    if (!a) { st = ATTO_E_NOT_IN_TURN; goto out; }
    if (a->turn_kind == ATTO_TURN_MIGRATE || a->turn_kind == ATTO_TURN_STOP) { st = ATTO_E_STATE; goto out; }
    if ((uint64_t)a->heap_used + a->ticket_charge + ATTO_TICKET_CHARGE_BYTES > a->max_heap) { st = ATTO_E_BUDGET; goto out; }
    uint32_t idx;
    if (sys->nfree_tickets) {
        idx = sys->free_tickets[--sys->nfree_tickets];
        sys->tickets[idx].generation++;
        if (sys->tickets[idx].generation == 0) sys->tickets[idx].generation = 1;
    } else {
        if (sys->ntickets == sys->captickets) {
            uint32_t nc = sys->captickets ? sys->captickets * 2 : 16;
            ticket_t *nt = (ticket_t *)realloc(sys->tickets, nc * sizeof(ticket_t));
            if (!nt) { st = ATTO_E_NO_MEMORY; goto out; }
            sys->tickets = nt; sys->captickets = nc;
        }
        idx = sys->ntickets++;
        sys->tickets[idx].generation = 1;
    }
    sys->tickets[idx].live = 1;
    sys->tickets[idx].actor = make_id(slot, a->generation);
    a->ticket_charge += ATTO_TICKET_CHARGE_BYTES;
    *out = make_id(idx, sys->tickets[idx].generation);
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

static ticket_t *ticket_lookup(atto_system *sys, atto_ticket_id id, uint32_t *idx) {
    uint64_t hi = id >> 32;
    if (hi == 0 || hi > sys->ntickets) return NULL;
    ticket_t *t = &sys->tickets[hi - 1];
    if (!t->live || t->generation != (uint32_t)id) return NULL;
    *idx = (uint32_t)(hi - 1);
    return t;
}

atto_status atto_wake(atto_system *sys, atto_ticket_id ticket, const char *type, const uint8_t *payload, uint32_t len) {
    if (!sys || !type) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    drop_late_upgrades(sys);
    atto_status st = ATTO_OK;
    uint32_t idx;
    ticket_t *t = ticket_lookup(sys, ticket, &idx);
    if (!t) { st = ATTO_E_TICKET; goto out; }
    actor_t *a = actor_lookup(sys, t->actor, &st, 0);
    if (!a) goto out;  /* unreachable: retirement revokes tickets */
    if (a->stop_requested) { st = ATTO_E_STATE; goto out; }
    const entry_t *e = admit(a, type, ANY_KIND, &st);
    if (!e) goto out;
    if ((st = payload_check(e->kind, payload, len)) != ATTO_OK) goto out;
    if (a->mailbox.count >= a->mailbox_capacity) { st = ATTO_E_MAILBOX_FULL; goto out; } /* ticket kept */
    msg_t *m = msg_new(type, e->kind, payload, len, t->actor, t->actor);
    if (!m) { st = ATTO_E_NO_MEMORY; goto out; }
    q_push(&a->mailbox, m);
    a->ticket_charge -= ATTO_TICKET_CHARGE_BYTES;
    ticket_release(sys, idx);
out:
    MUTEX_UNLOCK(&sys->mu);
    return st;
}

atto_status atto_ticket_cancel(atto_system *sys, atto_ticket_id ticket) {
    if (!sys) return ATTO_E_INVALID_ARG;
    MUTEX_LOCK(&sys->mu);
    atto_status st = ATTO_OK;
    uint32_t idx;
    ticket_t *t = ticket_lookup(sys, ticket, &idx);
    if (!t) st = ATTO_E_TICKET;
    else {
        atto_status ignore;
        actor_t *a = actor_lookup(sys, t->actor, &ignore, 0);
        if (a) a->ticket_charge -= ATTO_TICKET_CHARGE_BYTES;
        ticket_release(sys, idx);
    }
    MUTEX_UNLOCK(&sys->mu);
    return st;
}
