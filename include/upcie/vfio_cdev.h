// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * vfio device cdev helper for user-space
 * ======================================
 *
 * The modern vfio device model exposes each device as its own character device
 * under /dev/vfio/devices/vfioN, opened directly without the legacy container
 * and group dance (see vfioctl.h for that). A cdev is opened here, then bound
 * and attached to an iommufd IOAS via the iommufd_bind/iommufd_attach helpers
 * in iommufd.h.
 *
 * struct vfio_cdev is a plain handle: the open cdev fd plus the device id the
 * kernel assigns at bind time. Region and mmap helpers that take a raw device
 * fd (vfio_device_get_region_info, vfio_map_region) live in vfioctl.h and work
 * on this fd too.
 *
 * With vfio noiommu mode on (enable_unsafe_noiommu_mode), a device without an
 * IOMMU gets a cdev as well, named noiommu-vfioN. It is opened, bound and
 * attached the same way, but no IOMMU translates its DMA: it consumes physical
 * addresses. vfio_cdev_open() records which kind was opened in `noiommu`.
 *
 * @file vfio_cdev.h
 * @version 0.13.1
 */

struct vfio_cdev {
	int fd;         ///< vfio device cdev file descriptor
	uint32_t devid; ///< Device id assigned by iommufd_bind (VFIO_DEVICE_BIND_IOMMUFD)
	int noiommu;    ///< 1 when the device has no IOMMU and consumes physical addresses
};

/**
 * Classify a vfio cdev name
 *
 * The kernel names the cdev nodes vfioN and noiommu-vfioN. Anything else is
 * unknown, so a path that goes through a symlink or /proc/self/fd cannot be
 * classified by name.
 *
 * @return 1 for noiommu-vfioN, 0 for vfioN, -1 when the name is not recognized
 */
static inline int
vfio_cdev_name_is_noiommu(const char *name)
{
	const char *base;
	const char *p;

	if (!name) {
		return -1;
	}
	base = strrchr(name, '/');
	base = base ? base + 1 : name;

	if (!strncmp(base, "noiommu-vfio", 12)) {
		p = base + 12;
		if (!*p) {
			return -1;
		}
		while (*p) {
			if (*p < '0' || *p > '9') {
				return -1;
			}
			++p;
		}
		return 1;
	}
	if (!strncmp(base, "vfio", 4)) {
		p = base + 4;
		if (!*p) {
			return -1;
		}
		while (*p) {
			if (*p < '0' || *p > '9') {
				return -1;
			}
			++p;
		}
		return 0;
	}

	return -1;
}

/**
 * Whether an open vfio device cdev is that of a device without an IOMMU
 *
 * The kernel names such a cdev noiommu-vfioN. The name is read from sysfs by
 * device number, so it is correct for any path the cdev was opened through.
 * Only when sysfs cannot be read, or its link is truncated, is the basename of
 * `path` tried; the path is accepted only if it is the kernel's vfioN or
 * noiommu-vfioN form. If neither source identifies the cdev, this treats it as
 * a device without an IOMMU so the caller attempts physical-address resolution
 * and fails closed when the device has an IOMMU.
 *
 * @param fd An open vfio device cdev
 * @param path The path it was opened through, or NULL
 * @return 1 when the device has no IOMMU, 0 otherwise.
 */
static inline int
vfio_cdev_is_noiommu(int fd, const char *path)
{
	char link[64] = {0};
	char target[256] = {0};
	int classified = -1;
	ssize_t n;
	struct stat st;

	if (fd >= 0 && !fstat(fd, &st) && S_ISCHR(st.st_mode)) {
		snprintf(link, sizeof(link), "/sys/dev/char/%u:%u", major(st.st_rdev),
			 minor(st.st_rdev));
		n = readlink(link, target, sizeof(target) - 1);
		if (n > 0 && (size_t)n < sizeof(target) - 1) {
			target[n] = '\0';
			classified = vfio_cdev_name_is_noiommu(target);
			if (classified < 0) {
				UPCIE_DEBUG("WARN: unexpected vfio cdev name %s", target);
			}
		} else if (n == (ssize_t)(sizeof(target) - 1)) {
			UPCIE_DEBUG("WARN: sysfs link %s was truncated", link);
		} else {
			UPCIE_DEBUG("WARN: readlink(%s) failed; errno(%d)", link, errno);
		}
	}

	if (classified < 0) {
		classified = vfio_cdev_name_is_noiommu(path);
		if (classified >= 0) {
			UPCIE_DEBUG("WARN: classifying vfio cdev by path %s; sysfs was unreliable",
				    path);
		}
	}
	if (classified < 0) {
		UPCIE_DEBUG("WARN: cannot classify vfio cdev; treating it as noiommu");
		return 1;
	}

	return classified;
}

/**
 * Open a vfio device cdev
 *
 * @param path Path to the device cdev, e.g. /dev/vfio/devices/vfio0, or
 * /dev/vfio/devices/noiommu-vfio0 for a device without an IOMMU
 * @param cdev Assigns the file-descriptor to cdev.fd, and to cdev.noiommu
 * whether the device has no IOMMU
 * @return On success, 0 is returned. On error, negative errno is returned to
 * indicate the error.
 */
static inline int
vfio_cdev_open(const char *path, struct vfio_cdev *cdev)
{
	cdev->fd = open(path, O_RDWR);
	if (cdev->fd == -1) {
		return -errno;
	}

	cdev->devid = 0;
	cdev->noiommu = vfio_cdev_is_noiommu(cdev->fd, path);

	return 0;
}

/**
 * Close a vfio device cdev
 *
 * Closing the device detaches it from any IOAS and unbinds it from iommufd.
 *
 * @param cdev Pointer to a cdev handle (see vfio_cdev_open)
 * @return On success, 0 is returned. On error, negative errno is returned to
 * indicate the error.
 */
static inline int
vfio_cdev_close(struct vfio_cdev *cdev)
{
	if (close(cdev->fd) == -1) {
		return -errno;
	}

	return 0;
}
