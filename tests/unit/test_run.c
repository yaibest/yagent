/* run/run.h: the tool calling loop on a scripted model (ycode's docs/design/agent/agent-loop.md R5); llm/'s bodies with
 * tools, calls and results */
#include "unit.h"
#include "run/run.h"
#include <string.h>

/* ---- a scripted model: start records the request (its Chat body) and where its events go; play() answers ---- */
static ya_llm_fn fake_fn;
static void *fake_u;
static int fake_requests, fake_cancels;
static char *fake_body;   /* the last request's */
static uint64_t fake_start(const ya_llm_req *r, ya_llm_fn fn, void *u) {
    ya_llm_quirks q;
    memset(&q, 0, sizeof q);
    size_t n;
    free(fake_body);
    fake_body = ya_llm_chat_body(r, &q, &n);
    fake_fn = fn;
    fake_u = u;
    return (uint64_t)++fake_requests;
}
static void fake_cancel(uint64_t id) { (void)id; fake_cancels++; fake_fn = NULL; }

static void play_text(const char *s) {
    ya_llm_fn fn = fake_fn;
    ya_llm_event e = { 0 };
    e.kind = YA_LLM_TEXT; e.text = s; e.n = strlen(s);
    fn(fake_u, &e);
    memset(&e, 0, sizeof e);
    e.kind = YA_LLM_DONE; e.finish = YA_LLM_STOP;
    fake_fn = NULL;
    fn(fake_u, &e);
}
static void play_call(const char *id, const char *name, const char *args) {   /* one call, then DONE (tool) */
    ya_llm_fn fn = fake_fn;
    ya_llm_event e = { 0 };
    e.kind = YA_LLM_TOOL_START; e.index = 0; e.text = name; e.n = strlen(name); e.id = id; e.nid = strlen(id);
    fn(fake_u, &e);
    memset(&e, 0, sizeof e);
    e.kind = YA_LLM_TOOL_ARGS; e.index = 0; e.text = args; e.n = strlen(args);
    fn(fake_u, &e);
    memset(&e, 0, sizeof e);
    e.kind = YA_LLM_TOOL_END; e.index = 0;
    fn(fake_u, &e);
    memset(&e, 0, sizeof e);
    e.kind = YA_LLM_DONE; e.finish = YA_LLM_TOOL;
    fake_fn = NULL;
    fn(fake_u, &e);
}
static void play_error(void) {
    ya_llm_fn fn = fake_fn;
    ya_llm_event e = { 0 };
    e.kind = YA_LLM_ERROR; e.err = YA_LLM_E_RATE; e.status = 429;
    fake_fn = NULL;
    fn(fake_u, &e);
}

/* ---- what the run said ---- */
static struct { int n, kinds[64]; bool ok[64]; char text[64][160]; uint64_t call; int err, finish; bool steps_out, cancelled; } seen;
static bool free_on_end;
static ya_run *current;
static void on_run(void *u, const ya_run_event *e) {
    (void)u;
    if (seen.n < 64) {
        seen.kinds[seen.n] = e->kind;
        seen.ok[seen.n] = e->ok;
        yb_snprintf(seen.text[seen.n], sizeof seen.text[seen.n], "%.*s", (int)(e->n < 150 ? e->n : 150), e->text ? e->text : "");
        seen.n++;
    }
    if (e->kind == YA_RUN_ASK || e->kind == YA_RUN_CALL) seen.call = e->call;
    if (e->kind == YA_RUN_DONE || e->kind == YA_RUN_ERROR) {
        seen.err = e->err; seen.finish = e->finish; seen.steps_out = e->steps_out; seen.cancelled = e->cancelled;
        if (free_on_end) { ya_run_free(current); current = NULL; }
    }
}
static int last_kind(void) { return seen.n ? seen.kinds[seen.n - 1] : -1; }
static int count_kind(int k) { int c = 0; for (int i = 0; i < seen.n; i++) c += seen.kinds[i] == k; return c; }
static int find_kind(int k) { for (int i = 0; i < seen.n; i++) if (seen.kinds[i] == k) return i; return -1; }

/* tools: one answering at once, one answering later (its result given by the test), one that writes 100 bytes */
static int ran;
static uint64_t later_call;
static void tool_now(ya_run *r, uint64_t call, const char *args, size_t n, void *u) {
    (void)u; ran++;
    char out[200];
    yb_snprintf(out, sizeof out, "read %.*s", (int)n, args);
    ya_run_tool_done(r, call, true, out, strlen(out));
}
static void tool_later(ya_run *r, uint64_t call, const char *args, size_t n, void *u) { (void)r; (void)args; (void)n; (void)u; ran++; later_call = call; }
static void tool_long(ya_run *r, uint64_t call, const char *args, size_t n, void *u) {
    (void)args; (void)n; (void)u; ran++;
    char out[101];
    memset(out, 'x', 100);
    out[100] = 0;
    ya_run_tool_done(r, call, true, out, 100);
}

