# D3D12 运行时正确性与性能改造计划

- 初版：2026-12-08 22:53（项目机器 UTC+08:00）。
- 初版基线：BoxPCXS `1b8f3e4` / 生产改动 `3137064`，另有正在开发的 Step 2c 后续工作区差异；ViceBox `b0a1097`；本地 LARP `9b3d8db`、Foxhound `5e44415`。
- 范围：D3D12、XMem backing/资源身份、Descriptor、UMA、Barrier、队列、readback、HWRT 宿主资源、Present/FSR 的运行时集成。**暂不修改游戏 Shader 转译器、现用 PCSH 绑定 ABI、Shader Pack 或游戏内容。** 内部 GPU 辅助 pass 的调整也须独立证明正确性；涉及 ABI 变化的长期方案留待单独批准。
- 状态：本文件为实施计划，所有新增任务默认 OPEN；“已有”指现行源码已具备的基础设施，不视为新任务完成。冗余删除、测试重组、历史兼容及全量门禁的既有 ID 仍由 [冗余审计](REDUNDANCY_AUDIT_20261208.md) 维护，本文件不重复编号这些工作。
- 许可：LARP 与 Foxhound 为 GPLv3 系列许可，BoxPCXS 为 Apache-2.0。仅参考行为契约、设计和公开接口，独立实现；不直接复制参考源码。参考工程均未执行本机同场景性能测试。

**当前验收分工（2026-12-09）**：性能和内存以确定性 Voxel Demo 衡量；真实游戏只验画面和运行正确性。两者均显式 FSR Off。历史性能基线与最近游戏运行结果见 §1 当前基线。


## 1. 当前基线与阻塞

- 历史故障基线：R36 Step 2c 与手动运行出现 DXGI_ERROR_DEVICE_HUNG，DRED 未取得 breadcrumb/page fault。Step 2b 录制/关闭失败为 0，但近黑画面、曝光/光照、UAV fail 与 Device Hung 须分别验收，不得以零录制失败判定通过。
- 确定性 Demo 基线（FSR Off，uma-heavy-stress，960×540，60 帧 × 4 dispatches）：原生 PC 中位/P95 为 1.425/2.729 ms；BoxPCXS 冷启动 9.937/13.188 ms、热运行 10.187/13.777 ms；冷热终帧逐像素一致。仅为历史基线，不作收益结论。
- 最近游戏运行（verify_auditbatch_gameverify，Release，210 秒）：按时限结束（timeout_ok），无崩溃与设备移除，107 个 3D 帧，Compute/Graphics 预热 1034/1034 与 1319/1319，录制/关闭失败均为 0。室内闪烁与 Device Hung 仍未定位，不以本次运行关闭。
- 非关键兼容覆盖待核：GDKX ResolveSubresourceRegion（0x378）仍为明确不支持；Present 合成固定线性滤波，与 LARP 相同，非互为像素 oracle。只在查实标题需要时做合法子区域/滤镜图案验证。

### 活跃缺陷与兼容差异（未完成）

本地参考 LARP `9b3d8db`。下表只列未做完的独立事项。共 **35 项可行动缺陷/兼容差异或诊断错误**：实机复现 2 项、源码定位 33 项；另列 3 个优化机会、一个探针覆盖缺口与一个输入契约待证项，不并入 35。共用 C01–C06 对应的是上层任务，不重复计数。室内光照与 Device Hung 不从源码类比直接建立因果。

表一为已追到触发条件的源码对照，并无相应游戏归因；表二显式标证据。小实验先用已有正向 CPU/真实 D3D12 oracle；性能与内存只用 FSR Off 例程，游戏只在确需画面/稳定性时进入。

| ID / 排查优先级 | 触发、代码与预期症状 | 最小独立验收 |
| --- | --- | --- |
| Q7 / P0 稀疏解绑与视图代次 | `RetireUnmappedRanges` 按 piece 的完整跨度相交退休；`descriptor_views.cpp::PurgeUnmappedNativeViews` 按首地址建立索引，再只探 `viewVa,1`。首地址仍可读而中间页撤销时，旧视图可能保留，`uma_budget_trim.cpp` 仍确认 purge 序列。LARP `pieces.rs::released/meeting` 按实际来源区间相交淘汰整个 piece，并推动关联宿主范围换代。 | 多页视图只撤中页，确认整个承载 piece 的旧 binding token/generation 在 CPU 侧失效；相邻不相交视图保持；新映射能正确再绑定，在途对象仍由 fence 保活。不提交已经撤页的视图。区别于只撤首地址的原 N1 用例。 |
| Occlusion / P1 内置深度同步 | `VTableBegin/EndQueryX` 直接挂原生 occlusion，D24S8 孪生深度同步的 `translated_depth_plane_blit.cpp` 在同录制中用 depth ALWAYS 画全屏三角形，会成为潜在查询样本。LARP `host.rs` 以 `query::outside` 给内部深度操作分段；[微软查询契约](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_query_type)区分普通计数与二值查询。先前 280 s 的查询 begin/end 各 4131、深度 blit 292 仅说明两类功能出现，不能证明同一查询内重叠；D24 数值等价也不验证计量。 | 合法 Begin→仅内部深度同步→End/Resolve，读回深度正确而 title 计数为 0；正常 title draw 的正对照 >0，并覆盖普通及二值。保持所有已累计的查询段，不用同一 slot 直接重开。 |
| L5 / P1 源纹理最后一位 title owner | `cross_format_alias_twins.cpp` 的登记项强持 source 和 twin，`OnSourceDestroyed` 在当前源码只见测试调用；`OnScarlettResourceDestroyed` 的最后 binding 分支清了 `ResourceAliasManager` 的另一种 shadow twin，却没有跨格式 registry 解绑。LARP `Resource::drop` 断开 staged cache，运行中的资源另由提交保活。风险为旧缓存项/资源长留，不是已观测的游戏泄漏。 | 两个 wrapper 共原生 backing：先释放一个勿清，最后一个移除新查找；已在途 holder 仍持两端直到 fence。分开核对 native-only 互操作与未包装资源，不宣称补上最后 wrapper 入口即覆盖全局。 |
| Q5 / P1 32/64 位尾写顺序 | `recordedValueWrites` 本来按 title 录制顺序；`queue_exec_present.cpp` 将 deferred32 单独放进 completion callback，64 位经 `PublishBatchDeferredWritesLocked`。普通回收先 callback 后宽写，压力路径顺序又相反；同一自有对齐 8 字节的 64 位再低 32 位覆盖可得到错序值。LARP `host.rs` 同一序列按录制宽度依次发布。 | 用共享生产规则做短 CPU 正例：64→低32 与低32→64 的最终字各自精确，普通完成与同步收尾同序；保留 readback 先完成、写完后才通知和独立 BVH marker，不制造挂起或不可达队列等待。 |
| H04a / P1 剩余混合纹理物理归属 | 64 MiB 父堆 + 40 MiB placed + 80 MiB 独立 committed 的两层问题须分开：预算决策错把 24 MiB 实际 free 算成 0 已单独修复，本行只保留总物理量、独立 committed 归类及 native 退役。总量估算仍有逻辑 120 MiB 而非理想 144 MiB 的例子，未以本次测试证明游戏差额。 | 以独立 committed 真原生 L0/Card/native lease 修正总口径，保留同一 `LiveSrvTextureBytes` 逻辑账，最后原生引用对称释放；不能把已验证的回收决策当作总量或驱逐验证。 |
| H04b / 余下的 staging 口径 | 普通 one-shot UPLOAD、PageDir 正常未入池的 UPLOAD/READBACK、普通 SmallReadback 现在已分别实机核对。老工件没有逐笔从账到资源的证据。 | 剩余在 BAR 路线、legacy weak budget 跨 budget teardown 的外部持有、和真实高压/竞争情况下的 scope；不得以普通小资源的 PASS 当已覆盖或证明触发现有画面。 |

