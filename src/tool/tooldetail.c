/* A tool call's detail, from each agent's own fields (tooldetail.h). */
#include "tool/tooldetail.h"
#include "tool/acp_meta.h"
#include "base/util.h"
#include "text/linediff.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CONTEXT 3   /* unchanged lines around a change in a diff made here */

static const char *str(yyjson_val *o, const char *key) { return yyjson_get_str(yyjson_obj_get(o, key)); }

/* a path inside cwd made relative to it (in buf, "/" between its parts: Windows' agents write "C:\\a\\b.c");
 * otherwise as it is, "/" too */
static const char *rel_in(char *buf, size_t cap, const char *cwd, const char *path) {
    if (!path) return path;
    if (cwd && yb_path_under(cwd, path, buf, cap)) return buf;
    size_t n = strlen(path);
    if (n >= cap) return path;
    memcpy(buf, path, n + 1);
    yb_path_fwd(buf);
    return buf;
}
#define rel(cwd, path) rel_in((char[4096]){ 0 }, 4096, (cwd), (path))   /* (the buffer lives to the end of the statement's block) */

/* ---- diffs ---- */

typedef struct { const char *p; size_t n; } span;

/* a text's lines (their endings left out); NULL when it has more than cap or none */
static span *lines_of(const char *s, size_t n, int *count) {
    int k = 0;
    for (size_t i = 0; i < n; i++) k += s[i] == '\n';
    if (n && s[n - 1] != '\n') k++;
    *count = k;
    if (!k) return NULL;
    span *l = malloc(sizeof *l * (size_t)k);
    if (!l) abort();
    int at = 0;
    size_t from = 0;
    for (size_t i = 0; i <= n && at < k; i++)
        if (i == n || s[i] == '\n') { l[at].p = s + from; l[at].n = i - from; at++; from = i + 1; }
    return l;
}

typedef struct {
    yb_buf b;
    int add, del;
    size_t whole;   /* the diff's length had it all been kept */
    bool cut;
} diff_out;

static void put_line(diff_out *d, char mark, const char *p, size_t n) {
    d->whole += n + 2;
    if (mark == '+') d->add++;
    if (mark == '-') d->del++;
    if (d->cut || d->b.len + n + 2 > YA_DETAIL_DIFF_MAX) { d->cut = true; return; }
    yb_buf_append(&d->b, &mark, 1);
    yb_buf_append(&d->b, p, n);
    yb_buf_append(&d->b, "\n", 1);
}

static void put_head(diff_out *d, int os, int oc, int ns, int nc) {
    char h[96];
    int n = yb_snprintf(h, sizeof h, "@@ -%d,%d +%d,%d @@\n", oc ? os + 1 : os, oc, nc ? ns + 1 : ns, nc);
    d->whole += (size_t)n;
    if (d->cut || d->b.len + (size_t)n > YA_DETAIL_DIFF_MAX) { d->cut = true; return; }
    yb_buf_append(&d->b, h, (size_t)n);
}

/* a's lines against b's, as unified hunks with CONTEXT lines around each change; false when there is no diff to
 * make (too long, or out of memory) */
static bool diff_texts(const char *a, size_t an, const char *b, size_t bn, diff_out *d) {
    if (an > YA_DETAIL_TEXT_MAX || bn > YA_DETAIL_TEXT_MAX) return false;
    int na = 0, nb = 0;
    span *la = lines_of(a, an, &na), *lb = lines_of(b, bn, &nb);
    int nh = yb_line_diff(a, an, b, bn, false, NULL, 0);
    yb_hunk *h = nh > 0 ? malloc(sizeof *h * (size_t)nh) : NULL;
    if (nh < 0 || (nh > 0 && !h)) { free(la); free(lb); free(h); return false; }
    if (nh > 0) nh = yb_line_diff(a, an, b, bn, false, h, nh);
    for (int i = 0; i < nh;) {   /* hunks this close together share one header */
        int j = i;
        while (j + 1 < nh && h[j + 1].old_start - (h[j].old_start + h[j].old_count) <= 2 * CONTEXT) j++;
        int os = h[i].old_start - CONTEXT, oe = h[j].old_start + h[j].old_count + CONTEXT;
        if (os < 0) os = 0;
        if (oe > na) oe = na;
        int shift = h[i].new_start - h[i].old_start;   /* new index of an old line before hunk i */
        int ns = os + shift, ne_extra = 0;
        for (int k = i; k <= j; k++) ne_extra += h[k].new_count - h[k].old_count;
        int ne = oe + shift + ne_extra;
        if (ns < 0) ns = 0;
        if (ne > nb) ne = nb;
        put_head(d, os, oe - os, ns, ne - ns);
        int o = os;
        for (int k = i; k <= j; k++) {
            for (; o < h[k].old_start; o++) put_line(d, ' ', la[o].p, la[o].n);
            for (int x = 0; x < h[k].old_count; x++, o++) put_line(d, '-', la[o].p, la[o].n);
            for (int x = 0; x < h[k].new_count; x++) put_line(d, '+', lb[h[k].new_start + x].p, lb[h[k].new_start + x].n);
        }
        for (; o < oe; o++) put_line(d, ' ', la[o].p, la[o].n);
        i = j + 1;
    }
    free(la); free(lb); free(h);
    return true;
}

