# D3D12 与资源管理修复文档（对照 LARP 行为与测试）

- 编制日期：2026-12-09。
- BoxPCXS 基线：`81c73ba`。核查时工作区存在其他未提交修改，本次仅新增本文档，未修改其他文件；文中行号以核查时文件内容为准。
- LARP 基线：`参考/larp` 的 `9b3d8db`，范围为 `crates/larp-gpu/src/`。
- 核查范围：`d3d12_xs` 的命令列表、队列、描述符、PSO、Present；`d3d12_xs/memory/`、`d3d12_xs/srv_backing/`、`xmem/` 的资源管理；相关测试 `d3d12_xs/test_*.cpp`、`d3d12_xs/tests/`、`xmem/test.cpp`。
- 与既有文档的关系：[D3D12 运行时改造计划](D3D12_RUNTIME_REWORK_20261208.md) 与 [冗余审计](REDUNDANCY_AUDIT_20261208.md) 已记录的 C01–C09、Q7、Occlusion、H04a、H04b、C04-UploadRetire 等条目不在本文重复编号。本文只记录本轮对照后新确认的条目，编号为 D3D-01 至 D3D-08 与 RES-01 至 RES-05。
- 许可说明：LARP 为 GPLv3 系列许可，BoxPCXS 为 Apache-2.0。本文仅记录行为契约与独立实现的要求，不复制参考源码。

## 1. 方法与证据等级

