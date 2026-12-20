/* An agent's run (run.h; ycode's docs/design/agent/agent-loop.md): the history, a request at a time, the calls of an
 * answer one at a time, the limits. */
#include "run/run.h"
#include <yyjson.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char *role, *content, *call_id; ya_llm_call *calls; int ncalls; } hmsg;   /* the history's, owned */
typedef struct { uint64_t handle; int index; char *id, *name; yb_buf args; } run_call;   /* an answer's call */

struct ya_run {
    ya_run_opts o;
    hmsg *h;
    int nh, caph;
    size_t bytes;                    /* the history's text */
    int step;
    uint64_t llm;                    /* the model's request in flight, 0 none */
    bool asking;
    yb_buf text;                     /* this answer's text */
    ya_llm_event usage;
    bool have_usage;
    run_call calls[YA_LLM_TOOLS_MAX];
    int ncalls, at;                  /* the answer's calls; the one taken up */
    int waiting;                     /* 0 none, 1 its answer (ASK), 2 its result (running) */
    uint64_t next_handle;
    bool ended;
    int depth;                       /* inside an entry or a callback: ya_run_free waits for it */
    bool free_asked;
    ya_llm_msg *req_msgs;            /* the last request's (pointing into the history) */
    ya_llm_tool *req_tools;
};

static void real_free(ya_run *r) {
    for (int i = 0; i < r->nh; i++) {
        hmsg *m = &r->h[i];
        free(m->role); free(m->content); free(m->call_id);
        for (int k = 0; k < m->ncalls; k++) { free((char *)m->calls[k].id); free((char *)m->calls[k].name); free((char *)m->calls[k].args); }
        free(m->calls);
    }
    free(r->h);
    for (int k = 0; k < r->ncalls; k++) { free(r->calls[k].id); free(r->calls[k].name); free(r->calls[k].args.p); }
    free(r->text.p);
    free(r->req_msgs);
    free(r->req_tools);
    free(r);
}

static void enter(ya_run *r) { r->depth++; }
static bool leave(ya_run *r) {   /* true: it was freed (touch it no more) */
    if (--r->depth == 0 && r->free_asked) { real_free(r); return true; }
    return false;
}

static void emit(ya_run *r, ya_run_event *e) { if (r->o.fn) r->o.fn(r->o.u, e); }

static hmsg *push(ya_run *r, const char *role) {
    if (r->nh == r->caph) {
        r->caph = r->caph ? r->caph * 2 : 16;
        r->h = realloc(r->h, sizeof *r->h * (size_t)r->caph);
        if (!r->h) abort();
    }
    hmsg *m = &r->h[r->nh++];
    memset(m, 0, sizeof *m);
    m->role = yb_strdup(role);
    return m;
}

static void end_run(ya_run *r, int kind, int err, const ya_llm_event *llm, bool steps_out, bool cancelled, int finish) {
    if (r->ended) return;
    r->ended = true;
    r->waiting = 0;
    ya_run_event e = { 0 };
    e.kind = kind;
    e.err = err;
    e.llm = llm;
    e.steps_out = steps_out;
    e.cancelled = cancelled;
    e.finish = finish;
    e.step = r->step;
    emit(r, &e);
}

static void ask_model(ya_run *r);
static void next_call(ya_run *r);

/* a call's result: cut to max_result (at a character, said so), into the history, told */
static void result(ya_run *r, run_call *c, bool ok, const char *text, size_t n) {
    size_t most = r->o.max_result ? r->o.max_result : YA_RUN_RESULT_MAX;
    char *t;
    if (n > most) {
        size_t keep = yb_utf8_cut(text, n, most);
        t = yb_printf("%.*s\n[cut here: %zu bytes in all]", (int)keep, text, n);
    } else {
        t = malloc(n + 1);
        if (!t) abort();
        memcpy(t, text ? text : "", n);
        t[n] = 0;
    }
    hmsg *m = push(r, "tool");
    m->call_id = yb_strdup(c->id ? c->id : "");
    m->content = t;
    r->bytes += strlen(t) + strlen(m->call_id);
    ya_run_event e = { 0 };
    e.kind = YA_RUN_RESULT;
    e.call = c->handle;
    e.name = c->name;
    e.ok = ok;
    e.text = t;
    e.n = strlen(t);
    emit(r, &e);
}

static void refuse(ya_run *r, run_call *c, const char *why) {
    result(r, c, false, why, strlen(why));
    r->at++;
}

static const ya_run_tool *tool_of(const ya_run *r, const char *name) {
    for (int i = 0; name && i < r->o.ntools; i++) if (r->o.tools[i].name && !strcmp(r->o.tools[i].name, name)) return &r->o.tools[i];
    return NULL;
}

