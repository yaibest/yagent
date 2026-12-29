# YAgent changes

0.x: a minor version may change the interface; every such change is listed here.

## 0.12.1 (2026-12-29)

- `llm/llm_quirks.c`: thinking turned off (`YA_LLM_THINK_OFF`) is said as each model takes it, by its name, not as one word for a host.
  - OpenAI's own API: the model's lowest `reasoning_effort`: `none`, `minimal` (gpt-5, its mini and nano) or `low`; none sent to the
    pro and the chat models, nor to one that does not reason. It was `minimal` for all, which every model after gpt-5 refuses (400).
  - A Claude in Messages, wherever it is served: Opus 5, Sonnet 5 and Haiku 5.5 `thinking: {type: disabled}`, Sonnet 5.5
    `{type: between_tools}`, the others from 5 on, which cannot be told not to think, `output_config: {effort: low}`; 4.8 and older
    nothing, as before. Nothing was sent to any: those from 5 on thought, and what they thought was taken out of `max_tokens`.
  - One not known yet gets what all of its kind take (`low`). `ya_llm_quirks.claude_off` is new; other makers' models are asked as before.

## 0.12.0 (2026-12-28)

- `ya_driver.instructs` and `ya_host.instructed`: what a conversation's instructions are now that its session was not told. A session
  that is gone on with keeps those it began with, whatever a later start gives (Claude Code from 2.1.267 on, Codex 0.178), until it is
  compacted. `drv/codex.c` asks before each turn and puts them into the thread as the developer's words (`thread/inject_items`); an
  older Codex, without that request, gets them in front of the message. The other drivers do not ask (`instructs` false): the program
  says it in front of a message. NULL: never asked, as before.

## 0.11.0 (2026-12-27)

- `ya_host.agent_env` is told the conversation its agent starts for (NULL: none, its models are asked), so that a program
  can give one conversation variables that another does not have. A host that has none to give takes the argument and leaves it.

## 0.10.2 (2026-12-27)

- `drv/acp.c`: an agent that says it can neither resume nor load a session is given a new one through `ya_host.session_lost`,
  the conversation so far with it, as one that does not find its session. Before, it began a new one without a word, and
  knew nothing of what had been said.

## 0.10.1 (2026-12-25)

- `rpc/acp.c`: a child without `on_message` (one that prints text: a CLI's login) is not read as JSON lines. Each line of it
  was put in the log as not JSON, a sign-in page's address and an account's email with it.

## 0.10.0 (2026-12-25)

- `ya_host.account_ok`: a conversation's stored session goes on under the account it has now though another began it (the
  person switched it there). `drv/claude.c` then resumes with `CLAUDE_CODE_DISABLE_ACCOUNT_DIALOG=1`: Claude Code (2.1.341
  on, let out by degrees) otherwise stops before another account's session. NULL: never.
- `ya_host.ev_account_stop`: it did stop: the turn ended before it began, the session kept, in the agent's own words. NULL:
  `ev_turn_ended` with them. Before, that was taken for a lost session, and the whole conversation went to a new one.
- `drv/claude.c`: a result that comes before a resumed session's `init` does not replace the stored session's id.

## 0.9.0 (2026-12-23)

- `drv/driver.h`: `ya_host.limits` and `ya_limits`, what a conversation may do at most: one sent to look something up
  reads files, or the web, or both, and answers. NULL: no limits, as before.
  - `drv/claude.c` starts it with those tools only (`--tools`), no settings files (`--setting-sources=`), no MCP servers
    (`--strict-mcp-config`) and no session file (`--no-session-persistence`); pages out on the web are read without
    asking, anything else it asks leave for is refused at once.
  - `drv/codex.c` starts its thread ephemeral, in the read-only sandbox, never asking, with no AGENTS.md, the web as
    `web_search` says, and every MCP server of the person's turned off (one that cannot list them does not start), the
    connectors (`features.apps`) and the plugins (`features.plugins`) too: their tools are not in the sandbox.
  - Neither gets the program's tools, a role's background, skills or library, nor reports commands.
  - ACP agents and pi do not keep to limits: do not give them such a conversation.
- `ya_host.ev_model`: the model a session runs on, by its full name (Claude Code's `init`, Codex's thread). NULL: not wanted.
- `drv/codex.c`: a server of the person's turned off for one conversation (a role with only its own, J44) is turned off
  where it comes from: a plugin's in `plugins.<id>.mcp_servers`, the connectors' with `features.apps`. Named in
  `mcp_servers`, as before, the thread did not start with a Codex that lists them (0.178: "invalid transport").
- `present/num.h`: `ya_num`, `ya_int`, a number of JSON's as an integer, 0 when no count could be that much; the drivers, the
  tool rows and the details read theirs with it (one of 1e59 from pi was undefined behavior; found by ycode's fuzz_driver).
- `ya_url_elsewhere`: whether an address is a host out on the web (no `localhost`, no address by number, no `.local`).

## 0.8.1 (2026-12-23)

- `drv/codex.c`: the question before a server's tool is called is titled as the call's row ("github: create_issue") and
  has the call's arguments as its detail (0.178's `_meta.tool_params`); before, only "Allow the github MCP server to run
  tool ...?" was said.

## 0.8.0 (2026-12-23)

- `drv/driver.h`: `ya_host.ev_folder`, the folder a session works in now: `drv/claude.c` says it from `init`'s `cwd`
  (each turn's, a resumed session's too) and from what `EnterWorktree` and `ExitWorktree` answered. NULL: not wanted.

