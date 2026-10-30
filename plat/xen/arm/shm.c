/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <string.h>
#include <libfdt.h>
#include <xen-arm/os.h>
#include <xen-arm/mm.h>
#include <xen-arm/shm.h>
#include <uk/arch/types.h>
#include <uk/boot/earlytab.h>
#include <uk/essentials.h>
#include <uk/init.h>
#include <uk/ofw/fdt.h>
#include <uk/plat/pal/page.h>
#include <uk/print.h>
#include <uk/pt.h>

#define DT_SHM_COMPAT "xen,shared-memory-v1"

#define DT_GET_NEXT_SHM(dtb, node) \
	fdt_node_offset_by_compatible((dtb), (node), DT_SHM_COMPAT)

#define DT_GET_FIRST_SHM(dtb) \
	DT_GET_NEXT_SHM((dtb), -1)

#define DT_FOREACH_SHM(dtb, _item_name)				\
	for (int _item_name = DT_GET_FIRST_SHM(dtb);		\
	     _item_name >= 0;					\
	     _item_name = DT_GET_NEXT_SHM(dtb, _item_name))

#define SHM_PT_ATTR_BASE					\
		(UK_PLAT_NATIVE_PAGE_ATTR_TYPE_NORMAL_WB	\
		| UK_ARCH_ARM64_PTE_ATTR_SH(UK_ARCH_ARM64_PTE_ATTR_SH_IS))

#define SHM_PT_ATTR_RO	\
	(SHM_PT_ATTR_BASE | UK_PAL_PAGE_ATTR_PROT_READ)

#define SHM_PT_ATTR_RW	\
	(SHM_PT_ATTR_RO | UK_PAL_PAGE_ATTR_PROT_WRITE)

struct uk_shm_entry {
	char id[UK_PLAT_XEN_SHM_ID_MAXLEN];
	__paddr_t paddr;
	__vaddr_t vaddr;
	__sz size;
	unsigned long attr;
};

static lpae_t large_pgtbl[Ln_ENTRIES] __align(PAGE_SIZE);
static lpae_t pgtbl[SHM_NR_L3_TABLES][Ln_ENTRIES] __align(PAGE_SIZE);

static __vaddr_t shm_next_va = FIX_SHM_START;

static struct uk_shm_entry shm_entries[CONFIG_XEN_SHM_MAX_ENTRIES];
static int shm_count;

static __bool shm_is_sealed;

static inline struct uk_shm_entry *shm_get_entry_by_id(const char *id)
{
	for (int i = 0; i < shm_count; i++) {
		if (!strncmp(shm_entries[i].id, id, UK_PLAT_XEN_SHM_ID_MAXLEN))
			return &shm_entries[i];
	}

	return NULL;
}

static int shm_link(__vaddr_t va, unsigned int lvl, void *tbl)
{
	__vaddr_t tv = (__vaddr_t)tbl;
	int rc = uk_pt_table_create(tv, lvl - 1);

	if (unlikely(rc))
		return rc;

	return uk_pt_table_link(&uk_plat_xen_pt, va, lvl,
				uk_pt_frame_paddr(tv),
				UK_PT_TMPL_NONE, UK_PT_TMPL_LEVEL_NONE);
}

/* Put the shm page tables into the hierarchy */
static int shm_pt_init(void)
{
	__vaddr_t vaddr = FIX_SHM_START;
	int rc;

	rc = shm_link(vaddr, UK_PAL_PT_LEVELS - 1, large_pgtbl);
	if (unlikely(rc))
		return rc;

	/* Link in pages tables (4KiB) */
	for (size_t i = 0; i < SHM_NR_L3_TABLES; i++) {
		rc = shm_link(vaddr, UK_PAL_PAGE_LARGE_LEVEL, pgtbl[i]);
		if (unlikely(rc))
			return rc;

		vaddr += UK_PAL_PAGE_LARGE_SIZE;
	}

	return 0;
}

