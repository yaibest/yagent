/* What a tool call's row says (docs/mobile.md "工具行"): the window's rule (ui/views/chat.c tool_phrase, tool_group),
 * for the phone apps -- its kind's verb in the tense of its state, then what it works on ("正在读取 a.c", "已读取 a.c",
 * a finished command just itself); what its detail adds (the agent's words for a command, how it ended, how long, an
 * edit's +a -d); and a run of two or more tool calls in a row as one row (the one running, else what they did,
 * counted by kind). The verbs are the window's string ids (chat.ftl's chat-tool-*, chat-tools-*): the apps translate.
 * Pure: an item's fields in, a struct out; no allocation that outlives the call. */
#ifndef YA_CLIENT_TOOLROW_H
#define YA_CLIENT_TOOLROW_H
#include <stdbool.h>
#include <stddef.h>

enum { YCC_TK_READ, YCC_TK_EDIT, YCC_TK_SEARCH, YCC_TK_EXECUTE, YCC_TK_FETCH, YCC_TK_OTHER, YCC_TK_LIST, YCC_TK_AGENT, YCC_TK_COUNT };
enum { YCC_TASK_PENDING, YCC_TASK_RUNNING, YCC_TASK_DONE, YCC_TASK_FAILED, YCC_TASK_SKIPPED };   /* an item's status */

#define YCC_ROW_TEXT 256   /* a row's words at most (cut on a character) */

typedef struct {
    int kind;                    /* YCC_TK_* */
    const char *verb;            /* the string id of its verb ("chat-tool-read-done"), NULL none (a finished command; the agent's own words) */
    char arg[YCC_ROW_TEXT];      /* what it works on; or the agent's own title when the title is not "Tool: object" / "$ command" */
    char about[YCC_ROW_TEXT];    /* the detail's words for it (a command's description): shown instead of verb and arg */
    bool shimmer;                /* running: the sweep over its words */
    int mark;                    /* 0 none, 1 running, 2 done, 3 failed */
    int steps;                   /* a sub-agent's tool calls so far */
    /* from its detail (core/agent/tooldetail.h's shape); -1 / false: not said */
    int exit;                    /* a command's exit, -1 not known */
    bool interrupted;
    long ms;
    int files, added, removed;   /* an edit's */
    long read_from, read_to;     /* a read of part of a file: its lines (1 based), 0 the whole */
    long found;                  /* a search's files found, -1 not said */
    int code;                    /* a fetch's status, 0 not said */
} ycc_tool_row;

/* the kind from an item's text (its first line, to a tab: the ACP kind) */
int ycc_tool_kind(const char *text, size_t n);
const char *ycc_tool_kind_name(int kind);   /* "read" ... */
/* the row of a tool item: its text (the kind), title (the driver's), status, detail (JSON, may be NULL) */
void ycc_tool_row_of(const char *text, size_t text_n, const char *title, int status, const char *detail, ycc_tool_row *out);

/* a run's row once none of it runs: the string id of each kind's phrase ("chat-tools-read" = "Read {n} files"), in the
 * sentence's order, and the kind it did most (its icon) */
const char *ycc_tools_phrase(int kind);
extern const int ycc_tools_order[YCC_TK_COUNT];
#endif
