/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * The host as the CSPRNG's entropy source, for a CPU without a generator
 * the kernel can use: arm64 cores without FEAT_RNG (Apple's, among
 * others), where LIBUKRANDOM_LCPU cannot work.  libukrandom seeds from it
 * at boot and reseeds from it on hl_resume(), so each guest restored from
 * one snapshot draws a stream of its own.
 */

#include <errno.h>
#include <uk/boot/earlytab.h>
#include <uk/plat/common/bootinfo.h>
#include <uk/print.h>
#include <uk/random/driver.h>

#include <hyperlight/hcall.h>

static int hyperlight_entropy(__u8 *buf, __sz size, int runtime)
{
	/* hluk serves at most 4 KiB per call; 256-byte calls stay well inside
	 * one transport buffer, and a seed is only 32 bytes.
	 */
	while (size) {
		__sz n = size < 256 ? size : 256;

		int rc = runtime ? hl_call_get_random_bytes_async(buf, n) :
				   hl_call_get_random_bytes(buf, n);

		if (rc < 0)
			return runtime ? rc : -EIO;
		buf += n;
		size -= n;
	}
	return 0;
}

static int hyperlight_random_bytes(__u8 *buf, __sz size)
{
	return hyperlight_entropy(buf, size, 1);
}

/* Reseeding may run under the software generator's spinlock. */
static int hyperlight_seed_bytes(__u8 *buf, __sz size)
{
	return hyperlight_entropy(buf, size, 0);
}

static struct uk_random_driver_ops hyperlight_random_ops = {
	.random_bytes = hyperlight_random_bytes,
	.seed_bytes = hyperlight_seed_bytes,
	.seed_bytes_fb = hyperlight_seed_bytes,
};

static struct uk_random_driver hyperlight_random_driver = {
	.name = "Hyperlight host",
	.ops = &hyperlight_random_ops,
};

static int hyperlight_random_init(struct ukplat_bootinfo *bi __unused)
{
	int rc = uk_random_init(&hyperlight_random_driver);

	/* Critical, as for any driver: the CSPRNG must not run unseeded. */
	if (unlikely(rc))
		uk_pr_err("Could not seed the CSPRNG from the host (%d)\n", rc);
	return rc;
}

UK_BOOT_EARLYTAB_ENTRY(hyperlight_random_init, UK_RANDOM_EARLY_DRIVER_PRIO);

#if CONFIG_LIBUKRANDOM_DEVFS && CONFIG_LIBVFSCORE
#include <devfs/device.h>
#include <vfscore/uio.h>

/* The legacy hwrng adapter returns a byte count as an errno. Keep the
 * host-entropy device's parkable I/O and errno translation platform-local.
 */
static int hyperlight_hwrng_read(struct device *dev __unused,
				struct uio *uio, int flags __unused)
{
	ssize_t before = uio->uio_resid;

	for (int i = 0; i < uio->uio_iovcnt && uio->uio_resid; i++) {
		__sz n = MIN(uio->uio_iov[i].iov_len, (__sz)uio->uio_resid);
		int rc = hyperlight_random_bytes(uio->uio_iov[i].iov_base, n);

		if (rc)
			return before == uio->uio_resid ? -rc : 0;
		uio->uio_resid -= n;
		uio->uio_offset += n;
	}
	return 0;
}

static int hyperlight_hwrng_write(struct device *dev __unused,
				 struct uio *uio __unused, int flags __unused)
{
	return EPERM;
}

static struct devops hyperlight_hwrng_ops = {
	.open = dev_noop_open,
	.close = dev_noop_close,
	.read = hyperlight_hwrng_read,
	.write = hyperlight_hwrng_write,
	.ioctl = dev_noop_ioctl,
};

static struct driver hyperlight_hwrng_driver = {
	.devops = &hyperlight_hwrng_ops,
	.name = "hwrng",
};

static int hyperlight_hwrng_init(struct uk_init_ctx *ictx __unused)
{
	struct device *old;
	int rc = device_open("hwrng", 0, &old);

	if (rc)
		goto fail;
	rc = device_close(old);
	if (rc)
		goto fail;
	rc = device_destroy(old);
	if (rc)
		goto fail;
	rc = device_create(&hyperlight_hwrng_driver, "hwrng", D_CHR, NULL);
	if (!rc)
		return 0;
fail:
	uk_pr_err("hyperlight: cannot install host entropy device: %d\n", rc);
	return -rc;
}

uk_late_initcall(hyperlight_hwrng_init, 0x0);
#endif
