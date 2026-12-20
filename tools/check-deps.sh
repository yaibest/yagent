#!/bin/bash
# YAgent's rules (CLAUDE.md): it includes only itself and ybase ("base/", "os/", "text/", "syntax/"); no UI library and
# no application (proto/, core/, ui/, client/); no program's name in the code (YB_APP); bare snprintf and qsort not used.
cd "$(dirname "$0")/.."
status=0
while IFS= read -r hit; do
    dep=$(sed -n 's/.*#include "\([a-z_]*\)\/.*/\1/p' <<<"${hit#*:*:}")
    case " llm rpc mcp tool model present drv run base os text syntax " in *" $dep "*) ;; *) echo "check-deps: $hit: YAgent may not include $dep/"; status=1 ;; esac
done < <(grep -rn '#include "[a-z_]*/' src --include='*.c' --include='*.h')
while IFS= read -r hit; do echo "check-deps: $hit: no UI library in YAgent"; status=1; done < <(grep -rnE '#include [<"](cui|ykit|ghostty)/' src)
while IFS= read -r hit; do
    case $hit in src/present/*) echo "check-deps: $hit: present/ is pure (a phone builds it): no os/"; status=1 ;; esac
done < <(grep -rn '#include "os/' src/present)
while IFS= read -r hit; do echo "check-deps: $hit: a program's name in the code (use YB_APP: ybase's base/app.h)"; status=1; done \
    < <(find src -name '*.[ch]' -print0 | xargs -0 perl -ne '($c = $_) =~ s{/\*.*?(\*/|$)}{}g; $c =~ s{//.*}{}; $c =~ s{^\s*\*.*}{};
          print "$ARGV:$.: $_" if $c =~ /"[^"]*([Yy][Cc]ode|YCODE_|[Yy][Rr]emote|YREMOTE_)[^"]*"/; close ARGV if eof')
while IFS= read -r hit; do echo "check-deps: $hit: bare snprintf (use yb_snprintf)"; status=1; done < <(grep -rnE '(^|[^_a-z])snprintf\(' src)
while IFS= read -r hit; do echo "check-deps: $hit: bare qsort (use yb_qsort)"; status=1; done < <(grep -rnE '(^|[^_a-z])qsort\(' src)
exit $status
