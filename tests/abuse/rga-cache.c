/* Jobs that name dma-bufs by fd, as FFmpeg's scale_rkrga does: the driver keeps each mapped
 * for the process's next job. A copy must see what the CPU last wrote through a kept mapping,
 * buffers the process freed mustn't stay pinned, nor any once it closes the device, and more
 * buffers than are kept must still work.
 * Build with tests/abuse/Makefile, then run on the board as root (it reads debugfs). */
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

struct img {
	uint64_t addr[3];
	uint32_t format;
	uint16_t act_w, act_h, x, y, vir_w, vir_h, unused[3], rd_mode, rest[4];
};
#define BLIT_SYNC 0x5017
#define SRC 8 /* fields of struct rga_req */
#define DST 64
#define CORE 352
#define RGA3_CORES 0x3 /* RGA2 keeps nothing */

static int heap, failures;

static void expect(const char *what, int good)
{
	printf("%s %s\n", good ? "PASS" : "FAIL", what);
	failures += !good;
}

static int alloc(size_t len)
{
	struct dma_heap_allocation_data data = { .len = len, .fd_flags = O_RDWR | O_CLOEXEC };

	return ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &data) < 0 ? -1 : (int)data.fd;
}

/* An RGBA copy of w x h from one dma-buf to another, both named by fd, on an RGA3 core. */
static int copy(int rga, int src, int dst, int w, int h)
{
	struct img img = { .act_w = w, .act_h = h, .vir_w = w, .vir_h = h, .rd_mode = 1 };
	uint8_t task[4096] = { 0 };

	img.addr[0] = src;
	memcpy(task + SRC, &img, sizeof(img));
	img.addr[0] = dst;
	memcpy(task + DST, &img, sizeof(img));
	task[CORE] = RGA3_CORES;
	return ioctl(rga, BLIT_SYNC, task);
}

static void cpu_access(int fd, uint64_t flags)
{
	struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_START | flags };

	ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
	sync.flags = DMA_BUF_SYNC_END | flags;
	ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
}

/* The dma-buf's file references, from debugfs: the process's fd, plus one per kept mapping. */
static long refs(int fd)
{
	FILE *f = fopen("/sys/kernel/debug/dma_buf/bufinfo", "r");
	char line[512];
	struct stat st;
	long count = -1, c;
	unsigned long ino;

	if (!f || fstat(fd, &st) < 0)
		return -1;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "%*u %*x %*x %ld %*s %lu", &c, &ino) == 2 && ino == st.st_ino)
			count = c;
	fclose(f);
	return count;
}

static long meminfo_kb(const char *field)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char line[128];
	size_t len = strlen(field);
	long kb = -1;

	while (f && fgets(line, sizeof(line), f))
		if (!strncmp(line, field, len) && sscanf(line + len, ": %ld kB", &kb) == 1)
			break;
	if (f)
		fclose(f);
	return kb;
}

/* The same two buffers, rewritten by the CPU before each copy. */
static void coherent(int rga)
{
	const int w = 1280, h = 720, words = w * h;
	int src = alloc(words * 4), dst = alloc(words * 4), i, j, bad = 0, failed = 0;
	uint32_t *s = src < 0 ? MAP_FAILED : mmap(NULL, words * 4, PROT_READ | PROT_WRITE, MAP_SHARED, src, 0);
	uint32_t *d = dst < 0 ? MAP_FAILED : mmap(NULL, words * 4, PROT_READ | PROT_WRITE, MAP_SHARED, dst, 0);

	if (s == MAP_FAILED || d == MAP_FAILED) {
		expect("1 set up two mapped buffers", 0);
		return;
	}
	for (i = 0; i < 200; i++) {
		struct dma_buf_sync sync = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };

		ioctl(src, DMA_BUF_IOCTL_SYNC, &sync);
		for (j = 0; j < words; j++)
			s[j] = i * 2654435761u ^ j;
		sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
		ioctl(src, DMA_BUF_IOCTL_SYNC, &sync);
		failed += copy(rga, src, dst, w, h) < 0;
		sync.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
		ioctl(dst, DMA_BUF_IOCTL_SYNC, &sync);
		for (j = 0; j < words; j += 61)
			bad += d[j] != (i * 2654435761u ^ j);
		bad += d[words - 1] != (i * 2654435761u ^ (words - 1));
		sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
		ioctl(dst, DMA_BUF_IOCTL_SYNC, &sync);
	}
	printf("     200 copies: %d failed, %d words wrong\n", failed, bad);
	expect("1 each copy of the same two buffers has what the CPU last wrote", !failed && !bad);
	munmap(s, words * 4);
	munmap(d, words * 4);
	close(src);
	close(dst);
}

