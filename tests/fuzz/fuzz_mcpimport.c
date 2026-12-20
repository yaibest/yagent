/* MCP servers' JSON (core/mcp/mcplib.c, batch 8 step 5): any bytes as ycode's mcp.json, as Claude's .claude.json
 * (its servers and a project's), as one server: what parses keeps the rules, the library written and read back is the
 * same; the connection test's answers (JSON or server-sent events) and its session header. */
#include "mcp/mcplib.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static void check(const ya_mcp_server *s) {
    if (!ya_mcp_name_ok(s->name)) abort();
    if (s->transport == YA_MCP_STDIO ? !s->command : !s->url) abort();
    if (s->nargs > YA_MCP_ITEMS || s->nenv > YA_MCP_ITEMS || s->nheaders > YA_MCP_ITEMS) abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    ya_mcp_lib *a = calloc(1, sizeof *a), *b = calloc(1, sizeof *b);
    if (!a || !b) abort();
    char *problems = NULL;
    if (ya_mcp_lib_parse((const char *)data, size, a, &problems)) {
        for (int i = 0; i < a->n; i++) check(&a->s[i]);
        size_t n = 0;
        char *out = ya_mcp_lib_write(a, &n);
        if (!out || !ya_mcp_lib_parse(out, n, b, NULL) || b->n != a->n) abort();
        for (int i = 0; i < a->n; i++) if (strcmp(a->s[i].name, b->s[i].name) || a->s[i].nenv != b->s[i].nenv) abort();
        free(out);
    }
    free(problems);
    ya_mcp_server got[8];
    int k = ya_mcp_import_claude((const char *)data, size, "/p", got, 8);
    if (k < 0 || k > 8) abort();
    for (int i = 0; i < k; i++) { check(&got[i]); ya_mcp_server_free(&got[i]); }
    ya_mcp_server one;
    const char *why = NULL;
    if (ya_mcp_server_parse((const char *)data, size, &one, &why)) { check(&one); ya_mcp_server_free(&one); }
    char names[8][YA_MCP_NAME_MAX + 1];   /* J43: Codex's config.toml: its servers' names */
    unsigned char http[8];
    int nn = ya_mcp_codex_names((const char *)data, size, names, http, 8);
    if (nn < 0 || nn > 8) abort();
    for (int i = 0; i < nn; i++) if (!ya_mcp_own_name_ok(names[i]) || http[i] > 1) abort();
    int st = ya_mcp_http_status((const char *)data, size);   /* its status line */
    if (st != 0 && (st < 100 || st > 999)) abort();
    char err[64], sid[32];   /* the connection test's answers: as JSON or events, the session header */
    int tools = 0;
    int r = ya_mcp_http_reply((const char *)data, size, 1, &tools, err, sizeof err);
    if (r < -1 || r > 1 || (r != 1 && tools != -1) || strlen(err) >= sizeof err) abort();
    if (ya_mcp_session_header((const char *)data, size, sid, sizeof sid))
        for (const char *c = sid; *c; c++) if ((unsigned char)*c < 0x21 || (unsigned char)*c > 0x7e) abort();
    ya_mcp_lib_clear(a);
    ya_mcp_lib_clear(b);
    free(a);
    free(b);
    return 0;
}
