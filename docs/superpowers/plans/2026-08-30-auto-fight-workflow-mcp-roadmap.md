# Auto-Fight Workflow MCP Delivery Roadmap

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 按依赖顺序交付由 BAAS_Cpp 源码唯一裁决的自动战斗轴 Core、类型化编辑、Native MCP、WASM 产物与 WebUI 校验接入。

**Architecture:** `AutoFightWorkflowCore` 是唯一语义核心；`AutoFightAuthoring` 在 Core 之上维护始终有效的草稿和类型化操作；BAAS 的 `--mcp` 模式与 WASM 只做适配。WebUI 固定使用同一 BAAS_Cpp 提交生成的 WASM 与 DTO。GO_BAAS 不参与此 MCP 的实现和语义裁决。

**Tech Stack:** C++20, CMake 3.22+, nlohmann_json, cpp-httplib, Google Benchmark, CTest, Emscripten/WASM, MCP 2026-07-28, TypeScript 5, React 19, Next.js 16, Zustand, Web Worker, Vitest.

**Spec:** `docs/superpowers/specs/2026-08-30-auto-fight-workflow-mcp-design.md`

## Global Constraints

- `BAAS_Cpp` 当前 parser、构造器和运行时使用路径是最终事实来源；文档、旧 checker、WebUI schema 都不是权威。
- action、condition、state 各自拥有字段定义、单次 validate-and-parse、序列化与诊断规则；workflow 层只拥有跨元素与图规则。
- 不在 MCP、WASM 或 TypeScript 中复制第二套语义 validator。
- 所有修改只能通过 action/condition/state/transition 领域操作完成；禁止 JSON Patch、JSON Pointer、任意路径和文本替换。
- MCP 不解释素材、不制定策略、不自动修复、不猜测迁移；AI 读取 schema/诊断后提交明确操作。
- Native 与 WASM 必须使用同一 C++ 源、DTO、错误码和稳定排序，并以结果摘要做一致性门禁。
- 每个计划在自己的隔离 worktree 执行；不得覆盖当前仓库中的用户改动。
- 每个里程碑必须先提交测试和契约，再迁移调用方；旧路径只有在新路径通过真实轴、差异与性能测试后才移除。

## Plan Map

| 顺序 | 计划 | 所属仓库 | 前置依赖 | 完成产物 |
| --- | --- | --- | --- | --- |
| 1 | [Authoritative Core and Validation](2026-08-30-auto-fight-workflow-core.md) | BAAS_Cpp | 无 | portable Core、权威 validate-and-parse、schema、运行时接入 |
| 2 | [Typed Authoring and Drafts](2026-08-30-auto-fight-workflow-authoring.md) | BAAS_Cpp | 1 | 领域操作、原子批次、草稿、恢复、提交 |
| 3 | [Native MCP Adapter](2026-08-30-auto-fight-workflow-native-mcp.md) | BAAS_Cpp | 1、2 | `BAAS --mcp` stdio/HTTP、MCP 合规和安全门禁 |
| 4 | [WASM and Contract Publication](2026-08-30-auto-fight-workflow-wasm.md) | BAAS_Cpp | 1、2 | WASM、loader、DTO、manifest、parity/perf 报告 |
| 5 | [WebUI WASM Integration](../../../../baas-auto-fight-webui/docs/superpowers/plans/2026-08-30-auto-fight-workflow-wasm-integration.md) | baas-auto-fight-webui | 4 | Worker client、导入校验、领域操作 store、旧 validator 移除 |

WebUI 计划的仓库内路径为：

`D:\github\baas-auto-fight-webui\docs\superpowers\plans\2026-08-30-auto-fight-workflow-wasm-integration.md`

## Milestone Gates

### M0 — 可复现的当前语义基线

- [ ] 固定 BAAS_Cpp 基线提交和 dirty/source digest 生成方式。
- [ ] 枚举全部 action/condition/state parser 与运行时使用点，并生成审计表。
- [ ] 将当前 3 个仓库内真实轴和定向错误样本纳入 characterization tests；以后新增的真实轴由 manifest 完整性测试自动纳入。
- [ ] 明确记录但不暗中修复当前差异：注册但不可构造的 condition，以及 `action_fail_transition` 检查后未赋值。

退出条件：新测试能区分“当前可执行行为”和“仅出现在注册表/文档中的声称行为”。

### M1 — 一个权威 Core

- [ ] native Core 可独立构建，无设备、网络、活跃战斗与任意文件访问依赖。
- [ ] 每个可执行类型返回 typed config 与结构化诊断，不向边界抛异常。
- [ ] BAAS runtime 消费 typed config，不再重新解析轴 JSON。
- [ ] ContextSchemaService 从同一元素定义生成 Draft 2020-12 schema。
- [ ] 真实轴 round-trip、unknown-field preservation、schema/parser consistency 全部通过。

