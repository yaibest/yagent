/* What a provider's models can do, from models.dev (https://models.dev/api.json): for each provider its API URL and
 * its models, for each model whether it reasons and how its thinking is set (reasoning_options: levels, a toggle or
 * a token budget) and its token limits (limit.context / input / output).
 *
 * ycode asks it only for what the agent does not say. A third-party model is not in Codex's or Claude Code's own
 * list: codex 0.172's model/list answers with OpenAI's eleven models whatever model_provider is (checked
 * 2026-12-04), thread/start takes any model id but reports reasoningEffort null and warns that it uses fallback
 * metadata, so neither the thinking levels nor the context window of such a model are known to it. What the agent
 * reports is still what ycode shows; this is the next source, and the hardcoded guesses (272000, 200000) the last.
 *
 * This file is pure: the table, the lookups, the catalog and the cache's files (the unit tests and fuzz_modelmeta
 * call them alone). The table in use, the fetch and the options built from it are modelmeta_state.c's. The parsed
 * table is bounded: past YA_META_PROVIDERS_MAX / YA_META_MODELS_MAX the rest is left out and counted (dropped_*),
 * and only the fields ycode uses are kept. */
#include "model/modelmeta.h"
#include "base/util.h"
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "os/memzone.h"
#include "os/fs.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- the table ---- */

static const char *jstr(yyjson_val *o, const char *key) { return yyjson_get_str(yyjson_obj_get(o, key)); }   /* NULL: not a string */

/* s into dst (cap bytes, the NUL counted): false when there is nothing or it does not fit (dst emptied) */
static bool put(char *dst, size_t cap, const char *s) {
    dst[0] = 0;
    if (!s || !*s) return false;
    size_t n = strlen(s);
    if (n >= cap) return false;
    memcpy(dst, s, n + 1);
    return true;
}

/* a thinking level's name as models.dev writes it: 1..15 bytes of [a-z0-9_-] */
static bool level_ok(const char *s) {
    size_t n = strlen(s);
    if (!n || n > 15) return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
    }
    return true;
}

static int limit_of(yyjson_val *lim, const char *key) {
    if (!yyjson_is_obj(lim)) return 0;
    double v = yyjson_get_num(yyjson_obj_get(lim, key));
    if (!(v > 0) || v > YA_META_LIMIT_MAX) return 0;
    return (int)v;
}

static float rate_of(yyjson_val *o, const char *key) {   /* a price; < 0 not told, or not believable */
    yyjson_val *v = yyjson_obj_get(o, key);
    if (!yyjson_is_num(v)) return -1;
    double d = yyjson_get_num(v);
    return d >= 0 && d < 100000 ? (float)d : -1;
}

static ya_meta_rates rates_of(yyjson_val *o) {
    ya_meta_rates r = { rate_of(o, "input"), rate_of(o, "output"), rate_of(o, "cache_read"), rate_of(o, "cache_write") };
    return r;
}

/* cost: its prices, its context tiers ({tier: {type: "context", size}}), else context_over_200k as one above 200000 */
static void take_cost(ya_meta_model *x, yyjson_val *cost) {
    if (!yyjson_is_obj(cost)) return;
    x->cost = rates_of(cost);
    x->priced = x->cost.in >= 0 || x->cost.out >= 0;
    if (!x->priced) return;
    yyjson_val *tiers = yyjson_obj_get(cost, "tiers"), *t;
    size_t i, n;
    yyjson_arr_foreach(tiers, i, n, t) {
        yyjson_val *tier = yyjson_obj_get(t, "tier");
        const char *type = yyjson_get_str(yyjson_obj_get(tier, "type"));
        double size = yyjson_get_num(yyjson_obj_get(tier, "size"));
        if (!type || strcmp(type, "context") || !(size > 0) || size > YA_META_LIMIT_MAX || x->ntiers >= YA_META_TIERS_MAX) continue;
        int k = x->ntiers++;
        while (k > 0 && x->tiers[k - 1].above > (int)size) { x->tiers[k] = x->tiers[k - 1]; k--; }   /* ascending */
        x->tiers[k].above = (int)size;
        x->tiers[k].r = rates_of(t);
    }
    yyjson_val *over = yyjson_obj_get(cost, "context_over_200k");
    if (!x->ntiers && yyjson_is_obj(over)) { x->tiers[0].above = 200000; x->tiers[0].r = rates_of(over); x->ntiers = 1; }
}

