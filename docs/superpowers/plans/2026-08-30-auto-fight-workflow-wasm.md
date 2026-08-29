# Auto-Fight Workflow WASM and Contract Publication Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 将同一 `AutoFightWorkflowCore` 与纯内存 Authoring 能力编译为可在浏览器 Web Worker 中调用的 WASM，并发布可校验、可复现、与 Native 结果一致的 JS loader、TypeScript DTO 和 contract manifest。

**Architecture:** 新的 `BAAS_auto_fight_workflow_wasm` target 直接链接 Core 与 Authoring 的 filesystem-free source set；C ABI 只有一个 request/response JSON dispatcher 和显式 free。代码生成器从 C++ DTO descriptor/contract manifest 生成 `.d.ts`，不维护手写前端语义类型。Native CLI test adapter 与 WASM 共用 invocation dispatcher，用 `result_digest` 做 parity。

**Tech Stack:** C++20, CMake, Emscripten 6.0.5 (pinned), WebAssembly, Node.js, Playwright browser tests, TypeScript declaration generation.

**Spec:** `docs/superpowers/specs/2026-08-30-auto-fight-workflow-mcp-design.md`

## Global Constraints

- 前置条件：Core 和 Authoring 计划全部通过；Native MCP 可以并行，但不是 WASM build 的代码依赖。
- WASM 不包含 filesystem draft/open/commit/recovery、network、device、battle、thread sleep 或 native logger。
- WASM public capabilities 只包括 shared read-only/in-memory surface 与 `apply_operations_to_memory`。
- WASM 与 Native 使用同一 parser、element definitions、validators、schema、operation executor、serializer、diagnostic/error codes。
- Emscripten 版本固定为 `6.0.5`，禁止 `latest`；工具链升级必须单独更新 lock、manifest 与全部基线。
- 所有调用有输入长度、complexity、work budget 和异常边界；浏览器通过 Worker watchdog 处理 hard timeout。
- official artifact 只由 clean commit 产生；dirty build 只能用于开发且身份包含 source digest。

---

## Task 1: 建立 filesystem-free WASM source boundary

**Files:**

- Modify: `CMakeLists.txt`
- Modify: `cmake/AutoFightWorkflow.cmake`
- Modify: `CMakePresets.json`
- Create: `apps/BAAS_auto_fight_workflow_wasm/CMakeLists.txt`
- Create: `apps/BAAS_auto_fight_workflow_wasm/wasm_smoke.cpp`
- Create: `cmake/emscripten-version.txt`
- Create: `tests/wasm/source_boundary_test.ps1`

- [ ] **Step 1: 写 forbidden symbol/source 失败测试**

脚本读取 target 的 generated compile commands/source list，拒绝出现 `FileCommitter`、`RecoveryStore`、`PathPolicy`、`httplib`、`BAAS*`、AutoFight runtime、ADB、OpenCV、spdlog 和 `std::filesystem`。

- [ ] **Step 2: 确认新 target 不存在**

```powershell
emcmake cmake -S . -B build/workflow-wasm -DBUILD_BAAS_AUTO_FIGHT_WASM=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build/workflow-wasm --target BAAS_auto_fight_workflow_wasm
```

- [ ] **Step 3: 固定 Emscripten 6.0.5**

`cmake/emscripten-version.txt` 只含 `6.0.5`。CI 使用：

```bash
./emsdk install 6.0.5
./emsdk activate 6.0.5
```

- [ ] **Step 4: 拆分 Authoring pure/native source lists**

`BAAS_WORKFLOW_AUTHORING_PURE_SOURCES` 包含 Operation、EditableWorkflow、DomainDiff、BatchExecutor、in-memory AuthoringService；Native source list 另加 DraftStore、RecoveryStore、PathPolicy、FileCommitter。WASM 只链接 pure list。

- [ ] **Step 5: 编译最小 target 并验证 imports**

```powershell
cmake --build build/workflow-wasm --target BAAS_auto_fight_workflow_wasm
pwsh -File tests/wasm/source_boundary_test.ps1 -BuildDirectory build/workflow-wasm
```

- [ ] **Step 6: 提交**

```powershell
git add CMakeLists.txt CMakePresets.json cmake/AutoFightWorkflow.cmake cmake/emscripten-version.txt apps/BAAS_auto_fight_workflow_wasm tests/wasm
git commit -m "build: add portable auto-fight workflow WASM target"
```

