# 宽派发（Wide Dispatch）实施方案

> 关联条目：`D3D12_RUNTIME_REWORK_20261208.md` P04-WideDispatch。
> 状态：第一阶段（宿主分段分解工具）已实施；第二阶段（转码器 ABI 发射）已合入 vicebox 主干（隔离分支 `50d0b7c` 快进合入，主检出无关改动先行保存于保留提交 `b81c1ee` 后合并恢复（`a303c9c`），合并后定向测试通过）；第三阶段宿主直接分段已接线（能力门控，未再生包不触发）；第四阶段间接展开与桌面签名 CONSTANT 项已实施（能力门控且仅限无前缀、无标题常量参数的纯派发记录）；第五阶段候选包已以现行包参数再生并完成预热验证（现行生产包未替换，候选包与预热产物已于 2026-12-10 清理，需要时按 §5 执行清单再生），宽轴端到端 GPU 验证待实际宽派发负载证据。

## 1. 问题与现行边界

Xbox 侧组数上限与桌面宿主上限不同：X 轴组数可达 `1048576`（2^20），宿主 D3D12 每轴上限为 `65535`。
单个宿主派发无法覆盖宽 X，必须分段执行；分段后着色器组索引须为全局值（段基址加段内组 ID），否则线程 ID 语义错误。

现行实现边界（含文件位置）：

| 路径 | 现行行为 | 位置 |
| --- | --- | --- |
| 间接转换着色器 | X 钳制至 `1048576`，Y/Z 钳制至 `65535`；宽 X 原样写入宿主间接缓冲，形成宿主非法组数 | `translated/translated_indirect_shader.h:36-38`、`:196-198` |
| 直接派发（转译） | 任一轴超过 `65535` 整次拒绝（不截断） | `translated/compute_dispatch_geometry.h:9-20`，调用点 `core/d3d12_xs_cmdlist_binding.cpp:403-406`，派发点 `:2174` |
| 网格派发 | 任一维超过 `65535` 或组数乘积达到 2^22 跳过 | `translated/translated_graphics_bridge.cpp:1148-1158` |
| 根签名预算 | 参数成本由 `markParameter` 按 `kMaxRootParams`（`D3D12_MAX_ROOT_COST`）守卫 | `translated/translated_graphics_bridge.cpp:244-253`、`scarlett_compute_binding.h:520` |
| 计算间接签名 | 桌面签名由 `ResolveTranslatedComputeIndirectCommandSignature` 按源签名构建，含 CONSTANT 参数项 | `core/translated_gfx/translated_gfx_indirect.cpp:1207`、`:1250-1258` |

转码器（vicebox `victory-shader`）组索引发射点：`Input::GroupId` 经
`compute_id("groupId.i32", 94, c)` 生成（`emit/lower.rs:3065`）；
`SV_DispatchThreadID` 由组 ID 派生（`emit/lower.rs:3084` 附近）；
已有先例 `USER_DISPATCH_THREADS_X`（`emit/shader.rs:114`）经用户数据根字传入
总线程数并在 `emit/lower.rs:2644` 读取，用于部分末组处理。

## 2. 方案概要

分段沿 X 轴进行（Y/Z 超限维持拒绝）。已实施分解工具位于
`translated/compute_dispatch_geometry.h`：`WideDispatchSegmentCountX`、
`WideDispatchSegmentBaseX`、`WideDispatchSegmentSizeX`，将组数分解为每段至多
`65535` 的连续段（`1048576` 分解为 17 段，末段 16）。

全局组索引通过新增用户数据根字传递，沿用 `USER_DISPATCH_THREADS_X` 的既有通道：

- 转码器 ABI 新增 `USER_DISPATCH_GROUP_OFFSET_X` 根字（`RootType::Other` 新编号）；
  发射 `groupId` 的各点统一改为「段内组 ID 加偏移根字」；偏移为 0 时与现行包字节等价。
  该能力以包内特性位标记，宿主仅对具备该能力的包启用分段。
- 根签名合成须在用户数据块预留该根字一 DWORD。预算不足的根签名不标记宽能力，
  宿主保持现行整次拒绝行为，不截断。
- 直接路径：录制器对宽 X 循环分段，逐段设置偏移根字后
  `Dispatch(segmentSize, Y, Z)`（`core/d3d12_xs_cmdlist_binding.cpp:2174` 附近，
  用户数据经 `ApplyOptComputePipelineBindings` 的 `udDwords` 写入）。
- 间接路径：转换着色器将一条宽记录展开为至多 17 条桌面记录，每条含段组数与
  段基址常量；桌面间接签名增加 CONSTANT 参数项指向偏移根字
  （构建点 `translated_gfx_indirect.cpp:1207`）。计数缓冲缩放与成本账目须同步更新；
  超上限的非法记录维持现行回退钳制语义。
- 网格路径：`DispatchMesh` 分段需网格着色器组偏移 ABI，单独立项；此前维持拒绝。

