/* ycode's MCP library and Claude's own servers (core/mcp/mcplib.c, batch 8 step 5). */
#include "unit.h"
#include "mcp/mcplib.h"
#include <stdlib.h>
#include <string.h>

void test_mcplib(void) {
    ya_mcp_lib *l = calloc(1, sizeof *l), *back = calloc(1, sizeof *back);
    char *problems = NULL;
    const char *json = "{\"servers\":[{\"name\":\"echo\",\"transport\":\"stdio\",\"command\":\"python3\",\"args\":[\"-m\",\"x\"],\"env\":{\"TOKEN\":\"${HOME}\"}},"
                       "{\"name\":\"web\",\"transport\":\"http\",\"url\":\"https://x/mcp\",\"headers\":{\"Authorization\":\"Bearer k\"},\"enabled\":false},"
                       "{\"name\":\"bad name\",\"command\":\"x\"},{\"name\":\"nourl\",\"transport\":\"http\"},{\"name\":\"echo\",\"command\":\"again\"}]}";
    CHECK(ya_mcp_lib_parse(json, strlen(json), l, &problems));
    CHECK(l->n == 2 && !strcmp(l->s[0].name, "echo") && l->s[0].transport == YA_MCP_STDIO && l->s[0].nargs == 2 && l->s[0].enabled);
    CHECK(l->s[0].nenv == 1 && !strcmp(l->s[0].env[0], "TOKEN=${HOME}"));
    CHECK(l->s[1].transport == YA_MCP_HTTP && !l->s[1].enabled && l->s[1].nheaders == 1 && !strcmp(l->s[1].headers[0], "Authorization: Bearer k"));
    CHECK(problems && strstr(problems, "core-mcp-bad-name") && strstr(problems, "core-mcp-no-url"));
    size_t n = 0;
    char *out = ya_mcp_lib_write(l, &n);
    CHECK(out && ya_mcp_lib_parse(out, n, back, NULL) && back->n == 2 && !strcmp(back->s[1].headers[0], "Authorization: Bearer k"));
    free(out);
    free(problems);
    const char *claude = "{\"mcpServers\":{\"fs\":{\"type\":\"stdio\",\"command\":\"npx\",\"args\":[\"-y\",\"fs\"]}},"
                         "\"projects\":{\"/p\":{\"mcpServers\":{\"gh\":{\"type\":\"http\",\"url\":\"https://api/mcp\"}}},\"/q\":{\"mcpServers\":{\"no\":{\"command\":\"z\"}}}}}";
    ya_mcp_server got[8];
    int k = ya_mcp_import_claude(claude, strlen(claude), "/p", got, 8);
    CHECK(k == 2 && !strcmp(got[0].name, "fs") && !strcmp(got[1].name, "gh") && got[1].transport == YA_MCP_HTTP);
    for (int i = 0; i < k; i++) ya_mcp_server_free(&got[i]);
    CHECK(ya_mcp_import_claude("{nope", 5, NULL, got, 8) == 0);
    ya_mcp_lib_clear(l);
    ya_mcp_lib_clear(back);
    free(l);
    free(back);

    /* the connection test's answers: JSON (an object, a batch), events, an error, another id, garbage; the session header */
    int tools = 0;
    char err[64];
    const char *js = "{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"tools\":[{},{},{}]}}";
    CHECK(ya_mcp_http_reply(js, strlen(js), 2, &tools, err, sizeof err) == 1 && tools == 3);
    CHECK(ya_mcp_http_reply(js, strlen(js), 1, &tools, err, sizeof err) == -1 && tools == -1);
    const char *init = "[{\"id\":7,\"result\":{\"serverInfo\":{}}}]";
    CHECK(ya_mcp_http_reply(init, strlen(init), 7, &tools, err, sizeof err) == 1 && tools == -1);
    const char *sse = "event: message\r\ndata: {\"id\":5,\"result\":{\"tools\":[{}]}}\r\n\r\n";
    CHECK(ya_mcp_http_reply(sse, strlen(sse), 5, &tools, err, sizeof err) == 1 && tools == 1);
    const char *bad = "{\"id\":1,\"error\":{\"message\":\"no\\nway\"}}";
    CHECK(ya_mcp_http_reply(bad, strlen(bad), 1, &tools, err, sizeof err) == 0 && !strcmp(err, "no way"));
    CHECK(ya_mcp_http_reply("<html>", 6, 1, &tools, err, sizeof err) == -1);
    char sid[40];
    const char *hd = "HTTP/1.1 200 OK\r\ncontent-type: x\r\nMCP-Session-Id:  s-42 \r\n\r\n";
    CHECK(ya_mcp_session_header(hd, strlen(hd), sid, sizeof sid) && !strcmp(sid, "s-42"));
    CHECK(!ya_mcp_session_header("X: 1\r\n", 6, sid, sizeof sid) && !sid[0]);
    CHECK(!ya_mcp_session_header("mcp-session-id: a b\r\n", 21, sid, sizeof sid));   /* (a space inside: not one) */
    CHECK(ya_mcp_http_status("HTTP/1.1 401 Unauthorized\r\n", 26) == 401 && ya_mcp_http_status("HTTP/2 200 \r\n", 13) == 200);
    CHECK(ya_mcp_http_status("HTTP/1.1 4x1 no", 15) == 0 && ya_mcp_http_status("event: x", 8) == 0 && ya_mcp_http_status("HTTP/1.1 40", 11) == 0);
    /* J43: Codex's config.toml: its servers' names (a sub-table once, a quoted one, not an array of tables or another table) */
    const char *toml = "model = \"x\"\n[mcp_servers.docs]\ncommand = \"npx\"\n  [mcp_servers.docs.env]\nA = \"1\"\n"
                       "[mcp_servers.\"my server\"]\nurl = \"https://x\"\n[[mcp_servers.arr]]\n[profiles.mcp_servers.no]\n[mcp_servers.last]";
    char nm[8][YA_MCP_NAME_MAX + 1];
    unsigned char http[8];
    int nn = ya_mcp_codex_names(toml, strlen(toml), nm, http, 8);
    CHECK(nn == 3 && !strcmp(nm[0], "docs") && !strcmp(nm[1], "my server") && !strcmp(nm[2], "last"));
    CHECK(!http[0] && http[1] && !http[2]);   /* J45: "my server" has a url */
    CHECK(ya_mcp_codex_names(toml, strlen(toml), nm, NULL, 1) == 1);
    /* J43: the off names kept in mcp.json, read back; a name with a control character not kept */
    ya_mcp_lib *ol = calloc(1, sizeof *ol), *ob = calloc(1, sizeof *ob);
    ol->noff[YA_MCP_CLI_CLAUDE] = 1;
    snprintf(ol->own_off[YA_MCP_CLI_CLAUDE][0], sizeof ol->own_off[0][0], "fs");
    size_t on = 0;
    char *ow = ya_mcp_lib_write(ol, &on);
    CHECK(ow && ya_mcp_lib_parse(ow, on, ob, NULL) && ob->noff[YA_MCP_CLI_CLAUDE] == 1 && !strcmp(ob->own_off[YA_MCP_CLI_CLAUDE][0], "fs") && ob->noff[YA_MCP_CLI_CODEX] == 0);
    const char *badoff = "{\"own_off\":{\"codex\":[\"ok\",\"a\\nb\",\"ok\"]}}";
    CHECK(ya_mcp_lib_parse(badoff, strlen(badoff), ob, NULL) && ob->noff[YA_MCP_CLI_CODEX] == 1);
    free(ow);
    ya_mcp_lib_clear(ol); ya_mcp_lib_clear(ob);
    free(ol); free(ob);
}