static int shm_map_region(struct uk_shm_entry *ent, unsigned long page_attr)
{
	int rc;
	__sz mapped = 0;

	if (unlikely(ent->size > FIX_SHM_TOP - shm_next_va)) {
		uk_pr_err("%s: mapping exceeds available VA space\n",
			  __func__);
		return -ENOMEM;
	}

	for (__sz i = 0; i < (ent->size >> PAGE_SHIFT); i++) {
		rc = uk_pt_map(&uk_plat_xen_pt,
			       shm_next_va + mapped, ent->paddr + mapped,
			       UK_PAL_PAGE_LEVEL, page_attr,
			       UK_PT_TMPL_NONE, UK_PT_TMPL_LEVEL_NONE);

		if (unlikely(rc)) {
			uk_pr_err("%s: could not map pa=0x%lx: %d\n",
				  __func__, (unsigned long)ent->paddr, rc);

			while (mapped) {
				mapped -= PAGE_SIZE;
				uk_pt_unmap(&uk_plat_xen_pt,
					    shm_next_va + mapped,
					    UK_PAL_PAGE_LEVEL,
					    __NULL);
			}

			return -EFAULT;
		}

		mapped += PAGE_SIZE;
	}

	ent->vaddr = shm_next_va;
	shm_next_va += mapped;

	return 0;
}

static int shm_set_attr(struct uk_shm_entry *ent, unsigned long page_attr)
{
	int rc;

	for (__sz i = 0; i < ent->size >> PAGE_SHIFT; i++) {
		rc = uk_pt_set_attr(&uk_plat_xen_pt,
				    ent->vaddr + i * PAGE_SIZE,
				    UK_PAL_PAGE_LEVEL,
				    page_attr);

		/* Rollback previous permission on pages already configured */
		if (unlikely(rc)) {
			while (i--) {
				uk_pt_set_attr(&uk_plat_xen_pt,
					       ent->vaddr + i * PAGE_SIZE,
					       UK_PAL_PAGE_LEVEL,
					       ent->attr);
			}

			return -EIO;
		}
	}

	return 0;
}

static inline __bool is_shm_id_invalid(int plen, const char *id)
{
	return plen < 1 ||
		plen > UK_PLAT_XEN_SHM_ID_MAXLEN ||
		id[plen - 1] != '\0';
}

static inline __bool is_shm_misaligned(__u64 paddr, __u64 size)
{
	return (paddr & ~PAGE_MASK) || (size & ~PAGE_MASK) || !size;
}

static inline __bool is_nonzero_offset(int plen, const __u64 *offset)
{
	return plen == sizeof(*offset) && offset && fdt64_ld(offset);
}

