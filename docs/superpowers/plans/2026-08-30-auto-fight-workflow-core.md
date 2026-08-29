# Auto-Fight Workflow Authoritative Core Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 把 BAAS_Cpp 当前分散在 action、condition、state 和 workflow 初始化中的轴解析/校验提取为 portable、一次解析、结构化诊断的唯一权威 Core，并让 runtime、MCP 与 WASM 共享它。

**Architecture:** 新建 `BAAS_auto_fight_workflow_core` 静态库。每个具体元素定义通过同一 `ElementDefinition` 同时提供结构字段、typed parse、语义 validator、serializer、schema metadata 和 rule descriptor；workflow 层负责符号链接与图规则。现有 runtime 构造器改为接收 typed config，旧 checker 退役。

**Tech Stack:** C++20, CMake/CTest, nlohmann_json, Google Benchmark, clang/libFuzzer or MSVC-compatible smoke corpus, existing BAAS runtime.

**Spec:** `docs/superpowers/specs/2026-08-30-auto-fight-workflow-mcp-design.md`

## Global Constraints

- 先用当前 executable behavior 建 characterization tests，再移动代码；不得按旧 checker 或 WebUI schema 猜字段。
- `skill_cost`、`acc_phase`、`auto_state` 当前仅注册但工厂不构造，不得由 Core 宣称支持，除非另一个独立 runtime 修复提交先让它们可执行并有回归测试。
- `action_fail_transition` 当前存在“检查但未赋值”差异。本计划只记录/测试当前行为；是否修复属于独立 runtime 行为变更。
- 解析结果是 `ParseResult<T>`；异常不得越过 Core 公共边界。
- Core 不依赖 `BAAS*`、设备、截图、线程池、网络、任意路径或 logger。
- 未归元素定义所有的、当前 runtime 可接受的 JSON 字段保存在 `ExtensionFields`，canonical round-trip 不丢失。
- schema 是相同定义的投影；完整语义仍由 C++ validator 判定。

---

## Task 1: 锁定当前 executable behavior 与审计表

**Files:**

- Create: `docs/auto-fight/workflow-runtime-authority.md`
- Create: `tests/auto_fight_workflow/fixtures/valid/manifest.json`
- Create: `tests/auto_fight_workflow/fixtures/invalid/manifest.json`
- Create: `tests/auto_fight_workflow/fixtures/known_inconsistencies/registered_unconstructible_condition.json`
- Create: `tests/auto_fight_workflow/fixtures/known_inconsistencies/action_fail_transition.json`
- Create: `tools/auto_fight_workflow/audit_parser_sites.ps1`
- Read and cite: `apps/BAAS/src/module/auto_fight/auto_fight.cpp`
- Read and cite: `apps/BAAS/src/module/auto_fight/actions/acc_handler.cpp`
- Read and cite: `apps/BAAS/src/module/auto_fight/actions/auto_fight_act.cpp`
- Read and cite: `apps/BAAS/src/module/auto_fight/actions/auto_handler.cpp`
- Read and cite: `apps/BAAS/src/module/auto_fight/actions/base_handler.cpp`
- Read and cite: `apps/BAAS/src/module/auto_fight/actions/restart_handler.cpp`
- Read and cite: `apps/BAAS/src/module/auto_fight/actions/skill_handler.cpp`
- Read and cite: `apps/BAAS/src/module/auto_fight/actions/skip_ani_handler.cpp`
- Read and cite: `apps/BAAS/src/module/auto_fight/conditions/AcclerationPhaseCondition.cpp`
- Read and cite: `apps/BAAS/src/module/auto_fight/conditions/AndCombinedCondition.cpp`
- Read and cite: `apps/BAAS/src/module/auto_fight/conditions/BaseCondition.cpp`
- Read and cite: `apps/BAAS/src/module/auto_fight/conditions/BattleTimeCondition.cpp`
- Read and cite: `apps/BAAS/src/module/auto_fight/conditions/BossHealthCondition.cpp`
- Read and cite: `apps/BAAS/src/module/auto_fight/conditions/CostCondition.cpp`
- Read and cite: `apps/BAAS/src/module/auto_fight/conditions/OrCombinedCondition.cpp`
- Read and cite: `apps/BAAS/src/module/auto_fight/conditions/SkillNameCondition.cpp`
- Read and cite: `apps/BAAS/resource/auto_fight_workflow/2025_5_15_ins_k_k_m_e_h_f_p1.json`
- Read and cite: `apps/BAAS/resource/auto_fight_workflow/Special-Task-L_Aris_Maid.json`
- Read and cite: `apps/BAAS/resource/auto_fight_workflow/test.json`

