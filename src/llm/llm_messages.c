/* Anthropic's Messages (api-client.md AP6): the request's body, each streamed event (message_start,
 * content_block_start/delta/stop, message_delta, message_stop, ping, error) and a whole answer read into llm.h's events.
 * The data's own "type" is what counts (the event line says the same). Fields not known are passed over. Pure. */
#include "llm/llm_codec.h"
#include <stdlib.h>
#include <string.h>

char *ya_llm_messages_body(const ya_llm_req *r, const ya_llm_quirks *q, size_t *n) {
    (void)q;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o = yyjson_mut_obj(d), *msgs = yyjson_mut_arr(d);
    yyjson_mut_obj_add_str(d, o, "model", r->model ? r->model : "");
    yyjson_mut_obj_add_int(d, o, "max_tokens", r->max_tokens > 0 ? r->max_tokens : 1024);   /* (required here) */
    if (r->system && *r->system) yyjson_mut_obj_add_str(d, o, "system", r->system);
    for (int i = 0; i < r->nmsgs; i++) {
        yyjson_mut_val *m = yyjson_mut_obj(d);
        yyjson_mut_obj_add_str(d, m, "role", r->msgs[i].role ? r->msgs[i].role : "user");
        yyjson_mut_obj_add_str(d, m, "content", r->msgs[i].content ? r->msgs[i].content : "");
        yyjson_mut_arr_append(msgs, m);
    }
    yyjson_mut_obj_add_val(d, o, "messages", msgs);
    yyjson_mut_obj_add_bool(d, o, "stream", true);
    if (r->temperature >= 0) yyjson_mut_obj_add_real(d, o, "temperature", r->temperature);
    /* (reasoning off: no "thinking" asked for is off) */
    yyjson_mut_doc_set_root(d, o);
    char *out = yyjson_mut_write(d, 0, n);
    yyjson_mut_doc_free(d);
    if (!out) abort();
    return out;
}

static bool is(const char *s, size_t n, const char *w) { size_t k = strlen(w); return s && n == k && !memcmp(s, w, k); }

static int finish_of(const char *s, size_t n) {
    if (is(s, n, "end_turn") || is(s, n, "stop_sequence")) return YA_LLM_STOP;
    if (is(s, n, "max_tokens")) return YA_LLM_LENGTH;
    if (is(s, n, "tool_use")) return YA_LLM_TOOL;
    if (is(s, n, "refusal")) return YA_LLM_FILTER;
    return YA_LLM_OTHER;
}

static void usage(ya_llm_dec *d, yyjson_val *us, ya_llm_fn fn, void *u) {
    if (!yyjson_is_obj(us)) return;
    ya_llm_event e = { 0 };
    e.kind = YA_LLM_USAGE;
    e.in = ya_llm_jint(us, "input_tokens");
    e.out = ya_llm_jint(us, "output_tokens");
    e.cache_read = ya_llm_jint(us, "cache_read_input_tokens");
    e.cache_write = ya_llm_jint(us, "cache_creation_input_tokens");
    if (e.in || e.out || e.cache_read || e.cache_write) ya_llm_say(d, fn, u, &e);
}

static int err_of(const char *t, size_t n) {
    if (is(t, n, "authentication_error") || is(t, n, "permission_error")) return YA_LLM_E_AUTH;
    if (is(t, n, "not_found_error")) return YA_LLM_E_MODEL;
    if (is(t, n, "rate_limit_error")) return YA_LLM_E_RATE;
    if (is(t, n, "invalid_request_error")) return YA_LLM_E_REJECTED;
    return YA_LLM_E_SERVER;   /* (overloaded_error, api_error ...) */
}

static void block_start(ya_llm_dec *d, yyjson_val *root, yyjson_val *cb, ya_llm_fn fn, void *u) {
    size_t nt, nid, nname, ntext;
    const char *t = ya_llm_jstr(cb, "type", &nt);
    int index = ya_llm_jindex(root, "index", 0);
    if (is(t, nt, "tool_use")) {
        int slot = ya_llm_tool_slot(d, index, true);
        if (slot < 0) { ya_llm_fail(d, fn, u, YA_LLM_E_PROTOCOL, "too many tool calls"); return; }
        d->tools[slot].open = true;
        ya_llm_event e = { 0 };
        e.kind = YA_LLM_TOOL_START;
        e.index = index;
        e.id = ya_llm_jstr(cb, "id", &nid);
        e.nid = nid;
        e.text = ya_llm_jstr(cb, "name", &nname);
        e.n = nname;
        ya_llm_say(d, fn, u, &e);
    } else if (is(t, nt, "text")) {
        const char *s = ya_llm_jstr(cb, "text", &ntext);
        ya_llm_say_text(d, fn, u, YA_LLM_TEXT, s, ntext);
    } else if (is(t, nt, "thinking")) {
        const char *s = ya_llm_jstr(cb, "thinking", &ntext);
        ya_llm_say_text(d, fn, u, YA_LLM_REASONING, s, ntext);
    }
}

