/* OpenAI's Chat Completions (api-client.md AP5): the request's body, each streamed chunk ("data: {...}", "[DONE]")
 * and a whole answer read into llm.h's events. Fields not known are passed over. Pure. */
#include "llm/llm_codec.h"
#include <stdlib.h>
#include <string.h>

char *ya_llm_chat_body(const ya_llm_req *r, const ya_llm_quirks *q, size_t *n) {
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o = yyjson_mut_obj(d), *msgs = yyjson_mut_arr(d);
    yyjson_mut_obj_add_str(d, o, "model", r->model ? r->model : "");
    if (r->system && *r->system) {
        yyjson_mut_val *m = yyjson_mut_obj(d);
        yyjson_mut_obj_add_str(d, m, "role", "system");
        yyjson_mut_obj_add_str(d, m, "content", r->system);
        yyjson_mut_arr_append(msgs, m);
    }
    for (int i = 0; i < r->nmsgs; i++) {
        const ya_llm_msg *x = &r->msgs[i];
        yyjson_mut_val *m = yyjson_mut_obj(d);
        yyjson_mut_obj_add_str(d, m, "role", x->role ? x->role : "user");
        if (x->ncalls > 0 && (!x->content || !*x->content)) yyjson_mut_obj_add_null(d, m, "content");   /* (calls alone: no text) */
        else yyjson_mut_obj_add_str(d, m, "content", x->content ? x->content : "");
        if (x->call_id) yyjson_mut_obj_add_str(d, m, "tool_call_id", x->call_id);   /* a tool's result */
        if (x->ncalls > 0) {   /* AP11: the calls the model asked for, as it gave them */
            yyjson_mut_val *calls = yyjson_mut_arr(d);
            for (int k = 0; k < x->ncalls; k++) {
                yyjson_mut_val *c = yyjson_mut_arr_add_obj(d, calls), *f = yyjson_mut_obj(d);
                yyjson_mut_obj_add_str(d, c, "id", x->calls[k].id ? x->calls[k].id : "");
                yyjson_mut_obj_add_str(d, c, "type", "function");
                yyjson_mut_obj_add_str(d, f, "name", x->calls[k].name ? x->calls[k].name : "");
                yyjson_mut_obj_add_str(d, f, "arguments", x->calls[k].args ? x->calls[k].args : "{}");
                yyjson_mut_obj_add_val(d, c, "function", f);
            }
            yyjson_mut_obj_add_val(d, m, "tool_calls", calls);
        }
        yyjson_mut_arr_append(msgs, m);
    }
    yyjson_mut_obj_add_val(d, o, "messages", msgs);
    if (r->ntools > 0) {   /* AP11: the tools it may call */
        yyjson_mut_val *tools = yyjson_mut_arr(d);
        for (int k = 0; k < r->ntools; k++) {
            yyjson_mut_val *x = yyjson_mut_arr_add_obj(d, tools), *f = yyjson_mut_obj(d);
            yyjson_mut_obj_add_str(d, x, "type", "function");
            yyjson_mut_obj_add_str(d, f, "name", r->tools[k].name ? r->tools[k].name : "");
            if (r->tools[k].description) yyjson_mut_obj_add_str(d, f, "description", r->tools[k].description);
            yyjson_mut_obj_add_val(d, f, "parameters", ya_llm_schema(d, r->tools[k].schema));
            yyjson_mut_obj_add_val(d, x, "function", f);
        }
        yyjson_mut_obj_add_val(d, o, "tools", tools);
    }
    yyjson_mut_obj_add_bool(d, o, "stream", true);
    if (!q->no_stream_options) {
        yyjson_mut_val *so = yyjson_mut_obj(d);
        yyjson_mut_obj_add_bool(d, so, "include_usage", true);
        yyjson_mut_obj_add_val(d, o, "stream_options", so);
    }
    if (r->max_tokens > 0) yyjson_mut_obj_add_int(d, o, q->max_completion_tokens ? "max_completion_tokens" : "max_tokens", r->max_tokens);
    if (r->temperature >= 0) yyjson_mut_obj_add_real(d, o, "temperature", r->temperature);
    if (r->think == YA_LLM_THINK_OFF) {
        if (q->think_off == 1 && q->effort[0]) yyjson_mut_obj_add_str(d, o, "reasoning_effort", q->effort);
        else if (q->think_off == 2) {
            yyjson_mut_val *t = yyjson_mut_obj(d);
            yyjson_mut_obj_add_str(d, t, "type", "disabled");
            yyjson_mut_obj_add_val(d, o, "thinking", t);
        } else if (q->think_off == 3) yyjson_mut_obj_add_bool(d, o, "enable_thinking", false);
    }
    yyjson_mut_doc_set_root(d, o);
    char *out = yyjson_mut_write(d, 0, n);
    yyjson_mut_doc_free(d);
    if (!out) abort();
    return out;
}

static int finish_of(const char *s, size_t n) {
    if (!s) return YA_LLM_OTHER;
    if (n == 4 && !memcmp(s, "stop", 4)) return YA_LLM_STOP;
    if (n == 6 && !memcmp(s, "length", 6)) return YA_LLM_LENGTH;
    if ((n == 10 && !memcmp(s, "tool_calls", 10)) || (n == 13 && !memcmp(s, "function_call", 13))) return YA_LLM_TOOL;
    if (n == 14 && !memcmp(s, "content_filter", 14)) return YA_LLM_FILTER;
    return YA_LLM_OTHER;
}

