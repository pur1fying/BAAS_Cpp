# BAAS 多 Agent 战斗标注交付提示词（直接复制使用）

> 将下方代码块中的 `<...>` 替换为实际本地路径与目标批次后，直接粘贴给 Antigravity（配合 `/swarm`）即可开箱运行。

```markdown
/swarm 请严格按照 `BAAS_Cpp` 仓库内的高效多 Agent 战斗标注流水线（`M4 + OPT-01..22`）对目标战斗数据集执行全量标注（或四边精修），并按 `帧/小时` 统计实测吞吐。

### 1. 环境与目标范围（使用前请替换）
- **`BAAS_Cpp` 仓库路径**：`<BAAS_Cpp_ROOT>`（脚本位于 `<BAAS_Cpp_ROOT>/apps/tools/battle_recorder/python/workflows/m4_swarm/`）
- **Python 环境**：`<BAAS_Cpp_ROOT>/apps/tools/battle_recorder/python/.venv/Scripts/python.exe`
- **目标数据集根目录（全程只读，仅最后由单一写者提交）**：`<BATTLE_ROOT>`（含 `samples/` 与 `yolo_classes.yaml`）
- **独立隔离工作区（所有渲染、edits、outbox 均写于此，严禁写入 `<BATTLE_ROOT>`）**：`<WORK_ROOT>`
- **本次任务类型与目标样本**：
  - 【模式 A：全新未标注视频】使用 `m1_batch_campaign.py` + `m2_battle_driver.py`（`M4 + OPT-22` 默认 `12–16 格/页` 宽留白 `68×44px` + 20% 零改动盲审），样本通配符：`<SAMPLE_GLOB>`
  - 【模式 B：全盘既有 `ai_review.json` 四边精修（推荐通用）】连续视频统一使用 `opt22_polish_driver.py`（兼容全部 5 类流水线与镜像局，默认 `12 格/页` + `68×44px` + 20% 零改动盲审熔断），离散截图使用 `legacy_cvat_driver.py`，目标样本：`<SAMPLE_IDS>`
- **写入模式**：隔离区完成全部标注、独立盲检与终审封盘后，仅由单一写者 `@integrator` 通过本机 live `baas-annotator serve` + `proposal_committer.py --commit` 将结果原子提交至 `ai_review.json`（双 CAS 原地 `upsert_issues`）。

### 2. 必读权威规范与操作手册（开工前先读）
1. 唯一标注语义规范：`<BAAS_Cpp_ROOT>/apps/tools/battle_recorder/python/skill/baas-battle-annotator/SKILL.md`
2. 流水线与 `OPT-01..21` 总手册：`<BAAS_Cpp_ROOT>/apps/tools/battle_recorder/python/workflows/m4_swarm/README.md`
3. 低流量防膨胀红线：`<BAAS_Cpp_ROOT>/apps/tools/battle_recorder/python/workflows/m4_swarm/prompts/OPT21_LOW_BANDWIDTH_SOP.md`
4. 角色提示词卡：`<BAAS_Cpp_ROOT>/apps/tools/battle_recorder/python/workflows/m4_swarm/prompts/{M2_BOOTSTRAP,M3_SEED_TIGHTEN,M1_STEP1B_DELTA_GRID,M1_VERIFY_GRID}_PROMPT.md`

### 3. 核心标注标准红线（零妥协）
1. **角色身体框（`OPT-22` 五必含 + 零悬空）**：紧贴包覆全部可见部分——**浮空光环（含暗底淡蓝/淡紫/淡粉/深灰光环；顶边必须紧贴光环最高像素 `<= 2–3 px`，严禁顶边悬空留白！）、头发/头饰、完整可见尾巴与翅膀（恶魔尾/龙尾/兽尾/羽翼全含，绝不截尾）、全躯干裙摆与鞋底最下像素、以及全部可见手持武器与伸出枪管尖**；严禁主动外扩包入 `#12 stu_h_bar`、UI 表情/换弹气泡白边、伤害数字、buff 图标、地面黑影、枪火/星芒 VFX 及邻近队友；**严禁使用 48/80 宫格审身体框（一律 `12–16 格/页` + `pad=68×44px` + 20% 零改动 `CHK` 盲审熔断）**。
2. **敌方学生 vs 杂兵**：交流会 / PvP / 困难关卡若真实出现敌方 3D 学生须同标准标注（镜像局允许同帧我方 + 敌方双框），杂兵/无人机/炮台/虎丸坦克/离场 Support 严禁标注；**严禁将任何敌方四色装甲血条（红/黄/青/紫 + 恶魔眼）或载具/Boss 柱条标为 `#12 stu_h_bar`**。
3. **`#12 stu_h_bar` 外白框**：必须包覆 `[左白边 .. 右白边]` 完整外框（含残血灰槽、白盾、暗屏条），5/6 槽 FRR 严格守 `<= 68 px`；终局结算无 HUD 过场严禁盲补鬼血条。
4. **零轮廓 `DEL` 底线**：强闪/烟雾下只要原图或 CLAHE 仍可见任意轮廓即须保留，100% 过曝或完全不透明遮挡零轮廓才允许 `drop`（100% 遮挡黑烟帧仅留可见血条，严禁脑补幽灵身体）。
5. **绝对数据安全**：**严禁修改任何 git 仓库源码**；**严禁覆写 `labels.pb` 中任何 `HUMAN_VERIFIED (2)` 或 `HUMAN_SKIP (3)` 帧**；严禁调用人工审核确认接口；跨数据集严禁混用 `cls_id >= 17`（一律按规范 `cls_name` 映射）。

