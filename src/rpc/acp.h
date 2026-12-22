/* Newline-delimited JSON over a child process's stdio, on libuv: JSON-RPC 2.0
 * helpers for ACP and codex app-server, raw objects for Claude's stream-json.
 *
 * This is the transport ACP uses (one UTF-8 JSON object per line, stderr is
 * logs). The core layers the ACP methods on top. Everything here runs on the
 * core thread's loop. */
#ifndef YA_ACP_H
#define YA_ACP_H

#include <stdbool.h>
#include <stdint.h>
#include <uv.h>
#include <yyjson.h>

typedef struct ya_rpc ya_rpc;

typedef struct {
    /* every incoming object: a response (has id, result/error), a request (id + method) or a notification */
    void (*on_message)(ya_rpc *r, yyjson_val *msg, void *u);
    /* the process ended (or could not start); the rpc is freed after this returns */
    void (*on_exit)(ya_rpc *r, int64_t status, const char *stderr_tail, void *u);
    /* optional: the bytes of stdout and stderr as they come, for a child that prints text (claude auth login) */
    void (*on_raw)(ya_rpc *r, const char *data, size_t n, void *u);
} ya_rpc_handlers;

/* argv[0] is the resolved executable. Returns NULL with *err set on failure. */
ya_rpc *ya_rpc_spawn(uv_loop_t *loop, char **argv, const char *cwd, char **env, const ya_rpc_handlers *h, void *u, char **err);

/* Sends a request; params may be NULL. The doc is consumed. Returns the id. */
int64_t ya_rpc_request(ya_rpc *r, const char *method, yyjson_mut_doc *doc, yyjson_mut_val *params);
/* G5: the same, its answer owed within seconds: past it the agent is ended, the reason in its stderr's tail */
int64_t ya_rpc_request_by(ya_rpc *r, const char *method, yyjson_mut_doc *doc, yyjson_mut_val *params, double seconds);
void ya_rpc_expect(ya_rpc *r, const char *what, double seconds);   /* some output owed within seconds (Claude's) */
void ya_rpc_notify(ya_rpc *r, const char *method, yyjson_mut_doc *doc, yyjson_mut_val *params);
/* id_json is the request id exactly as it came in (yyjson_val_write of the id). */
void ya_rpc_respond(ya_rpc *r, const char *id_json, yyjson_mut_doc *doc, yyjson_mut_val *result);
void ya_rpc_respond_error(ya_rpc *r, const char *id_json, int code, const char *message);
/* Writes the doc's root object as one line, for line protocols that are not JSON-RPC. The doc is consumed. */
void ya_rpc_send(ya_rpc *r, yyjson_mut_doc *doc);
/* Writes text as it is (a line typed for a child that reads stdin: a login's code). */
void ya_rpc_write_raw(ya_rpc *r, const char *text);
/* Ends the process group: SIGTERM now, SIGKILL after a grace period. */
void ya_rpc_kill(ya_rpc *r);
/* When the process has ended, by itself or not, what it started and left running in its group is ended too (SIGTERM, a
 * second later SIGKILL; on Windows its job). keep_rest: not, for one that opens the person's browser (a login) */
void ya_rpc_keep_rest(ya_rpc *r);
void ya_rpc_set_user(ya_rpc *r, void *u);
/* Leave out the "jsonrpc":"2.0" member (codex app-server's wire format). */
void ya_rpc_set_bare(ya_rpc *r, bool bare);

/* B7: the bytes the host has waiting to go on (ycode: to its clients). Past 32 MB an agent's output is not read until it
 * is below 16 MB again (the agent blocks writing). The host sets it once; NULL (the default): never held */
extern size_t (*ya_rpc_backlog)(void);

#endif
