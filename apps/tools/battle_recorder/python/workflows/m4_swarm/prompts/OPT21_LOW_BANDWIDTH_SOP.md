# `OPT-21` 多 Agent 同步标注低流量防膨胀操作红线（强制执行）

> **背景**：长生命周期有状态多模态子 Agent 连续读入上百张高清图后，会话上下文会膨胀至 `30–56 MB`，每次工具调用均重传全部历史图片字节（导致代理上行飙至 `7.8–9.2 MB/s`）。所有多 Agent 同步标注流程必须严格遵守以下 4 条硬纪律：

1. **短生命周期“阅后即焚”硬上限（`10×–20×` 降流）**
   - 任意看图子 Agent（`annotator-*` / `verifier-*` / `supervisor`）满足以下**任一条件**即必须轮换：
     - 完成 **`2–3` 批次**（或 `2` 个 Shard）；
     - 累计 `read_file` 读图 **`15–20` 张**；
     - 步数达到 **`<= 80` 步** 或会话文件 **`>= 12–15 MB`**。
   - 子 Agent 达标后在 `[done]` 回报末尾注明 **`[ROTATE_NEEDED] (img_reads=N)`**；协调者确认产物已安全落盘隔离工作区 `<work-root>` 后立即 `swarm(action="kill")` 销毁旧节点，并 `add` 全新 `0 MB` 历史替代节点（如 `annotator-w1-r2`）。
   - 纯文本 / 纯 CLI 节点（`integrator`、`pipeline-runner`、`monitor`）严禁读图（`img_reads == 0`），可安全常驻。

2. **单次合图与 JPEG Q82–85 瘦身（`3×–6×` 单图降流）**
   - 所有批量审阅网格统一保存为 **JPEG `quality=82..85, optimize=True`**，禁止用无压缩 PNG 做批量读图页。
   - 临时 `3×/4×` 局部放大复核**必须用 Python 拼成单张合图（目标 `<= 450 KB`）只读 1 次**，严禁连续 `read_file` 10–20 张零散小 PNG！
   - 监督员终审：数值/不变量校验 100% 由纯 Python 脚本跑完（`0 KB` 图片流量）；视觉抽检合并为单张 Q82 合图（`<= 450 KB`），由全新 `0 MB` 历史的短命 `supervisor-lite` 审完即销毁。

3. **大批量首选无状态 Gemini API 脚本（`30×–100×` 降流至 `< 100 KB/s`）**
   - 当待标批次 `>= 5` 批（`>= 30` 页 Delta Grid）且本地具备 `GEMINI_API_KEY` 时，优先使用 [`../stateless_vision_batch.py`](../stateless_vision_batch.py)（基于 `google-genai` `client.interactions.create(model="gemini-helium", store=False, ...)`）：单次请求仅发当前 1 页 Q82 JPEG + 提示词，**0 字节历史图片上下文重传**，直接输出符合 Schema 的 JSON 供 `apply` / `verify-apply` 消费。

4. **主对话定期瘦身**
   - 协调者尽量不直接读批量网格图；每完成 1 轮大波次（`10–20` 批）提醒用户执行 `/compact`。
