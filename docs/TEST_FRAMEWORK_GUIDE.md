# BoxPCXS 独立测试框架开发指南

## 目标与边界

建立独立私有仓库 `Tiny-Lane/boxpcxs-test`，统一 Xbox Voxel Demo 与 vicebox 的实测基础设施，使 BoxPCXS 开发以真实回归、正确性与性能证据为依据。优先迁移现有实现，不重新造一套运行时。

**依赖方向：测试框架 → 游戏适配配置 / 构建产物 → BoxPCXS。BoxPCXS 不依赖测试框架。**

| 项目 | 保留职责 |
| --- | --- |
| boxpcxs | Xbox ABI、资源与同步、兼容层、已有单元/集成测试、通用可选遥测及开发审计 |
| boxpcxs-test | 通用进程运行、转译与预热调度、采集、正确性与性能比较、报告、回归基线 |
| xbox-voxel-demo | Win/Xbox 主程序、场景、Shader、材料生成、GPU 读回及独立参考值、Title Hook、构建与测试 manifest |
| vicebox | 原游戏专用启动配置、Title Hook、交互/场景适配；保留用户启动器，调用共享实测框架 |

不迁移 Title 专用 Hook 到通用框架，不搬迁 BoxPCXS 原有内部测试，不复制 Shader Transcoder。硬件 DXR 工具链限制暂缓。

## 第一阶段：最小可用迁移

1. 提取 Demo 的 `benchmark.ps1` 通用逻辑、`runner/monitor.ps1`、`runner/report.py`、`compare.py`；核对 vicebox 的 `runner/auto_playtest.py`、`launch_mapped.ps1`、`runtime_telemetry_summary.h`、`test_telemetry_report.py` 和场景定义，复用真正共有的功能。不要复制两套实现或一开始强制改写所有脚本。
2. 使用现有 PowerShell 7 + Python 3，框架提供单一命令入口，读取版本化 JSON manifest；允许 Title adapter 处理特殊启动、资产准备及场景进入。构建产物、转译器、运行时 DLL、工作目录和输出根目录由参数显式传递，不硬编码机器路径。
3. 首先迁移 Demo，原 benchmark 入口仅保留薄兼容转发或删除（更新 README）。验证迁移前后相同二进制与参数得到等价的读回、图像、预热与退出状态。再迁移 vicebox 的共有采集功能，保留实际游戏适配能力；删除已经替换的重复实现。
4. 新仓库只跟踪源码、schema、示例配置、测试与文档。SDK、游戏资产、生成 Shader、运行时 DLL、账号信息和 results 不入库。依赖版本固定或记录 SHA256。

建议目录（按实际需要建立，不预建空模块）：

```text
boxpcxs-test/
  run.ps1
  runner/       # 启动、隔离、超时、进程生命周期
  collectors/   # PID、内存、遥测、审计、截图
  validators/   # 结构化结果、像素、性能与基线
  pipeline/     # 外部 shader transcoder、PSO replay / prewarm
  reports/      # 统一 JSON/Markdown
  schemas/      # 版本化 manifest 和结果
  tests/        # 框架真实行为回归
```

## 游戏接口：先简单，后按需求扩展

第一阶段只需要 manifest + 环境变量/命令行 + 结构化结果文件，不需要 IPC、Test Bridge 或新增兼容层导出。被动目标（vicebox / 普通游戏）不必提供测试 API，由 adapter 启动、输入控制与采集。主动目标（Demo）继续自己产生 GPU readback、CPU 参考值和场景截图，框架负责汇总和判定。

Manifest V1 至少声明：schema 版本、目标名称、PC/Xbox 可执行文件（可选 PC 对照）、构建或资产准备命令、Hook 路径、外部依赖、场景参数与环境变量、运行超时、预热策略、期望证据、输出路径、性能配置。现有 Demo 模式 standard / uma-buffer / uma-linear / uma-tiled、StreamingHook、UmaInitialCommon、DisplayProbe、ApiProbe 均应覆盖。路径相对 manifest 或明确指定的根目录；命令参数使用数组，不执行来自任意不可信 manifest 的 shell 字符串。

Demo 输出独立版本化结果，例如：

