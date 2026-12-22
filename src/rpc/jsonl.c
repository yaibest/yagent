#include "rpc/jsonl.h"
#include "base/app.h"
#include <stdio.h>
#include <string.h>

static void line(ya_jsonl *j, const char *s, size_t n) {
    while (n && (s[n - 1] == '\r' || s[n - 1] == ' ')) n--;
    if (!n) return;
    yyjson_read_err e;
    yyjson_doc *doc = yyjson_read_opts((char *)s, n, 0, NULL, &e);
    if (!doc) {
        /* s is not NUL terminated: print at most n bytes (found by tests/fuzz/fuzz_jsonl) */
        fprintf(stderr, "%s: agent sent a line that is not JSON (%s): %.*s\n", YB_APP.id, e.msg, (int)yb_utf8_cut(s, n, 120), s);
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (yyjson_is_obj(root) && j->on_object) j->on_object(j->u, root);
    yyjson_doc_free(doc);
}

bool ya_jsonl_feed(ya_jsonl *j, const char *data, size_t n) {
    const char *p = data, *end = data + n;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        if (!nl) { yb_buf_append(&j->partial, p, (size_t)(end - p)); break; }
        if (j->partial.len) {
            yb_buf_append(&j->partial, p, (size_t)(nl - p));
            line(j, j->partial.p, j->partial.len);
            j->partial.len = 0;
        } else {
            line(j, p, (size_t)(nl - p));
        }
        p = nl + 1;
    }
    bool fits = j->partial.len <= YA_JSONL_MAX_LINE;
    if (!fits) j->partial.len = 0;
    if (!j->partial.len && j->partial.cap > YA_JSONL_KEEP) yb_buf_free(&j->partial);   /* one long line does not hold its memory till the agent ends */
    return fits;
}

void ya_jsonl_free(ya_jsonl *j) { yb_buf_free(&j->partial); }
