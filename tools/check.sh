#!/bin/bash
# The quick check before a push: build, unit tests, the rules, the fuzz seeds, the Windows and Linux sources.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${BUILD:-$ROOT/build}
cd "$ROOT"
step() { local name=$1; shift; local t0=$SECONDS out; if out=$("$@" 2>&1); then echo "ok    $name ($((SECONDS - t0)) s)"; else echo "FAIL  $name"; tail -20 <<<"$out"; exit 1; fi; }
step "dependencies" tools/fetch-deps.sh
step "build" sh -c "cmake -S . -B '$BUILD' -DCMAKE_BUILD_TYPE=Debug -DYAGENT_ASAN=\${YAGENT_ASAN:-ON} >/dev/null && cmake --build '$BUILD' -j8"
step "unit tests" sh -c "'$BUILD/yagent_unit' | tail -1 | grep -q ' 0 failed'"
step "rules" tools/check-deps.sh
step "fuzz seeds" tools/fuzz.sh replay
step "Windows and Linux sources" tools/check-cross.sh
