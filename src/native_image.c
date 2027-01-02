/* Native actor images in an atto_system. Contract: atto/native_image.h.
 *
 * Image layout: atto-source.llvm, backend/AttoActorCodeImageV1.hpp and
 * runtime/AttoActorDeployV1.h. Field i of an image is the heap cell at i * 8. */
#define _GNU_SOURCE 1 /* dladdr */
#define _DARWIN_C_SOURCE 1
#include "atto/native_image.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define IMAGE_MAGIC   UINT64_C(0x3154434F4F545441) /* "ATTOACT1" */
#define FIELD_WORDS   5u
#define MAX_FIELDS    16u          /* the limit LLVM sets for migration blocks */
#define MAX_BLOCKS    64u
#define MAX_IMAGE     (64u << 20)
#define DEFAULT_HEAP  (64u << 10)

typedef struct {
    uint64_t magic, version, field_count, state_schema;
    uint64_t protocol, flags, control, slots;
} descriptor;

typedef struct { uint64_t name, type, writable, has_constant; int64_t constant; } field;

typedef int (*migrate_fn)(void *, const int64_t *, uint64_t, int64_t *, uint64_t);
typedef struct { uint64_t reverse, field_count; const uint64_t *fields; migrate_fn run; } block;
typedef struct { uint64_t count; const block *entries; } blocks;

typedef void    (*init_fn)(void *, uint64_t, uint64_t);
typedef int64_t (*message_fn)(void *, uint64_t, uint64_t, int64_t);

struct atto_native_image {
    atomic_uint refs;
    descriptor abi;
    field fields[MAX_FIELDS];
    const blocks *blocks;
    init_fn init;
    message_fn message;
    char *type;
    char *names[MAX_FIELDS];    /* from atto_native_image_describe: all set, or all NULL */
    int replies;                /* 1 or 0 from the image or an .attoabi file, -1 if nobody said */
};

static uint64_t fnv1a64(const char *s) {
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (; *s; ++s) h = (h ^ (unsigned char)*s) * UINT64_C(0x100000001b3);
    return h;
}

static char *copy(const char *s) {
    size_t n = strlen(s) + 1;
    char *d = malloc(n);
    return d ? memcpy(d, s, n) : NULL;
}

/* ---------------------------------------------------------------- SHA-256 */

static uint32_t rotr(uint32_t x, int n) { return x >> n | x << (32 - n); }

