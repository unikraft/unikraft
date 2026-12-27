/* SPDX-License-Identifier: ISC */
/*
 * Author(s): Dan Williams <djwillia@us.ibm.com>
 *            Martin Lucina <martin.lucina@docker.com>
 *            Simon Kuenzer <simon.kuenzer@neclab.eu>
 *
 * Copyright (c) 2016, IBM
 *           (c) 2016-2017 Docker, Inc.
 *           (c) 2017-2018, NEC Europe Ltd.
 *
 * Permission to use, copy, modify, and/or distribute this software
 * for any purpose with or without fee is hereby granted, provided
 * that the above copyright notice and this permission notice appear
 * in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL
 * WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE
 * AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS
 * OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT,
 * NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN
 * CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <uk/arch/limits.h> /* for __PAGE_SIZE */
#include <uk/plat/common/common.lds.h>

/*
 * Keep TLS sections inside the data segment instead of emitting
 * separate tls and tls_load program headers. When .tdata is empty,
 * the linker otherwise emits an empty PT_LOAD segment at the same
 * physical address as the data segment, which GNU GRUB 2.12 rejects
 * with "error: overlap detected.". The kernel reads the TLS template
 * via _tls_start and _etdata symbols rather than PT_TLS.
 */
#undef UK_SEGMENT_TLS
#define UK_SEGMENT_TLS
#undef UK_SEGMENT_TLS_LOAD
#define UK_SEGMENT_TLS_LOAD :data

#define BASE_ADDR 0x100000

PHDRS
{
#if CONFIG_ELF_PHDRS_IN_PT_LOAD
	phdrs PT_PHDR PHDRS;
	headers PT_LOAD PHDRS FILEHDR FLAGS(PHDRS_PF_R);
#endif /* CONFIG_ELF_PHDRS_IN_PT_LOAD */
	text PT_LOAD FLAGS(PHDRS_PF_RX);
	rodata PT_LOAD FLAGS(PHDRS_PF_R);
	data PT_LOAD;
	stack PT_GNU_STACK FLAGS(PHDRS_PF_RW);
}

SECTIONS
{
#if CONFIG_ELF_PHDRS_IN_PT_LOAD
	PROVIDE(__executable_start = BASE_ADDR);
	. = BASE_ADDR + SIZEOF_HEADERS;
	PROVIDE(__phdr = .);
#endif /* CONFIG_ELF_PHDRS_IN_PT_LOAD */

	. = BASE_ADDR;
	_base_addr = BASE_ADDR;	/* Symbol to represent the load base address */

#if CONFIG_ELF_PHDRS_IN_PT_LOAD
	.headers :
	{
		/* prevent linker gc from removing multiboot header */
		KEEP (*(.data.boot))
		KEEP (*(.data.boot.*))
	} :headers
#endif /* CONFIG_ELF_PHDRS_IN_PT_LOAD */

	/* Code */
	_text = .;
	.text :
	{
#if !CONFIG_ELF_PHDRS_IN_PT_LOAD
		/* prevent linker gc from removing multiboot header */
		KEEP (*(.data.boot))
		KEEP (*(.data.boot.*))
#endif /* !CONFIG_ELF_PHDRS_IN_PT_LOAD */
		*(.text.boot)
		*(.text.boot.*)

		*(.text)
		*(.text.*)
	} :text
	_etext = .;

	/* Read-only data */
	. = ALIGN(__PAGE_SIZE);
	_rodata = .;
	.rodata :
	{
		*(.rodata)
		*(.rodata.*)
	} :rodata
	_erodata = .;

	EXCEPTION_SECTIONS

	CTORTAB_SECTION

	INITTAB_SECTION

	EVENTTAB_SECTION

	/* Constructor tables (read-only) */
	. = ALIGN(0x8);
	_ctors = .;
	.preinit_array : {
		PROVIDE_HIDDEN (__preinit_array_start = .);
		KEEP (*(.preinit_array))
		PROVIDE_HIDDEN (__preinit_array_end = .);
	}

	. = ALIGN(0x8);
	.init_array : {
		PROVIDE_HIDDEN (__init_array_start = .);
		KEEP (*(SORT_BY_INIT_PRIORITY(.init_array.*) SORT_BY_INIT_PRIORITY(.ctors.*)))
		KEEP (*(.init_array .ctors))
		PROVIDE_HIDDEN (__init_array_end = .);
	}
	_ectors = .;

	TLS_SECTIONS

	DATA_SECTIONS

	_end = .;

	.comment       0 : { *(.comment) }
	DEBUG_SYMBOLS

	DISCARDS
}
