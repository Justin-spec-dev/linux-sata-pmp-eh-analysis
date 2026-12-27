# 01 · 从单盘超时到整组停顿：源码复核

[总览](README.md) · [定向恢复方案复核](02-targeted-fix-design.md)

**场景：** Linux 5.10.276，标准 AHCI，已挂载 SATA PMP。假设 `ata1.01` 有一条普通读命令超时，`.00/.02/.03` 没有独立错误，未发生热插拔。本文讨论正常运行中的错误处理（EH），不把启动扫描、PMP 管理命令超时或设备主动报告的介质错误混入同一条路径。行号均对应此版本，示例端口号用于说明。

## 1. 先分清三种现象

| 现场现象 | 能说明什么 | 还需要哪些证据 |
| --- | --- | --- |
| 多盘同时不再完成 I/O | 共享端口或 SCSI 请求派发可能在等待 | 各盘请求的下发、完成时刻，EH 起止时间 |
| 正常盘也发生链路复位 | EH 的恢复范围扩大了 | 实际调用的 reset 方法、目标端口和返回值 |
| 阵列降级、成员被移除 | 上层已作出故障处理决定 | 块层最终错误、设备离线记录、阵列日志与冗余状态 |

![共享端口拓扑及故障范围](images/fig1-pmp-topology.svg)

`ata_scsi_add_hosts()` 为每个 `ata_port` 建立一个 `Scsi_Host`（`drivers/ata/libata-scsi.c:4300–4318`）。PMP 下游各有独立的 `ata_link` 和 `eh_context`，共用主机端口、命令槽和 SCSI 恢复状态。这里的“整组”指这一条上游链路后的盘；阵列成员可能跨多个主机端口。

还要区分 `Scsi_Host` 和控制器级的 `ata_host`。同一控制器的其他端口有各自的 `Scsi_Host`，不会因这里的 `FROZEN` 自动一起冻结。如果它们也需要进入 EH，可能等待同一把 `ata_host.eh_mutex`（`libata-eh.c:458–491`）。

- **CBS（命令切换）**：libata 限制同时活跃的下游链路。同一链路在允许 NCQ 时仍可有多条命令。若一块盘长时间不完成，其他盘可能从**超时计时结束前**就开始排队。
- **FBS（FIS 切换）**：不同下游链路可有并发在途命令，仍共用主机端口。是否启用要看端口运行状态，不能仅凭控制器声明支持来判断。

依据：`libahci.c:1645–1654`、`libata-pmp.c:96–124`、`libata-core.c:4414–4426`。下文未写目录的文件均在 `drivers/ata/`。

## 2. 一条读命令到底发生了什么？

![超时确认、冻结后的三条复位路径以及恢复顺序](images/fig2-problem-flow.svg)

### 2.1 SCSI 先暂停派发，libata 再确认超时

1. `drivers/scsi/scsi_error.c:266–330`：请求计时到期后，沿需要进入 EH 的分支将命令交给 SCSI 恢复。`scsi_host_queue_ready()` 在主机恢复期间拒绝派发新请求（`drivers/scsi/scsi_lib.c:1357–1363`）。
2. `scsi_error.c:2212–2258`：EH 线程等待 `host_failed == scsi_host_busy(shost)` 等条件满足，再调用传输层的 `eh_strategy_handler`。这给其他在途命令留下完成或报错的时间。计数相等不能证明硬件 DMA 已停。
3. `libata-transport.c:737`、`libata-eh.c:530–546, 577–638`：`ata_scsi_error()` 先处理命令，再处理端口。锁内匹配到仍为 `ACTIVE`、尚未 `FAILED` 的 ATA 排队命令（QC），才认定本次超时。若普通完成已抢先发生，可能直接收尾，不能从一次计时器到期推断必有复位。

```c
/* libata-eh.c:615–620, 637–638，节选 */
if (!(qc->flags & ATA_QCFLAG_FAILED)) {
        qc->err_mask |= AC_ERR_TIMEOUT;
        qc->flags |= ATA_QCFLAG_FAILED;
        nr_timedout++;
}
/* 遍历完本批命令后 */
if (nr_timedout)
        __ata_port_freeze(ap);
```

