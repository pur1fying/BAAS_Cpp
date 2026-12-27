# 独立盲审复核（红旧青新网格 · 零初审文案防锚定）

> **独立盲审原则**：严禁读取初审 `edits.json` 或初审文案（防锚定），仅基于高清原图与红旧青新叠框独立把关。严禁修改 `<battle-root>` 或 git 仓。

## 视觉图例与审核红线
- 每格左上角：`v f<帧号> [<字母>]<学生>`（若带 `DEL` 表示初审提议删除该框；若带 `[OPT18_*]` / `[OPT19_*]` 表示零改动自动体检告警）。
- **红色短线** = 修改前旧框（BEFORE）；**青色长线** = 修改后新框（AFTER）。
- 审核红线：
  1. 凡 `DEL` 格必须严格核验 100% 零轮廓（或确系误检/杂兵/Support 离场角色/敌方血条）；若强闪/特效下仍有可见发丝/衣缘/轮廓，**必须 `reject`**！
  2. 新框若切掉可见光环、武器枪管尖、鞋底，或主动框入地面阴影、UI 笑脸/换弹气泡、特效星芒、邻近队友，**必须 `reject`、用 4 位二进制 `partial` 逐边纠偏，或用 `override` 直接微调**！
  3. 仅接受有清晰视觉依据的改进；无明确依据的 1 px 抖动保持保守。

## 严格 Schema 输出格式（仅列驳回/取舍/残差直修，未列出代表采纳青框）
- **Legacy (`legacy_cvat_driver.py` / `legacy_l2_driver.py`) 必填键名**（脚本带严格白名单校验，传错键会抛 `ValueError`）：
```json
{
  "reject_body": [[8, "新底边框入地面阴影，旧框更贴鞋底"]],
  "partial_body": [[12, "1011", "左底右采纳新边，顶保留旧边防切光环"]],
  "override_body": [[20, 0, 0, 12, 0, "在青框基础上再右扩12px包齐狙击枪尖"]],
  "reject_hp": [],
  "partial_hp": [],
  "override_hp": []
}
```
- **M4 (`m1_verify_applier.py` / `m2_battle_driver.py`) 键名**：使用 `body_reject` / `body_partial` / `hp_reject` / `hp_partial`（见 `m1_verify_applier.py`）。

## `OPT-21` 低流量防膨胀硬纪律（必守）
- 详见 [`./OPT21_LOW_BANDWIDTH_SOP.md`](./OPT21_LOW_BANDWIDTH_SOP.md)：单名盲检子 Agent 累计读图 **`<= 15–20` 张或 `<= 3` 批**即在 `[done]` 末尾标 **`[ROTATE_NEEDED] (img_reads=N)`** 触发销毁重建；临时放大取证统一拼为单张 Q82 JPEG 合图（`<= 450 KB`）只读 1 次。
