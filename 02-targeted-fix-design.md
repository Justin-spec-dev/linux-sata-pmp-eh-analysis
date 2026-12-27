# 02 定向补丁方案：PMP 单 fanout link 超时只恢复单链路

> **目标内核：** Linux 5.10.276  
> **目标场景：** AHCI HBA + SATA PMP，PMP 下挂多颗盘；其中一颗盘命令超时，其他盘正常  
> **方案性质：** 定向优化补丁（非主线既有功能），第一版建议仅对 AHCI opt-in，失败自动回退原全 PMP reset  
> **结论：** 技术上可行，属于中等复杂度、错误路径敏感型改动；建议先在真实硬件上以开关形式验证，再考虑扩大范围。

---

## 1. 目标与非目标

### 1.1 目标

当 PMP 下某个 fanout link 超时，但满足以下条件时：

- host link 自身没有错误（没有 host link failed qc、没有 host SError/protocol/internal 错误、没有 SCR 读取失败、没有 hotplug/BAD_PMP 等）；
- PMP 本身仍能响应（GSCR/PSCR 访问正常）；
- HBA 控制器可以安全清理挂死命令并解冻端口；

则恢复流程应当：

1. 冻结整个端口后，先清理 HBA 上挂死的命令并解冻；
2. 只对出错的 fanout link 执行 reset / revalidate / probe；
3. **不 reset PMP host link**；
4. **不给正常 fanout link 设置 `ATA_EH_RESET` / `ATA_ALL_DEVICES`**；
5. 其他正常盘不被 reset、不被 revalidate、不被重新探测。

### 1.2 非目标 / 明确限制

- 不能消除共享端口在 EH 期间的阻塞：EH 期间其他盘仍可能被冻结/等待，只是不会被 reset/revalidate；
- 不能解决“故障盘导致 PMP 本身挂死”的情况：PMP READ/WRITE 命令都超时时，仍然必须回退全 PMP reset；
- 第一版不追求支持所有 HBA 驱动，也不追求复杂 FBS 并发场景的完美隔离；
- 不能替代硬件拓扑隔离：要求完全零影响时仍应使用独立 HBA 端口或 SAS Expander。

---

## 2. 修复前后流程对比

![图 3 修复前后 EH 路径对比](images/fig3-before-after.svg)

### 2.1 原问题流程回顾

```text
下游 fanout link 超时
→ 整个 ata_port freeze
→ 出错 fanout link 标记 RESET
→ timeout 被传播到 host link err_mask
→ host link 最后 autopsy 也带上 ATA_EH_RESET
→ sata_pmp_eh_recover_pmp() reset HBA↔PMP 链路
→ 对所有 EDGE link 设置 ATA_ALL_DEVICES + ATA_EH_RESET
→ 所有下游盘一起 reset / revalidate / probe
```

### 2.2 修复后目标流程

```text
下游 fanout link 超时
→ 整个 ata_port freeze
→ 仅出错 fanout link 标记 RESET；host link 只记录“下游超时”标记，不污染 err_mask
→ host link 无自身错误 → 不要求 host link reset
→ 清理 HBA engine 挂死命令（AHCI: ahci_kick_engine）+ 解冻端口
→ PMP quick revalidate 确认 PMP 仍可访问
→ 只对出错 fanout link 做 reset / revalidate
→ 正常盘保持原样，不被 reset / revalidate / probe
```

---

## 3. 总体设计

### 3.1 核心不变量

补丁必须满足以下不变量：

1. **下游 timeout 默认不等于 host/PMP 故障。**
   - 下游 fanout link 仍需要恢复；
   - 但不能无条件把 `AC_ERR_TIMEOUT` 写成 host link 的错误并触发 PMP reset。
2. **host/PMP 是否 reset 必须基于 host 自身错误判断。**
   - host link failed qc、host SError 异常、SCR 读取失败、hotplug/BAD_PMP、PMP 内部命令失败等，仍然走原全 PMP reset。
3. **任何快速路径都必须有明确的失败回退。**
   - HBA 清理失败、PMP quick revalidate 失败、fanout link 恢复失败、SCR/PSCR 访问失败，都回退原全 PMP reset。
4. **正常 fanout link 不被打标。**
   - 只有原 `eh_context` 中已有错误的 fanout link 才带 `ATA_EH_RESET`。