/* a whole text as added (or removed) lines */
static void diff_all(const char *s, size_t n, char mark, diff_out *d) {
    int k = 0;
    span *l = n <= YA_DETAIL_TEXT_MAX ? lines_of(s, n, &k) : NULL;
    if (!l) return;
    put_head(d, 0, mark == '-' ? k : 0, 0, mark == '+' ? k : 0);
    for (int i = 0; i < k; i++) put_line(d, mark, l[i].p, l[i].n);
    free(l);
}

/* a diff given as text (Codex's): its file headers dropped, kept to the limit, counted */
static void diff_given(const char *s, diff_out *d) {
    const char *p = s;
    while (*p) {
        size_t n = strcspn(p, "\n");
        bool header = (n >= 4 && (!strncmp(p, "--- ", 4) || !strncmp(p, "+++ ", 4))) || !strncmp(p, "diff --git", 10) || !strncmp(p, "index ", 6);
        if (!header) {
            if (*p == '@') {
                d->whole += n + 1;
                if (!d->cut && d->b.len + n + 1 <= YA_DETAIL_DIFF_MAX) { yb_buf_append(&d->b, p, n); yb_buf_append(&d->b, "\n", 1); }
                else d->cut = true;
            } else if (*p == '+' || *p == '-' || *p == ' ') put_line(d, *p, p + 1, n - 1);
            else if (n) put_line(d, ' ', p, n);
        }
        p += n + (p[n] == '\n');
    }
}

/* ---- the detail being built ---- */

typedef struct { yyjson_mut_doc *doc; yyjson_mut_val *root, *files; } det;

static void det_init(det *x, const char *tool) {
    x->doc = yyjson_mut_doc_new(NULL);
    if (!x->doc) abort();
    x->root = yyjson_mut_obj(x->doc);
    yyjson_mut_doc_set_root(x->doc, x->root);
    yyjson_mut_obj_add_int(x->doc, x->root, "v", 1);
    if (tool) yyjson_mut_obj_add_strcpy(x->doc, x->root, "tool", tool);
    x->files = NULL;
}

static char *det_done(det *x) {
    char *s = yyjson_mut_write(x->doc, 0, NULL);
    yyjson_mut_doc_free(x->doc);
    return s;
}

static void add_str(det *x, yyjson_mut_val *o, const char *key, const char *v, size_t cap) {
    if (!v) return;
    size_t n = strlen(v);
    if (n > cap) n = cap;
    while (n > 0 && n < strlen(v) && ((unsigned char)v[n] & 0xc0) == 0x80) n--;   /* not inside a character */
    yyjson_mut_obj_add_strncpy(x->doc, o, key, v, n);
}

static yyjson_mut_val *sub_obj(det *x, const char *key) {
    yyjson_mut_val *c = yyjson_mut_obj_get(x->root, key);
    if (!c) { c = yyjson_mut_obj(x->doc); yyjson_mut_obj_add_val(x->doc, x->root, key, c); }
    return c;
}
static yyjson_mut_val *cmd_obj(det *x) { return sub_obj(x, "cmd"); }

static void add_num(det *x, yyjson_mut_val *o, const char *key, yyjson_val *v) {
    if (yyjson_is_num(v) && yyjson_get_num(v) >= 0 && yyjson_get_num(v) < 1e12) yyjson_mut_obj_add_int(x->doc, o, key, (int64_t)yyjson_get_num(v));
}

