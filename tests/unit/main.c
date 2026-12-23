/* YAgent's unit tests (tools/check.sh runs them). YAGENT_UNIT_ONLY=fs,proc: only those suites. */
#include "unit.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#else
#include <unistd.h>
#endif

int unit_checks, unit_failures;

/* YAGENT_UNIT_ONLY=net,proc: only those suites (their names without test_) */
static bool only(const char *name) {
    const char *w = getenv("YAGENT_UNIT_ONLY");
    if (!w || !*w) return true;
    size_t n = strlen(name);
    for (const char *p = w; *p;) {
        const char *e = strchr(p, ',');
        size_t k = e ? (size_t)(e - p) : strlen(p);
        if (k == n && !strncmp(p, name, n)) return true;
        p += k + (e ? 1 : 0);
    }
    return false;
}
#define RUN(t) do { if (only(&#t[5])) t(); } while (0)

int main(void) {
    RUN(test_rpc);
    RUN(test_drv);
    RUN(test_acp_meta);
    RUN(test_llm);
    RUN(test_run);
    RUN(test_mcplib);
    RUN(test_modelmeta);
    RUN(test_tooldetail);
    RUN(test_toolrow);
    printf("unit: %d checks, %d failed\n", unit_checks, unit_failures);
    return unit_failures != 0;
}

char *unit_tmpdir(char *buf, size_t cap, const char *prefix) {
#ifdef _WIN32
    const char *t = getenv("TEMP");
    snprintf(buf, cap, "%s\\%s-XXXXXX", t ? t : ".", prefix);
    if (_mktemp_s(buf, strlen(buf) + 1) != 0 || _mkdir(buf) != 0) return NULL;
    for (char *q = buf; *q; q++) if (*q == '\\') *q = '/';
    return buf;
#else
    snprintf(buf, cap, "/tmp/%s-XXXXXX", prefix);
    return mkdtemp(buf);
#endif
}

void unit_rmtree(const char *dir) {
    char cmd[1200];
#ifdef _WIN32
    snprintf(cmd, sizeof cmd, "rmdir /s /q \"%s\"", dir);
    for (char *q = cmd; *q; q++) if (*q == '/') *q = '\\';
#else
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
#endif
    if (system(cmd) != 0) fprintf(stderr, "  (could not remove %s)\n", dir);
}

