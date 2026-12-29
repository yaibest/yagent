/* Driver: Codex over `codex app-server`, JSON-RPC 2.0 as JSON lines without
 * the "jsonrpc" member. One app-server per thread, kept open across turns.
 * Field names follow the schema the installed codex generates
 * (`codex app-server generate-json-schema`), checked against 0.159.2.
 *
 *   initialize -> initialized -> thread/start | thread/resume -> model/list
 *   turn/start ... item/..., turn/plan/updated, thread/tokenUsage/updated ... turn/completed
 *   server requests: item/commandExecution/requestApproval, item/fileChange/requestApproval
 *   revert: thread/revert { beforeTurnId } */
#include "drv/driver.h"
#include "present/num.h"
#include "rpc/acp.h"
#include "tool/tooldetail.h"
#include "mcp/mcplib.h"   /* YA_MCP_CLI_* (J43) */
#include "os/env.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PH_INIT = 1, PH_THREAD, PH_READY };

#define CX_SUBS 16

typedef struct {
    ya_rpc *rpc;
    int phase;
    int64_t init_id, thread_req, turn_req, models_req, revert_req;
    int64_t own_req;          /* J44: mcpServerStatus/list asked before the thread opens (a role with only its own servers) */
    char *own_off;            /* the CLI's own servers turned off for this thread, \x1f between (a plugin's: its name, \x1e, the plugin's id) */
    char *pending;            /* prompt waiting for the thread, or for told */
    ya_files *pending_files;
    int64_t told_req;         /* thread/inject_items on its way: what its instructions are now that they were not (told) */
    char *told;
    char *turn_id;            /* the running turn */
    char *mode, *model;
    const ya_limits *lim;     /* what it may do at most (its sandbox read-only, never asking), NULL none: as it began */
    int mode_sent;            /* the preset (MODES) codex has: thread/start's, then the last turn/start's sandboxPolicy */
    char *effort, *tier;     /* chosen in ycode, NULL the model's default; tier "default" is standard speed */
    char *effort_now, *tier_now;   /* in effect when the thread opened (thread/start, resume): shown until one is chosen */
    struct { char *id, *what; } run[YA_BG_TASKS];   /* commands running: those left when the turn ends are background ones */
    int nrun;
    char *models_json;
    /* the sub-agents spawned (collabAgentToolCall spawnAgent): each a thread of its own on the same app-server,
     * its notifications carrying its threadId; they go to the row of the spawn that made it, not into the
     * conversation. At most CX_SUBS: one past it shows no steps */
    struct { char *thread, *row; bool done; int64_t child; } subs[CX_SUBS];   /* child: its own conversation (yc_sub_thread), 0 none */
    int nsubs;
    int64_t skills_req;
    char *skills_json;        /* skills/list's [{name, description, path, scope, enabled, pluginId}]: "/name" sends the skill */
    bool compact_manual;      /* the compaction on its way was asked for (/compact: thread/compact/start) */
    int used;                 /* the context as last said (thread/tokenUsage/updated): a compaction's before and after */
    ya_spent turn_spent;      /* J54: this turn's, its requests' "last" added up (each update is one request's) */
    int64_t steer_req;        /* turn/steer on its way, and its text: refused (the turn ended), the core queues it */
    char *steer_text;
    bool cancel_wanted;       /* a stop asked before the turn had its id: sent once it has */
    int64_t limit_resets;     /* the latest reset among the windows used up (account/rateLimits/updated), 0 none */
    int64_t limits_req;       /* F11: account/rateLimits/read, asked when the thread opens (the update only comes on a change) */
    struct { bool on; int mins, used, resets; } win[2];   /* primary, secondary as last known: a sparse update merged in */
    int64_t bg_list_req;      /* F5: thread/backgroundTerminals/list asked to stop bg_stop_item (its processId is in the list) */
    char *bg_stop_item;
    char bg_stopped[4][64];   /* the last items we stopped (a ring): their end is "you stopped it" */
    int nbg_stopped;
} cx_sess;

static cx_sess *sess(ya_conv *t) { return (*YA->c_drv(t)); }

/* F11: a RateLimitSnapshot (account/rateLimits/read's whole one, or an update's sparse one: only the windows it has
 * change) into the account's windows as msg.h's limits; none known (an API key, another provider): nothing said */
static void limits_take(ya_conv *t, yyjson_val *rl, bool sparse) {
    cx_sess *s = sess(t);
    if (!s || !yyjson_is_obj(rl)) return;
    static const char *const sides[] = { "primary", "secondary" };
    for (int k = 0; k < 2; k++) {
        yyjson_val *w = yyjson_obj_get(rl, sides[k]);
        if (!yyjson_is_obj(w)) { if (!sparse) s->win[k].on = false; continue; }
        s->win[k].on = true;
        s->win[k].mins = ya_jcount(yyjson_get_num(yyjson_obj_get(w, "windowDurationMins")));
        s->win[k].used = ya_jcount(yyjson_get_num(yyjson_obj_get(w, "usedPercent")));
        s->win[k].resets = ya_jcount(yyjson_get_num(yyjson_obj_get(w, "resetsAt")));
    }
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *arr = yyjson_mut_arr(d);
    s->limit_resets = 0;
    for (int k = 0; k < 2; k++) {
        if (!s->win[k].on) continue;
        int mins = s->win[k].mins, used = s->win[k].used, resets = s->win[k].resets;
        char name[24];
        if (mins == 10080) yb_snprintf(name, sizeof name, "week");
        else if (mins >= 1440 && mins % 1440 == 0) yb_snprintf(name, sizeof name, "%dd", mins / 1440);
        else if (mins >= 60) yb_snprintf(name, sizeof name, "%dh", mins / 60);
        else yb_snprintf(name, sizeof name, "%s", sides[k]);
        yyjson_mut_val *o = yyjson_mut_obj(d);
        yyjson_mut_obj_add_strcpy(d, o, "name", name);
        yyjson_mut_obj_add_int(d, o, "used", used > 100 ? 100 : used);
        yyjson_mut_obj_add_int(d, o, "resets", resets);
        yyjson_mut_arr_append(arr, o);
        if (used >= 100 && resets > s->limit_resets) s->limit_resets = resets;
    }
    yyjson_mut_doc_set_root(d, arr);
    char *json = yyjson_mut_arr_size(arr) ? yyjson_mut_write(d, 0, NULL) : NULL;
    yyjson_mut_doc_free(d);
    YA->ev_limits(t, json);
    free(json);
}

/* the modes are codex's own permission presets (its /permissions: Read Only, Default, Full Access; checked with 0.178),
 * each a sandbox and an approval policy together, as codex pairs them: never one of our own (the sandbox and approval
 * policy apart would make combinations codex does not offer: workspace-write with "never" blocks and never asks).
 * The value is the preset's sandbox mode; [3] its sandboxPolicy type for turn/start */
static const char *MODES[][4] = {
    { "read-only", YB_T("core-mode-read-only"), "on-request", "readOnly" },
    { "workspace-write", YB_T("core-mode-agent"), "on-request", "workspaceWrite" },
    { "danger-full-access", YB_T("core-mode-full-access"), "never", "dangerFullAccess" },
};
#define MODE_DEFAULT 1   /* codex's default preset */

/* a mode's preset; the values before 2026-12-17 (an approval policy alone, the sandbox workspace-write) kept in
 * threads, choices remembered and bots' limits: read as the preset they were nearest to ("never", "full auto",
 * as full access: what it was chosen for) */
static int mode_index(const char *v) {
    if (!v) return MODE_DEFAULT;
    for (int i = 0; i < (int)(sizeof MODES / sizeof MODES[0]); i++) if (!strcmp(v, MODES[i][0])) return i;
    if (!strcmp(v, "untrusted")) return 0;
    if (!strcmp(v, "never")) return 2;
    return MODE_DEFAULT;
}

static const char *approval_policy(cx_sess *s) { return s->lim ? "never" : MODES[mode_index(s->mode)][2]; }
static const char *sandbox_mode(cx_sess *s) { return MODES[mode_index(s->mode)][0]; }   /* (one with limits: its mode is read-only) */

/* the options as a session with these choices would report them (NULL: not chosen; the model's defaults then): a
 * session's, and the catalog's for a draft (catalog.c). malloc'd JSON */
char *ya_codex_options(const char *models_json, const char *mode, const char *model, const char *effort, const char *tier) {
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *arr = yyjson_mut_arr(d);
    yyjson_mut_val *mo = yyjson_mut_obj(d);
    yyjson_mut_obj_add_str(d, mo, "id", "mode");
    yyjson_mut_obj_add_str(d, mo, "name", YB_T("core-approvals"));
    yyjson_mut_obj_add_str(d, mo, "category", "mode");
    yyjson_mut_obj_add_str(d, mo, "type", "select");
    yyjson_mut_obj_add_str(d, mo, "currentValue", MODES[mode_index(mode)][0]);
    yyjson_mut_val *mopts = yyjson_mut_arr(d);
    for (size_t i = 0; i < sizeof MODES / sizeof MODES[0]; i++) {
        yyjson_mut_val *o = yyjson_mut_obj(d);
        yyjson_mut_obj_add_str(d, o, "value", MODES[i][0]);
        yyjson_mut_obj_add_str(d, o, "name", MODES[i][1]);
        yyjson_mut_arr_append(mopts, o);
    }
    yyjson_mut_obj_add_val(d, mo, "options", mopts);
    yyjson_mut_arr_append(arr, mo);
    yyjson_doc *md = models_json ? yyjson_read(models_json, strlen(models_json), 0) : NULL;
    yyjson_val *ml = yyjson_doc_get_root(md);
    if (yyjson_arr_size(ml)) {
        yyjson_mut_val *m = yyjson_mut_obj(d);
        yyjson_mut_obj_add_str(d, m, "id", "model");
        yyjson_mut_obj_add_str(d, m, "name", YB_T("core-model"));
        yyjson_mut_obj_add_str(d, m, "category", "model");
        yyjson_mut_obj_add_str(d, m, "type", "select");
        yyjson_mut_val *opts = yyjson_mut_arr(d);
        const char *current = model;
        size_t i, n;
        yyjson_val *x;
        yyjson_arr_foreach(ml, i, n, x) {
            const char *id = ya_jstr(x, "id") ? ya_jstr(x, "id") : ya_jstr(x, "model");
            if (!id) continue;
            if (!current && yyjson_get_bool(yyjson_obj_get(x, "isDefault"))) current = id;
            yyjson_mut_val *o = yyjson_mut_obj(d);
            yyjson_mut_obj_add_strcpy(d, o, "value", id);
            yyjson_mut_obj_add_strcpy(d, o, "name", ya_jstr(x, "displayName") ? ya_jstr(x, "displayName") : id);
            yyjson_mut_arr_append(opts, o);
        }
        yyjson_mut_obj_add_strcpy(d, m, "currentValue", current ? current : "");
        yyjson_mut_obj_add_val(d, m, "options", opts);
        yyjson_mut_arr_append(arr, m);
        /* the current model's thinking levels and speeds (model/list: supportedReasoningEfforts,
         * serviceTiers), each with its default; a model without them shows none */
        yyjson_val *cm = NULL;
        yyjson_arr_foreach(ml, i, n, x) {
            const char *id = ya_jstr(x, "id") ? ya_jstr(x, "id") : ya_jstr(x, "model");
            if (id && current && !strcmp(id, current)) { cm = x; break; }
        }
        yyjson_val *efforts = yyjson_obj_get(cm, "supportedReasoningEfforts"), *e;
        size_t k, kn;
        if (yyjson_arr_size(efforts)) {
            const char *now = effort ? effort : ya_jstr(cm, "defaultReasoningEffort");
            yyjson_mut_val *eo = yyjson_mut_obj(d), *el = yyjson_mut_arr(d);
            yyjson_mut_obj_add_str(d, eo, "id", "thought_level");
            yyjson_mut_obj_add_str(d, eo, "name", YB_T("core-thought-level"));
            yyjson_mut_obj_add_str(d, eo, "category", "thought_level");
            yyjson_mut_obj_add_str(d, eo, "type", "select");
            yyjson_mut_obj_add_strcpy(d, eo, "currentValue", now ? now : "");
            yyjson_arr_foreach(efforts, k, kn, e) {
                const char *lv = ya_jstr(e, "reasoningEffort");
                if (!lv) continue;
                const char *nm = ya_effort_name(lv);
                yyjson_mut_val *o = yyjson_mut_obj(d);
                yyjson_mut_obj_add_strcpy(d, o, "value", lv);
                yyjson_mut_obj_add_strcpy(d, o, "name", nm ? nm : lv);
                if (ya_jstr(e, "description")) yyjson_mut_obj_add_strcpy(d, o, "description", ya_jstr(e, "description"));
                yyjson_mut_arr_append(el, o);
            }
            yyjson_mut_obj_add_val(d, eo, "options", el);
            yyjson_mut_arr_append(arr, eo);
        }
        yyjson_val *tiers = yyjson_obj_get(cm, "serviceTiers");
        if (yyjson_arr_size(tiers)) {   /* standard, then the model's tiers ("Fast": its words, with what it costs) */
            const char *now = tier ? tier : ya_jstr(cm, "defaultServiceTier") ? ya_jstr(cm, "defaultServiceTier") : "default";
            yyjson_mut_val *so = yyjson_mut_obj(d), *sl = yyjson_mut_arr(d), *std = yyjson_mut_obj(d);
            yyjson_mut_obj_add_str(d, so, "id", "_speed");
            yyjson_mut_obj_add_str(d, so, "name", YB_T("core-speed"));
            yyjson_mut_obj_add_str(d, so, "category", "_speed");
            yyjson_mut_obj_add_str(d, so, "type", "select");
            yyjson_mut_obj_add_strcpy(d, so, "currentValue", now);
            yyjson_mut_obj_add_str(d, std, "value", "default");
            yyjson_mut_obj_add_str(d, std, "name", YB_T("core-speed-standard"));
            yyjson_mut_arr_append(sl, std);
            yyjson_arr_foreach(tiers, k, kn, e) {
                const char *id = ya_jstr(e, "id");
                if (!id || !strcmp(id, "default")) continue;
                yyjson_mut_val *o = yyjson_mut_obj(d);
                yyjson_mut_obj_add_strcpy(d, o, "value", id);
                yyjson_mut_obj_add_strcpy(d, o, "name", ya_jstr(e, "name") ? ya_jstr(e, "name") : id);
                if (ya_jstr(e, "description")) yyjson_mut_obj_add_strcpy(d, o, "description", ya_jstr(e, "description"));
                yyjson_mut_arr_append(sl, o);
            }
            yyjson_mut_obj_add_val(d, so, "options", sl);
            yyjson_mut_arr_append(arr, so);
        }
    }
    yyjson_doc_free(md);
    yyjson_mut_doc_set_root(d, arr);
    char *json = yyjson_mut_write(d, 0, NULL);
    yyjson_mut_doc_free(d);
    return json;
}