/* a found file into search.hits (its path made relative), up to YA_DETAIL_HITS */
static void add_hit(det *x, const char *cwd, const char *path, int line) {
    if (!path || !*path) return;
    yyjson_mut_val *s = sub_obj(x, "search"), *hits = yyjson_mut_obj_get(s, "hits");
    if (!hits) { hits = yyjson_mut_arr(x->doc); yyjson_mut_obj_add_val(x->doc, s, "hits", hits); }
    if (yyjson_mut_arr_size(hits) >= YA_DETAIL_HITS) return;
    yyjson_mut_val *h = yyjson_mut_arr_add_obj(x->doc, hits);
    add_str(x, h, "path", rel(cwd, path), 1024);
    if (line > 0) yyjson_mut_obj_add_int(x->doc, h, "line", line);
}

/* a web search's result (any object with a title and a url) into fetch.results */
static void add_results(det *x, yyjson_val *v, int depth) {
    if (depth > 4) return;
    if (yyjson_is_obj(v) && str(v, "url") && str(v, "title")) {
        yyjson_mut_val *f = sub_obj(x, "fetch"), *rs = yyjson_mut_obj_get(f, "results");
        if (!rs) { rs = yyjson_mut_arr(x->doc); yyjson_mut_obj_add_val(x->doc, f, "results", rs); }
        if (yyjson_mut_arr_size(rs) >= YA_DETAIL_HITS) return;
        yyjson_mut_val *r = yyjson_mut_arr_add_obj(x->doc, rs);
        add_str(x, r, "title", str(v, "title"), 300);
        add_str(x, r, "url", str(v, "url"), 2048);
        return;
    }
    size_t i, n;
    yyjson_val *k, *e;
    if (yyjson_is_arr(v)) yyjson_arr_foreach(v, i, n, e) add_results(x, e, depth + 1);
    else if (yyjson_is_obj(v)) yyjson_obj_foreach(v, i, n, k, e) add_results(x, e, depth + 1);
}

/* a file into "files": its diff, its counts */
static void add_file(det *x, const char *cwd, const char *path, const char *op, const char *from, diff_out *d, bool approx) {
    if (!path) { yb_buf_free(&d->b); return; }
    if (!x->files) { x->files = yyjson_mut_arr(x->doc); yyjson_mut_obj_add_val(x->doc, x->root, "files", x->files); }
    if (yyjson_mut_arr_size(x->files) >= YA_DETAIL_FILES) { yb_buf_free(&d->b); return; }
    yyjson_mut_val *f = yyjson_mut_arr_add_obj(x->doc, x->files);
    yyjson_mut_obj_add_strcpy(x->doc, f, "path", rel(cwd, path));
    yyjson_mut_obj_add_strcpy(x->doc, f, "op", op);
    if (from) yyjson_mut_obj_add_strcpy(x->doc, f, "from", rel(cwd, from));
    yyjson_mut_obj_add_int(x->doc, f, "add", d->add);
    yyjson_mut_obj_add_int(x->doc, f, "del", d->del);
    if (d->b.len) yyjson_mut_obj_add_strncpy(x->doc, f, "diff", d->b.p, d->b.len);
    if (approx) yyjson_mut_obj_add_bool(x->doc, f, "approx", true);
    if (d->cut) yyjson_mut_obj_add_uint(x->doc, f, "cut", d->whole);
    yb_buf_free(&d->b);
}

static void edit_file(det *x, const char *cwd, const char *path, const char *op, const char *a, const char *b, bool approx) {
    diff_out d = { { 0 }, 0, 0, 0, false };
    if (!a || !*a) diff_all(b ? b : "", b ? strlen(b) : 0, '+', &d);
    else if (!diff_texts(a, strlen(a), b ? b : "", b ? strlen(b) : 0, &d)) { yb_buf_free(&d.b); d = (diff_out){ { 0 }, 0, 0, 0, false }; }
    add_file(x, cwd, path, op, NULL, &d, approx);
}

/* ---- Claude Code ---- */

