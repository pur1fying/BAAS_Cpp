# Auto-Fight Workflow MCP and WASM Core Design

Status: approved in design review on 2026-08-30.

## 1. Purpose

BAAS_Cpp will provide a deterministic authoring and validation core for automatic-fight workflow files ("axis files"). The same C++ core will power:

- the BAAS runtime parser and validator;
- a local MCP server for AI-directed authoring;
- a WebAssembly build for immediate frontend validation and in-memory editing.

The calling AI interprets text, images, videos, logs, and other source material, decides battle strategy, and chooses explicit edits. The MCP server and WASM module expose authoritative facts and execute explicit domain operations. They do not contain a model, infer strategy, choose ambiguous values, automatically repair a workflow, or automatically migrate a format.

## 2. Scope

The first release covers axis-file authoring only:

- inspect, parse, and validate workflows;
- expose build, contract, type, rule, and resource information;
- generate workflow-contextual operation schemas;
- create and manage valid drafts;
- preview and atomically apply typed domain operations;
- serialize a canonical workflow;
- commit a validated draft inside configured workflow roots;
- provide read-only contract compatibility analysis.

It does not cover accounts, sharing, publishing, workflow execution, device control, battle monitoring, BAAS-instance orchestration, or strategy generation.

Format migration is analysis-only. The core may report differences between contract identities, but the AI must express every chosen change through ordinary action, condition, state, and transition operations.

## 3. Authority and repository responsibilities

BAAS_Cpp parser and executable runtime behavior are the definitive authority for automatic-fight semantics. Before changing a field, parser, validator, schema, example, or MCP operation, its parsing sites and runtime use sites must both be inspected.

Repository responsibilities are:

- BAAS_Cpp owns the portable core, element rules, workflow-level validation, dynamic schemas, typed operations, native MCP server, WASM build, contract fixtures, and performance/conformance tests.
- blue_archive_auto_script owns user-facing format documentation, examples, and real workflow corpus. It follows BAAS_Cpp and does not own an independent validator or schema.
- baas-auto-fight-webui owns UI and visualization. It consumes a BAAS_Cpp WASM artifact pinned to an exact contract identity and does not reimplement semantic validation in TypeScript.
- GO_BAAS owns its broader backend API, persistence, accounts, lifecycle, and orchestration concerns. It does not own this MCP, schema, validator, or workflow contract. A future GO_BAAS integration may be an MCP client or process launcher only.

When current source contains inconsistent behavior, MCP must report executable behavior rather than silently compensate. Changes such as repairing action_fail_transition behavior or making a registered-but-unconstructible type constructible require an explicit BAAS_Cpp runtime change and regression tests.

## 4. Architecture

### 4.1 AutoFightWorkflowCore

AutoFightWorkflowCore is a portable C++ library target with no dependency on devices, active battle instances, network access, blocking waits, or unrestricted filesystem access. It contains:

- validate-and-parse;
- typed workflow and element models;
- structured diagnostics;
- dynamic context-schema generation;
- element and global workflow validation;
- typed domain operations and atomic batches;
- domain diff generation;
- canonical serialization.

BAAS runtime code, native MCP code, and the WASM adapter all link this library.

### 4.2 Element definitions and validation ownership

Each action, condition, and state implementation owns its own:

- field definitions, types, requiredness, defaults, enums, and basic ranges;
- one-pass validate-and-parse function;
- typed configuration;
- canonical serialization;
- structural schema metadata;
- semantic validation functions and rule descriptors.

Validation returns a typed configuration plus structured diagnostics. Runtime consumers use the typed configuration; MCP and WASM consumers use both. No central Validator class duplicates all element rules.

The workflow layer owns only genuinely global rules, including symbol uniqueness, start-state validity, cross-element references, graph reachability, condition dependency cycles, transition ordering, and terminal behavior.

### 4.3 ContextSchemaService

ContextSchemaService combines the current C++ definitions with:

- build and contract identity;
- a workflow or draft revision;
- the workflow symbol table;
- a resource-catalog snapshot;
- an operation type and partial operation input.

It returns JSON Schema Draft 2020-12 plus BAAS-specific x-baas-* annotations. The schema narrows references to values that are valid in the current context and identifies large resource catalogs that must be queried rather than embedded.

Schema is an authoring aid, not the final semantic judge. Complex graph and cross-element semantics always go through the real validators.

### 4.4 WorkflowAuthoringService

WorkflowAuthoringService owns:

