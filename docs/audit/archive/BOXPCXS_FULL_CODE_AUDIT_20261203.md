# BoxPCXS 全项目源码审计：证据、缺陷、冗余与开发计划

审计日期：2026-12-03（UTC+8）。二次静态核查：同日 11:27 后，针对 V-01–04、D-03/05/10–12 对照当前源码与本地 GDKX 261000 头文件，原 V 编号保留用于追踪；新增 S-05/06/07、D-13。后续 ABI 专项复查新增 S-08–13。未启动新的 GPU 测试或改动生产源码。工作区：project。只读审计；本报告之外未修改生产源码，未运行新的 GPU 测试、构建或游戏实例。仅对 Runner 的目录选择逻辑执行了隔离的 CPU 最小复现。

## 0. 范围、证据等级与限制

本轮读取五个仓库全部 Git 跟踪且属于以下扩展名的文件内容：cpp/h/hpp/inl/c/asm/hlsl/rs/py/ps1/cs/xaml/def/json/toml。排除 third_party、生成物、历史工作树及参考项目的全部内容；包括测试、导出表、脚本和当前工作区未提交的跟踪文件。以逐文件读取、全局符号扫描、写入/读取候选筛选、重点实现上下文、现有真实报告进行审计。文本扫描不是编译器 AST 或完整跨语言数据流分析；并未对 34.9 万行逐行完成人工语义验证，不能声称所有模块的实现已经证明正确。以下每条问题给出可查源码路径及证据，低置信候选不直接列为已确认缺陷。

证据分类：
- R：实际复现或已有运行失败。
- S：源代码能确定的接线遗漏、无消费者状态或语言语义问题；尚无实际游戏复现的，不将其说成游戏故障根因。
- M：真实测量热点或缺口；不证明某个优化手段必然有效。
- V：仅待验证语义、覆盖缺口或候选冗余；必须先复现/证实，再改变生产逻辑。

审计开始版本：
| 仓库 | HEAD |
|---|---|
| boxpcxs | a2076a9 |
| boxpcxs-runner | 6940b31 |
| vicebox | 8d0815e |
| xbox-voxel-demo | e1e15ca |
| xbox-voxel-demo-runner | 16586af |

BoxPCXS 另有 9d0aa95（XMem Metadata）和 a2076a9（Placement、共享堆探测、Arena 延迟处理）正式提交。审计期间其他 Agent 正在编辑 Command List、Descriptor、PSO、SRV、测试：末次检查 26 个跟踪文件有修改，diff 约 +1487/-212，git diff --check 无输出。不能视作冻结快照；本文行号为观察时位置，后续以符号定位。已存在的文件/模块历史测试状态不等于当前工作区构建验收。

### 0.1 全量扫描覆盖

| 仓库/模块 | 文件数 | 行数（含空行/注释/测试/配置） |
|---|---:|---:|
| boxpcxs | 376 | 271247 |
| d3d12_xs | 216 | 194063 |
| xcrdapi | 19 | 12805 |
| xmem | 15 | 11587 |
| audio_backend | 24 | 10791 |
| amd_fidelityfx_xbox | 12 | 6498 |
| xg_xs | 9 | 5881 |
| xgameruntime | 14 | 5186 |
| acphal | 11 | 5070 |
| cpu_isa_compat | 4 | 4380 |
| common | 11 | 3984 |
| xapu | 5 | 3106 |
| gameinput | 4 | 1977 |
| host | 15 | 1916 |
| chad | 5 | 1813 |
| xaudio2_9 | 4 | 862 |
| tools | 5 | 958 |
| root | 3 | 370 |
| boxpcxs-runner | 25 | 10868 |
| vicebox | 79 | 62993 |
| xbox-voxel-demo | 16 | 3736 |
| xbox-voxel-demo-runner | 4 | 324 |
| 五仓合计 | 500 | 349168 |

扫描规则：git ls-files -z；读取每个匹配文件的 bytes 并按行计数；对 C/C++/Rust 做保守注释去除后统计符号引用；匹配函数定义、低引用符号及只写字段候选。随后用 rg / git grep 检查真实引用及上下文。不会仅凭词频删除虚函数、导出、回调、RAII 所有权对象、指针间接更新或 ABI 字段。其他 Agent 继续修改时文件行数会变化。

## 1. 实机证据：当前主要故障尚未闭环

报告位于 vicebox/runner/build/20261203-025750-670-passive/report.txt、playtest_report.json、process_memory_timeline.jsonl、launcher_stdout.txt。11:00 完成的 150 秒测试，XSS，Upscaler Off，实际包为 shader_candidate_precise_direct_heap_v3/shaders_rtx4070.pcshp，不是同一目录下最新修改的 mesh71 候选。末次遥测 periodic elapsed_s=145.63，而 Runner 150015ms 终止；计数不保证覆盖最后几秒。不能把 Runner 窗口到期退出 1460 解释为游戏自身 ERROR_TIMEOUT。最新 11:16 构建尚无对应完整实机报告。

| 报告目录（缩写） | 时间 | csSkip | gfxSkip | indSkip | drainFail | 平均3D ms | PrivateUsage峰值 MiB |
|---|---|---:|---:|---:|---:|---:|---:|
| verify_stage1-pool-fix-150s | 02:15 | 0 | 0 | 7 | 0 | 1391.68 | 18848.062 |
| 013916-674-passive | 09:41 | 348 | 552 | 872 | 900 | 1407.30 | 19601.605 |
| 021012-112-passive | 10:12 | 1671 | 542 | 3821 | 4462 | 1249.79 | 20122.309 |
| 021921-769-passive | 10:20 | 0 | 0 | 0 | 0 | 684.79 | 15702.293 |
| 022612-059-passive | 10:28 | 121 | 6 | 415 | 421 | 1414.97 | 19886.375 |
| 023224-973-passive | 10:35 | 464 | 87 | 2213 | 2303 | 1238.68 | 20108.988 |
| 025750-670-passive | 11:00 | 321 | 15 | 852 | 874 | 1338.92 | 19734.625 |

10:20 只运行 73.656s，exit 2147483651（0x80000003），不能与完整 150s 测试等同；没有在此证实其触发原因。10:12、10:28、10:35、11:00 均报告 PSO Pending Skip=0。不同测试工作量、构建、缓存条件有变化，只是趋势记录，不是严格控制变量 A/B。

最新运行：280568 次 computeDispatches，compute=126268.12ms，约 450.04us/dispatch；计数与 csRecorded=280248、csSkipped=321 存在 1 个快照/口径差异，不硬性宣称三者恒等。73 个 3D 帧，P95 2672.99ms，GPU Busy 11.6%，GPU active 145.24ms / GPU frame 1252.40ms，Present Call 0.46ms，Present Wait 0。PrivateUsage峰值 19734.625MiB=19.272GiB；寿命峰值 Working Set 20725.16MiB=20.24GiB。两者不是 GPU VRAM，更不能加上 DXGI 分类直接得到进程物理占用。

### R-01 [P0] 描述符分配与任务跳过

证据：最新 report.txt 的 translated_pack_telemetry、translated_gfx_skip_breakdown、translated_indirect_skip_breakdown、cpu_mirror_telemetry、descriptor_pool_telemetry。
- Compute 321 次全部 ud/tr（资源表解析失败），不能不经具体 HRESULT 样本就断言 321 次全部为 OOM。
- Graphics 15 次全部 tOom。
- Indirect 852 次全部 exec，其中 cs=314,d=538,tOom=538（tOom 是子集，不能与 exec 或 d 重复相加）。
- resOom=874、drain calls=875/success=1/fail=874。
- capacity=262144, peakUsed=255060, minFree=7084, 末次 free=83715, largestFreeRun=2590, freeRuns=1745。末次空间和峰值空间不可当作失败时空间；不能仅据此断言碎片是唯一原因。
- 诊断 peakBuckets：1=747 slots；2–16=9347；17–64=8554；65–128=16145；129–256=209721；>256=10546。总和 255060；129–256 占 82.23%。
- share：half=35340、prefShort=32048、cbvVaDiff=18745、epRej=1240、liveRec=2909，activeShareHits=99850。它们是事件计数，不是可直接节省的表或 slots。

源码：d3d12_xs/descriptors/descriptor_tables.cpp:78–106（ResolveGpuTableForTranslated / Once）；:1140 附近小表上限384；:1687–1780 half-view 分支；descriptor_slot_pool.inl；scarlett_descriptor_bridge.h ActiveTableWay、DynamicTableLease。审计期间 Half View 已开始参与共享：descriptor_tables.cpp:1193 根据 effectiveHalfViewRelSlots 标记，不能将历史 half 拒绝逻辑当作当前源码仍完全未修。

措施：首先在现有失败诊断中保留失败时 request size、free、largest contiguous、queue/fence、资源表实际身份及 HRESULT。用宽表和跨线程 CBV 精确复用，保持 Half View 变体、资源 generation、实际 GPUVA、UAV shadow、生命周期全部进入语义判断。不增加 pool 容量掩盖问题。验证已有 ActiveShare 无强引用设计，清理旧拥有型缓存仅在确认无消费者后进行。验收：同场景至少三轮全程 skip=0、table OOM=0，GPU oracle 通过；压力 drain 偶发失败若不导致正确性问题，应另统计并按性能优化处理。

### R-02 [P0] 同步/退出仍需要真实回归