static void usage(ya_llm_dec *d, yyjson_val *us, ya_llm_fn fn, void *u) {
    if (!yyjson_is_obj(us)) return;
    ya_llm_event e = { 0 };
    e.kind = YA_LLM_USAGE;
    e.in = ya_llm_jint(us, "prompt_tokens");
    e.out = ya_llm_jint(us, "completion_tokens");
    e.cache_read = ya_llm_jint(yyjson_obj_get(us, "prompt_tokens_details"), "cached_tokens");
    if (!e.cache_read) e.cache_read = ya_llm_jint(us, "prompt_cache_hit_tokens");   /* (DeepSeek's) */
    e.reasoning = ya_llm_jint(yyjson_obj_get(us, "completion_tokens_details"), "reasoning_tokens");
    if (e.in || e.out) ya_llm_say(d, fn, u, &e);
}

/* a tool call's piece: a new one (an id, a name) or more of its arguments */
static bool tool_call(ya_llm_dec *d, yyjson_val *tc, int dflt, ya_llm_fn fn, void *u) {
    yyjson_val *f = yyjson_obj_get(tc, "function");
    int index = ya_llm_jindex(tc, "index", dflt);
    size_t nid = 0, nname = 0, nargs = 0;
    const char *id = ya_llm_jstr(tc, "id", &nid), *name = ya_llm_jstr(f, "name", &nname), *args = ya_llm_jstr(f, "arguments", &nargs);
    int slot = ya_llm_tool_slot(d, index, true);
    if (slot < 0) { ya_llm_fail(d, fn, u, YA_LLM_E_PROTOCOL, "too many tool calls"); return false; }
    if (!d->tools[slot].open && (id || name)) {
        d->tools[slot].open = true;
        ya_llm_event e = { 0 };
        e.kind = YA_LLM_TOOL_START;
        e.index = index;
        e.id = id;
        e.nid = nid;
        e.text = name;
        e.n = nname;
        ya_llm_say(d, fn, u, &e);
    }
    return !args || ya_llm_tool_args(d, fn, u, slot, args, nargs);
}

void ya_llm_chat_event(ya_llm_dec *d, yyjson_val *root, ya_llm_fn fn, void *u) {
    yyjson_val *err = yyjson_obj_get(root, "error");
    if (err) {   /* an error in the middle of the stream */
        size_t n = 0;
        const char *m = yyjson_is_obj(err) ? ya_llm_jstr(err, "message", &n) : yyjson_is_str(err) ? yyjson_get_str(err) : NULL;
        char *why = m ? yb_strndup(m, yb_utf8_cut(m, n ? n : strlen(m), 500)) : NULL;
        ya_llm_fail(d, fn, u, YA_LLM_E_SERVER, why ? why : "the server stopped with an error");
        free(why);
        return;
    }
    yyjson_val *ch = yyjson_arr_get_first(yyjson_obj_get(root, "choices"));
    if (yyjson_is_obj(ch)) {
        yyjson_val *delta = yyjson_obj_get(ch, "delta");
        size_t n;
        const char *s;
        if ((s = ya_llm_jstr(delta, "reasoning_content", &n)) || (s = ya_llm_jstr(delta, "reasoning", &n))) ya_llm_say_text(d, fn, u, YA_LLM_REASONING, s, n);
        if ((s = ya_llm_jstr(delta, "content", &n))) ya_llm_say_text(d, fn, u, YA_LLM_TEXT, s, n);
        size_t i, m;
        yyjson_val *tc;
        yyjson_arr_foreach(yyjson_obj_get(delta, "tool_calls"), i, m, tc)
            if (yyjson_is_obj(tc) && !tool_call(d, tc, (int)i, fn, u)) return;
        const char *fr = ya_llm_jstr(ch, "finish_reason", &n);
        if (fr) {
            d->finish = finish_of(fr, n);
            d->have_finish = true;
            ya_llm_tools_end(d, fn, u);
        }
    }
    usage(d, yyjson_obj_get(root, "usage"), fn, u);   /* (the last chunk, its choices empty) */
}

void ya_llm_chat_whole(ya_llm_dec *d, yyjson_val *root, ya_llm_fn fn, void *u) {
    if (yyjson_obj_get(root, "error")) { ya_llm_chat_event(d, root, fn, u); return; }
    yyjson_val *ch = yyjson_arr_get_first(yyjson_obj_get(root, "choices"));
    if (!yyjson_is_obj(ch)) { ya_llm_fail(d, fn, u, YA_LLM_E_PROTOCOL, "the answer has no choice"); return; }
    yyjson_val *msg = yyjson_obj_get(ch, "message");
    size_t n;
    const char *s;
    if ((s = ya_llm_jstr(msg, "reasoning_content", &n)) || (s = ya_llm_jstr(msg, "reasoning", &n))) ya_llm_say_text(d, fn, u, YA_LLM_REASONING, s, n);
    if ((s = ya_llm_jstr(msg, "content", &n))) ya_llm_say_text(d, fn, u, YA_LLM_TEXT, s, n);
    size_t i, m;
    yyjson_val *tc;
    yyjson_arr_foreach(yyjson_obj_get(msg, "tool_calls"), i, m, tc)
        if (yyjson_is_obj(tc) && !tool_call(d, tc, (int)i, fn, u)) return;
    const char *fr = ya_llm_jstr(ch, "finish_reason", &n);
    if (fr) { d->finish = finish_of(fr, n); d->have_finish = true; }
    usage(d, yyjson_obj_get(root, "usage"), fn, u);
}
