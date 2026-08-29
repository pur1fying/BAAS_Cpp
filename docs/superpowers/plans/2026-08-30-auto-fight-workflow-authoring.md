# Auto-Fight Workflow Typed Authoring and Drafts Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 在权威 Core 之上实现只能通过 action/condition/state/transition 领域操作修改、原子验证、始终保持有效的草稿服务，并提供恢复、冲突检测和安全文件提交。

**Architecture:** `BAAS_auto_fight_authoring` 依赖 `BAAS::AutoFightWorkflowCore`。Operation codec 将边界 JSON 解码成 closed `std::variant`；`AuthoringService` 对 immutable revision 的私有副本执行完整 batch，再调用 Core 全量验证并发布一个新 revision。Native-only `DraftStore/RecoveryStore/FileCommitter` 负责生命周期和受限文件系统。

**Tech Stack:** C++20, nlohmann_json, CMake/CTest, `std::filesystem`, platform-specific atomic replace helpers.

**Spec:** `docs/superpowers/specs/2026-08-30-auto-fight-workflow-mcp-design.md`

## Global Constraints

- 前置条件：Core 计划全部完成并通过 Native Release、corpus、schema consistency、fuzz smoke 与性能门禁。
- 公共 mutation DTO 不接受文本、JSON Pointer、JSON Patch、任意字段路径或任意 JSON merge。
- action/condition 的类型变化只允许 complete replace；部分 update 只能修改该 concrete type 明确拥有的字段。
- 每个操作引用 `ElementId`/`TransitionId`/`ActionStepId`，不引用 name、数组 index 或 JSON 路径；同 batch 新对象使用 `client_ref`。
- 成功 draft revision 必须完整有效。invalid source 只能创建 read-only inspection；修复时必须一次提交完整、最终有效的 repair batch。
- preview 与 apply 共用候选构建函数；apply 必须重新验证，不能信任 preview token。
- reference-safe rename 修改所有已知引用；referenced delete 返回准确引用点且不修改候选。
- recovery cache 位于配置的用户缓存目录，不在任何仓库中；文件访问只发生在 Native 层。

---

## Task 1: 建立 closed Operation DTO 与严格 codec

**Files:**

- Modify: `CMakeLists.txt`
- Modify: `cmake/AutoFightWorkflow.cmake`
- Create: `include/auto_fight/authoring/Operation.h`
- Create: `include/auto_fight/authoring/OperationCodec.h`
- Create: `src/auto_fight/authoring/OperationCodec.cpp`
- Create: `tests/auto_fight_authoring/operation_codec_test.cpp`

- [ ] **Step 1: 写未知 operation、任意 path 和 JS unsafe ID 的失败测试**

```cpp
REQUIRE(has_code(decode_operation(json{{"op", "replace_text"}}), "UNKNOWN_OPERATION"));
REQUIRE(has_code(decode_operation(json{{"op", "update_state"}, {"path", "/states/a"}}),
                 "UNKNOWN_OPERATION_FIELD"));
REQUIRE(decode_element_id("9007199254740993").value() == ElementId{9007199254740993ULL});
```

- [ ] **Step 2: 确认 target/测试缺失**

```powershell
cmake --build --preset workflow-core-debug --target BAAS_auto_fight_authoring_operation_codec_test
```

- [ ] **Step 3: 添加 authoring target**

```cmake
add_library(BAAS_auto_fight_authoring STATIC ${BAAS_WORKFLOW_AUTHORING_SOURCES})
target_link_libraries(BAAS_auto_fight_authoring PUBLIC BAAS::AutoFightWorkflowCore)
add_library(BAAS::AutoFightAuthoring ALIAS BAAS_auto_fight_authoring)
```

- [ ] **Step 4: 定义全部 operation variant**

```cpp
using Operation = std::variant<
    SetStartState,
    CreateAction, CloneAction, RenameAction, DeleteAction,
    InsertActionStep, ReplaceActionStep, UpdateActionStep, MoveActionStep, DeleteActionStep,
    CreateCondition, CloneCondition, RenameCondition, ReplaceCondition, UpdateCondition, DeleteCondition,
    AddConditionDependency, RemoveConditionDependency, MoveConditionDependency,
    CreateState, CloneState, RenameState, DeleteState,
    SetStateAction, ClearStateAction,
    SetDefaultTransition, ClearDefaultTransition,
    SetActionFailTransition, ClearActionFailTransition,
    InsertConditionTransition, UpdateConditionTransition,
    MoveConditionTransition, DeleteConditionTransition>;
```