static void emit_config(ya_conv *t) {
    cx_sess *s = sess(t);
    char *json = ya_codex_options(s->models_json, s->mode, s->model, s->effort ? s->effort : s->effort_now, s->tier ? s->tier : s->tier_now);
    YA->ev_config(t, json);
    free(json);
}

/* ---- requests ---- */

/* images as localImage inputs; other files are named in the text */
/* "/name ..." at the start of text: name's length, 0 none */
static size_t slash_name(const char *text) {
    if (!text || text[0] != '/') return 0;
    return strcspn(text + 1, " \t\r\n");
}

/* the skill "/name" names (skills/list): its path, NULL none */
static const char *skill_path(cx_sess *s, const char *name, size_t n, char *out, size_t cap) {
    yyjson_doc *d = s->skills_json ? yyjson_read(s->skills_json, strlen(s->skills_json), 0) : NULL;
    size_t i, k;
    yyjson_val *x;
    const char *found = NULL;
    yyjson_arr_foreach(yyjson_doc_get_root(d), i, k, x) {
        const char *sn = ya_jstr(x, "name"), *path = ya_jstr(x, "path");
        if (sn && path && strlen(sn) == n && !strncmp(sn, name, n)) { yb_snprintf(out, cap, "%s", path); found = out; break; }
    }
    yyjson_doc_free(d);
    return found;
}

static void send_turn(ya_conv *t, const char *text, const ya_files *files) {
    cx_sess *s = sess(t);
    size_t sn = slash_name(text);
    if (sn == 7 && !strncmp(text + 1, "compact", 7)) {   /* its own request: a turn of its own that compacts the thread */
        yyjson_mut_doc *cd = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *cp = yyjson_mut_obj(cd);
        yyjson_mut_obj_add_strcpy(cd, cp, "threadId", (*YA->c_session(t)));
        s->compact_manual = true;
        s->turn_req = ya_rpc_request(s->rpc, "thread/compact/start", cd, cp);
        YA->ev_turn_started(t);
        return;
    }
    char path[1024];
    const char *skill = sn ? skill_path(s, text + 1, sn, path, sizeof path) : NULL;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *p = yyjson_mut_obj(d);
    yyjson_mut_obj_add_strcpy(d, p, "threadId", (*YA->c_session(t)));
    yyjson_mut_val *input = yyjson_mut_arr(d);
    if (skill) {   /* "/skill what to do": the skill as its own input, the rest as the text */
        yyjson_mut_val *sk = yyjson_mut_obj(d);
        yyjson_mut_obj_add_str(d, sk, "type", "skill");
        yyjson_mut_obj_add_strncpy(d, sk, "name", text + 1, sn);
        yyjson_mut_obj_add_strcpy(d, sk, "path", skill);
        yyjson_mut_arr_append(input, sk);
        text += 1 + sn;
        while (*text == ' ') text++;
        if (!*text) text = "Use the skill.";
    }
    yb_buf body = { 0 };
    yb_buf_puts(&body, text);
    for (int i = 0; files && i < files->n; i++) {
        if (!yb_image_mime(files->paths[i])) { yb_buf_puts(&body, "\nAttached file: "); yb_buf_puts(&body, files->paths[i]); continue; }
        const char *label = ya_files_label(files, i);
        if (label) {   /* its name in the text, just before it */
            yyjson_mut_val *lb = yyjson_mut_obj(d);
            yyjson_mut_obj_add_str(d, lb, "type", "text");
            yyjson_mut_obj_add_strcpy(d, lb, "text", label);
            yyjson_mut_arr_append(input, lb);
        }
        yyjson_mut_val *img = yyjson_mut_obj(d);
        yyjson_mut_obj_add_str(d, img, "type", "localImage");
        yyjson_mut_obj_add_strcpy(d, img, "path", files->paths[i]);
        yyjson_mut_arr_append(input, img);
    }
    yyjson_mut_val *blk = yyjson_mut_obj(d);
    yyjson_mut_obj_add_str(d, blk, "type", "text");
    yyjson_mut_obj_add_strcpy(d, blk, "text", body.p);
    if (files && files->labels) yyjson_mut_arr_append(input, blk);   /* named pictures first, then the text that names them */
    else yyjson_mut_arr_insert(input, blk, 0);
    yb_buf_free(&body);
    yyjson_mut_obj_add_val(d, p, "input", input);
    yyjson_mut_obj_add_str(d, p, "approvalPolicy", approval_policy(s));
    /* a mode chosen since the thread opened: its sandbox too (only then: the one the thread opened with keeps what
     * the user's config.toml adds to it, sandbox_workspace_write's network_access, writable_roots) */
    int mi = mode_index(s->mode);
    if (mi != s->mode_sent) {
        yyjson_mut_val *sp = yyjson_mut_obj(d);
        yyjson_mut_obj_add_str(d, sp, "type", MODES[mi][3]);
        yyjson_mut_obj_add_val(d, p, "sandboxPolicy", sp);
        s->mode_sent = mi;
    }
    if (s->model) yyjson_mut_obj_add_strcpy(d, p, "model", s->model);
    if (s->effort) yyjson_mut_obj_add_strcpy(d, p, "effort", s->effort);   /* this turn and the next ones */
    if (s->tier) yyjson_mut_obj_add_strcpy(d, p, "serviceTier", s->tier);
    s->turn_req = ya_rpc_request_by(s->rpc, "turn/start", d, p, 30);   /* G5: its answer, not the turn */
    YA->ev_turn_started(t);
}

static void send_pending(ya_conv *t) {   /* the message that waited: its turn */
    cx_sess *s = sess(t);
    char *text = s->pending;
    ya_files *files = s->pending_files;
    s->pending = NULL;
    s->pending_files = NULL;
    send_turn(t, text, files);
    free(text);
    ya_files_free(files);
}

/* What its instructions are now that they were not when the thread began goes into it as those did, as the developer's words. In a message of
 * the user's they do not outrank the old ones: asked again what it had answered by those, gpt-6-luna did so once more in 20 conversations of
 * 20, and by the new ones in 6 of 6 told like this (0.178, low effort, 2026-12-27; in brackets and with who says it, "[From ...: ]": in 1 of
 * 10). true: the turn waits for the answer */
static bool tell_first(ya_conv *t) {
    cx_sess *s = sess(t);
    char *told = YA->instructed ? YA->instructed(t) : NULL;
    if (!told) return false;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *p = yyjson_mut_obj(d);
    yyjson_mut_obj_add_strcpy(d, p, "threadId", (*YA->c_session(t)));
    yyjson_mut_val *item = yyjson_mut_arr_add_obj(d, yyjson_mut_obj_add_arr(d, p, "items"));
    yyjson_mut_obj_add_str(d, item, "type", "message");
    yyjson_mut_obj_add_str(d, item, "role", "developer");
    yyjson_mut_val *part = yyjson_mut_arr_add_obj(d, yyjson_mut_obj_add_arr(d, item, "content"));
    yyjson_mut_obj_add_str(d, part, "type", "input_text");
    yyjson_mut_obj_add_strcpy(d, part, "text", told);
    free(s->told);
    s->told = told;
    s->told_req = ya_rpc_request_by(s->rpc, "thread/inject_items", d, p, 30);
    return true;
}

static void send_revert(ya_conv *t, const char *before_turn) {
    cx_sess *s = sess(t);
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *p = yyjson_mut_obj(d);
    yyjson_mut_obj_add_strcpy(d, p, "threadId", (*YA->c_session(t)));
    yyjson_mut_obj_add_strcpy(d, p, "beforeTurnId", before_turn);
    s->revert_req = ya_rpc_request_by(s->rpc, "thread/revert", d, p, 30);   /* never answered: the agent is ended, and the core goes back in a new session (yc_agent_gone) */
}

static yyjson_mut_val *obj_in(yyjson_mut_doc *d, yyjson_mut_val *in, const char *key, size_t n) {   /* in's object of that name, made if there is none */
    yyjson_mut_val *o = yyjson_mut_obj_getn(in, key, n);
    if (yyjson_mut_is_obj(o)) return o;
    o = yyjson_mut_obj(d);
    yyjson_mut_obj_put(in, yyjson_mut_strncpy(d, key, n), o);
    return o;
}
#define APPS_SERVER "codex_apps"   /* the connectors' (ChatGPT's apps): the feature "apps" has it, no config names it */

/* own_off (J44, J43) as the thread's config. Each kind is turned off where it comes from: one that is not in config.toml's
 * mcp_servers named there is a server without a transport, and the thread does not start (0.178) */
static void own_servers_off(yyjson_mut_doc *d, yyjson_mut_val *cfg, const char *off) {
    for (const char *q = off; *q;) {
        size_t k = strcspn(q, "\x1f"), name = strcspn(q, "\x1e\x1f");
        if (name < k) {
            yyjson_mut_val *plugin = obj_in(d, obj_in(d, cfg, "plugins", 7), q + name + 1, k - name - 1);
            yyjson_mut_obj_put(obj_in(d, obj_in(d, plugin, "mcp_servers", 11), q, name), yyjson_mut_str(d, "enabled"), yyjson_mut_false(d));
        } else if (name == sizeof APPS_SERVER - 1 && !memcmp(q, APPS_SERVER, name)) yyjson_mut_obj_put(obj_in(d, cfg, "features", 8), yyjson_mut_str(d, "apps"), yyjson_mut_false(d));
        else yyjson_mut_obj_put(obj_in(d, obj_in(d, cfg, "mcp_servers", 11), q, name), yyjson_mut_str(d, "enabled"), yyjson_mut_false(d));
        q += k;
        if (*q) q++;
    }
}

