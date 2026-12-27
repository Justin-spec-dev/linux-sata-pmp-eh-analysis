# 01 问题发生分析：为什么 PMP 下一颗盘超时会影响整列

> **分析对象：** Linux 5.10.276（`linux-5.10.276/`）  
> **涉及子系统：** `drivers/ata/libata-eh.c`、`drivers/ata/libata-pmp.c`、`drivers/ata/libahci.c`、`drivers/ata/libata-core.c`  
> **典型硬件：** AHCI HBA + SATA Port Multiplier（PMP），PMP 下挂多颗 SATA 盘  
> **结论：** 该现象在 5.10.276 源码中真实存在；属于保守 EH 策略导致的“单盘故障扩大为整列 reset”，不是偶发竞态。

---

## 1. 结论摘要

当 PMP 下某一颗盘发生**命令超时**时，Linux 5.10 的 libata EH 会沿着下面的因果链发展：

```text
单盘命令超时
  ↓
SCSI EH 标记 AC_ERR_TIMEOUT，冻结整个 ata_port
  ↓
下游 fanout link 标记 ATA_EH_RESET，同时把 timeout 传播给 host link
  ↓
host link 最后做 autopsy 时也带上 ATA_EH_RESET
  ↓
sata_pmp_eh_recover_pmp() 复位 HBA↔PMP 链路
  ↓
PMP 已 reset，SError 不可信 → 对所有 EDGE link 设置 ATA_ALL_DEVICES + ATA_EH_RESET
  ↓
所有下游盘逐个 reset / revalidate / probe
  ↓
同 PMP 下正常盘一起受影响（整列 reset）
```

因此，从软件行为和内核日志角度看：

- **确实存在“一个 PMP 下游盘命令超时，导致整个 PMP 下所有盘被 reset / revalidate”的路径；**
- 即使其他盘的 fanout link 自身没有任何错误，也会被 `libata-pmp.c` 中的全量扫描逻辑波及；
- 在 EH 期间，由于整个 `ata_port` 被冻结，同 PMP 下所有盘的 I/O 都会先被阻塞；
- 这不是单盘介质错误（`AC_ERR_DEV` / `AC_ERR_MEDIA`）路径，而是 **timeout / HSM / FROZEN 相关路径**。普通设备错误通常只做 per-device revalidate，不会触发全 PMP reset。

---

## 2. 术语与基础拓扑

### 2.1 关键对象

| 对象 | 说明 |
|---|---|
| `ata_port` | libata 的一个 ATA 端口，对应一个 `Scsi_Host` 和一个 EH 实例 |
| `ap->link` | host link，HBA 到设备或 PMP 的上游链路 |
| `ap->pmp_link[]` | PMP 下游各 fanout link 的 `ata_link` 数组 |
| `ata_device` | 挂在某个 `ata_link` 上的设备（盘、ATAPI、PMP 本身等） |
| PMP | Port Multiplier，一个上游 SATA 端口扩展出多个下游 SATA 端口 |
| fanout link | PMP 下游某个端口对应的 `ata_link` |
| CBS / FBS | Command-Based Switching（命令切换）/ FIS-Based Switching（FIS 切换） |
| EH | libata Error Handling，错误恢复流程 |

### 2.2 拓扑图

![图 1 SATA PMP 拓扑与共享 EH 域](images/fig1-pmp-topology.svg)

**关键事实：**

1. **PMP 扩的是 SATA 端口数量，不是 HBA 的独立端口数量。**
   - 整个 PMP 仍只连接 HBA 的一个 `ata_port`；
   - 只对应一个 `Scsi_Host`、一个 libata EH 实例；
   - 下游所有盘通过同一个 host link 与 HBA 通信。
2. **一条命令如何选中 PMP 下游端口：**
   - AHCI 在构造 H2D FIS 和命令表项时，把 `qc->dev->link->pmp` 写入 PMP 端口号（`ata_tf_to_fis()`、`ahci_qc_prep()`）；
   - 对 PMP 内部寄存器（PSCR/GSCR）的访问，则是通过 `ATA_CMD_PMP_READ` / `ATA_CMD_PMP_WRITE` 命令，经 host link 发给 PMP 设备本身。
3. **一次端口级 freeze / reset 天然覆盖该 PMP 下所有盘。**
   - `__ata_port_freeze(ap)` 冻结的是整个 `ata_port`；
   - `ata_eh_reset(&ap->link, ...)` 复位的是 HBA↔PMP 的上游链路；
   - 只要上层决策把 host link 标成 reset，后面就会触发全 PMP reset。

