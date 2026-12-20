/* Each provider's own ways (api-client.md AP5), by the base URL's host: data, not branches in the codecs. A host not
 * here gets the plain protocol (and its reasoning, when it reasons, is dropped from what is shown). Pure. */
#include "llm/llm.h"
#include "base/url.h"
#include <string.h>

typedef struct {
    const char *host;        /* the host, or a domain it is under */
    bool max_completion_tokens;
    int think_off;           /* llm.h's ya_llm_quirks.think_off */
    const char *effort;      /* think_off 1 */
    bool x_api_key;
} quirk;

static const quirk QUIRKS[] = {
    { "api.openai.com", true, 1, "minimal", false },   /* gpt-5 and the o-series: max_completion_tokens; the lowest effort */
    { "api.anthropic.com", false, 0, NULL, true },
    { "open.bigmodel.cn", false, 2, NULL, false },     /* GLM: thinking {type: disabled} */
    { "api.z.ai", false, 2, NULL, false },
    { "dashscope.aliyuncs.com", false, 3, NULL, false },   /* Qwen: enable_thinking false */
    { "dashscope-intl.aliyuncs.com", false, 3, NULL, false },
    { "api.siliconflow.cn", false, 3, NULL, false },
    { "openrouter.ai", false, 1, "low", false },       /* its own normalised reasoning_effort */
};

static bool under(const char *host, const char *dom) {
    size_t h = strlen(host), d = strlen(dom);
    return h == d ? !strcmp(host, dom) : h > d && host[h - d - 1] == '.' && !strcmp(host + h - d, dom);
}

void ya_llm_quirks_for(const char *base_url, const char *model, ya_llm_quirks *q) {
    memset(q, 0, sizeof *q);
    yb_url u;
    if (!base_url || !yb_url_parse(base_url, &u)) return;
    for (size_t i = 0; i < sizeof QUIRKS / sizeof QUIRKS[0]; i++) {
        if (!under(u.host, QUIRKS[i].host)) continue;
        q->max_completion_tokens = QUIRKS[i].max_completion_tokens;
        q->think_off = QUIRKS[i].think_off;
        if (QUIRKS[i].effort) {
            size_t n = strlen(QUIRKS[i].effort);
            memcpy(q->effort, QUIRKS[i].effort, n < sizeof q->effort ? n + 1 : sizeof q->effort - 1);
        }
        q->x_api_key = QUIRKS[i].x_api_key;
        break;
    }
    /* OpenAI's older chat models take max_tokens and no reasoning_effort */
    if (q->max_completion_tokens && model && (!strncmp(model, "gpt-4", 5) || !strncmp(model, "gpt-3", 5))) {
        q->max_completion_tokens = false;
        q->think_off = 0;
    }
}