/* a model's reasoning_options: the levels of an "effort" option (each once, in the file's order), else what kind of
 * setting it has (a toggle, a token budget). A type ycode does not know is left out: the field is new upstream. */
static void take_options(ya_meta_model *x, yyjson_val *opts) {
    if (!yyjson_is_arr(opts)) return;
    size_t i, n, j, k;
    yyjson_val *o, *v;
    yyjson_arr_foreach(opts, i, n, o) {
        const char *type = jstr(o, "type");
        if (!type) continue;
        if (!strcmp(type, "effort")) {
            yyjson_val *vals = yyjson_obj_get(o, "values");
            if (!yyjson_is_arr(vals)) continue;
            yyjson_arr_foreach(vals, j, k, v) {
                const char *s = yyjson_get_str(v);
                if (!s || !level_ok(s) || x->nefforts >= YA_META_EFFORTS_MAX) continue;
                bool seen = false;
                for (int q = 0; q < x->nefforts; q++) seen |= !strcmp(x->efforts[q], s);
                if (seen) continue;
                yb_snprintf(x->efforts[x->nefforts++], sizeof x->efforts[0], "%s", s);
            }
            if (x->nefforts) x->kind = YA_META_EFFORT_LEVELS;
        } else if (!strcmp(type, "toggle")) {
            if (x->kind == YA_META_EFFORT_NONE) x->kind = YA_META_EFFORT_TOGGLE;
        } else if (!strcmp(type, "budget_tokens")) {
            double lo = yyjson_get_num(yyjson_obj_get(o, "min")), hi = yyjson_get_num(yyjson_obj_get(o, "max"));
            if (hi > 0 && hi <= YA_META_LIMIT_MAX) { x->budget_max = (int)hi; x->budget_min = lo > 0 ? (int)lo : 0; }
            if (x->kind == YA_META_EFFORT_NONE) x->kind = YA_META_EFFORT_BUDGET;
        }
    }
}

/* models.dev's answer into a table of what ycode uses; NULL when it is not one (not an object, no provider with
 * models). The text is not kept: `len` bytes are read, however large the file */
/* the parse's memory (several times the 8 MB file) from a zone, so it goes back to the system when done rather than
 * staying in the allocator's cache (os/memzone.h) */
static void *za_malloc(void *ctx, size_t n) { return yb_mzone_alloc(ctx, n); }
static void *za_realloc(void *ctx, void *p, size_t old, size_t n) { (void)old; return yb_mzone_realloc(ctx, p, n); }
static void za_free(void *ctx, void *p) { yb_mzone_free(ctx, p); }

