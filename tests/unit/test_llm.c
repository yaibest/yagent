/* The model API codecs (core/llm, api-client.md AP12): sample streams of each protocol (tests/unit/data/llm) read
 * through sse.c and the decoder, whole and a byte at a time, into one line of events each; the bodies made; quirks;
 * error bodies; the URL. */
#include "unit.h"
#include "base/util.h"
#include "os/fs.h"
#include "llm/llm.h"
#include "text/sse.h"
#include <stdlib.h>
#include <string.h>

typedef struct { yb_buf out; ya_llm_dec *d; } seen;

static void on_ev(void *u, const ya_llm_event *e) {
    seen *s = u;
    char line[400];
    switch (e->kind) {
    case YA_LLM_TEXT: yb_snprintf(line, sizeof line, "T(%.*s)", (int)e->n, e->text); break;
    case YA_LLM_REASONING: yb_snprintf(line, sizeof line, "R(%.*s)", (int)e->n, e->text); break;
    case YA_LLM_TOOL_START: yb_snprintf(line, sizeof line, "S%d(%.*s,%.*s)", e->index, (int)e->nid, e->id ? e->id : "", (int)e->n, e->text ? e->text : ""); break;
    case YA_LLM_TOOL_ARGS: yb_snprintf(line, sizeof line, "A%d(%.*s)", e->index, (int)e->n, e->text); break;
    case YA_LLM_TOOL_END: yb_snprintf(line, sizeof line, "E%d", e->index); break;
    case YA_LLM_USAGE: yb_snprintf(line, sizeof line, "U(%lld,%lld,%lld,%lld,%lld)", (long long)e->in, (long long)e->out, (long long)e->cache_read, (long long)e->cache_write, (long long)e->reasoning); break;
    case YA_LLM_DONE: yb_snprintf(line, sizeof line, "D%d", e->finish); break;
    case YA_LLM_ERROR: yb_snprintf(line, sizeof line, "X%d(%.*s)", e->err, (int)e->n, e->text ? e->text : ""); break;
    default: yb_snprintf(line, sizeof line, "?"); break;
    }
    yb_buf_puts(&s->out, line);
    yb_buf_puts(&s->out, " ");
}

static void on_sse(void *u, const char *ev, size_t nev, const char *data, size_t nd) {
    seen *s = u;
    ya_llm_dec_event(s->d, ev, nev, data, nd, on_ev, s);
}

/* a sample read whole (step 0) or a byte at a time (step 1): its events as a line */
static char *run_sample(int api, const char *name, int step) {
    char path[600];
    yb_snprintf(path, sizeof path, "%s/tests/unit/data/llm/%s", YAGENT_SOURCE_DIR, name);
    size_t n = 0;
    char *data = yb_fs_read(path, 1 << 20, &n);
    if (!data) return yb_strdup("(no file)");
    ya_llm_dec d = { 0 };
    d.api = api;
    seen s = { { 0 }, &d };
    if (strstr(name, ".json")) ya_llm_dec_whole(&d, data, n, on_ev, &s);
    else {
        yb_sse sse = { 0 };
        if (!step) yb_sse_feed(&sse, data, n, on_sse, &s);
        else for (size_t i = 0; i < n; i++) yb_sse_feed(&sse, data + i, 1, on_sse, &s);
        yb_sse_free(&sse);
        ya_llm_dec_end(&d, on_ev, &s);
    }
    ya_llm_dec_free(&d);
    free(data);
    char *line = yb_buf_take(&s.out);
    return line ? line : yb_strdup("");
}

static void sample(int api, const char *name, const char *want) {
    for (int step = 0; step < 2; step++) {
        char *got = run_sample(api, name, step);
        if (strcmp(got, want)) printf("  llm %s (step %d):\n    got  %s\n    want %s\n", name, step, got, want);
        CHECK(!strcmp(got, want));
        free(got);
        if (strstr(name, ".json")) break;
    }
}

