# BAAS_Cpp Agent 开发指南

本文件是 `pur1fying/BAAS_Cpp` 的工程红线、分层架构索引与跨仓契约守则（单文件严格控制在 24KB 规则预算内）。

---

## 1. 多仓库职责、统一口径与权威边界

1. **cpp自动战斗（`BAAS_Cpp`，本仓 `.`）**：自动战斗工作流（轴文件）解析器、校验器、WASM/`--mcp`/`--check` 契约与战斗运行时（`BAAS_APP`）的**唯一语义权威**。桌面包仅发单一 `BAAS_APP`（不再构建 `BAAS_ocr_server`）；历史 `BAAS_ocr_server` 保留在 Python 端 `core/ocr/baas_ocr_client/bin` 不动。
2. **BAAS Python 后端（`blue_archive_auto_script`，`../blue_archive_auto_script`）**：外围编排核心、无头 FastAPI `service/`（四通道，改前读 `backend-service.mdx`）、本地轴库与历史轴文档（用户向文档逐步迁入 `../baas-tauri/docs`，均须遵循本仓 C++ 实现）。
3. **BAAS Raid 与 tauri 更新器（`baas-tauri`，`../baas-tauri`）**：主力桌面/Android/WebUI 客户端、自动战斗工作区 **BAAS Raid**（`pur1fy_dev` 线 `src/features/auto-fight/`，承接 `baas-auto-fight-webui`）、**tauri 更新器**（`crates/baas-updater`，将 `cpp自动战斗` 装到 `environment/baas_cpp`）及**权威文档站**（`docs/` → `https://baas.wiki`）。前端消费 `GO_BAAS` 版本化 API 与锁定 WASM/`--mcp` 契约，禁自建服务端字段或独立语义校验器。
4. **GO BAAS（`../GO_BAAS`）**：轴分发与实例编排服务端（API 以版本化 OpenAPI 为准，不拥有 MCP/Schema/校验器；须无损保留原始轴 JSON 字节并遵循 C++ 语义；校验规划由独立 CLI 升为 CGO 静态链接本仓无 OpenCV 校验库）。

文档、后端或前端与可执行 C++ 冲突时，**以当前 C++ 代码为准**（修文档/后端/前端）。改轴字段、解析、校验、Schema 或示例前，须同时核对 C++ 解析点与运行时消费点，从真实路径推导类型/范围/枚举/求值顺序/转移优先级与终态行为，禁凭示例臆造更严限制。

### BAAS_APP 与 CLI 组织

`BAAS_Cpp` 的桌面包提供单一无头可执行文件 `BAAS_APP`，语法为 `BAAS_APP <command> [subcommand] [options] [arguments]`。

| 命令 | 职责 |
| --- | --- |
| `version`、`info` | 查询构建身份、协议能力和资源 |
| `check`、`fight` | 分别用于离线校验轴和连接设备执行单次战斗 |
| `ocr run`、`ocr test`、`ocr serve` | 单图识别、模型自检、常驻 OCR 服务 |
| `mcp` | 显式工作区内的轴编写服务，不启动战斗 |

- `apps/BAAS/main.cpp` 经 `BAAS::CliCore`（`apps/BAAS/{include,src}/cli/BAASCli{Core,Args,Commands,HelpFormatter,InfoVersion}.*`）分派命令并映射退出码，进程生命周期交 `BAAS::AppHost`（`apps/BAAS/{include,src}/host/`，含 `BAASControlChannel`、`BAASNdjsonLineFramer`、`BAASBattleControlToken`、`BAASProcessControl`、`BAASCrashReport`、`BAASRuntimeInstanceLock`）。`check` 交 L4 `BAAS::WorkflowCheckCli`（`WorkflowCheckCli.{h,cpp}`），`mcp` 交 `McpServer.cpp` 及 4 拆分单元（`McpInternal.h`、`McpDiagnostics.cpp`、`McpStdioTransport.cpp`、`McpHttpTransport.cpp`），轴语义归 L0 Workflow Core。
- 新示例优先用显式子命令，保留 `--check`、`--mcp` 与旧式战斗入口兼容边界。`mcp` 与 `--mcp` 的 HTTP 认证和状态通知有差异；变更时核对参数、分层帮助、退出码与调用方，stdout 仅传结果/事件/MCP 帧，诊断走 stderr，同步检视 `tests/infra/cli_parser_test.py`、`tests/auto_fight_workflow/native/` 与双语 CLI 文档。