- read-only inspections;
- valid drafts and immutable revisions;
- stable ephemeral element handles;
- preview and atomic application of domain operations;
- recovery cache;
- conflict detection;
- domain diffs;
- canonical serialization;
- atomic commits.

### 4.5 Adapters

The BAAS executable exposes an exclusive --mcp mode that does not initialize device or battle modules. Startup selects exactly one transport:

- --transport=stdio; or
- --transport=http.

The stdio and Streamable HTTP adapters share the same services, DTOs, error codes, and result model. They contain no workflow business rules.

The WASM adapter exposes the same pure core operations in JavaScript/TypeScript form but has no filesystem commit capability.

## 5. Validation context and resource providers

Core validation receives an explicit ValidationContext:

- workflow symbols and stable handles;
- resource and skill catalog snapshots;
- recognition-object catalog snapshots;
- build and contract identity;
- catalog digest;
- request work budget and cancellation state.

Native MCP builds this context from the local BAAS installation. WebUI supplies the matching serialized snapshot to WASM. Native and WASM results are comparable only when build_identity and catalog_digest match.

Native-only resource access is expressed through bounded provider interfaces. Element validators never open arbitrary files or perform network, device, or battle operations.

## 6. Shared result contract

Every Core, MCP, and WASM result contains:

- outcome: succeeded, rejected, conflict, or failed;
- build_identity;
- contract_identity;
- context_identity containing draft_id, revision, source_hash, and catalog_digest when applicable;
- diagnostics;
- operation-specific data.

Mutation results also contain previous and new revision, domain diff, canonical JSON preview, warnings, and commit eligibility.

Outcome meanings are:

- succeeded: the request completed; a read-only preview may still report candidate_valid=false;
- rejected: a valid mutation request produced an invalid candidate and changed nothing;
- conflict: draft, schema, source, build, contract, or catalog identity is stale;
- failed: protocol, authorization, resource-limit, deadline, cancellation, filesystem, or internal failure.

Exceptions never cross Core, WASM, or MCP boundaries.

## 7. Capability surface

### 7.1 Shared read-only and in-memory capabilities

- get_build_info
- get_capabilities
- inspect_workflow
- get_workflow_outline
- get_element
- get_operation_schema
- query_resource_catalog
- describe_type
- describe_rule
- validate_workflow
- find_references
- get_dependency_graph
- compare_workflows
- analyze_contract_compatibility
- preview_operations
- serialize_canonical

WASM additionally exposes apply_operations_to_memory.

get_capabilities reports only behavior that the current executable build can actually construct and execute. Registry-only or documentation-only types are not advertised as supported.

### 7.2 Native MCP draft and file capabilities

- list_axis_roots
- list_workflows
- get_workflow_file_status
- create_workflow_draft
- open_workflow_draft
- list_drafts
- get_draft_status
- list_recoverable_drafts
- recover_draft
- abort_draft
- apply_operations
- commit_draft

MCP exposes no generic file read, write, delete, move, JSON Patch, JSON Pointer, arbitrary field path, or text replacement operation.

### 7.3 Domain operations

Workflow:

- set_start_state

Named action sequences and action steps:

- create_action
- clone_action
- rename_action
- delete_action
- insert_action_step
- replace_action_step
- update_action_step
- move_action_step
- delete_action_step

Conditions:

- create_condition
- clone_condition
- rename_condition
- replace_condition
- update_condition
- delete_condition
- add_condition_dependency
- remove_condition_dependency
- move_condition_dependency

States:

- create_state
- clone_state
- rename_state
- delete_state
- set_state_action
- clear_state_action
- set_default_transition
- clear_default_transition
- set_action_fail_transition
- clear_action_fail_transition

Ordered condition transitions:

- insert_condition_transition
- update_condition_transition
- move_condition_transition
- delete_condition_transition

Reference-safe rename atomically updates existing references. Deletion of a referenced object is rejected with the exact reference sites. There is no implicit cascade delete. Type changes use replace operations that provide a complete new typed configuration in one request.

## 8. Draft and atomic-edit data flow

Every relevant request binds:

- build_identity;
- contract_identity;
- catalog_digest;
- workflow root and relative path;
- source_hash;
- draft_id;
- revision;
- schema_id or schema-bundle identity.

Draft models assign non-serialized stable handles to states, actions, action steps, conditions, transitions, and condition dependencies. Operations use handles rather than names, indexes, or JSON paths. New objects in one batch use client_ref values so later operations in the batch may refer to them.

Successful draft creation and successful mutation always leave a valid draft:

