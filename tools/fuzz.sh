#!/bin/bash
# Fuzzes YAgent's code that parses outside input (tests/fuzz). Usage:
#   tools/fuzz.sh [seconds per target] [target ...]    default: 60 s, every target
#   tools/fuzz.sh replay [target ...]                  only the seeds, once each (fast; any clang)
# Needs a clang with libFuzzer for fuzzing (Homebrew's LLVM, or set CC). New inputs collect in build-fuzz/corpus/<target>;
# a crash leaves crash-* there and stops. To keep an input as a regression seed, copy it to tests/fuzz/corpus/<target>.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SECONDS_EACH=60
if [ "${1:-}" = replay ]; then SECONDS_EACH=0; shift; elif [[ "${1:-}" =~ ^[0-9]+$ ]]; then SECONDS_EACH=$1; shift; fi
TARGETS=("$@")
[ ${#TARGETS[@]} -eq 0 ] && TARGETS=($(cd "$ROOT/tests/fuzz" && ls fuzz_*.c | sed 's/\.c$//'))
CC=${CC:-}
if [ -z "$CC" ]; then
    for c in /opt/homebrew/opt/llvm/bin/clang /usr/local/opt/llvm/bin/clang clang; do command -v "$c" >/dev/null && { CC=$c; break; }; done
fi
BUILD=$ROOT/build-fuzz
cmake -S "$ROOT" -B "$BUILD" -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER="$CC" -DYAGENT_FUZZ=ON -DYAGENT_DEPS_DIR="$ROOT/build/deps" >/dev/null
cmake --build "$BUILD" -j8 --target "${TARGETS[@]}" >/dev/null
export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0}
for t in "${TARGETS[@]}"; do
    seeds=$ROOT/tests/fuzz/corpus/${t#fuzz_}
    work=$BUILD/corpus/${t#fuzz_}
    mkdir -p "$work"
    bin=$BUILD/tests/fuzz/$t
    if [ "$SECONDS_EACH" = 0 ] || ! grep -q LLVMFuzzerRunDriver "$bin" 2>/dev/null; then
        echo "== $t: replay"
        [ -d "$seeds" ] && "$bin" "$seeds"/* >/dev/null 2>&1 || { [ -d "$seeds" ] && { echo "$t: a seed failed"; "$bin" "$seeds"/* 2>&1 | tail -20; exit 1; }; }
    else
        echo "== $t: $SECONDS_EACH s"
        (cd "$work" && "$bin" -max_total_time="$SECONDS_EACH" -timeout=10 "$work" ${seeds:+$([ -d "$seeds" ] && echo "$seeds")} >/dev/null 2>&1) || { echo "$t: crashed, see $work"; exit 1; }
    fi
done
echo "fuzz: ${#TARGETS[@]} targets ok"