/* thinking turned off, as each model takes it: a table of a model's name and what the body has for it ("": nothing) */
typedef struct { const char *model, *says; } off_row;

static void think_off(int api, const char *url, const off_row *rows, size_t n) {
    static const char *const SAYS[] = { "reasoning_effort", "\"thinking\"", "output_config", "enable_thinking" };
    ya_llm_msg m[] = { { "user", "hi" } };
    for (size_t i = 0; i < n; i++)
        for (int think = YA_LLM_THINK_DEFAULT; think <= YA_LLM_THINK_OFF; think++) {
            ya_llm_req r = { .api = api, .model = rows[i].model, .msgs = m, .nmsgs = 1, .max_tokens = 100, .think = think, .temperature = -1 };
            ya_llm_quirks q;
            ya_llm_quirks_for(url, rows[i].model, &q);
            size_t nb;
            char *b = api == YA_LLM_CHAT ? ya_llm_chat_body(&r, &q, &nb) : ya_llm_messages_body(&r, &q, &nb);
            const char *want = think == YA_LLM_THINK_OFF ? rows[i].says : "";
            int said = 0;
            for (size_t k = 0; k < sizeof SAYS / sizeof SAYS[0]; k++) said += strstr(b, SAYS[k]) != NULL;
            bool ok = *want ? said == 1 && strstr(b, want) : !said;
            if (!ok) printf("  llm think off, %s: want %s\n    got %s\n", rows[i].model, *want ? want : "nothing", b);
            CHECK(ok);
            free(b);
        }
}

static void test_think_off(void) {
#define EFFORT(x) "\"reasoning_effort\":\"" x "\""
    static const off_row OPENAI[] = {
        { "gpt-5", EFFORT("minimal") }, { "gpt-5-2025-08-07", EFFORT("minimal") }, { "gpt-5-mini", EFFORT("minimal") }, { "gpt-5-nano", EFFORT("minimal") },
        { "gpt-5.1", EFFORT("none") }, { "gpt-5.4-mini", EFFORT("none") }, { "gpt-5.5", EFFORT("none") }, { "gpt-5.6-terra", EFFORT("none") },
        { "gpt-6-luna", EFFORT("none") }, { "gpt-6-sol", EFFORT("none") }, { "gpt-6.1-terra", EFFORT("none") },
        { "gpt-6-astra", EFFORT("low") }, { "gpt-6.1-sol", EFFORT("low") }, { "gpt-6.2-sol", EFFORT("low") }, { "gpt-6.3-astra", EFFORT("low") },
        { "gpt-5.6-cyber", EFFORT("low") }, { "o3", EFFORT("low") }, { "o4-mini", EFFORT("low") },
        { "gpt-7-nova", EFFORT("low") }, { "gpt-12", EFFORT("low") },   /* not known yet */
        { "gpt-5-pro", "" }, { "gpt-5.5-pro", "" }, { "gpt-5-chat-latest", "" },
        { "gpt-4o-mini", "" }, { "gpt-4.1", "" }, { "gpt-3.5-turbo", "" }, { "ft:gpt-4o-mini-2024-07-18:me::x", "" }, { "gpt-99999999999999999999", "" }, { "", "" },
    };
#undef EFFORT
    think_off(YA_LLM_CHAT, "https://api.openai.com/v1", OPENAI, sizeof OPENAI / sizeof OPENAI[0]);
#define OFF "\"thinking\":{\"type\":\"disabled\"}"
#define BETWEEN "\"thinking\":{\"type\":\"between_tools\"}"
#define LOW "\"output_config\":{\"effort\":\"low\"}"
    static const off_row CLAUDE[] = {
        { "claude-opus-5", OFF }, { "claude-sonnet-5", OFF }, { "claude-sonnet-5-20260629", OFF }, { "claude-haiku-5-5", OFF },
        { "claude-sonnet-5-5", BETWEEN },
        { "claude-opus-5-5", LOW }, { "claude-opus-5-6", LOW }, { "claude-sonnet-5-6", LOW }, { "claude-fable-5", LOW }, { "claude-fable-5-2", LOW },
        { "claude-mythos-5-1", LOW }, { "claude-mythos-preview", LOW },
        { "claude-haiku-6", LOW }, { "claude-opus-12-1", LOW },   /* not known yet */
        { "claude-haiku-4-5-20251001", "" }, { "claude-opus-4-8", "" }, { "claude-sonnet-4-20250514", "" }, { "claude-3-5-sonnet-20241022", "" },
        { "claude-2.1", "" }, { "claude-opus-latest", "" }, { "claude-", "" },
        { "us.anthropic.claude-opus-5-5-v1:0", LOW }, { "claude-opus-5@20260724", OFF }, { "anthropic/claude-sonnet-5.5", BETWEEN },   /* a cloud's, a relay's */
        { "MiniMax-M3", "" }, { "glm-5", "" }, { "kimi-k3", "" },
    };
#undef OFF
#undef BETWEEN
#undef LOW
    think_off(YA_LLM_MESSAGES, "https://api.anthropic.com", CLAUDE, sizeof CLAUDE / sizeof CLAUDE[0]);
    think_off(YA_LLM_MESSAGES, "https://relay.example/v1", CLAUDE, sizeof CLAUDE / sizeof CLAUDE[0]);
    static const off_row OTHERS[] = { { "MiniMax-M3", "" }, { "glm-5", "" } };
    think_off(YA_LLM_MESSAGES, "https://open.bigmodel.cn/api/anthropic", OTHERS, 2);   /* (its Chat has a switch: not taken for one of Messages) */
}

