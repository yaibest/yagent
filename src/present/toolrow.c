#include "present/toolrow.h"
#include "present/num.h"
#include "base/util.h"
#include <stdio.h>
#include <string.h>
#include <yyjson.h>

static const char *const KIND_NAMES[YA_TK_COUNT] = { "read", "edit", "search", "execute", "fetch", "other", "list", "agent" };

const char *ya_tool_kind_name(int kind) { return kind >= 0 && kind < YA_TK_COUNT ? KIND_NAMES[kind] : "other"; }

int ya_tool_kind(const char *text, size_t n) {
    if (!text || !n) return YA_TK_OTHER;
    size_t kn = 0;
    while (kn < n && text[kn] != '\t' && text[kn] != '\n') kn++;
    for (int k = 0; k < YA_TK_COUNT; k++) if (strlen(KIND_NAMES[k]) == kn && !memcmp(text, KIND_NAMES[k], kn)) return k;
    if ((kn == 6 && !memcmp(text, "delete", 6)) || (kn == 4 && !memcmp(text, "move", 4))) return YA_TK_EDIT;
    return YA_TK_OTHER;
}

/* what a title says the tool works on: "$ make" -> "make", "Read: a.c" (one word, a colon) -> "a.c"; NULL any other */
static const char *title_object(const char *src) {
    if (src[0] == '$' && src[1] == ' ') return src + 2;
    size_t n = strcspn(src, "\n"), w = strcspn(src, ": ");
    if (w > 0 && w < 32 && w < n && src[w] == ':' && src[w + 1] == ' ') return src + w + 2;
    return NULL;
}

static bool name_char(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'; }
static size_t name_span(const char *s) { size_t n = 0; while (name_char(s[n])) n++; return n; }

bool ya_mcp_name_of(const char *title, ya_mcp_name *m) {
    memset(m, 0, sizeof *m);
    if (!title) return false;
    if (!strncmp(title, "mcp__", 5)) {
        const char *server = title + 5, *mid = strstr(server, "__");
        size_t all = name_span(server);
        if (!mid || mid == server || (size_t)(mid - server) + 2 >= all) return false;   /* (within the name's own characters) */
        *m = (ya_mcp_name){ server, mid + 2, server + all, (size_t)(mid - server), all - (size_t)(mid - server) - 2 };
        return true;
    }
    /* "server: tool", two names and nothing else; a server's starts small ("Skill: commit" is a tool of the agent's own) */
    size_t s = name_span(title);
    if (!s || !(title[0] >= 'a' && title[0] <= 'z') || title[s] != ':' || title[s + 1] != ' ') return false;
    const char *tool = title + s + 2;
    size_t t = name_span(tool);
    if (!t || (tool[t] && tool[t] != '\n')) return false;
    *m = (ya_mcp_name){ title, tool, tool + t, s, t };
    return true;
}

/* s's first line into out, cut on a character */
static void first_line(char *out, size_t cap, const char *s, size_t n) {
    size_t m = 0;
    while (m < n && s[m] != '\n') m++;
    yb_snprintf(out, cap, "%.*s", (int)(m < cap ? m : cap - 1), s);
}

static void from_detail(const char *detail, ya_tool_row *r) {
    yyjson_doc *doc = detail && *detail ? yyjson_read(detail, strlen(detail), 0) : NULL;
    yyjson_val *d = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(d)) { yyjson_doc_free(doc); return; }
    yyjson_val *cmd = yyjson_obj_get(d, "cmd"), *v;
    const char *about = yyjson_get_str(yyjson_obj_get(d, "about"));
    if (about && *about && yyjson_get_str(yyjson_obj_get(cmd, "line"))) first_line(r->about, sizeof r->about, about, strlen(about));
    if (yyjson_is_num(v = yyjson_obj_get(cmd, "exit"))) r->exit = ya_int(v);
    if (yyjson_is_num(v = yyjson_obj_get(cmd, "ms"))) r->ms = (long)ya_num(v);
    r->interrupted = yyjson_get_bool(yyjson_obj_get(cmd, "interrupted"));
    yyjson_val *rd = yyjson_obj_get(d, "read"), *se = yyjson_obj_get(d, "search"), *fe = yyjson_obj_get(d, "fetch");
    long from = (long)ya_num(yyjson_obj_get(rd, "from")), lines = (long)ya_num(yyjson_obj_get(rd, "lines")),
         total = (long)ya_num(yyjson_obj_get(rd, "total"));
    if (yyjson_get_str(yyjson_obj_get(rd, "path")) && from > 0 && lines > 0 && !(from <= 1 && total > 0 && lines >= total)) {
        r->read_from = from;
        r->read_to = from + lines - 1;
    }
    if (yyjson_is_num(v = yyjson_obj_get(se, "files"))) r->found = (long)ya_num(v);
    r->code = ya_int(yyjson_obj_get(fe, "code"));
    size_t i, n;
    yyjson_val *f;
    yyjson_arr_foreach(yyjson_obj_get(d, "files"), i, n, f) {
        r->files++;
        int64_t add = ya_num(yyjson_obj_get(f, "add")), del = ya_num(yyjson_obj_get(f, "del"));
        if (add > 0 && r->added + add < 1000000000) r->added += (int)add;   /* (more lines than that are no count) */
        if (del > 0 && r->removed + del < 1000000000) r->removed += (int)del;
    }
    yyjson_doc_free(doc);
}