---

## 2. 权威开发文档指引

涉及模块解耦、分层 CMake 目标、并发模型、更新器联动或前端接入时，**优先读本地 `../baas-tauri/docs/content/docs/zh/reference/`**（英文镜像在 `en/reference/`；未检出时查 `https://baas.wiki/docs/zh/reference/`）：

| 文档（`../baas-tauri/docs/content/docs/zh/reference/`） | 核心内容 |
| --- | --- |
| `baas-app-cli.mdx` | BAAS_APP CLI 设计规范、命令树、标准流、进程管理与兼容性验收 |
| `cpp-architecture.mdx` | **必读**：`BAAS_Cpp` 四层单向 CMake DAG、Execution Context 模式（`FeatureContext` / `ProcedureContext` / `BattleSnapshot`）、统一图像帧存储标准（`ScreenshotFrame` / `FramePool`）、无状态算子、RAII 与并发红线 |
| `performance.mdx` | **必读**：每一项效率改造强制改造前后（Before vs. After）锁工况对比门禁（锁 CPU/DDR/GPU 及相关计算设备工况、绑物理核、冷/热缓存、Google Benchmark 与默认 SIMD 规范） |
| `auto-fight-dev.mdx` | 自动战斗状态机模型、识别数据更新器队列、截图后端与 OCR 机制 |
| `battle-recorder.mdx` / `yolo-dataset-rules.mdx` | **必读（数据集/YOLO）**：720p 无损 MCAP + `labels.pb` 真源、分布式词表按名收敛、紧凑 `0..K-1` 导出与 `drop_frame` 防假阴性规则 |
| `updater-internals.mdx` | `baas-updater` 对 `BAAS_Cpp_prebuild` / Mirror 酱同步、进程回收与 Android `.so` 边界 |
| `development.mdx` | `baas-tauri` 文档站构建（`bun run build`）、`meta.json` 注册与中英文 1:1 同步规范 |
| `../blue_archive_auto_script/roadmap/README.md` | BAAS 跨仓 Obsidian 研发路线图（单一事实源在 `blue_archive_auto_script` `master`）与 5 步原子同步协议 |

本仓本地编码参考 `docs/C++coding style gudie.txt`（其中 `include` 与 `src` 描述写反：头文件放 `include`，实现放 `src`；Google C++ 风格仅作参考）及 `docs/auto-fight/workflow-core-native.md`；历史设计稿 `docs/superpowers/specs/2026-08-30-auto-fight-workflow-mcp-design.md` 凡与本文件第 3–6 节冲突，一律以本文件与 `cpp-architecture.mdx` 为准。

---

## 3. Execution Context 架构、分层 CMake 与并发红线

1. **Execution Context 模式与无状态算子（严禁传递上帝类 `BAAS`）**：
   - 配置数据用公开字段普通 `struct`，算子类（`BaseFeature`、`BaseProcedure`、`BaseCondition`）初始化后不可变（执行方法标 `const`），循环计数、匹配缓存与临时帧放栈上或宿主缓存。
   - 只读判断算子接收纯数据快照（`FeatureContext`、`BattleSnapshot`）；有副作用算子接收窄接口（`ProcedureContext`、`BattleActionContext`）；`AutoFight` 经 `apps/BAAS/include/module/auto_fight/BattleSessionContext.h` 解耦，**零 `BAAS.h` 依赖**（`AutoFightExecutionTest.cpp` 编译期硬门禁）。
   - **严禁在 `feature/`、`procedure/`、`device/`、`ocr/`、`yolo/`、`conditions/` 或 `BattleSessionContext.h` 中 `#include "BAAS.h"`、前向声明 `class BAAS;` 或新增 `friend class`。**