static void sha256_block(uint32_t h[8], const uint8_t *p) {
    static const uint32_t K[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
    uint32_t w[64], s[8];
    for (int i = 0; i < 16; ++i)
        w[i] = (uint32_t)p[4*i] << 24 | (uint32_t)p[4*i+1] << 16 | (uint32_t)p[4*i+2] << 8 | p[4*i+3];
    for (int i = 16; i < 64; ++i)
        w[i] = w[i-16] + w[i-7] + (rotr(w[i-15], 7) ^ rotr(w[i-15], 18) ^ w[i-15] >> 3)
             + (rotr(w[i-2], 17) ^ rotr(w[i-2], 19) ^ w[i-2] >> 10);
    memcpy(s, h, sizeof s);
    for (int i = 0; i < 64; ++i) {
        uint32_t a = s[7] + (rotr(s[4], 6) ^ rotr(s[4], 11) ^ rotr(s[4], 25))
                   + ((s[4] & s[5]) ^ (~s[4] & s[6])) + K[i] + w[i];
        uint32_t b = (rotr(s[0], 2) ^ rotr(s[0], 13) ^ rotr(s[0], 22))
                   + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
        memmove(s + 1, s, 7 * sizeof *s);
        s[4] += a;
        s[0] = a + b;
    }
    for (int i = 0; i < 8; ++i) h[i] += s[i];
}

static void sha256(const uint8_t *data, size_t size, uint8_t out[32]) {
    uint32_t h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    uint8_t tail[128] = {0};
    size_t whole = size / 64 * 64, rest = size - whole, padded = rest < 56 ? 64 : 128;
    for (size_t at = 0; at < whole; at += 64) sha256_block(h, data + at);
    memcpy(tail, data + whole, rest);
    tail[rest] = 0x80;
    for (int i = 0; i < 8; ++i) tail[padded - 1 - (size_t)i] = (uint8_t)((uint64_t)size * 8 >> 8 * i);
    for (size_t at = 0; at < padded; at += 64) sha256_block(h, tail + at);
    for (int i = 0; i < 32; ++i) out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
}

/* ---------------------------------------------------------------- the turn an image is running */

/* Images are called on the pumping thread, so one record per thread is enough.
 * heap, domain and epoch are what the image was given and must hand back. */
typedef struct {
    atto_system *sys;
    atto_turn_id turn;
    atto_actor_id actor;
    const atto_native_image *image;
    int starting;
    uint32_t ready;             /* bit per field initialized by this START turn */
    int frame_live;
    int64_t frame;
    int failed;                 /* sticky: a refused call can never end in success */
} turn_state;

static _Thread_local turn_state *running;

static int refuse(void) {
    if (running) running->failed = 1;
    return 0;
}

static int admitted(void *heap, uint64_t domain, uint64_t epoch, uint64_t index) {
    return running && !running->failed && heap == running && domain == running->actor && epoch == running->turn
        && index < running->image->abi.field_count;
}

static int host_field_init(void *heap, uint64_t domain, uint64_t epoch, uint64_t index, int64_t value, int writable) {
    if (!admitted(heap, domain, epoch, index) || !running->starting || running->ready >> index & 1
        || (uint64_t)writable != running->image->fields[index].writable
        || atto_heap_set_i64(running->sys, running->turn, (uint32_t)index * 8, value) != ATTO_OK) return refuse();
    running->ready |= UINT32_C(1) << index;
    return 1;
}

static int host_field_read(void *heap, uint64_t domain, uint64_t epoch, uint64_t index, int64_t *out) {
    if (!admitted(heap, domain, epoch, index) || (running->starting && !(running->ready >> index & 1))
        || atto_heap_get_i64(running->sys, running->turn, (uint32_t)index * 8, out) != ATTO_OK) return refuse();
    return 1;
}

static int host_field_write(void *heap, uint64_t domain, uint64_t epoch, uint64_t index, int64_t value) {
    if (!admitted(heap, domain, epoch, index) || (running->starting && !(running->ready >> index & 1))
        || !running->image->fields[index].writable
        || atto_heap_set_i64(running->sys, running->turn, (uint32_t)index * 8, value) != ATTO_OK) return refuse();
    return 1;
}

static int in_frame(int live) { return running && !running->failed && !running->starting && running->frame_live == live; }
static int host_frame_push(void) { return in_frame(0) ? (running->frame_live = 1) : refuse(); }
static int host_frame_pop(void) { return in_frame(1) ? (running->frame_live = 0, 1) : refuse(); }
static int host_frame_store(int64_t value) { return in_frame(1) ? (running->frame = value, 1) : refuse(); }
static int host_frame_load(int64_t *out) { return in_frame(1) && out ? (*out = running->frame, 1) : refuse(); }
static void host_panic(void) { (void)refuse(); }

static const atto_image_host_v1 HOST = {
    sizeof HOST, host_field_init, host_field_read, host_field_write,
    host_frame_push, host_frame_store, host_frame_load, host_frame_pop, host_panic,
};

/* ---------------------------------------------------------------- loading */

static int name_ok(const char *s) {
    size_t n = s ? strlen(s) : 0;
    if (n == 0 || n > 100 || (s[0] >= '0' && s[0] <= '9')) return 0;
    for (; *s; ++s)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || *s == '_')) return 0;
    return 1;
}

static uint8_t *read_file(const char *path, size_t *size) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    uint8_t *bytes = NULL;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= (off_t)MAX_IMAGE
        && (bytes = malloc((size_t)st.st_size)) != NULL) {
        size_t at = 0;
        ssize_t n = 1;
        while (at < (size_t)st.st_size && (n = read(fd, bytes + at, (size_t)st.st_size - at)) > 0) at += (size_t)n;
        *size = at;
        if (at != (size_t)st.st_size) { free(bytes); bytes = NULL; }
    }
    close(fd);
    return bytes;
}

/* Load a private copy of the checked bytes. Two hosts that load one file must
 * not share its bind table, and nobody can swap the file in between. */
static void *open_copy(const uint8_t *bytes, size_t size) {
    const char *base = getenv("TMPDIR");
    char dir[512], path[540];
    int n = snprintf(dir, sizeof dir, "%s/atto-image-XXXXXX", base && *base ? base : "/tmp");
    if (n < 0 || (size_t)n >= sizeof dir || !mkdtemp(dir)) return NULL; /* mode 0700 */
    snprintf(path, sizeof path, "%s/image", dir);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0700);
    void *library = NULL;
    if (fd >= 0) {
        size_t at = 0;
        ssize_t w = 1;
        while (at < size && (w = write(fd, bytes + at, size - at)) > 0) at += (size_t)w;
        if (close(fd) == 0 && at == size) library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        unlink(path);
    }
    rmdir(dir);
    return library;
}

/* dlsym also searches what an image links to. Only the image's own symbols
 * count: NULL for one that is not in the same file as its bind symbol. */
static void *symbol(void *library, const void *bind, const char *format, const char *type) {
    char name[160];
    snprintf(name, sizeof name, format, type);
    void *found = dlsym(library, name);
    Dl_info of_found, of_bind;
    if (!found || !dladdr(found, &of_found) || !dladdr(bind, &of_bind)) return NULL;
    return of_found.dli_fbase == of_bind.dli_fbase ? found : NULL;
}

