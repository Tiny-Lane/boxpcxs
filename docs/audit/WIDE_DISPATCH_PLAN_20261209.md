# 宽派发 ABI 与剩余验证

> 基线：`boxpcxs@add5751`、`vicebox@e5299c7`（2026-12-11）。关联：[D3D12 运行时问题](D3D12_RUNTIME_REWORK_20261208.md)。本文只维护现行跨仓合同及尚未完成的专项验证，已完成实现与历史候选回执由 Git 保存。

## 1. 现行跨仓 ABI 合同

Xbox Compute X 轴组数可达 `1048576`，桌面 D3D12 单轴上限为 `65535`。转码器 `victory-shader` 在用户数据中发射 `USER_DISPATCH_GROUP_OFFSET_X`（`0x109`），该根字存在即为能力门。组 ID 和由其派生的线程 ID 须使用段基址加段内组 ID；`USER_DISPATCH_THREADS_X` 的部分末组限制仍采用全局坐标。根签名成本守卫必须覆盖新增 DWORD。

宿主 `d3d12_xs/translated/compute_dispatch_geometry.h` 提供 `WideDispatchSegmentCountX`、`WideDispatchSegmentBaseX`、`WideDispatchSegmentSizeX`（`1048576` 组分为 `17` 段，末段 `16`）。`d3d12_xs/core/d3d12_xs_cmdlist_binding.cpp` 仅在能力根字存在且 Y/Z 合法时循环直接派发并逐段写入偏移；非能力宽轴请求整次拒绝。

间接路径在 `d3d12_xs/core/translated_gfx/translated_gfx_indirect.cpp` 中仅对无前缀、无标题常量参数且具有偏移根字的纯 Compute 派发启用宽展开；转换着色器 `d3d12_xs/translated/translated_indirect_shader.h` 按固定 `17` 槽位生成 `16` 字节记录 `[segmentBaseX, groupsX, groupsY, groupsZ]`，未使用槽位置零，无宽展开能力时任一轴超过 `65535` 均整条置零（`07c5c78` 已落地转换与间接负载单测）。

## 2. 尚需完成的正确性与准入验证

- **Native Compute 单轴超限拒绝 GPU 读回单测**：`d3d12_xs/core/binding/compute_recording.cpp:769–773`（`TryRecordNativeDispatch`）单轴 `> 65535` 整次拒绝代码已就绪，但尚缺定向 GPU 执行单测——需覆盖 `(65536, 1, 1)`、`(1, 65536, 1)`、`(1, 1, 65536)` 及 `kScarlettDispatchFlagThreadDimensions` 换算后达 `65536` 组的请求，断言返回 `StrictRejected`（`"axis-thread-groups-exceeded"`）且 GPU UAV 目标缓冲读回完全为零（无 `65535` 截断部分写入），并附合法正例对照。
- **候选 Shader Pack 端到端录制与 GPU 索引连续性验证**：使用含偏移根字的 Victory 候选包从正常命令列表入口执行直接及间接宽派发（`65535`、`65536`、`1048576` 组及部分末组），在 Debug Layer 下读回 `SV_GroupID.x` 与 `SV_DispatchThreadID.x` 派生输出，核对跨段边界无重复/无遗漏，并覆盖根预算不足、无能力旧包、带前缀/标题常量间接签名（验证真实记录布局下超限请求无部分输出）、直接宽派发后接窄派发及多次 `ExecuteIndirect` 后的根字恢复。
- **宽网格派发触发边界（按需重开）**：网格派发维持现有宿主安全边界（直接超限跳过、间接超限清零）。仅在真实标题负载出现 `translated-invalid-mesh-dispatch` 或可量化宽网格需求时，再由 `victory-shader` `Input::MeshGroup` 与宿主直接/间接路径同步评估扩展。

## 3. 生产包切换与验收门禁

生产 Shader Pack 尚未替换。再生候选包时通过 `boxpcxs/tools/shader_cache_transcoder/build_and_translate.ps1 -Manifest vicebox/runner-manifest.json -OutDir <dir>` 输出独立候选包，使用 `boxpcxs-runner/pipeline/precompile_shaders/Precompile-Shaders.ps1` 完成 Compute 与 `-Graphics` 预热（构建、转译、预热并发合计最多 8 物理核心）。仅在同版本宿主、候选包、根签名与驱动通过上述端到端专项、Strict GPU/XMem/SDK 门禁与实机/Demo 像素对照后，才切换生产包。
