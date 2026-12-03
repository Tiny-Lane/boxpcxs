# Agent 06 — Placement / XMem / Resource creation

日期：2026-12-03；基准 `b1692237eb15c5071db5dc96a2403845c039c9ff`（包含 7eb5816）；分支 `audit/b3-a06-placement`；独立 worktree。未部署 main、未改动其他 Agent 的工作树。GPU 与游戏执行由 09 串行调度。

## 问题状态与证据

| ID | 状态 | 证据、改动、提交 |
|---|---|---|
| M-05 | UNIT_VERIFIED | M/S：eager/lazy 两处重复预算阈值计算已删除；同 headroom snapshot 的 hasLocalBudget、isUma、availableLocalHeadroomBytes 统一判断 exhaustion；只在导入失败重试刷新。未知 local、刚好足够、差一字节、nonlocal pressure 的测试通过。c268e6d。仍需同场景量化实际耗时。 |
| S-23 | UNIT_VERIFIED | S：删除 eager/lazy 的全 flags 清零、MSAA 降 1、显式 UAV 降级路径；合并可选属性重试。删除重复 SanitizeMockResourceDesc 声明/定义。native sanitizer 剥离明确要求的 RT/DS/UAV/RTAS 或 sample count 时返回 DXGI_ERROR_UNSUPPORTED。仅 E_INVALIDARG/DXGI_ERROR_UNSUPPORTED 可重试 clear 或 synthetic buffer UAV（已有 descriptor_raw_views / RecordUavShadowSyncImpl 范围 shadow 同步）；synthetic texture UAV 缺乏一般回写保障，保留失败。OOM/device loss 不进入属性重试。失败注入 PASS。116ced2。实际 0x428 explicit UAV proxy/native capability 测试已加入 test.cpp，编译 PASS，GPU 执行交 09：f0c1e00。 |
| S-21 | UNIT_VERIFIED | S/V：对照 075ec75 CreateUmaResource 与 7eb5816/current 0x428 request，保留安全收紧；补旧请求构造与新请求构造的纯策略对照。GPU_NOACCESS 明确禁止 InPlace；新增 import epoch 与 private span fallback 分类，拒绝已观察到映射代际改变的导入。5f86738。GPU 实际 imported bytes/读写、同工作量 A/B 仍 OPEN（见交接）。 |
| S-01 | UNIT_VERIFIED | S/V：metadata 扫描步长取 XMem region / VirtualQuery / 请求终点三者最小值；比较 originalAllocType；跨区、无效区、pending unmap、generation 改变禁止共享导入；导入前后核对 epoch。实际 XMem DLL 的 private 完整范围、越界和部分 decommit 测试 PASS。5f86738、ba54980。 |
| S-02 | UNIT_VERIFIED | V：XMem 全套的 split graphics pool、CPU alias、independent section view、洞/不连续物理偏移、PFN remap/free 生命周期、旧 view 保留原物理页及 stale GPU write 拒绝通过。新增别名与独立视图不重复计入 GameUsed/PFN count 断言。7155f48。真正 D3D12 导入及 GPU 回写由 09 验证。 |
| M-02 | OPEN | M/S/V：物理 backing/逻辑 PFN/VA 分类证据见下文；7155f48 证明 alias 不重复计入 XMem title 逻辑统计；实际 OS commit/WS、DXGI、arena 分类实机曲线仍需 07/09。 |
| D-14 | IMPLEMENTED | D/V：复用现有 inPlaceHeapBytes/LiveBytes/PeakBytes，测试 64KiB+128KiB 创建、销毁及峰值 PASS（5f86738）。独立日志 patch 65f6005；`git apply --check docs/audit/batch3/agent-06-d14.patch` PASS，等待 03/09 合入其拥有的 queue 文件。 |
| S-09/S-10 | UNIT_VERIFIED | S/V：本基准 V2 页映射与 PagePool 注册/注销已接线，沿用现有 coverage table 和 XMem lifecycle，未重复实现。XMem 64KiB/2MiB、scatter、PFN=0 unmap、remap stale write 现有测试 PASS。03 的扩展 ABI/partial failure/真实调用侧验收尚未汇入此分支；按证据再处理生产缺口。 |