static const ya_run_tool TOOLS[] = {
    { "read", "Reads a file", "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}}}", YA_TOOL_AUTO, tool_now, NULL },
    { "write", "Writes a file", "{\"type\":\"object\"}", YA_TOOL_ASK, tool_now, NULL },
    { "rm", "Removes a file", "{\"type\":\"object\"}", YA_TOOL_DENY, tool_now, NULL },
    { "slow", "Takes a while", "{\"type\":\"object\"}", YA_TOOL_AUTO, tool_later, NULL },
    { "long", "Says a lot", "{\"type\":\"object\"}", YA_TOOL_AUTO, tool_long, NULL },
};

static ya_run *start(int max_steps, size_t max_result, size_t max_history) {
    memset(&seen, 0, sizeof seen);
    fake_requests = fake_cancels = 0;
    ran = 0;
    later_call = 0;
    ya_run_opts o;
    memset(&o, 0, sizeof o);
    o.req.api = YA_LLM_CHAT;
    o.req.model = "m";
    o.req.max_tokens = 100;
    o.req.temperature = -1;
    o.tools = TOOLS;
    o.ntools = (int)(sizeof TOOLS / sizeof TOOLS[0]);
    o.max_steps = max_steps;
    o.max_result = max_result;
    o.max_history = max_history;
    o.fn = on_run;
    o.start = fake_start;
    o.cancel = fake_cancel;
    current = ya_run_start(&o, "do it");
    return current;
}

static void bodies(void) {
    /* no tools: as before (a text task's) */
    ya_llm_msg plain[] = { { "user", "hi" } };
    ya_llm_req r = { .api = YA_LLM_CHAT, .model = "m", .msgs = plain, .nmsgs = 1, .max_tokens = 10, .temperature = -1 };
    ya_llm_quirks q;
    memset(&q, 0, sizeof q);
    size_t n;
    char *b = ya_llm_chat_body(&r, &q, &n);
    CHECK(!strcmp(b, "{\"model\":\"m\",\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}],\"stream\":true,\"stream_options\":{\"include_usage\":true},\"max_tokens\":10}"));
    free(b);
    b = ya_llm_messages_body(&r, &q, &n);
    CHECK(!strcmp(b, "{\"model\":\"m\",\"max_tokens\":10,\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}],\"stream\":true}"));
    free(b);
    /* a tool, a call the model made, two results */
    ya_llm_call calls[] = { { "c1", "read", "{\"path\":\"a.c\"}" }, { "c2", "read", "not json" } };
    ya_llm_msg h[] = { { "user", "go" }, { "assistant", "", calls, 2, NULL }, { "tool", "one", NULL, 0, "c1" }, { "tool", "two", NULL, 0, "c2" } };
    ya_llm_tool tools[] = { { "read", "Reads", "{\"type\":\"object\"}" } };
    r.msgs = h; r.nmsgs = 4; r.tools = tools; r.ntools = 1;
    b = ya_llm_chat_body(&r, &q, &n);
    CHECK(strstr(b, "{\"role\":\"assistant\",\"content\":null,\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"a.c\\\"}\"}}"));
    CHECK(strstr(b, "{\"role\":\"tool\",\"content\":\"one\",\"tool_call_id\":\"c1\"},{\"role\":\"tool\",\"content\":\"two\",\"tool_call_id\":\"c2\"}"));
    CHECK(strstr(b, "\"tools\":[{\"type\":\"function\",\"function\":{\"name\":\"read\",\"description\":\"Reads\",\"parameters\":{\"type\":\"object\"}}}]"));
    free(b);
    b = ya_llm_messages_body(&r, &q, &n);
    CHECK(strstr(b, "{\"role\":\"assistant\",\"content\":[{\"type\":\"tool_use\",\"id\":\"c1\",\"name\":\"read\",\"input\":{\"path\":\"a.c\"}},{\"type\":\"tool_use\",\"id\":\"c2\",\"name\":\"read\",\"input\":{}}]}"));
    CHECK(strstr(b, "{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":\"c1\",\"content\":\"one\"},{\"type\":\"tool_result\",\"tool_use_id\":\"c2\",\"content\":\"two\"}]}"));
    CHECK(strstr(b, "\"tools\":[{\"name\":\"read\",\"description\":\"Reads\",\"input_schema\":{\"type\":\"object\"}}]"));
    free(b);
}

