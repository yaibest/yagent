/* rpc/acp.h on real processes: what one leaves running ends with it, answers owed by a time; rpc/jsonl.h's buffer. */
#include "rpc/acp.h"
#include "rpc/jsonl.h"
#include "unit.h"
#include <string.h>

static int nobjects;
static void count_object(void *u, yyjson_val *obj) { (void)u; (void)obj; nobjects++; }

static void test_jsonl_keep(void) {   /* a long line's memory is given back once it is used up; a short one's is kept */
    ya_jsonl j = { .on_object = count_object };
    nobjects = 0;
    size_t n = 3u << 20;
    char *big = malloc(n);
    memset(big, 'x', n);
    memcpy(big, "{\"a\":\"", 6);
    CHECK(ya_jsonl_feed(&j, big, n));
    CHECK(j.partial.len == n && j.partial.cap >= n);
    CHECK(ya_jsonl_feed(&j, "\"}\n{\"b\":", 8));
    CHECK(nobjects == 1);
    CHECK(ya_jsonl_feed(&j, "1}\n", 3));
    CHECK(nobjects == 2 && j.partial.len == 0 && j.partial.cap == 0);
    CHECK(ya_jsonl_feed(&j, "{\"c\"", 4) && ya_jsonl_feed(&j, ":1}\n", 4));
    CHECK(nobjects == 3 && j.partial.cap > 0);
    ya_jsonl_free(&j);
    free(big);
}

#ifndef _WIN32
#include <signal.h>
#include <unistd.h>

typedef struct { int ended; int64_t status; int child; char tail[4096]; ya_rpc *rpc; int second; } probe;

static void on_msg(ya_rpc *r, yyjson_val *msg, void *u) {
    probe *p = u;
    yyjson_val *c = yyjson_obj_get(msg, "child");
    if (c) p->child = yyjson_get_int(c);
    if (p->second && yyjson_obj_get(msg, "init")) { p->second = 0; ya_rpc_expect(r, "the message", 1); }
}
static void on_end(ya_rpc *r, int64_t status, const char *tail, void *u) {
    (void)r;
    probe *p = u;
    p->ended++;
    p->status = status;
    snprintf(p->tail, sizeof p->tail, "%s", tail);
}
static const ya_rpc_handlers H = { on_msg, on_end, NULL };

static probe run_sh(const char *script, bool end_it, bool keep, bool second) {
    uv_loop_t *loop = uv_default_loop();   /* (one for all: the waits' timer is made once) */
    probe p = { 0 };
    p.second = second;
    char *argv[] = { "/bin/sh", "-c", (char *)script, NULL }, *env[] = { "PATH=/usr/bin:/bin", NULL }, *err = NULL;
    ya_rpc *r = ya_rpc_spawn(loop, argv, NULL, env, &H, &p, &err);
    CHECK(r != NULL);
    free(err);
    if (!r) return p;
    if (keep) ya_rpc_keep_rest(r);
    if (second) ya_rpc_expect(r, "initialize", 5);
    while (end_it && !p.child && !p.ended) uv_run(loop, UV_RUN_ONCE);
    if (end_it) ya_rpc_kill(r);
    uv_run(loop, UV_RUN_DEFAULT);
    CHECK(p.ended == 1);
    return p;
}

static bool gone(int pid) {   /* within a second (init has to reap it) */
    for (int i = 0; i < 100 && kill(pid, 0) == 0; i++) usleep(10000);
    return kill(pid, 0) != 0;
}

/* a child that takes no notice of SIGTERM, its output elsewhere (so the pipes close with the leader) */
#define CHILD "sh -c 'trap \"\" TERM; echo \"{\\\"child\\\":$$}\"; exec >/dev/null 2>&1 </dev/null; sleep 30 & wait; sleep 30' & "

static void test_group(void) {
    probe p = run_sh(CHILD "sleep 30", true, false, false);      /* asked to end: the leader goes at SIGTERM, the child is killed */
    CHECK(p.child > 0 && gone(p.child));
    p = run_sh(CHILD "sleep 0.5; exit 3", false, false, false);  /* went by itself */
    CHECK(p.status == 3 && p.child > 0 && gone(p.child));
    p = run_sh(CHILD "sleep 0.5; exit 0", false, true, false);   /* a login: what it opened stays */
    CHECK(p.child > 0 && kill(p.child, 0) == 0);
    if (p.child > 0) kill(p.child, SIGKILL);
}

static void test_expect(void) {   /* a wait made as the answer to the first came: kept, and it ends the one that says no more */
    probe p = run_sh("echo '{\"init\":1}'; exec sleep 30", false, false, true);
    CHECK(strstr(p.tail, "no answer to the message") != NULL);
}
#endif

void test_rpc(void) {
    test_jsonl_keep();
#ifndef _WIN32
    test_group();
    test_expect();
#endif
}
