# 一次 B 盘读超时：原版与补丁版的完整时序

[单页图 PDF](04-eh-timing.pdf) · [四盘模拟日志](tests/four-disk.log) · [KUnit 模拟端口](tests/compare-eh.c) · [对照脚本](tests/compare-eh.py) · [补丁说明](03-implementation.md) · [项目首页](README.md)

**结论：四盘模拟验证了有条件缩小复位范围。** 在模拟控制器保证原命令已安全终止的情况下，健康盘复位数从 3 降为 0。装上补丁但保持默认参数，或平台无法作出保证，仍复位上行和四条下行。两条路径都会暂停同一 SCSI 主机的普通新 I/O。尚无实机证据说明阵列延迟或掉盘率降低。

**这个结果证明了：** 在给定前提下，补丁的局部准入、超时传播限制、只复位 B、重新验证和失败升级到标准恢复的软件路径按设计工作。
**这个结果没有证明：** 通用 AHCI 可实际使用该路径；SCSI 整组停发消失；新的读请求不会再次触发 EH；阵列延迟、掉盘率或数据完整性得到改善。它也不能代替芯片手册结论和实机故障注入。

![原始路径、局部成功、失败回退与读重试限制的位置](figures/eh-timing.svg)

## 1. 从命令发出到 SCSI 重新派发

图中 A、B、C、D 对应 `.00`、`.01`、`.02`、`.03`，上行用 PMP 控制口 `.15` 表示。只讨论 B 的普通读到期且中止未成功、进入 EH 时仍有一个活动命令的情形。时间从上往下，箭头没有固定时长。图中合并表示健康盘，逐盘执行的真实回调次序见下一节。

```mermaid
sequenceDiagram
    participant Q as 应用与阵列
    participant S as SCSI 主机
    participant E as libata EH
    participant P as AHCI 与 PMP 上行 .15
    participant B as B .01
    participant A as 健康盘 A、C、D
    Q->>S: 提交 B 盘读
    S->>P: 派发 ATA 读命令
    P->>B: B 未按时完成
    S->>S: 超时未能中止，进入 SHOST_RECOVERY
    Q->>S: 新请求即使只涉及健康盘也要等待
    Note over S,A: 同一主机普通新 I/O 停发，已发命令仍可能完成
    S->>E: EH 接管，确认 B 的命令仍活动
    E->>P: 冻结共享端口，屏蔽中断
    alt 原版、补丁默认或局部条件不满足
        E->>E: 冻结下读取下行 SCR 失败，超时传播到上行
        E->>P: 复位 .15，解冻并验证 PMP，要求全扫
        E->>P: 暂停 NOTIFY
        E->>A: 复位 .00
        E->>B: 复位 .01
        E->>A: 依次复位 .02、.03
        E->>E: 逐盘 IDENTIFY 和设置传输模式
        E->>P: 恢复通知并检查新事件
    else 开启局部恢复且平台证明旧 DMA 和迟到 FIS 受控
        E->>P: 锁内复核后解冻，允许内部管理命令
        E->>P: 核对 PMP 身份、通知与所有链路状态
        E->>E: 错误分析保留 B 的 RESET，不上报这次纯超时
        E->>P: 暂停 NOTIFY
        E->>B: 仅尝试一次，必要时追加 SRST
        alt B 成功且复核通过
            E->>B: IDENTIFY，设置传输模式
            E->>P: 恢复通知，再次核对通路
            Note over A: 健康盘无复位，但新 I/O 仍在等待
        else 局部复位失败
            E->>P: 重新冻结，明确请求上行复位
            E->>E: 进入上面的标准路径，重新验证全部盘
        end
    end
    E->>E: 有条件限制读重试，ata_eh_finish 统一收尾
    E-->>S: 原命令进入完成队列
    S->>S: 按重试资格重排或报告失败，退出 EH
    S->>A: 重新派发健康盘普通 I/O
    A-->>Q: 所需成员完成后阵列请求才可能完成
```

**关键时点是 `ata_eh_autopsy()` 之前。** 冻结时 PMP 下行 SError 读取会失败，即使只删掉向上复制 `TIMEOUT` 的语句，健康盘仍会获得复位请求。补丁先要求控制器能终止旧命令，再允许内部命令，确认管理通路正常后才对这一次纯超时作例外。上行一旦真的复位，仍执行原版全扫规则。

## 2. 同一套四盘模拟端口的对照结果

Linux 5.10.276，x86_64，GCC 15.2，QEMU 10.2.1 TCG。两个内核分别使用原版 EH 和 [5 份候选补丁](patches/)，编入相同的额外测试文件。共启动 5 次，每次 3 个 KUnit 用例、4 轮模拟超时。以下是其中有代表性的轮次。`H` 表示硬复位回调，`S` 表示软复位回调。为覆盖追加 SRST 的情况，模拟在线链路的硬复位返回 `-EAGAIN`，软复位返回成功。注入的首次 B 盘失败返回 `-EIO`。

