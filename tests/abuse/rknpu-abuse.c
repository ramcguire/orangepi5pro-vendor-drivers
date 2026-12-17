/* Bad requests the NPU driver must refuse without touching memory.
 * Build with tests/abuse/Makefile, then run on the board as root: ./rknpu-abuse
 * Never run it against an unhardened rknpu: case 2 dereferences a wild pointer there.
 * Cases 22-31 make the cores fault or time out, which the driver reports and recovers from
 * by resetting the core. */
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/ioctl.h>
#include <linux/types.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

struct action { __u32 flags, value; };
struct mem_create { __u32 handle, flags; __u64 size, obj_addr, dma_addr, sram_size; __s32 domain; __u32 core_mask; };
struct mem_destroy { __u32 handle, reserved; __u64 obj_addr; };
struct mem_sync { __u32 flags, reserved; __u64 obj_addr, offset, size; };
struct subcore { __u32 task_start, task_number; };
struct submit {
	__u32 flags, timeout, task_start, task_number, task_counter; __s32 priority;
	__u64 task_obj_addr; __u32 domain, reserved; __u64 task_base_addr; __s64 elapsed;
	__u32 core_mask; __s32 fence_fd; struct subcore subcore_task[5];
};
struct task {
	__u32 flags, op_idx, enable_mask, int_mask, int_clear, int_status, regcfg_amount, regcfg_offset;
	__u64 regcmd_addr;
} __attribute__((packed));
#define MAGIC 'r'
#define ACTION _IOWR(MAGIC, 0x00, struct action)
#define JOB_PC 1
#define JOB_NONBLOCK 2
#define JOB_FENCE_IN 8
#define JOB_FENCE_OUT 16
#define ACT_RESET 6
#define SET_PROC_NICE 19
#define SUBMIT _IOWR(MAGIC, 0x01, struct submit)
#define SUBMIT_SHORT _IOC(_IOC_READ | _IOC_WRITE, MAGIC, 0x01, 8)
#define CREATE _IOWR(MAGIC, 0x02, struct mem_create)
#define DESTROY _IOWR(MAGIC, 0x04, struct mem_destroy)
#define SYNC _IOWR(MAGIC, 0x05, struct mem_sync)
#define WILD 0xffff800012345678ULL

static int failures;
static __u64 last_dma; /* the last import's IOVA */

static void expect(const char *what, int ret, int want_errno)
{
	int got = ret < 0 ? errno : 0;
	int good = got == want_errno;

	printf("%s %s: %s (want %s)\n", good ? "PASS" : "FAIL", what,
	       got ? strerror(got) : "ok", want_errno ? strerror(want_errno) : "ok");
	failures += !good;
}

static __u64 import(int npu, int *buf_fd)
{
	struct dma_heap_allocation_data alloc = { .len = 4096, .fd_flags = O_RDWR | O_CLOEXEC };
	struct mem_create create = { 0 };
	int heap = open("/dev/dma_heap/system", O_RDWR);

	if (heap < 0 || ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &alloc) < 0) {
		perror("dma_heap alloc");
		return 0;
	}
	close(heap);
	*buf_fd = alloc.fd;
	create.handle = alloc.fd;
	create.size = 4096;
	expect("import a 4 KiB dma-buf", ioctl(npu, CREATE, &create), 0);
	last_dma = create.dma_addr;
	return create.obj_addr;
}

/* A blocking submit that must fail with want_errno after min_ms and within max_ms. */
static void timed(int npu, struct submit *submit, const char *what, int want_errno, long min_ms,
		  long max_ms)
{
	struct timespec t0, t1;
	long ms;
	int good;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	expect(what, ioctl(npu, SUBMIT, submit), want_errno);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
	good = ms >= min_ms && ms < max_ms;
	printf("%s %s: %ld ms (want %ld to %ld)\n", good ? "PASS" : "FAIL", what, ms, min_ms, max_ms);
	failures += !good;
}

/* A buffer the driver allocates: an fd to mmap, zeroed, a handle (no address), and freed by
 * whichever of the fd and MEM_DESTROY goes last. */
