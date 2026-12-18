// SPDX-License-Identifier: GPL-2.0
/*
 * PID 1 for tests/hw/hw-test.sh. QEMU gives us the SoC's address map but not its registers, so
 * we write the few the drivers read at probe (IOMMU status, RGA version) straight to the MMIO
 * hole through /dev/mem, load the three modules, confirm their /dev nodes, then run the abuse
 * tests with OPI5_NO_HW=1 so they skip the cases that need a real core to run a job. Output is
 * prefixed "hw-test:" for hw-test.sh to grade; the kernel log it reads alongside catches any
 * KASAN/lockdep/BUG the adversarial ioctls provoke.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static void seed(uint64_t pa, uint32_t v)
{
	int fd = open("/dev/mem", O_RDWR | O_SYNC);
	char *p = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, pa & ~4095ull);

	if (p == MAP_FAILED) {
		printf("hw-test: seed %llx: %s\n", (unsigned long long)pa, strerror(errno));
		return;
	}
	*(volatile uint32_t *)(p + (pa & 4095)) = v;
	munmap(p, 4096);
	close(fd);
}

static int run(const char *path, int rawio)
{
	int st;
	pid_t p = fork();

	if (!p) {
		char *av[] = { (char *)path, 0 }, *ev[] = { (char *)"OPI5_NO_HW=1", 0 };

		/* As on the board: rga-abuse tests what needs it. rga2-planes uses /dev/mem. */
		if (!rawio)
			prctl(PR_CAPBSET_DROP, CAP_SYS_RAWIO);
		execve(path, av, ev);
		_exit(127);
	}
	waitpid(p, &st, 0);
	printf("hw-test: run %s exit %d signal %d\n", path, WEXITSTATUS(st), WTERMSIG(st));
	return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : 1;
}

int main(void)
{
	/* STATUS (reg + 4) for each IOMMU the drivers may touch: paging enabled, stall active. */
	uint32_t mmus[] = { 0xfdab9000, 0xfdaca000, 0xfdada000, 0xfdb60f00, 0xfdb70f00,
			    0xfdc38700, 0xfdc38740, 0xfdc48700, 0xfdc48740,
			    0xfdbdf000, 0xfdbdf040, 0xfdbef000, 0xfdbef040, 0xfdca0000 };
	const char *devs[] = { "/dev/mpp_service", "/dev/rga", "/dev/rknpu", "/dev/dma_heap/system" };
	char line[512];
	FILE *l;
	int fd, bad = 0;

	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	fd = open("/dev/console", O_RDWR);
	dup2(fd, 0);
	dup2(fd, 1);
	dup2(fd, 2);
	setvbuf(stdout, NULL, _IOLBF, 0);
	mkdir("/proc", 0755);
	mkdir("/sys", 0755);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);

	for (unsigned int i = 0; i < sizeof(mmus) / sizeof(*mmus); i++)
		seed(mmus[i] + 4, 0x5);
	seed(0xfdb60018, 0x30000000 | 0x76831); /* rga3 core 0 version */
	seed(0xfdb70018, 0x30000000 | 0x76831); /* rga3 core 1 version */
	seed(0xfdb80028, 0x0320f756);		/* rga2 version */

	l = fopen("/modules", "r");
	while (l && fgets(line, sizeof line, l)) {
		line[strcspn(line, "\n")] = 0;
		fd = open(line, O_RDONLY);
		const char *params = strstr(line, "rk_vcodec") ? "av1=1" : "";

		printf("hw-test: load %s %s\n", line,
		       syscall(SYS_finit_module, fd, params, 0) ? strerror(errno) : "ok");
		close(fd);
	}
	sleep(3); /* let the async probes settle before we look for the nodes */

	for (int i = 0; i < 4; i++) {
		int ok = !access(devs[i], F_OK);

		printf("hw-test: node %s %s\n", devs[i], ok ? "present" : "MISSING");
		bad += !ok;
	}

	bad += run("/t/rga2-planes", 1);
	bad += run("/t/rga-abuse", 0);
	bad += run("/t/mpp-abuse", 0);
	bad += run("/t/rknpu-abuse", 0);
	/* Last: it unloads rga3. */
	bad += run("/t/rga-unload", 0);

	printf("hw-test: done %d\n", bad);
	sync();
	reboot(RB_POWER_OFF);
	return 0;
}
