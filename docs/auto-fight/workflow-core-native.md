# Native workflow parsing

The BAAS application's portable parser is declared in
apps/BAAS/include/module/auto_fight/workflow/WorkflowParser.h; WorkflowFileParser.h
adds native file input. Implementations live in the matching apps/BAAS/src
directory. Consumers include module/auto_fight/workflow/... through the BAAS
application include directory. WorkflowParseOptions selects EmulatorServer,
EmulatorLanguage and FIRST or ALL error reporting.

Workflow parsing, configs and automatic-fight runtime objects are domain
modules, so their filenames do not require a BAAS prefix. Existing runtime
names such as auto_handler.h, skip_ani_handler.h and CostCondition.h are
preserved. New modules use names such as WorkflowParser.h and ActionConfig.h.
Header guards use the BAAS_CPP project prefix; general-purpose BAAS
infrastructure retains its existing BAAS filenames.

The parser returns effective values in the shared ActionConfig,
ActionStepConfig, ConditionConfig, StateConfig and WorkflowModel structs.
Each named entry can exist without a parsed value. Step and transition arrays
retain their input positions. A populated WorkflowModel is not a success flag:
BAAS checks has_errors() before constructing runtime objects.

Both parse_workflow and parse_workflow_file return WorkflowModel directly.
It contains the parsed configuration and std::vector<WorkflowErrors> Errors.
There is no outer optional model or separate result wrapper. Syntax, root-kind
and file-read failures return empty configuration with Errors. Other failures
may retain partially parsed units. has_errors() checks severity, so warnings in
Errors do not block execution.

parse_workflow creates the model and passes it by reference to
parse_workflow_basic_info and
the other parsing stages. parse_workflow_basic_info returns void and fills top-level settings
and Errors in that model; it does not create runtime objects. Its internal
parse_ocr_region and parse_ocr_config helpers parse OCR coordinates and settings.
After all stages, parse_workflow returns the model. The native file wrapper adds
file origins, and AutoFight::init_workflow checks errors before consuming configs.
The string entry and ordinary read-only text parameters use const std::string&;
enum name tables own std::string values in std::array. Raw character pointers
are confined to required external API conversions such as the fuzzer callback.

BAAS constructors consume these configs directly and bind resource and graph
names to runtime indices. They do not parse axis JSON. Resource metadata is
generated from the packaged static.json, image indexes/templates and the
deployed model/YAML pairs, without loading images, OCR or ONNX into the parser.

## Runtime construction and business effect

AutoFight::init_workflow now reads the axis through parse_workflow_file once.
It reports diagnostics and rejects any erroneous workflow before initializing
the axis-specific skill resources and updaters. Device/BAAS initialization
remains outside Core and may already have happened before this call.

After validation succeeds, BAAS initializes skill resources and updaters, builds
the complete condition/state name indexes, creates conditions, creates actions
and their name index, then constructs the final states and selects start_state.

| Runtime unit | Data consumed | Work performed by the runtime |
| --- | --- | --- |
| Named action | ActionConfig | Walk ordered steps and create final handlers |
| Action handler | ActionStepConfig | Copy effective parameters and bind skill/target names to indexes |
| Condition | ConditionConfig | Copy comparison parameters and bind and/or dependencies using the complete index |
| State | StateConfig | Bind action, condition and destination indexes while retaining transition order |
| OCR/YOLO updater | RecognitionConfig/YoloConfig and embedded defaults | Convert pure values, load actual resources and perform recognition |

The current dispatch covers acc, auto, restart, skip animation and skill actions;
and/or, cost, skill-name, boss-health and battle-time conditions. Constructors
copy the values they need, so the local parse result need not survive execution.
Existing action execution, screenshot/recognition and condition runtime state
remain in the business classes. No new battle strategy or device-control API is
introduced by this separation.

Embedded data contains resource names, template selection, ordered model classes
and OCR defaults. Actual image and model files are still loaded by the runtime.
Successful pure validation does not prove resource loading or battle execution.

## Diagnostics and remaining parser work

ALL preserves independent successful units and optional holes for invalid units,
steps and transitions. BAAS still rejects the whole axis when has_errors() is
true; partial results are intended for inspection and later editor integration.
Semantic diagnostics expose JSON field paths and evidence. Syntax diagnostics
may include a byte offset. Editor line/column or source-range mapping is not
implemented by the current Core or a frontend/WASM adapter.

