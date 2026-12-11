/*
 * Deterministic high-throughput PTY producer for live-upgrade exact-once and
 * heavy-history stress benchmarks.
 *
 * Modes:
 *   ascii : monotonically numbered plain ASCII lines with per-line checksum
 *   rich  : 24-bit RGB + CJK + Emoji + OSC 8 hyperlink + numbered payload + checksum
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint64_t
now_ns(void)
{
	struct timespec	ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec);
}

static uint32_t
fnv1a32(const char *s, size_t n)
{
	uint32_t	h = 2166136261U;
	size_t		i;

	for (i = 0; i < n; i++) {
		h ^= (unsigned char)s[i];
		h *= 16777619U;
	}
	return (h);
}

static int
write_all(int fd, const char *buf, size_t len)
{
	ssize_t	n;

	while (len != 0) {
		n = write(fd, buf, len);
		if (n == -1) {
			if (errno == EINTR)
				continue;
			return (-1);
		}
		buf += n;
		len -= (size_t)n;
	}
	return (0);
}

static void
write_progress(const char *path, uint64_t seq)
{
	FILE	*f;

	if (path == NULL)
		return;
	f = fopen(path, "wb");
	if (f != NULL) {
		fprintf(f, "%llu\n", (unsigned long long)seq);
		fclose(f);
	}
}

int
main(int argc, char **argv)
{
	const char	*mode = "ascii";
	const char	*tag = "P0";
	const char	*progress_path = NULL;
	uint64_t	 max_lines = 50000;
	double		 rate_mib_s = 0.0; /* 0 = unthrottled */
	double		 duration_s = 0.0; /* >0 overrides max_lines */
	int		 hold_sec = 0;
	int		 i;
	char		*batch;
	size_t		 batch_cap = 32768;
	size_t		 off = 0;
	uint64_t	 seq = 0, total_bytes = 0, start_ns, end_ns = 0;
	uint64_t	 last_prog_ns = 0;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc)
			mode = argv[++i];
		else if (strcmp(argv[i], "--tag") == 0 && i + 1 < argc)
			tag = argv[++i];
		else if (strcmp(argv[i], "--lines") == 0 && i + 1 < argc)
			max_lines = strtoull(argv[++i], NULL, 10);
		else if (strcmp(argv[i], "--rate-mib") == 0 && i + 1 < argc)
			rate_mib_s = strtod(argv[++i], NULL);
		else if (strcmp(argv[i], "--duration") == 0 && i + 1 < argc)
			duration_s = strtod(argv[++i], NULL);
		else if (strcmp(argv[i], "--hold") == 0 && i + 1 < argc)
			hold_sec = atoi(argv[++i]);
		else if (strcmp(argv[i], "--progress-file") == 0 && i + 1 < argc)
			progress_path = argv[++i];
	}

	batch = malloc(batch_cap);
	if (batch == NULL)
		return (1);

	start_ns = now_ns();
	last_prog_ns = start_ns;
	if (duration_s > 0.0)
		end_ns = start_ns + (uint64_t)(duration_s * 1e9);

	for (;;) {
		char		line[512];
		char		body[256];
		uint32_t	chk;
		int		bn, n;

		if (duration_s > 0.0) {
			if (now_ns() >= end_ns)
				break;
		} else if (seq >= max_lines)
			break;

		if (strcmp(mode, "rich") == 0) {
			unsigned int r = (unsigned int)((seq * 17) & 0xff);
			unsigned int g = (unsigned int)((seq * 31) & 0xff);
			unsigned int b = (unsigned int)((seq * 53) & 0xff);

			bn = snprintf(body, sizeof body,
			    "%s SEQ=%010llu 中文测试 🚀 LNK payload_0123456789abcdef",
			    tag, (unsigned long long)seq);
			if (bn <= 0 || (size_t)bn >= sizeof body)
				break;
			chk = fnv1a32(body, (size_t)bn);
			n = snprintf(line, sizeof line,
			    "\033[38;2;%u;%u;%um%s SEQ=%010llu 中文测试 🚀 "
			    "\033]8;id=k%llu;https://t.local/%llu\033\\LNK\033]8;;\033\\"
			    " payload_0123456789abcdef CHK=%08x\033[0m\n",
			    r, g, b, tag, (unsigned long long)seq,
			    (unsigned long long)(seq & 63),
			    (unsigned long long)(seq & 63), chk);
		} else {
			bn = snprintf(body, sizeof body,
			    "%s SEQ=%010llu 0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ",
			    tag, (unsigned long long)seq);
			if (bn <= 0 || (size_t)bn >= sizeof body)
				break;
			chk = fnv1a32(body, (size_t)bn);
			n = snprintf(line, sizeof line,
			    "%s CHK=%08x\n", body, chk);
		}
		if (n <= 0 || (size_t)n >= sizeof line)
			break;

		if (off + (size_t)n > batch_cap) {
			uint64_t	cur;

			if (write_all(STDOUT_FILENO, batch, off) != 0)
				return (2);
			total_bytes += off;
			off = 0;

			cur = now_ns();
			if (progress_path != NULL &&
			    cur - last_prog_ns >= 20000000ULL) {
				write_progress(progress_path, seq);
				last_prog_ns = cur;
			}

			if (rate_mib_s > 0.0) {
				double want_s = (double)total_bytes /
				    (rate_mib_s * 1024.0 * 1024.0);
				uint64_t want_ns = start_ns +
				    (uint64_t)(want_s * 1e9);
				if (want_ns > cur + 500000ULL) {
					struct timespec ts;
					uint64_t diff = want_ns - cur;
					ts.tv_sec = (time_t)(diff / 1000000000ULL);
					ts.tv_nsec = (long)(diff % 1000000000ULL);
					nanosleep(&ts, NULL);
				}
			}
		}
		memcpy(batch + off, line, (size_t)n);
		off += (size_t)n;
		seq++;
	}

	if (off != 0) {
		if (write_all(STDOUT_FILENO, batch, off) != 0)
			return (2);
		total_bytes += off;
	}
	write_progress(progress_path, seq);
	{
		char	done[128];
		int	n = snprintf(done, sizeof done,
		    "DONE_%s COUNT=%llu BYTES=%llu\n", tag,
		    (unsigned long long)seq, (unsigned long long)total_bytes);
		if (n > 0)
			write_all(STDOUT_FILENO, done, (size_t)n);
	}
	free(batch);
	if (hold_sec > 0)
		sleep((unsigned int)hold_sec);
	return (0);
}