static void open_thread(ya_conv *t) {
    cx_sess *s = sess(t);
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *p = yyjson_mut_obj(d);
    yyjson_mut_obj_add_strcpy(d, p, "cwd", YA->thread_cwd(t));
    yyjson_mut_obj_add_str(d, p, "sandbox", sandbox_mode(s));
    yyjson_mut_obj_add_str(d, p, "approvalPolicy", approval_policy(s));
    s->mode_sent = mode_index(s->mode);
    if ((*YA->c_session(t))) yyjson_mut_obj_add_strcpy(d, p, "threadId", (*YA->c_session(t)));
    /* the model chosen (a draft's, a provider's): the thread opens on it, else on the user's codex default, which a
     * provider's API may not have (the answer's model would then be taken for the one to use) */
    if (s->model) yyjson_mut_obj_add_strcpy(d, p, "model", s->model);
    if (s->lim) yyjson_mut_obj_add_bool(d, p, "ephemeral", true);   /* no session file (checked with 0.172's app-server) */
    char *bg = s->lim ? NULL : YA->session_instructions(t);   /* batch 8 J2: a role's background (a bot's memory with it). On a resume it holds from the next compaction on (driver.h, instructs) */
    if (bg) yyjson_mut_obj_add_strcpy(d, p, "developerInstructions", bg);
    free(bg);
    /* batch 8: the thread's own config (checked with 0.172: this thread only, config.toml untouched): ycode's MCP library
     * (J41, its role's whitelist), the skills off (J32, J33); a role's own skills folder as an extra root (one
     * app-server a session: only this one's) */
    yyjson_mut_val *cfg = yyjson_mut_obj(d);
    char *extra_root = NULL;
    bool any = !s->lim && YA->mcp_lib_codex(t, d, cfg);
    any = (!s->lim && YA->skills_codex(t, d, cfg, &extra_root)) || any;
    if (s->lim) {   /* no AGENTS.md; the web only where it is to look there ("live": the pages as they are now) */
        yyjson_mut_obj_add_int(d, cfg, "project_doc_max_bytes", 0);
        yyjson_mut_obj_add_str(d, cfg, "web_search", s->lim->web ? "live" : "disabled");
        any = true;
    }
    if (s->own_off && *s->own_off) { own_servers_off(d, cfg, s->own_off); any = true; }   /* J44, J43: the CLI's own servers this thread is not to have */
    if (any) yyjson_mut_obj_add_val(d, p, "config", cfg);
    if (extra_root) {
        yyjson_mut_doc *rd = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *rp = yyjson_mut_obj(rd), *roots = yyjson_mut_arr(rd);
        yyjson_mut_arr_add_strcpy(rd, roots, extra_root);
        yyjson_mut_obj_add_val(rd, rp, "extraRoots", roots);
        ya_rpc_request(s->rpc, "skills/extraRoots/set", rd, rp);   /* (before thread/start: the app-server takes them in order) */
        free(extra_root);
    }
    s->phase = PH_THREAD;
    s->thread_req = ya_rpc_request_by(s->rpc, (*YA->c_session(t)) ? "thread/resume" : "thread/start", d, p, 60);   /* G5 */
}

/* ---- items ---- */

static int item_status(const char *st) {
    if (!st) return -1;
    if (!strcmp(st, "inProgress")) return YA_TS_RUNNING;
    if (!strcmp(st, "completed")) return YA_TS_DONE;
    if (!strcmp(st, "failed")) return YA_TS_FAILED;
    if (!strcmp(st, "declined")) return YA_TS_SKIPPED;
    return -1;
}

/* "/bin/zsh -lc 'git status'" -> "git status": codex wraps every command in a login shell */
static char *display_command(const char *cmd) {
    if (!cmd) return yb_strdup("");
    const char *shells[] = { "/bin/zsh -lc ", "/bin/bash -lc ", "bash -lc ", "zsh -lc ", "/bin/sh -c ", NULL };
    for (int i = 0; shells[i]; i++) {
        size_t n = strlen(shells[i]);
        if (strncmp(cmd, shells[i], n)) continue;
        const char *rest = cmd + n;
        size_t len = strlen(rest);
        if (len >= 2 && (rest[0] == '\'' || rest[0] == '"') && rest[len - 1] == rest[0] && !memchr(rest + 1, rest[0], len - 2))
            return yb_strndup(rest + 1, len - 2);
        return yb_strdup(rest);
    }
    return yb_strdup(cmd);
}

static char *rel_path(ya_conv *t, const char *path) {
    char buf[4096];
    const char *r = path ? yb_path_under(YA->thread_cwd(t), path, buf, sizeof buf) : NULL;   /* (either separator: Windows) */
    return r ? yb_strdup(r) : yb_path_fwd_dup(path ? path : "");
}

/* What a shell command does, from codex's commandActions (a best-effort parse of it): when every part
 * of it reads files, lists a folder or searches, the tool is that ("Read: a.c, b.c", "List: src",
 * "Search: TODO"), shown with its icon and tense (views/chat.c); otherwise NULL: it stays a command.
 * The kind is ACP's, "list" ycode's own beside them. */
static char *command_action(ya_conv *t, yyjson_val *actions, const char **kind) {
    size_t i, n;
    yyjson_val *a;
    const char *type = NULL;
    yyjson_arr_foreach(actions, i, n, a) {
        const char *ty = ya_jstr(a, "type");
        if (!ty || (strcmp(ty, "read") && strcmp(ty, "listFiles") && strcmp(ty, "search"))) return NULL;
        if (type && strcmp(type, ty)) return NULL;   /* mixed: a command */
        type = ty;
    }
    if (!type) return NULL;
    yb_buf b = { 0 };
    bool read = !strcmp(type, "read"), list = !strcmp(type, "listFiles");
    yb_buf_puts(&b, read ? "Read: " : list ? "List: " : "Search: ");
    int parts = 0;
    yyjson_arr_foreach(actions, i, n, a) {
        char *shown = NULL;
        if (read) shown = yb_strdup(ya_jstr(a, "name") ? ya_jstr(a, "name") : "");
        else if (list) shown = rel_path(t, ya_jstr(a, "path") ? ya_jstr(a, "path") : ".");
        else shown = yb_strdup(ya_jstr(a, "query") ? ya_jstr(a, "query") : ya_jstr(a, "command") ? ya_jstr(a, "command") : "");
        if (shown && *shown && b.len < 400) {   /* a long pipeline: its first parts */
            if (parts++) yb_buf_puts(&b, ", ");
            yb_buf_puts(&b, shown);
        }
        free(shown);
    }
    *kind = read ? "read" : list ? "list" : "search";
    return yb_buf_take(&b);
}

/* the commands still running once the turn is over: the thread's background tasks */
static void report_background(ya_conv *t) {
    cx_sess *s = sess(t);
    if (s->turn_id) {   /* in a turn its own commands are its tool rows: the ones listed before, less those that ended */
        yb_buf b = { 0 };
        for (const char *line = (*YA->c_bg(t)); line && *line;) {
            const char *end = strchr(line, '\n');
            size_t n = end ? (size_t)(end - line + 1) : strlen(line), idn = strcspn(line, "\t\n");
            bool runs = false;
            for (int i = 0; i < s->nrun && !runs; i++) runs = strlen(s->run[i].id) == idn && !strncmp(s->run[i].id, line, idn);
            if (runs) yb_buf_append(&b, line, n);
            line += n;
        }
        YA->ev_background(t, b.p);
        yb_buf_free(&b);
        return;
    }
    yb_buf b = { 0 };
    for (int i = 0; i < s->nrun; i++) {
        char line[YA_BG_WHAT + 96];
        yb_snprintf(line, sizeof line, "%.40s\tshell\t%.*s\ts\t\n", s->run[i].id, s->run[i].what ? (int)yb_utf8_cut(s->run[i].what, strlen(s->run[i].what), YA_BG_WHAT) : 0, s->run[i].what ? s->run[i].what : "");   /* s: stoppable */
        yb_buf_puts(&b, line);
    }
    YA->ev_background(t, b.p);
    yb_buf_free(&b);
}

static void track_command(ya_conv *t, const char *id, const char *what, int status) {
    cx_sess *s = sess(t);
    bool running = status == YA_TS_RUNNING;
    int k = 0;
    while (k < s->nrun && strcmp(s->run[k].id, id)) k++;
    if (running && k == s->nrun && s->nrun < YA_BG_TASKS) {
        s->run[s->nrun].id = yb_strdup(id);
        s->run[s->nrun].what = yb_strndup(what ? what : "", what ? strcspn(what, "\n") : 0);
        s->nrun++;
    } else if (!running && k < s->nrun) {
        bool ours = false;   /* how it ended (one listed in the background: the core knows it; else nothing) */
        for (int i = 0; i < 4 && i < s->nbg_stopped; i++) ours |= !strcmp(s->bg_stopped[i], id);
        YA->ev_bg_ended(t, id, ours ? YA_BG_END_STOPPED : status == YA_TS_FAILED ? YA_BG_END_FAILED : YA_BG_END_DONE);
        free(s->run[k].id); free(s->run[k].what);
        s->run[k] = s->run[--s->nrun];
    } else return;
    report_background(t);
}

static int sub_of(cx_sess *s, const char *thread) {
    for (int i = 0; thread && i < s->nsubs; i++) if (!strcmp(s->subs[i].thread, thread)) return i;
    return -1;
}

/* a spawn's new agents (receiverThreadIds), their notifications to its row */
static void add_subs(cx_sess *s, yyjson_val *receivers, const char *row) {
    size_t i, n;
    yyjson_val *r;
    yyjson_arr_foreach(receivers, i, n, r) {
        const char *th = yyjson_get_str(r);
        if (!th || !row || sub_of(s, th) >= 0) continue;
        int k = s->nsubs;
        for (int j = 0; k == CX_SUBS && j < s->nsubs; j++) if (s->subs[j].done) k = j;   /* full: one that ended makes room */
        if (k == CX_SUBS) return;
        if (k == s->nsubs) s->nsubs++;
        else { free(s->subs[k].thread); free(s->subs[k].row); }
        s->subs[k].thread = yb_strdup(th);
        s->subs[k].row = yb_strdup(row);
        s->subs[k].done = false;
        s->subs[k].child = 0;
    }
}

static bool subs_running(cx_sess *s, const char *row) {
    for (int i = 0; i < s->nsubs; i++) if (!s->subs[i].done && !strcmp(s->subs[i].row, row)) return true;
    return false;
}

/* a tool call of a sub-agent as one step under its row ("Read: a.c", "$ make"), NULL when it is not one */
static char *step_line(ya_conv *t, yyjson_val *item) {
    const char *type = ya_jstr(item, "type");
    if (!type) return NULL;
    if (!strcmp(type, "commandExecution")) {
        const char *kind = "execute";
        char *title = command_action(t, yyjson_obj_get(item, "commandActions"), &kind);
        if (title) return title;
        char *shown = display_command(ya_jstr(item, "command"));
        title = yb_printf("$ %s", shown);
        free(shown);
        return title;
    }
    if (!strcmp(type, "fileChange")) {
        yyjson_val *c = yyjson_arr_get_first(yyjson_obj_get(item, "changes"));
        char *p = rel_path(t, ya_jstr(c, "path") ? ya_jstr(c, "path") : "");
        char *line = yb_printf("Edit: %s", p);
        free(p);
        return line;
    }
    if (!strcmp(type, "mcpToolCall")) return yb_printf("%s: %s", ya_jstr(item, "server") ? ya_jstr(item, "server") : "mcp", ya_jstr(item, "tool") ? ya_jstr(item, "tool") : "");
    if (!strcmp(type, "webSearch")) return yb_printf("Search: %s", ya_jstr(item, "query") ? ya_jstr(item, "query") : "");
    return NULL;
}

/* A sub-agent's notification: its tool calls are steps of its row, its last message the row's report, its
 * turn's end the row's; its text as it streams, its plan, usage and the rest are not the conversation's. */
static void on_item(ya_conv *t, yyjson_val *item, bool done);
static void drv_cancel(ya_conv *t);

