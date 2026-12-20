/* ACP's _meta by meaning (core/agent/acp_meta.c): any JSON, every meaning in every message, a path of the input's own, and
 * the review's words. Input: byte 0's low bits pick a path's length taken from the end; the rest is the JSON. */
#include "tool/acp_meta.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1) return 0;
    size_t plen = data[0] & 63;
    if (plen > size - 1) plen = size - 1;
    char path[64];
    memcpy(path, data + size - plen, plen);
    path[plen] = 0;
    yyjson_doc *d = yyjson_read((const char *)data + 1, size - 1 - plen, YYJSON_READ_ALLOW_INVALID_UNICODE);
    yyjson_val *r = yyjson_doc_get_root(d);
    for (int s = 0; s < AM_COUNT; s++)
        for (int w = 0; w <= AMW_PERMISSION; w++) {
            yyjson_val *v = ya_acp_meta((ya_acp_sem)s, (ya_acp_where)w, r);
            if (s == AM_REVIEW) free(ya_acp_review_text(v));
        }
    (void)ya_acp_meta_path(r, path);
    yyjson_doc_free(d);
    return 0;
}
