/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. The rights granted to you under the License
 * may not be used to create, or enable the creation or redistribution of,
 * unlawful or unlicensed copies of an Apple operating system, or to
 * circumvent, violate, or enable the circumvention or violation of, any
 * terms of an Apple operating system software license agreement.
 *
 * Please obtain a copy of the License at
 * https://opensource.apple.com/apsl/ and read it before using this file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 *
 * CARIBEOS MODIFICATION NOTICE
 * This file was created as part of the experimental CaribeOS RV32IMACSU
 * port of Apple XNU 2050.48.11 on 2026-07-14.
 */

#line 1
#include <mach/clock_types.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <kern/clock.h>
#include <kern/etimer.h>
#include <machine/bootinfo.h>
#include <machine/cpu_data.h>
#include <machine/early_print.h>
#include <machine/machine_cpu.h>
#include <machine/machine_routines.h>
#include <machine/timer.h>
#include <riscv32/sbi.h>
#include <stdint.h>

#define RISCV32_DEFAULT_TIMEBASE_HZ	10000000ULL
#define RISCV32_NSEC_PER_SEC		1000000000ULL
#define RISCV32_SIE_STIE		0x00000020U
#define RISCV32_SSTATUS_SPP		0x00000100U
#define RISCV32_VIRT_RTC		0x00101000U

extern int rtclock_config(void);
extern int rtclock_init(void);
long PEGetGMTTimeOfDay(void);

kern_return_t rtclock_gettime(mach_timespec_t *cur_time);
kern_return_t rtclock_getattr(clock_flavor_t flavor, clock_attr_t attr,
    mach_msg_type_number_t *count);
kern_return_t calend_gettime(mach_timespec_t *cur_time);
kern_return_t calend_getattr(clock_flavor_t flavor, clock_attr_t attr,
    mach_msg_type_number_t *count);

static uint64_t riscv32_timebase_hz = RISCV32_DEFAULT_TIMEBASE_HZ;
/* Published once by the boot CPU before any secondary hart is started. */
static uint64_t riscv32_epoch_ns;

__attribute__((weak)) struct clock_ops sysclk_ops = {
	rtclock_config,
	rtclock_init,
	rtclock_gettime,
	rtclock_getattr
};

__attribute__((weak)) struct clock_ops calend_ops = {
	0,
	0,
	calend_gettime,
	calend_getattr
};

struct clock clock_list[] = {
	{ &sysclk_ops, 0, 0 },
	{ &calend_ops, 0, 0 }
};

int clock_count = sizeof(clock_list) / sizeof(clock_list[0]);

static void
riscv32_timer_configure_timebase(void)
{
	const riscv32_bootinfo_t *bootinfo = riscv32_bootinfo();

	if (bootinfo != (const riscv32_bootinfo_t *)0 &&
	    bootinfo->timebase_hz != 0) {
		riscv32_timebase_hz = bootinfo->timebase_hz;
	}
}

static uint64_t
riscv32_ticks_to_abstime(uint64_t ticks)
{
	uint64_t secs = ticks / riscv32_timebase_hz;
	uint64_t rem = ticks % riscv32_timebase_hz;

	return secs * RISCV32_NSEC_PER_SEC +
	    (rem * RISCV32_NSEC_PER_SEC) / riscv32_timebase_hz;
}

static uint64_t
riscv32_abstime_to_ticks(uint64_t abstime)
{
	uint64_t secs = abstime / RISCV32_NSEC_PER_SEC;
	uint64_t rem = abstime % RISCV32_NSEC_PER_SEC;

	return secs * riscv32_timebase_hz +
	    (rem * riscv32_timebase_hz) / RISCV32_NSEC_PER_SEC;
}

static void
riscv32_abstime_to_timespec(uint64_t abstime, clock_sec_t *secs,
    clock_nsec_t *nanosecs)
{
	*secs = (clock_sec_t)(abstime / RISCV32_NSEC_PER_SEC);
	*nanosecs = (clock_nsec_t)(abstime % RISCV32_NSEC_PER_SEC);
}

uint64_t
riscv32_timer_read(void)
{
	return riscv32_sbi_rdtime();
}

