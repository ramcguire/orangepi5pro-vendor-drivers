/* Processes killed with RGA jobs queued and running, as Immich's realtime HLS kills FFmpeg at a
 * seek, half naming their buffers by fd, which the driver keeps mapped, and a third chaining
 * jobs by fences. The board must survive, and a process that isn't killed must get every job
 * done.
 * Build with tests/abuse/Makefile, then run on the board: ./rga-kill [seconds, default 60]
 * With an unfixed driver, the board can hang: sync first. */
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct external_buffer {
	uint64_t memory;
	uint32_t type, handle, width, height, format, size;
	uint8_t reserve[252];
};
struct buffer_pool { uint64_t buffers_ptr; uint32_t size; };
struct user_request {
	uint64_t task_ptr;
	uint32_t task_num, id, sync_mode, release_fence_fd, mpi_config_flags, acquire_fence_fd;
	uint8_t reserved[120];
};
#define IMPORT_BUFFER _IOWR('r', 0x3, struct buffer_pool)
#define REQUEST_CREATE _IOR('r', 0x5, uint32_t)
#define REQUEST_SUBMIT _IOWR('r', 0x6, struct user_request)
#define BLIT_SYNC 0x5017
#define BLIT_ASYNC 0x5018
struct img {
	uint64_t addr[3];
	uint32_t format;
	uint16_t act_w, act_h, x, y, vir_w, vir_h, unused[3], rd_mode, rest[4];
};
#define SRC 8 /* fields of struct rga_req */
#define DST 64
#define HANDLE_FLAG 360
#define FEATURE 444 /* bit 2: the process closes its acquire fences, as chained jobs need */

#define W 1920
#define H 1088
#define VICTIMS 5
#define THREADS 3
#define QUEUED 4 /* async jobs per thread */

static int rga, async_jobs; /* 0 sync, 1 async, 2 async and chained by fences */
static uint8_t task[4096];
static struct shared { volatile int stop; volatile long jobs, failed, slowest_ms; } *shared;

static long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* A buffer's fd, or 0. */
static uint32_t alloc(int heap)
{
	struct dma_heap_allocation_data data = { .len = W * H * 4, .fd_flags = O_RDWR | O_CLOEXEC };

	return ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &data) < 0 ? 0 : data.fd;
}

static uint32_t import(int heap)
{
	struct external_buffer buffer = { .memory = alloc(heap), .size = W * H * 4 };
	struct buffer_pool pool = { .buffers_ptr = (uintptr_t)&buffer, .size = 1 };

	if (!buffer.memory)
		return 0;
	return ioctl(rga, IMPORT_BUFFER, &pool) < 0 ? 0 : buffer.handle;
}

/* An RGBA copy, ready to submit: its buffers imported, or named by fd, which the driver keeps
 * mapped for the process. */
static int setup(int by_fd)
{
	struct img img = { .act_w = W, .act_h = H, .vir_w = W, .vir_h = H, .rd_mode = 1 };
	int heap = open("/dev/dma_heap/system", O_RDWR | O_CLOEXEC);

	rga = open("/dev/rga", O_RDWR | O_CLOEXEC);
	if (rga < 0 || heap < 0)
		return -1;
	img.addr[0] = by_fd ? alloc(heap) : import(heap);
	memcpy(task + SRC, &img, sizeof(img));
	if (!img.addr[0])
		return -1;
	img.addr[0] = by_fd ? alloc(heap) : import(heap);
	memcpy(task + DST, &img, sizeof(img));
	task[HANDLE_FLAG] = !by_fd;
	task[FEATURE] = 1 << 2;
	return img.addr[0] ? 0 : -1;
}

/* Returns the async job's fence, 0 for a sync one, or -1. Waits for the fence after, if any. */
static int submit(int async, int after)
{
	struct user_request request = { .task_ptr = (uintptr_t)task, .task_num = 1,
					.sync_mode = async ? BLIT_ASYNC : BLIT_SYNC,
					.acquire_fence_fd = after > 0 ? after : 0 };

	if (ioctl(rga, REQUEST_CREATE, &request.id) < 0 || ioctl(rga, REQUEST_SUBMIT, &request) < 0)
		return -1;
	return async ? (int)request.release_fence_fd : 0;
}