10:20 异常退出；02:15 历史 int3 退出；多轮 150s 存活不等于 300/600s 稳定。最新 execLists=48456 failed=0，不能把过去的失败直接归到该次。当前 Command List / Value Prefix / External Unwrap 有大幅变更，新增 d3d12_xs/test.cpp TestScarlettUnwrappedAndPrivateDataValueSplit。应把异常退出、Runner 结束、GPU DeviceRemoved 和同步等待分开记录。修复要求从具体等待值、生产者、队列、GPU fence、回写发布建立依赖闭环，不增大 timeout 当修复。

### M-01 [P0/P1] UMA 热路径实测

最新 report.txt compute_subphase：tblUma 56367.59ms=200.90us/dispatch；slotMem 26405.95ms=94.12us；udResolve 13647.26ms=48.64us；bindlessUma 10377.74ms=36.99us；matDirty 8997.72ms=32.07us；nativeRec 1652.99ms=5.89us。
uma_refresh_prof：ww 45603.54ms，lock 29010.59ms，hash11266.85ms，loop8619.48ms，sh7980.54ms，tblScan6854.18ms，clean3873.24ms，up1923.33ms，memo1111.36ms；wwCall1649258，excl2601456，roLoop14076246。部分阶段包含关系，不能求和当 wall time。ud_resolve_prof 跨路径累计 sync=23420.12ms，dir=22872.61ms（pend14834.29ms, defTex1784.42ms），stripeLocks9769997。其口径大于单一 compute 子阶段，不能相减当新瓶颈。
uma_buffer_refresh：calls4187686，defSync173202/1312.61MB，pieceDiff231987/13372.57MB，table scans332457/bufSrvs1631935，bindless scans1297/bufSrvs184209，err=0。后者统计量不是每轮真实 PCIe 带宽。

源码：core/uma/uma_buffer_refresh.cpp、uma_buffer_refresh_state.cpp、uma_buffer_refresh_tables.cpp；core/d3d12_xs_cmdlist_binding.cpp；memory/scarlett_write_watch_journal.cpp；scarlett_gpu_written_tracker.h。已有 FaultLogRing、RO Guard、TableMemo、CleanSpan、CpuReclaimEpoch；不再新增平行 cache。优先以相同物理映射身份和精确内容版本减少重复 WriteWatch、独占锁和表扫描；必须保留 CPU 写、GPU 写、部分覆盖、Storage 通知、Remap、跨录制语义。实际收益通过三轮固定工作量对照确定，不能把 45s 累计计时当作可直接减掉45s游戏时间。

### M-02 [P1] Arena 与内存

最新 slot_memory_telemetry：arenas48，arenaRead4k1150606，arenaUploads41286，submitRefresh203733，arenaReadFail0，submitRefreshFail0。arena_refresh_telemetry：initialRead4k362896 existingRead4k787710；read6316218us，id611141us，evict617453us；invalidId15931 不是15931次错误，retryExhaust0。源码 memory/scarlett_arena_residency.cpp Create/初始化 Arena 中 GPU backing 与同尺寸 CPU VirtualAlloc MEM_RESERVE|MEM_COMMIT，后续读取/合并使用 CPU mirror。应量化有效页、长期持有、重复 backing，不可直接去掉 mirror。验证 never-uploaded unmapped page 的 DeferredIncomplete 路径重新映射后能正确初始化，GPU 写回及部分写不丢失。

最新 vram_snapshot local6257.6/6660.2MiB，nonlocal3352.1，umaL11965.8，internalL1848，staging200.6，reclaims6。GPU、进程、逻辑池统计可能重叠。与 Stage1 相比 PrivateUsage 峰值高886.563MiB，未归因。XMem section commit、游戏私有分配、CPU arena、描述符 metadata、驱动/PSO、其他辅助对象分别统计，区分 VA reservation / committed backing / resident WS / DXGI usage；按物理 section 身份去重。不得以 TrimWorkingSet、分页文件或降低必须数据容量作为改进证明。

### M-03 [P1] PSO 已有改善，不应重新盲目扩张

compute_prewarm queued/ready=2729/2729 failed0，graphics_prewarm queued/ready=11695/11695 stale0 failed0，gPend0，gNoOvPending0。pso_pipeline_telemetry load15316 dedup8182 store84 miss84。实际 shader lookup find(miss=10, uniqMiss=5)；不是十次必然导致当前 skip。不要增线程。应追踪剩余真实调用的 shader identity 和缺失输出。画面没有视觉验收；不能声称已恢复光照。ambient_fallback_telemetry matchedPso8 seen166 active0；不能据此证明 Ambient 故障或正确。FSR Off 无法单独证明所有传统照明错误的根因。

## 2. 源码确认的语义遗漏与新旧实现问题

### S-01 [P0] Metadata API 未被 D3D12 生产路径消费

证据：
- xmem/xmem_region_metadata.h:63–71，xmem/xmem_compat.cpp:1751，xmem/xmem.def:30，xmem/test.cpp:817–819，定义/导出/测试。
- 全仓搜索 XMemCompatQueryRegionMetadata，D3D12 没有解析/调用。
- d3d12_xs/memory/scarlett_upload_policy.h:255–287，req.xmem=xmem；:312–332，参数默认 {}。
- core/d3d12_xs_device_resources.cpp:2998，SelectDynamicBufferUploadPath(device,native.Width,true,isReadbackHeap,longLived,vramBudget) 未传 Metadata。
- EvaluateScarlettResourcePlacement（scarlett_upload_policy.h:380）无生产消费者；其 FromHeadroom 版本有专项测试。
- xmem_compat.cpp:1751 函数只接受 address；返回 regionBase/Size 与当前页/映射属性，不能把一个地址的属性无条件延伸到整个 buffer。

结论：新策略部分通过旧 UploadPath 接入，但基于 GDKX 原始属性的完整决策链尚未接通。不是整个新策略完全无效，也不是已经证明 19GiB 由此造成。开发：按实际地址及完整覆盖范围查询，验证 mapping generation、跨区域和 pending unmap；用现有 DecideScarlettResourcePlacement 处理请求，在保留原行为和安全回退前提下移除重复策略。真实资源创建测试覆盖 private、static mapped、dynamic/alias、readback/UAV、metadata unknown。

### S-02 [P1] InPlace 遥测只在测试消费

scarlett_gpu_shared_memory.h:750–900 Snapshot/计数；test_page_directory_refresh.cpp:408,528,556,569,593,793,816 读取。全仓生产搜索未找到该 Snapshot 的实机消费者。最新 report.txt 无对应 InPlace stats。属于未完成接线，非应删除的纯死代码。将实际 imported bytes、unique backing、失败原因和 fallback 纳入现有报告；统计是否真实减少复制和 commit，不以 capability probe 通过代表覆盖率。禁止为了补遥测创建第二套统计框架。

### S-03 [P1] SyncTimeoutRecord 的并发数据竞争尚未完全修复

core/queue_state/queue_async_sync.cpp:21–87：SyncTimeoutPayload 为普通对象，写者 CAS 占有 seq 后执行 payload=next；:2588–2608 读者读取偶数 seq，再普通读取 payload 并二次校验。较旧实现没有写者 CAS；现在有 CAS + 重读，确实改善了写者串行化和逻辑快照检查。但普通非原子 payload 的并发读写即使事后发现 seq 改变，在 C++ 内存模型中仍是 data race。没有对应真实游戏失败证明。
使用原子 payload 字段，或现有正确的同步诊断 Ring 发布契约；确保 crash/VEH 不阻塞，保留完整字段，明确溢出策略。不要用普通 memcpy/volatile 替代原子。独立并发压力测试、序列回绕、写者中断、崩溃记录快照一致性。

### S-04 [P1] PrivateData 已收敛，但替换失败原子性仍有缺口

注意当前实现比早期审计更新：core/d3d12_xs_cmdlist_core.cpp:1917–2017 已以 Wrapper side-state 为权威，普通 SetPrivateData/Interface 不再首先写 Native；之前“双份权威普通 PrivateData”结论应撤销。Native debug label 仍有必要同步。
新证据：StoreCommandListPrivateBytesLocked :1890–1914，对已有 entry 先 iface.Reset() / isInterface=false，再 bytes.assign；若由 interface 替换成 bytes 时分配失败，原 interface 已释放、类型已改变，返回 E_OUTOFMEMORY 但原状态已破坏。构造完整临时 bytes 后再提交替换，验证失败保留原对象。
SetName :2020–2054 先 native SetName，再更新 debugName 和 privateData，后者分配失败仍返回失败；明确失败契约，避免两份逻辑 debug name 不一致。不是已复现游戏故障。外部 native 引用跨 Reset 的覆盖仍需独立测试；现有 TestScarlettUnwrappedAndPrivateDataValueSplit 在 Reset 前 nativeCmd 已离开作用域。不要为保留旧 identity 重新永久 pin native list。

### R-03 [P1] Runner Pack 隔离目录选择错误（本次独立复现）

boxpcxs-runner/pipeline/precompile_shaders/warm_processes.py:153–172 resolve_graphics_warm_dir：
当当前 pack 的 .active 缺失且根目录无 .gpr，就按 mtime 取任意 pack_*；存在 .active 时只验证目录存在，不核对文件内容 fingerprint。pipeline/prewarm.ps1:64–85 有同类逻辑。
本次从实际 Python 文件 AST 提取函数，在 tempfile.TemporaryDirectory 内建立 warm_graphics_v1/pack_0000000000000002/aaaaaaaa...gpr；请求 current.pcshp，未创建 current.pcshp.active。实际输出：
    RUNNER PACK ISOLATION REPRO: requested current.pcshp active pointer missing; returned pack_0000000000000002
    CROSS_PACK_FALLBACK_REPRODUCED = True
再写 current.pcshp.active 指向上述目录，未给当前包提供匹配 fingerprint，函数仍接受：
    ACTIVE POINTER WITHOUT FINGERPRINT VALIDATION = True
