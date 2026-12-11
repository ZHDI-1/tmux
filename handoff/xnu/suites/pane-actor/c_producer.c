#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static uint64_t
mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int
write_all(int fd, const char *buf, size_t len)
{
	size_t off = 0;
	while (off < len) {
		ssize_t n = write(fd, buf + off, len - off);
		if (n > 0) {
			off += (size_t)n;
			continue;
		}
		if (n == -1 && errno == EINTR)
			continue;
		return -1;
	}
	return 0;
}

/* Send DSR (\x1b[6n) and wait for tmux CPR reply (\x1b[<row>;<col>R). */
static int
dsr_barrier(int timeout_ms)
{
	static const char dsr[] = "\x1b[6n";
	char rbuf[256];
	int state = 0; /* 0: wait ESC, 1: wait '[', 2: wait 'R' */
	uint64_t deadline = mono_ns() + (uint64_t)timeout_ms * 1000000ULL;

	if (write_all(STDOUT_FILENO, dsr, sizeof(dsr) - 1) != 0)
		return -1;

	while (mono_ns() < deadline) {
		struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
		uint64_t now = mono_ns();
		int rem_ms = (now < deadline) ? (int)((deadline - now) / 1000000ULL) + 1 : 1;
		int pr = poll(&pfd, 1, rem_ms);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (pr == 0)
			break;
		ssize_t n = read(STDIN_FILENO, rbuf, sizeof(rbuf));
		if (n <= 0) {
			if (n < 0 && (errno == EINTR || errno == EAGAIN))
				continue;
			return -1;
		}
		for (ssize_t i = 0; i < n; i++) {
			unsigned char c = (unsigned char)rbuf[i];
			if (c == 0x1b) {
				state = 1;
			} else if (state == 1) {
				state = (c == '[') ? 2 : 0;
			} else if (state == 2) {
				if ((c >= '0' && c <= '9') || c == ';')
					continue;
				if (c == 'R')
					return 0;
				state = 0;
			}
		}
	}
	return -1;
}

static size_t
build_ascii_chunk(char *buf, size_t cap, int pane_id)
{
	size_t off = 0;
	int line = 0;
	while (off + 104 <= cap) {
		int n = snprintf(buf + off, cap - off,
		    "P%02d-L%06d abcdefghijklmnopqrstuvwxyz0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789abcdefghijk\n",
		    pane_id, line++);
		if (n <= 0 || off + (size_t)n > cap)
			break;
		off += (size_t)n;
	}
	return off;
}

#define MAX_PATCHES 512

struct rich_chunk {
	char *buf;
	size_t len;
	size_t patch_off[MAX_PATCHES];
	int npatches;
};

