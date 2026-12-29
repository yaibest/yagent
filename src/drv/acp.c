/* Driver: Agent Client Protocol, version 1, one agent process per thread.
 *
 * The client advertises no fs or terminal capability, so agents use their own
 * tools. Permission requests become permission items whose token is the
 * JSON-RPC request id; config options arrive in the ACP shape the core uses. */
#include "drv/driver.h"
#include "present/num.h"
#include "rpc/acp.h"
#include "tool/acp_meta.h"
#include "tool/tooldetail.h"
#include "os/env.h"
#include <stdlib.h>
#include <string.h>

enum { PH_NONE = 0, PH_INIT, PH_SESSION, PH_READY };

/* J59: option requests at once; one more waits in want_config for the next report (apply_wanted sets it then). Each is
 * owed an answer in ACP_CFG_SECS (G5: else the agent is ended, its turn with the reason) */
#define ACP_CFG_INFLIGHT 8
#define ACP_CFG_SECS 30

/* A permission mode that is an argument the agent starts with (ya_host.agent_full_arg: agy's), not one its session offers:
 * shown as one more value of its mode option, in effect while this process was started with it. Chosen or left, the agent
 * is ended when no turn runs and started again, its session resumed */
#define ACP_FULL_MODE "full-access"

typedef struct {
    ya_conv *t;
    ya_rpc *rpc;
    bool full_arg, full;    /* its agent has such an argument; this process was started with it */
    bool restart;           /* the mode chosen needs the other start: once no turn runs, and not inside a report */
    int reporting;          /* inside take_config (a wanted option set from there does not end the session under it) */
    int phase;
    int64_t init_id, session_req, prompt_id;
    int64_t cfg_req[ACP_CFG_INFLIGHT];   /* J59: session/set_config_option requests in flight, one id each (0 a free place) */
    int ncfg;
    char *pending;          /* prompt waiting for the session, then for the options asked as it opened (J59) */
    char *auth;             /* G6: the ways it says one logs in (initialize's authMethods' names), NULL none */
    ya_files *pending_files;
    bool can_load, can_resume, replaying, images, mcp_http;   /* mcp_http: it takes HTTP MCP servers (F6) */
    bool fresh;            /* batch 8: a new session (session/new): its first message carries the role's background */
    bool can_steer;        /* batch 15 AM5: initialize said it takes a prompt while a turn runs (acp_meta.c's AM_STEER, omp's) */
    int64_t handover;      /* a prompt steered in: the turn's request from when the running one ends "cancelled" (0 none) */
    char *steer_text;      /* its text: refused, the core queues it (yc_ev_steer_failed) */
} acp_sess;

static acp_sess *sess(ya_conv *t) { return (*YA->c_drv(t)); }
static void restart_now(ya_conv *t);

static int tool_status(const char *s) {
    if (!s) return -1;
    if (!strcmp(s, "pending")) return YA_TS_PENDING;
    if (!strcmp(s, "in_progress")) return YA_TS_RUNNING;
    if (!strcmp(s, "completed")) return YA_TS_DONE;
    if (!strcmp(s, "failed")) return YA_TS_FAILED;
    return -1;
}

/* text of a tool call's content: text blocks joined, diffs and terminals summarized */
static char *content_text(yyjson_val *content) {
    if (!yyjson_is_arr(content)) return NULL;
    yb_buf b = { 0 };
    size_t i, n;
    yyjson_val *c;
    yyjson_arr_foreach(content, i, n, c) {
        const char *type = ya_jstr(c, "type");
        const char *piece = NULL;
        char *owned = NULL;
        if (!type) piece = ya_jstr(c, "text");
        else if (!strcmp(type, "content")) piece = ya_jstr(yyjson_obj_get(c, "content"), "text");
        else if (!strcmp(type, "text")) piece = ya_jstr(c, "text");
        else if (!strcmp(type, "diff")) piece = owned = yb_printf("Edited %s", ya_jstr(c, "path") ? ya_jstr(c, "path") : "a file");
        else if (!strcmp(type, "terminal")) piece = "(terminal output)";
        if (piece) { if (b.len) yb_buf_puts(&b, "\n"); yb_buf_puts(&b, piece); }
        free(owned);
    }
    return b.p ? yb_buf_take(&b) : NULL;
}

/* its options as JSON, the mode's with ACP_FULL_MODE among its values (current while full); malloc'd. Its session cannot be
 * opened again (no resume, no load): not offered unless it runs so already */