#define WARN_SKIP(msg, ...) \
	uk_pr_warn("%s: " msg ", skipping\n", __func__, ##__VA_ARGS__)

static int shm_init(struct ukplat_bootinfo *bi __unused)
{
	const void *dtb = HYPERVISOR_dtb;
	__u64 paddr, size;
	const __u64 *offset;
	const char *id;
	int plen;
	int rc;

	rc = shm_pt_init();
	if (unlikely(rc)) {
		uk_pr_err("%s: could not link page tables: %d\n",
			  __func__, rc);
		return 0;
	}

	DT_FOREACH_SHM(dtb, node) {
		if (unlikely(shm_count >= CONFIG_XEN_SHM_MAX_ENTRIES)) {
			uk_pr_err("%s: too many shm entries\n", __func__);
			return 0;
		}

		rc = fdt_get_address(dtb, node, 0, &paddr, &size);
		if (unlikely(rc)) {
			WARN_SKIP("invalid address/size");
			continue;
		}

		if (unlikely(is_shm_misaligned(paddr, size))) {
			WARN_SKIP("region not page-aligned pa=0x%lx sz=0x%lx",
				  (unsigned long)paddr, (unsigned long)size);
			continue;
		}

		offset = fdt_getprop(dtb, node, "xen,offset", &plen);
		if (unlikely(is_nonzero_offset(plen, offset))) {
			WARN_SKIP("unsupported non-zero 'xen,offset'");
			continue;
		}

		/* NB: Xen's boot device tree receives property xen,shm-id,
		 *     but passes xen,id to booting domains
		 */
		id = fdt_getprop(dtb, node, "xen,id", &plen);
		if (unlikely(!id)) {
			WARN_SKIP("missing xen,id");
			continue;
		}

		if (unlikely(is_shm_id_invalid(plen, id))) {
			WARN_SKIP("id is not a valid string");
			continue;
		}

		shm_entries[shm_count].vaddr = 0;
		shm_entries[shm_count].paddr = paddr;
		shm_entries[shm_count].size = size;
		shm_entries[shm_count].attr = SHM_PT_ATTR_BASE;
		strncpy(shm_entries[shm_count].id, id,
			UK_PLAT_XEN_SHM_ID_MAXLEN - 1);
		shm_count++;

		uk_pr_debug("%s: shm id=%s pa=0x%lx sz=0x%lx\n",
			    __func__, id, (unsigned long)paddr,
			    (unsigned long)size);
	}

	return 0;
}

/* Init after the console has started (at UK_PRIO_AFTER(UK_PRIO_EARLIEST)),
 * so that errors/warnings are visible on the console
 */
#define CONSOLE_PRIO UK_PRIO_AFTER(UK_PRIO_EARLIEST)
UK_BOOT_EARLYTAB_ENTRY(shm_init, UK_PRIO_AFTER(CONSOLE_PRIO));

static inline int shm_get_reg(const struct uk_shm_entry *ent,
			      void **vaddr, __sz *len)
{
	if (vaddr)
		*vaddr = (void *)ent->vaddr;

	if (len)
		*len = ent->size;

	return 0;
}

static inline int shm_check_args(const char *id, enum uk_plat_xen_shm_attr attr,
				 unsigned long *page_attr)
{
	if (unlikely(!id))
		return -EINVAL;

	switch (attr) {
	case UK_PLAT_XEN_SHM_RO:
		*page_attr = SHM_PT_ATTR_RO;
		break;
	case UK_PLAT_XEN_SHM_RW:
		*page_attr = SHM_PT_ATTR_RW;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

int uk_plat_xen_shm_map(const char *id, enum uk_plat_xen_shm_attr attr,
			void **vaddr, __sz *len)
{
	int rc;
	unsigned long page_attr;
	struct uk_shm_entry *ent;

	rc = shm_check_args(id, attr, &page_attr);
	if (unlikely(rc))
		return rc;

	ent = shm_get_entry_by_id(id);
	if (unlikely(!ent))
		return -ENOENT;
	else if (unlikely(shm_is_sealed))
		return -EPERM;
	else if (unlikely(ent->vaddr))
		return -EEXIST;

	rc = shm_map_region(ent, page_attr);
	if (unlikely(rc))
		return rc;

	ent->attr = page_attr;
	return shm_get_reg(ent, vaddr, len);
}

int uk_plat_xen_shm_set_attr(const char *id, enum uk_plat_xen_shm_attr attr)
{
	int rc;
	unsigned long page_attr;
	struct uk_shm_entry *ent;

	rc = shm_check_args(id, attr, &page_attr);
	if (unlikely(rc))
		return rc;

	ent = shm_get_entry_by_id(id);
	if (unlikely(!ent))
		return -ENOENT;
	else if (unlikely(shm_is_sealed))
		return -EPERM;
	else if (unlikely(!ent->vaddr))
		return -EBADSLT;

	rc = shm_set_attr(ent, page_attr);
	if (unlikely(rc))
		return rc;

	ent->attr = page_attr;
	return 0;
}

int uk_plat_xen_shm_get(const char *id, void **vaddr, __sz *len)
{
	struct uk_shm_entry *ent;

	if (unlikely(!id))
		return -EINVAL;

	ent = shm_get_entry_by_id(id);
	if (unlikely(!ent))
		return -ENOENT;

	if (unlikely(!ent->vaddr))
		return -EBADSLT;

	return shm_get_reg(ent, vaddr, len);
}

void uk_plat_xen_shm_seal(void)
{
	shm_is_sealed = __true;
}

#if CONFIG_XEN_SHM_SEAL
static int shm_seal_init(struct uk_init_ctx *ctx __unused)
{
	uk_plat_xen_shm_seal();
	return 0;
}
uk_late_initcall_prio(shm_seal_init, 0, UK_PRIO_LATEST);
#endif /* CONFIG_XEN_SHM_SEAL */
