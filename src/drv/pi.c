/* Driver: pi over `pi --mode rpc`, one process per thread, kept open across turns
 * (docs/design/agent/pi.md; checked against pi 1.9.0 on 2026-12-11).
 *
 * Its protocol is JSON lines, not JSON-RPC: we send {id, type, ...} commands, it answers
 * {type: "response", id, command, success, data | error} and streams events with no id:
 *
 *   get_state -> (fork) -> prompt ... agent_start, message_update (text_delta, thinking_delta),
 *   tool_execution_start / _update (the output so far) / _end, turn_end, agent_end ... agent_settled
 *
 * pi asks no permissions. Its extensions may ask the person (extension_ui_request select, confirm,
 * input, editor): those become question forms; their notifications a note when they warn. The
 * session is kept by pi in its own folder: (*YA->c_session(t)) is its file (--session takes a path). */
#include "drv/driver.h"
#include "rpc/acp.h"
#include "tool/tooldetail.h"
#include "os/env.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PH_START = 1, PH_FORK, PH_READY };

#define PI_MODELS 256        /* models listed in the picker; more are left out */
#define PI_TOOLS 32          /* running tools whose output is followed (each update is the output so far); more: no live output */
#define PI_DIALOGS 8         /* extension dialogs waiting at once; more are cancelled at once */
#define PI_ID_MAX 128        /* a tool call's or dialog's id kept; longer ones are not followed */
#define PI_NOTE_MAX 2000     /* an extension's warning kept as a note, cut there */
#define PI_START_SECS 60     /* its first line owed within this (G5) */

typedef struct {
    ya_rpc *rpc;
    int phase;
    int64_t next;             /* our commands' ids: "y<n>" */
    int64_t state_req, models_req, levels_req, cmds_req, stats_req, prompt_req, fork_req, points_req, steer_req, abort_req;
    int64_t model_req, level_req, compact_req;
    char *pending;            /* the first message, waiting for the session */
    ya_files *pending_files;
    char *fork_at;            /* G8: the entry the conversation goes back to before the next message (a rollback) */
    bool fork_now;            /* that fork asked on a running session: its answer is the rollback's */
    bool in_turn, want_point, compacting, aborted;
    char *error;              /* the last reply's error (message_end stopReason error); cleared when it retries */
    char *model;              /* "provider/id" */
    char *level;
    char *want_model, *want_level;   /* asked for, not yet answered */
    char *models_json;        /* get_available_models' models, as it said them */
    char *levels_json;        /* the current model's levels: ["minimal", ...] */
    int window;               /* the current model's context window */
    int msg_no;               /* assistant messages so far: their texts' ids */
    char *steer_text;
    struct { char id[PI_ID_MAX]; size_t seen; } tools[PI_TOOLS];   /* the output already passed on, per running tool */
    struct { char id[PI_ID_MAX]; double until; int seq; } dialogs[PI_DIALOGS];   /* until: its timeout (0 none) */
} pi_sess;

static pi_sess *sess(ya_conv *t) { return (*YA->c_drv(t)); }

/* ---- sending ---- */

static int64_t send_cmd(pi_sess *s, yyjson_mut_doc *d, yyjson_mut_val *o, const char *type) {
    int64_t id = ++s->next;
    char ids[32];
    yb_snprintf(ids, sizeof ids, "y%lld", (long long)id);
    yyjson_mut_obj_add_strcpy(d, o, "id", ids);
    yyjson_mut_obj_add_str(d, o, "type", type);
    yyjson_mut_doc_set_root(d, o);
    ya_rpc_send(s->rpc, d);
    return id;
}

static int64_t simple(pi_sess *s, const char *type) {
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    return send_cmd(s, d, yyjson_mut_obj(d), type);
}

/* the images as pi's ImageContent; other files named in the text */
static void add_images(yyjson_mut_doc *d, yyjson_mut_val *o, yb_buf *text, const ya_files *files) {
    yyjson_mut_val *imgs = NULL;
    for (int i = 0; files && i < files->n; i++) {
        const char *b64 = ya_files_b64(files, i);   /* made on the pool (C3) */
        const char *mime = yb_image_mime(files->paths[i]);
        if (!b64 || !mime) { yb_buf_puts(text, "\nAttached file: "); yb_buf_puts(text, files->paths[i]); continue; }
        if (!imgs) imgs = yyjson_mut_arr(d);
        yyjson_mut_val *im = yyjson_mut_arr_add_obj(d, imgs);
        yyjson_mut_obj_add_str(d, im, "type", "image");
        yyjson_mut_obj_add_strcpy(d, im, "data", b64);
        yyjson_mut_obj_add_str(d, im, "mimeType", mime);
    }
    if (imgs) yyjson_mut_obj_add_val(d, o, "images", imgs);
}

static void send_prompt(ya_conv *t, const char *text, const ya_files *files) {
    pi_sess *s = sess(t);
    s->error = (free(s->error), NULL);
    s->aborted = false;
    s->want_point = true;
    if (text && !strncmp(text, "/compact", 8) && (!text[8] || text[8] == ' ')) {   /* the terminal's command, ours here */
        yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *o = yyjson_mut_obj(d);
        const char *more = text + 8;
        while (*more == ' ') more++;
        if (*more) yyjson_mut_obj_add_strcpy(d, o, "customInstructions", more);
        s->want_point = false;
        s->compacting = true;
        s->compact_req = send_cmd(s, d, o, "compact");
        s->in_turn = true;
        YA->ev_turn_started(t);
        return;
    }
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o = yyjson_mut_obj(d);
    yb_buf body = { 0 };
    yb_buf_puts(&body, text ? text : "");
    add_images(d, o, &body, files);
    yyjson_mut_obj_add_strcpy(d, o, "message", body.p ? body.p : "");
    yb_buf_free(&body);
    s->prompt_req = send_cmd(s, d, o, "prompt");
    s->in_turn = true;
    YA->ev_turn_started(t);
}

/* ---- options ---- */

/* the model's "provider/id" */
static char *model_value(yyjson_val *m) {
    const char *p = ya_jstr(m, "provider"), *id = ya_jstr(m, "id");
    return id ? (p ? yb_printf("%s/%s", p, id) : yb_strdup(id)) : NULL;
}