临时目录自动清理，无项目文件变更。这个复现证明选择器不能保证 pack 隔离；不证明 runtime 已使用错误 PSO（runtime 另有记录校验）。
修改：使用与 C++ PackFingerprint 一致的契约确定目录；无匹配时明确空/迁移，不能猜最近目录。对同名不同内容、不同路径同名、缺失/损坏 active、legacy migration 进行 Python/PowerShell 对照测试。

### S-05 / V-01 [P1] GDKX 同步参数被压平：接口差异已确认，运行影响需验证

本地 SDK：Microsoft GDK/261000/xbox/include/gen9/d3d12_xs.h:15556–15567、15792–15797、21939–21945、21963–21968、27787–27811、27895–27905。SyncTopOfPipeX / SyncBottomOfPipeX 的四个参数分别为 SyncFlags、ControlFlags、BaseAddress、SizeInBytes；Signal2X 带可选 bottom/top sync 参数指针，WaitX 带可选 top sync 参数；ResourceBarrierX 返回 bottom/top sync 与 supplemental actions。SDK 明确支持限定地址范围，并建议非空地址时使用实际资源尺寸。

源码：core/d3d12_xs_cmdlist_core.cpp:2099 VTablePipelineSyncX 将两种同步统一成全局 UAV barrier，并调用 MarkAllActiveSourcesWritten，不使用四个参数；core/cmdlist/cmdlist_barriers_queries.cpp:2709 VTableResourceBarrierX0x460 接受 PREVENT_PIPELINE_SYNC 但仍走普通 ResourceBarrierX、清零 summary，其他 sharedFlags 直接 E_NOTIMPL；core/queue_state/queue_exec_present.cpp:2848 Signal2X、:2877 WaitX 直接转发普通 Signal/Wait，不消费 sync params。故参数未消费、范围/阶段区分丢失以及额外全局失效是已确定的 S 级实现差异，不再仅作为推测。普通 D3D12 同步是否足以覆盖实际 producer/consumer、是否存在错误或冗余开销，按实际调用和 GPU oracle 判定；不能仅凭 SDK 参数差异认定画面根因。

队列调度也已核实：SDK :12367–12373 的 D3D12XBOX_COMMAND_QUEUE_DESC 含 EngineOrPipeIndex 和 QueueIndex；core/d3d12_xs_device.cpp:783–807 仅记录这两个值、固定 NORMAL priority，交由 WDDM 调度。:729–735 NativeTitleCommandType 刻意将 COMPUTE 映射到 DIRECT，注释给出的理由是 depth/color twin 需要在 dispatch 间插入 graphics draw。它不是无意义冗余；恢复异步 compute 必须先将 twin publication 的跨队列依赖完整接通。不得将 Xbox 物理 pipe index 直接当作 Windows priority。

措施：在现有入口采集真实 flags、range、调用频次及队列依赖，确认调用所需的资源可见性后映射到适当的 D3D12 barrier/fence；保留 CPU publish timeline 与 GPU retirement fence 区分。禁止直接删除全局屏障或将所有参数简单映射为全局等待。

### V-02 [P1] 新 CBV 跨线程共享：测试覆盖缺口已确认

srv_backing/srv_backing_upload.cpp:198–350，kMaxCbvMemoBytes=16384；2048 sets×2 ways×64B TLS memo=256KiB/参与线程（另有小状态）；L2 使用原子字段和 seq；首见和变更即 publishToSharedMemo。该机制已在开发中，不应重复实现。

test_binding_uma_coherency.cpp:2390 起 TestHalfViewAndCrossThreadCbvActiveSharing：主线程完成 A staging 才启动 B 并 join；修改后重复相同顺序。已确认它验证的是顺序跨线程首次读取和内容变化、以及 normal/half-view lease 隔离，不是并发 first-touch；测试只使用 256B CBV，未覆盖 16KiB 边界。设备不可用或 descriptor increment 不匹配时返回 0 并打印 SKIP，不能只用进程退出码作为全部通过的依据。

补两个线程同时首见、ring wrap、未提交 lease 保留、内容变更和不同资源身份，另测 16KiB 边界。L2 不保证并发首见必然共用 GPUVA；安全的重复分配仅作为性能缺口。实际命中收益及 lifetime 正确性需运行验证。

### S-06 / V-03 [P1] Tag Buffer fallback 与无消费者状态

scarlett_srv_backing.h:379 kTagBufferBytes=512MiB；srv_backing_upload.cpp:1194–1239 CreateZeroVramTagBuffer 优先 CreateReservedResource（不映射 tiles），失败依次尝试 L0 committed、DEFAULT committed。两个创建入口 :1248、:1271 均将 outReserved 写入 tagBufferReserved_，该字段只有两次赋值及一次 reset，没有读取者。静态确认：成功的 committed fallback 会创建宽度为512MiB的 committed buffer，实际物理驻留/进程 commit 仍取决于驱动及设备，不等于固定增加512MiB PrivateUsage。并发 GetOrCreateTagBuffer 可在锁外分别创建候选，只有胜者发布；失败路径的临时 committed 候选也可能形成瞬态峰值。

D-05 已确认是无消费者状态。建议直接把创建结果按 reserved/L0/DEFAULT 归入已有 telemetry（包括尝试/失败及实际发布、避免重复统计），不保留只写字段；若不采集，删除 outReserved 及该字段。GetOrAssignTagBufId、SelectTagBufCounterLocked 和四个 nextTagBufId 字段有生产间接消费者，不删。实机发生率、资源物理驻留、对内存峰值贡献需真实测量。

### S-08 [P1] GDKX ABI 入口签名与槽位核查（261000 x64）

基准 xbox/include/gen9/d3d12_xs.h，递归解析 SDK Function Table 内嵌基类表，按每指针8字节计算。已确认 CommandList6 SyncTopOfPipeX 0x418、SyncBottomOfPipeX 0x420、ResourceBarrierX 0x460；Queue SignalX 0xC8、GetDesc 0xE0、Signal2X 0x110、ExecuteCommandLists2X 0x118、WaitX 0x128 均与当前槽位一致。

签名差异：core/d3d12_xs_cmdlist_core.cpp:2099 VTablePipelineSyncX 返回 HRESULT，SDK 为 void；前两 flags 参数 SDK 为32位枚举，当前为 UINT64。core/queue_state/queue_exec_present.cpp:2848 Signal2X 将两个 D3D12XBOX_SYNC_PARAMS* 声明成 UINT64；:2877 WaitX 使用 const void*；:2863 GetDesc 返回结构体指针，SDK 为 void + out 指针。x64 寄存器调用形式多数兼容，不能据此认定崩溃根因；应采用精确 ABI thunk 与内部实现分层，void 入口通过 recordingStatus 记录错误，不改变槽位。S-05 单独处理参数语义。SDK Queue priority 编码在 flags 0x0F000000 中，七级优先级当前被剥离，固定 NORMAL；物理 pipe index 不等于 priority。

已抽查 x64 结构字段布局：CREATE_DEVICE_PARAMETERS 80B、COMMAND_QUEUE_DESC 16B、COMMAND_LIST_DESC 16B、SYNC_PARAMS 24B、RESOURCE_BARRIER_SUMMARY_ACTIONS 56B；CHAD XDspActivationParameters 28B、XDspCommand 32B、XDspStatus 16B；XAPU XApuConnectInputParameters 24B、XApuCommandId 24B、XApuDecodeConvertActivateCommand 56B，均与项目对应布局一致。此为静态核算，不是编译器双侧 ABI proof。已有 XMem XALLOC_ATTRIBUTES 修正、XG layout SDK oracle 不代表全接口 ABI 签收。

验收：建立独立 SDK 与 PC shim 编译单元分别提取 sizeof/alignof/offsetof、枚举、GUID、函数类型、vtable slot、导出名/ordinal；对照差异并区分有意适配、同机器 ABI 的声明差异、真实二进制错误及未实现接口。不要仅用项目自身头文件构建自证测试。SDK 版本固定 261000，保留版本标识；优先 Device/List/Queue/Resource/DescriptorHeap/Fence。

### S-09 [P0] GPU 页映射 HRESULT 丢失与 2MiB 页语义未接线

SDK gen9/d3d12_xs.h:15227–15246、21648–21654：Queue 0xF8 实际为 CopyPageMappingsBatchX，HRESULT，参数为 BatchCount、Batches、SourcePagePoolAddress、SourcePagePoolPageCount、Flags。项目 queue_exec_present.cpp:1332 FlushGpuPageTableX 对应槽位、参数宽度和返回类型正确；range/batch 布局12B/24B与SDK一致，不是槽位错位。但 :1335 直接丢弃 flags，SDK 的 NO_HAZARD=1、2MB_PAGES=2 未消费。xmem_compat.cpp:1067 XMemCompatUpdateGpuPageMappings 根本没有 flags 参数，:1169、1196、1203、1300 按固定64KiB对齐和计算字节数。如果 title 传 2MB_PAGES 且 page count 按2MiB解释，当前寻址/范围处理即不满足 SDK 页粒度；实际调用频率另测。

更直接的错误：queue_exec_present.cpp:1352–1401 缺少 xmem export 或 updateFn 返回 FALSE 时仅记录日志，最终无条件 S_OK；count>0但 ranges/gpuBase/pageCount 无效也跳过并成功。已有部分成功的 map/unmap 仍会触发 invalidation，不应丢弃这些已完成结果。修复：明确 invalid input/missing backend/partial mapping HRESULT 和实际已完成范围的发布；透传并处理页大小，NO_HAZARD 只能在验证依赖后省同步。用 SDK 形状的 64KiB/2MiB batch、部分失败、无 backend、remap/unmap、跨提交读取进行 regression。没有失败现场证据时不认定为本次画面根因。

