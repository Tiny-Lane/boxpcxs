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
| DEMO-UMA-01 | P0 | 独立端到端复现（已部署 DLL） | UMA texture 写入/采样/读回全零 |
| DEMO-DEVICE-01 | P1 | 独立 API 复现（已部署 DLL） | GDKX 默认设备尺寸被拒绝 |
| DEMO-LIST-01 | P0 | 已修复并回归通过 | 零 flags 的 Xbox CommandList 经 Scarlett 包装后可 Reset 和提交 |
| DEMO-CLEAR-01 | P1 | 独立 API 复现（已部署 DLL） | Committed RTV 清除使 Close 失败 |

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

2026-12-02，独立 GDKX 261000 Scarlett/Windows 双端测试台 [Xbox Voxel Demo](https://github.com/Tiny-Lane/xbox-voxel-demo)（`18d378b`，本地 `../gdkx-3d-demo/`）。两端使用同源 VS/PS/CS，PCSH 转译及 DXIL 验证 3/3，实际运行、Compute/Gfx PSO 回放预热、最终 GPU 读回。XGameRuntime/XUser 本地登录、XMem allocation/query/free、XG layout、V1 title hook 回调均成功。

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

`cecb26b`（heap epoch、slot claim、预扫描）；`d64d9bc`（PSV0 分类、Indirect batch）；`a2a8c23`（容量回收、VA 失效）；`003d1d0`（UAV 分类与 Alias epoch）；`52a37ef`（废弃 helper、只写字段）；`86ff7ff`（ARENA-02 active page unmap）；`645203c`（UMA-01）；`eecc5fb`（AMB-01）；`0fa9eaa`（UMA-03）；`1046084`（DESC-02）；`a70ce35`（DESC-03）；`8fef62e`（AMB-02）。最新复测：`pwsh -NoProfile -File d3d12_xs/build.ps1 -Jobs 16` 完整常规 12 项测试全部通过（`FINAL_EXIT=0`），构建与导入/依赖审计通过。本次未部署、未运行游戏实机验收；工作区既有未提交的 Descriptor 修改继续保留，不作为本轮已验收修复。
