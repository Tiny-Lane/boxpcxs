# 开发审查与修复进度

只记录已有失败用例、源码直接证明的错误或重复实现。没有复现、没有充分证据的疑点不进入本表；保守同步策略不等同于已确认性能缺陷。功能覆盖参见 [STATUS_MATRIX.md](../STATUS_MATRIX.md) 和各模块文档。

基线：2026-12-02，BoxPCXS `8fef62e` 加本轮测试/文档收尾（Descriptor 路径既有未提交更改仍独立保留、不计入本轮已验收修复）；GDK 261000 Gen9，VIctory-NVIDIA `5fabb46`、Foxhound `297f58a`、Victory-fork `597e8fa`。以下路径相对于 `d3d12_xs/`。修复后记录 commit、实际回归结果；只有验收通过才关闭。测试不需要游戏数据。

## 已确认问题

| ID | 优先级 | 状态 | 内容 |
| --- | --- | --- | --- |
| UMA-01 | P0 | 已修复并回归通过 | 上层 UMA Memo 忽略已采样的内存脏页事件，`645203c` |
| AMB-01 | P1 | 已修复并回归通过 | Ambient 解析 mip/slice UAV 与深度 SRV 时返回整个资源尺寸，`eecc5fb` |
| UMA-03 | P1 | 已修复并回归通过 | 普通 Table 与 Bindless 的区间累积、排序合并重复，`0fa9eaa` |
| DESC-02 | P1 | 已修复并回归通过 | Graphics 扫描结果丢弃后重复读取 Token，`1046084` |
| DESC-03 | P2 | 已修复并回归通过 | Compute Table 解析结果提交重复，`a70ce35` |
| AMB-02 | P2 | 已修复并回归通过 | Ambient 永远为零的无效遥测及 `indirectSeen` 屏蔽，`8fef62e` |
| ARENA-02 | — | 已修复并回归通过 | Active page unmap，`86ff7ff` |
| DEMO-UMA-01 | P0 | `d6f5b37` 已修，较新构建 DLL 端到端回归通过 | UMA texture 写入/采样/读回全零 |
| DEMO-UMA-02 | P0 | `d6f5b37` 已修，较新构建 DLL 端到端回归通过 | 动态 CPU 修改后 GPU 仍读创建前 UMA Buffer 数据 |
| DEMO-PERF-01 | P1 | `4ceb4df` 后显著改善，普通 SRV memo 生效；真实 UMA 成本待分析 | 无 UMA Buffer 刷新工作的 descriptor table 扫描开销 |
| DEMO-DEVICE-01 | P1 | `bfe553b` 修复，13:07 部署 DLL 回归通过 | GDKX 默认设备尺寸被拒绝 |
| DEMO-LIST-01 | P0 | 已修复并回归通过 | 零 flags 的 Xbox CommandList 经 Scarlett 包装后可 Reset 和提交 |
| DEMO-CLEAR-01 | P1 | `11be663` 修复，13:07 部署 DLL 回归通过 | Committed RTV 清除使 Close 失败 |
| UAV-01 | P1 | `292ce6e` 修复并回归通过 | Compute Dispatch 绕过 `EnqueueNativeBarrier` 导致双份 UAV 屏障 |
| LAZY-BINDLESS-01 | P0 | 已修复并 150s 原游戏实测通过 | `d6f5b37` 清除 Lazy 签名引发后台 bindless 扫描提前全量物化与加载停滞 |
| INDIRECT-CONST-01 | P1 | 已修复，单测与 8 项 Demo 压测通过 | `PrepareIndirectCommandSignature` 一刀切拒绝合法的 `CONSTANT + DISPATCH` 签名导致 32 次 Indirect Dispatch 静默跳过 |

### UMA-01 — 内存脏页失效

原问题：`core/d3d12_xs_cmdlist_binding.cpp::maybeRefreshTableUma` 在上层 Memo 命中后直接返回；`core/binding/cmdlist_compute_opt_state.cpp::AlreadyRefreshedUma[BySrvDigest]` 只比较描述符身份、摘要和 Mirror/Registry Epoch，绕过底层 Write Watch / RO Guard 一致性检查。

修复（`645203c`）：删除职责重叠的上层 `OptComputeListState::umaMemo` 及其死哈希字段；`maybeRefreshTableUma` 与 `RefreshComputeTableUmaBuffersSmart` 直接委托底层 `RefreshTranslatedTableUmaBuffers`；在 `TryDispatchBindSameFast` 中排除 Root Descriptor 与 `kFeatSlotStrides`，并对保留表执行与主路径一致的 UMA 刷新；底层 `ListRefreshMemo` 不再在同 list 下缓存非 `eventProtected` 区间并强制校验 `xmemMapGen`，`TableMemoStorage` 写入前补充 RO Guard 序号校验消除 TOCTOU。

验收结果：已纳入常规回归 `test_binding_uma_coherency.cpp`（真实 `MEM_WRITE_WATCH` + 生产 `ScarlettWriteWatchJournal` + 真实 D3D12 Compute Dispatch + GPU Readback）。首次上传、未修改零重传、同 CommandList WriteWatch 脏页事件、>512 大表 `RefreshComputeTableUmaBuffersSmart` 及 `TryDispatchBindSameFast` 全部读回精确字节（`0x11223344` / `0x55667788` / `0x99AABBCC` / `0xCAFEBABE`）。关闭此项。

### AMB-01 — Ambient mip 视图尺寸错误

原问题：`core/binding/cmdlist_compute_opt_state.cpp::TryResolveAmbientTableView` 输出 `res->GetDesc()`，忽略 UAV `MipSlice`、3D `FirstWSlice`/`WSize` 与深度 SRV `MostDetailedMip`/`MipLevels`，且未拒绝与 `RWTexture2D` 不匹配的 `TEXTURE2DARRAY` 维度；同时重复读取预扫描 Token 与堆描述符容量。

修复（`eecc5fb`）：在 `TryResolveAmbientTableView` 中使用 `ResolveComputeUavTokenResource` 与共享子资源尺寸解析逻辑计算实际绑定视图尺寸和维度（支持 2D/3D UAV、2D 深度 SRV 及 default desc，拒绝 `TEXTURE2DARRAY`、非 0 `PlaneSlice`、MSAA 及越界 mip/slice）；通过 `AmbientBoundTable` 复用 Compute Table 预扫描 Token，并复用 `state.viewHeapNumDescriptors` 及补齐 3D `DepthOrArraySize` 边界校验。

验收结果：已纳入常规回归 `test_binding_uma_coherency.cpp`，使用真实 D3D12 资源验证 2D UAV（mip 0=`64x32`、mip 1=`32x16`、mip 2=`16x8`、default desc）、2DArray UAV 拒绝负对照、3D UAV（`64x32x16`、`32x16x4`、`16x8x3`）及 2D 深度 SRV（mip 0=`64x32`/3 mips、mip 1=`32x16`/1 mip 及预扫描 Token 复用）全部通过。关闭此项。