static void emit_config(ya_conv *t) {
    pi_sess *s = sess(t);
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *arr = yyjson_mut_arr(d);
    yyjson_doc *md = s->models_json ? yyjson_read(s->models_json, strlen(s->models_json), 0) : NULL;
    if (yyjson_arr_size(yyjson_doc_get_root(md))) {
        yyjson_mut_val *mo = yyjson_mut_arr_add_obj(d, arr), *opts = yyjson_mut_arr(d);
        yyjson_mut_obj_add_str(d, mo, "id", "model");
        yyjson_mut_obj_add_str(d, mo, "name", YB_T("core-model"));
        yyjson_mut_obj_add_str(d, mo, "category", "model");
        yyjson_mut_obj_add_str(d, mo, "type", "select");
        yyjson_mut_obj_add_strcpy(d, mo, "currentValue", s->model ? s->model : "");
        size_t i, n;
        yyjson_val *m;
        int k = 0;
        yyjson_arr_foreach(yyjson_doc_get_root(md), i, n, m) {
            char *v = model_value(m);
            if (!v || k++ >= PI_MODELS) { free(v); continue; }
            yyjson_mut_val *x = yyjson_mut_arr_add_obj(d, opts);
            yyjson_mut_obj_add_strcpy(d, x, "value", v);
            yyjson_mut_obj_add_strcpy(d, x, "name", ya_jstr(m, "name") ? ya_jstr(m, "name") : v);
            if (ya_jstr(m, "provider")) yyjson_mut_obj_add_strcpy(d, x, "description", ya_jstr(m, "provider"));
            free(v);
        }
        yyjson_mut_obj_add_val(d, mo, "options", opts);
    }
    yyjson_doc_free(md);
    yyjson_doc *ld = s->levels_json ? yyjson_read(s->levels_json, strlen(s->levels_json), 0) : NULL;
    yyjson_val *levels = yyjson_doc_get_root(ld);
    bool only_off = yyjson_arr_size(levels) == 1 && yyjson_equals_str(yyjson_arr_get_first(levels), "off");
    if (yyjson_arr_size(levels) && !only_off) {   /* ["off"]: a model that does not think, no picker */
        yyjson_mut_val *lo = yyjson_mut_arr_add_obj(d, arr), *opts = yyjson_mut_arr(d);
        yyjson_mut_obj_add_str(d, lo, "id", "thought_level");
        yyjson_mut_obj_add_str(d, lo, "name", YB_T("core-thought-level"));
        yyjson_mut_obj_add_str(d, lo, "category", "thought_level");
        yyjson_mut_obj_add_str(d, lo, "type", "select");
        yyjson_mut_obj_add_strcpy(d, lo, "currentValue", s->level ? s->level : "");
        size_t i, n;
        yyjson_val *l;
        yyjson_arr_foreach(levels, i, n, l) {
            const char *lv = yyjson_get_str(l);
            if (!lv) continue;
            const char *nm = ya_effort_name(lv);
            yyjson_mut_val *x = yyjson_mut_arr_add_obj(d, opts);
            yyjson_mut_obj_add_strcpy(d, x, "value", lv);
            yyjson_mut_obj_add_strcpy(d, x, "name", nm ? nm : lv);
        }
        yyjson_mut_obj_add_val(d, lo, "options", opts);
    }
    yyjson_doc_free(ld);
    yyjson_mut_doc_set_root(d, arr);
    char *json = yyjson_mut_write(d, 0, NULL);
    yyjson_mut_doc_free(d);
    YA->ev_config(t, json);
    free(json);
}

/* the model object get_state or set_model gave: the current one, its window */
static void take_model(pi_sess *s, yyjson_val *m) {
    char *v = model_value(m);
    if (v) { free(s->model); s->model = v; }
    int w = ya_jcount(yyjson_get_num(yyjson_obj_get(m, "contextWindow")));
    if (w > 0) s->window = w;
}

/* ---- tools ---- */

/* pi's tool and its arguments in Claude Code's names (read -> Read {file_path}), so its rows and cards are drawn as
 * Claude's are (tooldetail.c, import.c's titles). NULL: a tool of its own, as it is */
static const char *claude_name(const char *name, yyjson_val *args) {
    if (!name) return NULL;
    if (!strcmp(name, "bash")) return "Bash";
    if (!strcmp(name, "read")) return "Read";
    if (!strcmp(name, "write")) return "Write";
    if (!strcmp(name, "edit")) return yyjson_arr_size(yyjson_obj_get(args, "edits")) == 1 ? "Edit" : "MultiEdit";
    if (!strcmp(name, "grep")) return "Grep";
    if (!strcmp(name, "find")) return "Glob";
    if (!strcmp(name, "ls")) return "LS";
    return NULL;
}

static yyjson_doc *claude_input(const char *cname, yyjson_val *args) {
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o = yyjson_mut_obj(d);
    const char *path = ya_jstr(args, "path");
    if (!strcmp(cname, "Bash")) { if (ya_jstr(args, "command")) yyjson_mut_obj_add_strcpy(d, o, "command", ya_jstr(args, "command")); }
    else if (!strcmp(cname, "Read") || !strcmp(cname, "Write") || !strcmp(cname, "Edit") || !strcmp(cname, "MultiEdit")) {
        if (path) yyjson_mut_obj_add_strcpy(d, o, "file_path", path);
        yyjson_val *v;
        if ((v = yyjson_obj_get(args, "offset")) && yyjson_is_num(v)) yyjson_mut_obj_add_int(d, o, "offset", (int64_t)yyjson_get_num(v));
        if ((v = yyjson_obj_get(args, "limit")) && yyjson_is_num(v)) yyjson_mut_obj_add_int(d, o, "limit", (int64_t)yyjson_get_num(v));
        if (ya_jstr(args, "content")) yyjson_mut_obj_add_strcpy(d, o, "content", ya_jstr(args, "content"));
        yyjson_val *edits = yyjson_obj_get(args, "edits"), *e;
        size_t i, n;
        if (!strcmp(cname, "Edit")) {
            e = yyjson_arr_get_first(edits);
            if (ya_jstr(e, "oldText")) yyjson_mut_obj_add_strcpy(d, o, "old_string", ya_jstr(e, "oldText"));
            if (ya_jstr(e, "newText")) yyjson_mut_obj_add_strcpy(d, o, "new_string", ya_jstr(e, "newText"));
        } else if (!strcmp(cname, "MultiEdit")) {
            yyjson_mut_val *list = yyjson_mut_arr(d);
            yyjson_arr_foreach(edits, i, n, e) {
                yyjson_mut_val *x = yyjson_mut_arr_add_obj(d, list);
                if (ya_jstr(e, "oldText")) yyjson_mut_obj_add_strcpy(d, x, "old_string", ya_jstr(e, "oldText"));
                if (ya_jstr(e, "newText")) yyjson_mut_obj_add_strcpy(d, x, "new_string", ya_jstr(e, "newText"));
            }
            yyjson_mut_obj_add_val(d, o, "edits", list);
        }
    } else {   /* Grep, Glob, LS: the same names */
        if (ya_jstr(args, "pattern")) yyjson_mut_obj_add_strcpy(d, o, "pattern", ya_jstr(args, "pattern"));
        if (path) yyjson_mut_obj_add_strcpy(d, o, "path", path);
        if (ya_jstr(args, "glob")) yyjson_mut_obj_add_strcpy(d, o, "glob", ya_jstr(args, "glob"));
    }
    yyjson_mut_doc_set_root(d, o);
    yyjson_doc *im = yyjson_mut_doc_imut_copy(d, NULL);
    yyjson_mut_doc_free(d);
    return im;
}

