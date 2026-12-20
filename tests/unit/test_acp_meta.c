/* ACP's _meta by meaning (core/agent/acp_meta.h): each row found where its agent puts it, the first row with a value winning,
 * a path past the limits not followed; agy's review told when it escalated. Shapes as agy 1.5.28 and omp 19.4.8 sent them. */
#include "unit.h"
#include "tool/acp_meta.h"
#include <stdlib.h>
#include <string.h>

static yyjson_doc *parse(const char *s) { return yyjson_read(s, strlen(s), 0); }

void test_acp_meta(void) {
    yyjson_doc *d = parse("{\"toolCallId\":\"c\",\"name\":\"run_command\",\"_meta\":{\"claudeCode\":{\"toolName\":\"Bash\"}}}");
    yyjson_val *r = yyjson_doc_get_root(d);
    CHECK(!strcmp(yyjson_get_str(ya_acp_meta(AM_TOOL_NAME, AMW_UPDATE, r)), "Bash"));   /* the first row wins */
    CHECK(!ya_acp_meta(AM_TOOL_NAME, AMW_PERMISSION, r));                                 /* not where it is looked for */
    yyjson_doc_free(d);
    d = parse("{\"toolCallId\":\"c\",\"name\":\"run_command\"}");   /* agy's own field */
    CHECK(!strcmp(yyjson_get_str(ya_acp_meta(AM_TOOL_NAME, AMW_UPDATE, yyjson_doc_get_root(d))), "run_command"));
    yyjson_doc_free(d);

    /* agy's request: escalated by default (its mode does not let it through): the card's words; an approved one: none */
    d = parse("{\"sessionId\":\"s\",\"_meta\":{\"antigravity\":{\"autoReview\":{\"decision\":\"escalated\",\"mode\":\"accept-edits\",\"trigger\":{\"type\":\"default_fallback\"}}}}}");
    char *why = ya_acp_review_text(ya_acp_meta(AM_REVIEW, AMW_PERMISSION, yyjson_doc_get_root(d)));
    CHECK(why && !strcmp(why, "\x01" "core-acp-review-fallback"));
    free(why);
    yyjson_doc_free(d);
    d = parse("{\"_meta\":{\"antigravity\":{\"autoReview\":{\"decision\":\"escalated\",\"trigger\":{\"type\":\"force_ask_hook\"}}}}}");
    why = ya_acp_review_text(ya_acp_meta(AM_REVIEW, AMW_PERMISSION, yyjson_doc_get_root(d)));
    CHECK(why && !strcmp(why, "\x01" "core-acp-review\x1f" "force_ask_hook"));
    free(why);
    yyjson_doc_free(d);
    d = parse("{\"_meta\":{\"antigravity\":{\"autoReview\":{\"decision\":\"approved\"}}}}");
    CHECK(!ya_acp_review_text(ya_acp_meta(AM_REVIEW, AMW_PERMISSION, yyjson_doc_get_root(d))));
    yyjson_doc_free(d);
    d = parse("{\"_meta\":{\"antigravity\":{\"autoReview\":\"escalated\"}}}");   /* not the shape: nothing said */
    CHECK(!ya_acp_review_text(ya_acp_meta(AM_REVIEW, AMW_PERMISSION, yyjson_doc_get_root(d))));
    yyjson_doc_free(d);

    /* omp's steering, at initialize's root; agy's plan in session/new */
    d = parse("{\"protocolVersion\":1,\"_meta\":{\"steering\":{\"supported\":true}}}");
    CHECK(yyjson_is_true(ya_acp_meta(AM_STEER, AMW_INIT, yyjson_doc_get_root(d))));
    yyjson_doc_free(d);
    d = parse("{\"sessionId\":\"s\",\"_meta\":{\"antigravity\":{\"tier\":{\"name\":\"Google AI Pro\"}}}}");
    CHECK(!strcmp(yyjson_get_str(yyjson_obj_get(ya_acp_meta(AM_TIER, AMW_NEW, yyjson_doc_get_root(d)), "name")), "Google AI Pro"));
    yyjson_doc_free(d);

    /* the walk's limits: a path deeper than YA_ACP_META_DEPTH or with a part too long is not followed; a string in the way stops it */
    d = parse("{\"a\":{\"b\":{\"c\":{\"d\":{\"e\":{\"f\":{\"g\":1}}}}}},\"s\":\"x\"}");
    r = yyjson_doc_get_root(d);
    CHECK(ya_acp_meta_path(r, "a.b.c.d.e.f") && !ya_acp_meta_path(r, "a.b.c.d.e.f.g"));
    CHECK(!ya_acp_meta_path(r, "s.t") && !ya_acp_meta_path(r, "") && !ya_acp_meta_path(r, "a..b") && !ya_acp_meta_path(NULL, "a"));
    char longp[100];
    memset(longp, 'x', sizeof longp - 1);
    longp[sizeof longp - 1] = 0;
    CHECK(!ya_acp_meta_path(r, longp));
    yyjson_doc_free(d);
}