static char *options_json(const acp_sess *s, yyjson_val *opts) {
    if (!s->full_arg || (!s->full && !s->can_resume && !s->can_load)) return yyjson_val_write(opts, 0, NULL);
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *arr = yyjson_val_mut_copy(d, opts), *o;
    yyjson_mut_doc_set_root(d, arr);
    size_t i, n;
    yyjson_mut_arr_foreach(arr, i, n, o) {
        const char *id = yyjson_mut_get_str(yyjson_mut_obj_get(o, "id"));
        yyjson_mut_val *values = yyjson_mut_obj_get(o, "options");
        if (!id || strcmp(id, "mode") || !yyjson_mut_is_arr(values)) continue;
        yyjson_mut_val *v = yyjson_mut_arr_add_obj(d, values);
        yyjson_mut_obj_add_str(d, v, "value", ACP_FULL_MODE);
        yyjson_mut_obj_add_str(d, v, "name", YB_T("core-mode-full-access"));
        if (s->full) { yyjson_mut_obj_remove_key(o, "currentValue"); yyjson_mut_obj_add_str(d, o, "currentValue", ACP_FULL_MODE); }
        break;
    }
    char *c = yyjson_mut_write(d, 0, NULL);
    yyjson_mut_doc_free(d);
    return c;
}

static void take_config(ya_conv *t, yyjson_val *result) {
    yyjson_val *opts = yyjson_obj_get(result, "configOptions");
    acp_sess *s = sess(t);
    if (!s || !yyjson_is_arr(opts)) return;
    char *c = options_json(s, opts);
    s->reporting++;
    YA->ev_config(t, c);
    s->reporting--;
    free(c);
}

static void on_update(ya_conv *t, yyjson_val *params) {
    yyjson_val *u = yyjson_obj_get(params, "update");
    const char *kind = ya_jstr(u, "sessionUpdate");
    if (!kind || sess(t)->replaying) return;
    if (!strcmp(kind, "agent_message_chunk") || !strcmp(kind, "agent_thought_chunk")) {
        const char *text = ya_jstr(yyjson_obj_get(u, "content"), "text");
        if (text) YA->ev_text(t, kind[6] == 't', ya_jstr(u, "messageId"), text, strlen(text));
    } else if (!strcmp(kind, "tool_call") || !strcmp(kind, "tool_call_update")) {
        char *input = ya_jwrite(yyjson_obj_get(u, "rawInput"));
        char *output = content_text(yyjson_obj_get(u, "content"));
        if (!output) {
            yyjson_val *raw = yyjson_obj_get(u, "rawOutput");
            output = content_text(yyjson_obj_get(raw, "content"));
            if (!output && raw) output = ya_jwrite(raw);
        }
        YA->ev_tool(t, ya_jstr(u, "toolCallId"), ya_jstr(u, "title"), ya_jstr(u, "kind"), tool_status(ya_jstr(u, "status")), input, output);
        /* G11: ACP has no turn the agent begins itself, but an agent may still report a tool after its prompt's answer
         * (one it left running): that row goes on past the turns, until its own end */
        int st = tool_status(ya_jstr(u, "status"));
        if ((st == YA_TS_RUNNING || st == YA_TS_PENDING) && (*YA->c_status(t)) != YA_TH_RUNNING && (*YA->c_status(t)) != YA_TH_STARTING)
            YA->ev_tool_runs_on(t, ya_jstr(u, "toolCallId"));
        char *det = ya_detail_acp(u, YA->thread_cwd(t));
        YA->ev_tool_detail(t, ya_jstr(u, "toolCallId"), det);
        free(det);
        free(input);
        free(output);
    } else if (!strcmp(kind, "plan")) {
        char *entries = ya_jwrite(yyjson_obj_get(u, "entries"));
        YA->ev_plan(t, entries);
        free(entries);
    } else if (!strcmp(kind, "config_option_update")) {
        take_config(t, u);
    } else if (!strcmp(kind, "usage_update")) {
        yyjson_val *cost = yyjson_obj_get(u, "cost");
        char *ctext = cost ? yb_printf("%.2f %s", yyjson_get_num(yyjson_obj_get(cost, "amount")), ya_jstr(cost, "currency") ? ya_jstr(cost, "currency") : "") : NULL;
        YA->ev_usage(t, ya_jcount(yyjson_get_num(yyjson_obj_get(u, "used"))), ya_jcount(yyjson_get_num(yyjson_obj_get(u, "size"))), ctext);
        free(ctext);
    } else if (!strcmp(kind, "available_commands_update")) {   /* [{name, description, input: {hint}}] as ya_cmd_add's */
        yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *arr = yyjson_mut_arr(d);
        size_t i, n;
        yyjson_val *c;
        yyjson_arr_foreach(yyjson_obj_get(u, "availableCommands"), i, n, c)
            ya_cmd_add(d, arr, ya_jstr(c, "name"), ya_jstr(c, "description"), ya_jstr(yyjson_obj_get(c, "input"), "hint"), "builtin");
        yyjson_mut_doc_set_root(d, arr);
        char *cmds = yyjson_mut_write(d, 0, NULL);
        yyjson_mut_doc_free(d);
        YA->ev_commands(t, cmds);
        free(cmds);
    } else if (!strcmp(kind, "session_info_update")) {
        YA->ev_title(t, ya_jstr(u, "title"));
    }
}

