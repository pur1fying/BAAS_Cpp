# Native workflow tests

The active CTest suite is in native/. It exercises the new public parser, the
native file adapter, resource generation and isolated compilation, and compiles
the production state binder and recursive condition evaluator.

The three frozen base_oracle directories retain their original expected outputs
and provenance. Action/condition fixtures captured element initialization after
resource preparation, so those cases use the corresponding internal parsers.
State fixtures receive only the now-extracted updater prerequisites (front and
packaged slot count); their state inputs and expected behavior remain unchanged.

Other old test sources depend on retired registry, budget, serializer or
snapshot interfaces. They are retained as migration references, not active
build targets. Authoring and Schema integration remain deferred.

The previous CI contract script describes retired benchmark/profile jobs; the
current workflow builds apps/BAAS/workflow_core directly on Windows and Linux.
Frozen historical sources retain their original paths and retired API references;
the active native suite uses module/auto_fight/workflow headers from apps/BAAS.
