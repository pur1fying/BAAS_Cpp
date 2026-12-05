# Native Workflow Core

This BAAS application entry builds only the portable parser, generated resource
metadata and native file adapter. It does not configure BAAS runtime libraries.
The parser belongs to apps/BAAS/include/module/auto_fight/workflow and the matching
src directory. Its standalone target is shared with the BAAS application build.

Supply either the header-only nlohmann-json package or
`-DBAAS_WORKFLOW_JSON_INCLUDE_DIR=/path/to/json/include`.
The standalone Conan manifest uses the same pinned JSON version as the project.
Supply `BAAS_WORKFLOW_MODEL_DIR` to use an existing deployed model directory;
otherwise the resource-lock downloader obtains the matching model package.
Normal BAAS application builds always use their packaged resource directory.

From the repository root, configure with
`cmake -S apps/BAAS/workflow_core -B build/workflow-standalone`, then build and run
CTest in that directory. All code changes must be completed before these commands
are executed during the current refactor.

The public parser is `module/auto_fight/workflow/WorkflowParser.h`. The file adapter
is separately declared in `module/auto_fight/workflow/WorkflowFileParser.h`.
Both return WorkflowModel directly. It contains parsed configuration and the
Errors list of WorkflowErrors records, including warning severity. Callers must
check has_errors() before constructing a whole executable workflow. Syntax,
root-kind and file-read failures return empty configuration with Errors; other
failures may leave partial units. The string entry accepts const std::string&.

Authoring, schema, old serializer tests and legacy benchmarks remain pending
migration. No compatibility facade is provided for their retired Core APIs.
