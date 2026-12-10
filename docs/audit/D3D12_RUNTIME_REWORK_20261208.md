# D3D12 运行时问题与正确性审计

> 基线：`main@add5751`（2026-12-11，纳入 `7c764ba..add5751` 批次及无时限 Release 实机回执 `play_performance_20261211_015652_130`）。仅保留仍存在的故障、合同缺口、源码证据、可执行设计及验收条件；已完成项均已移除，历史回执见 Git 提交记录。性能设计与条件性冗余见[架构优化报告](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md)，宽派发跨仓 ABI 见[专项设计](WIDE_DISPATCH_PLAN_20261209.md)，非 D3D12 跨仓边界见[系统架构审计](SYSTEM_ARCHITECTURE_AUDIT_20261210.md)。外部参考对照严格限于 GDKX/D3D12/RDNA2 硬件行为契约与独立测试（参考实现为 GPLv3，严禁复制代码或标识符）。

## 1. 实机渲染与流式视觉故障

### 1.1 手机屏幕/离屏 UI 内容无法渲染（P0）
- **实机现象与遥测证据**：`play_performance_20261211_015652_130`（`577.78s`，`rec_fail=0, close_fail=0, gfxSkip=0, rtv_mismatch=0`）反馈游戏内手机屏幕内容无法正常显示；`alias_pool_telemetry` 记录 `pl=367(rt=178, nrt=189)`、**`vaRej=31`、`late=3/2`、`fb=33/35.7MB`**，且 `translated_3d_diag` 记录 **`aliasTwinCreated=0, aliasTwinCopied=0`**。
- **源码证据与行为契约缺口**：
  1. **同 VA 放置离屏 RenderTarget 与采样纹理被物理隔离及过早物化（直接命中 `vaRej=31, fb=33/35.7MB, aliasTwinCreated=0`）**：
     - **物理堆剔除**：在 Scarlett `0x2404` GPU 专属别名池（`d3d12_xs/memory/scarlett_memory_domains.cpp:799–809`，零 CPU 上传，只读纹理像素完全来自同址 GPU 写入目标）中，标题常在同一 `titleVa` 同时放置离屏 `ALLOW_RENDER_TARGET` 资源与采样用 `Flags == NONE` 纹理。`d3d12_xs/memory/scarlett_alias_pool_heap.h:1368–1373, 1548–1580` 对页对齐 VA 重叠候选仅保留单个 `bestIdx` 放入共享 `ID3D12Heap`，其余全部标为 `sameVaConflict`（`vaRej=31`）剔除，并在 `d3d12_xs/core/d3d12_xs_device_resources.cpp:2360–2362`（`RecordStandaloneFallback`）回退为物理隔离的独立 `CreateCommittedResource`（`fb=33/35.7MB`）。
     - **过早物化阻断延迟重定向**：当标题先对未物化的同址只读别名纹理 `sr`（`sr->IsAliasedPoolCandidate() == true`，见 `d3d12_xs/scarlett_resource_proxy.h:792`）调用 `CreateShaderResourceView`、后创建同址 `RenderTarget` 时，`d3d12_xs/descriptors/descriptor_writes.cpp:248–266` 的 `shouldDefer` 未包含 `sr->IsAliasedPoolCandidate()`，导致 `sr` 在同址 `RenderTarget` 尚未登记前就被立即物化为空白独立 `CommittedResource` 并固化为静态 `NativeView`，后续绘制永远不再走 `MaterializeCpuMirrorTokenIntoSlot`（`descriptor_materialization.cpp:2411`）的 `ResolvePlacedGpuAliasTargetForSrv` 重定向。
     - **跨格式别名 Twin 门控遗漏**：对比 `d3d12_xs/srv_backing/srv_backing_decode.cpp:5305–5320`（允许 `NeedsCrossFormatGpuAliasTwin` 命中同址 GPU 目标），`descriptor_writes.cpp:170–176`（`ResolvePlacedGpuAliasTargetForSrv`）遗漏了 `srv_backing::NeedsCrossFormatGpuAliasTwin(target.desc.Format, desiredFmt, target.scarlettDesc.Format, target.desc.SampleDesc.Count, /*isGpuWrittenTarget=*/true)` 分支，导致跨格式同址放置 SRV 在进入 `ReconcileDesktopSrvDesc(..., /*allowCrossFormatSrvBacking=*/true)` 前就被直接拒绝（解释了实机 `aliasTwinCreated=0`）。此外 `descriptor_materialization.cpp:2440–2487` 的 `resolvedRedirectSrvState == 2` 快路径在目标指针与格式未变时跳过子资源驻留复核。
  2. **`R137` 动态根常量索引描述符视图默认关闭与指令覆盖缺口**：UI 图集、手机界面贴图阵列与部件材质广泛使用 `s_load_dwordx4/x8` 动态偏移加载 `T#`/`V#` 描述符。当前 `d3d12_xs/scarlett_translated_shader_cache.h:204–212` 中 `GraphicsRootIndexedViewsEnabled()` 默认返回 `false`（除非显式设置 `PC_COMPAT_D3D12_GRAPHICS_ROOT_INDEXED_VIEWS=1`），Compute 阶段的 `rootIndexedViews` 尚未接线；`tools/shader_cache_transcoder/crates/victory-shader/src/resource.rs:609–643`（`root_indexed_view`）仅匹配 `s_lshl_b32`，漏掉了 `resource_address.rs:114–118` 折叠生成的融合指令 `s_lshl1_add_u32..s_lshl4_add_u32`、`s_and_b32` 打包子索引掩码与 `s_mul_i32`；同时 `d3d12_xs/translated/translated_root_indexed_views.h:230–260` 在根常量位未写（`ConstantUnbound`）或越界（`TargetOutOfRange`）时直接中止整份动态计划，而非按硬件语义取确定性 `0` / 绑定同维度空描述符。
  3. **3D 透视/倾斜 `RECTLIST` 零容差 `W` 相等门控与 GS 签名链接边界**：`d3d12_xs/translated/translated_rectlist.cpp:1175–1213` 要求三顶点 `w0 == w1 == w2`（`FCMP_OEQ` 零浮点容差）且屏幕轴对齐，若手持 3D 手机或倾斜 UI 组件对带透视/旋转矩形使用 `RECTLIST`，第 4 顶点合成失效退化为单三角；此外 `:254–296`（`NormalizeRowInterpolationModes` / `SignatureInterpolationMode`）将含 `int` 或 `nointerpolation` 标量的整行 4 分量统一改成 `constant`，若 VS `OSG1` 同行存在 `Linear` 浮点分量可导致 VS-GS 签名链接不匹配（GS `ISG1` 应保持与 VS `OSG1` 一致，仅在 `OSG1` 覆写）。
