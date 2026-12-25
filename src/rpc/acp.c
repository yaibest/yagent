#include "rpc/acp.h"
#include "base/app.h"
#include "rpc/jsonl.h"
#include "base/util.h"
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "os/win32.h"
#endif

#define YA_STDERR_TAIL 4096

#define RPC_READ (64 * 1024)   /* K8: one read's buffer, a connection's own (made at its first read, kept till it closes) */

struct ya_rpc {
    char *rbuf;                   /* RPC_READ bytes: each read's, both pipes' (a read is used up before the next) */
    uv_loop_t *loop;
    uv_process_t proc;
    uv_pipe_t in, out, err;
    uv_timer_t kill_timer;
    ya_rpc_handlers h;
    void *u;
    int64_t next_id;
    ya_jsonl lines;              /* stdout, framed into objects */
    char err_tail[YA_STDERR_TAIL];
    size_t err_len;
    int open_handles;
    bool exited, killing, out_closed, err_closed, reported, in_closed, bare;
    bool held;                   /* B7: its stdout not read while the clients are BACKLOG_HIGH behind */
    struct { int64_t id; double due, secs; char what[40]; } waits[8];   /* G5: answers it owes by a time (id -1: any output) */
    int nwaits;
    struct ya_rpc *next_live;
    int64_t status;
    bool keep_rest;              /* ya_rpc_keep_rest */
    bool group_left;             /* it ended, something it started did not: on_group_grace ends the rest of its group */
#ifdef _WIN32
    HANDLE job;   /* every process the agent starts; closing it kills them all */
#endif
};

typedef struct { uv_write_t req; char *data; } write_req;

/* B7: backpressure. Past BACKLOG_HIGH bytes waiting for the clients, an agent's stdout is not read (the agent blocks
 * writing, as a terminal's program does); read again once below BACKLOG_LOW (looked at every 20 ms) */
/* ya_rpc_backlog: rpc/hooks.c (apart, so a host that replaces this file in a test can still set it) */
static size_t backlog(void) { return ya_rpc_backlog ? ya_rpc_backlog() : 0; }
#define BACKLOG_HIGH (32u << 20)
#define BACKLOG_LOW (16u << 20)
static ya_rpc *live;   /* every rpc with its handles open */
static uv_timer_t held_timer;
static bool held_timer_made;
static unsigned long held_times;   /* how often an agent's output was held back (ya_rpc_held_times) */

unsigned long ya_rpc_held_times(void) { return held_times; }

static void alloc_cb(uv_handle_t *h, size_t suggested, uv_buf_t *buf);
static void on_stdout(uv_stream_t *s, ssize_t nread, const uv_buf_t *buf);

static void held_check(uv_timer_t *t) {
    if (backlog() > BACKLOG_LOW) return;
    for (ya_rpc *r = live; r; r = r->next_live)
        if (r->held) { r->held = false; if (!r->out_closed) uv_read_start((uv_stream_t *)&r->out, alloc_cb, on_stdout); }
    uv_timer_stop(t);
}

static void hold_if_behind(ya_rpc *r) {
    if (r->out_closed || r->held || backlog() <= BACKLOG_HIGH) return;
    uv_read_stop((uv_stream_t *)&r->out);
    r->held = true;
    held_times++;
    if (!held_timer_made) { uv_timer_init(r->loop, &held_timer); uv_unref((uv_handle_t *)&held_timer); held_timer_made = true; }
    if (!uv_is_active((uv_handle_t *)&held_timer)) uv_timer_start(&held_timer, held_check, 20, 20);
}

static void on_close(uv_handle_t *h) {
    ya_rpc *r = h->data;
    if (--r->open_handles == 0) {
        for (ya_rpc **pp = &live; *pp; pp = &(*pp)->next_live) if (*pp == r) { *pp = r->next_live; break; }
#ifdef _WIN32
        if (r->job) CloseHandle(r->job);
#endif
        ya_jsonl_free(&r->lines);
        free(r->rbuf);
        free(r);
    }
}

