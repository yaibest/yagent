/* What the two protocols' codecs share (llm.h): the events said once, tool calls kept track of, the dispatch, an
 * error body read. Pure. */
#include "llm/llm_codec.h"
#include <stdlib.h>
#include <string.h>

void ya_llm_say(ya_llm_dec *d, ya_llm_fn fn, void *u, ya_llm_event *e) {
    if (d->done) return;
    if (e->kind == YA_LLM_DONE || e->kind == YA_LLM_ERROR) d->done = true;
    fn(u, e);
}

void ya_llm_say_text(ya_llm_dec *d, ya_llm_fn fn, void *u, int kind, const char *s, size_t n) {
    if (!s || !n) return;
    ya_llm_event e = { 0 };
    e.kind = kind;
    e.text = s;
    e.n = n;
    ya_llm_say(d, fn, u, &e);
}

void ya_llm_fail(ya_llm_dec *d, ya_llm_fn fn, void *u, int err, const char *why) {
    ya_llm_event e = { 0 };
    e.kind = YA_LLM_ERROR;
    e.err = err;
    e.text = why;
    e.n = why ? strlen(why) : 0;
    ya_llm_say(d, fn, u, &e);
}

int ya_llm_tool_slot(ya_llm_dec *d, int index, bool make) {
    for (int i = 0; i < d->ntools; i++) if (d->tools[i].index == index) return i;
    if (!make || d->ntools >= YA_LLM_TOOLS_MAX) return -1;
    d->tools[d->ntools].index = index;
    d->tools[d->ntools].open = false;
    d->tool_bytes[d->ntools] = 0;
    return d->ntools++;
}

bool ya_llm_tool_args(ya_llm_dec *d, ya_llm_fn fn, void *u, int slot, const char *s, size_t n) {
    if (!n) return true;
    if (d->tool_bytes[slot] + n > YA_LLM_TOOL_ARGS_MAX) { ya_llm_fail(d, fn, u, YA_LLM_E_PROTOCOL, "a tool call's arguments are too long"); return false; }
    d->tool_bytes[slot] += n;
    ya_llm_event e = { 0 };
    e.kind = YA_LLM_TOOL_ARGS;
    e.index = d->tools[slot].index;
    e.text = s;
    e.n = n;
    ya_llm_say(d, fn, u, &e);
    return true;
}

void ya_llm_tool_end(ya_llm_dec *d, ya_llm_fn fn, void *u, int slot) {
    if (slot < 0 || !d->tools[slot].open) return;
    d->tools[slot].open = false;
    ya_llm_event e = { 0 };
    e.kind = YA_LLM_TOOL_END;
    e.index = d->tools[slot].index;
    ya_llm_say(d, fn, u, &e);
}

void ya_llm_tools_end(ya_llm_dec *d, ya_llm_fn fn, void *u) {
    for (int i = 0; i < d->ntools; i++) ya_llm_tool_end(d, fn, u, i);
}

void ya_llm_finish(ya_llm_dec *d, ya_llm_fn fn, void *u) {
    ya_llm_tools_end(d, fn, u);
    ya_llm_event e = { 0 };
    e.kind = YA_LLM_DONE;
    e.finish = d->have_finish ? d->finish : YA_LLM_STOP;
    ya_llm_say(d, fn, u, &e);
}

/* a count (tokens): 0 when it is not a number, or not a sane one (negative, past 10^15: a server's nonsense, never cast
 * into an int64 it does not fit) */
int64_t ya_llm_jint(yyjson_val *o, const char *key) {
    yyjson_val *v = yyjson_obj_get(o, key);
    if (yyjson_is_uint(v)) { uint64_t x = yyjson_get_uint(v); return x <= 1000000000000000ull ? (int64_t)x : 0; }
    if (yyjson_is_sint(v)) { int64_t x = yyjson_get_sint(v); return x >= 0 && x <= 1000000000000000ll ? x : 0; }
    if (yyjson_is_real(v)) { double x = yyjson_get_real(v); return x >= 0 && x <= 1e15 ? (int64_t)x : 0; }
    return 0;
}

