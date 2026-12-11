// SPDX-License-Identifier: GPL-2.0
/*
 * APU service placement and the two-CPU idle hold.
 *
 * One inference crosses up to three idle exits: the CPU that takes the
 * completion interrupt, the CPU that runs the device thread, and the CPU of
 * the caller. While a boost mode is set, the registered threads and interrupts
 * run on the service CPUs, each interrupt on one of them, which puts the first
 * two exits on the same pair of CPUs. The minimal mode bounds the resume
 * latency of that pair while the APU is powered, so both stay in their
 * shallowest idle state and every other CPU keeps its deep states.
 */
#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/cpumask.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/pm_qos.h>
#include <linux/sched.h>
#include <linux/sched/idle.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "apu_qos_service.h"
#include "mnoc_drv.h"
#include "mnoc_qos.h"

/* A platform without a service CPU list in mnoc_option.h gets no placement. */
#ifndef APU_QOS_SERVICE_CPULIST
#define APU_QOS_SERVICE_CPULIST ""
#endif

/* The bound the full boost requests for every CPU through PM_QOS_CPU_DMA_LATENCY. */
#define APU_QOS_SERVICE_HOLD_US 2

struct apu_qos_service_task {
	struct list_head node;
	struct task_struct *task;
	struct cpumask saved;
	bool steered;
};

struct apu_qos_service_irq {
	struct list_head node;
	unsigned int irq;
	/* Registration ordinal: selects the service CPU of this interrupt. */
	unsigned int slot;
	/* The service CPU of the last placement; valid while steered. */
	unsigned int target;
	struct cpumask saved;
	bool steered;
};

/* Guards the two lists, the wanted state and the latency requests. */
static DEFINE_MUTEX(apu_qos_service_mtx);
static LIST_HEAD(apu_qos_service_tasks);
static LIST_HEAD(apu_qos_service_irqs);
static struct cpumask apu_qos_service_cpus;
static DEFINE_PER_CPU(struct dev_pm_qos_request, apu_qos_service_lat_req);
static unsigned int apu_qos_service_irq_slots;
static bool apu_qos_service_steer;
static bool apu_qos_service_hold;
/* The dynamic hotplug states of the two callbacks; 0 while unset. */
static int apu_qos_service_hp_online;
static int apu_qos_service_hp_dead;

static void apu_qos_service_steer_task(struct apu_qos_service_task *t,
				       bool steer)
{
	if (steer) {
		if (!t->steered)
			cpumask_copy(&t->saved, &t->task->cpus_allowed);
		/* Another writer can move the thread; each call places it again. */
		if (!cpumask_equal(&t->task->cpus_allowed,
				   &apu_qos_service_cpus) &&
		    set_cpus_allowed_ptr(t->task, &apu_qos_service_cpus))
			return;
		t->steered = true;
	} else if (t->steered) {
		/* A failed restore keeps the saved mask for the next call. */
		if (set_cpus_allowed_ptr(t->task, &t->saved)) {
			LOG_ERR("restore affinity of %s failed\n", t->task->comm);
			return;
		}
		t->steered = false;
	}
}

/*
 * The interrupt controller delivers a shared interrupt to one CPU or to any
 * CPU: with MTK_GIC_TARGET_ALL an affinity mask of several CPUs selects every
 * CPU. Each interrupt therefore gets one online service CPU, chosen by its
 * registration ordinal.
 */
static unsigned int apu_qos_service_irq_cpu(unsigned int slot)
{
	unsigned int cpu, nth = 0, online = 0;

	for_each_cpu_and(cpu, &apu_qos_service_cpus, cpu_online_mask)
		online++;
	if (!online)
		return nr_cpu_ids;
	slot %= online;
	for_each_cpu_and(cpu, &apu_qos_service_cpus, cpu_online_mask)
		if (nth++ == slot)
			return cpu;
	return nr_cpu_ids;
}

static void apu_qos_service_steer_irq(struct apu_qos_service_irq *q,
				      bool steer)
{
	const struct cpumask *cur = irq_get_affinity_mask(q->irq);
	unsigned int cpu;

	if (!cur)
		return;
	if (steer) {
		cpu = apu_qos_service_irq_cpu(q->slot);
		if (cpu >= nr_cpu_ids)
			return;
		if (!q->steered)
			cpumask_copy(&q->saved, cur);
		if (!cpumask_equal(cur, cpumask_of(cpu)) &&
		    irq_set_affinity(q->irq, cpumask_of(cpu)))
			return;
		q->target = cpu;
		q->steered = true;
	} else if (q->steered) {
		/* A failed restore keeps the saved mask for the next call. */
		if (irq_set_affinity(q->irq, &q->saved)) {
			LOG_ERR("restore affinity of irq %u failed\n", q->irq);
			return;
		}
		q->steered = false;
	}
}