static char *result_text(yyjson_val *result) {
    yb_buf b = { 0 };
    size_t i, n;
    yyjson_val *c;
    yyjson_arr_foreach(yyjson_obj_get(result, "content"), i, n, c) {
        const char *x = ya_jstr(c, "type") && !strcmp(ya_jstr(c, "type"), "text") ? ya_jstr(c, "text") : NULL;
        if (x) { if (b.len) yb_buf_puts(&b, "\n"); yb_buf_puts(&b, x); }
    }
    return b.p ? yb_buf_take(&b) : NULL;
}

static int tool_slot(pi_sess *s, const char *id, bool make) {
    if (!id || strlen(id) >= PI_ID_MAX) return -1;
    int free_at = -1;
    for (int i = 0; i < PI_TOOLS; i++) {
        if (!strcmp(s->tools[i].id, id)) return i;
        if (!s->tools[i].id[0] && free_at < 0) free_at = i;
    }
    if (!make || free_at < 0) return -1;
    yb_snprintf(s->tools[free_at].id, PI_ID_MAX, "%s", id);
    s->tools[free_at].seen = 0;
    return free_at;
}

static void on_tool_start(ya_conv *t, yyjson_val *ev) {
    pi_sess *s = sess(t);
    const char *id = ya_jstr(ev, "toolCallId"), *name = ya_jstr(ev, "toolName");
    yyjson_val *args = yyjson_obj_get(ev, "args");
    const char *cname = claude_name(name, args);
    yyjson_doc *cin = cname ? claude_input(cname, args) : NULL;
    yyjson_val *in = cin ? yyjson_doc_get_root(cin) : args;
    const char *shown = cname ? cname : name ? name : "tool";
    char *title = ya_claude_tool_title(YA->thread_cwd(t), shown, in);
    char *input = ya_jwrite(args);
    YA->ev_tool(t, id, title, ya_claude_tool_kind(cname ? cname : !strcmp(shown, "Agent") ? "Agent" : NULL), YA_TS_RUNNING, input, NULL);
    char *det = cname ? ya_detail_claude_use(cname, in, YA->thread_cwd(t)) : NULL;
    if (det) YA->ev_tool_detail(t, id, det);
    free(det);
    free(title);
    free(input);
    yyjson_doc_free(cin);
    tool_slot(s, id, true);
}

/* the output so far (pi 1.9.0's bash: each update has all of it): what is new passed on */
static void on_tool_update(ya_conv *t, yyjson_val *ev) {
    pi_sess *s = sess(t);
    const char *id = ya_jstr(ev, "toolCallId");
    int k = tool_slot(s, id, false);
    if (k < 0) return;
    char *text = result_text(yyjson_obj_get(ev, "partialResult"));
    size_t n = text ? strlen(text) : 0;
    if (n > s->tools[k].seen) YA->ev_tool_output(t, id, text + s->tools[k].seen, n - s->tools[k].seen);
    if (n >= s->tools[k].seen) s->tools[k].seen = n;   /* (shorter: another text, not shown live; its end has it whole) */
    free(text);
}

static void on_tool_end(ya_conv *t, yyjson_val *ev) {
    pi_sess *s = sess(t);
    const char *id = ya_jstr(ev, "toolCallId");
    int k = tool_slot(s, id, false);
    if (k >= 0) s->tools[k].id[0] = 0;
    yyjson_val *result = yyjson_obj_get(ev, "result");
    char *out = result_text(result);
    bool err = yyjson_get_bool(yyjson_obj_get(ev, "isError"));
    YA->ev_tool(t, id, NULL, NULL, err ? YA_TS_FAILED : YA_TS_DONE, NULL, out ? out : "");
    yyjson_val *sc = yyjson_obj_get(result, "structuredContent"), *code = yyjson_obj_get(sc, "exit_code");
    yyjson_val *ms = yyjson_obj_get(ev, "durationMs");
    if (yyjson_is_num(code) || yyjson_is_num(ms)) {   /* a command's exit and time, into its detail */
        char det[160];
        if (yyjson_is_num(code) && yyjson_is_num(ms))
            yb_snprintf(det, sizeof det, "{\"v\":1,\"cmd\":{\"exit\":%d,\"ms\":%lld}}", (int)yyjson_get_num(code), (long long)yyjson_get_num(ms));
        else if (yyjson_is_num(code)) yb_snprintf(det, sizeof det, "{\"v\":1,\"cmd\":{\"exit\":%d}}", (int)yyjson_get_num(code));
        else yb_snprintf(det, sizeof det, "{\"v\":1,\"cmd\":{\"ms\":%lld}}", (long long)yyjson_get_num(ms));
        if (ya_jstr(yyjson_obj_get(ev, "args"), "command")) YA->ev_tool_detail(t, id, det);   /* (a command's only) */
    }
    free(out);
}

/* ---- extensions' dialogs ---- */

static char *strip_ansi(const char *s) {
    if (!s) return NULL;
    yb_buf b = { 0 };
    for (const char *p = s; *p && b.len < PI_NOTE_MAX; p++) {
        if (*p == 0x1b) {   /* ESC [ ... final byte */
            if (p[1] == '[') { p += 2; while (*p && !(*p >= 0x40 && *p <= 0x7e)) p++; if (!*p) break; }
            continue;
        }
        char c[2] = { *p, 0 };
        yb_buf_puts(&b, c);
    }
    if (!b.p) return yb_strdup("");
    size_t n = yb_utf8_cut(b.p, b.len, PI_NOTE_MAX);
    b.p[n] = 0;
    return yb_buf_take(&b);
}

