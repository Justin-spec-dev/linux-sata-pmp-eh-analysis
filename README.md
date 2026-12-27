# Linux 5.10 SATA PMP 单盘超时影响整列问题分析与定向修复方案

本目录记录 Linux 5.10.276 中 SATA Port Multiplier（PMP）错误处理的一个典型可用性问题：

> PMP 下挂的某一颗盘发生命令超时，会触发整个 PMP 及其所有下游端口的 reset / revalidate，导致同一 PMP 下的正常盘一起受影响。

文档使用 **Markdown + SVG 图** 编写，便于在 Git / GitLab / GitHub / VS Code / Typora 中直接预览和版本管理。

## 文档导航

| 文档 | 内容 |
|---|---|
| [01-problem-analysis.md](01-problem-analysis.md) | 问题发生分析：拓扑、完整源码流程、为什么一个盘影响一整列、上游为什么这样设计、日志识别与影响评估 |
| [02-targeted-fix-design.md](02-targeted-fix-design.md) | 定向补丁方案：设计目标、具体改动点、修复后流程、回退兜底、可行性/风险、分阶段实施与测试验收 |
| [images/](images/) | 文档中引用的 SVG 图 |

## 四张核心图

1. [图 1：SATA PMP 拓扑与共享 EH 域](images/fig1-pmp-topology.svg)
2. [图 2：单盘超时演变为整列 Reset 的完整流程](images/fig2-problem-flow.svg)
3. [图 3：修复前后 EH 路径对比](images/fig3-before-after.svg)
4. [图 4：定向补丁恢复决策流程](images/fig4-fix-decision.svg)

## 一页结论

- **问题确实存在，而且不是偶发路径。** 在 Linux 5.10.276 中，下游盘超时后：
  1. `ata_scsi_cmd_error_handler()` 标记 `AC_ERR_TIMEOUT` 并冻结整个 `ata_port`；
  2. `ata_eh_link_autopsy()` 把下游 timeout 传播到 host link；
  3. host link 最后做 autopsy 时也带上 `ATA_EH_RESET`；
  4. `sata_pmp_eh_recover_pmp()` 复位 PMP host link；
  5. 复位后执行 `PMP is reset, SErrors cannot be trusted, scan all`，给所有 fanout link 打上 `ATA_EH_RESET` 和 `ATA_ALL_DEVICES`；
  6. 所有下游盘逐个 reset / revalidate / probe。
- **这是上游的保守设计取舍，不是简单的代码笔误。** PMP 后所有盘共享一个 host 端口和一个 EH 实例；timeout 时无法从软件上区分“盘挂了”还是“PMP 命令通道挂了”；PMP 复位后 SError 不再可信，因此默认选择全量扫描恢复。
- **可以做定向补丁，且对 AHCI 可行性较高。** 核心是把“下游 fanout timeout”与“host/PMP 自身错误”分开：host 和 PMP 仍健康时只恢复出错 fanout link；无法确认健康时自动回退原全 PMP reset。
- **定向补丁不能消除共享端口在 EH 期间的阻塞。** 它能避免正常盘被 reset / revalidate / probe，但不能让其他盘在 EH 期间零延迟；如果要求完全零影响，仍需从硬件拓扑上拆分 PMP 或使用独立 HBA 端口。

> 行号均基于本地源码 `linux-5.10.276`。
