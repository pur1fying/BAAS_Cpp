# Auto-fight workflow runtime authority

> Current native parser and runtime integration: [workflow-core-native.md](workflow-core-native.md). Paths and captures below describe the frozen pre-refactor baseline.

This document characterizes the executable C++ implementation on the `codex/auto-fight-workflow-core` baseline. When it conflicts with examples, old checkers, DTOs, or other documentation, the cited C++ parser and executable runtime take precedence.

## Initialization and execution order

`AutoFight::init_workflow` performs, in this exact order:

```
_init_d_fight → _init_skills → _init_data_updaters → snapshot
→ Core parse/link/graph validate (once) → BAAS runtime projection
→ _init_all_cond(typed) → _init_actions(typed) → _init_all_state(typed)
```

Core preserves the BASE precheck and construction order inside one bounded parse: top-level shapes; conditions; actions; start-state check and states; linking; iterative graph validation; stable diagnostic sort ([`Parser.cpp`](../../src/auto_fight/workflow/Parser.cpp)). The executable snapshots the loaded resource once and never re-reads action, condition, or state JSON while constructing handlers and `state_info` ([`auto_fight.cpp`](../../apps/BAAS/src/module/auto_fight/auto_fight.cpp), [`workflow_runtime_preparation.cpp`](../../apps/BAAS/src/module/auto_fight/workflow_runtime_preparation.cpp)). State execution runs a state's action first, evaluates ordered condition transitions next, and only then follows a default transition if the condition loop requests one.

## Machine-readable audit

Run:

```powershell
pwsh -File tools/auto_fight_workflow/audit_parser_sites.ps1 -RepositoryRoot .
```

The output is a stable JSON array ordered workflow, action, condition, state. Every record includes parsing source, executable-use source(s), the factory constructibility fact, and owner-scoped `rg` evidence. Action records verify their own registry and factory. Each condition record separately verifies its concrete portable definition, portable registration, BAAS-only executable adapter/factory (or explicit unsupported exclusion), immutable snapshot preparation, and runtime use. State and workflow records verify their own parser and runtime use.

## Parser and runtime facts

- The portable root parser reads `battle_type` (default `normal`; accepted values `normal` and `infinite_assault`); formation requires `all_appeared_skills` and reads `slot_count` with default 3 ([`Parser.cpp`](../../src/auto_fight/workflow/Parser.cpp)).
- `actions` must be an object whose named members are arrays. Every action element requires string `t`; Core dispatches it through the action Registry, and `_execute` calls typed handlers in the listed order ([`ActionDefinitions.cpp`](../../src/auto_fight/workflow/actions/ActionDefinitions.cpp), [`auto_fight_act.cpp`](../../apps/BAAS/src/module/auto_fight/actions/auto_fight_act.cpp)).
- Portable authoring definitions are `skill`, `auto`, `acc`, `restart`, and `skip_animation` ([`ActionDefinitions.cpp`](../../src/auto_fight/workflow/actions/ActionDefinitions.cpp)); the portable Registry deliberately exposes no executable capability. Their parse/validation authorities are the five files under [`src/auto_fight/workflow/actions`](../../src/auto_fight/workflow/actions).
- BAAS binds the five executable capabilities at its runtime-only factory boundary ([`action_runtime_adapter.cpp`](../../apps/BAAS/src/module/auto_fight/actions/action_runtime_adapter.cpp)). Skill/object stable IDs are resolved to runtime indices while producing the immutable handler-construction snapshot ([`action_runtime_preparation.cpp`](../../apps/BAAS/src/module/auto_fight/actions/action_runtime_preparation.cpp)); every real handler constructor consumes that same snapshot and no handler parses JSON.
- Skill `name` requires `skill_n` and `target`; `l_rel_p` requires `l_rel_idx` and `target`. A target parses `op`, then numeric `x`/`y` for `fixed` or string-array `obj` values for the YOLO forms. Optional `check` has an `op`; `C_decrease` requires `value` and reads timeout with default 5000 ([`SkillAction.cpp`](../../src/auto_fight/workflow/actions/SkillAction.cpp)).

The historical runtime registry names are `and_combined`, `or_combined`, `cost`, `skill_name`, `skill_cost`, `acc_phase`, `auto_state`, `boss_health`, and `battle_time` ([`constants.cpp`](../../apps/BAAS/src/module/auto_fight/constants.cpp)). Portable authoring definitions exist only for the six constructible types and own their field descriptors, parse, validation, and serialization ([`ConditionDefinitions.cpp`](../../src/auto_fight/workflow/conditions/ConditionDefinitions.cpp)). Portable Core exposes no executable capability. BAAS separately binds those six definitions to typed executable factories ([`condition_runtime_adapter.cpp`](../../apps/BAAS/src/module/auto_fight/conditions/condition_runtime_adapter.cpp)); `AutoFight` consumes Core's lexicographically ordered typed conditions and constructs them through that registry ([`auto_fight.cpp`](../../apps/BAAS/src/module/auto_fight/auto_fight.cpp)).

