// SPDX-License-Identifier: GPL-2.0-only
/* Four mock disks. Link only into a private, built-in libata test kernel. */
#include <linux/blkdev.h>
#include <linux/libata.h>
#include <scsi/scsi.h>
#include <scsi/scsi_cmnd.h>
#include <scsi/scsi_device.h>
#include <kunit/test.h>
#include "libata.h"

struct fixture {
	struct ata_port ap;
	struct ata_port_operations ops;
	struct ata_link links[4];
	struct scsi_device disks[4];
	struct scsi_cmnd cmd;
	struct request rq;
	u8 cdb[10];
	struct list_head done;
	bool accept, fail_once, fenced;
	u32 notify, mask, id_mask;
	int hard, soft, completed;
};

/* Observe driver callbacks even on links carrying ATA_EHI_QUIET. */
static void frozen(struct ata_port *ap)
{
	pr_info("AB freeze\n");
}

static void thawed(struct ata_port *ap)
{
	pr_info("AB thaw\n");
}

#ifdef PMP_CANDIDATE
static int fence(struct ata_queued_cmd *qc)
{
	struct fixture *f = qc->ap->private_data;

	pr_info("AB mock_fence=%s\n", f->accept ? "granted" : "denied");
	f->fenced = f->accept;
	return f->accept ? 0 : -EOPNOTSUPP;
}

static bool ready(struct ata_port *ap)
{
	struct fixture *f = ap->private_data;

	return f->fenced;
}
#endif

static int scr_get(struct ata_link *link, unsigned int reg, u32 *val)
{
	*val = reg == SCR_STATUS ? 3 : 0;
	return 0;
}

static int scr_set(struct ata_link *link, unsigned int reg, u32 val)
{
	return reg == SCR_NOTIFICATION ? 0 : -EINVAL;
}

static int host_power(struct ata_link *link, enum ata_lpm_policy policy,
		      unsigned int hints)
{
	return policy == ATA_LPM_MAX_POWER ? 0 : -EINVAL;
}

static enum ata_completion_errors prepare(struct ata_queued_cmd *qc)
{
	return 0;
}

static unsigned int issue(struct ata_queued_cmd *qc)
{
	if (!ata_tag_internal(qc->tag) ||
	    (qc->tf.command != ATA_CMD_PMP_READ && qc->tf.command != ATA_CMD_PMP_WRITE))
		return AC_ERR_SYSTEM;
	ata_qc_complete(qc);
	return 0;
}

static bool result(struct ata_queued_cmd *qc)
{
	struct fixture *f = qc->ap->private_data;
	struct ata_taskfile *tf = &qc->tf;
	u32 val = 0;

	if (tf->device == SATA_PMP_CTRL_PORT) {
		if (tf->feature == SATA_PMP_GSCR_FEAT_EN) {
			if (tf->command == ATA_CMD_PMP_WRITE) {
				f->notify = tf->nsect;
				pr_info("AB notify=%u\n", f->notify);
			}
			val = f->notify;
		} else {
			val = qc->dev->gscr[tf->feature];
		}
	} else if (tf->feature == SCR_STATUS) {
		val = 3;
	}
	qc->result_tf.nsect = val;
	qc->result_tf.lbal = val >> 8;
	qc->result_tf.lbam = val >> 16;
	qc->result_tf.lbah = val >> 24;
	return true;
}

static int hard(struct ata_link *link, unsigned int *classes, unsigned long deadline)
{
	struct fixture *f = link->ap->private_data;
	int rc = -EAGAIN; /* online: require a follow-up SRST */

	f->mask |= BIT(link->pmp);
	f->hard++;
	if (f->fenced && f->fail_once && link->pmp == 1) {
		f->fail_once = false;
		rc = -EIO;
	}
	pr_info("AB H.%02d rc=%d\n", link->pmp, rc);
	return rc;
}

static int soft(struct ata_link *link, unsigned int *classes, unsigned long deadline)
{
	struct fixture *f = link->ap->private_data;

	f->soft++;
	f->mask |= BIT(link->pmp);
	classes[0] = ata_is_host_link(link) ? ATA_DEV_PMP : ATA_DEV_ATA;
	pr_info("AB S.%02d rc=0\n", link->pmp);
	return 0;
}

