/* Newline-delimited JSON framing, without I/O: bytes as they arrive from a
 * pipe in, one parsed object per complete line out. acp.c feeds it the
 * agent's stdout; the fuzz targets feed it directly. */
#ifndef YA_JSONL_H
#define YA_JSONL_H

#include "base/util.h"
#include <stdbool.h>
#include <stddef.h>
#include <yyjson.h>

#define YA_JSONL_MAX_LINE (64u << 20)   /* a longer line is a broken peer */
#define YA_JSONL_KEEP (1u << 20)        /* an empty line buffer larger than this is given back */

typedef struct {
    yb_buf partial;                     /* the line read so far */
    void (*on_object)(void *u, yyjson_val *obj);   /* an object line; valid only during the call */
    void *u;
} ya_jsonl;

/* Splits data into lines and parses each; lines that are blank, not JSON or
 * not an object are skipped (logged). Returns false when a line grew past
 * YA_JSONL_MAX_LINE: the partial line is dropped and the peer should be ended. */
bool ya_jsonl_feed(ya_jsonl *j, const char *data, size_t n);
void ya_jsonl_free(ya_jsonl *j);

#endif
