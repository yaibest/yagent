/* models.dev's table (core/agent/modelmeta.c): the answer's shapes, the lookups, the bounds and the cache's files. */
#include "os/fs.h"
#include "unit.h"
#include "model/modelmeta.h"
#include "base/util.h"
#include <yyjson.h>
#include <stdlib.h>
#include <string.h>
#include <stdlib.h>
#include <string.h>

/* two providers, the shapes models.dev answers with (checked against https://models.dev/api.json on 2026-12-04):
 * levels, a toggle, a token budget, no reasoning, an image model, an OpenRouter-style key */
static const char *FIXTURE =
    "{\"deepseek\":{\"id\":\"deepseek\",\"name\":\"DeepSeek\",\"api\":\"https://api.deepseek.com\",\"doc\":\"https://api-docs.deepseek.com\","
    "\"models\":{"
    "\"deepseek-v4-pro\":{\"id\":\"deepseek-v4-pro\",\"name\":\"DeepSeek V4 Pro\",\"reasoning\":true,"
    "\"reasoning_options\":[{\"type\":\"effort\",\"values\":[\"low\",\"medium\",\"high\"]}],"
    "\"limit\":{\"context\":128000,\"input\":120000,\"output\":65536},\"canonical_model_id\":\"deepseek-v4-pro\"},"
    "\"deepseek-v4-flash\":{\"id\":\"deepseek-v4-flash\",\"name\":\"DeepSeek V4 Flash\",\"reasoning\":false,\"reasoning_options\":[],"
    "\"limit\":{\"context\":1000000,\"input\":990000,\"output\":8192}},"
    "\"deepseek-image\":{\"id\":\"deepseek-image\",\"type\":\"image\",\"reasoning\":false},"
    "\"deepseek-v4-reasoner\":{\"id\":\"deepseek-v4-reasoner\",\"reasoning\":true,\"reasoning_options\":[{\"type\":\"budget_tokens\",\"min\":1024,\"max\":32768}],"
    "\"limit\":{\"context\":0,\"input\":0,\"output\":0}}}},"
    "\"openrouter\":{\"id\":\"openrouter\",\"name\":\"OpenRouter\",\"api\":\"https://openrouter.ai/api/v1\","
    "\"models\":{"
    "\"deepseek/deepseek-v4-pro\":{\"id\":\"deepseek/deepseek-v4-pro\",\"name\":\"DeepSeek V4 Pro (OpenRouter)\",\"reasoning\":true,"
    "\"reasoning_options\":[{\"type\":\"toggle\"},{\"type\":\"effort\",\"values\":[\"none\",\"minimal\",\"low\",\"medium\",\"high\",\"xhigh\",\"max\",\"low\"]}],"
    "\"limit\":{\"context\":163840,\"input\":163840,\"output\":393216},\"canonical_model_id\":\"deepseek-v4-pro\"},"
    "\"vendor/two\":{\"id\":\"vendor/two\",\"reasoning\":true,\"reasoning_options\":[{\"type\":\"effort\",\"values\":[\"high\"]}]},"
    "\"other/two\":{\"id\":\"other/two\",\"reasoning\":true,\"reasoning_options\":[{\"type\":\"effort\",\"values\":[\"low\"]}]},"
    "\"broken\":{\"id\":\"broken\",\"reasoning\":true,\"reasoning_options\":[{\"type\":\"effort\",\"values\":[\"a very long level name\",\"Ok!\",\"high\"]},{\"type\":\"new_kind\"}]}}}}";

static bool has_level(const ya_meta *m, const ya_meta_provider *p, const char *model, const char *level) {
    const char *out[YA_META_EFFORTS_MAX];
    int n = ya_meta_levels(m, p, model, out, YA_META_EFFORTS_MAX);
    for (int i = 0; i < n; i++) if (!strcmp(out[i], level)) return true;
    return false;
}