2. **四层单向 CMake 目标图（禁用根级单体 `GLOB_RECURSE`，核心生产目标严格 `/W3`）**：
   - `Layer 0`（`BAAS::CoreTypes`、`BAAS::AutoFightWorkflowCore`、`BAAS::AutoFightAuthoringPure`）→ `Layer 1`（`BAAS::TextUtil` 零 OpenCV、`BAAS::ProcessUtil` 无 shell、原生 MPSC `BAAS::Logging`（`BAASLogSystem`/`BAASModuleLogger`，**构建与运行期零 `spdlog`**，支持 `STDERR_ONLY`/`FILE_ONLY`/`NULL_SINK`/`STDERR_AND_FILE` 与脱敏）、只读零 DOM SAX `BAAS::OcrRuntimeSettings`、`BAAS::ImageUtil`、`BAAS::ConfigAndResource`（不含 `<opencv2/opencv.hpp>` 的 `BAASConfig.h` 与不可变 `shared_ptr` `BAASStaticConfig`）、RAII `BAAS::Ipc`、`BAAS::OrtRuntime`/`OcrEngine`/`YoloEngine`）→ `Layer 2`（不可变 `shared_ptr` 快照 `BAAS::Feature`/`BAAS::Procedure`、RAII `BAAS::Device` 探测禁 `config->save()`、`BAAS::OcrServer`）→ `Layer 3/4`（`BAAS::Runtime`、`BAAS_auto_fight_runtime`、`BAAS::CliCore`、`BAAS::WorkflowCheckCli`、`BAAS::AppHost`、`BAAS_APP`）。
   - 默认 **`BAAS_BUNDLE_ADB=OFF`**；核心/运行时/CLI 与 `BAAS_APP` 目标启用严格 **`/W3`**（GCC/Clang `-Wall -Wextra`；vendored `clipper.cpp` 为 `/W0`，`AutoFightWorkflow`/`Authoring` 系列、`BAAS_ocr_server`、`BAAS_battle_recorder` 暂未启用）；严禁生产目标链接 `benchmark` 或调用 `system("pause")`。
3. **并发、不可变快照与跨线程生命周期**：
   - 停止标志用 `std::atomic<bool>`，`condition_variable::wait` 必带谓词；`ThreadPool`（`include/ThreadPool.h`）采用单互斥 `std::queue`（**`include/SafeQueue.h` 已移除**），构造即启线程、析构排空并拒绝 `shutdown()` 后提交。
   - `BAASFeature`、`BAASProcedure`、`BAASStaticConfig` 与 `BAAS::ocr_backend_` 统一以不可变 `shared_ptr` 快照发布并在锁外销毁旧对象；`AutoFight` 拆分为只读 `BattleCatalog`、单轮不可变 `UpdaterRoundRequest` 与主线程独占 `BattleSnapshot`，经 `BattleUpdaterScheduler` 汇合并由 `StateExitDrainGuard` 在状态退出/切换前排空在途任务，禁嵌套引擎子线程池。
4. **效率改造强制前后对比门禁与 SIMD 热路径向量化**：
   - **每一项性能改造**合入前必过正确性等价单测，并在**同一锁定 CPU（禁睿频锁基频、绑物理核）、DDR 及计算设备工况**下完成 Before vs. After 对比（纯 C++ 走 Google Benchmark + `run_windows_benchmark.ps1` 分测 Hot/Cold Cache 并经 `compare.py` 验统计显著性，留档 JSON 与元数据；跨进程/设备同工况测 p50/p95/mean），禁未锁频宣称提速。
   - 默认保持 SIMD 开启（`cv::useOptimized() == true`、ORT CPU SIMD、`BAAS::simdutf`），热路径（RGB 滤波/差分、模板点积、OCR/YOLO 前后处理、批量 NMS）优先用向量化原语、`opencv2/core/hal/intrin.hpp` 或独立编译单元运行时分发 intrinsics（保留标量回退，禁发行包全局 `-march=native` / `/arch:AVX512`；L0 `WorkflowCore` 保持 ISA 无关）。