static void maybe_finish(ya_rpc *r) {
    if (r->reported || !r->exited || !r->out_closed || !r->err_closed) return;
    r->reported = true;
    char tail[YA_STDERR_TAIL + 1];
    memcpy(tail, r->err_tail, r->err_len);
    tail[r->err_len] = 0;
    if (r->h.on_exit) r->h.on_exit(r, r->status, tail, r->u);
    if (!r->in_closed) { r->in_closed = true; uv_close((uv_handle_t *)&r->in, on_close); }
    uv_close((uv_handle_t *)&r->out, on_close);
    uv_close((uv_handle_t *)&r->err, on_close);
    uv_close((uv_handle_t *)&r->proc, on_close);
    if (!r->group_left) uv_close((uv_handle_t *)&r->kill_timer, on_close);   /* (else on_group_grace does) */
}

/* G12: the process ended but something it started still holds its pipes: after PIPE_GRACE_MS they are let go of
 * (closed) and its end reported, crash or not */
#define PIPE_GRACE_MS 2000
static void on_pipe_grace(uv_timer_t *t) {
    ya_rpc *r = t->data;
    if (!r->out_closed) { uv_read_stop((uv_stream_t *)&r->out); r->out_closed = true; }
    if (!r->err_closed) { uv_read_stop((uv_stream_t *)&r->err); r->err_closed = true; }
    maybe_finish(r);
}

#ifndef _WIN32
/* What an agent started ends with it, asked to end or gone by itself (a crash): a command or an MCP server that takes no
 * notice of SIGTERM is killed GROUP_GRACE_MS after. Its end is reported meanwhile, not held up by this. (Windows: the
 * job's closing ends them.) The group's number is not given to another process while one of it lives */
#define GROUP_GRACE_MS 1000
static void on_group_grace(uv_timer_t *t) {
    ya_rpc *r = t->data;
    kill(-r->proc.pid, SIGKILL);
    r->group_left = false;
    if (r->reported) uv_close((uv_handle_t *)&r->kill_timer, on_close);
    else uv_timer_start(&r->kill_timer, on_pipe_grace, PIPE_GRACE_MS - GROUP_GRACE_MS, 0);   /* (one that left the group holds a pipe) */
}
#endif

static void on_exit_cb(uv_process_t *p, int64_t status, int sig) {
    ya_rpc *r = p->data;
    r->exited = true;
    r->status = sig ? -sig : status;
    uv_timer_stop(&r->kill_timer);
#ifndef _WIN32
    r->group_left = !r->keep_rest && p->pid > 0 && kill(-p->pid, SIGTERM) == 0;   /* (none left: ESRCH) */
    if (r->group_left) uv_timer_start(&r->kill_timer, on_group_grace, GROUP_GRACE_MS, 0);
    else
#endif
    if (!r->out_closed || !r->err_closed) uv_timer_start(&r->kill_timer, on_pipe_grace, PIPE_GRACE_MS, 0);
    maybe_finish(r);
}

static void alloc_cb(uv_handle_t *h, size_t suggested, uv_buf_t *buf) {
    (void)suggested;
    ya_rpc *r = h->data;
    if (!r->rbuf) r->rbuf = malloc(RPC_READ);
    buf->base = r->rbuf;
    buf->len = r->rbuf ? RPC_READ : 0;
}

/* ---- G5: answers owed by a deadline. One timer for every rpc, each second while one owes something: past it, the
 * agent is ended (its process group) and the reason added to its stderr's tail, which its turn's error shows ---- */
static uv_timer_t wait_timer;
static bool wait_timer_made;

static void tail_add(ya_rpc *r, const char *text) {
    size_t n = strlen(text);
    if (n >= YA_STDERR_TAIL) n = YA_STDERR_TAIL - 1;
    if (r->err_len + n >= YA_STDERR_TAIL) {
        size_t drop = r->err_len + n - (YA_STDERR_TAIL - 1);
        memmove(r->err_tail, r->err_tail + drop, r->err_len - drop);
        r->err_len -= drop;
    }
    memcpy(r->err_tail + r->err_len, text, n);
    r->err_len += n;
}