- **可执行设计与关闭条件**：
  - 在 `descriptor_writes.cpp:258–266` 将未物化的 `sr->IsAliasedPoolCandidate()` 纳入 `shouldDefer`（统一走 `RecordLazyShaderResourceView` 延迟到绑定时重定向），在 `descriptor_writes.cpp:170–176`（`ResolvePlacedGpuAliasTargetForSrv`）对齐 `srv_backing_decode.cpp:5310–5316` 补齐 `NeedsCrossFormatGpuAliasTwin` 准入，并在 `ScarlettAliasPoolHeap` / `d3d12_xs_device_resources.cpp` 复核同 VA 兼容资源共享堆偏移放置；
  - 补齐 `victory-shader` 对 `s_lshl1..4_add_u32` / 掩码索引的识别、未写根字零值/越界空描述符回退及 Compute 接线，经 GPU 回归验证后默认开启 `R137`；
  - 为 `RECTLIST` 补齐 GS `ISG1 == VS OSG1` 签名保持与实机手机镜头顶点/RT 探针核验；新增“先对 `0x2404` 别名池 `Flags=NONE` 纹理创建同格式/跨格式 SRV、后在同 `titleVa` 创建并渲染 `ALLOW_RENDER_TARGET`、最终绘制采样读回像素”的独立 GPU 单测，并以实机掏出手机正常渲染屏幕 UI、零 Debug Layer 错误且 `rec_fail=0` 关闭。