每个 struct 首字段为 `operation_id`，创建类带 `client_ref`；ID 在 JSON boundary 一律是十进制字符串。

- [ ] **Step 5: 实现严格 discriminated codec**

codec 对每种 op 使用显式允许字段列表。`update_action_step` 和 `update_condition` 的 payload 先根据目标 concrete type 取得 contextual definition，再拒绝不属于该 type 的字段；不使用通用 `json.update()`。

- [ ] **Step 6: 运行并提交**

```powershell
cmake --build --preset workflow-core-debug
ctest --preset workflow-core-debug -R authoring_operation_codec --output-on-failure
git add CMakeLists.txt cmake/AutoFightWorkflow.cmake include/auto_fight/authoring src/auto_fight/authoring tests/auto_fight_authoring
git commit -m "feat: define closed workflow authoring operations"
```

---

## Task 2: stable handles、symbol index 与 domain diff

**Files:**

- Create: `include/auto_fight/authoring/EditableWorkflow.h`
- Create: `include/auto_fight/authoring/DomainDiff.h`
- Create: `src/auto_fight/authoring/EditableWorkflow.cpp`
- Create: `src/auto_fight/authoring/DomainDiff.cpp`
- Create: `tests/auto_fight_authoring/stable_handle_test.cpp`
- Create: `tests/auto_fight_authoring/domain_diff_test.cpp`

- [ ] **Step 1: 写 reorder/rename 后 handle 不变的失败测试**

```cpp
auto draft = EditableWorkflow::from_model(model);
const auto transition_id = draft.state("s1").transitions.at(1).id;
draft.move_transition(transition_id, 0);
draft.rename_state(draft.state("s1").id, "renamed");
REQUIRE(draft.transition(transition_id).condition == original_condition_id);
```

- [ ] **Step 2: 写语义 diff 失败测试**

```cpp
auto diff = domain_diff(before, after);
REQUIRE(diff.entries == std::vector{
    DiffEntry::renamed(ElementKind::State, state_id, "s1", "renamed"),
    DiffEntry::reference_changed(owner_id, "default_transition", old_id, state_id)});
```

- [ ] **Step 3: 实现单调、draft-scoped ID 分配**

从 parsed model 构建时按 canonical traversal 次序分配 `uint64_t`，删除后不复用。ID 不进入 axis JSON；recovery model 保存 ID 以维持同一 draft 的稳定性。

- [ ] **Step 4: 实现反向引用 index**

index 覆盖 start_state、state action、condition/default/action-fail transitions、condition and/or dependencies。每次候选操作后增量更新，发布前通过全量重建断言一致。

- [ ] **Step 5: 实现稳定 domain diff**

diff 以 element kind、element id、change kind、field 排序，表达 created/deleted/renamed/reordered/field_changed/reference_changed；不返回原始 JSON patch。

- [ ] **Step 6: 运行并提交**

```powershell
ctest --preset workflow-core-debug -R "authoring_(stable_handle|domain_diff)" --output-on-failure
git add include/auto_fight/authoring src/auto_fight/authoring tests/auto_fight_authoring cmake/AutoFightWorkflow.cmake
git commit -m "feat: add stable workflow handles and domain diffs"
```

---

## Task 3: action 与 condition 领域操作

**Files:**

- Create: `include/auto_fight/authoring/OperationExecutor.h`
- Create: `src/auto_fight/authoring/ActionOperations.cpp`
- Create: `src/auto_fight/authoring/ConditionOperations.cpp`
- Create: `tests/auto_fight_authoring/action_operations_test.cpp`
- Create: `tests/auto_fight_authoring/condition_operations_test.cpp`

- [ ] **Step 1: 为 action 操作写失败测试**

逐一覆盖 create/clone/rename/delete action 和 insert/replace/update/move/delete step。重点断言：rename 更新 state refs；referenced delete rejected；move 使用 step ID；replace 需要完整 typed config。

```cpp
auto rejected = execute(DeleteAction{.action_id = used_action}, draft, ctx);
REQUIRE(has_code(rejected, "REFERENCED_ELEMENT_DELETE"));
REQUIRE(rejected.data.references.front().owner_id == state_id);
```

- [ ] **Step 2: 为 condition 操作写失败测试**

