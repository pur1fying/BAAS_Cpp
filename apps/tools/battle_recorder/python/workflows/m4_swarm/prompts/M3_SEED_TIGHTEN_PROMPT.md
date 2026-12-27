# M3/M4（Tight-Seed-First 种子先紧）极速精修指南

> **核心提效原理**：先用 1–2 页游标网格把极稀疏种子帧一次性收紧到 `<= 1px`（Step 3B-Seed），再把精准尺寸的身体 + 光环 + 武器/枪管通过血条刚体锚定传播给其余全部关键帧（Step 3B-Rest），使 70–85% 残余格零改动直接跳过！

## 两步极简执行
1. **Step 3B-Seed（种子先紧，仅 1–2 页网格）**：
   - 严格按 [`./M1_STEP1B_DELTA_GRID_PROMPT.md`](./M1_STEP1B_DELTA_GRID_PROMPT.md)（含 **OPT-06 / OPT-20** 暗背景光环、伸出武器枪管与恶魔尾尖警示）把每张种子帧的身体与血条收紧到 **`<= 1px`** 精度；
   - 写入指定 `<sample_id>__m3_seed_edits.json` + `.meta.json`（含精确 UTC 耗时），回报触发 `m3-bootstrap-rest --m4-gated`。
2. **Step 3B-Rest（残余关键帧极速跳过审阅，仅审非种子帧！）**：
   - 使用收紧后的种子自动生成仅含**非种子关键帧**的 `m3_rest` 网格（严禁重审已收紧的种子帧）；
   - **约 70–85% 身体格与 80%+ 血条格已精准贴合 `<= 1–2px`，严格零输出跳过**！只对确有 `>= 2px` 偏差、露枪管/露光环或 100% 零轮廓的格输出 `[n, dl, dt, dr, db, "依据"]` 或 `[n, "drop", "依据"]`；
   - 写入 `<sample_id>__m3_rest_edits.json` + `.meta.json` 并回报。

## `OPT-21` 低流量防膨胀硬纪律（必守）
- 详见 [`./OPT21_LOW_BANDWIDTH_SOP.md`](./OPT21_LOW_BANDWIDTH_SOP.md)：单名子 Agent 最多完成 `2–3` 批或累计读图 `<= 15–20` 张即在 `[done]` 末尾标 **`[ROTATE_NEEDED] (img_reads=N)`** 由协调者销毁重建；临时放大核验统一拼为单张 Q82 JPEG（`<= 450 KB`）只读 1 次。