void test_run(void) {
    bodies();

    /* text alone: one request, then DONE */
    ya_run *r = start(0, 0, 0);
    CHECK(r && fake_requests == 1);
    play_text("hello");
    CHECK(seen.kinds[0] == YA_RUN_TEXT && !strcmp(seen.text[0], "hello") && find_kind(YA_RUN_STEP) == 1 && last_kind() == YA_RUN_DONE && seen.finish == YA_LLM_STOP);
    ya_run_free(r);

    /* a call run at once: its result back, the model asked again with it */
    r = start(0, 0, 0);
    play_call("c1", "read", "{\"path\":\"a.c\"}");
    CHECK(ran == 1 && fake_requests == 2 && count_kind(YA_RUN_RESULT) == 1 && seen.ok[find_kind(YA_RUN_RESULT)]);
    CHECK(strstr(fake_body, "\"tool_calls\":[{\"id\":\"c1\"") && strstr(fake_body, "\"role\":\"tool\",\"content\":\"read {\\\"path\\\":\\\"a.c\\\"}\",\"tool_call_id\":\"c1\""));
    play_text("done");
    CHECK(last_kind() == YA_RUN_DONE && seen.finish == YA_LLM_STOP && count_kind(YA_RUN_STEP) == 2);
    ya_run_free(r);

    /* asked: nothing until the answer; allowed, run */
    r = start(0, 0, 0);
    play_call("c1", "write", "{}");
    CHECK(last_kind() == YA_RUN_ASK && ran == 0 && fake_requests == 1);
    ya_run_answer(r, seen.call + 7, true);   /* (another call's: ignored) */
    CHECK(ran == 0);
    ya_run_answer(r, seen.call, true);
    CHECK(ran == 1 && fake_requests == 2);
    play_text("ok");
    CHECK(last_kind() == YA_RUN_DONE);
    ya_run_free(r);

    /* asked, refused: not run, the model told */
    r = start(0, 0, 0);
    play_call("c1", "write", "{}");
    ya_run_answer(r, seen.call, false);
    CHECK(ran == 0 && fake_requests == 2 && !seen.ok[find_kind(YA_RUN_RESULT)] && strstr(fake_body, "the person refused"));
    ya_run_free(r);

    /* not allowed, not a tool, not an object: each answered with an error, the run goes on */
    r = start(0, 0, 0);
    play_call("c1", "rm", "{}");
    CHECK(ran == 0 && fake_requests == 2 && strstr(fake_body, "may not be used"));
    play_call("c2", "nope", "{}");
    CHECK(fake_requests == 3 && strstr(fake_body, "no tool named nope"));
    play_call("c3", "read", "[1]");
    CHECK(ran == 0 && fake_requests == 4 && strstr(fake_body, "not a JSON object"));
    ya_run_free(r);

    /* steps: past max_steps no more requests, DONE with steps_out */
    r = start(2, 0, 0);
    play_call("c1", "read", "{}");
    play_call("c2", "read", "{}");
    CHECK(fake_requests == 2 && last_kind() == YA_RUN_DONE && seen.steps_out);
    ya_run_free(r);

    /* a result past max_result: cut, said */
    r = start(0, 10, 0);
    play_call("c1", "long", "{}");
    int k = find_kind(YA_RUN_RESULT);
    CHECK(k >= 0 && !strncmp(seen.text[k], "xxxxxxxxxx\n[cut here: 100 bytes in all]", 39) && strlen(seen.text[k]) == 39);
    ya_run_free(r);

    /* the history past max_history: the run fails (no request with it) */
    r = start(0, 0, 50);
    play_call("c1", "long", "{}");
    CHECK(fake_requests == 1 && last_kind() == YA_RUN_ERROR && seen.err == YA_RUN_E_CONTEXT);
    ya_run_free(r);

    /* cancelled while a tool runs: its late result ignored */
    r = start(0, 0, 0);
    play_call("c1", "slow", "{}");
    CHECK(ran == 1 && later_call && fake_requests == 1);
    ya_run_cancel(r);
    CHECK(last_kind() == YA_RUN_DONE && seen.cancelled);
    int before = seen.n;
    ya_run_tool_done(r, later_call, true, "late", 4);
    CHECK(seen.n == before && fake_requests == 1);
    ya_run_free(r);

    /* cancelled while the model answers: its request cancelled */
    r = start(0, 0, 0);
    ya_run_cancel(r);
    CHECK(fake_cancels == 1 && seen.cancelled);
    ya_run_free(r);

    /* the model's error ends it */
    r = start(0, 0, 0);
    play_error();
    CHECK(last_kind() == YA_RUN_ERROR && seen.err == YA_RUN_E_MODEL);
    ya_run_free(r);

    /* freed from its own DONE: no use after (ASan) */
    free_on_end = true;
    r = start(0, 0, 0);
    play_text("bye");
    CHECK(current == NULL && last_kind() == YA_RUN_DONE);
    free_on_end = false;

    free(fake_body);
    fake_body = NULL;
}
