# 宽派发 ABI 与剩余验证

> 接口约束。关联[运行时问题](D3D12_RUNTIME_REWORK_20261208.md)。

## 1. 现行跨仓 ABI 合同

Xbox Compute X 轴组数上限为 `1048576`，桌面单轴上限为 `65535`。只有在程序提供 `USER_DISPATCH_GROUP_OFFSET_X`（`0x109`）时才允许分段。组 ID 和线程 ID 使用全局基址，部分末组按原始线程数判断。新增 DWORD 必须计入根签名成本。

宿主 `d3d12_xs/translated/compute_dispatch_geometry.h` 提供 `WideDispatchSegmentCountX`、`WideDispatchSegmentBaseX`、`WideDispatchSegmentSizeX`（`1048576` 组分为 `17` 段，末段 `16`）。`d3d12_xs/core/d3d12_xs_cmdlist_binding.cpp` 仅在能力根字存在且 Y/Z 合法时循环直接派发并逐段写入偏移；非能力宽轴请求整次拒绝。

间接路径在 `d3d12_xs/core/translated_gfx/translated_gfx_indirect.cpp` 中仅对无前缀、无标题常量参数且具有偏移根字的纯 Compute 派发启用宽展开；转换着色器 `d3d12_xs/translated/translated_indirect_shader.h` 按固定 `17` 槽位生成 `16` 字节记录 `[segmentBaseX, groupsX, groupsY, groupsZ]`，未使用槽位置零，无宽展开能力时任一轴超过 `65535` 均整条置零（`07c5c78` 已落地转换与间接负载单测）。

## 2. 尚需完成的正确性与准入验证

- **Native Compute 单轴超限拒绝 GPU 读回单测**：`d3d12_xs/core/binding/compute_recording.cpp:769–773`（`TryRecordNativeDispatch`）单轴 `> 65535` 整次拒绝代码已就绪，但尚缺定向 GPU 执行单测——需覆盖 `(65536, 1, 1)`、`(1, 65536, 1)`、`(1, 1, 65536)` 及 `kScarlettDispatchFlagThreadDimensions` 换算后达 `65536` 组的请求，断言返回 `StrictRejected`（`"axis-thread-groups-exceeded"`）且 GPU UAV 目标缓冲读回完全为零（无 `65535` 截断部分写入），并附合法正例对照。
- **端到端索引连续性** 使用带偏移根字的主机程序验证直接与间接路径，覆盖 `65535`、`65536`、`1048576` 组。逐组读回，不得重复、遗漏或少写尾部。
- **宽 Mesh** 仅在出现已确认的宽网格负载时，核对 Mesh 组索引与直接、间接两条路径。