static void on_permission(ya_conv *t, const char *id_json, yyjson_val *params) {
    yyjson_val *tc = yyjson_obj_get(params, "toolCall");
    const char *title = ya_jstr(tc, "title");
    if (!title) {
        const char *tid = ya_jstr(tc, "toolCallId");
        for (int i = YA->c_nitems(t) - 1; i >= 0 && tid; i--)
            if ((*YA->i_kind(YA->c_item(t, i))) == YA_IT_TOOL && (*YA->i_tool_id(YA->c_item(t, i))) && !strcmp((*YA->i_tool_id(YA->c_item(t, i))), tid)) { title = (*YA->i_title(YA->c_item(t, i))); break; }
    }
    char *options = yyjson_val_write(yyjson_obj_get(params, "options"), 0, NULL);
    char *input = ya_jwrite(yyjson_obj_get(tc, "rawInput"));
    /* batch 15 AM4: why it came to the person (agy's own review escalated it): the card's reason, the input after it */
    char *why = ya_acp_review_text(ya_acp_meta(AM_REVIEW, AMW_PERMISSION, params));
    char *detail = why ? yb_printf("%s\n\n%s", why, input ? input : "") : input;
    YA->ev_permission(t, title, detail, options, id_json);
    free(options);
    if (detail != input) free(detail);
    free(input);
    free(why);
}

/* text, then each file: an image block when the agent takes images, else a resource link */
static void add_files(acp_sess *s, yyjson_mut_doc *d, yyjson_mut_val *arr, const ya_files *files) {
    for (int i = 0; files && i < files->n; i++) {
        const char *path = files->paths[i];
        const char *b64 = s->images ? ya_files_b64(files, i) : NULL;   /* made on the pool (C3) */
        const char *label = ya_files_label(files, i);
        if (label) {   /* its name in the text, just before it */
            yyjson_mut_val *lb = yyjson_mut_obj(d);
            yyjson_mut_obj_add_str(d, lb, "type", "text");
            yyjson_mut_obj_add_strcpy(d, lb, "text", label);
            yyjson_mut_arr_append(arr, lb);
        }
        yyjson_mut_val *blk = yyjson_mut_obj(d);
        if (b64) {
            yyjson_mut_obj_add_str(d, blk, "type", "image");
            yyjson_mut_obj_add_str(d, blk, "mimeType", yb_image_mime(path));
            yyjson_mut_obj_add_strcpy(d, blk, "data", b64);
        } else {
            char *uri = yb_file_url(path);
            yyjson_mut_obj_add_str(d, blk, "type", "resource_link");
            yyjson_mut_obj_add_strcpy(d, blk, "uri", uri);
            yyjson_mut_obj_add_strcpy(d, blk, "name", yb_basename(path));
            free(uri);
        }
        yyjson_mut_arr_append(arr, blk);
    }
}

static int64_t prompt_request(ya_conv *t, const char *text, const ya_files *files);

static void send_prompt(ya_conv *t, const char *text, const ya_files *files) {
    sess(t)->prompt_id = prompt_request(t, text, files);
    YA->ev_turn_started(t);
}

