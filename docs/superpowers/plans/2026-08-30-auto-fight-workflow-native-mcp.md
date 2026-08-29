# Auto-Fight Workflow Native MCP Adapter Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 在 BAAS 可执行文件中增加独占 `--mcp` 模式，以同一套 service/result 通过 stdio 和 loopback Streamable HTTP 暴露确定性的轴查询、schema、校验、类型化编辑、草稿与提交能力。

**Architecture:** `BAAS_auto_fight_mcp` 依赖 Core 和 Authoring，仅包含 MCP DTO、capability catalog、dispatcher 和 transport adapters。进程入口先解析 CLI；`--mcp` 分支不会构造 `BAAS`、设备、截图或战斗模块。目标协议只实现 MCP `2026-07-28`，以显式 `draft_id/revision/context_identity` 适配其无服务端 session 的模型。

**Tech Stack:** C++20, nlohmann_json, cpp-httplib, MCP 2026-07-28, CTest, official MCP conformance suite pinned to an exact reviewed release.

**Spec:** `docs/superpowers/specs/2026-08-30-auto-fight-workflow-mcp-design.md`

## Global Constraints

- 前置条件：Core 与 Authoring 两份计划全部完成并通过退出门禁。
- MCP adapter 不包含 workflow if/else 规则，不构造 schema，不解释诊断，不生成修复或迁移。
- 目标版本仅 `2026-07-28`。不实现旧版 `initialize/initialized` 或 MCP session ID；版本不匹配明确拒绝。
- `server/discover` 是 mandatory discovery；只声明当前 build 真正可用的 methods/tools/resources。
- stdio 的 stdout 仅输出协议帧，日志必须到 stderr/独立 sink。
- HTTP 只允许 loopback、header bearer token、Origin allowlist、大小/并发/deadline 限制；禁止 query token、命令行明文 token 和 `0.0.0.0`。
- stdio 与 HTTP 共用 `McpDispatcher`，对相同业务请求产生相同 `result_digest`。
- 不引入非官方 C++ SDK 作为协议权威；使用最小 in-house adapter，并用固定版本官方 conformance suite 验证。

---

## Task 1: 提前分流 `BAAS --mcp`，保证不初始化运行时

**Files:**

- Modify: `CMakeLists.txt`
- Modify: `apps/BAAS/CMakeLists.txt`
- Modify: `apps/BAAS/main.cpp`
- Create: `apps/BAAS/include/cli/BAASCommandLine.h`
- Create: `apps/BAAS/src/cli/BAASCommandLine.cpp`
- Create: `tests/mcp/command_line_test.cpp`
- Create: `tests/mcp/mcp_startup_test.cpp`

- [ ] **Step 1: 写 CLI mutual-exclusion 失败测试**

```cpp
REQUIRE(parse_cli({"BAAS", "--mcp", "--transport=stdio"}).mode == Mode::Mcp);
REQUIRE(has_error(parse_cli({"BAAS", "--mcp", "--transport=http", "--transport=stdio"}),
                  "CLI_TRANSPORT_CONFLICT"));
REQUIRE(has_error(parse_cli({"BAAS", "--mcp"}), "CLI_TRANSPORT_REQUIRED"));
REQUIRE(has_error(parse_cli({"BAAS", "--mcp", "--transport=http"}),
                  "CLI_HTTP_AUTH_TOKEN_FILE_REQUIRED"));
```

- [ ] **Step 2: 写 no-runtime-init startup probe**

在 test build 注入 `RuntimeInitProbe`；向 MCP 进程发送一个 `ping` 后退出，断言 device、resource-heavy battle、AutoFight constructors 的计数均为 0。

- [ ] **Step 3: 确认失败**

```powershell
cmake --build --preset workflow-core-debug --target BAAS_mcp_startup_test
ctest --preset workflow-core-debug -R "mcp_(command_line|startup)" --output-on-failure
```

- [ ] **Step 4: 实现入口早分支**

```cpp
int main(int argc, char** argv) {
    auto options = baas::cli::parse(argc, argv);
    if (options.mode == Mode::Mcp) return baas::mcp::run(options.mcp);
    return baas::app::run(options.app);
}
```

解析发生在任何 `BAAS`、ADB、资源下载、截图或 AutoFight 初始化之前。

- [ ] **Step 5: 运行并提交**

```powershell
ctest --preset workflow-core-debug -R "mcp_(command_line|startup)" --output-on-failure
git add CMakeLists.txt apps/BAAS/CMakeLists.txt apps/BAAS/main.cpp apps/BAAS/include/cli apps/BAAS/src/cli tests/mcp
git commit -m "feat: add exclusive BAAS MCP process mode"
```

---

## Task 2: MCP 2026-07-28 envelope、discover 与单一 dispatcher

**Files:**

