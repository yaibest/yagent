/* The model API codecs (core/llm, api-client.md AP12): any bytes as a stream of server-sent events of one protocol
 * (the first byte chooses it, the second the piece size), and the same bytes as a whole answer, and as a model's name
 * (a server's list gives them). The events stay within their bounds: nothing after DONE or ERROR, tool calls' places in
 * range, pointers inside what was read. */
#include "llm/llm.h"
#include "text/sse.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct { ya_llm_dec *d; int ended; } st;

static void on_ev(void *u, const ya_llm_event *e) {
    st *s = u;
    if (s->ended) abort();   /* (said after the end) */
    if (e->kind == YA_LLM_DONE || e->kind == YA_LLM_ERROR) s->ended = 1;
    volatile char x = 0;
    for (size_t i = 0; i < e->n; i++) x ^= e->text[i];
    for (size_t i = 0; i < e->nid; i++) x ^= e->id[i];
    (void)x;
}

static void on_sse(void *u, const char *ev, size_t nev, const char *data, size_t nd) {
    st *s = u;
    ya_llm_dec_event(s->d, ev, nev, data, nd, on_ev, s);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2) return 0;
    int api = data[0] & 1 ? YA_LLM_MESSAGES : YA_LLM_CHAT;
    size_t step = (size_t)(data[1] % 64) + 1;
    ya_llm_dec d = { 0 };
    d.api = api;
    st s = { &d, 0 };
    yb_sse sse = { 0 };
    sse.max = 4096;
    for (size_t at = 2; at < size; at += step) {
        size_t n = size - at < step ? size - at : step;
        if (yb_sse_feed(&sse, (const char *)data + at, n, on_sse, &s) < 0) break;
    }
    yb_sse_free(&sse);
    ya_llm_dec_end(&d, on_ev, &s);
    ya_llm_dec_free(&d);
    ya_llm_dec w = { 0 };
    w.api = api;
    st s2 = { &w, 0 };
    ya_llm_dec_whole(&w, (const char *)data + 2, size - 2, on_ev, &s2);
    ya_llm_dec_free(&w);
    free(ya_llm_error_text((const char *)data + 2, size - 2));
    char name[200];
    size_t nn = size - 2 < sizeof name - 1 ? size - 2 : sizeof name - 1;
    memcpy(name, data + 2, nn);
    name[nn] = 0;
    ya_llm_quirks q;
    ya_llm_quirks_for("https://api.openai.com/v1", name, &q);
    if ((q.think_off == 1) != (q.effort[0] != 0) || q.claude_off < 0 || q.claude_off > 3) abort();
    return 0;
}