static void allocated(int npu)
{
	struct mem_create create = { .size = 65536, .flags = 2 /* cacheable */ };
	struct mem_sync sync = { .flags = 3, .size = 65536 };
	struct mem_destroy destroy = { 0 };
	unsigned char *p, zero = 0;
	int i;

	expect("1b MEM_CREATE without a dma-buf, 64 KiB", ioctl(npu, CREATE, &create), 0);
	errno = EINVAL;
	expect("  ...returns a close-on-exec fd", fcntl((int)create.handle, F_GETFD) == FD_CLOEXEC ? 0 : -1,
	       0);
	expect("  ...and a handle, not a kernel address",
	       create.obj_addr && create.obj_addr < 1ULL << 32 ? 0 : -1, 0);
	p = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, (int)create.handle, 0);
	expect("  mmap the fd", p == MAP_FAILED ? -1 : 0, 0);
	if (p == MAP_FAILED)
		return;
	for (i = 0; i < 65536; i++)
		zero |= p[i];
	errno = EINVAL;
	expect("  ...zeroed", zero ? -1 : 0, 0);
	memset(p, 0xa5, 65536);
	sync.obj_addr = create.obj_addr;
	expect("1c MEM_SYNC both ways on it", ioctl(npu, SYNC, &sync), 0);
	close((int)create.handle);
	expect("1d MEM_SYNC after closing its fd", ioctl(npu, SYNC, &sync), 0);
	destroy.obj_addr = create.obj_addr;
	expect("1e MEM_DESTROY it", ioctl(npu, DESTROY, &destroy), 0);
	errno = EINVAL;
	expect("  ...still mapped, with what was written", p[0] == 0xa5 && p[65535] == 0xa5 ? 0 : -1, 0);
	munmap(p, 65536);
	expect("1f MEM_SYNC after both are gone", ioctl(npu, SYNC, &sync), EINVAL);
}