ya_meta *ya_meta_parse(const char *json, size_t len) {
    yb_mzone *zone = yb_mzone_new();
    yyjson_alc alc = { za_malloc, za_realloc, za_free, zone };
    yyjson_doc *d = json ? yyjson_read_opts((char *)json, len, 0, &alc, NULL) : NULL;
    yyjson_val *root = yyjson_doc_get_root(d);
    if (!yyjson_is_obj(root)) { yyjson_doc_free(d); yb_mzone_destroy(zone); return NULL; }
    ya_meta *m = calloc(1, sizeof *m);
    if (!m) abort();
    m->bytes = len;
    m->providers = calloc(YA_META_PROVIDERS_MAX, sizeof *m->providers);
    m->models = calloc(YA_META_MODELS_MAX, sizeof *m->models);
    if (!m->providers || !m->models) abort();
    size_t i, n, j, k;
    yyjson_val *pk, *pv, *mk, *mv;
    yyjson_obj_foreach(root, i, n, pk, pv) {
        const char *pid = yyjson_get_str(pk);
        if (!pid || !yyjson_is_obj(pv)) continue;
        yyjson_val *models = yyjson_obj_get(pv, "models");
        if (!yyjson_is_obj(models)) continue;   /* not a provider of models */
        ya_meta_provider *p = NULL;   /* one ycode cannot name is not kept: every provider in the table has an id */
        if (m->nproviders < YA_META_PROVIDERS_MAX) {
            p = &m->providers[m->nproviders];
            memset(p, 0, sizeof *p);
            if (!put(p->id, sizeof p->id, jstr(pv, "id")) && !put(p->id, sizeof p->id, pid)) p = NULL;
        }
        if (!p) m->dropped_providers++;
        else {
            m->nproviders++;
            put(p->name, sizeof p->name, jstr(pv, "name"));
            put(p->api, sizeof p->api, jstr(pv, "api"));
            p->first = m->nmodels;
        }
        int nall = 0;
        yyjson_obj_foreach(models, j, k, mk, mv) {
            nall++;
            if (!p) { m->dropped_models++; continue; }
            if (!yyjson_is_obj(mv) || jstr(mv, "type")) continue;   /* an image, a speech or a transcription model */
            const char *id = jstr(mv, "id") ? jstr(mv, "id") : yyjson_get_str(mk);
            if (!id || !*id) continue;
            if (m->nmodels >= YA_META_MODELS_MAX) { m->dropped_models++; continue; }
            ya_meta_model *x = &m->models[m->nmodels];
            memset(x, 0, sizeof *x);
            if (!put(x->id, sizeof x->id, id)) { m->dropped_models++; continue; }   /* an id too long to keep */
            bool again = false;   /* the same id twice in a provider: the first one is kept, the lookups stay unambiguous */
            for (int q = p->first; q < m->nmodels; q++) again |= !strcmp(m->models[q].id, x->id);
            if (again) { m->dropped_models++; continue; }
            put(x->name, sizeof x->name, jstr(mv, "name"));
            put(x->canonical, sizeof x->canonical, jstr(mv, "canonical_model_id"));
            x->provider = m->nproviders - 1;
            x->reasoning = yyjson_get_bool(yyjson_obj_get(mv, "reasoning")) ? 1 : 0;
            const char *st = jstr(mv, "status");
            x->deprecated = st && !strcmp(st, "deprecated");
            take_options(x, yyjson_obj_get(mv, "reasoning_options"));
            yyjson_val *lim = yyjson_obj_get(mv, "limit");
            x->context = limit_of(lim, "context");
            x->input = limit_of(lim, "input");
            x->output = limit_of(lim, "output");
            take_cost(x, yyjson_obj_get(mv, "cost"));
            m->nmodels++;
        }
        if (p) { p->n = m->nmodels - p->first; p->nall = nall; }
    }
    yyjson_doc_free(d);
    yb_mzone_destroy(zone);
    if (!m->nproviders) { ya_meta_free(m); return NULL; }
    return m;
}

void ya_meta_free(ya_meta *m) {
    if (!m) return;
    free(m->providers);
    free(m->models);
    free(m);
}

/* ---- lookups ---- */

static bool same_url(const char *a, const char *b) {   /* trailing slashes aside, case aside */
    if (!a || !b || !*a || !*b) return false;
    size_t na = strlen(a), nb = strlen(b);
    while (na && a[na - 1] == '/') na--;
    while (nb && b[nb - 1] == '/') nb--;
    return na && na == nb && !strncasecmp(a, b, na);
}

/* a URL's host, lowercased, without userinfo and port; false when it is not a URL with a host */
static bool host_of(const char *u, char *out, size_t cap) {
    const char *p = strstr(u, "://");
    if (!p) return false;
    p += 3;
    const char *e = p + strcspn(p, "/?#");
    const char *at = memchr(p, '@', (size_t)(e - p));
    if (at) p = at + 1;
    size_t n = (size_t)(e - p);
    const char *colon = memchr(p, ':', n);
    if (colon) n = (size_t)(colon - p);
    if (!n || n >= cap) return false;
    for (size_t i = 0; i < n; i++) out[i] = (char)tolower((unsigned char)p[i]);
    out[n] = 0;
    return true;
}

/* The provider a profile talks to: the one whose api is the profile's URL (trailing slashes aside), else the only
 * one with the same host, else the one named like the profile's preset. NULL when two fit or none does: a profile
 * ycode cannot place is told as unknown, never guessed. */