> 补充：FBS 打开时，多个下游端口可以有并发在途命令；CBS 时由 `sata_pmp_qc_defer_cmd_switch()` 保证同一时刻只有一条 PMP 命令在途。但无论 FBS 还是 CBS，EH 仍然是端口级的，冻结、autopsy、PMP reset 逻辑都作用在整个 `ata_port` 上。

---

## 3. 触发条件

满足以下条件时，会进入本文描述的“整列受影响”路径：

1. HBA 端口挂载了 PMP，即 `sata_pmp_attached(ap)` 为真；
2. PMP 下挂有多个设备/fanout link；
3. 其中某个 fanout link 上的普通 I/O 命令发生 **SCSI/ATA 命令超时**：
   - `ata_scsi_cmd_error_handler()` 给对应 qc 标记 `AC_ERR_TIMEOUT` + `ATA_QCFLAG_FAILED`；
   - 随后 `__ata_port_freeze(ap)` 冻结整个端口；
4. 该 qc 所属的物理链路是下游 fanout link（`!ata_is_host_link(link)`）；
5. 若没有额外补丁，host link 会因 timeout 传播 / 端口 frozen 被判为需要 reset，进而触发全 PMP reset。

> 对比：如果只是普通 ATA 设备错误（例如坏扇区返回 `AC_ERR_DEV`、`AC_ERR_MEDIA`），`ata_eh_link_autopsy()` 通常只给该设备设置 `ATA_EH_REVALIDATE`，不会让 host link reset，也不会全 PMP reset。因此现场往往是“某个盘出现严重超时/卡死”才把整列拖下水。

---

## 4. 完整源码流程逐步分析

下图是完整流程的总览，后面逐段对应源码解释。

![图 2 单盘超时演变为整列 Reset 的完整流程](images/fig2-problem-flow.svg)

### 4.1 第 1 步：命令超时，整个 `ata_port` 被冻结

SCSI 超时后，libata 的 SCSI EH 入口会进入 `ata_scsi_cmd_error_handler()`。关键代码在 `drivers/ata/libata-eh.c`：

```c
/* drivers/ata/libata-eh.c:613-621 */
if (i < ATA_MAX_QUEUE) {
        /* the scmd has an associated qc */
        if (!(qc->flags & ATA_QCFLAG_FAILED)) {
                /* which hasn't failed yet, timeout */
                qc->err_mask |= AC_ERR_TIMEOUT;
                qc->flags |= ATA_QCFLAG_FAILED;
                nr_timedout++;
        }
}
```

随后：

```c
/* drivers/ata/libata-eh.c:631-638 */
if (nr_timedout)
        __ata_port_freeze(ap);
```

`__ata_port_freeze()` 的作用（`libata-eh.c:1063-1077`）：

- 调用驱动 `ap->ops->freeze(ap)`；对 AHCI 是 `ahci_freeze()`，关闭该端口的 IRQ mask；
- 设置 `ap->pflags |= ATA_PFLAG_FROZEN`。

**此时的影响：**

- 冻结粒度是 `ata_port`，不是某个 `ata_link`，更不是某个 `ata_device`；
- PMP 下所有下游盘共用这个 `ata_port`；
- 从这一刻开始，EH 完成前整个 PMP 端口组都不能正常下发/完成命令，其他盘已经先被阻塞。

之后 `ata_scsi_port_error_handler()` 调用驱动注册的 error handler：

```c
/* drivers/ata/libata-eh.c:694-702 */
ap->pflags |= ATA_PFLAG_EH_IN_PROGRESS;
ap->pflags &= ~ATA_PFLAG_EH_PENDING;
...
if (!(ap->pflags & (ATA_PFLAG_UNLOADING | ATA_PFLAG_SUSPENDED)))
        ap->ops->error_handler(ap);
```

对 AHCI：

```c
/* drivers/ata/libahci.c:2086-2096 */
void ahci_error_handler(struct ata_port *ap)
{
        ...
        sata_pmp_error_handler(ap);
        ...
}
```

进入 PMP 专用 EH：

```c
/* drivers/ata/libata-pmp.c:1122-1128 */
void sata_pmp_error_handler(struct ata_port *ap)
{
        ata_eh_autopsy(ap);
        ata_eh_report(ap);
        sata_pmp_eh_recover(ap);
        ata_eh_finish(ap);
}
```

