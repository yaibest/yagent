/* A tool's row (present/toolrow.h): an MCP tool's two names in its title, and an MCP result's words (drv/util.c). */
#include "unit.h"
#include "present/toolrow.h"
#include "drv/driver.h"
#include <stdlib.h>
#include <string.h>

static bool named(const char *title, const char *server, const char *tool, const char *rest) {
    ya_mcp_name m;
    return ya_mcp_name_of(title, &m) && m.server_n == strlen(server) && !strncmp(m.server, server, m.server_n) &&
           m.tool_n == strlen(tool) && !strncmp(m.tool, tool, m.tool_n) && !strcmp(m.rest, rest);
}

static const char *said(const char *kind, const char *title, int status) {
    static ya_tool_row r;
    ya_tool_row_of(kind, strlen(kind), title, status, NULL, &r);
    return r.arg;
}

static char *result(const char *json) {
    yyjson_doc *d = yyjson_read(json, strlen(json), 0);
    char *t = ya_mcp_result_text(yyjson_doc_get_root(d));
    yyjson_doc_free(d);
    return t;
}

void test_toolrow(void) {
    ya_mcp_name m;
    CHECK(named("mcp__github__create_issue", "github", "create_issue", ""));
    CHECK(named("mcp__my_server__read: a/b", "my_server", "read", ": a/b"));
    CHECK(named("github: create_issue", "github", "create_issue", ""));
    CHECK(named("github: create_issue\nmore", "github", "create_issue", "\nmore"));
    const char *none[] = { NULL, "", "mcp__", "mcp__a", "mcp__a__", "mcp____b", "mcp__a b__c", "Skill: commit", "Read: a.c", "github: two words", "github:x", "github: ", ": x" };
    for (size_t i = 0; i < sizeof none / sizeof none[0]; i++) CHECK(!ya_mcp_name_of(none[i], &m));
    CHECK(!strcmp(said("other", "mcp__github__create_issue", YA_TASK_DONE), "github \xc2\xb7 create_issue"));
    CHECK(!strcmp(said("other", "linear: list", YA_TASK_RUNNING), "linear \xc2\xb7 list"));
    CHECK(!strcmp(said("other", "Skill: commit", YA_TASK_DONE), "Skill: commit"));
    CHECK(!strcmp(said("read", "read: a.c", YA_TASK_DONE), "a.c"));   /* (a kind of its own: as before) */
    char longname[600];   /* names longer than a row: cut on a character, no further */
    memset(longname, 'a', sizeof longname - 1);
    longname[sizeof longname - 1] = 0;
    memcpy(longname, "mcp__", 5);
    memcpy(longname + 290, "__", 2);
    CHECK(strlen(said("other", longname, YA_TASK_DONE)) < YA_ROW_TEXT);

    char *t = result("{\"content\":[{\"type\":\"text\",\"text\":\"one\"},{\"type\":\"text\",\"text\":\"two\"}],\"structuredContent\":null}");
    CHECK(!strcmp(t, "one\ntwo"));
    free(t);
    t = result("{\"content\":[{\"type\":\"text\",\"text\":\"\"}]}");
    CHECK(!strcmp(t, ""));
    free(t);
    t = result("{\"content\":[{\"type\":\"text\",\"text\":\"one\"},{\"type\":\"image\",\"data\":\"x\"}]}");
    CHECK(strstr(t, "\"image\"") != NULL);
    free(t);
    t = result("{\"content\":[]}");
    CHECK(strstr(t, "\"content\"") != NULL);   /* (no block: its JSON) */
    free(t);
}