5. **端口冻结状态必须有配对的解冻。**
   - 快速路径清理完 HBA 后必须 `ata_eh_thaw_port(ap)`；
   - 后续失败进入原 host reset 路径时，由 `ata_eh_reset()` 自己处理 freeze/thaw。

### 3.2 三个组成部件

| 部件 | 作用 |
|---|---|
| 新标志 `ATA_EHI_PMP_DOWNSTREAM_TIMEOUT` | 在 host link `eh_context.i.flags` 中记录“存在下游 fanout timeout”，替代把 `AC_ERR_TIMEOUT` 写入 host `err_mask` |
| 新可选回调 `ops->pmp_host_recover(ap)` | 由 HBA 驱动提供“不清 PMP、只清理 host 控制器挂死命令”的能力；AHCI 用 `ahci_kick_engine()` 实现 |
| 复用现有 `sata_pmp_eh_recover()` / `ata_eh_reset()` 逻辑 | 快速路径失败时自动落入原 `pmp_fail` / `link_fail` 全 PMP reset 兜底 |

---

## 4. 详细改动方案

### 4.1 `include/linux/libata.h`：增加标志和可选回调

#### 新增 EH flag

在 `ata_eh_info->flags` 的空闲位中新增：

```c
/* include/linux/libata.h，ata_eh_info->flags 区域 */
ATA_EHI_PMP_DOWNSTREAM_TIMEOUT = (1 << 5), /* PMP 下游 fanout link 发生 timeout */
```

> 现有 `ATA_EHI_*` 中 bit 5 未被占用（bit 0 hotplug、bit 2 no_autopsy、bit 3 quiet、bit 4 no_recovery、bit 16+ 为 did_reset 等）。

#### 新增可选 port op

在 `struct ata_port_operations` 的 PMP 相关字段附近增加：

```c
/* include/linux/libata.h */
int (*pmp_host_recover)(struct ata_port *ap);
```

语义：

- 可选回调；
- 仅在 `sata_pmp_eh_recover()` 判断可以走快速路径时调用；
- 作用：**在不复位 PMP 的前提下**清理 HBA 上挂死的命令/engine 状态，使后续 PMP 内部命令可用；
- 返回 `0` 表示成功，非 0 表示失败并回退全 PMP reset；
- 未实现该回调的驱动保持原有行为（回退全 PMP reset）。

---

### 4.2 `drivers/ata/libata-eh.c`：autopsy 不再把下游 timeout 直接污染 host link

#### 改动 A：传播方式改为记录 flag

原代码 `libata-eh.c:2031-2033`：

```c
/* propagate timeout to host link */
if ((all_err_mask & AC_ERR_TIMEOUT) && !ata_is_host_link(link))
        ap->link.eh_context.i.err_mask |= AC_ERR_TIMEOUT;
```

改为：

```c
/* 记录下游 timeout，不在 host err_mask 中冒充 host 自身错误 */
if ((all_err_mask & AC_ERR_TIMEOUT) && !ata_is_host_link(link))
        ap->link.eh_context.i.flags |= ATA_EHI_PMP_DOWNSTREAM_TIMEOUT;
```

变化点：

- 保留“host link 知道下游发生过 timeout”的信息，用于后续决策/日志；
- 不再让 `ata_eh_link_autopsy(&ap->link)` 把下游 timeout 当作 host 自身 `err_mask`。

#### 改动 B：host link 的 frozen 触发条件加快速路径判断

原代码 `libata-eh.c:2014-2017`：

```c
/* enforce default EH actions */
if (ap->pflags & ATA_PFLAG_FROZEN ||
    all_err_mask & (AC_ERR_HSM | AC_ERR_TIMEOUT))
        ehc->i.action |= ATA_EH_RESET;
```

建议改为概念上如下逻辑（实际提交需整理变量命名）：

```c
bool pmp_host = sata_pmp_attached(ap) && ata_is_host_link(link);
bool pmp_fast_possible = pmp_host &&
                         (ehc->i.flags & ATA_EHI_PMP_DOWNSTREAM_TIMEOUT) &&
                         !ehc->i.dev; /* host link 没有自己的 failed qc */

/* enforce default EH actions */
if ((ap->pflags & ATA_PFLAG_FROZEN && !pmp_fast_possible) ||
    (all_err_mask & (AC_ERR_HSM | AC_ERR_TIMEOUT)))
        ehc->i.action |= ATA_EH_RESET;
```

需要保证的边界：