static void ui_respond(pi_sess *s, const char *id, const char *key, const char *value, int confirmed) {
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o = yyjson_mut_obj(d);
    yyjson_mut_obj_add_str(d, o, "type", "extension_ui_response");
    yyjson_mut_obj_add_strcpy(d, o, "id", id);
    if (key && value) yyjson_mut_obj_add_strcpy(d, o, key, value);
    else if (confirmed >= 0) yyjson_mut_obj_add_bool(d, o, "confirmed", confirmed != 0);
    else yyjson_mut_obj_add_bool(d, o, "cancelled", true);
    yyjson_mut_doc_set_root(d, o);
    ya_rpc_send(s->rpc, d);
}

static void on_dialog(ya_conv *t, yyjson_val *ev, const char *id, const char *method) {
    pi_sess *s = sess(t);
    int k = -1;
    for (int i = 0; i < PI_DIALOGS && k < 0; i++) if (!s->dialogs[i].id[0]) k = i;
    if (k < 0 || strlen(id) >= PI_ID_MAX) { ui_respond(s, id, NULL, NULL, -1); return; }   /* too many at once: cancelled */
    bool confirm = !strcmp(method, "confirm"), select = !strcmp(method, "select");
    const char *title = ya_jstr(ev, "title"), *message = ya_jstr(ev, "message");
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *qs = yyjson_mut_arr(d), *q = yyjson_mut_arr_add_obj(d, qs), *opts = yyjson_mut_arr(d);
    yyjson_mut_obj_add_str(d, q, "id", "q");
    char *text = message && *message ? yb_printf("%s\n\n%s", title ? title : "", message) : yb_strdup(title ? title : YB_T("core-question"));
    yyjson_mut_obj_add_strcpy(d, q, "question", text);
    free(text);
    if (select) {
        size_t i, n;
        yyjson_val *o;
        yyjson_arr_foreach(yyjson_obj_get(ev, "options"), i, n, o)
            if (yyjson_is_str(o)) { yyjson_mut_val *x = yyjson_mut_arr_add_obj(d, opts); yyjson_mut_obj_add_strcpy(d, x, "label", yyjson_get_str(o)); }
    } else if (confirm) {
        yyjson_mut_val *y = yyjson_mut_arr_add_obj(d, opts), *no = yyjson_mut_arr_add_obj(d, opts);
        yyjson_mut_obj_add_str(d, y, "label", YB_T("core-pi-yes"));
        yyjson_mut_obj_add_str(d, no, "label", YB_T("core-pi-no"));
    }
    yyjson_mut_obj_add_val(d, q, "options", opts);
    yyjson_mut_obj_add_bool(d, q, "isOther", !select && !confirm);   /* input, editor: typed */
    yyjson_mut_doc_set_root(d, qs);
    yyjson_doc *im = yyjson_mut_doc_imut_copy(d, NULL);
    yyjson_mut_doc_free(d);
    char *token = yb_printf("x%s\x1f%s", method, id);   /* the method, then pi's id: drv_answer's */
    ya_item *it = YA->ev_question(t, yyjson_doc_get_root(im), !select && !confirm, token);
    free(token);
    yyjson_doc_free(im);
    if (!it || (*YA->i_resolved(it))) return;   /* (answered at once: a bot's auto mode does not answer questions, but be safe) */
    yb_snprintf(s->dialogs[k].id, PI_ID_MAX, "%s", id);
    double ms = yyjson_get_num(yyjson_obj_get(ev, "timeout"));
    s->dialogs[k].until = ms > 0 ? yb_now() + ms / 1000.0 : 0;
    s->dialogs[k].seq = (*YA->i_seq(it));
}

/* a dialog past its timeout: pi gave up on it by itself (it does not say so), its card expired */
static void dialogs_expire(ya_conv *t) {
    pi_sess *s = sess(t);
    double now = yb_now();
    for (int k = 0; k < PI_DIALOGS; k++) {
        if (!s->dialogs[k].id[0] || !s->dialogs[k].until || now < s->dialogs[k].until) continue;
        s->dialogs[k].id[0] = 0;
        ya_item *it = YA->item_get(t, s->dialogs[k].seq);
        if (!it || (*YA->i_resolved(it))) continue;
        (*YA->i_resolved(it)) = 2;
        yb_replace(&(*YA->i_output(it)), "Expired");
        free((*YA->i_token(it)));
        (*YA->i_token(it)) = NULL;
        YA->item_emit(t, it);
        YA->permission_settled(t);
    }
}

static void on_extension(ya_conv *t, yyjson_val *ev) {
    const char *method = ya_jstr(ev, "method"), *id = ya_jstr(ev, "id");
    if (!method) return;
    if (id && (!strcmp(method, "select") || !strcmp(method, "confirm") || !strcmp(method, "input") || !strcmp(method, "editor"))) {
        on_dialog(t, ev, id, method);
    } else if (!strcmp(method, "notify")) {   /* a warning, an error: a note; info (extensions say one each turn): the log */
        const char *kind = ya_jstr(ev, "notifyType");
        char *m = strip_ansi(ya_jstr(ev, "message"));
        if (kind && (!strcmp(kind, "warning") || !strcmp(kind, "error")) && m && *m) YA->add_note(t, YA_IT_INFO, m);
        else if (m && *m) fprintf(stderr, "%s core: pi says: %s\n", YB_APP.id, m);
        free(m);
    }
    /* setStatus, setWidget, setTitle, set_editor_text: a terminal's, not drawn here */
}

/* ---- events ---- */

static void turn_end(ya_conv *t, bool aborted) {
    pi_sess *s = sess(t);
    if (!s->in_turn) return;
    s->in_turn = false;
    s->compacting = false;
    if (s->stats_req == 0) s->stats_req = simple(s, "get_session_stats");   /* the context it fills now */
    if (aborted || s->aborted) YA->ev_turn_ended(t, "cancelled", NULL);
    else if (s->error) YA->ev_turn_ended(t, NULL, s->error);
    else YA->ev_turn_ended(t, "end_turn", NULL);
}

