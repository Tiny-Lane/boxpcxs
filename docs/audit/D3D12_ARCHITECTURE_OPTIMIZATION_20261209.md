# BoxPCXS D3D12 架构优化报告

> 源码快照：`audit-fix3/arch-cleanup@ea9b082`。本轮六路只读源码与已有回执，没有构建或重跑。本文只列需要设计或实测的优化，不计入可直接清理项；[确定冗余](REDUNDANCY_CLEANUP_PLAN_20261209.md)和[LArp 对照/正确性问题](D3D12_RUNTIME_REWORK_20261208.md)分别维护。术语中的“优化”指待验证机会，不表示已有性能收益。

## 1. 先保护什么

- 首先闭合 R116 lease 复用、C10 延迟 UMA registry 及 C11 查询堆保活。描述符据以复用的内容代次、PFN/映射代次、recording lease 与提交后的 fence 可见性不可用提速换掉。
- 维持现有 Queue/Descriptor/UMA 分工；优先让每层消费上游已验证的计划和身份，避免跨层增加另一个全局缓存、重复统计或 ABI。真实生产者依赖、独立 GPU 数据 oracle 与失败路径必须保留。
- 现有清理计划记载快速门禁 15 套件/318 用例通过，是该实施批次的旧回执。它不验证以下优化，也不替代同版本 Strict、真实 Present 或复现路线。Voxel 已有两份 Present 失败证据，所以该模式不适合直接作性能基准。仅作记录示例：非 Present 的 `xbox-voxel-demo-runner/results/20261210-014414-965/report.json` 冷/热中位 11.079/11.240 ms，DLL `e4c0e9f9…`、源码身份未知，不可对比其他 DLL 候选得到收益。

## 2. 九个方向与决策条件

