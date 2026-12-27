/* The agent drivers' side of the boundary (YAgent's second part, ycode's batch 18 step 5, design LB4 / D2): a driver
 * runs one agent CLI for one conversation (a JSON-RPC or JSON-lines child process: rpc/acp.h, rpc/jsonl.h) and reports
 * what it does as events; everything it needs of the program, the program gives in ya_host (ya_set_host, once, before a
 * driver starts): its conversations' fields it reads (and its own state in them), the events' outlet, the agents it can
 * start and their environment, the MCP servers and skills the program offers the agent, a few settings, the loop.
 * A driver never touches the program's threads, items or database but through the host.
 *
 * The program's types are opaque here: ya_conv (a conversation: ycode's yc_thread), ya_item (one of its items),
 * ya_agent (an agent it can start). ycode gives its structs these tags, so its own functions are the host's entries
 * as they are. */
#ifndef YA_DRV_DRIVER_H
#define YA_DRV_DRIVER_H

#include "base/util.h"
#include "base/app.h"   /* (YB_APP: the program's name in what goes to an agent) */
#include "rpc/acp.h"
#include <yyjson.h>
#include <uv.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct ya_conv ya_conv;
typedef struct ya_item ya_item;
typedef struct ya_agent ya_agent;

/* files attached to a prompt: the paths; each picture's base64 made before (b64, NULL none: not a picture, too big);
 * what the message calls each ("[Image 1]", its placeholder: labels, NULL none) */
typedef struct { char **paths; int n; char **b64; char **labels; } ya_files;
const char *ya_files_b64(const ya_files *f, int i);
const char *ya_files_label(const ya_files *f, int i);
ya_files *ya_files_copy(const ya_files *f);   /* NULL stays NULL */
void ya_files_clear(ya_files *f);              /* its strings freed, it emptied */
void ya_files_free(ya_files *f);

/* tokens and money an agent spent (a turn's or a conversation's); usd < 0 not said */
typedef struct { int64_t in, out, cache_read, cache_write; double usd; } ya_spent;
#define YA_SPENT_NONE ((ya_spent){ 0, 0, 0, 0, -1 })
static inline int64_t ya_spent_tokens(const ya_spent *s) { return s->in + s->out + s->cache_read + s->cache_write; }

/* the program's values a driver compares with or reports (ycode's proto/msg.h has the same values: core checks) */
enum { YA_TS_PENDING = 0, YA_TS_RUNNING, YA_TS_DONE, YA_TS_FAILED, YA_TS_SKIPPED };   /* a tool's status */
enum { YA_TH_IDLE = 0, YA_TH_STARTING, YA_TH_RUNNING, YA_TH_ERROR };                   /* a conversation's */
enum { YA_IT_USER = 1, YA_IT_TEXT, YA_IT_THOUGHT, YA_IT_TOOL, YA_IT_PLAN, YA_IT_PERMISSION, YA_IT_ERROR, YA_IT_INFO,
       YA_IT_COMPACT, YA_IT_STEER };                                                    /* an item's kind */
enum { YA_ROLLBACK_FAILED = 0, YA_ROLLBACK_DONE = 1, YA_ROLLBACK_ASKED = 2 };           /* ya_driver.rollback's */
enum { YA_BG_END_LEFT, YA_BG_END_DONE, YA_BG_END_FAILED, YA_BG_END_TIMEOUT, YA_BG_END_STOPPED, YA_BG_END_AGENT, YA_BG_END_KILLED,
       YA_BG_END_GONE };                                                                /* how a background task ended */
#define YA_BG_TASKS 32              /* background tasks listed; past them, not */
#define YA_BG_WHAT 160              /* a background task's description, cut there */
#define YA_BG_CMD_MAX (8u << 10)    /* a background task's command kept whole up to this */
#define YA_QUESTION_SKIP "deny"     /* the answer to a form that answers none of its questions */
#define YA_CMD_DESC 240             /* a command's description in a list: its first line, at most this */
#define YA_CMDS 400                 /* commands a list keeps; past them, not listed */