- Create: `include/mcp/McpProtocol.h`
- Create: `include/mcp/McpDispatcher.h`
- Create: `include/mcp/MethodCatalog.h`
- Create: `src/mcp/McpProtocol.cpp`
- Create: `src/mcp/McpDispatcher.cpp`
- Create: `src/mcp/MethodCatalog.cpp`
- Create: `tests/mcp/protocol_test.cpp`
- Create: `tests/mcp/discover_test.cpp`

- [ ] **Step 1: 写 version/method/name metadata 失败测试**

覆盖 missing/unsupported protocol version、malformed JSON-RPC、unknown method、duplicate request ID、notification 无 response。异常一律转换成稳定 MCP error，不越过 dispatcher。

- [ ] **Step 2: 写 `server/discover` 精确快照**

快照只包含 `ping`、`server/discover`、`tools/list`、`tools/call`、`resources/list`、`resources/read`、`resources/templates/list`；不声明 prompts、sampling、tasks、roots 或 logging controls。

- [ ] **Step 3: 实现协议 envelope 与错误映射**

```cpp
struct McpRequest {
    std::string protocol_version;
    nlohmann::json id;
    std::string method;
    nlohmann::json params;
    RequestMeta meta;
};

McpResponse McpDispatcher::dispatch(const McpRequest&, RequestContext&);
```

`RequestContext` 持有 deadline、cancellation、authorization facts 和 Core request budget，不持有隐藏 session state。

- [ ] **Step 4: 实现 discover from catalog**

`server/discover` 与 `tools/list/resources/list` 从同一个静态 `MethodCatalog` 生成；catalog entry 绑定 handler、input schema factory、output schema、required capability 和 filesystem requirement。

- [ ] **Step 5: 运行并提交**

```powershell
ctest --preset workflow-core-debug -R "mcp_(protocol|discover)" --output-on-failure
git add include/mcp src/mcp tests/mcp cmake/AutoFightWorkflow.cmake
git commit -m "feat: dispatch MCP 2026-07-28 requests"
```

---

## Task 3: 映射只读 Core tools 和资源

**Files:**

- Create: `include/mcp/ToolCatalog.h`
- Create: `include/mcp/DtoCodec.h`
- Create: `src/mcp/ToolCatalog.cpp`
- Create: `src/mcp/DtoCodec.cpp`
- Create: `src/mcp/CoreToolHandlers.cpp`
- Create: `tests/mcp/core_tools_test.cpp`
- Create: `tests/mcp/resource_catalog_test.cpp`

- [ ] **Step 1: 为每个共享只读 capability 写 tool contract test**

覆盖：`get_build_info`、`get_capabilities`、`inspect_workflow`、`get_workflow_outline`、`get_element`、`get_operation_schema`、`query_resource_catalog`、`describe_type`、`describe_rule`、`validate_workflow`、`find_references`、`get_dependency_graph`、`compare_workflows`、`analyze_contract_compatibility`、`preview_operations`、`serialize_canonical`。

- [ ] **Step 2: 写禁止智能输出字段测试**

递归扫描 tool result/schema，以下 key 必须不存在：`fix_id`、`suggested_patch`、`auto_fix`、`migration_command`、`recommended_strategy`。

- [ ] **Step 3: 实现统一 DTO codec**

Core `Result<T>` 映射为 `outcome/build_identity/contract_identity/context_identity/diagnostics/data`。大于 JS safe integer 的 ID 输出十进制字符串；diagnostic/code 排序不变。

- [ ] **Step 4: 实现资源分页**

`query_resource_catalog` 使用 opaque cursor，page size 默认/最大 200；返回 catalog digest。contextual schema 对大型 catalog 返回 resource URI/template，而非内嵌全部 enum。

- [ ] **Step 5: 断言 MCP handler 不含业务分支**

handler 只 decode → service call → encode。用 code review/静态检查阻止对 `type/op/state` 的本地 switch；所有具体类型判断只在 Core Registry/Authoring codec。

- [ ] **Step 6: 运行并提交**

```powershell
ctest --preset workflow-core-debug -R "mcp_(core_tools|resource_catalog)" --output-on-failure
git add include/mcp src/mcp tests/mcp
git commit -m "feat: expose authoritative workflow core through MCP"
```

---

## Task 4: 映射 Native draft/file tools

**Files:**

- Create: `src/mcp/AuthoringToolHandlers.cpp`
- Create: `src/mcp/AxisRootResources.cpp`
- Create: `tests/mcp/authoring_tools_test.cpp`
- Create: `tests/mcp/file_tools_test.cpp`

- [ ] **Step 1: 为 native-only capability 写完整 contract tests**

覆盖：`list_axis_roots`、`list_workflows`、`get_workflow_file_status`、`create_workflow_draft`、`open_workflow_draft`、`list_drafts`、`get_draft_status`、`list_recoverable_drafts`、`recover_draft`、`abort_draft`、`apply_operations`、`commit_draft`。