### S-10 [P1] Page Pool 生命周期不完整

SDK :22460–22468 Device RegisterPagePoolX 0x250 返回 HANDLE，UnregisterPagePoolX 0x258 接收该 HANDLE。core/d3d12_xs_device_resources.cpp:3789–3811 RegisterAddressRangeX 将地址作为 handle 返回；ValidateScarlettAddressRange 的 HRESULT 只用于日志，即使校验失败也继续 Register。scarlett_resource_format_policy.h:1206 起 ScarlettAddressRangeTable::Register 接受空 validatedRange，在 entries_ 和 mergedCoverage_ 增加覆盖；因此未通过 CPU span 检查但对齐的地址仍可能被登记（并非所有 GPUVA 必须 CPU committed，不能机械拒绝 GPU-only pool）。Device table :2359 注册 0x250，未登记 0x258，由通用 E_NOTIMPL fallback 接管。范围表的 Contains/QueryContainingRangeEnd 被 arena residency、page directory、descriptor raw-copy 等生产链读取。确认注销未实现、覆盖不随该 SDK API 删除；实际 stale coverage 是否造成 GPU 数据问题需真实生命周期测试。应按 pool identity/handle 和重叠区间维护有效覆盖，区分已注册地址与可安全 CPU 访问地址，不把 Validate 的结果仅作日志；注销与在途 GPU retirement、remap generation 协调。

### S-11 [P1] GetFrameStatisticsX 输出语义不匹配

SDK :17616–17724、22511–22516，Device 0x288 为 GetFrameStatisticsX，返回带 Type 和 union 的 D3D12XBOX_FRAME_STATISTICS，x64 元素56B。项目 core/d3d12_xs_device.cpp:1372 GetFrameEventsX 及 scarlett_frame_timing.h:13–25、200–251 使用56B ScarlettFrameEventRecord，stride 一致但并非完整 SDK union。0x1000/0x10000 实际是 PRESENT/DISPLAY statistics type，而非 FRAME_EVENT (0x2)；项目只输出这两类、+0x18 写 originQpc 或查询时 nowQpc。SDK PRESENT 的 +0x18 为 PresentQueueTime，DISPLAY 的 +0x18 为 FlipTime；仅凭 token history 和查询时刻不能代表实际 queue/flip。其他 TypeSet 不返回记录。该问题是输出字段/测量契约不足，不是已发现 buffer 越界。应按 SDK tagged union 生成实际可获得数据，未知数据明确处理，不将诊断 fallback 伪造成真实显示时序；验证类型、容量、时间来源和 token lifetime。

### S-12 [P1] Fence 0x60 是 title-specific completion cell，而非 SDK GPUVA

SDK :18200–18205，ID3D12Fence1 slot 0x60 GetGpuAddressX(self) 返回 D3D12_GPU_VIRTUAL_ADDRESS。scarlett_fence.h:217 CompletionAddress(self,target,comparison,flags) 返回 &published_ CPU completion cell，并启用通知；额外参数在实现中未读取。源码注释表明这是现有 title 调用的定制适配。当前返回 CPU pointer 与 SDK GPUVA 语义不同，不应称为严格通用 Fence ABI。不要直接替换现有 completion cell 或删虚函数；先区分 SDK GPUVA 调用与 title 特定消费者，明确真正 GPU 可访问的 backing、同步发布和 lifetime，独立 SDK 调用验证。Resource proxy :878–928 对 0x78/0x98 的 hidden sret 适配有明确说明；保留此有意 x64 调用约定，不能只因 C++ 声明不同判定错误。

### S-13 [P1] 手写 vtable 缺失槽位使用非类型化 fallback

本轮递归展开 SDK：Device11 139 slots (0x000–0x450)、GraphicsCommandList8 150 slots (0x000–0x4A8)、CommandList6 146、Queue 38、Resource2 20、Fence1 13、DescriptorHeap 12。DescriptorHeap 项目12个槽位顺序一致（GetDesc 返回 pointer 而 SDK void+out，属于 S-08 同类签名差异）；0x58 GetSamplerBorderColorTableX 返回 UINT 的宽度正确，但目前固定0。Device 0xC0 CopyDescriptorsSimple 的 FlushDescriptorWritesX 实际参数宽度与用途一致，不能按函数名判错；0xF8 页映射签名正确（语义见 S-09）；Device 0x2B0 CreatePipelineState、0x360 GetResourceAllocationInfo2、0x3F8 CreateCommittedResource3、0x428 CreatePlacedResourceX1，以及 List 0x4A0 AllocateFromCommandAllocatorX 已确认对应。大结构 sret 的自由函数指针与 C++ member ABI 必须独立验证，不宜一律改写。

core/d3d12_xs_internal.h:461–473 FillNullVtableSlots 将所有未接槽统一指向 HRESULT(self,4个UINT_PTR)；Queue :948、List :1566、Device :1974 返回 E_NOTIMPL，List 同时标记 recordingStatus。SDK 缺失槽中包括 void 方法、不同参数数量方法及其他返回类型，不能保证 out buffer 初始化、非 HRESULT 返回值或 sret 约定正确。Device QueryInterface :342–358 声明支持 Device1–11，但大量槽位仍用该 fallback。明确例子：Queue 0x40/0x48 UpdateTileMappings/CopyTileMappings、0x98 GetClockCalibration、0xD0/0xD8 TLB/Kickoff、0xE8/0xF0 Copy/ClearPageMappings；List 0x228 FlushPipelineX、0x448/0x450 Write32/64BitValueBottomOfPipe2X 未接；List 0x490 Barrier 已在 cmdlist_core.cpp:2598 接入 BarrierX，不列为缺失（不同 list table 分支仍需分别验证）。这不是所有槽位实现失败的运行证据。应生成 SDK 准确类型的 fail-closed thunk，按支持的接口及 feature 能力公布，保留已有特殊 title/pool/standard view 分支；对无消费者的接口先提供正确失败语义，不盲目实现全部 GPU 功能。

本轮 ABI 自动扫描为头文件文本解析、逐槽候选核验，非 compiler AST。扫描覆盖 SDK 7 种核心接口表（包含 List6/8 两级），项目 Device 初始化含 positional entries、List 有多种条件分支，不能将单一 regex 命中数当作实现数量或覆盖率。未完成所有 DLL 导出 ordinal、每个 enum/结构、所有接口签名的独立编译对照。

## 3. 已有确定引用证据的冗余清单

下列为当前工作区文本级、非虚接口内部的已确认无实际消费者项；执行删除时重新检查 HEAD、宏/字符串、导出和所有引用，运行对应测试。无读者的标量/原子计数并不等于其整个业务链无用。不得删除有 RAII 生命周期副作用的对象。

| ID | 代码位置 | 证据 | 处理 |
|---|---|---|---|
| D-01 | d3d12_xs/scarlett_gpu_written_tracker.h:195–197,227,298,550,686 | OwnershipEpoch 仅 getter 自身；ownershipEpoch_ 3次 fetch_add、唯一 load 在未调用 getter；实际 refresh 读 CpuReclaimEpoch | 删除 getter、字段、三处更新；保留实际 ownership 清除/发布和 CpuReclaimEpoch |
| D-02 | core/uma/uma_buffer_refresh_state.cpp:1113；uma_buffer_refresh_internal.h:706 | HashZeroPage64k 仅声明+定义 | 删除两处，保留其他实际 Hash 路径 |
| D-03 | memory/scarlett_write_watch_journal.h:237–245,287,310,324,337；cpp:478–483,682,684,1251,1317–1363 | ComputeFaultStripeMask / FaultStripeEpochSum / PageFaultEpoch / HasFaultOverlapSince 仅声明定义；faultStripes_ 只在 BumpFaultStripeForPage 更新及无调用查询读取；64 stripe×64B 对齐 | 删除无消费者的四个查询及仅为其服务的 stripe 状态、三处 bump；确认保留 FaultLogRing、全局/实际 disarm/fault epoch 和 peer publish，不删除仍服务活跃逻辑的部分 |
| D-04 | scarlett_srv_decode.h 全文件；core/d3d12_xs_device_resources.cpp:4 | namespace pc_compat::scarlett_srv 的 DecodeArgument 无入口，DecodeStructuredBuffer 仅由其调用；仅 include 该头；实际 decode 在 srv_backing_decode.cpp | 删除旧头和 include；不影响实际 resolver |
| D-05 | scarlett_srv_backing.h:614；srv_backing_upload.cpp:1252,1278；srv_backing_uma_texture.cpp:1362 | tagBufferReserved_ 仅写入 true/false、重置，无读取 | 见 S-06：现有 telemetry 消费创建结果，或删除字段、赋值及无消费者的 outReserved |
| D-06 | scarlett_srv_backing.h:664；srv_backing_uma_texture.cpp:390,1191,1241,1355,1640,2005；srv_backing_upload.cpp:833,1041,1137 | liveCommittedUmaTextureBytes_ 9处 store，无 load/消费者；维护 umaTextureBytes_ + retiredTextureBytes_ 的重复统计 | 删除写入和字段，保留真实 VRAM/retire 计数；如需要此统计，使用唯一已有权威值而非第二份 |
| D-07 | xmem/xmem_state.cpp:37,94,101 | g_fastPoolCount 全局原子只有两处 store，无 load；g_fastPoolActiveMask/min/max/topologyGen 另有消费者 | 删除 g_fastPoolCount 与两处 store；本地 count 用于分支，不能一并盲删 |
| D-08 | descriptors/descriptor_heaps.cpp:316；scarlett_descriptor_bridge.h:1300 | nullHeapCount_ 只有默认初始化和赋值 | 删除标量；nullHeap_ 与 nullRawHeap_ 是 ComPtr，有生命周期副作用，不按无读取删除 |
| D-09 | translated/translated_ambient_pass.cpp:284 | HLSL IsFiniteFloat 仅定义，无调用 | 删除 helper，验证编译；不改 Ambient 算法 |
| D-10 | memory/scarlett_memory_domains.h:145 | ScarlettXMemRegionMetadata::HasAny 仅定义，无生产或测试调用 | 已确认无消费者；S-01 接线需要时再使用，否则删 getter，不删 metadata 结构 |
| D-11 | common/pc_compat_config.h:931 ReloadRuntimeConfig；common/srw_lock.h:19 try_lock_shared | ReloadRuntimeConfig 仅定义、无仓内消费者；SrwLock 作为 shared mutex 包装实际广泛使用，try_lock_shared 无显式调用 | ReloadRuntimeConfig 属未接线的 reload 功能，可删除或接入真实入口；try_lock_shared 保留 SharedLockable 接口契约，不作为热路径冗余 |
| D-12 | scarlett_gpu_shared_memory.h:1406 LastNativeDiagnostics、1419 HeapMemoryPool | 两 getter 无消费者；LastNativeOpenHr、NativeFailureReason、HeapCpuPageProperty、IsHeapWriteCombined、IsHeapCpuReadbackSafe 均有测试消费者 | 已确认两 getter 冗余，接线 S-02 时选一个权威诊断接口；不删实际诊断结构或测试使用的字段 |