逐一覆盖 create/clone/rename/replace/update/delete 与 add/remove/move dependency。断言 forward dependency 暂存在 batch linker 中，最终 undefined ref rejected；cycle 由 Core 全局 validator 判定。

- [ ] **Step 3: 实现 action 操作 executor**

每个 update 从 action concrete definition 取得 allowed fields，再构造全新 typed config；禁止对存量 `nlohmann::json` 原地 patch。clone 生成新 IDs，保留 value 和 extension fields，不复制旧 ID。

- [ ] **Step 4: 实现 condition 操作 executor**

rename 使用 reverse index 更新 transition 和 and/or 引用显示名。dependency order 在对应 `and`/`or` vector 内保持；remove 按 dependency ID，不按名称删除全部匹配。

- [ ] **Step 5: 运行完整操作矩阵**

```powershell
ctest --preset workflow-core-debug -R "authoring_(action|condition)_operations" --output-on-failure
```

- [ ] **Step 6: 提交**

```powershell
git add include/auto_fight/authoring src/auto_fight/authoring tests/auto_fight_authoring cmake/AutoFightWorkflow.cmake
git commit -m "feat: add typed action and condition operations"
```

---

## Task 4: state、transition 与 start-state 领域操作

**Files:**

- Create: `src/auto_fight/authoring/StateOperations.cpp`
- Create: `src/auto_fight/authoring/TransitionOperations.cpp`
- Create: `tests/auto_fight_authoring/state_operations_test.cpp`
- Create: `tests/auto_fight_authoring/transition_operations_test.cpp`

- [ ] **Step 1: 写 state 操作失败测试**

覆盖 create/clone/rename/delete、set/clear action、default、action-fail 与 set_start_state。删除 start state、被 transition 引用 state 或会令 workflow 无 start state 的操作必须 rejected。

- [ ] **Step 2: 写有序 condition transition 测试**

```cpp
auto result = execute(MoveConditionTransition{
    .transition_id = second,
    .before_transition_id = first
}, draft, ctx);
REQUIRE(result.candidate.state(state_id).transitions == std::vector{second, first});
```

覆盖 insert/update/move/delete，断言 condition/default/action-fail 三类引用绝不互相转换。

- [ ] **Step 3: 实现 state operations**

clone state 生成新的 state/transition IDs，但保留对既有 action/condition/target state 的引用；rename 原子更新 start 和所有 target refs。

- [ ] **Step 4: 实现 transition operations**

insert 使用 `before_transition_id` 或显式 append，二者互斥；move 只改变同一 owner state 内的顺序；跨 state 移动必须用 delete + insert 两个显式操作并由 atomic batch 保证原子性。

- [ ] **Step 5: 运行并提交**

```powershell
ctest --preset workflow-core-debug -R "authoring_(state|transition)_operations" --output-on-failure
git add src/auto_fight/authoring tests/auto_fight_authoring cmake/AutoFightWorkflow.cmake
git commit -m "feat: add typed state and transition operations"
```

---

## Task 5: atomic batch、`client_ref` 与 preview/apply 共路

**Files:**

- Create: `include/auto_fight/authoring/BatchExecutor.h`
- Create: `include/auto_fight/authoring/AuthoringService.h`
- Create: `src/auto_fight/authoring/BatchExecutor.cpp`
- Create: `src/auto_fight/authoring/AuthoringService.cpp`
- Create: `tests/auto_fight_authoring/batch_executor_test.cpp`
- Create: `tests/auto_fight_authoring/authoring_service_test.cpp`

- [ ] **Step 1: 写 forward reference 与全回滚失败测试**

```cpp
Batch batch{
  CreateState{.client_ref="next", .name="next"},
  SetDefaultTransition{.state_id=start_id, .target=ClientRef{"next"}}
};
REQUIRE(service.preview(batch, identity).candidate_valid);

auto bad = service.apply(batch_with_invalid_last_op, identity);
REQUIRE(bad.outcome == Outcome::Rejected);
REQUIRE(service.revision() == original_revision);
```

- [ ] **Step 2: 写 stale revision/schema/catalog/build/source 身份测试**

每一种 stale 值必须返回 `Outcome::Conflict` 和独立稳定 code；不能笼统返回 validation error。

- [ ] **Step 3: 实现两阶段 batch linker**

第一阶段验证 operation IDs/client_refs 唯一并为 create/clone 分配 handle；第二阶段解析 handle/client_ref refs 并按请求顺序执行到 private candidate。每操作和每 edge 消耗 budget。

