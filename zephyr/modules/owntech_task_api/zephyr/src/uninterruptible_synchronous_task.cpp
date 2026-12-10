/*
 * Copyright (c) 2022-present LAAS-CNRS
 *
 *   This program is free software: you can redistribute it and/or modify
 *   it under the terms of the GNU Lesser General Public License as published by
 *   the Free Software Foundation, either version 2.1 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU Lesser General Public License for more details.
 *
 *   You should have received a copy of the GNU Lesser General Public License
 *   along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: LGPL-2.1
 */

/*
 * @date   2024
 * @author Clément Foucher <clement.foucher@laas.fr>
 * @author Ayoub Farah Hassan <ayoub.farah-hassan@laas.fr>
 */


/* Current module */
#include "scheduling_common.h"

/* Zephyr */
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

/* OwnTech Power API */
#include "timer.h"
#include "hrtim.h"
#include "SpinAPI.h"

#ifdef CONFIG_OWNTECH_COMMUNICATION
#include "CommunicationAPI.h"
#endif

#ifdef CONFIG_OWNTECH_SAFETY_API
#include "safety_internal.h"
#include "SafetyAPI.h"
#endif

#if defined(CONFIG_OWNTECH_SAFETY_API) || \
	(defined(CONFIG_OWNTECH_COMMUNICATION) && \
	 defined(CONFIG_OWNTECH_COMMUNICATION_ENABLE_RS485))

LOG_MODULE_REGISTER(owntech_task_api, LOG_LEVEL_INF);

/* Size of stack area used by error thread */
#define STACKSIZE 512
#define PRIORITY 0

void thread_error(void *, void *, void *);

K_THREAD_DEFINE(thread_error_id, STACKSIZE, thread_error, NULL, NULL, NULL,
				PRIORITY, 0, 0);

#endif

/**
 *  Local variables and constants
 */

/* Timer device */
static const struct device* timer6 = DEVICE_DT_GET(TIMER6_DEVICE);

/* Task status */
static task_status_t uninterruptibleTaskStatus = task_status_t::inexistent;

/* Interrupt source */
static scheduling_interrupt_source_t interrupt_source = source_uninitialized;

/* For HRTIM interrupts */
static task_function_t user_periodic_task = NULL;

/* Data dispatch */
static bool do_data_dispatch = false;
static uint32_t task_period = 0;

/* Safety */
#ifdef CONFIG_OWNTECH_SAFETY_API
static bool safety_alert = false;
#endif

#if defined(CONFIG_OWNTECH_COMMUNICATION) && \
	defined(CONFIG_OWNTECH_COMMUNICATION_ENABLE_RS485)
static atomic_t rs485_overrun_pending = ATOMIC_INIT(0);
static atomic_t rs485_overrun_count = ATOMIC_INIT(0);
#endif

/* Private API */

#if defined(CONFIG_OWNTECH_SAFETY_API) || \
	(defined(CONFIG_OWNTECH_COMMUNICATION) && \
	 defined(CONFIG_OWNTECH_COMMUNICATION_ENABLE_RS485))
void thread_error(void *, void *, void *)
{
	while (1)
	{
#ifdef CONFIG_OWNTECH_SAFETY_API
		if (safety_alert)
		{
			printk("SAFETY ERROR : reset the MCU \n");

			#ifdef CONFIG_SHIELD_TWIST
				printk(	"problem with I1 : %s \n"
						"problem with V1 : %s \n"
						"problem with I2 : %s \n"
						"problem with V2 : %s \n"
						"problem with Ihigh : %s \n"
						"problem with Vhigh : %s \n"
						, safety.getChannelError(I1_LOW) ? "true" : "false"
						, safety.getChannelError(V1_LOW) ? "true" : "false"
						, safety.getChannelError(I2_LOW) ? "true" : "false"
						, safety.getChannelError(I2_LOW) ? "true" : "false"
						, safety.getChannelError(I_HIGH) ? "true" : "false"
						, safety.getChannelError(V_HIGH) ? "true" : "false"
						);
			#endif

		}
#endif

#if defined(CONFIG_OWNTECH_COMMUNICATION) && \
	defined(CONFIG_OWNTECH_COMMUNICATION_ENABLE_RS485)
		if (atomic_cas(&rs485_overrun_pending, 1, 0))
		{
			uint32_t overrun_count = (uint32_t)atomic_get(&rs485_overrun_count);

			LOG_WRN("RS485 RX overrun detected: RX DMA reinitialized (event #%u). "
					"One frame may be lost because RX callback is paused during overrun.",
					(unsigned int)overrun_count);
		}
#endif

		k_msleep(200);
	}
}
#endif

void user_task_proxy()
{

#if defined(CONFIG_OWNTECH_COMMUNICATION) && \
	defined(CONFIG_OWNTECH_COMMUNICATION_ENABLE_RS485)
	if (communication.rs485.reinitializeRxDmaIfOverrun() == 0)
	{
		atomic_inc(&rs485_overrun_count);
		atomic_set(&rs485_overrun_pending, 1);
	}
#endif

#ifdef CONFIG_OWNTECH_SAFETY_API

	if (safety_task() != 0) safety_alert = true;

#endif

	if (user_periodic_task == NULL) return;

	if (do_data_dispatch == true)
	{
		spin.data.doFullDispatch();
	}

	user_periodic_task();
}

