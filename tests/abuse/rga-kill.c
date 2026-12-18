/* Processes killed with RGA jobs queued and running, as Immich's realtime HLS kills FFmpeg at a
 * seek, half naming their buffers by fd, which the driver keeps mapped, and a third chaining
 * jobs by fences. The board must survive, and two processes that aren't killed must get every
 * job done: one by handle, and one by fd, chaining its jobs, so the driver resolves fds before
 * a fence lets the job commit, and keeps buffers above 4 GB off RGA2.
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
#include <linux/sync_file.h>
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
/* Each survivor's: 0 by handle, 1 by fd. */
static struct shared { volatile int stop; volatile long jobs[2], failed[2], slowest_ms[2]; } *shared;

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
		/* Chained, a job waits for this thread's last: killed, the driver runs it after close. */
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

/* Whether the job behind the fence finished without error. Closes the fence. */
static int done(int fence)
{
	struct pollfd p = { .fd = fence, .events = POLLIN };
	struct sync_file_info info = { 0 };
	int good;

	if (fence < 0)
		return 0;
	good = poll(&p, 1, 2000) == 1 && !ioctl(fence, SYNC_IOC_FILE_INFO, &info) && info.status == 1;
	close(fence);
	return good;
}

/* By handle, sync jobs; by fd, async ones, each submitted before the last is done and waiting
 * for it. */
static pid_t survivor(int by_fd)
{
	pid_t pid = fork();
	int last = -1;

	if (pid)
		return pid;
	prctl(PR_SET_PDEATHSIG, SIGKILL);
	if (setup(by_fd) < 0)
		_exit(1);
	while (!shared->stop) {
		long start = now_ms(), took;
		int failed;

		if (by_fd) {
			int next = submit(1, last > 0 ? last : 0);

			failed = next < 0 || (last >= 0 && !done(last));
			last = next;
		} else {
			failed = submit(0, 0) < 0;
			usleep(500);
		}
		shared->failed[by_fd] += failed;
		shared->jobs[by_fd]++;
		took = now_ms() - start;
		if (took > shared->slowest_ms[by_fd])
			shared->slowest_ms[by_fd] = took;
	}
	shared->failed[by_fd] += last >= 0 && !done(last);
	_exit(0);
}

int main(int argc, char **argv)
{
	long end = now_ms() + (argc > 1 ? atol(argv[1]) : 60) * 1000, next = 0, kills = 0, exited = 0;
	struct { pid_t pid; long at; } victims[VICTIMS] = { 0 };
	int status = 0, good, bad = 0;
	pid_t steady[2];

	setvbuf(stdout, NULL, _IOLBF, 0);
	srandom(getpid());
	shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (shared == MAP_FAILED)
		return 2;
	for (int s = 0; s < 2; s++)
		steady[s] = survivor(s);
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
			printf("     %ld killed, the survivors did %ld and %ld jobs, slowest %ld and %ld ms\n", kills,
			       shared->jobs[0], shared->jobs[1], shared->slowest_ms[0], shared->slowest_ms[1]);
			next = now_ms() + 5000;
		}
	}
	for (int i = 0; i < VICTIMS; i++) {
		kill(victims[i].pid, SIGKILL);
		waitpid(victims[i].pid, NULL, 0);
	}
	shared->stop = 1;

	good = kills && !exited;
	printf("%s 1 kill processes mid-job: %ld killed, %ld exited on their own\n", good ? "PASS" : "FAIL",
	       kills, exited);
	for (int s = 0; s < 2; s++) {
		static const char *const how[] = { "by handle", "by fd, chained by fences" };

		waitpid(steady[s], &status, 0);
		status = status || shared->failed[s] || !shared->jobs[s];
		printf("%s %d another process's jobs, %s: %ld done, %ld failed, slowest %ld ms\n",
		       status ? "FAIL" : "PASS", s + 2, how[s], shared->jobs[s], shared->failed[s],
		       shared->slowest_ms[s]);
		bad += !!status;
	}
	printf("%d failures\n", !good + bad);
	return !good || bad;
}