Pending: FIRST currently returns only the first error, but some structural and
resource prechecks continue traversing after recording it. This falls short of
the agreed immediate stop requirement. A local probe on 2026-09-05 gave one
diagnostic at /actions/a_bad while also registering the later z_after action
name. Tighten the short-circuit points in WorkflowParser/WorkflowBasicInfoParser separately;
the review has recorded the gap without changing parser behavior.

Standalone build instructions are in
../../apps/BAAS/workflow_core/README.md. The target definitions are in
apps/BAAS/cmake/AutoFightWorkflow.cmake. Root builds load them only for BAAS or
explicit workflow test/fuzzer requests; other apps do not build or link them.
BAAS excludes the workflow source directory from its runtime source collection
and links the separate Core/native targets, avoiding duplicate compilation.
Authoring, schema output, the previous serialization API and their old tests are
pending migration and excluded from this phase.

Only the sources explicitly listed in apps/BAAS/cmake/AutoFightWorkflow.cmake
belong to the active parser build. The retained SchemaService, RuleCatalog and
Definition headers and implementations are migration references only: they do
not compile against the current parser API and are not compatibility interfaces.
Implementation and migration notes belong in documentation, outside src.

## Pending authoring migration

Authoring is BAAS application business code. Its relocation is deferred until
authoring/MCP implementation resumes; the current root-level location is not a
general-purpose infrastructure boundary.

| Current location | Planned destination |
| --- | --- |
| include/auto_fight/authoring | apps/BAAS/include/module/auto_fight/authoring |
| src/auto_fight/authoring | apps/BAAS/src/module/auto_fight/authoring |
| cmake/AutoFightAuthoring.cmake | apps/BAAS/cmake/AutoFightAuthoring.cmake |

At that stage, update includes to module/auto_fight/authoring/..., adapt the old
editing layer to the current Core API, and migrate the relevant tests/build
references. Keep it source-only until that work is complete; do not restore
ValidationContext, request budgets or old Core compatibility APIs to compile it.

## Preserved runtime behavior

Two existing runtime defects are deliberately preserved:
- action_fail_transition is parsed and checked, but the final state_info does
  not enable that edge (apps/BAAS/src/module/auto_fight/RuntimeState.cpp).
- BattleTime/time_format still uses the historical BossHealth read path and
  fallback (apps/BAAS/src/module/auto_fight/workflow/WorkflowBasicInfoParser.cpp).

The valid/invalid classifications and numeric conversion expectations in the
frozen behavioral oracle files are not regenerated by this refactor.

The existing SkillCostUpdater slot-count versus OCR-region-count check is now
performed by the root parser using the embedded region table. This is an
existing runtime requirement, not a new arbitrary slot limit.

## Validation (latest: 2026-09-06)

- MSVC 19.43: standalone Core Debug and Release builds passed all four CTest
  groups (parser/oracles, production state/evaluator logic, resource generation,
  and physically isolated Core/public-header compilation).
- Frozen inputs include 11 action cases, 47 condition cases, 12 state cases,
  numeric conversions, action ordering and three real axis documents. Their
  expected files and recorded output hashes were preserved.
- Native BAAS application Release and Debug builds link successfully. The local
  Debug application build uses the installed Release dependencies with the same
  dynamic CRT and iterator ABI, while retaining /Od and /Zi. Standalone Core
  Debug tests use the normal Debug configuration.
- After relocation into apps/BAAS, fresh standalone Debug/Release builds pass
  all four test groups. An OCR-only CMake configuration creates no workflow
  targets, compiled sources or generated resource data. The BAAS compile
  database contains each of the nine Core/native implementation files once.
- No device was connected and no battle was executed. MCP/WASM adapters and the
  old authoring/schema test targets remain outside this validation scope.
- The runtime test executes production state binding, route selection and the
  recursive evaluator with a condition test double. It does not instantiate all
  real handlers/updaters against a device or exercise OCR/model loading. Those
  integrations still need runtime verification.
- The direct WorkflowModel/Errors API, descriptive JSON field lookup names,
  WorkflowBasicInfoParser rename and std::string parameter changes pass
  Core Debug/Release builds and all four test groups, plus BAAS Debug/Release
  builds. Added cases cover empty configuration on syntax/root/file failures,
  warning severity in Errors, and preserving local config on reference errors.
  The updated fuzzer callback compiles; no full libFuzzer campaign was run.