5. **统一图像帧存储与使用标准（`ScreenshotFrame` / `FramePool`，方案 B）**：
   - 全仓截图统一为**不可变 `ScreenshotFrame`**（L1 `BAAS::ImageUtil`，不污染 L0），行连续、top-down、`CV_8UC3` **BGR**；发布后禁就地改像素，跨模块/线程共享仅拷贝句柄（O(1) 引用计数，禁整帧 `.clone()`）。
   - 截图后端（`Nemu`/`LDOpenGL`/`Scrcpy`/`Adb`）禁持中转 `cv::Mat` 或 `.clone()`，统一从 `FramePool` 申槽直写并发布（归零自动回池，稳态零 `malloc/free`）；`Nemu` 在单趟融合核完成自底向上 RGBA→BGR 与垂直翻转。
   - **双视图按需消费**：保留 `native()` 并经 `std::call_once` 懒生成长边 `1280` `canonical_1280()`（原生 1280 零拷贝直返）：`IOcrBackend` 调用方、`BossHealthUpdater`、`BattleTimeUpdater`、`SkillCostUpdater`、`JudgePointRGBRangeFeature` 及调试导出用 **`native()` / `crop_native_from_1280()`**；`MatchTemplateFeature`、`FilterRGBMatchTemplateFeature`、`CostUpdater`、`SkillNameUpdater`、`ObjectPositionUpdater`（YOLO，对齐 1280 逻辑坐标）用 **`canonical_1280()` / `crop_canonical_1280()`**；`Procedure` 仅经 `ProcedureContext` 驱动；局部 ROI 视图禁脱离 `ScreenshotFrame` 生命周期传递；`FeatureCache` 保持显式失效（`set_frame()` 不隐式清空）。

---

## 4. C++20 编码、命名与智能指针规范

1. **文件、职责归属与头文件保护宏**：
   - C++20，`.h` 声明与同名 `.cpp` 实现配对且归属清晰（禁止跨无关 `.cpp` 塞主体实现）；纯数据头无需空 `.cpp`，程序/测试入口无需空头。
   - 通用基础设施带 `BAAS` 前缀（`BAASConfig.h`、`BAASLogSystem.h`、`BAASModuleLogger.h`）；领域模块按职责命名（`WorkflowParser.h`、`ActionConfig.h`、`CostCondition.h`——Native/MCP/WASM 共用不等于通用基础设施）。保留既有业务文件名（`auto_handler.h/.cpp`、`skip_ani_handler.h/.cpp`）及未改旧模块、第三方头与冻结历史测试源码；改文件名时同步更新 include、CMake 与测试引用（不强制改既有 C++ 类型名）。
   - 使用唯一 `#ifndef` / `#define` / `#endif` 宏（**禁用 `#pragma once`**），统一按 `BAAS_CPP_<PATH>_<FILE>_H_` 派生并在 `#endif // ...` 重复注释（如 `BAAS_CPP_MODULE_AUTO_FIGHT_WORKFLOW_WORKFLOWPARSER_H_`、`BAAS_CPP_MODULE_AUTO_FIGHT_ACTIONS_ACC_HANDLER_H_`；与文件名是否含 `BAAS` 无关）。
2. **命名与数据类型**：
   - 新类/结构体/枚举用 `UpperCamelCase`（保留 `WorkflowParseOptions`、`WorkflowParseErrorMode`）；枚举值用 `UPPER_SNAKE_CASE`（`FIRST`、`ALL`、`ACC`、`SKILL`、`IN_RANGE`）；函数、参数、局部变量与普通结构体成员用指明业务数据的 `lower_snake_case`（如 `parse_ocr_region` 而非 `read_region`；保留 `EmulatorServer`、`EmulatorLanguage` 与 `WorkflowModel::Errors` 例外）。保留既有运行时类型名与私有成员风格（`acc_handler`、`CostCondition`、`state_info`、`_op`），不做无关全仓重命名。
   - 业务文本用 `std::string`，只读入参用 `const std::string&`（不为省临时串滥用 `std::string_view`）；严禁在项目接口用 `char*`、`const char*`、C 数组或 `void*` 承载文本/缓冲（用 `std::vector` / `std::array`，C/第三方指针转换留在调用边界）。
