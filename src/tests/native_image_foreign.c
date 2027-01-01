/* A library that the "links_foreign" image links to. dlsym on the image also
 * finds these tables, which are not the image's. Taking either one shows: the
 * actor would not reply, and the empty migrations table would be refused. */
#include <stdint.h>

#define EXPORT __attribute__((visibility("default")))
EXPORT const uint64_t atto_actor_Counter_traits_v1[] = {16, 0};
EXPORT const struct { uint64_t count; const void *entries; } atto_actor_Counter_migrations_v1 = {0, 0};
