#include "present/toolrow.h"
#include "base/util.h"
#include <stdio.h>
#include <string.h>
#include <yyjson.h>

static const char *const KIND_NAMES[YCC_TK_COUNT] = { "read", "edit", "search", "execute", "fetch", "other", "list", "agent" };

const char *ycc_tool_kind_name(int kind) { return kind >= 0 && kind < YCC_TK_COUNT ? KIND_NAMES[kind] : "other"; }

int ycc_tool_kind(const char *text, size_t n) {
    if (!text || !n) return YCC_TK_OTHER;
    size_t kn = 0;
    while (kn < n && text[kn] != '\t' && text[kn] != '\n') kn++;
    for (int k = 0; k < YCC_TK_COUNT; k++) if (strlen(KIND_NAMES[k]) == kn && !memcmp(text, KIND_NAMES[k], kn)) return k;
    if ((kn == 6 && !memcmp(text, "delete", 6)) || (kn == 4 && !memcmp(text, "move", 4))) return YCC_TK_EDIT;
    return YCC_TK_OTHER;
}

/* what a title says the tool works on: "$ make" -> "make", "Read: a.c" (one word, a colon) -> "a.c"; NULL any other */
static const char *title_object(const char *src) {
    if (src[0] == '$' && src[1] == ' ') return src + 2;
    size_t n = strcspn(src, "\n"), w = strcspn(src, ": ");
    if (w > 0 && w < 32 && w < n && src[w] == ':' && src[w + 1] == ' ') return src + w + 2;
    return NULL;
}

/* s's first line into out, cut on a character */
static void first_line(char *out, size_t cap, const char *s, size_t n) {
    size_t m = 0;
    while (m < n && s[m] != '\n') m++;
    yb_snprintf(out, cap, "%.*s", (int)(m < cap ? m : cap - 1), s);
}

static void from_detail(const char *detail, ycc_tool_row *r) {
    yyjson_doc *doc = detail && *detail ? yyjson_read(detail, strlen(detail), 0) : NULL;
    yyjson_val *d = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(d)) { yyjson_doc_free(doc); return; }
    yyjson_val *cmd = yyjson_obj_get(d, "cmd"), *v;
    const char *about = yyjson_get_str(yyjson_obj_get(d, "about"));
    if (about && *about && yyjson_get_str(yyjson_obj_get(cmd, "line"))) first_line(r->about, sizeof r->about, about, strlen(about));
    if (yyjson_is_num(v = yyjson_obj_get(cmd, "exit"))) r->exit = (int)yyjson_get_num(v);
    if (yyjson_is_num(v = yyjson_obj_get(cmd, "ms"))) r->ms = (long)yyjson_get_num(v);
    r->interrupted = yyjson_get_bool(yyjson_obj_get(cmd, "interrupted"));
    yyjson_val *rd = yyjson_obj_get(d, "read"), *se = yyjson_obj_get(d, "search"), *fe = yyjson_obj_get(d, "fetch");
    long from = (long)yyjson_get_num(yyjson_obj_get(rd, "from")), lines = (long)yyjson_get_num(yyjson_obj_get(rd, "lines")),
         total = (long)yyjson_get_num(yyjson_obj_get(rd, "total"));
    if (yyjson_get_str(yyjson_obj_get(rd, "path")) && from > 0 && lines > 0 && !(from <= 1 && total > 0 && lines >= total)) {
        r->read_from = from;
        r->read_to = from + lines - 1;
    }
    if (yyjson_is_num(v = yyjson_obj_get(se, "files"))) r->found = (long)yyjson_get_num(v);
    r->code = (int)yyjson_get_num(yyjson_obj_get(fe, "code"));
    size_t i, n;
    yyjson_val *f;
    yyjson_arr_foreach(yyjson_obj_get(d, "files"), i, n, f) {
        r->files++;
        r->added += (int)yyjson_get_num(yyjson_obj_get(f, "add"));
        r->removed += (int)yyjson_get_num(yyjson_obj_get(f, "del"));
    }
    yyjson_doc_free(doc);
}

void ycc_tool_row_of(const char *text, size_t text_n, const char *title, int status, const char *detail, ycc_tool_row *r) {
    static const char *const now_ids[YCC_TK_COUNT] = { "chat-tool-read-now", "chat-tool-edit-now", "chat-tool-search-now", "chat-tool-execute-now",
                                                       "chat-tool-fetch-now", "chat-tool-other-now", "chat-tool-list-now", "chat-tool-agent-now" };
    static const char *const done_ids[YCC_TK_COUNT] = { "chat-tool-read-done", "chat-tool-edit-done", "chat-tool-search-done", NULL,
                                                        "chat-tool-fetch-done", "chat-tool-other-done", "chat-tool-list-done", "chat-tool-agent-done" };
    memset(r, 0, sizeof *r);
    r->exit = -1;
    r->ms = -1;
    r->found = -1;
    int kind = ycc_tool_kind(text, text_n);
    const char *src = title && *title ? title : "";
    const char *obj = *src ? title_object(src) : NULL;
    if (kind == YCC_TK_OTHER && *src) obj = src;   /* "server: tool", a tool's own name: all of it is what was called */
    bool running = status == YCC_TASK_RUNNING || status == YCC_TASK_PENDING, failed = status == YCC_TASK_FAILED;
    r->kind = kind;
    r->mark = running ? 1 : failed ? 3 : status == YCC_TASK_DONE ? 2 : 0;
    r->shimmer = status == YCC_TASK_RUNNING;
    if (!*src) r->verb = running ? now_ids[kind] : done_ids[kind] ? done_ids[kind] : now_ids[kind];
    else if (!obj) first_line(r->arg, sizeof r->arg, src, strlen(src));   /* the agent's own words */
    else {
        r->verb = running ? now_ids[kind] : kind == YCC_TK_EXECUTE ? (failed ? "chat-tool-execute-failed" : NULL) : done_ids[kind];
        first_line(r->arg, sizeof r->arg, obj, strlen(obj));
    }
    if (kind == YCC_TK_AGENT && text) {   /* a sub-agent's steps: the lines after the kind */
        const char *nl = memchr(text, '\n', text_n);
        if (nl) { r->steps = 1; for (const char *q = nl + 1; q < text + text_n; q++) r->steps += *q == '\n'; }
    }
    from_detail(detail, r);
}

static const char *const PHRASES[YCC_TK_COUNT] = { "chat-tools-read", "chat-tools-edit", "chat-tools-search", "chat-tools-execute",
                                                   "chat-tools-fetch", "chat-tools-other", "chat-tools-list", "chat-tools-agent" };
const char *ycc_tools_phrase(int kind) { return kind >= 0 && kind < YCC_TK_COUNT ? PHRASES[kind] : PHRASES[YCC_TK_OTHER]; }
const int ycc_tools_order[YCC_TK_COUNT] = { YCC_TK_READ, YCC_TK_LIST, YCC_TK_SEARCH, YCC_TK_EDIT, YCC_TK_EXECUTE, YCC_TK_FETCH, YCC_TK_AGENT, YCC_TK_OTHER };