static void on_message_end(ya_conv *t, yyjson_val *msg) {
    pi_sess *s = sess(t);
    const char *role = ya_jstr(msg, "role");
    if (!role) return;
    if (!strcmp(role, "user") && s->want_point) {   /* this turn's message: its entry, where a rollback goes back to (G8) */
        s->want_point = false;
        if (!s->points_req) s->points_req = simple(s, "get_fork_messages");
        return;
    }
    if (strcmp(role, "assistant")) return;
    const char *stop = ya_jstr(msg, "stopReason");
    if (stop && !strcmp(stop, "error")) yb_replace(&s->error, ya_jstr(msg, "errorMessage") ? ya_jstr(msg, "errorMessage") : YB_T("core-prompt-failed"));
    else if (stop && !strcmp(stop, "aborted")) s->aborted = true;
    else if (stop) { free(s->error); s->error = NULL; }
    yyjson_val *u = yyjson_obj_get(msg, "usage");   /* J54: this reply's */
    if (u) {
        ya_spent sp = YA_SPENT_NONE;
        sp.in = (int64_t)yyjson_get_num(yyjson_obj_get(u, "input"));
        sp.out = (int64_t)yyjson_get_num(yyjson_obj_get(u, "output"));
        sp.cache_read = (int64_t)yyjson_get_num(yyjson_obj_get(u, "cacheRead"));
        sp.cache_write = (int64_t)yyjson_get_num(yyjson_obj_get(u, "cacheWrite"));
        yyjson_val *cost = yyjson_obj_get(yyjson_obj_get(u, "cost"), "total");
        if (yyjson_is_num(cost) && yyjson_get_num(cost) > 0) sp.usd = yyjson_get_num(cost);
        if (sp.in >= 0 && sp.out >= 0 && sp.cache_read >= 0 && sp.cache_write >= 0 && ya_spent_tokens(&sp) > 0) YA->ev_spent(t, &sp);
    }
}

static void on_update(ya_conv *t, yyjson_val *ev) {
    pi_sess *s = sess(t);
    yyjson_val *a = yyjson_obj_get(ev, "assistantMessageEvent");
    const char *type = ya_jstr(a, "type");
    if (!type) return;
    bool thought = !strcmp(type, "thinking_delta");
    if (thought || !strcmp(type, "text_delta")) {
        const char *delta = ya_jstr(a, "delta");
        char mid[48];
        yb_snprintf(mid, sizeof mid, "pi%d.%d", s->msg_no, (int)yyjson_get_num(yyjson_obj_get(a, "contentIndex")));
        if (delta && *delta) YA->ev_text(t, thought, mid, delta, strlen(delta));
    }
}

static void on_compaction(ya_conv *t, yyjson_val *ev, bool end) {
    const char *reason = ya_jstr(ev, "reason");
    const char *trigger = reason && !strcmp(reason, "manual") ? "manual" : "auto";
    if (!end) { YA->ev_compact(t, 0, trigger, 0, 0); return; }
    yyjson_val *r = yyjson_obj_get(ev, "result");
    if (!r) { YA->ev_compact(t, 2, trigger, 0, 0); return; }
    YA->ev_compact(t, 1, trigger, ya_jcount(yyjson_get_num(yyjson_obj_get(r, "tokensBefore"))),
                  ya_jcount(yyjson_get_num(yyjson_obj_get(r, "estimatedTokensAfter"))));
}

static void on_event(ya_conv *t, const char *type, yyjson_val *ev) {
    pi_sess *s = sess(t);
    if (!strcmp(type, "agent_start")) {
        if (!s->in_turn && s->phase == PH_READY) { s->in_turn = true; YA->ev_turn_unasked(t); }   /* G11: one it began itself */
    } else if (!strcmp(type, "message_start")) {
        if (!strcmp(ya_jstr(yyjson_obj_get(ev, "message"), "role") ? ya_jstr(yyjson_obj_get(ev, "message"), "role") : "", "assistant")) s->msg_no++;
    } else if (!strcmp(type, "message_update")) {
        on_update(t, ev);
    } else if (!strcmp(type, "message_end")) {
        on_message_end(t, yyjson_obj_get(ev, "message"));
    } else if (!strcmp(type, "tool_execution_start")) {
        on_tool_start(t, ev);
    } else if (!strcmp(type, "tool_execution_update")) {
        on_tool_update(t, ev);
    } else if (!strcmp(type, "tool_execution_end")) {
        on_tool_end(t, ev);
    } else if (!strcmp(type, "agent_settled")) {
        turn_end(t, yyjson_get_bool(yyjson_obj_get(ev, "aborted")));
    } else if (!strcmp(type, "auto_retry_start")) {
        free(s->error); s->error = NULL;   /* it tries again: the failure is not the turn's end */
    } else if (!strcmp(type, "compaction_start")) {
        on_compaction(t, ev, false);
    } else if (!strcmp(type, "compaction_end")) {
        on_compaction(t, ev, true);
    } else if (!strcmp(type, "session_info_changed")) {
        if (ya_jstr(ev, "name")) YA->ev_title(t, ya_jstr(ev, "name"));
    } else if (!strcmp(type, "thinking_level_changed")) {
        if (ya_jstr(ev, "level")) { yb_replace(&s->level, ya_jstr(ev, "level")); emit_config(t); }
    } else if (!strcmp(type, "extension_ui_request")) {
        on_extension(t, ev);
    } else if (!strcmp(type, "extension_error")) {
        char *m = yb_printf("%s: %s", ya_jstr(ev, "extensionPath") ? ya_jstr(ev, "extensionPath") : "extension", ya_jstr(ev, "error") ? ya_jstr(ev, "error") : "");
        char *clean = strip_ansi(m);
        YA->add_note(t, YA_IT_INFO, clean);
        free(clean);
        free(m);
    }
    /* turn_start, turn_end, agent_end, queue_update, entry_appended, auto_retry_end, ...: nothing to do */
}

/* ---- responses ---- */

static void send_held(ya_conv *t) {
    pi_sess *s = sess(t);
    if (!s->pending) { YA->ev_ready(t); return; }
    char *p = s->pending;
    ya_files *f = s->pending_files;
    s->pending = NULL;
    s->pending_files = NULL;
    send_prompt(t, p, f);
    free(p);
    ya_files_free(f);
}

