# BAAS 批量多 Agent 自动标注流水线（Antigravity `run_workflow` & `M4 Swarm`）

> **推荐高吞吐生产流水线（`20×–60×` 提效，`OPT-01..21`）**：
> - 若需对大批量 30fps 新战斗视频或历史/Legacy 数据执行高速多 Agent 标注（单路 `6,000–14,800 帧/小时`，含 `OPT-20` 宽武器枪管留白与 `OPT-21` 低流量阅后即焚轮换/无状态 API 批处理），请直接使用 [`./m4_swarm/README.md`](./m4_swarm/README.md) 与开箱即用交付提示词 [`./m4_swarm/HANDOFF_PROMPT.md`](./m4_swarm/HANDOFF_PROMPT.md)。
> - 下方保留原有的逐帧 `run_workflow` 审计流水线（`batch_annotate_workflow.py` / `batch_pipeline_helper.py`）用于小规模单帧精审参考。

本目录提供一套基于 Antigravity `run_workflow` 原语与离线确定性 CLI 助手的可复用批量标注流水线，用于对 `Pur1fy/BAAS-Dataset` 战斗录制样本进行分层视觉复核、独立盲审与单点安全合入。

> **安全红线**：
> - 流水线**永远不写 `labels.pb`**，仅通过 `manage_review_and_proposals(op="upsert_issues")` 将合并后的单帧提案（`replace_frame_boxes`, `expand_duplicate_run: false`）原子提交到 `ai_review.json`，等待人工在 Tauri 标注台审核通过。
> - 严禁修改任何 `HUMAN_VERIFIED (2)` 或 `HUMAN_SKIP (3)` 保护帧（Stage 0 自动剔除，Stage 3 合入前再次核对磁盘 `label_source` 双重拦截）。
> - 本目录**刻意不放置** `workflow.json`，参数校验在 `batch_annotate_workflow.py` 内部完成。

---

## 1. 四阶段流水线架构

```mermaid
flowchart TD
    S0["Stage 0: Triage & Offline Render (0 LLM)\nbatch_pipeline_helper.py plan"] --> DR{"dry_run=True?"}
    DR -- "是" --> END0["输出分桶/分片计划并退出\n(0 LLM 消耗, 0 写入)"]
    DR -- "否" --> S1A["Stage 1A: Green 快筛波次\n24格联系表 · model=flash"]
    S1A --> ESC{"存在升级帧?"}
    ESC -- "是" --> RE["helper render-escalated\n补渲全图 + 4x 三联图"]
    RE --> S1B
    ESC -- "否" --> S1B
    S1B["Stage 1B: Red/Yellow/Escalated 精修波次\n原图 + 叠加图 + 1/5/10px 游标/CLAHE 三联图\n每片完成立即原子写 outbox/*.jsonl"] --> S2SEL["helper select-verify\n100% DEL / >6px / 增删改类 / uncertain\n+ 红桶 pass 分层抽检 (零初审文案防锚定)"]
    S2SEL --> S2["Stage 2: Independent Cross-Verifier 波次\n独立盲审 · 立即写 verified/*.jsonl"]
    S2 --> S3["Stage 3: Single-Writer Merge & QA Gate\nhelper merge [--commit]\n裁决 + 保护帧重检 + audit_frames(validate=True)\n+ Daemon Proxy / FileLock 原子写入 + QA 扫描"]
    S1B -. "BudgetExceeded" .-> S3
    S2 -. "BudgetExceeded" .-> S3
    S3 --> OUT["输出 summary.json + report.md"]
```

### 目录文件说明

- [`batch_pipeline_helper.py`](./batch_pipeline_helper.py)：运行在 `battle_recorder/python/.venv` 下的确定性 JSON CLI（提供 `plan`、`render-escalated`、`select-verify`、`merge` 四个子命令）。
- [`batch_annotate_workflow.py`](./batch_annotate_workflow.py)：Antigravity `run_workflow` 入口脚本（仅依赖 Python 标准库与 `run_workflow` 内置原语，通过 `asyncio.create_subprocess_exec` 异步调用 helper）。

---

## 2. `run_workflow` 全部 `Args` 参数说明