### 4.2 第 2 步：下游 fanout link autopsy 标记自身 RESET

`ata_eh_autopsy()` 遍历所有 link。PMP 已挂载时，`ata_for_each_link(link, ap, EDGE)` 遍历的是 PMP fanout link，而不是 host link：

```c
/* drivers/ata/libata-core.c:180-205，ata_link_next() 节选 */
if (!link)
        switch (mode) {
        case ATA_LITER_EDGE:
        case ATA_LITER_PMP_FIRST:
                if (sata_pmp_attached(ap))
                        return ap->pmp_link;
                ...
        }
```

```c
/* drivers/ata/libata-eh.c:2060-2065 */
void ata_eh_autopsy(struct ata_port *ap)
{
        struct ata_link *link;

        ata_for_each_link(link, ap, EDGE)
                ata_eh_link_autopsy(link);
        ...
}
```

对出错盘所在的 fanout link，`ata_eh_link_autopsy()` 会检查 failed qc：

```c
/* drivers/ata/libata-eh.c:1965-1968 */
ata_qc_for_each_raw(ap, qc, tag) {
        if (!(qc->flags & ATA_QCFLAG_FAILED) ||
            ata_dev_phys_link(qc->dev) != link)
                continue;
        ...
}
```

该 qc 的 `err_mask` 带有 `AC_ERR_TIMEOUT`，累积到 `all_err_mask`。随后：

```c
/* drivers/ata/libata-eh.c:2013-2017 */
/* enforce default EH actions */
if (ap->pflags & ATA_PFLAG_FROZEN ||
    all_err_mask & (AC_ERR_HSM | AC_ERR_TIMEOUT))
        ehc->i.action |= ATA_EH_RESET;
```

所以出错 fanout link 自己会带上 `ATA_EH_RESET`，这一步本身是合理的：该盘链路需要恢复。

### 4.3 第 3 步：timeout 被显式传播到 host link

紧接着，`ata_eh_link_autopsy()` 还有一段关键逻辑：

```c
/* drivers/ata/libata-eh.c:2031-2033 */
/* propagate timeout to host link */
if ((all_err_mask & AC_ERR_TIMEOUT) && !ata_is_host_link(link))
        ap->link.eh_context.i.err_mask |= AC_ERR_TIMEOUT;
```

这段代码的意思是：

- 只要当前不是 host link（即 PMP 下游 fanout link），
- 且错误 mask 中有 `AC_ERR_TIMEOUT`，
- 就把 `AC_ERR_TIMEOUT` 写进 `ap->link.eh_context.i.err_mask`，也就是 **host link 的 EH context**。

这是“单盘问题扩大”的第一处关键放大点。

### 4.4 第 4 步：host link 最后做 autopsy，也被加上 RESET

`ata_eh_autopsy()` 在完成所有 fanout link 的 autopsy 后，会特意最后再对 host link 做一次 autopsy：

```c
/* drivers/ata/libata-eh.c:2089-2093 */
/* Autopsy of fanout ports can affect host link autopsy.
 * Perform host link autopsy last.
 */
if (sata_pmp_attached(ap))
        ata_eh_link_autopsy(&ap->link);
```

此时 host link 的 `eh_context.i.err_mask` 已经被下游 timeout 污染；并且 `ap->pflags` 还带着 `ATA_PFLAG_FROZEN`。在 host link 的 `ata_eh_link_autopsy()` 中：

```c
/* drivers/ata/libata-eh.c:2014-2017（同样代码再次执行） */
if (ap->pflags & ATA_PFLAG_FROZEN ||
    all_err_mask & (AC_ERR_HSM | AC_ERR_TIMEOUT))
        ehc->i.action |= ATA_EH_RESET;
```

于是：

- 即使 host↔PMP 链路上没有自己的 failed qc；
- 即使 host link 的 SError 完全正常；
- 只要下游 timeout 被传播过来，且端口处于 FROZEN，host link 的 `eh_context.i.action` 也会带上 `ATA_EH_RESET`。

到这里，“下游某端口需要恢复”已经被升级成“host/PMP 链路需要 reset”。

### 4.5 第 5 步：恢复 PMP，复位 HBA↔PMP 链路

`sata_pmp_eh_recover()` 调用 `sata_pmp_eh_recover_pmp()`：