/* a driver: what the program asks of the agent of a conversation (each runs on the program's loop) */
typedef struct ya_driver {
    const char *id;
    /* Sends a prompt, starting the agent and its session first when needed. The program has already added the user
     * item and set YA_TH_STARTING. files: attached files (absolute paths), may be NULL. */
    void (*prompt)(ya_conv *t, const char *text, const ya_files *files);
    void (*cancel)(ya_conv *t);
    void (*answer)(ya_conv *t, ya_item *it, const char *option);   /* a permission item answered; option NULL: cancelled */
    void (*set_config)(ya_conv *t, const char *config_id, const char *value);
    void (*shutdown)(ya_conv *t);        /* ends the agent; after it the driver never calls back into t */
    bool (*can_rollback)(ya_conv *t);    /* can the agent go back to an earlier turn of its conversation? */
    int (*rollback)(ya_conv *t, int keep);   /* forgets the conversation after turn keep (0 all): YA_ROLLBACK_* */
    /* puts a message into the turn running now; false when it cannot (no such way, no turn): the program queues it.
     * NULL: the agent has none. One that fails later says so with ev_steer_failed */
    bool (*steer)(ya_conv *t, const char *text, const ya_files *files);
    bool (*bg_stop)(ya_conv *t, const char *task);   /* stops a background task of its; false when it cannot. NULL: no way */
    /* tells the agent the conversation's new name; false when it cannot now (the program then calls rename_flush once
     * the session is ready). NULL: the agent has no names */
    bool (*rename)(ya_conv *t, const char *title);
    /* A session that is gone on with has the instructions it began with, whatever this start gives (ya_host.session_instructions,
     * role_background_file), and those of the process it runs in once it is compacted (Claude Code from 2.1.267 on, Codex 0.178;
     * pi takes them at once; an ACP agent has none). What is otherwise since is the program's to say. true: it says it to
     * ya_host.instructed, and it goes among the agent's instructions. false: in front of the next message */
    bool instructs;
} ya_driver;

/* what a conversation may do at most (ya_host.limits): one sent to look something up for another conversation. It reads and
 * answers, and leaves nothing behind: no session kept by its CLI, none of the person's or the project's own settings (hooks,
 * plugins, skills, CLAUDE.md, AGENTS.md, their MCP servers), none of the program's tools; what it asks leave for is refused,
 * nobody is asked. Claude Code and Codex only (a driver that cannot keep to them must not be given such a conversation) */
typedef struct {
    bool files;             /* it may read files (Claude Code: in the folder it works in. Codex: its sandbox lets it read others too) */
    bool web;               /* it may search the web and read its pages */
    const char *refusal;    /* told the agent when it asks leave for anything */
} ya_limits;

extern const ya_driver YA_DRIVER_ACP, YA_DRIVER_CLAUDE, YA_DRIVER_CODEX, YA_DRIVER_PI;