int main(void)
{
	int npu = open("/dev/rknpu", O_RDWR), other = open("/dev/rknpu", O_RDWR), buf_fd = -1;
	struct mem_create create = { .size = 1ULL << 40 };
	struct mem_sync sync = { .obj_addr = WILD };
	struct mem_destroy destroy = { .obj_addr = WILD };
	struct submit submit = { .flags = JOB_PC, .task_obj_addr = WILD, .task_number = 1, .core_mask = 1,
				 .subcore_task = { { 0, 1 } } };
	struct action renice = { SET_PROC_NICE, (__u32)-20 }, reset = { ACT_RESET, 0 };
	struct task *task;
	__u64 obj;
	pid_t pid;
	int status, core;
	int no_hw = !!getenv("OPI5_NO_HW"); /* skip cases that need real cores (QEMU) */

	if (npu < 0 || other < 0) {
		perror("/dev/rknpu");
		return 2;
	}
	/* Without a dma-buf the driver allocates one, as librknnrt before 2.3.2 asks. */
	expect("1 MEM_CREATE without a dma-buf, 1 TiB", ioctl(npu, CREATE, &create), ENOMEM);
	create.size = 0;
	expect("1a MEM_CREATE without a dma-buf, 0 bytes", ioctl(npu, CREATE, &create), EINVAL);
	allocated(npu);
	expect("2 MEM_SYNC on a wild obj_addr", ioctl(npu, SYNC, &sync), EINVAL);
	expect("3 MEM_DESTROY on a wild obj_addr", ioctl(npu, DESTROY, &destroy), 0);
	expect("4 SUBMIT with a wild task_obj_addr", ioctl(npu, SUBMIT, &submit), EINVAL);
	expect("5 SUBMIT with a short size (zeroed: no task buffer)", ioctl(npu, SUBMIT_SHORT, &submit), EINVAL);

	obj = import(npu, &buf_fd);
	if (!obj)
		return 2;
	/* 4096 bytes hold 102 tasks of 40 bytes: indices 0..101. */
	submit.task_obj_addr = obj;
	submit.task_start = 0;
	submit.task_number = 103;
	submit.subcore_task[0] = (struct subcore){ 0, 103 };
	expect("6 SUBMIT, core 0 range past the task buffer", ioctl(npu, SUBMIT, &submit), EINVAL);
	submit.subcore_task[0] = (struct subcore){ 0xfffffff0u, 0x20 };
	expect("7 SUBMIT, start+number wrapping 32 bits", ioctl(npu, SUBMIT, &submit), EINVAL);
	submit.core_mask = 0x7;
	submit.subcore_task[2] = (struct subcore){ 0, 1 };
	submit.subcore_task[3] = (struct subcore){ 0, 1 };
	submit.subcore_task[4] = (struct subcore){ 101, 2 };
	expect("8 SUBMIT, 3 cores, core 2 range past the buffer", ioctl(npu, SUBMIT, &submit), EINVAL);
	submit.core_mask = 0;  /* auto: may pick any core, so all are checked */
	submit.subcore_task[0] = (struct subcore){ 0, 1 };
	submit.subcore_task[1] = (struct subcore){ 0, 1 };
	submit.subcore_task[2] = (struct subcore){ 500, 1 };
	expect("9 SUBMIT, auto mask, core 2 range past the buffer", ioctl(npu, SUBMIT, &submit), EINVAL);

	sync.obj_addr = obj;
	sync.flags = 1;
	expect("10 MEM_SYNC on our import", ioctl(npu, SYNC, &sync), 0);
	expect("11 MEM_SYNC on it from another client", ioctl(other, SYNC, &sync), EINVAL);
	destroy.obj_addr = obj;
	expect("12 MEM_DESTROY on it from another client (ignored)", ioctl(other, DESTROY, &destroy), 0);
	expect("13 MEM_SYNC on it still works", ioctl(npu, SYNC, &sync), 0);
	expect("14 MEM_DESTROY on our import", ioctl(npu, DESTROY, &destroy), 0);
	expect("15 MEM_SYNC after destroy (was a use-after-free)", ioctl(npu, SYNC, &sync), EINVAL);
	expect("16 MEM_DESTROY twice (was a double free)", ioctl(npu, DESTROY, &destroy), 0);
	errno = EFAULT;
	/* Kernel addresses start at 0xffff000000000000 (48-bit VA); handles count from 1. */
	expect("17 obj_addr is a handle, not a kernel address", obj < (1ULL << 32) ? 0 : -1, 0);

	/* As nobody, on the open fd: no CAP_SYS_NICE, RLIMIT_NICE or CAP_SYS_ADMIN. */
	fflush(stdout);
	pid = fork();
	if (pid == 0) {
		struct rlimit none = { 0, 0 };

		failures = 0;
		if (setrlimit(RLIMIT_NICE, &none) || setgid(65534) || setuid(65534))
			_exit(100);
		expect("18 SET_PROC_NICE -20 as nobody", ioctl(npu, ACTION, &renice), EPERM);
		expect("19 ACT_RESET as nobody (ignored)", ioctl(npu, ACTION, &reset), 0);
		fflush(stdout);
		_exit(failures);
	}
	if (pid < 0 || waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) == 100) {
		printf("FAIL 18-19: couldn't run as nobody\n");
		failures++;
	} else {
		failures += WEXITSTATUS(status);
	}

	/* Left for close to free. */
	submit.task_obj_addr = import(npu, &buf_fd);
	submit.subcore_task[2] = (struct subcore){ 0, 1 };
	submit.flags = 0;
	expect("20 SUBMIT without PC mode (was freed while queued)", ioctl(npu, SUBMIT, &submit), EINVAL);
	submit.flags = JOB_PC | JOB_NONBLOCK;
	expect("21 SUBMIT non-blocking (raced its timeout)", ioctl(npu, SUBMIT, &submit), EINVAL);
	close(buf_fd);

	if (no_hw) /* cases 22-31 submit real jobs: they need the NPU cores */
		goto hw_done;

	/* Task 0 fetches its register commands from an unmapped address: the IOMMU fault fails the
	 * job, not the timeout. Task 1 fetches zeros from this buffer and never raises its interrupt.
	 * After each, task 0 again at once: the reset must have left the core's IOMMU translating,
	 * or the fetch fails untranslated and the job times out. */
	submit.task_obj_addr = import(npu, &buf_fd);
	task = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, buf_fd, 0);
	if (task == MAP_FAILED) {
		perror("mmap");
		return 2;
	}
	task[0] = (struct task){ .int_mask = 0x300, .int_clear = 0x1ffff, .regcfg_amount = 64,
				 .regcmd_addr = 0x1000 };
	task[1] = task[0];
	task[1].regcmd_addr = last_dma + 2048;
	munmap(task, 4096);
	sync.obj_addr = submit.task_obj_addr;
	ioctl(npu, SYNC, &sync);
	submit.flags = JOB_PC;
	for (core = 0; core < 3; core++) {
		char what[64];

		submit.core_mask = 1 << core;
		submit.timeout = 2000;
		submit.subcore_task[core] = (struct subcore){ 0, 1 };
		snprintf(what, sizeof(what), "22 SUBMIT on core %d, an unmapped address", core);
		timed(npu, &submit, what, EFAULT, 0, 1000);
		snprintf(what, sizeof(what), "23 SUBMIT on core %d again, after its reset", core);
		timed(npu, &submit, what, EFAULT, 0, 1000);

		submit.timeout = 500;
		submit.subcore_task[core] = (struct subcore){ 1, 1 };
		snprintf(what, sizeof(what), "24 SUBMIT on core %d, a job that never ends", core);
		timed(npu, &submit, what, ETIMEDOUT, 500, 1500);
		submit.timeout = 2000;
		submit.subcore_task[core] = (struct subcore){ 0, 1 };
		snprintf(what, sizeof(what), "25 SUBMIT on core %d, an unmapped address after it", core);
		timed(npu, &submit, what, EFAULT, 0, 1000);
	}

	/* The timeout is clamped to 100 ms to 10 s: the wait can't be interrupted. */
	submit.core_mask = 1;
	submit.subcore_task[0] = (struct subcore){ 1, 1 };
	submit.timeout = 0;
	timed(npu, &submit, "26 SUBMIT a job that never ends, timeout 0 (raised to 100 ms)", ETIMEDOUT, 100,
	      1000);
	submit.timeout = 0xffffffff;
	timed(npu, &submit, "27 SUBMIT a job that never ends, timeout 49 days (cut to 10 s)", ETIMEDOUT,
	      10000, 11500);

	/* An out-fence only for a job that ran: a failed one left an fd the caller never learned. */
	int before = dup(0), after;

	close(before);
	submit.subcore_task[0] = (struct subcore){ 0, 1 };
	submit.timeout = 2000;
	submit.flags = JOB_PC | JOB_FENCE_OUT;
	expect("28 SUBMIT with an out-fence, a job that faults", ioctl(npu, SUBMIT, &submit), EFAULT);
	after = dup(0);
	close(after);
	errno = EBADF;
	expect("  ...leaves no fence fd", after == before ? 0 : -1, 0);

	/* An in-fence from another driver, already signalled (the dma-buf has no fences): the
	 * job runs, and faults. */
	struct dma_buf_export_sync_file exported = { .flags = DMA_BUF_SYNC_READ };

	expect("  export a signalled fence from the task buffer",
	       ioctl(buf_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &exported), 0);
	submit.flags = JOB_PC | JOB_FENCE_IN;
	submit.fence_fd = exported.fd;
	timed(npu, &submit, "29 SUBMIT after a signalled in-fence", EFAULT, 0, 1000);
	close(exported.fd);

	/* Queued behind another job on its core, a job whose wait expires before it starts. On
	 * core 0 its wait unlinked it, and abort unlinked it again: an oops with the NPU's lock
	 * held. On cores 1 and 2 its wait searched core 0's queue, and the job was freed still
	 * queued: the next submit there oopsed in rknpu_job_next (Immich issue #32324). */
	submit.flags = JOB_PC;
	for (core = 0; core < 3; core++) {
		char what[64];

		submit.core_mask = 1 << core;
		fflush(stdout);
		pid = fork();
		if (pid == 0) {
			submit.subcore_task[core] = (struct subcore){ 1, 1 };
			submit.timeout = 2000;
			_exit(ioctl(npu, SUBMIT, &submit) < 0 && errno == ETIMEDOUT ? 0 : 1);
		}
		usleep(200000);
		submit.subcore_task[core] = (struct subcore){ 0, 1 };
		submit.timeout = 100;
		snprintf(what, sizeof(what), "30 SUBMIT on core %d behind a job that never ends", core);
		timed(npu, &submit, what, ETIMEDOUT, 250, 1500);
		expect("  ...and that job times out", pid > 0 && waitpid(pid, &status, 0) == pid &&
		       WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1, 0);
		submit.timeout = 2000;
		snprintf(what, sizeof(what), "31 SUBMIT on core %d after them", core);
		timed(npu, &submit, what, EFAULT, 0, 1000);
	}

	/* The same for a job on several cores, one busy: the free cores take it and wait for the
	 * busy one, which only queues it. Abort must free those cores and unlink it from that
	 * queue. Two cores use subcore_task[core], three subcore_task[core + 2]. */
	static const struct { __u32 mask; int busy, first; } multi[] = { { 0x3, 0, 0 }, { 0x7, 2, 2 } };

	for (unsigned int m = 0; m < sizeof(multi) / sizeof(multi[0]); m++) {
		char what[80];

		fflush(stdout);
		pid = fork();
		if (pid == 0) {
			submit.core_mask = 1 << multi[m].busy;
			submit.subcore_task[multi[m].busy] = (struct subcore){ 1, 1 };
			submit.timeout = 2000;
			_exit(ioctl(npu, SUBMIT, &submit) < 0 && errno == ETIMEDOUT ? 0 : 1);
		}
		usleep(200000);
		submit.core_mask = multi[m].mask;
		for (core = 0; core < 3; core++)
			submit.subcore_task[multi[m].first + core] = (struct subcore){ 0, 1 };
		submit.timeout = 100;
		snprintf(what, sizeof(what), "30 SUBMIT on cores %#x behind a job that never ends on core %d",
			 multi[m].mask, multi[m].busy);
		timed(npu, &submit, what, ETIMEDOUT, 100, 1500);
		expect("  ...and that job times out", pid > 0 && waitpid(pid, &status, 0) == pid &&
		       WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1, 0);
		submit.timeout = 2000;
		snprintf(what, sizeof(what), "31 SUBMIT on cores %#x after them", multi[m].mask);
		timed(npu, &submit, what, EFAULT, 0, 1000);
	}
	close(buf_fd);
hw_done:
	close(other);
	close(npu);
	printf("%d failures\n", failures);
	return failures != 0;
}