---

## Task 2: 定义单入口 C ABI 与 WASM capability dispatcher

**Files:**

- Create: `include/auto_fight/wasm/WasmDispatcher.h`
- Create: `src/auto_fight/wasm/WasmDispatcher.cpp`
- Create: `apps/BAAS_auto_fight_workflow_wasm/bindings.cpp`
- Create: `tests/wasm/dispatcher_test.cpp`
- Create: `tests/wasm/abi_test.mjs`

- [ ] **Step 1: 写 capability allowlist 与异常边界失败测试**

调用 shared capabilities 和 `apply_operations_to_memory` 应成功；调用 `commit_draft/open_workflow_draft` 必须返回 `CAPABILITY_UNAVAILABLE`。malformed JSON、8 MiB+1、unknown request 和 forced exception 都返回结构化 failed result。

- [ ] **Step 2: 定义 ABI**

```cpp
extern "C" {
  char* baas_afw_invoke(const char* request_utf8, std::size_t request_size);
  void baas_afw_free(char* response);
  std::uint32_t baas_afw_abi_version();
}
```

`baas_afw_invoke` 为 response 分配精确 buffer 并 NUL terminate；JS 必须调用 `baas_afw_free`。null pointer/size mismatch 返回失败 JSON，不 crash。

- [ ] **Step 3: 实现单 dispatcher**

request envelope 为 `{request_id, capability, build_identity, contract_identity, context, input}`。dispatcher 只查 capability table → decode shared DTO → Core/Authoring call → encode shared result。

- [ ] **Step 4: 配置 exports 和内存策略**

只导出 `_baas_afw_invoke`、`_baas_afw_free`、`_baas_afw_abi_version`、`_malloc`、`_free` 和 loader 必需 runtime methods。设置明确 initial/max memory，禁止无界 growth；异常在边界捕获。

- [ ] **Step 5: 运行 native dispatcher 与 Node ABI tests**

```powershell
ctest --preset workflow-core-debug -R wasm_dispatcher --output-on-failure
cmake --build build/workflow-wasm --target BAAS_auto_fight_workflow_wasm
node --test tests/wasm/abi_test.mjs
```

- [ ] **Step 6: 提交**

```powershell
git add include/auto_fight/wasm src/auto_fight/wasm apps/BAAS_auto_fight_workflow_wasm tests/wasm cmake/AutoFightWorkflow.cmake
git commit -m "feat: expose workflow core through a bounded WASM ABI"
```

---

## Task 3: 生成 JS loader 与 TypeScript DTO，不手写第二套契约

**Files:**

- Create: `tools/auto_fight_workflow/export_contract.cpp`
- Create: `tools/auto_fight_workflow/generate_types.mjs`
- Create: `packages/auto-fight-workflow-wasm/src/index.ts`
- Generate: `packages/auto-fight-workflow-wasm/generated/contract.json`
- Generate: `packages/auto-fight-workflow-wasm/generated/types.d.ts`
- Create: `packages/auto-fight-workflow-wasm/package.json`
- Create: `tests/wasm/generated_contract_test.mjs`

- [ ] **Step 1: 写 stale generated output 失败测试**

测试在临时目录重新运行 exporter/generator，并 byte-compare tracked `contract.json/types.d.ts`。修改一个 C++ operation/diagnostic DTO 后，不重新生成必须失败。

- [ ] **Step 2: 实现 C++ contract exporter**

exporter 从 Core Registry、Operation variant、Result/Diagnostic descriptors 输出 machine-readable contract：capabilities、request/response DTO、operation discriminators、enum、ID decimal-string format、schema dialect、ABI version。它不输出语义 validator 规则的 TypeScript 实现。

- [ ] **Step 3: 实现 deterministic `.d.ts` generator**

generator 只做 descriptor → type declaration；union 顺序、field 顺序、注释和换行固定。所有 `ElementId/Revision` 映射 branded decimal strings。

```ts
export type ElementId = string & { readonly __brand: "ElementIdDecimal" };
export type Operation = OperationByKind[keyof OperationByKind];
```

- [ ] **Step 4: 实现 loader**

loader 校验 ABI/manifest，UTF-8 encode request，调用 C ABI，复制并 parse response，最终 `free`。它只暴露 generated capability methods，不暴露 raw memory 或 filesystem methods。