- [ ] **Step 2: 写没有 axis root 时的 capability test**

进程未给 `--axis-root` 时，filesystem tools 不出现在 `tools/list`；直接调用返回 method/tool unavailable，而不是访问 cwd。

- [ ] **Step 3: 写显式 identity binding tests**

每个 draft mutation 必须携带 `draft_id`、`expected_revision`、`build_identity`、`contract_identity`、`catalog_digest`、`schema_id`；commit 额外携带 source/root/path/hash。缺少任一必填值在 handler decode 阶段拒绝。

- [ ] **Step 4: 实现薄 handlers**

文件枚举通过 `PathPolicy`，草稿/恢复/提交只调用 `DraftStore/AuthoringService/RecoveryStore/FileCommitter`。MCP 层不做 merge、rebase、auto-repair 或迁移。

- [ ] **Step 5: 运行并提交**

```powershell
ctest --preset workflow-core-debug -R "mcp_(authoring_tools|file_tools)" --output-on-failure
git add src/mcp tests/mcp
git commit -m "feat: expose typed workflow drafts through MCP"
```

---

## Task 5: stdio transport 与 stdout 隔离

**Files:**

- Create: `include/mcp/Transport.h`
- Create: `src/mcp/StdioTransport.cpp`
- Create: `tests/mcp/stdio_transport_test.cpp`
- Create: `tests/mcp/stdio_e2e_test.cpp`
- Modify: `apps/BAAS/CMakeLists.txt`

- [ ] **Step 1: 写 framing/malformed/EOF E2E 失败测试**

启动 `BAAS_APP --mcp --transport=stdio --axis-root=<fixture-root>`，经 stdin 发送独立 MCP 消息，读取 stdout，验证多请求、notification、malformed message、EOF clean shutdown。

- [ ] **Step 2: 写 stdout contamination test**

捕获 stdout/stderr：stdout 每个 frame 都必须可由 MCP parser 解码；startup、diagnostic logging 和异常文本只出现在 stderr。

- [ ] **Step 3: 实现同步读取 + bounded worker dispatch**

stdio reader 限制单 message 8 MiB；dispatcher worker 数固定并可配置，默认 1 以保持草稿操作可预测。write path 使用单 writer mutex，响应按完成顺序输出并靠 request ID 匹配。

- [ ] **Step 4: 处理 cancellation/deadline/exit**

EOF 停止接收、取消未开始请求、给 active request 有界退出窗口；不得无限 join。内部错误写 stderr 并返回 MCP error frame。

- [ ] **Step 5: 运行并提交**

```powershell
cmake --build --preset conan-windows-msvc-release-baas --target BAAS_APP
ctest --preset workflow-core-debug -R "mcp_stdio" --output-on-failure
git add include/mcp src/mcp tests/mcp apps/BAAS/CMakeLists.txt
git commit -m "feat: serve workflow MCP over clean stdio"
```

---

## Task 6: loopback Streamable HTTP transport 与浏览器安全

**Files:**

- Create: `src/mcp/HttpTransport.cpp`
- Create: `include/mcp/HttpSecurityPolicy.h`
- Create: `src/mcp/HttpSecurityPolicy.cpp`
- Create: `tests/mcp/http_transport_test.cpp`
- Create: `tests/mcp/http_security_test.cpp`

- [ ] **Step 1: 写 bind/header/token/origin 失败测试**

覆盖拒绝 `0.0.0.0`、非 loopback 地址、missing/wrong bearer、query token、浏览器请求缺少或使用未允许 Origin、缺/错 `MCP-Protocol-Version`、`Mcp-Method`、`Mcp-Name`，以及 header/body method/name 不匹配。

- [ ] **Step 2: 写大小、并发、deadline 与断连测试**

8 MiB+1 返回 resource limit；超过 connection/concurrency cap 立即拒绝；客户端断连触发 cancellation；hard deadline 后不得继续发布 draft revision。

- [ ] **Step 3: 实现 `/mcp` POST endpoint**

cpp-httplib server 只 bind `127.0.0.1`，可选另启 `::1`。token 通过权限受限的 `--http-auth-token-file` 或进程启动器的继承句柄注入，禁止出现在命令行明文和 URL；请求只接受 `Authorization: Bearer ...`。CORS 仅回显明确 allowlist 中的 Origin。

- [ ] **Step 4: 共用 dispatcher/result**

HTTP adapter 将 headers/body 转为和 stdio 相同的 `McpRequest/RequestContext`；可选 stream response 只改变 framing，不改变业务 DTO 或 digest。

- [ ] **Step 5: 运行并提交**

```powershell
ctest --preset workflow-core-debug -R "mcp_http" --output-on-failure
git add include/mcp src/mcp tests/mcp
git commit -m "feat: serve workflow MCP on secured loopback HTTP"
```

