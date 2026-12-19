#!/bin/sh
# The PHP FFI loader needs a preprocessor-free copy of atto/actor.h. Verify it
# cannot drift: compiling it after the real header turns any signature mismatch
# into a conflicting-types error, and the declaration counts must match.
set -e
cd "$(dirname "$0")/.."
HDR=src/include/atto/actor.h
FFI=langs/php/src/atto_actor.ffi.h
${CC:-cc} -std=c11 -fsyntax-only -Werror -include stdint.h -include "$HDR" -x c "$FFI"
want=$(grep -c '^ATTO_API' "$HDR")
have=$(grep -cE '^[a-z0-9_ ]+[ *]+atto_[a-z0-9_]+\(' "$FFI")
if [ "$want" != "$have" ]; then
  echo "check-ffi-headers: $HDR declares $want functions, $FFI declares $have" >&2
  exit 1
fi
echo "check-ffi-headers: $have declarations in sync"