D-03 二次引用核查：四个查询只见声明/定义；faultStripes_ 仅由 BumpFaultStripeForPage 更新及无调用查询读取。FaultLogRing 在 cpp:1398 与 :1456 有不同读取路径，必须保留仍有消费者的 ring、发布及 disarm epoch；删除 stripe 不等于删除 ring。
未删除：originalRoot_ ComPtr、strides_ ComPtr、immediatePendingStaging_/Destination_ ComPtr、cpuMirrorStore_ unique_ptr、g_nextAsyncQueueSerial.fetch_add 的返回值等。即使词频低也有所有权或间接读用途。虚函数 GetComputeDesc、SetPageCallback、CompletionAddress、GetPlacementDescX、Get/SetValidationFlagsX、GetProtectedResourceSession 属于 ABI，不是死代码。FFX control 头的 Query/SetResolutionScale、SetQualityPresetLive 当前无文本调用者，可能是外部公开接口，不能仅靠内部词频判断删除。

## 4. 全模块审计与处理边界

以下覆盖全部模块；没有实际失败或确定冗余证据的模块不安排强制重构。历史 STATUS_MATRIX.md 为历史通过记录，非 11:16 build 的实测。

| 模块 | 已核实源码/证据 | 判定与行动 |
|---|---|---|
| d3d12_xs core/device | device_resources.cpp:2998、device_pso_creation.cpp、ResourceRegistry | S-01；保持资源身份与生命周期、实际 native 创建回退 |
| d3d12_xs descriptors/binding | R-01 / D-08 / V-02 | P0，宽表复用、CBV 和生命周期；现有 Agent 已接入 Half View 等，等待同构建验证 |
| d3d12_xs translated/compute/material | M-03，PSO ready 全部成功，shader lookup 5 unique miss；Ambient HLSL helper D-09 | P0 输出验证，不因编译成功认定 GPU 结果正确；实际 producer/consumer 追踪 |
| d3d12_xs core/uma、memory | M-01/02、S-01/02、D-01/02/03 | P0/P1，唯一权威脏页、mapping identity、ownership；按有效页归因 |
| d3d12_xs srv_backing/view_reconcile/uma_upload | D-04/05/06、S-06/V-03；最新 report depth twin fail0、RTV mismatch0 | 不重写已验证 format/alias；追踪真实资源版本与 transfer；tag backing 测量 |
| d3d12_xs cmdlist/queue_state | R-02、S-03/04/05、V-01 | 修复真实等待和生命周期，保留必要的 CPU publish/GPU retirement 区分 |
| d3d12_xs Present/overlay | 最新 frame_stats_3d_wait pres_call_avg=0.46ms、wait=0 | 当前非主瓶颈。验收分辨率、HDR、双 plane，不扩大重构 |
| xmem | 9d0aa95；xmem_compat.cpp:1751；xmem_state.cpp:37/94/101；xmem_physical.cpp:843/953 | D-07、S-01。XMemFreePhysicalPages 已见 BumpMappingGeneration，XMemTransientSplitVeh xmem_state.cpp:544–556 已保存恢复 LastError；历史待办不可直接重复。按 section/pfn/alias 归因，验证映射代际 |
| xg_xs | common/rdna2_layout_core.h；xg_xs/README.md 明确 1D tiled、部分 video layout 等覆盖边界；ordinaryPattern2D/3D 已删 | 保留唯一布局方程，按实际使用格式跑 SDK oracle、GPU Readback，未支持接口不等同实际错误 |
| xcrdapi | xcrdapi_decompress.cpp:617 注释及失败路径，正常模式不应伪造 neutral；:632–636 已有 decoded/neutral/fail/bytes/time Trace；最新游戏报告没有完整统计 | V：先采真实文件/BCPack/Zlib 输出、完成通知、alias 传播；不要根据缺材质直接归因解压 |
| host | host/exe_loader.cpp、static_tls.cpp、title_identity.cpp、PE/context fixtures；ARCHITECTURE.md hosted contract | 未取得新实际失败；保留 PE/TLS/identity，比较 hosted vs standalone 和回归退出传播 |
| cpu_isa_compat | cpu_isa_compat.cpp/.h/test.cpp，README 指令兼容列表；历史专项验证 | 无新增热点证据；只按实际非法指令/热补丁日志定位，不创建新模拟器 |
| audio_backend | acp_shape_backend.cpp:63–174，chad_xdsp_backend.cpp:378–410 | 下述 S-07/D-13 音频接口语义；混音/解码历史测试，非当前 GPU 主瓶颈 |
| acphal | acphal_shape.cpp:228,259,1054,1078,1120,1126 E_NOTIMPL；历史 acphal/desktop tests | S-07 已确认堆初始化契约差异；未支持命令不直接视为缺陷，检查游戏调用和真实音频。已清理 cmdHead_ |
| chad | chad.cpp，chad_abi.h，audio_backend/chad_xdsp_backend.cpp | S-07/D-13；Stream Limit 已有实现，内部 queueDepth/flags 冗余，session channel limit 未接线 |
| xapu | xapu.cpp:1069,1089,1177,1297；test.cpp:151,173,210,265,278 明确负向 E_NOTIMPL/silence | 既有错误行为有专项断言；不将 fail-closed 代码当死代码 |
| xaudio2_9 | xaudio2_9_shim.cpp、README.md 系统转发、48kHz fallback、timer | 保留实际转发/采样率，检查 timer 生命周期和真实输出；无本轮失败证据 |
| xgameruntime | xgameruntime.cpp:283–345 对未知接口缺 native 时 E_NOTIMPL；xgr_system.cpp:258 GetProcessAffinityMask | 未发现实测热点，不能不加失效规则缓存 affinity（可动态变化）；按 XAsync、User、Save 等真实调用回归 |
| gameinput | gameinput.cpp:1101–1126 Haptic/Raw Device 等 E_NOTIMPL，现有 gameinput_test | 功能覆盖边界，不宣称是输入错误；真实需求再补 |
| amd_fidelityfx_xbox | ffx_xbox_runtime.cpp、ffx_xbox_control.h、common/scarlett_native_unwrap.h | 真实 Upscaler Off，不能证明 FSR 参与当前瓶颈；On/Off 与 native pass lifetime 回归 |
| common | rdna2_layout_core、runtime_context、title_hooks_abi、config、srw_lock | 保留共享协议/模板；D-11：reload 无消费者，保留 SharedLockable 契约 |
| tools/build | build_all.ps1、ModuleBuildCommon、Ninja 审计，STATUS_MATRIX 历史 | 更新真实测试清单和导出数；不并行启动构建 |
| vicebox | Title Hooks / Launcher / Rust Transcoder；PCSH 格式契约 | 维持独立边界；根据 shader hash/输出证据选择修复，不盲移参考 translator |
| boxpcxs-runner | R-03、run.ps1:493–498 strict checks 参数；telemetry_analysis、passive playtest | 确定 pack identity，完善同版本证据记录、skip 与失败判定 |
| xbox-voxel-demo | 现有 deterministic workload、PC/Xbox 对照 | 保持现有工作量，只有实际失败才加最小复现 |
| xbox-voxel-demo-runner | runner-manifest.json:75–102 modes/probes/checks；六轮 18 个结构化验证 | 保留原生PC/Cold/Warm strict，运行输出不能替代游戏视觉验收 |

### S-07 / D-13 [P2] 音频 ABI 差异及内部无消费者状态（原 V-04）

GDKX 261000 xbox/include/apu.h:65–93 明确 APU 堆是进程生命周期内的单个堆；先调用其他 ACP/APU API 会隐式创建默认64MB cached及约1MB noncached堆，随后 ApuCreateHeap 应报告 APU_E_HEAP_ALREADY_ALLOCATED；cached size 为0无效，noncached size 为0使用默认值。:98–122 规定 ApuAlloc 的 alignment=0 无效。不是单纯的 budget hint。