const ya_meta_provider *ya_meta_provider_of(const ya_meta *m, const char *url, const char *preset) {
    if (!m) return NULL;
    char ph[256], h[256];
    bool have_host = url && *url && host_of(url, ph, sizeof ph);
    const ya_meta_provider *by_host = NULL;
    bool host_two = false;
    for (int i = 0; i < m->nproviders; i++) {
        const ya_meta_provider *p = &m->providers[i];
        if (same_url(url, p->api)) return p;
        if (have_host && p->api[0] && host_of(p->api, h, sizeof h) && !strcmp(h, ph)) {
            if (by_host) host_two = true;
            else by_host = p;
        }
    }
    if (by_host && !host_two) return by_host;
    if (preset && *preset) {
        const ya_meta_provider *by_name = NULL;
        bool name_two = false;
        for (int i = 0; i < m->nproviders; i++) {
            const ya_meta_provider *p = &m->providers[i];
            if ((p->name[0] && !strcasecmp(p->name, preset)) || !strcasecmp(p->id, preset)) {
                if (by_name) name_two = true;
                else by_name = p;
            }
        }
        if (by_name && !name_two) return by_name;
    }
    return NULL;
}

static const char *segment(const char *id) {   /* "vendor/model" -> "model" */
    const char *s = strrchr(id, '/');
    return s && s[1] ? s + 1 : id;
}

/* A provider's model by the id a profile uses: the id itself, else the one whose canonical_model_id is that id, else
 * the only one whose last path segment is (an OpenRouter-style "vendor/model" against a plain id, or the reverse).
 * *how says which rule found it (YA_META_HOW_*); NULL when none or more than one fits. The same model differs from
 * provider to provider (deepseek-v4-pro's output limit is 65536, 384000 or 393216 by the provider), so a model is
 * only ever looked up inside its own provider. */
const ya_meta_model *ya_meta_model_of(const ya_meta *m, const ya_meta_provider *p, const char *id, int *how) {
    if (how) *how = YA_META_HOW_NONE;
    if (!m || !p || !id || !*id) return NULL;
    int end = p->first + p->n;
    for (int i = p->first; i < end; i++)
        if (!strcmp(m->models[i].id, id)) { if (how) *how = YA_META_HOW_ID; return &m->models[i]; }
    const ya_meta_model *found = NULL;
    int n = 0;
    for (int i = p->first; i < end; i++)
        if (m->models[i].canonical[0] && !strcmp(m->models[i].canonical, id)) { found = &m->models[i]; n++; }
    if (n == 1) { if (how) *how = YA_META_HOW_CANONICAL; return found; }
    found = NULL;
    n = 0;
    const char *seg = segment(id);
    for (int i = p->first; i < end; i++)
        if (!strcmp(segment(m->models[i].id), seg)) { found = &m->models[i]; n++; }
    if (n == 1) { if (how) *how = YA_META_HOW_SEGMENT; return found; }
    return NULL;
}

static const ya_meta_provider *provider_by_id(const ya_meta *m, const char *id) {
    for (int i = 0; id && *id && i < m->nproviders; i++)
        if (!strcmp(m->providers[i].id, id)) return &m->providers[i];
    return NULL;
}

/* the maker of a model by its id's start: whose prices a log's bare model name is charged at */
static const char *maker_of(const char *id) {
    static const struct { const char *prefix, *provider; } MAKERS[] = {
        { "claude", "anthropic" }, { "gpt", "openai" }, { "o1", "openai" }, { "o3", "openai" }, { "o4", "openai" }, { "codex", "openai" },
        { "gemini", "google" }, { "glm", "zhipuai" }, { "kimi", "moonshotai" }, { "minimax", "minimax" }, { "deepseek", "deepseek" },
        { "qwen", "alibaba" }, { "grok", "xai" }, { "mimo", "xiaomi" },
    };
    const char *s = segment(id);
    for (size_t i = 0; i < sizeof MAKERS / sizeof MAKERS[0]; i++) {
        size_t n = strlen(MAKERS[i].prefix);
        if (!strncasecmp(s, MAKERS[i].prefix, n)) return MAKERS[i].provider;
    }
    return NULL;
}

const ya_meta_model *ya_meta_priced(const ya_meta *m, const char *provider_id, const char *model_id) {
    if (!m || !model_id || !*model_id) return NULL;
    const ya_meta_model *x = ya_meta_model_of(m, provider_by_id(m, provider_id), model_id, NULL);
    if (x && x->priced) return x;
    x = ya_meta_model_of(m, provider_by_id(m, maker_of(model_id)), model_id, NULL);
    if (x && x->priced) return x;
    for (int i = 0; i < m->nmodels; i++)   /* anyone's with that very id */
        if (m->models[i].priced && !strcmp(m->models[i].id, model_id)) return &m->models[i];
    return NULL;
}

