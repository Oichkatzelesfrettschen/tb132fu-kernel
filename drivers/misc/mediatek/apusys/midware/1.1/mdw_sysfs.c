// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2020 MediaTek Inc.
 */

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/device.h>
#include <linux/uaccess.h>

#include "mdw_rsc.h"
#include "mdw_queue.h"
#include "mdw_cmn.h"
#include "mdw_usr.h"
#include "mdw_cmd.h"

static struct device *mdw_dev;
static uint32_t g_sched_plcy_show;

static ssize_t dsp_task_num_show(struct device *dev,
	struct device_attribute *attr, char *buf)
{
	struct mdw_queue *mq = NULL;
	int ret = 0;

	mq = mdw_rsc_get_queue(APUSYS_DEVICE_VPU);
	if (!mq)
		return -EINVAL;

	ret = sprintf(buf, "%u\n", mq->normal_task_num);
	if (ret < 0)
		mdw_drv_warn("show dsp task num fail(%d)\n", ret);

	return ret;
}
static DEVICE_ATTR_RO(dsp_task_num);

static ssize_t dla_task_num_show(struct device *dev,
	struct device_attribute *attr, char *buf)
{
	struct mdw_queue *mq = NULL;
	int ret = 0;

	mq = mdw_rsc_get_queue(APUSYS_DEVICE_MDLA);
	if (!mq)
		return -EINVAL;

	ret = sprintf(buf, "%u\n", mq->normal_task_num);
	if (ret < 0)
		mdw_drv_warn("show dla task num fail(%d)\n", ret);

	return ret;
}
static DEVICE_ATTR_RO(dla_task_num);

static ssize_t dma_task_num_show(struct device *dev,
	struct device_attribute *attr, char *buf)
{
	struct mdw_queue *mq = NULL;
	int ret = 0;

	mq = mdw_rsc_get_queue(APUSYS_DEVICE_EDMA);
	if (!mq)
		return -EINVAL;

	ret = sprintf(buf, "%u\n", mq->normal_task_num);
	if (ret < 0)
		mdw_drv_warn("show dma task num fail(%d)\n", ret);

	return ret;
}
static DEVICE_ATTR_RO(dma_task_num);

static struct attribute *mdw_task_attrs[] = {
	&dev_attr_dsp_task_num.attr,
	&dev_attr_dla_task_num.attr,
	&dev_attr_dma_task_num.attr,
	NULL,
};

static struct attribute_group mdw_devinfo_attr_group = {
	.name	= "queue",
	.attrs	= mdw_task_attrs,
};

static ssize_t policy_show(struct device *dev,
	struct device_attribute *attr, char *buf)
{
	char *p = buf;

	mdw_drv_debug("g_sched_plcy_show(%u)\n", g_sched_plcy_show);
	if (!g_sched_plcy_show)
		p += sprintf(p, "%u\n", mdw_rsc_get_preempt_plcy());
	else {
		p += sprintf(p, "preemption(%u)\n", mdw_rsc_get_preempt_plcy());
		p += sprintf(p, "  0: rr,simple\n");
		p += sprintf(p, "  1: rr,prefer lower priority\n");
	}

	WARN_ON(p - buf >= PAGE_SIZE);

	return p - buf;
}

static ssize_t policy_store(struct device *dev,
	struct device_attribute *attr, const char *buf,
	size_t count)
{
	uint32_t in = 0;
	int ret = 0;
	char plcy[32];

	if (sscanf(buf, "%31s %u", plcy, &in) != 2)
		return -EPERM;

	mdw_drv_debug("plcy(%s), in(%u)\n", plcy, in);
	if (!strcmp(plcy, "preemption")) {
		ret = mdw_rsc_set_preempt_plcy(in);
		if (ret)
			mdw_drv_err("set preempt plcy(%u) fail(%d)\n",
				in, ret);
	} else if (!strcmp(plcy, "show_info")) {
		g_sched_plcy_show = in;
	}

	return count;
}
static DEVICE_ATTR_RW(policy);

/*
 * sched/uid_prio: "UID PRIO" sets an entry (PRIO 0 to MDW_CMD_PRIO_MAX - 1,
 * lower runs first), "UID -1" removes it, and "clear" empties the table.
 * Reads list one "UID PRIO" line per entry.
 */
static ssize_t uid_prio_show(struct device *dev,
	struct device_attribute *attr, char *buf)
{
	return mdw_cmd_uid_prio_show(buf, PAGE_SIZE);
}

