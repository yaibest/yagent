/* A tiny test harness: CHECK counts failures, the suites live in test_*.c. */
#ifndef YC_UNIT_H
#define YC_UNIT_H
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#ifdef _WIN32   /* POSIX's time calls under the Windows CRT's names */
#define timegm _mkgmtime
static inline struct tm *unit_gmtime_r(const time_t *t, struct tm *out) { return gmtime_s(out, t) ? NULL : out; }
#define gmtime_r unit_gmtime_r
#endif

/* An environment variable set or removed for a test, on every platform (Windows has no setenv; tools/check-deps.sh
 * keeps the tests to these). A time zone is written the POSIX way ("CST-8"): the Windows CRT reads no IANA names
 * ("Asia/Shanghai" is UTC there); unit_tzset after changing TZ */
static inline void unit_setenv(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}
static inline void unit_unsetenv(const char *name) {
#ifdef _WIN32
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
}
static inline void unit_tzset(void) {
#ifdef _WIN32
    _tzset();
#else
    tzset();
#endif
}

extern int unit_checks, unit_failures;

/* a fresh folder under the temporary directory, "<tmp>/<prefix>-XXXXXX" made (main.c); NULL when it fails. And one
 * removed with what is in it */
char *unit_tmpdir(char *buf, size_t cap, const char *prefix);
void unit_rmtree(const char *dir);
#define CHECK(cond) do { unit_checks++; if (!(cond)) { unit_failures++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)


void test_acp_meta(void);
void test_llm(void);
void test_run(void);
void test_rpc(void);
void test_drv(void);
void test_mcplib(void);
void test_modelmeta(void);
void test_tooldetail(void);
void test_toolrow(void);

#endif
