#!/bin/sh
# The PHP FFI loader needs preprocessor-free copies of atto/actor.h and
# atto/native_image.h. Verify they cannot drift: compiling them after the real
# headers turns any signature mismatch into a conflicting-types error, the options
# struct must have the same layout, and the declaration counts must match.
set -e
cd "$(dirname "$0")/.."
INC=src/include/atto
PHP=langs/php/src
{
  cat $PHP/atto_actor.ffi.h $PHP/atto_native_image.ffi.h
  echo '_Static_assert(sizeof(atto_native_options) == sizeof(atto_native_options_fields), "options size");'
  for f in size mailbox_capacity max_heap_bytes message_type reply_type field_names; do
    echo "_Static_assert(offsetof(atto_native_options, $f) == offsetof(atto_native_options_fields, $f), \"$f\");"
  done
} | ${CC:-cc} -std=c11 -fsyntax-only -Werror -Isrc/include -include stdint.h -include stddef.h \
      -include $INC/actor.h -include $INC/native_image.h -x c -
for name in actor native_image; do
  want=$(grep -c '^ATTO_API' "$INC/$name.h")
  have=$(grep -cE '^[a-z0-9_ ]+[ *]+atto_[a-z0-9_]+\(' "$PHP/atto_$name.ffi.h")
  if [ "$want" != "$have" ]; then
    echo "check-ffi-headers: $name.h declares $want functions, atto_$name.ffi.h declares $have" >&2
    exit 1
  fi
  echo "check-ffi-headers: $name.h: $have declarations in sync"
done