- [ ] **Step 4: 抽取共用 candidate pipeline**

```cpp
CandidateResult AuthoringService::build_candidate(
    const ImmutableRevision& base,
    const OperationBatch& batch,
    const ContextIdentity& expected,
    const ValidationContext& context) const;
```

`preview_operations` 只返回 candidate result；`apply_operations` 再调用同一函数并在成功后发布。两者均全量 Core validate。

- [ ] **Step 5: 断言 mutation result 完整**

包含 previous/new revision、domain diff、canonical JSON、warnings、commit eligibility 和 `result_digest`；rejected/conflict 不含 published revision。

- [ ] **Step 6: 运行并提交**

```powershell
ctest --preset workflow-core-debug -R "authoring_(batch|service)" --output-on-failure
git add include/auto_fight/authoring src/auto_fight/authoring tests/auto_fight_authoring cmake/AutoFightWorkflow.cmake
git commit -m "feat: apply workflow operation batches atomically"
```

---

## Task 6: valid draft、invalid inspection 与 immutable revisions

**Files:**

- Create: `include/auto_fight/authoring/Draft.h`
- Create: `include/auto_fight/authoring/DraftStore.h`
- Create: `include/auto_fight/authoring/Inspection.h`
- Create: `src/auto_fight/authoring/DraftStore.cpp`
- Create: `tests/auto_fight_authoring/draft_store_test.cpp`
- Create: `tests/auto_fight_authoring/repair_inspection_test.cpp`

- [ ] **Step 1: 写 lifecycle 失败测试**

覆盖：valid open revision 0、minimal create、invalid open 只产生 inspection、complete repair batch 原子建 draft、list/abort、immutable historical revision。

- [ ] **Step 2: 定义状态机**

```cpp
enum class DraftStatus { Open, Committed, Aborted, Conflicted };

struct Draft {
    DraftId id;
    DraftStatus status;
    SourceIdentity source;
    std::vector<std::shared_ptr<const ImmutableRevision>> revisions;
};
```

`Committed/Aborted` terminal；外部 source 改动标记 conflict，但不改内存 revision。

- [ ] **Step 3: 实现 minimal valid create**

调用方必须给 `start_state_name`；服务创建同名无 action/transition 的 terminal state，并使用 Core 验证。不得生成占位 action/condition。

- [ ] **Step 4: 实现 inspection → repair**

inspection 保存原始 JSON、source spans、diagnostics 和 identity，只读。repair batch 在从原始 parseable document 构造的私有 editable representation 上完整执行；只有最终 Core accepted 时才创建 revision 0。

- [ ] **Step 5: 运行并提交**

```powershell
ctest --preset workflow-core-debug -R "authoring_(draft_store|repair_inspection)" --output-on-failure
git add include/auto_fight/authoring src/auto_fight/authoring tests/auto_fight_authoring cmake/AutoFightWorkflow.cmake
git commit -m "feat: enforce valid workflow draft lifecycles"
```

---

## Task 7: axis root、恢复缓存与原子提交

**Files:**

- Create: `include/auto_fight/authoring/PathPolicy.h`
- Create: `include/auto_fight/authoring/RecoveryStore.h`
- Create: `include/auto_fight/authoring/FileCommitter.h`
- Create: `src/auto_fight/authoring/PathPolicy.cpp`
- Create: `src/auto_fight/authoring/RecoveryStore.cpp`
- Create: `src/auto_fight/authoring/FileCommitter.cpp`
- Create: `src/auto_fight/authoring/AtomicReplaceWindows.cpp`
- Create: `src/auto_fight/authoring/AtomicReplacePosix.cpp`
- Create: `tests/auto_fight_authoring/path_policy_test.cpp`
- Create: `tests/auto_fight_authoring/recovery_store_test.cpp`
- Create: `tests/auto_fight_authoring/file_committer_test.cpp`

- [ ] **Step 1: 写 traversal/reparse/ADS 失败测试**

Windows 覆盖 absolute、drive-qualified、UNC、`..`、alternate data stream、junction/reparse escape；POSIX 覆盖 absolute、`..`、symlink escape。解析 containment 在 open 与 commit 前各执行一次。

- [ ] **Step 2: 写 recovery identity 与故障注入测试**

