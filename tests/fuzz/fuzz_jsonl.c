/* The agent stdout framing (core/agent/jsonl.c): any bytes, arriving in pieces of
 * any size, must come out as whole objects or be skipped. The first byte sets
 * the piece size, as reads from a pipe would split the stream. */
#include "rpc/jsonl.h"
#include <stdint.h>

static void on_object(void *u, yyjson_val *obj) {
    (*(size_t *)u)++;
    yyjson_obj_size(obj);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1) return 0;
    size_t piece = (size_t)data[0] % 64 + 1, objects = 0;
    ya_jsonl j = { .on_object = on_object, .u = &objects };
    for (size_t at = 1; at < size; at += piece)
        if (!ya_jsonl_feed(&j, (const char *)data + at, at + piece <= size ? piece : size - at)) break;
    ya_jsonl_free(&j);
    return 0;
}