- **host link 自己有 failed qc**：`ehc->i.dev` 非空，`pmp_fast_possible == false`，仍然 reset host；
- **host SCR 读取失败**：前面 `libata-eh.c:1949-1953` 已经设置 `action |= ATA_EH_RESET` / `err_mask |= AC_ERR_OTHER`，不受这里影响；
- **host SError 异常**：前面 `ata_eh_analyze_serror()` 已设置 `action`，仍 reset host；
- **host hotplug / BAD_PMP**：`action` 已由驱动/中断路径设置，仍 reset host；
- **只有下游 timeout 且 host link 自身干净**：`pmp_fast_possible == true`，不再因 `ATA_PFLAG_FROZEN` 给 host link 加 `ATA_EH_RESET`。

> 注意：这里只是不让 host link 自动带 RESET，真正的快速路径还需要在 `sata_pmp_eh_recover()` 中确认 HBA 可以清理并解冻端口；如果清理失败，会重新给 host link 加 RESET 回退。

---

### 4.3 `drivers/ata/libata-pmp.c`：增加快速恢复决策和回退

#### 改动 A：在 `sata_pmp_eh_recover()` 进入 recover_pmp 前处理 host 状态

位置：`drivers/ata/libata-pmp.c:942-1012`，重点在 `retry:` 标签之后、调用 `sata_pmp_eh_recover_pmp()` 之前。

伪代码：

```c
 retry:
        /* PMP attached? */
        if (!sata_pmp_attached(ap)) {
                ...
        }

        /*
         * 快速路径：
         *  - host link 自身没有错误，只是下游 fanout link timeout；
         *  - 端口被 timeout 路径 freeze，需要先清理 HBA 命令并解冻；
         *  - 如果驱动没有 pmp_host_recover，或清理失败，则回退全 PMP reset。
         */
        if ((pmp_ehc->i.flags & ATA_EHI_PMP_DOWNSTREAM_TIMEOUT) &&
            !(pmp_ehc->i.action & ATA_EH_RESET)) {
                if (ap->pflags & ATA_PFLAG_FROZEN) {
                        if (!ops->pmp_host_recover ||
                            ops->pmp_host_recover(ap)) {
                                pmp_ehc->i.action |= ATA_EH_RESET;
                        } else {
                                ata_eh_thaw_port(ap);
                        }
                }
        }

        /* recover pmp */
        rc = sata_pmp_eh_recover_pmp(ap, ops->prereset, ops->softreset,
                                     ops->hardreset, ops->postreset);
        if (rc)
                goto pmp_fail;
```

关键点：

- 如果 `pmp_ehc->i.action` 已经有 `ATA_EH_RESET`（host 自身错误 / hotplug / 驱动设置），**完全不走快速路径**；
- 快速路径成功清理后立即解冻端口，这样 `sata_pmp_eh_recover_pmp()` 里的 `sata_pmp_revalidate_quick()` 才能通过 `ata_exec_internal()` 发 PMP READ 命令；
- 如果驱动没有 `pmp_host_recover` 回调，直接给 `pmp_ehc->i.action` 加 `ATA_EH_RESET`，保持原全 PMP reset 行为；
- 如果 `pmp_host_recover` 返回失败（例如 AHCI 没有 CLO、engine 停不下来），同样回退全 PMP reset。

#### 改动 B：快速路径下 `sata_pmp_eh_recover_pmp()` 不 reset PMP

`pmp_ehc->i.action` 没有 `ATA_EH_RESET` 时，`sata_pmp_eh_recover_pmp()` 本来就不会进入 PMP reset 分支（`libata-pmp.c:792-809`），而是执行：

```c
/* libata-pmp.c:812-818 */
if (ehc->i.action & ATA_EH_REVALIDATE)
        rc = sata_pmp_revalidate(dev, ehc->classes[0]);
else
        rc = sata_pmp_revalidate_quick(dev);
```

`sata_pmp_revalidate_quick()` 会读取 PMP GSCR PROD_ID，验证 PMP 仍然可访问：

- 成功：返回 0，清除 `ehc->i.flags = 0`（`libata-pmp.c:847-848`），继续走只恢复 fanout link 的路径；
- 失败：`sata_pmp_eh_recover_pmp()` 会走 `tries` 重试并设置 `ehc->i.action |= ATA_EH_RESET; goto retry;`，下一次重试时 `pmp_ehc->i.action` 带 RESET，自动回到原全 PMP reset 路径。

#### 改动 C：后续 `ata_eh_recover()` 只恢复出错 fanout link