- opening a valid file creates revision zero;
- creating a new file requires an initial start-state name and creates a minimal valid workflow;
- inspecting an invalid file creates a read-only inspection_id, not an invalid draft;
- repairing an invalid file requires an inspection, a complete previewed repair batch, and atomic draft creation that succeeds only if the final candidate is valid.

For an atomic batch, the core:

1. checks all context identities;
2. processes declarations and client_ref values;
3. builds the candidate symbol table;
4. executes all operations on a private copy;
5. performs complete structural, element, reference, resource, and global validation;
6. rejects and discards the copy if any error exists;
7. accepts warnings and publishes one new immutable revision;
8. writes the complete new revision to the recovery cache.

preview_operations follows the same path but never publishes the candidate. apply_operations revalidates even when an identical preview was previously successful.

Every mutation includes expected_revision. Stale revision, schema, or catalog values are rejected. External file changes do not mutate the draft but block commit with SOURCE_CONFLICT. There is no automatic merge or rebase.

## 9. Canonical serialization and preservation

Canonical serialization provides stable ordering and stable numeric/string encoding. Domain operations preserve unrelated data, including source fields that the current runtime accepts but the edited element does not own. Unsupported or unknown data may not be silently discarded.

UTF-8 names are not silently normalized. Integers outside JavaScript's safe integer range use decimal strings at the JavaScript boundary. Floating-point values use a stable round-trippable representation.

## 10. Diagnostics and semantic communication

Each Diagnostic contains:

- severity: error or warning;
- stable code;
- rule_id;
- owner kind and concrete type;
- element_id and field;
- message key and arguments;
- actual and expected facts;
- related elements;
- source spans;
- blocks_commit.

Rule descriptors live next to the validators that emit them and provide a short source-owned explanation, applicable fields, and diagnostic parameter definition. They do not execute validation and do not contain repair operations.

The AI handles semantics in this order:

1. obtain a contextual operation schema;
2. query type and rule descriptions;
3. inspect references or dependency graphs when needed;
4. preview explicit operations through the authoritative C++ validators;
5. interpret diagnostics and choose the next explicit operation;
6. apply only a candidate that the core accepts.

MCP returns facts, rule failures, and evidence. It does not return fix IDs, suggested patches, automatic migration commands, or strategic recommendations.

Validation runs in deterministic phases:

1. input and complexity limits;
2. JSON and structural decoding;
3. base schema validation;
4. one-pass validate-and-parse;
5. element semantic validation;
6. symbol and resource linking;
7. global workflow graph validation;
8. stable diagnostic sorting.

Elements that fail an earlier phase are marked unavailable to dependent phases so one primary error does not create an unbounded cascade of secondary diagnostics.

## 11. Recovery and commit

The recovery cache is outside all repositories and stores:

- source root, relative path, and source hash;
- build and contract identity;
- catalog digest;
- revision;
- canonical model;
- typed operation journal.

Recovery is editable only when source, build, contract, and catalog identities still match. Otherwise it is exposed as read-only conflict information.

commit_draft:

1. rechecks revision, schema context, catalog, source hash, and resolved target path;
2. runs full validation with the current resource snapshot;
3. serializes canonically;
4. writes a temporary file in the target directory;
5. atomically replaces the target;
6. returns the new source hash and final domain diff;
7. marks the draft committed and closed.

## 12. Security boundary

File access is disabled unless at least one --axis-root is supplied. Tool paths are relative to a configured root.

Path validation rejects absolute paths, drive-qualified paths, UNC paths, parent traversal, alternate data streams, and disallowed extensions. It resolves symlinks, junctions, and reparse points, verifies real-path containment, and repeats this check immediately before commit.

stdio inherits the launching user's permissions. stdout contains MCP protocol frames only; logs go to stderr or a separate sink.

HTTP:

- binds only to 127.0.0.1 and optionally ::1;
- never binds to 0.0.0.0;
- requires a bearer token in a header;
- rejects token query parameters;
- uses an explicit CORS origin allowlist;
- applies body-size, connection, concurrency, and deadline limits;
- validates both token and Origin for browser requests.

## 13. Termination and performance contract

Validators are pure, bounded computations over supplied data. They may not wait for devices, retry until success, sleep, access the network, or evaluate a live battle loop.

All graph algorithms use explicit visited sets or bounded work queues. Combined-condition analysis is iterative, detects cycles, and never recursively evaluates until a runtime outcome appears.

Default input limits are:

- request body: 8 MiB;
- total workflow elements: 10,000;
- graph edges: 50,000;
- operations per atomic batch: 1,000;
- diagnostics per request: 1,000;
- resource results per page: 200;
- JSON or combined-condition nesting depth: 128.