```c
/* drivers/ata/libata-pmp.c:981-985 */
rc = sata_pmp_eh_recover_pmp(ap, ops->prereset, ops->softreset,
                             ops->hardreset, ops->postreset);
if (rc)
        goto pmp_fail;
```

`pmp_ehc` 就是 `ap->link.eh_context`。因为它现在带 `ATA_EH_RESET`：

```c
/* drivers/ata/libata-pmp.c:792-801 */
if (ehc->i.action & ATA_EH_RESET) {
        struct ata_link *tlink;

        /* reset */
        rc = ata_eh_reset(link, 0, prereset, softreset, hardreset,
                          postreset);
        if (rc) {
                ata_link_err(link, "failed to reset PMP, giving up\n");
                goto fail;
        }
        ...
}
```

这里的 `link = &ap->link`，即 HBA↔PMP 的 host link。`ata_eh_reset()` 内部会优先选择 hardreset：

```c
/* drivers/ata/libata-eh.c:2526-2535 */
/* prefer hardreset */
reset = NULL;
ehc->i.action &= ~ATA_EH_RESET;
if (hardreset) {
        reset = hardreset;
        ehc->i.action |= ATA_EH_HARDRESET;
} else if (softreset) {
        reset = softreset;
        ehc->i.action |= ATA_EH_SOFTRESET;
}
```

对 AHCI 来说，host link 的 `hardreset` 是 `ahci_hardreset()`：

- `ahci_do_hardreset()` 会停止 HBA engine；
- 调用 `sata_link_hardreset()`，通过 PxSCTL 发出 COMRESET，复位 HBA↔PMP 上游链路；
- 重新启动 engine；
- `ata_eh_reset()` 在 reset 完成后解冻端口（`libata-eh.c:2696-2698`）。

注意：**这一步复位的是 host↔PMP 链路，不是某个下游 fanout link。** 下游盘还没开始单独恢复，但全量恢复的扳机已经扣下。

### 4.6 第 6 步：PMP reset 后，所有 fanout link 被打上 RESET

紧接着，在 `sata_pmp_eh_recover_pmp()` 的同一个 `if` 分支中：

```c
/* drivers/ata/libata-pmp.c:803-809 */
/* PMP is reset, SErrors cannot be trusted, scan all */
ata_for_each_link(tlink, ap, EDGE) {
        struct ata_eh_context *ehc = &tlink->eh_context;

        ehc->i.probe_mask |= ATA_ALL_DEVICES;
        ehc->i.action |= ATA_EH_RESET;
}
```

这里的 `EDGE` 在 PMP 已挂载时就是 **所有 PMP 下游 fanout link**。这段代码无条件地对每一个下游端口：

- 设置 `probe_mask |= ATA_ALL_DEVICES`，要求重新探测所有设备；
- 设置 `action |= ATA_EH_RESET`，要求链路复位。

**注意：这段逻辑没有区分“出错端口”和“正常端口”。** 只要 PMP 执行了 reset，所有 fanout link 都按“SError 不再可信”处理。

### 4.7 第 7 步：所有下游盘逐个 reset / revalidate / probe

随后 `sata_pmp_eh_recover()` 对下游 fanout link 调用通用的 `ata_eh_recover()`：

```c
/* drivers/ata/libata-pmp.c:1008-1012 */
/* recover links */
rc = ata_eh_recover(ap, ops->pmp_prereset, ops->pmp_softreset,
                    ops->pmp_hardreset, ops->pmp_postreset, &link);
if (rc)
        goto link_fail;
```

`ata_eh_recover()` 的复位循环在 `libata-eh.c:3610-3623`：

```c
/* reset */
ata_for_each_link(link, ap, EDGE) {
        struct ata_eh_context *ehc = &link->eh_context;

        if (!(ehc->i.action & ATA_EH_RESET))
                continue;

        rc = ata_eh_reset(link, ata_link_nr_vacant(link),
                          prereset, softreset, hardreset, postreset);
        if (rc) {
                ata_link_err(link, "reset failed, giving up\n");
                goto out;
        }
}
```

由于第 6 步已经把每个 EDGE link 都标上了 `ATA_EH_RESET`，这里每个下游盘都会执行 `ata_eh_reset()`，然后进入 `ata_eh_revalidate_and_attach()`：

- 对已有正常盘：重新 IDENTIFY / revalidate、重新配置传输模式、调度 SCSI rescan；
- 对被 reset 过的设备：可能产生 UNIT ATTENTION、命令重试、超时/日志；
- 对坏盘：反复 reset 超时，进一步拉长 EH。

