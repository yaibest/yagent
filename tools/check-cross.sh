#!/bin/bash
# Compile-checks YAgent's sources and unit tests for Windows and Linux with Zig (no linking): ZIG, or tools/zig-*/zig,
# or the one of the application ybase sits in (../../tools/zig-*/zig: ycode's third_party/ybase).
cd "$(dirname "$0")/.."
Z=${ZIG:-$(ls -d tools/zig-*/zig ../../tools/zig-*/zig 2>/dev/null | head -1)}
[ -x "$Z" ] || { echo "check-cross: no zig (set ZIG)"; exit 1; }
D=build/deps/ybase/build/deps/ycode/third_party
INC=(-Isrc -Ibuild/deps/ybase/src -I$D/libuv/include -I$D/yyjson/src -I$D/xz-embedded/src -I$D/wuffs -Ibuild/deps/stb -Itests/unit -DYAGENT_SOURCE_DIR='"."')
COMMON=()
while IFS= read -r f; do
    case $f in src/os/*_posix.c|src/os/*_win.c|src/os/*_mac.c|src/os/*_x11.c|src/os/*_fc.c|src/os/*_other.c|src/os/win32.c) ;; *) COMMON+=("$f") ;; esac
done < <(find src -name '*.c' | sort)
UNIT=($(find tests/unit -maxdepth 1 -name '*.c' | sort))
status=0
check() {
    local target=$1; shift
    local want="error|warning:"
    [ -n "${ONLY_ERRORS:-}" ] && want="error"
    local out
    out=$(printf '%s\n' "$@" | xargs -P 8 -n 1 "$Z" cc -target "$target" -std=c99 -D_GNU_SOURCE -fsyntax-only -Wall -Wno-unused-parameter "${INC[@]}" 2>&1 \
          | grep -E "$want" | grep -v "unused during compilation\|failed to rename")
    if [ -n "$out" ]; then echo "$out"; status=1; fi
}
echo "== windows"; check x86_64-windows-gnu "${COMMON[@]}"
ONLY_ERRORS=1 check x86_64-windows-gnu "${UNIT[@]}"
echo "== linux"; check x86_64-linux-gnu "${COMMON[@]}"
ONLY_ERRORS=1 check x86_64-linux-gnu "${UNIT[@]}"
exit $status
