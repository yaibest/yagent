/* What ACP agents put in _meta (and a few fields of their own), by meaning: the drivers ask for a meaning, a table knows each
 * agent's path to it (docs/design/agent/acp-meta.md). Pure: no I/O, no core state, any thread; tests/fuzz/fuzz_acpmeta.c
 * feeds it any JSON and any path. */
#ifndef YA_ACP_META_H
#define YA_ACP_META_H

#include <stdbool.h>
#include <yyjson.h>

typedef enum {
    AM_TOOL_NAME,   /* a tool call's name for its tool (a string) */
    AM_REVIEW,      /* why a request came to the person: an agent's own review of its tool calls (agy's autoReview, an object) */
    AM_TIER,        /* the account's plan (agy's {name, id, upgradeUri}) */
    AM_STEER,       /* a session/prompt while a turn runs goes into that turn (true) */
    AM_COUNT
} ya_acp_sem;

typedef enum {
    AMW_INIT,         /* initialize's result */
    AMW_NEW,          /* session/new's (or resume's, load's) result */
    AMW_UPDATE,       /* a session/update's update (tool_call, tool_call_update, ...) */
    AMW_PERMISSION,   /* session/request_permission's params */
} ya_acp_where;

#define YA_ACP_META_DEPTH 6   /* a path's parts at most; a deeper one is not followed */
#define YA_ACP_META_PART 64   /* a part's bytes at most; a longer one is not followed */

/* the value the first row of the table for (sem, where) finds in obj, NULL none (the agent says nothing of it) */
yyjson_val *ya_acp_meta(ya_acp_sem sem, ya_acp_where where, yyjson_val *obj);
/* the value at a dotted path ("_meta.antigravity.tier") in obj, NULL none or past the limits (the table's own walk; tests) */
yyjson_val *ya_acp_meta_path(yyjson_val *obj, const char *path);
/* AM_REVIEW's value as words for the request's card: malloc'd YB_T text (proto/msg.h), NULL when it did not escalate the
 * request or says nothing that can be told */
char *ya_acp_review_text(yyjson_val *review);

#endif
