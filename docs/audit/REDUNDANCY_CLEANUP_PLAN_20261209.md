# BoxPCXS 兼容层冗余清理计划

> 2026-12-09。审计基线为本地 main `55c781b`。清理台账保留当前仍需修改或验证的工作。渲染行为、GPU 数据正确性和性能测量归运行时审计。 [运行时审计](D3D12_RUNTIME_REWORK_20261208.md) · [历史 ID 与回执](REDUNDANCY_AUDIT_20261208.md)

## 1. 可单独清理的源码

| ID | 优先级 | 源码证据 | 清理和验收 |
| --- | --- | --- | --- |

删除前复核正式调用、导出、COM vtable、动态加载和 schema。保留实际 fallback、故障注入覆盖、cache-line padding、GPU lease 与跨队列同步。

## 2. 重复工作与生命周期

| ID | 已核对的生产边界 | 下一步 |
| --- | --- | --- |
| R01–R06 | `queue_exec_present.cpp::BuildSubmissionUmaPlan` 已统一提交时的 UMA 计划；`descriptor_tables.cpp::tryFastReuseLeaseByMutationGen` 与 table/lease 分配同时在用。Release 实机快照已有 `mutGenReuse=498190`，不能用旧文档的零命中排期。 | 复用现有 UMA、Descriptor 和 Graphics access summary。先测命中前 hash、token/CBV 重读、落空和 lease 分配，再删相同代次内的重复解析。按运行时 P01/P02 验纯读、UAV、裸写、half view 和真实 remap。 |
| R07 | `uma_upload/uma_auxiliary_queue_wait.h` 按 queue/fence 记录已完成或已提交等待；共享入口继续覆盖所有活跃 uploader 的最新发布值。 | 收缩到实际 touched source 的等待前，先证明未登记的 replay 和内部 detile 使用哪个 uploader。保留已有 Wait 失败传播及 queue/fence 生命周期标签。 |
| R08 / R09 | `cmdlist_side_state.cpp` 的 readback 仍服务真实捕获；最近实机样本 placed 路径 `plRb(c=412 ok=0 noP=412)` 与真实 alias copies=1027 同时存在。 | 仅针对确定无 proxy 或没有有效 consumer 的入口做前置拒绝。分别核对物理 backing、同代次、读回模板和在途引用，保留实际 alias copy 及映射变化后的回读。 |
| Page Directory | `core/device/device_fast_state.cpp:1355` 真实注册 `RegisterHeapRun`；`memory/scarlett_arena_residency.cpp:2946,3051` 读取 `TryBuildFastHeapBindingLockFree`。直接 `UnregisterHeap` 只见测试，它会退注册与驱动 fast cache 失效。 | FastHeapCache 有正式读者。核对 heap 持有者、正常 teardown 和地址复用后再决定是否缩窄测试入口。 |
| 测试 S04/S05/S06/S09、D01–D09 | `test_writable_alias_gpu.cpp::RunR23UmaMemOracle` 仍混合 map/unmap、格式与预算；`tests/integration`、`tests/memory` 等已承接原 Binding/UMA 历史轮次；`tests/fixtures` 现有 shared device、fence 与 readback。 | 按被测契约统一同形状的初始化、文件映射和回读，逐项保留 CPU/GPU/XMem、实际序列、像素与独立 SDK/ABI 断言。优先补 WSI/写回/3D 读回的真实覆盖，合并 fixture 时保持原 case ID 与 gate。 |

### 2.1 直接证实的逻辑路径冗余（续审）

本节归并项已全部完成并移出活跃表；已完成条目的历史证据保留在 Git 历史与运行时审计中。原有 ABI、锁、失效代次、数据边界与回归继续有效。

| ID | 优先级 | 类型 | 直接源码证据 | 清理和验收 |
| --- | --- | --- | --- | --- |

### 2.2 优化路径自身的运行时冗余（2026-12-09 续审）