退出条件：旧 checker 和 runtime 不再拥有重复语义解析；Core 的 native test/perf/fuzz smoke 全绿。

### M2 — 安全的类型化编辑

- [ ] 全部已批准领域操作以 `std::variant` DTO 实现。
- [ ] stable handle、`client_ref`、`expected_revision` 和上下文身份冲突均有测试。
- [ ] preview/apply 共用同一候选构建及完整验证路径。
- [ ] 草稿始终有效，非法候选不发布；invalid source 只能先 inspection。
- [ ] recovery、source conflict、canonical commit 和故障注入全部通过。

退出条件：任一持久化变更都可还原为显式操作日志，且不能绕过 Core validator。

### M3 — Native MCP

- [ ] `BAAS --mcp --transport=stdio` 启动时不初始化 device/battle。
- [ ] `BAAS --mcp --transport=http` 只监听 loopback，并执行 token、Origin、大小、并发和 deadline 限制。
- [ ] stdio/HTTP 使用同一 dispatcher 和结果 DTO。
- [ ] MCP 2026-07-28 的 `server/discover`、工具发现/调用和资源读取通过固定版本官方 conformance suite。
- [ ] stdout 仅协议帧；所有日志进入 stderr 或独立 sink。

退出条件：两个 transport 对同一请求的业务结果摘要一致，协议、安全和性能门禁通过。

### M4 — WASM 契约发布

- [ ] Emscripten 从 Core/Authoring 同源构建，无 filesystem commit API。
- [ ] 发布 `.wasm`、JS loader、`.d.ts`、manifest、checksums、parity/perf 报告。
- [ ] Node 与真实浏览器运行 parity、work-budget、memory-growth 和 worker watchdog 测试。
- [ ] clean commit 才能生成 official artifact；dirty 开发产物带 `commit+dirty+source_digest`。

退出条件：相同 input/build/catalog 下 native 与 WASM 的 schema、诊断、diff、canonical JSON 和 `result_digest` 一致。

### M5 — WebUI 只消费权威能力

- [ ] WebUI 固定 manifest 中的精确 `contract_identity` 和 checksum。
- [ ] WASM 在 Web Worker 内运行；超时由宿主终止并重建 worker。
- [ ] 导入页面显示 Core 诊断，invalid source 不进入可编辑 store。
- [ ] store 只暴露领域操作，不再暴露任意 path setter/deleter。
- [ ] 删除手写 schema 和语义 validator；AJV 若保留，只用于渲染服务器返回的 contextual schema，不裁决提交。

退出条件：WebUI 不能在不经过 WASM preview/apply 的情况下修改轴语义，契约不匹配时阻止提交。

## Cross-Plan Integration Order

```text
characterization fixtures
        |
        v
Core typed parse + diagnostics + schema
        |
        +--------------------+
        |                    |
        v                    v
Authoring operations     runtime adapter
        |
        +--------------------+
        |                    |
        v                    v
Native MCP             WASM publication
                             |
                             v
                       WebUI integration
```

## Repository Commit Policy

每个计划中的提交标题是建议的最小边界。执行者必须在提交前运行该任务列出的测试；不得把当前仓库中无关的 dirty 文件加入提交。

- BAAS_Cpp 只提交 Core、Authoring、MCP、WASM、测试、构建文件和该仓库的技术文档。
- WebUI 只提交 artifact pin、worker/client、UI/store 迁移和前端测试。
- `blue_archive_auto_script` 的用户文档修订应在 M1/M4 后单独计划，依据已通过测试的 C++ 行为。
- GO_BAAS 只有未来需要启动/代理 MCP 时才建立独立集成计划；当前交付不改 GO_BAAS。

## Final Release Checklist

- [ ] 所有五份计划的复核清单完成。
- [ ] Native Release、WASM Release、sanitizer、fuzz smoke、parity、stdio/HTTP E2E 全绿。
- [ ] 固定 runner 上的 P95、hard deadline 与相对回归门禁全绿。
- [ ] 8 MiB/10,000 elements/50,000 edges/1,000 operations/1,000 diagnostics/128 depth 限制均有边界测试。
- [ ] 没有 `fix_id`、suggested patch、自动迁移或策略推荐出现在 MCP/WASM DTO。
- [ ] BAAS runtime、MCP、WASM 对同一轴使用同一个元素 validator 实现。
- [ ] WebUI 仓库中不存在仍参与提交判定的手写 workflow schema/semantic validator。
- [ ] 合同 manifest、变更日志、用户文档和真实样例已根据发布提交更新。