/* what the program gives the drivers */
typedef struct {
    uv_loop_t *loop;                    /* the loop the drivers run on */
    bool (*quitting)(void);             /* the program is ending: no new sessions */
    const char *(*answer_reason)(void); /* around an answer the program made itself: why it refused (told the agent), NULL none */
    bool (*own_tools)(void);            /* the program's own MCP tools offered to its agents (a setting) */
    /* its stored session goes on under the account it has now though another one's began it: the person switched it there. An
     * agent that stops before such a session (Claude Code) is told not to. NULL: never */
    bool (*account_ok)(const ya_conv *t);
    bool (*own_tool)(const ya_conv *t, const char *name);   /* one of them the program asks the person about itself: the agent's
                                         * own question about calling it is answered with yes. NULL: none is */
    const ya_limits *(*limits)(const ya_conv *t);   /* asked at its start and with each request of its; NULL no limits (as NULL itself) */
    /* a conversation's fields (pointers into the program's own: a driver reads them as they are, writes only its own
     * state and the few it owns: drv, session, resume_at) */
    void **(*c_drv)(const ya_conv *t);
    char **(*c_session)(const ya_conv *t);
    char **(*c_resume_at)(const ya_conv *t);
    const int *(*c_status)(const ya_conv *t);
    char *const *(*c_agent)(const ya_conv *t);
    char *const *(*c_title)(const ya_conv *t);
    char *const *(*c_config_json)(const ya_conv *t);
    char *const *(*c_bg)(const ya_conv *t);
    const int *(*c_turn)(const ya_conv *t);
    const int *(*c_handoff_turn)(const ya_conv *t);
    bool *(*c_rename_pending)(const ya_conv *t);
    const int64_t *(*c_id)(const ya_conv *t);
    const int64_t *(*c_parent)(const ya_conv *t);
    const double *(*c_cancel_at)(const ya_conv *t);
    const ya_driver *const *(*c_driver)(const ya_conv *t);
    int (*c_nitems)(const ya_conv *t);
    ya_item *(*c_item)(const ya_conv *t, int i);   /* its i-th item in memory (0 .. c_nitems - 1) */
    /* an item's */
    const int *(*i_kind)(const ya_item *it);
    const int *(*i_seq)(const ya_item *it);
    int *(*i_resolved)(const ya_item *it);
    char **(*i_token)(const ya_item *it);
    char *const *(*i_tool_id)(const ya_item *it);
    char *const *(*i_title)(const ya_item *it);
    char *const *(*i_msg_id)(const ya_item *it);
    char **(*i_output)(const ya_item *it);   /* (a driver sets it: a request withdrawn, expired) */
    /* an agent's */
    char *const *(*a_id)(const ya_agent *a);
    char *const *(*a_url)(const ya_agent *a);
    /* the program's services and the events' outlet (ycode: core/agent/yahost.c, its functions as they are) */
    void (*add_note)(ya_conv *t, int kind, const char *text);
    char ** (*agent_argv)(const ya_agent *a, char **err);
    int (*agent_codex_args)(const ya_agent *a, char **out, int max);
    /* the argument its CLI starts with to ask for nothing (agy's --dangerously-skip-permissions), for an agent whose session
     * has no such mode: the ACP driver offers it as one ("full-access"). NULL: none */
    const char * (*agent_full_arg)(const ya_agent *a);
    char ** (*agent_env)(const ya_agent *a, const ya_conv *t, char **extra, char **err);   /* t: the conversation it starts for; NULL none (its models are asked) */
    const ya_agent * (*agent_find)(const char *id);
    void (*agent_gone)(ya_conv *t);
    char * (*agent_start_model)(const ya_agent *a, const char *config_json);
    void (*argv_free)(char **argv);
    void (*catalog_defaults)(const char *agent, const char *model, const char *effort);
    void (*catalog_probe_done)(void);
    void (*catalog_probe_started)(ya_rpc *r);
    void (*catalog_put)(const char *agent, const char *models_json, const char *effort, const char *cli);
    void (*config_keep)(ya_conv *t);
    /* the turn ended before it began: the stored session is another account's, and account_ok did not say to go on. why: the
     * agent's own words. NULL: ev_turn_ended with them */
    void (*ev_account_stop)(ya_conv *t, const char *why);
    void (*ev_background)(ya_conv *t, const char *lines);
    void (*ev_bg_command)(ya_conv *t, const char *id, const char *cmd);
    void (*ev_bg_ended)(ya_conv *t, const char *id, int how);
    void (*ev_commands)(ya_conv *t, const char *commands_json);
    void (*ev_compact)(ya_conv *t, int state, const char *trigger, int before, int after);
    void (*ev_config)(ya_conv *t, const char *config_json);
    /* the folder its session works in now, absolute, as its CLI says it (Claude Code: a worktree it went into or left): said
     * once a session, then when it changes. NULL: not wanted */
    void (*ev_folder)(ya_conv *t, const char *path);
    void (*ev_limit_hit)(ya_conv *t, int64_t resets);
    void (*ev_limits)(ya_conv *t, const char *limits_json);
    void (*ev_mcp_status)(ya_conv *t, const char *name, const char *status, const char *error);
    ya_item * (*ev_permission)(ya_conv *t, const char *title, const char *detail, const char *options_json, const char *token);
    void (*ev_plan)(ya_conv *t, const char *entries_json);
    ya_item * (*ev_question)(ya_conv *t, yyjson_val *questions, bool other_default, const char *token);
    void (*ev_ready)(ya_conv *t);
    void (*ev_resume_point)(ya_conv *t, const char *point);
    void (*ev_session)(ya_conv *t, const char *session_id);
    void (*ev_model)(ya_conv *t, const char *model);   /* the model its session runs on, by its full name (Claude Code's init, Codex's thread). NULL: not wanted */
    void (*ev_spent)(ya_conv *t, const ya_spent *s);
    void (*ev_steer_failed)(ya_conv *t, const char *text);
    void (*ev_text)(ya_conv *t, bool thought, const char *msg_id, const char *text, size_t len);
    void (*ev_title)(ya_conv *t, const char *title);
    void (*ev_tool)(ya_conv *t, const char *tool_id, const char *title, const char *kind, int status, const char *input, const char *output);
    void (*ev_tool_detail)(ya_conv *t, const char *tool_id, const char *detail);
    void (*ev_tool_note)(ya_conv *t, const char *tool_id, const char *line);
    void (*ev_tool_output)(ya_conv *t, const char *tool_id, const char *chunk, size_t n);
    void (*ev_tool_runs_on)(ya_conv *t, const char *tool_id);
    void (*ev_tool_tokens)(ya_conv *t, const char *tool_id, int tokens);
    void (*ev_turn_ended)(ya_conv *t, const char *stop, const char *error);
    void (*ev_turn_started)(ya_conv *t);
    void (*ev_turn_unasked)(ya_conv *t);
    void (*ev_usage)(ya_conv *t, int used, int size, const char *cost);
    void (*item_emit)(ya_conv *t, ya_item *it);
    ya_item * (*item_get)(ya_conv *t, int seq);
    char * (*mcp_claude_config)(int64_t thread);
    void (*mcp_lib_acp)(const ya_conv *t, void *doc, void *servers, bool http);
    char * (*mcp_lib_claude_config)(const ya_conv *t, bool *strict);
    bool (*mcp_lib_codex)(const ya_conv *t, void *doc, void *cfg);
    bool (*mcp_own_off)(int cli, const char *name);
    bool (*mcp_own_off_any)(int cli);
    int (*mcp_port)(void);
    const char * (*mcp_token)(int64_t thread);
    int (*meta_window)(const ya_agent *a, const char *model);
    void (*permission_settled)(ya_conv *t);
    yyjson_doc * (*question_answers)(const ya_item *it, const char *option);
    /* asked by a driver that instructs, before each turn it begins: what the conversation's instructions are now that its session was
     * not told, in words of their own; given once. NULL nothing (the function NULL: never). malloc'd */
    char * (*instructed)(ya_conv *t);
    void (*rename_flush)(ya_conv *t);
    char * (*role_background_file)(ya_conv *t);
    bool (*role_mcp_listed)(const ya_conv *t, const char *server);
    bool (*role_mcp_only)(const ya_conv *t);
    char * (*role_preamble)(ya_conv *t, const char *prompt);
    void (*rollback_answered)(ya_conv *t, bool ok);
    void (*save_resume)(ya_conv *t);
    void (*save_thread)(ya_conv *t);
    char * (*session_instructions)(ya_conv *t);
    char * (*session_lost)(ya_conv *t, const char *note);
    bool (*setting_bool)(const char *key, bool dflt);
    void (*skill_report_add)(yb_buf *b, const char *name, const char *desc, const char *path, const char *source, bool own_row);
    char * (*skills_claude_plugin)(const ya_conv *t);
    char * (*skills_claude_settings)(const ya_conv *t);
    bool (*skills_codex)(const ya_conv *t, void *doc, void *cfg, char **extra_root);
    void (*skills_reported)(const char *agent, char *lines);
    ya_conv * (*sub_thread)(ya_conv *parent, const char *tool_id, const char *title, const char *prompt);
    void (*sub_thread_end)(ya_conv *sub, bool failed);
    ya_conv * (*sub_thread_of)(ya_conv *parent, const char *tool_id);
    const char * (*thread_cwd)(ya_conv *t);
    ya_conv * (*thread_get)(int64_t id);
    void (*toast)(const char *text, int tone);
    const char * (*turn_resume_point)(ya_conv *t, int turn);
    char * (*want_get)(const ya_conv *t, const char *id);
    void (*want_put)(ya_conv *t, const char *id, const char *value);
} ya_host;