- [ ] **Step 5: 运行并提交**

```powershell
cmake --build --preset workflow-core-release --target BAAS_auto_fight_workflow_contract_exporter
node tools/auto_fight_workflow/generate_types.mjs
node --test tests/wasm/generated_contract_test.mjs
git add tools/auto_fight_workflow packages/auto-fight-workflow-wasm tests/wasm cmake/AutoFightWorkflow.cmake
git commit -m "feat: generate workflow WASM loader and TypeScript contract"
```

---

## Task 4: contract manifest、clean/dirty identity 与可验证 artifact

**Files:**

- Create: `tools/auto_fight_workflow/build_manifest.ps1`
- Create: `packages/auto-fight-workflow-wasm/manifest.schema.json`
- Generate: `packages/auto-fight-workflow-wasm/dist/contract-manifest.json`
- Create: `tests/wasm/manifest_test.ps1`
- Modify: `cmake/version.h.in`

- [ ] **Step 1: 写 identity/checksum 失败测试**

manifest 必须包含：BAAS commit、dirty flag/source digest、Core ABI、contract identity、Emscripten version、schema dialect、catalog format version，以及 `.wasm/.js/.d.ts/contract.json` SHA-256。

- [ ] **Step 2: 实现 source digest**

digest 输入是 Core/Authoring pure source、public headers、CMake source list 与 generator；路径排序固定，使用文件内容而非 mtime。clean build 的 `contract_identity` 以 commit+ABI 为基；dirty build 增加 source digest。

- [ ] **Step 3: 拒绝 dirty official publish**

`build_manifest.ps1 -Official` 在 `git status --porcelain` 非空时失败；普通开发构建允许并明确标为 `official=false`。

- [ ] **Step 4: 校验 artifact 自洽**

测试重新 hash 文件、调用 WASM `get_build_info`，断言返回身份与 manifest 完全一致；任一不一致阻止发布。

- [ ] **Step 5: 运行并提交**

```powershell
pwsh -File tools/auto_fight_workflow/build_manifest.ps1 -BuildDirectory build/workflow-wasm -Output packages/auto-fight-workflow-wasm/dist/contract-manifest.json
pwsh -File tests/wasm/manifest_test.ps1 -Manifest packages/auto-fight-workflow-wasm/dist/contract-manifest.json
git add tools/auto_fight_workflow packages/auto-fight-workflow-wasm cmake/version.h.in tests/wasm
git commit -m "feat: publish verifiable workflow contract manifests"
```

---

## Task 5: Native/WASM 全结果 parity

**Files:**

- Create: `apps/BAAS_workflow_core_cli/CMakeLists.txt`
- Create: `apps/BAAS_workflow_core_cli/main.cpp`
- Create: `tools/auto_fight_workflow/run_parity.mjs`
- Create: `tests/wasm/parity_cases.json`
- Create: `tests/wasm/parity_test.mjs`

- [ ] **Step 1: 创建只用于测试的 Native JSON dispatcher CLI**

CLI 逐行读取与 WASM 完全相同 request envelope，调用同一 `WasmDispatcher`（名字后续可改为 `PortableDispatcher`），逐行输出 response；不访问文件系统。

- [ ] **Step 2: 建 parity case matrix**

覆盖所有 shared capability、全部 operation、真实轴、invalid axis、schema context、resource snapshot、limit/cycle/adversarial cases。每 case 固定 build identity 和 serialized catalog digest。

- [ ] **Step 3: 比较规范化完整结果**

只移除 `request_id` 和 timings；比较 outcome、identities、typed data、schema、diagnostics、domain diff、canonical JSON 和 `result_digest`。任何差异输出 JSON structural diff。

- [ ] **Step 4: 运行 parity**

```powershell
cmake --build --preset workflow-core-release --target BAAS_workflow_core_cli
cmake --build build/workflow-wasm --target BAAS_auto_fight_workflow_wasm
node --test tests/wasm/parity_test.mjs
```

- [ ] **Step 5: 提交**

```powershell
git add apps/BAAS_workflow_core_cli tools/auto_fight_workflow tests/wasm CMakeLists.txt
git commit -m "test: enforce native and WASM workflow parity"
```

---