### 1.2 室内间接光噪点、红绿亮点与光照异常（P0）
- **实机现象与已排除项**：`verify_after_input_fix/shot3d_0015..0019`（对应历史同机位 `budgetdel_002/shot3d_0008`、`indoorprobe_020/shot3d_0011`）及 `verify_indoor_volume_20261211_002227_059`（`bookshelf-rcas-comparison.png` / `sharpness-zero`）均复现会见室与宿舍书架墙面的粗颗粒噪点及红绿散点；关闭 RCAS 锐化（`sharp=0:0.00`）与合入 `4b91019` 隐式 UAV 体纹理修正后亮点依然存在（`play_performance_20261211_015652_130` 中 `hwrt_telemetry` 活跃：`tlasBuilds=1,571, blasRefits=15,055, bindHits=11,773`；`alias_pool_telemetry` 仍为 `heapMB=534.6, vaRej=31, late=3/2, fb=33/35.7`）。
- **源码证据与行为契约缺口**：
  1. **【P0 主根因】HWRT `RayQuery` 提升伪造命中三角形顶点与表面几何法线**：在 Scarlett RDNA2 上，内联光追 GI（Screen Probes / Irradiance Cache / Surface Radiance Cards）通过 `image_bvh64_intersect_ray` 命中后直接读取 64B RDNA2 BVH 三角形叶节点 `[tri_node + 0..36]` 的三个物体空间顶点 $P_0, P_1, P_2$，计算命中墙面真实几何法线 $\mathbf{N}_{\text{obj}} = (P_1 - P_0) \times (P_2 - P_0)$。因 DXR 1.1 `RayQuery` 无取顶点位置内建函数且 `d3d12_xs/hwrt/scarlett_hwrt.cpp` 未维护辅助顶点缓冲区，`tools/shader_cache_transcoder/crates/victory-shader/src/emit/ray_query.rs:11025–11135`（`emit_synth_tri_basis`）构造了垂直于 `CommittedObjectRayDirection()` 的伪造正交基顶点，使叉乘结果恒等于**负光线入射方向 $\mp \hat{\mathbf{d}}_{\text{ray}}$**。相邻 GI 探针射向同一室内平面时得到随入射角剧烈变化的假法线，导致 Surface Card 轴向（`±X/±Y/±Z`）抽样错误、掠射余弦权重异常放大、平面距离滤波失效及二次阴影射线沿光线倒退自遮挡。
  2. **【P0 叠加】动态描述符堆 TLAS 未提升至 `RayQuery` 回退遍历全零 UMA 内存 & 外部 Compute 脏位遗漏**：`ray_query.rs:79–86` 中 `VICTORY_HW_RT_HEAP_TLAS` 默认关闭，从描述符堆动态加载 TLAS `V#` 的着色器回退软件 BVH 遍历，而 `scarlett_hwrt.cpp:2590–2690` 拦截 GPU 加速结构构建后未向标题 UMA 写入 RDNA2 BVH 节点，导致软件回退读取全零/陈旧内存；同时 `d3d12_xs/core/d3d12_xs_cmdlist_core.cpp:832`（`OnBeforeExternalNativeCompute`）未置 `cmdlist::kDirtyCompute`（影响 `scarlett_hwrt.cpp:1840` `ExecuteCopy` 等外部原生 Compute pass 后的转译 Compute 重绑），且 `scarlett_hwrt.cpp:2615, 2673` 向标题 postbuild 缓冲写入未紧缩 `AlignUp256(resultMaxSize)` 而非 fence 退役后的真实 `COMPACTED_SIZE`（放大标题 BVH 池占用 2–3 倍）。
  3. **【P1 叠加】`TEXTURE3D` 剩余 3 处布局/小对齐背离**：
     - `d3d12_xs/core/d3d12_xs_device.cpp:359–386` 与 `d3d12_xs/uma_upload/uma_upload_layout.h:396–401` 对含 `ALLOW_UNORDERED_ACCESS | ALLOW_RENDER_TARGET | ALLOW_DEPTH_STENCIL` 的 `Alignment == 4096` 小对齐探测未按 D3D12/GDKX 契约返回 `{UINT64_MAX, 0}`（且 `:396` 存在 `mip0Bytes > 65536` 差一错误），导致多个 `<64 KiB` UAV 体纹理挤入同一 64 KiB 物理页产生假 PFN 重叠；
     - `uma_upload_layout.h:57–76` 对 `Layout == UNKNOWN` 且 `>= 64 KiB` 的 `TEXTURE3D` 仅在 `ALLOW_UNORDERED_ACCESS` 时升为 `64KB_S`，而 `Flags == NONE` 仍留 `4KB_S`（背离 `common/rdna2/layout_core.h:180` GDKX `xg_xs` 规则，破坏同 VA UAV 写 / SRV 读 3D 别名对）；
     - `uma_upload_layout.h:369` 在 `GetResourceAllocationInfo` 跳过了 `ALLOW_RENDER_TARGET` `TEXTURE3D`，而 `ComputeExactAliasPoolXboxSpanBytes`（`d3d12_xs_device_resources.cpp:4581, 4867`）按 `64KB_R_X` 计算出数 MiB 跨度，越界覆盖相邻别名池资源。
  4. **【P1 叠加】无符号打包 HDR 格式替身未钳制负值与 `NaN/+Inf`**：Scarlett 硬件格式 `67`（`R9G9B9E5_SHAREDEXP`）、`116`（`R10G10B10_7E3_A2_FLOAT`）、`117`（`R10G10B10_6E4_A2_FLOAT`）均为无符号有限浮点（负值与 `NaN` 归 `+0.0`，溢出饱和至最大有限值）；`d3d12_xs/scarlett_resource_format_policy.h:208–210, 618–633` 与 `cmdlist_barriers_queries.cpp:1965–2215` 提升为 `R16G16B16A16_FLOAT` / `R11G11B10_FLOAT` 后未对 RTV/UAV 写入及 `ClearUnorderedAccessViewFloat` 做 `[0, maxFinite]` / `NaN->0` 净化，使异常 GI 样本在时域滤波中持续扩散。
