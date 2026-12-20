/* The runner (llm.h; api-client.md AP7): a request's URL, headers and body made, sent through core/net, its stream read
 * by sse.c and the codecs, its events handed on. Retries only before anything was handed on (a network fault, 429 with
 * Retry-After up to YA_LLM_RETRY_WAIT_MS, a 5xx; twice), and once more when a server refuses stream_options. Past
 * max_text: ended (DONE, cut) and the request cancelled. On the loop only. A job is freed once its timer has closed. */
#include "llm/llm.h"
#include "os/net.h"
#include "text/sse.h"
#include "base/httphead.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define YA_LLM_RETRIES 2              /* tries again before a first word, at most */
#define YA_LLM_RETRY_WAIT_MS 30000    /* a Retry-After longer than this: not waited for (the error said) */
#define YA_LLM_BODY_MAX (1u << 20)    /* an error or whole answer's bytes kept; past it, cut */
#define YA_LLM_TEXT_DEFAULT (1u << 20)

typedef struct ljob {
    struct ljob *next;
    uint64_t id, net, owner;
    ya_llm_fn fn;
    void *u;
    int api;
    char *url, *body;
    size_t nbody;
    yb_http_header *hdrs;
    int nhdrs;
    ya_llm_quirks q;
    int total_ms, idle_ms;
    size_t max_text, text;
    bool allow_lan, ended, said, streaming, freeing;   /* said: an event other than usage handed on */
    int status, tries, retry_ms;
    yb_sse sse;
    ya_llm_dec dec;
    yb_buf body_in;
    uv_timer_t timer;
} ljob;

static struct { uv_loop_t *loop; ljob *all; uint64_t next_id; ya_llm_stats st; } L;

void ya_llm_get_stats(ya_llm_stats *out) {
    *out = L.st;
    out->running = 0;
    for (ljob *j = L.all; j; j = j->next) if (!j->ended) out->running++;
}

char *ya_llm_url(int api, const char *base) {
    size_t n = base ? strlen(base) : 0;
    while (n && base[n - 1] == '/') n--;
    if (api == YA_LLM_CHAT) return yb_printf("%.*s/chat/completions", (int)n, base ? base : "");
    bool v1 = n >= 3 && !memcmp(base + n - 3, "/v1", 3);   /* ".../v1": the version given; else the Anthropic base */
    return yb_printf("%.*s%s/messages", (int)n, base ? base : "", v1 ? "" : "/v1");
}

/* ---- the end ---- */

static void job_closed(uv_handle_t *h) {
    ljob *j = h->data;
    for (ljob **p = &L.all; *p; p = &(*p)->next) if (*p == j) { *p = j->next; break; }
    free(j->url);
    if (j->body) { memset(j->body, 0, j->nbody); free(j->body); }
    for (int i = 0; i < j->nhdrs; i++) {
        if (j->hdrs[i].secret) memset((char *)j->hdrs[i].value, 0, strlen(j->hdrs[i].value));
        free((char *)j->hdrs[i].name);
        free((char *)j->hdrs[i].value);
    }
    free(j->hdrs);
    yb_sse_free(&j->sse);
    ya_llm_dec_free(&j->dec);
    yb_buf_free(&j->body_in);
    free(j);
}

static void job_end(ljob *j) {
    if (j->freeing) return;
    j->ended = true;
    j->freeing = true;
    if (j->net) { yb_net_cancel(j->net); j->net = 0; }
    uv_timer_stop(&j->timer);
    uv_close((uv_handle_t *)&j->timer, job_closed);
}

static void hand_on(ljob *j, const ya_llm_event *e) {
    if (j->ended) return;
    if (e->kind == YA_LLM_DONE) L.st.done++;
    if (e->kind == YA_LLM_ERROR) L.st.failed++;
    if (e->kind != YA_LLM_USAGE) j->said = true;
    bool last = e->kind == YA_LLM_DONE || e->kind == YA_LLM_ERROR;
    if (last) j->ended = true;
    j->fn(j->u, e);
    if (last) job_end(j);
}

static void fail(ljob *j, int err, int status, int net, const char *why) {
    ya_llm_event e = { 0 };
    e.kind = YA_LLM_ERROR;
    e.err = err;
    e.status = status;
    e.net = net;
    e.text = why;
    e.n = why ? strlen(why) : 0;
    hand_on(j, &e);
}