## 3. 实施阶段

1. （已完成）宿主分段分解工具与定向断言（`test_recording_cpu.cpp`
   `TestTranslatedDispatchGeometry` 覆盖边界 65535/65536 与最大值 1048576  tiling）。
2. （已实施，待合入）vicebox 转码器 ABI：偏移根字 `USER_DISPATCH_GROUP_OFFSET_X`
   （0x109）已在隔离分支发射（组 ID 与计数部分组路径），包用户数据中出现该根字即为能力门；
   已合入主干（无关改动先保存后合并恢复，定向测试通过）。
3. （已接线）本仓宿主侧：根字常量与填充通道（`kUserDispatchGroupOffsetX`、
   `SpecialUserDataContext::dispatchGroupOffsetX`）、直接路径分段录制
   （`core/d3d12_xs_cmdlist_binding.cpp`，能力由计划用户数据中根字存在性决定，
   未再生的包不触发）。根签名合成的预算预留与现行用户数据块一致，无需额外逻辑：
   根字随包用户数据条目进入用户数据块，成本守卫仍为 `markParameter`。
4. （已实施）间接转换着色器展开与桌面签名 CONSTANT 项：固定 17 段槽位、
   计数缩放、按目标步长分配暂存；限制为无载荷前缀且无标题常量参数的
   纯派发记录，其余情形维持现行路径。宽展开 GPU 用例
   `indirect_wide_expand_segments` 已覆盖段内容与全局基址。
5. （候选包已完成）包再生（`.pcshp`）与 PSO 预热；宽轴 GPU 验证：直接与间接
   `Dispatch(65536,1,1)`、`Dispatch(1048576,1,1)` 内核写回
   `SV_DispatchThreadID.x` 派生值，断言跨段边界（65535/65536）连续。
   执行清单（分支合入主干后按序执行）：
   - 转码构建与打包：`vicebox/tools/shader_cache_transcoder/build_and_translate.ps1`
     以 `-OutDir` 输出候选包（不覆盖现行包），核对 `failures.tsv` 与现行包差异；
   - 候选包 A/B：以 `PC_COMPAT_D3D12_TRANSLATED_SHADER_PACK` 指向候选包运行演示；
   - 预热：`boxpcxs-runner/pipeline/precompile_shaders/Precompile-Shaders.ps1`
     对候选包完成计算预热，图形状态按 `-Graphics` 路径另行预热（核心数上限 8）；
   - 端到端宽轴验证须有实际宽派发负载：当前无标题宽派发证据，
     先以候选包确认无回归，专用宽轴内核验证待构造含偏移根字的测试包后进行。
   执行证据：候选包以现行包参数（RawViewsBase 500000、HalfViews、RectGs、
   AutoLinkMeshSuffix）再生，条目 36809 与现行包一致，失败清单与半视图清单
   逐字节一致，体积增量 100556 字节；演示包以新转码器再生后两种模式帧哈希
   与旧包一致；计算预热 1096 目标零失败，图形跨包重键预热 1322 条零失败。
   现行生产包未替换，部署替换为独立运维步骤。
6. 完整门禁与演示复跑后合入。

## 4. 风险与未决项

- 非能力计划（未再生包）的间接宽 X 仍原样通过钳制写入宿主；原 C01
  （`ExecuteIndirect` 附近设备挂起）已确认为非代码问题并在清理后关闭，
  与本钳制无因果证据，按已知危害登记，不预设结论。
- 部分末组逻辑（`lower.rs:2644`）读取全局总线程数；引入偏移后须保证组 ID 与
  限值同为全局坐标，并补部分末组与偏移组合用例。
- 用户数据块加一 DWORD 可能使个别根签名超过成本上限；守卫拒绝宽能力并保持
  现行拒绝语义即可，不做截断。
- 全部包须再生后宽能力才可用；未再生的包在宿主维持现状（直接拒绝、间接钳制）。

## 5. 网格分段评估

- 宿主直接网格派发任一维超过 `65535` 跳过
  （`translated/translated_graphics_bridge.cpp:1148-1167`，计数原因
  `translated-invalid-mesh-dispatch`）；间接网格记录超过上限在转换着色器清零。
- 转码器网格组输入 `Input::MeshGroup` 以组 ID 乘步长发射
  （vicebox `emit/lower.rs:3131`）。网格 ABI 形状与计算共用同一偏移根字：
  发射前先加偏移再乘步长，根字出现在网格阶段用户数据即为能力门；
  宿主直接网格路径逐段设置该根字并分段 `DispatchMesh`，录制器须按网格
  计划用户数据判定能力。间接网格还需转换展开与桌面网格签名 CONSTANT 项。
- 当前无演示或标题负载触发宽网格派发的证据（演示遥测未见网格拒绝记录）。
  决定：维持拒绝，待出现宽网格派发的可计量证据后按上述形状实施；
  重开条件为遥测中 `translated-invalid-mesh-dispatch` 拒绝跨越单次出现。