快速路径成功后，`sata_pmp_eh_recover()` 继续调用：

```c
/* libata-pmp.c:1009-1010 */
rc = ata_eh_recover(ap, ops->pmp_prereset, ops->pmp_softreset,
                    ops->pmp_hardreset, ops->pmp_postreset, &link);
```

因为：

- PMP reset 分支没有执行，第 6 步的批量打标（`libata-pmp.c:804-809`）没有发生；
- 只有原来出错的 fanout link 在 `eh_context.i.action` 中带 `ATA_EH_RESET`；
- 其他健康 fanout link 的 `action` 为 0；

所以 `ata_eh_recover()` 的 reset 循环（`libata-eh.c:3611-3623`）只会 reset 出错 fanout link，正常 link 在 “the rest” 循环中不会触发 revalidate/probe（`ata_eh_revalidate_and_attach()` 的 per-dev action 为 0）。

#### 改动 D：失败升级策略

保留现有兜底：

- fanout link reset 失败 → `ata_eh_recover()` 返回错误 → `link_fail`：
  - `sata_pmp_handle_link_fail()` 若还有重试次数，设置 `pmp_ehc->i.action |= ATA_EH_RESET; goto retry;` → 全 PMP reset；
  - 若 link 已被 disable，继续走 `pmp_fail` 重试 PMP reset，最多 `ATA_EH_PMP_TRIES = 5` 次后 detach PMP。
- 后续可做第二阶段优化：如果确认 PMP 本身健康而只是单个 fanout link 彻底坏了，可以在 disable 该 link 后不再复位 PMP；但第一版建议先保留原兜底，降低风险。

---

### 4.4 `drivers/ata/libahci.c`：实现 AHCI 的 host recover 回调

#### 新增回调实现

建议实现：

```c
static int ahci_pmp_host_recover(struct ata_port *ap)
{
        struct ahci_port_priv *pp = ap->private_data;
        int rc;

        /*
         * FBS 场景第一版策略：
         *  - 如果 FBS 已开启，先关闭 FBS，避免多端口并发在途命令；
         *  - 关不掉则返回错误，回退全 PMP reset；
         *  - 清理完成后，ahci_error_handler() 末尾已有重新开启 FBS 的逻辑。
         */
        if (pp->fbs_enabled) {
                ahci_disable_fbs(ap);
                if (pp->fbs_enabled)
                        return -EIO;
                pp->fbs_last_dev = -1;
        }

        /*
         * 只清理 HBA engine / CLO / 重启 engine，
         * 不写 PxSCTL.DET，不对 host↔PMP 链路发 COMRESET。
         */
        rc = ahci_kick_engine(ap);
        if (rc)
                return rc;

        return 0;
}
```

在 `ahci_ops` 中注册：

```c
struct ata_port_operations ahci_ops = {
        ...
        .pmp_softreset         = ahci_softreset,
        .pmp_host_recover      = ahci_pmp_host_recover,
        .error_handler         = ahci_error_handler,
        ...
};
```

#### 为什么用 `ahci_kick_engine()`

`ahci_kick_engine()`（`drivers/ata/libahci.c:1324-1367`）本来就被 `ahci_do_softreset()` 用于软复位前清理挂死/繁忙的 engine：

```c
int ahci_kick_engine(struct ata_port *ap)
{
        ...
        /* stop engine */
        rc = hpriv->stop_engine(ap);
        ...
        /* need to do CLO? always do CLO if PMP is attached (AHCI-1.3 9.2) */
        busy = status & (ATA_BUSY | ATA_DRQ);
        if (!busy && !sata_pmp_attached(ap)) {
                rc = 0;
                goto out_restart;
        }

        if (!(hpriv->cap & HOST_CAP_CLO)) {
                rc = -EOPNOTSUPP;
                goto out_restart;
        }

        /* perform CLO */
        ...
        /* restart engine */
 out_restart:
        hpriv->start_engine(ap);
        return rc;
}
```

它的优点：

- 对挂载 PMP 的端口会强制执行 CLO（Command List Override），用于清掉卡住的命令列表/状态；
- 只操作 HBA engine，不会发 COMRESET，不会复位 PMP；
- 如果控制器不支持 CLO 或 stop engine 失败，返回错误，正好让上层回退全 PMP reset。

#### FBS 注意事项