- [ ] **Step 1: 写审计脚本的失败契约**

`audit_parser_sites.ps1` 接收仓库根目录，输出 JSON 数组。每条必须有：

```json
{
  "owner": "condition:cost",
  "parse_site": "apps/BAAS/src/module/auto_fight/conditions/CostCondition.cpp",
  "runtime_use_sites": ["apps/BAAS/src/module/auto_fight/conditions/CostCondition.cpp"],
  "constructible": true
}
```

先运行并确认文件不存在导致失败：

```powershell
pwsh -File tools/auto_fight_workflow/audit_parser_sites.ps1 -RepositoryRoot .
```

- [ ] **Step 2: 实现只读审计脚本**

脚本用 `rg` 定位 `get/getString/getInt/find`、各 factory switch 与 `try_match/execute` 使用点；输出顺序固定为 workflow、action、condition、state。禁止根据文档补值。

- [ ] **Step 3: 建立真实轴清单与定向错误样本**

`valid/manifest.json` 引用 `apps/BAAS/resource/auto_fight_workflow` 当前全部 3 个 JSON，不复制源文件；测试扫描该目录，新增 JSON 未进入 manifest 时失败。`invalid/manifest.json` 为每个已观察到的错误分支记录输入文件、期望 owner、期望字段和现有异常类别。

- [ ] **Step 4: 在权威说明中记录初始化顺序与已知不一致**

文档必须引用 `_init_d_fight → _init_skills → _init_data_updaters → *_pre_check → _init_all_cond → _init_actions → _init_all_state`，并单列上述两项已知不一致。

- [ ] **Step 5: 验证清单完整且没有无引用样本**

```powershell
pwsh -File tools/auto_fight_workflow/audit_parser_sites.ps1 -RepositoryRoot . | ConvertFrom-Json | Measure-Object
Get-Content tests/auto_fight_workflow/fixtures/valid/manifest.json | ConvertFrom-Json
Get-Content tests/auto_fight_workflow/fixtures/invalid/manifest.json | ConvertFrom-Json
```

- [ ] **Step 6: 提交**

```powershell
git add docs/auto-fight/workflow-runtime-authority.md tests/auto_fight_workflow/fixtures tools/auto_fight_workflow/audit_parser_sites.ps1
git commit -m "test: capture auto-fight workflow runtime authority"
```

---

## Task 2: 建立 portable Core 构建与最小 CTest 基础

**Files:**

- Modify: `CMakeLists.txt`
- Modify: `CMakePresets.json`
- Create: `cmake/AutoFightWorkflow.cmake`
- Create: `include/auto_fight/workflow/Result.h`
- Create: `src/auto_fight/workflow/Result.cpp`
- Create: `tests/auto_fight_workflow/TestSupport.h`
- Create: `tests/auto_fight_workflow/result_test.cpp`

- [ ] **Step 1: 写失败测试**

```cpp
TEST_CASE(result_rejects_exceptions_at_boundary) {
    baas::auto_fight::workflow::Result<int> result =
        baas::auto_fight::workflow::Result<int>::rejected({diagnostic("AFW_TEST")});
    REQUIRE(result.outcome == Outcome::Rejected);
    REQUIRE(!result.value.has_value());
    REQUIRE(result.diagnostics.front().code == "AFW_TEST");
}
```

`TestSupport.h` 提供 `TEST_CASE`、`REQUIRE` 和进程退出码，不引入第二个测试依赖。

- [ ] **Step 2: 配置并确认编译失败**

新增 preset `workflow-core-debug`，只打开 `BUILD_BAAS_AUTO_FIGHT_TESTS=ON`，然后运行：

```powershell
cmake --preset workflow-core-debug
cmake --build --preset workflow-core-debug --target BAAS_auto_fight_workflow_result_test
```

期望：缺少 `Result.h` 或 target。

- [ ] **Step 3: 添加显式 source list 的库目标**

`cmake/AutoFightWorkflow.cmake`：

```cmake
add_library(BAAS_auto_fight_workflow_core STATIC ${BAAS_WORKFLOW_CORE_SOURCES})
target_include_directories(BAAS_auto_fight_workflow_core PUBLIC "${BAAS_PROJECT_PATH}/include")
target_link_libraries(BAAS_auto_fight_workflow_core PUBLIC BAAS::nlohmann_json)
add_library(BAAS::AutoFightWorkflowCore ALIAS BAAS_auto_fight_workflow_core)
```