- **可执行设计与关闭条件**：
  - 在 `scarlett_hwrt.cpp` 为每个 BLAS 维护 GPU 辅助三角形顶点位置缓冲（`36 B/tri` 物体空间 `p0, p1, p2` + 几何体前缀表，复用现有全部顶点/索引格式解码 CS 并在 `BUILD`/`PERFORM_UPDATE`/`COMPACT`/`CLONE` 同步更新），在 `ray_query.rs` 用真实顶点读取替换 `emit_synth_tri_basis`；打通动态堆 TLAS `RayQuery` 提升并在 `OnBeforeExternalNativeCompute` 置 `kDirtyCompute`；
  - 修正 `TEXTURE3D` 非法 4 KiB 小对齐拒绝、同 VA 非 UAV/UAV `64KB_S` 统一与 RT `TEXTURE3D` 分配跨度一致性，补齐无符号打包 HDR 替身钳制；
  - 独立单测断言斜射盒体房间 BLAS 的提升后 `(p1-p0)x(p2-p0)` 等于真实墙面法线且 `GetResourceAllocationInfo == ComputeExactAliasPoolXboxSpanBytes`；固定存档同镜头重拍会见室与书架帧，红绿亮点与间接光粗噪点消失。

### 1.3 墙壁贴图流式滞后与角色脸颈材质串用（P0）
- **实机现象与遥测证据**：`play_performance_20261211_015652_130` 反馈墙壁高清贴图加载迟缓及角色脸颈贴图串用；遥测记录 `uma_material_telemetry: asyncDetileSubmitted=81,244, asyncDetileCompleted=81,244, mipUpgradesOk=21,526, texStore(live=42,546/51,144, shr=8,598), invalidations=50,668`（后台解铺队列零积压，但跨 VA 内容共享纹理达 **`8,598` 张**）。除 3D 帧率 ~1 FPS（见架构报告 §3.8）将引擎帧驱动流式状态机拉慢 30–60 倍及 `XCRDAPI` I/O 串行（见系统审计 §2.3）外，D3D12 纹理一致性层存在两处直接阻断流式贴图更新的正确性缺陷：
- **源码证据与行为契约缺口**：
  1. **【P0 主根因】全 Mip 跨 VA 内容共享纹理的“绘制期—后台复查”双向跳过死锁**：
     - `d3d12_xs/srv_backing/srv_backing_uma_texture.cpp:200`（`MakeTextureContentKey`）在 `allocatedBaseMip == 0` 时将 `titleAddr` 置 `0`，使初始字节相同的两个不同流式槽位 `VA_A`、`VA_B`（如通用低频占位墙壁或模板角色脸/颈槽位）共用同一个 `ID3D12Resource*`（`IsResourceShared == true`）；但 `UmaTextureCoherencyCache` 与 `UmaStreamingRecheckRegistry` 均按 `ID3D12Resource*` 1:1 建键，在 `:1296–1311` 命中共享复用时仅保留首个 `VA_A`，从未登记 `VA_B`。
     - 当流式管线将真实墙壁或角色脸颈 BC 数据写入 `VA_B`（未同步触发页保护异常）后：绘制期 `d3d12_xs/core/translated_gfx/translated_gfx_caches.cpp:1431`（`SyncTranslatedTableUmaTexturesImpl`）检测到 `IsResourceShared(rawRes) == true` **立即返回跳过哈希检查**；与此同时，后台 `srv_backing_uma_texture.cpp:2453–2456`（`UmaStreamingRecheckRegistry`）在 `allocatedBaseMip == 0` 分支检测到 `IsResourceShared(cachedTexRef.Get()) == true` **立即调用 `EraseByResource` 删除条目并跳过**！此外，即便对未共享纹理，`:2308–2313` 的 `postUploadWatch` 在 `!xcrdapiDirty` 时也会跳过哈希复核直至 5 次观察期耗尽。结果 `VA_B` 永不触发写时分离（COW），长期停留在 `VA_A` 的旧贴图。
  2. **【P1 脏页通知漏扫】`VisitXcrdapiWriteAliases` 命中首个同址映射提前返回**：
     - `d3d12_xs/srv_backing/srv_backing_xcrdapi_notify.h:629` 在遍历 XMem 物理页的多虚拟别名映射时，一旦遇到 `cpu == va` 即提前 `return`，跳过了指向同一物理页的另一虚拟别名池（Pool B）纹理失效标记，导致通过 CPU 别名写入而由 GPU 别名池采样的墙壁贴图只能等待慢速兜底轮询。
