# Linux 5.10.276：PMP 单盘读超时的 C 实现与复测

[项目首页](README.md) · [故障分析](01-incident.md) · [设计与实机验收](02-recovery.md) · [完整补丁](patches/) · [KUnit 输出](tests/kunit.tap)

**这组补丁在普通 AHCI 机器上能做什么？** 可以记录原始超时和复位回调，也可以选择提前结束同一设备上已经重试过的读请求。首次超时仍可能复位整个 PMP。只有平台驱动能保证旧 DMA 和迟到完成不再影响任何命令槽时，才允许走局部恢复。

**当前没有任何真实控制器获准进入局部恢复。** 本次用 KUnit 模拟控制器、PMP 和两块盘，运行内核的错误分析、内部管理命令、复位循环、重新验证和完成路径。12 项测试通过。实机安全性、阵列 I/O 和延迟收益均待验证。

## 1. 补丁顺序与行为边界

按编号顺序应用。每个文件都是含上下文的 Git 补丁，`-` 标出原代码，`+` 标出新代码。只想采集现场证据时，可单独应用 0001。

| 文件 | 改动及入口 | 默认行为 |
|---|---|---|
| [0001 · 追踪](patches/0001-trace-pmp-eh.patch) | `libata-eh.c`、`libata-pmp.c`、`include/trace/events/libata.h`、`include/linux/libata.h` | 增加 `libata:ata_pmp_eh`，按需打开 trace |
| [0002 · 重试限制](patches/0002-limit-read-retry.patch) | 在 SCSI 确认超时时保留来源，按 `ata_device` 记录时间，恢复后决定读重试 | 只记账，`pmp_limit_read_retry=0` |
| [0003 · AHCI 检查](patches/0003-ahci-fence.patch) | `libahci.c`、`ahci.h`、`include/linux/libata.h` 增加检查及平台回调 | 平台回调为空，拒绝提前解冻 |
| [0004 · 单链路恢复](patches/0004-local-recovery.patch) | `libata-pmp.c` 准入与回退，`libata-eh.c` 控制传播和局部重试，两个 libata 头文件声明接口及状态 | `pmp_local_read=0`，保留原恢复顺序 |
| [0005 · KUnit](patches/0005-kunit.patch) | `Kconfig` 和 `libata-pmp-test.c`，通过同一编译单元测试内部函数 | `CONFIG_SATA_PMP_KUNIT_TEST` 默认关闭，要求内建 ATA 和 KUnit |

通用 SCSI 派发、写入、FLUSH、非 PMP 端口和原有的上行复位后全量扫描规则保持原样。结构体布局有变，需用同一份源码和配置重编依赖模块，禁止与原内核二进制模块混用。

## 2. 在哪里识别超时，怎样避免重试过度

[原始代码](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L604-L638)在 `ap->lock` 下查找仍活动且尚未失败的 QC，标记 `AC_ERR_TIMEOUT` 和 `ATA_QCFLAG_FAILED`。fast-drain 也可能设置超时位。仅依据最后的错误掩码，无法判定哪条命令先超时。