Exceeding a limit returns RESOURCE_LIMIT without modifying a draft. Native requests also support deadlines and cancellation tokens. WASM uses deterministic work budgets and executes in a Web Worker so the host may terminate and recreate a hung worker.

On a fixed CI performance runner using Release builds and a real resource snapshot, initial service-level objectives are:

| Operation | Native P95 | WASM P95 | Hard deadline |
| --- | ---: | ---: | ---: |
| query, type description, resource page | 25 ms | 50 ms | 250 ms |
| contextual operation schema | 50 ms | 100 ms | 500 ms |
| complete validation | 100 ms | 200 ms | 1 s |
| preview of 100 operations | 250 ms | 500 ms | 1 s |
| atomic file commit | 500 ms | not applicable | 2 s |

A pull request fails when it exceeds an absolute objective or regresses more than 20 percent from the saved baseline. Raising a threshold is an explicit contract change, not a routine way to make CI pass.

## 14. Native and WASM parity

BAAS_Cpp builds:

- the BAAS executable with --mcp mode;
- baas-auto-fight-workflow-core.wasm;
- a JavaScript loader;
- TypeScript DTO and operation declarations;
- a contract manifest containing commit, dirty/source digest, Core ABI, and contract identity;
- parity and performance reports.

Native and WASM share DTO definitions, error codes, canonical ordering, and schema dialect. With identical input, build_identity, and catalog_digest they must produce identical typed models, schemas, diagnostics, domain diffs, canonical JSON, and result_digest. Request IDs, timing, and transport metadata are excluded from the digest.

The WebUI pins an exact clean BAAS_Cpp contract identity. A mismatch between its WASM artifact and a connected native MCP blocks commit rather than merely warning.

Official artifacts come from clean commits. Dirty local builds are permitted for development and identify themselves as commit+dirty+source_digest.

## 15. Testing and CI

The test suite includes:

- per-element valid, invalid, default, enum, range, cross-field, and resource cases;
- schema-versus-structural-parser consistency properties;
- canonical round-trip and preservation cases;
- workflow symbol, start-state, transition-order, reachability, terminal, and cycle cases;
- every domain operation, reference-safe rename, rejected delete, reorder, and batch-forward-reference case;
- draft revision, stale schema, source conflict, recovery, atomic commit, and injected filesystem-failure cases;
- traversal, symlink, junction, reparse-point, alternate-data-stream, authorization, CORS, and request-limit cases;
- native Core, stdio MCP, HTTP MCP, and WASM contract parity;
- real-corpus, largest-real, scaled-2x, hard-limit, adversarial, and malformed performance workloads;
- property-generated workflows and fuzz entry points for every public parser, schema, validation, and operation boundary;
- concurrency, cancellation, deadline, memory-growth, and external-watchdog tests.

CI jobs include Native Release tests, WASM Release tests in Node and a browser, parity tests, stdio and HTTP end-to-end tests, sanitizers, pull-request fuzz smoke tests, nightly extended fuzzing, and benchmarks on a fixed runner.

Any timeout, deadlock, crash, unbounded memory growth, parity mismatch, absolute latency violation, or excessive regression blocks merge.

## 16. Delivery sequence

1. Audit parser, factory, runtime use sites, existing workflows, and known inconsistencies.
2. Extract the portable core and structured Diagnostic.
3. Convert element parsing to one-pass validate-and-parse while retaining element ownership.
4. Add base definitions, contextual schemas, resource providers, and global validation.
5. Add typed models, stable handles, domain operations, and atomic batches.
6. Add draft, preview, recovery, canonical serialization, and atomic commit.
7. Add stdio MCP.
8. Build WASM and enforce Native/WASM parity.
9. Add loopback Streamable HTTP.
10. Complete security, fuzz, concurrency, and performance gates.
11. Integrate the pinned WASM/MCP client into the WebUI.
12. Correct documentation and examples against verified C++ behavior.

## 17. Acceptance criteria

The design is complete when:

- the runtime, MCP, and WASM use the same C++ rule implementations;
- no consumer maintains a second authoritative schema or validator;
- all writes use typed domain operations and atomic valid revisions;
- diagnostics are stable, structured, and source-owned;
- MCP performs no AI inference, auto-fix, or automatic migration;
- WASM and Native parity gates pass for identical contexts;
- path, transport, conflict, and recovery boundaries are enforced;
- all functional, fuzz, termination, concurrency, and performance gates pass;
- repository documentation and AGENTS.md files reflect the same ownership boundary.
