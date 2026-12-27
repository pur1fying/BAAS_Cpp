# BAAS 高效多 Agent 战斗标注流水线（`M4 + Legacy L1/L2 + OPT-01..22`）

本目录是经 **128,000+ 去重净帧 / 860,000+ 标注框** 生产压测验证的高效多 Agent 标注工具套件（相较基线 `batch_annotate_workflow.py` `~150–400 帧/小时` 提效 **`20×–60×`**，单路端到端稳定达 **`6,000–14,800 帧/小时`**，6 路并行达 **`35,000–70,000+ 帧/小时`**）。

- **权威标注规范（唯一语义来源）**：[`../../skill/baas-battle-annotator/SKILL.md`](../../skill/baas-battle-annotator/SKILL.md)
- **开箱即用交付提示词（直接复制给协作者 / AI Swarm）**：[`./HANDOFF_PROMPT.md`](./HANDOFF_PROMPT.md)
- **低流量防膨胀操作红线（必读）**：[`./prompts/OPT21_LOW_BANDWIDTH_SOP.md`](./prompts/OPT21_LOW_BANDWIDTH_SOP.md)

---

## 1. 环境准备与零硬编码参数约定

本目录所有脚本均自动探测当前仓库的 `apps/tools/battle_recorder/python` 环境（无任何本机绝对路径硬编码），在 `apps/tools/battle_recorder/python` 目录安装好 `uv` 依赖后即可直接运行：

```powershell
# PowerShell 环境变量示例（所有脚本亦支持显式 CLI 参数覆盖）
$PY   = "<BAAS_Cpp>\apps\tools\battle_recorder\python\.venv\Scripts\python.exe"
$M4   = "<BAAS_Cpp>\apps\tools\battle_recorder\python\workflows\m4_swarm"
$env:BAAS_BATTLE_ROOT    = "<path-to-dataset-root>"   # 含 samples/ 与 yolo_classes.yaml（全程只读）
$env:BAAS_WORK_ROOT      = "<path-to-isolated-work>"  # 所有中间渲染、edits、outbox 均写于此（严禁写入 dataset）
# 可选：若本地有类无关冷启动检测权重（如 189 类 YOLO ONNX），可配置以加速 Stage 0；未配置时自动降级为血条下方候选，不报错
# $env:BAAS_COLD_START_ONNX = "<path-to-cold-start-best.onnx>"
```

### 绝对安全红线
1. **数据集目录全程只读**：除最终由单一写者运行 `proposal_committer.py --commit`（或官方 MCP）外，所有准备/渲染/传播脚本对 `BAAS_BATTLE_ROOT` 100% 只读。
2. **严禁覆写人工真值**：绝不修改 `labels.pb` 中 `HUMAN_VERIFIED (2)` 或 `HUMAN_SKIP (3)` 帧；`proposal_committer.py` 内置写入前后 `labels.pb` SHA-256 字节不变断言、双 CAS（`expected_review_sha256` + `expected_labels_sha256`）、同帧原地 `upsert_issues` 防重叠与提交前自动备份。
3. **跨词表严禁混用 `cls_id`**：不同数据集根的 `yolo_classes.yaml`（`17+` 追加区）可能顺序不同，一律以规范 SchaleDB `en_name`（`cls_name`）为准按名映射。
4. **编码规范**：所有 JSON / JSONL / Markdown 产物统一 UTF-8（无 BOM）+ LF。

---

## 2. 两条生产流水线速查

### 流水线 A：全新未标注视频战斗（`M4 + OPT-01..21`）
适用于新采集的 30fps MCAP 战斗录制（含 3/4 槽常规、5/6 槽 FRR 制约解除决战、含敌方学生的交流会 / PvP）：