void
riscv32_timer_enable(void)
{
	uint32_t mask = RISCV32_SIE_STIE;

	__asm__ volatile("csrs sie, %0" :: "r"(mask) : "memory");
}

int
rtclock_config(void)
{
	const riscv32_bootinfo_t *info = riscv32_bootinfo();
	volatile const uint32_t *rtc;
	uint32_t low, high;
	uint64_t sample, uptime;

	riscv32_timer_configure_timebase();
	if (info == NULL || info->goldfish_rtc_base != RISCV32_VIRT_RTC ||
	    info->goldfish_rtc_size != 0x1000U) {
		riscv32_early_puts("[XNU-CaribeOS] clock: no virt RTC; uptime only\n");
		return 1;
	}

	/* The Goldfish low word latches the high word. Sample only here,
	 * under the supervisor identity map, not in a user pmap or IRQ. */
	rtc = (volatile const uint32_t *)(uintptr_t)RISCV32_VIRT_RTC;
	__asm__ volatile("fence iorw, iorw" ::: "memory");
	low = rtc[0];
	__asm__ volatile("fence iorw, iorw" ::: "memory");
	high = rtc[1];
	__asm__ volatile("fence iorw, iorw" ::: "memory");
	uptime = mach_absolute_time();
	sample = ((uint64_t)high << 32) | low;
	if (sample <= uptime || sample > INT64_MAX) {
		riscv32_early_puts("[XNU-CaribeOS] clock: invalid RTC; uptime only\n");
		return 1;
	}
	riscv32_epoch_ns = sample - uptime;
	riscv32_early_puts("[XNU-CaribeOS] clock: google,goldfish-rtc UTC ns=");
	riscv32_early_puthex32(high);
	riscv32_early_puts(":");
	riscv32_early_puthex32(low);
	riscv32_early_puts("\n");
	return 1;
}

uint64_t
riscv32_realtime_ns(void)
{
	return riscv32_epoch_ns + mach_absolute_time();
}

uint64_t
riscv32_boot_epoch_ns(void)
{
	return riscv32_epoch_ns;
}

/* The legacy platform calendar uses signed long on RV32. Do not
 * wrap it in 2038; the time64 syscall still has the full epoch. */
__attribute__((weak)) long
PEGetGMTTimeOfDay(void)
{
	uint64_t secs = riscv32_realtime_ns() / RISCV32_NSEC_PER_SEC;
	return riscv32_epoch_ns && secs <= INT32_MAX ? (long)secs : 0;
}

int
rtclock_init(void)
{
	cpu_init();
	clock_timebase_init();
	if (get_cpu_number() == 0 && PEGetGMTTimeOfDay() > 0) {
		clock_sec_t secs;
		clock_nsec_t nsecs;

		clock_initialize_calendar();
		clock_get_calendar_nanotime(&secs, &nsecs);
		riscv32_early_puts("[XNU-CaribeOS] Mach calendar UTC seconds=");
		riscv32_early_putdec(secs);
		riscv32_early_puts("\n");
	}
	ml_init_lock_timeout();
	ml_init_delay_spin_threshold(10);
	riscv32_timer_enable();
	etimer_resync_deadlines();
	return 1;
}

void
clock_get_system_microtime(clock_sec_t *secs, clock_usec_t *microsecs)
{
	uint64_t now = mach_absolute_time();
	clock_nsec_t nsecs;

	riscv32_abstime_to_timespec(now, secs, &nsecs);
	*microsecs = nsecs / 1000U;
}

void
clock_get_system_nanotime(clock_sec_t *secs, clock_nsec_t *nanosecs)
{
	riscv32_abstime_to_timespec(mach_absolute_time(), secs, nanosecs);
}

__attribute__((weak)) kern_return_t
rtclock_gettime(mach_timespec_t *cur_time)
{
	clock_sec_t secs;
	clock_nsec_t nanosecs;

	clock_get_system_nanotime(&secs, &nanosecs);
	cur_time->tv_sec = (unsigned int)secs;
	cur_time->tv_nsec = nanosecs;
	return KERN_SUCCESS;
}