`__ata_port_freeze()` 设置 `ATA_PFLAG_FROZEN`；AHCI 的 `ahci_freeze()` 只屏蔽该端口中断。这里没有调用会额外执行 `ata_port_abort()` 的 `ata_port_freeze()`，也没有证明设备已停止执行原命令。另一路 `ata_eh_fastdrain_timerfn()` 在没有进展时可把多条在途命令标成超时，现场需另行识别（`libata-eh.c:825–853, 1047–1099`；`libahci.c:2061–2067`）。

### 2.2 关键时序：先分析，后恢复

`ata_scsi_port_error_handler()` 将各链路 `eh_info` 复制到本轮 `eh_context.i`，然后调用驱动。AHCI 在端口已冻结时跳过入口处的引擎重启，进入 `sata_pmp_error_handler()`（`libata-eh.c:677–702`、`libahci.c:2086–2096`）。

```c
/* libata-pmp.c:1122–1128 */
void sata_pmp_error_handler(struct ata_port *ap)
{
        ata_eh_autopsy(ap);      /* 分析并设置恢复动作 */
        ata_eh_report(ap);       /* 输出部分诊断 */
        sata_pmp_eh_recover(ap); /* 执行动作 */
        ata_eh_finish(ap);       /* 处理失败的 QC */
}
```

`ata_eh_autopsy()` 先按 `EDGE` 遍历 PMP 的下游链路，最后分析 `&ap->link`。`EDGE` 在 PMP 已挂载时遍历所有下游端口，包含没有失败命令的端口（`libata-core.c:180–226`、`libata-eh.c:2060–2065, 2089–2093`）。下面取**正常盘 `.00`** 做反例，它甚至可在 `.01` 之前被处理。

### 2.3 正常盘获得复位请求的三条路径

**路径 A：冻结时读下游 SError，软件直接拒绝内部命令。**

`ata_eh_link_autopsy()` 先读取链路错误寄存器，随后才筛选失败 QC。普通 AHCI 的主机 SCR 可通过 MMIO 直接读；下游 PSCR 则要经 PMP 命令访问。

```text
ata_eh_link_autopsy(.00) → sata_scr_read(SCR_ERROR)      libata-eh.c:1944–1954
  → sata_pmp_scr_read()                                 libata-sata.c:63–72
    → sata_pmp_read() → ata_exec_internal()             libata-pmp.c:141–154, 38–58
      → ata_exec_internal_sg()                          libata-core.c:1679–1695
        → 端口已冻结，在发命令之前返回 AC_ERR_SYSTEM      libata-core.c:1524–1528
    ← 记录 failed to read SCR，转换为 -EIO               libata-pmp.c:148–153
  ← 非 -EOPNOTSUPP：请求 probe + RESET，记 AC_ERR_OTHER
```

```c
/* libata-eh.c:1949–1954 */
} else if (rc != -EOPNOTSUPP) {
        /* SError read failed, force reset and probing */
        ehc->i.probe_mask |= ATA_ALL_DEVICES;
        ehc->i.action |= ATA_EH_RESET;
        ehc->i.err_mask |= AC_ERR_OTHER;
}
```

因此，多块盘都报 `failed to read SCR 1 (Emask=0x40)` 时，要先确认当时是否已冻结。`0x40` 是 `AC_ERR_SYSTEM`；在上述分支，PMP 根本没收到这条读命令。单凭该日志无法认定多个 PHY 同时损坏或 PMP 已无响应。

**路径 B：共享冻结位本身足以要求复位。**

```c
/* libata-eh.c:2014–2017 */
if (ap->pflags & ATA_PFLAG_FROZEN ||
    all_err_mask & (AC_ERR_HSM | AC_ERR_TIMEOUT))
        ehc->i.action |= ATA_EH_RESET;
```

这是逻辑“或”。左侧来自共享的 `ap`，右侧来自当前链路。即使假设 `.00` 的寄存器可读、没有任何 QC 失败，只要它执行到这里且端口仍冻结，就会请求复位。主机链路也适用。

**路径 C：下游超时上报主机，主机复位成功后全量扫描。**

