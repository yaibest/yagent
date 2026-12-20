/* The agent's loop (run/run.h; ycode's docs/design/agent/agent-loop.md): any bytes as the model's answers, one stream
 * of server-sent events per request (split at each 0 byte, the first byte choosing the protocol), through the real
 * decoder into a run with an automatic tool, an asked one (answered by a byte) and a denied one. The run ends exactly
 * once, says nothing after its end, and frees cleanly (ASan). */
#include "run/run.h"
#include "text/sse.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static ya_llm_fn fake_fn;
static void *fake_u;
static int ended;
static uint64_t asked;

static uint64_t fake_start(const ya_llm_req *r, ya_llm_fn fn, void *u) {
    ya_llm_quirks q;
    memset(&q, 0, sizeof q);
    size_t n;
    free(r->api == YA_LLM_MESSAGES ? ya_llm_messages_body(r, &q, &n) : ya_llm_chat_body(r, &q, &n));   /* (the history encoded) */
    fake_fn = fn;
    fake_u = u;
    return 1;
}
static void fake_cancel(uint64_t id) { (void)id; fake_fn = NULL; }

static void on_run(void *u, const ya_run_event *e) {
    (void)u;
    if (ended) abort();   /* (said after its end) */
    volatile char x = 0;
    for (size_t i = 0; i < e->n; i++) x ^= e->text[i];
    (void)x;
    if (e->kind == YA_RUN_ASK) asked = e->call;
    if (e->kind == YA_RUN_DONE || e->kind == YA_RUN_ERROR) ended = 1;
}

static void tool_now(ya_run *r, uint64_t call, const char *args, size_t n, void *u) { (void)u; ya_run_tool_done(r, call, true, args, n); }

typedef struct { ya_llm_dec *d; } st;
static void on_ev(void *u, const ya_llm_event *e) { (void)u; if (fake_fn) fake_fn(fake_u, e); }
static void on_sse(void *u, const char *ev, size_t nev, const char *data, size_t nd) { st *s = u; ya_llm_dec_event(s->d, ev, nev, data, nd, on_ev, s); }

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2) return 0;
    static const ya_run_tool tools[] = {
        { "read", "Reads", "{\"type\":\"object\"}", YA_TOOL_AUTO, tool_now, NULL },
        { "write", "Writes", "{\"type\":\"object\"}", YA_TOOL_ASK, tool_now, NULL },
        { "rm", "Removes", "{\"type\":\"object\"}", YA_TOOL_DENY, tool_now, NULL },
    };
    ended = 0;
    asked = 0;
    fake_fn = NULL;
    ya_run_opts o;
    memset(&o, 0, sizeof o);
    o.req.api = data[0] & 1 ? YA_LLM_MESSAGES : YA_LLM_CHAT;
    o.req.model = "m";
    o.req.max_tokens = 100;
    o.req.temperature = -1;
    o.tools = tools;
    o.ntools = 3;
    o.max_steps = 8;
    o.max_result = 256;
    o.max_history = 64u << 10;
    o.fn = on_run;
    o.start = fake_start;
    o.cancel = fake_cancel;
    ya_run *r = ya_run_start(&o, "go");
    size_t at = 2;
    while (r && !ended && at < size) {
        if (asked) { uint64_t c = asked; asked = 0; ya_run_answer(r, c, data[at] & 1); at++; continue; }
        if (!fake_fn) break;
        const uint8_t *end = memchr(data + at, 0, size - at);
        size_t n = end ? (size_t)(end - (data + at)) : size - at;
        ya_llm_dec d = { 0 };
        d.api = o.req.api;
        st s = { &d };
        yb_sse sse = { 0 };
        sse.max = 4096;
        yb_sse_feed(&sse, (const char *)data + at, n, on_sse, &s);
        yb_sse_free(&sse);
        ya_llm_dec_end(&d, on_ev, &s);   /* (the stream's end: DONE or ERROR, whatever it said) */
        ya_llm_dec_free(&d);
        at += n + 1;
    }
    if (r && !ended && (data[1] & 1)) ya_run_cancel(r);
    ya_run_free(r);
    return 0;
}
