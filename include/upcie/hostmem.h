// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * Host memory utilities
 * =====================
 *
 * @file hostmem.h
 * @version 0.13.1
 */

enum hostmem_backend {
	HOSTMEM_BACKEND_UNKNOWN = 0x0,
	HOSTMEM_BACKEND_MEMFD = 0x1,
	HOSTMEM_BACKEND_HUGETLBFS = 0x2,
};

struct dmabuf;

static inline int
hostmem_internal_memfd_create(const char *name, unsigned int flags)
{
	return syscall(SYS_memfd_create, name, flags);
}

/**
 * Consult "/proc/self/pagemap" for the given va-space address
 *
 * NOTE: The implementation assumes 55bit VA-space, is this assumption safe?
 *
 * @param virt The address in the process virtual-address space to resolve the
 * physical address for
 * @param phys Pointer to where the physical address should be recorded
 *
 * @returns On success, 0 is returned. On error, negative errno is return to
 * indicate the error.
 *
 */
static inline int
hostmem_pagemap_virt_to_phys(void *virt, uint64_t *phys)
{
	const int pagemap_entry_bytes = 8;
	const uint64_t pfn_mask = ((1ULL << 55) - 1);
	const int pgsz = getpagesize();
	uint64_t entry = 0;
	uint64_t virt_pfn = (uint64_t)virt / pgsz;
	uint64_t phys_pfn;
	int fd;

	fd = open("/proc/self/pagemap", O_RDONLY);
	if (fd < 0) {
		UPCIE_DEBUG("FAILED: open(pagemap); errno(%d), fd(%d)", errno, fd);
		return -errno;
	}

	if (pread(fd, &entry, pagemap_entry_bytes, virt_pfn * pagemap_entry_bytes) !=
	    pagemap_entry_bytes) {
		UPCIE_DEBUG("FAILED: pread(pagemap); errno(%d)", errno);
		close(fd);
		return -errno;
	}

	if (!(entry & (1ULL << 63))) {
		UPCIE_DEBUG("FAILED: Page not present");
		close(fd);
		return -EINVAL;
	}

	phys_pfn = entry & pfn_mask;
	*phys = (phys_pfn * pgsz) + ((uint64_t)virt % pgsz);

	close(fd);

	return 0;
}

/**
 * Whether [va, va + nbytes) lies entirely in pages of exactly `pagesize`
 *
 * Read from /proc/self/smaps, and only hugetlb mappings count. Hugetlb pages are
 * not swapped, and they move only when something explicitly migrates them, so
 * the physical address pagemap reports for them stays valid; any other page may
 * move underneath a device that was given its address.
 *
 * @return 0 when it does, -EOPNOTSUPP when any of it does not, other negative
 *         errno on failure
 */
static inline int
hostmem_range_pagesize_is(uint64_t va, size_t nbytes, size_t pagesize)
{
	uint64_t start = 0, end = 0, covered = va;
	char line[512];
	int in = 0, ok = 1, bol = 1;
	FILE *fp;

	fp = fopen("/proc/self/smaps", "r");
	if (!fp) {
		return -errno;
	}

	while (ok && fgets(line, sizeof(line), fp)) {
		uint64_t s, e;
		unsigned long kb;
		int head = bol;

		bol = strchr(line, '\n') != NULL;
		if (!head) {
			continue;
		}
		if (sscanf(line, "%" SCNx64 "-%" SCNx64 " ", &s, &e) == 2) {
			in = (s < va + nbytes) && (e > va);
			start = s;
			end = e;
			continue;
		}
		if (in && (sscanf(line, "KernelPageSize: %lu kB", &kb) == 1)) {
			ok = ((uint64_t)kb * 1024 == pagesize) && (start <= covered);
			continue;
		}
		if (in && !strncmp(line, "VmFlags:", 8)) {
			ok = (strstr(line, " ht") != NULL);
			covered = end;
			in = 0;
		}
	}
	fclose(fp);

	return (ok && (covered >= va + nbytes)) ? 0 : -EOPNOTSUPP;
}

/**
 * Registry populate for host memory, reading the physical addresses from pagemap
 *
 * Only memory in hugetlb pages of exactly the registry's granularity is taken,
 * so each granule is one physically contiguous page that stays put. Reading
 * pagemap's frame numbers needs CAP_SYS_ADMIN; without it they read as zero,
 * which is refused rather than handed to the device.
 */
static inline int
dmamem_hostmem_pagemap_populate(void *UPCIE_UNUSED(ctx), uint64_t UPCIE_UNUSED(va), uint64_t base,
				size_t UPCIE_UNUSED(size), uint64_t granularity, uint64_t *lut_out,
				size_t nlut, struct dmabuf *UPCIE_UNUSED(attach_out))
{
	int err;

	err = hostmem_range_pagesize_is(base, nlut * granularity, granularity);
	if (err) {
		UPCIE_DEBUG("FAILED: 0x%" PRIx64 " is not all in %" PRIu64 "-byte hugetlb pages",
			    base, granularity);
		return err;
	}

	for (size_t i = 0; i < nlut; ++i) {
		volatile char *page = (volatile char *)(base + i * granularity);
		uint64_t phys = 0;

		(void)*page; /* pagemap reports a page only once it is faulted in */

		err = hostmem_pagemap_virt_to_phys((void *)page, &phys);
		if (!err && !phys) {
			err = -EPERM;
		}
		if (err) {
			UPCIE_DEBUG("FAILED: physical address of %p; err(%d)", (void *)page, err);
			memset(lut_out, 0, nlut * sizeof(*lut_out));
			return err;
		}
		lut_out[i] = phys;
	}

	return 0;
}
