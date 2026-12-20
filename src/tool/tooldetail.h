/* A tool call's detail: what its row and its card in the conversation draw, the same shape whichever agent ran it
 * (research/ycode-工具调用渲染调研.html 4). Each driver turns its agent's own fields into it; the UI only reads this
 * shape and falls back to the raw input and output where an item has none. JSON, version 1:
 *
 *   { "v": 1,
 *     "tool": "Bash",                  the agent's name for the tool (Claude's, ACP's _meta, Codex's item type)
 *     "about": "Commit the work",      the agent's own words for what it does (Bash's description), when it gave them
 *     "cmd": { "line": "git commit …", "cwd": "/…", "exit": 0, "ms": 2100, "interrupted": true },
 *     "files": [ { "path": "src/a.c",  relative to the thread's folder when inside it
 *                  "op": "update",     add, update, delete, move; "write" while a Write's result has not said which
 *                  "from": "old/a.c",  a move's old path
 *                  "add": 3, "del": 1,
 *                  "diff": "@@ -10,2 +10,2 @@\n a\n-b\n+c\n",   unified hunks, no file headers
 *                  "approx": true,     its line numbers are not the file's (an edit asked for, before its result)
 *                  "cut": 123456 } ],  the diff's whole length when only its start is kept (YA_DETAIL_DIFF_MAX)
 *     "read": { "path": "src/a.c", "from": 120, "lines": 40, "total": 900 },   from: the first line read (1 based)
 *     "search": { "pattern": "TODO", "in": "src", "glob": "*.c", "files": 3,   files: how many it found
 *                 "hits": [ { "path": "src/a.c", "line": 12 } ] },              the first YA_DETAIL_HITS of them
 *     "fetch": { "url": "https://…", "query": "…", "code": 200,
 *                "results": [ { "title": "…", "url": "…" } ] } }               a web search's, the first YA_DETAIL_HITS
 *
 * Pure (no I/O, no core state, any thread): the drivers call these; tests/fuzz/fuzz_tooldetail.c feeds them any
 * bytes. Every function returns malloc'd JSON, or NULL when there is nothing to say. */
#ifndef YA_TOOLDETAIL_H
#define YA_TOOLDETAIL_H

#include <stdbool.h>
#include <stddef.h>
#include <yyjson.h>

#define YA_DETAIL_DIFF_MAX (24u << 10)   /* a file's diff kept; past it the diff stops at a line, "cut" its whole length */
#define YA_DETAIL_FILES 32               /* files listed; past them left out (the turn's changes have them all) */
#define YA_DETAIL_TEXT_MAX (1u << 20)    /* texts compared for a diff (ACP's old and new, an Edit's strings); longer: no diff */
#define YA_DETAIL_LINE_MAX 4096          /* a command line kept; longer: cut */
#define YA_DETAIL_HITS 50                /* a search's found files, a web search's results listed; past them only counted */

/* Claude Code: a tool_use (name, input) as it is asked for; its tool_use_result once it ran (any tool: told by
 * its fields). cwd: the thread's folder, paths inside it made relative. */
char *ya_detail_claude_use(const char *name, yyjson_val *input, const char *cwd);
char *ya_detail_claude_result(yyjson_val *result, const char *cwd);
/* Codex app-server: a thread item (commandExecution, fileChange, mcpToolCall, …) */
char *ya_detail_codex(yyjson_val *item, const char *cwd);
/* ACP: a tool_call or tool_call_update's fields */
char *ya_detail_acp(yyjson_val *update, const char *cwd);

/* add merged into old (either may be NULL or not JSON: then the other, or add): objects key by key, deeper objects
 * the same, anything else (arrays, numbers, strings) replaced */
char *ya_detail_merge(const char *old, const char *add);

#endif