### UMA-03 / DESC-02 / DESC-03 — 重复实现

- UMA-03（`0fa9eaa`）：在 `core/uma/uma_buffer_refresh_internal.h` / `uma_buffer_refresh_tables.cpp` 提取共享的 `AccumulateCoalescedBufferSpan` 与 `CoalesceBufferSpansInPlace`，替换普通 Table 与 Bindless 两条路径中重复的区间累积、覆盖判断、排序和连续归并逻辑，保留各自刷新上下文与缓存策略。已在 `test_binding_uma_coherency.cpp` 验证相邻、重叠、包含、首尾桥接全覆盖、不相交、多资源交错、无槽位溢出及空区间处理。关闭此项。
- DESC-02（`1046084`）：扩展 `OptComputeTableScan`（新增 `viewsCollected` 及无堆分配的 `lastSrvOrLazySrvSlot`/`lastAnySrvSlot`/`lastUavSlot`），提取 Compute/Graphics 共用的 `ComputeTableUmaBufferRefreshCount`；将 `HashCpuMirrorTableTokens` 演进为 `ScanGraphicsCpuMirrorTableTokens`，携带完整扫描元数据与栈上 256 槽 `preScannedTokens` 共享给 `SyncTranslatedTableUmaTextures`、`RefreshTranslatedTableUmaBuffers` 与 `ScanTableAliasAccess`（同时覆盖 ListCache 命中、SharedCache 命中、新解析及 `ResolveRootIndexedTable`）；新解析路径严格要求 `!hasLazyToken && !hasNonTokenNonZero` 才复用物化前快照，防止覆盖 Lazy 升级后的 packed HDR twin / UAV shadow；`ScanTableAliasAccess` 精确区分全覆盖、空尾裁剪、非空截断与越界回退。已在 `test_binding_uma_coherency.cpp` 用真实 D3D12 描述符表验证零堆分配扫描、UMA 窗口裁剪、内存清零证明预扫描复用及部分/越界扫描一致性。尚无实机游戏性能收益数字。关闭此项。
- DESC-03（`a70ce35`）：在 `core/d3d12_xs_cmdlist_binding.cpp` 提取 `commitResolvedTable` 统一 Dispatch 内缓存命中、CommandList Cache 命中与新 Table Resolution 三条路径的 `outHeapIndex`、`outIsSampler`、`ambientTables`（含新解析路径 `!hasLazyToken` 守卫）与 `dispatchTables` 提交逻辑，保留各分支特有的 lease 保留、缓存校验与资源准备逻辑。完整常规回归通过。关闭此项。

### AMB-02 — 无效遥测

修复（`8fef62e`）：删除 `translated/translated_ambient_pass.h` 中永远为零的 `noHistorySkip`、`leftOutRtResolvePso`、`leftOutActivateRaysPso`、`leftOutDispatches` 及其在 `core/cmdlist_telemetry.cpp` 中的日志输出；将 `NoteDispatchSeen(execIn.isIndirect)` 移至 `ambientRole != None && ShouldRunForBvhState(bvhEnabled)` 匹配点，使其不再被 `!execIn.isIndirect` 屏蔽。完整编译与常规回归通过。关闭此项。

### ARENA-02 — Active page unmap 回归失败

当前工作区新增的 `test_page_directory_refresh.cpp`（1701–1785）使用真实 XMem mapping：先提交并等待 Active page 的初始 GPU upload，再解除映射，调用 `PrepareSubmissionUpload`。常规套件与单独重跑均在第 1762 行失败：

```text
FAIL line 1762: SUCCEEDED(activeUnmapHr) && !unmapUpload.list
```

历史两次退出码均为 1。`86ff7ff` 修复后，2026-12-02 常规 suite 实际通过该用例（`PASS: real XMem unmap of Active page preserves GPU snapshot while never-uploaded page fails closed`），包括快照读回、never-uploaded 和 remap 断言。关闭此项，不再列为待修复任务。

## Xbox Voxel Demo 独立端到端回归