int ya_llm_jindex(yyjson_val *o, const char *key, int dflt) {
    yyjson_val *v = yyjson_obj_get(o, key);
    if (!yyjson_is_int(v)) return dflt;
    int64_t x = yyjson_get_sint(v);
    return yyjson_is_uint(v) && yyjson_get_uint(v) > 1000000 ? -1 : x >= 0 && x <= 1000000 ? (int)x : -1;   /* (a place: small, else none) */
}

const char *ya_llm_jstr(yyjson_val *o, const char *key, size_t *n) {
    yyjson_val *v = yyjson_obj_get(o, key);
    if (!yyjson_is_str(v)) { *n = 0; return NULL; }
    *n = yyjson_get_len(v);
    return yyjson_get_str(v);
}

/* ---- the dispatch ---- */

void ya_llm_dec_event(ya_llm_dec *d, const char *ev, size_t nev, const char *data, size_t nd, ya_llm_fn fn, void *u) {
    if (d->done) return;
    d->started = true;
    if (d->api == YA_LLM_CHAT && nd == 6 && !memcmp(data, "[DONE]", 6)) { ya_llm_finish(d, fn, u); return; }
    yyjson_doc *doc = yyjson_read(data, nd, 0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        if (++d->bad >= YA_LLM_BAD_EVENTS) ya_llm_fail(d, fn, u, YA_LLM_E_PROTOCOL, "the stream is not JSON");
        return;
    }
    d->bad = 0;
    if (d->api == YA_LLM_CHAT) ya_llm_chat_event(d, root, fn, u);
    else ya_llm_messages_event(d, ev, nev, root, fn, u);
    yyjson_doc_free(doc);
}

void ya_llm_dec_whole(ya_llm_dec *d, const char *json, size_t n, ya_llm_fn fn, void *u) {
    if (d->done) return;
    yyjson_doc *doc = yyjson_read(json, n, 0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) { yyjson_doc_free(doc); ya_llm_fail(d, fn, u, YA_LLM_E_PROTOCOL, "the answer is not JSON"); return; }
    if (d->api == YA_LLM_CHAT) ya_llm_chat_whole(d, root, fn, u);
    else ya_llm_messages_whole(d, root, fn, u);
    yyjson_doc_free(doc);
    if (!d->done) ya_llm_finish(d, fn, u);
}

void ya_llm_dec_end(ya_llm_dec *d, ya_llm_fn fn, void *u) {
    if (d->done) return;
    if (d->have_finish) { ya_llm_finish(d, fn, u); return; }   /* (a server that ends without its last word) */
    ya_llm_fail(d, fn, u, d->started ? YA_LLM_E_PROTOCOL : YA_LLM_E_EMPTY, d->started ? "the stream ended before the reply did" : NULL);
}

void ya_llm_dec_free(ya_llm_dec *d) { memset(d, 0, sizeof *d); }

char *ya_llm_error_text(const char *body, size_t n) {
    yyjson_doc *doc = body && n ? yyjson_read(body, n, 0) : NULL;
    yyjson_val *root = yyjson_doc_get_root(doc), *e = yyjson_obj_get(root, "error");
    size_t len = 0;
    const char *m = NULL;
    if (yyjson_is_obj(e)) m = ya_llm_jstr(e, "message", &len);
    else if (yyjson_is_str(e)) { m = yyjson_get_str(e); len = yyjson_get_len(e); }
    if (!m) m = ya_llm_jstr(root, "message", &len);
    if (!m) m = ya_llm_jstr(root, "detail", &len);
    char *out = m && len ? yb_strndup(m, yb_utf8_cut(m, len, 500)) : NULL;
    yyjson_doc_free(doc);
    return out;
}

struct yyjson_mut_val *ya_llm_schema(struct yyjson_mut_doc *d, const char *json) {
    yyjson_doc *in = json ? yyjson_read(json, strlen(json), 0) : NULL;
    yyjson_val *root = yyjson_doc_get_root(in);
    yyjson_mut_val *v = yyjson_is_obj(root) ? yyjson_val_mut_copy(d, root) : NULL;
    yyjson_doc_free(in);
    return v ? v : yyjson_mut_obj(d);
}