__attribute__((weak)) kern_return_t
calend_gettime(mach_timespec_t *cur_time)
{
	return rtclock_gettime(cur_time);
}

__attribute__((weak)) kern_return_t
rtclock_getattr(clock_flavor_t flavor, clock_attr_t attr,
    mach_msg_type_number_t *count)
{
	if (*count != 1) {
		return KERN_FAILURE;
	}

	switch (flavor) {
	case CLOCK_GET_TIME_RES:
	case CLOCK_ALARM_CURRES:
	case CLOCK_ALARM_MINRES:
	case CLOCK_ALARM_MAXRES:
		*(clock_res_t *)attr = RISCV32_NSEC_PER_SEC / 100U;
		return KERN_SUCCESS;
	default:
		return KERN_INVALID_VALUE;
	}
}

__attribute__((weak)) kern_return_t
calend_getattr(clock_flavor_t flavor, clock_attr_t attr,
    mach_msg_type_number_t *count)
{
	if (flavor == CLOCK_GET_TIME_RES) {
		return rtclock_getattr(flavor, attr, count);
	}
	if (*count != 1) {
		return KERN_FAILURE;
	}
	switch (flavor) {
	case CLOCK_ALARM_CURRES:
	case CLOCK_ALARM_MINRES:
	case CLOCK_ALARM_MAXRES:
		*(clock_res_t *)attr = 0;
		return KERN_SUCCESS;
	default:
		return KERN_INVALID_VALUE;
	}
}

void
clock_gettimeofday_set_commpage(uint64_t abstime, uint64_t epoch,
    uint64_t offset, clock_sec_t *secs, clock_usec_t *microsecs)
{
	clock_nsec_t nsecs;

	riscv32_abstime_to_timespec(abstime + offset, secs, &nsecs);
	*secs += (clock_sec_t)epoch;
	*microsecs = nsecs / 1000U;
}

void
clock_timebase_info(mach_timebase_info_t info)
{
	info->numer = 1;
	info->denom = 1;
}

void
rtclock_intr(riscv_saved_state_t *state)
{
	int user_mode = (state->csr.sstatus & RISCV32_SSTATUS_SPP) == 0;

	etimer_intr(user_mode, state->thread.pc);
}

int
setPop(uint64_t time)
{
	uint64_t now = mach_absolute_time();
	uint64_t delta = 0;

	if (time == 0 || time == EndOfAllTime) {
		current_cpu_datap()->rtclock_timer.deadline = EndOfAllTime;
		riscv32_sbi_set_timer(UINT64_MAX);
		return 0;
	}

	current_cpu_datap()->rtclock_timer.deadline = time;
	riscv32_sbi_set_timer(riscv32_abstime_to_ticks(time));
	if (time > now) {
		delta = time - now;
	}
	if (delta > INT32_MAX) {
		return INT32_MAX;
	}
	return (int)delta;
}

uint64_t
mach_absolute_time(void)
{
	return riscv32_ticks_to_abstime(riscv32_timer_read());
}

void
clock_interval_to_absolutetime_interval(uint32_t interval,
    uint32_t scale_factor, uint64_t *result)
{
	*result = (uint64_t)interval * scale_factor;
}

void
absolutetime_to_microtime(uint64_t abstime, clock_sec_t *secs,
    clock_usec_t *microsecs)
{
	clock_nsec_t nsecs;

	riscv32_abstime_to_timespec(abstime, secs, &nsecs);
	*microsecs = nsecs / 1000U;
}

void
absolutetime_to_nanotime(uint64_t abstime, clock_sec_t *secs,
    clock_nsec_t *nanosecs)
{
	riscv32_abstime_to_timespec(abstime, secs, nanosecs);
}

void
nanotime_to_absolutetime(clock_sec_t secs, clock_nsec_t nanosecs,
    uint64_t *result)
{
	*result = ((uint64_t)secs * RISCV32_NSEC_PER_SEC) + nanosecs;
}

void
absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result)
{
	*result = abstime;
}

void
nanoseconds_to_absolutetime(uint64_t nanoseconds, uint64_t *result)
{
	*result = nanoseconds;
}