/* a session/prompt with text and files; its id */
static int64_t prompt_request(ya_conv *t, const char *text, const ya_files *files) {
    acp_sess *s = sess(t);
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *p = yyjson_mut_obj(d);
    yyjson_mut_obj_add_strcpy(d, p, "sessionId", (*YA->c_session(t)));
    yyjson_mut_val *arr = yyjson_mut_arr(d);
    yyjson_mut_val *blk = yyjson_mut_obj(d);
    yyjson_mut_obj_add_str(d, blk, "type", "text");
    /* ACP has no system prompt: a role's background goes before a new session's first message (J2) */
    char *with_role = s->fresh ? YA->role_preamble(t, text) : NULL;
    s->fresh = false;
    yyjson_mut_obj_add_strcpy(d, blk, "text", with_role ? with_role : text);
    free(with_role);
    if (files && files->labels) { add_files(s, d, arr, files); yyjson_mut_arr_append(arr, blk); }   /* named pictures first, then the text */
    else { yyjson_mut_arr_append(arr, blk); add_files(s, d, arr, files); }
    yyjson_mut_obj_add_val(d, p, "prompt", arr);
    return ya_rpc_request(s->rpc, "session/prompt", d, p);
}

static void open_session(ya_conv *t) {
    acp_sess *s = sess(t);
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *p = yyjson_mut_obj(d);
    yyjson_mut_obj_add_strcpy(d, p, "cwd", YA->thread_cwd(t));
    /* F6: ycode's own MCP service (core/mcp/mcp.c: other threads' tools), as an HTTP server with this thread's token, to an
     * agent that said it takes HTTP ones (agentCapabilities.mcpCapabilities.http); none to any other */
    yyjson_mut_val *servers = yyjson_mut_arr(d);
    const char *token = s->mcp_http && YA->mcp_port() && YA->own_tools() ? YA->mcp_token((*YA->c_id(t))) : NULL;
    if (token) {
        yyjson_mut_val *srv = yyjson_mut_arr_add_obj(d, servers);
        char *url = yb_printf("http://127.0.0.1:%d/mcp", YA->mcp_port()), *auth = yb_printf("Bearer %s", token);
        yyjson_mut_obj_add_str(d, srv, "type", "http");
        yyjson_mut_obj_add_str(d, srv, "name", YB_APP.id);
        yyjson_mut_obj_add_strcpy(d, srv, "url", url);
        yyjson_mut_val *hs = yyjson_mut_arr(d), *h = yyjson_mut_arr_add_obj(d, hs);
        yyjson_mut_obj_add_str(d, h, "name", "Authorization");
        yyjson_mut_obj_add_strcpy(d, h, "value", auth);
        yyjson_mut_obj_add_val(d, srv, "headers", hs);
        free(url);
        free(auth);
    }
    YA->mcp_lib_acp(t, d, servers, s->mcp_http);   /* batch 8 J41: ycode's library (its role's whitelist) */
    yyjson_mut_obj_add_val(d, p, "mcpServers", servers);
    const char *method = "session/new";
    if ((*YA->c_session(t)) && s->can_resume) method = "session/resume";
    else if ((*YA->c_session(t)) && s->can_load) { method = "session/load"; s->replaying = true; }   /* history is already ours */
    if (strcmp(method, "session/new")) yyjson_mut_obj_add_strcpy(d, p, "sessionId", (*YA->c_session(t)));
    s->fresh = !strcmp(method, "session/new");
    s->phase = PH_SESSION;
    s->session_req = ya_rpc_request_by(s->rpc, method, d, p, 60);   /* G5: a session that never opens ends the agent */
}


/* J59: an option request's answer: off the list */
static bool cfg_answered(acp_sess *s, int64_t id) {
    for (int i = 0; id && i < ACP_CFG_INFLIGHT; i++)
        if (s->cfg_req[i] == id) { s->cfg_req[i] = 0; s->ncfg--; return true; }
    return false;
}

/* J59: the first message, held while the options asked as the session opened were set: sent now */
static void send_held(ya_conv *t) {
    acp_sess *s = sess(t);
    if (!s || !s->pending || s->phase != PH_READY || s->ncfg) return;
    char *p = s->pending;
    ya_files *f = s->pending_files;
    s->pending = NULL;
    s->pending_files = NULL;
    send_prompt(t, p, f);
    free(p);
    ya_files_free(f);
}

/* the stored session cannot be gone on with: a new one is opened next, told the conversation so far with the message that waits (G3) */
static void session_gone(ya_conv *t) {
    acp_sess *s = sess(t);
    char *text = YA->session_lost(t, YB_T("core-session-reopen-failed"));
    if (s->pending) { free(s->pending); s->pending = text; } else free(text);   /* no message waiting: nothing to send */
}

