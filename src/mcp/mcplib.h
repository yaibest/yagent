/* MCP servers (batch 8 step 5, docs/design/roles/mcp.md): ycode's library (<data dir>/mcp.json, 0600) and the ones a
 * CLI configured itself (Claude's .claude.json), read for showing and importing. Pure (fuzz_mcpimport): text in,
 * records out; mcp.c's state and the files are elsewhere (mcpstate.c). */
#ifndef YA_MCPLIB_H
#define YA_MCPLIB_H

#include <stdbool.h>
#include <stddef.h>

#define YA_MCP_LIB_MAX 64          /* servers in the library; past it a new one is refused */
#define YA_MCP_INJECT_MAX 32       /* given to a session; past it left out (said on the page) */
#define YA_MCP_ITEMS 16            /* args, env, headers of a server */
#define YA_MCP_VALUE_MAX (8u << 10)/* a value (a header's, a variable's): longer refused */
#define YA_MCP_NAME_MAX 63

enum { YA_MCP_STDIO = 0, YA_MCP_HTTP = 1 };

typedef struct {
    char name[YA_MCP_NAME_MAX + 1];
    int transport;                 /* YA_MCP_* */
    char *command, *url;
    char *args[YA_MCP_ITEMS];
    char *env[YA_MCP_ITEMS];       /* "NAME=value" ("${VAR}" in a value: the login shell's) */
    char *headers[YA_MCP_ITEMS];   /* "Name: value" */
    int nargs, nenv, nheaders;
    bool enabled;
    bool from_claude;              /* imported from Claude's own (J46): not given to Claude, which loads its own */
} ya_mcp_server;

/* J43: a CLI's own servers turned off in ycode's sessions (its files not written), by name; YA_MCP_CLI_* */
enum { YA_MCP_CLI_CLAUDE, YA_MCP_CLI_CODEX, YA_MCP_CLIS };
#define YA_MCP_OWN_OFF_MAX 64   /* per CLI; past it a new one is refused (said) */
typedef struct { ya_mcp_server s[YA_MCP_LIB_MAX]; int n; char own_off[YA_MCP_CLIS][YA_MCP_OWN_OFF_MAX][YA_MCP_NAME_MAX + 1]; int noff[YA_MCP_CLIS]; } ya_mcp_lib;

bool ya_mcp_name_ok(const char *name);   /* letters, digits, - and _ (the agents' own rule for a server's key) */
void ya_mcp_server_free(ya_mcp_server *s);
void ya_mcp_lib_clear(ya_mcp_lib *l);

/* mcp.json: {"servers": [{name, transport, command, args, env: {}, url, headers: {}, enabled}]}; false: not JSON. A
 * server that breaks a rule is left out (its name in *problems, a message id a line) */
bool ya_mcp_lib_parse(const char *json, size_t n, ya_mcp_lib *out, char **problems);   /* and "own_off": {"claude": [..], "codex": [..]} */
bool ya_mcp_own_name_ok(const char *name);
int ya_mcp_http_status(const char *reply, size_t n);   /* the status of "HTTP/x NNN ..." at reply's start (curl -i), 0 none */
/* J43: the servers Codex's config.toml configures: each "[mcp_servers.<name>]" (or a sub-table of one, a quoted name
 * too) once, in order; at most cap; names that break ya_mcp_own_name_ok left out */
int ya_mcp_codex_names(const char *toml, size_t n, char (*names)[YA_MCP_NAME_MAX + 1], unsigned char *http, int cap);   /* http[i] 1: its table has a url (NULL: not asked) */   /* a CLI's own server's name as kept: 1..YA_MCP_NAME_MAX bytes, no control characters */
char *ya_mcp_lib_write(const ya_mcp_lib *l, size_t *n);
/* one server from its JSON object's text (CMD_MCP's): false when it breaks a rule (*why a message id) */
bool ya_mcp_server_parse(const char *json, size_t n, ya_mcp_server *out, const char **why);

/* Claude's .claude.json: its "mcpServers", then "projects"[project]."mcpServers" (project NULL: none), at most cap
 * into out (the shape: {"type": "stdio"|"http"|"sse", "command", "args", "env", "url", "headers"}); how many */
int ya_mcp_import_claude(const char *json, size_t n, const char *project, ya_mcp_server *out, int cap);

/* The connection test (mcptest.c): an HTTP server's answer, JSON or server-sent events whose "data:" lines hold it.
 * The response to request id: 1 a result (*tools its tools' count when it has a "tools" array, else -1), 0 an error
 * (its message into err, cut to errcap), -1 none in it. Any bytes. */
#define YA_MCP_REPLY_MAX (1u << 20)   /* an answer read at most; past it cut (none found then) */
int ya_mcp_http_reply(const char *body, size_t n, long long id, int *tools, char *err, size_t errcap);
/* its Mcp-Session-Id header in a header block (any case), into out; false none or too long */
bool ya_mcp_session_header(const char *headers, size_t n, char *out, size_t cap);

#endif