static void on_sub(ya_conv *t, const char *thread, const char *method, yyjson_val *p) {
    cx_sess *s = sess(t);
    int k = sub_of(s, thread);
    if (k < 0) return;
    const char *row = s->subs[k].row;
    ya_conv *x = s->subs[k].child ? YA->thread_get(s->subs[k].child) : NULL;   /* its own conversation, all of it */
    if (x && !strcmp(method, "item/agentMessage/delta") && ya_jstr(p, "delta"))
        YA->ev_text(x, false, ya_jstr(p, "itemId"), ya_jstr(p, "delta"), strlen(ya_jstr(p, "delta")));
    else if (x && (!strcmp(method, "item/reasoning/summaryTextDelta") || !strcmp(method, "item/reasoning/textDelta")) && ya_jstr(p, "delta"))
        YA->ev_text(x, true, ya_jstr(p, "itemId"), ya_jstr(p, "delta"), strlen(ya_jstr(p, "delta")));
    else if (x && !strcmp(method, "item/started")) on_item(x, yyjson_obj_get(p, "item"), false);
    if (!strcmp(method, "item/completed")) {
        yyjson_val *item = yyjson_obj_get(p, "item");
        if (x) on_item(x, item, true);
        const char *type = ya_jstr(item, "type");
        if (type && !strcmp(type, "agentMessage") && ya_jstr(item, "text")) YA->ev_tool(t, row, NULL, NULL, -1, NULL, ya_jstr(item, "text"));
        else if (type && !strcmp(type, "collabAgentToolCall")) {   /* a sub-agent of its own: on the same row */
            char *r = yb_strdup(row);
            add_subs(s, yyjson_obj_get(item, "receiverThreadIds"), r);
            free(r);
        } else {
            char *line = step_line(t, item);
            YA->ev_tool_note(t, row, line);
            free(line);
        }
    } else if (!strcmp(method, "thread/tokenUsage/updated")) {   /* its whole count so far */
        yyjson_val *total = yyjson_obj_get(yyjson_obj_get(p, "tokenUsage"), "total");
        YA->ev_tool_tokens(t, row, ya_jcount(yyjson_get_num(yyjson_obj_get(total, "totalTokens"))));
    } else if (!strcmp(method, "turn/completed")) {
        s->subs[k].done = true;
        const char *st = ya_jstr(yyjson_obj_get(p, "turn"), "status");
        YA->sub_thread_end(x, st && !strcmp(st, "failed"));
        if (!subs_running(s, row)) YA->ev_tool(t, row, NULL, NULL, st && !strcmp(st, "failed") ? YA_TS_FAILED : YA_TS_DONE, NULL, NULL);
    }
}

/* reported as a tool call, at start and at completion */
static void on_item(ya_conv *t, yyjson_val *item, bool done) {
    const char *type = ya_jstr(item, "type");
    const char *id = ya_jstr(item, "id");
    if (!type || !id) return;
    int st = item_status(ya_jstr(item, "status"));
    if (st < 0) st = done ? YA_TS_DONE : YA_TS_RUNNING;
    if (!strcmp(type, "commandExecution")) {
        const char *kind = "execute";
        char *title = command_action(t, yyjson_obj_get(item, "commandActions"), &kind);
        if (!title) {
            char *shown = display_command(ya_jstr(item, "command"));
            title = yb_printf("$ %s", shown);
            free(shown);
        }
        const char *out = ya_jstr(item, "aggregatedOutput");
        char *input = ya_jwrite(item);
        YA->ev_tool(t, id, title, kind, st, done ? NULL : input, out);
        char *det = ya_detail_codex(item, YA->thread_cwd(t));
        YA->ev_tool_detail(t, id, det);
        free(det);
        if ((*YA->c_drv(t)) && st == YA_TS_RUNNING && ya_jstr(item, "command")) {   /* its command whole (no shell around it), for the background's row (RK_BGCMD) */
            char *whole = display_command(ya_jstr(item, "command"));
            YA->ev_bg_command(t, id, whole);
            free(whole);
        }
        if ((*YA->c_drv(t))) track_command(t, id, title, st);   /* a sub-agent's conversation (no session): not the thread's background */
        free(title);
        free(input);
    } else if (!strcmp(type, "fileChange")) {
        yb_buf names = { 0 }, diffs = { 0 };
        size_t i, n;
        yyjson_val *c;
        yyjson_arr_foreach(yyjson_obj_get(item, "changes"), i, n, c) {
            char *p = rel_path(t, ya_jstr(c, "path"));
            if (names.len) yb_buf_puts(&names, ", ");
            yb_buf_puts(&names, p);
            free(p);
            if (ya_jstr(c, "diff")) { if (diffs.len) yb_buf_puts(&diffs, "\n"); yb_buf_puts(&diffs, ya_jstr(c, "diff")); }
        }
        char *title = yb_printf("Edit: %s", names.p ? names.p : "files");
        YA->ev_tool(t, id, title, "edit", st, NULL, diffs.p);
        char *det = ya_detail_codex(item, YA->thread_cwd(t));
        YA->ev_tool_detail(t, id, det);
        free(det);
        free(title);
        yb_buf_free(&names);
        yb_buf_free(&diffs);
    } else if (!strcmp(type, "mcpToolCall")) {
        char *title = yb_printf("%s: %s", ya_jstr(item, "server") ? ya_jstr(item, "server") : "mcp", ya_jstr(item, "tool") ? ya_jstr(item, "tool") : "");
        char *args = ya_jwrite(yyjson_obj_get(item, "arguments"));
        yyjson_val *result = yyjson_obj_get(item, "result"), *error = yyjson_obj_get(item, "error");
        const char *emsg = ya_jstr(error, "message");   /* a failed call: what failed, not "null" */
        char *res = result && !yyjson_is_null(result) ? ya_mcp_result_text(result) : emsg ? yb_strdup(emsg) : error && !yyjson_is_null(error) ? ya_jwrite(error) : NULL;
        YA->ev_tool(t, id, title, "other", st, args, done ? res : NULL);
        free(title); free(args); free(res);
    } else if (!strcmp(type, "collabAgentToolCall")) {   /* a sub-agent: its spawning is a row (its prompt); the waits and
                                                             * messages to it are not rows of their own */
        const char *tool = ya_jstr(item, "tool"), *prompt = ya_jstr(item, "prompt");
        if (tool && !strcmp(tool, "spawnAgent")) {
            char *title = yb_printf("Agent: %.*s", prompt ? (int)strcspn(prompt, "\n") : 0, prompt ? prompt : "");
            if ((*YA->c_drv(t))) add_subs(sess(t), yyjson_obj_get(item, "receiverThreadIds"), id);
            if ((*YA->c_drv(t)) && st == YA_TS_DONE && subs_running(sess(t), id)) st = YA_TS_RUNNING;   /* spawned: it goes on until its own turn ends */
            YA->ev_tool(t, id, title, "agent", st, NULL, NULL);
            cx_sess *s = (*YA->c_drv(t)) ? sess(t) : NULL;
            for (int k = 0; s && k < s->nsubs; k++)   /* each new one's own conversation, under this row */
                if (!s->subs[k].child && !strcmp(s->subs[k].row, id) && !s->subs[k].done) {
                    ya_conv *x = YA->sub_thread(t, id, title + 7, prompt);   /* past "Agent: " */
                    s->subs[k].child = x ? (*YA->c_id(x)) : 0;
                    break;
                }
            free(title);
        }
    } else if (!strcmp(type, "subAgentActivity") && (*YA->c_drv(t))) {   /* codex 0.16x: a sub-agent started, worked, ended (no spawnAgent item) */
        const char *kind = ya_jstr(item, "kind"), *sub = ya_jstr(item, "agentThreadId"), *path = ya_jstr(item, "agentPath");
        cx_sess *s = sess(t);
        int k = sub_of(s, sub);
        if (kind && !strcmp(kind, "started") && sub && k < 0) {   /* its row and its own conversation; named by its path ("/root/ls_ok": "ls ok") */
            const char *slash = path ? strrchr(path, '/') : NULL;
            char *name = yb_strdup(slash && slash[1] ? slash + 1 : path ? path : "sub-agent");
            for (char *c = name; *c; c++) if (*c == '_' || *c == '-') *c = ' ';
            char *title = yb_printf("Agent: %s", name);
            YA->ev_tool(t, id, title, "agent", YA_TS_RUNNING, NULL, NULL);
            yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);   /* add_subs takes the receivers as an array */
            yyjson_mut_val *arr = yyjson_mut_arr(d);
            yyjson_mut_arr_add_strcpy(d, arr, sub);
            yyjson_mut_doc_set_root(d, arr);
            yyjson_doc *rd = yyjson_mut_doc_imut_copy(d, NULL);
            add_subs(s, yyjson_doc_get_root(rd), id);
            yyjson_doc_free(rd);
            yyjson_mut_doc_free(d);
            k = sub_of(s, sub);
            ya_conv *x = k >= 0 ? YA->sub_thread(t, id, name, NULL) : NULL;
            if (x) s->subs[k].child = (*YA->c_id(x));
            free(title);
            free(name);
        } else if (kind && (!strcmp(kind, "completed") || !strcmp(kind, "interrupted")) && k >= 0 && done) {   /* its end, if its turn's did not say */
            bool failed = !strcmp(kind, "interrupted");
            s->subs[k].done = true;
            YA->sub_thread_end(s->subs[k].child ? YA->thread_get(s->subs[k].child) : NULL, failed);
            if (!subs_running(s, s->subs[k].row)) YA->ev_tool(t, s->subs[k].row, NULL, NULL, failed ? YA_TS_FAILED : YA_TS_DONE, NULL, NULL);
        }
    } else if (!strcmp(type, "contextCompaction") && (*YA->c_drv(t))) {   /* the context made smaller: before and after from the usage reports */
        cx_sess *s = sess(t);
        if (!done) YA->ev_compact(t, 0, s->compact_manual ? "manual" : "auto", s->used, 0);
        else YA->ev_compact(t, st == YA_TS_FAILED ? 2 : 1, NULL, 0, s->used);
    } else if (!strcmp(type, "webSearch")) {
        char *title = yb_printf("Search: %s", ya_jstr(item, "query") ? ya_jstr(item, "query") : "");
        YA->ev_tool(t, id, title, "fetch", done ? YA_TS_DONE : YA_TS_RUNNING, NULL, NULL);
        free(title);
        char *det = ya_detail_codex(item, YA->thread_cwd(t));
        YA->ev_tool_detail(t, id, det);
        free(det);
    } else if (!strcmp(type, "agentMessage") && done) {
        /* when no deltas came for this message, take its whole text */
        bool seen = false;
        for (int i = 0; i < YA->c_nitems(t) && !seen; i++) seen = (*YA->i_msg_id(YA->c_item(t, i))) && !strcmp((*YA->i_msg_id(YA->c_item(t, i))), id);
        const char *text = ya_jstr(item, "text");
        if (!seen && text) YA->ev_text(t, false, id, text, strlen(text));
    }
}