static void on_response(ya_conv *t, int64_t id, yyjson_val *msg) {
    acp_sess *s = sess(t);
    yyjson_val *result = yyjson_obj_get(msg, "result");
    yyjson_val *error = yyjson_obj_get(msg, "error");
    const char *emsg = error ? ya_jstr(error, "message") : NULL;
    if (id == s->init_id) {
        s->init_id = 0;
        if (error) { YA->ev_turn_ended(t, NULL, emsg ? emsg : YB_T("core-agent-init-refused")); ya_rpc_kill(s->rpc); return; }
        yyjson_val *caps = yyjson_obj_get(result, "agentCapabilities");
        s->can_load = yyjson_get_bool(yyjson_obj_get(caps, "loadSession"));
        s->can_resume = yyjson_obj_get(yyjson_obj_get(caps, "sessionCapabilities"), "resume") != NULL;
        s->images = yyjson_get_bool(yyjson_obj_get(yyjson_obj_get(caps, "promptCapabilities"), "image"));
        s->mcp_http = yyjson_get_bool(yyjson_obj_get(yyjson_obj_get(caps, "mcpCapabilities"), "http"));   /* F6 */
        s->can_steer = yyjson_is_true(ya_acp_meta(AM_STEER, AMW_INIT, result));   /* batch 15 AM5 */
        yb_buf ab = { 0 };   /* G6: what it says to log in with, for when it refuses the session */
        size_t ai, an;
        yyjson_val *am;
        yyjson_arr_foreach(yyjson_obj_get(result, "authMethods"), ai, an, am) {
            const char *nm = ya_jstr(am, "name") ? ya_jstr(am, "name") : ya_jstr(am, "id");
            if (!nm || ab.len > 400) continue;
            if (ab.len) yb_buf_puts(&ab, ", ");
            yb_buf_puts(&ab, nm);
            if (ya_jstr(am, "description")) { yb_buf_puts(&ab, " ("); yb_buf_puts(&ab, ya_jstr(am, "description")); yb_buf_puts(&ab, ")"); }
        }
        free(s->auth);
        s->auth = ab.len ? yb_buf_take(&ab) : NULL;
        yb_buf_free(&ab);
        if ((*YA->c_session(t)) && !s->can_resume && !s->can_load) session_gone(t);   /* it says it goes back to none: as one it does not find */
        open_session(t);
    } else if (id == s->session_req) {
        s->session_req = 0;
        s->replaying = false;
        if (error) {
            if ((*YA->c_session(t))) { session_gone(t); open_session(t); return; }
            /* G6: the agent ends with it (its next message starts it again, not waiting for a session that never comes);
             * one that wants a login first says how */
            int64_t code = yyjson_get_sint(yyjson_obj_get(error, "code"));
            char *why = code == -32000 && s->auth ? yb_t("core-acp-login-first", s->auth, NULL) : NULL;
            YA->ev_turn_ended(t, NULL, why ? why : emsg ? emsg : YB_T("core-session-failed"));
            free(why);
            ya_rpc_kill(s->rpc);
            return;
        }
        YA->ev_session(t, ya_jstr(result, "sessionId"));
        s->phase = PH_READY;   /* before the options: a draft's choices are set as they are reported (yc_ev_config) */
        take_config(t, result);
        if (s->restart) { restart_now(t); return; }   /* (its mode needs the other start: the message goes to that one) */
        if (s->pending && s->ncfg > 0) {}   /* J59: the first message after the options it was asked to set (send_held) */
        else if (s->pending) {
            char *p = s->pending;
            ya_files *f = s->pending_files;
            s->pending = NULL;
            s->pending_files = NULL;
            send_prompt(t, p, f);
            free(p);
            ya_files_free(f);
        } else {
            YA->ev_ready(t);
        }
    } else if (id == s->prompt_id) {
        s->prompt_id = 0;
        yyjson_val *u = yyjson_obj_get(result, "usage");   /* J54: the prompt's (omp says it; ACP's draft "usage") */
        if (u) {
            ya_spent sp = YA_SPENT_NONE;
            sp.in = ya_num(yyjson_obj_get(u, "inputTokens"));
            sp.out = ya_num(yyjson_obj_get(u, "outputTokens"));
            sp.cache_read = ya_num(yyjson_obj_get(u, "cachedReadTokens"));
            sp.cache_write = ya_num(yyjson_obj_get(u, "cachedWriteTokens"));
            if (sp.in >= 0 && sp.out >= 0 && sp.cache_read >= 0 && sp.cache_write >= 0) YA->ev_spent(t, &sp);
        }
        /* AM5 (omp 19.4.8, checked 12-11): a prompt steered in ends the running request "cancelled" and carries the turn on:
         * its request is the turn's from here. A stop meanwhile ends both "cancelled": the turn then ends with the second */
        const char *stop = ya_jstr(result, "stopReason");
        if (s->handover && !error && stop && !strcmp(stop, "cancelled")) {
            s->prompt_id = s->handover;
            s->handover = 0;
            free(s->steer_text);
            s->steer_text = NULL;
            return;
        }
        if (error) YA->ev_turn_ended(t, NULL, emsg ? emsg : YB_T("core-prompt-failed"));
        else YA->ev_turn_ended(t, stop, NULL);
        if (s->handover && (*YA->c_drv(t)) == s) {   /* the turn ended as the message went in: a turn of its own (G11), unless the
                                             * core sent its next queued message just now (that one is the turn then) */
            if (!s->prompt_id) { s->prompt_id = s->handover; YA->ev_turn_unasked(t); }
            s->handover = 0;
            free(s->steer_text);
            s->steer_text = NULL;
        }
        if ((*YA->c_drv(t)) == s) restart_now(t);   /* a mode chosen during the turn */
    } else if (s->handover && id == s->handover) {   /* answered before it took the turn over: refused, queued */
        s->handover = 0;
        if (error && s->steer_text) YA->ev_steer_failed(t, s->steer_text);
        free(s->steer_text);
        s->steer_text = NULL;
    } else if (cfg_answered(s, id)) {   /* J59: each its own; refused, said (not asked again: apply_wanted took it) */
        if (error) YA->toast(emsg ? emsg : YB_T("core-setting-rejected"), 2);
        else take_config(t, result);
        if (!s->ncfg) send_held(t);
    }
}

