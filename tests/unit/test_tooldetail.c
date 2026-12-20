/* A tool call's detail (core/agent/tooldetail.h): each agent's command and edit come out in the one shape the
 * conversation draws, and a result merges into what was asked for. */
#include "unit.h"
#include "tool/tooldetail.h"
#include "base/util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static yyjson_doc *parse(const char *s) { return yyjson_read(s, strlen(s), 0); }
static yyjson_val *root(yyjson_doc *d) { return yyjson_doc_get_root(d); }
static const char *path_str(yyjson_doc *d, const char *ptr) { return yyjson_get_str(yyjson_ptr_get(root(d), ptr)); }
static int64_t path_int(yyjson_doc *d, const char *ptr) { return (int64_t)yyjson_get_num(yyjson_ptr_get(root(d), ptr)); }

/* the detail fn made of input, read back (NULL: none made) */
static yyjson_doc *made(char *s) { yyjson_doc *d = s ? parse(s) : NULL; free(s); return d; }

void test_tooldetail(void) {
    /* Claude: a command with its description; an edit asked for, then its patch as made */
    yyjson_doc *in = parse("{\"command\":\"git status\",\"description\":\"Show the tree\"}");
    yyjson_doc *d = made(ya_detail_claude_use("Bash", root(in), "/w"));
    CHECK(d && !strcmp(path_str(d, "/tool"), "Bash") && !strcmp(path_str(d, "/about"), "Show the tree") && !strcmp(path_str(d, "/cmd/line"), "git status"));
    yyjson_doc_free(d); yyjson_doc_free(in);

    in = parse("{\"file_path\":\"/w/src/a.c\",\"old_string\":\"int a;\\nint b;\",\"new_string\":\"int a;\\nint c;\"}");
    char *asked = ya_detail_claude_use("Edit", root(in), "/w");
    d = parse(asked);
    CHECK(d && !strcmp(path_str(d, "/files/0/path"), "src/a.c") && !strcmp(path_str(d, "/files/0/op"), "update") && path_int(d, "/files/0/add") == 1 &&
          path_int(d, "/files/0/del") == 1 && yyjson_get_bool(yyjson_ptr_get(root(d), "/files/0/approx")));
    CHECK(d && path_str(d, "/files/0/diff") && strstr(path_str(d, "/files/0/diff"), "-int b;\n+int c;\n"));
    yyjson_doc_free(d); yyjson_doc_free(in);
    in = parse("{\"filePath\":\"/w/src/a.c\",\"structuredPatch\":[{\"oldStart\":10,\"oldLines\":2,\"newStart\":10,\"newLines\":2,"
               "\"lines\":[\" int a;\",\"-int b;\",\"+int c;\"]}]}");
    char *result = ya_detail_claude_result(root(in), "/w");
    char *both = ya_detail_merge(asked, result);
    d = parse(both);
    CHECK(d && !strcmp(path_str(d, "/tool"), "Edit") && !strcmp(path_str(d, "/files/0/path"), "src/a.c") && !yyjson_ptr_get(root(d), "/files/0/approx"));
    CHECK(d && path_str(d, "/files/0/diff") && !strncmp(path_str(d, "/files/0/diff"), "@@ -10,2 +10,2 @@\n int a;\n-int b;\n+int c;\n", 40));
    yyjson_doc_free(d); yyjson_doc_free(in); free(asked); free(result); free(both);
#ifdef _WIN32
    /* Windows: the agent names "C:\\w\\src\\a.c" (drive letter's case its own) in a project ycode keeps as "C:/w": relative, "/" */
    in = parse("{\"file_path\":\"c:\\\\w\\\\src\\\\a.c\",\"content\":\"x\\n\"}");
    d = made(ya_detail_claude_use("Write", root(in), "C:/w"));
    CHECK(d && !strcmp(path_str(d, "/files/0/path"), "src/a.c"));
    yyjson_doc_free(d); yyjson_doc_free(in);
    in = parse("{\"file_path\":\"D:\\\\other\\\\b.c\",\"content\":\"x\\n\"}");   /* outside: whole, with "/" */
    d = made(ya_detail_claude_use("Write", root(in), "C:/w"));
    CHECK(d && !strcmp(path_str(d, "/files/0/path"), "D:/other/b.c"));
    yyjson_doc_free(d); yyjson_doc_free(in);
#endif

    /* a Write that made a file: all of it added */
    in = parse("{\"type\":\"create\",\"filePath\":\"/elsewhere/n.txt\",\"content\":\"one\\ntwo\\n\",\"structuredPatch\":[]}");
    d = made(ya_detail_claude_result(root(in), "/w"));
    CHECK(d && !strcmp(path_str(d, "/files/0/path"), "/elsewhere/n.txt") && !strcmp(path_str(d, "/files/0/op"), "add") && path_int(d, "/files/0/add") == 2);
    yyjson_doc_free(d); yyjson_doc_free(in);
    /* a command that ran to its end says nothing more; one cut off does */
    in = parse("{\"stdout\":\"x\",\"stderr\":\"\",\"interrupted\":false}");
    CHECK(!ya_detail_claude_result(root(in), "/w"));
    yyjson_doc_free(in);
    in = parse("{\"stdout\":\"x\",\"stderr\":\"\",\"interrupted\":true}");
    d = made(ya_detail_claude_result(root(in), "/w"));
    CHECK(d && yyjson_get_bool(yyjson_ptr_get(root(d), "/cmd/interrupted")));
    yyjson_doc_free(d); yyjson_doc_free(in);

    /* Codex: a command with its exit and time; a moved file; a new one given whole */
    in = parse("{\"type\":\"commandExecution\",\"command\":\"make\",\"cwd\":\"/w\",\"exitCode\":2,\"durationMs\":1500}");
    d = made(ya_detail_codex(root(in), "/w"));
    CHECK(d && !strcmp(path_str(d, "/cmd/line"), "make") && path_int(d, "/cmd/exit") == 2 && path_int(d, "/cmd/ms") == 1500);
    yyjson_doc_free(d); yyjson_doc_free(in);
    in = parse("{\"type\":\"fileChange\",\"changes\":[{\"path\":\"/w/old.c\",\"kind\":{\"type\":\"update\",\"move_path\":\"/w/new.c\"},"
               "\"diff\":\"--- a\\n+++ b\\n@@ -1 +1 @@\\n-x\\n+y\\n\"},{\"path\":\"/w/n.c\",\"kind\":{\"type\":\"add\"},\"diff\":\"a\\nb\\n\"}]}");
    d = made(ya_detail_codex(root(in), "/w"));
    CHECK(d && !strcmp(path_str(d, "/files/0/path"), "new.c") && !strcmp(path_str(d, "/files/0/from"), "old.c") && !strcmp(path_str(d, "/files/0/op"), "move"));
    CHECK(d && path_int(d, "/files/0/add") == 1 && path_int(d, "/files/0/del") == 1 && !strcmp(path_str(d, "/files/0/diff"), "@@ -1 +1 @@\n-x\n+y\n"));
    CHECK(d && !strcmp(path_str(d, "/files/1/op"), "add") && path_int(d, "/files/1/add") == 2);
    yyjson_doc_free(d); yyjson_doc_free(in);

    /* ACP: a command, and a diff of old and new text with its context; nothing to say: none */
    in = parse("{\"kind\":\"execute\",\"rawInput\":{\"command\":[\"ls\",\"-la\"]},\"_meta\":{\"claudeCode\":{\"toolName\":\"Bash\"}}}");
    d = made(ya_detail_acp(root(in), "/w"));
    CHECK(d && !strcmp(path_str(d, "/cmd/line"), "ls -la") && !strcmp(path_str(d, "/tool"), "Bash"));
    yyjson_doc_free(d); yyjson_doc_free(in);
    in = parse("{\"kind\":\"edit\",\"content\":[{\"type\":\"diff\",\"path\":\"/w/a.txt\",\"oldText\":\"1\\n2\\n3\\n4\\n5\\n6\\n7\\n8\\n\","
               "\"newText\":\"1\\n2\\n3\\n4\\nfive\\n6\\n7\\n8\\n\"}]}");
    d = made(ya_detail_acp(root(in), "/w"));
    CHECK(d && !strcmp(path_str(d, "/files/0/path"), "a.txt") && path_int(d, "/files/0/add") == 1 && path_int(d, "/files/0/del") == 1);
    CHECK(d && path_str(d, "/files/0/diff") && !strcmp(path_str(d, "/files/0/diff"), "@@ -2,7 +2,7 @@\n 2\n 3\n 4\n-5\n+five\n 6\n 7\n 8\n"));
    yyjson_doc_free(d); yyjson_doc_free(in);
    in = parse("{\"kind\":\"read\",\"title\":\"Read a.c\"}");
    CHECK(!ya_detail_acp(root(in), "/w"));
    yyjson_doc_free(in);

    /* a long diff stops at the limit and says how long it was */
    size_t big = YA_DETAIL_DIFF_MAX * 2;
    char *text = malloc(big + 1);
    for (size_t i = 0; i < big; i++) text[i] = i % 40 == 39 ? '\n' : 'x';
    text[big] = 0;
    yyjson_mut_doc *w = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *o = yyjson_mut_obj(w);
    yyjson_mut_doc_set_root(w, o);
    yyjson_mut_obj_add_str(w, o, "file_path", "/w/big.txt");
    yyjson_mut_obj_add_str(w, o, "content", text);
    char *ws = yyjson_mut_write(w, 0, NULL);
    in = parse(ws);
    d = made(ya_detail_claude_use("Write", root(in), "/w"));
    CHECK(d && strlen(path_str(d, "/files/0/diff")) <= YA_DETAIL_DIFF_MAX && path_int(d, "/files/0/cut") > (int64_t)big && path_int(d, "/files/0/add") == (int64_t)((big + 39) / 40));   /* the last line has no line break */
    yyjson_doc_free(d); yyjson_doc_free(in); free(ws); yyjson_mut_doc_free(w); free(text);

    /* reads: Claude's asked for and its result; Codex's from its parse of the command; ACP's from its location */
    in = parse("{\"file_path\":\"/w/src/a.c\",\"offset\":120,\"limit\":40}");
    d = made(ya_detail_claude_use("Read", root(in), "/w"));
    CHECK(d && !strcmp(path_str(d, "/read/path"), "src/a.c") && path_int(d, "/read/from") == 120 && path_int(d, "/read/lines") == 40);
    yyjson_doc_free(d); yyjson_doc_free(in);
    in = parse("{\"type\":\"text\",\"file\":{\"filePath\":\"/w/src/a.c\",\"content\":\"x\",\"startLine\":120,\"numLines\":40,\"totalLines\":900}}");
    d = made(ya_detail_claude_result(root(in), "/w"));
    CHECK(d && path_int(d, "/read/total") == 900 && path_int(d, "/read/from") == 120 && !yyjson_ptr_get(root(d), "/read/content"));
    yyjson_doc_free(d); yyjson_doc_free(in);
    in = parse("{\"type\":\"commandExecution\",\"command\":\"sed -n 1,5p a.c\",\"commandActions\":[{\"type\":\"read\",\"path\":\"/w/a.c\",\"name\":\"a.c\"}]}");
    d = made(ya_detail_codex(root(in), "/w"));
    CHECK(d && !strcmp(path_str(d, "/read/path"), "a.c") && !strcmp(path_str(d, "/cmd/line"), "sed -n 1,5p a.c"));
    yyjson_doc_free(d); yyjson_doc_free(in);
    in = parse("{\"kind\":\"read\",\"locations\":[{\"path\":\"/w/b.c\",\"line\":7}]}");
    d = made(ya_detail_acp(root(in), "/w"));
    CHECK(d && !strcmp(path_str(d, "/read/path"), "b.c") && path_int(d, "/read/from") == 7);
    yyjson_doc_free(d); yyjson_doc_free(in);

    /* searches: what was looked for, where, and the files found (listed up to the limit, all counted) */
    in = parse("{\"pattern\":\"TODO\",\"path\":\"/w/src\",\"glob\":\"*.c\"}");
    d = made(ya_detail_claude_use("Grep", root(in), "/w"));
    CHECK(d && !strcmp(path_str(d, "/search/pattern"), "TODO") && !strcmp(path_str(d, "/search/in"), "src") && !strcmp(path_str(d, "/search/glob"), "*.c"));
    yyjson_doc_free(d); yyjson_doc_free(in);
    yb_buf many = { 0 };
    yb_buf_puts(&many, "{\"numFiles\":80,\"filenames\":[");
    for (int i = 0; i < 80; i++) { char f[48]; snprintf(f, sizeof f, "%s\"/w/f%d.c\"", i ? "," : "", i); yb_buf_puts(&many, f); }
    yb_buf_puts(&many, "]}");
    in = parse(many.p);
    d = made(ya_detail_claude_result(root(in), "/w"));
    CHECK(d && path_int(d, "/search/files") == 80 && yyjson_arr_size(yyjson_ptr_get(root(d), "/search/hits")) == YA_DETAIL_HITS &&
          !strcmp(path_str(d, "/search/hits/0/path"), "f0.c"));
    yyjson_doc_free(d); yyjson_doc_free(in); yb_buf_free(&many);
    in = parse("{\"kind\":\"search\",\"rawInput\":{\"query\":\"main\",\"cwd\":\"/w/src\"}}");
    d = made(ya_detail_acp(root(in), "/w"));
    CHECK(d && !strcmp(path_str(d, "/search/pattern"), "main") && !strcmp(path_str(d, "/search/in"), "src"));
    yyjson_doc_free(d); yyjson_doc_free(in);

    /* fetches: the url and its status; a web search's results wherever they sit in the answer */
    in = parse("{\"bytes\":10,\"code\":404,\"codeText\":\"Not Found\",\"result\":\"x\",\"url\":\"https://e.x/a\"}");
    d = made(ya_detail_claude_result(root(in), "/w"));
    CHECK(d && path_int(d, "/fetch/code") == 404);
    yyjson_doc_free(d); yyjson_doc_free(in);
    in = parse("{\"query\":\"yyjson\",\"results\":[{\"tool_use_id\":\"t\",\"content\":[{\"title\":\"yyjson\",\"url\":\"https://g.h/y\"}]},\"text\"]}");
    d = made(ya_detail_claude_result(root(in), "/w"));
    CHECK(d && !strcmp(path_str(d, "/fetch/query"), "yyjson") && !strcmp(path_str(d, "/fetch/results/0/url"), "https://g.h/y"));
    yyjson_doc_free(d); yyjson_doc_free(in);
    in = parse("{\"type\":\"webSearch\",\"query\":\"libuv\"}");
    d = made(ya_detail_codex(root(in), "/w"));
    CHECK(d && !strcmp(path_str(d, "/fetch/query"), "libuv"));
    yyjson_doc_free(d); yyjson_doc_free(in);

    /* merging: objects key by key, arrays replaced, a bad side left out */
    char *m = ya_detail_merge("{\"v\":1,\"cmd\":{\"line\":\"x\"},\"files\":[1,2]}", "{\"cmd\":{\"exit\":0},\"files\":[3]}");
    d = parse(m);
    CHECK(d && !strcmp(path_str(d, "/cmd/line"), "x") && path_int(d, "/cmd/exit") == 0 && yyjson_arr_size(yyjson_ptr_get(root(d), "/files")) == 1);
    yyjson_doc_free(d); free(m);
    m = ya_detail_merge("{\"v\":1}", "not json");
    CHECK(m && !strcmp(m, "{\"v\":1}"));
    free(m);
    m = ya_detail_merge(NULL, "{\"v\":1}");
    CHECK(m && !strcmp(m, "{\"v\":1}"));
    free(m);
    /* agy 1.5.28's command: CommandLine, its words in toolSummary; the tool's name its own field (acp_meta.c) */
    in = parse("{\"toolCallId\":\"c\",\"name\":\"run_command\",\"kind\":\"execute\",\"rawInput\":{\"CommandLine\":\"echo hi\",\"toolSummary\":\"Say hi\"}}");
    d = made(ya_detail_acp(root(in), "/w"));
    CHECK(d && !strcmp(path_str(d, "/cmd/line"), "echo hi") && !strcmp(path_str(d, "/about"), "Say hi") && !strcmp(path_str(d, "/tool"), "run_command"));
    yyjson_doc_free(d); yyjson_doc_free(in);
}