将 `src/auto_fight/workflow/*.cpp` 从现有 `BAAS_CORE_SOURCES` glob 中排除，防止 `BAAS_APP` 重复编译；Core 文件清单必须显式维护。

- [ ] **Step 4: 实现最小 `Outcome` 和 `Result<T>`**

```cpp
enum class Outcome { Succeeded, Rejected, Conflict, Failed };

template<class T>
struct Result {
    Outcome outcome;
    std::optional<T> value;
    std::vector<Diagnostic> diagnostics;
};
```

- [ ] **Step 5: 运行测试**

```powershell
cmake --build --preset workflow-core-debug --target BAAS_auto_fight_workflow_result_test
ctest --preset workflow-core-debug -R workflow_result --output-on-failure
```

- [ ] **Step 6: 提交**

```powershell
git add CMakeLists.txt CMakePresets.json cmake/AutoFightWorkflow.cmake include/auto_fight/workflow src/auto_fight/workflow tests/auto_fight_workflow
git commit -m "build: add portable auto-fight workflow core"
```

---

## Task 3: 定义身份、诊断、预算和 ValidationContext

**Files:**

- Create: `include/auto_fight/workflow/Diagnostic.h`
- Create: `include/auto_fight/workflow/Identity.h`
- Create: `include/auto_fight/workflow/RequestBudget.h`
- Create: `include/auto_fight/workflow/ResourceCatalog.h`
- Create: `include/auto_fight/workflow/ValidationContext.h`
- Create: `src/auto_fight/workflow/Diagnostic.cpp`
- Create: `src/auto_fight/workflow/Identity.cpp`
- Create: `src/auto_fight/workflow/RequestBudget.cpp`
- Create: `tests/auto_fight_workflow/diagnostic_test.cpp`
- Create: `tests/auto_fight_workflow/request_budget_test.cpp`
- Modify: `cmake/version.h.in`

- [ ] **Step 1: 写诊断稳定排序和上限失败测试**

```cpp
REQUIRE(sort_diagnostics({at("/b", "Z"), at("/a", "Z"), at("/a", "A")}) ==
        std::vector{at("/a", "A"), at("/a", "Z"), at("/b", "Z")});

RequestBudget budget{.max_elements = 2};
REQUIRE(budget.consume_elements(2));
REQUIRE(!budget.consume_elements(1));
REQUIRE(budget.failure_code() == "RESOURCE_LIMIT");
```

- [ ] **Step 2: 运行并确认失败**

```powershell
cmake --build --preset workflow-core-debug
ctest --preset workflow-core-debug -R "workflow_(diagnostic|request_budget)" --output-on-failure
```

- [ ] **Step 3: 实现 source-owned `Diagnostic`**

```cpp
struct Diagnostic {
    Severity severity;
    std::string code;
    std::string rule_id;
    Owner owner;
    std::optional<ElementId> element_id;
    std::string field;
    std::string message_key;
    nlohmann::ordered_json arguments;
    nlohmann::ordered_json actual;
    nlohmann::ordered_json expected;
    std::vector<RelatedElement> related_elements;
    std::vector<SourceSpan> source_spans;
    bool blocks_commit;
};
```

排序键固定为 severity、source span、owner、element id、field、code；达到 1,000 条后追加单个 `DIAGNOSTIC_LIMIT_REACHED`。

- [ ] **Step 4: 实现身份与上下文**

`BuildIdentity` 使用 CMake 注入的 commit；dirty 开发构建额外读取构建时生成的 source digest。`ValidationContext` 只持有 immutable catalog snapshot、symbols、identity、budget 与 cancellation callback。

- [ ] **Step 5: 覆盖默认硬限制**

默认值必须精确为：8 MiB、10,000 elements、50,000 edges、1,000 operations、1,000 diagnostics、200 catalog page、128 nesting depth。

- [ ] **Step 6: 运行测试并提交**

```powershell
ctest --preset workflow-core-debug -R "workflow_(diagnostic|request_budget)" --output-on-failure
git add cmake/version.h.in include/auto_fight/workflow src/auto_fight/workflow tests/auto_fight_workflow
git commit -m "feat: add workflow diagnostics identity and work budgets"
```

---

## Task 4: 用一套元素定义驱动结构解析与 schema metadata