| 方向 | 当前行为与建议 | 首要指标与验收 |
| --- | --- | --- |
| A01 描述符决策与带代次短路（优先） | P01/R06 已有 plan 与热点复用。LazySrv 单次 VA 解析重复找记录、投影；NEW-DESC-1 表明缓存指针不能直接解引用。先做 bridge 内强引用、分片锁下记录/代次复验，再让后续同次决策消费；不先做常驻槽位 ABI 迁移。 | 每 Draw/Dispatch 的真实 replay 解析、分片锁 CPU 时间、lease 复用率、fallback 率。验原地更新、回放、地址复用、异步提交及 R137 真图形动态索引；R116 不关不扩快速复用。 |
| A02 UMA 局部增量和生命周期（优先） | R128 仍用全局 `BufferMutationEpoch` 作 Buffer plan 准入；先区分外部写入、局部失效和不相关失效，再考虑细分区间或物理归属代次。局部 dirty 摘要不能覆盖无可见写入的未知所有权；C10 必须先解。 | 每次渲染固定工作量下的 unrelated invalidation、plan hit/miss、重扫字节和 CPU P95；用无关写入、有交叉区间、XMem 重映射、同时多队列、既有 mixed ownership oracle 对照，GPU 字节不变。 |
| A03 提交、退休与辅助队列（优先） | P03/P06、R129、Q3/Q4：把上传等待从队列末尾收窄至真实消费者的 resource/fence 依赖；当前 Present 等待点尚无同粒度计数。只为已证实被等待目标标记，避免一律拆包或取消真实等待。 | 单次/跨队列 Wait、等待间隙、提交批长、队列空等及 CPU submit P95；先对比相交/不相交资源，再验 GPU bytes、Signal 失败、回调顺序与在途保活。 |
| A04 流式纹理同版本扫描（调查） | `srv_backing_uma_texture_pools.cpp:2071–2119` 同一重叠 VA 上有 nonzero 前扫、128-bit hash 与 TryUpgrade 取样。先确认相同 CPU VA/PFN、覆盖范围、seed、SEH 和映射代次；仅在版本一致时一次扫描派生多个结果，保留 shrink/growth 与回退。 | 单 mip 实读/哈希次数、复制字节、CPU cache-hit P95、上传次数和首次真实显示；用 partial mips、clamped provenance、全零、BC/sRGB、重映射与坏读路径做像素/字节对照。 |
| A05 streaming owner 索引（调查） | 现有公平 cursor 仍对最多 8192 条的全局 vector 持独占锁按 owner 过滤（`srv_backing_uma_texture.h:497–526`、对应 pools 实现 `:321–332,1538`）。先测匹配率和扫锁占用，确认有成本才为 owner 加队列/索引。 | 扫描项、匹配项、放弃续批数、持锁 P95、owner starvation 与高压增长；保留全局上限/淘汰、Resume 复验与公平次序。用 `streaming-recheck-resume` 和 `clamped-mip-source-provenance`。 |
| A06 物理记账和 trim 时相（调查） | NEW-MEM-2/11、H04b/P08：同一次 maintenance 多处取账本快照，判据可共享到相同读阶段，不合并 trim 前后或将全局样本替代 owner 预算。将逻辑占用量、实际物理 ID、driver 当前用量、空 heap 容量/空闲区间分别挂牌；真预算测出迁移与空闲池后再去重。详见 [A06 物理记账与 Trim 时相设计](A06_PHYSICAL_ACCOUNTING_AND_TRIM_DESIGN_20261210.md)。 | 账本调用/锁时间、实体峰值与 alias 共享占用、Driver 与内部量差、overTargetMs、trim 频率/释放量；对照 UMA/离散/BAR、显式零 override、同设备跨 owner、压力下仍持有 vs 回收。 |
| A07 PSO LRU 帧来源（调查） | SetRenderTargetsX、overlay 候选和 cache-hit touch 均观察单调 3D frame（`d3d12_xs_cmdlist_graphics_state.cpp:495`、`d3d12_xs_cmdlist_translated_gfx.cpp:992,4298`）。归一观测入口前，先确认 scoped provider、多会话、后台 prune 的可见时机；不改变 idle 阈值或 slot touch。 | 取样/更新 CPU 时间、idle retire 次数、首绘冷建、热命中；测 provider 安装/恢复、并发后台 prune 和会话切换，不能只凭重复调用直接删。 |
| A08 测试调度队头阻塞（低风险量测） | `tools/ModuleBuildCommon.ps1:439–451` 排在前面的 GPU 项达到上限后，后续独立 CPU 套件无法填空槽。以 NEW-TEST-13 的单 suite-plan 为前置；必要时只在相互独立的 suite 中跳过被阻塞队头，保类内次序、总并发和 GPU/XMem 背压约束。 | 门禁 wall-clock、CPU/GPU 白等 slot-seconds、慢用例抖动；比较实际 argv、依赖、case 身份与 pass/fail/skip/blocked 集合逐项相同，保持主机半核限制。 |
| A09 Present 视图与显示路径（正确性先行） | NEW-Q2-5 是资源描述的重复读取，不等于 P09 剩余 HDR overlay SRV 创建。先把非 Present、普通 Present、HDR overlay 划成不同观察组；在实际资源代次、RTV/SRV 格式、swapchain/HDR 能力相同的范围内才考虑复用，不把 dirty proof 当调用因果。 | 记录真实 Present 次数与帧号、SRV 创建/查询次数、P95 & device removal；复现并关掉问题文档 Voxel Present 后做同尺寸 SDR/HDR、Resize/跨屏和双 RTV 代次像素校对。 |

## 3. 对照和实施顺序

1. **同条件留基线。** 留源码提交与 dirty diff、DLL/XMem 哈希、适配器/驱动、Shader Pack、预热冷热、分辨率、FSR、帧数、真实 Present 数、工作量和日志位置；先作同版本 A/A 检查抖动，再逐方向 A/B。冷、热分开，不把测试门禁、运行时 Demo 和游戏场景的时长混算。
2. **先验正确性，再决定是否实施。** 关闭 R116/C10/C11 直接风险；为 A01–A03 加现有遥测缺少的生命周期与跳过归因，使用相同 Draw/Dispatch、像素、GPU readback、错误码及 fence oracle。余下方案可先做静态清理和低开销计数，但 registry/ABI/ownership 改造不捆绑提交。
3. **看分位与尾部。** 记录 CPU/GPU frame time、P50/P95/P99、最慢帧、驻留峰值、创建数、等待空隙；报告绝对时间、样本数、版本和波动。不把 native PC、跨 DLL、未知源码身份或无 Present 的时间与真正同版本配对合成提升百分比。
4. **准入。** 定向 oracle 和真实 GPU/XMem/SDK Strict 同版本通过，最终场景像素或 byte oracle 不退化，并保留未触达的失败/平台边界。独立业务场景仍需专用回执；如覆盖范围不足，只记录静态收益或待测，而非宣称关闭。