static int blocks_ok(const blocks *m) {
    if (!m) return 1;
    if (m->count == 0 || m->count > MAX_BLOCKS || !m->entries) return 0;
    for (uint64_t b = 0; b < m->count; ++b) {
        const block *e = &m->entries[b];
        if (e->reverse > 1 || !e->run || !e->fields || e->field_count == 0 || e->field_count > MAX_FIELDS) return 0;
        for (uint64_t i = 0; i < e->field_count; ++i) {
            if (e->fields[2 * i + 1] != 0) return 0;
            for (uint64_t j = 0; j < i; ++j) if (e->fields[2 * j] == e->fields[2 * i]) return 0;
        }
    }
    return 1;
}

static atto_status inspect(void *library, const char *type, atto_native_image *image) {
    /* Without its own bind symbol an image may already have found another
     * runtime's functions. */
    void *bind = dlsym(library, ATTO_IMAGE_BIND_SYMBOL);
    if (!bind) return ATTO_E_ABI_MISMATCH;
    const uint64_t *words = symbol(library, bind, "atto_actor_%s_abi_v1", type);
    const uint64_t *table = symbol(library, bind, "atto_actor_%s_fields_v1", type);
    void *init = symbol(library, bind, "oreslang_actor_%s_init", type);
    void *message = symbol(library, bind, "oreslang_actor_%s_on_message", type);
    if (!words || !table || !init || !message) return ATTO_E_ABI_MISMATCH;

    memcpy(&image->abi, words, sizeof image->abi);
    const descriptor *abi = &image->abi;
    /* Extra slots mean heap temporaries, whose calls this host does not offer. */
    if (abi->magic != IMAGE_MAGIC || abi->version != 1 || abi->flags != 0 || abi->field_count == 0
        || abi->field_count > MAX_FIELDS || abi->slots != abi->field_count || table[0] != abi->field_count)
        return ATTO_E_ABI_MISMATCH;
    memcpy(image->fields, table + 1, abi->field_count * FIELD_WORDS * sizeof *table);
    for (uint64_t i = 0; i < abi->field_count; ++i) {
        const field *f = &image->fields[i];
        if (f->type != 0 || f->writable > 1 || f->has_constant > 1) return ATTO_E_ABI_MISMATCH;
        for (uint64_t j = 0; j < i; ++j) if (image->fields[j].name == f->name) return ATTO_E_ABI_MISMATCH;
    }
    /* Optional, and absent from older images: size in bytes, then whether the
     * actor replies. A longer table has traits this host does not know. */
    const uint64_t *traits = symbol(library, bind, "atto_actor_%s_traits_v1", type);
    if (traits) {
        if (traits[0] < 2 * sizeof *traits || traits[0] % sizeof *traits || traits[1] > 1) return ATTO_E_ABI_MISMATCH;
        image->replies = (int)traits[1];
    }
    image->blocks = symbol(library, bind, "atto_actor_%s_migrations_v1", type);
    if (!blocks_ok(image->blocks)) return ATTO_E_ABI_MISMATCH;

    char protocol[200];
    int takes_int = 0;
    for (int i = 0; i < 2; ++i) {
        snprintf(protocol, sizeof protocol, "atto.actor.protocol.v1|%s|on_message(int)->%s", type, i ? "int" : "void");
        takes_int |= fnv1a64(protocol) == abi->protocol;
    }
    if (!takes_int) return ATTO_E_PROTOCOL;

    memcpy(&image->init, &init, sizeof init);
    memcpy(&image->message, &message, sizeof message);
    atto_image_bind_fn bind_image;
    memcpy(&bind_image, &bind, sizeof bind);
    return bind_image(&HOST);
}

atto_status atto_native_image_load(const char *path, const uint8_t expected[32], const char *type,
                                   atto_native_image **out) {
    if (!path || !out || !name_ok(type)) return ATTO_E_INVALID_ARG;
    size_t size = 0;
    uint8_t *bytes = read_file(path, &size), digest[32];
    if (!bytes) return ATTO_E_INVALID_ARG;
    if (expected) {
        sha256(bytes, size, digest);
        if (memcmp(digest, expected, sizeof digest) != 0) { free(bytes); return ATTO_E_INVALID_ARG; }
    }
    void *library = open_copy(bytes, size);
    free(bytes);
    if (!library) return ATTO_E_ABI_MISMATCH;
    atto_native_image *image = calloc(1, sizeof *image);
    if (!image) { dlclose(library); return ATTO_E_NO_MEMORY; }
    atomic_init(&image->refs, 1);
    image->replies = -1;
    atto_status status = inspect(library, type, image);
    if (status == ATTO_OK && !(image->type = copy(type))) status = ATTO_E_NO_MEMORY;
    if (status != ATTO_OK) { free(image); dlclose(library); return status; }
    *out = image; /* the library itself stays open for good */
    return ATTO_OK;
}

static atto_native_image *retain(atto_native_image *image) { atomic_fetch_add(&image->refs, 1); return image; }