static void wait_check(uv_timer_t *t) {
    double now = yb_now();
    bool any = false;
    for (ya_rpc *r = live; r; r = r->next_live) {
        for (int i = 0; i < r->nwaits; i++)
            if (r->waits[i].due <= now && !r->exited && !r->killing) {
                char note[160];
                yb_snprintf(note, sizeof note, "\n%s: no answer to %s within %.0f s; the agent was ended.\n", YB_APP.id, r->waits[i].what, r->waits[i].secs);
                tail_add(r, note);
                r->nwaits = 0;
                ya_rpc_kill(r);
                break;
            }
        any |= r->nwaits > 0;
    }
    if (!any) uv_timer_stop(t);
}

static void add_wait(ya_rpc *r, int64_t id, const char *what, double secs) {
    if (r->nwaits == (int)(sizeof r->waits / sizeof r->waits[0])) { memmove(&r->waits[0], &r->waits[1], sizeof r->waits[0] * (size_t)(r->nwaits - 1)); r->nwaits--; }
    r->waits[r->nwaits].id = id;
    r->waits[r->nwaits].secs = secs;
    r->waits[r->nwaits].due = yb_now() + secs;
    yb_snprintf(r->waits[r->nwaits].what, sizeof r->waits[0].what, "%s", what);
    r->nwaits++;
    if (!wait_timer_made) { uv_timer_init(r->loop, &wait_timer); uv_unref((uv_handle_t *)&wait_timer); wait_timer_made = true; }
    if (!uv_is_active((uv_handle_t *)&wait_timer)) uv_timer_start(&wait_timer, wait_check, 1000, 1000);
}

/* an object came: the answer owed to its id goes, and every "any output" one */
static void waits_met(ya_rpc *r, yyjson_val *obj) {
    if (!r->nwaits) return;
    yyjson_val *idv = yyjson_obj_get(obj, "id");
    bool answer = idv && yyjson_is_int(idv) && (yyjson_obj_get(obj, "result") || yyjson_obj_get(obj, "error"));
    int64_t id = answer ? yyjson_get_int(idv) : -2;
    int keep = 0;
    for (int i = 0; i < r->nwaits; i++) if (r->waits[i].id != -1 && r->waits[i].id != id) r->waits[keep++] = r->waits[i];
    r->nwaits = keep;
}

int64_t ya_rpc_request_by(ya_rpc *r, const char *method, yyjson_mut_doc *doc, yyjson_mut_val *params, double seconds) {
    int64_t id = ya_rpc_request(r, method, doc, params);
    add_wait(r, id, method, seconds);
    return id;
}

void ya_rpc_expect(ya_rpc *r, const char *what, double seconds) { add_wait(r, -1, what, seconds); }

static void on_object(void *u, yyjson_val *obj) {
    ya_rpc *r = u;
    waits_met(r, obj);
    if (r->h.on_message) r->h.on_message(r, obj, r->u);
}

static void on_stdout(uv_stream_t *s, ssize_t nread, const uv_buf_t *buf) {
    ya_rpc *r = s->data;
    if (nread > 0) {
        if (r->h.on_raw) r->h.on_raw(r, buf->base, (size_t)nread, r->u);
        if (!r->h.on_message) {}   /* a child that prints text (a login): nothing of it read as JSON, none of it in the log */
        else if (!ya_jsonl_feed(&r->lines, buf->base, (size_t)nread)) ya_rpc_kill(r);
        else hold_if_behind(r);
    } else if (nread < 0) {
        uv_read_stop(s);
        r->out_closed = true;
        maybe_finish(r);
    }
    /* (buf is the connection's own: kept for the next read) */
}

static void on_stderr(uv_stream_t *s, ssize_t nread, const uv_buf_t *buf) {
    ya_rpc *r = s->data;
    if (nread > 0) {
        size_t n = (size_t)nread;
        if (r->h.on_raw) r->h.on_raw(r, buf->base, n, r->u);
        if (n >= YA_STDERR_TAIL) { memcpy(r->err_tail, buf->base + n - (YA_STDERR_TAIL - 1), YA_STDERR_TAIL - 1); r->err_len = YA_STDERR_TAIL - 1; }
        else {
            if (r->err_len + n >= YA_STDERR_TAIL) {
                size_t drop = r->err_len + n - (YA_STDERR_TAIL - 1);
                memmove(r->err_tail, r->err_tail + drop, r->err_len - drop);
                r->err_len -= drop;
            }
            memcpy(r->err_tail + r->err_len, buf->base, n);
            r->err_len += n;
        }
    } else if (nread < 0) {
        uv_read_stop(s);
        r->err_closed = true;
        maybe_finish(r);
    }
    /* (buf is the connection's own: kept for the next read) */
}