生产链 acphal/acphal.cpp:301–305 -> acphal/acphal_heap.cpp:17–89 ApuHeapManager::CreateHeap，已实现真实 cached/noncached segments，但允许 cached=0默认、重复创建扩容并返回 S_OK；Alloc :91–166 允许 alignment=0并自动增长 segments。acphal/test.cpp:90–91 甚至断言连续两次 CreateHeap 成功。acphal/acphal_internal.h:27–28 的默认 noncached 大小为16MiB，而 SDK 描述约1MB。因此初始化、重复创建、零对齐以及默认 noncached 容量差异已确定（S），自动增长是否必须禁止另需 SDK 行为对照；不能只修改测试后端。修复应保持默认堆、地址别名和 ACP context 生命周期，更新与 SDK 相反的现有测试，并验证真实调用。

独立的 audio_backend/src/acp_shape_backend.cpp:64–174 CreateHeap 仅保存 cachedHeapBudget_/nonCachedHeapBudget_，ApuAlloc/ApuFree 更新 cachedHeapUsed_/nonCachedHeapUsed_，没有预算读取/限额判断；生产 AcpHal ApuCreateHeap 并不调用这一 CreateHeap（后端该函数仅测试直接调用）。四个内部字段没有业务消费者，used 的饱和减法仅自读自写，属于 D-13 候选清理；保留有消费者的分配记录及所有权检查，不用后端死计数冒充 SDK heap 约束。先统一真实 heap 权威，再删测试后端重复预算。

GDKX mf_x/xdspaudio.h:145–177 的 XDspConnectWithMaximumStreamLimit 参数是 aggregateImpulseResponseInSeconds、maximumStreamCount、maximumChannelCount，不是 queueDepth/flags。chad/chad.cpp:276 内部 Connect 固定传 XDSP_COMMAND_RING_CAPACITY=256、flags=0；audio_backend/src/chad_xdsp_backend.cpp:383–404 校验 queueDepth 后仅存 queueDepth_/flags_，实际 CommandRecord ring 容量始终为 kXDspCommandRingCapacity=256（header:127、cpp:1057）。因此两字段是内部无消费者状态，非缺失的 GDKX queueDepth/flags ABI。可清理其存储，若收敛参数则同步内部测试调用及校验，不能把公开的 SDK 参数一并删掉。

新增 S 级差异：chad/chad.cpp:296–345 对 maximumChannelCount 仅校验1/2，未存入 XDspSession；aggregateImpulseResponseInSeconds 仅用于日志；:400–454 Activate 依据通用 kMaxMixChannels 而不是 session maximumChannelCount，maximumStreamCount 则真实限制 activeStreamCount。SDK :156–162 明确 aggregateImpulseResponseInSeconds 是同时激活的所有 IR 总时长，Convolution 时须大于0，否则须为0；maximumChannelCount=1/2 对应 mono/stereo；:19 定义 XDSP_E_MAX_AGGREGATE_IMPULSE_RESPONSE_EXCEEDED。当前实现允许通用 kMaxMixChannels=8，且没有 session IR 预算状态，确定缺失这些约束。maximumStreamCount 超限错误已有正确别名 XDSP_E_STREAM_LIMIT_REACHED=XDSP_E_NO_DEVICE_RESOURCES，不重复修改。应保存 session 限制、验证 Activate 通道/IR 总预算、释放时返还预算；具体 IR 长度换算和失败顺序按 SDK 对照测试确定。未证明音频问题与当前 GPU 瓶颈有关。

## 5. 已有测试与版本证据

六轮 UMA-heavy-stress 目录：
xbox-voxel-demo-runner/results/20261203-100415-960、100424-054、100431-921、100934-452、100942-886、100951-356。
读取每个 report.md：PC、xbox-cold、xbox-warm 各 3 个 Validation: passed=True，共18项结构化验证，配置 Performance、XSS、60 frames、dispatches4、present=false、streaming=false、reflection enabled、memory_audit_disabled=True。Warm median 分别 7.356/7.661/7.437/7.733/7.470/7.442 ms；对应峰值 private639.1/640.7/648.7/629.8/652.7/652.4 MiB。
Runtime git=39131c55ef02 dirty=True；Target=16586af78df1 clean。不能把这些结果视作后来 a2076a9 工作区、11:16 DLL 的测试签收。部分构建 exe 11:14–11:16 更新，只说明文件存在。未找到该构建的完整单测通过日志；不得用 STATUS_MATRIX 历史通过替代。
本次只新增 R-03 纯 CPU 复现。其余 GPU/运行验证是读取已有证据，不是本次重新执行。

## 6. 开发任务清单（按依赖执行）

### A. 固化证据（P0）
- 实机报告必须记录实际加载 DLL/Host/XMem/PCSH SHA256、各仓 commit/dirty、驱动、配置、PSO 目录指纹、场景和输入序列。
- 固定同版本/同缓存状态做三轮，记录工作量、失败点、数据正确性；禁止用不同游戏推进程度的 150s 比较作为单因素收益。
- 明确最后采样时间和终止原因，保留详细 HRESULT 与失败时池状态。
- 先更新 STATUS_MATRIX（新 placement policy 测试和 metadata export 已新增，旧12项/24 exports 文档不能作当前保证）。

### B. 真实正确性（P0）
- R-01：完成在途 Half View/CBV/ActiveLease 优化，基于失败现场判断碎片、容量、持有时间或内容共享；不要用更大的 pool、跳过/降低同步替代修复。
- 实机定位第一个不正确的输出：Storage→XMem→Layout/Backing→Descriptor→Compute/Graphics Producer→Consumer→RT→Present。使用 shader identity/实际绑定/资源版本及精确输出验证。
- R-02、S-04：同步等待/外部 native 生命周期最小测试；修复真实异常退出。保留正确性优先于 FPS。
- R-03：Pack 目录选择复现先写 regression，再统一定位算法，验证 legacy 迁移和同名 pack。

### C. 内存接线与归因（P0）
- S-01/02：现有 Placement Decision 接入真实 Metadata，统一资源用途/权限/硬件能力/预算，完整区间校验；实机共享统计、失败回退。
- M-02/V-03：统计 arena CPU mirror、section commit、tag fallback、资源镜像、PSO/驱动；物理身份去重。基于同 workload 的内存曲线确认哪一类减少，而不是加总 DXGI 与进程指标。
- 已被统一策略完整接管的旧判断才删除。

### D. 热路径收敛（P1）
- M-01：按实际 WW 调用、独占锁、内容版本、同一表/同一物理 span 重复扫描逐项优化。保持 GDKX 语义、GPU written 与 CPU reclaim 区分。
- Arena 按实际页利用和长期持有减少冗余 backing、避免重复 refresh；保留初次/部分更新、PFN remap、GPU/CPU merge/readback。
- S-05/V-01：SDK 参数未消费已确认；局部同步替代保守全局同步必须有真实调用及回归。
- S-03：修复 diagnostic payload data race，不改变同步时序来掩盖故障。
- S-08/S-13：建立独立 SDK ABI 清单与签名准确的 thunk，区分有意 sret/特殊 title adapter，不再用通用 HRESULT fallback 自证 ABI；S-12 Fence 双语义先证明消费者和 GPU backing。
- S-09/S-10：优先页映射错误传播、页粒度与注册/注销生命周期；S-11 frame statistics 使用 SDK union 和真实时间来源。

### E. 冗余清理贯穿每阶段（P1/P2）
- D-01/02/03/04/06/07/08/09 经最新引用复核后独立删除。
- D-05、D-10、D-12 已确认无消费者，按现有 telemetry/Metadata 接线决定保留单一入口或删；D-11 保留 SharedLockable 契约，D-13 清理内部无效音频状态；S-07 先修生产 APU/XDSP ABI 差异。
- 审计重复 texture digest/placement/cache/registry/retention，但当前没有证据证明所有这些缓存等价，不将其列为已确认死代码。通过命中率、版本权威、实际持有容量及替代调用证明，再删除。
- 禁止删除未被直接引用的 COM/RAII owner、虚函数、导出、ABI padding、shader 变体。保留 6 次历史独立 cleanup 成果，不重复修改已删符号。

### F. 全模块回归（P2，发现实错即提级）
- XG SDK 对照、CPU/GPU tile/detile、mip tail，XCRDAPI 实际资产 decode/notify，XMem mapping/alias/demand commit。
- Host PE/TLS/identity、CPU ISA 寄存器及 flags、Audio decoder/mixer/queue、XGameRuntime XAsync/Save、GameInput、FFX native unwrap/On-Off。
- 已稳定模块只维护已有测试和确证问题，不要求代码量固定下降，不扩写 Demo。

## 7. 验收门槛

1. 同一构建通过完整模块 suite、所有现有 D3D12 unit/integration（包含新增 placement policy）、现有 16 模式/3 probes，PC/Cold/Warm 精确验证。受设备不支持而 SKIP 需单列，不能算 PASS。
2. 游戏固定场景 150s 至少3轮异常 skip=0、错误 table OOM=0、资源输出完整；之后 300s 和600s 验证，不把 Runner 主动终止解释为游戏崩溃。
3. 画面、材质、光照、模型和计算输出需真实验收；Ambient/RT/FSR 独立控制变量，不认定单一模块是根因。
4. 性能阶段目标（建议而非已证可达）：在同工作量下 compute 450→≤350us，再评估≤250us；tblUma 201→≤150us，再评估≤80us；slotMem94→≤70us，再评估≤40us；bindless37→≤25us。记录 P95/CPU time/实测工作量，而非只报告单次最快值。
5. PrivateUsage 从19.27GiB实际峰值，首先与18.41GiB Stage1参考对照；只有内存归因、相同工作量与资源完整性同时满足才认可下降。GPU busy 是辅助，不以无意义工作抬高。
6. 每一项记录 issue ID、复现、根因、改动、旧代码删除、同版测试、实测变化、未覆盖语义；独立提交。更新 ARCHITECTURE/STATUS_MATRIX/DEVELOPMENT_AUDIT。

