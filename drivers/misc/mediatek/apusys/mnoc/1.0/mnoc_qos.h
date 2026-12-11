// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2020 MediaTek Inc.
 */
#ifndef __APUSYS_MNOC_QOS_H__
#define __APUSYS_MNOC_QOS_H__

#include "mnoc_option.h"

#if MNOC_TIME_PROFILE
extern unsigned long sum_start, sum_suspend, sum_end, sum_work_func;
extern unsigned int cnt_start, cnt_suspend, cnt_end, cnt_work_func;
#endif

#if MNOC_QOS_BOOST_ENABLE
/* Values of mnoc_apu_qos_boost. */
enum apu_qos_boost_mode {
	APU_QOS_BOOST_OFF = 0,
	/* DDR request, Vcore raise and a 2 us latency bound for every CPU */
	APU_QOS_BOOST_FULL = 1,
	/* a 2 us latency bound for the service CPUs alone */
	APU_QOS_BOOST_MINIMAL = 2,
};

extern bool apu_qos_boost_flag;
extern bool apu_qos_boost_minimal;
extern bool apu_qos_boost_mdla_auto;
extern bool apu_qos_boost_auto_held;
int apu_qos_boost_mode_set_locked(unsigned int mode);
void apu_qos_boost_mdla_auto_apply_locked(void);
unsigned int apu_qos_boost_mdla_running(void);
extern struct mutex apu_qos_boost_mtx;
#endif

void apu_qos_on(void);
void apu_qos_off(void);

void apu_qos_counter_init(struct device *dev);
void apu_qos_counter_destroy(struct device *dev);

void print_cmd_qos_list(struct seq_file *m);

void apu_qos_suspend(void);
void apu_qos_resume(void);

void apu_qos_boost_start(void);
void apu_qos_boost_end(void);

void apu_qos_service_init(void);
void apu_qos_service_exit(void);
void apu_qos_service_set(bool steer, bool hold);
bool apu_qos_service_can_hold(void);
ssize_t apu_qos_service_show(char *buf, size_t size);

#endif