void atto_native_image_release(atto_native_image *image) {
    if (!image || atomic_fetch_sub(&image->refs, 1) != 1) return;
    for (int i = 0; i < (int)MAX_FIELDS; ++i) free(image->names[i]);
    free(image->type);
    free(image);
}

/* ---------------------------------------------------------------- manifest */

/* Take one line of `text`, without its newline. A line that does not fit in
 * out, or does not end, is refused: nothing in a real manifest is that long. */
static int next_line(const char **text, const char *end, char out[512]) {
    const char *stop = memchr(*text, '\n', (size_t)(end - *text));
    size_t n = stop ? (size_t)(stop - *text) : 0;
    if (!stop || n >= 512 || memchr(*text, 0, n)) return 0;
    memcpy(out, *text, n);
    out[n] = 0;
    *text = stop + 1;
    return 1;
}

static int hashed(const char *line, const char *key, uint64_t want) {
    size_t n = strlen(key);
    return strncmp(line, key, n) == 0 && fnv1a64(line + n) == want;
}

static atto_status read_manifest(const atto_native_image *image, const char *text, const char *end, char *names[MAX_FIELDS]) {
    char line[512], want[512];
    const descriptor *abi = &image->abi;
    if (!next_line(&text, end, line) || strcmp(line, "atto.actor.state-manifest.v1") != 0) return ATTO_E_ABI_MISMATCH;
    /* A manifest may describe several actors. Find ours by its exact line. */
    snprintf(want, sizeof want, "actor %s %" PRIu64 " %016" PRIx64 " %" PRIu64, image->type, abi->flags,
             abi->state_schema, abi->field_count);
    do if (!next_line(&text, end, line)) return ATTO_E_ABI_MISMATCH; while (strcmp(line, want) != 0);
    if (!next_line(&text, end, line) || !hashed(line, "protocol ", abi->protocol)
        || !next_line(&text, end, line) || !hashed(line, "control ", abi->control)) return ATTO_E_ABI_MISMATCH;

    for (uint64_t i = 0; i < abi->field_count; ++i) {
        const field *f = &image->fields[i];
        char name[512], start[40] = "computed";
        if (f->has_constant) snprintf(start, sizeof start, "const %" PRId64, f->constant);
        if (!next_line(&text, end, line) || sscanf(line, "field %511s", name) != 1 || fnv1a64(name) != f->name)
            return ATTO_E_ABI_MISMATCH;
        int n = snprintf(want, sizeof want, "field %s int %s %s", name, f->writable ? "mut" : "let", start);
        if (n < 0 || (size_t)n >= sizeof want || strcmp(line, want) != 0) return ATTO_E_ABI_MISMATCH;
        if (!(names[i] = copy(name))) return ATTO_E_NO_MEMORY;
    }
    return ATTO_OK;
}

/* ---------------------------------------------------------------- .attoabi */

/* The compilers write one exact text for an image, so there is nothing to
 * parse: rebuild it from the image and compare. Only the names behind the
 * hashes are taken from the file, and "replies" if the image does not say. */
typedef struct { const char *at, *end; } reader;

static int eat(reader *r, const char *format, ...) {
    char want[640];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(want, sizeof want, format, args);
    va_end(args);
    if (n < 0 || (size_t)n >= sizeof want || (size_t)(r->end - r->at) < (size_t)n || memcmp(r->at, want, (size_t)n) != 0)
        return 0;
    r->at += n;
    return 1;
}

/* A quoted identifier with this hash. *out, if wanted, is NULL without memory. */
static int eat_name(reader *r, uint64_t hash, char **out) {
    char name[512];
    size_t n = 0;
    if (!eat(r, "\"")) return 0;
    while (r->at < r->end && *r->at != '"' && n < sizeof name - 1) name[n++] = *r->at++;
    name[n] = 0;
    if (!eat(r, "\"") || strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") != n
        || fnv1a64(name) != hash) return 0;
    if (out) *out = copy(name);
    return 1;
}