- `ahci_pmp_attach()` 会自动尝试打开 FBS（`ahci_enable_fbs()`）；
- FBS 打开时多个 fanout 端口可能有并发在途命令，EH 清理 HBA engine 时可能影响其他端口的在途命令；
- 第一版推荐两种可选策略：
  1. **保守策略（推荐默认）**：如果 `pp->fbs_enabled`，直接返回 `-EIO`，回退原全 PMP reset；或提供模块参数在启动时禁用 FBS，然后再启用快速路径；
  2. **积极策略**：在 host recover 中先 `ahci_disable_fbs()` 再 `ahci_kick_engine()`，接受其他端口在途命令被中止，等主要路径验证稳定后再评估。
- `ahci_error_handler()` 末尾已经有恢复 FBS 的代码（`libahci.c:2099-2110`）：

```c
if (sata_pmp_attached(ap) && ata_dev_enabled(ap->link.device)) {
        struct ahci_port_priv *pp = ap->private_data;

        if (pp->fbs_supported && !pp->fbs_enabled)
                ahci_enable_fbs(ap);
}
```

如果快速路径关闭了 FBS，这里会自动恢复。

---

## 5. 修复后的完整恢复流程

![图 4 定向补丁恢复决策流程](images/fig4-fix-decision.svg)

### 5.1 正常快速路径（理想路径）

1. 下游盘命令超时：
   - `ata_scsi_cmd_error_handler()` 标记 `AC_ERR_TIMEOUT` / `ATA_QCFLAG_FAILED`；
   - `__ata_port_freeze(ap)` 冻结整个 `ata_port`。
2. `ata_eh_autopsy()`：
   - 遍历 PMP fanout link；
   - 出错 fanout link 因 timeout 设置 `ATA_EH_RESET`；
   - 不再把 `AC_ERR_TIMEOUT` 写进 host `err_mask`，只在 host `eh_context.i.flags` 设置 `ATA_EHI_PMP_DOWNSTREAM_TIMEOUT`；
   - host link 最后做 autopsy：没有自身错误，且快速路径标志存在，不因 `ATA_PFLAG_FROZEN` 被加 `ATA_EH_RESET`。
3. `sata_pmp_eh_recover()`：
   - 判断 `ATA_EHI_PMP_DOWNSTREAM_TIMEOUT` 且 `pmp_ehc->i.action` 无 `ATA_EH_RESET`；
   - 端口处于 frozen，调用 `ahci_pmp_host_recover()` → `ahci_kick_engine()` 清 HBA 挂死命令；
   - 成功后 `ata_eh_thaw_port(ap)` 解冻端口。
4. `sata_pmp_eh_recover_pmp()`：
   - 没有 `ATA_EH_RESET`，跳过 PMP host reset；
   - 执行 `sata_pmp_revalidate_quick()` 读取 PMP GSCR PROD_ID，确认 PMP 仍可访问；
   - 成功后清除 `eh_context.i.flags`。
5. `ata_eh_recover(ap, pmp_* ops...)`：
   - 只有出错 fanout link 带 `ATA_EH_RESET`，只对它执行 `ata_eh_reset()` / revalidate / probe；
   - 正常 fanout link 的 `action == 0`，不 reset、不 revalidate。
6. `ata_eh_finish()`：
   - 重试或完成出错盘的 failed qc；
   - 整个 EH 结束，端口正常服务。
7. `ahci_error_handler()` 末尾：
   - 如果快速路径关闭过 FBS，且 PMP 仍然存在，则恢复 FBS。

### 5.2 回退路径（异常/不确定）

以下任一情况触发原全 PMP reset：

| 触发条件 | 触发位置 | 结果 |
|---|---|---|
| host link 自己有 failed qc（例如 PMP 设备自身命令超时） | `ata_eh_link_autopsy()` `ehc->i.dev != NULL` | `ATA_EH_RESET` 照常设置 |
| host SError 异常 / host SCR 读取失败 | `ata_eh_analyze_serror()` 等 | `ATA_EH_RESET` 已设置，不走快速路径 |
| host hotplug / BAD_PMP / host bus error | AHCI 中断/EH 入口 | `ATA_EH_RESET` 已设置，不走快速路径 |
| HBA 驱动没有 `pmp_host_recover` 回调 | `sata_pmp_eh_recover()` | `pmp_ehc->i.action |= ATA_EH_RESET` |
| `pmp_host_recover()` 失败（如无 CLO、engine 停不下来、FBS 关不掉） | `sata_pmp_eh_recover()` | 设置 `ATA_EH_RESET`，走原分支 |
| `sata_pmp_revalidate_quick()` 失败（PMP 不响应） | `sata_pmp_eh_recover_pmp()` | `ehc->i.action |= ATA_EH_RESET; goto retry` |
| 出错 fanout link reset 失败（SCR/PSCR 不可访问等） | `ata_eh_reset()` → `-ERESTART` → `link_fail` | `pmp_ehc->i.action |= ATA_EH_RESET; goto retry` |
| PMP 多次恢复失败 | `pmp_fail` / `ATA_EH_PMP_TRIES` | 按原逻辑 detach/disable PMP |