**Files:**

- Create: `include/auto_fight/workflow/Definition.h`
- Create: `include/auto_fight/workflow/ObjectReader.h`
- Create: `include/auto_fight/workflow/Model.h`
- Create: `include/auto_fight/workflow/Registry.h`
- Create: `src/auto_fight/workflow/ObjectReader.cpp`
- Create: `src/auto_fight/workflow/Registry.cpp`
- Create: `tests/auto_fight_workflow/object_reader_test.cpp`
- Create: `tests/auto_fight_workflow/registry_test.cpp`

- [ ] **Step 1: 写 required/default/enum/extension 的失败测试**

```cpp
constexpr FieldSpec fields[] = {
    required_string("type"),
    optional_integer("timeout", 5000, min(0)),
    optional_string("desc", "")
};
auto parsed = ObjectReader(fields).read(json{{"type", "cost"}, {"future", 7}}, ctx);
REQUIRE(parsed.value->integer("timeout") == 5000);
REQUIRE(parsed.value->extensions().at("future") == 7);
```

- [ ] **Step 2: 确认测试失败**

```powershell
cmake --build --preset workflow-core-debug
ctest --preset workflow-core-debug -R "workflow_(object_reader|registry)" --output-on-failure
```

- [ ] **Step 3: 实现结构描述，不实现中央语义 if/else**

```cpp
struct FieldSpec {
    std::string_view name;
    JsonKind kind;
    Presence presence;
    std::optional<nlohmann::json> default_value;
    ConstraintList constraints;
    ReferenceKind reference_kind;
};

template<class Config>
struct ElementDefinition {
    TypeDescriptor descriptor;
    std::span<const FieldSpec> fields;
    ParseResult<Config> (*parse)(const nlohmann::json&, const ValidationContext&);
    void (*validate)(const Config&, const ValidationContext&, DiagnosticSink&);
    nlohmann::ordered_json (*serialize)(const Config&);
};
```

`ObjectReader` 只处理 JSON kind、required/default、简单 enum/range、扩展字段捕获和 source span；跨字段语义留在具体定义 callback。

- [ ] **Step 4: Registry 只注册实际可 construct/execute 的类型**

`Registry::capabilities()` 必须来自 definition + runtime adapter 的共同可用集合；对注册但 runtime adapter 缺失的类型返回 `TYPE_NOT_EXECUTABLE`，不得显示为 supported。

- [ ] **Step 5: 运行测试并提交**

```powershell
ctest --preset workflow-core-debug -R "workflow_(object_reader|registry)" --output-on-failure
git add include/auto_fight/workflow src/auto_fight/workflow tests/auto_fight_workflow cmake/AutoFightWorkflow.cmake
git commit -m "feat: define source-owned workflow element contracts"
```

---

## Task 5: 逐类迁移 action 为 typed validate-and-parse

**Files:**

- Create: `include/auto_fight/workflow/actions/ActionConfig.h`
- Create: `include/auto_fight/workflow/actions/ActionDefinitions.h`
- Create: `src/auto_fight/workflow/actions/AccAction.cpp`
- Create: `src/auto_fight/workflow/actions/AutoAction.cpp`
- Create: `src/auto_fight/workflow/actions/RestartAction.cpp`
- Create: `src/auto_fight/workflow/actions/SkipAnimationAction.cpp`
- Create: `src/auto_fight/workflow/actions/SkillAction.cpp`
- Create: `tests/auto_fight_workflow/action_definition_test.cpp`
- Create: `tests/auto_fight_workflow/action_runtime_parity_test.cpp`
- Modify: `apps/BAAS/include/module/auto_fight/actions/acc_handler.h`
- Modify: `apps/BAAS/include/module/auto_fight/actions/auto_fight_act.h`
- Modify: `apps/BAAS/include/module/auto_fight/actions/auto_handler.h`
- Modify: `apps/BAAS/include/module/auto_fight/actions/base_handler.h`
- Modify: `apps/BAAS/include/module/auto_fight/actions/restart_handler.h`
- Modify: `apps/BAAS/include/module/auto_fight/actions/skill_handler.h`
- Modify: `apps/BAAS/include/module/auto_fight/actions/skip_ani_handler.h`
- Modify: `apps/BAAS/src/module/auto_fight/actions/acc_handler.cpp`
- Modify: `apps/BAAS/src/module/auto_fight/actions/auto_fight_act.cpp`
- Modify: `apps/BAAS/src/module/auto_fight/actions/auto_handler.cpp`
- Modify: `apps/BAAS/src/module/auto_fight/actions/base_handler.cpp`
- Modify: `apps/BAAS/src/module/auto_fight/actions/restart_handler.cpp`
- Modify: `apps/BAAS/src/module/auto_fight/actions/skill_handler.cpp`
- Modify: `apps/BAAS/src/module/auto_fight/actions/skip_ani_handler.cpp`