```c
/* libata-eh.c:2031–2033 */
if ((all_err_mask & AC_ERR_TIMEOUT) && !ata_is_host_link(link))
        ap->link.eh_context.i.err_mask |= AC_ERR_TIMEOUT;
```

`.01` 的超时被写入主机链路的错误掩码。最后分析主机时，即便只看超时位，也能请求主机复位。`sata_pmp_eh_recover_pmp()` 对 `&ap->link` 调用 `ata_eh_reset()`；该分支返回成功后再次给所有下游链路添加动作：

```c
/* libata-pmp.c:803–809 */
/* PMP is reset, SErrors cannot be trusted, scan all */
ata_for_each_link(tlink, ap, EDGE) {
        struct ata_eh_context *ehc = &tlink->eh_context;

        ehc->i.probe_mask |= ATA_ALL_DEVICES;
        ehc->i.action |= ATA_EH_RESET;
}
```

三个来源可在同一轮叠加。`|=` 合并动作，**不代表每个来源各执行一次复位**。同理，只删路径 C 中的一处代码，A 和 B 仍然成立。

### 2.4 从动作位到物理复位

| 阶段 | 实际动作和限制 | 源码 |
| --- | --- | --- |
| 主机端口 | 标准 AHCI 优先硬复位，停引擎，经主机 `PxSCTL.DET` 发 COMRESET，再启动引擎；在线且允许时跟随 SRST。作用于 HBA 到 PMP 的链路，未要求复位整个 HBA | `libata-pmp.c:774–810`；`libata-eh.c:2447–2455, 2526–2535, 2641–2660`；`libahci.c:1559–1601`；`libata-sata.c:542–615` |
| 下游端口 | 经 `pmp_*` 回调逐链路处理。硬复位通过 PMP 写目标 PSCR；`sata_std_hardreset()` 在链路在线时返回 `-EAGAIN`，通常表示接着发定向 SRST。禁用、跳过恢复、设备特殊处理和中途失败都会影响执行范围 | `libata-pmp.c:16–22, 1003–1012`；`libata-eh.c:2447–2455, 3375–3405, 3598–3623`；`libata-core.c:3585–3595`；`libata-sata.c:118–134, 571–583`；`libahci.c:1408–1462, 1499–1507` |
| 设备复查 | 复位成功安排 `REVALIDATE`。已启用盘通常重新核验身份，待探测设备才进入相应探测分支。设置 `probe_mask` 不等于每块盘都被移除再添加 | `libata-eh.c:2766–2772, 2915–2999, 3420–3438, 3585–3587` |
| SCSI 重扫 | 一块盘核验成功可调度 `ap->scsi_rescan_task`，工作函数遍历全部 `EDGE` 上可用的 SCSI 设备。这与 ATA 链路复位是两项独立操作 | `libata-eh.c:2954–2961`；`libata-scsi.c:4694–4723` |

主机链路复位后可以先 `thaw` 以便发送管理命令（`libata-eh.c:2696–2698`）。此时 SCSI 主机可能仍在恢复，普通业务 I/O 还在等待。`ata_eh_finish()` 按 QC 决定重试或完成，若有新事件，端口 EH 可再跑一轮。最后 libata 提交已处理命令，SCSI 通过 `scsi_restart_operations()` 恢复派发（`libata-eh.c:714–749, 3778–3809`；`drivers/scsi/scsi_error.c:2243–2258`）。

### 2.5 故障持续时，时间消耗在哪里？

- **首次超时前**：磁盘自身重试、CBS 排队、等待命令超时。这里的时间不会因后续少复位几块盘而消失。
- **进入 libata 之前**：SCSI 主机已进入恢复，但其他在途命令可能仍未完成或超时。此时只测量 `sata_pmp_error_handler()` 的耗时会低估停顿。
- **EH 内部**：`ata_eh_reset_timeouts[]` 的尝试预算为 10、10、35、5 秒，PMP 单次寄存器命令超时为 3 秒。它们既非每次必等时间，也不能简单相乘推导整次 EH 上界（`libata-eh.c:81–87`、`include/linux/libata.h:388–392`）。
- **再次升级**：下游复位失败且读不到 SCR 时可返回 `-ERESTART`。若 `ata_eh_recover()` 向外返回失败，`link_fail` **第一次决定重试时就能要求主机复位**。普通设备重试、下游链路重试与 PMP 重试各有计数。主机复位自身失败还可能直接脱离 PMP（`libata-eh.c:2787–2827, 3742–3765`；`libata-pmp.c:796–801, 853–861, 902–924, 1082–1109`）。