## 8. 结论与当前限制

确定优先级最高的是实际 descriptor skip 和资源输出完整性，而非再增加新管理层。已确认 Metadata 接线缺口、只在测试消费的共享堆遥测、诊断并发问题、PrivateData 替换失败原子性、Runner pack 目录选择复现，以及多个具备直接引用证据的无消费者状态。二次核查另确认 GDKX 同步参数压平与队列映射边界（S-05）、Tag Buffer 创建分支及只写状态（S-06）、APU/XDSP ABI 差异（S-07）及内部音频冗余（D-13）。静态可判定项已升级为确定结论，发生率、运行正确性与收益仍以真实测试为验收依据。多个原先候选已随在途开发改变，本文以当前观察更新（例如 PrivateData 已改为 Wrapper 权威、Half View 已开始参与共享、XMem LastError/MappingGeneration 已有处理），不得用旧报告重复重写。
全量文本扫描和重点人工阅读不是逐行完整语义审计，未阅读全部第三方/参考代码，也没有完整新构建测试或游戏视觉比对。本报告不将未验证的猜测列为实机根因。工作区持续变化，执行修复之前应按符号重新核对。

## 9. Agent 6 独立集成验收（2026-12-03）

以下状态针对独立集成分支 `audit/integration`，HEAD `7923222`，基准 `fdf53f1`。五个分支的合并和验证记录保存在现行 ABI 文档。 [D3D12 集成证据](../D3D12_ABI_AUDIT_261000.md#2026-12-03-isolated-integration-evidence) · [平台集成证据](../PLATFORM_ABI_AUDIT_20261203.md#2026-12-03-isolated-integration-evidence)

- S-01/S-02：XMem 元数据进入生产资源域判定，InPlace 导入与回退进入生产遥测；实机内存归因待测。
- S-03/S-04：6475b2d 修正 timeout 快照并发访问和 PrivateData 替换失败原子性；D3D12 完整回归通过，专项故障注入待补。
- S-05：同步 ABI 改善，但非零 queue sync/flush flags 目前返回 E_NOTIMPL，list sync 仍是保守 UAV barrier。真实 flags、缓存可见性及 GPU 阶段语义是实机发布阻塞项。
- S-06：合并冲突已解决，保留 Tag Buffer 串行创建和引用保护，删除陈旧创建路径及无消费者持久状态。
- S-07/S-08：音频软件回归与独立 SDK ABI probe 通过；硬件行为及完整接口覆盖待验证。
- S-09/S-10：页映射 V2、范围/flags、错误传播、Page Pool 注销及句柄生命周期接线完成，NO_HAZARD 保守同步，实机验证待做。
- S-11/S-12/S-13：已补 typed frame stats / typed fallback，真实硬件统计、Fence GPUVA、未实现 GPU 功能仍开放；root staging 仍为32而非SDK 128。
- D-01–D-13：五个 Agent 的冗余清理已集成。
- cc36466：恢复显式 GameUI/Package/Accessibility mock、初始化兼容回退和相关配置开关；网络注册使用正确的 SDK 槽位及 token 生命周期；保留真实 XAsync 完成与严格 ABI。未恢复未知 IID 泛成功、无效/已消费存档结果及证书验证伪成功。
- 343525d：修复总构建脚本漏跑 XCRDAPI 回归的问题。

集成后 D3D12 完整构建及13个测试通过两轮；XMem/XG/XCRDAPI/XGR/音频/GameInput/FidelityFX/Host 与独立图形、内存、音频 SDK ABI 检查通过。CPU ISA 首次访问冲突 0xC0000005，独立重跑通过，仍需定位间歇性故障。14 个运行时产物已 staging 到独立 Worktree 的 bin。git diff --check 通过，集成工作区干净。未启动真实游戏、未进行外部 uma-heavy-stress 或性能 A/B；R-01/R-02/R-03/V-02 仍开放。不得将此次模块回归等同于完整实机验收，也不应直接部署到 main。

## 10. 集成后明细复审（2026-12-03 14:19 起）

基准更新为 main 075ec75（已包含 7923222 集成提交以及 7efa27c CPU ISA 动态 patch、b051b86 APU heap 64KiB 容量对齐、075ec75 DriverHintX 保守同步放宽修复）。原集成 Worktree 已删除，当前 main 与 origin/main 一致且源码工作区干净。以下是新一轮源码/GDKX 静态证据，不重复认领此前修复，不修改生产源码，不新增测试通过声明。

### S-14 [P0] GameSave 容器事务不原子，文件错误传播不足

GDKX XGameSave.h:28–34 要求容器的 blob 更新/删除作为整体原子提交，任一部分失败则整体失败。xgameruntime/xgr_gamesave_storage.cpp:516–555 CommitUpdateToDisk 按 opOrder 逐个 DeleteFileW 或 WriteFileAtomically，遇到后续失败直接返回，已修改的 blob 不回滚。:551 忽略 WriteContainerMeta 的 bool 返回值（:214–225 确认它实际返回 WriteFileAtomically 的结果）。:114–156 WriteFileAtomically 只保证单文件替换；:144 未检查 FlushFileBuffers，失败清理的 CloseHandle/DeleteFileW 之后才由上层 GetLastError 取错误，原错误没有显式保存；短写也未设置明确错误。修复：同一容器的完整事务/版本化提交点，失败回滚及崩溃恢复，保留原始 I/O HRESULT；测试第二个 blob 写失败、删除失败、metadata 失败、磁盘满、进程中断后重开，校验整组数据一致性。不要在真实存档目录做故障注入。

### S-15 [P1] GameSave 异步启动失败前已经产生副作用

xgr_gamesave.cpp:28–49 先创建 provider、StoreAsyncResult，再 ScheduleAsyncCompletion；:169–188 先 DeleteContainerOnDisk 再开始 XAsync。xgr_gamesave_blobs.cpp:334–365 先 CommitUpdateToDisk 再 ScheduleAsyncCompletion。xgr_async.cpp:172–195 的 native XAsyncBegin 可失败，并直接返回 HRESULT，未清理上述结果、provider 或已发生的文件副作用；复用仍在使用的 async block 是可构造的失败路径。建议将有副作用的工作放入已成功注册的 XAsync 生命周期，失败无副作用；handle 使用 RAII，正常取消/完成/领取均回收对应所有权。无需恢复任意结果成功 mock。

### S-16 [P1] Async Result 所有权与类型不完整，粗暴清空表

xgr_gamesave_internal.h:103–117 GameSaveAsyncResult 没有 operation kind/generation，asyncResults 以裸 XAsyncBlock 地址为唯一键；storage.cpp:419–440 insert_or_assign 覆盖旧结果，size>4096 时 clear 整个表，TakeAsyncResult 不检查操作类型。gamesave.cpp:52–73/148–162/191–198 以及 blobs.cpp:164–218/368–382 的不同 Result 消费同一个表。错误 Result 调用能取走另一个操作结果；未领取 provider 的裸 handle 仍在 providers 集合，清表不会删除它；未领取的 payload 没有与 XAsync Cleanup/Cancel 生命周期绑定。XAsync.h:63–68 还说明无 payload 操作无需调用 Result。修复：按 operation identity、generation 和明确 ownership 绑定 native XAsync provider context，正确实现 GetResult/Cleanup/Cancel，保留 buffer-too-small 重试；边界容量应拒绝新请求而非清空旧请求。测试错类型读取不消费、重复 block Begin 失败不覆盖、完成不领取、取消、容量耗尽和真实 handle 释放。

### S-17 [P1] GameSave 配额与 SDK 限制只报告不执行

SDK XGameSave.h:24,42–53：默认每 provider 256MB，configuration ID 65、container name 256、display name 128、blob name 65、单 blob 16MiB，定义 E_GS_UPDATE_TOO_BIG / E_GS_QUOTA_EXCEEDED。xgr_gamesave_blobs.cpp:262–287 只检查非空 blob name/data、handle、submitted，直接复制 byteCount，没有上述 blob 上限；storage.cpp:410–417 计算剩余 quota，但 CommitUpdateToDisk 不作提交后配额预测或拒绝。应按替换、删除、增加的净字节计算事务，使用 SDK 限制/错误码，保留正常 local save mock；测试16MiB边界、覆盖旧文件与删除释放额度、超过配额无副作用。

### S-18 [P1] Root Parameter index 32–127 在内部被丢弃

SDK gen9/d3d12_xs.h:12237 D3D12XBOX_ROOT_PARAMETER_MAX_INDEX=127，:18759 起接口按该范围标注；标准 D3D12_MAX_ROOT_COST=64 是另一个限制，不能混同。scarlett_compute_binding.h:372–415 StagedRootConstants kMaxParams=32，Stage 越界直接 return，常量数据也被截断至64 DWORD；:494 kMaxRootTables=32。core/binding/compute_recording.cpp:455–512 descriptor/constant/root VA staging 对 >=32 的索引不报告失败；:569–571 legacy compute 对 >32 params 拒绝 dispatch。应统一逻辑 title index 到 PC translated root mapping，分别核对 graphics/compute/indirect 路径，不机械扩大所有二维数组；覆盖31/32/63/127及合法 PC root cost，证明无静默丢绑定。当前已观察游戏跳过为0的报告不能证明所有 root 边界覆盖。

### S-19 [P1] GameUI headless mock 仍使用启发式 async 识别

xgr_async.cpp:58–110 LooksLikeAsyncBlock 仅接受 callback 指向 title image 的块，CompleteUiCall 扫前四个参数，未识别则 S_OK，不执行 native XAsyncBegin/Complete。SDK XAsync.h:51–54 callback 为可选；XGameUI.h:25–38 等为已知 typed async/result 接口，合法 polling-only block（callback=null）会漏掉；callback 位于其他合法模块也被排除，VirtualQuery 与实际读取之间存在竞态，扫描普通参数存在误识别风险。恢复 mock 的目的应保留：headless UI 应正常收敛，不重新引入 blanket E_NOTIMPL。按 SDK 静态 dispatch 逐槽建立 typed mock，明确各 Result 的输出，使用真实 XAsync state，测试 null callback + status polling、手动 queue、正常回调、UI_ABORT 开关。不要将当前启发式称为 ABI 完整实现。

### S-20 [P1] GameSave provider identity 与初始化失败处理不完整

xgr_gamesave.cpp:10–49 忽略 requestingUser；storage.cpp:68–85/558–570 所有 provider 共用 PC_COMPAT_GAMESAVE_DIR 或固定 temp 根目录，scid 仅写入 handle 的 string 字段（仓库无其他语义消费者）。create_directories 的 error_code 被忽略；不验证目录真实可用就返回 provider。多个 SCID/用户可落到同一 container 名，互相覆盖。修复：明确 local mock 的用户/SCID namespace，支持已有单 title 存档的可控迁移，初始化目录失败明确返回错误，保留默认本地存储能力。测试不同用户/SCID 同名容器隔离、不可写目录、初始化失败。scid 不应简单当死字段删除，应用作命名空间依据。

### M-04 [P2] Page Pool 注册表重复构建 coverage

scarlett_resource_format_policy.h:1217–1267 Register 在 mutex 内复制整个 mergedCoverage_ 再合并；Unregister 遍历所有 entries_ 重建 std::map；优点是异常安全及重叠注册正确，缺点是多段注册的累计开销，注销最坏需遍历全表并重新分配。保留 rollback 与 generation 语义。先测真实注册数量、重叠度、频率、锁等待、分配量，再考虑按区间引用计数的增量更新；当前没有证据表明它是主要热路径，不宜为减少代码行数破坏生命周期正确性。

### 实机记录补充（既有日志，不是本轮新跑）

vicebox/runner/build/20261203-055800-618-passive/report.txt 的145.18s遥测：csRecorded=316160，csSkipped/gfxSkip/indSkip=0，descriptor peakUsed=85805/262144，pressureDrainCalls=0；3D平均1297.20ms（约0.77 FPS）、GPU busy=13.4%，compute CPU phase 118336.36ms/316160≈374.3us/dispatch。playtest_report.json private_commit_mb 峰值19476.496MiB（约19.02GiB）。InPlace 实际导入162个、10616832B（10.125MiB）、fallbacks=0，证明生产接线已生效但覆盖量尚小。verify_bvh_off_ambient_on/report.txt：3D平均1269.54ms，cs/gfx/ind skip均0、descriptor峰值72405；verify_bvh_off_ab/report.txt：平均1307.40ms，indSkip=13、gfxNoOv=21、descriptor峰值93167。日志版本与配置/工作量尚未逐项绑定到075ec75，不能作受控性能A/B或宣布R-01/R-02完全关闭。可确认多个采样窗口描述符压力已有改善，性能和内存目标尚未实现。新发现存档/Root边界问题没有被认定为当前帧率根因。

本轮建议顺序：S-14/15/16 存档事务与异步所有权先统一；S-17/20 同步接入配额及 provider namespace；S-18 与现有 S-05/S-12 图形正确性路线并行；S-19 用 typed mock 保持 title 正常启动；M-04 在获得频率和锁开销证据后再优化。未运行新构建、故障注入或实机测试，生产源码未改动。

## 11. Batch 2 收敛后复审

基准 main 7eb5816（相对075ec75：28文件，+1810/-2466）；另有7个未提交的 Ambient/Descriptor 相关文件（+563/-44），以下区分已提交与在途实现。S-14～S-20 和 M-04 的原证据仍存在，S-05 非零同步 flags 返回 E_NOTIMPL 亦未关闭。git diff --check（提交差异和在途差异）通过。此次未执行构建、测试或更改生产文件。

### S-21 [P1 验证项] Placement 统一改变了 InPlace 选择边界

075ec75 的 CreateUmaResource 在尝试 InPlace 时明确设置 cpuWriteFrequent=true、uploadPathOnly=true、cpuReadback=isReadbackHeap；7eb5816 core/d3d12_xs_device_resources.cpp:3073–3113 改为通用 request，不设置 uploadPathOnly，inPlaceUavOptIn=false。memory/scarlett_memory_domains.cpp:718–721 对无已知 GPU-read-only metadata 的默认 buffer 设置 allowSyntheticUavFlag；:275 起 TrySelectInPlaceZeroCopy 要求该情形显式 UAV opt-in，否则拒绝。:781–796 的显式 READBACK 分支先于 InPlace 返回。结果：原来满足其他条件的 private committed/unknown metadata buffer，以及 READBACK buffer，可能不再尝试 InPlace。此收紧有保护 GPU 写能力的合理性，不能机械恢复旧 uploadPathOnly；应测试0x428实际创建入口与旧版选择矩阵，逐项报告拒绝原因及实际 bytes，检查 GPU 写回、读回安全和性能。test_placement_policy.cpp:789 只确认 READBACK 策略返回值，不能覆盖旧/新真实 import 对照。当前未测本提交实机内存影响。

### S-22 [P1 在途修改] Ambient depth fallback 缺少资源身份依据

未提交的 core/binding/cmdlist_compute_opt_state.cpp:1791–1908 TryFindAmbientDepthFallbackView 按表优先级扫描，最多每表512个槽；匹配纹理尺寸、format/plane后遇到首个带 DSV flag 的候选立即返回。相同分辨率的 scene depth、其他 pass depth、历史 depth 可同时满足条件，函数不要求与原 depth binding 的 resource identity、shader register provenance 或同一 subresource 关联。core/d3d12_xs_cmdlist_binding.cpp:1798 将其用于 ScreenProbesResolve，随后:1836 起转换被选深度资源状态。在途 test_binding_uma_coherency.cpp:1095 的测试覆盖 stencil、R32 color 和小尺寸干扰项，但只有一个同尺寸合格 depth 候选；增加两个同尺寸 DSV、交换槽顺序及真实内容 readback，要求正确身份选择；优先同 resource 的 depth-plane view 或由 PCSH 绑定信息确定的 slot，不以尺寸猜测场景深度。风险在源码可构造，但未确认实际游戏选择错误。不要覆盖正在工作的 Agent。

### S-23 [P1 既有缺陷复核] 资源创建失败后降级资源语义

core/d3d12_xs_device_resources.cpp:348–375（lazy）、3441–3464（即时）在创建失败后会去掉 UAV flag、将 MSAA sample count 改为1、最终移除全部 resource flags 再创建；这些降级并非本次首次引入。即使明确请求的 GPU 功能无法建立，后续可能收到成功和改变后的 native resource。清除 synthetic UAV flag 或可选 optimized clear 与降低真实 sample count、丢弃显式 RT/DS/UAV capability 应分别处理。要求兼容路径有明确 shadow/resolve/copy-back 证据，否则返回对应失败并保留原请求，不盲目取消必要的 title fallback。增加失败注入、GetDesc 与 view 创建一致性、MSAA/RT/DS/UAV 输出测试。当前未确认本次游戏触发这些降级。

### M-05 [P2] 统一 policy 后仍重复计算 budget

core/d3d12_xs_device_resources.cpp:269、3084 先 ComputeDynamicBudgetThresholds 判断 localVramBudgetExhausted，随后:275、3100 调 EvaluateScarlettResourcePlacement；memory/scarlett_upload_policy.h:259–272 再调用 QueryDynamicGpuUploadHeadroom，:134 再 ComputeDynamicBudgetThresholds。InPlace 失败后的:3196 还重新获取 headroom。普通/延迟创建至少重复两次快照计算，两个快照的字段可以不在同一预算时点。建议用一个已查询 headroom snapshot 同时计算 exhaustion 和 placement；保留实际重试所需刷新，不将查询数直接等同于 DXGI 调用数（已有节流）。

### D-14 [P2] InPlace 累计导入字节遥测失去消费者

7eb5816 将 inplace_heap 日志从 cmdlist_telemetry.cpp 移到 queue_exec_present.cpp:3090 起并扩展维度，旧 importedBytes/liveImportedBytes/peakImportedBytes 改为 liveMB/peakMB 等，新日志不消费累计 inPlaceHeapBytes。scarlett_gpu_shared_memory.h:755、799、854、888 仍保留累计字段、atomic fetch_add 和 snapshot load；git grep -w inPlaceHeapBytes 只命中 snapshot 声明和赋值。建议优先恢复累计字节输出（精确 bytes，不只一位小数MiB）供累计/当前/峰值独立归因；若正式废弃该指标则删除整条写读链，避免只写状态。旧日志字段兼容需考虑，当前 runner 源码搜索没有发现这些字段的专用解析器。

本轮没有发现 S-14～20 已修复的证据；Batch 2 的代码减少是真实 diff，功能回归需对最新提交重跑。近期已存在的游戏日志仍作为历史基线，不冒充7eb5816实测。