基线：本地 main `81c73ba`，检查时包含两个录制 TU 的定向渲染诊断工作区改动；下列以实际生产调用关系为依据，行号用于定位。R115–R122 是 R01–R06 与运行时 P01/P02/P03/P04 的具体执行子项，不另造并行优化体系；R122 同步引用运行时已登记的 P02-ProjectedHash，按同一任务验收。本节任务已完成并移出活跃表；节省量及运行频率的固定工作量 A/B 按验收口径另行执行。保留真实裸写、remap、ABA、跨队列、predication、half view、counter、GPU ownership、失败恢复及 recording replay 语义。

| ID | 优先级 | 类型 | 直接源码证据与触发条件 | 清理方案与验收 |
| --- | --- | --- | --- | --- |

实施顺序已执行完毕：R115–R122 已归并落地，R122 与 P02-ProjectedHash 共用实现和验收。R01–R09 的总体架构与性能工作保持各自范围；已合入的 R88/R89 Bloom/victim、R37/R113 UAV 分类、R109 fixture 归并以及同设备 HWRT/PSO 共享不重新立项。保留 PSO 预热、Allocator Pool、Indirect Clamp Batch、WriteWatch Journal、共享 backing 和 GPU Detile 的有效路径。

验收口径：先运行对应 GPU/XMem/CPU oracle，再按项目规则执行受影响模块构建及必要的严格门禁；性能使用固定 workload、FSR Off 的 Voxel Demo，Release 与 Performance 分开，同指纹、同输出逐项 A/B（至少三次），观察 p50/p95/p99、token scans/bytes、unique lease、实际 dirty/upload、CPU self time。历史 `55c781b` Release 热中位 11.136 ms；Performance 窗口 1500 native dispatch 的 compute 226.60 ms、UD resolve 121.52 ms、Table UMA 33.33 ms、native record 2.81 ms 为排期参考，不当作本次 `81c73ba` 实测收益。原有 R07 上传依赖与 P09-PresentSRV 继续按运行时审计，不作为新增重复 ID。

## 3. 清理之后剩余的验证

