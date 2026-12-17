/* Bad requests the MPP driver must refuse without touching memory: register-translation
 * indices and decoder formats past their tables, rkvenc and av1dec register ranges that wrap,
 * and av1dec ranges that are unaligned or need more entries than a task has.
 * Build with tests/abuse/Makefile, then run on the board as root: ./mpp-abuse
 * Never run it against Rockchip's unhardened driver: cases 1, 3, 4, 6 and 9 write past a heap
 * buffer there.
 * The ioctl succeeds either way (MPP drops a refused task silently), so each case
 * looks for the driver's refusal in the kernel log instead. */
#include <errno.h>
#include <fcntl.h>
#include <linux/ioctl.h>
#include <linux/types.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct msg { __u32 cmd, flags, size, offset; __u64 data; };
#define CFG_V1 _IOW('v', 1, unsigned int)
#define QUERY_HW_SUPPORT 0x000
#define INIT_CLIENT_TYPE 0x100
#define INIT_TRANS_TABLE 0x102
#define SET_REG_WRITE 0x200
#define SET_REG_READ 0x201
#define MULTI 1
#define LAST 2
#define AV1DEC 4
#define RKVDEC 9
#define RKVENC 16

static int failures, kmsg;
static __u32 regs[1024];
/* av1dec's three register classes: 0-0x7fc, 0x10000-0x10294 and 0x20000-0x2034c. */
static __u32 av1_regs[0x20350 / 4];

/* Skip what's already in the log. */
static void kmsg_drain(void)
{
	char rec[1024];

	while (read(kmsg, rec, sizeof(rec)) > 0 || errno == EPIPE)
		;
}

static int kmsg_has(const char *what)
{
	char rec[1024];
	ssize_t n;
	int found = 0;

	while ((n = read(kmsg, rec, sizeof(rec) - 1)) > 0 || errno == EPIPE) {
		if (n <= 0)
			continue;
		rec[n] = 0;
		found |= strstr(rec, what) != NULL;
	}
	return found;
}

/* Open a session for client, then send the messages as one task. */
static void expect(const char *what, __u32 client, struct msg *msgs, int count, const char *refusal)
{
	struct msg init = { INIT_CLIENT_TYPE, 0, sizeof(client), 0, (__u64)(unsigned long)&client };
	int mpp = open("/dev/mpp_service", O_RDWR), ret, good;

	for (int i = 0; i < count; i++)
		msgs[i].flags = MULTI | (i == count - 1 ? LAST : 0);
	kmsg_drain();
	ret = mpp < 0 || ioctl(mpp, CFG_V1, &init) ? -1 : ioctl(mpp, CFG_V1, msgs);
	good = ret == 0 && kmsg_has(refusal);
	printf("%s %s: %s\n", good ? "PASS" : "FAIL", what,
	       ret ? strerror(errno) : good ? "refused" : "not refused");
	failures += !good;
	if (mpp >= 0)
		close(mpp);
}

int main(void)
{
	__u16 past[] = { 1000 };
	struct msg table = { INIT_TRANS_TABLE, 0, sizeof(past), 0, (__u64)(unsigned long)past };
	struct msg write = { SET_REG_WRITE, 0, 11 * 4, 0, (__u64)(unsigned long)regs };
	/* rkvenc2 registers 0x280-0x3f4: the picture class, which holds the format and fds. */
	struct msg pic = { SET_REG_WRITE, 0, 0x3f4 - 0x280 + 4, 0x280, (__u64)(unsigned long)regs };
	/* Ends at offset 0x40 + 0xffffffd0 - 4, wrapped to 0xc: inside class 0. */
	struct msg wrap = { SET_REG_READ, 0, 0xffffffd0, 0x40, (__u64)(unsigned long)regs };
	struct msg av1_all = { SET_REG_WRITE, 0, sizeof(av1_regs), 0, (__u64)(unsigned long)av1_regs };
	struct msg msgs[6];
	__u32 hw = 0;
	struct msg query = { QUERY_HW_SUPPORT, 0, sizeof(hw), 0, (__u64)(unsigned long)&hw };
	int mpp = open("/dev/mpp_service", O_RDWR);

	kmsg = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	if (mpp < 0 || kmsg < 0 || ioctl(mpp, CFG_V1, &query)) {
		perror("/dev/mpp_service or /dev/kmsg");
		return 2;
	}
	close(mpp);
	if (!(hw & 1u << RKVDEC) || !(hw & 1u << RKVENC) || !(hw & 1u << AV1DEC)) {
		printf("FAIL: no rkvdec2, rkvenc2 or av1dec (hw_support %#x)\n", hw);
		return 2;
	}

	msgs[0] = table;
	msgs[1] = write;
	expect("1 rkvdec2, INIT_TRANS_TABLE index past the task", RKVDEC, msgs, 2, "register 1000 past the");
	regs[9] = 0x3ff;
	msgs[0] = write;
	expect("2 rkvdec2, format 1023 (4 tables)", RKVDEC, msgs, 1, "no translation table for format 1023");
	regs[9] = 0;
	msgs[0] = table;
	msgs[1] = pic;
	expect("3 rkvenc2, INIT_TRANS_TABLE index past the class", RKVENC, msgs, 2, "register 1000 past the");
	msgs[0] = wrap;
	expect("4 rkvenc2, read range wrapping 32 bits", RKVENC, msgs, 1, "bad register range, offset 00000040");
	msgs[0] = wrap;
	msgs[0].cmd = SET_REG_WRITE;
	expect("5 rkvenc2, write range wrapping 32 bits", RKVENC, msgs, 1, "bad register range, offset 00000040");
	msgs[0] = table;
	msgs[1] = write;
	expect("6 av1dec, INIT_TRANS_TABLE index past the class", AV1DEC, msgs, 2, "register 1000 past the");
	msgs[0] = wrap;
	expect("7 av1dec, read range wrapping 32 bits", AV1DEC, msgs, 1, "bad register range, offset 00000040");
	msgs[0] = write;
	msgs[0].offset = 2;
	expect("8 av1dec, unaligned write", AV1DEC, msgs, 1, "bad register range, offset 00000002");
	/* An entry per class each: 18 for the task's 16. */
	for (int i = 0; i < 6; i++)
		msgs[i] = av1_all;
	expect("9 av1dec, writes spanning every class", AV1DEC, msgs, 6, "too many register writes");

	close(kmsg);
	printf("%d failures\n", failures);
	return failures != 0;
}
