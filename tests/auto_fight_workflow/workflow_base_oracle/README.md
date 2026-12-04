# Whole-workflow BASE oracle

Task 7 freezes the exact `14070d5a79b82fb6fd8ec6a6539fef371e9b6aed`
workflow/state executable behavior before the portable workflow parser replaces
the legacy multi-pass runtime path. The generator is built only on demand from
exact Git blobs and machine-extracted function slices. The frozen output and
provenance verifier are normal CTest gates.

