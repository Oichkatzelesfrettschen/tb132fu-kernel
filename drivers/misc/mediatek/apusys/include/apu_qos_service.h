/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __APU_QOS_SERVICE_H__
#define __APU_QOS_SERVICE_H__

struct task_struct;

/*
 * APU service placement, owned by mnoc. A kernel thread or an interrupt that
 * carries APU commands registers here. While an APU boost mode is set, mnoc
 * keeps the registered threads and interrupts on its service CPUs, and it
 * restores the affinity each one had when the mode clears.
 */
void apu_qos_service_add_task(struct task_struct *task);
void apu_qos_service_del_task(struct task_struct *task);
void apu_qos_service_add_irq(unsigned int irq);
void apu_qos_service_del_irq(unsigned int irq);

#endif