- **可执行设计与关闭条件**：
  - 将 UMA 纹理一致性与流式复查改为按 `(guestVA, layoutKey)` 追踪（或对可变流式堆纹理像 `allocatedBaseMip > 0` 一样在 `MakeTextureContentKey` 保留 `titleAddr`，仅在已挂只读页保护的不可变页上允许跨 VA 共享），彻底消除绘制期与后台复查对 `IsResourceShared` 的双向互跳，并在 `postUploadWatch` 退避帧上执行轻量抽样哈希校验；
  - 移除 `srv_backing_xcrdapi_notify.h:629` 的提前 `return`，遍历完同一物理范围的全部活跃虚拟池别名；
  - 构建独立 GPU 单测（`VA_A`、`VA_B` 初值相同为 `P0` -> 首次绘制后仅原地覆写 `VA_B` 为 `P1` 且不写 `XcrdapiDirtyRangeTracker` -> 二次绘制断言 `VA_A == P0` 且 `VA_B == P1`），并在实机固定路线验证角色脸颈与近景墙壁贴图即时更新无串用。

### 1.4 曝光探针与多平面输出边界（P2）
- **源码证据与残余范围**：`play_performance_20261211_015652_130` 中 `present_planes_telemetry` 全程 `twoPlane=6,834, compose2=6,834, dxgiAccepted3d=369, hdrOverlay=0` 正常合成。残余项为：1) Gbuffer/曝光诊断探针对 `<320x180` 或非单层目标的过滤属纯诊断合同，核对不改变真实渲染；2) P13 编码域预乘 alpha 在 HDR10 PQ 输出下对 `overlay.a == 0` 像素（`d3d12_xs/core/queue_state/scarlett_present_impl.cpp:1350–1361` `PSCompose2Plane`）未像 `PSBlendHdr10Overlay` 那样短路直通原场景值，以及 P11 物理 HDR 跨屏切换时的白电平需在实际 HDR 显示器上验证。

## 2. 描述符、纹理与物理资源合同残余

### 2.1 描述符与绑定证明
- **R142 / NEW-DESC-1：** `add5751` 已保留创建期原始 Guest 视图描述、为纹理镜像键注入逐视图 `titleVa` 并补齐 `DeferredUmaTex` 只读重验。残余项为：对 `LazyUav` 投影失败、`LazySrv` 投影准备失败及多 Guest VA 共享同一原生资源时的 `IsTextureSummaryLiveUmaSourceCurrent`（`translated_gfx_caches.cpp:1921` 仍调 `ResolveByNative` 而非按 `entry.titleAddr` 调 `ResolveAny`）补齐双 VA 单侧写入与同址 PFN 重映射的独立 GPU 读回证明。
- **R4：** 显式跨家族 cast 列表未保留供视图解析，待标题实际出现非空 cast 列表时以合法格式组合验证。
- **DESC-03：** 着色器可见采样器堆固定 2048 槽；仅在标题实际绑定 `>2048` 采样器槽时统一 Shader ABI 与高位槽策略。

### 2.2 纹理打包尾与混合所有权
- **打包尾逐 mip 判零（A04 / P2-Proof-B，残余）：** `FindFirstNonZeroCommittedBaseMip` 尾部仍以整区间扫描加回拉首尾 mip 选择基 mip，放置复查与全程刷新区间上传路径需补逐 mip 复核或调整选择语义，并补异或整块布局下 `mip 4 全零 / mip 8 非零`、partial mip 标志、坏读处置与非零 volume Z 的 GPU 读回单测。
- **GPU 布局与混合所有权回归（C04/C06、R34/R64/R66/R67）：** 补 `VirtualQuery` 失败注入接缝、`ResolveContiguousCpuRange` 失败转 `QueryUmaRange` 的真实 GPU 混合所有权对照，以及 3D 非零 Z slice / `array+shrink` 独立 GPU byte oracle。