| Constructible type | Authoritative definition | Executable use |
| --- | --- | --- |
| `cost` | [`CostCondition.cpp`](../../src/auto_fight/workflow/conditions/CostCondition.cpp) | current cost, range/value and accumulated change; cost updater |
| `boss_health` | [`BossHealthCondition.cpp`](../../src/auto_fight/workflow/conditions/BossHealthCondition.cpp) | current/max health and health updater flags |
| `skill_name` | [`SkillNameCondition.cpp`](../../src/auto_fight/workflow/conditions/SkillNameCondition.cpp) | named skill by slot/appearance, including ready variants |
| `battle_time` | [`BattleTimeCondition.cpp`](../../src/auto_fight/workflow/conditions/BattleTimeCondition.cpp) | recorded battle time and battle-time updater |
| `and_combined` | [`AndCombinedCondition.cpp`](../../src/auto_fight/workflow/conditions/AndCombinedCondition.cpp) | factory constructs it; existing ordered graph evaluation supplies composition |
| `or_combined` | [`OrCombinedCondition.cpp`](../../src/auto_fight/workflow/conditions/OrCombinedCondition.cpp) | factory constructs it; existing ordered graph evaluation supplies composition |

Common `timeout`/`and`/`or`/`desc` plus concrete fields are copied into an immutable runtime snapshot before construction ([`condition_runtime_preparation.cpp`](../../apps/BAAS/src/module/auto_fight/conditions/condition_runtime_preparation.cpp)). BAAS resolves `and`/`or` stable names to indices during this preparation; the six constructors never read condition JSON or `BAASConfig`. Portable dependency validation accepts an explicit graph and deliberately leaves global existence/linking to the workflow layer.

`states` must be an object of state objects and `start_state` must be a string resolving in the precomputed state map ([`Parser.cpp`](../../src/auto_fight/workflow/Parser.cpp)). In a state, `action` is optional; `transitions`, when present, is an array of objects requiring string `condition` and `next`; `default_transition`, `action_fail_transition`, and `desc` are optional ([`StateDefinition.cpp`](../../src/auto_fight/workflow/StateDefinition.cpp)). Linking converts names to stable in-memory IDs while the model retains original transition order; the BAAS projection converts IDs to runtime indices without reading JSON. Transitions are considered in array order and the first satisfied condition wins ([`workflow_runtime_preparation.cpp`](../../apps/BAAS/src/module/auto_fight/workflow_runtime_preparation.cpp), [`auto_fight.cpp`](../../apps/BAAS/src/module/auto_fight/auto_fight.cpp)).

Graph validation is static and iterative. It classifies definite terminals and success-terminals-with-failure-escape, reports nonblocking reachability/reference warnings, accepts cycles, enforces the 50,000-edge ceiling, and shares request budget/cancellation with parsing and linking ([`WorkflowValidator.cpp`](../../src/auto_fight/workflow/WorkflowValidator.cpp)). It never calls device or battle runtime behavior.

## Known implementation inconsistencies (recorded, not repaired)

1. At BASE `167c4e5`, `skill_cost`, `acc_phase`, and `auto_state` were registry names with empty factory cases. Task 6 intentionally keeps them **unsupported and nonconstructible**, excludes them from both portable definition capability and BAAS runtime capability, and returns stable `TYPE_NOT_EXECUTABLE` instead of entering the historical unsafe continuation. The frozen BASE oracle and complete inputs remain listed in [`registered_unconstructible_condition.json`](../../tests/auto_fight_workflow/fixtures/known_inconsistencies/registered_unconstructible_condition.json).
2. `action_fail_transition` is parsed, linked, and retained in `WorkflowModel`, but the BAAS compatibility projection deliberately leaves `state_info.act_fail_trans` empty because exact BASE validated the target without assigning it. Its complete accepted input is listed in [`action_fail_transition.json`](../../tests/auto_fight_workflow/fixtures/known_inconsistencies/action_fail_transition.json), with parser/link evidence in [`StateDefinition.cpp`](../../src/auto_fight/workflow/StateDefinition.cpp) and [`Parser.cpp`](../../src/auto_fight/workflow/Parser.cpp), projection evidence in [`workflow_runtime_preparation.cpp`](../../apps/BAAS/src/module/auto_fight/workflow_runtime_preparation.cpp), and runtime branch evidence in [`auto_fight.cpp`](../../apps/BAAS/src/module/auto_fight/auto_fight.cpp). No behavior is inferred or corrected.
3. `skill_handler::execute` observes a post-release check but historically discards its false result, so the action still succeeds. The typed cutover preserves and tests this behavior; it is recorded rather than repaired.

`AutoFight` construction first dereferences a real `BAAS` configuration and creates its updater environment, while `init_workflow` initializes resource-producing data updaters before Core parsing so its explicit catalog can validate skill/object references. The characterization harness therefore does not run device-bound `BAAS_APP` or call `AutoFight`; PowerShell JSON parsing only establishes that the fixture is readable and structurally complete. It performs owner/branch-bounded C++ source characterization. Native Core parser, graph, corpus, and runtime-seam tests execute the cutover independently, and the existing `BAAS_APP` target is compiled during verification.

## Resource inventory

The historically named `valid/manifest.json` is a corpus inventory: it references—not copies—the complete current top-level resource set, and does **not** claim every resource is accepted by the executable: [`manifest.json`](../../tests/auto_fight_workflow/fixtures/valid/manifest.json). It contains [`2025_5_15_ins_k_k_m_e_h_f_p1.json`](../../apps/BAAS/resource/auto_fight_workflow/2025_5_15_ins_k_k_m_e_h_f_p1.json), [`Special-Task-L_Aris_Maid.json`](../../apps/BAAS/resource/auto_fight_workflow/Special-Task-L_Aris_Maid.json), and [`test.json`](../../apps/BAAS/resource/auto_fight_workflow/test.json). `Special-Task-L_Aris_Maid.json` omits `actions` and the current runtime rejects it. These examples do not impose constraints beyond the cited C++ paths.