/* Public API */

void scheduling_set_uninterruptible_synchronous_task_interrupt_source(
									scheduling_interrupt_source_t int_source)
{
	interrupt_source = int_source;
}

/* Longest periods each interrupt source can produce (Core#174). */
static const uint32_t TIM6_MAX_PERIOD_US   = 6553;
static const uint32_t HRTIM_MAX_REPETITION = 256;

int8_t scheduling_define_uninterruptible_synchronous_task(
									task_function_t periodic_task,
									uint32_t task_period_us)
{
	if ( (uninterruptibleTaskStatus != task_status_t::inexistent) &&
		 (uninterruptibleTaskStatus != task_status_t::suspended))
		return -1;

	if (periodic_task == NULL)
		return -1;

	if (interrupt_source == source_tim6)
	{
		if (device_is_ready(timer6) == false)
			return -1;

		/* TIM6 counts at 10 MHz with a 16-bit auto-reload (period * 10 - 1),
		 * so it cannot produce a period above 6553 us. */
		if ( (task_period_us == 0) ||
			 (task_period_us > TIM6_MAX_PERIOD_US) )
		{
			printk("Critical task: %u us is out of source_tim6's range "
				   "(1 to %u us)\n", (unsigned)task_period_us,
				   (unsigned)TIM6_MAX_PERIOD_US);
			return -1;
		}

		task_period = task_period_us;
		user_periodic_task = periodic_task;

		/* Everything OK, go on with timer configuration */
		struct timer_config_t timer_cfg = {0};
		timer_cfg.timer_enable_irq       = 1;
		timer_cfg.timer_irq_callback     = user_task_proxy;
		timer_cfg.timer_irq_t_usec       = task_period_us;
		timer_cfg.timer_use_zero_latency = 1;

		timer_config(timer6, &timer_cfg);

		uninterruptibleTaskStatus = task_status_t::defined;

		return 0;
	}
	else if (interrupt_source == source_hrtim)
	{
		uint32_t hrtim_period_us = hrtim_period_Master_get_us();

		if (hrtim_period_us == 0)
			return -1;

		if (task_period_us % hrtim_period_us != 0)
			return -1;

		uint32_t repetition = task_period_us / hrtim_period_us;

		if (repetition == 0)
			return -1;

		/* The master repetition counter has 8 bits (repetition - 1). */
		if (repetition > HRTIM_MAX_REPETITION)
		{
			printk("Critical task: %u us is %u PWM periods; source_hrtim "
				   "reaches at most %u (%u us): use a shorter period "
				   "or source_tim6\n", (unsigned)task_period_us,
				   (unsigned)repetition, (unsigned)HRTIM_MAX_REPETITION,
				   (unsigned)(HRTIM_MAX_REPETITION * hrtim_period_us));
			return -1;
		}

		task_period = task_period_us;
		user_periodic_task = periodic_task;
		hrtim_PeriodicEvent_configure(MSTR, repetition, user_task_proxy);

		uninterruptibleTaskStatus = task_status_t::defined;

		return 0;
	}

	return -1;
}

void scheduling_start_uninterruptible_synchronous_task(
									bool manage_data_acquisition)
{
	if ( (uninterruptibleTaskStatus != task_status_t::defined) &&
		 (uninterruptibleTaskStatus != task_status_t::suspended) )
		return;

	if (interrupt_source == scheduling_interrupt_source_t::source_uninitialized)
		return;

	if ( (manage_data_acquisition == true) && (spin.data.started() == false) )
	{
		/**
		 * If Data Acquisition has not been started yet,
		 * then Scheduling will be in charge of data dispatch
		 */
		do_data_dispatch = true;

		/* Configure Data Acquisition module */
		spin.data.setDispatchMethod(DispatchMethod_t::externally_triggered);

		uint32_t repetition;
		if (interrupt_source == scheduling_interrupt_source_t::source_hrtim)
		{
			repetition = hrtim_PeriodicEvent_GetRep(MSTR);
		}
		else /* (interrupt_source == scheduling_interrupt_source_t::source_tim6) */
		{
			uint32_t hrtim_period_us = hrtim_period_Master_get_us();
			if (hrtim_period_us == 0)
			{
				return;
			}

			repetition = task_period / hrtim_period_us;
		}
		spin.data.setRepetitionsBetweenDispatches(repetition);

		/* Then start it */
		spin.data.start();
	}

	if (interrupt_source == source_tim6)
	{
		if (device_is_ready(timer6) == false)
			return;

		timer_start(timer6);

		uninterruptibleTaskStatus = task_status_t::running;
	}
	else if (interrupt_source == source_hrtim)
	{
		if (user_periodic_task == NULL)
			return;

		hrtim_PeriodicEvent_en(MSTR);

		uninterruptibleTaskStatus = task_status_t::running;
	}
}

void scheduling_stop_uninterruptible_synchronous_task()
{
	if (uninterruptibleTaskStatus != task_status_t::running)
		return;

	if (interrupt_source == source_tim6)
	{
		if (device_is_ready(timer6) == false)
			return;

		timer_stop(timer6);

		uninterruptibleTaskStatus = task_status_t::suspended;
	}
	else if (interrupt_source == source_hrtim)
	{
		hrtim_PeriodicEvent_dis(MSTR);

		uninterruptibleTaskStatus = task_status_t::suspended;
	}
}