## Task 6: browser Worker、终止、内存与 WASM 性能门禁

**Files:**

- Create: `tests/wasm/browser/worker.mjs`
- Create: `tests/wasm/browser/harness.html`
- Create: `tests/wasm/browser_test.mjs`
- Create: `benchmarks/auto_fight_workflow/wasm_benchmark.mjs`
- Create: `tools/auto_fight_workflow/compare_performance.mjs`

- [ ] **Step 1: 写 Worker watchdog browser tests**

normal request 返回；forced over-budget 返回 `RESOURCE_LIMIT`；测试专用 forced hang 被宿主 hard timeout 终止 worker，随后新 worker 能正常 validate。正式 build 不包含 forced hang capability。

- [ ] **Step 2: 写 memory growth tests**

循环 1,000 次 validate/schema/preview，确认每 response 都 free；WASM heap 在 warm-up 后的增长不超过固定已审阈值。超过 max memory 必须 fail，不让页面进程无界增长。

- [ ] **Step 3: 实现 browser/Node benchmark**

用同一 workloads 报 query/schema/validation/100-op preview 的 P50/P95/max、heap peak、artifact size。WASM P95 依次 ≤50/100/200/500ms，hard deadline ≤250/500/1000/1000ms。

- [ ] **Step 4: 实现 20% baseline comparison**

固定 runner/browser/CPU throttle 配置写入 report。绝对门限或相对已审 baseline 回归 >20% 都失败；提高阈值必须独立 contract commit。

- [ ] **Step 5: 运行并提交**

```powershell
node --test tests/wasm/browser_test.mjs
node benchmarks/auto_fight_workflow/wasm_benchmark.mjs --output build/workflow-wasm/wasm-benchmark.json
node tools/auto_fight_workflow/compare_performance.mjs --baseline benchmarks/auto_fight_workflow/baselines/wasm.json --actual build/workflow-wasm/wasm-benchmark.json
git add tests/wasm benchmarks/auto_fight_workflow tools/auto_fight_workflow
git commit -m "test: gate workflow WASM termination memory and latency"
```

---

## Task 7: 替换旧 checker CI 并发布完整 contract bundle

**Files:**

- Create: `.github/workflows/auto_fight_workflow_wasm.yaml`
- Create: `packages/auto-fight-workflow-wasm/README.md`
- Create: `tests/wasm/package_smoke_test.mjs`

- [ ] **Step 1: 创建 pinned clean WASM build**

新 workflow checkout BAAS commit，安装 Emscripten 6.0.5，构建 Release，运行 Native/WASM tests、Node/browser parity、performance 和 package smoke。

- [ ] **Step 2: 组装单一 bundle**

artifact 必须同时包含 `.wasm`、`.js`、`types.d.ts`、`contract.json`、`contract-manifest.json`、checksums、parity report 和 performance report；禁止单独发布未配套版本的文件。

- [ ] **Step 3: 写消费说明**

README 说明 Web Worker 使用、manifest/checksum/contract identity 校验、resource catalog snapshot、hard timeout 重建、错误展示；明确 WASM 不支持 filesystem commit。

- [ ] **Step 4: package smoke test**

从打包后的目录而非源码 import loader，运行 `get_build_info`、validate real workflow、get operation schema、preview/apply in memory，并检查所有 identity。

- [ ] **Step 5: 提交**

```powershell
git add .github/workflows packages/auto-fight-workflow-wasm tests/wasm
git commit -m "ci: publish the auto-fight workflow WASM contract bundle"
```

---

## Plan Review Checklist

- [ ] `cmake/emscripten-version.txt` 与 CI/manifest 都是 `6.0.5`，不存在 `latest`。
- [ ] WASM link/source boundary 无 filesystem/network/device/battle/logging 依赖。
- [ ] C ABI allocation/free、malformed input、异常和 size limit tests 全绿。
- [ ] `.d.ts` 来自 C++ descriptor，stale-generation test 能捕获漂移。
- [ ] manifest 可重算所有 checksum，clean/dirty identity 行为正确。
- [ ] Native/WASM 在相同 context 下除 request/timing 外完整一致。
- [ ] Worker watchdog、memory soak、hard limit 和性能门禁通过。
- [ ] 发布 bundle 原子包含代码、类型、manifest、checksum、parity/perf 报告，可供 WebUI 精确 pin。
