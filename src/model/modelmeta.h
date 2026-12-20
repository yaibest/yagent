/* What a provider's models can do, from models.dev (modelmeta.c parses and looks up, pure; modelmeta_state.c keeps
 * the table in use and fetches it). The bounds and the table are here so both see them. */
#ifndef YA_MODELMETA_H
#define YA_MODELMETA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define YA_META_FILE_MAX (8u << 20)   /* the file's bytes read at most; a larger one is refused, as a provider's list */
#define YA_META_PROVIDERS_MAX 512     /* providers kept; past it the rest are left out (dropped_providers) */
#define YA_META_MODELS_MAX 6000       /* models kept over all providers; past it the rest are left out (dropped_models) */
#define YA_META_EFFORTS_MAX 8         /* thinking levels kept per model; more are left out */
#define YA_META_ID_MAX 96             /* a provider's or model's id, bytes; a longer one is not kept */
#define YA_META_NAME_MAX 64           /* a display name, bytes */
#define YA_META_URL_MAX 200           /* a provider's API URL, bytes */
#define YA_META_LIMIT_MAX 100000000   /* a limit above this is not believed (as Claude Code's context window) */
#define YA_META_TRUNCATE 10000        /* a generated Codex catalog's tool-output truncation, tokens */

enum { YA_META_EFFORT_NONE = 0, YA_META_EFFORT_LEVELS, YA_META_EFFORT_TOGGLE, YA_META_EFFORT_BUDGET };   /* how a model's thinking is set */
enum { YA_META_HOW_NONE = 0, YA_META_HOW_ID, YA_META_HOW_CANONICAL, YA_META_HOW_SEGMENT };                 /* how a model was found */

typedef struct ya_meta_provider {
    char id[YA_META_ID_MAX + 1];
    char name[YA_META_NAME_MAX + 1];
    char api[YA_META_URL_MAX + 1];
    int first, n;   /* its models: models[first .. first + n) */
    int nall;       /* the models the file had for it (more than kept) */
} ya_meta_provider;

/* a model's prices (models.dev's cost), US dollars a million tokens; < 0: not told */
typedef struct { float in, out, cache_read, cache_write; } ya_meta_rates;
#define YA_META_TIERS_MAX 4           /* context tiers kept per model (its tiers, or context_over_200k); more are left out */

typedef struct ya_meta_model {
    char id[YA_META_ID_MAX + 1];
    char name[YA_META_NAME_MAX + 1];
    char canonical[YA_META_ID_MAX + 1];   /* canonical_model_id, "" none */
    int provider;                         /* into providers */
    unsigned char reasoning;              /* models.dev's reasoning flag */
    unsigned char kind;                   /* YA_META_EFFORT_* */
    unsigned char nefforts;
    char efforts[YA_META_EFFORTS_MAX][16];
    int budget_min, budget_max;           /* a budget_tokens option: 0 none */
    int context, input, output;           /* limit: 0 not told (or not believed) */
    bool deprecated;                      /* status: "deprecated" */
    bool priced;                          /* cost told (input or output) */
    ya_meta_rates cost;                   /* its prices below the first tier */
    unsigned char ntiers;
    struct { int above; ya_meta_rates r; } tiers[YA_META_TIERS_MAX];   /* a request whose context is over above: these, ascending */
} ya_meta_model;

typedef struct ya_meta {
    ya_meta_provider *providers;
    ya_meta_model *models;
    int nproviders, nmodels;
    int dropped_providers, dropped_models;   /* what the bounds left out */
    size_t bytes;                            /* of the text parsed */
    int64_t fetched_at;                      /* when it was fetched, 0 not known */
    int refs;                                /* ya_meta_ref's count; the loop's own */
} ya_meta;

typedef struct ya_meta_stats {
    int providers, models, dropped_providers, dropped_models;
    size_t bytes;
    int64_t fetched_at;
    int loads, fetches, failures;   /* cache reads, fetches asked for, fetches that gave nothing */
} ya_meta_stats;

/* ---- pure (modelmeta.c) ---- */
ya_meta *ya_meta_parse(const char *json, size_t len);   /* its answer into a table, NULL when it is not one */
void ya_meta_free(ya_meta *m);
const ya_meta_provider *ya_meta_provider_of(const ya_meta *m, const char *url, const char *preset);   /* NULL: two fit or none */
const ya_meta_model *ya_meta_model_of(const ya_meta *m, const ya_meta_provider *p, const char *id, int *how);   /* 0 none, 1 id, 2 canonical, 3 last segment */
int ya_meta_levels(const ya_meta *m, const ya_meta_provider *p, const char *model_id, const char **out, int max);   /* its levels, 0 none */
int ya_meta_kind(const ya_meta *m, const ya_meta_provider *p, const char *model_id, int *budget_min, int *budget_max);   /* YA_META_EFFORT_*, 0 unknown */
int ya_meta_context(const ya_meta *m, const ya_meta_provider *p, const char *model_id);   /* its context window, 0 not told */
/* The model whose prices a request to model_id is charged at, for the usage statistics (docs/design/product/usage.md Q5):
 * in the provider named provider_id (models.dev's id, NULL / "" none), else in its maker's (claude- is Anthropic's,
 * gpt- OpenAI's, glm- Zhipu's ...), else the first provider that has that id. NULL: none known, or none priced. */
const ya_meta_model *ya_meta_priced(const ya_meta *m, const char *provider_id, const char *model_id);
/* model's rates for a request with this much context (input, cache read and written together) */
ya_meta_rates ya_meta_rates_at(const ya_meta_model *x, int64_t context);
char *ya_meta_codex_catalog(const ya_meta *m, const ya_meta_provider *p, char *const *ids, int nids);   /* model_catalog_json's text, NULL none known */
ya_meta *ya_meta_load(const char *dir, int64_t *when);   /* the cached table in dir, *when fetched (0 not known) */
bool ya_meta_store(const char *dir, const char *json, size_t len, int64_t when);   /* the fetched text and when, into dir's cache */

#endif