static atto_status read_attoabi(const atto_native_image *image, const char *text, const char *end,
                                char *names[MAX_FIELDS], int *replies) {
    reader r = {text, end};
    const descriptor *abi = &image->abi;
    const char *type = image->type;
    const uint64_t count = image->blocks ? image->blocks->count : 0;
    if (!eat(&r, "{\"profile\":\"atto-actor-image-int-v1\",\"actor\":\"%s\",\"abi\":\"cdecl\",\"flags\":0,\n", type)
        || !eat(&r, "\"state_schema_id\":\"%016" PRIx64 "\",\"protocol_id\":\"%016" PRIx64 "\",\"control_id\":\"%016" PRIx64
                "\",\n", abi->state_schema, abi->protocol, abi->control)
        || !eat(&r, "\"symbols\":{\"descriptor\":\"atto_actor_%s_abi_v1\",\"fields\":\"atto_actor_%s_fields_v1\",", type, type)
        || !(count ? eat(&r, "\"migrations\":\"atto_actor_%s_migrations_v1\",", type) : eat(&r, "\"migrations\":null,"))
        || !eat(&r, "\"init\":\"oreslang_actor_%s_init\",\"on_message\":\"oreslang_actor_%s_on_message\"},\n", type, type)
        || !eat(&r, "\"message_type\":\"int64\",\"result_type\":\"int64\",\"replies\":")) return ATTO_E_ABI_MISMATCH;
    *replies = eat(&r, "true");
    if ((!*replies && !eat(&r, "false")) || !eat(&r, ",\n\"fields\":[")) return ATTO_E_ABI_MISMATCH;
    for (uint64_t i = 0; i < abi->field_count; ++i) {
        const field *f = &image->fields[i];
        char value[24] = "null";
        if (f->has_constant) snprintf(value, sizeof value, "%" PRId64, f->constant);
        if (!eat(&r, "%s\n{\"name\":", i ? "," : "") || !eat_name(&r, f->name, &names[i])
            || !eat(&r, ",\"name_id\":\"%016" PRIx64 "\",\"type\":\"int64\",\"mutable\":%s,\"upgrade_value\":%s}",
                    f->name, f->writable ? "true" : "false", value)) return ATTO_E_ABI_MISMATCH;
        if (!names[i]) return ATTO_E_NO_MEMORY;
    }
    if (!eat(&r, "\n],\n\"migrations\":[")) return ATTO_E_ABI_MISMATCH;
    for (uint64_t b = 0; b < count; ++b) {
        const block *e = &image->blocks->entries[b];
        if (!eat(&r, "%s\n{\"direction\":\"%s\",\"fields\":[", b ? "," : "", e->reverse ? "downgrade" : "upgrade"))
            return ATTO_E_ABI_MISMATCH;
        for (uint64_t i = 0; i < e->field_count; ++i)
            if ((i && !eat(&r, ",")) || !eat_name(&r, e->fields[2 * i], NULL)) return ATTO_E_ABI_MISMATCH;
        if (!eat(&r, "]}")) return ATTO_E_ABI_MISMATCH;
    }
    return eat(&r, "%s]}\n", count ? "\n" : "") && r.at == r.end ? ATTO_OK : ATTO_E_ABI_MISMATCH;
}

atto_status atto_native_image_describe(atto_native_image *image, const char *text, uint32_t length) {
    if (!image || !text || image->names[0]) return ATTO_E_INVALID_ARG;
    char *names[MAX_FIELDS] = {0};
    int replies = -1;
    atto_status st = length && *text == '{' ? read_attoabi(image, text, text + length, names, &replies)
                                            : read_manifest(image, text, text + length, names);
    if (st == ATTO_OK && replies >= 0 && image->replies >= 0 && replies != image->replies) st = ATTO_E_ABI_MISMATCH;
    if (st == ATTO_OK) {
        memcpy(image->names, names, sizeof names);
        if (replies >= 0) image->replies = replies;
    } else {
        for (uint64_t i = 0; i < image->abi.field_count; ++i) free(names[i]);
    }
    return st;
}

/* ---------------------------------------------------------------- migration */

/* run == NULL: carry field from[i], or start from its constant if from[i] < 0.
 * Otherwise run reads old[in[k]] and builds new[out[k]]. */
typedef struct {
    migrate_fn run;
    int from[MAX_FIELDS];
    uint32_t in[MAX_FIELDS], out[MAX_FIELDS];
} plan;

static int find_field(const atto_native_image *image, uint64_t name) {
    for (uint64_t i = 0; i < image->abi.field_count; ++i) if (image->fields[i].name == name) return (int)i;
    return -1;
}

static int block_names(const block *e, const atto_native_image *image, uint32_t at[MAX_FIELDS]) {
    if (e->field_count != image->abi.field_count) return 0;
    for (uint64_t i = 0; i < e->field_count; ++i) {
        int found = find_field(image, e->fields[2 * i]);
        if (found < 0) return 0;
        at[i] = (uint32_t)found;
    }
    return 1;
}

static int same_state(const atto_native_image *a, const atto_native_image *b) {
    return a->abi.state_schema == b->abi.state_schema && a->abi.field_count == b->abi.field_count;
}

static int make_plan(const atto_native_image *from, const atto_native_image *to, plan *p) {
    /* Blocks convert between schemas. The same schema keeps its values. */
    const int same = same_state(from, to);
    for (uint64_t reverse = 0; !same && reverse < 2; ++reverse) {
        const blocks *m = reverse ? from->blocks : to->blocks;
        for (uint64_t b = 0; m && b < m->count; ++b) {
            const block *e = &m->entries[b];
            if (e->reverse != reverse || !block_names(e, reverse ? to : from, reverse ? p->out : p->in)) continue;
            for (uint32_t i = 0; i < MAX_FIELDS; ++i) (reverse ? p->in : p->out)[i] = i;
            p->run = e->run;
            return 1;
        }
    }
    p->run = NULL;
    for (uint64_t i = 0; i < from->abi.field_count; ++i) if (find_field(to, from->fields[i].name) < 0) return 0;
    for (uint64_t i = 0; i < to->abi.field_count; ++i) {
        p->from[i] = find_field(from, to->fields[i].name);
        if (p->from[i] < 0 && !to->fields[i].has_constant) return 0;
    }
    return 1;
}