static void on_notification(ya_conv *t, const char *method, yyjson_val *p) {
    cx_sess *s = sess(t);
    const char *thread = ya_jstr(p, "threadId");
    if (thread && (*YA->c_session(t)) && strcmp(thread, (*YA->c_session(t)))) { on_sub(t, thread, method, p); return; }   /* another agent's: not this conversation's */
    if (!strcmp(method, "item/agentMessage/delta")) {
        const char *x = ya_jstr(p, "delta");
        if (x) YA->ev_text(t, false, ya_jstr(p, "itemId"), x, strlen(x));
    } else if (!strcmp(method, "item/commandExecution/outputDelta")) {   /* a command's output as it prints (its whole one at its end) */
        const char *x = ya_jstr(p, "delta");
        if (x) YA->ev_tool_output(t, ya_jstr(p, "itemId"), x, strlen(x));
    } else if (!strcmp(method, "mcpServer/startupStatus/updated")) {   /* J42: starting, ready, failed (checked with 0.172) */
        YA->ev_mcp_status(t, ya_jstr(p, "name"), ya_jstr(p, "status"), ya_jstr(p, "error"));
    } else if (!strcmp(method, "item/reasoning/summaryTextDelta") || !strcmp(method, "item/reasoning/textDelta")) {
        const char *x = ya_jstr(p, "delta");
        if (x) YA->ev_text(t, true, ya_jstr(p, "itemId"), x, strlen(x));
    } else if (!strcmp(method, "item/started")) {
        on_item(t, yyjson_obj_get(p, "item"), false);
    } else if (!strcmp(method, "item/completed")) {
        on_item(t, yyjson_obj_get(p, "item"), true);
    } else if (!strcmp(method, "turn/started")) {
        const char *tid = ya_jstr(yyjson_obj_get(p, "turn"), "id");
        YA->ev_turn_unasked(t);   /* G11: none of ours running: one the app-server began itself (nothing when ours runs) */
        if (tid) { yb_replace(&s->turn_id, tid); YA->ev_resume_point(t, tid); }
        if (s->turn_id && s->cancel_wanted) drv_cancel(t);
    } else if (!strcmp(method, "turn/plan/updated")) {
        /* to the ACP plan shape */
        yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *arr = yyjson_mut_arr(d);
        size_t i, n;
        yyjson_val *x;
        yyjson_arr_foreach(yyjson_obj_get(p, "plan"), i, n, x) {
            const char *st = ya_jstr(x, "status");
            yyjson_mut_val *o = yyjson_mut_obj(d);
            yyjson_mut_obj_add_strcpy(d, o, "content", ya_jstr(x, "step") ? ya_jstr(x, "step") : "");
            yyjson_mut_obj_add_str(d, o, "status", !st ? "pending" : !strcmp(st, "completed") ? "completed" : !strcmp(st, "inProgress") ? "in_progress" : "pending");
            yyjson_mut_arr_append(arr, o);
        }
        yyjson_mut_doc_set_root(d, arr);
        char *json = yyjson_mut_write(d, 0, NULL);
        yyjson_mut_doc_free(d);
        YA->ev_plan(t, json);
        free(json);
    } else if (!strcmp(method, "thread/tokenUsage/updated")) {
        yyjson_val *u = yyjson_obj_get(p, "tokenUsage");
        yyjson_val *last = yyjson_obj_get(u, "last");
        /* what the window holds: the last request's whole count (its cached input is part of its input, not more) */
        int used = ya_jcount(yyjson_get_num(yyjson_obj_get(last, "totalTokens")));
        if (used <= 0) used = ya_jcount(yyjson_get_num(yyjson_obj_get(last, "inputTokens")));
        int size = ya_jcount(yyjson_get_num(yyjson_obj_get(u, "modelContextWindow")));
        if (size <= 0) size = YA->meta_window(YA->agent_find((*YA->c_agent(t))), s->model);   /* a model it does not know: models.dev's */
        if (used > 0) { YA->ev_usage(t, used, size > 0 ? size : 272000, NULL); s->used = used; }
        int64_t in = ya_num(yyjson_obj_get(last, "inputTokens")), cached = ya_num(yyjson_obj_get(last, "cachedInputTokens"));
        int64_t out = ya_num(yyjson_obj_get(last, "outputTokens"));
        if (in >= cached && cached >= 0 && out >= 0) {   /* J54: its cached input is part of its input */
            if (s->turn_spent.usd == 0 && !ya_spent_tokens(&s->turn_spent)) s->turn_spent = YA_SPENT_NONE;
            s->turn_spent.in += in - cached;
            s->turn_spent.cache_read += cached;
            s->turn_spent.out += out;
        }
    } else if (!strcmp(method, "turn/completed")) {
        yyjson_val *turn = yyjson_obj_get(p, "turn");
        const char *st = ya_jstr(turn, "status");
        free(s->turn_id);
        s->turn_id = NULL;
        s->compact_manual = false;
        s->cancel_wanted = false;
        report_background(t);   /* what still runs goes on in the background */
        for (int k = 0; k < s->nsubs; k++)   /* its sub-agents still working: their rows go on past the turn */
            if (!s->subs[k].done) YA->ev_tool_runs_on(t, s->subs[k].row);
        YA->ev_spent(t, &s->turn_spent);   /* J54: (no money: Codex says none) */
        s->turn_spent = YA_SPENT_NONE;
        if ((*YA->c_status(t)) != YA_TH_RUNNING && (*YA->c_status(t)) != YA_TH_STARTING) return;   /* G11: no turn running, none ends */
        if (st && !strcmp(st, "interrupted")) YA->ev_turn_ended(t, "cancelled", NULL);
        else if (st && !strcmp(st, "failed")) {
            const char *e = ya_jstr(yyjson_obj_get(turn, "error"), "message");
            const char *why = ya_jstr(yyjson_obj_get(turn, "error"), "codexErrorInfo");
            if (why && !strcmp(why, "usageLimitExceeded") && s->limit_resets) YA->ev_limit_hit(t, s->limit_resets);   /* it goes on at the reset */
            YA->ev_turn_ended(t, NULL, e ? e : YB_T("core-turn-failed"));
        } else YA->ev_turn_ended(t, "end_turn", NULL);
    } else if (!strcmp(method, "error")) {
        const char *e = ya_jstr(yyjson_obj_get(p, "error"), "message");
        if (e) YA->add_note(t, YA_IT_INFO, e);
    } else if (!strcmp(method, "account/rateLimits/updated")) {   /* the account's windows: primary, secondary (sparse) */
        limits_take(t, yyjson_obj_get(p, "rateLimits"), true);
    } else if (!strcmp(method, "thread/compacted")) {   /* the older report of it (now the contextCompaction item) */
        YA->ev_compact(t, 1, s->compact_manual ? "manual" : "auto", 0, 0);
    } else if (!strcmp(method, "thread/name/updated")) {   /* (a rename of ours not sent yet wins) */
        if (!(*YA->c_rename_pending(t))) YA->ev_title(t, ya_jstr(p, "threadName") ? ya_jstr(p, "threadName") : ya_jstr(p, "name"));
    }
}

static void on_approval(ya_conv *t, const char *id_json, const char *method, yyjson_val *p) {
    bool cmd = strstr(method, "commandExecution") != NULL;
    char *title = NULL;
    if (cmd) {
        /* a command the sandbox's network rules stopped: the host it wants named (networkApprovalContext, 0.178) */
        char *shown = display_command(ya_jstr(p, "command"));
        const char *host = ya_jstr(yyjson_obj_get(p, "networkApprovalContext"), "host");
        title = host ? yb_t("core-codex-run-net", host, shown) : yb_t("core-codex-run", shown, NULL);
        free(shown);
    }
    else {
        /* the file change item names the files */
        const char *iid = ya_jstr(p, "itemId");
        for (int i = YA->c_nitems(t) - 1; i >= 0 && iid && !title; i--)
            if ((*YA->i_kind(YA->c_item(t, i))) == YA_IT_TOOL && (*YA->i_tool_id(YA->c_item(t, i))) && !strcmp((*YA->i_tool_id(YA->c_item(t, i))), iid)) title = yb_strdup((*YA->i_title(YA->c_item(t, i))));
        if (!title) title = yb_strdup(YB_T("core-edit-files"));
    }
    static const char *opts =
        "[{\"optionId\":\"accept\",\"name\":\"\\u0001core-allow-once\",\"kind\":\"allow_once\"},"   /* names: message ids (proto/msg.h YC_T) */
        "{\"optionId\":\"acceptForSession\",\"name\":\"\\u0001core-allow-session\",\"kind\":\"allow_always\"},"
        "{\"optionId\":\"decline\",\"name\":\"\\u0001core-reject\",\"kind\":\"reject_once\"}]";
    const char *reason = ya_jstr(p, "reason");
    YA->ev_permission(t, title, reason, opts, id_json);
    free(title);
}

/* the paths of a permission profile's fileSystem with this access ("write", "read"), ", " between, into b: the older
 * lists and the entries (a path, a glob pattern, a special one by its kind); at most CX_PERM_PATHS bytes, cut with "…" */
#define CX_PERM_PATHS 300
static void perm_paths(yyjson_val *fs, const char *access, yb_buf *b) {
    size_t i, n;
    yyjson_val *v;
    yyjson_arr_foreach(yyjson_obj_get(fs, access), i, n, v) {
        if (!yyjson_is_str(v)) continue;
        if (b->len) yb_buf_puts(b, ", ");
        yb_buf_puts(b, yyjson_get_str(v));
    }
    yyjson_arr_foreach(yyjson_obj_get(fs, "entries"), i, n, v) {
        const char *acc = ya_jstr(v, "access");
        yyjson_val *path = yyjson_obj_get(v, "path");
        const char *type = ya_jstr(path, "type"), *what = NULL;
        if (!acc || strcmp(acc, access) || !type) continue;
        if (!strcmp(type, "path")) what = ya_jstr(path, "path");
        else if (!strcmp(type, "glob_pattern")) what = ya_jstr(path, "pattern");
        else if (!strcmp(type, "special")) what = ya_jstr(yyjson_obj_get(path, "value"), "kind");
        if (!what) continue;
        if (b->len) yb_buf_puts(b, ", ");
        yb_buf_puts(b, what);
    }
    if (b->len > CX_PERM_PATHS) {
        b->len = yb_utf8_cut(b->p, b->len, CX_PERM_PATHS);
        b->p[b->len] = 0;
        yb_buf_puts(b, "\xe2\x80\xa6");
    }
}

/* Codex asking for more than its sandbox gives (item/permissions/requestApproval: the network, folders to write or
 * read; its request_permissions, in a mode that asks). Shown as a request; its token "p", the id, then the profile
 * asked for, which an allow grants back as it was asked (for this turn, or the session), a refusal grants nothing.
 * A profile over CX_PERM_MAX bytes (its paths are the agent's) is refused at once */
#define CX_PERM_MAX 16384
static void on_permissions(ya_conv *t, const char *id_json, yyjson_val *p) {
    yyjson_val *perm = yyjson_obj_get(p, "permissions");
    char *perm_json = perm ? yyjson_val_write(perm, 0, NULL) : NULL;
    if (!perm_json || strlen(perm_json) > CX_PERM_MAX) {
        yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *res = yyjson_mut_obj(d);
        yyjson_mut_obj_add_val(d, res, "permissions", yyjson_mut_obj(d));
        ya_rpc_respond(sess(t)->rpc, id_json, d, res);
        free(perm_json);
        return;
    }
    yyjson_val *fs = yyjson_obj_get(perm, "fileSystem");
    bool net = yyjson_get_bool(yyjson_obj_get(yyjson_obj_get(perm, "network"), "enabled"));
    yb_buf w = {0}, r = {0};
    perm_paths(fs, "write", &w);
    perm_paths(fs, "read", &r);
    char *title = net && w.len ? yb_t("core-codex-ask-network-write", w.p, NULL)
                : net ? yb_strdup(YB_T("core-codex-ask-network"))
                : w.len ? yb_t("core-codex-ask-write", w.p, NULL)
                : r.len ? yb_t("core-codex-ask-read", r.p, NULL)
                : yb_strdup(YB_T("core-codex-ask-more"));
    yb_buf_free(&w); yb_buf_free(&r);
    static const char *opts =
        "[{\"optionId\":\"turn\",\"name\":\"\\u0001core-allow-once\",\"kind\":\"allow_once\"},"
        "{\"optionId\":\"session\",\"name\":\"\\u0001core-allow-session\",\"kind\":\"allow_always\"},"
        "{\"optionId\":\"decline\",\"name\":\"\\u0001core-reject\",\"kind\":\"reject_once\"}]";
    char *token = yb_printf("p%s\x1f%s", id_json, perm_json);
    YA->ev_permission(t, title, ya_jstr(p, "reason"), opts, token);
    free(token); free(title); free(perm_json);
}

/* An MCP server's question (mcpServer/elicitation/request): Codex asks this way before it calls a server's tool
 * (2026-11-27, codex 0.172: "Allow ... ?" with a form). Shown as a request; its token marks it ("e" then the id)
 * so the answer is an elicitation's, {action, content}, the form filled from its defaults */
static yyjson_mut_val *form_content(yyjson_mut_doc *d, const char *schema_json);

static void on_elicitation(ya_conv *t, const char *id_json, yyjson_val *p) {
    const char *msg = ya_jstr(p, "message"), *server = ya_jstr(p, "serverName"), *mode = ya_jstr(p, "mode");
    if (mode && !strcmp(mode, "url")) { ya_rpc_respond_error(sess(t)->rpc, id_json, -32601, "Not supported by this client"); return; }
    yyjson_val *meta = yyjson_obj_get(p, "_meta");
    const char *kind = ya_jstr(meta, "codex_approval_kind"), *tool = ya_jstr(meta, "tool_name");
    if (server && !strcmp(server, YB_APP.id) && kind && !strcmp(kind, "mcp_tool_call") && tool && YA->own_tool && YA->own_tools() && YA->own_tool(t, tool)) {
        yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);   /* the program asks about it itself: not asked twice */
        yyjson_mut_val *res = yyjson_mut_obj(d);
        char *form = ya_jwrite(yyjson_obj_get(p, "requestedSchema"));
        yyjson_mut_obj_add_str(d, res, "action", "accept");
        yyjson_mut_obj_add_val(d, res, "content", form_content(d, form));
        free(form);
        ya_rpc_respond(sess(t)->rpc, id_json, d, res);
        return;
    }
    /* a call of a server's tool (0.178's _meta: tool_name, tool_params): titled as its row is, what it is called with in the
     * detail, so a person sees what they allow; "Allow the x MCP server to run tool y?" says no more than the title */
    bool call = kind && !strcmp(kind, "mcp_tool_call") && tool && *tool;
    char *title = yb_printf("%s: %s", server ? server : "MCP", call ? tool : msg ? msg : ""), *detail = call ? ya_jwrite(yyjson_obj_get(meta, "tool_params")) : NULL;
    static const char *opts =
        "[{\"optionId\":\"accept\",\"name\":\"\\u0001core-allow-once\",\"kind\":\"allow_once\"},"
        "{\"optionId\":\"decline\",\"name\":\"\\u0001core-reject\",\"kind\":\"reject_once\"}]";
    char *schema = ya_jwrite(yyjson_obj_get(p, "requestedSchema"));
    char *token = yb_printf("e%s\x1f%s", id_json, schema ? schema : "{}");
    YA->ev_permission(t, title, detail, opts, token);
    free(token); free(schema); free(title); free(detail);
}