void test_llm(void) {
    test_think_off();
    sample(YA_LLM_CHAT, "chat-openai.sse", "T(你好) T(, world) U(12,4,8,0,0) D0 ");
    sample(YA_LLM_CHAT, "chat-deepseek.sse", "R(think ) R(more) T(answer) U(5,9,3,0,6) D1 ");
    sample(YA_LLM_CHAT, "chat-tools.sse", "S0(call_1,read) A0({\"path\":) A0(\"a.c\"}) S1(call_2,ls) A1({}) E0 E1 D2 ");
    sample(YA_LLM_CHAT, "chat-error.sse", "T(par) X5(upstream overloaded) ");
    sample(YA_LLM_CHAT, "chat-cut.sse", "T(half) X7(the stream ended before the reply did) ");
    sample(YA_LLM_CHAT, "chat-whole.json", "T(whole answer) U(3,2,0,0,0) D0 ");
    sample(YA_LLM_MESSAGES, "messages-text.sse", "U(20,1,10,0,0) R(hmm) T(Hello) T( there) U(0,7,0,0,0) D0 ");
    sample(YA_LLM_MESSAGES, "messages-tools.sse", "S0(toolu_1,read) A0({\"path\": ) A0(\"a.c\"}) E0 U(0,3,0,0,0) D2 ");
    sample(YA_LLM_MESSAGES, "messages-error.sse", "X5(Overloaded) ");
    sample(YA_LLM_MESSAGES, "messages-whole.json", "U(4,5,0,0,0) T(whole) S1(t1,ls) A1({\"d\":\".\"}) E1 D2 ");

    /* nothing at all: empty, not a protocol error */
    ya_llm_dec d = { 0 };
    d.api = YA_LLM_CHAT;
    seen s = { { 0 }, &d };
    ya_llm_dec_end(&d, on_ev, &s);
    CHECK(s.out.p && !strncmp(s.out.p, "X8", 2));
    yb_buf_free(&s.out);
    /* 16 lines in a row that are not JSON: a protocol error */
    memset(&d, 0, sizeof d);
    d.api = YA_LLM_CHAT;
    for (int i = 0; i < YA_LLM_BAD_EVENTS; i++) ya_llm_dec_event(&d, "", 0, "not json", 8, on_ev, &s);
    CHECK(s.out.p && strstr(s.out.p, "X7("));
    yb_buf_free(&s.out);

    /* the bodies */
    ya_llm_msg m[] = { { "user", "hi \"there\"" } };
    ya_llm_req r = { .api = YA_LLM_CHAT, .model = "deepseek-chat", .system = "be brief", .msgs = m, .nmsgs = 1, .max_tokens = 100, .think = YA_LLM_THINK_OFF, .temperature = -1 };
    ya_llm_quirks q;
    ya_llm_quirks_for("https://open.bigmodel.cn/api/paas/v4", "glm-4.6", &q);
    size_t n;
    char *b = ya_llm_chat_body(&r, &q, &n);
    CHECK(strstr(b, "\"role\":\"system\",\"content\":\"be brief\"") && strstr(b, "\"stream_options\":{\"include_usage\":true}") && strstr(b, "\"max_tokens\":100")
          && strstr(b, "\"thinking\":{\"type\":\"disabled\"}") && strstr(b, "hi \\\"there\\\"") && !strstr(b, "temperature"));
    free(b);
    ya_llm_quirks_for("https://api.openai.com/v1", "gpt-5-mini", &q);
    q.no_stream_options = true;
    b = ya_llm_chat_body(&r, &q, &n);
    CHECK(strstr(b, "\"max_completion_tokens\":100") && strstr(b, "\"reasoning_effort\":\"minimal\"") && !strstr(b, "stream_options"));
    free(b);
    ya_llm_quirks_for("https://api.openai.com/v1", "gpt-4o-mini", &q);
    CHECK(!q.max_completion_tokens && !q.think_off);
    ya_llm_quirks_for("https://dashscope.aliyuncs.com/compatible-mode/v1", "qwen3", &q);
    CHECK(q.think_off == 3);
    ya_llm_quirks_for("https://api.anthropic.com", "claude-haiku", &q);
    CHECK(q.x_api_key);
    ya_llm_quirks_for("http://127.0.0.1:11434/v1", "llama3", &q);
    CHECK(!q.think_off && !q.max_completion_tokens && !q.x_api_key);
    r.api = YA_LLM_MESSAGES;
    b = ya_llm_messages_body(&r, &q, &n);
    CHECK(strstr(b, "\"system\":\"be brief\"") && strstr(b, "\"max_tokens\":100") && strstr(b, "\"stream\":true") && !strstr(b, "thinking"));
    free(b);

    /* the URLs */
    char *u = ya_llm_url(YA_LLM_CHAT, "https://api.x.com/v1/");
    CHECK(!strcmp(u, "https://api.x.com/v1/chat/completions"));
    free(u);
    u = ya_llm_url(YA_LLM_MESSAGES, "https://api.minimaxi.com/anthropic");
    CHECK(!strcmp(u, "https://api.minimaxi.com/anthropic/v1/messages"));
    free(u);
    u = ya_llm_url(YA_LLM_MESSAGES, "https://relay.example/v1");
    CHECK(!strcmp(u, "https://relay.example/v1/messages"));
    free(u);

    /* error bodies */
    const char *eb = "{\"error\":{\"message\":\"Invalid API key\",\"type\":\"auth\"}}";
    char *t = ya_llm_error_text(eb, strlen(eb));
    CHECK(t && !strcmp(t, "Invalid API key"));
    free(t);
    eb = "{\"type\":\"error\",\"error\":{\"type\":\"x\",\"message\":\"no\"}}";
    t = ya_llm_error_text(eb, strlen(eb));
    CHECK(t && !strcmp(t, "no"));
    free(t);
    t = ya_llm_error_text("{\"message\":\"plain\"}", 19);
    CHECK(t && !strcmp(t, "plain"));
    free(t);
    CHECK(!ya_llm_error_text("<html>", 6));
}