void ya_set_host(const ya_host *h);   /* copied */
extern ya_host YA_HOST;
#define YA (&YA_HOST)

/* the drivers' helpers */
const ya_limits *ya_limits_of(const ya_conv *t);        /* NULL: none */
bool ya_url_elsewhere(const char *url);                 /* http(s) on a host out on the web: not this computer, not an address or a name
                                                         * of a local network */
const char *ya_jstr(yyjson_val *o, const char *key);   /* a string member, NULL none */
char *ya_jwrite(yyjson_val *v);                         /* pretty, or NULL */
int ya_jcount(double v);                                /* a count from an agent, kept in 0..INT_MAX */
/* one command into a list for ev_commands: its description one line of at most YA_CMD_DESC bytes */
void ya_cmd_add(yyjson_mut_doc *d, yyjson_mut_val *arr, const char *name, const char *description, const char *hint, const char *group);
const char *ya_effort_name(const char *level);          /* "low" -> its text's id (YB_T); NULL a level not known */
const char *ya_claude_tool_kind(const char *name);      /* Claude's tool name -> ACP's kind */
char *ya_claude_tool_title(const char *cwd, const char *name, yyjson_val *input);   /* its row's title */
char *ya_mcp_result_text(yyjson_val *result);   /* an MCP call's result ({"content": [...]}): its text blocks' words, a line between
                                                 * them; one with anything else in it (a picture, a resource), its JSON whole */

/* the drivers' own, for the program */
bool ya_acp_takes_mcp(const ya_conv *t);    /* its session takes MCP servers the program offers */
bool ya_acp_can_steer(const ya_conv *t);    /* its session said it takes a prompt while a turn runs */
char *ya_claude_options(const char *models_json, const char *mode, const char *model, const char *effort, bool literal);
char *ya_codex_options(const char *models_json, const char *mode, const char *model, const char *effort, const char *tier);
bool ya_claude_probe(const ya_agent *a);     /* its models and levels asked with no turn (catalog_put when they come) */
bool ya_codex_probe(const ya_agent *a);

#endif
