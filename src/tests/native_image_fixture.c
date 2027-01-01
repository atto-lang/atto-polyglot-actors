/* Hand-written native actor images for test_native_image.c: the layout and
 * calls of a compiled `define actor Counter`, one variant per IMAGE value.
 * Real compiler output is covered by scripts/test-native-images.sh. */
#include <stddef.h>
#include <stdint.h>

/* FNV-1a-64 of the canonical strings, as the compilers emit them. */
#define NAME_TOTAL    UINT64_C(0x2dcede7d543a4ffd)
#define NAME_SEEN     UINT64_C(0x2cfadb18d3ecd12a)
#define NAME_SUM      UINT64_C(0x82719e195d0fc4a8)
#define STATE_TOTAL   UINT64_C(0x830768cbc58ab9b5) /* total */
#define STATE_SEEN    UINT64_C(0x13884b6cfd702866) /* total, seen */
#define STATE_SUM     UINT64_C(0xa9c67837501150ea) /* sum */
#define STATE_FROZEN  UINT64_C(0x03322ed1c60109e8) /* total, as val */
#define PROTOCOL_INT  UINT64_C(0xf80674d7c92f7f45)
#define PROTOCOL_TEXT UINT64_C(0x4f73229e368c05cd)
#define CONTROL       UINT64_C(0x27d2624e412cd650)

/* Well-formed below 20, refused by a loader from 20. */
#define V1          1
#define DOUBLES     2
#define ADDS_FIELD  3
#define RENAMES     4
#define CONVERTS    5
#define RESCALES    6
#define FROZEN      7
#define SAYS_REPLIES 8   /* a longer traits table, as a later compiler may write */
#define SAYS_SILENT 9
#define REPLIES_CONVERTS   10  /* CONVERTS, and says that it replies */
#define REPLIES_SAME_STATE 11  /* V1, with blocks that must not run, and says that it replies */
#define BAD_MAGIC   20
#define BAD_VERSION 21
#define BAD_FLAGS   22
#define EXTRA_SLOTS 23
#define TEXT_MAIL   24
#define BAD_BLOCKS  25
#define SHORT_TRAITS 26
#define BAD_TRAITS  27
#ifndef IMAGE
#error "define IMAGE"
#endif

#define FIELD(name, writable, constant) name, 0, writable, 1, constant
#if IMAGE == ADDS_FIELD
#  define FIELDS 2
#  define STATE STATE_SEEN
#  define TABLE FIELD(NAME_TOTAL, 1, 0), FIELD(NAME_SEEN, 1, 5)
#elif IMAGE == RENAMES || IMAGE == CONVERTS || IMAGE == BAD_BLOCKS || IMAGE == REPLIES_CONVERTS
#  define FIELDS 1
#  define STATE STATE_SUM
#  define TABLE FIELD(NAME_SUM, 1, 0)
#elif IMAGE == RESCALES
#  define FIELDS 2
#  define STATE STATE_SEEN
#  define TABLE FIELD(NAME_TOTAL, 1, 0), FIELD(NAME_SEEN, 1, 0)
#elif IMAGE == FROZEN
#  define FIELDS 1
#  define STATE STATE_FROZEN
#  define TABLE FIELD(NAME_TOTAL, 0, 0)
#else
#  define FIELDS 1
#  define STATE STATE_TOTAL
#  define TABLE FIELD(NAME_TOTAL, 1, 0)
#endif

#define EXPORT __attribute__((visibility("default")))
EXPORT const uint64_t atto_actor_Counter_abi_v1[8] = {
    UINT64_C(0x3154434F4F545441) + (IMAGE == BAD_MAGIC), 1 + (IMAGE == BAD_VERSION), FIELDS, STATE,
    IMAGE == TEXT_MAIL ? PROTOCOL_TEXT : PROTOCOL_INT, IMAGE == BAD_FLAGS ? 4 : 0, CONTROL,
    FIELDS + (IMAGE == EXTRA_SLOTS),
};
EXPORT const uint64_t atto_actor_Counter_fields_v1[] = {FIELDS, TABLE};
#if IMAGE == SAYS_REPLIES
EXPORT const uint64_t atto_actor_Counter_traits_v1[] = {24, 1, 99};
#elif IMAGE == REPLIES_CONVERTS || IMAGE == REPLIES_SAME_STATE
EXPORT const uint64_t atto_actor_Counter_traits_v1[] = {16, 1};
#elif IMAGE == SAYS_SILENT
EXPORT const uint64_t atto_actor_Counter_traits_v1[] = {16, 0};
#elif IMAGE == SHORT_TRAITS
EXPORT const uint64_t atto_actor_Counter_traits_v1[] = {8};
#elif IMAGE == BAD_TRAITS
EXPORT const uint64_t atto_actor_Counter_traits_v1[] = {16, 2};
#endif