- [ ] **Step 1: 为五种 action 的现有合法/非法分支写参数化失败测试**

测试矩阵必须覆盖 `skill`、`auto`、`acc`、`restart`、`skip_animation` 的 required/default/enum/range/cross-field/resource cases，以及 action sequence 的空数组、step 顺序和扩展字段。

```cpp
auto parsed = ActionDefinitions::parse_step(
    json{{"t", "auto"}, {"op", "on"}, {"desc", "x"}}, context);
REQUIRE(parsed.ok());
REQUIRE(std::holds_alternative<AutoActionConfig>(*parsed.value));
REQUIRE(ActionDefinitions::serialize(*parsed.value).at("op") == "on");
```

- [ ] **Step 2: 在迁移前运行 parity 测试并确认新 parser 缺失**

```powershell
ctest --preset workflow-core-debug -R workflow_action --output-on-failure
```

- [ ] **Step 3: 建 typed variant 与每类定义**

```cpp
using ActionStepConfig = std::variant<
    AccActionConfig,
    AutoActionConfig,
    RestartActionConfig,
    SkipAnimationActionConfig,
    SkillActionConfig>;

struct NamedActionConfig {
    ElementId id;
    std::string name;
    std::vector<ActionStepConfig> steps;
    ExtensionFields extensions;
};
```

每个 `.cpp` 只包含自己的 fields、parse、semantic validate、rule descriptors 和 serialize；公共 dispatch 仅按 `t` 查 Registry。

- [ ] **Step 4: 让 runtime handler 接收 typed config**

构造器从 `const BAASConfig&` 改为对应 `const *ActionConfig&`。资源对象解析结果放入 config 中的稳定资源 ID，runtime adapter 再解析为执行所需 index；handler 内不得再次读取 JSON 字段。

- [ ] **Step 5: 对真实轴做旧/新行为差异测试**

差异测试比较接受/拒绝、默认值和 runtime handler 最终字段。发现差异时先修正 definition 或登记已知 runtime bug；不得修改 fixture 迎合新实现。

- [ ] **Step 6: 运行并提交**

```powershell
cmake --build --preset workflow-core-debug
ctest --preset workflow-core-debug -R workflow_action --output-on-failure
git add include/auto_fight/workflow/actions src/auto_fight/workflow/actions tests/auto_fight_workflow/action* apps/BAAS/include/module/auto_fight/actions apps/BAAS/src/module/auto_fight/actions cmake/AutoFightWorkflow.cmake
git commit -m "refactor: make action parsing authoritative and typed"
```

---

## Task 6: 逐类迁移 condition 为 typed validate-and-parse

**Files:**

- Create: `include/auto_fight/workflow/conditions/ConditionConfig.h`
- Create: `include/auto_fight/workflow/conditions/ConditionDefinitions.h`
- Create: `src/auto_fight/workflow/conditions/AndCombinedCondition.cpp`
- Create: `src/auto_fight/workflow/conditions/OrCombinedCondition.cpp`
- Create: `src/auto_fight/workflow/conditions/CostCondition.cpp`
- Create: `src/auto_fight/workflow/conditions/SkillNameCondition.cpp`
- Create: `src/auto_fight/workflow/conditions/BossHealthCondition.cpp`
- Create: `src/auto_fight/workflow/conditions/BattleTimeCondition.cpp`
- Create: `tests/auto_fight_workflow/condition_definition_test.cpp`
- Create: `tests/auto_fight_workflow/condition_dependency_test.cpp`
- Create: `tests/auto_fight_workflow/condition_runtime_parity_test.cpp`
- Modify: `apps/BAAS/include/module/auto_fight/conditions/AndCombinedCondition.h`
- Modify: `apps/BAAS/include/module/auto_fight/conditions/BaseCondition.h`
- Modify: `apps/BAAS/include/module/auto_fight/conditions/BattleTimeCondition.h`
- Modify: `apps/BAAS/include/module/auto_fight/conditions/BossHealthCondition.h`
- Modify: `apps/BAAS/include/module/auto_fight/conditions/CostCondition.h`
- Modify: `apps/BAAS/include/module/auto_fight/conditions/OrCombinedCondition.h`
- Modify: `apps/BAAS/include/module/auto_fight/conditions/SkillNameCondition.h`
- Modify: `apps/BAAS/src/module/auto_fight/conditions/AndCombinedCondition.cpp`
- Modify: `apps/BAAS/src/module/auto_fight/conditions/BaseCondition.cpp`
- Modify: `apps/BAAS/src/module/auto_fight/conditions/BattleTimeCondition.cpp`
- Modify: `apps/BAAS/src/module/auto_fight/conditions/BossHealthCondition.cpp`
- Modify: `apps/BAAS/src/module/auto_fight/conditions/CostCondition.cpp`
- Modify: `apps/BAAS/src/module/auto_fight/conditions/OrCombinedCondition.cpp`
- Modify: `apps/BAAS/src/module/auto_fight/conditions/SkillNameCondition.cpp`
- Modify: `apps/BAAS/src/module/auto_fight/auto_fight.cpp`