static struct rich_chunk
build_rich_chunk(size_t target, int pane_id)
{
	struct rich_chunk rc;
	rc.buf = malloc(target + 4096);
	rc.len = 0;
	rc.npatches = 0;
	if (!rc.buf)
		exit(2);

	static const int fg[][3] = {
		{251, 73, 52}, {184, 187, 38}, {250, 189, 47},
		{131, 165, 152}, {211, 134, 155}, {142, 192, 124}
	};
	static const int bg[][3] = {
		{40, 40, 40}, {50, 48, 47}, {29, 32, 33}, {60, 56, 54}
	};
	static const char *cjk[] = {
		"\xe5\xb9\xb6\xe5\x8f\x91\xe9\x94\x81\xe7\xab\x9e\xe4\xba\x89", /* 并发锁竞争 */
		"\xe5\x8a\xa8\xe6\x80\x81\xe5\xae\xbd\xe5\xad\x97\xe7\xac\xa6\xe6\x8a\x98\xe8\xa1\x8c", /* 动态宽字符折行 */
		"\xe8\xb6\x85\xe5\xaf\x8c\xe6\x96\x87\xe6\x9c\xac\xe5\x8e\x8b\xe6\xb5\x8b", /* 超富文本压测 */
		"\xe6\x89\xb9\xe9\x87\x8f\xe6\xb8\xb2\xe6\x9f\x93\xe8\xb7\xaf\xe5\xbe\x84" /* 批量渲染路径 */
	};
	static const char *emo[] = {
		"\xf0\x9f\x9a\x80", /* 🚀 */
		"\xf0\x9f\x91\xa8\xe2\x80\x8d\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x91\xa7\xe2\x80\x8d\xf0\x9f\x91\xa6", /* 👨‍👩‍👧‍👦 */
		"\xf0\x9f\x94\xa5", /* 🔥 */
		"\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x92\xbb" /* 👩‍💻 */
	};

	int seq = 0;
	while (rc.len + 384 <= target) {
		int m = seq % 3;
		const int *f1 = fg[seq % 6];
		const int *f2 = fg[(seq + 2) % 6];
		const int *b1 = bg[seq % 4];
		int n = 0;
		if (m == 0) {
			/* R1: 24-bit RGB SGR + underline color + git-diff style */
			n = snprintf(rc.buf + rc.len, 1024,
			    "\x1b[1;38;2;%d;%d;%d;48;2;%d;%d;%d;58;2;%d;%d;%dm"
			    "R1-%02d-%06d diff --git a/grid_%02d.c b/grid_%02d.c "
			    "\x1b[3;38;2;%d;%d;%dm+struct grid_cell gc={0x%06x}; /* rgb-extd */\x1b[0m\n",
			    f1[0], f1[1], f1[2], b1[0], b1[1], b1[2], f2[0], f2[1], f2[2],
			    pane_id, seq, seq % 32, seq % 32, f2[0], f2[1], f2[2], seq);
		} else if (m == 1) {
			/* R2: RGB + CJK double-width + Emoji + ZWJ + combining acute + Tab */
			n = snprintf(rc.buf + rc.len, 1024,
			    "\x1b[38;2;%d;%d;%d;48;2;%d;%d;%dmR2-%02d-%06d\t%s %s re\xcc\x81sume\xcc\x81 "
			    "\x1b[38;2;%d;%d;%dm%s %s wide-wrap-check-%03d\x1b[0m\n",
			    f1[0], f1[1], f1[2], b1[0], b1[1], b1[2],
			    pane_id, seq, emo[seq % 4], cjk[seq % 4],
			    f2[0], f2[1], f2[2], cjk[(seq + 1) % 4], emo[(seq + 1) % 4], seq % 1000);
		} else {
			/* R3: OSC 133;A (every 16th R3) + unique OSC 8 hyperlink + RGB + CJK + Emoji */
			const char *osc133 = ((seq / 3) % 16 == 0) ? "\x1b]133;A\x1b\\" : "";
			int p1 = snprintf(rc.buf + rc.len, 1024, "%sR3-%02d-%06d \x1b]8;id=p%02d-",
			    osc133, pane_id, seq, pane_id);
			if (rc.npatches < MAX_PATCHES)
				rc.patch_off[rc.npatches++] = rc.len + (size_t)p1;
			int p2 = snprintf(rc.buf + rc.len + p1, 1024 - (size_t)p1,
			    "00000000;https://bench.local/p%02d/l%04d\x1b\\"
			    "\x1b[4;38;2;%d;%d;%dmsrc/grid_%02d.c:%d\x1b[0m\x1b]8;;\x1b\\ "
			    "\xe9\x93\xbe\xe6\x8e\xa5\xe6\xa0\xa1\xe9\xaa\x8c \xf0\x9f\x9a\x80\n",
			    pane_id, seq, f1[0], f1[1], f1[2], seq % 31, seq);
			n = p1 + p2;
		}
		if (n <= 0)
			break;
		rc.len += (size_t)n;
		seq++;
	}
	return rc;
}

static inline void
patch_rich_chunk(struct rich_chunk *rc, uint32_t iter)
{
	static const char hex[] = "0123456789abcdef";
	for (int i = 0; i < rc->npatches; i++) {
		uint32_t v = (iter << 9) | (uint32_t)i;
		char *p = rc->buf + rc->patch_off[i];
		for (int k = 7; k >= 0; k--) {
			p[k] = hex[v & 0xf];
			v >>= 4;
		}
	}
}