### 5.3 原问题链条如何被逐环拆掉

| 原问题环节 | 修复后行为 |
|---|---|
| 下游 timeout 写入 host `err_mask` | 改为只设置 `ATA_EHI_PMP_DOWNSTREAM_TIMEOUT`，不再污染 host 错误 mask |
| host link 因 timeout + FROZEN 被加 `ATA_EH_RESET` | host link 无自身错误时不再因 frozen 自动 reset |
| `sata_pmp_eh_recover_pmp()` 复位 PMP | `pmp_ehc->i.action` 无 RESET，跳过 PMP reset，只做 quick revalidate |
| `/* PMP is reset, SErrors cannot be trusted, scan all */` 批量打标 | 该分支不执行，不再给所有 EDGE link 设置 `ATA_ALL_DEVICES + ATA_EH_RESET` |
| `ata_eh_recover()` 逐个 reset 所有下游盘 | 只有出错 fanout link 的 `action` 带 RESET，只恢复单链路 |
| 正常盘被 revalidate/probe | 正常盘 `action == 0`，不 reset、不 revalidate、不 probe |

---

## 6. 修复效果与残余影响

### 6.1 能解决什么

- 正常盘不再被 reset / revalidate / probe；
- 不会因为一个盘的 timeout 触发 host link COMRESET 和全 PMP reset；
- 阵列层不会同时看到同一 PMP 下多块成员盘被 reset/重扫；
- 坏盘自身仍会被恢复；若坏盘彻底不可恢复，则按原逻辑 disable/detach。

### 6.2 仍然存在什么

| 残余影响 | 说明 | 是否可进一步优化 |
|---|---|---|
| EH 期间共享端口阻塞 | freeze 仍是端口级，其他盘 I/O 会停顿 | 架构限制，软件补丁无法彻底消除；FBS 下并发也受 EH 串行化影响 |
| 坏 fanout link 复位耗时 | 若坏盘链路 reset 需要重试，按 `ata_eh_reset_timeouts[]` 可达 10s/10s/35s/5s，期间其他盘仍被阻塞 | 可做第二阶段：给 fanout fast path 更短超时/快速 offline 策略，但需谨慎评估误判 |
| PMP/固件挂死 | PMP READ/WRITE 本身超时，软件无法只恢复单端口 | 回退全 PMP reset；硬件/固件选型问题 |
| FBS 在途命令 | 清理 HBA engine 可能影响其他端口在途命令 | 第一版保守回退或关闭 FBS；后续再做 FBS 安全排空 |

### 6.3 与“完全隔离”的差距

- 如果业务要求“同一 PMP 下一颗盘故障，其他盘完全零延迟、零命令影响”，仅靠内核 EH 补丁做不到；
- 必须从硬件拓扑上拆分：独立 AHCI 端口、独立 HBA 控制器、或具备按 PHY 隔离能力的 SAS Expander 方案。

---

## 7. 可行性与工作量评估

### 7.1 有利条件

1. **libata 本身按 link 建模：**
   - `ap->pmp_link[]`、每 link 独立 `eh_context`、独立 `action`；
   - 非 timeout 的单盘错误目前已经只 reset 对应 fanout link，说明“按 link 恢复”是现有架构支持的方向。
2. **per-PMP-link reset ops 已经存在：**
   - `pmp_prereset` / `pmp_softreset` / `pmp_hardreset` / `pmp_postreset`。
3. **AHCI 已有 engine 清理函数：**
   - `ahci_kick_engine()` 支持 stop engine + CLO + start engine，且专门处理 PMP attached 时必做 CLO。
4. **失败升级链路已经存在：**
   - `sata_pmp_revalidate_quick()` 失败、fanout SCR 失败 `-ERESTART`、`link_fail`/`pmp_fail` 都可以作为兜底。