- [ ] **Step 1: 写六个可构造 condition 的参数化失败测试**

覆盖 `and_combined`、`or_combined`、`cost`、`skill_name`、`boss_health`、`battle_time`，以及 common `timeout/and/or/desc`。明确测试 `skill_cost/acc_phase/auto_state` 返回 `TYPE_NOT_EXECUTABLE`。

- [ ] **Step 2: 写迭代式 dependency cycle 和 work-budget 测试**

```cpp
auto result = validate_condition_dependencies(chain_of(129), context_with_depth(128));
REQUIRE(has_code(result, "CONDITION_NESTING_LIMIT"));

auto cycle = validate_condition_dependencies(edges({{"a","b"},{"b","a"}}), context);
REQUIRE(has_code(cycle, "CONDITION_DEPENDENCY_CYCLE"));
```

- [ ] **Step 3: 实现 typed variants 与 source-owned rules**

```cpp
using ConditionConfig = std::variant<
    AndCombinedConditionConfig,
    OrCombinedConditionConfig,
    CostConditionConfig,
    SkillNameConditionConfig,
    BossHealthConditionConfig,
    BattleTimeConditionConfig>;
```

跨 condition 名称的链接放到 workflow linker；每类定义只声明 reference kind，不直接访问全局 map。

- [ ] **Step 4: 修改 runtime condition constructors**

各 `BaseCondition` 派生类接收 typed config，删除 `_parse_*` JSON 分支。`try_match/reset_state/set_d_update_flag` 保持行为不变。

- [ ] **Step 5: 用显式 visited/color map 替换递归式依赖分析**

算法使用 `std::vector<Frame>` 工作栈和 `Unseen/Active/Done` 颜色；每访问 node/edge 消耗 `RequestBudget`。绝不调用 runtime `try_match()` 做静态验证。

- [ ] **Step 6: 运行并提交**

```powershell
cmake --build --preset workflow-core-debug
ctest --preset workflow-core-debug -R workflow_condition --output-on-failure
git add include/auto_fight/workflow/conditions src/auto_fight/workflow/conditions tests/auto_fight_workflow/condition* apps/BAAS/include/module/auto_fight/conditions apps/BAAS/src/module/auto_fight/conditions apps/BAAS/src/module/auto_fight/auto_fight.cpp cmake/AutoFightWorkflow.cmake
git commit -m "refactor: make condition parsing authoritative and bounded"
```

---

## Task 7: 实现 workflow/state 一次解析、链接与全局图校验

**Files:**

- Create: `include/auto_fight/workflow/Parser.h`
- Create: `include/auto_fight/workflow/WorkflowValidator.h`
- Create: `src/auto_fight/workflow/Parser.cpp`
- Create: `src/auto_fight/workflow/StateDefinition.cpp`
- Create: `src/auto_fight/workflow/WorkflowValidator.cpp`
- Create: `tests/auto_fight_workflow/workflow_parser_test.cpp`
- Create: `tests/auto_fight_workflow/workflow_graph_test.cpp`
- Create: `tests/auto_fight_workflow/real_corpus_test.cpp`
- Modify: `apps/BAAS/include/module/auto_fight/auto_fight.h`
- Modify: `apps/BAAS/src/module/auto_fight/auto_fight.cpp`
- Modify: `apps/BAAS/include/module/auto_fight/auto_fight_d.h`