void ya_llm_messages_event(ya_llm_dec *d, const char *ev, size_t nev, yyjson_val *root, ya_llm_fn fn, void *u) {
    (void)ev; (void)nev;
    size_t nt;
    const char *t = ya_llm_jstr(root, "type", &nt);
    if (is(t, nt, "message_start")) usage(d, yyjson_obj_get(yyjson_obj_get(root, "message"), "usage"), fn, u);
    else if (is(t, nt, "content_block_start")) block_start(d, root, yyjson_obj_get(root, "content_block"), fn, u);
    else if (is(t, nt, "content_block_delta")) {
        yyjson_val *delta = yyjson_obj_get(root, "delta");
        size_t nd, n;
        const char *dt = ya_llm_jstr(delta, "type", &nd), *s;
        if (is(dt, nd, "text_delta") && (s = ya_llm_jstr(delta, "text", &n))) ya_llm_say_text(d, fn, u, YA_LLM_TEXT, s, n);
        else if (is(dt, nd, "thinking_delta") && (s = ya_llm_jstr(delta, "thinking", &n))) ya_llm_say_text(d, fn, u, YA_LLM_REASONING, s, n);
        else if (is(dt, nd, "input_json_delta") && (s = ya_llm_jstr(delta, "partial_json", &n))) {
            int slot = ya_llm_tool_slot(d, ya_llm_jindex(root, "index", 0), false);
            if (slot >= 0) ya_llm_tool_args(d, fn, u, slot, s, n);
        }
    } else if (is(t, nt, "content_block_stop")) ya_llm_tool_end(d, fn, u, ya_llm_tool_slot(d, ya_llm_jindex(root, "index", 0), false));
    else if (is(t, nt, "message_delta")) {
        size_t n;
        const char *sr = ya_llm_jstr(yyjson_obj_get(root, "delta"), "stop_reason", &n);
        if (sr) { d->finish = finish_of(sr, n); d->have_finish = true; }
        usage(d, yyjson_obj_get(root, "usage"), fn, u);
    } else if (is(t, nt, "message_stop")) ya_llm_finish(d, fn, u);
    else if (is(t, nt, "error")) {
        yyjson_val *e = yyjson_obj_get(root, "error");
        size_t n, ne;
        const char *m = ya_llm_jstr(e, "message", &n), *et = ya_llm_jstr(e, "type", &ne);
        char *why = m ? yb_strndup(m, yb_utf8_cut(m, n, 500)) : NULL;
        ya_llm_fail(d, fn, u, err_of(et, ne), why ? why : "the server stopped with an error");
        free(why);
    }
    /* (ping and anything new: passed over) */
}

void ya_llm_messages_whole(ya_llm_dec *d, yyjson_val *root, ya_llm_fn fn, void *u) {
    size_t nt;
    const char *t = ya_llm_jstr(root, "type", &nt);
    if (is(t, nt, "error")) { ya_llm_messages_event(d, NULL, 0, root, fn, u); return; }
    usage(d, yyjson_obj_get(root, "usage"), fn, u);
    size_t i, m;
    yyjson_val *b;
    yyjson_arr_foreach(yyjson_obj_get(root, "content"), i, m, b) {
        size_t nb, n;
        const char *bt = ya_llm_jstr(b, "type", &nb), *s;
        if (is(bt, nb, "text") && (s = ya_llm_jstr(b, "text", &n))) ya_llm_say_text(d, fn, u, YA_LLM_TEXT, s, n);
        else if (is(bt, nb, "thinking") && (s = ya_llm_jstr(b, "thinking", &n))) ya_llm_say_text(d, fn, u, YA_LLM_REASONING, s, n);
        else if (is(bt, nb, "tool_use")) {
            int slot = ya_llm_tool_slot(d, (int)i, true);
            if (slot < 0) { ya_llm_fail(d, fn, u, YA_LLM_E_PROTOCOL, "too many tool calls"); return; }
            d->tools[slot].open = true;
            size_t nid, nname, na = 0;
            ya_llm_event e = { 0 };
            e.kind = YA_LLM_TOOL_START;
            e.index = (int)i;
            e.id = ya_llm_jstr(b, "id", &nid);
            e.nid = nid;
            e.text = ya_llm_jstr(b, "name", &nname);
            e.n = nname;
            ya_llm_say(d, fn, u, &e);
            char *args = yyjson_val_write(yyjson_obj_get(b, "input"), 0, &na);
            if (args) { ya_llm_tool_args(d, fn, u, slot, args, na); free(args); }
            ya_llm_tool_end(d, fn, u, slot);
        }
        if (d->done) return;
    }
    size_t ns;
    const char *sr = ya_llm_jstr(root, "stop_reason", &ns);
    if (sr) { d->finish = finish_of(sr, ns); d->have_finish = true; }
}