5. **改动范围集中：**
   - 只涉及 `include/linux/libata.h`、`drivers/ata/libata-eh.c`、`drivers/ata/libata-pmp.c`、`drivers/ata/libahci.c` 四个文件，第一版不需要改 SCSI 中层。

### 7.2 主要风险

| 风险 | 等级 | 说明 | 缓解措施 |
|---|---|---|---|
| HBA 清理不彻底导致命令状态错乱 | 高 | 只 thaw 不清理 engine 会残留 PxCI/命令槽 | 使用 `ahci_kick_engine()`，失败立即回退全 PMP reset |
| FBS 并发在途命令 | 高 | 清理 engine 可能中止其他端口在途命令 | 第一版 FBS 开启时保守回退，或默认关闭 FBS 后再验证 |
| 驱动差异 | 中高 | 不是所有 HBA 都有安全清理回调 | 回调 opt-in；未实现驱动保持原逻辑 |
| PMP 固件/型号 quirk | 中高 | 个别 PMP 单端口 PSCR 操作本身不可靠 | quick revalidate + 原 `pmp_fail` 兜底；针对型号做白/黑名单 |
| 错误路径回归 | 高 | 错误恢复代码难覆盖，测试成本高 | 真实 PMP 硬件 + 故障注入 + 回退场景测试 + 开关默认关闭 |
| 维护成本 | 中 | 主线无此优化，5.10 已 EOL | 作为下游补丁维护，加版本/开关/文档 |

### 7.3 可行性结论

| 维度 | 评估 |
|---|---|
| 方案可行性 | **高**（逻辑上与现有 per-link 架构一致，AHCI 有现成 engine 清理基础） |
| 第一版范围 | **AHCI + PMP + 非 FBS 或保守处理 FBS，opt-in + 失败回退** |
| 代码规模预估 | 约 100～200 行（含注释/日志/开关），集中在 4 个文件 |
| 原型时间 | 约 1～2 人日可出可编译原型（取决于环境） |
| 稳定验证时间 | 约 1～2 周（依赖真实 PMP/坏盘注入/回归环境） |
| 上生产建议 | 默认关闭，按 HBA/PMP 型号白名单开启，保留完整 fallback 和日志 |

---

## 8. 分阶段实施建议

### 阶段 1：MVP 原型（只做最安全路径）

- 只支持 AHCI；
- 只处理“下游 fanout timeout + host link 自身无错误 + 端口 frozen”；
- 增加 `ATA_EHI_PMP_DOWNSTREAM_TIMEOUT` 与 `pmp_host_recover` 回调；
- 使用 `ahci_kick_engine()` 清理 HBA，成功后 thaw；
- PMP quick revalidate 成功则只 reset 出错 fanout link；
- 其他任何异常自动回退原全 PMP reset；
- 增加明确日志：
  - `PMP fast recovery: skip host reset, recover only fanout port N`
  - `PMP fast recovery failed (...), fallback to full PMP reset`

### 阶段 2：完善失败处理与被隔离盘策略

- 单盘恢复失败后，确认 PMP 仍健康时，只 disable/detach 该 fanout link，避免反复触发全 PMP reset；
- 评估 `sata_pmp_eh_handle_disabled_links()` 对已 disable link 的处理，避免坏盘每次 EH 都被再次 hardreset 拉长延迟；
- 评估给单 fanout link 设置更短的 fast-path 重试预算（需防止误判好盘）。

### 阶段 3：FBS 与其他 HBA 驱动

- FBS：设计安全的排空/中止策略，或在需要强隔离的场景默认关闭 FBS；
- `sata_mv` / `sata_sil24` 等驱动按需实现 `pmp_host_recover`；
- 上游社区化评估：整理 patch 与测试数据，确认是否适合做成可选 quirk/策略。

---

## 9. 测试与验收方案

### 9.1 测试环境

- 真实 AHCI HBA + 带多下游端口的 SATA PMP（至少 2 颗盘，最好 4 颗）；
- 一颗可控故障盘，或临时故障注入模块/补丁：让指定 fanout link 上某个 SCSI/ATA 命令超时；
- 同 PMP 下正常盘持续跑 fio/顺序读写，记录错误与延迟；
- 准备可回退测试：模拟 PMP 不响应、PSCR 读失败、HBA 清理失败。

### 9.2 关键用例

