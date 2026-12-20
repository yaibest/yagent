# YAgent changes

0.x: a minor version may change the interface; every such change is listed here.

## 0.1.0 (2026-12-20)

- Taken out of ycode (its `core/llm`, `core/agent/acp`, `jsonl`, `tooldetail`, `acp_meta`, `modelmeta`, `core/mcp/mcplib`,
  `client/toolrow`), every name `ya_` / `YA_` (ycode's `tools/renames/yagent.map` lists them).
- `ya_rpc_backlog`: the host's bytes waiting, in place of ycode's `yc_clients_backlog`.
- Words are ybase's `YB_T` ids (`docs/ids.md`).