ya_meta_rates ya_meta_rates_at(const ya_meta_model *x, int64_t context) {
    ya_meta_rates r = x->cost;
    for (int i = 0; i < x->ntiers; i++)
        if (context > x->tiers[i].above) {
            ya_meta_rates t = x->tiers[i].r;   /* a price a tier leaves out stays the one below */
            if (t.in >= 0) r.in = t.in;
            if (t.out >= 0) r.out = t.out;
            if (t.cache_read >= 0) r.cache_read = t.cache_read;
            if (t.cache_write >= 0) r.cache_write = t.cache_write;
        }
    return r;
}

/* A model's thinking levels as models.dev lists them (none, minimal, low, medium, high, xhigh, max): how many are
 * put in out (at most max), 0 when it has none to offer (a toggle, a token budget, nothing said, or a model ycode
 * does not know). The names in the UI's language are the caller's (modelmeta_state.c). */
int ya_meta_levels(const ya_meta *m, const ya_meta_provider *p, const char *model_id, const char **out, int max) {
    const ya_meta_model *x = ya_meta_model_of(m, p, model_id, NULL);
    if (!x || x->kind != YA_META_EFFORT_LEVELS) return 0;
    int n = x->nefforts < max ? x->nefforts : max;
    for (int i = 0; i < n; i++) out[i] = x->efforts[i];
    return n;
}

/* What kind of thinking setting a model has (YA_META_EFFORT_*), and its token budget when it is one; 0 when the
 * model is not known */
int ya_meta_kind(const ya_meta *m, const ya_meta_provider *p, const char *model_id, int *budget_min, int *budget_max) {
    const ya_meta_model *x = ya_meta_model_of(m, p, model_id, NULL);
    if (budget_min) *budget_min = x ? x->budget_min : 0;
    if (budget_max) *budget_max = x ? x->budget_max : 0;
    return x ? x->kind : YA_META_EFFORT_NONE;
}

/* A model's context window as models.dev has it, 0 when it does not say (or the model is not known) */
int ya_meta_context(const ya_meta *m, const ya_meta_provider *p, const char *model_id) {
    const ya_meta_model *x = ya_meta_model_of(m, p, model_id, NULL);
    return x ? x->context : 0;
}

/* A Codex model catalog (model_catalog_json) for the models of a provider profile, from what models.dev says of
 * them: {"models":[{slug, display_name, supported_reasoning_levels, shell_type, visibility, supported_in_api,
 * priority, support_verbosity, truncation_policy, experimental_supported_tools, base_instructions, context_window}]}.
 * NULL when none of the ids is known. Measured with codex 0.172 (2026-12-04): an entry without base_instructions (or
 * model_messages.instructions_template) is refused; an empty one is taken, and the catalog replaces Codex's own
 * models (model/list then lists only these). That is why this is not used on its own: see docs/agents-accounts.md. */
