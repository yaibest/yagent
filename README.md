# YAgent

The agent core of ycode: plain C99, no UI library, Apache-2.0. Built on [ybase](https://github.com/yaibest/ybase).

| Target | What |
|---|---|
| `yagent_present` | `present/toolrow.h`: what a client shows of a tool call (its verb, its object, its counts). Pure: a phone builds only this |
| `yagent` | `llm/`: OpenAI Chat Completions and Anthropic Messages, streamed (SSE) or whole, tool calls, usage, the providers' quirks. `rpc/`: JSON-RPC over a child process's stdio (ACP and the others), JSON lines. `mcp/`: the MCP servers' library (parse, write, the CLIs' own files). `tool/`: a tool call's detail (diffs, files, hits) and ACP's `_meta` by meaning. `model/`: the models' metadata (context, efforts, tiers). `drv/`: the agent drivers (ACP, Claude Code, Codex, pi) behind `ya_driver`, all they need of the program in `ya_host`. `run/`: an agent of its own on a model asked directly, the tool calling loop with approval |

Names are `ya_` / `YA_`; includes are `"llm/llm.h"`, `"rpc/acp.h"` …. Words for people are ids (`YB_T("core-llm-auth")`)
the program's client translates; the ids are listed in `docs/ids.md`.

The host gives the drivers `ya_host` (`ya_set_host`, `drv/driver.h`) and sets `ya_rpc_backlog` (B7: an agent's output is not read while the host has 32 MB waiting to go on).

## Alone

```
tools/fetch-deps.sh            # deps.lock: ybase at a commit, and ybase's own (ycode's third_party/)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DYAGENT_ASAN=ON && cmake --build build -j8 && build/yagent_unit
tools/check.sh                 # build, unit tests, rules, fuzz seeds, Windows and Linux sources
```

`YAGENT_YBASE_FROM=<a ybase checkout>` and `YBASE_DEPS_FROM=<a ycode checkout>` use local checkouts instead of cloning.
