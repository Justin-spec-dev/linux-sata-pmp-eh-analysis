# 一块盘超时，为什么整个阵列都在等？

**故障分析 · Linux 5.10.276**　以标准 AHCI、libata 和 SATA 端口倍增器（Port Multiplier，简称 PMP 或 PM）为例。以下结论来自本地源码；四盘拓扑和 RAID5 写入是教学示例，未使用现场日志。

> **结论**　一次仍未完成的单盘命令超时，可以先让同一 PMP 下所有盘暂停接收新 I/O，再触发上行链路及各下行链路复位。即使其余三块盘完全健康，依赖它们的阵列请求也可能一起等待。

![图 1：四块盘共用同一 SATA 上行链路和 SCSI Host，只有 B 盘原始命令超时](figures/topology.svg)

### 读图：盘有四块，恢复时共享什么？

| 对象 | 示例 | 共享范围 |
|---|---|---|
| SATA 主机端口 `ata_port` | `ata1`，代码中的 `ap` | 共用命令引擎、端口中断与冻结状态 |
| 上行链路 `ap->link` | `ata1.15` | Host 到 PMP；15 是 PMP 控制端口号 |
| 下行链路 `ap->pmp_link[i]` | `ata1.00` 至 `.03` | 每块盘各有一条，可分别记录错误和复位请求 |
| SCSI 主机 `Scsi_Host` | 同一 H，不同 C | 同一个 SATA 端口注册一个 SCSI 主机，PMP 端口映射为通道 C |

**影响边界**　同一控制器上的其他独立 SATA 端口没有被这条路径直接要求复位。若某个阵列请求还依赖本组磁盘，即使它的其他成员接在独立端口，该请求也可能等待。短暂停顿、链路复位、磁盘离线是三种不同结果。