| 参数名 | 类型 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `battle_root` | `string` | **必填** | 数据集根目录（含 `samples/` 与 `yolo_classes.yaml`），例如 `D:/github/datasets/baas_autofight_v2` |
| `sample_ids` | `string[] \| string \| null` | `null` | 指定样本 ID 列表（或逗号分隔字符串）；省略则自动发现本地已缓存 MCAP 的样本 |
| `filter_state` | `string \| null` | `null` | 当 `sample_ids` 省略时按 `workflow_state` 过滤（如 `raw`、`prelabeled`、`annotating`） |
| `work_dir` | `string \| null` | 自动生成 | 流水线离线产物与断点续跑目录（默认落在 `%LOCALAPPDATA%/baas-battle-annotator/workflow_runs/`，严禁写入 `battle_root`） |
| `annotator_python` | `string \| null` | 自动探测 `.venv` | 用于执行 `batch_pipeline_helper.py` 的 `.venv` Python 路径 |
| `helper_path` | `string \| null` | 自动探测同目录 | `batch_pipeline_helper.py` 的绝对路径 |
| `skill_path` | `string \| null` | 自动探测 `SKILL.md` | 附带给视觉 Agent 参考的 `baas-battle-annotator/SKILL.md` 路径 |
| `run_prelabel` | `boolean` | `false` | 开启后 Stage 0 仅对非保护帧以 `commit_mode="preview"` 运行 `joint_prelabel` 获取候选框，绝不改写 `labels.pb` |
| `frame_limit_per_sample` | `integer \| null` | `null` | 每样本最大去重抽帧上限（默认均匀覆盖全段含首帧 `f=0`，适合小批量试跑） |
| `max_concurrency` | `integer` | `4` | 每波次并行运行的 Agent 上限 |
| `shard_max_frames` | `integer` | `180` | 单个 Green 分片的最大帧数上限（按样本边界切分） |
| `green_tile_count` | `integer` | `24` | 每张 Green 联系表拼图容纳的帧格数 |
| `green_model` | `string` | `"flash"` | Stage 1A Green 快筛模型档位（`inherit` / `flash_lite` / `flash` / `pro`） |
| `precision_model` | `string` | `"inherit"` | Stage 1B Red/Yellow/Escalated 精修模型档位 |
| `verifier_model` | `string` | `"inherit"` | Stage 2 独立盲审复核模型档位 |
| `verify_pass_sample_rate` | `number` | `0.15` | 对红桶初审 `pass` 帧的确定性分层抽检比例（`0.0..1.0`） |
| `max_tokens` | `integer` | `8000000` | `with_budget` 总 Token 上限（包含 `cache_read_tokens`） |
| `max_agents` | `integer` | `64` | `with_budget` 最大独立 Agent 数量上限 |
| `max_seconds` | `integer` | `7200` | `with_budget` 最大墙钟运行秒数上限 |
| `resume` | `boolean` | `true` | 断点续跑：自动跳过已有完整合法 `outbox/<shard_id>.jsonl` 或 `verified/<verify_shard_id>.jsonl` 的分片 |
| `dry_run` | `boolean` | `false` | 为 `true` 时仅执行 Stage 0 分桶与渲染，输出计划后直接退出（0 LLM 消耗、0 数据集写入） |
| `commit_proposals` | `boolean` | `true` | Stage 3 是否将通过门禁的单帧提案提交到 `ai_review.json`（`false` 时仅生成 `summary.json` 与 `report.md`） |

---

## 3. `run_workflow` 调用模板

### 模板 A：零消耗预检试跑（`dry_run=true`）

先对单个样本做 12 帧分诊与静态图渲染预演，检查分桶、联系表、三联图与预计 Agent 数量：

```json
{
  "ScriptPath": "D:/github/BAAS_Cpp/apps/tools/battle_recorder/python/workflows/batch_annotate_workflow.py",
  "Description": "BAAS 批量标注 Stage 0 预检试跑 (dry_run)",
  "Args": {
    "battle_root": "D:/github/datasets/baas_autofight_v2",
    "sample_ids": ["20261224_cn_nemu_normal_ch_m3_40s_30fps"],
    "work_dir": "D:/tmp/baas_wf_dryrun_m3",
    "frame_limit_per_sample": 12,
    "dry_run": true
  }
}
```

### 模板 B：单样本小批量只读汇总（不写回 `ai_review.json`）

跑完 4 阶段视觉审计与盲审，仅产出 `summary.json` 与 `report.md` 供人工审阅质量：

```json
{
  "ScriptPath": "D:/github/BAAS_Cpp/apps/tools/battle_recorder/python/workflows/batch_annotate_workflow.py",
  "Description": "BAAS 单样本 12 帧全流程质检（仅出报告不提交）",
  "Args": {
    "battle_root": "D:/github/datasets/baas_autofight_v2",
    "sample_ids": ["20261224_cn_nemu_normal_ch_m3_40s_30fps"],
    "work_dir": "D:/tmp/baas_wf_trial_m3",
    "frame_limit_per_sample": 12,
    "max_concurrency": 4,
    "green_model": "flash",
    "precision_model": "inherit",
    "verifier_model": "inherit",
    "commit_proposals": false
  }
}
```

### 模板 C：多样本批量正式提交提案（含预标 + 预算限制）

```json
{
  "ScriptPath": "D:/github/BAAS_Cpp/apps/tools/battle_recorder/python/workflows/batch_annotate_workflow.py",
  "Description": "BAAS 多样本批量视觉审计与提案提交",
  "Args": {
    "battle_root": "D:/github/datasets/baas_autofight_v2",
    "filter_state": "prelabeled",
    "work_dir": "D:/tmp/baas_wf_batch_20261226",
    "run_prelabel": false,
    "max_concurrency": 4,
    "shard_max_frames": 180,
    "green_tile_count": 24,
    "verify_pass_sample_rate": 0.15,
    "max_tokens": 8000000,
    "max_agents": 64,
    "max_seconds": 7200,
    "resume": true,
    "commit_proposals": true
  }
}
```