| 场景 | 硬复位目标，按发生顺序 | H / S | 重新识别的盘 | 日志 |
|---|---|---:|---|---|
| 原版 | `.15 → .00 → .01 → .02 → .03` | 5 / 5 | A B C D | [6–42](tests/four-disk.log#L6-L42) |
| 补丁默认 | 同原版 | 5 / 5 | A B C D | [164–200](tests/four-disk.log#L164-L200) |
| 仅限重试，第二次超时 | 同原版 | 5 / 5 | A B C D | [359–395](tests/four-disk.log#L359-L395) |
| 开启局部恢复，模拟平台拒绝 | 同原版 | 5 / 5 | A B C D | [480–517](tests/four-disk.log#L480-L517) |
| 开启局部恢复，模拟平台保证安全 | `.01` | 1 / 1 | B | [557–575](tests/four-disk.log#L557-L575) |
| B 第一次复位失败，随后标准恢复成功 | `.01 失败 → .15 → .00 → .01 → .02 → .03` | 6 / 5 | A B C D | [577–618](tests/four-disk.log#L577-L618) |

`reset=800f` 的置位位置为 15、0、1、2、3；`reset=0002` 只有第 1 位。`completed=1` 表示原始 ATA 命令的完成回调只执行一次。原始错误 `err=4` 仍是 `AC_ERR_TIMEOUT`，不能据此认定业务读已成功。

**读重试是另一项策略。** 同一模拟设备连续两轮超时，第二轮输入 `retries=1, allowed=5`。原版[保留 1/5](tests/four-disk.log#L43-L79)，只开 `pmp_limit_read_retry` 时[变为 5/5](tests/four-disk.log#L359-L395)，该读不再有剩余 SCSI 重试额度。两轮全量恢复都已发生。两开关都打开、局部路径在改动硬件前被拒时，重试限制仍独立生效（`both` 的 `repeat` 轮为 [5/5](tests/four-disk.log#L665-L702)）；若局部路径已操作硬件后失败，[0004 会清除本轮的 repeat 判断](patches/0004-local-recovery.patch#L333-L356)，避免在硬件状态有疑点时提前报告读错误。新请求仍可再次触发 EH，提前报错也可能导致阵列降级。

## 3. 哪些是模拟结果，哪些需要实机证据

- **实际运行的内核代码：** 从 `ata_scsi_cmd_error_handler()` 接收模拟的超时队列，到 `ata_scsi_port_error_handler()` 调用 `sata_pmp_error_handler()`，再到 `ata_eh_finish()`。模拟 `end_eh` 截取完成队列，避免把构造的请求交给真实 SCSI 设备。日志的 `AB` 行由测试回调打印。
- **按源码说明的部分：** 计时器到期、中止、[SCSI 停发](https://github.com/gregkh/linux/blob/v5.10.276/drivers/scsi/scsi_lib.c#L1357-L1364)、[重试或上报](https://github.com/gregkh/linux/blob/v5.10.276/drivers/scsi/scsi_error.c#L2107-L2134)与[恢复派发](https://github.com/gregkh/linux/blob/v5.10.276/drivers/scsi/scsi_error.c#L2243-L2258)。测试没有真的等待磁盘超时，也没有执行阵列读写。
- **硬件边界：** 控制器、PMP 寄存器、硬软复位、设备识别和模式设置使用模拟回调。`mock_fence=granted` 是测试输入。通用 AHCI 的 `pmp_fence_read` 仍为空。仿真无法证明 DMA 停止、迟到 FIS 受控、物理 COMRESET 次数、停顿时长、掉盘率或数据完整性。局部失败后还要全量恢复，最坏情况可能更慢。
- **实机判据：** 在可丢弃数据的台架上对同一故障做对照，既要查 `.15/.00/.02/.03` 的复位次数，也要在健康盘持续有负载时测派发空窗、完成间隔与阵列 P99，核对成员在线状态、数据校验及新错误。具体见[验收设计](02-recovery.md)。

## 4. 复测四盘对照

在本目录用 Bash 运行。需要干净的相邻 Linux 5.10.276 源码树、内核构建工具、Git、Python 3 和 QEMU。以下只改两份新建副本，不安装内核。额外的四盘模拟测试只供 QEMU 使用。

```bash
set -eu
here=$PWD
work=$(mktemp -d)
for flavor in base new; do
    src="$work/$flavor"
    out="$work/obj-$flavor"
    cp -a ../linux-5.10.276 "$src"
    if [ "$flavor" = new ]; then
        for file in "$here"/patches/000*.patch; do
            git -C "$src" apply --whitespace=error "$file"
        done
    fi
    cp tests/compare-eh.c "$src/drivers/ata/"
    echo 'libata-y += compare-eh.o' >> "$src/drivers/ata/Makefile"
    if [ "$flavor" = new ]; then
        echo 'CFLAGS_compare-eh.o += -DPMP_CANDIDATE' >> "$src/drivers/ata/Makefile"
    fi
    make -C "$src" O="$out" tinyconfig
    "$src/scripts/config" --file "$out/.config" -e 64BIT -e PRINTK -e PCI \
        -e BLOCK -e SCSI -e BLK_DEV_SD -e ATA -e SATA_PMP -e SATA_AHCI \
        -e KALLSYMS -e TTY -e SERIAL_8250 -e SERIAL_8250_CONSOLE -e KUNIT \
        -e KERNEL_GZIP -d KERNEL_XZ -e HIGH_RES_TIMERS -d SATA_PMP_KUNIT_TEST
    make -C "$src" O="$out" olddefconfig
    make -C "$src" O="$out" -j8 bzImage
done
python3 tests/compare-eh.py "$work/obj-base/arch/x86/boot/bzImage" \
    "$work/obj-new/arch/x86/boot/bzImage" --out "$work/four-disk.log"
```