void test_modelmeta(void) {
    ya_meta *m = ya_meta_parse(FIXTURE, strlen(FIXTURE));
    CHECK(m != NULL);
    if (!m) return;
    CHECK(m->nproviders == 2 && m->nmodels == 7);   /* the image model is not one to chat with */
    CHECK(m->dropped_providers == 0 && m->dropped_models == 0 && m->bytes == strlen(FIXTURE));

    /* the provider of a profile: its URL (slashes and case aside), else the only one of that host, else its preset's name */
    const ya_meta_provider *ds = ya_meta_provider_of(m, "https://api.deepseek.com", NULL);
    const ya_meta_provider *or_ = ya_meta_provider_of(m, "https://openrouter.ai/api/v1/", NULL);
    CHECK(ds && !strcmp(ds->id, "deepseek") && ds->n == 3 && ds->nall == 4);   /* the image model left out */
    CHECK(or_ && !strcmp(or_->id, "openrouter"));
    CHECK(ya_meta_provider_of(m, "https://API.DeepSeek.COM/", NULL) == ds);
    CHECK(ya_meta_provider_of(m, "https://api.deepseek.com/anthropic", NULL) == ds);   /* the same host, only one */
    CHECK(ya_meta_provider_of(m, "https://api.example.com", "DeepSeek") == ds);
    CHECK(ya_meta_provider_of(m, "https://api.example.com", "deepseek") == ds);
    CHECK(ya_meta_provider_of(m, "https://api.example.com", "Nothing") == NULL);   /* never guessed */
    CHECK(ya_meta_provider_of(m, NULL, NULL) == NULL && ya_meta_provider_of(NULL, "https://api.deepseek.com", NULL) == NULL);

    /* a model inside its own provider: the id, else the canonical id, else the only one with that last segment */
    int how = 0;
    const ya_meta_model *pro = ya_meta_model_of(m, ds, "deepseek-v4-pro", &how);
    CHECK(pro && how == YA_META_HOW_ID && pro->context == 128000 && pro->output == 65536 && pro->input == 120000);
    CHECK(ya_meta_context(m, ds, "deepseek-v4-pro") == 128000);
    CHECK(ya_meta_context(m, or_, "deepseek-v4-pro") == 163840);   /* the same model, another provider's limits */
    CHECK(ya_meta_model_of(m, or_, "deepseek-v4-pro", &how) != NULL && how == YA_META_HOW_CANONICAL);
    CHECK(ya_meta_model_of(m, or_, "deepseek/deepseek-v4-pro", &how) != NULL && how == YA_META_HOW_ID);
    CHECK(ya_meta_model_of(m, ds, "deepseek-v4-pro", &how) == pro);
    CHECK(ya_meta_model_of(m, or_, "two", &how) == NULL && how == YA_META_HOW_NONE);   /* vendor/two and other/two: not guessed */
    CHECK(ya_meta_model_of(m, ds, "deepseek-image", NULL) == NULL);   /* not a model to chat with */
    CHECK(ya_meta_model_of(m, ds, "nope", &how) == NULL && how == YA_META_HOW_NONE);
    CHECK(ya_meta_model_of(m, NULL, "deepseek-v4-pro", NULL) == NULL);
    CHECK(ya_meta_context(m, ds, "deepseek-v4-reasoner") == 0);   /* 0 in the file: not told */

    /* the levels: the file's order, each once, at most YA_META_EFFORTS_MAX, only names a level may have */
    const char *out[YA_META_EFFORTS_MAX];
    int n = ya_meta_levels(m, ds, "deepseek-v4-pro", out, YA_META_EFFORTS_MAX);
    CHECK(n == 3 && !strcmp(out[0], "low") && !strcmp(out[1], "medium") && !strcmp(out[2], "high"));
    n = ya_meta_levels(m, or_, "deepseek/deepseek-v4-pro", out, YA_META_EFFORTS_MAX);
    CHECK(n == 7 && !strcmp(out[0], "none") && !strcmp(out[6], "max"));   /* the second "low" once, 8 values kept */
    n = ya_meta_levels(m, or_, "broken", out, YA_META_EFFORTS_MAX);
    CHECK(n == 1 && !strcmp(out[0], "high"));   /* "a very long level name" and "Ok!" are not levels */
    CHECK(ya_meta_levels(m, ds, "deepseek-v4-flash", out, YA_META_EFFORTS_MAX) == 0);
    CHECK(ya_meta_levels(m, ds, "nope", out, YA_META_EFFORTS_MAX) == 0);
    CHECK(has_level(m, ds, "deepseek-v4-pro", "medium") && !has_level(m, ds, "deepseek-v4-pro", "xhigh"));

    /* what kind of setting a model has */
    int lo = 0, hi = 0;
    CHECK(ya_meta_kind(m, ds, "deepseek-v4-pro", &lo, &hi) == YA_META_EFFORT_LEVELS && hi == 0);
    CHECK(ya_meta_kind(m, ds, "deepseek-v4-reasoner", &lo, &hi) == YA_META_EFFORT_BUDGET && lo == 1024 && hi == 32768);
    CHECK(ya_meta_kind(m, ds, "deepseek-v4-flash", &lo, &hi) == YA_META_EFFORT_NONE);
    CHECK(ya_meta_kind(m, ds, "nope", &lo, &hi) == YA_META_EFFORT_NONE);
    CHECK(ya_meta_kind(m, or_, "deepseek/deepseek-v4-pro", NULL, NULL) == YA_META_EFFORT_LEVELS);   /* levels win over a toggle */
    CHECK(ya_meta_kind(m, or_, "broken", NULL, NULL) == YA_META_EFFORT_LEVELS);   /* an unknown option type is left out */

    /* a Codex catalog: the fields codex 0.172 requires, the models it does not know left out */
    char *ids[] = { (char *)"deepseek-v4-pro", (char *)"nope", (char *)"deepseek-v4-flash" };
    char *cat = ya_meta_codex_catalog(m, ds, ids, 3);
    CHECK(cat != NULL);
    if (cat) {
        yyjson_doc *cd = yyjson_read(cat, strlen(cat), 0);
        yyjson_val *models = yyjson_obj_get(yyjson_doc_get_root(cd), "models");
        CHECK(yyjson_arr_size(models) == 2);
        yyjson_val *first = yyjson_arr_get_first(models);
        CHECK(!strcmp(yyjson_get_str(yyjson_obj_get(first, "slug")), "deepseek-v4-pro"));
        CHECK(!strcmp(yyjson_get_str(yyjson_obj_get(first, "display_name")), "DeepSeek V4 Pro"));
        CHECK(yyjson_arr_size(yyjson_obj_get(first, "supported_reasoning_levels")) == 3);
        CHECK(yyjson_is_str(yyjson_obj_get(first, "base_instructions")));   /* required by codex, empty */
        CHECK(!strcmp(yyjson_get_str(yyjson_obj_get(first, "shell_type")), "default"));
        CHECK(yyjson_get_bool(yyjson_obj_get(first, "supported_in_api")));
        CHECK(yyjson_get_int(yyjson_obj_get(first, "priority")) == 0);
        CHECK(yyjson_get_int(yyjson_obj_get(first, "context_window")) == 128000);
        CHECK(yyjson_arr_size(yyjson_obj_get(yyjson_arr_get(models, 1), "supported_reasoning_levels")) == 0);
        yyjson_doc_free(cd);
        free(cat);
    }
    char *none[] = { (char *)"nope" };
    CHECK(ya_meta_codex_catalog(m, ds, none, 1) == NULL);
    CHECK(ya_meta_codex_catalog(m, ds, NULL, 0) == NULL);
    ya_meta_free(m);

    /* not a models.dev answer */
#define NOT_META(s) ya_meta_parse(s, strlen(s))
    CHECK(NOT_META("[]") == NULL);
    CHECK(NOT_META("<html>") == NULL);
    CHECK(NOT_META("{\"a\":{\"models\":[]}}") == NULL);   /* no provider with models */
    CHECK(NOT_META("{\"a\":1}") == NULL);
    CHECK(NOT_META("{\"a\":{\"models\":{\"m\":{\"id\":\"m\"}}") == NULL);   /* cut off */
    CHECK(NOT_META("") == NULL);
    CHECK(ya_meta_parse(NULL, 0) == NULL);
#undef NOT_META

    /* an id of the longest length kept, one byte more not (the buffer's NUL counted) */
    {
        yb_buf one = { 0 };
        yb_buf_puts(&one, "{\"p\":{\"id\":\"p\",\"api\":\"https://p\",\"models\":{\"");
        for (int i = 0; i < YA_META_ID_MAX; i++) yb_buf_puts(&one, "a");
        yb_buf_puts(&one, "\":{\"id\":\"");
        for (int i = 0; i < YA_META_ID_MAX; i++) yb_buf_puts(&one, "a");
        yb_buf_puts(&one, "\"},\"");
        for (int i = 0; i < YA_META_ID_MAX + 1; i++) yb_buf_puts(&one, "b");
        yb_buf_puts(&one, "\":{\"id\":\"");
        for (int i = 0; i < YA_META_ID_MAX + 1; i++) yb_buf_puts(&one, "b");
        yb_buf_puts(&one, "\"}}}}");
        m = ya_meta_parse(one.p, one.len);
        CHECK(m && m->nmodels == 1 && m->dropped_models == 1 && m->providers[0].nall == 2);   /* the longer one is not kept */
        if (m) {
            char id[YA_META_ID_MAX + 1];
            memset(id, 'a', YA_META_ID_MAX);
            id[YA_META_ID_MAX] = 0;
            CHECK(ya_meta_model_of(m, &m->providers[0], id, NULL) != NULL);
            memset(id, 'b', YA_META_ID_MAX);
            id[YA_META_ID_MAX] = 0;
            CHECK(ya_meta_model_of(m, &m->providers[0], id, NULL) == NULL);
        }
        ya_meta_free(m);
        yb_buf_free(&one);
    }

    /* a provider whose id does not fit is not kept (every provider in the table has one), its models counted */
    {
        yb_buf one = { 0 };
        yb_buf_puts(&one, "{\"");
        for (int i = 0; i < YA_META_ID_MAX + 1; i++) yb_buf_puts(&one, "p");
        yb_buf_puts(&one, "\":{\"api\":\"https://p\",\"models\":{\"m\":{\"id\":\"m\"}}}}");
        m = ya_meta_parse(one.p, one.len);
        CHECK(m == NULL);   /* no provider left: not a table */
        yb_buf_free(&one);
    }

    /* the same id twice in a provider: the first is kept, the second counted as left out */
    {
        const char *twice = "{\"p\":{\"id\":\"p\",\"api\":\"https://p\",\"models\":{\"m\":{\"id\":\"m\",\"limit\":{\"context\":1000}},\"m\":{\"id\":\"m\",\"limit\":{\"context\":2000}}}}}";
        m = ya_meta_parse(twice, strlen(twice));
        CHECK(m && m->nmodels == 1 && m->dropped_models == 1 && ya_meta_context(m, &m->providers[0], "m") == 1000);
        ya_meta_free(m);
    }

    /* the bounds: what is left out is counted, the table does not grow */
    yb_buf b = { 0 };
    yb_buf_puts(&b, "{\"p\":{\"id\":\"p\",\"api\":\"https://p\",\"models\":{");
    for (int i = 0; i < YA_META_MODELS_MAX + 25; i++) {
        char one[128];
        snprintf(one, sizeof one, "%s\"m%d\":{\"id\":\"m%d\",\"reasoning\":true,\"reasoning_options\":[{\"type\":\"effort\",\"values\":[\"low\"]}]}", i ? "," : "", i, i);
        yb_buf_puts(&b, one);
    }
    yb_buf_puts(&b, "}}}");
    m = ya_meta_parse(b.p, b.len);
    CHECK(m && m->nmodels == YA_META_MODELS_MAX && m->dropped_models == 25 && m->nproviders == 1);
    CHECK(m && m->providers[0].nall == YA_META_MODELS_MAX + 25 && m->providers[0].n == YA_META_MODELS_MAX);
    ya_meta_free(m);
    yb_buf_free(&b);

    yb_buf_puts(&b, "{");
    for (int i = 0; i < YA_META_PROVIDERS_MAX + 7; i++) {
        char one[160];
        snprintf(one, sizeof one, "%s\"p%d\":{\"id\":\"p%d\",\"api\":\"https://p%d\",\"models\":{\"m\":{\"id\":\"m\"}}}", i ? "," : "", i, i, i);
        yb_buf_puts(&b, one);
    }
    yb_buf_puts(&b, "}");
    m = ya_meta_parse(b.p, b.len);
    CHECK(m && m->nproviders == YA_META_PROVIDERS_MAX && m->dropped_providers == 7 && m->dropped_models == 7);
    ya_meta_free(m);
    yb_buf_free(&b);

    /* the cache's files: what was stored comes back with when it was fetched; a file that is not one, or larger
     * than YA_META_FILE_MAX, is refused (and left as it is) */
    char dir[512];
    char *tmp = unit_tmpdir(dir, sizeof dir, "ycode-meta");
    CHECK(tmp != NULL);
    if (tmp) {
        CHECK(ya_meta_load(tmp, NULL) == NULL);   /* nothing there yet */
        CHECK(ya_meta_store(tmp, FIXTURE, strlen(FIXTURE), 1700000000));
        int64_t when = 0;
        m = ya_meta_load(tmp, &when);
        CHECK(m && when == 1700000000 && m->nproviders == 2 && m->nmodels == 7);
        ya_meta_free(m);
        CHECK(ya_meta_store(tmp, "{\"x\":{}}", 8, 1700000001));
        m = ya_meta_load(tmp, &when);
        CHECK(m == NULL && when == 1700000001);   /* the time is read, the table is not one */
        CHECK(ya_meta_store(tmp, "", 0, 1) == false);
        yb_buf big = { 0 };
        for (int i = 0; i < (int)(YA_META_FILE_MAX / 16) + 16; i++) yb_buf_puts(&big, "0123456789abcdef");
        char *path = yb_printf("%s/cache/models.dev.json", tmp);
        CHECK(yb_fs_write_atomic(path, big.p, big.len, YB_FS_FILE_SHARED, NULL));
        free(path);
        CHECK(ya_meta_load(tmp, NULL) == NULL);   /* larger than the cap: refused, not read into memory */
        yb_buf_free(&big);
        unit_rmtree(tmp);
    }
}