[新增来源标记](patches/0002-limit-read-retry.patch#L14-L48)只在 SCSI 工作队列有一条命令、原 QC 无其他错误、端口此前没有冻结或待处理 EH 时设置。冻结动作保留。在 `sata_pmp_error_handler()` 进入错误分析之前，[`pmp_single_read()`](patches/0002-limit-read-retry.patch#L86-L151) 再核对：

- 本轮第一次处理，只有一个活动链路、一个活动槽；内置命令、fast-drain 连带失败和多条 NCQ 命令都不进入。
- 请求为 `REQ_OP_READ`，CDB 是 `READ_6/10/16`，ATA 指令是 `READ DMA`、`READ DMA EXT` 或 `READ FPDMA QUEUED`，方向为 `DMA_FROM_DEVICE`。
- 已绑定的 SCSI 设备一致，所有链路的 EH 快照和新事件均无额外错误或动作。多条命令一起超时仍有追踪记录，策略跳过本轮。

每个设备保存上次符合条件的 `ktime_get_boottime_ns()` 时间。相邻两次间隔 **≤ 60 秒**算重复；这包括 EH 耗时和系统休眠时间。设备禁用、重新初始化、PMP 重新挂接或本次恢复复核失败时清除。普通 IDENTIFY 成功不会清除。该状态只覆盖当前设备对象的生命周期，不提供持久设备身份或阵列授权。

原版 [`ata_eh_finish()`](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L3778-L3810) 按 `ATA_QCFLAG_RETRY` 分支。本次保留此函数，先在恢复成功后执行[状态复核和重试判断](patches/0002-limit-read-retry.patch#L162-L195)：

```c
static bool pmp_end_read_retry(struct ata_queued_cmd *qc, bool repeat, bool limit)
{
	if (!limit || !repeat || qc->scsicmd->retries <= 0 ||
	    qc->scsicmd->allowed <= qc->scsicmd->retries)
		return false;

	qc->flags &= ~ATA_QCFLAG_RETRY;
	return true;
}
```

例如，B 在 `t=0` 超时，恢复后同一读请求重试，`t=45s` 再超时。开关已打开、原请求仍有有限重试额度、本轮恢复成功且复核干净时，记录 `end_retry`，由 [`ata_eh_qc_complete()`](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-eh.c#L1180-L1185) 消耗剩余 SCSI 重试额度并按原错误完成。若第二次是全新读请求，`retries=0`，仍保留重试。设备时间窗可以涵盖不同请求，SCSI 已用重试次数也可能来自其他错误。

**代价：** 可能更早向上层报告读错误，阵列管理层可能据此降级。此策略不会缩短首次硬件清理，也不会阻止后续新读触发 EH。未实现自动隔离、重建或跨请求禁止派发。

## 3. 控制器先证明安全，才允许内部命令

[原版 `ahci_error_handler()`](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libahci.c#L2086-L2115) 对冻结端口直接进入 PMP EH。新路径增加两个 `ata_port_operations` 回调：`pmp_quiesce(qc)` 可在锁外睡眠，`pmp_ready(ap)` 在 `ap->lock` 下执行，只做非阻塞检查。

[AHCI 实现节选](patches/0003-ahci-fence.patch#L61-L114)：

```c
if (!hpriv->pmp_fence_read)
	return -EOPNOTSUPP;

spin_lock_irqsave(ap->lock, flags);
active = readl(port + PORT_CMD_ISSUE) | readl(port + PORT_SCR_ACT);
valid = qc->hw_tag < AHCI_MAX_CMDS && active == BIT(qc->hw_tag) &&
	(ap->pflags & ATA_PFLAG_FROZEN) && !(ap->pflags & ATA_PFLAG_EH_PENDING) &&
	!readl(port + PORT_IRQ_MASK) && ahci_pmp_state_ok(ap);
spin_unlock_irqrestore(ap->lock, flags);
if (!valid)
	return -EBUSY;
return hpriv->pmp_fence_read(qc);
```

检查包括 FBS 实际启用、支持 SNotification、上行在线、无 SError/通知/待处理中断、无 SDE/DEC，且 `PxCI | PxSACT` 只含目标硬件槽。完成后再要求引擎与 FIS 接收运行、CLO 清除、命令槽空、任务文件状态和中断掩码符合阶段要求。

**平台仍需实现的部分：** [`ahci_host_priv.pmp_fence_read`](patches/0003-ahci-fence.patch#L20-L30) 必须核对主控、PMP 与固件版本，依据芯片协议终止原传输，保证迟到的 FIS、完成和 DMA 不会作用于复用的槽。成功返回前恢复引擎与 FBS、保持中断屏蔽；保留 QC、DMA 映射和 EH 的完成权。失败时仍要允许标准复位。`-EOPNOTSUPP` 表示未操作硬件。禁止只返回成功，或仅用 `ahci_kick_engine()`、CLO、空槽快照作保证。

## 4. 只复位 B 的执行顺序

原版 [`sata_pmp_error_handler()`](https://github.com/gregkh/linux/blob/v5.10.276/drivers/ata/libata-pmp.c#L1122-L1128) 先运行 `ata_eh_autopsy()`。冻结时读取下行 PSCR 的内部命令会被拒绝，健康盘也会获得 `RESET`。等到 `recover()` 才解冻已经太晚。

1. **分析之前。** [检查拓扑及控制器](patches/0004-local-recovery.patch#L157-L271)。首版要求所有下行均接有 ATA 盘、启用 PMP 通知、主机与下行均为最大性能电源策略，并排除禁用、限制复位或强制设备类别的链路。平台成功后，锁内复核 QC、事件和控制器，随后按原 `thaw` 协议解冻。SCSI 此时仍停发。
2. **内部命令恢复之后。** 重读 GSCR，对比厂商、产品、版本、端口数和通知配置，核对 `GSCR_ERROR`、上行和下行的 `SCR_STATUS/ERROR`、`SCR_NOTIFICATION`。验证通过才把本轮目标写入 `ap->link.eh_context.pmp_local`。同型号 PMP 的物理身份仍须平台保证。
3. **保留通用错误分析。** [传播条件改动](patches/0004-local-recovery.patch#L58-L70)如下，仅当目标匹配、只有一个失败 QC 且错误为纯超时时，才免去向上复制。B 自己的错误和复位请求保留。

```diff
-	if ((all_err_mask & AC_ERR_TIMEOUT) && !ata_is_host_link(link))
+	if ((all_err_mask & AC_ERR_TIMEOUT) && !ata_is_host_link(link) &&
+	    (ap->link.eh_context.pmp_local != link ||
+	     all_err_mask != AC_ERR_TIMEOUT || nr_failed != 1))
         ap->link.eh_context.i.err_mask |= AC_ERR_TIMEOUT;
```

4. **只允许 B 有复位动作。** [复核各链路动作](patches/0004-local-recovery.patch#L273-L314)，临时关闭 NOTIFY，复用 `ata_eh_recover()`。局部模式将目标 `max_tries` 限为 1。一次尝试允许硬复位返回 `-EAGAIN` 后追加 SRST。复位须实际执行并识别 ATA 设备；身份、模式或链路检查失败就退出局部尝试。成功时恢复 NOTIFY 并复核通路。
5. **失败回退。** 入口不支持时维持原冻结流程；操作后失败则[重新冻结并追加上行复位](patches/0004-local-recovery.patch#L219-L229)。原路径负责重新配置 PMP、全量扫描和通知处理。下方函数不会统一清除健康盘的错误，也不直接完成原 QC。

```c
static void pmp_escalate(struct ata_queued_cmd *qc, int rc)
{
	struct ata_port *ap = qc->ap;
	struct ata_eh_context *host = &ap->link.eh_context;

	host->pmp_local = NULL;
	host->i.err_mask |= AC_ERR_TIMEOUT;
	host->i.action |= ATA_EH_RESET;
	ata_eh_freeze_port(ap);
	trace_ata_pmp_eh(qc->dev->link, "fallback", qc->tag, rc);
}
```

[调用者](patches/0004-local-recovery.patch#L319-L359)只做一次 autopsy，最后统一交给 `ata_eh_finish()`。局部准入被拒绝或局部恢复失败时，本轮不提前结束读重试。两项开关独立配置；在无适配的 AHCI 上测试重试限制时应保持 `pmp_local_read=0`。

## 5. 应用、编译与回滚

在本仓库根目录执行。以下例子假定旁边有干净的 `linux-5.10.276` 源码目录。需要 Git、Python 3、常规内核构建环境和 `qemu-system-x86_64`。在新建副本中操作，任何一步失败即停止。

```bash
set -eu
repo=$PWD
work=$(mktemp -d)
cp -a ../linux-5.10.276 "$work/src"
for patch in "$repo"/patches/000*.patch; do
    git -C "$work/src" apply --check --whitespace=error "$patch"
    git -C "$work/src" apply --whitespace=error "$patch"
done
make -C "$work/src" O="$work/obj" x86_64_defconfig
make -C "$work/src" O="$work/obj" -j8 drivers/ata/
python3 "$repo/tests/run-kunit.py" --source "$work/src" -j8
```

脚本单独生成 x86_64 `tinyconfig`，内建 ATA、PMP、AHCI、KUnit 和测试套件，编译 `bzImage`，在无磁盘的 QEMU TCG 中启动。收到 12 条用例结果和套件通过行后停止虚拟机，无需挂载根文件系统。已有测试镜像时可使用 `--kernel /path/to/bzImage`。

**开关。** `CONFIG_SATA_PMP=y` 时，内建 libata 可通过启动参数 `libata.pmp_limit_read_retry=1` 或 `libata.pmp_local_read=1` 单独试验。模块形式使用同名参数去掉 `libata.` 前缀。参数权限 `0444`，加载后只读。两个开关默认均为 0。要撤销内核行为变更，请重新引导至原内核及配套模块。不要在使用中的存储栈上热卸载 libata。回滚内核无法撤销已报告的 I/O 错误或阵列状态变化。

**撤销源码改动。** 若上面 5 份补丁均已应用，且没有在这些文件上继续开发，可以在同一 Bash 会话中倒序撤销。此步骤只影响测试源码副本。

```bash
for n in 5 4 3 2 1; do
    patch=("$repo"/patches/000"$n"-*.patch)
    git -C "$work/src" apply -R --check "${patch[0]}"
    git -C "$work/src" apply -R "${patch[0]}"
done
```

<a id="trace"></a>

## 6. 如何读实际日志

在有 tracefs 的测试内核上，使用独立 trace 实例记录，避免清空系统全局缓冲区。以下命令需 root 权限。只观测已有故障或在可丢弃数据的实验台上复现。

```bash
trace=/sys/kernel/tracing/instances/pmp-observe
mkdir "$trace"
echo 1 > "$trace/events/libata/ata_pmp_eh/enable"
# 观测期间保留此实例；采集结束后执行：
echo 0 > "$trace/events/libata/ata_pmp_eh/enable"
cat "$trace/trace" > pmp-eh.log
rmdir "$trace"
```

事件格式为 `ata<端口>.<PMP号> seq=<轮次> event=<名称> tag=<软件槽> rc=<返回值>`。按端口、时间和 `seq` 关联；`tag=-1` 表示链路或端口事件。`seq` 在已挂接 PMP 的 SCSI 命令错误处理入口递增，之前的 `fastdrain` 可能仍是前一个值。PMP 已拆离时 `recover_done` 的上行编号可能已回到 0。

| 事件 | 可得出的结论 |
|---|---|
| `scsi_timeout`、`fastdrain`、`frozen` | 区分原始超时、连带标记和冻结 |
| `single_read`、`repeat_read`、`end_retry` | 区分候选读、重复候选和实际终止重试；重复记录本身不会改变完成结果 |
| `local_denied`、`local_begin`、`fallback`、`local_done` | 准入拒绝、通路校验通过、升级、局部复核成功。准备阶段失败可同时记录 `fallback` 与 `local_denied` |
| `hardreset`、`softreset`、`disabled_hardreset` | 回调返回后记录。按目标去重得到复位范围；同一链路的硬复位和后续 SRST 分别计次 |
| `recover_done` | 软件恢复函数返回值；业务 I/O 结果、物理信号及耗时需要另测 |

## 7. 已验证与待验证

| 环境或用例 | 结果 |
|---|---|
| Linux 5.10.276 干净副本 | 5 份补丁顺序应用、逆序撤销、重新应用均成功；9 个相关路径分别核对原版与开发版，文件逐字节一致 |
| x86_64、GCC 15.2，`CONFIG_SATA_PMP=y/n` | 两种配置均完成 `drivers/ata/` 编译 |
| `CONFIG_ATA=m`、`CONFIG_SATA_AHCI=m`、`CONFIG_SATA_PMP=y` | 已生成 `libata.ko`、`libahci.ko`、`ahci.ko`，核对版本、依赖和参数；未加载模块 |
| QEMU 10.2.1 TCG、内建 KUnit | [12/12 通过](tests/kunit.tap)，[完整测试代码](patches/0005-kunit.patch) |

下表的次数来自模拟回调的计数器和端口位图。场景中有 A、B 两块盘；`.15` 是 PMP 控制口，`.00` 是健康盘 A，`.01` 是故障盘 B。

| KUnit 用例 | 实际验证的结果 |
|---|---|
| `pmp_frozen_test` | 无安全回调时，冻结导致 A 的 SCR 读取失败并追加 `RESET` 和 `probe_mask`。标准路径共 3 次硬复位，命中 `.15`、`.00`、`.01`，两块盘均重新识别，B 仍有重试资格 |
| `pmp_local_success_test` | 只对 `.01` 硬复位 1 次，IDENTIFY 和模式设置各 1 次，NOTIFY 恢复 |
| `pmp_followup_test` | 硬复位返回 `-EAGAIN`，追加 1 次 SRST，两个回调只命中 `.01` |
| `pmp_reset_error_test` | B 局部复位失败，重新冻结并请求上行复位；解除模拟故障后走完全量恢复。共 4 次硬复位，两盘均重新识别，NOTIFY 与重试资格保留 |
| `pmp_finish_test` | 从 SCSI 超时标记到 EH 完成队列，已重试请求耗尽额度，QC 只完成一次且活动位清零 |

其他 7 项覆盖超时来源、60 秒边界、挂起事件、控制器复核、PMP 身份、健康盘新错误和换盘。日志中的 `failed to read SCR`、`reset failed` 和身份不符是这些场景的预期输出。`ATA_EHI_QUIET` 可抑制部分复位日志，不能通过数 `hard resetting link` 行来推算复位次数。

两次从干净副本构建测试内核与模块时，GCC 15.2 在未修改的 `scripts/mod/modpost.c:857` 提示丢弃 `const` 限定符，构建成功。

测试直接调用 libata 的恢复函数，用模拟回调代替硬件。没有运行真实 AHCI MMIO、DMA、FIS、磁盘读写、完整 SCSI 重派发和阵列管理。接入具体平台前须核对芯片手册、固件和拓扑，并按[故障注入及验收表](02-recovery.md)逐项验证。
