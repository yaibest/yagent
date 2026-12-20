/* models.dev's answer (core/agent/modelmeta.c), any bytes in: a table within its bounds, every id and level of a
 * length the table keeps, the lookups answering inside the provider they were given, the catalog a JSON object of
 * models with the fields codex 0.172 requires. */
#include "model/modelmeta.h"
#include "base/util.h"
#include <yyjson.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    ya_meta *m = ya_meta_parse((const char *)data, size);
    if (m) {
        if (m->nproviders < 1 || m->nproviders > YA_META_PROVIDERS_MAX || m->nmodels < 0 || m->nmodels > YA_META_MODELS_MAX) abort();
        if (m->dropped_providers < 0 || m->dropped_models < 0 || m->bytes != size) abort();
        for (int i = 0; i < m->nproviders; i++) {
            const ya_meta_provider *p = &m->providers[i];
            if (!p->id[0] || strlen(p->id) > YA_META_ID_MAX || strlen(p->api) > YA_META_URL_MAX) abort();
            if (p->first < 0 || p->n < 0 || p->first + p->n > m->nmodels || p->n > p->nall) abort();
            for (int k = p->first; k < p->first + p->n; k++) {
                const ya_meta_model *x = &m->models[k];
                if (!x->id[0] || strlen(x->id) > YA_META_ID_MAX || strlen(x->name) > YA_META_NAME_MAX) abort();
                if (x->provider != i || x->nefforts > YA_META_EFFORTS_MAX || x->kind > YA_META_EFFORT_BUDGET) abort();
                if (x->context < 0 || x->context > YA_META_LIMIT_MAX || x->output < 0 || x->output > YA_META_LIMIT_MAX) abort();
                for (int q = 0; q < x->nefforts; q++)
                    if (!x->efforts[q][0] || strlen(x->efforts[q]) > 15) abort();
                const char *levels[YA_META_EFFORTS_MAX];
                if (ya_meta_levels(m, p, x->id, levels, YA_META_EFFORTS_MAX) != x->nefforts) abort();
                if (ya_meta_context(m, p, x->id) != x->context) abort();
            }
        }
        /* the lookups with the first provider and whatever the input says */
        const ya_meta_provider *p = &m->providers[0];
        char *model = malloc(size + 1);
        memcpy(model, data, size);
        model[size] = 0;
        int how = -1;
        const ya_meta_model *x = ya_meta_model_of(m, p, model, &how);
        if (x && (how < YA_META_HOW_ID || how > YA_META_HOW_SEGMENT)) abort();
        if (!x && how != YA_META_HOW_NONE) abort();
        char *ids[2] = { model, (char *)"m" };
        char *cat = ya_meta_codex_catalog(m, p, ids, 2);
        if (cat) {
            yyjson_doc *d = yyjson_read(cat, strlen(cat), 0);
            yyjson_val *models = yyjson_obj_get(yyjson_doc_get_root(d), "models");
            if (!yyjson_is_arr(models) || !yyjson_arr_size(models) || yyjson_arr_size(models) > 2) abort();
            size_t i, n;
            yyjson_val *o;
            yyjson_arr_foreach(models, i, n, o) {
                if (!yyjson_get_str(yyjson_obj_get(o, "slug")) || !yyjson_get_str(yyjson_obj_get(o, "display_name"))) abort();
                if (!yyjson_get_str(yyjson_obj_get(o, "base_instructions")) || !yyjson_get_str(yyjson_obj_get(o, "shell_type"))) abort();
                if (!yyjson_is_arr(yyjson_obj_get(o, "supported_reasoning_levels")) || !yyjson_is_arr(yyjson_obj_get(o, "experimental_supported_tools"))) abort();
            }
            yyjson_doc_free(d);
            free(cat);
        }
        free(model);
        ya_meta_free(m);
    }
    /* the same bytes as a profile's URL and preset: a provider or none, never two */
    char *url = malloc(size + 1);
    memcpy(url, data, size);
    url[size] = 0;
    static const char *TWO[] = { "{\"p\":{\"id\":\"p\",\"name\":\"P\",\"api\":\"https://p.example/v1\",\"models\":{\"m\":{\"id\":\"m\"}}}}", "" };
    ya_meta *m2 = ya_meta_parse(TWO[0], strlen(TWO[0]));
    if (m2) {
        const ya_meta_provider *p = ya_meta_provider_of(m2, url, url);
        if (p && strcmp(p->id, "p")) abort();
        ya_meta_free(m2);
    }
    free(url);
    return 0;
}