**次级源码差异；Q3、Q4 与 HWRT Compaction 列为独立优化候选，不计确定缺陷。**

| ID | 确切范围与验证边界 |
| --- | --- |
| Q3 生产端发布点 | Box `WriteFrameMarkerX`/64 位入口只登记，`RecordBatchWrites` 将已提交值都系在整批 `completionFence/writebackPoint`；LARP `list.rs/host.rs` 在已知等待目标处结束该 producer part 并单独发布。不与 Q1 的消费者分段或 Q5 的宽度顺序混同；仅在证明目标被等待后用轻量 marker + 普通 suffix 核对，不全量拆批，不声明本次卡顿收益。 |
| Q4 跨队列保守等待 | `queue_async_sync.cpp` 的 last-writer hand-off 在换原生队列时等上一队末尾；LARP `host.rs` 可依据范围和 layout 选择。只能为完整证明互不相交的请求去掉等待；普通双队列独立 Copy 正确读回，重叠和未知范围仍保守。合入 P03/P06，不重复计数；不把原生 Compute=0 当作没有 guest Compute。 |
| R3 窗口宽高比 | `scarlett_present.cpp`/`scarlett_present_impl.cpp` 的满幅合成/传统 HWND Stretch 缺等比目标矩形；LARP `planes.rs`（`c0b9918`）按物理客户区居中。16:9 图在 1920×1200 为 1920×1080、上下各 60 px；加 16:9/宽屏/显式子矩形对照。按 [DXGI_SCALING 文档](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/ne-dxgi1_2-dxgi_scaling) 单换枚举在 legacy HWND 不足。未查实本局出现。 |
| R4 显式跨家族 cast list | `CreateCommittedResource3` 对应 `0x3F8` 只用列表决定是否升同族 typeless，未保留该列表给视图解析；LARP `resource.rs` 保存并传实际允许格式。[微软格式列表](https://microsoft.github.io/DirectX-Specs/d3d/VulkanOn12.html#format-list-casting)允许能力支持的合法同字节宽度解释。正例 RGBA8_UNORM→R16G16_UINT：原始 `01/02/03/04` 应读 `0x0201/0x0403`；以明确能力或合法回退验证。无当前标题实际非空列表的证据。 |
| R5 Packed HDR 的 RT/UAV 替代精度 | 不支持原生 RGB9E5 目标时 `scarlett_resource_format_policy.h` 优先 R11G11B10；LARP `resource.rs` 用 FP16。RGB9E5 中红 `257/256` 可由 FP16 表示，在 R11 近 1 量化为 1。用有效 RT 写/采样对照 Pixel，另检查非负 clamp、alpha、显存成本。与原始 R32_UINT 的共享位重解释及已测 HDR Twin 不是一项。 |
| R9 QUADLIST 顶点号 | 主机 `translated_ia.cpp` 对有普通逐顶点输入的非索引 Quad 复制 VB `012023` 再 DrawInstanced 六点，使同时使用 `SV_VertexID` 时看到连续 `012345`；须保留重复顶点身份。对照已有合成 IB 的正常索引绘制，合法着色仅把 ID 映到颜色、两实例。LARP Quad 近似不作为 oracle；未确认标题命中。 |
| HWRT Compaction / P2 | `scarlett_hwrt.cpp` 合法 COMPACT 实际已发，但按源 AS 容量分配目标 slab，未以已完成 compacted size 缩小占用；LARP `rt.rs::compacted_size` 有已就绪尺寸门控，缺值回退。优先用普通小 BLAS 录制合法构建/读取已完成 size 后，对照内容和 slab byte lease；不靠猜测尺寸或篡改地址。当前仅内存机会，不是缺 ray trace。 |
| HWRT 会话 teardown / P2 | `ScarlettDevice::Release/DestroyDeviceFastState` 的正常释放路径未看到清 singleton HWRT；release API 已存在，当前已见显式调用在测试，不能排除外部调用。核对最后一个真 native/session owner 结束后再清已退休 AS/pool；另测两个 wrapper 共设备时不能提前析构。不是 L1/L2 已修的地址簿/撤映射。 |

**新增独立台账**。以下各行尚待修复或尚有正向验证未完成；“源码”不是已复现游戏故障，“待证”不计作确定缺陷。

| ID / 证据 | 触发与影响 | 最小独立验收 |
| --- | --- | --- |
| C01 / 实机 | 旧 `711CCE3A…` 室内在 326.578 s 报应用 `DEVICE_HUNG`（DRED 未开）；新 `24A3C47A…` 的 DRED 轮无应用 trap，但时限退出异常且 Windows 单独证实 141。不能用 Present6712/7449 或最后队列进度指认为故障指令，不把 Windows 证据与旧 trap 等同。 | 保留既有原始工件；以后有明确诊断窗口时创建设备前开启 DRED，同路线/pack/FSR Off 观察自然复现，不人为制造挂起、不把时限内没发生当作修复。 |
| C05-Indoor / 实机 | 旧固定视角真 Present6701–6711 灯芯按奇偶明灭；新原生 ordinal184/187 的灯光差异已见于 P0，最终合成不是两帧差异的首次产生阶段。原生 GI/曝光与 Off bypass 之间仍未定位。同场设备移除是独立事件。 | 同镜头逐真实 Present 采相邻明暗、真实 A/B 资源、producer/Copy/fence 及 Off 前后和 P0/P1/P2；先定首个错误阶段，再选修复。详见上文静止灯光事件。 |
| C04-NeutralGraySignal / 源码 | `srv_backing_upload.cpp` 的 NeutralGray 填充与重叠 mip Copy 共用同一 ring。两条都先提交 Execute 后发 `Signal`；失败只暂存目标（Copy 还暂存源）引用，`slot.fenceVal` 仍为 0，另一次正常分配仍可把该槽视为空闲并重置 allocator、覆盖保活。在原工作未完成时不满足 [Allocator::Reset 合同](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandallocator-reset)。区别于其它 uploader/Detile 的失败时直接释放：此处是引用仍在却无不可重用状态。未观察实机触发，不归因室内闪烁或 Windows 141。 | 区分未提交、已提交有完成点、已提交未确认完成；同时覆盖 owner Release、析构、设备重绑及 idle。现 `ResetLocked` 可等待尝试但未成功的 marker 后仍释放，idle 在首次未发布成功 marker 时也可提前返回。需要同一 queue/fence/代次的已排入并实际完成标记；超时、设备移除或未知值不当完成。允许恢复验证时先做独立状态机，再做正常填充、overlap、退役及像素读回，不制造原生 Signal 错误。 |
| C06-Lease / 源码 | placed-buffer selective readback 的提交快路用当前 backing tag + token 猜布局，而实际可安全发布仅在该录制捕获 `PlacedBufferReadback::selectivePhysicalLayout_`。不是图像 readback 的 layout 问题。 | 同一自有映射的「已登记未捕获→确实捕获→重新初始化清空」CPU metadata 验证，不放行无生产 lease；验证已获得 lease 的正常路径。 |
| C06-TexState / 源码 | `MappedTextureReadbackHub` 对普通 UAV-only、原生 UAV 状态未衰减的 DEFAULT 纹理固定发 COMMON↔COPY_SOURCE；LARP `copyback.rs` 取真实 layout。旧 1×1 统计无法证明这是当前曝光。 | CPU planner 核对真实 UAV 前后态，未跟踪与 split 延后；修后只提交合法的状态转换和小纹理回读，再查正常 UAV 使用。 |
| C03-PredLatch / 源码 | `VTableResolveQueryDataX` 为了 CPU 镜像临时清谓词再按原地址重设；同一槽后来改写后能重新取得新值，但 [D3D12 谓词](https://learn.microsoft.com/en-us/windows/win32/direct3d12/predication)应保持游戏显式设置时锁存值。旧游戏遥测 `pred(set=0)`。 | 两次正常结束的 query 在同一合法槽写不同结果；只由 title 显式设一次 predicate，另验内部镜像不改变后续正常图块及 readback。 |
| C03-BundleOM / 源码 | `VTableExecuteBundle` 进入前调用 `RestoreTextureStates`，可能释放父 list 已绑定的 RTV/DSV 原生状态；Bundle 继承 OM 绑定，不能自己再设置 render targets 或 ResourceBarrier。现测试主要是 compute bundle。 | 不执行不匹配状态；修后用普通继承的 color/depth 色块，分别比较直接 Draw 和 Bundle 的回读，父录制接口与其他有效 bundle 路径不变。 |
| C03-MSAAQ / 源码 | 同一标准 pattern 的 4× 已 typeless 彩色 RT 可从 `CreateCommittedResourceX` 快路保留 Quality，typed D32 升级却清为 0；PSO sanitize 与 Draw signature 又忽略这个差。LARP 保留资源与 PSO sample desc。 | 能力允许时仅先合法创建设备/资源并查两端元数据，不绑定已知 mismatch；修后用匹配 color/depth 画斜边+Resolve 与普通 Quality=0 对照。 |
| L6-OffDescriptors / 源码 | `ffx_xbox_runtime.cpp` 的 FSR Off 宿主双线性每 context 64 组可见 SRV/UAV，按取模重复写，未按实际 fence 选择；CPU 锁不保护 GPU 在途，[D3D12 descriptor 表](https://learn.microsoft.com/en-us/windows/win32/direct3d12/advanced-use-of-descriptor-tables) 要求保持。总旁路 178 次不证明同 context 的旧项还在途，更不直接解释两相。 | 先用生产分配器元数据断言在途 slot 不覆写；改后用正常合适输入回读，不能在原生 GPU 提交故意非法覆写。 |
| L7-TwinPredicate / 源码 | `SyncKnownWrittenTwinsForRecording` 在条件关闭的合法 title draw 前录入内部 Copy，并立即写入 clean journal；D3D12 的 `CopyResource/CopyTextureRegion` 受谓词控制。随后同一列表清谓词，源 epoch 未变，下一笔有效 draw 可能错跳尚未实际执行的 Copy。不同于 L4 丢弃 journal、C03-PredLatch 重绑。旧室内 `pred(set=0)` 不支持归因。 | 先在 production 录制策略核对 conditional Copy 不设 clean；修后用合法源内容 A→B、条件关闭 draw→清谓词→正常 draw/readback，保持原 title 谓词锁存，实际 Copy 必须执行。 |
| P09-Studio / 源码、窄实现编译通过 | 已在 typed 单平面 RGBA8_UNORM，输入 `RGB_STUDIO_G22_NONE_P709`、输出同格式 full-range SDR 时禁止直拷，编码值 16/235 按公式扩为 0/255。其它格式/覆盖层/HDR 不套此规则。并非修正 Rec.709↔sRGB 全部传递函数。 | 仍缺 RTX 上真实单平面 P0=16/235、合成 P2=0/255 的两色读回；相同 full-range 对照不变。与当前 cs=0 的室内闪烁分开。 |
| P10-scRGB / 源码 | FP16 HDR scRGB 直接复制保留有效负分量，现有合成/输出提前 `max(x,0)`；透明黑零 alpha 层让原应不变的底图从红 -0.125 变 0。见 [Advanced Color](https://learn.microsoft.com/en-us/windows/win32/direct3darticles/high-dynamic-range)。 | 在相同 FP16 HDR 输出下比较直拷和零 alpha 覆盖小色块，独立保留合法 >1 和负值 controls；不以 tonemap 到 SDR 的 clamp 做 oracle。 |
| P11-OutputRefresh / 源码 | 相同尺寸/格式的窗口移至另一显示器或系统 HDR 变更，`DetermineDesiredSwapchainColorSpace` / output support 缓存依赖 swapchain 重建/resize 刷新。SDR 缓存还可能使 FP16 提前降为 8-bit。 | 未来用有能力测试机同窗口同尺寸、已控制的显示器能力切换，预期不 resize 也更新 HDR 选择；这次未更改用户 Windows 设置。 |
| P11b-OutputAppliedState / 源码 | `scarlett_present_impl.cpp::ConfigureSwapchainColorSpace` 的回落在 SDR 不受支持或 `SetColorSpace1` 失败时仍写 SDR、标 valid 并缓存 desired，下一次同 desired 可直接返回。合法的同尺寸 10-bit PQ→SDR 转换中，若之前 PQ 已成功，失败后缓存仍可误报 SDR，影响合成编码选择及 P2 元数据。[SetColorSpace1](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_4/nf-dxgi1_4-idxgiswapchain3-setcolorspace1) 有独立成功/错误结果。本项区别于 P11 的显示器/OS HDR 刷新，未证实游戏命中。 | 区分已应用、请求及未知状态。以后用合法模拟 swapchain 验 PQ 成功 → 同尺寸 SDR 首次失败 → SDR 后续成功；旧状态或 unknown 如实标注且不能封住重试，不在用户显示器上人为制造失败。 |
| P12-NarrowPlane / 几何已验，像素待验 | 归一化 UI 覆盖的窄矩形在输出下采样时两边可能取整相等，旧代码会当未指定并变全屏。现有效塌缩轴保留小数边界，正常未指定/普通量化不变；独立 CPU 正例和生产重链已验。 | 仍需独立真实像素：黑底上的合法白窄条只覆盖实际像素中心；无中心时透明、无矩形才全屏，不以 CPU 几何等同实际 shader/scanout。与底图 R3 和 P1 色彩无关。 |
| P14-HdrWhite / 源码 | HDR10 手动合成 SDR UI 的 `kSdrWhiteNits` 固定 200；[Microsoft 的 reference white](https://learn.microsoft.com/en-us/windows/win32/direct3darticles/high-dynamic-range#match-your-apps-reference-white-to-the-os-sdr-reference-white-level)允许跟随系统或应用提供用户值，LARP `hdr.rs/planes.rs` 有独立配置。差的是 UI 的绝对亮度，不是 HDR color-space 缓存或 Studio levels。 | 外部合规测试 fixture 分别注入两种已知 SDR 白参考，黑 HDR 底的白 SDR 覆盖应输出相应 PQ 值；不改用户现实屏幕/设置。 |
| PROBE-ColorSpace / 源码 | `scarlett_present_capture.h` 的 P2 录制保留 DXGI 格式、不锁存实际输出色彩空间；合法 10-bit Full SDR 和 HDR10 PQ 若 RGB 码相同会生成同灰 BMP，但其物理亮度含义不同。新版 P2 元数据已锁存 presenter 当时配置的 output route、HDR 标记及预览含义，旧无字段的工件仍 unknown。室内证据仅是 SDR，不能当原生 HDR 转换验收。 | 录制时记录确切 native colorspace 和预览口径，不添加 GPU Copy；同字节分别带两种合法色彩空间，旧缺字段保持 unknown，不用当前输出猜过去。 |
| H04c-PlaceFreeMetadata / 源码 | `srv_backing_uma_texture_pools.cpp::PlacedPoolHeap::Free` 若插入 `freeSpans` 失败，会吞错误，仍扣减实际 live bytes 并通知 `ReleaseStreamedHeapSpan`。所以活租约计数可正常下降，但仍存活的父堆内，该洞不在 allocator 可用区间；由 total 减 taken 得到的预算 free 仍包含它。该问题不等同于 H04a2 独立 committed 归属，也不代表会重叠分配；未观察实际元数据分配失败。 | 未来先用纯账目/slot 状态检查分别保存 live、可重用和暂不可用字节；对照普通相邻合并及真正空父堆能退休，再验证正常资源分配。不用实机内存压力诱发故障。 |
| H15-HeapCandidateRank / 源码已改，回归暂停 | `PlacedUmaTextureHeapPool::TryCreatePlacedTexture` 的旧 inline sort 比较每次都读取变化中的 usedBytes，Allocate/Free 使用各 heap 自己的锁，与同一原子读写并存不保证排序比较固定。现每候选先采样，真实 fit 仍在锁内重验；未复现驱动故障，不宣称性能。 | 后续可按新小 CPU selector 验固定键/相等元素，另做普通置位回归，保 64 inline、overflow 与原生命周期，不制造旧竞争。这轮未运行。 |
| PSO-DiagPrimary / 源码已改，回归暂停 | `device_fast_state.cpp` 后配设备 B 发布 weak library/compiler，旧 A 退出曾能清掉它，包括 A 没发布过的情况。受影响的是 cmdlist 遥测和 `NotifyPresentFrameEnd` 约每 5 秒条件调用的 `library->TrimIdleState(false)`，不是停掉编译；独立 prefetched/worker 修剪不受这一判词控制。现只在同一个 mutex 且两项 control-block 均匹配时清理。 | 正常 CPU A→B、更老 A/无发布旧 A 不清 B、当前 B 才清；检查空 pair/过期 weak 不误删不同 owner。源码静态验收，未启动设备或测游戏性能。 |
| OBS-BarrierTraceRegistration / 源码 | `d3d12_xs_exports.cpp` 在包装设备/原生接口分流前，每次在 `PC_COMPAT_D3D12_TRACE_BARRIER_ORIGIN` 且 InfoQueue1 可用时注册回调，成功 cookie 未保留。[同适配器可复用原生设备](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-d3d12createdevice)，[多个 InfoQueue 回调依次执行](https://devblogs.microsoft.com/directx/d3d12-debug-layer-message-callback/)。重复注册可使同一消息多占采样额度，不是 barrier 执行错误。 | 按原生设备身份绑定注册与回收，覆盖两条返回路径，不以进程 once 或只比 LUID 代替所有权。以后用同设备两次正常创建和受控 InfoQueue 应用消息验单次采样；不影响其他注册。 |
| OBS-VramGpuUploadOwner / 源码 | `d3d12_xs_runtime.cpp` 的 feature cache hit 返回设备 A 的能力，但只在 miss 更新全局值；`queue_exec_present.cpp` 将它写进当前主预算的 `gpuUploadHeap=`。不同能力的 A→B→A cache hit 能把 B 的标签报到 A。实际上传策略读取独立设备能力。 | 让该字段随同一预算快照报告；用两个正常 A/B 预算快照验证不串线，不能只给 cache hit 补写全局变量。不据此推断分配、落地或预算错误。 |
| PROBE-ActiveP0Identity / 源码已改，离线验收；原生 capture 待验 | `0a88d56` 明确记录重排后的实际 P0 token、scene、Present interval 和执行队列；确认仍保留原 `tokens=A/B`。严格工具在新协定下核唯一 P0、实际完成的预览、字段无重复、同队列/同 interval，拒回退混合新旧工件。真实旧工件仅首 token 非零、第二为零或同值时可明确标为旧假设。 | [离线 10/10](../../../vicebox/runner/build/dot_sol_p0_schema2_20261209_1132/passed-offline.log) 及 [隔离生产重链](../../../vicebox/runner/build/dot_sol_p0_schema2_20261209_1132/p0-link-receipt.json) 已证，尚缺真实两层 HDR 新取证 bundle：确认 A/B、实际 P0 B 的同一原生队列和 interval、同时完成各 plane readback。未验证原生画面，不反推旧工件的真实 P0，不归因室内闪烁。 |
| PROBE-CloseFrameSelect / 源码 | GBuffer draw-time 记录 `gbufferCaptureFrame`；同一 `VTableClose` 的正式 GBuffer 路在 frame 不同会报 `frame-changed`，而 PassProbe 的旧附件分支仍只检查 draw count 与 RT0，使用当前 `probeFrame` 给此前选择的 RTV/DSV 打标签。独立 `present_matched` 不能证明 draw-time 附件属于该 interval；严格取证链仍需实际匹配 GBuffer snapshot，未据此否定原画面证据。 | 以后以 scene 与 Present interval 两者一致为旧附件有效条件。分别核同 scene 跨 interval、scene 也变化、同帧对照；跨帧只允许满足自身选择条件的普通 Close 附件，不复用旧 GBuffer 选择。保原配额、正式 snapshot 和实际渲染。 |
| PROBE-Small / 诊断缺口 | 专项 pass probe 过滤小于 320×180、非 depth 多层/3D，未纳入部分 D24、原生 RGB9E5/R32_UINT。加 pass hash 无法读 1×1 曝光与 3D GI，不把缺采当 0。普通非数组颜色 RTV mip0/1 的 GPU 像素验收已单列，不扩张到这些形状。 | 共享已存在的小 footprint/合法深度 plane 读法，单次定向事件序号、资源代次、格式 metadata 和实际数值齐才报告；不扩展全量扫描。 |
| P13-EncodedAlpha / 待证 | 对编码域预乘的 SDR 上层，当前先解码预乘 RGB 再合成；白底+半透明白色在某些输入契约应仍是白，实际公式约 220/255。GDK Present 标志未明确 alpha 域，目前不足以判标题的实际约定。 | 先核 title plane 1 格式/alpha，再用已声明编码预乘与线性预乘两对照；不计为本局实证或把 HDR 负值条目重复计数。 |

**诊断边界（不计新增问题）**：旧室内每 12 帧的原生采样只有一相；新版已有构图匹配的两种 P0 亮度，但采集序号 184/187 不相邻，不代表标题原生 A/B 或 GI/曝光已捕获。用实际写入资源和已完成的 Copy fence 归因，不以汇总曝光形状补缺。旧 [B3 DRED 正向对照](../../../vicebox/runner/build/dot_b3_dred_verify_20261209_024525/report.txt) 只说明另一个 DLL 能采样。R8 的已验 demand 刷新已转出；早先同帧裸 CPU store 后的 descriptor cache-only 仍读红，不等于送了真实 dirty 再失效；仅保留待核其正式合同。

## 2. 正确性任务（先于激进性能改动）

| ID / 优先级 | 修改范围与参考 | 实施和验收 |
|---|---|---|
| C01 / P0 Device Hung | `core/queue_state/queue_exec_present.cpp`、DRED、`scarlett_sync_diagnostics.h`；参考 LARP `host.rs`、`barriers.rs`、`tdr.rs` | 保留稳定基线与新 DLL 的版本/pack/driver/环境指纹；开启 DRED、提交历史和必要同步事件，捕获 Direct/Compute/Copy 的 last submitted/completed fence、native list/PSO/资源/Barrier 位置。用相同场景分步 A/B（先隔离 Step 2c 改动，避免混合变量）；获得可复现故障和具体生产者/消费者。修复后至少跑过前两次崩溃点并完成固定 260–300 s 场景，零 Device Hung/Removed、零强制超时退出异常。 |
| C02 / P0 Alias / PFN / backing | `scarlett_alias_pool_heap.h`、`scarlett_resource_proxy.h`、`core/d3d12_xs_device_resources.cpp`、`cmdlist_side_state.cpp`、WritableBufferFamily；LARP `poolheap.rs` / `regions.rs` / `shadow.rs` | 复用现有资源身份、PFN mapping lease、拓扑 generation 与 GPU 写入 tracker，明确 reservation、Xbox PFN、Host heap+offset、binding token、owner epoch 是不同概念。仅在同字节映射或已证明 discard/clear/别名切换契约时跳过复制；VA 不相交、同 heap 或同 reservation 单独不足以证明生命周期互斥。Step 2c 正在尝试将 GPU alias buffers 转入 1:1 PFN tiled family，必须验证该路线而非再新增平行 backing。验收：同 PFN 双 VA、同 VA 部分重叠、跨 pool、独立 fallback、映射重建、旧 command list 在飞行中、真实 GPU 双向写读、canary 和资源退役；零 untracked-writer，且不以删除必要 copy 达成指标。对应 R05/M01/M06。 |
| C03 / P0 Barrier 与外部 Pass | `core/cmdlist/cmdlist_barriers_queries.cpp`、`core/cmdlist/cmdlist_side_state.cpp`；LARP `barriers.rs::side`，提交 `365b248`；Foxhound `62c5d6c` | 审计 Xbox Enhanced Barrier、split、discard、UAV、Depth Twin 和 native 状态。规范化非法 sync/access 组合，SYNC_ALL 单独，SYNC_NONE 与 NO_ACCESS 配对时保留，split 语义另处理；统一内部 Pass 前后 layout/access/ownership 追踪，按真实宿主状态发射 Legacy/Enhanced Barrier，保留 ABI 与硬件 fallback。新增 Debug Layer + GPU readback 回归（RT/DS/UAV、alias、copy、split、external state clobber）；禁用无证据的全局 barrier 删除。 |
| C04 / P0 Sparse 与跨队列 | `scarlett_sparse_buffer_pool.h`、`srv_backing_decode.cpp`、`uma_auxiliary_queue_wait.h`、`queue_async_sync.cpp`；LARP `host.rs::tiles_send`（`0cf2a35`）、`queue.rs`（`6e1c82a`） | 核对待 Copy、正在飞行 Graphics/Compute、Map/Unmap 和 PFN 重用之间的 fence；当前 copy queue 批处理先 unmap 再 map 再 copy，需要证明待 copy 源/目标仍有效。使用精确 resource/range lease，按队列完成值退休；已有 HeldQueueOp 的 ComPtr fence 保活须保留，不重复添加。回归：copy producer 跨 queue、未提交 copy、即刻重映射、allocator/list Reset、queue held signal/wait。 |
| C05 / P0 黑屏、景深与合成（FSR Off） | `scarlett_present.cpp`、texture/view reconciliation、现有 pass probe；LARP `dof.rs`、`passrec.rs`、`planes.rs`、`hdr.rs` | 固定暂停前镜头，逐 pass 采样原始 depth/stencil 与 twin、HDR/曝光、autofocus 和景深 composite、tone mapping、P0/P1/P2；记录格式、subresource、写入归属与状态。验证外部 pass 状态恢复与 reversed/infinite depth，不关闭景深掩盖失效，不以替代 ambient floor 修图；游戏全程 FSR Off，不做 SDK/Bypass A/B。 |
| C06 / P1 Readback / Descriptor 发布 | `queue_async_sync.cpp`、`cmdlist_side_state.cpp`、`scarlett_writable_buffer_publication`、Descriptor mirror/token；LARP `copyback/readbacks.rs`（`590f3e7`）、Foxhound `de5ac0d` | 检查 GPU completion 后写回的 generation/token/地址和 alive 状态，防止旧 hash/旧映射回写；重新核对 CPU guard 被外部 VirtualProtect/重映射改变后的失效。保证已提交 descriptor/CBV 快照不会被裸写覆盖；修正不完整 UAV 扫描的诊断覆盖，而非忽略 unscanned。针对 readback concurrent remap、CPU/GPU 双写、descriptor reuse、counter、lazy token、short span 运行 oracle。 |

## 3. 性能实施任务（现有 PCSH ABI 内）

以下排序是基于当前调用量和参考设计的初始优先级，最终按 P00 采样数据调整。

| ID / 优先级 | 现有代码及参考设计 | 实施目标与量化指标 |
|---|---|---|
| P00 / P0 基准与采样 | Runner `-Profile Performance`；`core/gpu_pass_profiler.h`；LARP `descriptor/host.rs::drawstat`、`cardzones.rs`、`submitzones.rs` | 先完成 release 与 profile 两轮固定场景采样；CPU ETW/WPA 或等价采样（录制线程、提交线程、驱动、锁/等待、内存 fault），GPU timestamp/pass 分布及覆盖率。记录每个阶段 exclusive/inclusive 时间、真正关键路径、各队列 gap、p50/p95/p99、帧数与实际工作量。避免 profiler 本身改变批次或吞吐，最终用 Release A/B。 |
| P01 / P0 持久化 Descriptor Binding Plan | `descriptors/descriptor_tables.cpp::tryFastReuseLeaseByMutationGen`、`descriptor_materialization.cpp`、`scarlett_descriptor_bridge.h`；LARP `draw.rs::table_lists/stage_lists/stand`、`descriptor/stage.rs` | 已有 fast-reuse 失败原因计数（CBV、half view、epoch、pending raw、RO proof、range、lease 已退休等）；先用现有计数按同场景每千次绑定归一，配对 CPU self time，再定位 mutGenReuse=0。以 heap identity + table range + mutation + resource backing generation + plan 为键共享解析结果；只更新变化 slot，分离稳定 SRV/UAV 元数据与 transient CBV；保留当前原生连续表 ABI、fence-retained lease、raw/half view 与 UAV publication。将命中前的 Token 全表读和 hash 移出热路径（必须有完整裸写捕获证明）。验收统计 alloc/release/tableSync/matDecode、fast reuse 命中与成本、descriptor bytes、GPU 完整读写结果。关联 R04/R06。 |
| P02 / P0 UMA 增量 ResourceAccess | `core/uma/uma_buffer_refresh{,_tables,_state}.cpp`、`SubmissionUmaPlan`、`CmdListBindingCache`；LARP `watch.rs::ask_once/ask_ahead`、`bufobj.rs`、`host.rs` | 不新增第二个 SubmissionUmaPlan。基于已接入的 Descriptor/Pipeline Plan 只读资源访问摘要；当前工作区扩展仍需逐组验收，使用已加的 fallback 分桶验证慢路，再增量化摘要更新（resource identity、binding token、native/guest byte range、R/W、mapping/record generation），CommandList 仅登记新增/变化访问，提交前统一 merge、pin、dirty query/upload 与依赖。现有 per-list memo 仍需进入函数与多次 atomics；尽量在绑定入口跳过重复登记而非优化空跑函数。按区间/shard 代次失效，保留实际重映射、CPU 写、GPU producer、counter/shadow 与间接范围；不扩大未知范围的 skip。验收每帧 refresh/tableScans/actual upload、系统调用、锁和引用计数。关联 R01–R04/M06。 |
| P03 / P0 Submission/Retirement | `queue_exec_present.cpp`、`queue_async_sync.cpp`、`scarlett_command_submission.h`；LARP `list.rs::detach_parts`、`queue.rs::submit_cut`、`host.rs::execute_late/FlightTouch`（`0bc14e6`） | 扩展现有 QueueSubmissionPacket，统一拥有 immutable recording generation、native list、access summary、lease、等待/信号。避免队列准备时重复访问游戏 list、重复 vector 收集和全局锁；仅实际跨队列依赖时构建精细访问集合。立即释放 fence 完成且无需 replay 的 transient descriptor leases，与重型资源后台回收分开；对保留重播的列表维持合法寿命。仅在明确没有命令、barrier、query、同步或 deferred side effect 时跳过 empty native list（参考 `d964563`）。验收 Close/Reset/submit/CPU prepare/lock wait/retirement 和 held queue 时序。 |
| P04 / P0 Dispatch、Indirect 与 Barrier 批处理 | `core/d3d12_xs_cmdlist_binding.cpp`、`core/translated_gfx/translated_gfx_indirect.cpp`、`cmdlist_barriers_queries.cpp` | 按 PSO、root binding、resource epoch 与真实 hazard 分析当前 batch 拆分原因；分离参数变化与资源绑定变化；不要删除游戏要求的 Dispatch/Draw。优先复用已实现的 clamp batch、合并重复 barrier 及不必要的 list 切换，消除已完成且无其他依赖的 fence wait。注意现有 counters 中的 guest attempt、native chunk、clamp、UI workload 不同口径；按相同命令序列计数。 |
| P05 / P1 固定功能状态去重 | `core/d3d12_xs_cmdlist_graphics_state.cpp`；LARP `54bf91a` | 对 StencilRef、BlendFactor、Viewport、Scissor、DepthBounds 的相同状态跳过 native call；缓存 native List1 接口，明确 Reset/外部 SDK/内部 Pass clobber epoch。测量 native calls 减少、CPU time，回归状态恢复、边界输入及命令重播。与 P03 共用 native recording generation。 |
| P06 / P1 Copy/辅助队列重叠 | `uma_auxiliary_queue_wait.h`、`scarlett_sparse_buffer_pool.h`、`queue_exec_present.cpp`；LARP `0402057`、`73c684b` | 查证现有提交顺序是否已在上传后立即 Signal；仅对后续真正消费者队列等待最新依赖值。按连续物理区间合并 Copy 与 Tile maps，尽量让上传与 CPU 后续准备重叠；保留同队列 ordering、unmap 和真实跨队列读写。验收 Copy queue busy/gaps、Signal/Wait 次数、submit overlap、GPU 字节。关联 R07。 |
| P07 / P1 资源查找与热路径分配 | `scarlett_resource_registry.h`、UMA caches、descriptor pools、readback planner；LARP `9a11900`、`e81f3a0`、`fdb35be`、`3e6c00c` | 优先从 P00 排名前列的锁/查找/引用计数入手；缓存稳定范围身份、只读快速查询、TLS scratch 和区间 in-place merge；不照搬 Rust seqlock 到存在非原子 C++ data race 的实现。测量锁持有/竞争、heap alloc、AddRef/Release、PFN lookup 与 cache miss；ABA/remap 并发 oracle。 |
| P08 / P1 HWRT 与显存驻留 | `hwrt/scarlett_hwrt.cpp`、`srv_backing_uma_texture.cpp`、`scarlett_vram_budget.cpp`；LARP `cardmem.rs`、`residency.rs`、`mips.rs`、`ownedslab.rs`（`45ea36c`、`6308c71`） | 现有 AS slab/共享 scratch、kept texture 与四类预算先完成行为验证。按几何内容版本和更新标记区分真正 build/refit/reuse；避免重复 CPU decode 和 Remap，保留 TLAS 对 BLAS lease 引用及可见性。按实际工作集分层驻留，避免优先级导致 required resources 被回收。测量 GPU AS build/refit、decode、upload/detile/reclaim、physical vs logical bytes、budget 超额时间、P99。不可用降画质、关闭 RT 或空 TLAS 回退来冒充正确性或性能改善。 |

### 延后事项：Descriptor 索引 ABI

LARP `draw.rs::stage_lists` 与 `larp-shader/src/emit/shader.rs::SLOT_TABLES` 通过常驻 view slot + 32-bit 索引列表读取资源，属于较大的架构差异。完整迁移需要 PCSH/Victory lowering、Root Signature、cache fingerprint、raw/half view 等 ABI 同步，当前按用户要求延期。P01/P02 仅做现有 ABI 内优化，不把索引 ABI 迁移设为前置依赖。

## 4. 并行开发、模块边界和合入顺序

| 工作组 | 所有权 | 依赖 |
|---|---|---|
| A 正确性/诊断 | C01、C05，Runner/Present/FFX、故障采样 | 先锁定可复现基线，不修改 Shader；与 B 核对资源状态契约 |
| B 资源一致性 | C02–C04、C06，memory/proxy/registry/barriers/readback | 当前其他代理已在修改 Step 2c 后续 backing/UMA，先协调所有权；通过独立 GPU oracle 后合入 |
| C Descriptor | P01，descriptors/bridge | 与 D/E 先约定 access summary 与 invalidation；不并行修改同一个入口 |
| D UMA | P02，core/uma | 复用既有 SubmissionUmaPlan；与 C/B 约定身份/代次 |
| E Submission | P03/P04/P06，queue/recording | 等 B 契约，先制定 packet/lease 接口，与 C/D 共用 |
| F 局部热点 | P05/P07/P08 | 以 P00 确认热点，按文件划分；HWRT 生命周期与 B 协调 |
| G 验收 | P00、V01–V03、固定场景及测试门禁 | 主代理统一构建/部署；不和运行中游戏抢占 GPU/CPU |

建议顺序：保存 Step 2b 稳定基线并定位 Step 2c hang → C02–C06 逐项修复/验证 → P00 → C/D/E 共享接口设计 → P01/P02/P03 分阶段 A/B → P04–P08 按热点执行。P05 可在不与其他代理冲突时独立进行。每组单独 commit、可独立回退；不以测试重组替代正确性验证。遵守 AGENTS.md 中半物理核心构建限制、同版本预热和主代理统一部署规则。

## 5. 验收矩阵与数据产物

- 构建指纹：记录各仓库 SHA/dirty diff、DLL SHA-256、PCSH pack hash、PSO fingerprint、GPU/driver、分辨率、FSR/RT 配置及完整命令；不要仅比较文件名、产物大小或时间戳。
- 正确性：同场景 260–300 s 完整跑过转场和实际游戏段；零 device hung/removed、record/close fail、非预期 dispatch/drop、mandatory skip；准确 GPU readback、canaries、queue/fence、remap、partial write、explicit zero 和生命周期 oracle。黑屏、曝光、画面合成使用同镜头同分辨率原始资源、P0/P1/P2 比较，不把窗口采集失败当作场景黑屏。
- CPU/GPU 性能及内存：只用确定性 Demo；Release 与 Performance 分开，在相同 DLL/pack 来源、driver、输入、分辨率、工作量、FSR Off 和 PSO 条件下，做单变量至少 3 次 A/B；报告帧时中位数、P95/P99、CPU/GPU 分段、等待、进程内存与 DXGI local/non-local 的采样窗口，并说明快照还是高水位。CPU 与 GPU 累计不相加，游戏日志不替代 Demo 对照。
- 使用 Runner `-Profile Performance`（会设置 `PC_COMPAT_D3D12_PHASE_PROFILE=1`），GPU pass 采样使用 `PC_COMPAT_D3D12_GPU_PASS_PROFILE=1`。故障专项启用 `PC_COMPAT_D3D12_DRED=1` 和 `PC_COMPAT_D3D12_SYNC_DIAG=1`，保留诊断产物；诊断跑与 release benchmark 分开。先复核实际开关是否传入进程。
- 统一门禁沿用 `d3d12_xs/build.ps1 -Gate strict -RequireGpu -RequireXmem -RequireSdk` 的现有入口（主代理协调 SDK 路径、硬件及其他模块测试）。保存可复核 `CASE_RESULT`/`SUMMARY`、SDK ABI 与构建日志；重复运行的产物不得覆盖上一轮故障证据。
- 第一阶段目标（规划而非已测收益）：复现并消除 hang/黑屏，维持零录制失败；随后同工作量下降低 UMA refresh、动态 descriptor alloc 和 table scan，逐个验证是否带来帧时间收益；不承诺特定 FPS，不以减少调用计数、显存占用或代码行数单独判定完成。

## 6. 参考源码导航

本地项目根 `参考/larp/crates/larp-gpu/src/`：`poolheap.rs`、`barriers.rs`、`fsr.rs`、`draw.rs`、`descriptor/host.rs`、`descriptor/stage.rs`、`list.rs`、`queue.rs`、`host.rs`、`watch.rs`、`bufobj.rs`、`copyback/readbacks.rs`、`regions.rs`、`slotfree.rs`、`cardmem.rs`、`sparse.rs`。参考 commit：`365b248`、`0cf2a35`、`6e1c82a`、`590f3e7`、`d964563`、`54bf91a`、`0402057`、`0bc14e6`、`73c684b`、`9a11900`、`e81f3a0`、`fdb35be`、`3e6c00c`、`45ea36c`、`6308c71`。

本地 `参考/foxhound/crates/victory-gpu/src/`：`draw.rs`、`ambient.rs`、`host.rs`、`host/card_steps.rs`、`descriptor/host.rs`、`residency.rs`；`docs/bug-journal.md`、`docs/fork-ray-tracing.md`。参考 commit：`62c5d6c`、`de5ac0d`、`8e6b4c2`。仅参考宿主行为和正确性证据，不引入替代光照效果。

本计划完成状态由后续独立回归和实机证据更新；原冗余清理待办仍在 [REDUNDANCY_AUDIT_20261208.md](REDUNDANCY_AUDIT_20261208.md) 维护。