/* an accepted form's content: each field its default, else true, the first choice, 0 or "" */
static yyjson_mut_val *form_content(yyjson_mut_doc *d, const char *schema_json) {
    yyjson_mut_val *c = yyjson_mut_obj(d);
    yyjson_doc *sd = schema_json ? yyjson_read(schema_json, strlen(schema_json), 0) : NULL;
    yyjson_val *props = yyjson_obj_get(yyjson_doc_get_root(sd), "properties");
    size_t i, n;
    yyjson_val *k, *v;
    yyjson_obj_foreach(props, i, n, k, v) {
        const char *name = yyjson_get_str(k), *type = ya_jstr(v, "type");
        yyjson_val *def = yyjson_obj_get(v, "default"), *en = yyjson_obj_get(v, "enum");
        if (!name) continue;
        if (def && !yyjson_is_null(def)) yyjson_mut_obj_add_val(d, c, name, yyjson_val_mut_copy(d, def));
        else if (type && !strcmp(type, "boolean")) yyjson_mut_obj_add_bool(d, c, name, true);
        else if (yyjson_arr_size(en)) yyjson_mut_obj_add_val(d, c, name, yyjson_val_mut_copy(d, yyjson_arr_get_first(en)));
        else if (type && (!strcmp(type, "number") || !strcmp(type, "integer"))) yyjson_mut_obj_add_int(d, c, name, 0);
        else if (type && !strcmp(type, "string")) yyjson_mut_obj_add_str(d, c, name, "");
    }
    yyjson_doc_free(sd);
    return c;
}

static void on_response(ya_conv *t, int64_t id, yyjson_val *msg) {
    cx_sess *s = sess(t);
    yyjson_val *result = yyjson_obj_get(msg, "result");
    yyjson_val *error = yyjson_obj_get(msg, "error");
    const char *emsg = error ? ya_jstr(error, "message") : NULL;
    if (id && id == s->bg_list_req) {   /* F5: the running ones listed: the one asked stopped by its process */
        s->bg_list_req = 0;
        size_t i, n;
        yyjson_val *x;
        yyjson_arr_foreach(yyjson_obj_get(result, "data"), i, n, x) {
            const char *item = ya_jstr(x, "itemId"), *proc = ya_jstr(x, "processId");
            if (!item || !proc || !s->bg_stop_item || strcmp(item, s->bg_stop_item)) continue;
            yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
            yyjson_mut_val *p = yyjson_mut_obj(d);
            yyjson_mut_obj_add_strcpy(d, p, "threadId", (*YA->c_session(t)));
            yyjson_mut_obj_add_strcpy(d, p, "processId", proc);
            ya_rpc_request_by(s->rpc, "thread/backgroundTerminals/terminate", d, p, 30);
        }
        free(s->bg_stop_item);
        s->bg_stop_item = NULL;
        return;
    }
    if (id == s->init_id) {
        s->init_id = 0;
        if (error) { YA->ev_turn_ended(t, NULL, emsg ? emsg : "codex app-server refused to initialize."); ya_rpc_kill(s->rpc); return; }
        ya_rpc_notify(s->rpc, "initialized", yyjson_mut_doc_new(NULL), NULL);
        if (s->lim || YA->role_mcp_only(t) || YA->mcp_own_off_any(YA_MCP_CLI_CODEX)) {   /* J44, J43: its own servers' names first (the global ones: mcpServerStatus/list) */
            yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
            s->own_req = ya_rpc_request_by(s->rpc, "mcpServerStatus/list", d, yyjson_mut_obj(d), 15);
            return;
        }
        open_thread(t);
    } else if (id == s->own_req) {
        s->own_req = 0;
        yb_buf b = { 0 };
        yyjson_val *x;
        size_t i, n;
        yyjson_arr_foreach(yyjson_obj_get(result, "data"), i, n, x) {
            const char *name = ya_jstr(x, "name"), *plugin = ya_jstr(x, "pluginId");
            if (!name || !*name || strpbrk(name, "\x1e\x1f") || (plugin && strpbrk(plugin, "\x1e\x1f")) || !strcmp(name, YB_APP.id) || i >= 64) continue;
            bool off = s->lim || (YA->role_mcp_only(t) && !YA->role_mcp_listed(t, name)) || YA->mcp_own_off(YA_MCP_CLI_CODEX, name);   /* J44: not the role's; J43: turned off */
            if (!off) continue;
            if (b.len) yb_buf_puts(&b, "\x1f");
            yb_buf_puts(&b, name);
            if (plugin && *plugin) { yb_buf_puts(&b, "\x1e"); yb_buf_puts(&b, plugin); }
        }
        free(s->own_off);
        s->own_off = b.len ? yb_buf_take(&b) : NULL;
        yb_buf_free(&b);
        if (error && s->lim) {   /* its own servers' tools are not in the sandbox: with limits it does not begin with them there */
            YA->ev_turn_ended(t, NULL, emsg ? emsg : YB_T("core-codex-thread-failed"));
            ya_rpc_kill(s->rpc);
            return;
        }
        open_thread(t);   /* (an error: none turned off, the thread opens all the same) */
    } else if (id == s->thread_req) {
        s->thread_req = 0;
        if (error) {
            if ((*YA->c_session(t))) {   /* the stored thread is gone: a new one, told the conversation so far (G3) */
                char *text = YA->session_lost(t, YB_T("core-codex-reopen-failed"));
                if (s->pending) { free(s->pending); s->pending = text; } else free(text);   /* no message waiting: nothing to send */
                open_thread(t);
                return;
            }
            YA->ev_turn_ended(t, NULL, emsg ? emsg : YB_T("core-codex-thread-failed"));
            ya_rpc_kill(s->rpc);   /* G6: the next message starts it again, not waiting for a thread that never comes */
            return;
        }
        yyjson_val *thread = yyjson_obj_get(result, "thread");
        YA->ev_session(t, ya_jstr(thread, "id"));
        if (ya_jstr(result, "model")) {
            yb_replace(&s->model, ya_jstr(result, "model"));
            if (YA->ev_model) YA->ev_model(t, s->model);
        }
        yb_replace(&s->effort_now, ya_jstr(result, "reasoningEffort"));   /* the user's codex config may set them */
        yb_replace(&s->tier_now, ya_jstr(result, "serviceTier"));
        s->phase = PH_READY;
        if (!(*YA->c_rename_pending(t)) && ya_jstr(thread, "name")) YA->ev_title(t, ya_jstr(thread, "name"));   /* renamed in codex meanwhile (null: none) */
        YA->rename_flush(t);
        yyjson_mut_doc *md = yyjson_mut_doc_new(NULL);   /* params {}: codex refuses a request without them ("missing field `params`") */
        s->models_req = ya_rpc_request(s->rpc, "model/list", md, yyjson_mut_obj(md));
        yyjson_mut_doc *ld = yyjson_mut_doc_new(NULL);   /* F11: the account's limits now (the update comes only when they change) */
        s->limits_req = ya_rpc_request(s->rpc, "account/rateLimits/read", ld, yyjson_mut_obj(ld));
        yyjson_mut_doc *sd = yyjson_mut_doc_new(NULL);   /* its skills, the "/" list */
        yyjson_mut_val *sp = yyjson_mut_obj(sd), *cwds = yyjson_mut_arr(sd);
        yyjson_mut_arr_add_strcpy(sd, cwds, YA->thread_cwd(t));
        yyjson_mut_obj_add_val(sd, sp, "cwds", cwds);
        if (s->lim) yyjson_mut_doc_free(sd);   /* (no commands of its for others to choose from) */
        else s->skills_req = ya_rpc_request(s->rpc, "skills/list", sd, sp);
        emit_config(t);
        if ((*YA->c_resume_at(t))) {   /* a rollback waited for the thread */
            char *before = (*YA->c_resume_at(t));
            (*YA->c_resume_at(t)) = NULL;
            YA->save_resume(t);
            send_revert(t, before);
            free(before);
        }
        if (!s->pending) YA->ev_ready(t);
        else if (!tell_first(t)) send_pending(t);
    } else if (id == s->told_req) {
        s->told_req = 0;
        if (error && s->pending) {   /* (an older one, without that request: in front of the message) */
            char *with = yb_printf("[From %s: %s]\n\n%s", YB_APP.id, s->told, s->pending);
            free(s->pending);
            s->pending = with;
        }
        free(s->told);
        s->told = NULL;
        if (s->pending) send_pending(t);   /* (else it was stopped meanwhile) */
    } else if (id == s->turn_req) {
        s->turn_req = 0;
        if (error) { s->cancel_wanted = false; YA->ev_turn_ended(t, NULL, emsg ? emsg : YB_T("core-codex-turn-failed")); }
        else {
            const char *tid = ya_jstr(yyjson_obj_get(result, "turn"), "id");
            if (tid && !s->turn_id) { s->turn_id = yb_strdup(tid); YA->ev_resume_point(t, tid); }
        if (s->turn_id && s->cancel_wanted) drv_cancel(t);   /* a stop asked before it had its id */
        }
    } else if (id == s->limits_req) {   /* an API key or another provider: an error, nothing said */
        s->limits_req = 0;
        if (!error) limits_take(t, yyjson_obj_get(result, "rateLimits"), false);
    } else if (id == s->models_req) {
        s->models_req = 0;
        yyjson_val *data = yyjson_obj_get(result, "data");
        if (yyjson_is_arr(data)) {
            free(s->models_json);
            s->models_json = yyjson_val_write(data, 0, NULL);
            if (!(*YA->c_parent(t))) YA->catalog_put((*YA->c_agent(t)), s->models_json, NULL, NULL);   /* its catalog, fresh */
            emit_config(t);
        }
    } else if (id == s->skills_req) {   /* the commands: /compact (ycode asks for it) and the skills */
        s->skills_req = 0;
        yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *arr = yyjson_mut_arr(d), *kept = yyjson_mut_arr(d);
        ya_cmd_add(d, arr, "compact", YB_T("core-cmd-compact"), NULL, "builtin");
        size_t i, n, j, k;
        yyjson_val *g, *x;
        yb_buf rep = { 0 };   /* J30: its skills, into the Skills page's table */
        yyjson_arr_foreach(yyjson_obj_get(result, "data"), i, n, g) yyjson_arr_foreach(yyjson_obj_get(g, "skills"), j, k, x) {
            if (yyjson_is_false(yyjson_obj_get(x, "enabled")) || !ya_jstr(x, "name")) continue;
            const char *scope = ya_jstr(x, "scope");
            const char *group = ya_jstr(x, "pluginId") ? "plugin" : scope && !strcmp(scope, "user") ? "user" : scope && strcmp(scope, "system") ? "project" : "skill";
            const char *skp = ya_jstr(x, "path");   /* its SKILL.md: the folder shown */
            char *folder = yb_path_fwd_dup(skp), *sl = folder ? strrchr(folder, '/') : NULL;   /* (Windows: "C:\\...\\SKILL.md") */
            if (sl && !strcmp(sl, "/SKILL.md")) *sl = 0;
            YA->skill_report_add(&rep, ya_jstr(x, "name"), ya_jstr(x, "description"), folder, ya_jstr(x, "pluginId") ? ya_jstr(x, "pluginId") : scope, true);
            free(folder);
            ya_cmd_add(d, arr, ya_jstr(x, "name"), ya_jstr(x, "description"), NULL, group);
            yyjson_mut_val *o = yyjson_mut_obj(d);
            yyjson_mut_obj_add_strcpy(d, o, "name", ya_jstr(x, "name"));
            yyjson_mut_obj_add_strcpy(d, o, "path", ya_jstr(x, "path") ? ya_jstr(x, "path") : "");
            yyjson_mut_arr_append(kept, o);
        }
        if ((*YA->c_agent(t))) YA->skills_reported((*YA->c_agent(t)), rep.len ? yb_buf_take(&rep) : NULL);
        yb_buf_free(&rep);
        yyjson_mut_doc_set_root(d, kept);
        free(s->skills_json);
        s->skills_json = yyjson_mut_write(d, 0, NULL);
        yyjson_mut_doc_set_root(d, arr);
        char *cmds = yyjson_mut_write(d, 0, NULL);
        yyjson_mut_doc_free(d);
        YA->ev_commands(t, cmds);
        free(cmds);
    } else if (id == s->steer_req) {
        s->steer_req = 0;
        char *text = s->steer_text;
        s->steer_text = NULL;
        if (error && text) YA->ev_steer_failed(t, text);   /* its turn had ended: first in the queue */
        free(text);
    } else if (id == s->revert_req) {
        s->revert_req = 0;
        if (error) YA->toast(emsg ? emsg : YB_T("core-codex-revert-failed"), 2);
        YA->rollback_answered(t, !error);   /* G8: only now are the items cut and the files put back (or nothing) */
    }
}