ya_rpc *ya_rpc_spawn(uv_loop_t *loop, char **argv, const char *cwd, char **env, const ya_rpc_handlers *h, void *u, char **err) {
    ya_rpc *r = calloc(1, sizeof *r);
    r->loop = loop;
    r->h = *h;
    r->u = u;
    r->lines.on_object = on_object;
    r->lines.u = r;
    r->next_id = 1;
    uv_pipe_init(loop, &r->in, 0);
    uv_pipe_init(loop, &r->out, 0);
    uv_pipe_init(loop, &r->err, 0);
    uv_timer_init(loop, &r->kill_timer);
    r->in.data = r->out.data = r->err.data = r->proc.data = r->kill_timer.data = r;

    uv_stdio_container_t stdio[3];
    stdio[0].flags = UV_CREATE_PIPE | UV_READABLE_PIPE;
    stdio[0].data.stream = (uv_stream_t *)&r->in;
    stdio[1].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
    stdio[1].data.stream = (uv_stream_t *)&r->out;
    stdio[2].flags = UV_CREATE_PIPE | UV_WRITABLE_PIPE;
    stdio[2].data.stream = (uv_stream_t *)&r->err;

    uv_process_options_t o;
    memset(&o, 0, sizeof o);
    o.file = argv[0];
    o.args = argv;
    o.cwd = cwd;
    o.env = env;
    o.exit_cb = on_exit_cb;
    o.stdio_count = 3;
    o.stdio = stdio;
    /* its own process group (setsid on POSIX) so the whole tree can be ended */
    o.flags = UV_PROCESS_DETACHED | UV_PROCESS_WINDOWS_HIDE;
#ifdef _WIN32
    /* L5: its kill-on-close job given before it runs (libuv starts it suspended; uv.h's uv_win_spawn_job, ycode's
     * change): what it starts stays in the job, the whole tree ends with it */
    r->job = yb_kill_job();
    uv_win_spawn_job(r->job);
#endif
    int rc = uv_spawn(loop, &r->proc, &o);
#ifdef _WIN32
    uv_win_spawn_job(NULL);
#endif
    if (rc != 0) {
        /* a folder gone (a bot's home whose data folder moved) fails as ENOENT too: said as the folder, not the
         * program. One stat, on the failure only */
        uv_fs_t st;
        bool no_cwd = rc == UV_ENOENT && cwd && *cwd && uv_fs_stat(NULL, &st, cwd, NULL) != 0;
        if (rc == UV_ENOENT && cwd && *cwd) uv_fs_req_cleanup(&st);
        if (err) *err = no_cwd ? yb_t("core-cwd-missing", cwd, NULL) : yb_t("core-start-failed", argv[0], uv_strerror(rc));

        /* the process handle must still be closed */
        r->open_handles = 5;
        uv_close((uv_handle_t *)&r->in, on_close);
        uv_close((uv_handle_t *)&r->out, on_close);
        uv_close((uv_handle_t *)&r->err, on_close);
        uv_close((uv_handle_t *)&r->proc, on_close);
        uv_close((uv_handle_t *)&r->kill_timer, on_close);
        return NULL;
    }
    r->open_handles = 5;
    uv_read_start((uv_stream_t *)&r->out, alloc_cb, on_stdout);
    uv_read_start((uv_stream_t *)&r->err, alloc_cb, on_stderr);
    r->next_live = live;
    live = r;
    return r;
}

void ya_rpc_set_user(ya_rpc *r, void *u) { r->u = u; }
void ya_rpc_set_bare(ya_rpc *r, bool bare) { r->bare = bare; }
void ya_rpc_keep_rest(ya_rpc *r) { r->keep_rest = true; }

