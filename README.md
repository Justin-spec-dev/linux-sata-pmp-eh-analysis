# Linux 5.10 SATA PMP：一块盘超时，为什么整组盘都停了？

**源码基线：Linux 5.10.276 · 标准 AHCI + libata PMP · 静态审查，未做实机故障注入**

同一 SATA 端口倍增器（Port Multiplier，PMP）下，一块盘的普通 I/O 超时经 libata 确认后，其他盘可能一起停顿、复位。影响范围首先取决于共享的 SATA 主机端口。RAID 是否降级，还取决于哪些请求最终失败、设备是否离线，以及阵列当时的冗余状态。

![一个主机端口连接四块盘，只有下游端口 01 的命令超时](images/fig1-pmp-topology.svg)

| 想了解什么 | 阅读入口 |
| --- | --- |
| 为什么正常盘也会复位？日志为什么可能只显示故障盘？ | [01 · 从超时到阵列影响：源码、时序与现场取证](01-problem-analysis.md) |
| 旧方案哪里失效？定向恢复还值得做吗？ | [02 · 方案复核：反例、安全边界、候选设计与验收](02-targeted-fix-design.md) |

**图解：** [共享端口](images/fig1-pmp-topology.svg) → [三条复位路径](images/fig2-problem-flow.svg) → [正常盘反例](images/fig3-before-after.svg) → [实验准入与回退](images/fig4-fix-decision.svg)

## 复核结论

**撤回初版 `c5fec37` 中“清理引擎后解冻，跳过上游复位即可隔离”的建议。** 初版伪代码不能作为实现依据。

1. 在复位 PMP **之前**，正常链路就可能因冻结期间读取下游寄存器失败，以及共享的 `FROZEN` 判断，分别获得复位请求。仅阻断超时上报仍会复位正常盘。
2. AHCI 的 CLO 清除主机看到的忙状态，无法证明盘已放弃旧命令。直接复用命令槽读取 PMP 产品 ID 存在风险。
3. 即使将 ATA 复位范围缩到单盘，SCSI 仍会暂停该主机的新请求，设备复查工作也可能遍历同组盘。**健康盘复位次数、最长 I/O 停顿、阵列成员状态必须分别验收。**

**建议先做现场测量。** 若停顿主要出现在首次超时前，优化后续复位的收益有限。若主要耗时来自反复恢复整组盘，且硬件能安全终止目标盘旧命令，再做默认关闭的定向实验。需要独立故障域时，优先将冗余成员分散到独立端口，并检查共享供电和控制器。

本仓库提供分析和设计文档，未包含内核补丁或已验证的性能数据。复核依据：[Linux 5.10.276 源码包](https://cdn.kernel.org/pub/linux/kernel/v5.x/linux-5.10.276.tar.xz) · [AHCI 1.3.1 规范](https://www.intel.com/content/dam/www/public/us/en/documents/technical-specifications/serial-ata-ahci-spec-rev1-3-1.pdf)。