```powershell
$SID = "<sample_id>"
$MID = "M4_prod"
$env:BAAS_OPT20_WIDE_PAD = "1"   # 强烈建议开启：48/32px 宽武器留白，确保长枪管完整入镜

# Step 0: 多进程切镜分段 + 稀疏引导帧规划 + 非战斗跨段确认图
& $PY "$M4\m1_batch_campaign.py" --battle-root $env:BAAS_BATTLE_ROOT --work-root $env:BAAS_WORK_ROOT --method-id $MID --sample-glob "$SID" --workers 8
# -> 标注员按 prompts/M2_BOOTSTRAP_PROMPT.md 认领极稀疏引导帧 -> <work-root>/outbox/$MID/<sid>__m2_sXX_boot.json

# Step 1: 种子先紧网格 (1-2 页)
& $PY "$M4\m2_battle_driver.py" m3-seed-grid --sample-id $SID --battle-root $env:BAAS_BATTLE_ROOT --work-root $env:BAAS_WORK_ROOT --method-id $MID
# -> 标注员按 prompts/M3_SEED_TIGHTEN_PROMPT.md 精修种子 -> <sid>__m3_seed_edits.json

# Step 2: 紧种子血条运动学锚定 + M4 分层残余网格 (--m4-gated 启用 OPT-17 干净血条自动放行 + 15% 隐式盲审熔断)
& $PY "$M4\m2_battle_driver.py" m3-bootstrap-rest --sample-id $SID --battle-root $env:BAAS_BATTLE_ROOT --work-root $env:BAAS_WORK_ROOT --method-id $MID --m4-gated
# -> 标注员按 prompts/M1_STEP1B_DELTA_GRID_PROMPT.md 输出非零偏移 -> <sid>__m3_rest_edits.json

# Step 3: 红旧青新独立盲审网格 + OPT-18/19 零改动全量体检 + M4-3 熔断器
& $PY "$M4\m2_battle_driver.py" m3-make-verify --sample-id $SID --battle-root $env:BAAS_BATTLE_ROOT --work-root $env:BAAS_WORK_ROOT --method-id $MID
# (若 m4_audit_fuse 触发 FUSE_TRIPPED_FALLBACK_TO_FULL_M3_HP，去掉 --m4-gated 重跑 Step 2)
# -> 独立盲检员按 prompts/M1_VERIFY_GRID_PROMPT.md 输出 <work-root>/verified/$MID/<sid>__m3_verify_verdicts.json

# Step 4: 8 进程双向 4DoF 传播 + OPT-16/18C/18D/18E 护栏 + 输出 outbox JSONL 与监督抽检包
& $PY "$M4\m2_battle_driver.py" m3-finalize --sample-id $SID --battle-root $env:BAAS_BATTLE_ROOT --work-root $env:BAAS_WORK_ROOT --method-id $MID --workers 8
```

### 流水线 B：历史/已有 `ai_review.json` 批量修正（Track L1 离散帧 / Track L2 连续视频）
适用于按新标准（如补齐角色武器/枪管/光环、去漂移、补齐血条）批量修正既有数据：

```powershell
# Track L1（离散非连续截图，6-Shard 并发，零跨帧追踪）
& $PY "$M4\legacy_cvat_driver.py" prepare --battle-root $env:BAAS_BATTLE_ROOT --out-root "$env:BAAS_WORK_ROOT\legacy_fix"
& $PY "$M4\legacy_cvat_driver.py" apply --shard S0 --edits "$env:BAAS_WORK_ROOT\legacy_fix\l1_cvat\S0\edits.json" --battle-root $env:BAAS_BATTLE_ROOT --out-root "$env:BAAS_WORK_ROOT\legacy_fix"
& $PY "$M4\legacy_cvat_driver.py" verify-apply --shard S0 --verdicts "$env:BAAS_WORK_ROOT\legacy_fix\l1_cvat\S0\verdicts.json" --battle-root $env:BAAS_BATTLE_ROOT --out-root "$env:BAAS_WORK_ROOT\legacy_fix"
& $PY "$M4\legacy_cvat_driver.py" merge --battle-root $env:BAAS_BATTLE_ROOT --out-root "$env:BAAS_WORK_ROOT\legacy_fix"

# Track L2（30fps 连续视频 --seed-from-ai-review，~20x 关键帧压缩 + 混合 Delta/绝对插值）
& $PY "$M4\legacy_l2_driver.py" prepare --sample-id $SID --battle-root $env:BAAS_BATTLE_ROOT --out-root "$env:BAAS_WORK_ROOT\legacy_fix" --min-kf-gap 12
& $PY "$M4\legacy_l2_driver.py" apply --sample-id $SID --edits "...\edits.json" --battle-root $env:BAAS_BATTLE_ROOT --out-root "$env:BAAS_WORK_ROOT\legacy_fix"
& $PY "$M4\legacy_l2_driver.py" verify-apply --sample-id $SID --verdicts "...\verdicts.json" --battle-root $env:BAAS_BATTLE_ROOT --out-root "$env:BAAS_WORK_ROOT\legacy_fix"
& $PY "$M4\legacy_l2_driver.py" finalize --sample-id $SID --battle-root $env:BAAS_BATTLE_ROOT --out-root "$env:BAAS_WORK_ROOT\legacy_fix"
```

### 流水线 C：全盘通用 `OPT-22` 既有数据四边精修（`opt22_polish_driver.py`，覆盖全部 5 类旧/新批次 + 镜像局）
适用于对任意既有 `ai_review.json`（`M3_tight_seed` / `M2_hp_anchor` / `skc_m4_v1` / `e_cross_repair_v1` / `legacy_fix_v1`，含交流会/PvP 镜像局与 FRR 6 槽）一键执行 **`4×3 = 12 格/页` 宽留白（`68×44px`）四边精修 + 20% 零改动盲审熔断 + 平滑帧间传播**：