static void apu_qos_service_hold_cpus(bool hold)
{
	s32 val = hold ? APU_QOS_SERVICE_HOLD_US :
			 PM_QOS_RESUME_LATENCY_NO_CONSTRAINT;
	int cpu;

	for_each_cpu(cpu, &apu_qos_service_cpus) {
		struct dev_pm_qos_request *req =
			&per_cpu(apu_qos_service_lat_req, cpu);

		if (!dev_pm_qos_request_active(req))
			continue;
		dev_pm_qos_update_request(req, val);
		/*
		 * An idle CPU stays in the state it chose before the bound
		 * changed; the wakeup makes the governor choose again.
		 */
		if (hold && cpu_online(cpu))
			wake_up_if_idle(cpu);
	}
}

/*
 * Every path that moves a thread or an interrupt takes the hotplug lock before
 * the mutex, so it runs between CPU transitions: a CPU that is online and not
 * yet active cannot take a kernel thread with a mask of several CPUs. The
 * hotplug callbacks only queue work, so they never wait for the mutex.
 */
static void apu_qos_service_lock(void)
{
	cpus_read_lock();
	mutex_lock(&apu_qos_service_mtx);
}

static void apu_qos_service_unlock(void)
{
	mutex_unlock(&apu_qos_service_mtx);
	cpus_read_unlock();
}

/* Places every registered thread and interrupt, or restores them. */
static void apu_qos_service_place_locked(bool steer)
{
	struct apu_qos_service_task *t;
	struct apu_qos_service_irq *q;

	lockdep_assert_held(&apu_qos_service_mtx);
	list_for_each_entry(t, &apu_qos_service_tasks, node)
		apu_qos_service_steer_task(t, steer);
	list_for_each_entry(q, &apu_qos_service_irqs, node)
		apu_qos_service_steer_irq(q, steer);
}

/*
 * A CPU that goes offline hands its interrupts to every online CPU and frees
 * the threads bound to it, and nothing moves them back when it returns. After
 * a CPU came online or died, the work applies the wanted state again: it
 * places on the service CPUs that are online, or retries a restore that failed
 * while the saved CPUs were offline.
 */
static void apu_qos_service_place_work_func(struct work_struct *work)
{
	/* The work runs after the transition that queued it. */
	apu_qos_service_lock();
	if (!cpumask_empty(&apu_qos_service_cpus))
		apu_qos_service_place_locked(apu_qos_service_steer);
	apu_qos_service_unlock();
}

static DECLARE_WORK(apu_qos_service_place_work,
		    apu_qos_service_place_work_func);

/* Startup of the online state and teardown of the prepare state (CPU dead). */
static int apu_qos_service_cpu_changed(unsigned int cpu)
{
	schedule_work(&apu_qos_service_place_work);
	return 0;
}

/*
 * True when the minimal mode can hold every service CPU and one of them is
 * online to take the threads and interrupts.
 */
bool apu_qos_service_can_hold(void)
{
	bool ok;
	int cpu;

	mutex_lock(&apu_qos_service_mtx);
	ok = cpumask_intersects(&apu_qos_service_cpus, cpu_online_mask);
	for_each_cpu(cpu, &apu_qos_service_cpus) {
		struct dev_pm_qos_request *req =
			&per_cpu(apu_qos_service_lat_req, cpu);

		if (!dev_pm_qos_request_active(req))
			ok = false;
	}
	mutex_unlock(&apu_qos_service_mtx);
	return ok;
}

/*
 * Sets the wanted placement and hold. The boost code calls this at every mode
 * and APU power change; a call that changes neither only places threads and
 * interrupts that another writer moved.
 */
void apu_qos_service_set(bool steer, bool hold)
{
	apu_qos_service_lock();
	if (cpumask_empty(&apu_qos_service_cpus))
		goto out;
	apu_qos_service_steer = steer;
	apu_qos_service_place_locked(steer);
	if (hold != apu_qos_service_hold) {
		apu_qos_service_hold = hold;
		apu_qos_service_hold_cpus(hold);
	}
out:
	apu_qos_service_unlock();
}

void apu_qos_service_add_task(struct task_struct *task)
{
	struct apu_qos_service_task *t;

	if (IS_ERR_OR_NULL(task))
		return;
	t = kzalloc(sizeof(*t), GFP_KERNEL);
	if (!t)
		return;
	get_task_struct(task);
	t->task = task;
	apu_qos_service_lock();
	list_add_tail(&t->node, &apu_qos_service_tasks);
	if (apu_qos_service_steer)
		apu_qos_service_steer_task(t, true);
	apu_qos_service_unlock();
}

void apu_qos_service_del_task(struct task_struct *task)
{
	struct apu_qos_service_task *t;

	apu_qos_service_lock();
	list_for_each_entry(t, &apu_qos_service_tasks, node) {
		if (t->task != task)
			continue;
		apu_qos_service_steer_task(t, false);
		list_del(&t->node);
		put_task_struct(t->task);
		kfree(t);
		break;
	}
	apu_qos_service_unlock();
}

void apu_qos_service_add_irq(unsigned int irq)
{
	struct apu_qos_service_irq *q;

	q = kzalloc(sizeof(*q), GFP_KERNEL);
	if (!q)
		return;
	q->irq = irq;
	apu_qos_service_lock();
	q->slot = apu_qos_service_irq_slots++;
	list_add_tail(&q->node, &apu_qos_service_irqs);
	if (apu_qos_service_steer)
		apu_qos_service_steer_irq(q, true);
	apu_qos_service_unlock();
}

