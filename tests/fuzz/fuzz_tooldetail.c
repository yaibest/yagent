/* A tool call's detail (core/agent/tooldetail.c), any bytes: byte 0 picks the agent's reader (Claude's tool_use with
 * a tool name, its tool_use_result, Codex's item, ACP's update) or the merge; the rest is the JSON. What comes out is
 * JSON or nothing, and every diff in it is within YA_DETAIL_DIFF_MAX. */
#include "tool/tooldetail.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const char *const tools[] = { "Bash", "Edit", "MultiEdit", "Write", "Task", "Read" };

static void check(char *s) {
    if (!s) return;
    yyjson_doc *d = yyjson_read(s, strlen(s), 0);
    if (!d) abort();
    size_t i, n;
    yyjson_val *f;
    yyjson_arr_foreach(yyjson_obj_get(yyjson_doc_get_root(d), "files"), i, n, f) {
        const char *diff = yyjson_get_str(yyjson_obj_get(f, "diff"));
        if (diff && strlen(diff) > YA_DETAIL_DIFF_MAX) abort();
        if (n > YA_DETAIL_FILES) abort();
    }
    yyjson_doc_free(d);
    free(s);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!size) return 0;
    const char *s = (const char *)data + 1;
    size_t n = size - 1;
    if (data[0] % 6 == 5) {   /* the merge: two halves, as text */
        char *a = malloc(n / 2 + 1), *b = malloc(n - n / 2 + 1);
        memcpy(a, s, n / 2); a[n / 2] = 0;
        memcpy(b, s + n / 2, n - n / 2); b[n - n / 2] = 0;
        char *m = ya_detail_merge(a, b);
        if (m) {
            yyjson_doc *d = yyjson_read(m, strlen(m), 0);
            if (!d) abort();
            yyjson_doc_free(d);
        }
        free(m); free(a); free(b);
        return 0;
    }
    yyjson_doc *d = yyjson_read(s, n, 0);
    if (!d) return 0;
    yyjson_val *r = yyjson_doc_get_root(d);
    switch (data[0] % 6) {
    case 0: check(ya_detail_claude_use(tools[(data[0] >> 3) % 6], r, "/w")); break;
    case 1: check(ya_detail_claude_result(r, "/w")); break;
    case 2: check(ya_detail_codex(r, "/w")); break;
    case 3: check(ya_detail_acp(r, "/w")); break;
    default: check(ya_detail_claude_use("Edit", r, "")); break;
    }
    yyjson_doc_free(d);
    return 0;
}
