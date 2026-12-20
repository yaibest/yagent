/* An agent's run on a model asked directly (ycode's docs/design/agent/agent-loop.md, AP11's first step): the tool
 * calling loop with approval. A prompt goes to the model with the program's tools; when the model asks for calls they
 * are taken one at a time in its order (an unknown tool or arguments that are not a JSON object answered with an
 * error, a denied tool refused, an asked one waiting for the program's ya_run_answer, the rest run), their results go
 * back, and the model is asked again, until it ends without calls or a limit is reached. Everything on the loop.
 *
 * The strings in ya_run_opts (the request's, the tools') are the program's and stay valid while the run lives. */
#ifndef YA_RUN_H
#define YA_RUN_H

#include "llm/llm.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct ya_run ya_run;

enum { YA_TOOL_AUTO, YA_TOOL_ASK, YA_TOOL_DENY };   /* a tool's policy */

typedef struct {
    const char *name, *description, *schema;   /* as the model sees it (schema: its arguments' JSON Schema, an object) */
    int policy;                                /* YA_TOOL_AUTO, _ASK, _DENY */
    /* runs it (args: a JSON object's text, n bytes); its result through ya_run_tool_done(r, call, ...), at once or later */
    void (*run)(ya_run *r, uint64_t call, const char *args, size_t n, void *u);
    void *u;
} ya_run_tool;

enum {
    YA_RUN_TEXT,       /* text: a piece of the model's answer */
    YA_RUN_REASONING,  /* text: a piece of its reasoning */
    YA_RUN_CALL,       /* call, name, text (its arguments): a call taken up (policy: what happens to it) */
    YA_RUN_ASK,        /* call, name, text: waiting for ya_run_answer */
    YA_RUN_RESULT,     /* call, name, ok, text (as it goes back to the model) */
    YA_RUN_STEP,       /* step: a request to the model ended (finish), its usage in llm */
    YA_RUN_DONE,       /* the run ended: finish (the last request's), steps_out (max_steps reached), cancelled */
    YA_RUN_ERROR,      /* the run failed: err (YA_RUN_E_*), llm the model's error (E_MODEL) */
};
enum { YA_RUN_E_MODEL = 1, YA_RUN_E_CONTEXT };   /* the model's request failed; the history past max_history */

typedef struct {
    int kind;
    const char *text;
    size_t n;
    uint64_t call;
    const char *name;
    int policy;
    bool ok;
    int step, finish;
    bool steps_out, cancelled;
    int err;
    const ya_llm_event *llm;   /* STEP: the usage (NULL none); ERROR (E_MODEL): the model's error */
} ya_run_event;
typedef void (*ya_run_fn)(void *u, const ya_run_event *e);

#define YA_RUN_STEPS 16              /* max_steps when 0 */
#define YA_RUN_RESULT_MAX (64u << 10) /* max_result when 0: a result's bytes back to the model, cut past it (said so) */
#define YA_RUN_HISTORY_MAX (1u << 20) /* max_history when 0: past it no more requests (E_CONTEXT) */

typedef struct {
    ya_llm_req req;                  /* the model, its endpoint, the system prompt, max_tokens...; msgs and tools: the run's */
    const ya_run_tool *tools;
    int ntools;
    bool auto_approve;               /* every YA_TOOL_ASK tool run as AUTO (the person said so for this run) */
    int max_steps;                   /* 0: YA_RUN_STEPS */
    size_t max_result, max_history;  /* 0: the defaults above */
    ya_run_fn fn;
    void *u;
    /* the model's runner: NULL ya_llm_start / ya_llm_cancel (tests give a scripted one) */
    uint64_t (*start)(const ya_llm_req *r, ya_llm_fn fn, void *u);
    void (*cancel)(uint64_t id);
} ya_run_opts;

/* a run on its first message; its events through o->fn, the last of them one DONE or ERROR */
ya_run *ya_run_start(const ya_run_opts *o, const char *prompt);
void ya_run_answer(ya_run *r, uint64_t call, bool allow);   /* an ASK answered; another call's (or none's): ignored */
void ya_run_tool_done(ya_run *r, uint64_t call, bool ok, const char *text, size_t n);   /* a call's result; a stale one ignored */
void ya_run_cancel(ya_run *r);       /* ended (DONE, cancelled); what comes after is ignored */
void ya_run_free(ya_run *r);         /* after its DONE or ERROR (inside its callback too: freed once it returns) */
size_t ya_run_history_bytes(const ya_run *r);

#endif