```powershell
& $PY "$M4\opt22_polish_driver.py" prepare --sample-id $SID --battle-root $env:BAAS_BATTLE_ROOT --out-root "$env:BAAS_WORK_ROOT\opt22_polish" --stride 20 --min-kf-gap 10
& $PY "$M4\opt22_polish_driver.py" apply --sample-id $SID --edits "$env:BAAS_WORK_ROOT\opt22_polish\$SID\edits.json" --battle-root $env:BAAS_BATTLE_ROOT --out-root "$env:BAAS_WORK_ROOT\opt22_polish"
& $PY "$M4\opt22_polish_driver.py" verify-apply --sample-id $SID --verdicts "$env:BAAS_WORK_ROOT\opt22_polish\$SID\verdicts.json" --out-root "$env:BAAS_WORK_ROOT\opt22_polish"
& $PY "$M4\opt22_polish_driver.py" finalize --sample-id $SID --battle-root $env:BAAS_BATTLE_ROOT --out-root "$env:BAAS_WORK_ROOT\opt22_polish"
```

### 统一单点安全落盘（`proposal_committer.py`）与 ModelScope 断点续传推送（`ms_bulk_push.py`）
```powershell
# 1) 启动本机 baas-annotator 守护进程（或连已运行的 8765）
# uv run --project <BAAS_Cpp>/apps/tools/battle_recorder/python baas-annotator serve --battle-root $env:BAAS_BATTLE_ROOT --port 8765

# 2) Dry-run 预检（0 写入）
& $PY "$M4\proposal_committer.py" --battle-root $env:BAAS_BATTLE_ROOT --sample-id $SID --jsonl "<final.jsonl>"

# 3) 验收通过后正式双 CAS 原地提交（严守 labels.pb 0 字节覆写、0 重叠、自动备份）
& $PY "$M4\proposal_committer.py" --battle-root $env:BAAS_BATTLE_ROOT --sample-id $SID --jsonl "<final.jsonl>" --commit --backup-root "$env:BAAS_WORK_ROOT\commit_backups"

# 4) 合并多盘数据集推送到 ModelScope（默认只读 dry-run；--commit 执行断点续传分批上传，自动跳过远端已匹配的 .mcap）
& $PY "$M4\ms_bulk_push.py" --battle-root "<merged-battle-root>"
& $PY "$M4\ms_bulk_push.py" --battle-root "<merged-battle-root>" --commit --receipt "<push_receipt.json>"
```

### 可选无状态低流量批处理（`OPT-21` `stateless_vision_batch.py`）
当本地有 `GEMINI_API_KEY` 且批量页数 `>= 30` 页时，可直接单页无状态调用 Gemini Interactions API（`model="gemini-helium", store=False`，**0 字节历史图片重传，上行降 `30×–100×`**）：
```powershell
& $PY "$M4\stateless_vision_batch.py" --mode legacy-body --input-dir "<sample-dir>" --out "<edits.json>" --dry-run
& $PY "$M4\stateless_vision_batch.py" --mode legacy-body --input-dir "<sample-dir>" --out "<edits.json>" --workers 4 --jpeg-quality 82
```

---

## 3. 多 Agent Swarm 角色分工与 `OPT-21` 低流量防膨胀纪律

| 角色 | 职责 | 读图权限 | 生命周期纪律（`OPT-21`） |
| --- | --- | :---: | --- |
| **`coordinator`** | 派单、维护轮换、裁决争议、触发落盘 | 尽量不读 | 纯文本调度，每轮大波次后建议 `/compact` |
| **`annotator-*` (×4–6)** | 认领引导帧 + Delta Grid 精修 + 跑 `apply` 核实 `sign_warns=0` | 读图 | **硬上限：`2–3` 批或 `<= 15–20` 图**，达标报 `[ROTATE_NEEDED]`，协调者立即 `kill` 并新建 `0 MB` 替代节点 |
| **`verifier-*` (×2)** | 独立盲检（严禁读 `edits.json`）+ 跑 `verify-apply` | 读图 | 同上 **`2–3` 批 / `<= 15–20` 图** 阅后即焚轮换 |
| **`supervisor-lite`** | 审单张 Q82 合图（`<= 450 KB`）+ 审核 Python 汇总的不变量门禁 | 仅 1 张合图 | **极短命一次性节点**，每波审完 1 张合图立即 `kill` |
| **`pipeline-runner`** | 跑 `prepare` / `bootstrap` / `finalize` / `merge` / 数值体检与拼合图 | **严禁读图 (0)** | 纯 CLI 轻量常驻（`< 2 MB`） |
| **`integrator`** | 唯一合法数据集写者（先 dry-run，验收后拉起 `:8765` 执行双 CAS 提交） | **严禁读图 (0)** | 纯 CLI 轻量常驻（`< 2 MB`） |