## S-21 请求/策略矩阵

真实入口：core/d3d12_xs_device.cpp 的 ID3D12Device11::CreatePlacedResourceX1（0x428）转发 CreateUmaResource；0x428 和 0x160 的 properties 为 nullptr；显式 heap properties 属于其他创建入口。不能将显式 READBACK heap 的策略测试当成 0x428 参数覆盖。

旧请求：cpuWriteFrequent=true，uploadPathOnly=true；新请求：统一 placement、inPlaceUavOptIn=false。以下是在相同当前 policy/hardware capability fixture 中回放两种 request（不是运行旧 DLL），私有/静态导入还必须满足完整 span、硬件、对齐等约束。

| 情形 | 旧构造 | 当前构造 |
|---|---|---|
| unknown / private，无 GPU RO 证据 | InPlace candidate | 禁止默认 InPlace，保留 synthetic UAV |
| private / static，明确 GPU RO | InPlace candidate | InPlace candidate，关闭 synthetic UAV |
| explicit UAV / GPU write | 拒绝默认 InPlace | 拒绝默认 InPlace |
| GPU_NOACCESS | 当前策略回放拒绝 | 当前策略拒绝（新增明确保护） |
| GPU RW metadata | 当前策略回放需独立硬件能力和 opt-in | 同左，真实入口 opt-in=false |
| dynamic/alias/reserved/pending-unmap | 当前策略拒绝 | 当前策略拒绝 |
| explicit READBACK / WC readback | 独立 policy 场景；旧请求不是 0x428 实际参数 | SystemReadbackHeap；WC 不用于 readback |

全局 generation 改变可能导致无关 remap 下的保守 fallback。import 前后代际验证不试图使整个资源生命周期锁住 title VA；静态导入依靠 XMem 独立 view/section 绑定，后续 remap 不 retarget 已导入资源。unknown metadata 仍保留既有 Win32 private span 检查，不能用 unknown 证明 GPU readonly。

## M-02 归因及交接契约

- XMemGetWorkingSetStatistics 的 GameUsed 是 conventionalCurrentBytes + physicalCurrentBytes + virtualCurrentBytes，GameAllocatedPhysicalPageCount 是 logical PFN live count，不能命名为 OS commit 或 resident。
- XMem physicalChunks 中同一 SectionBlock 可由多个 PFN chunk、activeMappings、persistent/independent view 引用。对 section backing 按 SectionBlock identity 去重，不能将 viewSize/activeMappedPages 当作独立 backing；section offset/PFN identity 是内容一致性粒度。SectionBlock::MarkSectionPagesCommitted 以 atomic bitmap 对完整 64KiB 页去重；demandCommit 的 committedPageCount 是已记账完整页，不是系统实际 commit 的通用等价量。非 demandCommit 以 section totalBytes 描述 section 容量；不能把所有逻辑 PFN 和 section 容量相加当作新增 commit。
- 独立 view 在 title PFN free 之后仍可保留原 section 物理 backing；仅枚举当前 PFN 会漏掉这部分 OS view 生命周期。XMem 全套测试验证此行为；不要为了降低 title 账本数字而提前释放 native lease。
- 07：arena/mirror 依物理 identity、页内容版本分别统计 retained backing / resident / committed，排除同 PFN 重复 mapping；XMem logical bytes、VA reservation、真实 OS process private/commit/working set、DXGI local/nonlocal budget/usage、D3D12 imported range bytes 分别列示，绝不直接相加。实际同工作量归因仍由 07/09 测量，未新增第二套 tracker。
- 03：D-14 patch 的三个 exact integer bytes 字段分别为 importedBytes（累计成功 native heap import）、liveImportedBytes（当前）、peakImportedBytes（峰值）。这些是 import range 容量，可能包含同一物理 backing 的不同 native import，不能当作唯一 PFN/进程 commit。保留原 liveMB/peakMB 和其它 reason counters；增加行缓冲避免新增字段挤掉 reasons。新增 reason names 由现有 enum 名字输出，不变更原 enum 数值。03/09 合入命令见下。
- 08：按上述三字段兼容旧日志缺失字段；缺失应为 unknown，不填 0。created/fallback 可同时增长（实际导入成功但发布前 epoch 变化），不能把 created 当作 title 最终 InPlace 选择次数。
- Page Pool：ScarlettAddressRangeTable::Register/Unregister 是 coverage，不是 XMem ownership；overlap/duplicate 注册的 union、独立 token、注销失败保留原表及 generation 发布已存在。GPU-only 或 reserved VA 合法注册，CPU consumer 自行验证映射。S-09/S-10 不改已集成的 V2 ABI/生命周期逻辑；03 如提供新的调用方失败证据，由 06/09 处理对应生产 hunk。