单端口 fanout link 的 reset 方法由 PMP ops 提供。以 AHCI 为例：

- `sata_pmp_port_ops` 中 `pmp_hardreset = sata_std_hardreset`（`libata-pmp.c:16-22`）；
- AHCI 自己的 `pmp_softreset = ahci_softreset`（`libahci.c:146`）；
- `ata_eh_reset()` 优先走 `pmp_hardreset`；
- `sata_std_hardreset()` → `sata_link_hardreset()` → `sata_scr_write/read()` → 对 fanout link 会走 `sata_pmp_scr_write/read()`，即通过 `ATA_CMD_PMP_WRITE` / `ATA_CMD_PMP_READ` 访问 PMP 的 PSCR 寄存器。

在 CBS 模式下，这些 PMP 内部命令与普通 I/O 一样要共享 host 端口串行执行，因此整个 EH 过程会持续较长时间。

### 4.8 第 8 步：重试与升级机制进一步放大影响

`ata_eh_reset()` 有一套较长的重试超时表（`libata-eh.c:81-87`）：

```c
static const unsigned long ata_eh_reset_timeouts[] = {
        10000,  /* most drives spin up by 10sec */
        10000,  /* > 99% working drives spin up before 20sec */
        35000,  /* give > 30 secs of idleness for outlier devices */
         5000,  /* and sweet one last chance */
        ULONG_MAX, /* > 1 min has elapsed, give up */
};
```

如果 fanout link 的 SCR 不可访问，`ata_eh_reset()` 会把错误升级为 `-ERESTART`：

```c
/* drivers/ata/libata-eh.c:2787-2791 */
fail:
        /* if SCR isn't accessible on a fan-out port, PMP needs to be reset */
        if (!ata_is_host_link(link) &&
            sata_scr_read(link, SCR_STATUS, &sstatus))
                rc = -ERESTART;
```

另有一处注释直接说明了为什么需要连同 PMP 一起 reset：

```c
/* drivers/ata/libata-eh.c:2819-2822 */
/*
 * While disks spinup behind PMP, some controllers fail sending SRST.
 * They need to be reset - as well as the PMP - before retrying.
 */
```

在 `sata_pmp_eh_recover()` 中，下游恢复失败会走 `link_fail`：

```c
/* drivers/ata/libata-pmp.c:1082-1086 */
link_fail:
        if (sata_pmp_handle_link_fail(link, link_tries)) {
                pmp_ehc->i.action |= ATA_EH_RESET;
                goto retry;
        }
```

- `ATA_EH_PMP_LINK_TRIES = 3`；
- 重试后仍失败，最终还会落入 `pmp_fail`，最多按 `ATA_EH_PMP_TRIES = 5` 反复复位 PMP；
- 最后可能 `sata_pmp_detach()` + `ata_dev_disable()` 放弃整个 PMP。

如果坏盘/坏链路一直不能让 EH 快速结束，同 PMP 下的其他盘就会持续被冻结、反复 reset、反复 revalidate，阵列层可能看到多块成员盘同时超时/掉线。

---

## 5. 为什么“一颗盘”会影响到“一整列”

可以把原因归纳为 5 个层层叠加的因素：

| 层次 | 机制 | 结果 |
|---|---|---|
| 1. 硬件拓扑 | PMP 下所有盘共享一个 `ata_port` / `Scsi_Host` | 端口级操作天然覆盖所有盘 |
| 2. 超时入口 | `__ata_port_freeze(ap)` 冻结整个端口 | 所有盘 I/O 被阻塞，EH 等待整个端口恢复 |
| 3. 错误传播 | `ap->link.eh_context.i.err_mask |= AC_ERR_TIMEOUT` | 下游单盘 timeout 变成 host link 的 timeout |
| 4. host link RESET | host link 最后 autopsy 看到 timeout / FROZEN，也设置 `ATA_EH_RESET` | 触发 `sata_pmp_eh_recover_pmp()` 复位 PMP |
| 5. 全量扫描 | PMP reset 后 `probe_mask |= ATA_ALL_DEVICES`、`action |= ATA_EH_RESET` 遍历所有 EDGE link | 所有正常盘也被 reset / revalidate / probe |

