/* A release fence that outlives /dev/rga and the module: rga3 unloads, then the fence is read and
 * closed, which crashed the kernel while its lock and ops were the module's. Run last by
 * tests/hw/hw-init.c (it unloads rga3); the kernel log check catches the crash. */
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

struct user_request {
	uint64_t task_ptr;
	uint32_t task_num, id, sync_mode, release_fence_fd, mpi_config_flags, acquire_fence_fd;
	uint8_t reserved[120];
};
#define REQUEST_CREATE _IOR('r', 0x5, uint32_t)
#define REQUEST_SUBMIT _IOWR('r', 0x6, struct user_request)
#define BLIT_ASYNC 0x5018
struct img {
	uint64_t addr[3];
	uint32_t format;
	uint16_t act_w, act_h, x, y, vir_w, vir_h, unused[3], rd_mode, rest[4];
};
#define SRC 8 /* fields of struct rga_req */
#define DST 64
#define W 1920
#define H 1088

int main(void)
{
	static uint8_t task[4096];
	struct img img = { .act_w = W, .act_h = H, .vir_w = W, .vir_h = H, .rd_mode = 1 };
	int heap = open("/dev/dma_heap/system", O_RDWR), rga = open("/dev/rga", O_RDWR), fence;
	struct user_request req = { .task_ptr = (uintptr_t)task, .task_num = 1, .sync_mode = BLIT_ASYNC };
	struct sync_file_info info = { 0 };
	struct pollfd p;

	for (int i = 0; i < 2; i++) {
		struct dma_heap_allocation_data d = { .len = W * H * 4, .fd_flags = O_RDWR };

		if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &d) < 0) {
			perror("FAIL alloc");
			return 1;
		}
		img.addr[0] = d.fd;
		memcpy(task + (i ? DST : SRC), &img, sizeof(img));
	}
	if (ioctl(rga, REQUEST_CREATE, &req.id) < 0 || ioctl(rga, REQUEST_SUBMIT, &req) < 0) {
		perror("FAIL submit");
		return 1;
	}
	fence = req.release_fence_fd;
	/* QEMU has no core to run it: it times out, which signals the fence. */
	close(rga);
	p = (struct pollfd){ .fd = fence, .events = POLLIN };
	if (poll(&p, 1, 10000) != 1) {
		printf("FAIL the fence didn't signal\n");
		return 1;
	}
	if (syscall(SYS_delete_module, "rga3", O_NONBLOCK)) {
		perror("FAIL unload rga3");
		return 1;
	}
	if (ioctl(fence, SYNC_IOC_FILE_INFO, &info)) {
		perror("FAIL the fence's info");
		return 1;
	}
	close(fence);
	printf("PASS a fence outliving rga3: read and closed (status %d)\n", info.status);
	return 0;
}
