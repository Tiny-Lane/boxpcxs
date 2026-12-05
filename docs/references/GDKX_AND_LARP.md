# GDKX 261000 与 LARP 本地对照

核对日期：2026-12-06。只登记位置、观察及设计约束，不复制受限 SDK 内容或参考源码。

## GDKX

本地安装根：C:/Program Files (x86)/Microsoft GDK/261000。检查了 xbox/include/gen9/d3d12_xs.h；同版本另有 xbox/include/devpctools/gen9/d3d12_xs.h、xbox/include/xmem.h，以及 gen9 shader 头文件，后者列为后续入口。

| 编号 | 本地证据 | 用途 |
| --- | --- | --- |
| GDK-01 | xbox/include/gen9/d3d12_xs.h，约 25792–25820 行，D3D12_TEXTURE_BARRIER、D3D12_BUFFER_BARRIER、D3D12_BARRIER_GROUP | 核对结构及 Sync/Access/Layout/Subresource/Offset/Size 字段，结合 BoxPCXS 0x490 入口。仅字段存在不能证明 Xbox 支持任意字节范围；PC 规范限制见 MS-05。 |
| GDK-02 | 同一头文件约 15659–15729 行，D3D12XBOX_RESOURCE_BARRIER_ACTIONS | Xbox cache flush、decompression、等待相关动作；映射到主机资源可见性及 layout，禁止直接复制硬件动作位。 |
| GDK-03 | 同一头文件约 27895 行，ResourceBarrierX；BoxPCXS d3d12_xs/test_sdk_abi.cpp:78 | 核对 Xbox vtable 0x460、签名及调用入口；0x490 BarrierX 另有独立结构和语义。 |
| GDK-04 | xbox/include/xmem.h | XMem 公共接口与内存语义的后续核对入口；本轮只定位文件。 |

## LARP

本地路径：project/参考/larp；上次审计记录该副本无 Git 元数据。本轮读取了以下代码：

| 编号 | 位置 | 可参考设计 |
| --- | --- | --- |
| LARP-01 | crates/larp-gpu/src/descriptor/host.rs:2162–2225，raw_window / Shifts | 将 Raw View 下对齐至 16 字节，维护 0/4/8/12 字节 shift 与逻辑范围；host slot metadata 仅更新发生变化的值。Shader 对地址及 size 作补偿。 |
| LARP-02 | crates/larp-gpu/src/shadow.rs:150–248，Card / CARD_LEAST / CARD_MOST | 热数据放入显存，CPU staging 记录 dirty range；对 GPU 可能修改范围在 GPU 侧比较，再选择性取回变化内容。双份快照和固定阈值也有代价；不能直接照搬其 1 MiB/1 GiB 常量。源码注释内有历史性能观察，本轮未复测。 |

LARP 设计用于启发独立实现，须尊重参考工程许可及源代码边界。统一客体物理身份后再迁移 Raw View offset；Shadow 只有主机无法等价表达的资源类型才保留。GDKX 作为已授权本地 ABI/接口参考，不能据文件存在推断 PC 驱动或 SDK DLL 支持任意 Xbox 功能。

对应问题见 [资源身份与内存](../audit/problem/README.md#资源身份与内存)、[提交与同步](../audit/problem/README.md#提交与同步) 和 [描述符、Shader 与 PSO](../audit/problem/README.md#描述符shader-与-pso)。
