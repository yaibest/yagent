/* The drivers' helpers (driver.h): reading an agent's JSON, a command list's entry, the thinking levels' names, the
 * files of a prompt, Claude's tools' kinds and titles. From ycode's core (state.c, agent/import.c), the same. */
#include "drv/driver.h"
#include <stdlib.h>
#include <string.h>

const char *ya_jstr(yyjson_val *o, const char *key) {
    yyjson_val *v = yyjson_obj_get(o, key);
    return yyjson_is_str(v) ? yyjson_get_str(v) : NULL;
}

/* A count an agent sent (tokens, a context's size): 0 when it is not a number or below 0 (NaN too),
 * INT_MAX when above it; a plain (int) cast of a huge one is undefined (fuzz_driver found it) */
int ya_jcount(double v) {
    if (!(v > 0)) return 0;
    return v >= 2147483647.0 ? 2147483647 : (int)v;
}

char *ya_jwrite(yyjson_val *v) {
    if (!v) return NULL;
    return yyjson_val_write(v, YYJSON_WRITE_PRETTY_TWO_SPACES, NULL);
}

void ya_cmd_add(yyjson_mut_doc *d, yyjson_mut_val *arr, const char *name, const char *description, const char *hint, const char *group) {
    if (!name || !*name || yyjson_mut_arr_size(arr) >= YA_CMDS) return;
    if (name[0] == '/') name++;
    char desc[YA_CMD_DESC + 1] = "";
    if (description) {   /* its first line, cut on a character */
        size_t n = strcspn(description, "\r\n");
        if (n > YA_CMD_DESC) { n = YA_CMD_DESC; while (n > 0 && ((unsigned char)description[n] & 0xC0) == 0x80) n--; }
        memcpy(desc, description, n);
        desc[n] = 0;
    }
    yyjson_mut_val *o = yyjson_mut_obj(d);
    yyjson_mut_obj_add_strncpy(d, o, "name", name, strcspn(name, " \t\r\n"));
    yyjson_mut_obj_add_strcpy(d, o, "description", desc);
    yyjson_mut_obj_add_strncpy(d, o, "hint", hint ? hint : "", hint ? yb_utf8_cut(hint, strlen(hint), 120) : 0);
    yyjson_mut_obj_add_str(d, o, "group", group ? group : "other");
    yyjson_mut_arr_append(arr, o);
}

/* the thinking levels the agents report (Claude Code's --effort, Codex's reasoningEffort), named in
 * the program's language; another level is shown as the agent says it */
const char *ya_effort_name(const char *level) {
    static const char *names[][2] = { { "none", YB_T("core-effort-none") }, { "minimal", YB_T("core-effort-minimal") }, { "low", YB_T("core-effort-low") },
                                      { "medium", YB_T("core-effort-medium") }, { "high", YB_T("core-effort-high") }, { "xhigh", YB_T("core-effort-xhigh") },
                                      { "max", YB_T("core-effort-max") }, { "ultra", YB_T("core-effort-ultra") } };
    for (size_t i = 0; level && i < sizeof names / sizeof names[0]; i++) if (!strcmp(level, names[i][0])) return names[i][1];
    return NULL;
}

const char *ya_files_b64(const ya_files *f, int i) { return f && f->b64 && i >= 0 && i < f->n ? f->b64[i] : NULL; }
const char *ya_files_label(const ya_files *f, int i) { return f && f->labels && i >= 0 && i < f->n ? f->labels[i] : NULL; }

ya_files *ya_files_copy(const ya_files *f) {
    if (!f || !f->n) return NULL;
    ya_files *c = calloc(1, sizeof *c);
    c->paths = calloc((size_t)f->n + 1, sizeof(char *));
    for (int i = 0; i < f->n; i++) c->paths[c->n++] = yb_strdup(f->paths[i]);
    if (f->labels) {
        c->labels = calloc((size_t)f->n + 1, sizeof(char *));
        if (!c->labels) abort();
        for (int i = 0; i < f->n; i++) c->labels[i] = f->labels[i] ? yb_strdup(f->labels[i]) : NULL;
    }
    if (f->b64) {
        c->b64 = calloc((size_t)f->n + 1, sizeof(char *));
        if (!c->b64) abort();
        for (int i = 0; i < f->n; i++) c->b64[i] = yb_strdup(f->b64[i]);
    }
    return c;
}

void ya_files_clear(ya_files *f) {
    for (int i = 0; i < f->n; i++) { free(f->paths[i]); if (f->b64) free(f->b64[i]); if (f->labels) free(f->labels[i]); }
    free(f->paths);
    free(f->b64);
    free(f->labels);
    f->paths = f->b64 = f->labels = NULL;
    f->n = 0;
}

void ya_files_free(ya_files *f) {
    if (!f) return;
    ya_files_clear(f);
    free(f);
}

const char *ya_claude_tool_kind(const char *name) {
    if (!name) return "other";
    if (!strcmp(name, "Read") || !strcmp(name, "NotebookRead")) return "read";
    if (!strcmp(name, "Edit") || !strcmp(name, "Write") || !strcmp(name, "MultiEdit") || !strcmp(name, "NotebookEdit")) return "edit";
    if (!strcmp(name, "Bash") || !strcmp(name, "BashOutput") || !strcmp(name, "KillShell")) return "execute";
    if (!strcmp(name, "Grep")) return "search";
    if (!strcmp(name, "Glob") || !strcmp(name, "LS")) return "list";   /* beside ACP's kinds: a folder's files listed */
    if (!strcmp(name, "WebFetch") || !strcmp(name, "WebSearch")) return "fetch";
    if (!strcmp(name, "Agent") || !strcmp(name, "Task")) return "agent";   /* a sub-agent (beside ACP's kinds): its steps under it */
    return "other";
}

char *ya_mcp_result_text(yyjson_val *result) {
    yyjson_val *content = yyjson_obj_get(result, "content"), *b;
    size_t i, n;
    if (!yyjson_is_arr(content) || !yyjson_arr_size(content)) return ya_jwrite(result);
    yb_buf out = { 0 };
    yyjson_arr_foreach(content, i, n, b) {
        const char *type = ya_jstr(b, "type"), *x = ya_jstr(b, "text");
        if (!type || strcmp(type, "text") || !x) { yb_buf_free(&out); return ya_jwrite(result); }
        if (i) yb_buf_puts(&out, "\n");
        yb_buf_puts(&out, x);
    }
    char *text = out.p ? yb_buf_take(&out) : yb_strdup("");
    yb_buf_free(&out);
    return text;
}

char *ya_claude_tool_title(const char *cwd, const char *name, yyjson_val *input) {
    const char *keys[] = { "command", "file_path", "path", "pattern", "url", "query", "description", NULL };
    char buf[4096];
    for (int k = 0; keys[k]; k++) {
        const char *v = ya_jstr(input, keys[k]);
        if (!v || !*v) continue;
        if (cwd && *cwd && yb_path_under(cwd, v, buf, sizeof buf)) v = buf;   /* (either separator: "C:\\a\\b.c" on Windows) */
        return yb_printf("%s: %s", name ? name : "Tool", v);
    }
    return yb_strdup(name ? name : "Tool");
}