---

## Task 7: 官方 conformance 与 stdio/HTTP 业务一致性

**Files:**

- Create: `tools/mcp/run_conformance.ps1`
- Create: `tests/mcp/transport_parity_test.cpp`
- Create: `tests/mcp/conformance_expected.json`
- Modify: `.github/workflows/auto_fight_workflow_core.yaml`

- [ ] **Step 1: 固定 conformance 版本**

脚本固定 `@modelcontextprotocol/conformance@0.2.0-alpha.10` 和 `--spec-version 2026-07-28`；若升级必须独立提交 expected/baseline 变化，禁止 `latest`。

- [ ] **Step 2: 先运行 server conformance 并记录真实失败**

```powershell
pwsh -File tools/mcp/run_conformance.ps1 -ServerCommand "build/workflow-core-release/bin/BAAS_APP --mcp --transport=stdio"
```

不要豁免协议 required case；conformance 工具本身的已知 open issue 才能记录为带 issue URL 的 pinned expected failure。

- [ ] **Step 3: 实现 transport parity suite**

同一临时 axis root 启动 stdio/HTTP，各调用只读、preview、apply、conflict 和 commit fixtures；剔除 request ID/timing/transport metadata 后比较完整 JSON 和 `result_digest`。

- [ ] **Step 4: CI 运行 conformance + parity**

固定 clean Release build；保存 conformance report 和 parity diff artifact。任意非预期失败或业务差异阻止合并。

- [ ] **Step 5: 提交**

```powershell
git add tools/mcp tests/mcp .github/workflows/auto_fight_workflow_core.yaml
git commit -m "test: enforce MCP conformance and transport parity"
```

---

## Task 8: MCP 压测、外部 watchdog 与无死循环门禁

**Files:**

- Create: `benchmarks/auto_fight_workflow/mcp_benchmark.cpp`
- Create: `tools/mcp/watchdog.ps1`
- Create: `tests/mcp/deadline_test.cpp`
- Create: `tests/mcp/concurrency_test.cpp`
- Create: `tests/mcp/memory_growth_test.cpp`
- Modify: `.github/workflows/auto_fight_workflow_core.yaml`

- [ ] **Step 1: 写 request-class latency workloads**

query/type/resource、schema、validation、100-op preview、commit 各用真实 catalog 与 largest/scaled/adversarial fixtures；stdio 和 HTTP 分开报告 transport overhead。

- [ ] **Step 2: 写外部 watchdog**

watchdog 为单请求设置 hard deadline，超时先保存 stderr、request metadata 和 dump，再终止子进程；测试失败，不重试掩盖。不得在服务内部使用无界 sleep/retry。

- [ ] **Step 3: 写并发与内存增长 soak**

至少覆盖 1,000 连续只读请求、100 次 preview rejection、并行不同 draft、同 draft revision race、HTTP disconnect。steady-state RSS 增长超过已审上限失败。

- [ ] **Step 4: 配置绝对和相对性能门禁**

Native P95：query ≤25ms、schema ≤50ms、validation ≤100ms、100-op preview ≤250ms、commit ≤500ms；hard deadline 依次 250ms/500ms/1s/1s/2s；固定 runner 相对回归 >20% 失败。

- [ ] **Step 5: 运行全套**

```powershell
cmake --preset workflow-core-release
cmake --build --preset workflow-core-release --target BAAS_APP BAAS_auto_fight_workflow_benchmark
ctest --preset workflow-core-release -R mcp_ --output-on-failure
pwsh -File tools/mcp/watchdog.ps1 -Suite all -Server build/workflow-core-release/bin/BAAS_APP
```

- [ ] **Step 6: 提交**

```powershell
git add benchmarks/auto_fight_workflow tools/mcp tests/mcp .github/workflows/auto_fight_workflow_core.yaml
git commit -m "test: gate workflow MCP termination and latency"
```

---

## Plan Review Checklist

- [ ] `server/discover` 与实际 handler/capabilities 自动一致。
- [ ] 不存在 `initialize/initialized`、server session ID 或隐藏 current draft。
- [ ] stdio stdout contamination test、HTTP loopback/auth/Origin/path tests 全绿。
- [ ] 所有业务 handler 仅 decode/service/encode，无 action/condition/state 规则复制。
- [ ] 无 axis root 时不发现 filesystem tools；所有 mutation 显式绑定 identity/revision。
- [ ] 官方 conformance 固定版本，不使用 `latest`，所有 expected failure 有上游 issue 依据。
- [ ] stdio/HTTP 业务结果摘要一致。
- [ ] timeout、disconnect、concurrency 和 memory soak 不产生半发布 revision、deadlock 或无界增长。
- [ ] 绝对 P95/hard deadline 和 20% 回归门禁全部通过。