3. **智能指针、RAII 与异常边界**：
   - 项目自有接口严禁新增裸指针成员/参数/返回值或裸 `new` / `delete`；独占优先 `std::unique_ptr`，共享才用 `std::shared_ptr`（非拥有回链用 `std::weak_ptr`），仅借用传 `T&` 或 `const T&`（严禁从 `this` 或借用地址构造新智能指针；成员函数直接访问自身实例）。
   - 多态基类须声明 `virtual ~Base...() = default;`；外部句柄用带 deleter 的 RAII 封装；`extern "C"` 边界须完整 `try/catch` 转为错误码；自定义异常继承持有 `std::string` 的 `BAASException : public std::runtime_error`。
4. **Include、命名空间、排版与构建测试纪律**：
   - `.cpp` 首行含配对头，再按 C 标准库、C++ 标准库、第三方库、项目内其他头分组空行；头文件须自包含并直接 include 所需声明（仅破既有环时留前向声明）。
   - 用 `BAAS_NAMESPACE_BEGIN` / `BAAS_NAMESPACE_END`（Workflow Core 与自动战斗均直接在扁平 `baas` 命名空间，禁按目录套子命名空间，头文件禁 `using namespace`）。
   - 4 空格缩进；普通函数 `{` 独占一行；长参数一行一参；禁单行挤压多条业务语句或复杂分支/循环；普通实现放 `.cpp`，头内联 ≤ 10 行且禁内联递归；生成代码同守此规；禁全仓跑默认 Google 格式化器或加作者/日期注释；标识符与新增注释用英文 ASCII（保留必需 UTF-8 资源/游戏原文），严格保留 LF/CRLF。
   - **先完成全部代码再首次构建测试**：完成所有生产代码、CMake 配置、重命名与测试更新后再首次构建跑测（不做测试先行或半成品穿插跑测）。保留冻结的动作/条件/整轴 `base_oracle` 基线（禁为过测重算期望值，禁恢复机器绑定性能门禁；基准输出仅放 `build/` 或 CI 产物）。

---

## 5. Workflow Core 依赖边界与 2026-09-05 重构决策

- **归属与纯净边界**：Workflow Core 位于 `apps/BAAS/{include,src}/module/auto_fight/workflow`、构建在 `apps/BAAS/cmake`、独立入口在 `apps/BAAS/workflow_core`（公共头 `module/auto_fight/workflow/...`，非显式请求时其他应用不构建/不链接）。依赖方向 `BAAS runtime -> native file adapter -> Workflow Core`（Core 仅依赖 C++20 标准库、`nlohmann_json`、自身纯模块、`core_defines.h` 与构建生成的嵌入资源元数据；严禁引入 `BAAS.h`、`BAASConfig.h`、日志/异常、`auto_fight_d`、handlers、运行时条件/更新器、OpenCV、ONNX、OCR、ADB、截图/控制、网络或编写/恢复服务）。`parse_workflow_file` 隔离在独立 Native 头/源与目标中，纯解析头禁含文件适配层或 `<filesystem>`。
- **单配置模型与直接返回**：统一用 `ActionConfig`、`ActionStepConfig`、`ConditionConfig`、`StateConfig` 聚合至 `WorkflowModel`（不拆子类型 Config 或 `RuntimeConfig`/`Snapshot` 转换链）。`parse_workflow` / `parse_workflow_file` 接收 `WorkflowParseOptions`（`EmulatorServer`、`EmulatorLanguage`、默认 `WorkflowParseErrorMode::FIRST`、`ALL` 收集独立错误；`"auto"` 在 Core 外解析）并**直接返回 `WorkflowModel`**（含 `std::vector<WorkflowErrors> Errors` 与 `has_errors()`，无外层包装；语法/根类型/读文件失败返回空配置加错误；保留独立成功单元、缺失项名称与下标占位、引用失败局部配置及告警；`has_errors()` 为真时 `BAAS` 必须在构造执行对象前整轴拒绝）。
- **单通解析、嵌入资源与语义保持**：Core 只解析校验，不改写原始 JSON（保留语义校验、条件环检测与图遍历），运行时单次解析直消费配置。嵌入资源元数据构建期从锁定部署输入生成（含服/语言模板与有序 YOLO 类别，同版发布，不加动态目录覆盖）。`BAAS::AutoFightAuthoringPure`/`Native`（含 `SchemaService`、`RuleCatalog`）已适配扁平 Core 并由 `AutoFightAuthoring.cmake` 构建；`action_fail_transition` 接线与 `BattleTime` 读路径缺陷已修复，剩余冻结 `base_oracle` 语义演进（求值器、`is_first_frame`、统一失败策略）须经 Standard RFC 审批后推进。

