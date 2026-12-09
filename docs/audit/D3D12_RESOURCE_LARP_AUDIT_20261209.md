# D3D12 与资源管理：LArp 对照历史索引

活跃问题现统一维护在 [D3D12 运行时与资源管理问题修复](D3D12_RUNTIME_REWORK_20261208.md)，本文件不再维护第二份台账。C03-CopyMemoryOrder 和 D3D-08 见第 2 节，其余 LArp 遗留和专项复验见第 3 节。确定冗余见[清理计划](REDUNDANCY_CLEANUP_PLAN_20261209.md)。

- 对照基线：BoxPCXS `81c73ba`、LArp `9b3d8db`。LArp 为 GPLv3，按行为与测试对照，独立实现，不复制参考源码。
- 合并前的八条活跃记录：`git show ea9b082:docs/audit/D3D12_RESOURCE_LARP_AUDIT_20261209.md`。
- 原始行为对照、修复前后证据入口、方法与验收命令：`git show 0224de2:docs/audit/D3D12_RESOURCE_LARP_AUDIT_20261209.md`；第一轮、第二轮验证记录分别见 `63a15f2`、`5213e4b`。历史外部日志能否打开须另行确认，历史回执不证明当前源码通过。
