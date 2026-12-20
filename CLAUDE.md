# YAgent

ycode 的 agent 核心（ycode 第 18 批，设计在 ycode 的 `docs/design/libs/libs.md` LB4）。这里只放规则。

## 规则

- **纯 C99，Apache-2.0**，只依赖 ybase（和它要的 libuv、yyjson）。不碰任何界面库（CUI、YKit），也不认识任何应用：不 include `proto/`、`core/`、`ui/`、`client/`；程序名一律取 ybase 的 `YB_APP`。`tools/check-deps.sh` 查。
- **名字 `ya_` / `YA_`**，include 写 `"llm/…"`、`"rpc/…"`、`"mcp/…"`、`"tool/…"`、`"model/…"`、`"present/…"`、`"drv/…"`、`"run/…"`。
- **`present/` 是纯的**（手机只编它）：不碰 `os/`、不读文件、不碰线程。
- **给人看的文字只给 id**（`YB_T`、`yb_t`），由程序的客户端翻译；新加的 id 写进 `docs/ids.md`，用它的程序要有对应的译文（ycode 的 `core.ftl`）。外部程序的原话照原样传。
- **驱动只报告事件、只通过宿主拿东西**（第二期 `ya_driver` / `ya_host`）：不碰线程、条目、数据库。解析外部协议要宽松（未知类型忽略），而且必须有 fuzz target。
- 宿主给的钩子（`ya_rpc_backlog`）在头文件里写明默认值和调用的线程。

## 约束（从 ycode 继承，评审逐条对照）

一切都有上限且写明到上限时怎么办；热路径不 malloc；不阻塞（耗时的走 ybase 的 `os/sched.h` 车道，子进程有截止时间和取消路径）；跨线程只传消息；文字截断用 `yb_snprintf` / `yb_utf8_cut`；借来的指针不跨过释放点；**所有解析外部输入的代码都有 fuzz target**（`tests/fuzz/`）。

## 构建与测试

- `tools/check.sh`：依赖、构建（ASan/UBSan）、单元测试、规则、fuzz 种子、Windows 和 Linux 的交叉语法检查。推送前跑。改到解析外部输入的代码后再跑 `tools/fuzz.sh 60`。
- 测试程序的 `YB_APP` 是 `yagent`（`tests/unit/app.c`）。
- 改它照 ycode 改 submodule 的流程：在应用的 `third_party/yagent` 里提交、推到 `main`，再提交应用的指针；接口变了写进 `CHANGELOG.md` 并升 `src/llm/yagent.h` 的版本。
