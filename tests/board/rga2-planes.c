/* RGA2 copies of images with a handle per plane, each plane in one piece or scattered: the
 * driver must turn the MMU on if any plane needs it, and map them all. Run as root:
 * ./rga2-planes. tests/board/pack.sh and tests/hw/hw-test.sh build it.
 * RGA2 takes only memory below 4 GB, which Linux gives out last, so it fills memory until it
 * has some, then frees the rest.
 * With OPI5_NO_HW=1 (QEMU), it does RGA2's copy itself, from the registers and page tables
 * the driver wrote. Each job then times out, as no interrupt comes. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

struct external_buffer {
	uint64_t memory;
	uint32_t type, handle, width, height, format, size;
	uint8_t reserve[252];
};
struct buffer_pool { uint64_t buffers_ptr; uint32_t size; };
#define VIRTUAL_ADDRESS 1
#define IMPORT_BUFFER _IOWR('r', 0x3, struct buffer_pool)
#define RELEASE_BUFFER _IOW('r', 0x4, struct buffer_pool)
#define BLIT_SYNC 0x5017
struct img {
	uint64_t addr[3];
	uint32_t format;
	uint16_t act_w, act_h, x, y, vir_w, vir_h, unused[3], rd_mode, rest[4];
};
#define SRC 8 /* fields of struct rga_req */
#define DST 64
#define CORE 352
#define HANDLE_FLAG 360
#define RGA2 4
#define NV12 0xa
#define I420 0xb

#define PAGE 4096
#define LOW 768 /* pages */
#define HIGH 8
#define CHUNK (64 << 20)
#define GUARD 0xaa

/* Pages below and above 4 GB, no two neighbours adjacent in memory. */
static uint8_t *low, *high;
static int lows, highs, used, pagemap, rga, no_hw, failures;

struct plane { uint8_t *va, *pages; size_t len, size; struct external_buffer buffer; };
struct image { struct plane planes[3]; int count; };

static void report(int good, const char *what, const char *why)
{
	printf("%s %s: %s\n", good ? "PASS" : "FAIL", what, why);
	failures += !good;
}

static uint64_t pfn(const void *va)
{
	uint64_t entry = 0;

	if (pread(pagemap, &entry, 8, (uintptr_t)va / PAGE * 8) != 8 || !(entry >> 63))
		return 0;
	return entry & ((1ull << 55) - 1);
}

static long available_mb(void)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char line[128];
	long kb = 0;

	while (f && fgets(line, sizeof(line), f))
		if (sscanf(line, "MemAvailable: %ld kB", &kb) == 1)
			break;
	if (f)
		fclose(f);
	return kb >> 10;
}

/* Move a page to the end of a pool, unless it's adjacent to the last. */
static void add(uint8_t *pool, int *count, uint8_t *page, uint64_t *last)
{
	uint64_t n = pfn(page);

	if (n <= *last + 1 && n + 1 >= *last)
		return;
	if (mremap(page, PAGE, PAGE, MREMAP_MAYMOVE | MREMAP_FIXED, pool + *count * PAGE) == MAP_FAILED)
		return;
	*last = n;
	++*count;
}