- [ ] **Step 1: 写状态、引用、顺序、终点与 corpus 失败测试**

测试必须覆盖：唯一 `start_state`、action ref、ordered condition transitions、default、action-fail、未引用定义、不可达 state、terminal、success-terminal-with-failure-escape、50,000 edge 限制。

- [ ] **Step 2: 确认测试失败**

```powershell
ctest --preset workflow-core-debug -R "workflow_(parser|graph|real_corpus)" --output-on-failure
```

- [ ] **Step 3: 实现 parse phases 和 unavailable propagation**

```cpp
ParseResult<WorkflowModel> parse_workflow(
    std::string_view utf8_json,
    const ValidationContext& context);
```

固定阶段：limits → JSON/structure → base fields → element parse → link → graph validate → diagnostic sort。早期失败的元素标记 unavailable，后续只发一条相关性诊断，避免错误爆炸。

- [ ] **Step 4: 定义 state typed model**

```cpp
struct StateConfig {
    ElementId id;
    std::string name;
    std::optional<ElementId> action;
    std::vector<ConditionTransitionConfig> transitions;
    std::optional<ElementId> default_transition;
    std::optional<ElementId> action_fail_transition;
    std::string desc;
    ExtensionFields extensions;
};
```

transition order 原样保留；stable IDs 只在内存中，serialize 时写回名称。

- [ ] **Step 5: 让 runtime 只消费 `WorkflowModel`**

`AutoFight::init_workflow` 负责读取文件/资源 snapshot 后调用 Core 一次；若 rejected，将结构化诊断适配为现有 logger/异常。`_init_single_state/_init_single_cond/_init_actions` 改为 typed runtime object construction，不再从 `d_fight` 取相同字段。

- [ ] **Step 6: 运行完整 corpus 与 BAAS build**

```powershell
cmake --build --preset workflow-core-debug
ctest --preset workflow-core-debug -R workflow_ --output-on-failure
cmake --preset conan-windows-msvc-release-baas
cmake --build --preset conan-windows-msvc-release-baas --target BAAS_APP
```

- [ ] **Step 7: 提交**

```powershell
git add include/auto_fight/workflow src/auto_fight/workflow tests/auto_fight_workflow apps/BAAS/include/module/auto_fight apps/BAAS/src/module/auto_fight cmake/AutoFightWorkflow.cmake
git commit -m "refactor: parse and link workflows once for runtime"
```

---

## Task 8: ContextSchemaService、canonical serializer 与规则描述

**Files:**

- Create: `include/auto_fight/workflow/SchemaService.h`
- Create: `include/auto_fight/workflow/Serializer.h`
- Create: `include/auto_fight/workflow/RuleCatalog.h`
- Create: `src/auto_fight/workflow/SchemaService.cpp`
- Create: `src/auto_fight/workflow/Serializer.cpp`
- Create: `src/auto_fight/workflow/RuleCatalog.cpp`
- Create: `tests/auto_fight_workflow/schema_consistency_test.cpp`
- Create: `tests/auto_fight_workflow/serializer_test.cpp`
- Create: `tests/auto_fight_workflow/rule_catalog_test.cpp`

- [ ] **Step 1: 写 schema/parser consistency property tests**

对每个 Registry type，从 field definition 生成最小合法、缺 required、错误 kind、非法 enum、越界数值样本。断言 schema structural result 与 `ObjectReader` structural diagnostics 一致；复杂语义只断言 schema 不声称完全裁决。

- [ ] **Step 2: 写 canonical/preservation 失败测试**

```cpp
auto first = serialize_canonical(*parse_workflow(source, ctx).value);
auto second = serialize_canonical(*parse_workflow(first, ctx).value);
REQUIRE(first == second);
REQUIRE(nlohmann::json::parse(second)["future_top_level"] == source_json["future_top_level"]);
```

- [ ] **Step 3: 实现 contextual Draft 2020-12 schema**

`get_operation_schema(operation_type, partial_input, draft, context)` 返回 `$schema`、`$id`、`oneOf/$defs` 与 `x-baas-build-identity`、`x-baas-contract-identity`、`x-baas-schema-id`、`x-baas-catalog-query`。小型符号集可以 `enum` 内嵌，大 catalog 只返回查询描述。

- [ ] **Step 4: 实现 canonical serializer**

顶层固定顺序为原有已知 top-level 定义顺序后接未知字段字典序；named map、owned fields、extension fields 都有稳定规则。UTF-8 不归一化；float 使用 round-trippable 输出；JS unsafe integer 在 boundary DTO 中转 decimal string。