char *ya_detail_claude_use(const char *name, yyjson_val *input, const char *cwd) {
    if (!name || !yyjson_is_obj(input)) return NULL;
    det x;
    det_init(&x, name);
    if (!strcmp(name, "Bash") || !strcmp(name, "PowerShell")) {
        add_str(&x, x.root, "about", str(input, "description"), 300);
        add_str(&x, cmd_obj(&x), "line", str(input, "command"), YA_DETAIL_LINE_MAX);
    } else if (!strcmp(name, "Edit")) {
        edit_file(&x, cwd, str(input, "file_path"), "update", str(input, "old_string"), str(input, "new_string"), true);
    } else if (!strcmp(name, "MultiEdit")) {
        diff_out all = { { 0 }, 0, 0, 0, false };
        size_t i, n;
        yyjson_val *e;
        yyjson_arr_foreach(yyjson_obj_get(input, "edits"), i, n, e) {
            const char *a = str(e, "old_string"), *b = str(e, "new_string");
            if (a && b && strlen(a) <= YA_DETAIL_TEXT_MAX && strlen(b) <= YA_DETAIL_TEXT_MAX) diff_texts(a, strlen(a), b, strlen(b), &all);
        }
        add_file(&x, cwd, str(input, "file_path"), "update", NULL, &all, true);
    } else if (!strcmp(name, "Write")) {
        edit_file(&x, cwd, str(input, "file_path"), "write", NULL, str(input, "content"), false);
    } else if (!strcmp(name, "Agent") || !strcmp(name, "Task")) {
        add_str(&x, x.root, "about", str(input, "description"), 300);
    } else if (!strcmp(name, "Read") || !strcmp(name, "NotebookRead")) {
        yyjson_mut_val *r = sub_obj(&x, "read");
        const char *path = str(input, "file_path") ? str(input, "file_path") : str(input, "notebook_path");
        add_str(&x, r, "path", rel(cwd, path), 1024);
        add_num(&x, r, "from", yyjson_obj_get(input, "offset"));
        add_num(&x, r, "lines", yyjson_obj_get(input, "limit"));
    } else if (!strcmp(name, "Grep") || !strcmp(name, "Glob")) {
        yyjson_mut_val *s = sub_obj(&x, "search");
        add_str(&x, s, "pattern", str(input, "pattern"), 1024);
        add_str(&x, s, "in", rel(cwd, str(input, "path")), 1024);
        add_str(&x, s, "glob", str(input, "glob"), 300);
    } else if (!strcmp(name, "WebFetch")) {
        add_str(&x, sub_obj(&x, "fetch"), "url", str(input, "url"), 2048);
    } else if (!strcmp(name, "WebSearch")) {
        add_str(&x, sub_obj(&x, "fetch"), "query", str(input, "query"), 1024);
    }
    return det_done(&x);
}