### 4. 多 Agent 编排与 `OPT-21` 低流量防雪崩强制纪律（极重要！）
1. **角色分工**：
   - `pipeline-runner`（纯 CLI，**严禁读图**）：负责所有 `prepare` / `bootstrap` / `finalize` / `merge`、纯 Python 数值不变量全检、以及将抽检帧拼成单张 Q82 合图。
   - `annotator-*`（并发 4–6 路，读图）：按提示词卡精修并运行 `apply`，确保 `OPT-18` `[SIGN?]` 告警清零（`sign_warns = 0`）后交付。
   - `verifier-*`（并发 2 路，读图）：**严格独立盲检**（严禁读 `edits.json` 或初审理由），重点核查 `DEL` 防误删、`OPT-18/19` 告警与枪管/光环，运行 `verify-apply` 后交 `pipeline-runner` 终态化。
   - `supervisor-lite`（一次性短命审核员）：仅在每波汇总后新建 `0 MB` 历史节点，只读 **1 张 `<= 450 KB` 的 Q82 合图** + Python 数值报告，签发 `HD_AUDIT_SEALED_PASS` 后**当场销毁**。
   - `integrator`（纯 CLI，**严禁读图**，唯一写者）：全部封盘后先跑 `proposal_committer.py` dry-run，核验通过后经 live `:8765` 执行 `--commit`（验证 `labels.pb` SHA-256 不变、`overlaps = 0`、`bad_cls = 0`）。
2. **`OPT-21` 强制轮换（杜绝代理上行带宽暴涨至 8+ MB/s！）**：
   - **硬上限**：任意看图子 Agent（`annotator-*` / `verifier-*` / `supervisor`）每完成 **`2–3` 批** 或累计 `read_file` 读图达到 **`15–20` 张**，必须在回报末尾标注 `[ROTATE_NEEDED] (img_reads=N)`；协调者确认产物落盘后**必须立刻 `swarm(action="kill")` 销毁旧节点并 `add` 全新 `0 MB` 历史替代节点**，严禁让单个多模态会话滚雪球超过 80 步！
   - **单合图原则**：所有网格图使用 JPEG Q82–85；临时 `3×/4×` 放大复核必须拼成**单张 Q82 合图（`<= 450 KB`）只读 1 次**，严禁逐张连读十几张零散 PNG！
   - **大批量 API 选项**：若本机配置了 `GEMINI_API_KEY` 且待审页数 `>= 30` 页，优先用 `stateless_vision_batch.py`（`store=False` 单页无状态直调，降流量 `30×–100×`）。

### 5. 最终交付验收标准
- 全局零缺陷门禁：`kf_dup = 0`、`prop_dup = 0`、`bad_cls = 0`、`enemy_hp = 0`、FRR `wide > 68px = 0`、`overlaps = 0`、`labels.pb` 字节零改动。
- 输出完整验收报告与速度统计表（总帧数、总框数、修正前后 `w > h %` 与均宽变化、各阶段实际 `帧/小时` 与最终提交回执路径）。
```