---

## 6. MCP/WASM 轴编写边界、同步守则与状态图契约

- **`--mcp` 与 WASM 边界**：MCP 与 Native/WASM 核心归 `BAAS_Cpp`（`GO_BAAS` 仅作客户端/启动器）。`BAAS_APP --mcp` 排他运行，不初始化设备/战斗；`stdio`（`stdout` 仅协议帧）与仅回环 `Streamable HTTP` 共用服务与结果模型。仅读写/创建/重命名/导出显式配置根目录内的轴文件（防路径穿越，覆盖/删除须显式指定目标），不管账号、发布、分享或运行控制。AI 决定战术与迁移操作；MCP 严禁调模型、猜策略、给修复建议/`fix_id`/补丁或自动迁移（迁移仅只读分析）。编辑须走原子批次类型化域操作（引用安全重命名更新引用，校验失败不改修订号；禁文本替换、JSON Patch/Pointer、任意路径写或隐式级联删除）。同源上下文 JSON Schema 仅作引导，不替代元素与整图语义校验；校验器禁含设备等待、重试或网络。契约身份跟随 `BAAS_Cpp` 提交 SHA（脏构建附源码摘要）与资源摘要。
- **变更同步与产品参考**：`BAAS_Cpp` 字段/解析/范围/校验/Schema/事件变更须同步核查消费方、基线、示例与文档；`GO_BAAS` OpenAPI/生命周期变更须同步客户端、WebUI 与文档；文档勘误改行为描述时须引用 C++ 源码位置；避免跨仓复制语义常量（必要时补兼容夹具）。产品层级/REST/OpenAPI/异步导入导出参考 CVAT Community，可变草稿与不可变版本交互参考 Activepieces / Windmill（核查许可证，仅作设计参考；首期个人命名空间预留组织扩展，严格区分草稿、发布版本、导出产物与运行实例）。
- **GUI 参考与状态图契约**：GUI 节点、端口、连线、选中/悬停、画布导航、执行高亮与错误展示参考本地 `../ComfyUI`（及其 `requirements.txt` 锁定的前端包源码；语义归 `BAAS_Cpp`）。首期为只读状态图：一状态一节点，含动作引用（隐藏步骤细节，点击展开或跳转）及三类独立端口与连线样式的转移（有序 `transitions`、`default_transition`、`action_fail_transition`）；唯一入口由 `start_state` 决定，允许多终态，区分确定终态（无出边）与带失败逃逸的成功终态（仅 `action_fail_transition`）；解析数据不可变，运行态为独立临时覆盖层；运行时事件须带稳定 `workflow`/`version`/`run` 标识，支持高亮活跃状态并在目标状态激活前精确动画展示选中的转移连线。
- **战斗数据集与 YOLO 导出规则（`apps/tools/battle_recorder/`，权威规范见 `yolo-dataset-rules.mdx`）**：ModelScope `Pur1fy/BAAS-Dataset@master`（`.mcap + labels.pb`）为唯一真源；学生类名取 SchaleDB `en_name`，`yolo_classes.yaml`（`0..16` 冻结）只增不删，允许离线 `labels.pb` 的 `17+` `yolo_class_names` 顺序分叉并在打开/同步/推送时按类名 `O(N)` 重映射收敛；训练导出严禁含 `0` 框或低样本类（按 `--min-boxes` 过滤重排紧凑 `0..K-1` + `export_manifest.json`，默认 `drop_frame` 整帧剔除含被过滤稀有框画面以防假阴性污染并保留真实 `0` 框负样本，`BAAS_Cpp` 与预标注器均按类名绑定）；AI 禁覆写 `HUMAN_VERIFIED (2)`。

