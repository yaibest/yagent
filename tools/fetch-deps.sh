#!/bin/bash
# YAgent alone (deps.lock): ybase at its commit into build/deps/ybase, then ybase's own dependencies (its
# tools/fetch-deps.sh). YAGENT_YBASE_FROM=<a ybase checkout>: that one used in place (a symlink); YBASE_DEPS_FROM is
# passed on to ybase's script (a ycode checkout's third_party/ instead of cloning ycode).
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=$ROOT/build/deps
mkdir -p "$OUT"
read -r URL REV <<<"$(awk '$1 == "ybase" { print $2, $3 }' "$ROOT/deps.lock")"
if [ -n "${YAGENT_YBASE_FROM:-}" ]; then
    rm -rf "$OUT/ybase"; ln -s "$(cd "$YAGENT_YBASE_FROM" && pwd)" "$OUT/ybase"
    echo "deps: ybase from $YAGENT_YBASE_FROM"
elif [ "$(git -C "$OUT/ybase" rev-parse HEAD 2>/dev/null)" != "$REV" ]; then
    rm -rf "$OUT/ybase"
    git clone -q "$URL" "$OUT/ybase" && git -C "$OUT/ybase" checkout -q "$REV"
    echo "deps: ybase $REV"
fi
"$OUT/ybase/tools/fetch-deps.sh"
