# D3D12 运行时正确性与性能改造计划

- 初版：2026-12-08 22:53（项目机器 UTC+08:00）。
- 初版基线：BoxPCXS `1b8f3e4` / 生产改动 `3137064`，另有正在开发的 Step 2c 后续工作区差异；ViceBox `b0a1097`；本地 LARP `9b3d8db`、Foxhound `5e44415`。
- 范围：D3D12、XMem backing/资源身份、Descriptor、UMA、Barrier、队列、readback、HWRT 宿主资源、Present/FSR 的运行时集成。**暂不修改游戏 Shader 转译器、现用 PCSH 绑定 ABI、Shader Pack 或游戏内容。** 内部 GPU 辅助 pass 的调整也须独立证明正确性；涉及 ABI 变化的长期方案留待单独批准。
- 状态：本文件为实施计划，所有新增任务默认 OPEN；“已有”指现行源码已具备的基础设施，不视为新任务完成。冗余删除、测试重组、历史兼容及全量门禁的既有 ID 仍由 [冗余审计](REDUNDANCY_AUDIT_20261208.md) 维护，本文件不重复编号这些工作。
- 许可：LARP 与 Foxhound 为 GPLv3 系列许可，BoxPCXS 为 Apache-2.0。仅参考行为契约、设计和公开接口，独立实现；不直接复制参考源码。参考工程均未执行本机同场景性能测试。

**当前验收分工（2026-12-09）**：性能和内存以确定性 Voxel Demo 衡量；真实游戏只验画面和运行正确性。两者均显式 FSR Off，下方旧 FSR/R34 游戏对照仅是故障历史。历史性能基线见 §1 的 03:10 条目；12:11 短 Demo 已通过 Windows 进程退出验收，但不是重复性能对照，不用它替换历史基线。

## 1. 实机基线与当前阻塞

| 运行（本地时间） | 结果 | 3D 帧 / 平均 FPS | Recording / Close 失败 | Alias Copy |
|---|---|---|---|---|
| R36 Step 2，21:53 | 260 s 测试时限结束 | 230 / 1.2 | 76 / 76 | 166934 次，28859629888 B |
| R36 Step 2b，22:17 | 260 s 测试时限结束，未崩溃 | 199 / 1.1 | 0 / 0 | 79 次，36787456 B |
| R36 Step 2c，22:37 | 139.75 s，0x80000003，Device Hung | 63 / 1.1 | 0 / 0 | 0 |
| 手动运行，22:47 | Device Hung | 109 / 0.8 | 0 / 0 | 见该次 telemetry |

证据目录（项目根）：`vicebox/runner/build/verify_xss720p_fsr_r36_step2{,b,c}/`；`vicebox/runner/build/play_sessions/launcher_20261208_224405_telemetry.txt{,.dred.txt,.crash.txt,.device_fail.txt}`。Step 2c 和手动运行的 DRED 均记录 `0x887A0006(DXGI_ERROR_DEVICE_HUNG)`，但 breadcrumb/page fault unavailable，提交历史 totalSubmits=0。尚缺精确的 GPU 故障指令与资源身份；禁止直接把最新 hang 归咎于某个 Shader 或把零 recording fail 当作通过。

Step 2b GPU 回读 P0/P2 在第 181、193 帧持续近黑（最大 RGB=2，P0 平均约 0.44）；先前 Step 2 第 193 帧已近黑，随后才出现 recording fail。将黑屏、曝光/光照、UAV fail、Device Hung 分别验收。需要同一剧情/游戏状态参考，避免把合法淡入淡出误判为渲染错误。窗口截图采集为全黑，使用 GPU 原始平面为准。

Step 2b 的整体平均帧时间 889 ms，GPU frame span 894.29 ms，按命令列表时间戳累积的 active 195.18 ms、busy 指标 21.8%；Present 调用平均 0.45 ms，等待为零。该 active 不是完整 GPU critical path，不能把其余时间全部记为 CPU。CPU phase profile 未开启。

| 近似第 110–170 帧的区间差分（每 3D 帧） | Step 2 | Step 2b |
|---|---:|---:|
| 几何绘制 | 4426 | 4604 |
| Compute 录制请求 | 2925 | 5279 |
| Native Compute | 3913 | 6357 |
| Close | 256 | 581 |
| Barrier | 791 | 1652 |
| UMA refresh | 184825 | 206128 |
| Descriptor table sync | 7869 | 10739 |
| 动态 Descriptor alloc | 8732 | 11639 |
| Alias copy | 1467 | 0 |

两段画面并非完全同一镜头/工作负载，不据此断言某一模块造成回归；应使用固定帧序列、命令/资源访问量及 CPU/GPU 耗时归一化。Step 2b 全程 24709968 次 UMA refresh、23228464 次 memo skip、43702637 次 Buffer SRV 扫描、1399864 次动态描述符分配、mutGenReuse=0。首要目标是减少高频重复工作和等待，不再只追求复制字节下降。

### 2026-12-09 00:45 复核：性能尾部仍未收口（UTC+08:00）

源码 `e1aa8a6` 已整合 Barrier/提交/测试重组；下表来自运行目录 `../vicebox/runner/build/verify_{p00_step2d,wave_ab}_{release,profile}_320s` 的 `playtest_report.json`。Wave 产物指纹是 base `d0278a0` + 当时 50 处工作区差异、DLL `1A8BC0AB…`，与后来 main 四个提交分开验收。Release 的 `strict_gate_receipt.log` 是 14 suite、224/224、0 fail/skip/blocked；未来按当前 HEAD 与产物 SHA 重新建档。

| 320 s 运行 | 3D 帧 | 平均帧时间 | P99 |
|---|---:|---:|---:|
| Step 2D Release | 228 | 995.24 ms | 2724.23 ms |
| Wave A+B Release | 233 | 971.01 ms | 3960.23 ms |
| Step 2D Profile | 252 | 916.38 ms | 2226.04 ms |
| Wave A+B Profile | 195 | 1121.33 ms | 3801.08 ms |

四轮均按时限退出，0 崩溃、0 CmdList record/Close 失败。Release 均值略降但 P99 升约 45%，Profile 均值升约 22%、P99 升约 71%。帧数与工作量不同，不能把差异全部归因于某模块或把 Profile 当 Release；同一镜头按相同 draw/dispatch 量配对，再以 ETW/PIX 的 CPU exclusive、等待重叠、GPU 实测确认。阶段计时可能嵌套或并行，不相加推算帧时间。

实际查看 Wave Profile `capture/frame_000181_p0.bmp`：角色、发丝、室内与阳光可见；另一个桌面采集 `shot3d_0116.png` 是纯白窗面，不能作为 GPU 画面证据。保留 C05：用同一画面时点的 GPU P0/P1/P2、曝光、历史帧与对照画面验收。新 `tests/rendering/depth_twins_and_pso_indirect.cpp` 的 pending PSO 拒绝是负向断言，不代替成功 ExecuteIndirect 的正向几何输出。

下一轮优先做三组单变量对照：

1. **Alias 空规划**：已有真实 copy 与 zero-copy 区分；按 early-skip、真实 copy、shadow overlap、mapping generation 变化分桶计时。仅在同物理身份、代次和所有权有证据时前置 skip；保留真实 alias/写回及旧在途 list oracle。
2. **UMA/descriptor 慢路**：P01 已有 12 类 descriptor 复用失败计数；按每千次绑定报告触发和 CPU self time。P02 工作树已分别计数强制 rescan、未解析 SRV、范围不足、registry、mirror 和 TLS 回退，并改用 lease-aware mirror 校验及更细的 registry 失效验证。用同指纹构建验证 remap、旧 lease、跨队列生命周期，再比较各桶与新增原子计数的 self time。参考 LArp `watch.rs::ask_once` 合并重复查询，不跳过 dirty/alias 检查。
3. **Barrier/P04**：合批对不同资源最坏可出现二次比较。工作树已有可选比较计数；用同指纹产物观察批大小 P95/P99、比较次数与 CPU self time，再决定是否为大批建索引；保留 global UAV、alias、split 及顺序边界。