---

## 7. 跨仓路线图（`roadmap/`）强制同步

- BAAS 全生态研发进度统一维护在 `../blue_archive_auto_script/roadmap/`（`blue_archive_auto_script` 的 `master` 分支，基准 `5158a79ad`；**严禁在本仓复制 `roadmap/` 副本**）。
- **每次在本仓处理问题、修复 Bug、推进里程碑或新增功能后**，任务收尾前必须定位 `blue_archive_auto_script` 挂载 `master` 的 worktree（`git -C ../blue_archive_auto_script worktree list`），严格按 `roadmap/README.md` §4–§5 原子完成 5 步同步：`tasks/<id>.md`（含真实 commit SHA/PR/验收结果）→ 重算全图 `ready` 与 DAG 校验 → `02-开发看板.md` → `01-节点推进图.canvas`（正文、状态色、出边色及零重叠网格）→ `00-总览看板.md` 与 `03-进度总表.md`（UTF-8 + LF）。
- 仅纯只读分析/问答不修改 `roadmap/`；未获用户明确指令不得代为 `git push`。

---

## 8. 代码审批门禁、开发者职责边界与合并后阶段总结

1. **所有代码必须经过审批之后才能够合入**：
   - 任何代码改动（含 `BAAS_APP`/CLI、OCR/ORT 优化、SIMD 向量化、CI workflow 与 CMake/Conan 变更）合入前，必须通过自动化测试/锁频基准/实测门禁，并由**独立 Reviewer Agent** 按对应模块审批规则（Review Rubric）逐条零违规核验、在 `D:/github/_wt/g0-agent-bus/roadmap/handoffs/reviews/` （独立分支 `codex/g0-agent-bus`，禁写 `master`）落盘 `PASS` 签字单；严禁开发者自审自合。
   - **分层放行边界**：本地集成分支（如 `pur1fy_dev`）可凭独立 Reviewer 签字（涉跨仓契约须加总控契约评审签字）自动合入；**规划定稿、合入 `main`、`git push`/打 tag 发版与标准修订提案**必须暂停等待 `@pur1fy` 人工终审。
2. **严格遵守 `@pur1fy` 职责边界（不越界修改 `@Kiramei` 主导模块）**：
   - 本仓全权归属 `@pur1fy`；涉及 `baas-tauri` 更新器（`crates/baas-updater/`）、`src-tauri/`、Android `bootstrap.py` overlay 或客户端常规页等 `@Kiramei` 主导模块联动时，严禁越界修改，一律在 `D:/github/_wt/g0-agent-bus/roadmap/handoffs/contracts/` 输出版本化契约或 Issue 提案移交协同。
3. **活标准演进协议（Standard RFC）**：
   - 分模块审批规则为可演进基线；持续开发中若发现规则过时或需补充，须在 `D:/github/_wt/g0-agent-bus/roadmap/handoffs/rfc/` 提交 Standard RFC，经复核与 `@pur1fy` 批准后同步更新各仓 `AGENTS.md`，严禁擅自破规合入。
4. **每次代码合并后必须输出阶段总结并写入文档**：
   - 每次合入集成分支后，须由总控文档组在 `D:/github/_wt/g0-agent-bus/roadmap/stage-summaries/` 归档阶段复盘（Commit、评审记录、单测/锁频/CI OCR 测试数据与跨组契约影响）并完成 `roadmap/` 5 步同步；里程碑合入同步提炼并中英 1:1 写入 `../baas-tauri/docs/`。