### 模板 D：预算耗尽或单分片失败后的断点续跑

直接复用同一个 `work_dir` 并将 `resume` 保持为 `true` 再次触发即可：已完成且落盘的 `outbox/*.jsonl` 与 `verified/*.jsonl` 会被自动标记为 `done` 跳过，仅重跑未完成分片。

---

## 4. 离线 CLI 助手独立调用参考

在 `D:/github/BAAS_Cpp/apps/tools/battle_recorder/python` 目录下可直接用 `.venv` 手动调试各子命令：

```powershell
# Stage 0 分诊与离线渲染（只读）
.\.venv\Scripts\python.exe workflows\batch_pipeline_helper.py plan `
  --battle-root D:\github\datasets\baas_autofight_v2 `
  --work-dir D:\tmp\wf_check `
  --samples 20261224_cn_nemu_normal_ch_m3_40s_30fps `
  --frame-limit-per-sample 12

# 按需补渲 Green 升级帧
.\.venv\Scripts\python.exe workflows\batch_pipeline_helper.py render-escalated `
  --work-dir D:\tmp\wf_check `
  --escalated-json D:\tmp\wf_check\escalated_frames.json

# 生成零初审文案的 Stage 2 交叉复核分片
.\.venv\Scripts\python.exe workflows\batch_pipeline_helper.py select-verify `
  --work-dir D:\tmp\wf_check `
  --verify-pass-sample-rate 0.15

# 单点合入（去掉 --commit 则为 dry-run 汇总）
.\.venv\Scripts\python.exe workflows\batch_pipeline_helper.py merge `
  --work-dir D:\tmp\wf_check `
  --commit
```

---

## 5. 交流会 / PvP 敌方学生与镜像局支持

当样本 `metadata.yaml` 配置了可选 `baas.enemy_formation`，或 `battle_type` 属于 `scrimmage` / `pvp` / `tactical_challenge` / `arena` / `hard_task`，或 `scene_tags` 含 `scrimmage` / `student_bosses` / `pvp` / `tactical_challenge` / `enemy_students` 时，流水线自动启用敌方学生模式（`has_enemy_students=true`）：

- **敌方 3D 学生身体同标**：敌方学生 3D 身体按规范 SchaleDB `en_name` 同标准标注（含光环、手持武器与长枪管）；镜像局允许同帧存在最多 **2 个非重叠同类框**（我方 + 敌方）；非学生杂兵/无人机/炮台/召唤物仍严禁标注。
- **严禁标敌方 4 色装甲血条**：敌方头顶血条按装甲区分 4 色（轻甲红、重甲黄、特殊甲青如千年 `Aris`、弹力甲紫）且左侧带深蓝圆形恶魔眼徽标，严禁标为 `#12 stu_h_bar`。
- **分诊不误杀干净交流会帧**：`has_enemy_students=true` 下，例如 `4` 条我方血条 + `9` 个学生身体（4 我方 + 5 敌方）的干净帧保持留在 **Green** 桶，不再因 `bars != bodies` 被全部打入黄桶；一旦 `bars > len(ally_mains)`（例如出现 `5` 条血条，疑似误标敌方装甲血条），会立即触发 `BAR_BODY_COUNT_MISMATCH` + `EXCESS_HP_BARS_SUSPECT_ENEMY` 提级进入 **Red** 桶并渲染 4x 三联图复核。

---

## 6. 排查要点

1. **`labels.pb` 冲突或只读保护**：若日志中出现 `skipped_protected > 0`，说明对应帧在磁盘上已为 `HUMAN_VERIFIED (2)` 或 `HUMAN_SKIP (3)`，流水线已按红线跳过并保留人工真值。
2. **与 Tauri 标注台实时联动**：若本机已启动 `baas-annotator serve --battle-root <同目录>`，`merge --commit` 会自动探测 `.annotator_daemon.json` 并通过 Daemon HTTP `/mcp` 代理提交，Tauri UI 实时收到 WebSocket `review_updated` 推送；未启动 Daemon 时自动回退本地 `FileLock` + 双重 SHA-256 CAS。
3. **`BudgetExceeded` 提前终止**：`total_tokens` 包含 `cache_read_tokens`；即使触发预算上限，已完成分片均已落盘，Stage 3 仍会正常汇总并输出 `report.md`，调高 `max_tokens` 或复用同一 `work_dir` 续跑即可。
4. **单分片校验隔离**：若某帧输出坐标越界或包含未注册类别，`audit_frames(..., validate=True)` 会将其单独隔离到 `summary.json` 的 `rejected_frames`，不会连坐整批其余正常帧。