static void on_message(ya_rpc *r, yyjson_val *msg, void *u) {
    ya_conv *t = u;
    if (!t) return;
    yyjson_val *idv = yyjson_obj_get(msg, "id");
    const char *method = ya_jstr(msg, "method");
    if (method && idv) {   /* a request from the agent */
        char *id_json = yyjson_val_write(idv, 0, NULL);
        if (!strcmp(method, "session/request_permission")) on_permission(t, id_json, yyjson_obj_get(msg, "params"));
        else ya_rpc_respond_error(r, id_json, -32601, "Method not supported by this client");
        free(id_json);
    } else if (method) {
        if (!strcmp(method, "session/update")) on_update(t, yyjson_obj_get(msg, "params"));
    } else if (idv && yyjson_is_int(idv)) {
        on_response(t, yyjson_get_int(idv), msg);
    }
}

static void free_sess(acp_sess *s) {
    free(s->steer_text);
    free(s->auth);
    free(s->pending);
    ya_files_free(s->pending_files);
    free(s);
}

static void on_agent_exit(ya_rpc *r, int64_t status, const char *tail, void *u) {
    ya_conv *t = u;
    if (!t) return;   /* shut down on purpose */
    acp_sess *s = sess(t);
    (*YA->c_drv(t)) = NULL;
    YA->config_keep(t);   /* G7: what was in effect, for its next session */
    YA->agent_gone(t);   /* G9 */
    bool was_busy = (*YA->c_status(t)) == YA_TH_RUNNING || (*YA->c_status(t)) == YA_TH_STARTING;
    free_sess(s);
    if (YA->quitting() || !was_busy) return;
    char code[24], *more = tail && *tail ? yb_printf("\n\n%s", tail) : NULL;
    yb_snprintf(code, sizeof code, "%lld", (long long)status);
    char *e = yb_t("core-agent-exited", code, more ? more : "");
    free(more);
    YA->ev_turn_ended(t, NULL, e);
    free(e);
}

static const ya_rpc_handlers RPC = { on_message, on_agent_exit };