static ssize_t uid_prio_store(struct device *dev,
	struct device_attribute *attr, const char *buf, size_t count)
{
	char line[32];
	char *rest, *field;
	unsigned int uid = 0;
	int prio = 0, ret = 0;

	if (memchr(buf, '\0', count))
		return -EINVAL;
	if (sysfs_streq(buf, "clear")) {
		mdw_cmd_uid_prio_clear();
		return count;
	}
	/* exactly "UID PRIO", each field range-checked, nothing after */
	if (count >= sizeof(line))
		return -EINVAL;
	memcpy(line, buf, count);
	line[count] = '\0';
	rest = strim(line);
	field = strsep(&rest, " ");
	if (!rest || kstrtouint(field, 10, &uid) ||
	    kstrtoint(skip_spaces(rest), 10, &prio) || prio < -1)
		return -EINVAL;
	ret = mdw_cmd_uid_prio_set((uid_t)uid, prio);

	return ret ? ret : count;
}
static struct device_attribute dev_attr_uid_prio =
	__ATTR(uid_prio, 0660, uid_prio_show, uid_prio_store);

/*
 * sched/uid_prio_hits: one "UID COUNT" line per table entry, the commands
 * whose header priority the entry replaced since the entry was created, then
 * "other COUNT", the commands created by a uid without an entry since boot
 * or the last "clear". A priority update keeps an entry's count.
 */
static ssize_t uid_prio_hits_show(struct device *dev,
	struct device_attribute *attr, char *buf)
{
	return mdw_cmd_uid_prio_hits_show(buf, PAGE_SIZE);
}
static struct device_attribute dev_attr_uid_prio_hits =
	__ATTR(uid_prio_hits, 0440, uid_prio_hits_show, NULL);

/* sched/prio_across_pid: 1 serves the process with the lowest priority first. */
static ssize_t prio_across_pid_show(struct device *dev,
	struct device_attribute *attr, char *buf)
{
	return sprintf(buf, "%d\n", READ_ONCE(mdw_norm_prio_across_pid));
}

static ssize_t prio_across_pid_store(struct device *dev,
	struct device_attribute *attr, const char *buf, size_t count)
{
	bool val;

	if (kstrtobool(buf, &val))
		return -EINVAL;
	WRITE_ONCE(mdw_norm_prio_across_pid, val);

	return count;
}
static struct device_attribute dev_attr_prio_across_pid =
	__ATTR(prio_across_pid, 0660, prio_across_pid_show,
	       prio_across_pid_store);

static struct attribute *mdw_sched_attrs[] = {
	&dev_attr_policy.attr,
	&dev_attr_uid_prio.attr,
	&dev_attr_uid_prio_hits.attr,
	&dev_attr_prio_across_pid.attr,
	NULL,
};

static struct attribute_group mdw_sched_attr_group = {
	.name	= "sched",
	.attrs	= mdw_sched_attrs,
};

static ssize_t mem_statistics_show(struct device *dev,
	struct device_attribute *attr, char *buf)
{
	int n = 0;

	mdw_usr_sys_aee_mem(buf, &n);

	return n;
}
static DEVICE_ATTR_RO(mem_statistics);

static struct attribute *mdw_mem_attrs[] = {
	&dev_attr_mem_statistics.attr,
	NULL,
};

static struct attribute_group mdw_mem_attr_group = {
	.name	= "memory",
	.attrs	= mdw_mem_attrs,
};


int mdw_sysfs_init(struct device *kdev)
{
	int ret = 0;
	g_sched_plcy_show = 0;

	/* create /sys/class/misc/apusys/xxx */
	mdw_dev = kdev;
	ret = sysfs_create_group(&mdw_dev->kobj, &mdw_devinfo_attr_group);
	if (ret)
		mdw_drv_err("create mdw devinfo attr fail, ret %d\n", ret);
	ret = sysfs_create_group(&mdw_dev->kobj, &mdw_sched_attr_group);
	if (ret)
		mdw_drv_err("create mdw sched attr fail, ret %d\n", ret);

	ret = sysfs_create_group(&mdw_dev->kobj, &mdw_mem_attr_group);
	if (ret)
		mdw_drv_err("create mdw mem attr fail, ret %d\n", ret);

	return ret;
}

void mdw_sysfs_exit(void)
{
	if (mdw_dev) {
		sysfs_remove_group(&mdw_dev->kobj, &mdw_mem_attr_group);
		sysfs_remove_group(&mdw_dev->kobj, &mdw_sched_attr_group);
		sysfs_remove_group(&mdw_dev->kobj, &mdw_devinfo_attr_group);
	}
	mdw_dev = NULL;
}