source/build/contract/catalog 任一不匹配时 recovery 只读。故障点覆盖 temp create/write/fsync/replace/directory sync；任一失败都保留原 target 内容和 recoverable draft。

- [ ] **Step 3: 实现 `PathPolicy`**

未配置 `--axis-root` 时 filesystem capabilities 为空。只接受相对 `.json`，先 lexical reject，再 canonicalize root/parent，解析 symlink/junction 后验证 containment。

- [ ] **Step 4: 实现 recovery 存储**

缓存根从应用配置的 user cache 获取，不接受 MCP 请求自定义绝对路径。每 revision 写 canonical model、typed journal 和 identities；写入同样使用 temp + atomic replace。

- [ ] **Step 5: 实现 commit 七步事务**

重查 revision/schema/catalog/source/path → current catalog 全量 validate → canonical serialize → target sibling temp → flush → atomic replace → 返回 hash/diff 并 close draft。overwrite 必须是显式 `commit_draft.overwrite=true` 且仍需 source hash 匹配。

- [ ] **Step 6: 运行平台测试并提交**

```powershell
ctest --preset workflow-core-debug -R "authoring_(path_policy|recovery|file_committer)" --output-on-failure
git add include/auto_fight/authoring src/auto_fight/authoring tests/auto_fight_authoring cmake/AutoFightWorkflow.cmake
git commit -m "feat: secure workflow recovery and atomic commits"
```

---

## Task 8: concurrency、cancellation 与 authoring 性能门禁

**Files:**

- Create: `benchmarks/auto_fight_workflow/authoring_benchmark.cpp`
- Create: `tests/auto_fight_authoring/concurrency_test.cpp`
- Create: `tests/auto_fight_authoring/cancellation_test.cpp`
- Create: `tests/auto_fight_authoring/resource_limit_test.cpp`
- Create: `fuzz/auto_fight_workflow/operation_codec_fuzzer.cpp`
- Modify: `.github/workflows/auto_fight_workflow_core.yaml`

- [ ] **Step 1: 写同 draft 并发与不同 draft 并行测试**

同 draft 两个相同 expected_revision 只有一个成功，另一个 `REVISION_CONFLICT`；不同 draft 不持有全局 mutation lock。

- [ ] **Step 2: 写 cancellation/deadline 无发布测试**

在 operation 500、link、full validation、recovery write 前注入 cancellation，断言 revision 未变且无半写 recovery。

- [ ] **Step 3: 写 1,000/1,001 operation 边界和 fuzz**

1,001 在 decode/budget phase 返回 `RESOURCE_LIMIT`；fuzzer 输入任意 operation JSON，不得 crash、hang 或越界分配。

- [ ] **Step 4: 添加 benchmark gates**

100-op preview Native P95 ≤250ms、hard ≤1s；atomic commit P95 ≤500ms、hard ≤2s；固定 runner 相对基线回归 >20% 失败。

- [ ] **Step 5: 运行全套**

```powershell
cmake --preset workflow-core-release
cmake --build --preset workflow-core-release
ctest --preset workflow-core-release -R authoring_ --output-on-failure
build/workflow-core-release/bin/BAAS_auto_fight_workflow_benchmark --benchmark_filter=Authoring --benchmark_out=build/workflow-core-release/authoring-benchmark.json --benchmark_out_format=json
```

- [ ] **Step 6: 提交**

```powershell
git add benchmarks tests/auto_fight_authoring fuzz/auto_fight_workflow .github/workflows/auto_fight_workflow_core.yaml
git commit -m "test: gate workflow authoring safety and latency"
```

---

## Plan Review Checklist

- [ ] 33 个批准的领域 operation 均在 closed variant、codec、executor 和测试矩阵中出现。
- [ ] `rg -n "json_pointer|JSON Patch|replace_text|setByPath|merge_patch" include/auto_fight/authoring src/auto_fight/authoring` 无公共写接口。
- [ ] preview/apply 调用同一 `build_candidate`，apply 仍重新执行。
- [ ] 任意 rejected/conflict/cancelled/failed 请求都不发布 revision、不改恢复缓存、不写 target。
- [ ] rename 更新所有引用；delete 不级联且报告准确引用点。
- [ ] recovery/commit 的身份、路径与 atomic replace 均有 Windows/POSIX 覆盖。
- [ ] 100-op preview、commit、并发、cancellation、fuzz 与 hard-limit 门禁全绿后才执行 Native MCP/WASM 计划。