static bool start(ya_conv *t) {
    const ya_agent *a = YA->agent_find((*YA->c_agent(t)));
    char *err = NULL;
    char **argv = a ? YA->agent_argv(a, &err) : NULL;
    if (!argv) { YA->ev_turn_ended(t, NULL, err ? err : YB_T("core-unknown-agent")); free(err); return false; }
    acp_sess *s = calloc(1, sizeof *s);
    s->t = t;
    (*YA->c_drv(t)) = s;
    const char *full = YA->agent_full_arg ? YA->agent_full_arg(a) : NULL;
    char *mode = full ? YA->want_get(t, "mode") : NULL;
    s->full_arg = full != NULL;
    if (mode && !strcmp(mode, ACP_FULL_MODE)) {
        int n = 0;
        while (argv[n]) n++;
        argv = realloc(argv, sizeof *argv * (size_t)(n + 2));
        if (!argv) abort();
        argv[n] = yb_strdup(full);
        argv[n + 1] = NULL;
        s->full = true;
    }
    free(mode);
    char **env = YA->agent_env(a, t, NULL, &err);   /* a profile's variables; NULL: one it uses is not set (err) */
    s->rpc = env ? ya_rpc_spawn(YA->loop, argv, YA->thread_cwd(t), env, &RPC, t, &err) : NULL;
    yb_env_free_list(env);
    YA->argv_free(argv);
    if (!s->rpc) {
        (*YA->c_drv(t)) = NULL;
        free_sess(s);
        YA->ev_turn_ended(t, NULL, err ? err : YB_T("core-agent-start-failed"));
        free(err);
        return false;
    }
    s->phase = PH_INIT;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *p = yyjson_mut_obj(d);
    yyjson_mut_obj_add_int(d, p, "protocolVersion", 1);
    yyjson_mut_val *caps = yyjson_mut_obj(d);
    yyjson_mut_val *fs = yyjson_mut_obj(d);
    yyjson_mut_obj_add_bool(d, fs, "readTextFile", false);
    yyjson_mut_obj_add_bool(d, fs, "writeTextFile", false);
    yyjson_mut_obj_add_val(d, caps, "fs", fs);
    yyjson_mut_obj_add_bool(d, caps, "terminal", false);
    yyjson_mut_obj_add_val(d, p, "clientCapabilities", caps);
    yyjson_mut_val *info = yyjson_mut_obj(d);
    yyjson_mut_obj_add_str(d, info, "name", YB_APP.id);
    yyjson_mut_obj_add_str(d, info, "version", "0.2.0");
    yyjson_mut_obj_add_val(d, p, "clientInfo", info);
    s->init_id = ya_rpc_request_by(s->rpc, "initialize", d, p, 30);   /* G5 */
    return true;
}

/* ---- the driver interface ---- */

static void drv_prompt(ya_conv *t, const char *text, const ya_files *files) {
    restart_now(t);   /* (a mode chosen while messages followed each other) */
    if ((*YA->c_drv(t)) && sess(t)->phase == PH_READY) { send_prompt(t, text, files); return; }
    if (!(*YA->c_drv(t)) && !start(t)) return;
    yb_replace(&sess(t)->pending, text);
    ya_files_free(sess(t)->pending_files);
    sess(t)->pending_files = ya_files_copy(files);
}

static void drv_answer(ya_conv *t, ya_item *it, const char *option) {
    acp_sess *s = sess(t);
    if (!s || !(*YA->i_token(it))) return;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *res = yyjson_mut_obj(d);
    yyjson_mut_val *out = yyjson_mut_obj(d);
    if (option) {
        yyjson_mut_obj_add_str(d, out, "outcome", "selected");
        yyjson_mut_obj_add_strcpy(d, out, "optionId", option);
    } else {
        yyjson_mut_obj_add_str(d, out, "outcome", "cancelled");
    }
    yyjson_mut_obj_add_val(d, res, "outcome", out);
    ya_rpc_respond(s->rpc, (*YA->i_token(it)), d, res);
}

static void drv_cancel(ya_conv *t) {
    acp_sess *s = sess(t);
    if (!s) return;
    if (s->pending) {   /* the session still opening, or its options being set: the message is not sent at all */
        free(s->pending);
        s->pending = NULL;
        ya_files_free(s->pending_files);
        s->pending_files = NULL;
        YA->ev_turn_ended(t, "cancelled", NULL);
        return;
    }
    if (!(*YA->c_session(t))) return;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *p = yyjson_mut_obj(d);
    yyjson_mut_obj_add_strcpy(d, p, "sessionId", (*YA->c_session(t)));
    ya_rpc_notify(s->rpc, "session/cancel", d, p);
}

