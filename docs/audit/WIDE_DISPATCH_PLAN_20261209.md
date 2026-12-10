# 宽派发 ABI 与剩余验证

> 关联：[D3D12 运行时问题](D3D12_RUNTIME_REWORK_20261208.md)。本文只维护现行跨仓合同及未完成的专项验证，历史实施与回执由 Git 保存。

## 1. 现行 ABI

Xbox Compute X 轴组数可达 1048576，桌面 D3D12 单轴上限为 65535。转码器 victory-shader 在用户数据中发射 `USER_DISPATCH_GROUP_OFFSET_X`（0x109），该根字存在即为能力门。组 ID 和由其派生的线程 ID 须使用段基址加段内组 ID；`USER_DISPATCH_THREADS_X` 的部分末组限制仍采用全局坐标。根签名成本守卫必须覆盖新增 DWORD。

宿主 `translated/compute_dispatch_geometry.h` 提供 `WideDispatchSegmentCountX`、`WideDispatchSegmentBaseX`、`WideDispatchSegmentSizeX`。1048576 个组分为 17 段（末段 16）。`core/d3d12_xs_cmdlist_binding.cpp` 仅在能力根字存在且 Y/Z 合法时循环直接派发，逐段写偏移；非能力宽轴请求整次拒绝。

间接路径在 `core/translated_gfx/translated_gfx_indirect.cpp` 中仅对无前缀、无标题常量参数且具有偏移根字的纯 Compute 派发启用宽展开。转换着色器 `translated/translated_indirect_shader.h` 按固定 17 个槽位生成 16 字节记录，当前布局为 [Dispatch XYZ][group-offset CONSTANT]，未使用槽位置零；同步扩大目标步长与计数。**P0 部署阻塞：** `ResolveTranslatedComputeIndirectCommandSignature` 的宽分段分支（1242–1255）把 DISPATCH 放在 CONSTANT 之前。依据 [DirectX-Specs / Indirect Drawing / Validation](https://microsoft.github.io/DirectX-Specs/d3d/IndirectDrawing.html#validation)，draw/dispatch 参数必须是签名最后一项，间接记录字节顺序必须与签名一致；当前签名顺序违反合同。应统一修为 [group-offset CONSTANT][Dispatch XYZ]，即 DWORD0=段基址、DWORD1–3=组数，仍为 16 字节；同步调整签名、转换着色器、stride/count 消费端、诊断解析和独立 oracle，并验证旧签名缓存不会复用错误布局。先在实际 D3D12 设备创建该命令签名且通过 Debug Layer，再执行真实分段 shader 读回，不能仅凭转换缓冲内容通过或候选包预热成功判定宽展开可用。

## 2. 尚需解决的正确性边界

- 非能力旧包、带前缀或标题常量参数的间接签名仍可让宽 X 经钳制直接进入不合法的桌面派发；必须在进入原生执行前确定安全拒绝或正确分段合同，零组仅是保护性无操作，禁止截断生产者后将部分输出作为有效结果。
- Native Compute 记录器 `core/binding/compute_recording.cpp::TryRecordNativeDispatch` 尚需单轴上限校验（NEW-MINE2-6）；与转译路径的拒绝合同保持一致，且不破坏合法 thread-dimension 换算。
- 直接与间接使用含偏移根字的专用包执行 65535、65536、1048576 组，读取 `SV_GroupID.x`、`SV_DispatchThreadID.x` 派生结果，断言跨段边界连续、无重复/遗漏。覆盖 count buffer 有/无、多个源记录的 17 段展开和未使用零组、部分末组、Y/Z 及根预算不足、无能力包、非纯派发签名、直接宽派发后窄派发和多次 ExecuteIndirect 后用户数据恢复（原生 ExecuteIndirect 会将修改的根常量重置为零）。实际签名创建、命令执行、根字时序、错误传播及数据回读均为验收项；CPU 分解及转换缓冲的定向断言不能替代实际 shader 执行。
- 网格派发保留现有宿主安全边界：直接超限跳过，间接超限清零。只有真实负载出现 `translated-invalid-mesh-dispatch` 或可量化的宽网格需求才评估扩展；届时由转码器 `Input::MeshGroup` 先加偏移再乘步长，宿主直接及间接路径共同核对组 ID、根成本、签名与 GPU 输出。

## 3. 候选包复现与验收

生产 Shader Pack 尚未替换；旧候选包与预热产物已清理，按需再生。使用 `vicebox/tools/shader_cache_transcoder/build_and_translate.ps1` 的 `-OutDir` 输出独立候选包，保留现行参数（RawViewsBase 500000、HalfViews、RectGs、AutoLinkMeshSuffix），核对条目、失败及半视图清单。以 `PC_COMPAT_D3D12_TRANSLATED_SHADER_PACK` 指定候选包执行同条件 Demo；使用 `boxpcxs-runner/pipeline/precompile_shaders/Precompile-Shaders.ps1` 完成 Compute 和 `-Graphics` 预热。构建、转译、预热合计最多 8 物理核心。

以同版本宿主、包、根签名及驱动完成前述端到端专项、Strict GPU/XMem/SDK 与 Demo 像素对照后才决定部署。历史候选回执见 `3b47fce`、`3ec70e1`；当前无需保存完成事项或已删除的临时产物索引。