| 用例 | 操作 | 期望结果 |
|---|---|---|
| 单盘 timeout 快速路径 | 对 fanout port 1 注入命令超时，port 0/2 持续 I/O | 仅 `ataX.01` reset/revalidate；无 host link `ataX.15` hard reset；`ataX.00/.02` 无 reset/probe；正常盘无 SCSI error、不换盘符 |
| host link 自身错误 | 注入 host link qc timeout / BAD_PMP / SError | 走原全 PMP reset，不回退快速路径 |
| HBA 清理失败 | 模拟 `ahci_kick_engine` 失败 / 无 CLO | 自动设置 `ATA_EH_RESET` 回退全 PMP reset |
| PMP quick revalidate 失败 | 模拟 PMP READ/GSCR 读取超时 | 自动回退全 PMP reset |
| fanout PSCR 读取失败 | 模拟出错 fanout link `sata_scr_read()` 失败 | `ata_eh_reset()` 返回 `-ERESTART` → 回退全 PMP reset |
| FBS 开关 | FBS on/off 分别跑单盘 timeout | 按第一版策略：FBS 不安全时回退全 PMP reset；关闭 FBS 或支持安全清理时走快速路径 |
| 连续/交替超时 | port 1、port 2 交替注入超时 | 每次只恢复对应 link，不累积影响其他盘，无死锁 |
| PMP 完全挂死 | 断开 PMP 上游/模拟 PMP 无响应 | 最终按原逻辑尝试恢复/disable/detach PMP，不长时间卡死 |
| 阵列并发 | mdadm/业务 I/O + 故障注入 | 正常盘不因 reset 掉线；业务可感知短暂 stall，但无错误/降级扩大 |
| 恢复后状态 | 检查 sysfs/dmesg | 端口已 thaw；FBS（若支持）恢复；无 `EH pending after 5 tries` |

### 9.3 验收标准（建议）

1. 正常快路径场景下：
   - 同 PMP 其他正常 fanout link 的 EH reset 次数 = 0；
   - 其他正常盘 SCSI error 次数 = 0；
   - dmesg 无 host link（`.15`）`hard resetting link` / COMRESET；
   - 只有出错 fanout link 出现 reset/revalidate 日志。
2. 所有回退用例：
   - 必须回到原全 PMP reset 行为；
   - 无死锁、无永久 frozen、无 EH 无限循环；
   - 最终端口可用或按原逻辑 disable/detach。
3. 压力测试：
   - 连续多轮故障注入不出现内存/引用计数/锁问题；
   - 与模块卸载、系统 suspend/resume、热插拔组合无回归。

---

## 10. 备选方案对比

| 方案 | 隔离效果 | 成本 | 风险 | 适用场景 |
|---|---|---|---|---|
| 硬件拆分：独立 HBA 端口 / 多控制器 / SAS Expander | 最好，接近零相互影响 | 硬件成本 | 低 | 对可用性要求高、阵列关键业务 |
| 本文定向补丁 | 中高：正常盘不被 reset/revalidate，但 EH 期间仍可能 stall | 中：需定制和维护内核补丁 | 中高：错误路径需充分验证 | 硬件无法改、已有 PMP 且能接受一定验证成本 |
| 简单升级内核 | 无改善 | 低 | 低 | 不适用：主线仍保留全 PMP reset 逻辑 |
| 调大 SCSI timeout | 仅减少误超时概率，不改变 EH 行为 | 低 | 坏盘检测更慢 | 仅作临时缓解 |
| 监控/提前下线坏盘 | 减少触发概率，无法避免首次故障影响 | 低 | 依赖预测准确性 | 所有方案的辅助措施 |

---

## 11. 结论

- **可以做定向补丁**，本质是让 libata EH 在“下游单盘 timeout、host/PMP 仍健康”的情况下只恢复失败 fanout link，而不是把 timeout 升级成全 PMP reset。
- **关键难点不是删两行传播代码，而是：**
  1. 正确区分 host 自身错误和下游 timeout；
  2. 在不复位 PMP 的前提下安全清理 HBA 挂死命令并解冻端口（AHCI 可用 `ahci_kick_engine()`）；
  3. 任何不确定场景都能回退原全 PMP reset；
  4. FBS 等并发场景第一版要保守处理。
- **收益：** 正常盘不再被 reset/revalidate/probe，避免单盘超时扩大为整列受影响。
- **边界：** 共享端口 EH 期间的停顿仍在；真正完全隔离仍需硬件拓扑拆分。建议把本补丁作为无法改硬件时的软件缓解方案，并以开关/白名单方式渐进上线。