static void drv_set_config(ya_conv *t, const char *cid, const char *value) {
    acp_sess *s = sess(t);
    if (!s || s->phase != PH_READY) { YA->want_put(t, cid, value); return; }   /* set once it reports its options */
    if (s->full_arg && !strcmp(cid, "mode")) {
        bool full = !strcmp(value, ACP_FULL_MODE);
        s->restart = full != s->full;
        if (s->restart) { YA->want_put(t, cid, value); restart_now(t); return; }   /* (kept until its next start takes it) */
        if (full) { YA->want_put(t, cid, value); return; }
    }
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *p = yyjson_mut_obj(d);
    yyjson_mut_obj_add_strcpy(d, p, "sessionId", (*YA->c_session(t)));
    yyjson_mut_obj_add_strcpy(d, p, "configId", cid);
    yyjson_mut_obj_add_strcpy(d, p, "value", value);
    int k = 0;
    while (k < ACP_CFG_INFLIGHT && s->cfg_req[k]) k++;
    if (k == ACP_CFG_INFLIGHT) { yyjson_mut_doc_free(d); YA->want_put(t, cid, value); return; }   /* full: set at the next report */
    s->cfg_req[k] = ya_rpc_request_by(s->rpc, "session/set_config_option", d, p, ACP_CFG_SECS);
    if (s->cfg_req[k]) s->ncfg++;
}

static void drv_shutdown(ya_conv *t) {
    acp_sess *s = sess(t);
    if (!s) return;
    (*YA->c_drv(t)) = NULL;
    ya_rpc_set_user(s->rpc, NULL);
    ya_rpc_kill(s->rpc);
    free_sess(s);
}

/* the mode chosen is another start's (ACP_FULL_MODE or away from it): the agent ended when it has no turn, its options shown
 * with that mode; the next message, or the one held for this session, starts it again on the same session */
static void restart_now(ya_conv *t) {
    acp_sess *s = sess(t);
    if (!s || !s->restart || s->reporting || s->phase != PH_READY || s->prompt_id || s->handover) return;
    char *mode = YA->want_get(t, "mode"), *was = (*YA->c_config_json(t)) ? yb_strdup((*YA->c_config_json(t))) : NULL;
    char *held = s->pending;
    ya_files *files = s->pending_files;
    s->pending = NULL;
    s->pending_files = NULL;
    drv_shutdown(t);
    YA->agent_gone(t);   /* (its background tasks went with it) */
    yyjson_doc *d = was && mode ? yyjson_read(was, strlen(was), 0) : NULL;
    if (d) {   /* what it will run with, shown until it says so itself */
        yyjson_mut_doc *m = yyjson_doc_mut_copy(d, NULL);
        yyjson_mut_val *o;
        size_t i, n;
        yyjson_mut_arr_foreach(yyjson_mut_doc_get_root(m), i, n, o) {
            const char *id = yyjson_mut_get_str(yyjson_mut_obj_get(o, "id"));
            if (!id || strcmp(id, "mode")) continue;
            yyjson_mut_obj_remove_key(o, "currentValue");
            yyjson_mut_obj_add_strcpy(m, o, "currentValue", mode);
        }
        char *c = yyjson_mut_write(m, 0, NULL);
        yyjson_mut_doc_free(m);
        yyjson_doc_free(d);
        YA->ev_config(t, c);
        free(c);
    }
    free(was);
    free(mode);
    if (held) drv_prompt(t, held, files);
    free(held);
    ya_files_free(files);
}

/* batch 15 AM5: a prompt into the running turn, for an agent that said it takes one (AM_STEER); none other: the core queues it */
static bool drv_steer(ya_conv *t, const char *text, const ya_files *files) {
    acp_sess *s = sess(t);
    if (!s || !s->can_steer || s->phase != PH_READY || !s->prompt_id || s->handover) return false;
    s->handover = prompt_request(t, text, files);
    yb_replace(&s->steer_text, text);
    return s->handover != 0;
}

bool ya_acp_can_steer(const ya_conv *t) {
    const acp_sess *s = t && (*YA->c_driver(t)) == &YA_DRIVER_ACP ? (*YA->c_drv(t)) : NULL;
    return s && s->can_steer;
}

/* ACP v1 has no stable way to rewind a conversation */
static bool drv_can_rollback(ya_conv *t) { return false; }
static int drv_rollback(ya_conv *t, int keep) { (void)t; (void)keep; return YA_ROLLBACK_FAILED; }

const ya_driver YA_DRIVER_ACP = {
    "acp", drv_prompt, drv_cancel, drv_answer, drv_set_config, drv_shutdown, drv_can_rollback, drv_rollback, drv_steer, NULL, NULL,
};

/* J12: whether this thread's ACP agent takes ycode's MCP service over HTTP (F6); not known before its session: yes */
bool ya_acp_takes_mcp(const ya_conv *t) {
    const acp_sess *s = t && (*YA->c_driver(t)) && !strcmp((*YA->c_driver(t))->id, "acp") ? (*YA->c_drv(t)) : NULL;
    return !s || s->phase < PH_SESSION || s->mcp_http;
}
