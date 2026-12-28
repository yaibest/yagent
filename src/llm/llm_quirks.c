/* Each provider's own ways (api-client.md AP5), by the base URL's host: data, not branches in the codecs. A host not
 * here gets the plain protocol (and its reasoning, when it reasons, is dropped from what is shown). How thinking is
 * turned off is the model's own with OpenAI's and with Claude's (AP6), by its name; one not known yet gets what all of
 * its kind take. Pure. */
#include "llm/llm.h"
#include "base/url.h"
#include <string.h>

typedef struct {
    const char *host;        /* the host, or a domain it is under */
    bool max_completion_tokens;
    int think_off;           /* llm.h's ya_llm_quirks.think_off */
    const char *effort;      /* think_off 1; NULL: the model's own (openai_least) */
    bool x_api_key;
} quirk;

static const quirk QUIRKS[] = {
    { "api.openai.com", true, 1, NULL, false },        /* gpt-5 and the o-series: max_completion_tokens */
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

static bool starts(const char *s, const char *with) { return !strncmp(s, with, strlen(with)); }

/* a version's number at *p, after a - or a . (gpt-5.4, opus-5-5): at most two digits (more is a date); 0 none */
static int version_part(const char **p) {
    const char *s = *p;
    if (*s != '-' && *s != '.') return 0;
    int n = 0, v = 0;
    for (s++; *s >= '0' && *s <= '9'; s++) if (++n <= 2) v = v * 10 + (*s - '0');
    if (n < 1 || n > 2) return 0;
    *p = s;
    return v;
}

/* The lowest reasoning_effort an OpenAI model takes, "" for nothing to send (its models as of 2026-12-28). A level the
 * model does not have is a 400, and there is no level they all have: "minimal" is gpt-5's own, "none" the large ones
 * from gpt-6 on refuse. "low" every one that reasons takes, but for the pro ones (medium or high at the least): it is
 * what one not named here gets, and the pro and the chat ones are left as they are. */
static const char *openai_least(const char *m) {
    static const struct { const char *start, *least; } NAMED[] = {   /* the first that fits */
        { "gpt-5.1-codex", "low" }, { "gpt-5.6-cyber", "low" }, { "gpt-5.", "none" },
        { "gpt-5-codex", "low" }, { "gpt-5", "minimal" },
        { "gpt-6-luna", "none" }, { "gpt-6-sol", "none" }, { "gpt-6.1-terra", "none" },
    };
    bool gpt = starts(m, "gpt-");
    const char *v = m + (gpt ? 3 : 0);
    bool reasons = gpt ? version_part(&v) >= 5 : m[0] == 'o' && m[1] >= '1' && m[1] <= '9';
    if (!reasons || strstr(m, "-pro") || strstr(m, "-chat")) return "";
    for (size_t i = 0; i < sizeof NAMED / sizeof NAMED[0]; i++)
        if (starts(m, NAMED[i].start)) return NAMED[i].least;
    return "low";
}

/* llm.h's claude_off, by the model's name wherever it is served (a cloud's or a relay's has more before and after it).
 * Anthropic's table, 2026-12-28: up to 4.8 they think only when asked to; from 5 on they do unless told not to, and
 * most of them cannot be told: those get the lowest effort, as one not known yet does. */
static int claude_off(const char *m) {
    const char *p = m ? strstr(m, "claude-") : NULL;
    if (!p) return 0;
    const char *family = p += strlen("claude-");
    while (*p >= 'a' && *p <= 'z') p++;
    if (p == family) return 0;   /* claude-3-5-sonnet, claude-2.1 */
    if (starts(family, "mythos-preview")) return 3;
    int major = version_part(&p), minor = major ? version_part(&p) : 0;
    if (major < 5) return 0;     /* (no number, "claude-opus-latest": not known which, nothing sent) */
    if (starts(family, "sonnet-") && major == 5 && minor == 5) return 2;
    if ((starts(family, "opus-") || starts(family, "sonnet-")) && major == 5 && !minor) return 1;
    if (starts(family, "haiku-") && major == 5 && minor == 5) return 1;
    return 3;
}

void ya_llm_quirks_for(const char *base_url, const char *model, ya_llm_quirks *q) {
    memset(q, 0, sizeof *q);
    q->claude_off = claude_off(model);
    yb_url u;
    if (!base_url || !yb_url_parse(base_url, &u)) return;
    for (size_t i = 0; i < sizeof QUIRKS / sizeof QUIRKS[0]; i++) {
        if (!under(u.host, QUIRKS[i].host)) continue;
        q->max_completion_tokens = QUIRKS[i].max_completion_tokens;
        q->think_off = QUIRKS[i].think_off;
        if (q->think_off == 1) yb_snprintf(q->effort, sizeof q->effort, "%s", QUIRKS[i].effort ? QUIRKS[i].effort : openai_least(model ? model : ""));
        q->x_api_key = QUIRKS[i].x_api_key;
        break;
    }
    if (q->think_off == 1 && !q->effort[0]) q->think_off = 0;
    /* OpenAI's older chat models take max_tokens */
    if (q->max_completion_tokens && model && (starts(model, "gpt-4") || starts(model, "gpt-3"))) q->max_completion_tokens = false;
}