int
main(int argc, char **argv)
{
	if (argc < 6) {
		fprintf(stderr, "usage: %s <root> <pane_id> <ascii|rich> <warmup_ms> <measure_ms>\n", argv[0]);
		return 2;
	}
	const char *root = argv[1];
	int pane_id = atoi(argv[2]);
	int is_rich = (strcmp(argv[3], "rich") == 0);
	uint64_t warmup_ns = (uint64_t)atoll(argv[4]) * 1000000ULL;
	uint64_t measure_ns = (uint64_t)atoll(argv[5]) * 1000000ULL;

	struct termios tio;
	if (tcgetattr(STDIN_FILENO, &tio) == 0) {
		cfmakeraw(&tio);
		tcsetattr(STDIN_FILENO, TCSANOW, &tio);
	}

	char *ascii_buf = NULL;
	size_t ascii_len = 0;
	struct rich_chunk rc = { 0 };
	if (is_rich) {
		rc = build_rich_chunk(65536, pane_id);
	} else {
		ascii_buf = malloc(65536);
		if (!ascii_buf)
			return 2;
		ascii_len = build_ascii_chunk(ascii_buf, 65536, pane_id);
	}

	char path[512];
	snprintf(path, sizeof(path), "%s/ready-%d", root, pane_id);
	FILE *f = fopen(path, "w");
	if (f) {
		fprintf(f, "%d\n", (int)getpid());
		fclose(f);
	}

	/* Wait for coordinator 'go' file */
	char go_path[512];
	snprintf(go_path, sizeof(go_path), "%s/go", root);
	while (access(go_path, F_OK) != 0)
		usleep(2000);

	/* Warmup phase */
	uint32_t iter = 1;
	uint64_t w_end = mono_ns() + warmup_ns;
	while (mono_ns() < w_end) {
		if (is_rich) {
			patch_rich_chunk(&rc, iter++);
			if (write_all(STDOUT_FILENO, rc.buf, rc.len) != 0)
				return 3;
		} else {
			if (write_all(STDOUT_FILENO, ascii_buf, ascii_len) != 0)
				return 3;
		}
	}
	/* Flush warmup end-to-end before signaling warmed */
	int w_ok = (dsr_barrier(30000) == 0);

	snprintf(path, sizeof(path), "%s/warmed-%d", root, pane_id);
	f = fopen(path, "w");
	if (f) {
		fprintf(f, "%d\n", w_ok);
		fclose(f);
	}

	/* Wait for synchronized measurement 'measure' file */
	char m_path[512];
	snprintf(m_path, sizeof(m_path), "%s/measure", root);
	while (access(m_path, F_OK) != 0)
		usleep(1000);

	uint64_t t0 = mono_ns();
	uint64_t t_end = t0 + measure_ns;
	uint64_t bytes = 0;
	while (mono_ns() < t_end) {
		if (is_rich) {
			patch_rich_chunk(&rc, iter++);
			if (write_all(STDOUT_FILENO, rc.buf, rc.len) != 0)
				return 4;
			bytes += rc.len;
		} else {
			if (write_all(STDOUT_FILENO, ascii_buf, ascii_len) != 0)
				return 4;
			bytes += ascii_len;
		}
	}
	uint64_t t_written = mono_ns();
	int m_ok = (dsr_barrier(60000) == 0);
	uint64_t t_confirmed = mono_ns();

	double write_s = (double)(t_written - t0) / 1e9;
	double drain_s = (double)(t_confirmed - t_written) / 1e9;
	double total_s = (double)(t_confirmed - t0) / 1e9;
	double mib_s = ((double)bytes / (1024.0 * 1024.0)) / total_s;

	snprintf(path, sizeof(path), "%s/result-%d.json", root, pane_id);
	f = fopen(path, "w");
	if (f) {
		fprintf(f,
		    "{\"pane\":%d,\"ok\":%s,\"bytes\":%llu,\"write_s\":%.6f,"
		    "\"drain_s\":%.6f,\"total_s\":%.6f,\"mib_s\":%.3f}\n",
		    pane_id, m_ok ? "true" : "false", (unsigned long long)bytes,
		    write_s, drain_s, total_s, mib_s);
		fclose(f);
	}

	/* Stay alive until stop file so tmux pane stays open for post-sample */
	char stop_path[512];
	snprintf(stop_path, sizeof(stop_path), "%s/stop", root);
	while (access(stop_path, F_OK) != 0)
		usleep(10000);
	return 0;
}