static void on_state(ya_conv *t, yyjson_val *data) {
    pi_sess *s = sess(t);
    const char *file = ya_jstr(data, "sessionFile"), *sid = ya_jstr(data, "sessionId");
    if (file || sid) YA->ev_session(t, file ? file : sid);   /* --session takes the file wherever the thread's folder is */
    take_model(s, yyjson_obj_get(data, "model"));
    if (ya_jstr(data, "thinkingLevel")) yb_replace(&s->level, ya_jstr(data, "thinkingLevel"));
    if (ya_jstr(data, "sessionName") && (!(*YA->c_title(t)) || !*(*YA->c_title(t)))) YA->ev_title(t, ya_jstr(data, "sessionName"));
    if (!s->levels_req) s->levels_req = simple(s, "get_available_thinking_levels");
    if (s->phase == PH_START && s->fork_at) {   /* G8: back to the turn kept first */
        yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *o = yyjson_mut_obj(d);
        yyjson_mut_obj_add_strcpy(d, o, "entryId", s->fork_at);
        s->phase = PH_FORK;
        s->fork_req = send_cmd(s, d, o, "fork");
        ya_rpc_expect(s->rpc, "fork", 30);
        return;
    }
    if (s->phase != PH_READY) {
        s->phase = PH_READY;
        if ((*YA->c_rename_pending(t))) YA->rename_flush(t);
        send_held(t);
    }
}

static void on_response(ya_conv *t, int64_t id, yyjson_val *msg) {
    pi_sess *s = sess(t);
    bool ok = yyjson_get_bool(yyjson_obj_get(msg, "success"));
    yyjson_val *data = yyjson_obj_get(msg, "data");
    const char *err = ya_jstr(msg, "error");
    if (id == s->state_req) {
        s->state_req = 0;
        if (!ok) { YA->ev_turn_ended(t, NULL, err ? err : YB_T("core-session-failed")); ya_rpc_kill(s->rpc); return; }
        on_state(t, data);
    } else if (id == s->fork_req) {
        s->fork_req = 0;
        bool done = ok && !yyjson_get_bool(yyjson_obj_get(data, "cancelled"));
        free(s->fork_at);
        s->fork_at = NULL;
        free((*YA->c_resume_at(t)));
        (*YA->c_resume_at(t)) = NULL;
        YA->save_resume(t);
        if (s->fork_now) { s->fork_now = false; YA->rollback_answered(t, done); }
        else if (!done) YA->add_note(t, YA_IT_INFO, err ? err : YB_T("core-pi-fork-failed"));
        if (s->phase == PH_FORK) s->phase = PH_START;   /* the new session's file: get_state, then the message */
        s->state_req = simple(s, "get_state");
    } else if (id == s->models_req) {
        s->models_req = 0;
        yyjson_val *models = yyjson_obj_get(data, "models");
        if (ok && yyjson_is_arr(models)) {
            free(s->models_json);
            s->models_json = yyjson_val_write(models, 0, NULL);
            emit_config(t);
        }
    } else if (id == s->levels_req) {
        s->levels_req = 0;
        yyjson_val *levels = yyjson_obj_get(data, "levels");
        if (ok && yyjson_is_arr(levels)) { free(s->levels_json); s->levels_json = yyjson_val_write(levels, 0, NULL); }
        emit_config(t);
    } else if (id == s->model_req) {
        s->model_req = 0;
        if (ok) { take_model(s, data); if (!s->levels_req) s->levels_req = simple(s, "get_available_thinking_levels"); }
        else YA->add_note(t, YA_IT_INFO, err ? err : YB_T("core-setting-rejected"));
        free(s->want_model); s->want_model = NULL;
        emit_config(t);
    } else if (id == s->level_req) {
        s->level_req = 0;
        if (ok && s->want_level) { free(s->level); s->level = s->want_level; s->want_level = NULL; }
        else if (!ok) YA->add_note(t, YA_IT_INFO, err ? err : YB_T("core-setting-rejected"));
        free(s->want_level); s->want_level = NULL;
        emit_config(t);
    } else if (id == s->cmds_req) {
        s->cmds_req = 0;
        yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *arr = yyjson_mut_arr(d);
        ya_cmd_add(d, arr, "compact", YB_T("core-cmd-compact"), NULL, "builtin");
        size_t i, n;
        yyjson_val *c;
        yyjson_arr_foreach(yyjson_obj_get(data, "commands"), i, n, c) {
            const char *name = ya_jstr(c, "name"), *src = ya_jstr(c, "source");
            if (!name || !strcmp(name, "compact")) continue;
            ya_cmd_add(d, arr, name, ya_jstr(c, "description"), NULL, !strncmp(name, "skill:", 6) ? "skill" : src && !strcmp(src, "extension") ? "plugin" : "builtin");
        }
        yyjson_mut_doc_set_root(d, arr);
        char *cmds = yyjson_mut_write(d, 0, NULL);
        yyjson_mut_doc_free(d);
        YA->ev_commands(t, cmds);
        free(cmds);
    } else if (id == s->stats_req) {
        s->stats_req = 0;
        yyjson_val *cu = yyjson_obj_get(data, "contextUsage");
        int used = ya_jcount(yyjson_get_num(yyjson_obj_get(cu, "tokens")));
        int size = ya_jcount(yyjson_get_num(yyjson_obj_get(cu, "contextWindow")));
        if (size <= 0) size = s->window;
        double cost = yyjson_get_num(yyjson_obj_get(data, "cost"));
        char *ctext = cost > 0 ? yb_printf("%.2f USD", cost) : NULL;
        if (ok && used > 0 && size > 0) YA->ev_usage(t, used, size, ctext);   /* (null after a compaction: kept as it was) */
        free(ctext);
    } else if (id == s->points_req) {   /* the last message's entry: this turn's (G8) */
        s->points_req = 0;
        yyjson_val *last = yyjson_arr_get_last(yyjson_obj_get(data, "messages"));
        if (ok && ya_jstr(last, "entryId")) YA->ev_resume_point(t, ya_jstr(last, "entryId"));
    } else if (id == s->prompt_req) {
        s->prompt_req = 0;
        const char *disp = ya_jstr(data, "disposition");
        if (!ok) { s->in_turn = false; s->want_point = false; YA->ev_turn_ended(t, NULL, err ? err : YB_T("core-prompt-failed")); }
        else if (disp && !strcmp(disp, "handled")) { s->in_turn = false; s->want_point = false; YA->ev_turn_ended(t, "end_turn", NULL); }   /* an extension's command */
    } else if (id == s->compact_req) {
        s->compact_req = 0;
        if (!ok) YA->ev_compact(t, 2, "manual", 0, 0);
        else YA->ev_compact(t, 1, "manual", ya_jcount(yyjson_get_num(yyjson_obj_get(data, "tokensBefore"))),
                           ya_jcount(yyjson_get_num(yyjson_obj_get(data, "estimatedTokensAfter"))));
        if (s->in_turn) {
            s->in_turn = false;
            s->stats_req = s->stats_req ? s->stats_req : simple(s, "get_session_stats");
            YA->ev_turn_ended(t, ok ? "end_turn" : NULL, ok ? NULL : err ? err : YB_T("core-prompt-failed"));
        }
    } else if (id == s->steer_req) {
        s->steer_req = 0;
        if (!ok && s->steer_text) YA->ev_steer_failed(t, s->steer_text);   /* the turn had ended: the core queues it first */
        free(s->steer_text);
        s->steer_text = NULL;
    } else if (id == s->abort_req) {
        s->abort_req = 0;
    }
}