static int migrate(atto_system *sys, atto_turn_id turn, const plan *p, const atto_native_image *from,
                   const atto_native_image *to) {
    const uint64_t olds = from->abi.field_count, news = to->abi.field_count;
    int64_t old[MAX_FIELDS] = {0}, in[MAX_FIELDS] = {0}, out[MAX_FIELDS] = {0}, new[MAX_FIELDS] = {0};
    for (uint64_t i = 0; i < olds; ++i)
        if (atto_heap_get_i64(sys, turn, (uint32_t)i * 8, &old[i]) != ATTO_OK) return 0;
    if (p->run) {
        for (uint64_t i = 0; i < olds; ++i) in[i] = old[p->in[i]];
        if (p->run(NULL, in, olds, out, news) != 0) return 0;
        for (uint64_t i = 0; i < news; ++i) new[p->out[i]] = out[i];
    } else {
        for (uint64_t i = 0; i < news; ++i) new[i] = p->from[i] < 0 ? to->fields[i].constant : old[p->from[i]];
    }
    for (uint64_t i = 0; i < news; ++i)
        if (atto_heap_set_i64(sys, turn, (uint32_t)i * 8, new[i]) != ATTO_OK) return 0;
    return 1;
}

/* ---------------------------------------------------------------- actors */

typedef struct actor {
    struct actor *next;
    atto_actor_id id;
    atto_native_image *image, *pending; /* pending: waits for its MIGRATE turn */
    plan plan;
    uint32_t version;                   /* core schema version; only ever grows */
    char *message_type, *reply_type;
    int caller_named_reply;             /* the only way to know for an image that does not say */
    char *names[MAX_FIELDS];            /* of the current fields, NULL for a generated name */
    char *new_reply, *new_names[MAX_FIELDS]; /* replace the ones above when pending is committed */
} actor;

/* mu guards the list and every actor in it. It may be held while calling the
 * core, never while running an image. */
struct atto_native_host {
    atto_system *sys;
    pthread_mutex_t mu;
    actor *actors;
    size_t count, sweep_at;
};

static void free_names(char *names[MAX_FIELDS]) {
    for (uint32_t i = 0; i < MAX_FIELDS; ++i) { free(names[i]); names[i] = NULL; }
}
static int copy_names(char *to[MAX_FIELDS], const char *const *from, uint64_t count) {
    for (uint64_t i = 0; i < count; ++i) if (from[i] && !(to[i] = copy(from[i]))) return 0;
    return 1;
}
static void drop_pending(actor *a) {
    atto_native_image_release(a->pending);
    a->pending = NULL;
    free(a->new_reply);
    a->new_reply = NULL;
    free_names(a->new_names);
}
static void actor_free(actor *a) {
    drop_pending(a);
    atto_native_image_release(a->image);
    free(a->message_type);
    free(a->reply_type);
    free_names(a->names);
    free(a);
}

static actor **find(atto_native_host *h, atto_actor_id id) {
    actor **at = &h->actors;
    while (*at && (*at)->id != id) at = &(*at)->next;
    return at;
}

static void forget(atto_native_host *h, atto_actor_id id) {
    actor **at = find(h, id), *a = *at;
    if (a) { *at = a->next; h->count--; actor_free(a); }
}

/* An actor can stop without a turn here. Drop such records when the list has
 * doubled since the last look, so a long-lived host does not grow forever. */
static void sweep(atto_native_host *h) {
    if (h->count < h->sweep_at) return;
    for (actor *a = h->actors, *next; a; a = next) {
        int32_t state = 0;
        next = a->next;
        if (atto_actor_state(h->sys, a->id, &state) != ATTO_OK || state != ATTO_ACTOR_RUNNING) forget(h, a->id);
    }
    h->sweep_at = h->count * 2 + 16;
}

atto_status atto_native_host_create(atto_system *sys, atto_native_host **out) {
    if (!sys || !out) return ATTO_E_INVALID_ARG;
    atto_native_host *h = calloc(1, sizeof *h);
    if (!h) return ATTO_E_NO_MEMORY;
    h->sys = sys;
    pthread_mutex_init(&h->mu, NULL);
    *out = h;
    return ATTO_OK;
}

void atto_native_host_destroy(atto_native_host *h) {
    if (!h) return;
    while (h->actors) forget(h, h->actors->id);
    pthread_mutex_destroy(&h->mu);
    free(h);
}