2026-12-02，独立 GDKX 261000 Scarlett/Windows 双端测试台 [Xbox Voxel Demo](https://github.com/Tiny-Lane/xbox-voxel-demo)（`18d378b`，本地 `../xbox-voxel-demo/`）。两端使用同源 VS/PS/CS，PCSH 转译及 DXIL 验证 3/3，实际运行、Compute/Gfx PSO 回放预热、最终 GPU 读回。XGameRuntime/XUser 本地登录、XMem allocation/query/free、XG layout、V1 title hook 回调均成功。

**二进制基线**：10:43 部署的 `bin/d3d12_xs.dll` SHA256 `db0a656deffa0bb3dcc0c6c24a1b8fbb621264615f47abd33804c26acf7693e9`，不等同于最新 HEAD。源代码截至 `0fa9eaa` 已有 UMA-01、AMB-01、UMA-03 修复；本轮未重编译主仓库，故不据此关闭新问题或认定它们仍存在于 HEAD。

### DEMO-UMA-01 — UMA texture 结果全零

场景使用同源 Compute 写 64×64 R32_UINT 纹理的 mip 1（32×32），Graphics 采样该纹理，最后 copy/readback 逐元素检查。Xbox 用 XG layout 尺寸分配 XMem，再通过 CreatePlacedResourceX 按 GPU VA 绑定纹理。每组 60 帧，冷/热各执行一次。

| 对照 | 错误 texel / 1024 | PC 对 Xbox 最终画面不同像素 |
| --- | ---: | ---: |
| 普通纹理 + 普通 buffer | 0 | 2 |
| 普通纹理 + UMA buffer | 0 | 2 |
| UMA LINEAR texture + UMA buffer | 1019 | 141265 |
| UMA 64KB_S texture + UMA buffer | 1019 | 141265 |
| UMA 64KB_S + 首次显式 COMMON→UAV transition | 1019 | 141265 |

失败组全部 1024 个值为 0，只有 5 个期望值恰好为零；冷/热结果完全相同。故障涉及 UMA texture 的写入/采样/读回路径，而非仅 swizzle。未隔离具体丢失环节，不断言 detile、shader 翻译或同步中的某个函数就是根因。优先检查 `core/d3d12_xs_device_resources.cpp::CreateUmaResource`、UAV 视图绑定及 shadow、纹理 GPU 写入追踪和 UMA refresh/copy 状态；用逐阶段 GPU readback 验证，不能直接绕过同步或硬编码结果。

复现：`pwsh -NoProfile -File benchmark.ps1 -Mode uma-tiled`；对照 `-Mode standard`、`-Mode uma-buffer`、`-Mode uma-linear`；显式 transition 加 `-UmaInitialCommon`。验收所有模式 texel errors=0，画面差异回到可解释的原生对照范围。

### DEMO-DEVICE-01 — SDK 默认尺寸拒绝

GDKX `d3d12_xs.h` 中 `D3D12XBOX_DEFAULT_SIZE_BYTES = UINT(-1)` 是三个设备队列/scratch 字段的合法默认值。实际返回 `0x80070057`；合法显式 4/16/16 MiB 创建成功。源码 `core/d3d12_xs_exports.cpp::ValidateAndNormalizeCreateParams` 的范围/对齐判断未先将 sentinel 正规化。验收官方默认尺寸直接创建设备成功，保留明确的非法值拒绝测试。

复现：`benchmark.ps1 -Mode standard -ApiProbe default-device`。

### DEMO-LIST-01 — 普通 Xbox CommandList Reset 崩溃

GDKX 261000 的标准 `CreateCommandList` 通过设备 vtable 的 `0x248` 槽调用 `CreateCommandListX`，描述符的 flags 和 barrier batch size 均为 0。旧实现创建时解包 allocator，却把原生 desktop list 返回给调用方。首次 `Reset` 因此直接把包装 allocator 传入 D3D12Core，回归用例在修复前复现退出码 `0xC0000005`。

两个创建入口现在共用 Scarlett 包装。标准列表保留 Xbox vtable 并走原生录制，`Reset` 在进入 desktop API 前解包 allocator 和初始 PSO。Bundle 通过 Direct 列表的 `ExecuteBundle` 提交。现有扩展 flags 路径继续使用其原有录制实现。

`test.cpp::TestScarlettStandardCommandLists` 通过默认构建执行。在 WARP Debug Layer 下覆盖 Direct、Compute、Copy、Bundle 和现有 flags=6 的 Direct/Compute 路径，验证无 PSO 和真实初始 PSO 的 `Reset`、队列 fence、精确回读以及零错误或损坏消息。另使用 GDKX 261000 头文件编译独立探针，两种 SDK inline 创建方式均完成 `Close -> Reset -> Copy -> Close -> ExecuteCommandLists` 及回读。

### DEMO-CLEAR-01 — Committed RTV Clear 失败

普通 committed RTV/DSV 创建成功，首帧 Close 返回 `0x887A0004`，日志首个失败 `clear RTV@0x1A0`；改为 placed RT/DS 后正常。源码 `core/d3d12_xs_internal.h::RecordStartupClear` → `WithClearViewRestoreCommon`；`core/d3d12_xs_device.cpp` committed 与 placed attachment 标记行为不同。具体 tag rejection 尚未通过 stage 日志独立确认，不直接定性为唯一根因。验收标准 committed RT/DS 可 Clear/Draw/Copy 且回读正确。

复现：`benchmark.ps1 -Mode standard -ApiProbe committed-rt`。

详细数据与结果目录见独立工程 `RESULTS.md`。以上四项须对最新构建 DLL 重跑，未修复前保留可切换复现模式。

## 2026-12-02 Xbox Voxel Demo 扩展验证

独立工程增加 4051 节点软件 BVH、反射、真实 SDK BCPack → Xbox DirectStorage → BC1 GPU 材质，以及跨页分配、物理页别名和每帧更新 UMA Buffer。双端编译、三阶段 shader 转译/DXIL 验证、Compute/Graphics PSO 预热成功。测试使用旧部署 DLL 和之后复制到独立 run 目录的 build_ninja DLL（SHA256 `70ccaf5f0abb828303009fcf1c8fa75f32e23c642975ed9b51a6602dad8545b6`）。较新 DLL 并非可证明与 HEAD `8d6f581` 完全一致的干净构建，其他 agent descriptor 更改仍在进行。没有替换主仓库部署 DLL。

### DEMO-UMA-02 — CPU 动态修改未传播至 GPU backing

同一 2026 块场景，每帧在 CPU 修改前 64 个 block 的材质，GPU Compute 将 1024 个材质值写入普通 UAV buffer，最后 GPU readback 独立比较。标准 upload buffer 与 GPU VA 绑定的 XMem/CreatePlacedResourceX buffer 使用完全相同的 shader 和 CPU 数据。每帧等待 fence，排除本 demo 的 CPU/GPU 并发写竞态。

| 1000帧、32次 Dispatch/帧 | 材质错误 / 1024 | 纹理错误 / 1024 | 与 PC 不同像素 |
| --- | ---: | ---: | ---: |
| PC / Xbox standard | 0 | 0 | 14700（两端比较） |
| Xbox uma-buffer | 57 | 0 | 39860 |
| Xbox uma-tiled | 57 | 1020 | 173396 |

失败时前64个材质值 **64/64 等于资源创建前初始值**，而仅14个碰巧等于上一帧期望。旧 DLL 的60/600帧测试同样为55个错误、64/64匹配原值。CPU 物理页别名写读正确。GPU backing 的动态内容同步失败是已确认行为，但尚未隔离具体原因；不要重复开启已修复的 UMA-01 上层缓存问题。重点复查 `core/d3d12_xs_device_resources.cpp::CreateUmaResource` 的 buffer 创建/注册路径、`core/uma/uma_buffer_refresh_tables.cpp::RefreshTranslatedTableUmaBuffersImpl` 和 descriptor 原生直接可见分支是否仍能发现该 title VA 的 CPU dirty 写入。不要以跳过刷新换性能。

复现：`pwsh -File benchmark.ps1 -Mode uma-buffer -Frames 1000 -Dispatches 32 -D3D12Dll ../boxpcxs/d3d12_xs/build_ninja/d3d12_xs.dll`。运行目录 `20261202-114655-549`；standard 对照 `20261202-114644-710`。验收动态 GPU readback errors=0，静态和普通资源对照不退化。

**DEMO-UMA-01 复验**：`20261202-114706-607`，较新 DLL tiled texture 1024 个读回值仍全部为 0（4 个期望为零）；standard texture 正确。旧 DLL linear texture 仍同样全零。新 DLL 的 linear 与 COMMON→UAV 变体本轮未重跑；保持原先根因未隔离状态。

### DEMO-PERF-01 — 无 UMA Buffer 工作的重复刷新扫描开销

Standard 2200帧、每帧32次 Dispatch；Windows / Xbox warm 中位帧耗时1.357/2.460ms，录制均值0.071/0.467ms，Compute 阶段0.028/0.381ms，Graphics 阶段0.013/0.044ms。首帧录制0.949/172.677ms，预热仍有首次录制开销。提交等待1.294/2.004ms，不能等同纯 GPU 耗时。

`results/20261202-114812-113/xbox-warm/telemetry.txt` 在2048次 Close 时实际抓到累计数据：

| 指标 | 值 |
| --- | ---: |
| Compute dispatches / compute CPU | 65504 / 739.16 ms |
| tblUma | 485.54 ms（65.7%） |
| nativeRec | 37.27 ms |
| udResolve | 15.26 ms |
| uavShadow | 4.65 ms |
| table scans / buffer SRVs | 133055 / 0 |
| UMA refresh calls / upload | 0 / 0 |
| raw materialization decode / dynamic pool alloc | 0 / 0 |
| alias twin copies / skipped compute | 0 / 0 |

表刷新与直接表解析计数均133055，而最终没有需要刷新的 UMA buffer。源码证据 `core/d3d12_xs_cmdlist_binding.cpp::maybeRefreshTableUma` → `core/uma/uma_buffer_refresh_tables.cpp::RefreshTranslatedTableUmaBuffersImpl`：进入时仅检查全局条件，随后扫描/复制 token、计算 digest 等，即使最终没有 UMA 范围仍付出成本。实际空扫描开销成立，尚不能认定全部485.54ms均可删除。优先在 descriptor/resource provenance 与 mirror/registry epoch、lifetime、映射变化可证明无 UMA 资源时复用空结果/早返回；对未知 token、lazy、变化的资源保留完整检查。**必须区分 descriptor 元数据缓存与 CPU dirty 内容缓存**，不得恢复 UMA-01 已删除的错误上层 memo。先修 DEMO-UMA-02，确保 GPU 数据正确后进行 A/B；同 workload 验收 table scans 与 tblUma CPU 耗时下降且动态 UMA readback 通过。

### 已通过与尚未归因的验证（不列为缺陷）

- BVH：4051 个实际软件 BVH 节点；1024 垂直射线 + 1024 反射射线均与 CPU brute-force 参考一致。Standard 60帧差3906/518400像素，关闭反射仍差3906个；原因未确定，不归咎于反射。冷/热输出完全一致。GDKX RayQuery 编译遇 AllocateRayQuery 错误（含 -noprecompile），按用户要求暂停硬件 DXR，不列为 BoxPCXS 问题。
- BCPack：SDK 生成六种真实数据 BC1/3/4/5/6H/7，经 Xbox DirectStorage 解码（cache=0、neutral=0、decode=1）与 SDK reference 字节完全一致；总未压缩数据327680 B，BC1 实际上传采样，其余仅解码验证。
- 内存：4个请求4097/65535/65537/2097153 B，PC VirtualAlloc 与 XMem 区域均8192/65536/69632/2101248 B，D3D allocation info 均65536/65536/131072/2162688 B。XMem GameUsed 增量等于区域，释放恢复；2个物理页跨两个 CPU VA 映射计账131072 B，跨页修改读回零错误。虚拟区间、计账和 allocation info 不等于实际常驻显存/内存，不据此断言无 backing 冗余，也不将4K rounding直接判为 Xbox 页语义错误。
- 2200帧长运行才捕获周期遥测，1024次 Close 的触发门槛解释之前短测试没有输出。所有具体运行目录、二进制 hash、对比数据见 Demo `RESULTS.md`。

## Demo Hook/记录设施复验（2026-12-02）

Xbox Voxel Demo 同仓库增加公共 title hook ABI 的 CPU ISA、XMem、FFX、streaming globals、display memory callbacks，以及真实 audit ring、目标进程内存、周期 telemetry、逐帧记录、阶段 GPU 截图。正常和失败用例均能自动生成报告。CPU ISA 只记录实际需求，无 title 专用 patch；FFX 实际查询 960×540，Off，不宣称 FSR dispatch；`20261202-120131-788` 官方 CreateCommittedResourceX/ALLOW_DISPLAY 触发实际 reserveDisplayMemory，2,490,368 B，冷/热均通过。普通 CreateCommittedResource ALLOW_DISPLAY 失败未作为新缺陷（已改为 SDK X API）。

- `20261202-120136-710` 较新构建 DLL，真实双 VA 64 MiB streaming reservation、2个映射物理页，GPU alias VA 绑定 buffer，table publish 成功，但 host streaming query 计数0；动态 readback 55/1024 错误且前64全初始值，关联 DEMO-UMA-02，不认定 streaming globals 未消费本身为缺陷。
- `20261202-120348-014` 较新 DLL，2200帧/32 dispatch，实际 title child PID 与 runtime telemetry 一致，采样 peak private bytes PC 110563328 / Xbox cold 362983424 / warm 318160896；仅为采样进程计数、不是实际冗余内存。热 run compute722.29ms、tblUma472.13ms、tbl.scans133055、bufSrvs0、refresh0，DEMO-PERF-01 再复现。截图帧排除计时，审计和采样开启，不能直接与不同监测配置混算。
- 全部记录与复现参数见 Demo RESULTS.md；硬件DXR继续暂停。未修改兼容层生产代码。

## 2026-12-02 12:24 构建回归验收

源码提交 `d6f5b37` 修复普通 shader-visible heap 的 synthetic CPU/GPU mirror 覆盖、lazy SRV/UAV 的 synced signature 提前标记，并补充回归。工作区仍有独立 descriptor 修改，以下结论绑定实际构建二进制而非干净 HEAD：`build_ninja/d3d12_xs.dll` SHA256 `81c8710e986439c1500c167971b7bbcb079480dcdab106d4e2f424c5c1dd0332`，12:24。独立目录加载，未部署至 bin。

Demo 最终校验增加显式 stdout flush；benchmark 拒绝缺少最终 BVH_CHECK、PATTERN_CHECK、RESULT 和截图的零退出。原 12:23 部分 UMA 运行仅输出首帧日志，不作为充分验收证据。12:24 严格复测四种模式（60帧、4 dispatch/帧）全部通过。12:25 后以下长负载及变体冷/热全部通过，真实 GPU readback ray/reflection/dynamic/pattern errors 均为0，Compute/Gfx prewarm 成功：

| 模式 | 帧数 / dispatch | 结果目录 |
| --- | --- | --- |
| uma-buffer | 1000 / 32 | 20261202-122532-857 |
| uma-linear | 1000 / 32 | 20261202-122544-235 |
| uma-tiled | 1000 / 32 | 20261202-122555-877 |
| uma-buffer + StreamingHook | 60 / 4 | 20261202-122607-451 |
| uma-tiled + UmaInitialCommon | 60 / 4 | 20261202-122613-085 |

三种长负载 UMA 最终图像 hash 均为 `0c211e9c6c78eb76`，冷/热一致；短场景恢复至 standard Xbox 图像 hash `4b24bb11530c879e`。PC 与 Xbox 原有小量图像差异仍存在，不认定全像素一致。DEMO-UMA-01/02 在此构建和覆盖场景验收通过；旧部署 DLL 未改变。

DEMO-PERF-01 同配置近似 A/B：standard 2200帧/32 dispatch，最新结果 `20261202-122744-345`；遥测均为2048次 Close、65504次 Dispatch 的周期快照：

| 指标 | 12:03 旧构建 | 12:27 新构建 |
| --- | ---: | ---: |
| Compute CPU ms | 722.29 | 328.24 |
| tblUma ms | 472.13 | 24.80 |
| table scans | 133055 | 67551 |
| bufSrvs | 0 | 135102 |
| refresh calls | 0 | 0 |
| warm record avg ms | 0.462 | 0.263 |
| warm median frame ms | 2.471 | 2.189 |

tblUma 下降94.7%，compute CPU下降54.6%；旧运行含3个中间截图，新运行无中间截图，计时均排除截图帧，非严格多次配对基准。新构建 SRV 识别计数变化与 mirror 路径改变一致；实际 upload仍为0。剩余扫描不自动等同冗余，不为消除计数恢复错误 memo。继续在同配置多次 A/B 和动态 UMA 正确性约束下审查，不单独宣称 d6f5b37 是全部性能改善的唯一原因。

独立框架迁移设计见 [TEST_FRAMEWORK_GUIDE.md](TEST_FRAMEWORK_GUIDE.md)。本轮仅维护文档及 Demo 校验，不修改兼容层生产代码。

## 2026-12-02 13:17 迁移后验收与剩余工作

BoxPCXS HEAD `1457ecb`；13:07 bin 与 build_ninja D3D12 DLL SHA256 均 `193280b533a102c95f82cb872b109300e8d66e3208e4a770edd3483ea5610d6c`。仍存在其他未提交 descriptor 修改，不认定干净源码构建。新框架自测 5/5 通过。独立复跑 Diagnostic 三个 API probe 与 Debug Present 场景：

| 场景 | 结果目录 | 结果 |
| --- | --- | --- |
| default-device / 60帧 | 20261202-131754-736 | 默认设备 HRESULT=0；冷/热全部通过 |
| standard-list / 60帧 | 20261202-131800-259 | Reset/执行/读回通过 |
| committed-rt / 60帧 | 20261202-131805-615 | Clear/Draw/Copy/读回通过 |
| uma-tex-tiled + Present / Debug / 20帧 | 20261202-131810-984 | 冷热各20次 PresentX，UMA color RT=1，校验零错误 |

PC/Compute prewarm/Gfx prewarm/冷/热全部退出0；真实 BVH/反射/动态 Buffer/纹理校验零错误。原 API 缺陷 DEMO-DEVICE-01、DEMO-LIST-01、DEMO-CLEAR-01 验收通过。既有同哈希长跑 standard（20261202-130858-491）、uma-tiled（20261202-130931-082）2200帧/32 dispatch 也通过；纯 UMA Present 600帧、UMA buffer 1000帧、流式别名60帧已有成功记录，后面三组若需严格发布验收应再核对二进制 hash。

### 性能剩余调查

同哈希 Performance 长跑记录（2048 Close、65504 Dispatch）：standard compute284.05ms、tblUma7.41ms、table scans67551、memo67549、bufSrvs4、实际 refresh0；uma-tiled compute400.51ms、tblUma116.58ms、scans67551、refresh calls67551、defSync2047(8.02MB)、wwDirty2046。普通 SRV 的空刷新成本已显著下降，但真实动态数据仍需同步；不能把全部116.58ms认作冗余。相较早期472.13ms快照的配置不同，非严格同配置 A/B。

原游戏历史实测目录 `verify_post_refactor_verify/`，13:14结束，150秒超时，scene3d_presented=0、presents3d=0，故不能用其 UI FPS 或零跳过计数证明此前3D性能及光照问题修复。该次运行的实际热点：execLists6801.90ms，其中mirrorSync3857.60ms；后台 retire comRelease3788.65ms（异步，不能与提交时长直接相加）；93707动态表分配、93687释放、peakUsed63、pool pressure drain0，raw matDecode105972、matVisit20368、matHistoryHit202596。该场景未出现描述符池压力，但 churn 仍高；仅列性能调查目标，未证明可删除的重复工作。待实际进入相同3D场景，再做 descriptor pool/Raw materialization、镜像提交与 retire 成本对比。未重新启动原游戏，未证明是否有新的3D启动阻塞。

### 测试框架剩余缺陷（不属于兼容层）

- TEST-VAL-01 (P1)：`validators/validate_run.py::validate_structured_result` 在 expected_frames=60、require_present=True 时，输入合法零错误 checks、present=True、presents=1 仍返回 (True, [])；同函数不接收 expected scenario，无法校验错误场景。stdout fallback 也只要求任意正数 present。修复应要求实际目标声明的精确或最低呈现次数、场景/资源模式与请求一致；保留预期只呈现一次的场景显式配置。增加负向回归。
- TEST-BASE-01 (P1)：`compare_with_baseline` 仅比较 mode/frames/dispatches/profile/present/console（且要求双方都有字段）。传入同 mode、不同 api_probe 与 trace 的两个 scenario，实际返回 comparable=True。应使用有效配置比较（api probe、反射、streaming、display、初始状态、trace/debug/audit、capture、硬件/驱动和 workload 等），缺失关键字段标不可比/未知；允许对比不同兼容层 hash 而不将其视为配置错误。
- 历史检查快照（后续已完成迁移）：当时独立测试框架原型（原名 boxpcxs-test，现已定型为 boxpcxs-runner）尚未完成 passive/mapped 目标迁移与硬编码清理；现已完成解耦拆分，见 boxpcxs-runner/docs/ARCHITECTURE.md。

本轮检查不修改生产代码、不覆盖 DLL、不提交其他 Agent 的迁移修改。

## 2026-12-02 14:02 Demo 描述符与跨队列扩展

Demo 清理为游戏、公开 Title Hook、构建/资产、manifest 与 V1 性能结果接口。移除本地 benchmark wrapper、重复 runner/compare、私有 audit ring CSV 解析、未使用的 DXR 编译探针；原 RESULTS.md 完整迁移至 boxpcxs-test/docs/VOXEL_DEMO_HISTORY.md。历史 benchmark.ps1 复现命令改用 `pwsh -File ../boxpcxs-test/run.ps1 -Manifest ./test-manifest.json <原参数>`。原始审计环的独立采集尚待框架补齐，不能把 CSV 缺失当作零事件。

实际被测 d3d12_xs.dll SHA256 `c7670b0ecc78c55a195dadb575a24f355712aee1096f7e957ca03cdee1fc261f`。使用 Performance profile，120帧/32 dispatch，PC/冷/两种预热/热全部退出0；五种场景的最终画面在各自平台完全一致（PC `5b934516baa4ae33`、Xbox `8792897dda8cc3e6`），实际 ray/reflection/dynamic/pattern/descriptor errors 全0。

| 模式 | 结果目录 | PC median ms | Xbox warm median ms | warm record ms |
| --- | --- | ---: | ---: | ---: |
| standard | 20261202-135859-549 | 1.479 | 2.545 | 0.279 |
| descriptor-churn | 20261202-135906-076 | 1.451 | 2.962 | 0.642 |
| uma-descriptor-churn | 20261202-135912-225 | 1.554 | 3.187 | 0.894 |
| async-compute | 20261202-135919-131 | 1.485 | 15.704 | 0.360 |
| uma-async-compute | 20261202-135928-549 | 1.544 | 15.621 | 0.492 |

描述符模式实际每帧32次独立 CS SRV 表绑定、64次分块 draw、CPU staging→shader-visible 每帧480槽复制，493槽堆；最后一帧32个独立 tag GPU readback 比较。初轮分块 draw 的实例偏移在 PC/Xbox 均有错误，修正 Demo shader 显式 chunk base 后与 standard 同图；初轮结果不用于兼容层结论。

清理后的长跑 `20261202-140221-839`：UMA descriptor churn 1100帧/32 dispatch，528000槽复制、70400 draw、全部 GPU 检查零错误；PC/warm median 1.302/2.854ms。1024 Close telemetry: compute32736次/301.97ms、tblUma68.13ms、uavShadow50.50ms、table scans98208、defSync1023（4.02MB）、动态 pool alloc0、raw matDecode0。此负载证明标准 descriptor copy/rebind 路径，不覆盖原游戏 Raw Descriptor allocator、pool fragmentation 或 COM 高频资源销毁；后续需另设资源流转与 raw 场景，不将本次开销全部认作冗余。

### DEMO-QUEUE-PERF-01 — 跨队列等待性能异常（P1，已复现，根因未隔离）

相同场景、帧数、Dispatch 数、无 Present、相同 DLL，单队列 warm median2.545ms，真正 Compute queue → Signal → Direct queue Wait → Graphics 模式约15.704ms；UMA 模式同样约15.621ms。清理后复测 `20261202-140235-457`：PC1.471ms、warm15.721ms，120 handoffs/120帧，全部 GPU 检查通过。warm record0.441ms、submit+wait15.160ms，CPU 调用 compute execute/signal/direct wait 平均0.080ms；等待主要不在 API 调用录制时间。不是纯 GPU timestamp，尚未区分调度、retire、事件通知延迟。重点核对 `queue_state/queue_exec_present.cpp::DispatchTitleFenceOp`、`queue_async_sync.cpp` 和 submission fence/event 路径，1ms polling 仅是源码候选，不认定已定位根因。用同二进制单/双队列、多次配对、GPU timestamp 和 signal/event 时序隔离；不能绕过真实 fence 或禁用必要 UMA 同步。当前逐帧 CPU fence，验证跨队列正确交接，不宣称多帧 GPU overlap。

新 JSON V1 additive checks.descriptor_errors、workload.queue_handoffs、descriptor_copies/draw_calls、timing.queue_handoff_avg_ms。Demo 自身以非零退出拒绝任何 GPU 错误或不完整 handoff/present；外部框架仍应消费新增字段并拒绝缺失证据。不修改兼容层生产代码。

### 14:06 外部验收补充

Manifest `expected_checks` 指定五项 GPU 检查（新增 descriptor_errors），框架要求结构化结果、场景与 Dispatch 数量匹配；Present 模式必须与期望帧数一致。负向测试覆盖少呈现、错场景、错 Dispatch、缺失/非零 descriptor_errors 与缺失 result.json，框架 5/5 自测通过。`20261202-140604-508`（UMA descriptor churn 120帧/32 dispatch，Performance，57600槽复制、7680 draw）及 `20261202-140610-689`（UMA async compute + Present，Debug，20帧/8 dispatch，20次交接和20次呈现）PC/冷/预热/热全通过，五项 GPU 错误均为0，DLL SHA256 `c7670b0ecc78c55a195dadb575a24f355712aee1096f7e957ca03cdee1fc261f`。本轮未修改兼容层生产代码。审计环 CSV 仍需独立框架采集器接管；不将缺失的记录视作零。性能基线配置比较的完整性仍需另行处理。

## 测试执行记录

2026-12-02：UMA-01、AMB-01、UMA-03、DESC-02、DESC-03、AMB-02 全部修复并验证通过后，已将有回归价值的真实 D3D12 / WriteWatch / 区间合并 / 扫描复用测试正式并入常规测试套件（`d3d12_xs/test_binding_uma_coherency.cpp` -> `d3d12_xs_binding_uma_coherency_test.exe`），并删除临时入口 `tools/Test-D3D12BindingAudit.ps1`、`d3d12_xs/test_binding_audit.cpp` 及 `d3d12_xs/build.ps1` 中的 `-BuildBindingAudit` 开关。

```powershell
pwsh -NoProfile -File d3d12_xs/build.ps1 -Jobs 16
```

```text
UMA-01: synced(init=1 clean=0 sameList=1) bindSame=1 readback=(0x11223344 0x55667788 0x99AABBCC 0xCAFEBABE)
PASS: UMA-01 real WriteWatch + Compute Dispatch + GPU Readback verified across regular, smart, and BindSame paths
AMB-01: mip=0 expected=64x32 resolved=64x32
AMB-01: mip=1 expected=32x16 resolved=32x16
AMB-01: mip=2 expected=16x8 resolved=16x8
AMB-01 3D: mip=0 firstW=0 wSize=4294967295 expected=64x32x16 resolved=64x32x16 ok=1
AMB-01 3D: mip=1 firstW=2 wSize=4 expected=32x16x4 resolved=32x16x4 ok=1
AMB-01 3D: mip=2 firstW=1 wSize=4294967295 expected=16x8x3 resolved=16x8x3 ok=1
AMB-01 Depth SRV: mip=0 expected=64x32(mips=3) resolved=64x32(mips=3) ok=1
AMB-01 Depth SRV: mip=1 expected=32x16(mips=1) resolved=32x16(mips=1) ok=1
PASS: UMA-03 shared span accumulation and in-place coalescing verified
PASS: DESC-02 shared graphics scan, preScanned reuse, and partial/over-scan parity verified
PASS: binding/UMA coherency, ambient subresource views, span coalescing, and shared graphics scan regressions
ALL TESTS PASSED: Xbox ABI and host entry verified with 0 leaks
```

完整构建（`/W4 /WX` 零警告）、DLL 依赖传输审计、DLL 静态导入审计（仅 `USER32.dll` / `KERNEL32.dll` / `api-ms-win-core-synch-l1-2-0.dll`）及全部 12 项常规测试均以退出码 `0` 通过。

## 已有修复基线

## 2026-12-02 原游戏 150s 回归排查、修复与最终验收

### 根因与修复

1. **LAZY-BINDLESS-01（`kSlotStateLazyPlaceholder`）**：`d6f5b37` 为修复 `DEMO-UMA-01/02` 将 `kCpuMirrorKindLazySrv`/`kCpuMirrorKindLazyUav` 的 `lastSyncedTokenSig` 清零，导致 `ExecuteCommandLists` 中的后台滚动扫描 `SyncPlacedMirroredHeaps` 误判 72 万槽位 bindless 堆中数千个未绑定 Lazy 描述符需要同步并提前 `EnsureNative()` 物化（加载期 `bindlessSlots` 523 -> 6,196、`mirrorSync` 166 ms -> 3,857 ms、`umaL1` 526.5 MB -> 2,433.5 MB，引发 150s 加载画面停滞 `3d_frames=0`）。修复方式：在 `ScarlettDescriptorBridge::Heap` 新增 `kSlotStateLazyPlaceholder = 2u`，`Publish` 为 Lazy 占位保留真实 `ComputeCpuMirrorTokenSig(...)`（防止后台滚动扫描误物化），同时 `EnsureDirectTableSynced` 与 `ClearNativeViewSlot` 识别 `kSlotStateLazyPlaceholder` 在首次 GPU 表绑定时按需物化并提权为 `kSlotStateNative`；`test_binding_uma_coherency.cpp::TestLazyDirectVisibleMaterialization` 新增后台扫描零提前物化断言。
2. **表扫描重新启用事件保护型 `ListRefreshMemo`**：`645203c` 已将 `ListRefreshMemo` 收紧为仅缓存硬件/事件保护区间（永不缓存 WriteWatch 或未监控内存），但 `core/uma/uma_buffer_refresh_tables.cpp` 仍残留旧的 `rangeCtx.listKey = nullptr` 覆盖，导致表扫描内全部事件保护区间绕过 `ListRefreshMemo` 并在多线程录制下竞争 `state->syncMutex`。移除该陈旧覆盖并去除重复 `onGpuBufferCopy` 回调后，150s 实测中 `memo` 命中从 `47,429` 增至 `253,302`（5.3x），`gpuWr` 复查页数从 `3,212 万` 降至 `119 万`（27x 下降），`tblUma` 下降 `8.5s`（`62.82s` -> `54.33s`）。
3. **Descriptor 失效粒度收敛**：仅在 `ForgetMirroredResource` / `NotifyRegistryVaMutated` / `NotifyTitleVaResourceCreated` 实际命中镜像/阴影/视图或有效 VA 区域时递增 `directMirrorCacheEpoch_`，移除多余的 `RefreshPendingRawMappingEpoch` 轮询，并在 `TryRecordTranslatedComputeOptimized` 租赁缓存命中路径补充 `PendingRaw` 槽位的 `registryEpoch` 失效检查。

### 最终验收（部署版 `d3d12_xs.dll`）

- **编译与单测**：`pwsh -NoProfile -File build_all.ps1 -Modules d3d12_xs -Jobs 16 -Deploy` 零警告（`/W4 /WX`），静态导入审计仅含 `USER32.dll`、`KERNEL32.dll`、`api-ms-win-core-synch-l1-2-0.dll`，全部 12 项 `d3d12_xs` 测试套件通过。
- **Demo 独立测试层回归（`boxpcxs-test`）**：框架 5/5 Python 单测通过；`uma-tex-tiled -Present`（60 帧，`presents=60`，`uma_color_rt=1`，warm median `0.919 ms`）与 `standard`（warm median `0.798 ms`）均 `exit=0`、GPU 读回 0 错误、像素哈希完全一致（`4b24bb11530c879e`）；三项 API 探针（`default-device` / `standard-list` / `committed-rt`）全部通过。
- **原游戏 150s 实测（`verify_post_refactor_listmemo_verify`，XSS / Upscaler Off / RawViews）**：`crashed=False`、`t=52.2s` 进入 3D 并推进至 `3d_extended_flow`，共 29 帧 3D（`presented=28`，`med=163.96 ms`，16 张非纯色 3D 截图核验正常），`execLists=7.96s`（`execFailed=0`）、`close_fail=0`、`TR_SKIP: all 0`、`asyncDetile=1,690/1,691`、`asyncCopy=8,261/8,261`、`VRAM PEAK=5,042.6/7,180.0 MB`、`umaL1=1,778.9 MB`、`reclaims=0`。
- **后续可继续优化项**：当前 3D 重度帧中 `tblUma=54.33s` 主要源于全局 `roGuard.FaultCount()` 在单缓冲区 RO 缺页时使其他干净 RO 保护缓冲区的 `ListRefreshMemo`/`cleanSpans` 失效（`roClean=4,110 万` 页），后续可将 RO 缺页计数细化到 per-resource 维度进一步压低 CPU 录制开销。

## 已有修复基线

`cecb26b`（heap epoch、slot claim、预扫描）；`d64d9bc`（PSV0 分类、Indirect batch）；`a2a8c23`（容量回收、VA 失效）；`003d1d0`（UAV 分类与 Alias epoch）；`52a37ef`（废弃 helper、只写字段）；`86ff7ff`（ARENA-02 active page unmap）；`645203c`（UMA-01）；`eecc5fb`（AMB-01）；`0fa9eaa`（UMA-03）；`1046084`（DESC-02）；`a70ce35`（DESC-03）；`8fef62e`（AMB-02）；`d6f5b37`（DEMO-UMA-01/02）；`4ceb4df`（DEMO-PERF-01）；`292ce6e`（UAV-01）；`bfe553b`（DEMO-DEVICE-01）；`11be663`（DEMO-CLEAR-01）；`1457ecb`（DEMO-LIST-01）；以及本轮 `LAZY-BINDLESS-01` + Descriptor 失效粒度收敛 + 表扫描 `ListRefreshMemo` 修复。

## 2026-12-02 16:20 UMA 表扫描复用与 Demo 基线

### Compute/Graphics UMA 预扫描范围

`ScanOptComputeTableTokens` 已扫描整个 Compute/Graphics descriptor table，但两条调用链仅保留前 256 个 Token；UMA buffer refresh 对非 bindless 表的扫描窗口可达 512，因此 table count 为 257–512 时又从原地址读取后半段。将两条路径的预扫描容量统一到现有 512 槽扫描上限，UMA refresh 继续复用既有预扫描 token 与 memo，不新增缓存层。

`test_binding_uma_coherency.cpp` 增加 257 和 512-token 预扫描刷新回归，验证跨越旧 256-token 窗口与现有 512-token 最大窗口时，上层扫描结果可独立驱动刷新、普通 SRV 表二次 refresh 命中 memo，并在 Registry epoch 变化后重新同步 UMA 数据。

`build_all.ps1 -Modules d3d12_xs -Jobs 16 -Deploy` 全套 12 项测试通过，新增测试使用完整 512-token prefix。此窗口复用优化尚无独立 A/B 时间数据，以下 Demo workload 不据此宣称帧时间改善。

### 相同配置 Demo 性能记录

2026-12-02 使用 `boxpcxs-runner`、Performance、XSS、同一 shader pack、60 帧/4 dispatch 串行运行 PC、Xbox cold、PSO prewarm、Xbox warm。六种模式所有 GPU check 均为 0 错误，结构化结果、图像及 prewarm 均通过。结果目录分别为 `20261202-161841-510`（standard）、`20261202-161847-827`（uma-tiled）、`20261202-161854-472`（uma-descriptor-churn）、`20261202-161922-912`（async-compute）、`20261202-161931-071`（uma-indirect-batch）和 `20261202-161937-818`（uma-heavy-stress）。

| Mode | PC median ms | Xbox cold ms | Xbox warm ms | Xbox warm P95 ms | Fence wait ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| standard | 0.433 | 0.812 | 0.797 | 0.976 | 0.659 |
| uma-tiled | 0.420 | 0.854 | 0.792 | 0.968 | 0.648 |
| uma-descriptor-churn | 0.477 | 1.241 | 1.201 | 1.469 | 0.740 |
| async-compute | 0.450 | 15.776 | 15.865 | 16.243 | 15.460 |
| uma-indirect-batch | 0.671 | 1.470 | 1.367 | 1.605 | 0.919 |
| uma-heavy-stress | 1.134 | 15.474 | 15.682 | 16.179 | 12.843 |

Heavy workload was unchanged at 136,080 descriptor copies, 19,260 draws, 1,920 indirect commands, 60 cross-queue handoffs and 180 alias passes. Async-compute averaged 0.072 ms per queue handoff with 15.460 ms fence wait; UMA heavy stress averaged 0.084 ms handoff with 12.843 ms fence wait. The measured wait is dominated by producer completion, not CPU queue handoff duration.

GTA VI telemetry still records `tblUma=27.823s`, `matDirty=14.579s`, `slotMem=2.590s`, `udResolve=7.431s`, `graphics_prewarm ready=37/3827, failed=3790`, and `indSkip=1039 (cPso=266,gPend=773)`. These title measurements predate the 512-token-prefix DLL and remain the next optimization priorities.

## 2026-12-02 五仓运行框架拆分与 INDIRECT-CONST-01 根修

### INDIRECT-CONST-01 — 合法 `CONSTANT + DISPATCH` 间接命令签名被拒绝

- **复现证据**：扩展后的 `xbox-voxel-demo` 新增 `indirect-batch`、`hdr-alias`、`heavy-stress` 及其 `uma-*` 压测变体。PC 原生全部 0 错误，Xbox 兼容层在 4 个带 Indirect 批处理的模式均稳定复现 `indirect_errors=32`。
- **根因**：`core/translated_gfx/translated_gfx_indirect.cpp::PrepareIndirectCommandSignature` 将所有 `hasRootArgs || numArguments != 1u` 的 Command Signature 一律判定为 `RootArgsOrStride` skip，误拒了不含 raw Xbox GPU VA 的合法 `D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT + DISPATCH` 签名。
- **修复**：
  - `translated/translated_indirect_clamp.h` / `translated_indirect_shader.h` / `translated_indirect_clamp.cpp`：新增 `kFlagPreservePrefix = 1u << 2`，在 GPU clamp shader 中保留 `[0, payloadOffsetBytes)` 前缀常量与尾部字节，仅对负载做 clamp 与预算准入，并对超 count 的非活跃记录全零清零。
  - `core/d3d12_xs_internal.h` / `core/d3d12_xs_device.cpp`：在 `CommandSignatureMeta` 记录最多 8 个 `ConstantArg`、`hasUnsupportedRootArgs` 与 `hasLeadingPadding`，仍严格拒绝任何含 raw GPU VA 的 VB/IB/CBV/SRV/UAV 间接参数。
  - `core/translated_gfx/translated_gfx_indirect.cpp`：放行连续 `CONSTANT + DISPATCH`，新增 `ResolveTranslatedComputeIndirectCommandSignature` 经 `plan.cs.userData` 重映射到原生 `desktopUserDataParamIndex` 并缓存原生 `ID3D12CommandSignature`（持有 `ComPtr<ID3D12RootSignature>` 防 ABA 复用）。
  - `core/binding/cmdlist_binding_internal.h` / `core/d3d12_xs_cmdlist_binding.cpp`：`ExecuteIndirect` 修改根常量后主动失效 `lastUdParam`/`lastUdCount` 与 `bindSame`。
- **验收**：`test_indirect_payload.cpp` 新增 Regression 5（`kFlagPreservePrefix` 单次 `Record` 与 `OpenLiveBatch` 含计数截断、wide-X 回退、乘积溢出的 GPU 读回一致性校验），全套 `d3d12_xs` 常规单测零警告通过；经 `boxpcxs-runner/run.ps1 -Manifest xbox-voxel-demo-runner/runner-manifest.json -Profile Performance` 实测 8 个核心/压测模式双端全过、7 项 GPU 检查全 0 错误（`indirect-batch` / `uma-indirect-batch` 均 `indirect_errors=0`，`heavy-stress` / `uma-heavy-stress` 均 0 错误）。

### 五仓拆分后的原游戏 150s 真机验收

- 通过全新迁移的 `boxpcxs-runner/run.ps1 -Action test -ConsoleProfile XSS -UpscalerMode Off -Preset raw_views_candidate -NativeHost -Duration 150`（`verify_runner_migration_verify`）跑满 150s：`exit_code=0`、`crashed=False`、`gpu_device_failure=null`、`cmdlist_close_fail=0`、`execFailed=0`、`TR_SKIP: all 0`、`resOom=0`；进入 `3d_extended_flow`（20 帧 3D、`presented=19`、`med=220.69 ms`、17 张非纯色截图核验正常），`asyncDetile=1,248/1,248`、`asyncCopy=3,026/3,026`、`TR_IND indDisp=1,595 / indMesh=5,086`、`TR_CLAMP open=4,029 / add=2,011 / csOpen=57 / csAdd=402`、`VRAM PEAK=3,949.5/7,180.0 MB`、`reclaims=0`，退出后驱动器映射自动清理无残留。

## 2026-12-02 Queue Fence 与 Graphics PSO 收尾

- 异步队列以原生 Fence 事件唤醒替换 1 ms 定时轮询，描述符压力 drain 同样等待最早可推进 Fence；事件注册失败时保留有界轮询，held submission 仍等依赖满足后才执行。常规测试中真实 Compute-to-Direct Fence handoff 12 轮平均 1.985 ms、最大 8.215 ms，descriptor pressure drain 5 轮平均 0.862 ms、最大 0.897 ms，两项均完成 GPU Copy 读回校验。
- Graphics PSO 的 `failed=3790` 源于 `raw_views_candidate` Shader Pack 与旧默认 PSO cache directory 错配。候选 pack 中 3,054 条历史记录对应的 shader 不存在，另有 716 条以上因 `hostPipelineIdentity` 与当前 pack ABI 不匹配被拒；Native PSO 创建失败遥测为 0。Runner 增加通用 preset `pso_cache_dir`，启动与离线预编译共用同一 preset 路径，ViceBox 的候选 preset 已指向候选 pack 所在目录。
- Scheduler 将冷构建 synthetic prewarm key 迁移到规范 cache key，并合并已存在的 demand job；活跃前台需求可提权至等待队列。Graphics prewarm 将过期记录计入独立 `stale` 字段，日志已输出该字段，避免与 Native 创建失败混计。
- `pwsh -NoProfile -File build_all.ps1 -Modules d3d12_xs -Jobs 16 -Deploy` 零警告通过，12 项测试全通过。`boxpcxs-runner` 19 项 Python 测试、PowerShell 语法解析及 Manifest JSON 解析通过。Queue 修复后的 Demo 工作负载及 PSO 热缓存目录尚待按本轮扩展后的 Demo workload 复测。