其中第 3～5 层是可以通过内核补丁拆掉的；第 1～2 层是 PMP 共享端口架构决定的，只要还用同一个 PMP/同一个 host 端口，EH 期间其他盘至少会被阻塞一段时间。

---

## 6. 为什么上游要这样设计

从代码注释和现有恢复逻辑看，上游并不是“忘了处理单盘隔离”，而是**优先保证状态确定性**，在信息不足时选择保守的全 PMP reset：

### 6.1 timeout 本身信息不足

命令超时只能说明“这个 qc 在预期时间内没有返回”，但无法仅凭超时可靠区分：

- 盘自身卡死 / 介质响应慢；
- fanout 端口 PHY/链路异常；
- PMP 内部命令通道卡死；
- HBA 与 PMP 之间的上游链路异常；
- 控制器/固件状态机卡死。

如果只 reset 一个 fanout 端口，而实际上 PMP 已经挂死或上游链路异常，后续 PMP READ/WRITE 命令很可能继续超时，甚至产生误判/数据风险。因此最保守做法是先复位 PMP，把整个 PMP 状态机拉回已知状态。

### 6.2 PMP reset 后 SError 不可信

`libata-pmp.c:803` 的注释直接写出设计依据：

> `/* PMP is reset, SErrors cannot be trusted, scan all */`

PMP 复位后，各下游端口的 SError 寄存器内容可能已经不可靠，因此需要重新 probe 所有端口，不能直接相信复位前的错误记录。

### 6.3 部分 PMP 的 SRST/异常行为不可靠

`libata-pmp.c` 里有大量针对不同 PMP 型号的 quirk（`sata_pmp_quirks()`，约 `libata-pmp.c:378-490`），例如：

- 某些 Silicon Image PMP：SRST 超时、class 报告不可靠、部分端口不响应 SRST；
- 某些 JMicron PMP：SRST/classify 会超时；
- 某些 Marvell PMP：SEMB 端口永远不回 SRST。

另外 `libata-eh.c:2819-2822` 也说明：有些控制器在 PMP 后面盘 spinup 时发 SRST 会失败，需要同时 reset controller 和 PMP 再重试。对上游来说，做“只复位单个 fanout link”的优化必须考虑这些历史 quirk，风险较高。

### 6.4 共享端口上“全部冻结 / 全部恢复”模型简单且安全

libata 的 EH 状态机以 `ata_port` 为恢复和冻结单位：

- freeze 时整个端口停住，避免 IRQ/完成路径操作未知状态；
- host link 一旦进入 reset，就顺带把 PMP 下游所有 link 标成 reset/probe；
- 下游恢复全部结束后 `ata_eh_finish()` 再统一重试/完成 qc。

这是一个**偏保守但容易证明安全**的模型：失败时可能牺牲可用性（影响其他盘），但较少出现“状态未知还继续放行 I/O”的问题。

### 6.5 结论：设计取舍，而非简单 bug

因此更准确的定性是：

- 从“单盘故障隔离/可用性”角度看，这确实是一个问题；
- 从上游保守 EH 语义看，这是有意的防御性设计；
- 5.10.276 以及对照到的主线代码都保留该逻辑，所以简单升级内核不能自动解决；
- 想要更好的隔离性，需要在不破坏兜底恢复的前提下做定向优化（见 [02-targeted-fix-design.md](02-targeted-fix-design.md)）。

---

## 7. 现场日志与现象识别

### 7.1 典型日志形态（示意）

不同 HBA/端口号/命令会不同，但这类问题的日志通常长这样：

```text
# 下游某颗盘先报超时 / frozen
ata1.00: exception Emask 0x0 SAct 0x0 SErr 0x0 action 0x6 frozen
ata1.00: failed command: READ FPDMA QUEUED
ata1.00: cmd 60/08:00:00:00:00/00:00:00:00:00/40 tag 0 ncq dma 4096 in
         res 40/00:00:00:00:00/00:00:00:00:00/00 Emask 0x4 (timeout)

# 随后出现 host↔PMP 链路的 hard reset（PMP 已挂载时 host link 常打印为 .15）
ata1.15: hard resetting link
ata1.15: SATA link up ...

# PMP reset 后，其他 fanout 端口也被逐个 reset/revalidate
ata1.00: hard resetting link
ata1.01: hard resetting link
ata1.02: hard resetting link
ata1.03: hard resetting link
```

