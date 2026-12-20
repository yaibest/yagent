/* ACP's _meta by meaning (acp_meta.h). Each row: a meaning, the message it is in, the path to it there, and where we saw it.
 * Several rows may give one meaning (several agents): the first that has a value wins. When ACP takes a meaning into the
 * protocol, the driver reads the standard field and the row stays a while as an alias (docs/design/agent/acp-meta.md AM3). */
#include "tool/acp_meta.h"
#include "base/util.h"
#include <string.h>
#include <string.h>

typedef struct { ya_acp_sem sem; ya_acp_where where; const char *path; } row;

static const row TABLE[] = {
    { AM_TOOL_NAME, AMW_UPDATE, "_meta.claudeCode.toolName" },            /* claude-agent-acp */
    { AM_TOOL_NAME, AMW_UPDATE, "name" },                                 /* agy 1.5.28: a field of its own ("run_command") */
    { AM_REVIEW, AMW_PERMISSION, "_meta.antigravity.autoReview" },        /* agy 1.5.28 (accept-edits, auto), 2026-12-11 */
    { AM_REVIEW, AMW_UPDATE, "_meta.antigravity.autoReview" },
    { AM_TIER, AMW_NEW, "_meta.antigravity.tier" },                       /* agy 1.5.28 */
    { AM_STEER, AMW_INIT, "_meta.steering.supported" },                   /* omp 19.4.8 (no vendor's name) */
};

yyjson_val *ya_acp_meta_path(yyjson_val *obj, const char *path) {
    if (!path || !*path) return NULL;
    yyjson_val *v = obj;
    int depth = 0;
    for (const char *p = path; v && *p;) {
        const char *dot = strchr(p, '.');
        size_t n = dot ? (size_t)(dot - p) : strlen(p);
        if (!n || n >= YA_ACP_META_PART || ++depth > YA_ACP_META_DEPTH || !yyjson_is_obj(v)) return NULL;
        v = yyjson_obj_getn(v, p, n);
        p += n + (dot ? 1 : 0);
    }
    return v;
}

yyjson_val *ya_acp_meta(ya_acp_sem sem, ya_acp_where where, yyjson_val *obj) {
    for (size_t i = 0; obj && i < sizeof TABLE / sizeof TABLE[0]; i++) {
        if (TABLE[i].sem != sem || TABLE[i].where != where) continue;
        yyjson_val *v = ya_acp_meta_path(obj, TABLE[i].path);
        if (v && !yyjson_is_null(v)) return v;
    }
    return NULL;
}

/* agy's {decision, mode, trigger: {type}}: an escalated one's trigger. Seen: "default_fallback" (the request is not one its
 * mode lets through); the others are told by their own name */
char *ya_acp_review_text(yyjson_val *review) {
    if (!yyjson_is_obj(review)) return NULL;
    const char *decision = yyjson_get_str(yyjson_obj_get(review, "decision"));
    if (!decision || strcmp(decision, "escalated")) return NULL;
    const char *type = yyjson_get_str(yyjson_obj_get(yyjson_obj_get(review, "trigger"), "type"));
    if (!type || !*type || !strcmp(type, "default_fallback")) return yb_strdup(YB_T("core-acp-review-fallback"));
    char t[64];
    yb_snprintf(t, sizeof t, "%s", type);   /* (an agent's word: cut at a character) */
    return yb_t("core-acp-review", t, NULL);
}