/* a request of one with limits: refused in the shape its kind of answer has */
static void refuse(ya_conv *t, const char *id_json, const char *method) {
    bool approval = strstr(method, "requestApproval") && (strstr(method, "commandExecution") || strstr(method, "fileChange"));
    bool elicit = !strcmp(method, "mcpServer/elicitation/request"), more = !strcmp(method, "item/permissions/requestApproval");
    if (!approval && !elicit && !more) { ya_rpc_respond_error(sess(t)->rpc, id_json, -32601, sess(t)->lim->refusal ? sess(t)->lim->refusal : "Not allowed"); return; }
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *res = yyjson_mut_obj(d);
    if (approval) yyjson_mut_obj_add_str(d, res, "decision", "decline");
    else if (elicit) yyjson_mut_obj_add_str(d, res, "action", "decline");
    else yyjson_mut_obj_add_val(d, res, "permissions", yyjson_mut_obj(d));
    ya_rpc_respond(sess(t)->rpc, id_json, d, res);
}

static void on_message(ya_rpc *r, yyjson_val *msg, void *u) {
    ya_conv *t = u;
    if (!t || !(*YA->c_drv(t))) return;
    yyjson_val *idv = yyjson_obj_get(msg, "id");
    const char *method = ya_jstr(msg, "method");
    if (method && idv) {
        char *id_json = yyjson_val_write(idv, 0, NULL);
        if (sess(t)->lim) refuse(t, id_json, method);   /* (it is told never to ask: one that does all the same) */
        else if (strstr(method, "requestApproval") && (strstr(method, "commandExecution") || strstr(method, "fileChange")))
            on_approval(t, id_json, method, yyjson_obj_get(msg, "params"));
        else if (!strcmp(method, "mcpServer/elicitation/request")) on_elicitation(t, id_json, yyjson_obj_get(msg, "params"));
        else if (!strcmp(method, "item/permissions/requestApproval")) on_permissions(t, id_json, yyjson_obj_get(msg, "params"));
        else if (!strcmp(method, "item/tool/requestUserInput")) {   /* its questions (plan mode): the form; the token "q" and the id */
            char *token = yb_printf("q%s", id_json);
            YA->ev_question(t, yyjson_obj_get(yyjson_obj_get(msg, "params"), "questions"), false, token);
            free(token);
        }
        else ya_rpc_respond_error(r, id_json, -32601, "Not supported by this client");
        free(id_json);
    } else if (method) {
        on_notification(t, method, yyjson_obj_get(msg, "params"));
    } else if (idv && yyjson_is_int(idv)) {
        on_response(t, yyjson_get_int(idv), msg);
    }
}

static void free_sess(cx_sess *s) {
    free(s->pending); free(s->told);
    ya_files_free(s->pending_files); free(s->turn_id); free(s->mode); free(s->model); free(s->effort); free(s->tier); free(s->effort_now); free(s->tier_now); free(s->models_json); free(s->own_off);
    for (int i = 0; i < s->nrun; i++) { free(s->run[i].id); free(s->run[i].what); }
    for (int i = 0; i < s->nsubs; i++) { free(s->subs[i].thread); free(s->subs[i].row); }
    free(s->skills_json);
    free(s->steer_text);   /* a steer still in flight when the agent went */
    free(s->bg_stop_item);
    free(s);
}

static void on_agent_exit(ya_rpc *r, int64_t status, const char *tail, void *u) {
    ya_conv *t = u;
    if (!t) return;
    cx_sess *s = sess(t);
    (*YA->c_drv(t)) = NULL;
    YA->config_keep(t);   /* G7: what was in effect, for its next session */
    YA->agent_gone(t);   /* G9: its background tasks, sub-agents, rows and requests settled */
    free_sess(s);
    if (YA->quitting() || ((*YA->c_status(t)) != YA_TH_RUNNING && (*YA->c_status(t)) != YA_TH_STARTING)) return;
    char code[24], *more = tail && *tail ? yb_printf("\n\n%s", tail) : NULL;
    yb_snprintf(code, sizeof code, "%lld", (long long)status);
    char *e = yb_t("core-agent-exited", code, more ? more : "");
    free(more);
    if (tail && strstr(tail, "wire_api = \"chat\"")) {   /* codex 0.172 refuses it before anything starts: say what to change */
        char *with = yb_printf("%s\n\n%s", YB_T("core-codex-wire-chat"), e);
        free(e);
        e = with;
    }
    YA->ev_turn_ended(t, NULL, e);
    free(e);
}

static const ya_rpc_handlers RPC = { on_message, on_agent_exit };

/* ---- the catalog's probe (catalog.c): an app-server started only for initialize and model/list (no thread, no turn:
 * no model is called), as the thread's would start (a provider's -c options), without ycode's MCP tools ---- */
typedef struct { char *agent, *cli; int64_t init, list, conf; } cx_probe;

static void probe_message(ya_rpc *r, yyjson_val *msg, void *u) {
    cx_probe *p = u;
    yyjson_val *idv = yyjson_obj_get(msg, "id");
    if (!p || !idv || ya_jstr(msg, "method")) return;   /* only the answers */
    int64_t id = yyjson_get_sint(idv);
    yyjson_val *result = yyjson_obj_get(msg, "result");
    if (id == p->init) {
        if (!result) { ya_rpc_kill(r); return; }
        const char *ua = ya_jstr(result, "userAgent"), *slash = ua ? strchr(ua, '/') : NULL;   /* "ycode/0.172.0 (Mac OS …)" */
        if (slash) p->cli = yb_strndup(slash + 1, strcspn(slash + 1, " "));
        ya_rpc_notify(r, "initialized", yyjson_mut_doc_new(NULL), NULL);
        yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
        p->list = ya_rpc_request_by(r, "model/list", d, yyjson_mut_obj(d), 30);
    } else if (id == p->list) {
        yyjson_val *data = yyjson_obj_get(result, "data");
        char *json = yyjson_is_arr(data) ? yyjson_val_write(data, 0, NULL) : NULL;
        if (json) YA->catalog_put(p->agent, json, NULL, p->cli);
        free(json);
        yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);   /* the person's own default (config.toml's model, model_reasoning_effort) */
        p->conf = ya_rpc_request_by(r, "config/read", d, yyjson_mut_obj(d), 15);
    } else if (id == p->conf) {   /* what a thread with no model chosen starts on, not model/list's isDefault */
        yyjson_val *c = yyjson_obj_get(result, "config");
        YA->catalog_defaults(p->agent, ya_jstr(c, "model"), ya_jstr(c, "model_reasoning_effort"));
        ya_rpc_kill(r);   /* done */
    }
}

static void probe_exit(ya_rpc *r, int64_t status, const char *tail, void *u) {
    (void)r; (void)status; (void)tail;
    cx_probe *p = u;
    if (p) { free(p->agent); free(p->cli); free(p); }
    YA->catalog_probe_done();
}

static const ya_rpc_handlers PROBE_RPC = { probe_message, probe_exit, NULL };

bool ya_codex_probe(const ya_agent *a) {
    char *err = NULL;
    char **argv = a ? YA->agent_argv(a, &err) : NULL;
    if (!argv) { free(err); return false; }
    char *pargs[12];
    int np = YA->agent_codex_args(a, pargs, 12);   /* a provider's API as a model provider of its own: its models */
    if (np) {
        int n = 0;
        while (argv[n]) n++;
        argv = realloc(argv, sizeof(char *) * (size_t)(n + np + 1));
        if (!argv) abort();
        for (int q = 0; q < np; q++) argv[n++] = pargs[q];
        argv[n] = NULL;
    }
    char probe_run[96];   /* (its variables' prefix: YB_APP) */
    yb_snprintf(probe_run, sizeof probe_run, "%sPROBE_RUN=1", YB_APP.env);
    char *extra[] = { probe_run, NULL };
    char **env = YA->agent_env(a, NULL, extra, &err);
    cx_probe *p = calloc(1, sizeof *p);
    if (!p) abort();
    p->agent = yb_strdup((*YA->a_id(a)));
    ya_rpc *r = env ? ya_rpc_spawn(YA->loop, argv, yb_home_dir(), env, &PROBE_RPC, p, &err) : NULL;
    yb_env_free_list(env);
    YA->argv_free(argv);
    free(err);
    if (!r) { free(p->agent); free(p); return false; }
    ya_rpc_set_bare(r, true);
    YA->catalog_probe_started(r);
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *prm = yyjson_mut_obj(d), *info = yyjson_mut_obj(d), *caps = yyjson_mut_obj(d);
    yyjson_mut_obj_add_str(d, info, "name", YB_APP.id);
    yyjson_mut_obj_add_str(d, info, "title", YB_APP.name);   /* (the name stays the program's id: an identifier) */
    yyjson_mut_obj_add_str(d, info, "version", "0.2.0");
    yyjson_mut_obj_add_val(d, prm, "clientInfo", info);
    yyjson_mut_obj_add_bool(d, caps, "experimentalApi", true);
    yyjson_mut_obj_add_val(d, prm, "capabilities", caps);
    p->init = ya_rpc_request_by(r, "initialize", d, prm, 30);
    return true;
}

static bool start(ya_conv *t) {
    const ya_agent *a = YA->agent_find((*YA->c_agent(t)));
    char *err = NULL;
    char **argv = a ? YA->agent_argv(a, &err) : NULL;
    if (!argv) { YA->ev_turn_ended(t, NULL, err ? err : YB_T("core-unknown-agent")); free(err); return false; }
    cx_sess *s = calloc(1, sizeof *s);
    (*YA->c_drv(t)) = s;
    s->lim = ya_limits_of(t);
    s->mode = s->lim ? yb_strdup("read-only") : YA->want_get(t, "mode");   /* a draft's choices: thread/start and the first turn/start carry them (read: J59) */
    s->model = YA->want_get(t, "model");
    if (!s->model) s->model = YA->agent_start_model(a, (*YA->c_config_json(t)));   /* a provider: its own model, not Codex's default */
    s->effort = YA->want_get(t, "thought_level");
    s->tier = YA->want_get(t, "_speed");
    /* ycode's tools (core/mcp/mcp.c): its config given as -c, the token in its environment, not in the command line */
    const char *tok = !s->lim && YA->own_tools() && YA->mcp_port() ? YA->mcp_token((*YA->c_id(t))) : NULL;
    char *url = tok ? yb_printf("mcp_servers.%s.url=\"http://127.0.0.1:%d/mcp\"", YB_APP.id, YA->mcp_port()) : NULL;
    char *tok_env = tok ? yb_printf("%sMCP_TOKEN=%s", YB_APP.env, tok) : NULL;
    if (tok) {
        int n = 0;
        while (argv[n]) n++;
        argv = realloc(argv, sizeof(char *) * (size_t)(n + 7));
        if (!argv) abort();
        argv[n++] = yb_strdup("-c"); argv[n++] = yb_strdup(url);
        argv[n++] = yb_strdup("-c"); argv[n++] = yb_printf("mcp_servers.%s.bearer_token_env_var=\"%sMCP_TOKEN\"", YB_APP.id, YB_APP.env);
        argv[n++] = yb_strdup("-c"); argv[n++] = yb_printf("mcp_servers.%s.tool_timeout_sec=3700", YB_APP.id);
        argv[n] = NULL;
    }
    if (s->lim) {   /* the connectors' tools and the plugins' servers are not in the sandbox either: not there from the start */
        static const char *const off[] = { "features.apps=false", "features.plugins=false" };
        int n = 0;
        while (argv[n]) n++;
        argv = realloc(argv, sizeof(char *) * (size_t)(n + 5));
        if (!argv) abort();
        for (int q = 0; q < 2; q++) { argv[n++] = yb_strdup("-c"); argv[n++] = yb_strdup(off[q]); }
        argv[n] = NULL;
    }
    char *pargs[12];
    int np = YA->agent_codex_args(a, pargs, 12);   /* a provider's API as a model provider of its own */
    if (np) {
        int n = 0;
        while (argv[n]) n++;
        argv = realloc(argv, sizeof(char *) * (size_t)(n + np + 1));
        if (!argv) abort();
        for (int q = 0; q < np; q++) argv[n++] = pargs[q];
        argv[n] = NULL;
    }
    char *extra[] = { tok_env, NULL };
    char **env = YA->agent_env(a, t, extra, &err);   /* a profile's home and variables; NULL: one it uses is not set (err) */
    s->rpc = env ? ya_rpc_spawn(YA->loop, argv, YA->thread_cwd(t), env, &RPC, t, &err) : NULL;
    yb_env_free_list(env);
    free(url);
    free(tok_env);
    YA->argv_free(argv);
    if (!s->rpc) {
        (*YA->c_drv(t)) = NULL;
        free_sess(s);
        YA->ev_turn_ended(t, NULL, err ? err : YB_T("core-codex-start-failed")
);
        free(err);
        return false;
    }
    ya_rpc_set_bare(s->rpc, true);
    s->phase = PH_INIT;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *p = yyjson_mut_obj(d);
    yyjson_mut_val *info = yyjson_mut_obj(d);
    yyjson_mut_obj_add_str(d, info, "name", YB_APP.id);
    yyjson_mut_obj_add_str(d, info, "title", YB_APP.name);   /* (the name stays the program's id: an identifier) */
    yyjson_mut_obj_add_str(d, info, "version", "0.2.0");
    yyjson_mut_obj_add_val(d, p, "clientInfo", info);
    yyjson_mut_val *caps = yyjson_mut_obj(d);   /* F5: the backgroundTerminals methods (checked with codex 0.172 on 2026-12-01) */
    yyjson_mut_obj_add_bool(d, caps, "experimentalApi", true);
    yyjson_mut_obj_add_val(d, p, "capabilities", caps);
    s->init_id = ya_rpc_request_by(s->rpc, "initialize", d, p, 30);   /* G5 */
    return true;
}