2026-12-09 并行修复后的状态见 [D3D12 实施与验收](D3D12_RUNTIME_REWORK_20261208.md#2026-12-09-并行修复与验收)。D3D-01 至 D3D-06 与 RES-01 至 RES-05 已按该节所列边界实现。D3D-03 的提交顺序另归 C03-CopyMemoryOrder。D3D-07 已核对 SDK 创建入口并修正注释，派生 PSO 仍明确返回不支持。D3D-08 已核对 SDK 槽位和标志，桌面运行行为待实现。以下保留缺陷发生时的源码与对照证据。

本轮工作分为三步。第一步，提取 LARP 的可验证行为契约，包括稀疏页映射发送顺序、提交完成后的退役、查询结果解析、分配器租约、显存预算和 PSO 缓存作用域。第二步，逐项阅读 BoxPCXS 对应源码，并与仓库内已正确实现同一契约的代码及 D3D12 公开契约对照。第三步，检索现有测试是否覆盖失败路径、边界条件和错误码传播。

每条结论在写入本文前均已复核源码行。核查中曾提出一项关于缓冲中转复制 footprint 尺寸的怀疑，经复核源码后确认不成立，已在第 5 节单独说明，不列为缺陷。未取得运行证据的游戏内症状不列为确定缺陷，只记录源码可以证明的错误行为。

## 2. LARP 行为契约摘要

| 主题 | LARP 行为 | 保护的不变量 | 本文中对应条目 |
|---|---|---|---|
| 稀疏页发送 | `sparse.rs::send` 先发送解除映射，再发送新映射；页区间仅在本次提交结束后通过 `host::retire` 归还（`sparse.rs:541-553`） | 已映射区间在解除映射执行前不得归还，不得分配给另一逻辑范围 | RES-01 |
| 片段释放 | `pieces.rs` 的释放按提交编号进入等待队列，仅当编号不大于已完成提交数时才真正归还；上传前按片段编号复核，编号已改变则舍弃该次上传 | GPU 在途工作完成前不得复用已释放空间；旧字节不得写入重建后的片段 | RES-01、RES-05 |
| GPU 所有权范围 | `regions.rs` 拒绝登记与既有范围相交的 GPU 所有权范围；快速判定必须与慢速表查询一致（`regions.rs:171、340、378`） | GPU 所有权范围集合保持互不相交 | RES-02 的背景说明 |
| 查询解析 | `list.rs::resolve_queries` 先检查目的缓冲区容量，容量不足不写任何结果；未计数的遮挡查询写入约定常量而非零（`list.rs:1972-1995`）；`query.rs` 将越过查询堆尾部的部分截断并计数 | 不得把未计数的查询误报为零，不得越界写入 | D3D-05 |
| 复制回读 | `copyback.rs::behind` 在录制失败时通知两类回读均未记录并返回空结果，不报告已发送（`copyback.rs:227` 附近，测试 `first_pointer_skips_only_prior_occurrences_of_the_same_allocation`） | 失败的复制不得被报告为成功 | D3D-01、D3D-02 |
| 分配器租约 | `allocators.rs` 规定同一时刻只能由一个列表使用同一分配器；租约数降至零且线程未再持有时才调用重置，重置失败通过 `host::fail` 明确报告 | 不得静默忽略重置失败，不得在仍有在途列表时重置 | D3D-08 的背景说明 |
| 显存预算 | `cardmem.rs::target` 将目标定为预算的十五分之十六且至少保留 256 MiB；`may_grow` 将同帧已增长量计入判断；`may_place` 要求用量与拟放置量不超过预算的五分之四 | 不得只按查询时刻数字判断，不得把系统报告的全部预算视为无限制空间 | RES-04 的背景说明 |
| PSO 缓存作用域 | `pipeline/blobs.rs::Store::new` 按适配器、驱动版本与 PIX 模式限定原生 Windows 缓存范围；身份不完整时只使用进程内条目。测试 `legacy_windows_blobs_are_ignored_and_incomplete_identity_reuses_only_memory` | 不得把适配器专属二进制用于不同适配器或驱动 | 本轮未发现对应新问题，见第 5 节 |
| 主机退役 | `host.rs::retire` 将在提交完成前释放的对象放入退役表，测试覆盖提交与退役并发、延迟退役与重入退役 | 不得释放仍被已发送工作引用的主机资源 | RES-01、RES-05 |

## 3. D3D 层新确认问题

概要如下，详细证据与验证（最小独立测试）见各条目。

| 编号 | 优先级 | 问题 | 位置 |
|---|---|---|---|
| D3D-01 | P1 | 复制操作的 Flags 变体在失败时不记录录制错误，`Close` 仍返回成功 | `core/d3d12_xs_cmdlist_copy.cpp:1169-1187、1300-1316` |
| D3D-02 | P1 | 跨格式复制保护分支静默放弃且报告成功 | `core/d3d12_xs_cmdlist_copy.cpp:1088-1113、1200-1225` |
| D3D-03 | P1 | `CopyMemoryToMemoryX` 对超过 64 MiB 的复制静默不执行 | `core/d3d12_xs_cmdlist_copy.cpp:1706-1735` |
| D3D-04 | P1 | `ClearUnorderedAccessView` 多条失败路径不记录录制错误，且浮点与整数分支对未知格式处理相反 | `core/cmdlist/cmdlist_barriers_queries.cpp:1789-2007` |
| D3D-05 | P1 | 查询 Begin/End/Resolve 的无效参数被静默忽略，目标缓冲区未写入结果 | `core/cmdlist/cmdlist_barriers_queries.cpp:3620-3801` |
| D3D-06 | P2 | 三类包装对象在无原生对象时丢弃私有数据与名称；描述符堆的设备查询返回错误结果 | `scarlett_resource_proxy.h:1148-1187`、`core/d3d12_xs_queue_state.cpp:400-466`、`core/device/device_pso_creation.cpp:287-302` |
| D3D-07 | P2 | `CreateDerivedGraphicsPipelineX` 的实现与同处注释声明的返回值契约互相矛盾 | `core/device/device_pso_creation.cpp:2074-2091` |
| D3D-08 | P2 | 部分已接受的状态未实际应用：高精度 guardband 标志与图形状态 0x258 的 0/1 分支 | `core/d3d12_xs_cmdlist_core.cpp:1596-1674`、`core/d3d12_xs_cmdlist_graphics_state.cpp:395-411` |

### D3D-01 复制 Flags 变体失败时不记录录制错误

实际行为：`CopyTextureRegionCommon` 在参数快照失败、目标或源资源不可用、原生复制返回失败时，非 Flags 变体调用 `RecordFailure`，Flags 变体只输出采样日志并直接返回（`d3d12_xs_cmdlist_copy.cpp:1169-1187`）。`CopyResourceCommon` 对非投影资源的 Flags 变体同样只输出日志（`:1300-1316`，投影资源的 Flags 变体在 `:1302-1304` 会记录失败，行为不一致）。录制状态保存并在 `Close` 返回失败的既定契约见 `core/d3d12_xs_cmdlist_core.cpp:1584-1591`。

错误原因：同一复制操作仅因入口槽位不同而得到不同的成功结论。复制未执行时 `Close` 返回 `S_OK`，提交完成信号也无法反映目的资源未写入。LARP 的回读复制在失败时明确返回空结果，不报告已发送，与此处行为相反。

测试覆盖：`tests/integration/projected_and_alias_coherency.cpp` 的 `RunProjectedBufferCopies` 覆盖非 Flags 变体的拒绝情形并断言录制状态；Flags 变体只有成功路径用例。未发现 Flags 变体失败路径测试。

修复方向：统一调用 `RecordFailure`，删除 Flags 变体的仅日志分支。验证要求：为纹理复制与资源复制的 Flags 变体各增加失败用例，断言 `Close` 返回对应 HRESULT 且目的资源内容不变；保留投影资源 Flags 变体的既有记录行为。

### D3D-02 跨格式复制保护分支静默成功

实际行为：源与目标格式不兼容时先尝试缓冲中转复制；中转不适用或失败后，区域复制在无任何记录的情况下返回（`d3d12_xs_cmdlist_copy.cpp:1088-1113`），整资源复制返回 `S_OK`（`:1225`），调用方据此判定成功（`:1296-1300`）。

错误原因：同文件 `ResolveSubresourceX` 对相同情形在 `:1616-1620` 调用 `RecordFailure` 并报告 `DXGI_ERROR_UNSUPPORTED`；`RecordWholeTextureCopy` 自身对尺寸不匹配在 `:1230` 返回 `E_INVALIDARG`。本条路径目的资源保持原值，但各项状态均显示成功，调用方无法得知复制未发生。LARP 的格式替代路径明确记录此种复制不得被假定已经等价完成（`resource.rs` 的 `stands_in` 说明）。

测试覆盖：现有跨格式用例两侧均为 R8G8B8A8 或走同文件另一复制入口，未覆盖本路径。未发现中转失败用例。

修复方向：中转不适用或失败时返回 `DXGI_ERROR_UNSUPPORTED`，并由调用方记录到录制状态；仅在中转完整成功时返回 `S_OK`。验证要求：增加中转成功与中转失败两组用例，逐像素核对目的内容，并断言失败组在 `Close` 返回失败。

### D3D-03 CopyMemoryToMemoryX 超过 64 MiB 时静默不执行

实际行为：参数为零、大小为零或大小超过 64 MiB 时，`copied` 保持为假，函数只输出可选日志，不调用镜像函数，也不记录录制失败（`d3d12_xs_cmdlist_copy.cpp:1717-1735`）。底层 `MirrorScarlettUmaCpuToCpu` 按 64 KiB 分块处理任意大小，无 64 MiB 上限（`core/cmdlist/cmdlist_side_state.cpp:2759-2812`）。

错误原因：该上限是入口处额外引入的，合法大块复制被放弃但仍报告成功，与同文件其他入口记录失败的处理不一致。

测试覆盖：在全部测试文件中检索 `CopyMemoryToMemoryX` 无匹配。

修复方向：删除 64 MiB 上限，直接调用镜像函数；镜像失败时记录录制失败。验证要求：增加超过 64 MiB 的复制用例，写入已知模式后逐字节核对目的内容；同时覆盖地址为零与不可访问范围，断言 `Close` 返回失败。

### D3D-04 ClearUnorderedAccessView 失败路径静默放弃

实际行为：下列情形仅增加未执行计数后返回，不记录录制失败：复制列表或缺少桌面列表（`cmdlist_barriers_queries.cpp:1813-1814`）、参数读取失败（`:1818-1819`）、非内存不足的矩形校验失败（`:1824-1829`，仅 `E_OUTOFMEMORY` 记录失败）、GPU 描述符解析失败（`:1839-1842`）、只读阴影与资源不允许无序访问（`:1864-1879`）、CPU 描述符解析失败（`:1898-1916`）、缓冲区的非水平矩形（`:1884-1890`）、格式不兼容（`:1996-2005`）。浮点分支对未知格式缓冲区直接放弃（`:1990-1994`），整数分支对未知格式则继续执行（`:2001-2003`），同一未知格式得到相反处理。同函数对已关闭列表在 `:1804-1806` 正确记录失败。

错误原因：清除未执行时 `Close` 仍返回成功，后续着色器读取旧值而无任何错误信号。包装层自身的解析与格式判断失败不是调用方必然的输入错误，不应以静默放弃代替错误报告。

测试覆盖：成功路径有覆盖，如 `tests/descriptors/mirror_and_bindless_views.cpp` 与 `inplace_heap_capability_matrix`；未发现失败路径须使 `Close` 返回失败的测试。

修复方向：逐分支确定契约。属于包装层解析失败、格式不兼容与资源状态不允许的情形，应调用 `RecordFailure`；浮点与整数分支对未知格式的处理应统一。验证要求：每个失败分支各增加用例，断言 `Close` 返回失败且目标内容不变；增加正常清除用例，断言目标全部字节为指定值。

### D3D-05 查询无效参数被静默忽略

实际行为：`VTableBeginQueryX` 与 `VTableEndQueryX` 在查询堆获取失败或查询类型与列表类型不匹配时直接返回（`cmdlist_barriers_queries.cpp:3620-3686`）；`VTableResolveQueryDataX` 在查询堆无效、结果步长为零、类型不匹配、偏移未按 8 字节对齐、范围超出原生缓冲区时只增加计数（`:3717-3735`），上传堆暂存失败时同样只计数（`:3798-3800`）。三个函数对已关闭列表均记录失败，对其余无效参数不记录。

错误原因：调用方在 `Close` 成功后读取目标缓冲区，得到旧值而非错误码。需要限定范围：目标偏移超出标题视图但仍在原生容量内的情形有既定测试预期为忽略（`RunProjectedQueryOracle`，用例名 `projected-query`），本条不包含该情形；本条仅指查询堆无效、类型不匹配、未对齐、原生范围溢出与暂存失败。LARP 的对应实现先检查容量，容量不足不写任何结果，并为未计数的遮挡查询写入约定常量 `1 << 20`（`list.rs:1972-1995`），不会以静默不写代替错误信号。

测试覆盖：有效查询与超出标题视图的忽略情形有覆盖；未发现无效参数须记录失败的测试。

修复方向：对列明的无效情形调用 `RecordFailure`；未计数遮挡查询的默认答案策略与现有原生查询路径保持一致，不新增默认写值。验证要求：增加查询堆为空、类型不匹配、未对齐与原生溢出四组用例，断言 `Close` 返回失败且目的缓冲区不变；保留 `projected-query` 的既有预期。

### D3D-06 无原生对象时丢弃私有数据与名称

实际行为：`ScarlettResource` 未物化时 `SetPrivateData`、`SetPrivateDataInterface`、`SetName` 返回 `S_OK` 并丢弃输入，`GetPrivateData` 返回 `DXGI_ERROR_NOT_FOUND`（`scarlett_resource_proxy.h:1148-1187`）；`ScarlettDescriptorHeap` 在无原生堆时同样返回成功并丢弃输入，`GetDevice` 对所有接口返回 `E_NOINTERFACE`（`core/d3d12_xs_queue_state.cpp:400-466`），而翻译路径的描述符堆正是无可见原生堆的情形；`AsyncComputePsoIdentity` 在原生 PSO 为空时 `SetName` 返回成功并丢弃，私有数据读写返回 `E_FAIL`（`core/device/device_pso_creation.cpp:287-302`）。

错误原因：契约要求设置后能够读回，`GetDevice(ID3D12Device)` 应成功。同仓库已有正确实现：图形 PSO 视图在无原生对象时以本地存储实现私有数据与名称（`scarlett_pipeline_binding.h:1468-1614`），命令列表在 `core/d3d12_xs_cmdlist_core.cpp:2552-2670` 本地保存，资源代理的 `GetDevice` 已用设备指针回退（`scarlett_resource_proxy.h:1189-1202`）。上述三处与同仓库既有实现不一致，描述符堆的设备指针回退亦缺失。

测试覆盖：未发现针对未物化资源、翻译描述符堆或异步计算 PSO 的私有数据往返测试。

修复方向：三类对象分别增加本地存储（键、字节与接口指针），物化后按既有图形 PSO 视图的方式回放；描述符堆的 `GetDevice` 增加设备指针回退，与资源代理保持一致。验证要求：增加设置后读回、改写后读回、名称设置后物化仍可查询三组用例，以及英文字段接口的设备查询成功用例。

### D3D-07 CreateDerivedGraphicsPipelineX 实现与注释矛盾

实际行为：`device_pso_creation.cpp:2074-2076` 的注释声明以 `S_OK` 且输出为空表示缓存未命中，调用方转入完整状态流构造，实现却在 `:2090` 返回 `DXGI_ERROR_UNSUPPORTED`。相邻的派生查找入口在未命中时返回 `E_NOTIMPL` 并注明使调用方转入完整构造（`:2066-2067`），三种描述互不一致。

错误原因：源码无法确定该入口的正确契约。若标题按注释以成功状态判断未命中，现实现会被判定为创建失败；若标题按错误返回处理，注释已经失效。至少存在可直接确认的文档与实现矛盾，正确返回值需要依据 GDKX 头文件或标题实际调用方式确定，本条不预设结论。

测试覆盖：全部测试文件中未发现该入口的调用。

修复方向：核对 GDKX 261000 头文件的槽位声明与标题的实际检查方式，再统一注释与实现，并增加对应断言的回归测试。在契约确定前不修改返回值。

### D3D-08 已接受状态未实际应用

实际行为一：`kScarlettResetFlagForceHighPrecisionGuardband`（值 8）被列入已知标志掩码并通过参数校验（`core/d3d12_xs_cmdlist_core.cpp:1600-1605、1674`），此后全文仅在该校验处引用重置标志，未向原生列表设置任何 guardband 状态。

实际行为二：`ScarlettCommandList::SetGraphicsState258X`（槽位 0x258）在参数为 0/1 时只输出诊断日志后返回，不向原生列表写入状态；参数大于 1 时才记录失败（`core/d3d12_xs_cmdlist_graphics_state.cpp:395-411`）。该函数自身的跟踪文本已将其标记为无操作路径（`diagnostic-noop`）。

错误原因：两处均向调用方表示状态已被接受（重置返回成功、0/1 分支无失败记录），原生列表上没有对应状态。影响有条件：仅当标题依赖高精度 guardband 的裁剪范围或该图形状态的深度顺序语义时，画面可能与预期不一致。LARP 的对应行为是：分配器租约与重置失败均通过 `host::fail` 明确报告，未实现的状态不以成功代替。

修复方向：先核对 Xbox 语义与桌面等价实现；能够等价实现时补写原生状态，不能等价时明确记录失败或给出可诊断的显式结果，不以静默成功代替。验证要求：增加标志与 0/1 参数的录制用例，断言原生状态或错误结果与最终决定一致。

## 4. 资源管理新确认问题

| 编号 | 优先级 | 问题 | 位置 |
|---|---|---|---|
| RES-01 | P0 | 队列关闭后解除稀疏页映射会提前归还物理区间，且 `initialized_` 存在无同步读取 | `memory/scarlett_sparse_buffer_pool.h:1471-1502、2770-2794` |
| RES-02 | P2 | 大片段退休时页索引残留，登记失败时页条目不回滚 | `srv_backing/srv_backing_decode.cpp:1419-1447、2639-2652、3012-3022` |
| RES-03 | P3 | 重复释放绑定时统计计数在零值保护之前已被减少 | `srv_backing/srv_backing_texture_store.h:214-218` |
| RES-04 | P1 | 上传缓冲替换路径插入失败时仍登记 staging 预算 | `srv_backing/srv_backing_upload.cpp:792、821-839、864、882-883` |
| RES-05 | P1 | 片段进入退休队列失败时竞技场区间与钉住计数泄漏 | `srv_backing/srv_backing_decode.cpp:2622-2661、1987-2013` |

### RES-01 队列关闭后解除映射提前归还物理区间

实际行为：`SparseBuffer::UnmapIdleChunks` 以移动方式取出块状态中唯一的 `TileLease` 共享指针并传入 `QueueTileUnmap`（`scarlett_sparse_buffer_pool.h:2780-2794`）。该函数若在 `:1477` 因未初始化或进程关闭条件成立而提前返回，或在 `:1492-1498` 插入时抛出异常进入空捕获区（`:1500`），形参在函数返回时销毁，`TileLease` 析构即释放物理区间并注销预算分片，整个过程从未向复制队列排入解除映射操作。对照 `QueueTileMap` 的调用方在块状态中保留同一共享指针的另一份引用（`:2720-2723`），形参销毁不影响持有权；解除映射路径则无保留措施。此外 `:1477` 在队列互斥量之外读取普通布尔成员 `initialized_`，该成员在互斥量保护下由 `ShutdownLocked` 写入（`:2359` 附近），构成无同步的数据访问。`initialized_` 为假的状态真实存在：队列关闭后 `SparseBuffer` 对象仍可能存活并在析构时走此路径（`:2591-2597`）。

与 LARP 的差异：`sparse.rs::send` 先发送全部解除映射，再发送新映射，页区间在本次提交结束后才通过 `host::retire` 归还（`sparse.rs:541-553`）；`pieces.rs` 的释放同样按提交编号等待成熟后才归还。本处在解除映射尚未入队时即归还区间，后续分配可再次获得同一区间，同一物理区间可能被两个逻辑范围同时映射。

测试覆盖：`test_writable_alias_gpu.cpp:4632-4654` 覆盖队列正常初始化状态下的解除映射与刷新等待；未见队列关闭后调用解除映射、或插入失败注入的用例。

修复方向：调用方在解除映射成功入队前保留租约引用；`QueueTileUnmap` 改为返回是否已取得持有权，失败时由调用方保留或进入待重试队列；`initialized_` 改为在互斥量内读取或改为原子变量。验证要求：增加队列关闭后调用解除映射的用例，断言租约在解除映射实际执行前不释放、执行后区间可重新分配，并以 GPU 读回核对内容；增加插入失败注入用例，断言预算分片不提前注销。

### RES-02 大片段退休时页索引残留

实际行为：分配登记对片段覆盖的全部 64 KiB 页逐页写入 `pageToPieces_`（`srv_backing_decode.cpp:3012-3016`）。退休清理仅在页跨度差值不超过 16 时逐页删除（`:2644`，即至多 17 页）；更大的片段直接不执行清理。未映射范围超过 128 页改走全量扫描 `livePieces_` 的分支（`:1442-1446`），该分支亦不触及 `pageToPieces_`。残留条目仅在全量重置时统一清除，或在同一页之后被不超过 128 页的范围解除映射时于 `:1428-1440` 的压缩中剔除。登记循环若在第 k 页插入时抛出异常，捕获分支删除 `livePieces_` 条目并归还竞技场区间，但已写入的页条目不回滚（`:3014-3022`）。

错误原因：登记范围与清理范围不一致，且无注释说明该上限的补偿措施。后果为每块大于约 1 MiB 的片段在全部覆盖页上遗留一条失效编号记录，长时间运行中索引节点数单调增加，后续小范围解除映射在这些页上逐项扫描失效编号，工作量随残留量增大。功能正确性未受影响，因为检索时对失效编号的查找均被忽略。

测试覆盖：现有稀疏几何用例覆盖正常分配、退休与解绑路径；`pageToPieces_` 为实现内部结构，未见针对大片段退休后索引规模的断言。

修复方向：在 `LivePiece` 中记录首尾页，退休时对全跨度逐页删除；删除 16 页上限，或增加定期压缩并在达到阈值时执行。登记失败时回滚已写入页条目。验证要求：增加超过 1 MiB 的片段分配与退休用例，通过测试访问入口断言索引规模不增长；增加登记中间页失败注入用例，断言页条目已回滚。

### RES-03 重复释放绑定时统计提前减少

实际行为：`TextureContentStore::ReleaseBinding` 在第 214 行先将所有者状态的 `liveBindingCount` 饱和减少，第 215-216 行随后才读取 `activeBindings` 并在为零时返回（`srv_backing_texture_store.h:214-218`）。若该调用不与一次在册绑定配对，计数已被减少而函数无其他效果。

错误原因：零值保护置于状态变更之后，保护分支期望的无副作用语义未实现。后果为 `SnapshotStats` 报告的当前绑定数在重复释放时偏低，后续正常绑定在此错误基数上累加。显存字节注销走退休队列与预算记账路径，不受此计数影响，不一致仅影响统计与诊断，故定为 P3。

测试覆盖：`test_texture_layout.cpp` 中全部 `ReleaseBinding` 调用均与有效绑定配对并在平衡路径断言计数；未见活动绑定为零时调用的用例。

修复方向：将零值判断移至计数减少之前，仅在存在在册绑定时减少计数。验证要求：增加活动绑定为零时重复释放的用例，断言计数不变；随后正常绑定与释放各一次，断言计数恢复到原值。

### RES-04 上传缓冲替换路径的预算误登记

实际行为：`GetOrCreateUploadBuffer` 中 `recordAlloc` 初始化为 `replacingExisting`（`srv_backing_upload.cpp:792`）。替换分支在第二次缓存查找未命中节点时调用 `insertNewEntryLocked`，但在 `:838` 以强制转换丢弃其布尔结果。插入失败（`umaBufferLru_.push_front` 或 `umaBuffers_.emplace` 抛出异常，见 `:804-820`）时，`recordAlloc` 仍为真，`:883` 照常登记 staging 预算；与此同时新建缓冲被赋值给返回对象并交出，不进入缓存节点，今后没有任何路径对其注销预算。对比同文件新建分支在 `:864` 正确地以插入结果赋值 `recordAlloc`。

错误原因：同一函数两条插入路径的记账条件不一致，一条丢弃插入结果。LARP 的 `cardmem.rs::may_grow` 将同帧已登记量计入判断，记账必须与实际被引用的范围一致（`ownedslab.rs` 的 `Placed` 与 `Book` 语义）。本条后果为 staging 预算永久多计 `accountedBytes` 一次，直至进程结束。

测试覆盖：在全部测试文件中检索 `GetOrCreateUploadBuffer` 无匹配，该函数的覆盖来自纹理与缓冲集成用例的正常路径，未见插入失败注入。

修复方向：将替换分支的赋值改为 `recordAlloc = insertNewEntryLocked()`，与新建分支一致。验证要求：增加两次查找之间节点被并发删除且插入失败的注入用例，断言返回的缓冲仍可用且 staging 预算未登记；增加正常替换用例，断言预算增量与释放对称。

### RES-05 片段进入退休队列失败时区间与钉住泄漏

实际行为：`RetireStaticPieceLocked` 先置退休标记并删除 `livePieces_` 条目（`srv_backing_decode.cpp:2639-2640`），再将片段加入 `restingPieces_`（`:2654-2657`）；插入抛出异常时捕获区为空（`:2658-2659`），该片段的竞技场区间从不归还空闲链表，归还仅发生在成熟退休片段的排出阶段（`:1997-2001`），钉住计数也无人解除。

错误原因：状态变更顺序为先注销活条目、后登记退休条目，登记失败无补偿，且函数仍返回成功。后果为该区间在竞技场生命周期内不可再用，块保持钉住状态，仅在分配失败时触发。

测试覆盖：正常路径由稀疏几何 GPU 用例覆盖，未见针对该内部池的分配失败注入。

修复方向：登记失败时回滚对 `livePieces_` 的删除并恢复退休标记，或将片段保留在溢出容器中等待重试；不得在登记失败时返回成功。验证要求：增加插入失败注入用例，断言竞技场区间仍在活条目中或已进入溢出保留，随后正常登记后区间可归还且钉住计数为零。

## 5. 本轮已检查且未发现新问题的区域

以下结论用于限定范围，避免后续重复核查。已登记条目仅注明关联，不计作新发现。

| 区域 | 结论 |
|---|---|
| 缓冲中转复制的 footprint 尺寸 | 核查中曾怀疑目标着陆点沿用源格式尺寸，经复核不成立：`tmpSrcLoc` 在 `d3d12_xs_cmdlist_copy.cpp:689-692` 明确将宽高设为 `dstFootprintW/dstFootprintH`，与 `:585-591` 的校验数值一致。本轮不列为缺陷；D3D-02 的验证用例仍应包含块尺寸不同的跨格式组合 |
| PSO 磁盘缓存作用域 | BoxPCXS 的 `.psolib` 使用稳定的适配器身份命名并以序列化内容哈希作为条目键（见 [运行时改造计划](D3D12_RUNTIME_REWORK_20261208.md) 的 PSO 条目与 [D3D12 集成说明](../D3D12_INTEGRATION.md) 的管线创建章节），未发现与 LARP `blobs.rs` 作用域规则直接对应的新问题 |
| 资源注册表令牌 | 登记令牌由 `scarlett_resource_registry.cpp:678` 的单调递增分配，`Clear` 不重置计数，未发现可达的令牌复用路径 |
| 独立 committed 的物理归属、BAR 路线与弱预算引用 | 仍属既登记的 H04a、H04b 范围；`scarlett_physical_budget.h` 的 `Snapshot` 已按文档化契约将置位堆容量与逻辑常驻字节对齐，本轮在该文件与 `scarlett_vram_budget.cpp` 中未发现新的不对称记账 |
| 稀疏池等待函数忽略等待结果 | `scarlett_sparse_buffer_pool.h` 的 `WaitForFenceLocked` 等待结果处理与已登记的 C04-UploadRetire 同类，处置要求相同，不计作独立新发现 |
| HWRT 压实尺寸 | 合法压实仍按源结构容量分配目标区间，为既登记的内存优化项，未发现新的尺寸错误 |
| 别名池待挂接计数 | 生产调用方在 `d3d12_xs_device_resources.cpp:2299-2317` 成功时登记、失败时记入拒绝，与计数增减配对，未发现新的不对称路径 |

## 6. 修复顺序与统一要求

1. 先修复 RES-01。该条目可导致同一物理区间被两个逻辑范围同时映射，属于正确性错误，且修复范围只限于单个队列类与单次调用。
2. 随后按同一原则成批修复 D3D-01 至 D3D-05：包装层失败必须通过 `RecordFailure` 在 `Close` 返回失败，不得以静默放弃代替错误报告。每一入口单独增加失败路径断言，避免以全局处理方式改变既有测试预期（如 `projected-query` 的标题视图外忽略）。
3. 同批处理 RES-04、RES-05 与 D3D-03：失败路径的预算登记、区间归还与大块复制均须与实际结果对称，并补充分配失败注入用例。
4. 其余条目按优先级处理：RES-02 涉及索引规模的长期增长；D3D-06 需要三类包装对象的本地存储一致性；D3D-07 在契约核对完成后统一注释与实现；D3D-08 在 Xbox 语义核对完成后决定实现或显式失败；RES-03 为独立一行修复。

统一要求：

- 每条修复必须包含能复现原错误行为的测试，且在修复前失败、修复后通过；只断言 `Close` 返回值不充分时，还须断言目的内容、预算或索引规模等实际结果。
- 不以删除必要复制、扩大同步范围或降低纹理质量解决上述条目。
- 改变错误码传播时，同步核对调用方对 `Close` 失败的处理，确认失败列表不会被提交。

## 7. 验证入口

构建与测试命令沿用 [D3D12 集成说明](../D3D12_INTEGRATION.md) 已有的入口，摘要如下。在 BoxPCXS 根目录执行，构建与转译并发不超过物理核心的二分之一。

```powershell
# 列出测试
pwsh -NoProfile -File ./d3d12_xs/build.ps1 -ListTests

# 运行单个测试（示例：写入别名 GPU 测试）
pwsh -NoProfile -File ./d3d12_xs/build.ps1 -Tests d3d12_xs_writable_alias_gpu_test.exe -Jobs 4

# 日常迭代：默认用例，不含标记为 slow 的四个长超时用例
pwsh -NoProfile -File ./d3d12_xs/build.ps1 -Gate quick -Jobs 4

# 完整验证：含慢速用例与必需依赖
pwsh -NoProfile -File ./d3d12_xs/build.ps1 -SkipBuild -Gate strict
```

与本文条目直接相关的既有测试入口包括：`projected-query`、`projected-buffer-copy`、`mip-overlap-copy`、`whole-copy`、`staged-copy`，以及 `d3d12_xs_texture_layout_test.exe` 中的 `ReleaseBinding` 平衡用例。新增用例应注册到同一测试可执行文件内，并遵守 `-Gate quick` 不选择长超时用例的既有规则。

## 附录 第二轮核查新增条目（2026-12-09，集成分支基线）

本附录基于集成分支 `audit-fix/integration` 的已提交代码（核查提交 `bf7e435`，其后记录提交 `63a15f2` 仅修改文档与两处测试夹具行），排查范围为本文 13 项与既有台账（Device Hung、别名、Barrier 总论、遮挡内部同步、Present、HWRT 压实、物理预算总量、稀疏跨队列 fence 等）之外的 API 入口、资源创建、PSO 文件、XMem、HWRT、描述符复制与队列等待值。每项均已逐行复核集成分支源码，并注明与参照契约的差异及测试覆盖。编号与本文 D3D、RES 条目独立。

### 第二轮修复与验收

以下记录实现状态。新增条目概要保留初始触发条件，XMEM-04、HWRT-01 和 DESC-03 的更正见表内证据。

| 条目 | 修复与独立证据 |
| --- | --- |
| API-06、API-08、WAIT-01 | 零列表在进入异步队列前返回，同步和异步准入拒绝直接提交 Bundle。等待地址最终不可访问且没有已知未完成生产者时报告 `ERROR_NOACCESS`。值未满足和有效的生产者依赖仍保持等待。真实 vtable 探针在基线得到空批后 `Signal=E_INVALIDARG`，候选前后均为 `S_OK`。 [队列入口](../../d3d12_xs/core/queue_state/queue_exec_present.cpp) · [等待判断](../../d3d12_xs/core/queue_state/queue_async_sync.cpp) · [修复前](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/baseline-vtable-probe.log) · [修复后](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/round2-candidate-vtable-probe.log) |
| API-01、API-03 | 不合法的谓词请求锁存失败并保留已锁存谓词。合法默认堆谓词及闭合列表重放的 GPU 回读继续覆盖。DSV 清除保留合法混合请求中的可写部分，全部不可写时 `Close` 返回 `E_INVALIDARG`。GDKX 的两种清除标志以外的位维持 LARP 参考的掩码语义。 [录制校验](../../d3d12_xs/core/cmdlist/cmdlist_barriers_queries.cpp) · [谓词回归](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/round2-isolated-predicated-copy.log) |
| API-02、API-04、API-05、API-07 | 应用描述符堆前验证整组输入，Reset 在改变列表状态前先解析初始 PSO。检查 Bundle 的类型和原生设备 COM 身份，原生列表的闭合状态由桌面运行时验证。Copy 和 Bundle 拒绝 ClearState。WARP 用例保留合法 Reset 重试、原生 Bundle 实际执行和零 Debug Layer 错误。 [命令列表](../../d3d12_xs/core/d3d12_xs_cmdlist_core.cpp) · [WARP 入口](../../d3d12_xs/test.cpp) |
| CRE-01 至 CRE-05 | 发布惰性对象前校验尺寸和合法 mip 范围。0x160 与 0x428 拒绝零地址。0x428 与 0x3F8 使用 GDKX `DESC1`，对采样反馈格式或非零 region 给出明确不支持。分配查询保留实际采样与能力约束，保留有证据的 Xbox 4 KiB 瓦片后备，3D 瓦片按有界尺寸及受检算术计算。真实 vtable 0x160 的零地址对照从 `S_OK` 且返回资源变为 `E_INVALIDARG` 且输出为空。 [Xbox 资源语义](../../d3d12_xs/scarlett_resource_format_policy.h) · [GDKX 布局](../../d3d12_xs/test_sdk_abi.cpp) · [修复后复现](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/round2-candidate-vtable-probe.log) |
| PSO-01 至 PSO-05 | 身份不足时使用内存库。驱动暂时拒绝已有快照时保留原快照和代次。缓存目录对发布者加排他租约，其他实例可读快照并继续内存编译。失败的待存条目保留并可重试，预热历史过滤截断记录。测试覆盖同进程与跨进程争用、持有者退出、故障注入与后续成功。离线 Runner 工具第一次真实编译并写入两个 PSO，第二次读取相同快照并命中 2/2。 [缓存实现](../../d3d12_xs/translated/translated_pipeline_library.cpp) · [D3D12 定向回归](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/round2-focused-pso.log) · [离线复读](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/round2-offline-pso-2.log) |
| XMEM-01 至 XMEM-03 | 按映射锁和物理页锁捕获同一代次，验证检查节区代次和，正在撤回 PFN 时稳定查询返回失败。非空别名枚举拒绝空回调，物理传输在复制前保护性读取全部所需 PFN。保护页尾部和已撤销 PFN 的 C ABI 对照通过。 [XMem 实现](../../xmem/xmem_compat.cpp) · [独立套件](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/candidate-xmem-test.log) |
| XMEM-04 核查排除 | 本机 Win32 `GetWriteWatch` 对两个脏页、容量 1 返回成功并回填一页。RESET 只清已返回页，下一次仍能得到剩余脏页。已有实现保留这份部分结果，新增回归核对原生和兼容 ABI。 [写监视对照](../../xmem/test.cpp) |
| HWRT-01 至 HWRT-03 | 录制前验证 AABB 步幅、计数与最后一个元素的字节跨度，预算累计饱和。GDKX 261000 和 Windows SDK 的 `AABBCount` 都是 `UINT64`，初始报告中的计数截断被排除。批次先有界完整快照，任一 CPU 数组元素不可读则在录制前退出，批次上限 4,096 个构建和 65,536 个总几何条目。重演入口传递设备、输入与录制错误，空批和 HWRT 关闭保留既定行为。 [HWRT 录制](../../d3d12_xs/hwrt/scarlett_hwrt.cpp) · [GDKX ABI](../../d3d12_xs/test_sdk_abi.cpp) |
| DESC-01、DESC-02 | 先判断输入是否与任何已注册标题 heap 的字节范围相交。已拒绝的重叠或 partial-overlap 输入不得转入外部 raw 回退。真正外部源先完整快照，目标无镜像时返回 `E_NOTIMPL` 并保留原槽。真实 0xC0 与 GPU 读回分别确认合法外部复制和拒绝后的值保留。 [描述符复制](../../d3d12_xs/descriptors/descriptor_shadow_pool.cpp) · [定向 GPU 回读](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/round2-focused-binding.log) |
| DESC-03 保持开放 | 本机 RTX 4070 Laptop 的 OPTIONS19 报告 4,080 个动态 sampler，含静态 sampler 时上限 2,048。已发布的 PCSH 将所有采样器索引限制到 2,047。支持高位槽需要同时改 Shader ABI 与混合 heap 策略。 [能力查询和 Shader 代码](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/descriptor-options19.log) |

**独立发现 D24S8 平面复制。** WARP 的 SDK footprint 格式为 39 / 60。Scarlett `CopyTextureRegionX` 以资源整体的格式族比较 plane footprint，两个位置分别为标题复制入口和宿主 Recorder。隔离录制中，合法 DSV 清除通过，后续 0x80 对 SDK footprint 返回 `DXGI_ERROR_UNSUPPORTED`。本轮清除回归改用独立原生队列回读深度 0.25 与模板 0xA5，两个清除断言和五个录制错误断言均通过。标题 plane Copy 保持开放。 [复制入口](../../d3d12_xs/core/d3d12_xs_cmdlist_copy.cpp) · [原生 Recorder](../../d3d12_xs/scarlett_native_transfers.h) · [录制失败](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/round2-dsv-isolated-telemetry.txt.close_fail.txt) · [独立像素回归](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/round2-strict.log)

**统一门禁。** 测试提交 `a32ee60`，叠加原工作区三处诊断源码。D3D12 DLL SHA-256 为 `d735ec0e9bc650f00d0374ccb8d46e88852fe24e474d54cd0d50ce0ca4e34ab4`，XMem DLL 为 `8e07cec23d06ad7f48c3ec4f3bf199daf9fadb987d43e224acdfbbafcee17f01`。Strict 在 GPU、XMem、SDK 均必需时 **315/315**，零失败、跳过或阻塞。另跑三项真实 GPU 回归 **3/3**，包括无效 AABB/保护页拒绝、合法投影 AABB、压实回读与谓词重放。独立 GDKX 261000 编译断言和完整 XMem 套件均通过。 [严格门禁](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/round2-strict.log) · [DXR 与谓词](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/round2-dxr-verified.log) · [SDK ABI](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/round2-candidate-sdk-abi.log)

**确定性图像。** Release XSS、FSR Off、960×540、60 帧 × 4 dispatches。PC 与 BoxPCXS 的冷、热结构化检查均通过。候选与第一轮相同目标的末帧 BMP 逐字节一致。 [PC 与冷热回放](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/deterministic-demo/20261209-203315-275/report.json)

**同负载配对计时。** 交替运行三组 Release A/B。A 使用第一轮验证的 D3D12 与 XMem DLL，B 使用本轮候选，其余二进制与 PCSH Pack 逐哈希一致。每组显式 FSR Off，候选与基线的 19,260 Draw、4,440 cluster dispatch、1,920 indirect 命令、361 个列表及描述符和 UMA 更新计数一致。六轮的冷、热共 12 次运行全部通过，所有末帧 BMP 完全相同。 [A/B 原始报告](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/timing-ab)

| 三轮中位数 | A 第一轮冻结版本 | B 第二轮候选 |
| --- | ---: | ---: |
| 冷启动帧时 P50 / P95 / P99（ms） | 13.194 / 19.465 / 19.951 | 12.164 / 16.261 / 17.204 |
| 热运行帧时 P50 / P95 / P99（ms） | 13.853 / 20.524 / 21.469 | 13.598 / 18.098 / 18.423 |
| 热运行 CPU 录制 / 提交均值（ms） | 10.914 / 3.991 | 10.440 / 3.885 |
| 热运行 GPU 执行均值（ms） | 1.233 | 1.331 |
| 冷 / 热进程 Private Commit 采样峰值（MiB） | 515.93 / 435.10 | 508.73 / 428.65 |

三组热运行 P95 的配对差为 −1.096、−2.426、−3.325 ms。采样窗口为每轮 54 个计时帧，数值反映两件兼容层二进制一起替换的结果。GPU 执行时间和 CPU 录制、提交各自统计。

### 第二轮候选实机启动回归

测试 `5213e4b` 台账中的候选二进制。真实游戏使用 XSS、FSR Off、1280×720 → 1920×1080、370 秒时限，启用 DRED 与同步诊断，开场过场开始时停止发送输入。三组分别复制同一份设置、存档和 PSO 种子，使用同一 SHA-256 为 `CAE0BCC38215F2443446D902615EF81120FF45D35C268A6CC37A61431494D50A` 的 Shader Pack。移除各自输出目录前缀后，设置和 Runner manifest 一致，其余 13 个运行时文件逐哈希一致。

| D3D12 SHA-256 前缀 | XMem SHA-256 前缀 | 进程结果 | 3D 帧 |
| --- | --- | --- | ---: |
| `D735EC0E` | `8E07CEC2` | 菜单预热期间于 21.406 秒退出，`0x80000003`，Compute 712/1034、Graphics 0/256。 [报告](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/game_verify_20261209/game/playtest_report.json) · [崩溃日志](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/game_verify_20261209/game/telemetry.txt.crash.txt) | 0 |
| `E32E4830` | `8E07CEC2` | Compute 1034/1034、Graphics 1323/1323。111.59 秒进入开场，370.015 秒按时结束（`timeout_ok`）。 [报告](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/game_control_prev_d3d12_20261209/game/playtest_report.json) · [室内场景截图](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/game_control_prev_d3d12_20261209/game/shot3d_0045.png) | 180 |
| `D735EC0E` | `806C48F4` | 菜单预热期间于 20.187 秒复现相同断点，Compute 699/1034、Graphics 0/256。 [报告](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/game_control_prev_xmem_20261209/game/playtest_report.json) · [崩溃日志](../../../vicebox/runner/build/larp_targeted_repairs_round2_20261209/game_control_prev_xmem_20261209/game/telemetry.txt.crash.txt) | 0 |

两次崩溃均在首个自动输入前，游戏模块 RVA `0x2219650` 执行 `int3`，前一条指令为 `call [rax+0x30]`，首四个栈帧 RVA 一致。两次设备移除原因查询均返回 `S_OK`，已计数的录制和 `Close` 失败均为 0。回归随候选 `d3d12_xs.dll` 在两版 XMem 上复现，具体接口和触发条件仍待定位。复核时需取得该间接调用的实际目标、返回值及断点路径，并与旧 D3D12 同位置对照。

旧 D3D12 对照的 3D Present 帧时中位数为 1,323.93 ms，P95 为 3,060.78 ms。采样 Private Commit 峰值为 16,631.45 MiB，工作集峰值为 16,009.56 MiB。新版没有 3D 样本，本次实机只能对照启动结果。室内光照、几何与既有 Device Hung 仍按原台账验收。 [运行时改造台账](D3D12_RUNTIME_REWORK_20261208.md)

#### 菜单断点的分配差异

断点前的 `0x4FAC3D7` 收到游戏分配函数返回的空指针。失败请求为 `0x3B000` 字节、`0x80` 对齐，发生在同一路径调用 `CreatePlacedResourceX1`（`0x428`）之前。无调试器的重复运行在新版失败前采到容量 1,339,031,552 字节、空闲 88,784 字节、最大连续空块 21,120 字节。旧版对照通过该窗口，采样峰值时仍有 51,693,328 字节空闲。 [断点寄存器与堆栈](../../../vicebox/runner/build/larp_runtime_followup_20261209/startup-trace-retry/debugger.log) · [新版池采样](../../../vicebox/runner/build/larp_runtime_followup_20261209/startup-allocator-new/allocator.jsonl) · [旧版池采样](../../../vicebox/runner/build/larp_runtime_followup_20261209/startup-allocator-old/allocator.jsonl)

两版调试器跟踪各捕获 466 个分配查询、90 种输入。唯一不同的回包是 1920×1080、单采样、同时请求 RT / UAV 的 RGB9E5（格式 `0x43`）。标题从 Device8 `0x360` 取回大小，随后在同一池的相同起始偏移实占新版 `0x10E0000`、旧版 `0x800000`，差 8.875 MiB。修复保留对宿主 RT / UAV capability 和实际分配合法性的校验，为标题单采样 RGB9E5 返回打包格式的足迹。宿主纹理物化仍按其实际格式核算。 [新版查询与紧随的池分配](../../../vicebox/runner/build/larp_runtime_followup_20261209/alloc-query-new/debugger_query.log) · [旧版查询与紧随的池分配](../../../vicebox/runner/build/larp_runtime_followup_20261209/alloc-query-old/debugger_query.log) · [足迹计算](../../d3d12_xs/core/d3d12_xs_device.cpp) · [宿主实际预算](../../d3d12_xs/core/d3d12_xs_device_resources.cpp)

#### 专项修复后的收尾

RGB9E5 ABI 用例对旧候选读到 17,694,720 字节并失败，修复版在 0xC8 和 Device8 0x360 均返回 8,388,608 字节，0x360 单项 detail 一致。修复版实机 370.016 秒按时结束，200 个 3D 帧。相同本机门禁验证 D24S8 平面 0/1 足迹 39/60 的原生像素回读，0x80 普通与 0x2A8 Flags 入口均通过，错 plane 的 Close 返回 `E_INVALIDARG`。窗口比例 GPU 测试和同原生设备的 InfoQueue 回调生命周期测试均通过。 [旧 DLL ABI](../../../vicebox/runner/build/larp_runtime_followup_20261209/packed-hdr-old-abi.log) · [修复 ABI](../../../vicebox/runner/build/larp_runtime_followup_20261209/packed-hdr-fixed-abi.log) · [Strict 316/316](../../../vicebox/runner/build/larp_runtime_followup_20261209/strict-depth-twin.log) · [画面验收台账](D3D12_RUNTIME_REWORK_20261208.md#rgb9e5-启动修复与显示复验)

### 新增条目概要

| 编号 | 优先级 | 问题 | 位置（集成分支） |
|---|---|---|---|
| API-08 | P1 | 空批次执行命令后续永久污染队列依赖状态 | `queue_state/queue_exec_present.cpp:2035-2039、4266-4269` |
| API-01 | P1 | 谓词设置对无效参数与 COPY 列表清除谓词后报告成功 | `cmdlist/cmdlist_barriers_queries.cpp:3844、3880-3911` |
| CRE-01 | P1 | UMA 惰性创建接受无效维度组合并返回成功代理 | `d3d12_xs_device_resources.cpp:4548、4604、4969` |
| PSO-01 | P1 | 适配器身份查询失败时以全零身份读写磁盘缓存 | `translated/translated_pipeline_library.h:39-79`、`translated_pipeline_library.cpp:826-852` |
| PSO-02 | P1 | 重新打开把驱动拒绝误判为空库，下一保存覆盖完好文件 | `translated/translated_pipeline_library.cpp:1004-1051` |
| HWRT-01 | P1 | AABB 字节数乘加溢出且计数字段截断 | `hwrt/scarlett_hwrt.cpp:3146-3151` |
| DESC-01 | P1 | 范围相交的复制被拒后经回退路径前向复制并破坏源槽位 | `descriptors/descriptor_shadow_pool.cpp:2370-2388、2405、3241-3258` |
| API-02 | P2 | 描述符堆设置静默丢弃非着色器可见堆 | `d3d12_xs_cmdlist_core.cpp:2213-2218、2235` |
| API-03 | P2 | 深度模板清除的标志掩码使请求无效却报告成功 | `cmdlist/cmdlist_barriers_queries.cpp:2598-2611` |
| API-04 | P2 | 无法解析的初始 PSO 在延迟创建与 Reset 路径被静默忽略 | `d3d12_xs_cmdlist_core.cpp:1625-1667`、`d3d12_xs_device.cpp:1014-1034` |
| API-06 | P2 | Bundle 列表经队列直接提交未被拒绝 | `queue_state/queue_exec_present.cpp:2445-2446、2586` |
| API-07 | P2 | ClearState 在 COPY 列表静默返回，在 BUNDLE 列表直达桌面端 | `d3d12_xs_cmdlist_core.cpp:2108-2113` |
| CRE-02 | P2 | 放置地址为零被当作提交资源创建成功 | `d3d12_xs_device.cpp:1885-1891、1910-1913` |
| CRE-03 | P2 | 采样反馈格式未拒绝，描述区域被丢弃且读回恒为零 | `d3d12_xs_device.cpp:593-594、1885-1891`、`scarlett_resource_proxy.h:1019` |
| PSO-03 | P2 | 同一文件多实例或多进程写入无保护，整库后写覆盖先写条目 | `translated/translated_pipeline_library.h:287`、`translated_pipeline_library.cpp:280-307、783` |
| PSO-04 | P2 | 待存条目失败被丢弃，关停保存失败无报告 | `translated/translated_pipeline_library.cpp:1407-1426` |
| XMEM-01 | P2 | 节区代次捕获与校验均可被并发变更绕过 | `xmem/xmem_compat.cpp:1742、1751、1768` |
| XMEM-03 | P2 | 物理页数组未经保护直接读取 | `xmem/xmem_compat.cpp:92` |
| XMEM-04 | P2 | 写监视查询失败时丢弃驱动回写的所需页数 | `xmem/xmem_compat.cpp:2762-2781` |
| HWRT-02 | P2 | 批量与几何描述符数组未经保护逐项复制且数量无上限 | `hwrt/scarlett_hwrt.cpp:1594-1596、1664-1666` |
| HWRT-03 | P2 | 重演入口在解包失败与异常时返回成功 | `hwrt/scarlett_hwrt.cpp:1649、1652、1688-1690` |
| DESC-02 | P2（条件触发） | 非镜像堆外部复制丢弃源字节仍标记可用并报告成功 | `descriptors/descriptor_shadow_pool.cpp:2378、3247-3258` |
| WAIT-01 | P2 | 等待值在不可读与零地址时执行层永久等待，录制层与执行层语义相反 | `cmdlist/cmdlist_barriers_queries.cpp:1264-1270`、`queue_state/queue_async_sync.cpp:507、568-571` |
| API-05 | P3 | ExecuteBundle 对非 Scarlett 列表不校验直达桌面端 | `d3d12_xs_cmdlist_core.cpp:3159-3174、3211` |
| CRE-04 | P3 | 分配信息查询以重试链修复无效描述符后返回具体尺寸 | `d3d12_xs_device.cpp:491-502` |
| CRE-05 | P3（潜在） | 三维瓦片分配查询缺少上限检查且乘加未检查溢出 | `d3d12_xs_device.cpp:172、188-213` |
| PSO-05 | P3 | 用例记录本直接追加非原子，截断行被接受并长期保留 | `translated/translated_pipeline_library.cpp:554、583、716-721` |
| XMEM-02 | P3 | 别名枚举在回调为空且字节数为正时报告成功 | `xmem/xmem_compat.cpp:1948` |
| DESC-03 | P3（条件触发） | 着色器可见采样器堆固定 2048 槽位 | `descriptors/descriptor_heaps.cpp:520-524` |

### API 组

**API-01 谓词设置对无效参数与 COPY 列表清除谓词后报告成功（P1）。** `VTableSetPredicationX` 在 COPY 列表或缺少桌面端时直接返回（`cmdlist_barriers_queries.cpp:3844`）；偏移未对齐、操作枚举非法、范围越界或堆类型为 UPLOAD、GPU_UPLOAD、READBACK 时，清除桌面谓词后返回（`:3880-3911`），录制状态保持成功，后续绘制失去谓词门控而无谓词执行。同函数对已关闭列表在 `:3837` 记录失败，处理不一致。环境禁用硬件谓词的分支（`:3868`）为既定功能开关设计，不计入本条。测试仅覆盖 DIRECT 列表上对齐的 DEFAULT 堆有效谓词（`RunPredicatedBufferCopyOracle`）。修复方向：无效参数与 COPY、BUNDLE 列表调用记录失败；常态上传堆谓词如需支持，应走暂存与发布路径而非清除。

**API-02 描述符堆设置静默丢弃非着色器可见堆（P2）。** `SetDescriptorHeapsX` 在 `Visible()` 为空时不生成原生条目，也不记录失败（`d3d12_xs_cmdlist_core.cpp:2213-2218`），随后以缩减后的数量更新活动堆数组（`:2235`）。`BindDescriptorHeaps` 的着色器可见性与堆类型校验（`scarlett_command_recording.h:45-49`）因此从未执行。标题堆的保留与镜像登记同样随该条目一并省略。测试均为可见堆有效路径。修复方向：非可见标题堆计入参数错误并记录失败，或将标题堆登记保留与原生条目缺失分开报告。

**API-03 深度模板清除标志掩码使请求无效却报告成功（P2）。** `ClearDepthStencilX` 先以深度与模板两比特掩码过滤未知位，再按只读深度、只读模板或无模板格式去除对应位，结果为零时返回成功（`cmdlist_barriers_queries.cpp:2598-2611`），深度或模板实际未清除。同函数对深度越界、坏矩形、坏视图均返回失败，与掩码处理不一致，也与只读深度模板不可清除的契约不一致。测试无只读清除用例。修复方向：掩码后为空时记录失败；未知标志位在调试层口径下报告。

**API-04 无法解析的初始 PSO 在延迟创建与 Reset 路径被静默忽略（P2）。** `ApplyInitialPipelineState` 的计算分支在注册表未命中且解包失败时直接返回（`d3d12_xs_cmdlist_core.cpp:1633-1650`），图形分支在解包失败时不绑定任何状态（`:1657-1666`）；延迟绑定创建路径仅检查录制状态，Reset 末尾仍返回成功。`SetGraphicsPipelineX` 在注册表返回 `E_NOINTERFACE` 时清零当前管道并返回（`d3d12_xs_cmdlist_binding.cpp:2463-2490`，集成分支提交 `bf7e435`）。同一参数在标准视图路径于 `VTableStandardSetPipelineState` 与创建入口非延迟分支被报告为 `DXGI_ERROR_NOT_CURRENTLY_AVAILABLE`。测试的初始状态用例均为有效 PSO。修复方向：三条路径统一报告不可用，延迟绑定在首次绘制需求时同样不得以空管道代替。

**API-05 ExecuteBundle 对非 Scarlett 列表不校验（P3）。** 仅当 bundle 的 vtable 属于本包装层时才校验类型、关闭状态与录制状态；其他指针未经校验直接传入桌面 `ExecuteBundle`（`d3d12_xs_cmdlist_core.cpp:3159-3174、3211`），其结果为 void，父列表无从报告。可达性受限：标题正常情况下只持有本层创建的 bundle，外来指针本身已是无效调用。修复方向：两种情形统一校验。

**API-06 Bundle 列表经队列直接提交未被拒绝（P2）。** 队列准入条件只检查关闭、录制状态与流合法，不检查列表类型（`queue_exec_present.cpp:2445-2446`），Bundle 的桌面对象进入原生批次（`:2586`）。契约要求 bundle 必须经 `ExecuteBundle` 在直接列表中运行，与本仓库 `VTableExecuteBundle` 的类型校验不一致；Signal 报告的完成与 bundle 内容是否在桌面端运行无关。测试仅覆盖经父列表执行的路径。修复方向：队列入口拒绝 BUNDLE 类型并记录队列依赖失败。

**API-07 ClearState 在 COPY 列表静默返回，在 BUNDLE 列表直达桌面端（P2）。** 翻译 COPY 列表直接返回且无失败记录（`d3d12_xs_cmdlist_core.cpp:2108-2110`）；BUNDLE 列表未被排除，桌面 `ClearState` 的结果不进入录制状态（`:2113`）。同仓库 `RecordGraphicsState` 对非 DIRECT 列表记录 `DXGI_ERROR_INVALID_CALL`，bundle 限制亦明确排除 ClearState。测试无 COPY 与 BUNDLE 调用用例。修复方向：按列表类型统一校验并记录失败。

**API-08 空批次执行命令后续永久污染队列状态（P1）。** 列表指针为空、数量为零或标志含未知位时，初始结果停留在 `E_INVALIDARG`（`queue_exec_present.cpp:2035-2039`），批次结束无条件调用 `RecordQueueDependencyFailure`（`:4266-4269`）。该函数以比较交换仅写入首个失败（`queue_async_sync.cpp:389-398`），此后 Signal、Wait 与 Execute 永久返回该失败。空批次不执行任何列表即把整个队列置为确定性失败状态，而同函数对已证明为空的单个列表作为成功无操作处理，异步入口对零数量仅作回退处理。接口本身为 void，`E_INVALIDARG` 无返回通道，将其转换为永久队列失败超出可见失败范围。测试夹具在调用前拦截零数量情形，覆盖值为零的入口行为未被验证。修复方向：零数量批次按成功无操作返回，不写入队列依赖失败。

### CRE 组（资源创建）

**CRE-01 UMA 惰性创建接受无效维度组合（P1）。** `CreateUmaResource` 只拒绝空描述符与零宽度（`d3d12_xs_device_resources.cpp:4548`）。Texture2D 高度为零、Texture1D 高度不为 1、非缓冲资源深度为零、层级数超限、非缓冲格式为 UNKNOWN、维度枚举非法均不被拒绝；布局查询失败只影响标题元数据字节数（`:4604`）。惰性代理创建仅检查回调、设备与接口标识（`scarlett_resource_proxy.h:487-496`），标题地址路径直接返回成功代理（`d3d12_xs_device_resources.cpp:4969-4973`），错误延迟至物化。同一描述符走无标题地址的同步创建路径会被桌面驱动拒绝。对照 LARP `resource.rs` 的 `footprint` 与 `committed`：零字节、非二级幂对齐、未知格式均返回 `None` 并报告 `E_INVALIDARG`。测试均为有效描述符。修复方向：惰性路径复用同一描述符校验函数，校验失败在创建入口返回。

**CRE-02 放置地址为零被当作提交资源创建成功（P2）。** 两个放置入口把地址原样转为标题地址传入 `CreateUmaResource`，全程不检查零值（`d3d12_xs_device.cpp:1885-1891、1910-1913`）。地址为零时按无标题地址的提交资源同步创建并成功，资源实际地址与调用方所指位置无关，调用方无法从返回值区分。对照 LARP `resource.rs` 的 `create_at_address` 对零地址返回 `E_INVALIDARG`。测试无零地址用例。修复方向：放置入口拒绝零地址。

**CRE-03 采样反馈格式未拒绝且区域被丢弃（P2）。** 格式 187、188 已有常量与桌面格式翻译（`scarlett_resource_format_policy.h:35-36、173-176`），创建入口从不按格式拒绝；0x428 入口把 `D3D12_RESOURCE_DESC1` 按 `D3D12_RESOURCE_DESC` 使用，`SamplerFeedbackMipRegion` 从未读取（`d3d12_xs_device.cpp:1885-1891`），代理读回时该区域恒为零（`scarlett_resource_proxy.h:1019`）。同一仓库的分配信息查询与 `GetCopyableFootprints1` 对非零区域均返回失败标记（`:593-594、2277-2278`），创建路径与之不一致。对照 LARP 三处均拒绝采样反馈格式并清空输出。测试无采样反馈创建与区域断言。修复方向：创建入口对格式 187、188 返回 `E_NOTIMPL` 并清空输出；若决定支持桌面格式，则必须保留区域并在读回时报告。

**CRE-04 分配信息查询以重试链掩盖无效描述符（P3）。** 桌面查询返回最大值后，代码依次清零对齐、将样本数改为 1、清零标志并重试（`d3d12_xs_device.cpp:491-502`），任一次成功即返回具体尺寸。非二级幂对齐、样本数不受支持、无效标志组合因此得到确定结果并被标题用于代际分配规划。对照桌面契约与 LARP `footprint`：无效描述符应以最大尺寸表示失败。测试仅核对有效缓冲描述符。修复方向：删除以修改描述符重试的链，失败直接返回最大值标记。

**CRE-05 三维瓦片分配查询的乘加未检查溢出（P3，潜在）。** 三维分支在计算前不检查宽度、高度、深度的零值与上限（`d3d12_xs_device.cpp:164-213`），`rawBytes` 与对齐后边长乘积均为未检查乘法，对齐辅助为加法回绕式实现；同函数二维分支有完整上限检查。须说明当前可达影响受限：瓦片候选值仅在桌面结果非最大值时被采用（`:503`），桌面有效范围内的输入不会溢出。本条确认的是表达式与校验本身不符合 LARP 的受检算术契约及同函数既有标准。修复方向：三维分支补上限检查并改用受检乘加。

### PSO 组（缓存文件完整性）

主 `.psolib` 路径的文件头校验与临时文件加重命名发布本身成立。下列问题为其外的新发现。

**PSO-01 适配器身份查询失败时以全零身份读写磁盘（P1）。** 身份查询在加载失败、工厂或枚举失败时返回全零结构（`translated/translated_pipeline_library.h:39-79`），其 `hasHardwareIds` 标记在生产代码中从未被读取。打开路径无条件以该身份生成文件头与文件名（`translated_pipeline_library.cpp:826-852`）。不同适配器可映射到同一文件名与全零保留字段，头校验在全零预期面前通过，他适配器载荷被交予驱动。静态采样器条目的供应商门槛仅使含静态采样器的条目键不入磁盘，其余条目仍读写同一文件。对照 LARP `blobs.rs` 与其不变量测试 `legacy_windows_blobs_are_ignored_and_incomplete_identity_reuses_only_memory`：原生 Windows 身份不完整时只使用进程内条目。本条直接违反该类契约。测试手工设置完整身份，未覆盖查询失败路径。修复方向：`hasHardwareIds` 为假时禁用磁盘范围，只保留进程内库。

**PSO-02 重新打开把驱动拒绝误判为空库，下一保存覆盖完好文件（P1）。** 重新打开时若头校验通过而 `CreatePipelineLibrary` 返回非过期类失败（例如内存不足），代码继续执行空库创建分支，清零条目集合与代次并报告成功（`translated_pipeline_library.cpp:1019-1051`）。此后任一新条目的保存将以近空库覆盖整份完好文件，旧条目永久丢失且无日志与计数。打开路径对同一失败保留失败状态直接返回（`:887-897`），与重新打开路径不一致。测试注入的是载荷与空库同时失败的情形，载荷失败而空库成功的差异情形未被覆盖。修复方向：重新打开失败时保留原状态并返回失败，禁止以空库替换已有发布快照。

**PSO-03 同一文件多实例或多进程写入无保护（P2）。** 头文件注释要求每适配器与目录仅一个写入者（`translated_pipeline_library.h:287`），实现中只有实例级保存互斥量（`translated_pipeline_library.cpp:783`）。两个实例或进程以相同路径打开时各自加载快照、各自序列化整库，发布以重命名无条件覆盖目标（`:280-307`）。临时文件名保证读者不读到半文件，但后到者以打开时刻的快照覆盖先到者此后新增的条目，先写者的新条目静默丢失，无错误返回与计数。对照 LARP 每条目独立文件、已存在不重复写入。测试无同路径多实例用例。修复方向：同路径第二个写入者应被拒绝或每次保存前重新合并磁盘快照。

**PSO-04 待存条目失败被丢弃，关停保存失败无报告（P2）。** 待存队列在存储前已整体取出且计数清零，存储返回值被强制丢弃（`translated_pipeline_library.cpp:1423、1426`），运行期关停路径同样丢弃保存结果。调用方在入队时已得到成功，失败时不重新入队、无计数、无日志，下次运行仅表现为重复编译。独立工具路径对同一接口记录失败并返回失败，与运行期调用方不一致。测试在接口层面核对返回值，证明接口可返回失败；生产调用方丢弃结果无断言。修复方向：失败计数并保留待存项，关停路径至少记录一次失败。

**PSO-05 用例记录本直接追加非原子（P3）。** `WarmPipelineUsageBook::Note` 的立即持久化以追加模式直接写入目标文件（`translated/translated_pipeline_library.cpp:716-721`），写入结果被丢弃且不刷新，绕开同结构批量保存的临时文件加发布方式。进程在使用中终止时最后一行可被写入一半，加载时残缺行被接受并在后续保存中长期保留（`:583、609-610`），占用上限名额。影响限于预热提示集，不影响主 `.psolib` 正确性。测试无追加中断用例。修复方向：追加路径改用与批量保存相同的发布方式，或加载时拒绝不完整末行。

### XMEM 组

**XMEM-01 节区代次捕获与校验均可被并发变更绕过（P2）。** 捕获时先读取代次求和（`xmem/xmem_compat.cpp:1742`），随后才读取映射代次写入令牌（`:1751`），两者之间没有复核。校验时映射代次相等即直接返回真，不再比较求和（`:1768`）。物理页释放先逐页递增节区代次、全部处理完毕后才递增映射代次。变更发生在求和读取之后、代次读取之前时，令牌保存变更前的求和与变更后的代次，此后永远通过相等检查。测试均为顺序执行。

**XMEM-02 别名枚举在回调为空且字节数为正时报告成功（P3）。** `ByteCount == 0 || !Callback` 时直接返回真（`:1948`），未做任何枚举。调用方无法区分已枚举与未枚举。同文件其他入口对空输出参数均返回失败并设置错误码。测试始终传入有效回调。

**XMEM-03 物理页数组未经保护直接读取（P2）。** `CollectCompatSectionRuns` 循环内直接读取页数组元素（`:92`），同文件为另一查询入口提供了带保护的读取辅助（`:281-290`，`:1884` 调用），本路径未使用。调用方给出的页数大于数组实际可读范围且所需字节未满足时，处理结果为进程异常终止而非返回失败。该函数同时被内部页传递与公共枚举入口调用。测试仅传入有效数组。

**XMEM-04 写监视查询失败时丢弃所需页数（P2）。** `GetWriteWatch` 的回写页数在失败后被无条件清零（`:2762-2781`）。头文件约定仅在参数无效、范围不受支持或跨越分配边界时清零计数（`xmem_write_watch.h:33`），容量不足时调用方无法从输出取得所需容量，只能反复猜测放大，且与参数无效混为同一结果。测试的容量始终不小于实际脏页数。

### HWRT 组

**HWRT-01 AABB 字节数乘加溢出与计数字段截断（P1）。** AABB 字节数为乘加表达式（`hwrt/scarlett_hwrt.cpp:3146`），操作数来自标题几何描述，无溢出检查；完整 64 位计数被赋给桌面描述的 32 位字段（`:3150`）。例如计数 16777217、步幅 2 的 40 次方时字节数回绕为 24，后续源缓冲校验与暂存上限校验均通过，而驱动描述仍含原计数与步幅，GPU 读取范围远超已校验范围。预构建信息路径存在相同截断（`:1548`）。测试仅单个 AABB 用例。

**HWRT-02 批量与几何描述符数组未经保护逐项复制（P2）。** 两处按调用方数量直接对描述符数组逐项复制，循环前无上限（`:1594-1596、1664-1666`）；几何复制内部对数量的上限检查发生在批量数组已逐项读取之后，无法保护批量数组本身。函数虽声明 `noexcept` 并以 `catch (...)` 包裹，但工程以 `/EHsc` 编译（`build.ps1:253`），该模式不捕获硬件异常。数组无效或数量超限时结果为进程异常终止。测试均为有效数组与正常数量。

**HWRT-03 重演入口失败时返回成功（P2）。** 命令列表解包失败、设备获取失败或设备不匹配时返回成功（`:1649、1652、1658`）；异常进入捕获后同样返回成功（`:1688-1690`），此时已汇集的请求尚未执行。该接口以 HRESULT 向标题报告结果，返回成功即表示重演完成。测试仅覆盖空参数成功情形。

### DESC 组（描述符复制）

**DESC-01 范围相交的复制被拒后经回退路径前向复制破坏源槽位（P1）。** 正常复制路径检测到同堆源与目的范围相交即返回 `E_INVALIDARG`（`descriptors/descriptor_shadow_pool.cpp:2405`）。设备层在取得该错误且外部源有效时改走回退复制（`core/d3d12_xs_device_descriptor_io.cpp:162-179`），该函数没有任何范围相交检查，按下标递增逐槽写入，每槽先清空目的槽镜像字节再写入源字节（`:2370-2388、3241-3258`）。目的范围位于源范围之后时，先处理的槽会改变其后源槽，读到的已是被覆盖数据，并静默报告成功。测试的复制用例均为不相交范围。

**DESC-02 非镜像堆外部复制丢弃源字节仍报告成功（P2，条件触发）。** 目的堆无镜像时，每槽仅写入空描述符并标记为已初始化的原生状态（`descriptors/descriptor_shadow_pool.cpp:3247-3256`），随后回退复制返回成功（`:2378、2388`）。`CanMirror` 对无镜像堆直接放行（`:3133`）。触发条件真实存在：镜像分配上限为 16 MiB，超出上限的堆不建立镜像，经回退路径即可到达。后续绑定使用空描述符。测试的目的堆均为带镜像的堆。

**DESC-03 着色器可见采样器堆固定为 2048 个槽位（P3，条件触发）。** 采样器堆的原生可见数量无条件设为保证下限，设备报告的上限虽已读入却未用于定尺寸（`descriptors/descriptor_heaps.cpp:520-524`）；绑定解析对采样器堆在起始下标达到该数量时返回 `E_INVALIDARG`（`descriptors/descriptor_tables.cpp:4694-4695`）。当设备报告更大上限且标题据此绑定靠后槽位时，创建成功但绑定必然失败，与 CBV 堆的溢出租借处理不对称。测试无超 2048 槽位用例。

### WAIT 组

**WAIT-01 等待值不可读与零地址时执行层永久等待，录制层与执行层语义相反（P2）。** 录制层对比较码超出 NEVER 至 ALWAYS、标志高位、零地址与未对齐地址返回失败并写入录制状态（`cmdlist/cmdlist_barriers_queries.cpp:1264-1270`），整条命令列表在关闭时失败。执行层对零地址、未对齐地址以及不可读且无在途生产者的等待直接返回未满足（`queue_state/queue_async_sync.cpp:507、568-571`），队列停留在调度器中且无进展路径；等待值判定对未知比较码默认返回不满足（`queue_state/queue_recorded_sync.h:50`）。对照 LARP `list.rs` 的 `ValueWait`：已知比较码精确执行，未知码、零地址与不可读一律视为满足，仅 32 位掩码等待按 4 字节读取。当前实现使单个不可读等待能令列表关闭失败，或在执行期令队列永久挂起，两种结果均与对照语义相反；标题在录制后解除等待地址映射即可触发执行期情形。本条需先核定 Xbox 契约下无效等待的可见结果（记录失败、视为满足或队列失败三选一），再统一两层。测试仅使用有效对齐地址与 EQUAL 比较，未覆盖未知码、零地址、不可读与高位标志。

### 本轮已检查且未发现新问题的区域

| 区域 | 结论 |
|---|---|
| 命令分配器 Reset | 刷新、跟踪栅栏等待与原生 Reset 的失败均向上返回，未发现静默成功 |
| 栅栏与队列信号对设备移除哨兵的处理 | Signal 与 Wait 拒绝最大值哨兵，进度检查对移除哨兵返回设备移除原因 |
| 查询堆创建 | 输出指针在失败时复位，未发现成功假象 |
| 采样器堆创建主路径 | 参数校验成立；DESC-03 仅涉及可见数量上限的条件情形 |
| 标准槽 WithClear 创建入口 | 描述符交予桌面驱动创建，空指针、零宽度、未对齐由驱动拒绝，未发现本地绕过 |
| 主 `.psolib` 文件头校验与原子重命名 | 魔数、版本、适配器身份、驱动版本、校验和与负载长度校验成立，发布为临时文件加重命名；问题集中于 PSO-01 至 PSO-04 的身份、重新打开、并发写入与失败丢弃 |