/* A NULL name becomes a generated one. */
static atto_status build_protocol(const atto_native_image *image, uint32_t version, const char *message,
                                  const char *reply, const char *const *names, atto_protocol **out) {
    atto_protocol *p;
    atto_status st = atto_protocol_create(&p);
    if (st != ATTO_OK) return st;
    st = atto_protocol_receives(p, message, "i64");
    if (st == ATTO_OK && reply) st = atto_protocol_sends(p, reply, "i64");
    if (st == ATTO_OK) st = atto_protocol_state(p, version);
    if (st == ATTO_OK) st = atto_protocol_on_start(p, "unit");
    for (uint32_t i = 0; st == ATTO_OK && i < image->abi.field_count; ++i) {
        char generated[32];
        snprintf(generated, sizeof generated, "field_%016" PRIx64, image->fields[i].name);
        st = atto_protocol_field(p, names[i] ? names[i] : generated, "i64", i * 8);
    }
    if (st != ATTO_OK) { atto_protocol_destroy(p); return st; }
    *out = p;
    return ATTO_OK;
}

atto_status atto_native_spawn(atto_native_host *h, atto_native_image *image, const char *name,
                              const atto_native_options *given, atto_actor_id *out) {
    if (!h || !image || !out || (given && given->size < sizeof *given)) return ATTO_E_INVALID_ARG;
    const atto_native_options o = given ? *given : (atto_native_options){0};
    const char *message = o.message_type ? o.message_type : "Message";
    const char *reply = !o.reply_type && image->replies == 1 ? "Reply" : o.reply_type;
    if (reply && image->replies == 0) return ATTO_E_INVALID_ARG;
    for (uint64_t i = 0; o.field_names && i < image->abi.field_count; ++i)
        if (!o.field_names[i] || fnv1a64(o.field_names[i]) != image->fields[i].name) return ATTO_E_INVALID_ARG;
    const char *const *names = o.field_names ? o.field_names : (const char *const *)image->names;
    actor *a = calloc(1, sizeof *a);
    if (!a) return ATTO_E_NO_MEMORY;
    a->image = retain(image);
    a->version = 1;
    a->message_type = copy(message);
    a->reply_type = reply ? copy(reply) : NULL;
    a->caller_named_reply = o.reply_type != NULL;
    atto_protocol *p = NULL;
    atto_status st = !a->message_type || (reply && !a->reply_type) || !copy_names(a->names, names, image->abi.field_count)
        ? ATTO_E_NO_MEMORY : build_protocol(image, a->version, message, reply, names, &p);
    if (st == ATTO_OK) {
        /* Another thread may be handed the START turn at once: publish first. */
        pthread_mutex_lock(&h->mu);
        st = atto_actor_spawn(h->sys, name, "atto", p, NULL, 0, o.max_heap_bytes ? o.max_heap_bytes : DEFAULT_HEAP,
                              o.mailbox_capacity, &a->id);
        if (st == ATTO_OK) { *out = a->id; a->next = h->actors; h->actors = a; h->count++; sweep(h); }
        pthread_mutex_unlock(&h->mu);
    }
    atto_protocol_destroy(p);
    if (st != ATTO_OK) actor_free(a);
    return st;
}

/* The core ends an upgrade without a MIGRATE turn if atto_actor_upgrade_limit gives
 * it up. Ask the core whether one still waits: it refuses this version, which is
 * never newer, with ATTO_E_STATE only while another upgrade is there. */
static atto_status still_pending(atto_native_host *h, atto_actor_id id, int *pending) {
    atto_protocol *p;
    atto_status st = atto_protocol_create(&p);
    if (st != ATTO_OK) return st;
    *pending = atto_actor_upgrade(h->sys, id, p) == ATTO_E_STATE;
    atto_protocol_destroy(p);
    return ATTO_OK;
}

atto_status atto_native_publish(atto_native_host *h, atto_actor_id id, atto_native_image *next) {
    if (!h || !next) return ATTO_E_INVALID_ARG;
    pthread_mutex_lock(&h->mu);
    actor *a = *find(h, id);
    int32_t state = 0;
    atto_status st = a ? atto_actor_state(h->sys, id, &state) : ATTO_E_NO_SUCH_ACTOR;
    if (a && (st != ATTO_OK || state != ATTO_ACTOR_RUNNING)) { forget(h, id); st = ATTO_E_STALE; }
    if (st != ATTO_OK) goto out;
    const descriptor *from = &a->image->abi, *to = &next->abi;
    if (a->pending) {
        int waits;
        if ((st = still_pending(h, id, &waits)) != ATTO_OK) goto out;
        if (waits) { st = ATTO_E_STATE; goto out; }
        drop_pending(a);
    }
    if (from->protocol != to->protocol || from->control != to->control) { st = ATTO_E_PROTOCOL; goto out; }
    /* An actor without a reply type gets one with the first code that replies.
     * That changes its protocol, so it takes a MIGRATE turn. */
    const int first_reply = !a->reply_type && next->replies == 1;
    if (!first_reply && same_state(a->image, next)) {
        atto_native_image_release(a->image);
        a->image = retain(next);
        goto out;
    }
    if (a->version == UINT32_MAX || !make_plan(a->image, next, &a->plan)) { st = ATTO_E_STATE; goto out; }
    /* Fields that stay keep their names if the next image has none. */
    const char *names[MAX_FIELDS] = {0};
    for (uint64_t i = 0; i < to->field_count; ++i) {
        names[i] = next->names[i];
        for (uint32_t k = 0; !names[i] && k < MAX_FIELDS; ++k)
            if (a->names[k] && fnv1a64(a->names[k]) == next->fields[i].name) names[i] = a->names[k];
    }
    if ((first_reply && !(a->new_reply = copy("Reply"))) || !copy_names(a->new_names, names, to->field_count))
        st = ATTO_E_NO_MEMORY;
    atto_protocol *p = NULL;
    if (st == ATTO_OK)
        st = build_protocol(next, a->version + 1, a->message_type, first_reply ? a->new_reply : a->reply_type, names, &p);
    if (st == ATTO_OK) st = atto_actor_upgrade(h->sys, id, p);
    atto_protocol_destroy(p);
    if (st == ATTO_OK) { a->version++; a->pending = retain(next); }
    else drop_pending(a);
out:
    pthread_mutex_unlock(&h->mu);
    return st;
}