- R38 同 VA 的模拟 PFN 表重建、在途保活和堆回收已经过 `alias_pool_same_va_aba_gpu`。真实 XMem reservation 销毁、同 VA 再分配和旧录制 lease 对照仍归运行时 C02。默认门禁当前覆盖 CPU、真实 GPU 和 XMem。
- R64 `mip-overlap-copy` 已验证全局 mip [2,4)、shrink、分层 array、volume 路由和 resolver 的 `S_FALSE` 整体上传。现有 `tests/fixtures/buffer_readback_fixture.h` 只比较 row/x，volume 的非零 Z、array + shrink 组合与 src/dst 相等仍需独立 canary。Execute 已发生却未确认 Signal 的跨队列回退归 C04。
- R66/R67 的固定模式参数已经删除。修订夹具后的 R66 extremes 五子例与 R67 八形状均通过真 GPU 定向回归。R66 nominal、跨两个 XMem 映射 PASS。原非对齐字断言误写 `0x01035A04`，隔离副本实读 `A1B2C3D4/BEEF3344/01025A04`。整页 GPU-owned 已用生产 dirty 通知验证同一目标 DWORD，同时保留无通知时 GPU 结果不变的反例。R67 原夹具在 WB commit 后用 `VirtualProtect` 请求 WC，Win32 返回成功但 `VirtualQuery` 仍给 `0x4`。修订夹具通过相邻 placeholder 在分配时分别得到 0x4、0x404，并从 GPU 读回；普通 WB/RO、reserve、MEM_MAPPED、MEM_FREE 与 513 段边界均通过。单独的 XMemCompat 分类和 VirtualQuery API 失败注入仍有覆盖缺口。 [运行时专项状态](D3D12_RUNTIME_REWORK_20261208.md#活跃缺陷与兼容差异未完成)
- R40/R71 多余字段和固定参数已收口。真实 DXGI 压线、`overTargetMs`、环境覆盖及独立 committed 摊账在运行时 H04/P08 验证。保留有实际准入、poll cadence 或回收行为的调用。
- 上传 Signal 失败、CPU completion 发布保护和显式 lease fence 的后续验证统一归运行时 C04/C06，复用 `uma-copy-partial-completion`、`resource_pool_core` 和真实队列延迟用例。环满、补发 Signal 失败和多队列在途分别验收。

## 4. 运行文件与应用配置归属

- BCPack 持久缓存是生产读写路径。索引 format 2、decoder 3，共 5,705 条，匹配当前 48 个归档的文件身份、包长度和修改时间。迁移后使用旧 DLL 和重新构建的 DLL 分别通过 cache-only 5,705/5,705。用真实 DStorage queue 对照默认、相对路径、显式绝对路径及禁用四种情况，只有显式绝对路径生成两个缓存文件。将同一份 `data.bin` 与 `index.bin` 迁到 ViceBox `cache/bcpack_v3`，共 557,704,320 B，迁移前后两个 SHA-256 一致。兼容层保留通用解码、校验和显式缓存路径能力。 [XCRDAPI 查找入口](../../xcrdapi/xcrdapi_decompress.cpp#L1125) · [ViceBox manifest](../../../vicebox/runner-manifest.json)
- 原兼容层 `cache/alias-epoch-validation-20261206-062146`（385 文件）与 `cache/p0-scene-20261206`（157 文件）随审计工件移到 ViceBox `runner/build`。原 BoxPCXS `cache` 无文件。构建输出 `bin`、模块 build/lib/obj 与测试输入、源码和文档仍按项目各自契约管理。
- ViceBox 的映射、被动和 GUI 启动共用 manifest 路由，启动计划的 config、PSO 与 BCPack 路径均在 ViceBox，BCPack 可被显式绝对路径覆盖。兼容层的普通运行只在传入缓存目录时持久化 PSO，无路径时仍创建并使用内存 pipeline library。通用运行设置使用调用方选择的路径。显式离线预热调用仍可由调用方选择的 Pack/manifest 决定路径。 [启动计划与回放工件](../../../vicebox/runner/build/bcpack_cache_audit_20261209)

## 5. 当前验收与后续依赖

`5d2dcd8..2056a1b` 的清理补丁已移出活跃表。本轮在 `2056a1b` 增量重建并重新执行真实 GPU、XMem 与 SDK 严格门禁，14 套共 301/301，零失败、零跳过、零阻塞。Release Voxel Demo 使用同一 PCSH，FSR Off、960×540、60 帧 × 4 dispatches，PC、BoxPCXS 冷热及 Compute/Graphics PSO 预热均通过，BoxPCXS 冷热终帧摘要均为 `042ea4ab44bdfff2`。单轮只验证本批清理的行为基线。 [严格门禁](../../../vicebox/runner/build/verify_boxpcxs_cleanup_2056a1b/strict.log) · [Demo 报告](../../../vicebox/runner/build/verify_boxpcxs_cleanup_2056a1b/voxel/20261209-165355-528/report.md)

旧版 R89 的命名空间辅助函数引用私有 `OverflowDescriptorCache` 子类型，`2056a1b` 已将定义移到 cache 内，两个调用仍位于 stripe 独占锁内。R109 的四个调用保持原 list ID、读值与 4/12 字节范围，Strict 继续覆盖原行为。

### 全部条目已完成

| 前置问题或条件 | 影响任务 | 可执行边界 / 解除条件 |
| --- | --- | --- |

新增 R115–R122 共 8 项（其中 R122 与运行时 P02-ProjectedHash 同一任务）详见 §2.2，全部已完成：descriptor publication 与 summary 范围、recording/fence lifetime、起止版本证明及 GPU ownership 写回契约均按各自边界验收。既有 R01–R09 总体任务不重复计为新增修复。

这些依赖只约束对应事务。独立运行时修复现可开始。R01–R09 的架构与性能工作及历史专项验收另有入口。后续每批以最新提交、真实运行、资源寿命和原验收断言为准。