/* Kept while the process has them, and let go when it closes the device. Both RGA3 cores share
 * one mapping. */
static void lifetime(void)
{
	int a = open("/dev/rga", O_RDWR | O_CLOEXEC), b = open("/dev/rga", O_RDWR | O_CLOEXEC);
	int src = alloc(640 * 480 * 4), dst = alloc(640 * 480 * 4);
	long before = refs(src), one, two, left, back;

	copy(a, src, dst, 640, 480);
	one = refs(src);
	copy(b, src, dst, 640, 480);
	copy(b, src, dst, 640, 480);
	two = refs(src);
	close(a);
	left = refs(src);
	expect("  the other process's copy still works", copy(b, src, dst, 640, 480) >= 0);
	close(b);
	back = refs(src);
	printf("     references: %ld alone, %ld kept by one process, %ld by two, %ld after one closed, %ld after both\n",
	       before, one, two, left, back);
	expect("2 kept for each process, let go when it closes the device",
	       before == 1 && one == 2 && two == 3 && left == 2 && back == 1);
	close(src);
	close(dst);
}

/* 100 fresh 8 MB pairs, each freed after one copy: 1.6 GB had the driver kept them. */
static void freed(int rga)
{
	long before = meminfo_kb("MemAvailable"), lost;
	int i, failed = 0;

	for (i = 0; i < 100; i++) {
		int src = alloc(1920 * 1088 * 4), dst = alloc(1920 * 1088 * 4);

		failed += src < 0 || dst < 0 || copy(rga, src, dst, 1920, 1088) < 0;
		close(src);
		close(dst);
	}
	/* The next job drops what's stale. */
	int src = alloc(256 * 256 * 4), dst = alloc(256 * 256 * 4);

	failed += copy(rga, src, dst, 256, 256) < 0;
	lost = before - meminfo_kb("MemAvailable");
	printf("     %d failed, available memory fell %ld kB\n", failed, lost);
	expect("3 buffers the process freed aren't kept (under 64 MB held)", !failed && lost < 64 << 10);
	close(src);
	close(dst);
}

/* More live buffers than the driver keeps, copied round in a ring; the last must arrive intact. */
static void many(int rga)
{
	enum { N = 100, W = 256, H = 256 };
	int fds[N], i, failed = 0, bad = 0;
	uint32_t *p;

	for (i = 0; i < N; i++)
		fds[i] = alloc(W * H * 4);
	p = mmap(NULL, W * H * 4, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], 0);
	if (p == MAP_FAILED) {
		expect("4 set up 100 buffers", 0);
		return;
	}
	for (i = 0; i < W * H; i++)
		p[i] = 0x5eed0000 + i;
	cpu_access(fds[0], DMA_BUF_SYNC_WRITE);
	munmap(p, W * H * 4);
	for (i = 0; i < 3 * N - 1; i++)
		failed += copy(rga, fds[i % N], fds[(i + 1) % N], W, H) < 0;
	p = mmap(NULL, W * H * 4, PROT_READ, MAP_SHARED, fds[(3 * N - 1) % N], 0);
	cpu_access(fds[(3 * N - 1) % N], DMA_BUF_SYNC_READ);
	for (i = 0; p != MAP_FAILED && i < W * H; i++)
		bad += p[i] != (uint32_t)(0x5eed0000 + i);
	printf("     %d copies round 100 buffers: %d failed, %d words wrong\n", 3 * N - 1, failed, bad);
	expect("4 more buffers than are kept", p != MAP_FAILED && !failed && !bad);
	for (i = 0; i < N; i++)
		close(fds[i]);
}

int main(void)
{
	int rga = open("/dev/rga", O_RDWR | O_CLOEXEC);

	setvbuf(stdout, NULL, _IOLBF, 0);
	heap = open("/dev/dma_heap/system", O_RDWR | O_CLOEXEC);
	if (rga < 0 || heap < 0) {
		perror("setup");
		return 2;
	}
	coherent(rga);
	lifetime();
	freed(rga);
	many(rga);
	close(rga);
	printf("%d failures\n", failures);
	return failures != 0;
}