/* The core also drops a pending upgrade whose new fields no longer fit. They
 * always fit here: publish refuses more than MAX_FIELDS, atto_actor_upgrade
 * checks the budget, and native actors hold no tickets. */

static int run_image(turn_state *t, int64_t message, int64_t *sent) {
    running = t;
    if (t->starting) t->image->init(t, t->actor, t->turn);
    else *sent = t->image->message(t, t->actor, t->turn, message);
    running = NULL;
    if (t->starting) return !t->failed && t->ready == (UINT32_C(1) << t->image->abi.field_count) - 1;
    return !t->failed && !t->frame_live;
}

atto_status atto_native_run_turn(atto_native_host *h, atto_turn_id turn) {
    if (!h) return ATTO_E_INVALID_ARG;
    atto_actor_id id, sender;
    int32_t kind;
    atto_status st = atto_turn_info(h->sys, turn, &id, &sender, &kind);
    if (st != ATTO_OK) return st;

    pthread_mutex_lock(&h->mu);
    actor *a = *find(h, id);
    if (!a) { pthread_mutex_unlock(&h->mu); return ATTO_E_NO_SUCH_ACTOR; }
    /* Only this turn can free or migrate the actor, but publish may replace its
     * image while the turn runs. Keep the one the turn started with. */
    atto_native_image *image = retain(a->image), *pending = a->pending ? retain(a->pending) : NULL;
    const plan p = a->plan;
    pthread_mutex_unlock(&h->mu);

    int ok = 0;
    if (kind == ATTO_TURN_MIGRATE) {
        ok = pending && migrate(h->sys, turn, &p, image, pending);
    } else if (kind == ATTO_TURN_START || kind == ATTO_TURN_MESSAGE) {
        turn_state t = {.sys = h->sys, .turn = turn, .actor = id, .image = image, .starting = kind == ATTO_TURN_START};
        uint8_t bytes[8];
        int64_t sent = 0;
        ok = t.starting || atto_turn_message(h->sys, turn, NULL, 0, NULL, bytes, sizeof bytes, NULL) == ATTO_OK;
        ok = ok && run_image(&t, t.starting ? 0 : atto_decode_i64(bytes), &sent);
        /* Only this actor's MIGRATE turn sets reply_type. New code may not reply any
         * more. If the image does not say, its 0 may mean nothing: trust the caller. */
        const int replies = image->replies == 1 || (image->replies < 0 && a->caller_named_reply);
        if (ok && !t.starting && a->reply_type && replies) {
            atto_encode_i64(sent, bytes);
            st = atto_turn_reply(h->sys, turn, a->reply_type, bytes, sizeof bytes);
            /* An actor that sent plain mail need not accept replies. */
            ok = st == ATTO_OK || (sender != ATTO_HOST && (st == ATTO_E_PROTOCOL || st == ATTO_E_STALE));
        }
    }

    pthread_mutex_lock(&h->mu);
    st = atto_turn_end(h->sys, turn, ok ? ATTO_OK : ATTO_E_GUEST_FAULT);
    if (kind == ATTO_TURN_MIGRATE) {
        if (ok && st == ATTO_OK) {
            atto_native_image_release(a->image);
            a->image = retain(pending);
            if (a->new_reply) { a->reply_type = a->new_reply; a->new_reply = NULL; }
            free_names(a->names);
            memcpy(a->names, a->new_names, sizeof a->names);
            memset(a->new_names, 0, sizeof a->new_names);
        }
        drop_pending(a);
    } else if (!ok) {
        forget(h, id);
    }
    pthread_mutex_unlock(&h->mu);
    atto_native_image_release(image);
    atto_native_image_release(pending);
    return st;
}
