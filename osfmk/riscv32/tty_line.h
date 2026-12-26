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
 * Created by h0nda1337, 2026-12-26: shared per-device TTY line state.
 * Line discipline extracted from riscv32/tty.c, 2026-07-14.
 * Modified 2026-12-26: common termios mode transitions with pending input.
 */
#ifndef _RISCV32_TTY_LINE_H_
#define _RISCV32_TTY_LINE_H_

#include <machine/tty.h>

#define RISCV32_TTY_INPUT_SIZE	2048U
#define RISCV32_TTY_LINE_SIZE	256U
#define RISCV32_TTY_ECHO_SIZE	512U
#define RISCV32_TTY_READ_CHUNK	256U

#define RISCV32_TTY_IFLAG_IGNCR	0x00000080U
#define RISCV32_TTY_IFLAG_ICRNL	0x00000100U
#define RISCV32_TTY_OFLAG_OPOST	0x00000001U
#define RISCV32_TTY_OFLAG_ONLCR	0x00000004U
#define RISCV32_TTY_LFLAG_ISIG	0x00000001U
#define RISCV32_TTY_LFLAG_ICANON 0x00000002U
#define RISCV32_TTY_LFLAG_ECHO	0x00000008U
#define RISCV32_TTY_LFLAG_ECHOE	0x00000010U
#define RISCV32_TTY_LFLAG_ECHOK	0x00000020U
#define RISCV32_TTY_LFLAG_NOFLSH 0x00000080U
#define RISCV32_TTY_CC_VINTR	0U
#define RISCV32_TTY_CC_VQUIT	1U
#define RISCV32_TTY_CC_VERASE	2U
#define RISCV32_TTY_CC_VKILL	3U
#define RISCV32_TTY_CC_VEOF	4U
#define RISCV32_TTY_CC_VTIME	5U
#define RISCV32_TTY_CC_VMIN	6U
#define RISCV32_TTY_CC_VSUSP	10U
#define RISCV32_TTY_CC_OFFSET	17U

#define RISCV32_TTY_EINTR	4U
#define RISCV32_TTY_EAGAIN	11U
#define RISCV32_TTY_EFAULT	14U
#define RISCV32_TTY_SIGINT	2U
#define RISCV32_TTY_SIGQUIT	3U
#define RISCV32_TTY_SIGTSTP	20U

typedef struct riscv32_tty_state {
	uint32_t uart_base;
	uint32_t uart_irq;
	uint8_t termios[RISCV32_TTY_TERMIOS_SIZE];
	uint8_t input[RISCV32_TTY_INPUT_SIZE];
	uint8_t input_eol[RISCV32_TTY_INPUT_SIZE];
	uint32_t input_head;
	uint32_t input_tail;
	uint32_t input_count;
	uint8_t line[RISCV32_TTY_LINE_SIZE];
	uint32_t line_count;
	uint32_t eof_pending;
	uint8_t echo[RISCV32_TTY_LINE_SIZE * 3U];
	uint32_t echo_capacity;
	uint32_t echo_head;
	uint32_t echo_tail;
	uint32_t echo_count;
	uint32_t input_sequence;
	uint32_t foreground_pgid;
	uint32_t session_id;
	riscv32_tty_stats_t stats;
} riscv32_tty_state_t;

static inline uint32_t
riscv32_tty_get_u32(const uint8_t *bytes, uint32_t offset)
{
	return (uint32_t)bytes[offset] |
	    ((uint32_t)bytes[offset + 1U] << 8) |
	    ((uint32_t)bytes[offset + 2U] << 16) |
	    ((uint32_t)bytes[offset + 3U] << 24);
}

static inline void
riscv32_tty_put_u32(uint8_t *bytes, uint32_t offset, uint32_t value)
{
	bytes[offset] = (uint8_t)value;
	bytes[offset + 1U] = (uint8_t)(value >> 8);
	bytes[offset + 2U] = (uint8_t)(value >> 16);
	bytes[offset + 3U] = (uint8_t)(value >> 24);
}

/* The owning device serializes access, including input and echo rings. */
void riscv32_tty_set_default_termios(riscv32_tty_state_t *tty);
void riscv32_tty_apply_termios_locked(riscv32_tty_state_t *tty,
    const uint8_t termios[RISCV32_TTY_TERMIOS_SIZE], boolean_t flush_input);
boolean_t riscv32_tty_receive_locked(riscv32_tty_state_t *tty, uint8_t byte,
    uint32_t *signal_out, uint32_t *pgid_out, uint32_t *sid_out);
uint32_t riscv32_tty_copy_ready_locked(riscv32_tty_state_t *tty,
    uint32_t user_buffer, uint32_t count, uint32_t *copied_out);
uint32_t riscv32_tty_signal_group(uint32_t pgid, uint32_t sid, uint32_t signal);

#endif
