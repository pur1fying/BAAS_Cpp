---
name: baas-battle-annotator
description: Pre-label, backfill `#12 · stu_h_bar` full-outer-border HP bar anchors, track across heavy VFX smoke spans, audit (`QA-01..07`), reconcile, and export Blue Archive MCAP + Protobuf CSR battle recordings (`Pur1fy/BAAS-Dataset`) via the 14-tool `baas-annotator` MCP server or deterministic JSON CLI.
---

# BAAS Battle Annotator Skill (`baas-annotator`)

Use this skill when inspecting, pre-labeling, backfilling `#12 · stu_h_bar` overhead HP bar anchors, bridging heavy smoke occlusions, running automated QA, or exporting YOLO training splits on Blue Archive battle recordings (`samples/<sample_id>/{*_0.mcap, metadata.yaml, labels.pb, ai_review.json}`).

## Connection & Transports

- **Live Daemon (Streamable HTTP MCP)**: `http://127.0.0.1:8765/mcp` (`baas-annotator serve --battle-root <battle-root>`)
- **Stdio MCP (Auto-Proxies to Live Daemon — Zero Split-Brain)**:
  ```bash
  uv run --project <baas-cpp-root>/apps/tools/battle_recorder/python baas-annotator mcp --battle-root <battle-root>
  ```
- **Deterministic JSON CLI** (exit codes: `0` ok, `1` usage/IO, `2` validation, `3` CAS/lease/protected conflict):
  ```bash
  uv run --project <baas-cpp-root>/apps/tools/battle_recorder/python baas-annotator <subcommand> --battle-root <battle-root>
  ```

## Golden Rules & BAAS YOLO Dataset Rules

1. **Never Overwrite Human Ground Truth (`HUMAN_VERIFIED` / `HUMAN_SKIP`)**:
   - `label_source == 2` (`HUMAN_VERIFIED`) and `3` (`HUMAN_SKIP`) are strictly write-protected against `ai_agent` mutations.
   - The only writable machine label is `AUTO_PRELABEL (1)`. Prefer preview and explicitly requested pending proposals. Human checks cover the complete frame, not only the ghost boxes. The protected UI flow requires a current frame, both revision IDs, body and bar checks, and a one-use confirmation. AI never calls UI approval endpoints or impersonates a reviewer.
2. **Respect UI Writer Leases**:
   - If `apply_label_operations` returns `UI_LEASE_ACTIVE` (`423` / exit `3`), the human has the sample open in `UI Write Mode`. Stage proposals via `commit_mode: "stage_proposals"` / `manage_review_and_proposals(op="upsert_issues")` or ask the user to toggle the toolbar lease to `AI MCP`.