/* the codec's events: the text counted against max_text */
static void from_codec(void *u, const ya_llm_event *e) {
    ljob *j = u;
    if (j->ended) return;
    if (e->kind == YA_LLM_TEXT && j->text + e->n > j->max_text) {
        ya_llm_event part = *e;
        part.n = yb_utf8_cut(e->text, e->n, j->max_text > j->text ? j->max_text - j->text : 0);
        if (part.n) { j->text += part.n; L.st.text_bytes += part.n; hand_on(j, &part); }
        ya_llm_event done = { 0 };
        done.kind = YA_LLM_DONE;
        done.finish = YA_LLM_LENGTH;
        done.cut = true;
        hand_on(j, &done);
        return;
    }
    if (e->kind == YA_LLM_TEXT) { j->text += e->n; L.st.text_bytes += e->n; }
    hand_on(j, e);
}

static void on_sse(void *u, const char *ev, size_t nev, const char *data, size_t nd) {
    ljob *j = u;
    ya_llm_dec_event(&j->dec, ev, nev, data, nd, from_codec, j);
}

/* ---- sending, trying again ---- */

static void send_it(ljob *j);

static void on_retry(uv_timer_t *t) {
    ljob *j = t->data;
    if (!j->ended) send_it(j);
}

static bool retry(ljob *j, int wait_ms) {
    if (j->said || j->tries >= YA_LLM_RETRIES || wait_ms > YA_LLM_RETRY_WAIT_MS) return false;
    j->tries++;
    L.st.retries++;
    uv_timer_start(&j->timer, on_retry, (uint64_t)(wait_ms > 0 ? wait_ms : 500 << j->tries), 0);
    return true;
}

/* a server that refuses stream_options: the body again without it (once) */
static bool drop_stream_options(ljob *j) {
    if (j->api != YA_LLM_CHAT || j->q.no_stream_options) return false;
    yyjson_doc *d = yyjson_read(j->body, j->nbody, 0);
    yyjson_mut_doc *m = d ? yyjson_doc_mut_copy(d, NULL) : NULL;
    yyjson_doc_free(d);
    if (!m) return false;
    yyjson_mut_obj_remove_key(yyjson_mut_doc_get_root(m), "stream_options");
    size_t n = 0;
    char *b = yyjson_mut_write(m, 0, &n);
    yyjson_mut_doc_free(m);
    if (!b) return false;
    memset(j->body, 0, j->nbody);
    free(j->body);
    j->body = b;
    j->nbody = n;
    j->q.no_stream_options = true;
    return true;
}

static void on_head(void *u, uint64_t id, int status, const char *head, size_t n) {
    (void)id;
    ljob *j = u;
    j->status = status;
    size_t ct = 0, ra = 0;
    const char *t = yb_http_head_get(head, n, "Content-Type", &ct);
    j->streaming = status >= 200 && status < 300 && t && ct >= 17 && !memcmp(t, "text/event-stream", 17);
    const char *r = yb_http_head_get(head, n, "Retry-After", &ra);
    j->retry_ms = 0;
    if (r && ra && ra < 8) {   /* seconds (a date: not waited for, the usual backoff instead) */
        int s = 0;
        bool num = true;
        for (size_t i = 0; i < ra; i++) { if (r[i] < '0' || r[i] > '9') { num = false; break; } s = s * 10 + (r[i] - '0'); }
        if (num) j->retry_ms = s * 1000;
    }
}

static void on_data(void *u, uint64_t id, const char *p, size_t n) {
    (void)id;
    ljob *j = u;
    if (j->ended) return;
    if (j->streaming) {
        if (yb_sse_feed(&j->sse, p, n, on_sse, j) < 0) fail(j, YA_LLM_E_PROTOCOL, j->status, 0, YB_T("core-net-too-large"));
        return;
    }
    if (j->body_in.len < YA_LLM_BODY_MAX) yb_buf_append(&j->body_in, p, n < YA_LLM_BODY_MAX - j->body_in.len ? n : YA_LLM_BODY_MAX - j->body_in.len);
}