### 2.3 VA 复用与生命周期
- **Page Directory / R38：** 生产原生堆关闭前同址复用的注销完整性、placed/alias 重建及 ABA 边界需专项运行证明（`play_performance_20261211_015652_130` 中 `slot_memory` `fastHeap=1/1, heapFastMiss=2`，容量非当前瓶颈）。
- **C10-DeferredRegistry（残余）：** 专项矩阵仍须覆盖超过 1024 个活跃列表的首提与重放、双队列并发及逐项 GPU 所有权读回（`uma_buffer_refresh_state.cpp`）。
- **R138 / NEW-RES-3：** 统一保活路径需隔离顺序敏感记录，保证分配失败转交不丢失已录制资源及租约，重复租约仍登记本次 GPU 写；覆盖分配失败、重放和在途 fence。
- **M06（残余）：** GPU 跟踪器对无效/零元素/宽跨度 UAV 仍呈“无记录”而非“未知”，逐资源覆盖完整性标记建立前不得移除消费者侧被动检查。

## 3. 命令录制、提交与查询合同残余

### 3.1 顺序、屏障与队列契约
- **C03-CopyMemoryOrder（残余）：** UMA 支撑范围当前为可见失败、纯 CPU 范围保留录制期复制；需按实际 backing 在原命令位置实现有序 GPU Copy（保留映射 lease 与资源保活）并通过跨 CPU/GPU 生产者顺序对照后方可放行 UMA 范围。
- **C03-PipelineStatistics（功能合同残余）：** 主线已具备 D24S8 内部 blit 与打开的 Pipeline Statistics 查询冲突时的 fail-closed 守卫（`cmdlist_core_internal.h::DepthTwinPipelineStatisticsConflict`）；若标题实际在合法统计区间内触发内部深度/模板同步，需按原命令顺序分段汇总真实统计并排除内部 pass。
- **`DiscardResourceX` 混合子资源状态误丢弃（P2）：** `d3d12_xs/core/cmdlist/cmdlist_barriers_queries.cpp:4521–4549` 在 `self->textureStates.HasMixedState(unwrapped)` 为真时一刀切丢弃 `DiscardResource`，即使 `pRegion` 指向的目标子资源本身已处于合法 `RENDER_TARGET` 或 `DEPTH_WRITE` 状态；需改为按目标子资源实际状态放行。
- **C06、Q3/Q4、R129 消费者等待与 R02/R151 退休排空证明：** `8897400` 已保留稀疏 backing 退役前的历史消费者 fence；仍需补外部不透明命令与 split 时点全链路、队列销毁期间设备移除/Signal 失败恢复矩阵及 `queue_async_sync.cpp` 独占排空守卫用例。跨队列等待由 CPU `HeldQueueHub` 转向原生 GPU `Queue::Wait` 的性能改造见[架构优化报告](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md) §3.8.1，任何同步优化必须保留 copy、purge、upload-use 与消费者 fence 四项退休门。
- **WAIT-01（残余）：** 尚缺“待完成生产者存在时 `GpuValueSyncHub::CheckValueWait` 先保持、完成后复查目标地址仍不可读则依赖失败”的定向用例。
- **P05（残余）：** 尚缺固定功能去重缓存的 CPU 时间量化及与 Bundle 交错时的端到端像素断言。

### 3.2 API 与查询边界
- **D3D-06：** 用真实 Shader Pack 复验异步 Compute PSO 包装对象本地私有数据与设备查询语义。
- **PSO 磁盘作用域：** 核定 `DXGI_ADAPTER_FLAG_SOFTWARE` / `DXGI_ADAPTER_FLAG_REMOTE` 排除策略，同时保留软件测试夹具的正式磁盘库验证路径。

## 4. 验收约束

渲染、资源身份和队列同步改动均须保留真实 GPU readback、像素、fence 及错误路径 oracle；在相同源码/DLL/Shader Pack 条件下通过 CPU、GPU、XMem 和 SDK Strict 门禁（构建、转译、预热并发合计不超过主机物理核的一半，即 8 核）。物理内存归属与回收（H04/P08/H04b）统一在[架构优化报告](D3D12_ARCHITECTURE_OPTIMIZATION_20261209.md) §3.5 按真实硬件回执验收。