## 实际执行

独立工作树中：

- MSVC /W4 /WX /O2 /Gy /MT /EHsc /std:c++20 编译 test_placement_policy.cpp + memory/scarlett_memory_domains.cpp，链接 test_placement_policy.exe，执行：PASS（含 M-05、S-23 注入、S-21 matrix、D-14 计数）。最终带 XMem DLL 参数再次执行 PASS。
- 同一编译 flags /c core/d3d12_xs_device_resources.cpp：PASS。
- `pwsh.exe -NoProfile -File xmem/build.ps1`：PASS（本地独立构建，CPU ISA suite PASS）；`cd xmem/build && ./xmem_test.exe`：ALL XMEM TESTS PASSED；增加 M-02 alias 断言后再次构建、执行：ALL XMEM TESTS PASSED。
- MSVC 同 flags /c d3d12_xs/test.cpp：PASS（新增真实 0x428 explicit UAV native capability test，运行由 09）。
- `git apply --check docs/audit/batch3/agent-06-d14.patch`：PASS（在 b169223 队列实现上）。
- `git diff --check`：PASS（所有生产及测试提交前）。
- 未执行全 D3D12 DLL 链接、GPU oracle 或真实游戏；GPU 测试不在并行 Agent06 执行。硬件能力不足应记录 SKIP，不能将纯策略或编译 PASS 记为 GAME_VERIFIED。

可复现 placement 测试：从 boxpcxs 根目录 PowerShell 执行：

```powershell
. ./tools/ModuleBuildCommon.ps1
Initialize-BoxPcXsVsEnv -CompatRoot (Get-Location).Path | Out-Null
Push-Location d3d12_xs
cl.exe /nologo /W4 /WX /O2 /Gy /MT /EHsc /std:c++20 test_placement_policy.cpp memory/scarlett_memory_domains.cpp /Fe:test_placement_policy.exe
./test_placement_policy.exe ../xmem/build/xmem.dll
Pop-Location
```

## Agent09 集成门禁（尚未执行）

按 03→06→07→05→04 合入；检查 03 的 queue log 是否已经消费 exact bytes，否则在其实现上逐 hunk 合入 `git apply docs/audit/batch3/agent-06-d14.patch`。若 03 改动上下文则人工移植，避免重复字段。core/d3d12_xs_internal.h/runtime.cpp 仅删除已无调用的旧 sanitizer；test.cpp 仅增加独立测试 hunk，注意与 03/05 独立 hunk 合并。

实际 0x428 的新旧 DLL 同工作量 imported bytes、拒绝原因、unknown/private/static GPU copy、读回及回写、mapping generation race、MSAA RT/DS/UAV GPU output、GetDesc/实际 view 一致性、S-09/S-10 partial failure/调用方生命周期、真实内存 commit 曲线尚需完整 D3D12/硬件/游戏验收。当前状态不是 CLOSED/GAME_VERIFIED。