char *ya_meta_codex_catalog(const ya_meta *m, const ya_meta_provider *p, char *const *ids, int nids) {
    if (!m || !p || !ids || nids <= 0) return NULL;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(d), *arr = yyjson_mut_arr(d);
    int kept = 0;
    for (int q = 0; q < nids && kept < YA_META_MODELS_MAX; q++) {
        const ya_meta_model *x = ya_meta_model_of(m, p, ids[q], NULL);
        if (!x || !x->id[0]) continue;
        yyjson_mut_val *o = yyjson_mut_obj(d), *levels = yyjson_mut_arr(d), *tools = yyjson_mut_arr(d);
        yyjson_mut_obj_add_strcpy(d, o, "slug", x->id);
        yyjson_mut_obj_add_strcpy(d, o, "display_name", x->name[0] ? x->name : x->id);
        for (int i = 0; i < x->nefforts; i++) {
            yyjson_mut_val *l = yyjson_mut_obj(d);
            yyjson_mut_obj_add_strcpy(d, l, "effort", x->efforts[i]);
            yyjson_mut_obj_add_strcpy(d, l, "description", x->efforts[i]);
            yyjson_mut_arr_append(levels, l);
        }
        yyjson_mut_obj_add_val(d, o, "supported_reasoning_levels", levels);
        yyjson_mut_obj_add_str(d, o, "shell_type", "default");
        yyjson_mut_obj_add_str(d, o, "visibility", "list");
        yyjson_mut_obj_add_bool(d, o, "supported_in_api", true);
        yyjson_mut_obj_add_int(d, o, "priority", kept);
        yyjson_mut_obj_add_bool(d, o, "support_verbosity", false);
        yyjson_mut_val *tp = yyjson_mut_obj(d);
        yyjson_mut_obj_add_str(d, tp, "mode", "tokens");
        yyjson_mut_obj_add_int(d, tp, "limit", YA_META_TRUNCATE);
        yyjson_mut_obj_add_val(d, o, "truncation_policy", tp);
        yyjson_mut_obj_add_val(d, o, "experimental_supported_tools", tools);
        yyjson_mut_obj_add_str(d, o, "base_instructions", "");   /* required; ycode has none of Codex's to give */
        if (x->context > 0) yyjson_mut_obj_add_int(d, o, "context_window", x->context);
        yyjson_mut_arr_append(arr, o);
        kept++;
    }
    if (!kept) { yyjson_mut_doc_free(d); return NULL; }
    yyjson_mut_obj_add_val(d, root, "models", arr);
    yyjson_mut_doc_set_root(d, root);
    char *json = yyjson_mut_write(d, 0, NULL);
    yyjson_mut_doc_free(d);
    return json;
}

/* ---- the cache ---- */

static char *meta_path(const char *dir, const char *name) { return yb_printf("%s/cache/%s", dir, name); }

/* the cached table in dir, *when = when it was fetched (0: not known); NULL when there is no file, it is larger than
 * YA_META_FILE_MAX, or it is not a models.dev answer (the file is left as it is: the next fetch replaces it) */
ya_meta *ya_meta_load(const char *dir, int64_t *when) {
    if (when) *when = 0;
    if (!dir || !*dir) return NULL;
    char *mp = meta_path(dir, "models.dev.meta");
    size_t n = 0;
    char *meta = yb_fs_read(mp, 512, &n);
    free(mp);
    if (meta) {
        yyjson_doc *d = yyjson_read(meta, n, 0);
        double at = yyjson_get_num(yyjson_obj_get(yyjson_doc_get_root(d), "fetched_at"));
        if (when && at > 0) *when = (int64_t)at;
        yyjson_doc_free(d);
        free(meta);
    }
    char *jp = meta_path(dir, "models.dev.json");
    yb_mzone *zone = yb_mzone_new();   /* the 8 MB read into a block of its own, unmapped after (memzone.h) */
    char *json = NULL;
    FILE *f = fopen(jp, "rb");
    if (f && fseek(f, 0, SEEK_END) == 0) {
        long sz = ftell(f);
        if (sz > 0 && (unsigned long)sz <= YA_META_FILE_MAX && fseek(f, 0, SEEK_SET) == 0 && (json = yb_mzone_alloc(zone, (size_t)sz)) != NULL) {
            n = fread(json, 1, (size_t)sz, f);
            if (n != (size_t)sz) { yb_mzone_free(zone, json); json = NULL; }
        }
    }
    if (f) fclose(f);
    free(jp);
    if (!json) { yb_mzone_destroy(zone); return NULL; }
    ya_meta *m = ya_meta_parse(json, n);
    yb_mzone_free(zone, json);
    yb_mzone_destroy(zone);
    if (m && when) m->fetched_at = *when;
    return m;
}

/* the fetched text and when it was fetched into dir's cache (temporary files, then renamed) */
bool ya_meta_store(const char *dir, const char *json, size_t len, int64_t when) {
    if (!dir || !*dir || !json || !len) return false;
    char *cdir = yb_printf("%s/cache", dir);
    yb_fs_mkdirs(cdir, YB_FS_SHARED, NULL);
    free(cdir);
    char *jp = meta_path(dir, "models.dev.json"), *mp = meta_path(dir, "models.dev.meta");
    char *meta = yb_printf("{\"fetched_at\":%lld}", (long long)when);
    bool ok = yb_fs_write_atomic(jp, json, len, YB_FS_FILE_SHARED, NULL) && yb_fs_write_atomic(mp, meta, strlen(meta), YB_FS_FILE_SHARED, NULL);
    free(jp);
    free(mp);
    free(meta);
    return ok;
}