char *ya_detail_claude_result(yyjson_val *r, const char *cwd) {
    if (!yyjson_is_obj(r)) return NULL;
    yyjson_val *patch = yyjson_obj_get(r, "structuredPatch");
    const char *path = str(r, "filePath");
    if (yyjson_is_arr(patch) && path) {   /* Edit, Write: the patch as made, with the file's line numbers */
        det x;
        det_init(&x, NULL);
        diff_out d = { { 0 }, 0, 0, 0, false };
        const char *type = str(r, "type");
        bool create = type && !strcmp(type, "create");
        if (create && !yyjson_arr_size(patch)) diff_all(str(r, "content") ? str(r, "content") : "", str(r, "content") ? strlen(str(r, "content")) : 0, '+', &d);
        size_t i, n;
        yyjson_val *h;
        yyjson_arr_foreach(patch, i, n, h) {
            put_head(&d, (int)yyjson_get_int(yyjson_obj_get(h, "oldStart")) - 1, (int)yyjson_get_int(yyjson_obj_get(h, "oldLines")),
                     (int)yyjson_get_int(yyjson_obj_get(h, "newStart")) - 1, (int)yyjson_get_int(yyjson_obj_get(h, "newLines")));
            size_t k, m;
            yyjson_val *l;
            yyjson_arr_foreach(yyjson_obj_get(h, "lines"), k, m, l) {
                const char *s = yyjson_get_str(l);
                if (!s || !*s) continue;
                put_line(&d, *s == '+' || *s == '-' ? *s : ' ', s + 1, strlen(s + 1));
            }
        }
        add_file(&x, cwd, path, create ? "add" : "update", NULL, &d, false);
        return det_done(&x);
    }
    yyjson_val *file = yyjson_obj_get(r, "file");
    if (yyjson_is_obj(file) && str(file, "filePath")) {   /* Read: where it started, how much of how much */
        det x;
        det_init(&x, NULL);
        yyjson_mut_val *rd = sub_obj(&x, "read");
        add_str(&x, rd, "path", rel(cwd, str(file, "filePath")), 1024);
        add_num(&x, rd, "from", yyjson_obj_get(file, "startLine"));
        add_num(&x, rd, "lines", yyjson_obj_get(file, "numLines"));
        add_num(&x, rd, "total", yyjson_obj_get(file, "totalLines"));
        return det_done(&x);
    }
    yyjson_val *names = yyjson_obj_get(r, "filenames");
    if (yyjson_is_arr(names)) {   /* Grep, Glob: the files found */
        det x;
        det_init(&x, NULL);
        yyjson_val *nf = yyjson_obj_get(r, "numFiles");
        yyjson_mut_val *s = sub_obj(&x, "search");
        if (yyjson_is_num(nf)) add_num(&x, s, "files", nf);
        else yyjson_mut_obj_add_int(x.doc, s, "files", (int64_t)yyjson_arr_size(names));
        size_t i, n;
        yyjson_val *f;
        yyjson_arr_foreach(names, i, n, f) add_hit(&x, cwd, yyjson_get_str(f), 0);
        return det_done(&x);
    }
    if (yyjson_is_num(yyjson_obj_get(r, "code")) && str(r, "url")) {   /* WebFetch */
        det x;
        det_init(&x, NULL);
        add_num(&x, sub_obj(&x, "fetch"), "code", yyjson_obj_get(r, "code"));
        return det_done(&x);
    }
    if (str(r, "query") && yyjson_obj_get(r, "results")) {   /* WebSearch */
        det x;
        det_init(&x, NULL);
        add_str(&x, sub_obj(&x, "fetch"), "query", str(r, "query"), 1024);
        add_results(&x, yyjson_obj_get(r, "results"), 0);
        return det_done(&x);
    }
    yyjson_val *interrupted = yyjson_obj_get(r, "interrupted");
    if (yyjson_obj_get(r, "stdout") && yyjson_is_bool(interrupted)) {   /* Bash */
        if (!yyjson_get_bool(interrupted)) return NULL;
        det x;
        det_init(&x, NULL);
        yyjson_mut_obj_add_bool(x.doc, cmd_obj(&x), "interrupted", true);
        return det_done(&x);
    }
    return NULL;
}

/* ---- Codex ---- */

/* a change's kind: "add", or { "type": "update", "move_path": … } */
static const char *codex_op(yyjson_val *kind, const char **move) {
    *move = NULL;
    const char *t = yyjson_is_str(kind) ? yyjson_get_str(kind) : str(kind, "type");
    if (yyjson_is_obj(kind)) *move = str(kind, "move_path") ? str(kind, "move_path") : str(kind, "movePath");
    if (!t) return "update";
    if (!strcmp(t, "add")) return "add";
    if (!strcmp(t, "delete")) return "delete";
    return *move ? "move" : "update";
}

