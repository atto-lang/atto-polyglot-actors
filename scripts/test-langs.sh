#!/bin/sh
# Runs every language binding's conformance suite whose toolchain is installed.
# Missing toolchains are reported as SKIPPED; with ATTO_REQUIRE_ALL=1 (CI) they fail.
# Usage: scripts/test-langs.sh [lang ...]
cd "$(dirname "$0")/.."
ROOT=$(pwd)
export ATTO_ROOT="$ROOT"
LANGS=${*:-"python nodejs ruby java rust dotnet php erlang go"}
pass=""; fail=""; skip=""

have() { command -v "$1" >/dev/null 2>&1; }
run() { # name, required-tool, command...
  name=$1; tool=$2; shift 2
  if ! have "$tool"; then
    skip="$skip $name"; echo "== $name: SKIPPED ($tool not installed)"
    [ -n "$ATTO_REQUIRE_ALL" ] && fail="$fail $name"   # CI: a missing toolchain is a failure
    return
  fi
  echo "== $name"
  if (cd "langs/$name" && sh -c "$*"); then pass="$pass $name"; else fail="$fail $name"; fi
}

for l in $LANGS; do
  case $l in
    python) run python python3 'python3 -m unittest discover -s tests -v' ;;
    nodejs) run nodejs node './build.sh && node --test test/*.test.js' ;;
    ruby)   run ruby ruby 'ruby test/test_actors.rb && ruby test/test_native_images.rb' ;;
    java)   run java javac './test.sh' ;;
    rust)   run rust cargo 'cargo test --quiet' ;;
    dotnet) run dotnet dotnet 'dotnet run --project Atto.Actors.Tests' ;;
    php)    run php php 'php -d ffi.enable=1 tests/conformance.php && php -d ffi.enable=1 tests/native_images.php' ;;
    erlang) run erlang erl 'make test' ;;
    go)     run go go 'go test -v ./...' ;;
    *) echo "unknown language: $l"; fail="$fail $l" ;;
  esac
done

echo
echo "passed: ${pass:- none}"
echo "skipped:${skip:- none}"
echo "failed: ${fail:- none}"
[ -z "$fail" ]