## 0.7.0 (2026-12-23)

- `present/toolrow.h`: `ya_mcp_name_of`, an MCP tool's server and tool in a title ("mcp__github__create_issue",
  "github: create_issue"); `ya_tool_row_of` says them "github · create_issue".
- `drv/codex.c`: an MCP call's output is its result's words, not the JSON around them (`ya_mcp_result_text`); a result
  with anything but text in it is kept whole, as before.

## 0.6.0 (2026-12-23)

- `drv/driver.h`: `ya_host.own_tool`, a tool of the program's own MCP service that the program asks the person about
  itself: Claude Code's `can_use_tool` and Codex's elicitation for calling it are answered with yes at once (the exact
  name on the program's own server only). NULL: as before. ACP agents and pi ask as their own modes say.
- `present/toolrow.h`: an "execute" titled "web-1 $ df -h" (a command on another machine) keeps the machine's name.
- `drv/acp.c`: a program that does not set `agent_full_arg` (0.5.0) is one without it.

## 0.5.0 (2026-12-23)

- `drv/driver.h`: `ya_host.agent_full_arg`, the argument an ACP agent's CLI starts with to ask for nothing (agy's
  `--dangerously-skip-permissions`), NULL none. The ACP driver offers it as one more value of the session's `mode`
  option (`full-access`, "Full access"): chosen, or left for another, the agent is ended once it has no turn and
  started again with or without the argument, its session resumed. An agent that can neither resume nor load a session
  is not offered it. A program must set it (it may return NULL always).

## 0.4.0 (2026-12-23)

- `rpc/acp.h`: what an agent started and left running ends with it (its process group: SIGTERM, a second later
  SIGKILL), also when the agent went by itself; before, only what took SIGTERM ended, and nothing after a crash.
  `ya_rpc_keep_rest`: not, for a login that opens the person's browser.
- `rpc/jsonl.h`: a line buffer past 1 MB is given back once empty (`YA_JSONL_KEEP`).
- `drv/acp.c`: a stop while the session opens drops the message waiting for it (it was sent once the session was up).
- `drv/claude.c`: a message sent as the CLI starts is owed its first output within 60 s of `initialize`'s answer (that
  answer met both waits: a CLI stuck after it stayed "running").
- `drv/codex.c`, `drv/pi.c`: a rollback asked (`thread/revert`, `fork`) is owed its answer within 30 s.

## 0.3.0 (2026-12-21)

- `run/run.h`: an agent's run on a model asked directly (ycode's `docs/design/agent/agent-loop.md`, AP11's first
  step): the tool calling loop with approval. The program's tools (`ya_run_tool`: a name, a description, a schema, a
  policy `YA_TOOL_AUTO` / `_ASK` / `_DENY`, how it runs); the model's calls taken one at a time in its order (an
  unknown tool or arguments that are not an object answered with an error, a denied one refused, an asked one waiting
  for `ya_run_answer`), the results back (`ya_run_tool_done`), the model asked again; limits on the steps, a result's
  bytes (cut, said) and the history's (`YA_RUN_E_CONTEXT`); cancel, and a free from inside its own callback. Unit
  tests on a scripted model; `fuzz_run` feeds any bytes as the model's answers through the decoder.
- `llm/llm.h`: a request's `tools` (`ya_llm_tool`), an assistant message's `calls` (`ya_llm_call`), a tool's result
  (`role` "tool", `call_id`), encoded for Chat Completions and Anthropic Messages (results that follow each other in
  one user message there); `ya_llm_schema`. A request without them is encoded as before, byte for byte.

## 0.2.0 (2026-12-21)

- `drv/driver.h`: the agent drivers (`YA_DRIVER_ACP`, `_CLAUDE`, `_CODEX`, `_PI`: ACP, Claude Code's stream JSON, Codex's
  app server, pi's RPC), moved from ycode's core (`core/agent/drv_*.c`), the same. Their interface is `ya_driver`; what
  they need of the program is `ya_host` (`ya_set_host`, once): the conversations' fields as pointers into the program's
  own (a driver writes only its state, the session and where it resumes), the events' outlet, the agents to start and
  their environment, the MCP servers, skills and roles the program offers them, a few settings, the loop. The
  program's types are opaque (`ya_conv`, `ya_item`, `ya_agent`); ycode gives its structs these tags. Helpers with
  them: `ya_jstr`, `ya_jwrite`, `ya_jcount`, `ya_cmd_add`, `ya_effort_name`, `ya_files_*`, `ya_claude_tool_kind`,
  `ya_claude_tool_title` (ycode's `yc_*` before, `tools/renames/yagent-drivers.map` there). The program's name in
  what goes to an agent (its client info, its MCP server's name, the variables' prefix) is ybase's `YB_APP`.
- The drivers' parsing is fuzzed by ycode's `fuzz_driver` (the whole core around them); YAgent's own fuzz target for
  them, on a stub host, is still to come.

## 0.1.0 (2026-12-20)

- Taken out of ycode (its `core/llm`, `core/agent/acp`, `jsonl`, `tooldetail`, `acp_meta`, `modelmeta`, `core/mcp/mcplib`,
  `client/toolrow`), every name `ya_` / `YA_` (ycode's `tools/renames/yagent.map` lists them).
- `ya_rpc_backlog`: the host's bytes waiting, in place of ycode's `yc_clients_backlog`.
- Words are ybase's `YB_T` ids (`docs/ids.md`).