ABI 边界：本机 GDKX 261000 Gen9 可核 `Signal2X/SignalX` 签名；现行为守序地转发完整 PC queue fence，不等同于 Xbox 部分流水级 signal，可作为有记录的降级，待判断是否多等。只允许经实际调用与结果证据确认非关键的 mock；barrier、GPU 完成、资源所有权及 descriptor 可见性不得以“返回成功”代替契约。[微软资源屏障](https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-resource-barriers-to-synchronize-resource-states) · [描述符表生命周期](https://learn.microsoft.com/en-us/windows/win32/direct3d12/advanced-use-of-descriptor-tables) · [Fence GetCompletedValue](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12fence-getcompletedvalue)。

### 2026-12-09 第二次复查（北京时间）

- HEAD 仍为 `e1aa8a6`，工作树仍在构建，暂无能与本轮源码一一对应的新增 320 秒同场景产物；旧 Wave 门禁和帧时间不能替代本轮验收。
- **C03 / P0：FFX 外部 Pass 恢复错误未传播。** `amd_fidelityfx_xbox/ffx_xbox_runtime.cpp:3045` 等六处丢弃 `EndExternalPassResources()` 的 HRESULT，scratch copy 甚至仍增加成功计数并返回。`core/cmdlist/cmdlist_barriers_queries.cpp:4740–4762,4825+` 的混合子资源恢复可能失败，作用域仍清理。静态确认，尚未观察到对应画面错误。验收：注入恢复失败，确认 FFX 不报成功且不提交状态已不可信的命令列表；另做混合 mip 状态的 GPU 回读正向用例。

### 2026-12-09 01:35（北京时间）：Wave C B2 实机

- [Release 报告](../../../vicebox/runner/build/verify_wave_c_b2_release_320s/playtest_report.json) · [Profile 报告](../../../vicebox/runner/build/verify_wave_c_b2_profile_320s/playtest_report.json) · [指纹](../../../vicebox/runner/build/verify_wave_c_b2_profile_320s/build_fingerprint.json) · [门禁](../../../vicebox/runner/build/verify_wave_c_b2_profile_320s/strict_gate_receipt.log)。两轮 320 秒正常超时，0 崩溃、0 CmdList record/Close 失败。共享 DLL `C71B63C0…CCD954`，以 `e1aa8a6` 为基线并带 35 个未提交改动，不等于干净 HEAD 或后续清理版。两个模式用同一个构建及门禁记录：14 suites、284/284（0 失败、跳过、阻塞），Xbox ABI/host entry 通过；PCSH pack `61399985…750CD` 与 A+B 一致。
- **Release**：3D 233 → 200 帧，均值 971.01 → 1145.10 ms（+17.9%），P99 3960.23 → 2764.99 ms（−30.2%）。**Profile**：195 → 155 帧，均值 1121.33 → 1460.59 ms（+30.3%），P99 3801.08 → 4924.38 ms（+29.6%），每帧 GBuffer draw 约 3020 → 3022。两个模式不能交叉比较。DXGI 本地峰值分别 7021.7 / 6734.0 MiB，进程私有提交采样峰值约 15.75 / 15.26 GiB（Release / Profile）；不是显存 OOM 证据。
- Profile Present 无阻塞，调用均值 0.56 ms；GPU 时间戳帧跨度 1137 → 1451 ms，但 GPU 活跃 353 → 367 ms。优先用等量提交配对查 CPU 录制、提交供给/同步空档，不把整个 GPU 跨度当 shader 自耗。Alias 两轮均为 0 copy，Profile C B2 累计规划 22.16 s（mapping-generation 桶 19.02 s），优先看查询和重验路径；不能将嵌套计时相加估算收益。
- 两轮的桌面 3D 截图都是纯色，不能用于验收。直接检查 Profile GPU P0：`frame_000121_p0.bmp` 可见人物发辫、衣物和室内光照；`frame_000145_p0.bmp` 是明显模糊帧。同一编号 P0/P2 的 SHA-256 完全相同、P1 黑，不是三个独立成功样本；缺匹配的历史与 Xbox 对照，不能据此认定画面已正确或把模糊归因 FFX。C03 GPU 正向的混合深度和状态恢复用例通过；运行 FSR dispatch 错误 0（Release 182 / Profile 139 次 SDK 成功），但仍不覆盖恢复失败传递，C03 保留。

### 2026-12-09 02:37（北京时间）：Step 3 B3 接手基线

- [Profile 报告](../../../vicebox/runner/build/verify_step3_b3_profile_320s/playtest_report.json) · [Device Removed 记录](../../../vicebox/runner/build/verify_step3_b3_profile_320s/device_removed_trap.txt) · [排队诊断](../../../vicebox/runner/build/verify_step3_b3_profile_320s/telemetry.txt.dred.txt) · [Release v2](../../../vicebox/runner/build/verify_step3_b3_release_320s_v2/playtest_report.json)。B3 DLL `DBEC436AE8…`、Shader Pack `CAE0BCC382…`，与 B2 不是同一包。对应 14 suites、285/285 通过，不能替代实际游戏。
- **C01 重新打开。** Profile 于 123.797 s、63 个 3D 帧退出；原始记录在 QueueDependency 观察到 Device Removed（HRESULT 0x887A0005，原因 0x887A0006 DEVICE_HUNG），各队列 fence 为 UINT64_MAX（移除哨兵，不代表完成）。游戏进程随后 INT3；不能把检测点直接当故障提交。DRED 创建时未启用，未取到 breadcrumb/page fault。下轮在建设备前开启 DRED，并用相同构建、pack、预热和输入复测；不调大 TDR 充当修复。
- Release 首轮约 101 s 后退出 0xC0000005；日志记录标题程序向固定零地址写入标记且设备原因仍为 0，与 Profile 的设备挂起不等价。Release v2 跑满 320 s，142 个 3D 帧，均值 1476.49 ms、P99 4284.33 ms，仍不能宣布提速或稳定性已回归。
- **C03 的 FFX 恢复传播：历史工作区记录。** 现有工作树对 6 处恢复调用均检查 HRESULT，D3D12 失败记录阻止不可信列表继续。历史运行笔记记为 FFX shim 9A–9D 通过（含混合 mip 回读）；本次未找到可与当前外部作用域源码一一对应的原始回执，不把它作为当前 scope、释放或实机验收。
- B3 Profile 仍有 79 次真实 alias copy（36,787,456 字节）。任何优化都应保留 copy、shadow 冲突、在途状态和映射代次行为，不能套用 B2 的零复制观测。

- Runner 报告漏记修复已独立提交 `c5b00cd`；读取 trap、设备故障 sidecar 和内嵌遥测，保留原始退出类型。只读重析 B3 可正确报告 `DEVICE_HUNG`，原报告未改写；Runner 全套 23/23 通过。
- Alias 规划将重复 source 判断与前序 shadow 冲突检查合成一次扫描，保留首个冲突、映射检查和真实 copy。严格 MSVC 语法检查通过，311,573 个随机前缀的独立等价对照一致；游戏帧耗收益待对照。

- 接手版：D3D12 新构建 `158902A4…` 的 GPU/XMem/SDK 严格门禁 285/285，0 失败、跳过或阻塞，ABI/host entry 通过。Alias 去重提交 `c1a421f`、HWRT 纯死代码清理 `ea5f414`；未覆盖或提交其余工作树改动。使用隔离运行目录做 DRED 取证，不覆盖日常 DLL，也不作性能对照。

- [隔离 DRED 复测](../../../vicebox/runner/build/dot_b3_dred_verify_20261209_024525/playtest_report.json)：210 秒按计划结束，89 个 3D 帧，越过此前第 63 帧，未见 Device Hung、崩溃或 CmdList 失败。确认 DRED 已启用；菜单预热达 1034/1034 Compute、1319/1319 Graphics。29/44 张 3D 窗口截图非纯色，`shot3d_0027.png` 可见角色，`shot3d_0042.png` 为暂停界面，部分帧仍泛白/模糊，逐场景画面未验收。DRED、预热及到达场景时间与原 Profile 不同，单次未复现不关闭 C01；约 962 ms 平均 3D 帧时间不作优化收益基准。

### 2026-12-09 03:00（北京时间）：同配置对照与画面缺陷定位

- [基线](../../../vicebox/runner/build/dot_b3_matched_ab_20261209_025228/baseline/playtest_report.json) · [候选](../../../vicebox/runner/build/dot_b3_matched_ab_20261209_025228/candidate/playtest_report.json)。两边均 FSR、同 PCSH/场景哈希、同 PSO 初始种子，DLL `DBEC436A…` → `158902A4…`。均跑满 210 s，0 崩溃/设备移除、0 CmdList 录制/Close 失败。3D 帧 78 → 104；整轮均值 1184.88 → 1007.42 ms，P99 6622.34 → 5171.26 ms。但进入 3D 时间 110.23 → 87.19 s，且工作量不同，不能按整轮报提速。
- 对齐 3D 首 60 s：50 → 51 帧，每帧 GBuffer 约 792 → 736 draw；均值 1189.2 → 1150.0 ms，P95 2379 → 2475 ms。仅 cutscene 的同阶段均值 1207.69 → 997.17 ms，但帧数/工作量同样不等；只是一组对照。累计 Alias 规划 16.287 → 9.882 s、query 13.806 → 8.441 s、snapshot 3127 → 549；两个运行均无真实复制，不验证复制正确性，不能把内部累计耗时当作帧收益。
- **缺墙／缺地**：历史关闭 FSR 的同帧不透明深度和 GBuffer 已缺对应表面，因此至少那次不是 FSR 造成，资产中确实存在对应房壳 `tw2_01_prn1b_roomshell_14`（实体 #5）。优先追实例进入静态 cull（Hi-Z/视锥）与紧凑列表，再对同一提交核实间接 Mesh 参数、输出 primitive 和 DSV/RT0。最近逐对象验收 0 个完整候选，四组 GBuffer/2,748 字 Pack CPU/GPU 零差异，但没有把该实例的紧凑输出与缺口关联；不能判定 cull、参数或栅格状态中的哪一环负责。参考 [逐对象验收](../../../vicebox/runner/build/p0-opening-shell-larp-order-4g/capture-verify-f0024.json)。
- **泛白／模糊／紫偏**：基线和候选均有 3D 局部强光，HUD 清晰；末段暂停图的失焦、紫边只在菜单后方场景，暂停本身可能模糊。两轮 FSR SDK 成功 62 / 83，Bypass 0，不能把异常归因 FSR，也不支持整帧 Present 色道故障。窗口截图只可用于定位画面阶段；原拟 SDK/Bypass 切换不再执行。后续固定同一暂停前镜头、FSR Off，比对同帧 GBuffer/depth、光照和曝光输入、景深合成前后及最终色；以首个错误输入或输出定位，不用屏幕观感代替资源回读。

### 2026-12-09 03:10（北京时间）：FSR Off 确定性 Demo 基线

冻结运行时 DLL `158902A48F0304630E37DA43A8C9B0DD2290C2D91B41060EF6E078CEC75AF2A4`；Runner `c805b27`（另有三个未提交的菜单工具文件）；本地 LARP `9b3d8db` 是语义对照，不是实测跑分。用未修改的现有转译器只生成 Demo 的 9 个条目（DXIL 验证 9/9，pack `311CA46A90F88CCE2F56E04DC9D53DCE79B8CE4F885D8706F7BC5E08DB7337B8`），未改游戏 shader 或 PCSH ABI。私有 manifest 只重定向输入路径/产物位置。[运行配置](../../../xbox-voxel-demo-runner/results/dot_demo_p0_base_20261208_191047_684/runs/20261209-031048-934/run-metadata.json)确认 XSS、Performance、phase profile=1、upscaler=Off、FSR hook_game=0；不打开 FSR 做额外对照。

`uma-heavy-stress`，960×540、60 帧 × 4 dispatches，54 帧计量，采样间隔 250 ms。原生 PC、冷/热 BoxPCXS、Compute/Graphics prewarm 五个阶段均退出 0。[分阶段报告](../../../xbox-voxel-demo-runner/results/dot_demo_p0_base_20261208_191047_684/runs/20261209-031048-934/report.json)：

| 阶段 | 帧时间中位 / P95（ms） | 采样 private / working set 最大值（MiB） |
|---|---:|---:|
| 原生 PC | 1.425 / 2.729 | 191.98 / 139.51（3 样本） |
| BoxPCXS 冷 | 9.937 / 13.188 | 496.63 / 571.60（9 样本） |
| BoxPCXS 热 | 10.187 / 13.777 | 429.86 / 343.69（6 样本） |

- [热侧遥测](../../../xbox-voxel-demo-runner/results/dot_demo_p0_base_20261208_191047_684/runs/20261209-031048-934/xbox-warm/telemetry.txt)与冷侧各有一个 DXGI 快照：local 用量/预算 82.2/7180.0 MiB，non-local 97.6/15511.1 MiB；**不是显存峰值**。进程 private 和 working set 也不是 VRAM。热侧 record 7.329 ms、descriptor update 3.330 ms、fence wait 2.564 ms、GPU exec 1.369 ms，计时口径可嵌套，不相加。工作量 104,624 个 descriptor copies、19,260 个 draw calls、20 次 ownership handoffs。
- [像素对照](../../../xbox-voxel-demo-runner/results/dot_demo_p0_base_20261208_191047_684/runs/20261209-031048-934/image-comparison.json)：BoxPCXS 冷/热逐像素一致；二者相对原生 PC 各有 3,921/518,400 像素不同（1 像素最大通道误差 >10，全图最大 34）。热侧十类结构化 error 计数全零。只记录 Demo 基线，不从这些像素差判断游戏缺陷；本条是单侧基线，不声称提速、内存下降或游戏画面修正；配对候选见下一小节。
- **下一步**：先做 HWRT 的 TLAS/BLAS 依赖与 fence 退休，以及 Packed HDR 的生产者/消费者、原始 32 位数据和同 VA 换代回读。参考本地 LARP `rt.rs::structure`、`formatviews.rs`、`passrec.rs` 与 `dof.rs`，不改游戏 shader。性能侧先用 Demo 在相同 workload 和终帧校验下分解 descriptor 更新的 self time，再决定优化位置；上述基线不证明任何单个代码路径是主因。

### 2026-12-09 03:27（北京时间）：候选集成与独立硬件验收

- 本地提交：HWRT `7d6a751`、Packed HDR `6c59762`、Pass Probe 提交归属 `068654e`、Placed View ABA 回归 `428db8e`、Depth Twin 与验证夹具隔离 `895cb16`。在[独立适配器核验](../../../vicebox/runner/build/dot_p0_unified_20261208_191459_943/targeted-01/adapter.log)为 NVIDIA RTX 4070 Laptop（10DE:2820，非软件设备）后，从全新进程串行执行：[HWRT](../../../vicebox/runner/build/dot_p0_unified_20261208_191459_943/targeted-01/hwrt-gpu.log) 读到延迟 TLAS 中原 BLAS 地址及 slab 字节，fence 后原切片才复用；[ABA](../../../vicebox/runner/build/dot_p0_unified_20261208_191459_943/targeted-01/placed-texture-view-aba.log) 保留两代 SRV/UAV；[HDR](../../../vicebox/runner/build/dot_p0_unified_20261208_191459_943/targeted-01/packed-hdr.log) 的 twin/直接 cast 均验证第 256 层两轮 UAV 写；[Depth](../../../vicebox/runner/build/dot_p0_unified_20261208_191459_943/targeted-01/depth-twin-compute-presync-mixed-state.log) 在用例内再次核对物理适配器，D16 两层、native/translated 均通过且 0 debug errors。这些用例不证明游戏光照、几何或景深已修复。
- 门禁曾暴露测试进程开关问题：[第一次 strict](../../../vicebox/runner/build/dot_p0_unified_20261208_191459_943/strict-gate.log) 在 binding/UMA 套件报硬件 reset，87/98 通过、2 失败、9 阻塞；把临时开启 Debug Layer 的新用例移到末尾并拒绝 WARP 后，[第二次 strict](../../../vicebox/runner/build/dot_p0_unified_20261208_191459_943/order-fix-strict/strict-gate.log) 恢复至 97/98、0 跳过/阻塞，仍有 1 项因未确认物理适配器而失败。这两次失败保留为测试夹具故障证据。微软规定 [EnableDebugLayer 必须先于创建设备](https://learn.microsoft.com/en-us/windows/win32/api/d3d12sdklayers/nf-d3d12sdklayers-id3d12debug-enabledebuglayer)；本轮把用例的 Debug Layer 与设备放入独立进程，未用 WARP 放宽验收。
- [候选 Demo 报告](../../../xbox-voxel-demo-runner/results/dot_demo_p0_cand_20261208_192712_130/runs/20261209-032713-293/report.json)：冻结候选 DLL `0789B90E8C58B69F836C6748B35A38897F53AAA9CC08FB8749931FDC00ECEEF8`。和 03:10 运行对比，[二进制清单](../../../xbox-voxel-demo-runner/results/dot_demo_p0_cand_20261208_192712_130/runs/20261209-032713-293/binary-hashes.json)仅此 DLL 不同；相同 FSR Off、pack 和各项 workload，两个版本冷/热最终 BMP 分别完全相同。热 median/P95 10.187/13.777 → **10.248/13.422 ms**，冷 9.937/13.188 → 10.040/12.982 ms；热采样 private/WS 429.86/343.69 → **431.29/340.79 MiB**（各 6 个样本）；热 DXGI local 82.2 → 85.2 MiB、non-local 均 97.6 MiB（各一次快照，非峰值）。仅一次配对；候选编译还含同期其他工作区修改，不能归因于某个补丁，也没有可重复的提速或显存下降结论。

### 2026-12-09 03:40（北京时间）：私有冻结构建的最终 strict 门禁

- [完整门禁](../../../vicebox/runner/build/p0f_20261208_1930/strict-gate-with-xmem.log)：`-Gate strict -RequireGpu -RequireSdk -RequireXmem -Jobs 6`，14 套件（12 个结构化），**执行 288、通过 288、失败 0、跳过 0、阻塞 0、强制跳过 0**；Binding/UMA 为 98/98。[混合顺序复验](../../../vicebox/runner/build/p0f_20261208_1930/depth-isolated-mixed.log)同进程内其余用例与独立物理 GPU Depth 子进程合计 2/2；[Pass Probe 离线解析回归](../../../vicebox/runner/build/p0f_20261208_1930/probe-sidecar-tests.log) 7/7，单独计数。
- [冻结源码清单](../../../vicebox/runner/build/p0f_20261208_1930/source-manifest.json)记录 417 个输入，聚合 SHA-256 `7D16106E5DC607F445C29BF8C13DCAB625C423EDD6E7ECFAD27973E16F25AC42`；最终 `d3d12_xs.dll` SHA-256 `630EE353676ADAEC3B88571089B4B65FD5C5473F40269C196F1B29A33B4D8F46`。Xmem 使用[字节一致的私有测试依赖布局](../../../vicebox/runner/build/p0f_20261208_1930/fixture-layout.json)；未部署。该收据只验这个集成快照的测试，不证明游戏光照或几何已正确，也不代表对某一补丁测得性能收益。

### 2026-12-09 03:44（北京时间）：一次 FSR Off 实际游戏画面验收

- [启动指纹](../../../vicebox/runner/build/dot_p0_off_game_20261208_194424/fingerprint.json)、[运行中实际加载的 DLL](../../../vicebox/runner/build/dot_p0_off_game_20261208_194424/live-loaded-module.json)、[正式运行报告](../../../vicebox/runner/build/dot_p0_off_game_20261208_194424/run/playtest_report.json)：仅启动一次，XSS、冻结 DLL `630EE353…`、正式 shader pack `CAE0BCC3…`、原 B3 路线 `68B8C9CC…`、预热 PSO 种子 `9C059BC1…`；4g 存档 13/13 哈希相符，使用私有副本。280.015 秒到达计划时限（`timeout_ok`，宿主 1460、Runner 0）；正式报告记录 148 次 3D Present，无崩溃、device failure 或命令列表录制/关闭失败。最终 `mode=off, game_hook=0, dispatch_sdk_ok=0, dispatch_fb_ok=0`，117 次是 **Off 的兼容复制/转换**，不是 FSR 已启用。此运行不报告性能、显存或优化收益。
- **24 帧 / Present 6819**：[Pass Probe 归属](../../../vicebox/runner/build/dot_p0_off_game_20261208_194424/probe-f0024.json) 10/10，同一 command-list close 精确对应 GBuffer snap 0 一项；RT0、RT1、Depth、Stencil 原始文件齐。D32 深度 1280×720，921,600 个样本全为有限值，范围 0.02377–1.0；这份深度不是全空。室内人物在 Off 路径的前后图中都能辨认，输入/输出 HDR 通道均值为 35.70/16.20/4.68 与 35.51/16.11/4.63。[同帧及邻帧对照](../../../vicebox/runner/build/dot_p0_off_game_20261208_194424/correctness-contact.png)；直接回读的场景 plane 0 约 90.92% 像素亮度 ≥220/255。连续画面接下来淡白并出现字卡，**不能据此判定曝光出错**；泛 HDR close 也没有标识特定 GI 或 DoF shader。
- **84 帧 / Present 6889**：[Pass Probe 归属](../../../vicebox/runner/build/dot_p0_off_game_20261208_194424/probe-f0084.json) 仅 2/3，第 3 项录于 84、实际提交于 85（Present 6890），按规则剔除。本帧三个 Present 平面的直接 GPU 回读都是零；没有匹配的 GBuffer / 原始 depth。[输入时间线](../../../vicebox/runner/build/dot_p0_off_game_20261208_194424/terminal.log)显示暂停/恢复覆盖帧 81–86，97 的画面已非黑；**84 只证明该 Present 全黑，不证明持续黑屏或场景光照错误**。在 49/61/73 附近的连续 P2 中仍可见暗区和零散亮斑；没有原版匹配镜头及该时刻的 pass 链，原因未定。
- [机器可读画面收据](../../../vicebox/runner/build/dot_p0_off_game_20261208_194424/correctness-receipt.json)、[各帧 P2 连续图](../../../vicebox/runner/build/dot_p0_off_game_20261208_194424/p2-timeline.png)。B3 用同一路线，4g 用作存档输入；既往 4g 的路线与 pack `632D9109…` 均不同，未验证相机矩阵相同。下一次获准的正确性验收，应在可重放的具体暗场或相机签名触发，而非固定 84 帧；保留 Off，关联同一提交的曝光、GI/Shadow 与合成输入输出，寻找第一个与匹配参考分歧的资源。**本次稳定性冒烟通过，游戏光照、几何和景深正确性未验收通过。**

### 2026-12-09 07:35（北京时间）：渲染专项与暗场取证复核

- **Descriptor ABA**（`e65d59a`）：在同一 RTX 4070 Laptop 上用同一测试，旧代码对 385 槽位返回成功却未持有完整表，测试在提交前按预期拒绝；2 槽对照正常。[修复后](../../../vicebox/runner/build/p1g_20261208_2325/candidate/descriptor-aba.log)同地址、同格式和尺寸的两代 SRV/UAV 都从实际 GPU 读回 0.25/0.75；两个保活租约占用时，第三份不同内容的完整表在压力下返回 OOM，不发布可变直绑或缩短表。固定索引 bindless、普通宽表发布和 CBV 重暂存回归通过。本 oracle 自己保留两代租约，**不单独证明提交后何时回收**。
- **Packed HDR**（`5b218f5`）：旧 uniform-only 状态回调遇到混合状态时 [正向同步断言失败](../../../vicebox/runner/build/p1g_20261208_2325/hdr-red/hdr-red.log)。现按完整 mip/slice 状态逐个复制后原样恢复，拒绝不完整或计算队列非法状态，不将 twin 标为更新。真实 Compute UAV 写入两代，RGB9E5 SRV 读回一致：257 slice typed twin（读 slice 256）、staged typeless twin（slice 2）及 relaxed cast（slice 256），队列状态/写代次与单独 Debug Layer 回归通过。上轮 Off [105 次遥测](../../../vicebox/runner/build/dot_p0_off_game_20261208_194424/run/telemetry_timeline.jsonl) 的 twin 创建、复制和 clean-skip 计数全为 0，**不能把上轮暗场归因为已存在 twin 的漏拷贝**；首次建 twin 失败或直接格式转换未排除。
- **画面取证**（`9d4eac9`）：[同 Present 覆盖检查](../../../vicebox/runner/build/p1g_20261208_2325/pending/dark_offline/offline-receipt.json)需要场景 token 匹配的 GBuffer color/depth、同一记录中的两处不同外部输入/输出和三个完整 GPU Present 平面。离线 8/8；旧 f24 的链成立，f84 因越帧/缺资源被拒绝。该工具检查的是覆盖与归属，不证明数据流顺序、镜头或光照正确。
- **暗场位置**：[旧 Off GPU 回读复算](../../../vicebox/runner/build/dot_off_dark_evidence_20261208_232916/dark-window.json)，f49/f61 各自 P0 与 P2 的中央 1280×640 区域逐 RGB 完全相同（819,200 像素），其 P1 黑；因此暗块在最终平面合成前已存在。f61 在采集索引约 167.039 s，独立窗口图匹配 263 个几何内点、覆盖约 24.3%，邻窗口不是同镜头；这不是同 Present 证明也不是原版 Xbox 正确性对照。Exact shader [身份表](../../../vicebox/runner/build/dot_off_dark_evidence_20261208_232916/shader-identity-map.json)有 18/18 唯一配对，其中 8 个 GI 还与本地 LARP 的原始 BLAKE3 短标识一致。下一轮只在能采到 IrradianceCache Shade/IntegrateSH、原生曝光的实际绑定与资源时做同镜头 FSR Off 复验；现有记录无法区分 GI、曝光或其他上游步骤，不重复跑游戏。
- **性能、内存**：[既有 Off Demo 六份序列](../../../vicebox/runner/build/p1g_20261208_2325/demo-tail-offline.json)，窗口 5–58：四次兼容层及两次原生 PC 的最慢七帧均为 8/16/24/32/40/48/56。候选热段换代帧记录 10.057 ms 对其余 6.995 ms，等待 3.278 对 3.213 ms。把资源换代与普通帧分别看；现计时将资源更新和 descriptor 更新合并，不能将尖峰归到某个锁。后续仅用同工作量、关 FSR 的 60×4 Demo 分解时间与峰值内存；本轮未新增 A/B、未改 Shader 或宣称速度提升。
- **构建边界**：[串行构建](../../../vicebox/runner/build/p1g_20261208_2325/candidate-build.log)在独立源目录重链 DLL `4E413B2B…` 与五个入口，限 8 物理核；[专项回执](../../../vicebox/runner/build/p1g_20261208_2325/candidate/receipt.json)有 12/12 个针对性测试入口/用例通过（不含独立适配器识别），[导入库与导出名/序号](../../../vicebox/runner/build/p1g_20261208_2325/abi-file-parity.json)与基准一致。未使用旧 strict 288/288 冒充本轮门禁，未部署、未开游戏。

### 2026-12-09 07:42（北京时间）：LARP 对照确认 RAW 显式空视图差异

- LARP `9b3d8db` 的原用例和实现通过[独立 rustc 测试 1/1](../../../vicebox/runner/build/larp_contract_20261208_2336/rust-result.log)（不是整 workspace）。BoxPCXS 冻结 `47a5ff9` 直接调用生产 SRV/UAV reconcile：[同一显式 RAW `NumElements=0` 误扩为 34,721,088 元素](../../../vicebox/runner/build/larp_contract_20261208_2336/box-result.log)，有效非空、部分越尾裁剪、真正全视图和缺省描述对照正常。该测试创建 D3D12 设备，未物理分配大缓冲、未 dispatch/提交。**这不是 GPU 像素证据，不归因暗场**。修复后对照显式零与缺省、真实非空视图做同路径正反回归。
- 2026-12-09 07:49（北京时间）修复提交 `312e4e8`：仅将规范 RAW 明确零元素的 SRV/UAV 与缺省及非空视图区分。宿主使用类型匹配的 null 资源描述，不保留原 backing、不创建 lazy 记录，UAV 的 RAW mirror 仍是 UAV。宿主描述里的一个元素是合法类型占位，不表示游戏获得了一段可访问缓冲。依据微软 [SRV](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device-createshaderresourceview)、[UAV](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device-createunorderedaccessview) 和 [NULL 描述符规范](https://microsoft.github.io/DirectX-Specs/d3d/ResourceBinding.html#null-descriptors)。独立 [验收回执](../../../vicebox/runner/build/dot_empty_raw_verify_20261208_2346/metadata-validation.json)记录 MSVC /W4 /WX 语法检查 5/5 和 CPU metadata 断言 4/4。没有重链、新建原生描述符、访问资源、提交 GPU 命令或启动游戏；新修复未经实驱端到端验证，也没有证据将其归因为暗场。
- 原生光照取证已有[小窗口判据](../../../vicebox/runner/build/dot_off_dark_evidence_20261208_232916/native-sampling-handoff.json)：先从已匹配的 IrradianceCache RadianceCopy 中取实际映射表、源资源及目标，检查确认写入的非零 tile 内部 8×8 同偏移 RGB 拷贝，不以相近帧号、边框或 FFX 曝光字段替代。这不涉及 Shader 转译，采样尚未接线或运行。

### 2026-12-09 08:13（北京时间）：LARP 三路对照与分项验收

基线为 BoxPCXS `9938242` 工作区冻结件加首组预算清理，不是干净主线完全门禁；LARP 为 `9b3d8db`。RTX 4070 Laptop（10DE:2820）上 [合法路径控制用例](../../../vicebox/runner/build/larp_positive_20261208_2359/standard/receipt.json)实测 D32S8 深度/模板、双 DSV 隔离、普通 Compute→Fence→Direct 回读 3/3；不覆盖新的 in-list wait 拆段或 TLAS 退休问题。[D24 原生对照](../../../vicebox/runner/build/larp_positive_20261208_2359/native-d24/initial-native.log)按两边生产源中的深度转换程序在同一驱动逐一验证 65,536 个合法 R16 值：24-bit 深度 0 差异、模板 0 变动、单调性和端点一致、Debug Layer 0 警告/错误。此证据只排除该转换路径的数值差异，不是游戏画面或 Shader 转译验收。

| 方向 / ID | 本轮生产差异与本地提交 | 验收范围 |
| --- | --- | --- |
| 渲染 R2 | `e695ca2`：延迟或空 backing 的 SRV/UAV 占位保留正确视图维度，格式仍按设备能力检查 | 干净的选中测试 TU：3D UINT、2DArray、明确 Cube、普通 2D 与 2DMS 形状元数据通过。无需错误绑定或设备访问，不能据此给游戏像素结论。 |
| 队列 Q1 | `03c9712`：正常 Xbox 命令前缀在随后地址等待前封存，不再只依赖特殊 value-write | RTX 4070 上正常 upload→readback 拷贝和已满足的 wait 录制来验证原生段顺序、相邻 wait 不多切；未提交 GPU 工作。原有最多 64 段限制未改，不能外推到原生注入、打开的 query 或标题所有实际等待。 |
| 队列 Q2 | `6011d57`：32 位 wait 只掩观察值，不掩 reference；64 位旧路径不改 | [冻结重链日志](../../../vicebox/runner/build/larp_positive_20261208_2359/l3q2-build.log)：7 个 32 位和 2 个 64 位生产谓词编译期断言通过；未向驱动送任何 wait。 |
| 生命周期 L1 | `72d9909`：精确注册起点的 TLAS 绑定由 owner token 决定；不明分配仍按帧龄，旧提交继续持有版本 | 正常 BLAS/TLAS、提交 Fence、同 VA 换代与旧 slice 精确复用实测通过。6 个生产 constexpr 覆盖仍活的 owner、已换代 owner、未注册 63/64 界及边缘；未跑 64 个活跃 HWRT 游戏帧。 |
| 生命周期 L2 | `73436c6`：识别全地址页表失效标记，撤销查找/延期队列，不动独立记录/提交保活 | 正常 HWRT 工作完成后，CPU 元数据确认有限的零基址范围不改；全量标记使 active 和 deferred 为零。首次 owner 统计未开启的 fixture 失败保留；最终测试进程自行启用既有采样，父环境无需加开关。 |
| 额外驻留 L3 | `9b4bc6d`：已提交的 title 纹理分读/写用途评级，不改变 Required 记账 | [RTX 4070 正向回执](../../../vicebox/runner/build/larp_positive_20261208_2359/l3q2/receipt.json)四个合法 8×8 纹理：SRV 默认，UAV `0x90000000`，RT+UAV / DS `0xA0010000`。证明 API 接受与分类不变，未测驱逐、性能或画面。见微软 [Residency 指引](https://learn.microsoft.com/en-us/windows/win32/direct3d12/residency)。 |

**FSR Off 游戏准入 5/5；另通过一项 WDDM 驱动策略，不用它替代五项正确性。** [最终定向回执](../../../vicebox/runner/build/larp_positive_20261208_2359/final-nogame/receipt.json) DLL `711CCE3AE7988A8E52008E74B2A421898757322346FDB79F3F61B77E9E5D0654`、冻结输入 `dae3fce7…`，三个结构化用例通过，另核实实际 RTX 4070；不是干净主线 Strict，也不是游戏结果。只用该冻结 DLL 做一轮游戏画面正确性，不混入后来新发现。以前 RAW 显式空、预算冗余、数值等价的 D24 和驱动控制不计数。未改游戏 Shader 转译、PCSH 绑定或 Pack；仍以相同镜头、曝光/间接光照的原生资源链判断画面。

尚未闭环：已有 R1（Placed SRV 非语义 padding 引起多余重解码）仍只是静态候选；不给性能或游戏光照归因。

### 2026-12-09 08:22（北京时间）：FSR Off 实际游戏与后段室内定位

[实机回执](../../../vicebox/runner/build/dot_larp_off_game_20261209_0016/correctness-receipt.json)确认私有进程加载 `711CCE3A…`、XSS、FSR Off、game hook=0，SDK 与 fallback dispatch 均 0（旁路 147）。同旧基线的 Pack、路线、配置、预热、13 个存档文件和其余运行模块；280.015 秒按上限退出，161 个 3D Present（162 个帧时样本），无崩溃、设备移除、CmdList 录制或 Close 失败。脚本推进与镜头不同，不将本次作为性能 A/B 或对画面整体正确性的证明。

同一 Present 的采样链通过 `55/61/67` 三帧，`24` 缺匹配的外部输入/输出；[几何配准](../../../vicebox/runner/build/dot_larp_off_game_20261209_0016/geometry.json)在新 GPU/窗口都没找到旧基线暗场 f61 的合格同镜头。两轮现有 twin 的创建/复制/干净跳过均为 0，不归因到已有 twin 复制；原生 GI/曝光阶段未采样。

**后段室内另设待验，不能用旧 f61 冒充。** [GPU 平面回读](../../../vicebox/runner/build/dot_larp_off_game_20261209_0016/present-timeline.json) f121/133 能看到橙衣人物、双层铁床、侧窗；f145/157 出现成排条灯，f157 顶右白亮范围更大。四帧各自全屏 921,600 像素的 RGB P0/P2 完全相等，P1 全零；这组亮暗在最后平面合成前已存在。不同帧并非同一固定镜头，窗口 shot0062/63 落在开/关暂停前后、0064/66 实为暂停界面，不作闪烁结论。下一次只做 FSR Off 的后段室内回归，确认灯列/灰墙/门柱后固定视角，至少记录 12 个独立连续 3D Present、排除移动/停顿和遮挡，并尽量对上前后 HDR/曝光源数据。

当次实机使用的 711CCE3A 冻结 DLL 尚不含后续 Q6 与 L4 修复；详细触发及后续单独验收见下方台账。不将其归因到这次的灯光或几何。

### 2026-12-09 08:34（北京时间）：后段室内闪烁确认，设备移除另案

**画面现象已复现，根因未定位。** [定向实机回执](../../../vicebox/runner/build/dot_larp_indoor_off_20261209_0024/run/playtest_report.json)再次核对加载同一冻结 DLL `711CCE3A…`，XSS、FSR Off、game hook=0；实际 SDK/fallback dispatch 0，Off 旁路 178。释放全部输入（SEQ54，232.351 s）后，人物自然转到双层床/灰蓝门/顶灯的同一镜位。约 284.7–296.1 s 的 HUD 6701–6711 对应 11 个独立、连续的 `frame_execution` Present，[窗口逐帧亮度](../../../vicebox/runner/build/dot_larp_indoor_off_20261209_0024/dense-window-frames.json)显示灯芯奇帧 208.90–228.82、偶帧 0.59–1.91（8-bit 亮度）；五次由暗复亮。独立上窗孔 220.58–224.60、暖色墙斑 226.94–233.10，未随灯等幅变化，不支持直接归因全局曝光。逐帧排除 HUD/人物；[独立几何标记](../../../vicebox/runner/build/dot_larp_indoor_off_20261209_0024/optical-registration.json)10/10 相邻对通过，每对左右共 5–7 个锚、中心漂移不超过 2 px（960×540；交并比 ≥0.65）。宽区域 SIFT 在明暗之间受强变化未过；同亮相位 6703/6705 的 SIFT 为 13 内点。[最终配准回执](../../../vicebox/runner/build/dot_larp_indoor_off_20261209_0024/indoor-final-validation.json)还确认同室此前 HUD 6696–6700 灯芯均低于 1.4。见[室内连续样张](../../../vicebox/runner/build/dot_larp_indoor_off_20261209_0024/indoor-flicker-9frames.jpg)。已复现后段症状，不当成旧 P0 f61 暗镜头的同景复现。

**没有定位到首次出错的 pass。** [原生 Present 平面](../../../vicebox/runner/build/dot_larp_indoor_off_20261209_0024/native-present-control.json)晚段诊断帧 109–181 的七组 P0/P2 像素相同、P1 为零，但诊断编号不同于 HUD，每 12 个诊断帧取一组，未抓到目标镜头相邻明/暗成对的原始平面或原生 GI/曝光；不能以稀疏的 P0=P2 排除本次最终合成，且宿主 Off 双线性在 P0 前，仍须按真实输入→输出判断。

**独立 C01：设备移除，不与闪烁合并归因。** 计划 355 s，游戏 326.578 s 提前退出，195 个实际 3D Present；录制/Close 失败为 0。最后成功 Present 记录 6712（窗口最后核验 HUD 6711）；[提交时间线](../../../vicebox/runner/build/dot_larp_indoor_off_20261209_0024/run/telemetry_timeline.jsonl)在 runner 297.752 s 已看到主 Direct fence 38236/38236，下一份 314.319 s 遥测首次看到移除哨兵。最后宿主提交 seq24762 发出 fence 38237、提交前完成 38236，不能说 38237 已完成。另一原生 Direct 的 [QueueDependency 首次观测](../../../vicebox/runner/build/dot_larp_indoor_off_20261209_0024/run/device_removed_trap.txt)返回 `DXGI_ERROR_DEVICE_REMOVED (0x887A0005)`，设备原因为 `DXGI_ERROR_DEVICE_HUNG (0x887A0006)`。事故钩子枚举 5 个原生 Direct、1 个 Copy；[DRED 记录](../../../vicebox/runner/build/dot_larp_indoor_off_20261209_0024/run/telemetry.txt.dred.txt)证明 DRED/sync diag 未启用，无有效 breadcrumb/page fault，`UINT64_MAX` 是[微软定义的移除哨兵](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12fence-getcompletedvalue)，并非完成或零积压。这与同 DLL 前一轮 280.015 s / 161 个 3D Present 按上限正常结束不同；前一轮最后 6836 的遥测 Direct 是 38331/38330。观察点和最后提交都不等于故障命令；不据此归因于 Q6、灯光、驱动或显存压力。后续若专门重跑 C01，在创建设备前启用 [DRED](https://learn.microsoft.com/en-us/windows/win32/direct3d12/use-dred)，不与画面验证混作性能 A/B。

**下一轮 C05/C06：跟踪 A/B 写入与交付，不先改曝光。** LARP `9b3d8db` 的 `copyback.rs` 说明标题曝光目标交替，Map 不等待，期望读该槽上一份已完成的写回。Box 旧 280 s 的 `tex_map` 仅见 365 个符合 1×1 RGBA32F 外形的 Map；`cp=906` 是录制复制数，`f0=0.022` 是最近任一 256 B FLOAT/UINT 映射首分量的汇总，不辨资源、A/B 或完成值，不能确认标题曝光。当前 `scarlett_texture_readback.cpp` 可以按全局未知 UAV epoch 选中已登记的任一 UAV，且选择时即提前登记复制 epoch，不代表发出或完成；这仍只是待验分界。

1. 沿[已核对的原生 shader/槽身份](../../../vicebox/runner/build/dot_off_dark_evidence_20261208_232916/native-sampling-handoff.json)绑定实际 A/B（亮度直方图合成与 `PS_CalculateExposure`，现有 PCSH 不重译）。在同一室内连续明/暗 Present 取 HDR 输入、对应产出及 Off 前后与 P0/P1/P2；对实际写入资源记 token、backing/mapping 代次、写入 list/queue/fence。若 producer 输出或读取的槽先不同，查历史、局部光照输出及绑定；宿主 Off 输入正常而输出交替则独立追该路径。
2. 对两个真实 1×1 目标记录写入来源（已知资源写与全局未分类写的区别）、真实 Copy 完成 fence、CPU Map 当时 completed fence 与精确 RGBA bits；若 GPU 写入在预期而已完成的同槽值没有交付，才沿 readback 追旧值。保持原来的非阻塞 Map，不加同步等待或全局采集。只在 FSR Off 验证本问题，不从一次局部光照采样判定整个 GI 或曝光已正确。

### 2026-12-09 09:25–09:31（北京时间）：已提交版本室内 Off 实测及 Windows 141

[构建输入](../../../vicebox/runner/build/dot_main_475f143_indoor_dred_20261209_0122/build-input.json)为干净 `475f143`，不含待提交源码；[实际进程模块](../../../vicebox/runner/build/dot_main_475f143_indoor_dred_20261209_0122/live-loaded-exact.json)确认 D3D12 `24A3C47A…`、GameInput `C8C43E01…`，按旧室内路线复用已校验的 13 个存档、暖种子与原 PCSH 包。XSS、FSR 锁 Off、`game_hook=0`；SDK/fallback dispatch 0，Off 旁路 228。DRED 在设备创建时开启并由[实机标志](../../../vicebox/runner/build/dot_main_475f143_indoor_dred_20261209_0122/live-dred-active.txt)确认为 `1/1/1`，SyncDiag=0。新版 DLL、GameInput 和诊断钩子同时不同，不作性能 A/B。

**灯闪仍在，定位到最终平面合成之前。** [原生 GPU 平面样本](../../../vicebox/runner/build/dot_main_475f143_indoor_dred_20261209_0122/probes-and-frames.json) ordinal 184–187 各自的 P0 与 P2 全部 230,400 个 RGB 像素相同，P1 的 RGB 为零。只有 184/187 确认同一室内构图：[同景测量](../../../vicebox/runner/build/dot_main_475f143_indoor_dred_20261209_0122/matched-native-bunk-parity.json)的 5 个独立背景标记中心最大位移 0.606 px、IoU 最低 0.918，右侧日光斑 59.491→59.937，顶灯 2.313→196.687（均为 640×360 的 8-bit 预览均值，非 HDR 线性亮度）。亮暗已在送入最终平面合成的 P0 中。两帧不相邻；同组 Close 探针的提交号 7387/7390 和原生 P0 ordinal 不能直接当作窗口 HUD 编号，本轮没用窗口样本重证旧 11 帧的连续奇偶模式。

**尚未定位哪个前级首先异常。** 仅 ordinal 185 的同一 `external-upscale-post` 录制捕到完整 Off 输入/输出（Close 探针 submit-present 7388、提交 fence 41091、读回时完成 41092）。这不是 184/187 的成对阶段输入，也不是 Off 之前时刻的原生 GI/曝光采样。下一次获准专项时，先在明确同一 Present 的亮/暗两帧各取原生 GI/曝光 A/B 的资源身份、写入与 readback 完成 fence，同时取 Off 输入/输出与 P0；不要以提高全部采样频率或关闭景深替代逐级定位。

**稳定性没有通过，与灯闪分开。** [报告](../../../vicebox/runner/build/dot_main_475f143_indoor_dred_20261209_0122/run/playtest_report.json)到达 355,000 ms 时限，246 个帧时样本、场景计数 245，最后记录的 Present 是 7449；越过旧 326.578 s 的应用挂起点，本次没有同类应用 `DEVICE_HUNG` trap、有效 DRED breadcrumb 或 page-fault 回执。不过[退出尾部](../../../vicebox/runner/build/dot_main_475f143_indoor_dred_20261209_0122/run/report.txt)为 `visible_windows=0`、`TerminateProcess failed error=5`、`0x80000003` 断点状态，[外层](../../../vicebox/runner/build/dot_main_475f143_indoor_dred_20261209_0122/ended.json) 09:31:15.527 以 rc=1 结束，不是干净退出。

[Windows 同时间窗记录](../../../vicebox/runner/build/dot_main_475f143_indoor_dred_20261209_0122/kernel-timeout-evidence.json)在 09:30:47.863／09:31:04.698／09:31:05.790 见三条 NVIDIA 153，均为 GPUID 100；同一 WER 报告 `05df3d5f…` 09:31:19.595 入队、09:31:43.640 归档为 **LiveKernelEvent 141**，bucket `LKD_0x141_Tdr:6_IMAGE_nvlddmkm.sys_Ada`，指向 `WATCHDOG-20261209-0931.dmp`。依据 [Microsoft 0x141](https://learn.microsoft.com/en-us/windows-hardware/drivers/debugger/bug-check-0x141---video-engine-timeout-detected)，这是 OS 记录的 GPU 引擎未及时响应，不是蓝屏结论。Watchdog 目录权限拒绝，未提权、未读取 dump；报告未建立出错 PID、队列、命令或资源，与应用断点、旧 `DEVICE_HUNG` 或灯闪的因果尚未定。独立保留 Windows 事件、应用退出和最后一份有效 fence；无需在此重跑或更改 TDR/用户设置。

### 2026-12-09：活跃缺陷与兼容差异（不列已验收修复）

本地参考 LARP `9b3d8db`。下表只列未做完的独立事项。共 **38 项可行动缺陷/兼容差异或诊断错误**：实机复现 2 项、源码定位 36 项；另列 3 个优化机会、一个探针覆盖缺口与一个输入契约待证项，不并入 38。共用 C01–C06 对应的是上层任务，不重复计数。室内光照与 Device Hung 不从源码类比直接建立因果。

表一为已追到触发条件的源码对照，并无相应游戏归因；表二显式标证据。小实验先用已有正向 CPU/真实 D3D12 oracle；性能与内存只用 FSR Off 例程，游戏只在确需画面/稳定性时进入。

| ID / 排查优先级 | 触发、代码与预期症状 | 最小独立验收 |
| --- | --- | --- |
| Q7 / P0 稀疏解绑与视图代次 | `RetireUnmappedRanges` 按 piece 的完整跨度相交退休；`descriptor_views.cpp::PurgeUnmappedNativeViews` 按首地址建立索引，再只探 `viewVa,1`。首地址仍可读而中间页撤销时，旧视图可能保留，`uma_budget_trim.cpp` 仍确认 purge 序列。LARP `pieces.rs::released/meeting` 按实际来源区间相交淘汰整个 piece，并推动关联宿主范围换代。 | 多页视图只撤中页，确认整个承载 piece 的旧 binding token/generation 在 CPU 侧失效；相邻不相交视图保持；新映射能正确再绑定，在途对象仍由 fence 保活。不提交已经撤页的视图。区别于只撤首地址的原 N1 用例。 |
| Occlusion / P1 内置深度同步 | `VTableBegin/EndQueryX` 直接挂原生 occlusion，D24S8 孪生深度同步的 `translated_depth_plane_blit.cpp` 在同录制中用 depth ALWAYS 画全屏三角形，会成为潜在查询样本。LARP `host.rs` 以 `query::outside` 给内部深度操作分段；[微软查询契约](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_query_type)区分普通计数与二值查询。先前 280 s 的查询 begin/end 各 4131、深度 blit 292 仅说明两类功能出现，不能证明同一查询内重叠；D24 数值等价也不验证计量。 | 合法 Begin→仅内部深度同步→End/Resolve，读回深度正确而 title 计数为 0；正常 title draw 的正对照 >0，并覆盖普通及二值。保持所有已累计的查询段，不用同一 slot 直接重开。 |
| L5 / P1 源纹理最后一位 title owner | `cross_format_alias_twins.cpp` 的登记项强持 source 和 twin，`OnSourceDestroyed` 在当前源码只见测试调用；`OnScarlettResourceDestroyed` 的最后 binding 分支清了 `ResourceAliasManager` 的另一种 shadow twin，却没有跨格式 registry 解绑。LARP `Resource::drop` 断开 staged cache，运行中的资源另由提交保活。风险为旧缓存项/资源长留，不是已观测的游戏泄漏。 | 两个 wrapper 共原生 backing：先释放一个勿清，最后一个移除新查找；已在途 holder 仍持两端直到 fence。分开核对 native-only 互操作与未包装资源，不宣称补上最后 wrapper 入口即覆盖全局。 |
| Q5 / P1 32/64 位尾写顺序 | `recordedValueWrites` 本来按 title 录制顺序；`queue_exec_present.cpp` 将 deferred32 单独放进 completion callback，64 位经 `PublishBatchDeferredWritesLocked`。普通回收先 callback 后宽写，压力路径顺序又相反；同一自有对齐 8 字节的 64 位再低 32 位覆盖可得到错序值。LARP `host.rs` 同一序列按录制宽度依次发布。 | 用共享生产规则做短 CPU 正例：64→低32 与低32→64 的最终字各自精确，普通完成与同步收尾同序；保留 readback 先完成、写完后才通知和独立 BVH marker，不制造挂起或不可达队列等待。 |
| H04a / P1 剩余混合纹理物理归属 | 64 MiB 父堆 + 40 MiB placed + 80 MiB 独立 committed 的两层问题须分开：预算决策错把 24 MiB 实际 free 算成 0 已单独修复，本行只保留总物理量、独立 committed 归类及 native 退役。总量估算仍有逻辑 120 MiB 而非理想 144 MiB 的例子，未以本次测试证明游戏差额。 | 以独立 committed 真原生 L0/Card/native lease 修正总口径，保留同一 `LiveSrvTextureBytes` 逻辑账，最后原生引用对称释放；不能把已验证的回收决策当作总量或驱逐验证。 |
| H04b / 余下的 staging 口径 | 普通 one-shot UPLOAD、PageDir 正常未入池的 UPLOAD/READBACK、普通 SmallReadback 现在已分别实机核对。老工件没有逐笔从账到资源的证据。 | 剩余在 BAR 路线、legacy weak budget 跨 budget teardown 的外部持有、和真实高压/竞争情况下的 scope；不得以普通小资源的 PASS 当已覆盖或证明触发现有画面。 |

**次级源码差异；Q3、Q4 与 HWRT Compaction 列为独立优化候选，不计确定缺陷。**

| ID | 确切范围与验证边界 |
| --- | --- |
| Q3 生产端发布点 | Box `WriteFrameMarkerX`/64 位入口只登记，`RecordBatchWrites` 将已提交值都系在整批 `completionFence/writebackPoint`；LARP `list.rs/host.rs` 在已知等待目标处结束该 producer part 并单独发布。不与 Q1 的消费者分段或 Q5 的宽度顺序混同；仅在证明目标被等待后用轻量 marker + 普通 suffix 核对，不全量拆批，不声明本次卡顿收益。 |
| Q4 跨队列保守等待 | `queue_async_sync.cpp` 的 last-writer hand-off 在换原生队列时等上一队末尾；LARP `host.rs` 可依据范围和 layout 选择。只能为完整证明互不相交的请求去掉等待；普通双队列独立 Copy 正确读回，重叠和未知范围仍保守。合入 P03/P06，不重复计数；不把原生 Compute=0 当作没有 guest Compute。 |
| R3 窗口宽高比 | `scarlett_present.cpp`/`scarlett_present_impl.cpp` 的满幅合成/传统 HWND Stretch 缺等比目标矩形；LARP `planes.rs`（`c0b9918`）按物理客户区居中。16:9 图在 1920×1200 为 1920×1080、上下各 60 px；加 16:9/宽屏/显式子矩形对照。按 [DXGI_SCALING 文档](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/ne-dxgi1_2-dxgi_scaling) 单换枚举在 legacy HWND 不足。未查实本局出现。 |
| R4 显式跨家族 cast list | `CreateCommittedResource3` 对应 `0x3F8` 只用列表决定是否升同族 typeless，未保留该列表给视图解析；LARP `resource.rs` 保存并传实际允许格式。[微软格式列表](https://microsoft.github.io/DirectX-Specs/d3d/VulkanOn12.html#format-list-casting)允许能力支持的合法同字节宽度解释。正例 RGBA8_UNORM→R16G16_UINT：原始 `01/02/03/04` 应读 `0x0201/0x0403`；以明确能力或合法回退验证。无当前标题实际非空列表的证据。 |
| R5 Packed HDR 的 RT/UAV 替代精度 | 不支持原生 RGB9E5 目标时 `scarlett_resource_format_policy.h` 优先 R11G11B10；LARP `resource.rs` 用 FP16。RGB9E5 中红 `257/256` 可由 FP16 表示，在 R11 近 1 量化为 1。用有效 RT 写/采样对照 Pixel，另检查非负 clamp、alpha、显存成本。与原始 R32_UINT 的共享位重解释及已测 HDR Twin 不是一项。 |
| R9 QUADLIST 顶点号 | 主机 `translated_ia.cpp` 对有普通逐顶点输入的非索引 Quad 复制 VB `012023` 再 DrawInstanced 六点，使同时使用 `SV_VertexID` 时看到连续 `012345`；须保留重复顶点身份。对照已有合成 IB 的正常索引绘制，合法着色仅把 ID 映到颜色、两实例。LARP Quad 近似不作为 oracle；未确认标题命中。 |
| HWRT Compaction / P2 | `scarlett_hwrt.cpp` 合法 COMPACT 实际已发，但按源 AS 容量分配目标 slab，未以已完成 compacted size 缩小占用；LARP `rt.rs::compacted_size` 有已就绪尺寸门控，缺值回退。优先用普通小 BLAS 录制合法构建/读取已完成 size 后，对照内容和 slab byte lease；不靠猜测尺寸或篡改地址。当前仅内存机会，不是缺 ray trace。 |
| HWRT 会话 teardown / P2 | `ScarlettDevice::Release/DestroyDeviceFastState` 的正常释放路径未看到清 singleton HWRT；release API 已存在，当前已见显式调用在测试，不能排除外部调用。核对最后一个真 native/session owner 结束后再清已退休 AS/pool；另测两个 wrapper 共设备时不能提前析构。不是 L1/L2 已修的地址簿/撤映射。 |

**新增独立台账**。以下各行尚待修复或尚有正向验证未完成；“源码”不是已复现游戏故障，“待证”不计作确定缺陷。

| ID / 证据 | 触发与影响 | 最小独立验收 |
| --- | --- | --- |
| C01 / 实机 | 旧 `711CCE3A…` 室内在 326.578 s 报应用 `DEVICE_HUNG`（DRED 未开）；新 `24A3C47A…` 的 DRED 轮无应用 trap，但时限退出异常且 Windows 单独证实 141。不能用 Present6712/7449 或最后队列进度指认为故障指令，不把 Windows 证据与旧 trap 等同。 | 保留既有原始工件；以后有明确诊断窗口时创建设备前开启 DRED，同路线/pack/FSR Off 观察自然复现，不人为制造挂起、不把时限内没发生当作修复。 |
| C05-Indoor / 实机 | 旧固定视角真 Present6701–6711 灯芯按奇偶明灭；新原生 ordinal184/187 的灯光差异已见于 P0，最终合成不是两帧差异的首次产生阶段。原生 GI/曝光与 Off bypass 之间仍未定位。同场设备移除是独立事件。 | 同镜头逐真实 Present 采相邻明暗、真实 A/B 资源、producer/Copy/fence 及 Off 前后和 P0/P1/P2；先定首个错误阶段，再选修复。详见上文静止灯光事件。 |
| C04-NeutralGraySignal / 源码 | `srv_backing_upload.cpp` 的 NeutralGray 填充与重叠 mip Copy 共用同一 ring。两条都先提交 Execute 后发 `Signal`；失败只暂存目标（Copy 还暂存源）引用，`slot.fenceVal` 仍为 0，另一次正常分配仍可把该槽视为空闲并重置 allocator、覆盖保活。在原工作未完成时不满足 [Allocator::Reset 合同](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandallocator-reset)。区别于其它 uploader/Detile 的失败时直接释放：此处是引用仍在却无不可重用状态。未观察实机触发，不归因室内闪烁或 Windows 141。 | 区分未提交、已提交有完成点、已提交未确认完成；同时覆盖 owner Release、析构、设备重绑及 idle。现 `ResetLocked` 可等待尝试但未成功的 marker 后仍释放，idle 在首次未发布成功 marker 时也可提前返回。需要同一 queue/fence/代次的已排入并实际完成标记；超时、设备移除或未知值不当完成。允许恢复验证时先做独立状态机，再做正常填充、overlap、退役及像素读回，不制造原生 Signal 错误。 |
| C06-Lease / 源码 | placed-buffer selective readback 的提交快路用当前 backing tag + token 猜布局，而实际可安全发布仅在该录制捕获 `PlacedBufferReadback::selectivePhysicalLayout_`。不是图像 readback 的 layout 问题。 | 同一自有映射的「已登记未捕获→确实捕获→重新初始化清空」CPU metadata 验证，不放行无生产 lease；验证已获得 lease 的正常路径。 |
| C06-TexState / 源码 | `MappedTextureReadbackHub` 对普通 UAV-only、原生 UAV 状态未衰减的 DEFAULT 纹理固定发 COMMON↔COPY_SOURCE；LARP `copyback.rs` 取真实 layout。旧 1×1 统计无法证明这是当前曝光。 | CPU planner 核对真实 UAV 前后态，未跟踪与 split 延后；修后只提交合法的状态转换和小纹理回读，再查正常 UAV 使用。 |
| C03-PredLatch / 源码 | `VTableResolveQueryDataX` 为了 CPU 镜像临时清谓词再按原地址重设；同一槽后来改写后能重新取得新值，但 [D3D12 谓词](https://learn.microsoft.com/en-us/windows/win32/direct3d12/predication)应保持游戏显式设置时锁存值。旧游戏遥测 `pred(set=0)`。 | 两次正常结束的 query 在同一合法槽写不同结果；只由 title 显式设一次 predicate，另验内部镜像不改变后续正常图块及 readback。 |
| C03-BundleOM / 源码 | `VTableExecuteBundle` 进入前调用 `RestoreTextureStates`，可能释放父 list 已绑定的 RTV/DSV 原生状态；Bundle 继承 OM 绑定，不能自己再设置 render targets 或 ResourceBarrier。现测试主要是 compute bundle。 | 不执行不匹配状态；修后用普通继承的 color/depth 色块，分别比较直接 Draw 和 Bundle 的回读，父录制接口与其他有效 bundle 路径不变。 |
| C03-MSAAQ / 源码 | 同一标准 pattern 的 4× 已 typeless 彩色 RT 可从 `CreateCommittedResourceX` 快路保留 Quality，typed D32 升级却清为 0；PSO sanitize 与 Draw signature 又忽略这个差。LARP 保留资源与 PSO sample desc。 | 能力允许时仅先合法创建设备/资源并查两端元数据，不绑定已知 mismatch；修后用匹配 color/depth 画斜边+Resolve 与普通 Quality=0 对照。 |
| L6-OffDescriptors / 源码 | `ffx_xbox_runtime.cpp` 的 FSR Off 宿主双线性每 context 64 组可见 SRV/UAV，按取模重复写，未按实际 fence 选择；CPU 锁不保护 GPU 在途，[D3D12 descriptor 表](https://learn.microsoft.com/en-us/windows/win32/direct3d12/advanced-use-of-descriptor-tables) 要求保持。总旁路 178 次不证明同 context 的旧项还在途，更不直接解释两相。 | 先用生产分配器元数据断言在途 slot 不覆写；改后用正常合适输入回读，不能在原生 GPU 提交故意非法覆写。 |
| L7-TwinPredicate / 源码 | `SyncKnownWrittenTwinsForRecording` 在条件关闭的合法 title draw 前录入内部 Copy，并立即写入 clean journal；D3D12 的 `CopyResource/CopyTextureRegion` 受谓词控制。随后同一列表清谓词，源 epoch 未变，下一笔有效 draw 可能错跳尚未实际执行的 Copy。不同于 L4 丢弃 journal、C03-PredLatch 重绑。旧室内 `pred(set=0)` 不支持归因。 | 先在 production 录制策略核对 conditional Copy 不设 clean；修后用合法源内容 A→B、条件关闭 draw→清谓词→正常 draw/readback，保持原 title 谓词锁存，实际 Copy 必须执行。 |
| PSO-StaticOrder / 源码 | `translated_root_signature_cache.cpp` 的持久 PSO key 仅追加固定 `_ss`，实际静态 sampler 会因 PCSH pack `[B]`→`[A,B]` 排位变动。现有 order digest 只测试，内存 cache 的 root pointer 保护不进入磁盘 key；LARP `3a4c0c7` 记录实际位置。尚未证明 Box 的驱动 `Load` 会接受过时 key 或本机像素错。 | 先使同 shader/root 合法不同 slot 的 key 不同，再测新的 persistent key、正常采样及旧缓存安全错失；不拿其他驱动 CachedPSO 的失真代替本机结果。 |
| P09-Studio / 源码、窄实现编译通过 | 已在 typed 单平面 RGBA8_UNORM，输入 `RGB_STUDIO_G22_NONE_P709`、输出同格式 full-range SDR 时禁止直拷，编码值 16/235 按公式扩为 0/255。其它格式/覆盖层/HDR 不套此规则。并非修正 Rec.709↔sRGB 全部传递函数。 | 仍缺 RTX 上真实单平面 P0=16/235、合成 P2=0/255 的两色读回；相同 full-range 对照不变。与当前 cs=0 的室内闪烁分开。 |
| P10-scRGB / 源码 | FP16 HDR scRGB 直接复制保留有效负分量，现有合成/输出提前 `max(x,0)`；透明黑零 alpha 层让原应不变的底图从红 -0.125 变 0。见 [Advanced Color](https://learn.microsoft.com/en-us/windows/win32/direct3darticles/high-dynamic-range)。 | 在相同 FP16 HDR 输出下比较直拷和零 alpha 覆盖小色块，独立保留合法 >1 和负值 controls；不以 tonemap 到 SDR 的 clamp 做 oracle。 |
| P11-OutputRefresh / 源码 | 相同尺寸/格式的窗口移至另一显示器或系统 HDR 变更，`DetermineDesiredSwapchainColorSpace` / output support 缓存依赖 swapchain 重建/resize 刷新。SDR 缓存还可能使 FP16 提前降为 8-bit。 | 未来用有能力测试机同窗口同尺寸、已控制的显示器能力切换，预期不 resize 也更新 HDR 选择；这次未更改用户 Windows 设置。 |
| P11b-OutputAppliedState / 源码 | `scarlett_present_impl.cpp::ConfigureSwapchainColorSpace` 的回落在 SDR 不受支持或 `SetColorSpace1` 失败时仍写 SDR、标 valid 并缓存 desired，下一次同 desired 可直接返回。合法的同尺寸 10-bit PQ→SDR 转换中，若之前 PQ 已成功，失败后缓存仍可误报 SDR，影响合成编码选择及 P2 元数据。[SetColorSpace1](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_4/nf-dxgi1_4-idxgiswapchain3-setcolorspace1) 有独立成功/错误结果。本项区别于 P11 的显示器/OS HDR 刷新，未证实游戏命中。 | 区分已应用、请求及未知状态。以后用合法模拟 swapchain 验 PQ 成功 → 同尺寸 SDR 首次失败 → SDR 后续成功；旧状态或 unknown 如实标注且不能封住重试，不在用户显示器上人为制造失败。 |
| P12-NarrowPlane / 几何已验，像素待验 | 归一化 UI 覆盖的窄矩形在输出下采样时两边可能取整相等，旧代码会当未指定并变全屏。现有效塌缩轴保留小数边界，正常未指定/普通量化不变；独立 CPU 正例和生产重链已验。 | 仍需独立真实像素：黑底上的合法白窄条只覆盖实际像素中心；无中心时透明、无矩形才全屏，不以 CPU 几何等同实际 shader/scanout。与底图 R3 和 P1 色彩无关。 |
| P14-HdrWhite / 源码 | HDR10 手动合成 SDR UI 的 `kSdrWhiteNits` 固定 200；[Microsoft 的 reference white](https://learn.microsoft.com/en-us/windows/win32/direct3darticles/high-dynamic-range#match-your-apps-reference-white-to-the-os-sdr-reference-white-level)允许跟随系统或应用提供用户值，LARP `hdr.rs/planes.rs` 有独立配置。差的是 UI 的绝对亮度，不是 HDR color-space 缓存或 Studio levels。 | 外部合规测试 fixture 分别注入两种已知 SDR 白参考，黑 HDR 底的白 SDR 覆盖应输出相应 PQ 值；不改用户现实屏幕/设置。 |
| PROBE-ColorSpace / 源码 | `scarlett_present_capture.h` 的 P2 录制保留 DXGI 格式、不锁存实际输出色彩空间；合法 10-bit Full SDR 和 HDR10 PQ 若 RGB 码相同会生成同灰 BMP，但其物理亮度含义不同。新版 P2 元数据已锁存 presenter 当时配置的 output route、HDR 标记及预览含义，旧无字段的工件仍 unknown。室内证据仅是 SDR，不能当原生 HDR 转换验收。 | 录制时记录确切 native colorspace 和预览口径，不添加 GPU Copy；同字节分别带两种合法色彩空间，旧缺字段保持 unknown，不用当前输出猜过去。 |
| H04c-PlaceFreeMetadata / 源码 | `srv_backing_uma_texture_pools.cpp::PlacedPoolHeap::Free` 若插入 `freeSpans` 失败，会吞错误，仍扣减实际 live bytes 并通知 `ReleaseStreamedHeapSpan`。所以活租约计数可正常下降，但仍存活的父堆内，该洞不在 allocator 可用区间；由 total 减 taken 得到的预算 free 仍包含它。该问题不等同于 H04a2 独立 committed 归属，也不代表会重叠分配；未观察实际元数据分配失败。 | 未来先用纯账目/slot 状态检查分别保存 live、可重用和暂不可用字节；对照普通相邻合并及真正空父堆能退休，再验证正常资源分配。不用实机内存压力诱发故障。 |
| H15-HeapCandidateRank / 源码已改，回归暂停 | `PlacedUmaTextureHeapPool::TryCreatePlacedTexture` 的旧 inline sort 比较每次都读取变化中的 usedBytes，Allocate/Free 使用各 heap 自己的锁，与同一原子读写并存不保证排序比较固定。现每候选先采样，真实 fit 仍在锁内重验；未复现驱动故障，不宣称性能。 | 后续可按新小 CPU selector 验固定键/相等元素，另做普通置位回归，保 64 inline、overflow 与原生命周期，不制造旧竞争。这轮未运行。 |
| PSO-DiagPrimary / 源码已改，回归暂停 | `device_fast_state.cpp` 后配设备 B 发布 weak library/compiler，旧 A 退出曾能清掉它，包括 A 没发布过的情况。受影响的是 cmdlist 遥测和 `NotifyPresentFrameEnd` 约每 5 秒条件调用的 `library->TrimIdleState(false)`，不是停掉编译；独立 prefetched/worker 修剪不受这一判词控制。现只在同一个 mutex 且两项 control-block 均匹配时清理。 | 正常 CPU A→B、更老 A/无发布旧 A 不清 B、当前 B 才清；检查空 pair/过期 weak 不误删不同 owner。源码静态验收，未启动设备或测游戏性能。 |
| OBS-BarrierTraceRegistration / 源码 | `d3d12_xs_exports.cpp` 在包装设备/原生接口分流前，每次在 `PC_COMPAT_D3D12_TRACE_BARRIER_ORIGIN` 且 InfoQueue1 可用时注册回调，成功 cookie 未保留。[同适配器可复用原生设备](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-d3d12createdevice)，[多个 InfoQueue 回调依次执行](https://devblogs.microsoft.com/directx/d3d12-debug-layer-message-callback/)。重复注册可使同一消息多占采样额度，不是 barrier 执行错误。 | 按原生设备身份绑定注册与回收，覆盖两条返回路径，不以进程 once 或只比 LUID 代替所有权。以后用同设备两次正常创建和受控 InfoQueue 应用消息验单次采样；不影响其他注册。 |
| OBS-VramGpuUploadOwner / 源码 | `d3d12_xs_runtime.cpp` 的 feature cache hit 返回设备 A 的能力，但只在 miss 更新全局值；`queue_exec_present.cpp` 将它写进当前主预算的 `gpuUploadHeap=`。不同能力的 A→B→A cache hit 能把 B 的标签报到 A。实际上传策略读取独立设备能力。 | 让该字段随同一预算快照报告；用两个正常 A/B 预算快照验证不串线，不能只给 cache hit 补写全局变量。不据此推断分配、落地或预算错误。 |
| OBS-GpuTimestampClockOwner / 源码 | `scarlett_timestamp_readback.cpp` 累加进程级原始 ticks，用最近写入的帧/活动及读回频率换算；`cmdlist_side_state.cpp` 的新设备 active pool 也先读全局频率。1 MHz ×1000 ticks 与 2 MHz ×2000 ticks 各为 1 ms，用后者换算全体可误报 0.75 ms。[D3D12 时间戳按产生样本的队列频率换算](https://learn.microsoft.com/en-us/windows/win32/direct3d12/timing)。与 R53 的无读者字段不同，未证当前单设备计时失真。 | 保留实际提交队列频率，按队列统计或先换算统一单位再合并；先用正常两时钟样本核均值、最大值和零频，再核原生队列。 |
| OBS-IndirectTraceSchema / 源码 | 同步环 v2 的历史 `3b9e778` 使用 64/65 表示 Mesh，`89fc2f6` 重用为 UMA 并把 Mesh 移至 69/70，未改变环版本。`inspect_indirect_trace.py` 以窗口没有其它现代 marker 猜旧 v2。在线快照可以只有现代 UMA 64/65 而尚无 copy marker 66，或历史辅助 marker 已滚出窗口，故可误报 Mesh 事件。 | 以已知 writer 构建或可信的归档来源决定 v2 语义；歧义保留 unknown；新版 writer 与实际读者共同区分 schema。覆盖旧 v2、有/无现代 marker 的新 v2、明确的 69/70 路径及解析器的正常消费。 |
| PROBE-ActiveP0Identity / 源码已改，离线验收；原生 capture 待验 | `0a88d56` 明确记录重排后的实际 P0 token、scene、Present interval 和执行队列；确认仍保留原 `tokens=A/B`。严格工具在新协定下核唯一 P0、实际完成的预览、字段无重复、同队列/同 interval，拒回退混合新旧工件。真实旧工件仅首 token 非零、第二为零或同值时可明确标为旧假设。 | [离线 10/10](../../../vicebox/runner/build/dot_sol_p0_schema2_20261209_1132/passed-offline.log) 及 [隔离生产重链](../../../vicebox/runner/build/dot_sol_p0_schema2_20261209_1132/p0-link-receipt.json) 已证，尚缺真实两层 HDR 新取证 bundle：确认 A/B、实际 P0 B 的同一原生队列和 interval、同时完成各 plane readback。未验证原生画面，不反推旧工件的真实 P0，不归因室内闪烁。 |
| PROBE-CloseFrameSelect / 源码 | GBuffer draw-time 记录 `gbufferCaptureFrame`；同一 `VTableClose` 的正式 GBuffer 路在 frame 不同会报 `frame-changed`，而 PassProbe 的旧附件分支仍只检查 draw count 与 RT0，使用当前 `probeFrame` 给此前选择的 RTV/DSV 打标签。独立 `present_matched` 不能证明 draw-time 附件属于该 interval；严格取证链仍需实际匹配 GBuffer snapshot，未据此否定原画面证据。 | 以后以 scene 与 Present interval 两者一致为旧附件有效条件。分别核同 scene 跨 interval、scene 也变化、同帧对照；跨帧只允许满足自身选择条件的普通 Close 附件，不复用旧 GBuffer 选择。保原配额、正式 snapshot 和实际渲染。 |
| PROBE-Small / 诊断缺口 | 专项 pass probe 过滤小于 320×180、非 depth 多层/3D，未纳入部分 D24、原生 RGB9E5/R32_UINT。加 pass hash 无法读 1×1 曝光与 3D GI，不把缺采当 0。普通非数组颜色 RTV mip0/1 的 GPU 像素验收已单列，不扩张到这些形状。 | 共享已存在的小 footprint/合法深度 plane 读法，单次定向事件序号、资源代次、格式 metadata 和实际数值齐才报告；不扩展全量扫描。 |
| P13-EncodedAlpha / 待证 | 对编码域预乘的 SDR 上层，当前先解码预乘 RGB 再合成；白底+半透明白色在某些输入契约应仍是白，实际公式约 220/255。GDK Present 标志未明确 alpha 域，目前不足以判标题的实际约定。 | 先核 title plane 1 格式/alpha，再用已声明编码预乘与线性预乘两对照；不计为本局实证或把 HDR 负值条目重复计数。 |

**诊断边界（不计新增问题）**：旧室内每 12 帧的原生采样只有一相；新版已有构图匹配的两种 P0 亮度，但采集序号 184/187 不相邻，不代表标题原生 A/B 或 GI/曝光已捕获。用实际写入资源和已完成的 Copy fence 归因，不以汇总曝光形状补缺。旧 [B3 DRED 正向对照](../../../vicebox/runner/build/dot_b3_dred_verify_20261209_024525/report.txt) 只说明另一个 DLL 能采样。R8 的已验 demand 刷新已转出；早先同帧裸 CPU store 后的 descriptor cache-only 仍读红，不等于送了真实 dirty 再失效；仅保留待核其正式合同。

### 2026-12-09 运行时小批修复：三项独立验收

| ID | 独立提交与证据 | 本次仍未验收的范围 |
| --- | --- | --- |
| Q6 稀疏 Copy fence | `59e1a02`，[最终产物 + CPU oracle](../../../vicebox/runner/build/dot_cleanup_fixture_20261209_0052/q6-verification/artifact-manifest.json)：消费者区分正在排队/提交与整批正式发布，保留第一错误。现有 recording 入口 `--sparse-publication-only` 通过，含中间 fence 不发布、最后 fence 放行、部分提交失败不误报；生产 D3D12 DLL 已重链。 | 不模拟实际 GPU Signal 失败，也不验证其后完整恢复或判定游戏缺几何的原因。 |
| L4 弃置录制 | `a3444b7`，[原生设备正例](../../../vicebox/runner/build/dot_cleanup_fixture_20261209_0052/l4-verification/l4-twin-journal.log)：保留非最终 Release 的 journal，尚未 Close 的最后 Release 只清对应 native+generation；同一 native list 的合法 Close/Reset 后重新登记 copy。RTX 4070，1/1，无 Queue/Execute。 | 未修改 L5 的资源最后 owner 解绑，也未归因旧画面或挂起。 |
| R8 部分纹理显式零 | `d034271`，[三层真实 GPU 读回](../../../vicebox/runner/build/dot_cleanup_fixture_20261209_0052/r8b-verification/r8-native-three-layer-readback.log)：仅同 backing、原映射和 CPU owner 且该子资源先前成功发布时允许零回传。RTX 4070 + XMem：真实 Decode→demand materialize 后，原 PFN/VA、同一 native/已更新 digest 的三层 mip0 读回 A 红→透明黑、B 保持绿、C 仍为 neutral。 | 不靠全局 dirty 破坏 GPU-owned/共享资源；重新检查映射后不持有锁跨原生 Execute，不宣称消除一切异步 remap。旧[只重新建 descriptor 的样本](../../../vicebox/runner/build/dot_cleanup_fixture_20261209_0052/r8-verification/r8-three-layer-readback.log)仍读红；该 cache 路径不触发刷新，既非同一 oracle 的修前对照，也未在此修复。定向用例静态链接真实生产对象，另重链同生产源码的 DLL；未拿游戏证明该路径。 |

上述冻结测试均保持 FSR Off；未重跑游戏、未部署、未改游戏 shader。旧 clean archive 自身有 ScopedSubmit/测试对象 C2280，另有 C03 旧 API 导致 C2039，各以现有工作区的最窄 hunk 单独复现/解除，不在新修复提交里。室内闪烁与 `DEVICE_HUNG` 状态不变，二者因果仍未知。

**非关键兼容覆盖待核（不计已知缺陷或本局原因）**：GDKX `ResolveSubresourceRegion`（0x378）仍为明确不支持，标准 `ResolveSubresource` 不是非零目标原点/局部矩形的等价物；Box Present 也未选择 title 的 Sinc/Lanczos 参数，合成固定线性，LARP 同样固定线性，非互为像素 oracle。只在查实标题需要时做合法颜色阵列子项/滤镜图案验证。

### 已有工作区改动收口与保留范围（2026-12-09 09:21，北京时间）

- 已入本地 main 的旧源码：`89a2e67`（菜单预热和 GameInput 的 V1 协议：[WARP PSO 定向用例](../../../vicebox/runner/build/dot_prior_menu_20261209_0107/menu-verification/receipt.json)、[GameInput 常规输入与 GDKX ABI](../../../vicebox/runner/build/dot_prior_menu_20261209_0107/gameinput-artifacts/receipt.json)，[重链后的精确导出](../../../vicebox/runner/build/dot_prior_menu_20261209_0107/menu-dll-artifacts/receipt.json)）；`da235b4`（旧预算包装整改：[CPU placement 与 RTX WDDM P08](../../../vicebox/runner/build/dot_prior_budget_api_20261209_0113/api-verification/receipt.json)，不是新的独立 DLL 或实机峰值）。旧编译前提 `7053240`、`d584126`、`b0720a0` 已单列，均未并入六项修复计数。上列 PSO 用例明确创建 WARP，不是 RTX 实测。该次冻结未单独脚本验收真实跨进程菜单持有；后续 09:25 的 RTX 实际游戏加载结果按该次独立指纹记录，旧 B3 记录不混算。
- 旧 Detile 回调收口暂保留工作区：`compute/rdna2_detile_cs.{h,cpp}`、`core/uma/uma_texture_ahead.{h,cpp}`、`test_texture_layout.cpp`。已做[隔离 DLL 重链及正常 SDK 纹理测试](../../../vicebox/runner/build/dot_prior_detile_20261209_0116/detile-verification/receipt.json)；80 XOR / 24,242,463 与 52 additive / 11,787,346 个元素对照完全一致。这两个入口不是修改的 async callback、满环或设备错误处理的验证，未跑包含人工依赖错误的复合用例。C01 “Execute 已发而 Signal 失败”的保活保持未验、未关闭。
- 旧 FFX/C03 外部资源 scope 仍独立保留：`common/scarlett_native_unwrap.h`、`amd_fidelityfx_xbox/ffx_xbox_runtime.cpp`/shim test，以及 `core/d3d12_xs_cmdlist_core.cpp` 和 `cmdlist_barriers_queries.cpp` 的对应 hunks。**旧未提交实现的正常对象生命周期阻塞**：有效 Begin 后丢弃不再提交的录制，在最后 Release 先 `DestroySideState`，却由 notifier 析构调用 `EndExternalPassResources`，后者重建 side state、录 barrier、发布写 tracker，并读取进入 owner 析构后的成员。只应在 release 前丢弃未提交状态；正常显式 End/Close 仍须恢复。先验证正常的 discard-only metadata（不执行未提交记录），常规 End/Close 另测；不是已复现主线崩溃或当前闪烁。后续工作区的精确 owner 修正先清弃置 scope，notifier 析构不再回调 owner；保留正常 End/Close。宿主最小私有投影已重链；[首次缺注册回执](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/c03/c03-verification/receipt.json)保留，补齐仅两个测试入口后[隔离正向 2/2](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/c03-reachable/c03-reachable-verification/receipt.json)：空 scope 正常 QI/最终 Release 无 recorder；RTX 4070 上显式 End、正常 Close 各恢复一次并精确回读 256 B。仍没有实际 AMD 客户端、故障分支或 FFX 端到端证明，新宿主和 FFX ABI 需成组验收，未并入。
- 其余旧源码保留：C06 的 `scarlett_writable_buffer_publication.{h,cpp}` 和相邻 queue 提交流保留，见 C06-Lease；BarrierX 行为与 P04 诊断仍不混，现有测试注册与实现需要一致冻结；Descriptor/UMA/alias 规划、sparse P08 以及相关 test harness 尚未取得各自的完整同源验证。不得因已有单一用例、静态构建或为减少提交数吞入未验证 hunks。未启动新游戏、部署或推送。

### 2026-12-09 09:55（北京时间）：定向修正与小批清理

本提交聚合独立通过的定向范围，没有启动游戏、开启 FSR、改游戏 shader 或部署。上一轮室内闪烁与 Windows 141 仍独立开放。

| 项目 | 已通过的具体证据 | 保留范围 |
| --- | --- | --- |
| OBS-HudCap | [生产函数 CPU A/B](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/hud-stats/hud-cpu-oracle.log)：Med/P95 500/500 → 1400/1900 ms，图仍为 250 ms 上限；空值、非有限值、120 槽循环和大值通过，生产 DLL 重链。 | 未启动游戏确认 HUD 显示，不算帧时间改善。 |
| OBS-3DCount | [CPU Present 组合测试](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/direct-present/direct-present-oracle.log) 两组 8 组合各与原 caller 同为 5，旧值为 7/8；首 3D、全部 Present 计数、pending 总量、两帧/20 ms 间隙保持，生产 DLL 重链。 | 无 Present 的旧回退照旧，未测标题帧率。 |
| C05 取证前置 | [CPU slot/解析器及生产 DLL 清单](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/display-probe/display-receipt.json)：指定场景每帧仍限 12 槽，前 10 给 Close、后 2 给 Off external 输入/输出；按确认成功的 PresentX interval 连接采样与原生 P0/P2，而不是用 HUD、独立 ordinal 或提交号来拼接。9 个 Python 用例和 C++ slot oracle 通过。 | 没有新的同景 GPU 双相或 GI 证据，不关闭 C05、PROBE-Small 或 PROBE-RTV。同启用 GBuffer 和 PassProbe 要匹配时用同一目录，不同目录保留 GBuffer 目的地优先。 |
| H04c 普通 committed buffer 实际记账 | [RTX 正常分配及释放](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/h04c/h04c-verification/h04c-native-footprint.log)：真实 DEFAULT/UPLOAD/立即及延迟 UMA 的请求覆盖 4,096 B→65,536 B 与 65,537 B→131,072 B；最终原生引用释放归零，placed 的 4 KiB 只由父 64 KiB heap 记一次。单独纳入验证使用的 P08 注册，生产 DLL 重链；与 LARP `9b3d8db` `hostmem.rs:182–191` 记物理尺寸的做法对应。 | 不修改逻辑 Width/VA、预算阈值、父 heap 归属；实际 opt-in tight 未上机，若标志存在走实际分配信息，不把标准四例算 tight 验收。H04a、游戏显存峰值与画面另案。 |
| H04b 普通 one-shot UPLOAD 子批 | [RTX 分配/lease 正例](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/h04b/h04b-verification/oneshot-native-upload-footprint.log)：8,396,800 B 内容对应实际 allocation/账目 8,454,144 B，原生最后引用释放才归零；生产 DLL 重链。 | 不改 pooled 定义、预算或优先级。没提交 GPU 队列或制造压力；PageDir/arena 专用 transfer 与未实测的 BAR 保持单列。 |

### 2026-12-09 10:05（北京时间）：第二批定向验收

未运行新的游戏或 FSR；上次真实室内灯闪和 Windows watchdog 141 仍分别待定位。仅合并独立通过的改动，各回执按原输入冻结；不等于把累计 main 作为一个运行时重新实测。未验的原生画面和 AMD 客户端路径不随元数据/编译测试关闭。

| 组 | 已验范围 | 边界 |
| --- | --- | --- |
| 普通 Close RTV mip | [原生 DLL 重链和 CPU fixture](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/display-probe-l2/display-l2-receipt.json)，在 12 槽保留和同一成功 PresentX 规则上补 mip 选择。 | 本批无真正 GPU 双色回读，原生验证仍在 PROBE-RTV。 |
| SDR Studio RGBA8 单平面 | [CPU 格式矩阵、按原 C++ 字符串逐 token 提取的 FXC ps_5_0 及 DLL 重链](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/display-studio/studio-receipt.json)。只改宿主合成 shader，不改任何游戏 shader。 | 非 PQ、_SRGB、BGRA、10-bit、YUV、多平面或完整中间调校准；仍需实际像素。 |
| P16 TelemetryOff | [CPU 三模式与生产 DLL](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/p16-nosink/acceptance-receipt.json)：禁用静态输出时 18 个普通事件不进入文件采集；开启和动态切换保持既有计数、故障、Flush 和 trace，格式化旧 WIP 未带入。 | 不是退出路径修复，未做 Demo 性能比较。 |
| F1 Proc Mem 采样 | [CPU spy 与 DLL 重链](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/hud-procmem/procmem-v2-receipt.json)：只有实际绘制 compact HUD 内存行才进入采样，保留 250 ms 节流。 | 不是去掉功能、不是帧时间实测或 WMI/GPU 指标改变。 |
| H05 L1 optimal | [同源真实小缓冲和 DXGI 注入](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/h05-h06/h05-h06-verification/h05-native-l1-windows.log)：既有 80% 门槛留给普通场景，GPU-optimal 用原 unified target 且仍共享 reservation；懒落地四窗口正常 XMem 后检实际原生 heap。LARP `cardmem.rs:79,248–252` 只为普通 80% 对照，optimal 依据本项目显式策略。 | 没有提交额外 GPU work、压力或性能结论；eager 共享同一判词，未单独跑 eager 或真正驱逐。小缓冲物理准入另列。 |
| H06 DXGI 发布 | [预算生产对象两线程受控回执](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/h05-h06/h05-h06-verification/budget-cpu-dxgi-publication.log)：同来源单在途、复用 provider/context 的旧配置样本不发布；保留采样期间新 48 MiB，消费已在旧样本前预留量。 | 受控 CPU，不修改本机预算；并发语义按指定窗口，不宣称覆盖全部 CAS/驱动失败。 |

### 2026-12-09 10:18（北京时间）：资源策略与输出取证定向验收

本次只用列出的独立冻结输入与回执，没把累计 main 当作同一完整运行。未运行新游戏、未开启 FSR 或改游戏 Shader；室内闪烁与 Windows 141 还是两案。

| 范围 | 实际验收和保留边界 |
| --- | --- |
| H07 Keep/Trim 意图 | [CPU 和两个实际设备进程](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/h07/h07-receipt.json)：普通压力的目标 0 仍保留 recency/有界探测；具名主动 purge 清 dead VA 不清 live。另一正常进程显式配置 0 后，仍有预算时正常 detach 也不保留。三处原 OOM 改调用具名 purge，未人为制造 OOM，不当游戏性能 A/B。 |
| H09 真实父 heap 分类 | [CPU 外的真实设备父子引用](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/placement-size-and-fixtures-v2/placement-verification/h09-native-parent-heap.log)：ONLY_BUFFERS DEFAULT 归 Copies，普通纹理仍 Textures；两组均 65,536→放置子对象仍 65,536→父 wrapper 释放仍 65,536→最后原生引用 0。不另加 WDDM priority，不改混合堆。 |
| H05-F 普通 committed 预留 | [原生小缓冲与注入预算](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/placement-size-and-fixtures-v2/placement-verification/h05-native-physical-admission.log)：4 KiB buffer 按实际 64 KiB 预留；lazy 与 eager 在只剩 4 KiB 时按旧保护走 L0，足 64 KiB 正常走 L1，旧四种优先级/目标对照也通过。保留真实逻辑 Width、物理收费和已有保护，不测真实压力。 |
| Present 两项取证 | [CPU+Python 及重链](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/present-and-timing-diagnostics/timing-present-link-receipt.json)：P2 留录制时 presenter route/preview，旧无字段仍 unknown；摘要分开预备提交与 DXGI Present S_OK 受理。原生失败未被提前计为受理，受理也不等于 scanout 或实际屏幕切 HDR；未重新测游戏闪烁。 |
| FrameTiming 死分支 | [源函数 CPU 对照与生产重链](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/present-and-timing-diagnostics/timing-present-link-receipt.json)：删正常入口不可达到的零超时尾/零间隔回退，保持正常时钟调度条件。没有帧率比较。 |
| R53 旧 GPU 计时状态 | [CPU 原函数统计与重链](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/present-and-timing-diagnostics/timing-present-link-receipt.json)：旧恒零 active-per-frame、无消费 copy max 去除，实际 sum/分母、Frame Span Max、copy avg、频率和 HUD 数值逻辑保存。[真实 GPU timestamp replay](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/present-and-timing-diagnostics/timestamp-native-verification/receipt.json) 是同一正常闭合 list 两次读回，不代表实际游戏 HUD 显示。 |
| H04a 真实 pool free 子批 | [CPU 模型及真实置位原生 parent/lease 测试](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/placed-heap-accounting-r76-mirror/heap-and-mirror-verification/receipt.json)：从挂了 native tag 的同一 account 维护占用，独立 committed 不会侵占已确认可复用空间；释放 COM 与正常回收决策同行验收。总物理归属还未迁移。 |

### 2026-12-09 10:28（北京时间）：读回寿命、遥测与 RTV 原生像素

一次合并相关的三个定向模块，不包含游戏、实际窗口扫描、FSR SDK、部署、灯光与 141 归因。证据按各自冻结输入独立成立。

- **H04b 两个子项**：[原始用例与独立核对](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/fallback-staging-and-telemetry/fallback-and-logs-readback-reconciliation.json)。RTX 4070 上，PageDir 普通 64 KiB UPLOAD/READBACK：实际池内复用不重复收费，非池化资源和仍被持有的原生对象一直记账，最后真实释放归零；SmallReadback 的 4 KiB 请求走 1,048,576 B native slab，大请求走 4,259,840 B dedicated，清池但留原生引用仍保留两项，逐一释放后归零。保持[外层原始红回执](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/fallback-staging-and-telemetry/fallback-and-logs-verification/receipt.json)：其预期标记误拿另一 64 KiB bucket 比较；同一次真实用例自身 rc=0/结构化 PASS。按冻结源码、原日志及 DLL/EXE SHA 对证，不重跑，不把它作异常、真正内存压力、BAR 或游戏实证。
- **LOG-RB**：[真实旧输出与 CPU 格式边界](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/telemetry-ab-first-proof/first-proof-receipt.json)。既有 1023 字节处缺换行的证据保留；实际源 formatter 和完整/恰足/短缓冲/格式化错误支路经 CPU，典型最大合成输出 3023 B 含换行，宽旧 WIP 的单独模拟 3241 B；正常底层状态和相邻输出不变。真实调用者和 parser TU 已编译，生产 DLL 已重链；没运行较旧的 decommit/fault 组合，不宣称补回已有日志丢失的字段。
- **OBS-ExitFlush**：[四个正常退出子进程](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/telemetry-ab-first-proof/first-proof-receipt.json)核对缓存生命周期的真实 C++ 注册顺序，旧 late 在末尾 flush 前结束路径缓存，现静态模式把路径保证活过 flush/collector 析构，dynamic 仍即时取路径。生产 DLL 已重链；无无效读取、没有真的挂起系统，未验证游戏终止或证明是 Windows 141 原因。
- **普通 PROBE-RTV mip**：[RTX headless 原生回执](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/rtv-mip-native/rtv-mip-receipt.json)：正常 RTV mip0 1280×720 全红、mip1 640×360 全绿，两套原生 RGBA 与导出 BMP 全像素对，分别记录 subresource=0/1、正确大小；同一个正常 DIRECT fence 的末值退休。生产 `CloseColorSubresource/TryRecordClosePass` 参数和实际拷贝有真读回；未经过标题的 Close 包装或真实 PresentX，title token 全零。无数组、多平面、Studio 或室内光照的验收。新增独立 headless 测试入口；原 CPU slot test 不改。

### 2026-12-09 10:31（北京时间）：Alias 原生持有与多 Root 池独立验收

[冻结输入](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/native-lifetimes-and-cleanup/native-cleanup-input.json)与 [正常定向回执](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/native-lifetimes-and-cleanup/native-cleanup-verification/receipt.json)：干净 `fc9c788` 加四个精确补丁，实际重链 D3D12 `D518FC58…`。下列代码与验证输入逐文件一致，不把当前累计 main 当作统一重测。没有新游戏、FSR SDK、部署、吞吐 A/B 或内存压力重演。

- **H08-AliasCharge**：正常 UAV shadow 缓存命中、writer tracker 仍有效；移出 cache 但留另一原生 COM 引用，Bind/Card 和 AliasMgr 各保留 65,536 B，真最后释放后各归零。已修收费寿命，未改变既有字节估法；H11 所列小 buffer footprint 与 H12 跨预算 owner 仍单独保留。
- **H10-PoolSweep**：正常两个注册池下，清第二个池不再掩盖第一个池的退休项目；RTX 4070 上已证退休 1→1→0，持有时回收 0、最后放手后回收 131,072 B；active 的同类分支亦一致。未提交渲染工作，不声称游戏多设备命中或实测 FPS 改善。

### 2026-12-09 10:39（北京时间）：别名计费、窄矩形几何与独立容量诊断

[首轮冻结源码和回执](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/alias-owners-present-geometry-and-b3/alias-present-b3-verification/receipt.json)为干净 `6bc1fc7` 加精确补丁，生产 DLL `0FB3F176…`。本轮没有游戏、真正窗口扫描、合成像素 A/B、FSR SDK 或压力重演；C05 闪烁和 C01/Windows 141 仍待独立定位。

- **H11**：真实 4,096 B 逻辑缓冲（native Width 仍 4,096）与其普通 shadow 分别按实物 65,536 B 计费；Bind 和 AliasMgr 在两项持有、移出、一项最后释放的组合值 65536→131072→65536→0。未改变 title VA/上传范围、不外推其它 buffer 分支。
- **H12**：让当初收到 charge 的 budget 跟随 twin 身份，延迟 staging 使用同一个账户而不再读当前 primary。RTX 两个合法 1×1 twin 的 A/B 各 65,536 B，换 primary 后保持 A 的最后 native 引用，放手才 A 归零/B 不变，最后 B 也归零。回归不提交命令、不验证真实 wrapper 当初选中了正确 ownership，也未实际触发延迟 staging；L5 的 source retirement 未收口。
- **P12**：[8 个严格 CPU 几何用例及重链](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/alias-owners-present-geometry-and-b3/p12-cpu-receipt.json)：普通量化、横/竖塌缩轴、末列、没有像素中心的有效矩形、未指定/普通无效控制保留语义；没有真实 raster/像素，也不声称修改了 Studio、色彩空间或 HDR。
- **置位容量诊断（不关 H04a）**：[原生 placed-tex-pool 正例与真实格式化](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/a6-and-placed-capacity/a6-capacity-verification/receipt.json)保持旧 `placedTexHeapMB` 为全进程活跃注册量，增列 `budgetPlacedTexHeapMB` 为该预算 native 持有。摘出注册后旧值 0、原生仍 64 MiB，最后引用才归 0；两个池单次共享锁快照实际 16/64 MiB，trim 后同为 0，旧分项输出保留。独立误算/归属仍见 H04a；不把新观测当容量、驱逐、回收策略或帧时变化。

### 2026-12-09 10:53（北京时间）：各模块静态提交，暂停新增验收

- **暂停原件**：[明细回执及原构建尾](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/pagedir-and-uma-cleanup/interrupted-source-only-receipt.json)停在 69/77；此后没有生产重链回执，也没执行 H13 原生、H14 CPU、R71 预算 CPU。旧贴片包装 v1 的[拒绝及标准 v2 回执](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/pagedir-and-uma-cleanup/source-repack-receipt.json)只属 source preflight，不是运行失败。保留原 logs，无重跑。
- **Presentation 取证** `ee02ac9`：[暂停前已有正常 CPU 与生产重链](../../../vicebox/runner/build/dot_repair_accept_20261209_0137/trace-and-reclamation-cleanup/trace-reclamation-link-receipt.json)。opt-in 旧首段/前缀/first5/64/600 保持；记录已准备用的 P1 声明色域、解码模式、滤镜请求和线性采样路径，只在明确选项 2–7 的实际准备放大时标降级。fixture 未出真实像素、未改变 HDR/Studio/FSR，本次不重跑。
- **H13/H14** `566f270`：静态源码记录。目录已用现有 native tag 跟原预算，选择器只清相同 control-block 的当前弱 owner。目标小资源 COM 与 A/B CPU 场景均未执行，不把源码当实机。
- **H15** `b68c3ad`：固定 inline 候选 occupancy 键，同时保旧 overflow、强引用、锁内真实分配。只做演绎与原样源码验收，无新的 CPU 排序用例结果、无真正 allocator/游戏回归。

最新游戏仍是 475f143/24A3C47A… 的独立室内/Windows 141 回执；本组未运行新游戏、部署或推送，不归因灯光或驱动。

### 2026-12-09 11:02（北京时间）：续做静态核查，驱动与实机未恢复

- **PSO owner** `bbea032`：只收口同一 weak pair 的 compare-and-clear；新设备、空或过期 owner 不被旧设备误清。原来的 cmdlist telemetry、Present idle 修剪与 worker 生命周期保留，标为待运行验证。
- **呈现证据待案**：普通两层 HDR 可以在 host 把 B 提为实际 P0，原始确认 token 顺序不变；不使用不存在的 P0 标记为旧样本补证，当前无对应 HDR 游戏复现。P10/scRGB 与 P14/参考白、室内闪烁及 Windows 141 均未在本批修复或重跑。

### 2026-12-09 11:32（北京时间）：恢复定向正向验收，未启动游戏

- [隔离生产 DLL 重链与导入/导出回执](../../../vicebox/runner/build/dot_sol_nominal_gates_20261209_1127/full-link-receipt.json)：提交 `2631977` 只叠 `437b889` 的 exact Graphics TU，DLL `FD9B5EE2…`；不含原 40 条工作区改动或 P0 v2。FSR Off，未部署、未开游戏、未跑 Demo。本批只选 4 个普通 case，各 1/1，无跳过或阻塞。
- **H13-PageDirChargeOwner 已在对应范围验收。** [原生 case](../../../vicebox/runner/build/dot_sol_nominal_gates_20261209_1127/gate-logs/h13-native-owner.log) 在 RTX 4070 Laptop 创建两个普通 64 KiB DEFAULT 资源，不提交命令。A 停止而另一份 COM 仍保持时 A 与 B 都有账；最后释放 A 后，A 的 Bind/Card 和 PageDir 都归零，B 仍是 65536/65536；释放 B 才归零。关闭原生 backing 归属这一项，不作为完整游戏页表、异常设备或实际游戏显存结论。
- **H14-PageDirDiagPrimary 已在对应范围验收。** [CPU case](../../../vicebox/runner/build/dot_sol_nominal_gates_20261209_1127/gate-logs/h14-primary-owner.log) 显示旧 A 停止保 B，B 停止才清当前诊断主目录。不代表 GPU 目录或多设备渲染均验证。
- **R37** `437b889`：只复用 post-success 两处不可变 plan 的 Graphics UAV 分类；`incompleteTableAccess` 在原判断处仍读取，实际 Barrier、发布、GPU 写跟踪和 flags 保持。[同输入语义对照](../../../vicebox/runner/build/dot_sol_nominal_gates_20261209_1127/r37parity-build.log) 6 种合法 metadata × 3 个 binding completeness 状态共 18/18 等价，[PCSH 定向 CPU](../../../vicebox/runner/build/dot_sol_nominal_gates_20261209_1127/r37-graphics-resource-access.log) 1/1；另有生产重链。未执行原生 Draw/ExecuteIndirect workload，不能推导 FPS 或闭原生 R37。
- **P0 v2** 不在这次生产档案。第一版离线用例报告 9 通过、1 项测试代码 `NameError`，修正后需按新精确源码另跑；不覆盖现有原生 HDR capture、C05、P11b。

### 2026-12-09 11:35（北京时间）：P0 元数据与 R40 正常置位回归

- **P0 取证** `0a88d56`。[首版离线测试错误原件](../../../vicebox/runner/build/dot_sol_p0_schema2_20261209_1132/first-failed-offline.log)仍保留；修正的是测试中处理旧预览文件的引用，不是变更渲染。第二版 [10/10 离线](../../../vicebox/runner/build/dot_sol_p0_schema2_20261209_1132/passed-offline.log) 及 [实际生产 DLL、导入、导出重链](../../../vicebox/runner/build/dot_sol_p0_schema2_20261209_1132/p0-link-receipt.json)通过，独立 `2631977` + 四文件 r2，DLL `9609978B…`；没有执行 native HDR capture、游戏或部署。真实新样本仍待。
- **R40 邻接正常验证** [真实 RTX placed pool 1/1](../../../vicebox/runner/build/dot_sol_nominal_gates_20261209_1127/r40-placed-tex-pool.log)：4 KiB 与 64 KiB 路线分属 16/64 MiB 父堆；trim 后 active 都归零，owner 持最后一份 native COM 时仍记 64 MiB，释放后归零。测试使用进程内的预算样本，不是实际系统压力或游戏性能。它用 `2631977` + 单 R37 overlay 的档案，不是上面的 P0 DLL。

### 2026-12-09 11:51（北京时间）：当前 Voxel Demo 画面通过、退出门禁失败

- [窄重链](../../../vicebox/runner/build/dot_sol_voxel_exit_20261209_1151/demo-link-receipt.json)按 `fb7db48` 验证 533 份隔离源输入，实际加载的 `d3d12_xs.dll` SHA-256 为 `3520CA4DE450B89DA1A063A8056CE2618EEAFAC89AB825F9AB91240B4189D082`，冷/热均有[同 PID 模块记录](../../../vicebox/runner/build/dot_sol_voxel_exit_20261209_1151/live-module-observation.json)。一次确定性 `uma-heavy-stress` 冷/热序列，Performance、XSS、960×540、60 帧 × 4 dispatches、54 个稳态样本；沿用旧 pack、Demo 资源与其他伴随 DLL，不另跑原生 PC/游戏，不 Present。FSR 实际 Off，SDK/回退 dispatch 都为 0。
- 两侧均完成 19,260 次 draw、1,920 次间接命令、60 次跨队列交接及十项零错误检查，冷/热末帧 518,400/518,400 像素一致，hash `042ea4ab44bdfff2`。同 PID 遥测快照各显示 3,852 次成功 translated direct，证明覆盖 R37 的正常 direct 收尾；原生 Graphics indirect chunk 为 0，不以标题层间接计数证明该分支或 P0/HDR 已验收。
- **整轮失败，不作为性能或显存改善依据。** 两个阶段均在 `TITLE_END` 后以 `0xC0000005` 退出，无超时，Runner 返回 1。[匹配事件](../../../vicebox/runner/build/dot_sol_voxel_exit_20261209_1151/windows-event-receipt.json)确认同一私有 DLL；[符号回执](../../../vicebox/runner/build/dot_sol_voxel_exit_20261209_1151/fault-symbol-receipt.json)用精确 MAP 与 PE 的链接函数范围把异常位置对应到 `srv_backing_uma_texture_pools.cpp:919` 的 `SnapshotActiveHeapCapacity`，不推断调用方、失效对象、首个变更或此前游戏 0x141 的原因。未读取转储，未追加运行。
- [保留的失败运行原始样本](../../../vicebox/runner/build/dot_sol_voxel_exit_20261209_1151/failed-baseline-receipt.json)：冷/热 P50、P95 为 9.896/13.460 与 9.898/14.440 ms，仅是异常前已完成的帧。进程 private/working set 样本最大值为 511/567、423/333 MiB（250 ms，10/6 样本）；DXGI local/non-local 为 85.2/109.6、82.2/105.6 MiB（各一次快照）。均不是真实内存峰值，也不与旧构建做因果比较。[证据归档校验](../../../vicebox/runner/build/dot_sol_voxel_exit_20261209_1151/sha256.json)。

### 2026-12-09 12:01（北京时间）：退出候选未通过，保留私有

- 两份[第一次留下的宿主文本栈](../../../vicebox/runner/build/dot_sol_voxel_exit_20261209_1151/fault-stack-receipt.json)补齐当时的调用方：CRT detach 的最后 flush 经 UMA material 读入 placed texture pool。静态生命周期可以解释这一现象，但未直接观察到对象析构先后；未读取转储，也未额外复现第一份构建。
- 隔离候选只把 queue/VRAM 与 UMA material 两段以文本形式保留，final 不再调用这两个 live formatter。[普通 CPU 与旧 Runner parser](../../../vicebox/runner/build/dot_sol_voxel_exit_fix_20261209_1158/exit-cpu-receipt.json)验证正常字段不改、最终无样本不伪造、重放不再调用 provider；[生产链接与导入导出](../../../vicebox/runner/build/dot_sol_voxel_exit_fix_20261209_1158/exit-link-receipt.json)成功。实际复验加载的候选 DLL 为 `D38BB1DF09FF0D47FD5A8086868D77DDFA499811ABF2CBB1B7E9B61C17029D51`，不含主工作区未提交改动。
- [唯一一轮同配置正常 Voxel 复验](../../../vicebox/runner/build/dot_sol_voxel_exit_fix_20261209_1158/failed-candidate-demo-receipt.json)两侧仍各完成 60 帧、54 个稳态样本、十项错误为零，末帧 hash 仍为 `042ea4ab44bdfff2`。两侧诊断日志都先成功写出 `reason=exit` 和两条 `mode=last_live`，但随后仍在退出阶段失败。匹配 PID 的 Application Error 1000 与现有文本栈把新异常定位到相同 `FlushSync` 退出链的环境标志函数 `Enabled`，并非旧 pool 读取；调用点对应主遥测写出后读取 Shader Audit 开关的缓存，并不表示 Shader Audit 当时已开启。未提交候选、未再次运行、不作为性能基线；下一步只做完整 final 依赖清单和自有快照设计。未启动游戏，FSR Off。

### 2026-12-09 12:11（北京时间）：正常 Windows 进程退出回归通过

- V2 只在 Windows 报告真正的进程终止时设置无锁标志，使 CRT 的退出回调和实例析构都不能采集活数据、查环境、写文件或等待 worker；保留最近一次成功发布的周期遥测原文，不伪造最终时点。[MSVC 启动代码顺序](https://learn.microsoft.com/en-us/cpp/build/run-time-library-behavior?view=msvc-170#default-dll-entry-point-_dllmaincrtstartup)与[Win32 通知参数](https://learn.microsoft.com/en-us/windows/win32/dlls/dllmain#parameters)分别确认 DLL 入口先于 CRT 卸载、进程结束与 `FreeLibrary` 可区分。普通运行、显式刷新、静态链入测试和动态卸载沿用此前路径；不声称动态卸载已验收或修复。
- [正常 CPU、Runner 解析](../../../vicebox/runner/build/dot_sol_voxel_exit_v2_20261209_1208/v2-cpu-receipt.json)及 [96 步生产 DLL／导入／导出构建](../../../vicebox/runner/build/dot_sol_voxel_exit_v2_20261209_1208/v2-link-receipt.json)通过。CPU 仅验证独立对象的构造、普通一次析构及终止标记后不调用、不析构；真实 OS 退出由下一条另验。候选基于 `e560b3e` 仅叠三文件，未将工作区的 queryPred 诊断差异带入测试产物。
- [同配置正常 Voxel 一轮](../../../vicebox/runner/build/dot_sol_voxel_exit_v2_20261209_1208/normal-termination-receipt.json)的冷、热两个进程实际加载同一 `FF625B56…` DLL，均退出 0。各 60 帧、54 个稳态样本、十项错误全零，末帧 BMP 与两次失败尝试逐字节相同；同 PID 保留最后 `reason=periodic`，没有 final 伪快照、同 PID Windows Application Error 或新的 UEF 文本。仅关闭 DEMO-ExitPoolSnapshot 的正常 Windows 进程退出范围。未启动游戏，FSR Off；不据此比较 FPS／内存，不涵盖游戏 0x141、HDR Present 或显式卸载。

### 2026-12-09 12:41（北京时间）：独立清理批次与真实 GPU 验收

- **Voxel Demo**：[冷/热回执](../../../vicebox/runner/build/dot_boxpcxs_cleanup_20261209_124159/v2-demo-exit-receipt.json)。RTX 4070 Laptop，Performance/XSS，960×540，FSR Off。冷/热各 60 帧、每帧 4 dispatches；Compute/Gfx PSO 预热均成功。两个进程确实加载 DLL `BEF8FBEA…`，正常退出。每段 19,260 draw、1,920 indirect、60 次跨队列交接，十类检查全零；冷/热与上一版末帧逐像素一致（518,400/518,400，帧 hash `042ea4ab44bdfff2`）。P50/P95 分别为 9.865/12.989 ms、9.943/13.551 ms。仅一组样本，不作性能提升或 GTA6 实机结论。
- **清理**：R15/R16 的真实镜像/可见槽检查迁入测试专用接口，R35 移除丢失状态的 WriteWatch 布尔包装。R32 的未设置、0、1 启动测试与[启用后的真实 GPU timestamp/retirement 采样](../../../vicebox/runner/build/dot_boxpcxs_cleanup_20261209_124159/profiler-enabled.log)均通过。R34 的现役 ScopedStamp、跨 leaf、并发、无分配回退测试通过；真实分配失败注入未做。R64 删除旧同步/one-shot 重叠 mip 入口，并将真正提交限定为 `S_OK`；`S_FALSE` 走原完整上传。正常 GPU mip 升级及 NeutralGray 测试通过；未注入 `S_FALSE`，未实证 shrink/array/volume 或 Execute 后 Signal 失败。
- **只读邻页**：旧生产基线和清理候选[同样复现](../../../vicebox/runner/build/dot_boxpcxs_cleanup_20261209_124159/protected-neighbor-baseline.log)差分读回报告成功、fence 到点，却没有更新可写前缀。最外层对整段做只读预检，早于对实际 GPU 字节差分的检查。单独修复 `be6b1d8` 仅改变确切差分写回的只读邻页预检；[GPU 定向回归](../../../vicebox/runner/build/dot_boxpcxs_cleanup_20261209_124159/protected-neighbor-final.log)既验证前缀成功写回及只读邻页不变，又验证 GPU 确实写到只读邻页时整次拒绝且不发布 fence。旧的 XMem ABA 测试缺少真实 before/after 数据，用原工作区的五行夹具补齐后 Page Directory 24/24；不改其断言。
- **最终门禁**：[严格 CPU/GPU/XMem/GDK SDK](../../../vicebox/runner/build/dot_boxpcxs_cleanup_20261209_124159/strict-final.log) 278/278（14 个套件，0 跳过）；DLL `0CFA81262400D186D61ADD681A1A58E9AAF0727A2777D41EC8F993661C059CC9`。上述 Voxel 实测用的是只读邻页修复前的清理候选；最终 DLL 只跑严格门禁和定向 GPU 回归，未重复执行 Voxel 或启动 GTA6。未覆盖原工作区并行的 C06 改动；无部署、无推送。

### 2026-12-09（北京时间）：审计简单项并行修复一批

- R5：RGB9E5 不受支持时优先 FP16 替代，R11G11B10 次之，两者均不满足时保留 FP16 末位回退。MSAAQ：资源描述与 PSO 采样质量在采样数未被钳制时保留请求等级，钳制时归零，两端一致。
- P10：scRGB 解码/编码与单平面直通改用保留符号的清洗（仅处理 NaN 与无穷值），非负定义域路径不变。P11b：SDR 回退仅在 `SetColorSpace1` 成功时更新已应用状态与请求缓存，失败保留原状态供重试。
- C06-Lease：提交快路改读录制自身捕获的租约（新增只读谓词），不再以当前 backing 猜测。H04c：`PlacedPoolHeap::Free` 仅在空洞实际记入可重用区间后才扣减已用字节与流式账。
- BundleOM：`ExecuteBundle` 恢复跟踪纹理时保留当前绑定的输出附件。PROBE-CloseFrameSelect：旧附件分支增加帧一致条件。L7：谓词开启时仍录制孪生拷贝但不写入清洁日志，清谓词后首笔绘制必重录。
- PSO-StaticOrder：持久键后缀由固定 `_ss` 改为 `_ss` 加 16 位顺序摘要（按根顺序对采样器词与 primed 位置计算），旧键形式继续识别并成为安全未命中。R9：非索引 QUADLIST 改走合成索引（保留重复顶点身份），删除顶点缓冲展开路径。
- OBS-Vram：预算快照增加本设备 `gpuUploadHeapSupported` 字段，遥测改读快照。OBS-GpuTimestamp：时长改在记录时按产生队列频率换算为纳秒累加，零频样本忽略；活动池改查本设备队列频率。
- HWRT：`DestroyDeviceFastState` 在原生设备释放块中增加 HWRT 释放调用。间接日志解析：v2 的 64/65 不再猜测，新增 `--v2-schema`（默认 unknown 计入歧义计数）并扩展自检。
- 验证：`d3d12_xs` DLL 以 8 任务构建通过；定向用例通过：`static_sampler_and_key_determinism`（含新增摘要断言）、`fingerprint_and_key_parity`、`placed_heap_candidate_order_cpu`（H15 补运行证据）、`gpu_hdr_alias`、`scarlett_debug_layer`、`alias-twin-last-owner-unlink`、`packed_hdr` 全部、`page_directory_refresh` 24/24、`physical_layout_submission`、placement_policy 14/15；Python 解析器自检通过。完整 quick 门禁被两处与本批无关的既有问题阻塞：其他代理测试头文件引用的信号失败注入标识未声明，以及 `alias_pool_same_va_aba_gpu` 在基线代码上同样为 6 项检查失败（已临时保存本批修改在基线复测确认）。BundleOM 输出继承像素、R9 四边形像素与双 wrapper 共设备 HWRT 释放尚无独立 GPU 对照，不据此宣称画面验收。
- 暂缓（范围过大）：Q5 统一有序发布、Q7 视图侧区间退休、Occlusion 分段、C04 残余状态机、C06-TexState、L6、R4、HWRT Compaction、OBS-BarrierTrace、P14 系统白参考接入，以及冗余审计的 R06 与 S/D 测试重组。C03-PredLatch 因锁存语义未证且跳过镜像会使回读过期，暂缓。

### 2026-12-09 14:15（北京时间）：第二批复查发现与未闭环项

审计起点 `9f2a8b2`；本节对照复查时的干净 `main` `02aebfc`（含上节并行修复）。核对的是下列源码与上节留下的回执，未为本次复查另行构建、运行或复现。**编译错误由源码直接判断或由已有构建报告支持；其余静态风险不等于已触发的运行缺陷。** 清理计划局部 C01 指上传提交后的 Signal，不同于本文实机 C01 `DEVICE_HUNG`，不据此归因设备挂起或室内闪烁。

| 事项 | 快照中的问题、当前状态与验收边界 |
| --- | --- |
| BUILD / C01、R02：CopyArm | **提交版阻塞编译，已修并验证。** `tests/submission/uma_copy_completion_oracle.h:123` 用 `using CopyArm = ...ArmCopyQueueSignalFailureForTest` 把函数当作类型别名；函数本身在 `uma_texture_ahead.h` 有声明。已改为正常 using 声明引入并绑定引用，常量别名与后续调用不变。Binding/UMA 重建通过，`uma-copy-partial-completion` 在 RTX 4070 上 PASS（含 Signal 失败注入、全环 E_PENDING 与 Shutdown 补发阶段）。 |
| BUILD / R66：XMem 用例 | **提交版编译阻塞，已修，XMem oracle 待显式运行。** `tests/integration/projected_and_alias_coherency.cpp` 的函数内局部类 `XmemBacking` 含 `static constexpr wordsPerPage`（局部类不得有静态成员，且其初始值引用外层局部变量）；已移除该成员，析构中改用等值字面量表达式 `65536ull / sizeof(UINT32)`。Binding/UMA 已重建并链接通过；`r66-*` 跨 PFN 用例为 defaultRun=false，默认全套不执行，仍须显式逐名运行。 |
| R38：同 VA reservation 回归 | **编译错误与夹具错误均已修，回归通过。** `9f2a8b2` 把 `D3D12_RESOURCE_FLAG_NONE` 赋给 Barrier Flags；`02aebfc` 已换成正确的 `D3D12_RESOURCE_BARRIER_FLAG_NONE`。`alias_pool_same_va_aba_gpu` 的六项断言失败源于夹具：UPLOAD/READBACK staging 误用了带 `ALLOW_UNORDERED_ACCESS` 的 placed 描述，`CreateCommittedResource` 返回 `0x80070057`；已复制 staging 描述并清除该标志（placed 路径不变）。复跑该用例 PASS，placement_policy 全套 15/15。仍缺真实 XMem 同 VA reservation 销毁重建和旧队列 lease 对照。 |
| OBS-GpuTimestampClockOwner：时长换算 | **已实测确认缺陷并修复。** `3612d41` 按产生队列的频率转纳秒，方向正确；`core/queue_state/scarlett_timestamp_readback.cpp::TicksToNs` 初版把 `_umul128` 的返回值（低半部）与出参（高半部）命名颠倒，饱和守卫实际比较低半部而恒真，全部非零样本返回 `UINT64_MAX`（独立最小程序实测确认，并非仅静态判断）。已正确命名两半部，并按本机 SDK 头确认 `_udiv128` 次序为 (high dividend, low dividend, divisor, remainder) 后修正调用；7 组算术对照（含 1 MHz/2 MHz 同为 1 ms、100 MHz 样本、零频、UINT64_MAX 饱和）全部正确，DLL 与 `physical_layout_submission` 复跑 PASS。勿将本项解释为已实测的退出或 GPU hang 原因。 |
| C01（清理计划）/ C04-NeutralGraySignal：在途保活与跨队列回退 | **正常失败分支已保活，后续状态仍未闭。** `83b9fb9` 使已 Execute、Signal 失败的槽不被环重复使用；`514e88a` 注入的是提交 Signal，明确不覆盖 Shutdown/Reset 补发。Copy/Detile 补发若再次失败仍可能只等旧值并释放；`srv_backing_upload.cpp::ResetLocked` 忽略补发结果，限时等待不确认完成即清理，首次 Signal 失败时 `WaitForNeutralGrayIdle` 还可能提前返回。`TryUpgradeClampedTexture` 只认 `S_OK`，但 post-Execute 的失败值和未排队失败同进全量上传回退；未证明另一队列不会与仍在途的 overlap 写同一新纹理。按「未提交／已提交且有信号／已提交未证实完成／设备已移除」处理，先在可控状态机核对补发失败、超时和回退的保活/交接，再做合法像素回归，不人为制造驱动挂起。 |
| R30：真实 fence 迁移的测试寿命 | **生产冗余已删，回归有两处静态问题。** `8545c32` 移除测试独占的显式 fence 层，保留按提交退休的 keepAlive。新 `resource_pool_core` 用例第一队列有 gate，第二队列没有，第二笔可能早已退休，导致中间 `!IsIdle()` 结果依赖调度；它还在等待前 Reset 两组 `leaseAlloc`/`leaseList`，而该段只把 lease 本身放进 keepAlive。应让两笔有独立可控的完成点，并把合法录制所需 allocator/list 持到各自完成，验证每次释放和最终安全复用；不能据当前断言否定生产移除。 |
| C06 / R36：QWORD 写入门控范围 | **旧全扫描 helper 已删除，生产与 oracle 各有剩余。** `FastQueryWritableCompletionQword` TLS 命中仅确认 `regionEnd >= regionBase`，未先拒绝 `resolvedAddress >= regionEnd`，后续无符号减法可能下溢；XMem `MEM_COMMIT` 快路也不代表实际写权限。实际写入异常处理是最后一道防线，不是门控等价。`de94cd2` 的 D–F 虽使用真实队列，但注入 `OraclePublishDeferredQwordFastGate` 而非生产回调，且调用线程预热 TLS 未证明完成线程命中同缓存。补须经生产回调的正反用例，区分同 TLS 命中、冷查询、XMem/外部保护变化、实际 guard 和拒绝原因。 |
| C03-BundleOM：继承的输出附件 | **生产已尝试修复，专项待验。** `046c4b7` 进入 Bundle 前按当前 RTV/DSV 子资源构造 keep 范围，不再无条件还原全部已绑定输出。DSV 两面以 `DEPTH_WRITE` 登记且只有成功构造范围的附件被保留，仍要显式核对真正的只读/混合 depth-stencil 平面和非零 mip/slice；按同输入直接 Draw vs Bundle 的颜色/深度像素验收。已有门禁不证明像素覆盖。 |
| C03-MSAAQ：Quality 特殊值与匹配 | **普通等级与特殊模式均已保留。** `c35d13d` 的原生资源与 PSO 路径在 Count 不变时查询并保留普通质量索引；现已对照 SDK 头确认 `D3D12_STANDARD_MULTISAMPLE_PATTERN`（0xFFFFFFFF）与 `D3D12_CENTER_MULTISAMPLE_PATTERN`（0xFFFFFFFE）为任意等级数下的合法 Quality 值，两端均在特殊值时原样保留。仍缺匹配 color/depth 的斜边绘制加 Resolve 像素对照；禁止提交已知不匹配组合不变。 |
| R5：RGB9E5 回退格式一致性 | **资源与 PSO 已统一为 FP16 优先。** `c35d13d` 将 `SanitizeScarlettResourceDesc` 的 R9G9B9E5 RT/UAV backing 改为 FP16 优先；`core/device/device_pso_creation.cpp::ResolveRgb9E5PsoFormat` 现同步改为 FP16（RT 支持时）优先、R11 次之、FP16 末位回退，两端不再分流。UAV 单侧能力差异仍为既有独立边界；`packed_hdr` 复跑 PASS 仍不覆盖负值/alpha 或游戏画面。 |
| H04c-PlaceFreeMetadata：洞与实际物理账 | **过早计 free 已修，失败后的回收策略仍待验证。** `25434b2` 让 `PlacedPoolHeap::Free` 仅在空洞成功进入复用区间后扣 used/streamed；失败时仍计占用是保守行为。仍要区分真实 live 字节与已无租约但未登记的不可复用字节，验证元数据分配失败后是否可恢复空洞并回收最后的空父堆；正常置位与 trim 不是这条失败路径的证据。 |
| H04b：完整套件的顺序失败 | **根因已定位并修复，完整套件 102/102。** 成对复现确认污染源为 `r09-alias-prefilter-and-bounded-cap`：其有界回读在进程级 `SmallReadbackStagingPool` 留下 slab 且游标不为零，设备销毁后新设备若复用同一裸指针地址，h04b 的首次 staging 即得到非零偏移而在 `gpu_ownership_and_readback.cpp:341` 失败（全套约 1.37 ms；单独运行 PASS）。已在 r09 的 `cleanupState`（ExitGuard 覆盖全部返回路径）中按生产拆解契约调用 `ReleaseCmdListStagingPoolsForDevice(device)`；成对运行与完整默认套件均 PASS（`pooled=1048576, standalone=4259840`）。不改生产非零 offset 语义；池以裸设备指针为键的地址复用隐患仍属既有独立边界。 |
| R64：mip overlap 回归边界 | **收口与正向用例有进展，完整覆盖尚未成立。** `3d62207` 加 shrink、array、volume 和 resolver 层强制 no-queue `S_FALSE`。3D 用例沿用 `tests/fixtures/buffer_readback_fixture.h` 的 U32 helper，只遍历 `numRows` 和 X、不遍历 `Footprint.Depth`，所以不能证明非零 Z 的结果；应给各深度层不同标记并完整回读。仍需 array+shrink、src==dst 边界，以及上面的 C01 已提交但无完成点与 `S_FALSE` 未排队两条独立证据。 |
| R66 / R67：定向门禁 | **已注册但不随默认或 `all` 选择。** `r66-projected-uma-mixed-ownership`、`r66-projected-uma-unaligned-extremes`、`r66-projected-uma-cross-xmem-ownership`、`r67-probe-cpu-range-write-combined` 均为 `defaultRun=false`、`excludeFromAllGroup=true`；在修复编译阻塞后，必须显式逐名运行或调整有证据的门禁配置。保留 R66 非页齐 title 基址/基线淘汰，以及 R67 XMemCompat 分类/VirtualQuery 失败的边界，不以旧常规 WB/WC 或一次 strict 代替。 |
| 关联清理 R49 / R56 / R37 | **仅余静态收口候选，不计 GPU 缺陷。** `texPlaceholderShards_` 仍有定义、TLS 选槽及按调用增长的原子写，旧 SnapshotStats 读者已去；不要误删现役 `placeholderShards_`。`RootSignatureCatalog::ParamInfo::registerSpace` 仍为声明与两处写入，无实际读取；`DescriptorRangeInfo::registerSpace` 是另一条有真实消费者的契约。`InvalidateIndirectBatchAfterGraphics` 三参重载只转发、所有现役调用都传既有 `GraphicsUavAccess`；不是删除真实 post-success 分类或缩减 UAV 处理。 |

处理顺序：构建阻塞（CopyArm、XMem 用例）与 R38、H04b 已按上表修复并复跑；GPU 时长换算与 RGB9E5 格式一致性已实测核对并修复。下一步关闭 C01/C04 保活与 R36 实际发布边界，并显式运行 `r66-*`/`r67-*` 定向用例。验收归属实际源码及产物指纹，已修子项和未验证扩展不混算。

## 2. 正确性任务（先于激进性能改动）

| ID / 优先级 | 修改范围与参考 | 实施和验收 |
|---|---|---|
| C01 / P0 Device Hung | `core/queue_state/queue_exec_present.cpp`、DRED、`scarlett_sync_diagnostics.h`；参考 LARP `host.rs`、`barriers.rs`、`tdr.rs` | 保留稳定基线与新 DLL 的版本/pack/driver/环境指纹；开启 DRED、提交历史和必要同步事件，捕获 Direct/Compute/Copy 的 last submitted/completed fence、native list/PSO/资源/Barrier 位置。用相同场景分步 A/B（先隔离 Step 2c 改动，避免混合变量）；获得可复现故障和具体生产者/消费者。修复后至少跑过前两次崩溃点并完成固定 260–300 s 场景，零 Device Hung/Removed、零强制超时退出异常。 |
| C02 / P0 Alias / PFN / backing | `scarlett_alias_pool_heap.h`、`scarlett_resource_proxy.h`、`core/d3d12_xs_device_resources.cpp`、`cmdlist_side_state.cpp`、WritableBufferFamily；LARP `poolheap.rs` / `regions.rs` / `shadow.rs` | 复用现有资源身份、PFN mapping lease、拓扑 generation 与 GPU 写入 tracker，明确 reservation、Xbox PFN、Host heap+offset、binding token、owner epoch 是不同概念。仅在同字节映射或已证明 discard/clear/别名切换契约时跳过复制；VA 不相交、同 heap 或同 reservation 单独不足以证明生命周期互斥。Step 2c 正在尝试将 GPU alias buffers 转入 1:1 PFN tiled family，必须验证该路线而非再新增平行 backing。验收：同 PFN 双 VA、同 VA 部分重叠、跨 pool、独立 fallback、映射重建、旧 command list 在飞行中、真实 GPU 双向写读、canary 和资源退役；零 untracked-writer，且不以删除必要 copy 达成指标。对应 R05/M01/M06。 |
| C03 / P0 Barrier 与外部 Pass | `core/cmdlist/cmdlist_barriers_queries.cpp`、`core/cmdlist/cmdlist_side_state.cpp`；LARP `barriers.rs::side`，提交 `365b248`；Foxhound `62c5d6c` | 审计 Xbox Enhanced Barrier、split、discard、UAV、Depth Twin 和 native 状态。规范化非法 sync/access 组合，SYNC_ALL 单独，SYNC_NONE 与 NO_ACCESS 配对时保留，split 语义另处理；统一内部 Pass 前后 layout/access/ownership 追踪，按真实宿主状态发射 Legacy/Enhanced Barrier，保留 ABI 与硬件 fallback。新增 Debug Layer + GPU readback 回归（RT/DS/UAV、alias、copy、split、external state clobber）；禁用无证据的全局 barrier 删除。 |
| C04 / P0 Sparse 与跨队列 | `scarlett_sparse_buffer_pool.h`、`srv_backing_decode.cpp`、`uma_auxiliary_queue_wait.h`、`queue_async_sync.cpp`；LARP `host.rs::tiles_send`（`0cf2a35`）、`queue.rs`（`6e1c82a`） | 核对待 Copy、正在飞行 Graphics/Compute、Map/Unmap 和 PFN 重用之间的 fence；当前 copy queue 批处理先 unmap 再 map 再 copy，需要证明待 copy 源/目标仍有效。使用精确 resource/range lease，按队列完成值退休；已有 HeldQueueOp 的 ComPtr fence 保活须保留，不重复添加。回归：copy producer 跨 queue、未提交 copy、即刻重映射、allocator/list Reset、queue held signal/wait。 |
| C05 / P0 黑屏、景深与合成（FSR Off） | `scarlett_present.cpp`、texture/view reconciliation、现有 pass probe；LARP `dof.rs`、`passrec.rs`、`planes.rs`、`hdr.rs` | 固定暂停前镜头，逐 pass 采样原始 depth/stencil 与 twin、HDR/曝光、autofocus 和景深 composite、tone mapping、P0/P1/P2；记录格式、subresource、写入归属与状态。验证外部 pass 状态恢复与 reversed/infinite depth，不关闭景深掩盖失效，不以替代 ambient floor 修图；游戏全程 FSR Off，不做 SDK/Bypass A/B。 |
| C06 / P1 Readback / Descriptor 发布 | `queue_async_sync.cpp`、`cmdlist_side_state.cpp`、`scarlett_writable_buffer_publication`、Descriptor mirror/token；LARP `copyback/readbacks.rs`（`590f3e7`）、Foxhound `de5ac0d` | 检查 GPU completion 后写回的 generation/token/地址和 alive 状态，防止旧 hash/旧映射回写；重新核对 CPU guard 被外部 VirtualProtect/重映射改变后的失效。保证已提交 descriptor/CBV 快照不会被裸写覆盖；修正不完整 UAV 扫描的诊断覆盖，而非忽略 unscanned。针对 readback concurrent remap、CPU/GPU 双写、descriptor reuse、counter、lazy token、short span 运行 oracle。 |

## 3. 性能实施任务（现有 PCSH ABI 内）

以下排序是基于当前调用量和参考设计的初始优先级，最终按 P00 采样数据调整。

| ID / 优先级 | 现有代码及参考设计 | 实施目标与量化指标 |
|---|---|---|
| P00 / P0 基准与采样 | Runner `-Profile Performance`；`core/gpu_pass_profiler.h`；LARP `descriptor/host.rs::drawstat`、`cardzones.rs`、`submitzones.rs` | 先完成 release 与 profile 两轮固定场景采样；CPU ETW/WPA 或等价采样（录制线程、提交线程、驱动、锁/等待、内存 fault），GPU timestamp/pass 分布及覆盖率。记录每个阶段 exclusive/inclusive 时间、真正关键路径、各队列 gap、p50/p95/p99、帧数与实际工作量。避免 profiler 本身改变批次或吞吐，最终用 Release A/B。 |
| P01 / P0 持久化 Descriptor Binding Plan | `descriptors/descriptor_tables.cpp::tryFastReuseLeaseByMutationGen`、`descriptor_materialization.cpp`、`scarlett_descriptor_bridge.h`；LARP `draw.rs::table_lists/stage_lists/stand`、`descriptor/stage.rs` | 已有 fast-reuse 失败原因计数（CBV、half view、epoch、pending raw、RO proof、range、lease 已退休等）；先用现有计数按同场景每千次绑定归一，配对 CPU self time，再定位 mutGenReuse=0。以 heap identity + table range + mutation + resource backing generation + plan 为键共享解析结果；只更新变化 slot，分离稳定 SRV/UAV 元数据与 transient CBV；保留当前原生连续表 ABI、fence-retained lease、raw/half view 与 UAV publication。将命中前的 Token 全表读和 hash 移出热路径（必须有完整裸写捕获证明）。验收统计 alloc/release/tableSync/matDecode、fast reuse 命中与成本、descriptor bytes、GPU 完整读写结果。关联 R04/R06。 |
| P02 / P0 UMA 增量 ResourceAccess | `core/uma/uma_buffer_refresh{,_tables,_state}.cpp`、`SubmissionUmaPlan`、`CmdListBindingCache`；LARP `watch.rs::ask_once/ask_ahead`、`bufobj.rs`、`host.rs` | 不新增第二个 SubmissionUmaPlan。基于已接入的 Descriptor/Pipeline Plan 只读资源访问摘要；当前工作区扩展仍需逐组验收，使用已加的 fallback 分桶验证慢路，再增量化摘要更新（resource identity、binding token、native/guest byte range、R/W、mapping/record generation），CommandList 仅登记新增/变化访问，提交前统一 merge、pin、dirty query/upload 与依赖。现有 per-list memo 仍需进入函数与多次 atomics；尽量在绑定入口跳过重复登记而非优化空跑函数。按区间/shard 代次失效，保留实际重映射、CPU 写、GPU producer、counter/shadow 与间接范围；不扩大未知范围的 skip。验收每帧 refresh/tableScans/actual upload、系统调用、锁和引用计数。关联 R01–R04/M06。 |
| P03 / P0 Submission/Retirement | `queue_exec_present.cpp`、`queue_async_sync.cpp`、`scarlett_command_submission.h`；LARP `list.rs::detach_parts`、`queue.rs::submit_cut`、`host.rs::execute_late/FlightTouch`（`0bc14e6`） | 扩展现有 QueueSubmissionPacket，统一拥有 immutable recording generation、native list、access summary、lease、等待/信号。避免队列准备时重复访问游戏 list、重复 vector 收集和全局锁；仅实际跨队列依赖时构建精细访问集合。立即释放 fence 完成且无需 replay 的 transient descriptor leases，与重型资源后台回收分开；对保留重播的列表维持合法寿命。仅在明确没有命令、barrier、query、同步或 deferred side effect 时跳过 empty native list（参考 `d964563`）。验收 Close/Reset/submit/CPU prepare/lock wait/retirement 和 held queue 时序。 |
| P04 / P0 Dispatch、Indirect 与 Barrier 批处理 | `core/d3d12_xs_cmdlist_binding.cpp`、`core/translated_gfx/translated_gfx_indirect.cpp`、`cmdlist_barriers_queries.cpp` | 按 PSO、root binding、resource epoch 与真实 hazard 分析当前 batch 拆分原因；分离参数变化与资源绑定变化；不要删除游戏要求的 Dispatch/Draw。优先复用已实现的 clamp batch、合并重复 barrier 及不必要的 list 切换，消除已完成且无其他依赖的 fence wait。注意现有 counters 中的 guest attempt、native chunk、clamp、UI workload 不同口径；按相同命令序列计数。 |
| P05 / P1 固定功能状态去重 | `core/d3d12_xs_cmdlist_graphics_state.cpp`；LARP `54bf91a` | 对 StencilRef、BlendFactor、Viewport、Scissor、DepthBounds 的相同状态跳过 native call；缓存 native List1 接口，明确 Reset/外部 SDK/内部 Pass clobber epoch。测量 native calls 减少、CPU time，回归状态恢复、边界输入及命令重播。与 P03 共用 native recording generation。 |
| P06 / P1 Copy/辅助队列重叠 | `uma_auxiliary_queue_wait.h`、`scarlett_sparse_buffer_pool.h`、`queue_exec_present.cpp`；LARP `0402057`、`73c684b` | 查证现有提交顺序是否已在上传后立即 Signal；仅对后续真正消费者队列等待最新依赖值。按连续物理区间合并 Copy 与 Tile maps，尽量让上传与 CPU 后续准备重叠；保留同队列 ordering、unmap 和真实跨队列读写。验收 Copy queue busy/gaps、Signal/Wait 次数、submit overlap、GPU 字节。关联 R07。 |
| P07 / P1 资源查找与热路径分配 | `scarlett_resource_registry.h`、UMA caches、descriptor pools、readback planner；LARP `9a11900`、`e81f3a0`、`fdb35be`、`3e6c00c` | 优先从 P00 排名前列的锁/查找/引用计数入手；缓存稳定范围身份、只读快速查询、TLS scratch 和区间 in-place merge；不照搬 Rust seqlock 到存在非原子 C++ data race 的实现。测量锁持有/竞争、heap alloc、AddRef/Release、PFN lookup 与 cache miss；ABA/remap 并发 oracle。 |
| P08 / P1 HWRT 与显存驻留 | `hwrt/scarlett_hwrt.cpp`、`srv_backing_uma_texture.cpp`、`scarlett_vram_budget.cpp`；LARP `cardmem.rs`、`residency.rs`、`mips.rs`、`ownedslab.rs`（`45ea36c`、`6308c71`） | 现有 AS slab/共享 scratch、kept texture 与四类预算先完成行为验证。按几何内容版本和更新标记区分真正 build/refit/reuse；避免重复 CPU decode 和 Remap，保留 TLAS 对 BLAS lease 引用及可见性。按实际工作集分层驻留，避免优先级导致 required resources 被回收。测量 GPU AS build/refit、decode、upload/detile/reclaim、physical vs logical bytes、budget 超额时间、P99。不可用降画质、关闭 RT 或空 TLAS 回退来冒充正确性或性能改善。 |

### 延后事项：Descriptor 索引 ABI

LARP `draw.rs::stage_lists` 与 `larp-shader/src/emit/shader.rs::SLOT_TABLES` 通过常驻 view slot + 32-bit 索引列表读取资源，属于较大的架构差异。完整迁移需要 PCSH/Victory lowering、Root Signature、cache fingerprint、raw/half view 等 ABI 同步，当前按用户要求延期。P01/P02 仅做现有 ABI 内优化，不把索引 ABI 迁移设为前置依赖。

## 4. 并行开发、模块边界和合入顺序

| 工作组 | 所有权 | 依赖 |
|---|---|---|
| A 正确性/诊断 | C01、C05，Runner/Present/FFX、故障采样 | 先锁定可复现基线，不修改 Shader；与 B 核对资源状态契约 |
| B 资源一致性 | C02–C04、C06，memory/proxy/registry/barriers/readback | 当前其他代理已在修改 Step 2c 后续 backing/UMA，先协调所有权；通过独立 GPU oracle 后合入 |
| C Descriptor | P01，descriptors/bridge | 与 D/E 先约定 access summary 与 invalidation；不并行修改同一个入口 |
| D UMA | P02，core/uma | 复用既有 SubmissionUmaPlan；与 C/B 约定身份/代次 |
| E Submission | P03/P04/P06，queue/recording | 等 B 契约，先制定 packet/lease 接口，与 C/D 共用 |
| F 局部热点 | P05/P07/P08 | 以 P00 确认热点，按文件划分；HWRT 生命周期与 B 协调 |
| G 验收 | P00、V01–V03、固定场景及测试门禁 | 主代理统一构建/部署；不和运行中游戏抢占 GPU/CPU |

建议顺序：保存 Step 2b 稳定基线并定位 Step 2c hang → C02–C06 逐项修复/验证 → P00 → C/D/E 共享接口设计 → P01/P02/P03 分阶段 A/B → P04–P08 按热点执行。P05 可在不与其他代理冲突时独立进行。每组单独 commit、可独立回退；不以测试重组替代正确性验证。遵守 AGENTS.md 中半物理核心构建限制、同版本预热和主代理统一部署规则。

## 5. 验收矩阵与数据产物

- 构建指纹：记录各仓库 SHA/dirty diff、DLL SHA-256、PCSH pack hash、PSO fingerprint、GPU/driver、分辨率、FSR/RT 配置及完整命令；不要仅比较文件名、产物大小或时间戳。
- 正确性：同场景 260–300 s 完整跑过转场和实际游戏段；零 device hung/removed、record/close fail、非预期 dispatch/drop、mandatory skip；准确 GPU readback、canaries、queue/fence、remap、partial write、explicit zero 和生命周期 oracle。黑屏、曝光、画面合成使用同镜头同分辨率原始资源、P0/P1/P2 比较，不把窗口采集失败当作场景黑屏。
- CPU/GPU 性能及内存：只用确定性 Demo；Release 与 Performance 分开，在相同 DLL/pack 来源、driver、输入、分辨率、工作量、FSR Off 和 PSO 条件下，做单变量至少 3 次 A/B；报告帧时中位数、P95/P99、CPU/GPU 分段、等待、进程内存与 DXGI local/non-local 的采样窗口，并说明快照还是高水位。CPU 与 GPU 累计不相加，游戏日志不替代 Demo 对照。
- 使用 Runner `-Profile Performance`（会设置 `PC_COMPAT_D3D12_PHASE_PROFILE=1`），GPU pass 采样使用 `PC_COMPAT_D3D12_GPU_PASS_PROFILE=1`。故障专项启用 `PC_COMPAT_D3D12_DRED=1` 和 `PC_COMPAT_D3D12_SYNC_DIAG=1`，保留诊断产物；诊断跑与 release benchmark 分开。先复核实际开关是否传入进程。
- 统一门禁沿用 `d3d12_xs/build.ps1 -Gate strict -RequireGpu -RequireXmem -RequireSdk` 的现有入口（主代理协调 SDK 路径、硬件及其他模块测试）。保存可复核 `CASE_RESULT`/`SUMMARY`、SDK ABI 与构建日志；重复运行的产物不得覆盖上一轮故障证据。
- 第一阶段目标（规划而非已测收益）：复现并消除 hang/黑屏，维持零录制失败；随后同工作量下降低 UMA refresh、动态 descriptor alloc 和 table scan，逐个验证是否带来帧时间收益；不承诺特定 FPS，不以减少调用计数、显存占用或代码行数单独判定完成。

## 6. 参考源码导航

本地项目根 `参考/larp/crates/larp-gpu/src/`：`poolheap.rs`、`barriers.rs`、`fsr.rs`、`draw.rs`、`descriptor/host.rs`、`descriptor/stage.rs`、`list.rs`、`queue.rs`、`host.rs`、`watch.rs`、`bufobj.rs`、`copyback/readbacks.rs`、`regions.rs`、`slotfree.rs`、`cardmem.rs`、`sparse.rs`。参考 commit：`365b248`、`0cf2a35`、`6e1c82a`、`590f3e7`、`d964563`、`54bf91a`、`0402057`、`0bc14e6`、`73c684b`、`9a11900`、`e81f3a0`、`fdb35be`、`3e6c00c`、`45ea36c`、`6308c71`。

本地 `参考/foxhound/crates/victory-gpu/src/`：`draw.rs`、`ambient.rs`、`host.rs`、`host/card_steps.rs`、`descriptor/host.rs`、`residency.rs`；`docs/bug-journal.md`、`docs/fork-ray-tracing.md`。参考 commit：`62c5d6c`、`de5ac0d`、`8e6b4c2`。仅参考宿主行为和正确性证据，不引入替代光照效果。

本计划完成状态由后续独立回归和实机证据更新；原冗余清理待办仍在 [REDUNDANCY_AUDIT_20261208.md](REDUNDANCY_AUDIT_20261208.md) 维护。