static void on_written(uv_write_t *w, int status) {
    write_req *wr = (write_req *)w;
    free(wr->data);
    free(wr);
}

static void write_doc(ya_rpc *r, yyjson_mut_doc *doc) {
    if (r->exited || r->killing || r->in_closed) { yyjson_mut_doc_free(doc); return; }
    size_t len = 0;
    char *json = yyjson_mut_write(doc, 0, &len);
    yyjson_mut_doc_free(doc);
    if (!json) return;
    write_req *wr = calloc(1, sizeof *wr);
    wr->data = realloc(json, len + 1);
    wr->data[len] = '\n';
    uv_buf_t b = uv_buf_init(wr->data, (unsigned)(len + 1));
    if (uv_write(&wr->req, (uv_stream_t *)&r->in, &b, 1, on_written) != 0) { free(wr->data); free(wr); }
}

void ya_rpc_send(ya_rpc *r, yyjson_mut_doc *doc) { write_doc(r, doc); }

void ya_rpc_write_raw(ya_rpc *r, const char *text) {
    if (r->exited || r->killing || r->in_closed || !text || !*text) return;
    size_t len = strlen(text);
    write_req *wr = calloc(1, sizeof *wr);
    if (!wr) abort();
    wr->data = yb_strndup(text, len);
    uv_buf_t b = uv_buf_init(wr->data, (unsigned)len);
    if (uv_write(&wr->req, (uv_stream_t *)&r->in, &b, 1, on_written) != 0) { free(wr->data); free(wr); }
}

int64_t ya_rpc_request(ya_rpc *r, const char *method, yyjson_mut_doc *doc, yyjson_mut_val *params) {
    int64_t id = r->next_id++;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    if (!r->bare) yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_int(doc, root, "id", id);
    yyjson_mut_obj_add_strcpy(doc, root, "method", method);
    if (params) yyjson_mut_obj_add_val(doc, root, "params", params);
    yyjson_mut_doc_set_root(doc, root);
    write_doc(r, doc);
    return id;
}

void ya_rpc_notify(ya_rpc *r, const char *method, yyjson_mut_doc *doc, yyjson_mut_val *params) {
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    if (!r->bare) yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_strcpy(doc, root, "method", method);
    if (params) yyjson_mut_obj_add_val(doc, root, "params", params);
    yyjson_mut_doc_set_root(doc, root);
    write_doc(r, doc);
}

void ya_rpc_respond(ya_rpc *r, const char *id_json, yyjson_mut_doc *doc, yyjson_mut_val *result) {
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    if (!r->bare) yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_val(doc, root, "id", yyjson_mut_rawcpy(doc, id_json));
    yyjson_mut_obj_add_val(doc, root, "result", result ? result : yyjson_mut_null(doc));
    yyjson_mut_doc_set_root(doc, root);
    write_doc(r, doc);
}

void ya_rpc_respond_error(ya_rpc *r, const char *id_json, int code, const char *message) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    if (!r->bare) yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_val(doc, root, "id", yyjson_mut_rawcpy(doc, id_json));
    yyjson_mut_val *e = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_int(doc, e, "code", code);
    yyjson_mut_obj_add_strcpy(doc, e, "message", message);
    yyjson_mut_obj_add_val(doc, root, "error", e);
    yyjson_mut_doc_set_root(doc, root);
    write_doc(r, doc);
}

static void kill_group(ya_rpc *r, int sig) {
#ifdef _WIN32
    if (r->job) TerminateJobObject(r->job, 1);
#else
    if (r->proc.pid > 0) kill(-r->proc.pid, sig);
#endif
    uv_process_kill(&r->proc, sig);
}

static void on_kill_timer(uv_timer_t *t) {
    ya_rpc *r = t->data;
    if (!r->exited) kill_group(r, SIGKILL);
}

void ya_rpc_kill(ya_rpc *r) {
    if (r->exited || r->killing) return;
    r->killing = true;
    if (!r->in_closed) { r->in_closed = true; uv_close((uv_handle_t *)&r->in, on_close); }   /* EOF on the agent's stdin */
    kill_group(r, SIGTERM);
    uv_timer_start(&r->kill_timer, on_kill_timer, 3000, 0);
}
