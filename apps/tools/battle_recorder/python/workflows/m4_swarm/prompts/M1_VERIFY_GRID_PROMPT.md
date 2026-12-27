# 独立盲审复核（红旧青新网格 · 零初审文案防锚定）

> **独立盲审原则**：严禁读取初审 `edits.json` 或初审文案（防锚定），仅基于高清原图与红旧青新叠框独立把关。严禁修改 `<battle-root>` 或 git 仓。

- **视觉图例与审核红线（`OPT-22` 12 格/页宽留白 `68×44px`）**：
  - 每格左上角：`v<编号> f<帧号> <学生>`（`DEL` = 提议删除；`CHK` = **零改动盲审/报警抽检格**，青框即当前框，须同样严格查四边！）。
  - **红色短线** = 修改前旧框（BEFORE）；**青色长线 + 外置稀疏点** = 修改后新框（AFTER，或 `CHK` 当前框）。
  - 审核红线：
    1. 凡 `DEL` 格必须严格核验 100% 零轮廓（或确系误检/杂兵/Support 离场角色/敌方血条）；若强闪/特效下仍有可见发丝/衣缘/轮廓，**必须 `reject`**！
    2. 新框（或 `CHK` 格）若切掉可见**光环、尾巴（恶魔尾/龙尾/兽尾）、翅膀、鞋底、武器枪管尖**，或**顶边悬空 `> 5px` 未紧贴光环 / 四周明显松垮留空地**，或主动框入地面阴影、UI 笑脸/换弹气泡、特效星芒、邻近队友，**必须 `reject`、用 4 位二进制 `partial` 逐边纠偏，或用 `override_body` 直接输出 `[v, dl, dt, dr, db, "依据"]` 修正**！
    3. 对 `CHK` 格发现漏修时，务必使用 `override_body` 直接补修——脚本会自动统计 `CHK` 漏修率，若 `>= 15%` 自动触发 **`BODY_AUDIT_FUSE_TRIPPED`**！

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