#if IMAGE == CONVERTS || IMAGE == RESCALES || IMAGE == BAD_BLOCKS || IMAGE == REPLIES_CONVERTS || IMAGE == REPLIES_SAME_STATE
struct block { uint64_t reverse, count; const uint64_t *fields; int (*run)(void *, const int64_t *, uint64_t, int64_t *, uint64_t); };
static const uint64_t header[] = {NAME_TOTAL, IMAGE == BAD_BLOCKS ? 9 : 0};
static int upgrade(void *context, const int64_t *old, uint64_t olds, int64_t *new, uint64_t news) {
    (void)context;
    if (olds != 1 || news != FIELDS || old[0] == 13) return 1; /* 13 stands for failed arithmetic */
    new[0] = old[0] * 100;
    if (FIELDS == 2) new[1] = 1;
    return 0;
}
static int downgrade(void *context, const int64_t *old, uint64_t olds, int64_t *new, uint64_t news) {
    (void)context;
    if (olds != FIELDS || news != 1) return 1;
    new[0] = old[0] / 100;
    return 0;
}
static const struct block entries[] = {{0, 1, header, upgrade}, {1, 1, header, downgrade}};
EXPORT const struct { uint64_t count; const struct block *entries; } atto_actor_Counter_migrations_v1 = {2, entries};
#endif

int ores_actor_i64_heap_field_try_init(void *, uint64_t, uint64_t, uint64_t, int64_t, int);
int ores_actor_i64_heap_field_try_read(void *, uint64_t, uint64_t, uint64_t, int64_t *);
int ores_actor_i64_heap_field_try_write(void *, uint64_t, uint64_t, uint64_t, int64_t);
int oreslang_source_actor_frame_push(void);
int oreslang_source_actor_frame_store_i64(int64_t);
int oreslang_source_actor_frame_load_i64(int64_t *);
int oreslang_source_actor_frame_pop(void);
void oreslang_source_actor_panic(void);

EXPORT void oreslang_actor_Counter_init(void *heap, uint64_t domain, uint64_t epoch) {
    ores_actor_i64_heap_field_try_init(heap, domain, epoch, 0, 0, IMAGE != FROZEN);
    if (FIELDS == 2) ores_actor_i64_heap_field_try_init(heap, domain, epoch, 1, IMAGE == ADDS_FIELD ? 5 : 0, 1);
}

/* Messages from -1 down misbehave and ignore every refusal, as a miscompiled
 * image would. The host must not let such a turn succeed. */
EXPORT int64_t oreslang_actor_Counter_on_message(void *heap, uint64_t domain, uint64_t epoch, int64_t message) {
    int64_t total = 0, m = 0, scratch;
    if (message != -1) oreslang_source_actor_frame_push();
    oreslang_source_actor_frame_store_i64(message);
    oreslang_source_actor_frame_load_i64(&m);
    ores_actor_i64_heap_field_try_read(heap, domain, epoch, 0, &total);
    if (message == -2) ores_actor_i64_heap_field_try_read(heap, domain, epoch, FIELDS, &scratch);
    if (message == -3) ores_actor_i64_heap_field_try_write(heap, domain, epoch + 1, 0, 1);
    if (message == -4) ores_actor_i64_heap_field_try_init(heap, domain, epoch, 0, 1, 1);
    if (message == -5) { oreslang_source_actor_panic(); return 0; } /* LLVM returns without a pop */
    if (message == -6) return total;                                /* forgets the pop */
    total += IMAGE == DOUBLES ? 2 * m : m;
    ores_actor_i64_heap_field_try_write(heap, domain, epoch, 0, total);
    if (IMAGE == ADDS_FIELD) {
        int64_t seen = 0;
        ores_actor_i64_heap_field_try_read(heap, domain, epoch, 1, &seen);
        ores_actor_i64_heap_field_try_write(heap, domain, epoch, 1, seen + 1);
        total = total * 1000 + seen + 1;
    }
    oreslang_source_actor_frame_pop();
    return total;
}
