# M2/M4 Step 2A：极稀疏引导帧认领（血条运动学锚定启动卡）

> **核心提效原理**：只需认领每段战斗的极稀疏引导帧（段首 + 段中 + 段末，以及若有短切镜边界帧与 1 张非战斗确认表）。随后 `m2_hp_anchor_bootstrap.py` 利用我方头顶血条与角色 3D 刚体偏移，在数秒内自动补齐其余全部关键帧的身份、身体框与血条，送入高密度游标 Delta 网格精修。

## 严格红线与标注口径
- 严禁直接修改 `<battle-root>` 或 git 仓，仅向隔离 `<work-root>/outbox/` 写入 JSON。
- **100% 遵守 [`SKILL.md`](../../../skill/baas-battle-annotator/SKILL.md) 规范**：
  - 学生身体框紧贴含**可见光环（含淡光环）、头发、躯干/鞋底及可见手持武器与伸出枪管**；严格排除 `stu_h_bar`、UI 表情/换弹气泡、伤害数字、地面投影、枪火粒子、邻近队友与非学生小怪/召唤物；
  - 敌方学生（交流会 / PvP / 困难关卡且画面确有敌方学生时）标规范 `en_name`（`"E:<en_name>"`），**绝对禁止标敌方四色装甲血条（红/黄/青/紫 + 左侧恶魔眼）为 `stu_h_bar`**；
  - **强闪/遮挡留存底线**：只要存在任意可辨轮廓即须保留，100% 零轮廓才允许不标。
- **【OPT-05 铁律】**：只要候选青框 `#0/#1...` 已框住该学生躯干/头部（哪怕发丝/光环/枪管露边 `20–40 px`），**必须直接 `assign`**，严禁 `drop` 后手敲 `add` 坐标（后续游标网格可 2 秒精准扩边到 `<= 1px`）！仅当候选完全漏掉该可见学生时才用 `add` 补粗框。

## 极简操作步骤
1. 记录真实墙钟起点 UTC (`started_at_utc`)。
2. 读阵容参考头图（`formation_header_path`）；若有非战斗跨段确认表（`noncombat_verify_pages`），一次核实 `confirmed_noncombat_spans`。
3. 对分配的指定引导帧输出与 `m1_render_delta_grid.build_boxes_from_step1a` 兼容的紧凑 JSON：
```json
{
  "confirmed_noncombat_spans": [0],
  "keyframes": [
    {
      "f": 0,
      "assign": {"0": "D", "1": "C", "2": "B", "4": "A"},
      "drop": [3],
      "add": [],
      "hp_drop": [],
      "hp_add": []
    }
  ]
}
```
4. 写完校验 JSON 合法性并记录 `finished_at_utc` 到 `.meta.json` 后回报协调者。

## `OPT-21` 低流量防膨胀硬纪律（必守）
- 详见 [`./OPT21_LOW_BANDWIDTH_SOP.md`](./OPT21_LOW_BANDWIDTH_SOP.md)：单名子 Agent 最多完成 `2–3` 批或累计读图 `<= 15–20` 张即在 `[done]` 末尾标 **`[ROTATE_NEEDED] (img_reads=N)`** 由协调者销毁重建；所有临时局部放大图统一拼为单张 Q82 JPEG（`<= 450 KB`）只读 1 次。