static unsigned int identify(struct ata_device *dev, struct ata_taskfile *tf, u16 *id)
{
	struct fixture *f = dev->link->ap->private_data;

	f->id_mask |= BIT(dev->link->pmp);
	pr_info("AB ID.%02d\n", dev->link->pmp);
	memcpy(id, dev->id, sizeof(dev->id));
	swap_buf_le16(id, ATA_ID_WORDS);
	return 0;
}

static int set_transfer(struct ata_link *link, struct ata_device **failed)
{
	pr_info("AB mode.%02d\n", link->pmp);
	return 0;
}

static void rescan(struct work_struct *work)
{
}

static void completed(struct ata_queued_cmd *qc)
{
	struct fixture *f = qc->ap->private_data;

	f->completed++;
	pr_info("AB QC.%02d err=%x retry_flag=%d\n", qc->dev->link->pmp,
		qc->err_mask, !!(qc->flags & ATA_QCFLAG_RETRY));
	ata_qc_free(qc);
}

/* Stop at the done list. Never give synthetic requests to a real SCSI queue. */
static void end_eh(struct ata_port *ap)
{
	struct fixture *f = ap->private_data;

	list_splice_tail_init(&ap->eh_done_q, &f->done);
}

static int setup_port(struct kunit *test)
{
	struct fixture *f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	struct ata_port *ap;
	struct ata_device *pmp;
	int i;

	if (!f)
		return -ENOMEM;
	test->priv = f;
	ap = &f->ap;
	ap->host = kunit_kzalloc(test, sizeof(*ap->host), GFP_KERNEL);
	if (!ap->host)
		return -ENOMEM;
	spin_lock_init(&ap->host->lock);
	mutex_init(&ap->host->eh_mutex);
	ap->lock = &ap->host->lock;
	ap->private_data = f;
	ap->ops = &f->ops;
	f->ops.error_handler = sata_pmp_error_handler;
	f->ops.end_eh = end_eh;
#ifdef PMP_CANDIDATE
	f->ops.pmp_quiesce = fence;
	f->ops.pmp_ready = ready;
#endif
	f->ops.freeze = frozen;
	f->ops.thaw = thawed;
	f->ops.scr_read = scr_get;
	f->ops.scr_write = scr_set;
	f->ops.hardreset = hard;
	f->ops.softreset = soft;
	f->ops.qc_prep = prepare;
	f->ops.qc_issue = issue;
	f->ops.qc_fill_rtf = result;
	f->ops.pmp_hardreset = hard;
	f->ops.pmp_softreset = soft;
	f->ops.read_id = identify;
	f->ops.set_mode = set_transfer;
	f->ops.set_lpm = host_power;
	ata_sff_port_init(ap);
	INIT_LIST_HEAD(&ap->eh_done_q);
	INIT_LIST_HEAD(&f->done);
	init_waitqueue_head(&ap->eh_wait_q);
	timer_setup(&ap->fastdrain_timer, ata_eh_fastdrain_timerfn, 0);
	init_completion(&ap->park_req_pending);
	INIT_WORK(&ap->scsi_rescan_task, rescan);
	ap->flags = ATA_FLAG_SATA | ATA_FLAG_PMP | ATA_FLAG_AN;
	ap->target_lpm_policy = ATA_LPM_MAX_POWER;
	ata_link_init(ap, &ap->link, SATA_PMP_CTRL_PORT);
	ap->link.lpm_policy = ATA_LPM_MAX_POWER;
	ap->nr_pmp_links = ARRAY_SIZE(f->links);
	ap->pmp_link = f->links;
	pmp = ap->link.device;
	pmp->class = ATA_DEV_PMP;
	pmp->flags = ATA_DFLAG_AN;
	pmp->gscr[SATA_PMP_GSCR_PORT_INFO] = ap->nr_pmp_links;
	pmp->gscr[SATA_PMP_GSCR_ERROR_EN] = SERR_PHYRDY_CHG;
	pmp->gscr[SATA_PMP_GSCR_FEAT] = SATA_PMP_FEAT_NOTIFY;
	pmp->gscr[SATA_PMP_GSCR_FEAT_EN] = SATA_PMP_FEAT_NOTIFY;
	f->notify = SATA_PMP_FEAT_NOTIFY;
	for (i = 0; i < ap->nr_pmp_links; i++) {
		struct ata_device *dev = f->links[i].device;

		ata_link_init(ap, &f->links[i], i);
		f->links[i].lpm_policy = ATA_LPM_MAX_POWER;
		dev->class = ATA_DEV_ATA;
		dev->sdev = &f->disks[i];
		dev->id[ATA_ID_MAJOR_VER] = BIT(7);
		dev->id[ATA_ID_CAPABILITY] = BIT(9);
		dev->id[ATA_ID_LBA_CAPACITY] = 1024;
		dev->id[ATA_ID_SERNO] = 0x4130 + i;
		dev->n_sectors = 1024;
	}
	f->cdb[0] = READ_10;
	f->cdb[8] = 1;
	f->cmd.cmnd = f->cdb;
	f->cmd.request = &f->rq;
	f->cmd.device = &f->disks[1];
	f->cmd.allowed = 5;
	f->rq.cmd_flags = REQ_OP_READ;
	return 0;
}