---

## 4. `OPT-01..21` 优化全清单

| 编号 | 模块 | 核心机制与实测收益 |
| --- | --- | --- |
| **OPT-01..03** | `m1_stage0_prepare.py` | 嵌套子框 NMS、平滑段步长放宽、`>20f` 非战斗段每 13f 内部探针、`COMBAT_HUD_DIM` 0.20× 暗屏保护（防止 EX 瞄准被误判为非战斗）。 |
| **OPT-05 / 06 / 07v2** | `m1_render_delta_grid.py` / `m1_propagate_and_audit.py` | 外置零遮挡游标刻度；暗底光环/斜伸枪口/尾尖防误裁提示；8 进程 50f 子块双向 4DoF 追踪。 |
| **OPT-09C/D / 12..15D** | `m2_hp_anchor_bootstrap.py` / `m1_propagate_and_audit.py` | 并行血条刚体运动学锚定；EX 尾帧恢复；黑屏/厚白盾保护（`conf=0.62`）；龙门遮挡高度线性插值；5/6 槽 FRR 自动关闭 `M4-A` 盲放行。 |
| **OPT-16 / 16B** | `m1_propagate_and_audit.py` | 端点校验宽度防膨胀钳位（FRR `w<=68px`）；单间隔血条数上限护栏。 |
| **OPT-17** | `m1_render_delta_grid.py` | `M4-A` 严格我方酸橙绿 BGR+HSV + `snap_hp_bar_in_roi` 自洽双检（`IoU>=0.55 & err<=2px`），拦截青色激光与橙色图标假绿条。 |
| **OPT-18 / 18C / 18D / 18E** | `m1_verify_grid.py` / `m2_battle_driver.py` / `m1_propagate_and_audit.py` | 全 KF 零改动 HP 像素自检注入、40 格/页 Q92 `verify_hp`、中文方向词与 `[dl,dt,dr,db]` 符号矛盾检查器 `[SIGN?]`、传播宽缩/膨胀护栏、残血左偏不对称护栏、FRR `<=68px` 护栏（KF HP 偏移率 **`4.53% → 0.10%`, `-97.8%`**）。 |
| **OPT-19** | `m1_verify_grid.py` / `legacy_*_driver.py` | `<0.2s` 全 KF 零改动身体自检（`[OPT19_NOHP]` 仅限我方、`[OPT19_TINY]`、`[OPT19_SPIKE]`），补齐零改动漏检盲区。 |
| **OPT-20** | `m1_render_delta_grid.py` / `legacy_*_driver.py` | 宽武器留白 `pad_x=48, pad_y=32`（`±40px` 游标尺）确保狙击枪/轨道炮/发射器完整入镜；L2 混合平滑 Delta / `>30px` 绝对坐标插值；同类唯一最近邻回退（`<=90px`）；精确 `_is_true_hp_dup`（`IoU>=0.70` 或 `IoU>=0.65 & |dyc|<=2px`）；`verdicts.json` 严格键名白名单 + `override_body/hp` 残差直修。 |
| **OPT-21** | `prompts/OPT21_LOW_BANDWIDTH_SOP.md` / `stateless_vision_batch.py` | **防上下文雪球低流量规程**：看图子 Agent `2–3` 批 / `<=15–20` 图阅后即焚轮换（`10×–20×` 降流）、Q82 单合图 `<=450 KB`、无状态 `google-genai` `store=False` 批处理脚本（`30×–100×` 降流至 `<100 KB/s`）。 |
| **OPT-22** | `opt22_body_audit.py` / `opt22_polish_driver.py` / `m1_render_delta_grid.py` / `m1_verify_grid.py` | **高清低密度宽留白四边精修 + `ZERO_EDIT` 盲审熔断**：彻底废除 48/80 宫格身体图，统一升级为 `4×3 = 12 格/页`（上限 `16 格/页`，`380×340 px`）+ 宽留白 `pad_x=68, pad_y=44`（`±60px` 刻度），完整覆盖恶魔/龙/兽尾、光环紧贴零悬空、鞋底、翅膀与长枪管；新增高精度时序/宽缩水/结构血条体检 + `20%` 未改动格盲审 `CHK` 注入与 `>= 15%` Body-Audit 熔断器；`opt22_polish_driver.py` 兼容全盘 5 类流水线与镜像局。 |