char *ya_detail_codex(yyjson_val *item, const char *cwd) {
    const char *type = str(item, "type");
    if (!type) return NULL;
    det x;
    if (!strcmp(type, "commandExecution")) {
        det_init(&x, type);
        yyjson_mut_val *c = cmd_obj(&x);
        add_str(&x, c, "line", str(item, "command"), YA_DETAIL_LINE_MAX);
        add_str(&x, c, "cwd", str(item, "cwd"), 1024);
        yyjson_val *ex = yyjson_obj_get(item, "exitCode"), *ms = yyjson_obj_get(item, "durationMs");
        if (yyjson_is_int(ex)) yyjson_mut_obj_add_int(x.doc, c, "exit", yyjson_get_int(ex));
        if (yyjson_is_num(ms) && yyjson_get_num(ms) >= 0) yyjson_mut_obj_add_int(x.doc, c, "ms", (int64_t)yyjson_get_num(ms));
        size_t i, n;   /* what it does, as Codex parsed it: the first file it reads, what it searches for */
        yyjson_val *a;
        yyjson_arr_foreach(yyjson_obj_get(item, "commandActions"), i, n, a) {
            const char *t = str(a, "type");
            if (!t) continue;
            if (!strcmp(t, "read") && str(a, "path") && !yyjson_mut_obj_get(x.root, "read"))
                add_str(&x, sub_obj(&x, "read"), "path", rel(cwd, str(a, "path")), 1024);
            else if ((!strcmp(t, "search") || !strcmp(t, "listFiles")) && !yyjson_mut_obj_get(x.root, "search")) {
                yyjson_mut_val *s = sub_obj(&x, "search");
                add_str(&x, s, "pattern", str(a, "query"), 1024);
                add_str(&x, s, "in", rel(cwd, str(a, "path")), 1024);
            }
        }
        return det_done(&x);
    }
    if (!strcmp(type, "webSearch")) {
        det_init(&x, type);
        add_str(&x, sub_obj(&x, "fetch"), "query", str(item, "query"), 1024);
        add_results(&x, yyjson_obj_get(item, "results"), 0);
        return det_done(&x);
    }
    if (!strcmp(type, "fileChange")) {
        det_init(&x, type);
        size_t i, n;
        yyjson_val *ch;
        yyjson_arr_foreach(yyjson_obj_get(item, "changes"), i, n, ch) {
            const char *move, *op = codex_op(yyjson_obj_get(ch, "kind"), &move), *diff = str(ch, "diff");
            diff_out d = { { 0 }, 0, 0, 0, false };
            if (diff) {
                if (!strstr(diff, "@@") && (!strcmp(op, "add") || !strcmp(op, "delete"))) diff_all(diff, strlen(diff), *op == 'a' ? '+' : '-', &d);
                else diff_given(diff, &d);
            }
            add_file(&x, cwd, str(ch, "path"), op, !strcmp(op, "move") ? str(ch, "path") : NULL, &d, false);
            if (move && x.files) {   /* moved: the new path is the file's, the old one "from" */
                yyjson_mut_val *f = yyjson_mut_arr_get_last(x.files);
                yyjson_mut_obj_put(f, yyjson_mut_strcpy(x.doc, "path"), yyjson_mut_strcpy(x.doc, rel(cwd, move)));
            }
        }
        return det_done(&x);
    }
    return NULL;
}

/* ---- ACP ---- */