/* ---- the driver interface ---- */

static void drv_prompt(ya_conv *t, const char *text, const ya_files *files) {
    if (!(*YA->c_drv(t)) && !start(t)) return;
    cx_sess *s = sess(t);
    yb_replace(&s->pending, text);
    ya_files_free(s->pending_files);
    s->pending_files = ya_files_copy(files);
    if (s->phase == PH_READY && !tell_first(t)) send_pending(t);
}

static void drv_cancel(ya_conv *t) {
    cx_sess *s = sess(t);
    if (!s) return;
    if (!s->turn_id) {   /* G2: only a turn on its way may be stopped later; none, nothing to stop */
        if (s->turn_req) s->cancel_wanted = true;   /* turn/start sent, no id yet: an interrupt now would be lost */
        else if (s->pending) {   /* the session still starting, or told of its instructions: the message is not sent at all */
            free(s->pending);
            s->pending = NULL;
            ya_files_free(s->pending_files);
            s->pending_files = NULL;
            YA->ev_turn_ended(t, "cancelled", NULL);
        }
        return;
    }
    if (!(*YA->c_session(t))) return;
    s->cancel_wanted = false;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *p = yyjson_mut_obj(d);
    yyjson_mut_obj_add_strcpy(d, p, "threadId", (*YA->c_session(t)));
    yyjson_mut_obj_add_strcpy(d, p, "turnId", s->turn_id);
    ya_rpc_request(s->rpc, "turn/interrupt", d, p);
}

static void drv_answer(ya_conv *t, ya_item *it, const char *option) {
    cx_sess *s = sess(t);
    if (!s || !(*YA->i_token(it))) return;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *res = yyjson_mut_obj(d);
    if ((*YA->i_token(it))[0] == 'e') {   /* an MCP server's question: an elicitation's answer */
        const char *sep = strchr((*YA->i_token(it)), '\x1f');
        char *id_json = sep ? yb_strndup((*YA->i_token(it)) + 1, (size_t)(sep - (*YA->i_token(it)) - 1)) : yb_strdup((*YA->i_token(it)) + 1);
        bool accept = option && !strcmp(option, "accept");
        yyjson_mut_obj_add_str(d, res, "action", accept ? "accept" : "decline");
        if (accept) yyjson_mut_obj_add_val(d, res, "content", form_content(d, sep ? sep + 1 : NULL));
        ya_rpc_respond(s->rpc, id_json, d, res);
        free(id_json);
        return;
    }
    if ((*YA->i_token(it))[0] == 'p') {   /* more permissions: those asked, granted for the turn or the session; else none */
        const char *sep = strchr((*YA->i_token(it)), '\x1f');
        char *id_json = sep ? yb_strndup((*YA->i_token(it)) + 1, (size_t)(sep - (*YA->i_token(it)) - 1)) : yb_strdup((*YA->i_token(it)) + 1);
        bool turn = option && !strcmp(option, "turn"), session = option && !strcmp(option, "session");
        yyjson_doc *pd = (turn || session) && sep ? yyjson_read(sep + 1, strlen(sep + 1), 0) : NULL;
        yyjson_mut_val *granted = yyjson_is_obj(yyjson_doc_get_root(pd)) ? yyjson_val_mut_copy(d, yyjson_doc_get_root(pd)) : yyjson_mut_obj(d);
        yyjson_doc_free(pd);
        yyjson_mut_obj_add_val(d, res, "permissions", granted);
        if (session) yyjson_mut_obj_add_str(d, res, "scope", "session");
        else if (turn) yyjson_mut_obj_add_str(d, res, "scope", "turn");
        ya_rpc_respond(s->rpc, id_json, d, res);
        free(id_json);
        return;
    }
    if ((*YA->i_token(it))[0] == 'q') {   /* questions: {answers: {id: {answers: [...]}}}; skipped or stopped, none */
        yyjson_mut_val *all = yyjson_mut_obj(d);
        yyjson_doc *ad = YA->question_answers(it, option);
        size_t i, n, j, m;
        yyjson_val *k, *v, *x;
        if (ad) yyjson_obj_foreach(yyjson_doc_get_root(ad), i, n, k, v) {   /* (none: obj_foreach must not see NULL) */
            yyjson_mut_val *one = yyjson_mut_obj(d), *list = yyjson_mut_arr(d);
            if (yyjson_is_str(v)) yyjson_mut_arr_add_strcpy(d, list, yyjson_get_str(v));
            yyjson_arr_foreach(v, j, m, x) if (yyjson_is_str(x)) yyjson_mut_arr_add_strcpy(d, list, yyjson_get_str(x));
            yyjson_mut_obj_add_val(d, one, "answers", list);
            yyjson_mut_obj_add(all, yyjson_mut_strcpy(d, yyjson_get_str(k)), one);
        }
        yyjson_doc_free(ad);
        yyjson_mut_obj_add_val(d, res, "answers", all);
        ya_rpc_respond(s->rpc, (*YA->i_token(it)) + 1, d, res);
        return;
    }
    yyjson_mut_obj_add_strcpy(d, res, "decision", option ? option : "cancel");
    ya_rpc_respond(s->rpc, (*YA->i_token(it)), d, res);
}

static void drv_set_config(ya_conv *t, const char *cid, const char *value) {
    cx_sess *s = sess(t);
    if (!s) return;
    /* both take effect with the next turn/start */
    if (!strcmp(cid, "mode")) yb_replace(&s->mode, value);
    else if (!strcmp(cid, "model")) {   /* the new model's default level */
        yb_replace(&s->model, value);
        free(s->effort); free(s->effort_now);
        s->effort = s->effort_now = NULL;
    }
    else if (!strcmp(cid, "thought_level")) yb_replace(&s->effort, value);
    else if (!strcmp(cid, "_speed")) yb_replace(&s->tier, value);
    emit_config(t);
}

static void drv_shutdown(ya_conv *t) {
    cx_sess *s = sess(t);
    if (!s) return;
    (*YA->c_drv(t)) = NULL;   /* (its background tasks: the core's caller says they ended, yc_bg_gone) */
    ya_rpc_set_user(s->rpc, NULL);
    ya_rpc_kill(s->rpc);
    free_sess(s);
}

static bool drv_can_rollback(ya_conv *t) { return !(*YA->c_handoff_turn(t)) || (*YA->c_turn(t)) > (*YA->c_handoff_turn(t)) + 1; }   /* G20: its own turns since a switch (core.c refuses the older ones) */

/* Keeps turns 1..keep: everything from turn keep+1 on goes, by its turn id. */
static int drv_rollback(ya_conv *t, int keep) {
    const char *before = YA->turn_resume_point(t, keep + 1);
    if (!before || !(*YA->c_session(t))) return YA_ROLLBACK_FAILED;
    if ((*YA->c_drv(t)) && sess(t)->phase == PH_READY) { send_revert(t, before); return YA_ROLLBACK_ASKED; }   /* G8: its answer decides */
    yb_replace(&(*YA->c_resume_at(t)), before);   /* sent once the thread is open again */
    YA->save_resume(t);   /* G8: a restart meanwhile still sends it */
    return YA_ROLLBACK_DONE;
}

/* turn/steer into the running turn (expectedTurnId: refused once it has ended, then the core queues it) */
static bool drv_steer(ya_conv *t, const char *text, const ya_files *files) {
    cx_sess *s = sess(t);
    if (!s || !s->turn_id || !(*YA->c_session(t)) || s->steer_req) return false;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *p = yyjson_mut_obj(d), *input = yyjson_mut_arr(d);
    yyjson_mut_obj_add_strcpy(d, p, "threadId", (*YA->c_session(t)));
    yyjson_mut_obj_add_strcpy(d, p, "expectedTurnId", s->turn_id);
    yb_buf body = { 0 };
    yb_buf_puts(&body, text);
    for (int i = 0; files && i < files->n; i++) {
        if (!yb_image_mime(files->paths[i])) { yb_buf_puts(&body, "\nAttached file: "); yb_buf_puts(&body, files->paths[i]); continue; }
        const char *label = ya_files_label(files, i);
        if (label) {   /* its name in the text, just before it */
            yyjson_mut_val *lb = yyjson_mut_obj(d);
            yyjson_mut_obj_add_str(d, lb, "type", "text");
            yyjson_mut_obj_add_strcpy(d, lb, "text", label);
            yyjson_mut_arr_append(input, lb);
        }
        yyjson_mut_val *img = yyjson_mut_obj(d);
        yyjson_mut_obj_add_str(d, img, "type", "localImage");
        yyjson_mut_obj_add_strcpy(d, img, "path", files->paths[i]);
        yyjson_mut_arr_append(input, img);
    }
    yyjson_mut_val *blk = yyjson_mut_obj(d);
    yyjson_mut_obj_add_str(d, blk, "type", "text");
    yyjson_mut_obj_add_strcpy(d, blk, "text", body.p);
    if (files && files->labels) yyjson_mut_arr_append(input, blk);   /* named pictures first, then the text that names them */
    else yyjson_mut_arr_insert(input, blk, 0);
    yb_buf_free(&body);
    yyjson_mut_obj_add_val(d, p, "input", input);
    yb_replace(&s->steer_text, text);
    s->steer_req = ya_rpc_request(s->rpc, "turn/steer", d, p);
    return true;
}

/* F5: a command left running after its turn, stopped: the list says its process, then terminate (on_response) */
static bool drv_bg_stop(ya_conv *t, const char *task) {
    cx_sess *s = (*YA->c_drv(t)) ? sess(t) : NULL;
    if (!s || !s->rpc || !(*YA->c_session(t)) || !task || s->bg_list_req) return false;
    yb_replace(&s->bg_stop_item, task);
    yb_snprintf(s->bg_stopped[s->nbg_stopped++ % 4], sizeof s->bg_stopped[0], "%s", task);
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *p = yyjson_mut_obj(d);
    yyjson_mut_obj_add_strcpy(d, p, "threadId", (*YA->c_session(t)));
    s->bg_list_req = ya_rpc_request_by(s->rpc, "thread/backgroundTerminals/list", d, p, 30);
    return true;
}

/* renamed in ycode: the thread's name in codex too (thread/name/set; it says thread/name/updated back) */
static bool drv_rename(ya_conv *t, const char *title) {
    cx_sess *s = sess(t);
    if (!s || !s->rpc || s->phase != PH_READY || !(*YA->c_session(t)) || !title || !*title) return false;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *p = yyjson_mut_obj(d);
    yyjson_mut_obj_add_strcpy(d, p, "threadId", (*YA->c_session(t)));
    yyjson_mut_obj_add_strcpy(d, p, "name", title);
    ya_rpc_request_by(s->rpc, "thread/name/set", d, p, 30);
    return true;
}

const ya_driver YA_DRIVER_CODEX = {
    "codex", drv_prompt, drv_cancel, drv_answer, drv_set_config, drv_shutdown, drv_can_rollback, drv_rollback, drv_steer, drv_bg_stop,
    drv_rename, true,
};
