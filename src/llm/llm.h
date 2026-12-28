/* A model API asked directly (docs/design/agent/api-client.md AP1–AP7): OpenAI's Chat Completions or Anthropic's
 * Messages, streamed, over core/net. One request in, a run of events out; no thread, no tools run, nothing kept.
 *
 * The codecs (llm_chat.c, llm_messages.c) are pure: a request's body made, one server-sent event read into the events
 * below; the unit tests and tests/fuzz/fuzz_llm.c run them. The runner (llm.c) is on the loop: the URL and headers, the
 * stream through core/net and sse.c, the retries before a first byte, the limits. */
#ifndef YA_LLM_H
#define YA_LLM_H

#include "os/http.h"
#include "base/util.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { YA_LLM_CHAT = 1, YA_LLM_MESSAGES = 2 };   /* the protocol */

/* events */
enum { YA_LLM_TEXT, YA_LLM_REASONING, YA_LLM_TOOL_START, YA_LLM_TOOL_ARGS, YA_LLM_TOOL_END, YA_LLM_USAGE, YA_LLM_DONE, YA_LLM_ERROR };
/* why it finished (DONE) */
enum { YA_LLM_STOP, YA_LLM_LENGTH, YA_LLM_TOOL, YA_LLM_FILTER, YA_LLM_OTHER };
/* what went wrong (ERROR) */
enum { YA_LLM_E_NET = 1, YA_LLM_E_AUTH, YA_LLM_E_MODEL, YA_LLM_E_RATE, YA_LLM_E_SERVER, YA_LLM_E_REJECTED, YA_LLM_E_PROTOCOL, YA_LLM_E_EMPTY };

#define YA_LLM_TOOLS_MAX 64            /* tool calls open at once in a reply; more: a protocol error */
#define YA_LLM_TOOL_ARGS_MAX (1u << 20) /* one tool call's arguments; more: a protocol error */
#define YA_LLM_BAD_EVENTS 16           /* data lines in a row that are not JSON: then a protocol error */

typedef struct {
    int kind;
    const char *text;                  /* TEXT, REASONING, TOOL_ARGS: a piece; TOOL_START: the name; ERROR: why (outside words or a YB_T id) */
    size_t n;
    int index;                         /* a tool call's place */
    const char *id;                    /* TOOL_START: its id */
    size_t nid;
    int64_t in, out, cache_read, cache_write, reasoning;   /* USAGE: tokens (what this event says; 0 not said) */
    int finish;                        /* DONE: YA_LLM_STOP ... */
    bool cut;                          /* DONE: max_text reached, the rest not taken */
    int err;                           /* ERROR: YA_LLM_E_* */
    int status;                        /* ERROR: the HTTP status, 0 none */
    int net;                           /* ERROR (E_NET): the YB_NET_* class */
} ya_llm_event;
typedef void (*ya_llm_fn)(void *u, const ya_llm_event *e);

/* a tool call the model made (an assistant message's): its id, the tool's name, the arguments as JSON text */
typedef struct { const char *id, *name, *args; } ya_llm_call;
/* "user", "assistant" (its text, and the calls it asked for), "tool" (a call's result: call_id, the result in content) */
typedef struct { const char *role, *content; const ya_llm_call *calls; int ncalls; const char *call_id; } ya_llm_msg;
/* a tool the model may call: its name, what it does, its arguments' JSON Schema (an object's text) */
typedef struct { const char *name, *description, *schema; } ya_llm_tool;

enum { YA_LLM_THINK_DEFAULT, YA_LLM_THINK_OFF };   /* reasoning: as the model does, or off (or its lowest when it cannot be off) */

/* what one provider does its own way (llm_quirks.c, by its host; AP5) */
typedef struct {
    bool max_completion_tokens;        /* OpenAI's newer models: not max_tokens */
    bool no_stream_options;            /* refuses stream_options (learned from a 400, kept by the runner) */
    int think_off;                     /* how reasoning is turned off: 0 not at all (dropped when it comes), 1 reasoning_effort, 2 thinking:{type:disabled}, 3 enable_thinking:false */
    char effort[16];                   /* think_off 1: the value ("none", "minimal", "low": the lowest the model takes) */
    int claude_off;                    /* Messages, how a Claude is kept from thinking: 0 nothing sent (it thinks only when asked; no Claude), 1 thinking:{type:disabled}, 2 {type:between_tools}, 3 it cannot be: output_config:{effort:low} */
    bool x_api_key;                    /* Messages: x-api-key, not a Bearer token (Anthropic's own API) */
} ya_llm_quirks;

