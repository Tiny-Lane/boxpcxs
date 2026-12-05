# NVIDIA / AMD GPU 性能参考

核对日期：2026-12-06。以下为公开厂商指南的项目适配摘要。

## NVIDIA

| 编号 | 原文 | BoxPCXS 适用点 |
| --- | --- | --- |
| NV-01 | [Advanced API Performance: Barriers](https://developer.nvidia.com/blog/advanced-api-performance-barriers/) | 减少无关同步和重复 transition，合并独立屏障，避免读后读的冗余转换；先证明依赖。 |
| NV-02 | [Advanced API Performance: Descriptors](https://developer.nvidia.com/blog/advanced-api-performance-descriptors) | 长期稳定的 bindless heap、减少帧内 descriptor 创建/复制；避免频繁切换硬件 heap，关注约百万级可见描述符与 sampler 容量。 |
| NV-03 | [Optimizing DX12 Resource Uploads Using GPU Upload Heaps](https://developer.nvidia.com/blog/optimizing-dx12-resource-uploads-to-the-gpu-using-gpu-upload-heaps/) | GPU_UPLOAD 减少显式上传拷贝，但 CPU 读回可能承担 PCIe 往返；CPU 维护 WB 数据副本并顺序写入 WC 映射。 |
| NV-04 | [Advanced API Performance: Async Compute and Overlap](https://developer.nvidia.com/blog/advanced-api-performance-async-compute-and-overlap/) | 按真实生产者/消费者关系安排 Copy、Compute、Graphics；并行收益依赖执行单元、带宽和 occupancy，不强行增加队列。 |

## AMD

| 编号 | 原文 | BoxPCXS 适用点 |
| --- | --- | --- |
| AMD-01 | [RDNA Performance Guide](https://gpuopen.com/learn/rdna-performance-guide/) | 避免多余屏障、合批原生提交、优化布局与资源访问；关注 VGPR/LDS 占用、WGP、Wave32/Wave64 的语义与性能，避免过度同步。异步 Compute 需要考虑资源竞争。 |

## Host capability matrix

| 项目 | NVIDIA RTX 独显 | AMD RDNA 独显 | UMA/iGPU |
| --- | --- | --- | --- |
| 热读/写 GPU Buffer | 优先 DEFAULT / local | 优先 DEFAULT / local | 根据 UMA 一致性及资源用途选择 |
| CPU 单向上传 | 支持时 GPU_UPLOAD，否则 UPLOAD + DEFAULT | 同左，独立查询能力 | 合适时 CPU 可见 L0 |
| CPU 回读 | READBACK + fence | READBACK + fence | 按缓存一致性与 GPU 完成状态 |
| Wave 选择 | 通常 Wave32；客体 Wave64 需要严格转换 | 能力允许时保持原生 Wave64；Wave32 专门优化需语义证明 | 依实际 Host caps |
| 屏障 | 优先精确依赖、合批 | 同左 | 同左 |

不能从 GPU 厂商或型号直接推断 ReBAR、GPU_UPLOAD、WaveSize、Enhanced Barriers、Mesh、DXR 或 descriptor heap 实际能力；应查询 D3D12 feature、运行时及驱动条件，并将相应能力纳入 shader/PSO 缓存键。原生性能优化不得改变 Xbox 客体 shader 的 EXEC mask、LDS、原子、浮点或内存顺序语义。

性能验收留给后续专项测试：NVIDIA 可使用 Nsight Graphics/Systems；AMD 可使用 Radeon GPU Profiler。先检查 CPU 提交热点、PCIe 流量、GPU busy、barrier wait、occupancy 与显存预算，再决定具体策略。本次仅审计代码，未采集新性能数据。