static int fill_pools(void)
{
	static uint8_t *chunks[4096];
	uint64_t last_low = 0, last_high = 0;
	int n = 0;

	low = mmap(NULL, LOW * PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	high = mmap(NULL, HIGH * PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (low == MAP_FAILED || high == MAP_FAILED)
		return -1;
	while (lows < LOW && n < 4096 && available_mb() > 1024) {
		uint8_t *chunk = mmap(NULL, CHUNK, PROT_READ | PROT_WRITE,
				      MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);

		if (chunk == MAP_FAILED)
			break;
		chunks[n++] = chunk;
		for (int i = 0; i < CHUNK && lows < LOW; i += PAGE) {
			uint64_t at = pfn(chunk + i);

			if (at && at < 1 << 20)
				add(low, &lows, chunk + i, &last_low);
			else if (at && highs < HIGH)
				add(high, &highs, chunk + i, &last_high);
		}
	}
	printf("     filled %d MB for %d pages below 4 GB and %d above\n", n * (CHUNK >> 20), lows, highs);
	while (n)
		munmap(chunks[--n], CHUNK);
	return lows == LOW ? 0 : -1;
}

/* A plane: c(ontiguous, within a page), s(cattered), or h(igh: a page above 4 GB). */
static int take(struct plane *plane, char layout, size_t len)
{
	size_t offset = layout == 's' ? (len > PAGE ? 1024 : PAGE - 512) : len < PAGE ? 512 : 0;
	struct buffer_pool pool = { .buffers_ptr = (uintptr_t)&plane->buffer, .size = 1 };
	uint64_t last = 0;
	size_t i;

	plane->len = len;
	plane->size = (offset + len + PAGE - 1) / PAGE * PAGE;
	if (layout == 'h') {
		plane->pages = high;
	} else {
		plane->pages = low + used * PAGE;
		used += plane->size / PAGE;
		if (used > LOW)
			return -1;
	}
	plane->va = plane->pages + offset;
	memset(plane->pages, GUARD, plane->size);
	memset(&plane->buffer, 0, sizeof(plane->buffer));
	plane->buffer.memory = (uintptr_t)plane->va;
	plane->buffer.type = VIRTUAL_ADDRESS;
	plane->buffer.size = len;
	if (ioctl(rga, IMPORT_BUFFER, &pool) < 0)
		return -1;
	/* Imported, the pages can't move any more: are they still where we want them? */
	for (i = 0; i < plane->size; i += PAGE) {
		uint64_t at = pfn(plane->pages + i);

		if (!at || (at >= 1 << 20) != (layout == 'h') || at == last + 1)
			return -1;
		last = at;
	}
	return (layout == 's') == (plane->size > PAGE) ? 0 : -1;
}

/* An image with a plane per letter of the layout, or one for all of it. */
static int make(struct image *image, int format, int w, int h, const char *layout)
{
	size_t chroma = format == NV12 ? w * h / 2 : w * h / 4;

	memset(image, 0, sizeof(*image));
	for (; layout[image->count]; image->count++) {
		size_t len = !layout[1] ? (size_t)w * h * 3 / 2 : image->count ? chroma : (size_t)w * h;

		if (take(&image->planes[image->count], layout[image->count], len) < 0) {
			image->count++;
			return -1;
		}
	}
	return 0;
}

static void drop(struct image *image)
{
	for (int i = 0; i < image->count; i++) {
		struct buffer_pool pool = { .buffers_ptr = (uintptr_t)&image->planes[i].buffer, .size = 1 };

		if (image->planes[i].buffer.handle)
			ioctl(rga, RELEASE_BUFFER, &pool);
	}
}

/* The image's bytes in order, whatever its planes; returns whether all around them is intact. */
static int gather(const struct image *image, uint8_t *out)
{
	int intact = 1;

	for (int i = 0; i < image->count; i++) {
		const struct plane *plane = &image->planes[i];

		memcpy(out, plane->va, plane->len);
		out += plane->len;
		for (const uint8_t *p = plane->pages; p < plane->pages + plane->size; p++)
			if ((p < plane->va || p >= plane->va + plane->len) && *p != GUARD)
				intact = 0;
	}
	return intact;
}

/* QEMU only: RGA2's part. */
static uint8_t *ram;
static volatile uint32_t *regs;
static struct { int format, w, h; const char *error; } job;

#define RAM 0x40000000ul /* virt's, up to the faked registers */
#define RAM_END 0xfd000000ul

static void *phys(uint64_t at)
{
	return at >= RAM && at < RAM_END ? ram + (at - RAM) : NULL;
}

static void *translate(uint32_t at, int mmu, uint32_t table)
{
	uint32_t *entry;

	if (!mmu)
		return phys(at);
	entry = phys(((uint64_t)table << 4) + at / PAGE * 4);
	return entry ? phys((uint64_t)*entry + at % PAGE) : NULL;
}

static void *rga2(void *arg)
{
	uint32_t cmd[32], *p;
	int planes = job.format == NV12 ? 2 : 3;

	/* Refused jobs never start. */
	for (int i = 0; !regs[2]; i++) {
		if (i == 500)
			return NULL;
		usleep(1000);
	}
	usleep(1000);
	p = phys(regs[2]); /* CMD_BASE */
	if (!p) {
		job.error = "no command buffer";
		return arg;
	}
	memcpy(cmd, p, sizeof(cmd));
	for (int i = 0; i < planes; i++) {
		int len = !i ? job.w * job.h : job.w * job.h / (planes == 2 ? 2 : 4);

		for (int at = 0; at < len; at++) {
			/* SRC_BASE0, DST_BASE0, MMU_CTRL1, MMU_SRC_BASE and MMU_DST_BASE */
			uint8_t *from = translate(cmd[2 + i] + at, cmd[27] & 1, cmd[28]), *to, byte;

			if (from) {
				byte = *from;
				to = translate(cmd[15 + i] + at, cmd[27] >> 8 & 1, cmd[30]);
			}
			if (!from || !to) {
				job.error = "RGA2 was given an address outside memory";
				return arg;
			}
			*to = byte;
		}
	}
	return arg;
}

static int blit(uint8_t *task)
{
	pthread_t core;
	void *ran;
	int ret;

	if (!no_hw)
		return ioctl(rga, BLIT_SYNC, task);
	regs[2] = 0;
	job.error = NULL;
	if (pthread_create(&core, NULL, rga2, &job))
		return -1;
	ret = ioctl(rga, BLIT_SYNC, task);
	pthread_join(core, &ran);
	/* The next job cleans up one that has timed out. */
	if (ran)
		usleep(200000);
	return ran ? 0 : ret;
}

static void copy(int format, int w, int h, const char *from, const char *to)
{
	static uint8_t want[320 * 240 * 3 / 2], got[sizeof(want)], task[PAGE];
	static uint32_t seed = 1;
	struct image src, dst;
	struct img img = { .format = format, .act_w = w, .act_h = h, .vir_w = w, .vir_h = h, .rd_mode = 1 };
	int refuse = !!strchr(from, 'h'), ret, intact;
	size_t size = w * h * 3 / 2;
	char what[96];

	_Static_assert(sizeof(struct img) == 56, "struct rga_img_info_t");
	snprintf(what, sizeof(what), "%s %dx%d, planes %s to %s", format == NV12 ? "NV12" : "I420", w, h, from, to);
	ret = make(&src, format, w, h, from);
	if (make(&dst, format, w, h, to) < 0 || ret < 0) {
		report(0, what, "couldn't set up its buffers");
		goto out;
	}
	for (int i = 0; i < src.count; i++)
		for (size_t at = 0; at < src.planes[i].len; at++) {
			seed = seed * 1103515245 + 12345;
			src.planes[i].va[at] = seed >> 16;
		}
	gather(&src, want);

	memset(task, 0, sizeof(task));
	task[CORE] = RGA2;
	task[HANDLE_FLAG] = 1;
	for (int i = 0; i < src.count; i++)
		img.addr[i] = src.planes[i].buffer.handle;
	memcpy(task + SRC, &img, sizeof(img));
	memset(img.addr, 0, sizeof(img.addr));
	for (int i = 0; i < dst.count; i++)
		img.addr[i] = dst.planes[i].buffer.handle;
	memcpy(task + DST, &img, sizeof(img));

	job.format = format;
	job.w = w;
	job.h = h;
	ret = blit(task);
	if (refuse) {
		report(ret < 0, what, ret < 0 ? "refused" : "not refused");
		goto out;
	}
	intact = gather(&dst, got);
	if (ret < 0)
		report(0, what, strerror(errno));
	else if (job.error)
		report(0, what, job.error);
	else if (memcmp(want, got, size))
		report(0, what, "the copy differs");
	else
		report(intact, what, intact ? "identical" : "wrote outside the image");
out:
	drop(&src);
	drop(&dst);
}

int main(void)
{
	/* One buffer first, as librga does it: if that fails, it isn't the planes. */
	static const char *const i420[] = { "s", "css", "ccs", "csc", "scc", "ccc", "sss" };
	static const char *const nv12[] = { "s", "cs", "sc", "cc", "ss" };
	FILE *f = fopen("/proc/self/oom_score_adj", "w");
	unsigned int i;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (f) {
		fputs("1000", f);
		fclose(f);
	}
	no_hw = !!getenv("OPI5_NO_HW");
	rga = open("/dev/rga", O_RDWR);
	pagemap = open("/proc/self/pagemap", O_RDONLY);
	if (rga < 0 || pagemap < 0) {
		perror("setup");
		return 2;
	}
	if (no_hw) {
		int mem = open("/dev/mem", O_RDWR);

		regs = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, mem, 0xfdb80000);
		ram = mmap(NULL, RAM_END - RAM, PROT_READ | PROT_WRITE, MAP_SHARED, mem, RAM);
		if (regs == MAP_FAILED || ram == MAP_FAILED) {
			perror("/dev/mem");
			return 2;
		}
	}
	if (fill_pools() < 0) {
		fprintf(stderr, "not enough memory below 4 GB, or not root\n");
		return 2;
	}

	for (i = 0; i < sizeof(i420) / sizeof(*i420); i++)
		copy(I420, 64, 64, i420[i], "s");
	for (i = 0; i < sizeof(nv12) / sizeof(*nv12); i++)
		copy(NV12, 64, 64, nv12[i], "s");
	if (highs) {
		copy(NV12, 64, 64, "ch", "s");
		copy(I420, 64, 64, "cch", "s");
	} else {
		printf("SKIP a plane above 4 GB: there's no such memory\n");
	}
	/* With a driver that gets these wrong, RGA2 writes to memory that isn't ours. */
	if (failures) {
		printf("SKIP writing to separate planes, as reading them failed\n%d failures\n", failures);
		return 1;
	}
	for (i = 1; i < sizeof(i420) / sizeof(*i420); i++)
		copy(I420, 64, 64, "s", i420[i]);
	for (i = 1; i < sizeof(nv12) / sizeof(*nv12); i++)
		copy(NV12, 64, 64, "s", nv12[i]);
	copy(I420, 320, 240, "sss", "sss");
	copy(NV12, 320, 240, "ss", "ss");

	printf("%d failures\n", failures);
	return failures != 0;
}