char *ya_detail_acp(yyjson_val *u, const char *cwd) {
    if (!yyjson_is_obj(u)) return NULL;
    const char *kind = str(u, "kind");
    yyjson_val *raw = yyjson_obj_get(u, "rawInput"), *content = yyjson_obj_get(u, "content");
    const char *tool = yyjson_get_str(ya_acp_meta(AM_TOOL_NAME, AMW_UPDATE, u));   /* claude-agent-acp's _meta, agy's own field */
    det x;
    det_init(&x, tool);
    bool any = tool != NULL;
    if (kind && !strcmp(kind, "execute") && yyjson_is_obj(raw)) {   /* the command: a string, or a program and its arguments */
        yyjson_val *cmd = yyjson_obj_get(raw, "command");
        if (!cmd) cmd = yyjson_obj_get(raw, "CommandLine");   /* agy 1.5.28's (with its words in toolSummary) */
        if (yyjson_is_str(cmd)) { add_str(&x, cmd_obj(&x), "line", yyjson_get_str(cmd), YA_DETAIL_LINE_MAX); any = true; }
        else if (yyjson_is_arr(cmd)) {
            yb_buf b = { 0 };
            size_t i, n;
            yyjson_val *a;
            yyjson_arr_foreach(cmd, i, n, a) if (yyjson_is_str(a)) { if (b.len) yb_buf_puts(&b, " "); yb_buf_puts(&b, yyjson_get_str(a)); }
            if (b.len) { add_str(&x, cmd_obj(&x), "line", b.p, YA_DETAIL_LINE_MAX); any = true; }
            yb_buf_free(&b);
        }
        add_str(&x, x.root, "about", str(raw, "description") ? str(raw, "description") : str(raw, "toolSummary"), 300);
        if (str(raw, "cwd")) add_str(&x, cmd_obj(&x), "cwd", str(raw, "cwd"), 1024);
    }
    size_t i, n;
    yyjson_val *c;
    yyjson_arr_foreach(content, i, n, c) {   /* the diffs it shows */
        const char *type = str(c, "type");
        if (!type || strcmp(type, "diff")) continue;
        yyjson_val *old = yyjson_obj_get(c, "oldText");
        const char *a = yyjson_get_str(old), *b = str(c, "newText");
        edit_file(&x, cwd, str(c, "path"), !a ? "add" : "update", a, b, false);
        any = true;
    }
    yyjson_val *loc = yyjson_arr_get_first(yyjson_obj_get(u, "locations"));
    if (kind && !strcmp(kind, "read") && (str(loc, "path") || str(raw, "path") || str(raw, "file_path"))) {   /* the file, from its line */
        yyjson_mut_val *r = sub_obj(&x, "read");
        add_str(&x, r, "path", rel(cwd, str(loc, "path") ? str(loc, "path") : str(raw, "path") ? str(raw, "path") : str(raw, "file_path")), 1024);
        add_num(&x, r, "from", yyjson_obj_get(loc, "line"));
        any = true;
    }
    if (kind && !strcmp(kind, "search") && yyjson_is_obj(raw)) {   /* the names agents give it */
        const char *pat = str(raw, "pattern") ? str(raw, "pattern") : str(raw, "query") ? str(raw, "query") : str(raw, "regex");
        const char *in = str(raw, "path") ? str(raw, "path") : str(raw, "cwd");
        if (pat || in) {
            yyjson_mut_val *s = sub_obj(&x, "search");
            add_str(&x, s, "pattern", pat, 1024);
            add_str(&x, s, "in", rel(cwd, in), 1024);
            add_str(&x, s, "glob", str(raw, "glob"), 300);
            any = true;
        }
    }
    if (kind && !strcmp(kind, "fetch") && yyjson_is_obj(raw) && (str(raw, "url") || str(raw, "query"))) {
        yyjson_mut_val *f = sub_obj(&x, "fetch");
        add_str(&x, f, "url", str(raw, "url"), 2048);
        add_str(&x, f, "query", str(raw, "query"), 1024);
        any = true;
    }
    if (kind && (!strcmp(kind, "delete") || !strcmp(kind, "move")) && !x.files) {   /* no diff: the path it works on */
        diff_out d = { { 0 }, 0, 0, 0, false };
        if (str(loc, "path")) { add_file(&x, cwd, str(loc, "path"), kind, NULL, &d, false); any = true; }
    }
    if (!any) { yyjson_mut_doc_free(x.doc); return NULL; }
    return det_done(&x);
}

/* ---- merging ---- */

static void merge_into(yyjson_mut_doc *doc, yyjson_mut_val *dst, yyjson_val *src) {
    size_t i, n;
    yyjson_val *k, *v;
    yyjson_obj_foreach(src, i, n, k, v) {
        yyjson_mut_val *have = yyjson_mut_obj_getn(dst, yyjson_get_str(k), yyjson_get_len(k));
        if (have && yyjson_mut_is_obj(have) && yyjson_is_obj(v)) { merge_into(doc, have, v); continue; }
        yyjson_mut_val *key = yyjson_val_mut_copy(doc, k), *val = yyjson_val_mut_copy(doc, v);
        if (!key || !val) abort();
        yyjson_mut_obj_put(dst, key, val);
    }
}

char *ya_detail_merge(const char *old, const char *add) {
    yyjson_doc *a = add ? yyjson_read(add, strlen(add), 0) : NULL;
    yyjson_doc *o = old ? yyjson_read(old, strlen(old), 0) : NULL;
    char *out = NULL;
    if (!a || !yyjson_is_obj(yyjson_doc_get_root(a))) out = o ? yb_strdup(old) : NULL;
    else if (!o || !yyjson_is_obj(yyjson_doc_get_root(o))) out = yb_strdup(add);
    else {
        yyjson_mut_doc *m = yyjson_doc_mut_copy(o, NULL);
        if (!m) abort();
        merge_into(m, yyjson_mut_doc_get_root(m), yyjson_doc_get_root(a));
        out = yyjson_mut_write(m, 0, NULL);
        yyjson_mut_doc_free(m);
    }
    yyjson_doc_free(a);
    yyjson_doc_free(o);
    return out;
}