void ya_tool_row_of(const char *text, size_t text_n, const char *title, int status, const char *detail, ya_tool_row *r) {
    static const char *const now_ids[YA_TK_COUNT] = { "chat-tool-read-now", "chat-tool-edit-now", "chat-tool-search-now", "chat-tool-execute-now",
                                                       "chat-tool-fetch-now", "chat-tool-other-now", "chat-tool-list-now", "chat-tool-agent-now" };
    static const char *const done_ids[YA_TK_COUNT] = { "chat-tool-read-done", "chat-tool-edit-done", "chat-tool-search-done", NULL,
                                                        "chat-tool-fetch-done", "chat-tool-other-done", "chat-tool-list-done", "chat-tool-agent-done" };
    memset(r, 0, sizeof *r);
    r->exit = -1;
    r->ms = -1;
    r->found = -1;
    int kind = ya_tool_kind(text, text_n);
    const char *src = title && *title ? title : "";
    const char *obj = *src ? title_object(src) : NULL;
    const char *on = !obj && kind == YA_TK_EXECUTE ? strstr(src, " $ ") : NULL;
    if (on && (size_t)(on - src) < strcspn(src, "\n")) obj = src;   /* "web-1 $ df -h": a command on another machine, its name stays */
    if (kind == YA_TK_OTHER && *src) obj = src;   /* "server: tool", a tool's own name: all of it is what was called */
    bool running = status == YA_TASK_RUNNING || status == YA_TASK_PENDING, failed = status == YA_TASK_FAILED;
    r->kind = kind;
    r->mark = running ? 1 : failed ? 3 : status == YA_TASK_DONE ? 2 : 0;
    r->shimmer = status == YA_TASK_RUNNING;
    ya_mcp_name mcp;
    if (kind == YA_TK_OTHER && ya_mcp_name_of(src, &mcp)) {   /* "github \xc2\xb7 create_issue", and what it works on */
        r->verb = running ? now_ids[kind] : done_ids[kind];
        char said[YA_ROW_TEXT * 2];
        size_t rest = strcspn(mcp.rest, "\n");
        yb_snprintf(said, sizeof said, "%.*s \xc2\xb7 %.*s%.*s", (int)(mcp.server_n < YA_ROW_TEXT ? mcp.server_n : YA_ROW_TEXT), mcp.server,
                    (int)(mcp.tool_n < YA_ROW_TEXT ? mcp.tool_n : YA_ROW_TEXT), mcp.tool, (int)(rest < YA_ROW_TEXT ? rest : YA_ROW_TEXT), mcp.rest);
        first_line(r->arg, sizeof r->arg, said, strlen(said));
    }
    else if (!*src) r->verb = running ? now_ids[kind] : done_ids[kind] ? done_ids[kind] : now_ids[kind];
    else if (!obj) first_line(r->arg, sizeof r->arg, src, strlen(src));   /* the agent's own words */
    else {
        r->verb = running ? now_ids[kind] : kind == YA_TK_EXECUTE ? (failed ? "chat-tool-execute-failed" : NULL) : done_ids[kind];
        first_line(r->arg, sizeof r->arg, obj, strlen(obj));
    }
    if (kind == YA_TK_AGENT && text) {   /* a sub-agent's steps: the lines after the kind */
        const char *nl = memchr(text, '\n', text_n);
        if (nl) { r->steps = 1; for (const char *q = nl + 1; q < text + text_n; q++) r->steps += *q == '\n'; }
    }
    from_detail(detail, r);
}

static const char *const PHRASES[YA_TK_COUNT] = { "chat-tools-read", "chat-tools-edit", "chat-tools-search", "chat-tools-execute",
                                                   "chat-tools-fetch", "chat-tools-other", "chat-tools-list", "chat-tools-agent" };
const char *ya_tools_phrase(int kind) { return kind >= 0 && kind < YA_TK_COUNT ? PHRASES[kind] : PHRASES[YA_TK_OTHER]; }
const int ya_tools_order[YA_TK_COUNT] = { YA_TK_READ, YA_TK_LIST, YA_TK_SEARCH, YA_TK_EDIT, YA_TK_EXECUTE, YA_TK_FETCH, YA_TK_AGENT, YA_TK_OTHER };