```json
{"schema_version":1,"scenario":"uma-tiled","status":"completed","frames":1000,"checks":{"ray_errors":0,"reflection_errors":0,"dynamic_errors":0,"pattern_errors":0},"artifacts":{"final_frame":"frame.bmp"}}
```

必须在游戏退出前显式写入/刷新结果；非零退出、超时、缺少必要结果、校验失败分别记录，不能将退出码 0 当作充分证据。现阶段兼容旧日志解析，后续替换为结构化输出。数据校验逻辑留在 Demo；框架不能自行伪造通过结果。

只有真实需要同进程场景切换时再提供可选游戏自身的 Test API（capabilities、scenario、reset、step、capture、validate、shutdown），在帧边界执行，并管理 GPU fence 与资源生命周期。IPC 在 Demo 或其独立诊断插件中实现，不进入 BoxPCXS。普通游戏不要求实现该协议。

## 实测流程与证据

- 每次运行使用隔离目录，复制指定版本 DLL，不覆盖主项目部署产物；记录 Git SHA、dirty 状态、实际二进制 hash、场景、分辨率、seed、驱动/GPU、遥测配置和转译器版本。版本未知时明确 unknown，不猜测。
- 双端构建/资产生成 → Xbox Shader 转译/DXIL 校验 → PC native → Xbox cold → 基于实际 replay 的 Compute/Gfx PSO 预热 → Xbox warm → 对比。冷仅表示新应用缓存，不声称清除了驱动缓存。
- 采样真正的 Title child PID，校验遥测 PID；统一超时/退出/子进程清理。保留 stdout/stderr、实际校验结果、内存采样、原始遥测时间线、审计、帧耗时、截图、哈希、预热回执。缺失数据标记 unavailable，失败/崩溃仍保存现有证据。
- GPU 数据精确校验与像素差异分开；截图匹配同一帧，报告差异像素、误差幅度及阈值，禁止用宽松像素阈值替代 GPU 校验。截图/预热帧排除计时。性能比较只在同配置同 workload 下进行，重复运行报告中位数/P95及波动；逐帧 Fence 等待不等同纯 GPU 时间。
- Release/Performance/Diagnostic/Debug 是框架配置档，映射到现有 runtime 开关。默认性能对比关闭高成本审计、详细 trace、debug layer；诊断复测单独记录。测量诊断开销，不将其混进发布基线。

## 兼容层零额外测试依赖

不得为框架在 BoxPCXS 增加 IPC 服务、测试协议、调度线程、场景管理、专用资源缓存、Title 分支或测试专用 Hook ABI。现有通用 Title Hook/遥测/审计可按需消费；如已有遥测不足，应先外部采集或证明新的通用诊断确有价值。禁止在 Draw/Dispatch/Descriptor Resolve 热路径为测试增加无条件锁、分配、格式化、文件 I/O、遍历或资源同步；不得为使测试通过跳过真实 Xbox API 和正确性检查。生产构建无需框架、Demo 或 Python。

## 回归验收与后续工作

- BoxPCXS 常规构建及原有测试继续独立通过；框架不成为生产编译依赖。
- 迁移后至少验证四种资源模式、UMA 长负载（1000 帧/32 dispatch）、StreamingHook、显式 COMMON→UAV、DisplayProbe、BCPack/BVH 检查、冷/热预热、异常退出和缺失校验报告。运行结果必须有真实 GPU 校验。旧问题的严格 API probe 可以失败，但必须明确报告，不伪装成正常通过。
- 性能回归使用 standard 2200 帧/32 dispatch，并保留 raw telemetry 中的 tblUma / table scans / upload 等；不能以减少刷新次数换取错误数据。先对照相同诊断配置，再讨论阈值。历史缺陷状态以 DEVELOPMENT_AUDIT.md 为准。
- 先提取、验收、删除冗余，再增加批量任务、历史基线或可选主动 IPC。禁止为未来可能的需求提前引入复杂插件系统、服务或另一套兼容层。
- 主项目后续每次相关更改：常规测试 → 指定框架场景 → 对照已知良好基线 → 记录实际证据；原游戏只在确有必要时做最终验收。

本指南是迁移任务书，不代表新框架仓库已经建立。执行者应提交独立框架及各调用端最小迁移，保持原有实测可用。