static void teardown(struct kunit *test)
{
	struct fixture *f = test->priv;

	flush_work(&f->ap.scsi_rescan_task);
	del_timer_sync(&f->ap.fastdrain_timer);
}

static void read_timeout(struct kunit *test, const char *name, int retries)
{
	struct fixture *f = test->priv;
	struct ata_port *ap = &f->ap;
	struct ata_queued_cmd *qc;
	LIST_HEAD(queue);

	pr_info("AB begin case=%s retries_in=%d\n", name, retries);
	f->mask = f->id_mask = 0;
	f->hard = f->soft = f->completed = 0;
	f->fenced = false;
	f->cmd.retries = retries;
	qc = ata_qc_new_init(f->links[1].device, 7);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, qc);
	qc->scsicmd = &f->cmd;
	qc->complete_fn = completed;
	qc->flags = ATA_QCFLAG_ACTIVE | ATA_QCFLAG_IO;
	qc->tf.command = ATA_CMD_READ_EXT;
	qc->tf.protocol = ATA_PROT_DMA;
	qc->tf.nsect = 1;
	qc->nbytes = ATA_SECT_SIZE;
	qc->dma_dir = DMA_FROM_DEVICE;
	f->links[1].active_tag = qc->tag;
	ap->qc_active = BIT_ULL(qc->tag);
	ap->nr_active_links = 1;
	list_add(&f->cmd.eh_entry, &queue);
	ata_scsi_cmd_error_handler(NULL, ap, &queue);
	KUNIT_ASSERT_TRUE(test, ap->pflags & ATA_PFLAG_FROZEN);
	ata_scsi_port_error_handler(NULL, ap);
	KUNIT_ASSERT_TRUE(test, list_empty(&queue));
	KUNIT_ASSERT_TRUE(test, list_is_singular(&f->done));
	list_del_init(&f->cmd.eh_entry);
	KUNIT_EXPECT_EQ(test, f->completed, 1);
	KUNIT_EXPECT_FALSE(test, ap->qc_active);
	KUNIT_EXPECT_FALSE(test, ap->pflags & (ATA_PFLAG_FROZEN | ATA_PFLAG_EH_IN_PROGRESS));
	KUNIT_EXPECT_EQ(test, ap->link.lpm_policy, (enum ata_lpm_policy)ATA_LPM_MAX_POWER);
	KUNIT_EXPECT_EQ(test, f->notify, (u32)SATA_PMP_FEAT_NOTIFY);
	pr_info("AB end H=%d S=%d reset=%04x IDs=%x completed=%d retries_out=%d/%d\n",
		f->hard, f->soft, f->mask, f->id_mask, f->completed,
		f->cmd.retries, f->cmd.allowed);
}

static void no_fence(struct kunit *test)
{
	/* Simulate a second timeout of the same request, in the same minute. */
	read_timeout(test, "unsupported", 0);
	read_timeout(test, "repeat", 1);
}

static void granted(struct kunit *test)
{
	struct fixture *f = test->priv;

	f->accept = true;
	read_timeout(test, "supported", 0);
}

static void fallback(struct kunit *test)
{
	struct fixture *f = test->priv;

	f->accept = true;
	f->fail_once = true;
	read_timeout(test, "fail_once", 0);
}

static struct kunit_case cases[] = {
	KUNIT_CASE(no_fence),
	KUNIT_CASE(granted),
	KUNIT_CASE(fallback),
	{}
};

static struct kunit_suite suite = {
	.name = "pmp-four",
	.init = setup_port,
	.exit = teardown,
	.test_cases = cases,
};
kunit_test_suite(suite);