typedef struct {
    int api;                           /* YA_LLM_CHAT, YA_LLM_MESSAGES */
    const char *base_url;              /* the profile's (".../v1", ".../anthropic") */
    const char *key;                   /* NULL / "": none (a local server) */
    const yb_http_header *headers;     /* the profile's own, not secret ones */
    int nheaders;
    const char *model;
    const char *system;                /* NULL: none */
    const ya_llm_msg *msgs;
    int nmsgs;
    const ya_llm_tool *tools;          /* NULL / 0: none (a text task's) */
    int ntools;
    int max_tokens;                    /* required */
    int think;                         /* YA_LLM_THINK_* */
    float temperature;                 /* < 0: not sent */
    int total_ms, idle_ms;             /* 0: 120 s, 60 s */
    size_t max_text;                   /* the text's bytes at most (0: 1 MB): past it, ended (DONE, cut) */
    bool allow_lan;                    /* http to a private network (the profile's switch) */
    uint64_t owner;
} ya_llm_req;

/* ---- the codecs (pure) ---- */

typedef struct {
    int api;
    bool started, done;
    int bad;                           /* data lines in a row that were not JSON */
    int ntools;
    struct { bool open; int index; } tools[YA_LLM_TOOLS_MAX];   /* Chat: index; Messages: a content block's index */
    size_t tool_bytes[YA_LLM_TOOLS_MAX];
    int finish;
    bool have_finish;
} ya_llm_dec;

/* a JSON object's text into d (a tool's schema, a call's arguments): parsed and copied; an empty object when it is not
 * one (NULL, broken, another type) */
struct yyjson_mut_doc;
struct yyjson_mut_val *ya_llm_schema(struct yyjson_mut_doc *d, const char *json);
/* the body of a request (malloc'd JSON, *n its bytes) */
char *ya_llm_chat_body(const ya_llm_req *r, const ya_llm_quirks *q, size_t *n);
char *ya_llm_messages_body(const ya_llm_req *r, const ya_llm_quirks *q, size_t *n);
/* one server-sent event (event name and data, as sse.c gives them): fn for each event it holds. A stream's last word
 * (Chat's [DONE], Messages' message_stop) gives DONE; after DONE or ERROR nothing more is said */
void ya_llm_dec_event(ya_llm_dec *d, const char *ev, size_t nev, const char *data, size_t nd, ya_llm_fn fn, void *u);
/* a whole JSON answer (a server that did not stream): the same events, then DONE */
void ya_llm_dec_whole(ya_llm_dec *d, const char *json, size_t n, ya_llm_fn fn, void *u);
/* the stream ended: DONE when the reply finished without its last word, else ERROR (cut off) */
void ya_llm_dec_end(ya_llm_dec *d, ya_llm_fn fn, void *u);
void ya_llm_dec_free(ya_llm_dec *d);
/* an error body's message ({"error":{"message"}} / {"type":"error","error":{...}} / {"message"}), cut to 500 bytes at a
 * character; NULL none (malloc'd) */
char *ya_llm_error_text(const char *body, size_t n);

/* llm_quirks.c: a provider's ways, by the base URL's host and the model */
void ya_llm_quirks_for(const char *base_url, const char *model, ya_llm_quirks *q);

/* ---- the runner (llm.c), on the loop ---- */

uint64_t ya_llm_start(const ya_llm_req *r, ya_llm_fn fn, void *u);   /* its id (never 0); every end comes as DONE or ERROR */
void ya_llm_cancel(uint64_t id);                                      /* ended; nothing more said */
char *ya_llm_url(int api, const char *base_url);                     /* where the request goes (malloc'd) */

typedef struct {
    unsigned long started, done, failed, retries, cancelled;
    unsigned long long text_bytes;
    int running;
} ya_llm_stats;
void ya_llm_get_stats(ya_llm_stats *out);

#endif
