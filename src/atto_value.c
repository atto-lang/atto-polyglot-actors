/* atto_value.c — constructors and accessors for the actor ABI value model.
 *
 * Pure functions over the 16-byte value struct; no allocation, no globals.
 * Accessors fail closed (see abi.h rule 4).
 */
#include "atto/abi.h"

#include <string.h>

atto_value_t atto_nil(void) {
  atto_value_t v;
  memset(&v, 0, sizeof(v));
  v.tag = (uint8_t)ATTO_NIL;
  return v;
}

atto_value_t atto_bool(bool b) {
  atto_value_t v = atto_nil();
  v.tag = (uint8_t)ATTO_BOOL;
  v.u.b = b;
  return v;
}

atto_value_t atto_i64(int64_t i) {
  atto_value_t v = atto_nil();
  v.tag = (uint8_t)ATTO_I64;
  v.u.i = i;
  return v;
}

atto_value_t atto_f64(double d) {
  atto_value_t v = atto_nil();
  v.tag = (uint8_t)ATTO_F64;
  v.u.f = d;
  return v;
}

atto_value_t atto_string(const char* p, uint32_t len) {
  atto_value_t v = atto_nil();
  if (p == NULL) return v;
  v.tag = (uint8_t)ATTO_STRING;
  v.len = len;
  v.u.ptr = p;
  return v;
}

atto_value_t atto_string_z(const char* z) {
  if (z == NULL) return atto_nil();
  return atto_string(z, (uint32_t)strlen(z));
}

atto_value_t atto_list(const atto_value_t* items, uint32_t len) {
  atto_value_t v = atto_nil();
  v.tag = (uint8_t)ATTO_LIST;
  v.len = len;
  v.u.ptr = items;
  return v;
}

atto_value_t atto_map(const atto_pair_t* pairs, uint32_t len) {
  atto_value_t v = atto_nil();
  v.tag = (uint8_t)ATTO_MAP;
  v.len = len;
  v.u.ptr = pairs;
  return v;
}

atto_value_t atto_pid(uint64_t pid) {
  atto_value_t v = atto_nil();
  v.tag = (uint8_t)ATTO_PID;
  v.u.pid = pid;
  return v;
}

uint8_t atto_tag(const atto_value_t* v) { return v->tag; }

bool atto_is(const atto_value_t* v, uint8_t tag) {
  return v->tag == tag;
}

bool atto_as_bool(const atto_value_t* v) {
  return v->tag == (uint8_t)ATTO_BOOL ? v->u.b : false;
}

int64_t atto_as_i64(const atto_value_t* v) {
  return v->tag == (uint8_t)ATTO_I64 ? v->u.i : 0;
}

double atto_as_f64(const atto_value_t* v) {
  return v->tag == (uint8_t)ATTO_F64 ? v->u.f : 0.0;
}

const char* atto_as_string(const atto_value_t* v, uint32_t* len) {
  if (v->tag != (uint8_t)ATTO_STRING) return NULL;
  if (len != NULL) *len = v->len;
  return (const char*)v->u.ptr;
}

bool atto_as_list(const atto_value_t* v, atto_list_t* out) {
  if (v->tag != (uint8_t)ATTO_LIST || out == NULL) return false;
  out->items = (const atto_value_t*)v->u.ptr;
  out->len = v->len;
  return true;
}

bool atto_as_map(const atto_value_t* v, atto_map_t* out) {
  if (v->tag != (uint8_t)ATTO_MAP || out == NULL) return false;
  out->pairs = (const atto_pair_t*)v->u.ptr;
  out->len = v->len;
  return true;
}

uint64_t atto_as_pid(const atto_value_t* v) {
  return v->tag == (uint8_t)ATTO_PID ? v->u.pid : 0;
}

const atto_value_t* atto_map_get(const atto_value_t* v, const char* key) {
  if (v->tag != (uint8_t)ATTO_MAP || key == NULL) return NULL;
  uint32_t key_len = (uint32_t)strlen(key);
  const atto_pair_t* pairs = (const atto_pair_t*)v->u.ptr;
  for (uint32_t i = 0; i < v->len; i++) {
    const atto_pair_t* p = &pairs[i];
    if (p->key_len == key_len && memcmp(p->key, key, key_len) == 0) {
      return &p->value;
    }
  }
  return NULL;
}