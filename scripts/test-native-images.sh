#!/usr/bin/env bash
# Actors compiled by atto-source.llvm and atto-source.cranelift in this
# repository's host, for every pairing of running image and upgrade, under ASan
# and UBSan.
#
# Env:
#   ATTO_LLVM_ROOT       atto-source.llvm checkout
#   ATTOLANG_LLVMC       its built oreslang-llvmc
#   CLANG                clang matching its LLVM
#   ATTO_CRANELIFT_ROOT  atto-source.cranelift checkout
#   ATTOC_CRANELIFT      its built orescranelift
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
llvm="${ATTO_LLVM_ROOT:?}"; llvmc="${ATTOLANG_LLVMC:?}"; clang="${CLANG:-clang}"
cranelift_root="${ATTO_CRANELIFT_ROOT:?}"; cranelift="${ATTOC_CRANELIFT:?}"
cc="${CC:-cc}"
work="$(cd "$(mktemp -d)" && pwd -P)"; trap 'rm -rf "$work"' EXIT
fail() { echo "NATIVE_IMAGES_FAIL: $*" >&2; exit 1; }
settle() { local pid; for pid in "$@"; do wait "$pid" || fail "a parallel step failed"; done; }

mkdir "$work/src" "$work/llvm" "$work/cranelift"
versions=(counter-silent counter-v1 counter-v2 counter-v4-schema counter-v5-renamed v1 v2 v4-may-fail v5-on-start)
build() {
  local file="$1" drop='^//' compiler   # Cranelift's actor profile has no comments
  [ "$1" != counter-silent ] || { file=counter-v1; drop='^//|self\.send'; }
  local from="$cranelift_root/tests/fixtures/native-actor-image/$file.atto"
  [ -f "$from" ] || from="$llvm/tests/fixtures/atto-actor-migration/$file.atto"
  grep -vE "$drop" "$from" >"$work/src/$1.atto"
  "$llvmc" --target=host "--actor-state-manifest=$work/llvm/$1.manifest" "--actor-abi=$work/llvm/$1.attoabi" \
    "$work/src/$1.atto" >"$work/$1.ll"
  "$clang" -O2 -fPIC -Wno-override-module -c -x ir "$work/$1.ll" -o "$work/llvm/$1.o"
  "$cranelift" emit-native-actor-image-v1 "$work/src/$1.atto" \
    "$work/cranelift/$1.o" "$work/cranelift/$1.manifest"
  "$cranelift" emit-native-actor-interface-v1 "$work/src/$1.atto" \
    "$work/cranelift/$1.attoabi" "$work/cranelift/$1.attoi"
  for compiler in llvm cranelift; do
    "$cc" -shared -fPIC -I"$root/src/include" "$work/$compiler/$1.o" "$root/src/native_image_stub.c" \
      -o "$work/$compiler/$1.image"
  done
}
libs=(-lpthread); [ "$(uname -s)" = Darwin ] || libs+=(-ldl)
pids=()
for v in "${versions[@]}"; do build "$v" & pids+=("$!"); done
"$cc" -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
  -I"$root/src/include" "$root/src/tests/test_compiled_images.c" "$root/src/native_image.c" "$root/src/actor.c" \
  -o "$work/host" "${libs[@]}" & pids+=("$!")
settle "${pids[@]}"
pids=()
for running in llvm cranelift; do
  for upgrade in llvm cranelift; do
    { out="$("$work/host" "$work/$running" "$work/$upgrade")" || fail "running=$running upgrade=$upgrade"
      echo "$out running=$running upgrade=$upgrade"; } & pids+=("$!")
  done
done
settle "${pids[@]}"
# The same images from Python, next to a Python actor.
make -s -C "$root" all
for compiler in llvm cranelift; do
  ATTO_COMPILED_IMAGES="$work/$compiler" python3 "$root/langs/python/tests/test_native_images.py" -q CompiledImages \
    2>"$work/python.out" || { cat "$work/python.out" >&2; fail "python with $compiler images"; }
  echo "COMPILED_IMAGE_PYTHON_PASS compiler=$compiler"
done
echo NATIVE_IMAGES_POLYGLOT_HOST_V1_PASS