static void on_done(void *u, uint64_t id, const yb_net_result *r) {
    (void)id;
    ljob *j = u;
    j->net = 0;
    if (j->ended) return;
    if (r->err != YB_NET_OK) {
        if (yb_net_err_transient(r->err) && retry(j, 0)) return;
        fail(j, YA_LLM_E_NET, 0, r->err, r->why);
        return;
    }
    if (j->status >= 200 && j->status < 300) {
        if (j->streaming) ya_llm_dec_end(&j->dec, from_codec, j);
        else ya_llm_dec_whole(&j->dec, j->body_in.p ? j->body_in.p : "", j->body_in.len, from_codec, j);
        if (!j->ended) fail(j, YA_LLM_E_EMPTY, j->status, 0, YB_T("core-text-empty"));
        return;
    }
    char *why = ya_llm_error_text(j->body_in.p, j->body_in.len);
    int s = j->status, err = YA_LLM_E_REJECTED;
    if (s == 400 && why && strstr(why, "stream_options") && drop_stream_options(j)) {   /* (not a try of its own) */
        free(why);
        yb_buf_free(&j->body_in);
        send_it(j);
        return;
    }
    if (s == 401 || s == 403) err = YA_LLM_E_AUTH;
    else if (s == 404) err = YA_LLM_E_MODEL;
    else if (s == 429) err = YA_LLM_E_RATE;
    else if (s >= 500) err = YA_LLM_E_SERVER;
    if ((err == YA_LLM_E_RATE || err == YA_LLM_E_SERVER) && retry(j, j->retry_ms)) { free(why); yb_buf_free(&j->body_in); return; }
    char *said = why ? why : yb_printf("HTTP %d", s);
    fail(j, err, s, 0, said);
    free(said);
}

static const yb_net_cb NET_CB = { on_head, on_data, on_done };

static void send_it(ljob *j) {
    yb_sse_free(&j->sse);
    ya_llm_dec_free(&j->dec);
    j->dec.api = j->api;
    yb_buf_free(&j->body_in);
    j->status = 0;
    j->streaming = false;
    yb_net_req q = { .method = "POST", .url = j->url, .headers = j->hdrs, .nheaders = j->nhdrs, .body = j->body, .nbody = j->nbody,
                     .owner = j->owner, .total_ms = j->total_ms, .idle_ms = j->idle_ms, .max_body = 64u << 20, .allow_lan_http = j->allow_lan };
    j->net = yb_net_start(&q, &NET_CB, j);
}

/* ---- the interface ---- */

static void add_header(ljob *j, const char *name, const char *value, bool secret) {
    j->hdrs[j->nhdrs++] = (yb_http_header){ yb_strdup(name), yb_strdup(value), secret };
}

uint64_t ya_llm_start(const ya_llm_req *r, ya_llm_fn fn, void *u) {
    ljob *j = calloc(1, sizeof *j);
    if (!j) abort();
    if (!L.loop) L.loop = yb_net_loop();
    j->id = ++L.next_id;
    j->owner = r->owner;
    j->fn = fn;
    j->u = u;
    j->api = r->api == YA_LLM_MESSAGES ? YA_LLM_MESSAGES : YA_LLM_CHAT;
    j->total_ms = r->total_ms > 0 ? r->total_ms : 120000;
    j->idle_ms = r->idle_ms > 0 ? r->idle_ms : 60000;
    j->max_text = r->max_text ? r->max_text : YA_LLM_TEXT_DEFAULT;
    j->allow_lan = r->allow_lan;
    j->url = ya_llm_url(j->api, r->base_url);
    ya_llm_quirks_for(r->base_url, r->model, &j->q);
    j->body = j->api == YA_LLM_CHAT ? ya_llm_chat_body(r, &j->q, &j->nbody) : ya_llm_messages_body(r, &j->q, &j->nbody);
    j->hdrs = calloc((size_t)r->nheaders + 6, sizeof *j->hdrs);
    if (!j->hdrs) abort();
    add_header(j, "Content-Type", "application/json", false);
    add_header(j, "Accept", "text/event-stream", false);
    if (r->key && *r->key) {
        if (j->api == YA_LLM_MESSAGES && j->q.x_api_key) add_header(j, "x-api-key", r->key, true);
        else {
            char *b = yb_printf("Bearer %s", r->key);
            add_header(j, "Authorization", b, true);
            memset(b, 0, strlen(b));
            free(b);
        }
    }
    if (j->api == YA_LLM_MESSAGES) add_header(j, "anthropic-version", "2023-06-01", false);
    for (int i = 0; i < r->nheaders; i++) add_header(j, r->headers[i].name, r->headers[i].value, r->headers[i].secret);
    uv_timer_init(L.loop, &j->timer);
    j->timer.data = j;
    j->next = L.all;
    L.all = j;
    L.st.started++;
    send_it(j);
    return j->id;
}

void ya_llm_cancel(uint64_t id) {
    for (ljob *j = L.all; j; j = j->next)
        if (j->id == id && !j->freeing) { L.st.cancelled++; j->ended = true; job_end(j); return; }
}