static void on_message(ya_rpc *r, yyjson_val *msg, void *u) {
    (void)r;
    ya_conv *t = u;
    if (!t || !(*YA->c_drv(t))) return;
    const char *type = ya_jstr(msg, "type");
    if (!type) return;
    dialogs_expire(t);
    if (!strcmp(type, "response")) {
        const char *id = ya_jstr(msg, "id");
        if (id && id[0] == 'y') on_response(t, strtoll(id + 1, NULL, 10), msg);
        else if (!yyjson_get_bool(yyjson_obj_get(msg, "success"))) fprintf(stderr, "%s core: pi: %s\n", YB_APP.id, ya_jstr(msg, "error") ? ya_jstr(msg, "error") : "an error");
        return;
    }
    on_event(t, type, msg);
}

static void free_sess(pi_sess *s) {
    free(s->pending);
    ya_files_free(s->pending_files);
    free(s->fork_at);
    free(s->error);
    free(s->model); free(s->level); free(s->want_model); free(s->want_level);
    free(s->models_json); free(s->levels_json);
    free(s->steer_text);
    free(s);
}

static bool start(ya_conv *t);

static void on_agent_exit(ya_rpc *r, int64_t status, const char *tail, void *u) {
    (void)r;
    ya_conv *t = u;
    if (!t) return;   /* shut down on purpose */
    pi_sess *s = sess(t);
    (*YA->c_drv(t)) = NULL;
    YA->config_keep(t);   /* G7 */
    YA->agent_gone(t);    /* G9 */
    bool was_busy = (*YA->c_status(t)) == YA_TH_RUNNING || (*YA->c_status(t)) == YA_TH_STARTING;
    bool opening = s->phase != PH_READY;
    char *held = s->pending;
    ya_files *held_files = s->pending_files;
    s->pending = NULL;
    s->pending_files = NULL;
    free_sess(s);
    if (YA->quitting()) { free(held); ya_files_free(held_files); return; }
    if (opening && (*YA->c_session(t)) && tail && strstr(tail, "No session found")) {   /* G3: its session file is gone: a new one, told the conversation */
        char *text = held ? YA->session_lost(t, YB_T("core-session-reopen-failed")) : NULL;
        free((*YA->c_session(t)));
        (*YA->c_session(t)) = NULL;
        YA->save_thread(t);
        free(held);
        if (text && start(t)) { sess(t)->pending = text; sess(t)->pending_files = held_files; }
        else { free(text); ya_files_free(held_files); if (was_busy && !text) YA->ev_turn_ended(t, NULL, YB_T("core-session-reopen-failed")); }
        return;
    }
    free(held);
    ya_files_free(held_files);
    if (!was_busy) return;
    char code[24], *more = tail && *tail ? yb_printf("\n\n%s", tail) : NULL;
    yb_snprintf(code, sizeof code, "%lld", (long long)status);
    char *e = yb_t("core-agent-exited", code, more ? more : "");
    free(more);
    YA->ev_turn_ended(t, NULL, e);
    free(e);
}

static const ya_rpc_handlers RPC = { on_message, on_agent_exit, NULL };

static void argv_add(char ***argv, int *n, const char *a, const char *b) {
    *argv = realloc(*argv, sizeof(char *) * (size_t)(*n + 3));
    if (!*argv) abort();
    (*argv)[(*n)++] = yb_strdup(a);
    if (b) (*argv)[(*n)++] = yb_strdup(b);
    (*argv)[*n] = NULL;
}

static bool start(ya_conv *t) {
    const ya_agent *a = YA->agent_find((*YA->c_agent(t)));
    char *err = NULL;
    char **argv = a ? YA->agent_argv(a, &err) : NULL;
    if (!argv) { YA->ev_turn_ended(t, NULL, err ? err : YB_T("core-unknown-agent")); free(err); return false; }
    pi_sess *s = calloc(1, sizeof *s);
    if (!s) abort();
    (*YA->c_drv(t)) = s;
    int n = 0;
    while (argv[n]) n++;
    if ((*YA->c_session(t))) argv_add(&argv, &n, "--session", (*YA->c_session(t)));
    char *model = YA->want_get(t, "model"), *level = YA->want_get(t, "thought_level");   /* J59: the draft's, read (they go once reported) */
    if (!model) model = YA->agent_start_model(a, (*YA->c_config_json(t)));
    if (model && *model) argv_add(&argv, &n, "--model", model);
    if (level && *level) argv_add(&argv, &n, "--thinking", level);
    free(model);
    free(level);
    char *bg = YA->session_instructions(t);   /* batch 8 J2: a role's background (a bot's memory with it), again on a resume (it may have changed) */
    if (bg && *bg) argv_add(&argv, &n, "--append-system-prompt", bg);
    free(bg);
    if ((*YA->c_resume_at(t))) s->fork_at = yb_strdup((*YA->c_resume_at(t)));   /* G8: a rollback made while it was not running */
    char **env = YA->agent_env(a, NULL, &err);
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
    s->phase = PH_START;
    ya_rpc_expect(s->rpc, "get_state", PI_START_SECS);   /* G5 */
    s->state_req = simple(s, "get_state");
    s->models_req = simple(s, "get_available_models");
    s->cmds_req = simple(s, "get_commands");
    return true;
}

/* ---- the driver interface ---- */

static void drv_prompt(ya_conv *t, const char *text, const ya_files *files) {
    if ((*YA->c_drv(t)) && sess(t)->phase == PH_READY && !sess(t)->in_turn) { send_prompt(t, text, files); return; }
    if (!(*YA->c_drv(t)) && !start(t)) return;
    yb_replace(&sess(t)->pending, text);
    ya_files_free(sess(t)->pending_files);
    sess(t)->pending_files = ya_files_copy(files);
}