static void *flood(void *arg)
{
	int fences[QUEUED], i;

	memset(fences, -1, sizeof(fences));
	for (i = 0;; i = (i + 1) % QUEUED) {
		if (fences[i] >= 0) {
			struct pollfd fence = { .fd = fences[i], .events = POLLIN };

			poll(&fence, 1, 2000);
			close(fences[i]);
		}
		/* Chained, a job waits for this thread's last: killed, the driver runs it after close
		 * (by handle; by fd it fails, as the driver can't yet resolve fds there). */
		fences[i] = submit(async_jobs, async_jobs == 2 ? fences[(i + QUEUED - 1) % QUEUED] : 0);
		if (!async_jobs)
			fences[i] = -1;
	}
	return arg;
}

static pid_t victim(int async, int by_fd)
{
	pid_t pid = fork();

	if (pid)
		return pid;
	prctl(PR_SET_PDEATHSIG, SIGKILL);
	async_jobs = async;
	if (setup(by_fd) < 0)
		_exit(1);
	for (int i = 1; i < THREADS; i++) {
		pthread_t thread;

		pthread_create(&thread, NULL, flood, NULL);
	}
	flood(NULL);
	_exit(1);
}

static pid_t survivor(void)
{
	pid_t pid = fork();

	if (pid)
		return pid;
	prctl(PR_SET_PDEATHSIG, SIGKILL);
	if (setup(0) < 0)
		_exit(1);
	while (!shared->stop) {
		long start = now_ms(), took;

		if (submit(0, 0) < 0)
			shared->failed++;
		shared->jobs++;
		took = now_ms() - start;
		if (took > shared->slowest_ms)
			shared->slowest_ms = took;
		usleep(500);
	}
	_exit(0);
}

int main(int argc, char **argv)
{
	long end = now_ms() + (argc > 1 ? atol(argv[1]) : 60) * 1000, next = 0, kills = 0, exited = 0;
	struct { pid_t pid; long at; } victims[VICTIMS] = { 0 };
	int status = 0, good;
	pid_t steady;

	setvbuf(stdout, NULL, _IOLBF, 0);
	srandom(getpid());
	shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (shared == MAP_FAILED)
		return 2;
	steady = survivor();
	while (now_ms() < end) {
		for (int i = 0; i < VICTIMS; i++) {
			if (victims[i].pid && now_ms() < victims[i].at)
				continue;
			if (victims[i].pid) {
				kill(victims[i].pid, SIGKILL);
				waitpid(victims[i].pid, &status, 0);
				kills++;
				exited += WIFEXITED(status);
			}
			victims[i].pid = victim(random() % 3, random() % 2);
			victims[i].at = now_ms() + 20 + random() % 60;
		}
		usleep(random() % 1000);
		if (now_ms() >= next) {
			printf("     %ld killed, the survivor did %ld jobs, slowest %ld ms\n", kills, shared->jobs,
			       shared->slowest_ms);
			next = now_ms() + 5000;
		}
	}
	for (int i = 0; i < VICTIMS; i++) {
		kill(victims[i].pid, SIGKILL);
		waitpid(victims[i].pid, NULL, 0);
	}
	shared->stop = 1;
	waitpid(steady, &status, 0);

	good = kills && !exited;
	printf("%s 1 kill processes mid-job: %ld killed, %ld exited on their own\n", good ? "PASS" : "FAIL",
	       kills, exited);
	status = status || shared->failed || !shared->jobs;
	printf("%s 2 another process's jobs: %ld done, %ld failed, slowest %ld ms\n", status ? "FAIL" : "PASS",
	       shared->jobs, shared->failed, shared->slowest_ms);
	printf("%d failures\n", !good + !!status);
	return !good || status;
}