static void run_tool(ya_run *r, run_call *c, const ya_run_tool *t) {
    r->waiting = 2;
    t->run(r, c->handle, c->args.p ? c->args.p : "{}", c->args.p ? c->args.len : 2, t->u);
}

/* the answer's calls, one at a time in the model's order; all answered: the model asked again */
static void next_call(ya_run *r) {
    while (!r->ended && r->at < r->ncalls) {
        run_call *c = &r->calls[r->at];
        const ya_run_tool *t = tool_of(r, c->name);
        ya_run_event e = { 0 };
        e.kind = YA_RUN_CALL;
        e.call = c->handle;
        e.name = c->name;
        e.text = c->args.p ? c->args.p : "";
        e.n = c->args.len;
        e.policy = t ? t->policy : YA_TOOL_DENY;
        emit(r, &e);
        if (r->ended) return;   /* (cancelled from its callback) */
        if (!t) { char *why = yb_printf("error: there is no tool named %s", c->name ? c->name : "(none)"); refuse(r, c, why); free(why); continue; }
        yyjson_doc *d = c->args.p ? yyjson_read(c->args.p, c->args.len, 0) : NULL;
        bool obj = !c->args.p || yyjson_is_obj(yyjson_doc_get_root(d));   /* (none: {}) */
        yyjson_doc_free(d);
        if (!obj) { refuse(r, c, "error: the arguments are not a JSON object"); continue; }
        if (t->policy == YA_TOOL_DENY || !t->run) { refuse(r, c, "error: this tool may not be used here"); continue; }
        if (t->policy == YA_TOOL_ASK && !r->o.auto_approve) {
            r->waiting = 1;
            e.kind = YA_RUN_ASK;
            emit(r, &e);
            return;
        }
        run_tool(r, c, t);
        return;   /* (its result: ya_run_tool_done, which goes on) */
    }
    if (!r->ended && r->at >= r->ncalls) ask_model(r);
}

static run_call *call_at_index(ya_run *r, int index) {
    for (int k = 0; k < r->ncalls; k++) if (r->calls[k].index == index) return &r->calls[k];
    return NULL;
}

/* the answer ended: its text and calls into the history; the calls taken up, or the run ended */
static void answered(ya_run *r, int finish) {
    hmsg *m = push(r, "assistant");
    m->content = yb_strdup(r->text.p ? r->text.p : "");
    r->bytes += r->text.len;
    if (r->ncalls) {
        m->calls = calloc((size_t)r->ncalls, sizeof *m->calls);
        if (!m->calls) abort();
        for (int k = 0; k < r->ncalls; k++) {
            m->calls[k].id = yb_strdup(r->calls[k].id ? r->calls[k].id : "");
            m->calls[k].name = yb_strdup(r->calls[k].name ? r->calls[k].name : "");
            m->calls[k].args = yb_strdup(r->calls[k].args.p ? r->calls[k].args.p : "{}");
            r->bytes += strlen(m->calls[k].id) + strlen(m->calls[k].name) + strlen(m->calls[k].args);
        }
        m->ncalls = r->ncalls;
    }
    ya_run_event e = { 0 };
    e.kind = YA_RUN_STEP;
    e.step = r->step;
    e.finish = finish;
    e.llm = r->have_usage ? &r->usage : NULL;
    emit(r, &e);
    if (r->ended) return;
    if (finish != YA_LLM_TOOL || !r->ncalls) { end_run(r, YA_RUN_DONE, 0, NULL, false, false, finish); return; }
    r->at = 0;
    next_call(r);
}

static void on_llm(void *u, const ya_llm_event *e) {
    ya_run *r = u;
    if (r->ended) return;
    enter(r);
    switch (e->kind) {
    case YA_LLM_TEXT: {
        yb_buf_append(&r->text, e->text, e->n);
        ya_run_event x = { 0 };
        x.kind = YA_RUN_TEXT; x.text = e->text; x.n = e->n;
        emit(r, &x);
        break;
    }
    case YA_LLM_REASONING: {
        ya_run_event x = { 0 };
        x.kind = YA_RUN_REASONING; x.text = e->text; x.n = e->n;
        emit(r, &x);
        break;
    }
    case YA_LLM_TOOL_START:
        if (r->ncalls < YA_LLM_TOOLS_MAX && !call_at_index(r, e->index)) {
            run_call *c = &r->calls[r->ncalls++];
            memset(c, 0, sizeof *c);
            c->handle = ++r->next_handle;
            c->index = e->index;
            c->name = yb_strndup(e->text ? e->text : "", e->n);
            c->id = yb_strndup(e->id ? e->id : "", e->nid);
        }
        break;
    case YA_LLM_TOOL_ARGS: {
        run_call *c = call_at_index(r, e->index);
        if (c && e->n) yb_buf_append(&c->args, e->text, e->n);
        break;
    }
    case YA_LLM_USAGE: r->usage = *e; r->usage.text = NULL; r->have_usage = true; break;
    case YA_LLM_DONE: r->llm = 0; r->asking = false; answered(r, e->finish); break;
    case YA_LLM_ERROR: r->llm = 0; r->asking = false; end_run(r, YA_RUN_ERROR, YA_RUN_E_MODEL, e, false, false, 0); break;
    default: break;
    }
    leave(r);
}

