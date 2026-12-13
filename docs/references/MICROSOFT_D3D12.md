# Microsoft Direct3D 12 公开规范摘记

核对日期：2026-12-06。以下为针对 BoxPCXS 的原创摘要，链接指向正式文档。

| 编号 | 参考资料 | 工程约束 |
| --- | --- | --- |
| MS-01 | [Memory Aliasing and Data Inheritance](https://learn.microsoft.com/en-us/windows/win32/direct3d12/memory-aliasing-and-data-inheritance) | 重叠堆资源切换需要满足 aliasing 与继承规则；Buffer、Texture 的继承条件不同。共享同一个 Buffer 与建立多个重叠 Resource 是不同设计。 |
| MS-02 | [D3D12_RESOURCE_ALIASING_BARRIER](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_resource_aliasing_barrier) | Alias 屏障处理资源使用权切换，不能把独立 GPU 资源的内容自动合并。 |
| MS-03 | [Using Resource Barriers](https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-resource-barriers-to-synchronize-resource-states-in-direct3d-12) | Legacy transition、UAV ordering、aliasing 职责不同；按真实访问管理状态及 promotion/decay。 |
| MS-04 | [Enhanced Barriers](https://microsoft.github.io/DirectX-Specs/d3d/D3D12EnhancedBarriers.html) | 执行同步、内存访问、纹理 layout 分别表达；旧/新增屏障模型的互操作有约束，需设计完整的状态交接。 |
| MS-05 | [D3D12_BUFFER_BARRIER](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_buffer_barrier) | **PC 规范要求 Offset=0，Size=UINT64_MAX 或 Buffer 总大小。** 不能把客体任意字节范围直接作为主机 Buffer Barrier 的 Offset/Size。内部仍可记录精确字节依赖。 |
| MS-06 | [Multi-engine synchronization](https://learn.microsoft.com/en-us/windows/win32/direct3d12/user-mode-heap-synchronization) | 每条 Fence 时间线独立；跨队列写后读、写后写要建立依赖；Copy 与 Direct/Compute 的资源状态类别不同。 |
| MS-07 | [Shader Visible Descriptor Heaps](https://learn.microsoft.com/en-us/windows/win32/direct3d12/shader-visible-descriptor-heaps) | 大堆和硬件 heap 切换有成本；硬件可见描述符内存有限，存在系统内存落地。 |
| MS-08 | [Advanced use of Descriptor Tables](https://learn.microsoft.com/en-us/windows/win32/direct3d12/advanced-use-of-descriptor-tables) | GPU 仍在使用的描述符区域应遵循其生命周期和绑定契约；动态更新需 fence、版本或合法的可变描述符策略。 |
| MS-09 | [Hardware Tiers](https://learn.microsoft.com/en-us/windows/win32/direct3d12/hardware-support) | ResourceBindingTier 影响可见堆限制及必须填充的描述符范围；不得凭 GPU 品牌推定能力。 |
| MS-10 | [GPU Upload Heaps](https://microsoft.github.io/DirectX-Specs/d3d/D3D12GPUUploadHeaps.html) | 独显 GPU_UPLOAD 可使用 CPU 可见显存 L1；普通 UPLOAD 位于 L0。GPU_UPLOAD 需能力查询、预算及回退，并遵循堆资源访问约束；适用于 CPU 写、GPU 读，不应用作任意 UAV 或 CPU 回读缓冲区。 |
| MS-11 | [OPTIONS1 / WaveOps](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_feature_data_d3d12_options1) | 查询 WaveOps、WaveLaneCountMin/Max；Wave 范围是能力信息，具体 WaveSize 还受 shader model、stage 和编译结果约束。 |
| MS-12 | [ID3D12PipelineLibrary](https://learn.microsoft.com/en-us/windows/desktop/api/d3d12/nn-d3d12-id3d12pipelinelibrary)；[LoadGraphicsPipeline](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12pipelinelibrary-loadgraphicspipeline) | 持久化原生 PSO 与输入描述匹配；Key 必须覆盖完整语义，不能只依赖源 shader hash。 |
| MS-13 | [CreatePipelineLibrary](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device1-createpipelinelibrary) | 验证硬件和驱动兼容性，处理无效 blob、驱动版本不匹配和 adapter 不匹配；库输入 blob 生命周期及同一 PSO 并发加载需要正确处理。 |
| MS-14 | [Setting and Populating Descriptor Heaps](https://learn.microsoft.com/en-us/windows/desktop/direct3d12/setting-descriptor-heaps) | 每次 SetDescriptorHeaps 的绑定替换语义、Heap 类型限制及有效描述符初始化需要保持；不要 CPU 读取 shader-visible heap。 |

## 设计落地

- 内部资源依赖可以按 byte range 和 subresource 精细记录，发出原生屏障时按主机 API 支持的范围保守合并。
- 先建立 Guest Identity 与 Host Resource 的映射、读写关系、版本和退休 fence，再减少 Copy、Barrier 与 Wait；优化不得破坏有效数据的可见性。
- 描述符 raw mirror 的 CPU shadow 是客体数据结构；主机 shader-visible heap 是驱动管理对象。不能把二者当作同一种内存来读写。
- 进程内已验证 DXIL 与原生 Pipeline Library 分别按完整生成源码、主机根签名和编译后字节码标识。