3. **Student Body Box Canonical Standard ("Include Gun Barrels") & Strict Exclusions**:
   - **INCLUDE (Unique Canonical Scope)**: Tightly enclose every visible part of the student — visible floating **Halo** (explicitly including low-contrast pale-purple / pale-pink / pale-blue halo dots and thin arcs — verify in the CLAHE contrast panel when faint), hair/ears/headgear, full torso/outfit/skirt/shoe soles, AND **visible held weapons & protruding gun barrels**.
   - **STRICTLY EXCLUDE**: `#12 · stu_h_bar` overhead HP bars, combat UI mood/expression speech bubbles (green/yellow/red smiley/neutral/angry face bubbles, reload magazine bubbles), damage numbers, buff/debuff icons, dark ground shadows / cast shadows, muzzle flashes / bullet tracers / skill VFX particles, and neighboring teammates.
   - **Anti-Anchoring Four-Edge Audit Protocol (`T / B / L / R`)**: Always inspect the **unmarked lossless raw crop FIRST** (never anchor on the proposed box) to locate the subject's true 4 visual extrema (Top, Bottom, Left, Right). Then audit `T`, `B`, `L`, and `R` independently one edge at a time against the exterior `1 px / 5 px / 10 px` vernier pixel ruler and `delta_xyxy` — never rubber-stamp a box holistically.
   - **Overlap & UI Bubble Guardrails**: Explicitly distinguish **legal passive overlap** (when the target's own long hair, halo, or protruding gun barrel objectively widens the box so a corner/edge passively crosses over a neighboring student or nearby speech bubble) from **forbidden active expansion** (NEVER expand a box outward to trace a speech bubble's white rim/tail or a neighboring teammate's silhouette). Always use neighbor-isolated overlays (`neighbor_boxes` in faint dashed gray) and UI distraction alerts on crowded frames.
   - **Strict Evidence Rule for Strong-Flash / Occlusion Box Deletion (`DEL`)**: Under strong yellow/white skill flashes, bloom tinting, or semi-transparent VFX, **if ANY recognizable humanoid silhouette, hair/outfit edge, or limb contour remains visible** (cross-check with the CLAHE contrast panel and adjacent frames), the student box **MUST BE KEPT**. Deleting (`DEL`) a student body box is permitted **ONLY** when the subject is 100% overexposed whiteout or 100% covered by an opaque occluder with **zero discernible contour**.
4. **`#12 · stu_h_bar` Full-Outer-Border Geometry Rule (`[left_white_border .. right_white_border]`)**:
   - Always box the **entire outer HP bar container** (`[left_white_border .. right_white_border]`, typically `~45–74 × 5–10 px` on `1280×720`, or up to `~11–12 px` with a stacked top white shield strip; zero vertical over-padding so stacked frontline bars survive NMS).
   - **NEVER** truncate `stu_h_bar` to only the remaining green/red HP fill stub on damaged students — include the full depleted slate-gray trough, `80%–100%` pure-white shield (`S <= 30, V >= 200`), `Kurokage` gray corrosion, `0.20×` EX bullet-time dimmed bar (`V ≈ 75–120`), and mid-bar neighbor buff-badge overlaps out to the true right white endcap.
   - **Exclude**: `~92 px` gold-framed `Toramaru` T.S. vehicle bars, allied summons/cover objects, and Boss HUD / raid mechanic bars (`Yesod` pillars, `Hieronymus` relics).
5. **Three-Way Smoke Occlusion vs EX Cut-In Policy (Zero Feature Poisoning)**:
   - **`COMBAT_HUD` Heavy VFX / Black Smoke Occluding 100% of Character Bodies (`f=42`-style)**: Label **ONLY visible `#12 · stu_h_bar` boxes (`0` character boxes)**! **NEVER** guess or interpolate invisible `char_body` boxes through 100% opaque smoke into single-frame YOLO training (`box_counts > 0` passes `QA-06` and automatically supplies real smoke Hard Negatives for character heads).
   - **`跳过本帧` / `HUMAN_SKIP` (`label_source = 3`)**: Use when doing a character-only pass on smoke frames without labeling `stu_h_bar`, or during full-screen whiteout flashes where neither bodies nor HP bars are visible (`HUMAN_SKIP` frames are excluded from `export_yolo_split.py`).
   - **`0 框负样本` (`HUMAN_VERIFIED = 2` with `0` boxes)**: Reserve **STRICTLY** for `NO_HUD_ANIM` 2D EX skill cut-ins / transitions containing `0` character bodies AND `0` HP bars.
6. **Deterministic QA Gates (`QA-01..07`) & High-Risk Review Triggers**:
   - `QA-05B_BOX_SCALE_DRIFT` (resolution-normalized vs `1280×720`): allows zoomed-out Giant Boss raid chibis (`25–35 × 36–50 px`, floor `>= 20 × 30 px`, `20..205 × 30..245 px`, aspect `0.36..1.38`) while catching `<= 12 px` stray click slivers.
   - `QA-05C_HP_BAR_GEOMETRY` (resolution-normalized vs `1280×720`): enforces `34 <= w <= 86 px`, `2.5 <= h <= 20 px`, and `w / h >= 3.0` on `stu_h_bar` (catching `< 34 px` partial green stubs, `> 86 px` `~92 px` TS tank/HUD bars, and `h > 20 px` / `aspect < 3.0` character/bubble mislabels).
   - `QA-04` exempts multi-instance anonymous `stu_h_bar` anchors from 1-box-per-`(cls, frame)` jump checks.
   - **Deterministic High-Risk Triage (`detect_high_risk_review_targets`)**: Run read-only high-risk triage (`run_auto_assist(task="detect_high_risk_review_targets", ...)`) to flag frames/boxes requiring mandatory 3-panel (`enhanced_view:true`) edge audits:
     - `OVERLAP_CROWDED`: any two non-HP-bar character boxes on the same frame with `IoU > 0.08` or nearest-edge gap `< 4 px`.
     - `UI_BUBBLE_NEAR_EDGE`: combat mood/smiley speech bubble (bright white border ring + green/yellow/red circular face) or opaque reload/UI bubble within `6 px` of a target box edge.
     - `OPENING_OR_FLASH_FRAME`: opening frames (`frame_idx < 15`) or globally overexposed strong-flash frames (elevated mean luminance / white pixel ratio spike).
7. **Vocabulary Reconciliation & Backfill-Safe YOLO Export**:
   - Root `yolo_classes.yaml` (`0..16` frozen with `12: stu_h_bar`, `17+` append-only) is reconciled via `sync_dataset_index`. AI agents may register formation students plus built-in `"stu_h_bar"` (`register_yolo_class`).
   - **CRITICAL BEFORE EXPORT**: Check `inspect_sample` -> `stats.frames_missing_hp_bars_with_chars`. Backfill `#12 · stu_h_bar` onto legacy character-only `HUMAN_VERIFIED` samples (or scope `sample_ids` in `export_yolo_dataset`) before training `stu_h_bar`, so thousands of visible legacy HP bars are never exported as false-negative background!
   - Use `dedup_entities:true` to plan and zero-based inclusive frame ranges. Check individual sources before editing. Reviewed proposals use one complete frame with `expand_duplicate_run:false`.

## Calibration and review

1. Call `get_calibration_queue` (CLI `calibration`) for the fixed set of 24 calibration, 7 regression and 30 holdout frames. Check local MCAP availability. Keep the holdout out of tuning. Inspect a clean image before opening candidate overlays. An old verified frame is not an independent calibration reference until a human separately confirms the saved bodies and bars in the workbench.
2. Read `inspect_sample`, `query_frames` and `manage_review_and_proposals(op="list")`. Recheck the formation, main/student names, dimensions, writer, label and review revisions. Page 100 rows at most. Keep class IDs consistent with the current registry. Missing names, dropped frames, empty predictions and uncertain identity require review.
3. Start with `run_auto_assist(task="joint_prelabel", params={"frame_indices":[43],"commit_mode":"preview"})`. Adapt the frame to the sample. Inspect both `operations` and `issues[].proposed_patch`. The same pass can anchor bars above newly detected students and scan unanchored bars. It preserves old boxes. Look at `tier_b_proposals`, unregistered/missing classes and the original frame for missed students. Never infer a body from a bar. Mark only visible, identifiable students. Follow the canonical body box standard: include visible halo (including faint pale-purple/pale-pink/pale-blue halo dots), hair/headgear, torso/shoe soles, and visible held weapons & protruding gun barrels; strictly exclude `stu_h_bar`, UI mood/reload speech bubbles (green/yellow/red smiley/neutral/angry face bubbles, reload magazine bubbles), damage numbers, buff icons, ground shadows, muzzle flashes/tracers/skill particles, and neighboring teammates. Keep any student whose silhouette remains visible under strong yellow/white skill flashes; delete/omit ONLY when 100% overexposed or opaque-occluded with zero discernible contour.
4. Count visible students and visible student bars independently using `render_inspection_view` with `mode:"som_frame", boxes_override:[], return_mcp_image:true`. Then render the proposed complete frame using `boxes_override`. Pass explicit normalized `crop_items` (up to 36 per page) for the actual candidates. Run `run_auto_assist(task="detect_high_risk_review_targets", params={"frame_indices":[...],"commit_mode":"preview"})` (or pass `boxes_override`) to detect `OVERLAP_CROWDED`, `UI_BUBBLE_NEAR_EDGE`, and `OPENING_OR_FLASH_FRAME` high-risk targets. Inspect crossings and visibility boundaries on adjacent frames. The temporal strip centers on the first stored box and can switch identities.
5. Call `inspect_box_edges` for each saved `box_idx` or supplied `box`. Include `frame_idx`, `sample_id`, and optionally `reference_box`, `zoom` (1..16) or `padding` (0..128). On high-risk or crowded targets, pass `enhanced_view:true` (or explicitly `include_ruler:true`, `include_neighbors:true` / `neighbor_boxes`, `include_ui_alerts:true`, `include_triplet:true`, and optional `adjacent_frame_idx`) to receive the exterior `1 px / 5 px / 10 px` vernier pixel ruler, single-target highlight with pale-gray dashed neighbor isolation, auxiliary UI-bubble alert layer (never drawn on the unmarked raw crop), and 3-panel high-risk audit triplet (`Raw Unmarked | Ruler + Neighbor Isolation + UI Alert Overlay | CLAHE Contrast Enhanced / Adjacent Frame`). Confirm that inline PNGs arrived. Follow the anti-anchoring 4-edge protocol: inspect the unmarked lossless raw crop FIRST to locate all 4 extrema, then audit `T`, `B`, `L`, and `R` independently against the vernier ruler and `delta_xyxy` (`estimate - candidate`), using the CLAHE panel to verify faint halos and dark shoes/barrels. Check passive corner overlap vs forbidden active expansion onto neighbor contours or UI bubble rims. A suggestion can still be wrong. Treat `uncertain` as a request for manual inspection.
6. For a body verify identity separately from outline quality, never actively expand along UI bubble borders or neighbor edges, and require 100% zero-contour evidence before deleting a box under flash or VFX. For a bar demand paired horizontal rims and visible endcaps. An icon row cannot be fixed by simply lengthening the box. Use relative widths only to prioritize checks. Do not guess hidden features or clear a frame on a HUD heuristic. Keep ambiguous cases pending.
7. Run `audit_annotation_coverage(sample_id,frame_indices)` over saved frames and `validate_annotation_batch(sample_id,operations,expected_labels_sha256)` on complete single-frame replacements. Neither writes data. Metrics are computed only for independently confirmed references. Review omitted bodies, duplicates, wrong identities, removed instances, excess bars and suspicious overlaps even if QA reports no errors.
8. With permission use `stage_proposals` for machine suggestions or `manage_review_and_proposals(op="upsert_issues")` for specific corrected proposals. Supply both expected revisions. Submit one open issue per frame, with full merged `proposed_patch` and visual evidence. Do not submit overlapping patches. Reload the list after writing. Only the human UI can resolve a proposal. A stale version, concurrent change or timeout requires re-reading both revisions before retrying.
9. `qa_deterministic_scan` always reads the full saved sample. Set `commit_mode:"preview", scan_hud_pixels:true, step_scan:1`. Check `audited_labeled_frames` and `report.issues`. It does not audit unsaved proposals. Report separately how many frames were inferred, visually checked, staged, confirmed, skipped and left uncertain.

## Evaluate an independent prediction

Use `joint_prelabel` with `{"inference_only":true,"commit_mode":"preview","frame_indices":[43]}`.
This ignores saved boxes and retains empty predictions. For each element in
`independent_predictions`, add `op:"replace_frame_boxes"` and `expand_duplicate_run:false`
only for `validate_annotation_batch`. Never send an evaluation batch to a write tool.
A regular backfill includes existing labels and cannot measure independent recall.

## Special cases

- **Historical backfill**. Run `ground_hp_bars` on existing student boxes in preview first. Also inspect empty frames and frames with fewer bars than visible students. A zero missing-bar count cannot demonstrate full coverage.
- **Smoke and dynamic effects**. Check clear anchors before using `track_boxes_4dof` with `only_classes:["stu_h_bar"]`. Use short segments. Unanchored search uses green seeds and can miss white shields, gray troughs and short fills. Use `seed_points` on a single frame and inspect the original.
- **Unexpected HUD classification**. If a reviewed combat frame was skipped, retry that frame with `skip_non_combat_hud:false`. Compare EX cut-ins, loading, flash and pause separately. Never turn an empty inference into an automatic negative.
- **Export**. Only with explicit authorization, use `export_yolo_dataset` with a nonempty set of bar-complete `sample_ids`, a new output directory, `only_verified:true`, `min_boxes:50` and `excluded_box_policy:"drop_frame"`. Check actual files and class counts. Do not silently synchronize the dataset or register classes.