- [ ] **Step 5: 实现 `describe_type/describe_rule` 源信息**

rule descriptor 与发出诊断的 definition 同文件注册，只描述事实、fields 和参数；不得含 `fix_id`、patch、migration 或策略建议。

- [ ] **Step 6: 运行并提交**

```powershell
ctest --preset workflow-core-debug -R "workflow_(schema|serializer|rule)" --output-on-failure
git add include/auto_fight/workflow src/auto_fight/workflow tests/auto_fight_workflow cmake/AutoFightWorkflow.cmake
git commit -m "feat: generate contextual workflow schemas from core definitions"
```

---

## Task 9: 退役重复 checker，并建立性能、fuzz 与 sanitizer 门禁

**Files:**

- Delete after parity: `apps/BAAS_auto_fight_workflow_checker/main.cpp`
- Delete after parity: `apps/BAAS_auto_fight_workflow_checker/CMakeLists.txt`
- Modify: `CMakeLists.txt`
- Create: `benchmarks/auto_fight_workflow/core_benchmark.cpp`
- Create: `fuzz/auto_fight_workflow/parse_fuzzer.cpp`
- Create: `fuzz/auto_fight_workflow/schema_fuzzer.cpp`
- Create: `tests/auto_fight_workflow/termination_test.cpp`
- Create: `.github/workflows/auto_fight_workflow_core.yaml`
- Delete: `.github/workflows/baas_afwc.yaml`

- [ ] **Step 1: 写 checker/Core corpus parity 测试**

在删除旧 checker 前，对真实轴和 invalid manifest 比较旧 checker 与 Core；差异必须落入 Task 1 的已知不一致表，其他差异先修 Core。

- [ ] **Step 2: 添加固定 workload benchmark**

workloads：real-corpus、largest-real、scaled-2x、hard-limit、adversarial、malformed。输出 JSON 中包含 build/contract identity、runner label、P50/P95/max、allocation peak。

- [ ] **Step 3: 添加 parser/schema fuzz entry 和终止测试**

fuzzer 将任意 bytes 送到公共 UTF-8/JSON 边界；每次调用使用默认 budget。termination tests 对深度 128/129、10,000/10,001 elements、50,000/50,001 edges 和诊断截断做断言。

- [ ] **Step 4: 先运行 Core parity，再删除旧 checker**

移除 `BUILD_BAAS_AW_CHECKER` 和旧 `baas_afwc.yaml`，由新的 Core CI 完整接管；不得保留 checker 的全局状态或手写 `_single_*_check` 代码。

- [ ] **Step 5: 配置 CI 硬门禁**

Native validation P95 ≤100ms 且 hard ≤1s；schema P95 ≤50ms 且 hard ≤500ms。固定 runner 相对已审基线回归超过 20% 失败。PR 跑 sanitizer + 60 秒 fuzz smoke，nightly 跑 extended fuzz。

- [ ] **Step 6: 本地验证**

```powershell
cmake --preset workflow-core-release
cmake --build --preset workflow-core-release
ctest --preset workflow-core-release --output-on-failure
build/workflow-core-release/bin/BAAS_auto_fight_workflow_benchmark --benchmark_out=build/workflow-core-release/core-benchmark.json --benchmark_out_format=json
```

- [ ] **Step 7: 提交**

```powershell
git add CMakeLists.txt benchmarks fuzz tests/auto_fight_workflow .github/workflows
git add -u apps/BAAS_auto_fight_workflow_checker
git commit -m "test: gate workflow core correctness and performance"
```

---

## Plan Review Checklist

- [ ] `rg -n "TODO|TBD|implement later|fix_id|suggested_patch" docs/superpowers/plans/2026-08-30-auto-fight-workflow-core.md` 无未解释占位符或自动修复接口。
- [ ] 每个可执行 action/condition/state 都有同文件定义、parse、validate、serialize、schema metadata、rule descriptor。
- [ ] runtime handler 不再读取已由 Core 解析的 JSON 字段。
- [ ] schema consistency tests 来自 definition 生成的样本，不是另一套手写 schema。
- [ ] 旧 checker 已完全退役，且真实 corpus 没有未解释差异。
- [ ] 所有公共入口有 budget、diagnostic cap 和异常边界。
- [ ] Native Release、BAAS_APP、sanitizer、fuzz smoke、benchmark 全部通过后才执行下一计划。
