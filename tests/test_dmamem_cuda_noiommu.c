// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Simon Andreas Frimann Lund <os@safl.dk>

/**
 * CUDA no-IOMMU bookkeeping without a GPU or an iommufd
 * ====================================================
 *
 * dmamem_cuda_noiommu_release() removes the matching mapping record, unmaps its
 * IOVA with the recorded length, closes the dma-buf fd, and clears attach.fd.
 * A second release with an unknown fd leaves the list alone.
 *
 * dmamem_from_cuda_noiommu() sets dmem.fd to -1 immediately after zeroing the
 * descriptor, before any validation that can fail.
 */
#include <stdarg.h>
#include <fcntl.h>
#include <unistd.h>
#include <upcie/upcie_cuda.h>

#define CHECK(cond)                                                                      \
	do {                                                                             \
		if (!(cond)) {                                                           \
			fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			return 1;                                                        \
		}                                                                        \
	} while (0)

static int g_unmap_calls;
static uint64_t g_unmap_iova;
static uint64_t g_unmap_length;

#ifdef __GLIBC__
int
ioctl(int UPCIE_UNUSED(fd), unsigned long request, ...)
#else
// musl declares the request as an int
int
ioctl(int UPCIE_UNUSED(fd), int request, ...)
#endif
{
	va_list ap;
	void *arg;

	va_start(ap, request);
	arg = va_arg(ap, void *);
	va_end(ap);

	if (request == IOMMU_IOAS_UNMAP) {
		struct iommu_ioas_unmap *cmd = arg;

		g_unmap_calls++;
		g_unmap_iova = cmd->iova;
		g_unmap_length = cmd->length;
		return 0;
	}

	errno = ENOTTY;
	return -1;
}

static int
test_release_list(void)
{
	struct iommufd iommufd = {.fd = -1, .ioas_id = 1};
	struct dmamem_cuda_noiommu nm = {.iommufd = &iommufd};
	struct dmamem_cuda_noiommu_map *m1, *m2;
	struct dmabuf attach = {0};
	uint64_t m2_iova, m2_nbytes;
	int m2_fd, err;

	m1 = calloc(1, sizeof(*m1));
	m2 = calloc(1, sizeof(*m2));
	if (!m1 || !m2) {
		free(m1);
		free(m2);
		return 1;
	}

	m1->dmabuf_fd = open("/dev/null", O_RDONLY);
	m2->dmabuf_fd = open("/dev/null", O_RDONLY);
	if (m1->dmabuf_fd < 0 || m2->dmabuf_fd < 0) {
		if (m1->dmabuf_fd >= 0) {
			close(m1->dmabuf_fd);
		}
		if (m2->dmabuf_fd >= 0) {
			close(m2->dmabuf_fd);
		}
		free(m1);
		free(m2);
		return 1;
	}
	m1->iova = 0x1000;
	m1->nbytes = 4096;
	m2->iova = 0x2000;
	m2->nbytes = 8192;
	m1->next = m2;
	m2_iova = m2->iova;
	m2_nbytes = m2->nbytes;
	m2_fd = m2->dmabuf_fd;
	nm.maps = m1;

	g_unmap_calls = 0;
	attach.fd = m2_fd;
	dmamem_cuda_noiommu_release(&nm, &attach);
	CHECK(g_unmap_calls == 1);
	CHECK(g_unmap_iova == m2_iova);
	CHECK(g_unmap_length == m2_nbytes);
	CHECK(nm.maps == m1);
	CHECK(m1->next == NULL);
	CHECK(attach.fd == -1);
	err = fcntl(m2_fd, F_GETFD);
	CHECK(err == -1 && errno == EBADF);

	// An unknown fd does not touch the remaining record or call unmap
	g_unmap_calls = 0;
	attach.fd = -1;
	dmamem_cuda_noiommu_release(&nm, &attach);
	CHECK(g_unmap_calls == 0);
	CHECK(nm.maps == m1);
	CHECK(attach.fd == -1);

	// Releasing the last record leaves the list empty
	attach.fd = m1->dmabuf_fd;
	dmamem_cuda_noiommu_release(&nm, &attach);
	CHECK(g_unmap_calls == 1);
	CHECK(g_unmap_iova == 0x1000);
	CHECK(g_unmap_length == 4096);
	CHECK(nm.maps == NULL);
	CHECK(attach.fd == -1);

	return 0;
}

static int
test_from_cuda_fd_on_error(void)
{
	struct iommufd iommufd = {.fd = -1, .ioas_id = 1};
	struct cudamem_config config = {0};
	struct cudamem_heap heap = {.config = &config};
	struct dmamem_cuda_noiommu nm = {0};
	struct dmamem dmem = {.fd = 12345};
	int err;

	err = dmamem_from_cuda_noiommu(&dmem, &heap, 1, &iommufd, &nm);
	CHECK(err == -EINVAL);
	CHECK(dmem.fd == -1);

	return 0;
}

int
main(void)
{
	if (test_release_list()) {
		return 1;
	}
	if (test_from_cuda_fd_on_error()) {
		return 1;
	}

	printf("OK\n");
	return 0;
}