源码定位：[按端口创建 SCSI Host](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-scsi.c#L4300-L4318) · [PMP 通道映射](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-scsi.c#L2795-L2822) · [控制口赋值](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-pmp.c#L526-L529) · [端口号 15](https://github.com/gregkh/linux/blob/v5.10.276/include/linux/ata.h#L461-L465)

---

## 其他盘何时开始等待？

假设 B 盘的一条普通读命令一直没有完成。另有一条本可由健康盘 A 处理的读请求。**只要 SCSI 进入恢复状态，A 的新请求就会被挡住，此时还没有执行 SATA 复位。** 若使用命令切换（CBS），[同一时间只能向一条链路发命令](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-pmp.c#L96-L123)，A 还可能更早开始等待。

![图 2：命令到期、SCSI 停发、ATA 冻结、链路恢复、重启派发的先后关系](figures/timeline.svg)

### ① 计时到期，命令进入错误处理队列

`scsi_times_out()` 先处理正常完成与超时之间的竞争，并尝试安排命令中止。标准 AHCI 路径没有提供单命令 `eh_abort_handler`；中止未解决时，`scsi_eh_scmd_add()` 把命令加入 EH（Error Handling，错误恢复）队列，并将共享主机切到 `SHOST_RECOVERY`。

源码：[超时入口](https://github.com/gregkh/linux/blob/v5.10.276/drivers/scsi/scsi_error.c#L302-L330) · [中止工作](https://github.com/gregkh/linux/blob/v5.10.276/drivers/scsi/scsi_error.c#L145-L184) · [无回调则失败](https://github.com/gregkh/linux/blob/v5.10.276/drivers/scsi/scsi_error.c#L931-L938) · [进入恢复](https://github.com/gregkh/linux/blob/v5.10.276/drivers/scsi/scsi_error.c#L266-L289)

### ② 正常新请求暂停，在途命令仍可完成

[`scsi_host_queue_ready()`](https://github.com/gregkh/linux/blob/v5.10.276/drivers/scsi/scsi_lib.c#L1357-L1364) 检查主机状态。即使 A、C、D 没有报错，也会被拦下：

```c
if (scsi_host_in_recovery(shost))
    return 0;
```

EH 线程等到 `host_failed == scsi_host_busy(shost)` 等条件满足，才调用传输层处理函数。此时未结命令已由 EH 接管；硬件仍然可能迟到完成。libata 注册的入口是 `ata_scsi_error()`。

源码：[线程启动条件及回调](https://github.com/gregkh/linux/blob/v5.10.276/drivers/scsi/scsi_error.c#L2212-L2246) · [libata 注册](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-transport.c#L728-L738) · [上游对在途命令的说明](https://github.com/gregkh/linux/blob/v5.10.276/Documentation/scsi/scsi_eh.rst#L139-L158)

---

## 为什么健康盘也被标记为需要复位？

### ③ libata 确认命令仍在执行，冻结共享端口

[`ata_scsi_cmd_error_handler()`](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L601-L638) 在锁内匹配 SCSI 命令和 ATA 排队命令（QC）。只有 QC 仍为 ACTIVE 且尚未标记 FAILED，才按本次超时计数。如果正常完成先到，单凭计时器到期不会触发下面的冻结。

```c
qc->err_mask |= AC_ERR_TIMEOUT;
qc->flags |= ATA_QCFLAG_FAILED;
nr_timedout++;
/* ... 遍历结束后 ... */
if (nr_timedout)
    __ata_port_freeze(ap);
```

[`__ata_port_freeze()`](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L1064-L1073) 设置端口级 `ATA_PFLAG_FROZEN`。AHCI 的 [`ahci_freeze()`](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libahci.c#L2061-L2067) 屏蔽端口中断；[新 QC 申请](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-core.c#L4552-L4559)也会被拒绝。冻结本身不证明 DMA 已停止。

### ④ 错误分析中，有两条路径同时扩大复位范围

![图 3：共享冻结和显式超时传播均能触发上行复位](figures/causes.svg)

[`ata_eh_autopsy()`](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L2060-L2094) 先遍历下行 `EDGE`，最后分析上行。以下摘自 [`ata_eh_link_autopsy()`](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L2014-L2033)，省略中间无关分支：

```c
if (ap->pflags & ATA_PFLAG_FROZEN ||
    all_err_mask & (AC_ERR_HSM | AC_ERR_TIMEOUT))
    ehc->i.action |= ATA_EH_RESET;
/* ... propagate timeout to host link ... */
if ((all_err_mask & AC_ERR_TIMEOUT) && !ata_is_host_link(link))
    ap->link.eh_context.i.err_mask |= AC_ERR_TIMEOUT;
```

**两条路径是“或”的关系。** 删除最后两行仍然保留共享冻结条件；即使绕过冻结条件，下行超时仍能显式传到上行。还要考虑下一页的寄存器访问限制。

---

## 从复位请求到实际的 COMRESET

### ⑤ 上行恢复成功后，内核再次要求全量探测

[`ahci_error_handler()`](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libahci.c#L2086-L2097) 调用 [`sata_pmp_error_handler()`](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-pmp.c#L1122-L1128)，依次执行分析、报告、恢复和收尾。恢复阶段先处理 `&ap->link`。上行复位成功后，[这里显式标记了全部下行端口](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-pmp.c#L774-L810)：

```c
/* PMP is reset, SErrors cannot be trusted, scan all */
ata_for_each_link(tlink, ap, EDGE) {
    struct ata_eh_context *ehc = &tlink->eh_context;

    ehc->i.probe_mask |= ATA_ALL_DEVICES;
    ehc->i.action |= ATA_EH_RESET;
}
```

**原因就在注释里：** PMP 复位后，各端口的 SATA 错误寄存器（SError）已不足以可靠判断哪些连接发生过变化。此时跳过健康盘可能漏掉掉线或换盘事件。

### ⑥ 逐条执行下行复位，再验证设备身份和配置

![图 4：先处理上行，成功后依次处理下行，最后重新验证与放行](figures/sequence.svg)

[`ata_eh_recover()`](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L3598-L3623) 使用 [PMP 下行回调](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-pmp.c#L1003-L1012)，逐条执行符合条件的复位。默认[优先硬复位](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L2526-L2535)，经 [`sata_std_hardreset()`](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-core.c#L3585-L3595) 写 [SControl.DET 发出 COMRESET](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-sata.c#L571-L586)，需要时再做软复位。成功后[安排重新验证](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L2766-L2772)。[禁用或跳过恢复的链路](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L3375-L3396)及控制器特例会改变实际次数。

### 冻结时还有一条容易漏看的路径

下行 [SCR 读](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-sata.c#L63-L72)要经 [PMP 内部命令](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-pmp.c#L38-L55)。冻结时内核[返回 `AC_ERR_SYSTEM`](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-core.c#L1522-L1528)，PMP 层[转换为 `-EIO`](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-pmp.c#L141-L154)，[读 SError 失败又会请求探测和复位](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L1944-L1954)。此时多端口同时报读 SCR 失败，不能据此认定多块盘同时损坏。

---

## 为什么上游采用保守恢复？

> **决定复位范围的核心问题：驱动能否证明旧命令已经停止，控制器仍处于可信状态？** 一条读命令超时只能证明主机没能按时确认完成。盘内重试、传输错误、控制器异常和丢中断都可能表现为超时。

### 文档和源码明确给出的三个理由

| 上游依据 | 想避免的风险 | 本路径的处理 |
|---|---|---|
| [SCSI EH：接管不代表硬件静止](https://github.com/gregkh/linux/blob/v5.10.276/Documentation/scsi/scsi_eh.rst#L145-L158) | 超时后，设备可能继续执行旧命令 | 挡住新请求，等待在途命令由 EH 接管或完成 |
| [libata：状态未知的超时](https://github.com/gregkh/linux/blob/v5.10.276/Documentation/driver-api/libata.rst#L865-L875) 与 [复位建议](https://github.com/gregkh/linux/blob/v5.10.276/Documentation/driver-api/libata.rst#L896-L923) | 主控或设备的状态机可能不再同步 | 主控已知就绪时可只复位设备；状态未知时扩大恢复范围 |
| [端口冻结原因](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L631-L638) 与 [PMP 全扫注释](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-pmp.c#L792-L809) | 中断路径继续操作失败命令；复位后的 SError 失去可靠性 | 先冻结；若已复位 PMP，重查所有下行链路 |

这里的“上行复位”指该 SATA 端口到 PMP 的链路恢复。不能由此推断内核重置了整块 PCIe 控制器。上述理由来自本版文档和源码注释；下面的例子说明这些约束为何重要。

### 如果过早恢复 I/O，会有什么风险？

假设一个超时读请求仍持有 DMA 缓冲区和命令槽 7。驱动若把它当作已完成，便可能[解除 DMA 映射并释放活动标记](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-core.c#L4606-L4643)。若旧传输随后到达，可能写入已被复用的内存，或与新命令的完成事件混淆。写请求还存在“介质上是否已生效”的不确定性。**这是假设的错误实现风险，未认定现场发生了数据损坏。**

### 已经启用 FBS，为什么仍会停？

FBS（基于帧的切换）允许多个下行端口并发。AHCI 在[特定错误中断](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libahci.c#L1731-L1748)中能从 `PxFBS.SDE/DWE` 识别出错端口，且没有端口级冻结条件时可走 [`ata_link_abort()` 和 DEC](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libahci.c#L1820-L1829)。纯计时超时未必带有这种硬件报告。`ata_link_abort()` 只[处理相关 QC 并安排 EH](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L985-L1025)，无法单独证明 DMA 已停止。

即使软复位目标只有一块盘，AHCI 仍可能[重启共享引擎、临时关闭 FBS](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libahci.c#L1423-L1436)。所以“仅复位 B 的链路”和“A、C、D 全程可以继续发命令”是两项不同的承诺。

---

## 为什么阵列会长时间卡住，甚至掉盘？

### 以四盘 Linux MD RAID5 的一次条带写为例

设 B 的读命令已触发 EH。此时另一条写请求需要更新 A 上的数据和 D 上的校验。即便该写入无需访问 B，A、D 的新命令仍被同一 `Scsi_Host` 挡住。若部分写入此前已发出，阵列还要等相关成员返回结果。

![图 5：同一条带的数据和校验均无法派发，阵列请求持续等待](figures/stripe.svg)

MD 的 [`raid5_end_write_request()`](https://github.com/gregkh/linux/blob/v5.10.276/drivers/md/raid5.c#L2870-L2902) 收到成员写完成才处理结果、更新锁定标志并继续条带处理。**等待期间，阵列未必已经收到任何成员失败通知。** 只有进入相应错误处理后，才可能[标记 Faulty 并重新计算降级状态](https://github.com/gregkh/linux/blob/v5.10.276/drivers/md/raid5.c#L2905-L2929)。其他 RAID 实现的策略可能不同。

### 三种结局要分开判断

| 现象 | 内核路径 | 业务看到的结果 |
|---|---|---|
| 恢复成功 | [重新验证设备](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L2935-L2960)，[决定重试或结束请求](https://github.com/gregkh/linux/blob/v5.10.276/drivers/scsi/scsi_error.c#L2107-L2134)，[重启队列](https://github.com/gregkh/linux/blob/v5.10.276/drivers/scsi/scsi_error.c#L2243-L2258) | 延迟尖峰，磁盘可能一直在线 |
| B 恢复失败或很快再超时 | [`link_fail` 再次要求上行复位](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-pmp.c#L1082-L1107)，或重试命令引发新一轮 EH | 整组反复停顿，应用可能先超时 |
| PMP 无法恢复 | [PMP 恢复失败](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-pmp.c#L847-L861)可触发[逐盘 detach](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-pmp.c#L578-L599) | 多个成员可能离线；超过冗余能力时阵列可能不可用 |

**等待时间不能简单相乘。** 普通磁盘命令的[默认超时](https://github.com/gregkh/linux/blob/v5.10.276/drivers/scsi/sd.h#L15-L27)为 30 秒，可被配置覆盖；单次 `ata_eh_reset()` 的[四档期限](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L74-L87)是 10、10、35、5 秒。它们是尝试预算，不是固定等待时间。外层还有[链路与 PMP 重试](https://github.com/gregkh/linux/blob/v5.10.276/include/linux/libata.h#L386-L391)、重新验证和新一轮超时。应用延迟与 SCSI 停发时长也应分别测量。

---

## 怎样在现场验证这条因果链？

先建立磁盘、PMP 端口、阵列成员的对应关系，再按同一时间基准查事件。下面是只读采集示例；设备名可能随重探测变化，保留序列号或 WWN。对外分享前脱敏。

```sh
lsblk -d -o NAME,HCTL,MODEL,SERIAL,WWN
readlink -f /sys/block/sdX/device
cat /sys/block/sdX/device/timeout
cat /proc/mdstat
dmesg | grep -Ei 'ata[0-9]|ahci|pmp|fbs|md/raid|I/O error'
```

将 `sdX` 换成现场盘名。`H:C:T:L` 的 H 是 SCSI 主机编号，C 是这里的 PMP 下行通道；H 与日志中的 `ataN` 未必同号。先保存完整内核日志，再筛选时间窗口。

### 哪些证据能支持哪一步？

| 要证明的事 | 建议采集 | 解读限制 |
|---|---|---|
| B 最初超时 | [SCSI timeout 事件](https://github.com/gregkh/linux/blob/v5.10.276/include/trace/events/scsi.h#L336-L345)与 [QC 分析事件](https://github.com/gregkh/linux/blob/v5.10.276/include/trace/events/libata.h#L305-L331)按设备、时间和命令关联 | 单条 timeout 无法证明根因在盘内；检查此前的总线、PHY、供电和热插拔事件 |
| 同组停发 | [SCSI dispatch start](https://github.com/gregkh/linux/blob/v5.10.276/include/trace/events/scsi.h#L200-L227)、done、EH 起止与持续负载下的队列积压 | 没有新请求时，单纯的派发空窗没有证明力 |
| 请求复位 | [`libata:ata_eh_link_autopsy`](https://github.com/gregkh/linux/blob/v5.10.276/include/trace/events/libata.h#L279-L303)，对照端口和动作位 | 这是当时的决策，后续还可能追加动作 |
| 真正执行复位 | 对照 `hard resetting link`、控制口 `.15` 和各下行编号；测试内核记录[实际回调及返回值](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L2434-L2445) | [QUIET 标志](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L2010-L2017)会[抑制打印](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L2601-L2614)；未见日志不代表未复位 |
| 是否掉盘 | `Port Multiplier detaching`、SCSI 离线事件、MD 成员状态及后续 I/O | 区分短暂停顿、单盘离线与整个 PMP 丢失 |

**另一个入口：** [fast-drain 定时器](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L829-L855)发现已在排空的端口没有进展时，可把多个在途 QC 一并标为超时并冻结端口。此时不能用超时条数推断有几块坏盘，更不能按列表顺序选盘隔离。

> **评审结论**　源码足以确认这一传播机制。具体现场仍需回答：首个异常来自哪里、哪些复位真正执行、最终有没有成员离线。下一页是调用路径速查，也可直接阅读[补丁方案与验证方法](02-recovery.md)。

---

## 调用路径速查：从 SCSI 到 PMP

以下只画已经挂接 PMP、B 盘超时得到确认且恢复成功的主路径。缩进表示调用层次，箭头也可表示异步调度或回调交接。括号中的 `.15` 和 `.01` 是示例链路编号。

```text
scsi_times_out
  → scsi_abort_command → scmd_eh_abort_handler
  → scsi_eh_scmd_add                  共享主机停止普通派发
  → scsi_error_handler                EH 线程接管
    ata_scsi_error
      ata_scsi_cmd_error_handler
        __ata_port_freeze             冻结端口，屏蔽 IRQ
      ata_scsi_port_error_handler
        ahci_error_handler
          sata_pmp_error_handler
            ata_eh_autopsy
              ata_eh_link_autopsy     先下行，后上行
            ata_eh_report
            sata_pmp_eh_recover
              sata_pmp_eh_recover_pmp
                ata_eh_reset (.15)    上行复位后标记全部下行
              ata_eh_recover
                ata_eh_reset          依次处理 .00 至 .03
                ata_eh_revalidate_and_attach
            ata_eh_finish             处理失败 QC
        scsi_eh_flush_done_q          重试或结束请求
    scsi_restart_operations           重新启动普通派发
```

调用与回调：[libata 入口](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L530-L547) · [调用主控 EH](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L694-L703) · [AHCI 回调表](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libahci.c#L133-L147) · [下行回调表](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-pmp.c#L16-L22) · [PMP 恢复顺序](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-pmp.c#L981-L1012) · [完成队列](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L740-L751)

### 日志中的数值怎么读？

| 字段 | 含义 | 注意事项 |
|---|---|---|
| `Emask 0x4` | [AC_ERR_TIMEOUT](https://github.com/gregkh/linux/blob/v5.10.276/include/linux/libata.h#L493-L501) | 对照具体 QC；链路汇总值与命令值可不同 |
| `action 0x6` | [ATA_EH_RESET](https://github.com/gregkh/linux/blob/v5.10.276/include/linux/libata.h#L351-L361) | 软件与硬件复位的组合掩码，不代表两种都已执行 |
| `frozen` | [共享端口处于冻结状态](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L2259-L2279) | 表示报告时的端口状态，无法说明哪块盘先出错 |

字段可叠加其他位，应按位判断。上行的 TIMEOUT 可能从 B 传播而来；单看 `.15` 的错误掩码，不能认定 PMP 芯片是故障源。