> 说明：`.15` 来自 `SATA_PMP_CTRL_PORT`，PMP 挂载时 host link 的 `link->pmp` 为 15，`ata_link_printk()` 会打印 `ataX.15`；下游 fanout port 打印为 `ataX.00`、`ataX.01`……具体编号以实际拓扑为准。上面只是日志“形态示意”，不是某次真实硬件测试的原始日志。

### 7.2 可观察到的“整列受影响”信号

- 一个盘报 `timeout` / `frozen` / `failed command`；
- 紧接着出现 **host link 的 `hard resetting link` / `COMRESET`**；
- 然后同一 PMP 下其他正常端口也出现 `hard resetting link` / `revalidating` / 重新探测；
- 其他盘虽然之前没有错误，但也出现短暂 I/O stall、SCSI error、日志刷屏；
- 如果坏盘反复无法恢复，会看到多轮 reset 重试，甚至 `failed to recover PMP after 5 tries`、`disabling`、`detaching`。

### 7.3 现场收集命令

```bash
# 查看 ATA 端口与链路拓扑
ls -l /sys/class/ata_port/
ls -l /sys/class/ata_link/
ls -l /sys/class/ata_device/

# 抓取 libata/PMP 关键日志
dmesg -T | grep -E 'ata[0-9]+(\.[0-9]+)?:|PMP|SError|Emask'

# 查看块设备与 SCSI 设备对应关系
lsscsi -v 2>/dev/null || lsblk -S
```

如果日志中同时看到“下游单盘 timeout/frozen” + “host link (.15) reset” + “其他 fanout port 全部 reset”，就基本可以确认命中本文分析路径。

---

## 8. 影响评估

### 8.1 对阵列/业务的影响

- **短时影响：**
  - 整个 PMP 端口被 freeze；
  - 同 PMP 下所有盘 I/O 停顿；
  - 正常盘即使没坏，也可能因命令超时/EH 出现错误返回。
- **放大影响：**
  - 正常盘也被 reset / revalidate / probe，可能触发 SCSI rescan、UNIT ATTENTION、上层重试；
  - 若多块盘属于同一 RAID/文件系统，阵列层可能同时看到多块成员盘异常，增加降级/踢盘风险。
- **长尾影响：**
  - `ata_eh_reset_timeouts[]` 单次复位最长可到 10s/10s/35s/5s 级别；
  - 坏盘反复失败会走多轮 `link_fail` / `pmp_fail`，EH 可能持续数十秒甚至更久；
  - 期间整个 PMP 下的业务盘都被阻塞。

### 8.2 是否会导致数据错误？

本文关注的是“异常盘超时导致 EH 扩大”，不是数据通路静默损坏。但风险在于：

- 正常盘被一起 reset 会中断其 in-flight I/O；
- 上层可能看到多盘同时错误/超时，极端情况下导致 RAID 多盘掉线；
- 若不修复，只能依赖上层重试/冗余和硬件拆分来保证可用性。

---

## 9. 本章小结

1. **现象真实存在**：5.10.276 中，下游 fanout link 的 `AC_ERR_TIMEOUT` 会被传播到 host link，host link 因 timeout / FROZEN 带上 `ATA_EH_RESET`，触发 PMP reset；PMP reset 后所有 EDGE link 被设置为 `ATA_ALL_DEVICES + ATA_EH_RESET`，于是所有盘一起 reset/revalidate/probe。
2. **关键代码位置：**
   - 超时标记与冻结：`libata-eh.c:617-638`
   - 下游 timeout 传播：`libata-eh.c:2031-2033`
   - host link 最后 autopsy：`libata-eh.c:2089-2093`，以及 `libata-eh.c:2015-2017`
   - PMP reset 分支：`libata-pmp.c:792-801`
   - 全端口打标：`libata-pmp.c:803-809`
   - 下游逐 link 恢复：`libata-pmp.c:1009-1010`、`libata-eh.c:3610-3623`
   - 失败升级：`libata-eh.c:2787-2791`、`libata-pmp.c:1082-1109`
3. **上游设计原因**：timeout 信息不足、PMP 状态/SError 不可信、历史 PMP quirk 多、共享端口统一 freeze/reset 模型简单安全，因此选择保守全 PMP reset。
4. **可改进点**：在 host/PMP 仍健康时，仅恢复出错 fanout link；任何不确定/失败场景再回退全 PMP reset。这需要谨慎处理 host 端口解冻与控制器清理，具体方案见 [02-targeted-fix-design.md](02-targeted-fix-design.md)。