## 3. 上游为什么这样处理？

**源码和规范明确给出的理由：**

- `libata-eh.c:631–638`：超时后控制器状态未知，需防止 IRQ 路径继续处理已交给 EH 的命令。`Documentation/driver-api/libata.rst:865–875, 896–916` 还要求让设备放弃超时命令，并区分控制器已就绪与状态未知两种情况。
- `libata-pmp.c:803`：PMP 复位后不能信赖原来的各端口 SError，需要重新扫描。`libata-eh.c:2819–2822` 记录了某些控制器在下游盘起转时发送 SRST 失败的兼容性问题。
- [AHCI 1.3.1 规范](https://www.intel.com/content/dam/www/public/us/en/documents/technical-specifications/serial-ata-ahci-spec-rev1-3-1.pdf) §9.3.8 在 FBS 场景指出，向主机端口发 COMRESET 会复位所有接入设备。**一旦发出上游 COMRESET，事后跳过软件扫描无法撤销物理影响。**

**审查判断：** 自己没有完成的 QC 能定位请求发往哪块盘，不能独自定位故障发生在哪一层。代码采用保守的端口恢复策略有明确依据；不能据此推导出规范要求每次软件超时都复位整个 PMP，也无法仅凭源码判定现场故障源。

## 4. 从现场判断阵列到底受了什么影响

先记录时间、盘的稳定标识和主机映射。以下为只读示例，在故障主机执行，保留完整前后日志；对外分享前脱敏序列号。

```bash
uname -r
lsblk -S -o NAME,HCTL,TRAN,MODEL,SERIAL
ls -l /sys/class/ata_link/ /sys/class/ata_device/
cat /proc/mdstat
journalctl -k -b -o short-monotonic
```

| 观察结果 | 正确解读 |
| --- | --- |
| `ata1.01` 报 `timeout` 或 `frozen` | 检查原始失败 QC、时间顺序及有无早先的总线异常。`AC_ERR_TIMEOUT` 也可能由 fast drain 补记 |
| 超时命令的 `status` 只显示 `DRDY` | `ata_qc_reinit()` 把 `result_tf.command` 初始化为 `ATA_DRDY`。未拿到真实返回 FIS 时可能仍为初值，不能据此认定设备就绪（`include/linux/libata.h:1786–1803`） |
| `ata1.15` 出现 `hard resetting link` | PMP 挂载时 `.15` 对应控制端口；表示选择了硬复位方法，是否成功要看后续结果（`libata-pmp.c:529`、`include/linux/ata.h:464`、`libata-core.c:6591–6611`） |
| 日志只看到 `.01` 复位 | 无失败 QC 的链路可能满足 `nr_quiet == nr_failed == 0`，设置 `ATA_EHI_QUIET`。错误报告和复位提示都可能被抑制（`libata-eh.c:2010–2012, 2237–2238, 2468, 2601–2605`） |
| 多块盘长时间无完成，但 MD 仍正常 | 表明存在业务停顿。应继续检查最终的 I/O 完成状态、成员状态与重建记录 |

以 Linux MD RAID5 为例，`drivers/md/raid5.c:2757–2817, 2863–2877` 依据 `bi_status`、重试、坏块处理和当前降级情况决定后续动作。**ATA reset 日志本身不等于 MD 已把盘踢出阵列。** 其他阵列实现要看各自的错误策略。

要验证复位范围，应把 `scsi:scsi_dispatch_cmd_timeout`、`libata:ata_eh_link_autopsy_qc` 和 `libata:ata_eh_link_autopsy` 与实际复位回调的目标及返回值对齐。现有事件记录的是超时或分析结果，不能单独证明物理动作。具体采样与验收见[方案复核](02-targeted-fix-design.md)。