static void drv_cancel(ya_conv *t) {
    pi_sess *s = sess(t);
    if (!s) return;
    if (s->phase != PH_READY || (!s->in_turn && s->pending)) {   /* still starting: the message is not sent at all */
        if (s->pending) {
            free(s->pending);
            s->pending = NULL;
            ya_files_free(s->pending_files);
            s->pending_files = NULL;
            YA->ev_turn_ended(t, "cancelled", NULL);
        }
        return;
    }
    if (!s->in_turn) return;
    simple(s, "clear_queue");   /* (its queue holds only messages steered in; abort would go on to them) */
    s->aborted = true;
    s->abort_req = simple(s, "abort");
}

static void drv_answer(ya_conv *t, ya_item *it, const char *option) {
    pi_sess *s = sess(t);
    if (!s || !(*YA->i_token(it)) || (*YA->i_token(it))[0] != 'x') return;
    const char *sep = strchr((*YA->i_token(it)), '\x1f');
    if (!sep) return;
    char method[16];
    yb_snprintf(method, sizeof method, "%.*s", (int)(sep - (*YA->i_token(it)) - 1), (*YA->i_token(it)) + 1);
    const char *id = sep + 1;
    for (int k = 0; k < PI_DIALOGS; k++) if (!strcmp(s->dialogs[k].id, id)) s->dialogs[k].id[0] = 0;
    yyjson_doc *ad = option && strcmp(option, YA_QUESTION_SKIP) ? YA->question_answers(it, option) : NULL;
    yyjson_val *ans = yyjson_obj_get(yyjson_doc_get_root(ad), "q");
    const char *value = yyjson_is_str(ans) ? yyjson_get_str(ans) : yyjson_get_str(yyjson_arr_get_first(ans));
    if (!value) ui_respond(s, id, NULL, NULL, -1);
    else if (!strcmp(method, "confirm")) ui_respond(s, id, NULL, NULL, !strcmp(value, YB_T("core-pi-yes")));
    else ui_respond(s, id, "value", value, -1);
    yyjson_doc_free(ad);
}

static void drv_set_config(ya_conv *t, const char *cid, const char *value) {
    pi_sess *s = sess(t);
    if (!s || s->phase != PH_READY || !value) { YA->want_put(t, cid, value); return; }   /* set at its start */
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o = yyjson_mut_obj(d);
    if (!strcmp(cid, "model")) {
        const char *sl = strchr(value, '/');
        if (sl) { yyjson_mut_obj_add_strncpy(d, o, "provider", value, (size_t)(sl - value)); yyjson_mut_obj_add_strcpy(d, o, "modelId", sl + 1); }
        else yyjson_mut_obj_add_strcpy(d, o, "modelId", value);
        yb_replace(&s->want_model, value);
        s->model_req = send_cmd(s, d, o, "set_model");
    } else if (!strcmp(cid, "thought_level")) {
        yyjson_mut_obj_add_strcpy(d, o, "level", value);
        yb_replace(&s->want_level, value);
        s->level_req = send_cmd(s, d, o, "set_thinking_level");
    } else {
        yyjson_mut_doc_free(d);
    }
}

static void drv_shutdown(ya_conv *t) {
    pi_sess *s = sess(t);
    if (!s) return;
    (*YA->c_drv(t)) = NULL;
    ya_rpc_set_user(s->rpc, NULL);
    ya_rpc_kill(s->rpc);
    free_sess(s);
}

static bool drv_can_rollback(ya_conv *t) { return !(*YA->c_handoff_turn(t)) || (*YA->c_turn(t)) > (*YA->c_handoff_turn(t)) + 1; }   /* G20: its own turns since a switch */

/* Keeps turns 1..keep: pi forks the session just before turn keep+1's message (its entry, kept as that turn's resume point),
 * a new session file; the old one stays as it was. keep 0: a new session */
static int drv_rollback(ya_conv *t, int keep) {
    if (keep == 0) {
        if ((*YA->c_drv(t))) drv_shutdown(t);
        free((*YA->c_session(t)));
        (*YA->c_session(t)) = NULL;
        YA->save_thread(t);
        return YA_ROLLBACK_DONE;
    }
    const char *at = YA->turn_resume_point(t, keep + 1);
    if (!at || !(*YA->c_session(t))) return YA_ROLLBACK_FAILED;
    pi_sess *s = sess(t);
    if (s && s->phase == PH_READY && !s->in_turn) {
        yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *o = yyjson_mut_obj(d);
        yyjson_mut_obj_add_strcpy(d, o, "entryId", at);
        s->fork_now = true;
        s->fork_req = send_cmd(s, d, o, "fork");
        ya_rpc_expect(s->rpc, "fork", 30);   /* never answered: the agent is ended, and the core goes back in a new session */
        return YA_ROLLBACK_ASKED;   /* G8: its answer decides */
    }
    if ((*YA->c_drv(t))) drv_shutdown(t);
    yb_replace(&(*YA->c_resume_at(t)), at);   /* forked first when it starts again */
    YA->save_resume(t);
    return YA_ROLLBACK_DONE;
}

/* steer: delivered after the running reply's tools, before its next call to the model (checked on 1.9.0) */
static bool drv_steer(ya_conv *t, const char *text, const ya_files *files) {
    pi_sess *s = sess(t);
    if (!s || s->phase != PH_READY || !s->in_turn || s->compacting || s->steer_req) return false;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o = yyjson_mut_obj(d);
    yb_buf body = { 0 };
    yb_buf_puts(&body, text ? text : "");
    add_images(d, o, &body, files);
    yyjson_mut_obj_add_strcpy(d, o, "message", body.p ? body.p : "");
    yb_buf_free(&body);
    yb_replace(&s->steer_text, text);
    s->steer_req = send_cmd(s, d, o, "steer");
    return true;
}

static bool drv_rename(ya_conv *t, const char *title) {
    pi_sess *s = sess(t);
    if (!s || !s->rpc || s->phase != PH_READY || !title || !*title) return false;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o = yyjson_mut_obj(d);
    yyjson_mut_obj_add_strcpy(d, o, "name", title);
    send_cmd(s, d, o, "set_session_name");
    return true;
}

const ya_driver YA_DRIVER_PI = {
    "pi", drv_prompt, drv_cancel, drv_answer, drv_set_config, drv_shutdown, drv_can_rollback, drv_rollback, drv_steer, NULL,
    drv_rename,
};