/* the model asked again with the history: past max_steps the run ends, past max_history it fails */
static void ask_model(ya_run *r) {
    int most = r->o.max_steps > 0 ? r->o.max_steps : YA_RUN_STEPS;
    if (r->step >= most) { end_run(r, YA_RUN_DONE, 0, NULL, true, false, YA_LLM_TOOL); return; }
    if (r->bytes > (r->o.max_history ? r->o.max_history : YA_RUN_HISTORY_MAX)) { end_run(r, YA_RUN_ERROR, YA_RUN_E_CONTEXT, NULL, false, false, 0); return; }
    for (int k = 0; k < r->ncalls; k++) { free(r->calls[k].id); free(r->calls[k].name); free(r->calls[k].args.p); }
    r->ncalls = r->at = 0;
    r->text.len = 0;
    if (r->text.p) r->text.p[0] = 0;
    r->have_usage = false;
    free(r->req_msgs);
    r->req_msgs = calloc((size_t)r->nh + 1, sizeof *r->req_msgs);
    if (!r->req_msgs) abort();
    for (int i = 0; i < r->nh; i++)
        r->req_msgs[i] = (ya_llm_msg){ r->h[i].role, r->h[i].content, r->h[i].calls, r->h[i].ncalls, r->h[i].call_id };
    if (!r->req_tools && r->o.ntools > 0) {
        r->req_tools = calloc((size_t)r->o.ntools, sizeof *r->req_tools);
        if (!r->req_tools) abort();
        for (int k = 0; k < r->o.ntools; k++) r->req_tools[k] = (ya_llm_tool){ r->o.tools[k].name, r->o.tools[k].description, r->o.tools[k].schema };
    }
    ya_llm_req q = r->o.req;
    q.msgs = r->req_msgs;
    q.nmsgs = r->nh;
    q.tools = r->req_tools;
    q.ntools = r->o.ntools;
    r->step++;
    r->asking = true;
    uint64_t id = (r->o.start ? r->o.start : ya_llm_start)(&q, on_llm, r);
    if (r->asking && !r->ended) r->llm = id;   /* (an error at once has ended it already) */
}

ya_run *ya_run_start(const ya_run_opts *o, const char *prompt) {
    ya_run *r = calloc(1, sizeof *r);
    if (!r) abort();
    r->o = *o;
    hmsg *m = push(r, "user");
    m->content = yb_strdup(prompt ? prompt : "");
    r->bytes = strlen(m->content);
    enter(r);
    ask_model(r);
    if (leave(r)) return NULL;   /* (freed from inside its own callback: the program has no run to hold) */
    return r;
}

void ya_run_answer(ya_run *r, uint64_t call, bool allow) {
    if (!r || r->ended || r->waiting != 1 || r->at >= r->ncalls || r->calls[r->at].handle != call) return;
    enter(r);
    run_call *c = &r->calls[r->at];
    if (allow) run_tool(r, c, tool_of(r, c->name));
    else { r->waiting = 0; refuse(r, c, "error: the person refused this call"); next_call(r); }
    leave(r);
}

void ya_run_tool_done(ya_run *r, uint64_t call, bool ok, const char *text, size_t n) {
    if (!r || r->ended || r->waiting != 2 || r->at >= r->ncalls || r->calls[r->at].handle != call) return;
    enter(r);
    r->waiting = 0;
    result(r, &r->calls[r->at], ok, text ? text : "", text ? n : 0);
    r->at++;
    next_call(r);
    leave(r);
}

void ya_run_cancel(ya_run *r) {
    if (!r || r->ended) return;
    enter(r);
    if (r->llm) { uint64_t id = r->llm; r->llm = 0; r->asking = false; (r->o.cancel ? r->o.cancel : ya_llm_cancel)(id); }
    end_run(r, YA_RUN_DONE, 0, NULL, false, true, 0);
    leave(r);
}

void ya_run_free(ya_run *r) {
    if (!r) return;
    if (r->llm) { uint64_t id = r->llm; r->llm = 0; (r->o.cancel ? r->o.cancel : ya_llm_cancel)(id); }
    r->ended = true;
    if (r->depth > 0) { r->free_asked = true; return; }
    real_free(r);
}

size_t ya_run_history_bytes(const ya_run *r) { return r ? r->bytes : 0; }