void apu_qos_service_del_irq(unsigned int irq)
{
	struct apu_qos_service_irq *q;

	apu_qos_service_lock();
	list_for_each_entry(q, &apu_qos_service_irqs, node) {
		if (q->irq != irq)
			continue;
		apu_qos_service_steer_irq(q, false);
		list_del(&q->node);
		kfree(q);
		break;
	}
	apu_qos_service_unlock();
}

/* One line for mnoc_apu_qos_service: the CPUs, the wanted state, the counts. */
ssize_t apu_qos_service_show(char *buf, size_t size)
{
	struct apu_qos_service_task *t;
	struct apu_qos_service_irq *q;
	unsigned int tasks = 0, tasks_steered = 0, irqs = 0, irqs_steered = 0;
	ssize_t ret;

	mutex_lock(&apu_qos_service_mtx);
	list_for_each_entry(t, &apu_qos_service_tasks, node) {
		tasks++;
		if (t->steered && cpumask_equal(&t->task->cpus_allowed,
						&apu_qos_service_cpus))
			tasks_steered++;
	}
	list_for_each_entry(q, &apu_qos_service_irqs, node) {
		const struct cpumask *cur = irq_get_affinity_mask(q->irq);

		irqs++;
		if (q->steered && cur &&
		    cpumask_equal(cur, cpumask_of(q->target)))
			irqs_steered++;
	}
	ret = scnprintf(buf, size,
			"cpus = %*pbl steer = %d hold = %d tasks = %u/%u irqs = %u/%u\n",
			cpumask_pr_args(&apu_qos_service_cpus),
			apu_qos_service_steer, apu_qos_service_hold,
			tasks_steered, tasks, irqs_steered, irqs);
	mutex_unlock(&apu_qos_service_mtx);
	return ret;
}

void apu_qos_service_init(void)
{
	int cpu, state;

	mutex_lock(&apu_qos_service_mtx);
	if (cpulist_parse(APU_QOS_SERVICE_CPULIST, &apu_qos_service_cpus) ||
	    !cpumask_subset(&apu_qos_service_cpus, cpu_possible_mask)) {
		LOG_ERR("service cpu list %s rejected\n",
			APU_QOS_SERVICE_CPULIST);
		cpumask_clear(&apu_qos_service_cpus);
	}
	for_each_cpu(cpu, &apu_qos_service_cpus) {
		struct device *dev = get_cpu_device(cpu);
		struct dev_pm_qos_request *req =
			&per_cpu(apu_qos_service_lat_req, cpu);

		/* A probe that failed after this point left the request. */
		if (dev_pm_qos_request_active(req))
			continue;
		if (!dev ||
		    dev_pm_qos_add_request(dev, req, DEV_PM_QOS_RESUME_LATENCY,
					   PM_QOS_RESUME_LATENCY_NO_CONSTRAINT) < 0)
			LOG_ERR("cpu%d latency request failed\n", cpu);
	}
	mutex_unlock(&apu_qos_service_mtx);

	/* Outside the mutex: the hotplug core takes its own lock here. */
	if (apu_qos_service_hp_online <= 0) {
		state = cpuhp_setup_state_nocalls(CPUHP_AP_ONLINE_DYN,
						  "apusys/mnoc:online",
						  apu_qos_service_cpu_changed,
						  NULL);
		if (state < 0)
			LOG_ERR("hotplug online state failed %d\n", state);
		else
			apu_qos_service_hp_online = state;
	}
	/* A prepare state tears down after the CPU is dead. */
	if (apu_qos_service_hp_dead <= 0) {
		state = cpuhp_setup_state_nocalls(CPUHP_BP_PREPARE_DYN,
						  "apusys/mnoc:dead", NULL,
						  apu_qos_service_cpu_changed);
		if (state < 0)
			LOG_ERR("hotplug dead state failed %d\n", state);
		else
			apu_qos_service_hp_dead = state;
	}
}

void apu_qos_service_exit(void)
{
	int cpu;

	if (apu_qos_service_hp_online > 0) {
		cpuhp_remove_state_nocalls(apu_qos_service_hp_online);
		apu_qos_service_hp_online = 0;
	}
	if (apu_qos_service_hp_dead > 0) {
		cpuhp_remove_state_nocalls(apu_qos_service_hp_dead);
		apu_qos_service_hp_dead = 0;
	}
	cancel_work_sync(&apu_qos_service_place_work);
	apu_qos_service_set(false, false);
	mutex_lock(&apu_qos_service_mtx);
	for_each_cpu(cpu, &apu_qos_service_cpus) {
		struct dev_pm_qos_request *req =
			&per_cpu(apu_qos_service_lat_req, cpu);

		if (dev_pm_qos_request_active(req))
			dev_pm_qos_remove_request(req);
	}
	cpumask_clear(&apu_qos_service_cpus);
	mutex_unlock(&apu_qos_service_mtx);
}
