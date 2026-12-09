# BoxPCXS 兼容层冗余清理计划

> 2026-12-09。审计基线为本地 main `55c781b`。清理台账保留当前仍需修改或验证的工作。渲染行为、GPU 数据正确性和性能测量归运行时审计。 [运行时审计](D3D12_RUNTIME_REWORK_20261208.md) · [历史 ID 与回执](REDUNDANCY_AUDIT_20261208.md)

## 1. 可单独清理的源码

| ID | 优先级 | 源码证据 | 清理和验收 |
| --- | --- | --- | --- |
| R49 | P1 | `scarlett_srv_backing.h:610` 的 `texPlaceholderShards_` 只在 `srv_backing/srv_backing_decode.cpp:5424–5428` 做 TLS 分片索引和 relaxed `fetch_add`，全仓无读取、快照与导出。生产的 `placeholderShards_` 仍有缓存查找、锁与枚举。 | 删无读取的一组统计、序号和 TLS 初始化。保留 placeholder 缓存、有效遥测与纹理 fallback。走正常 placeholder 创建、命中及中间页撤销。 |
| R37 | P2 | `core/d3d12_xs_cmdlist_translated_gfx.cpp:3559–3564` 的三参 `InvalidateIndirectBatchAfterGraphics` 只有定义和声明。Direct 在同文件 3994 行、Indirect 在 `core/translated_gfx/translated_gfx_indirect.cpp:1807`，都已经向四参版本传入 `GraphicsUavAccess`。 | 删除三参包装和声明。保留 post-success 的 Decay、真实 UAV 跟踪、batch invalidation 与传入的分类。复测 Draw、Indirect 和 UAV 命中/未命中。 |
| R56 | P2 | `scarlett_compute_binding.h:109–113` 的 `RootSignatureCatalog::ParamInfo::registerSpace` 只在 `core/binding/uma_root_buffer_pool.cpp:461,465` 赋值。`DescriptorRangeInfo::registerSpace` 另有 `core/d3d12_xs_cmdlist_translated_gfx.cpp:89` 等正式读者。 | 删除 ParamInfo 中的副本，核对聚合构造。保留根签名原生布局、PCSH 参数与 range 的 space，回归原生 root constant/descriptor 和带 space 的 table。 |
| R80 | P2 | `memory/scarlett_memory_domains.cpp:835,901,1000,1015` 写 `placement.deferGpuLanding` 和 `shouldReclaimL1`。读取局限于 `test_placement_policy.cpp:241,374,417,544`。生产 OOM 回收走 `core/device/device_fast_state.cpp:810–822`，生产 lazy 路由由 `core/d3d12_xs_device_resources.cpp` 的地址和资源 flags 决定。 | 先将测试迁到实际 lazy registration、memory domain budget 和 OOM 回收，再连同无消费的建议值及其专属计算收口。保留真实的 staged/kept、`needsInitializeContents` 和 `preferInPlace` 等生产决策。 |
| R81 | P2 | `core/uma/uma_texture_ahead.cpp`、`compute/rdna2_detile_cs.cpp`、`srv_backing/srv_backing_upload.cpp` 的 `Arm*SignalFailureForTest` 只由 `tests/submission/uma_copy_completion_oracle.h` 设置，三处生产 Signal 仍经过测试注入分支。各上传器的队列类型、录制锁、空批与背压契约有差异。 | 在验证目标隔离注入控制和全局状态，生产构建保留直接调用及真实失败处理。先补齐上传后首次/二次 signal 失败与资源退役的 oracle，再收口。各上传器保留独立 completion ring。 |

R49 和 R81 有可指出的生产原子或测试分支。R37、R56、R80 的收益主要是收缩接口和状态；当前没有帧时收益测量。删除前复核五仓 C/C++/INL/DEF、导出、COM vtable、动态加载和 schema。保留真实 fallback、测试故障覆盖、cache-line padding、GPU lease 与跨队列同步。

## 2. 重复工作与生命周期

| ID | 已核对的生产边界 | 下一步 |
| --- | --- | --- |
| R01–R06 | `queue_exec_present.cpp::BuildSubmissionUmaPlan` 已统一提交时的 UMA 计划；`descriptor_tables.cpp::tryFastReuseLeaseByMutationGen` 与 table/lease 分配同时在用。Release 实机快照已有 `mutGenReuse=498190`，不能用旧文档的零命中排期。 | 复用现有 UMA、Descriptor 和 Graphics access summary。先测命中前 hash、token/CBV 重读、落空和 lease 分配，再删相同代次内的重复解析。按运行时 P01/P02 验纯读、UAV、裸写、half view 和真实 remap。 |
| R07 | `uma_upload/uma_auxiliary_queue_wait.h` 按 queue/fence 记录已完成或已提交等待；共享入口继续覆盖所有活跃 uploader 的最新发布值。 | 收缩到实际 touched source 的等待前，先证明未登记的 replay 和内部 detile 使用哪个 uploader。保留已有 Wait 失败传播及 queue/fence 生命周期标签。 |
| R08 / R09 | `cmdlist_side_state.cpp` 的 readback 仍服务真实捕获；最近实机样本 placed 路径 `plRb(c=412 ok=0 noP=412)` 与真实 alias copies=1027 同时存在。 | 仅针对确定无 proxy 或没有有效 consumer 的入口做前置拒绝。分别核对物理 backing、同代次、读回模板和在途引用，保留实际 alias copy 及映射变化后的回读。 |
| Page Directory | `core/device/device_fast_state.cpp:1355` 真实注册 `RegisterHeapRun`；`memory/scarlett_arena_residency.cpp:2946,3051` 读取 `TryBuildFastHeapBindingLockFree`。直接 `UnregisterHeap` 只见测试，它会退注册与驱动 fast cache 失效。 | FastHeapCache 有正式读者。核对 heap 持有者、正常 teardown 和地址复用后再决定是否缩窄测试入口。 |
| 测试 S04/S05/S06/S09、D01–D09 | `test_writable_alias_gpu.cpp::RunR23UmaMemOracle` 仍混合 map/unmap、格式与预算；`tests/integration`、`tests/memory` 等已承接原 Binding/UMA 历史轮次；`tests/fixtures` 现有 shared device、fence 与 readback。 | 按被测契约统一同形状的初始化、文件映射和回读，逐项保留 CPU/GPU/XMem、实际序列、像素与独立 SDK/ABI 断言。优先补 WSI/写回/3D 读回的真实覆盖，合并 fixture 时保持原 case ID 与 gate。 |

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

## 5. 执行和验收

1. 后续清理从 R49、R37、R56 的局部收口开始。R80 在真实消费者测试迁移后关闭。R81 等 C04 失效路径覆盖完成。
2. R01–R09 与运行时 P01–P03/P06 同批测量，同一修复仅保留一套生产计划。R38、R64、R66/R67、R40/R71 按各自条件独立验收。
3. 本轮基线 `d3d12_xs/build.ps1 -Gate quick -Jobs 8` 为 296/296，`-SkipBuild -Gate strict -RequireGpu -RequireXmem -RequireSdk` 为 300/300，均零失败和跳过。音频迁移的现役五模块 `audio_backend,acphal,chad,xapu,xaudio2_9` 均构建并通过回归，含 9 组 mixer 测试、实际 WASAPI、Scarlett/Desktop ABI 与异步 FIFO/unordered 16 voice / 64 in-flight。修复后 Strict 301/301、额外定向 5/5。后续清理按变更及工件指纹复跑定向 case。 [最终验收](D3D12_RUNTIME_REWORK_20261208.md#本轮修复验收)
