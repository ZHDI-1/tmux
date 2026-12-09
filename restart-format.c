/* $OpenBSD$ */

/*
 * Streaming chunked binary TLV writer/reader and section codec registry.
 */

#include <sys/types.h>

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef HAVE_LIBZ
#include <zlib.h>
#endif

#include "tmux.h"
#include "restart-format.h"

#define CKPT_IO_BUFSIZE		(256U * 1024U)
#define CKPT_MAX_SECTIONS	64

struct ckpt_writer {
	int		 fd;
	u_char		*buf;
	size_t		 buf_used;
	size_t		 crc_start;
	off_t		 file_pos;

	int		 in_chunk;
	char		 chunk_fourcc[4];
	uint16_t	 chunk_flags;
	uint16_t	 chunk_version;
	off_t		 chunk_hdr_off;
	uint64_t	 chunk_len;
	uint32_t	 chunk_crc;

	uint64_t	 chunk_count;
	uint32_t	 chain_crc;
};

struct ckpt_reader {
	int		 fd;
	u_char		*buf;
	size_t		 buf_off;
	size_t		 buf_len;
	size_t		 crc_start;

	int		 in_chunk;
	int		 seen_end;
	struct ckpt_chunk_header cur_hdr;
	uint64_t	 cur_left;
	uint32_t	 cur_crc;

	uint64_t	 chunk_count;
	uint32_t	 chain_crc;
	uint64_t	 total_alloc;
};

static const struct restart_section_ops *restart_sections[CKPT_MAX_SECTIONS];
static size_t restart_section_count;

/* Little-endian helpers. */
static void
le16_encode(u_char *p, uint16_t v)
{
	p[0] = (u_char)(v & 0xff);
	p[1] = (u_char)((v >> 8) & 0xff);
}

static void
le32_encode(u_char *p, uint32_t v)
{
	p[0] = (u_char)(v & 0xff);
	p[1] = (u_char)((v >> 8) & 0xff);
	p[2] = (u_char)((v >> 16) & 0xff);
	p[3] = (u_char)((v >> 24) & 0xff);
}

static void
le64_encode(u_char *p, uint64_t v)
{
	le32_encode(p, (uint32_t)(v & 0xffffffffU));
	le32_encode(p + 4, (uint32_t)(v >> 32));
}

static uint16_t
le16_decode(const u_char *p)
{
	return ((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
le32_decode(const u_char *p)
{
	return ((uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	    ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
}

static uint64_t
le64_decode(const u_char *p)
{
	return ((uint64_t)le32_decode(p) | ((uint64_t)le32_decode(p + 4) << 32));
}

/* IEEE CRC32. */
uint32_t
ckpt_crc32_update(uint32_t crc, const void *data, size_t len)
{
#ifdef HAVE_LIBZ
	const Bytef	*p = data;
	uInt		 chunk;

	while (len != 0) {
		chunk = len > UINT_MAX ? UINT_MAX : (uInt)len;
		crc = (uint32_t)crc32(crc, p, chunk);
		p += chunk;
		len -= chunk;
	}
	return (crc);
#else
	static uint32_t	 table[256];
	static int	 init;
	const u_char	*p = data;
	uint32_t	 c;
	size_t		 i;
	int		 j;

	if (!init) {
		for (i = 0; i < 256; i++) {
			c = (uint32_t)i;
			for (j = 0; j < 8; j++)
				c = (c & 1) ? (0xedb88320U ^ (c >> 1)) :
				    (c >> 1);
			table[i] = c;
		}
		init = 1;
	}
	c = crc ^ 0xffffffffU;
	for (i = 0; i < len; i++)
		c = table[(c ^ p[i]) & 0xff] ^ (c >> 8);
	return (c ^ 0xffffffffU);
#endif
}

static int
write_all(int fd, const u_char *buf, size_t len, char **cause)
{
	ssize_t	n;

	while (len != 0) {
		n = write(fd, buf, len);
		if (n == -1) {
			if (errno == EINTR)
				continue;
			xasprintf(cause, "checkpoint write failed: %s",
			    strerror(errno));
			return (-1);
		}
		buf += n;
		len -= (size_t)n;
	}
	return (0);
}

static int
pwrite_all(int fd, const u_char *buf, size_t len, off_t off, char **cause)
{
	ssize_t	n;

	while (len != 0) {
		n = pwrite(fd, buf, len, off);
		if (n == -1) {
			if (errno == EINTR)
				continue;
			xasprintf(cause, "checkpoint pwrite failed: %s",
			    strerror(errno));
			return (-1);
		}
		buf += n;
		off += n;
		len -= (size_t)n;
	}
	return (0);
}

static int
ckpt_writer_flush(struct ckpt_writer *w, char **cause)
{
	if (w->buf_used == 0)
		return (0);
	if (w->in_chunk && w->buf_used > w->crc_start) {
		w->chunk_crc = ckpt_crc32_update(w->chunk_crc,
		    w->buf + w->crc_start, w->buf_used - w->crc_start);
	}
	if (write_all(w->fd, w->buf, w->buf_used, cause) != 0)
		return (-1);
	w->file_pos += (off_t)w->buf_used;
	w->buf_used = 0;
	w->crc_start = 0;
	return (0);
}

static int
ckpt_writer_raw(struct ckpt_writer *w, const void *data, size_t len,
    char **cause)
{
	const u_char	*p = data;
	size_t		 room;

	while (len != 0) {
		if (w->buf_used == 0 && len >= CKPT_IO_BUFSIZE) {
			if (w->in_chunk) {
				w->chunk_crc = ckpt_crc32_update(w->chunk_crc,
				    p, len);
			}
			if (write_all(w->fd, p, len, cause) != 0)
				return (-1);
			w->file_pos += (off_t)len;
			return (0);
		}
		room = CKPT_IO_BUFSIZE - w->buf_used;
		if (len < room)
			room = len;
		memcpy(w->buf + w->buf_used, p, room);
		w->buf_used += room;
		p += room;
		len -= room;
		if (w->buf_used == CKPT_IO_BUFSIZE &&
		    ckpt_writer_flush(w, cause) != 0)
			return (-1);
	}
	return (0);
}

struct ckpt_writer *
ckpt_writer_open(int fd, uint32_t generation, char **cause)
{
	struct ckpt_writer	*w;
	u_char			 hdr[CKPT_HEADER_SIZE];
	uint32_t		 crc;

	if (lseek(fd, 0, SEEK_SET) == -1) {
		xasprintf(cause, "checkpoint seek failed: %s", strerror(errno));
		return (NULL);
	}
	if (ftruncate(fd, 0) == -1) {
		xasprintf(cause, "checkpoint truncate failed: %s",
		    strerror(errno));
		return (NULL);
	}

	w = xcalloc(1, sizeof *w);
	w->fd = fd;
	w->buf = xmalloc(CKPT_IO_BUFSIZE);

	memcpy(hdr, CKPT_MAGIC, CKPT_MAGIC_LEN);
	le16_encode(hdr + 8, CKPT_FORMAT_MAJOR);
	le16_encode(hdr + 10, CKPT_FORMAT_MINOR);
	le16_encode(hdr + 12, CKPT_MIN_READER);
	le16_encode(hdr + 14, 0);
	le64_encode(hdr + 16, (uint64_t)time(NULL));
	le32_encode(hdr + 24, generation);
	crc = ckpt_crc32_update(0, hdr, 28);
	le32_encode(hdr + 28, crc);

	if (ckpt_writer_raw(w, hdr, sizeof hdr, cause) != 0) {
		ckpt_writer_close(w);
		return (NULL);
	}
	return (w);
}

int
ckpt_writer_begin_chunk(struct ckpt_writer *w, const char fourcc[4],
    uint16_t flags, uint16_t version, char **cause)
{
	u_char	placeholder[CKPT_CHUNK_HDR_SIZE];

	if (w->in_chunk) {
		xasprintf(cause, "nested checkpoint chunk not allowed");
		return (-1);
	}
	if (ckpt_writer_flush(w, cause) != 0)
		return (-1);

	w->chunk_hdr_off = w->file_pos;
	memcpy(w->chunk_fourcc, fourcc, 4);
	w->chunk_flags = flags;
	w->chunk_version = version;
	w->chunk_len = 0;
	w->chunk_crc = 0;

	memset(placeholder, 0, sizeof placeholder);
	if (ckpt_writer_raw(w, placeholder, sizeof placeholder, cause) != 0)
		return (-1);
	w->crc_start = w->buf_used;
	w->in_chunk = 1;
	return (0);
}

int
ckpt_writer_end_chunk(struct ckpt_writer *w, char **cause)
{
	u_char	hdr[CKPT_CHUNK_HDR_SIZE];

	if (!w->in_chunk) {
		xasprintf(cause, "checkpoint chunk end without begin");
		return (-1);
	}
	if (ckpt_writer_flush(w, cause) != 0)
		return (-1);

	memcpy(hdr, w->chunk_fourcc, 4);
	le16_encode(hdr + 4, w->chunk_flags);
	le16_encode(hdr + 6, w->chunk_version);
	le64_encode(hdr + 8, w->chunk_len);
	le32_encode(hdr + 16, w->chunk_crc);
	le32_encode(hdr + 20, 0);

	if (pwrite_all(w->fd, hdr, sizeof hdr, w->chunk_hdr_off, cause) != 0)
		return (-1);

	if (memcmp(w->chunk_fourcc, "END0", 4) != 0) {
		w->chunk_count++;
		w->chain_crc = ckpt_crc32_update(w->chain_crc, hdr, sizeof hdr);
	}
	w->in_chunk = 0;
	return (0);
}

int
ckpt_writer_finish(struct ckpt_writer *w, char **cause)
{
	if (w->in_chunk) {
		xasprintf(cause, "unclosed checkpoint chunk at finish");
		return (-1);
	}
	if (ckpt_writer_begin_chunk(w, "END0", CKPT_CHUNK_CRITICAL, 1,
	    cause) != 0)
		return (-1);
	if (ckpt_put_u64(w, w->chunk_count, cause) != 0 ||
	    ckpt_put_u32(w, w->chain_crc, cause) != 0 ||
	    ckpt_put_u32(w, 0, cause) != 0)
		return (-1);
	if (ckpt_writer_end_chunk(w, cause) != 0)
		return (-1);
	if (lseek(w->fd, 0, SEEK_SET) == -1) {
		xasprintf(cause, "checkpoint rewind failed: %s",
		    strerror(errno));
		return (-1);
	}
	return (0);
}

void
ckpt_writer_close(struct ckpt_writer *w)
{
	if (w == NULL)
		return;
	free(w->buf);
	free(w);
}

int
ckpt_put_bytes(struct ckpt_writer *w, const void *data, size_t len,
    char **cause)
{
	if (!w->in_chunk) {
		xasprintf(cause, "checkpoint write outside chunk");
		return (-1);
	}
	if (len == 0)
		return (0);
	w->chunk_len += len;
	return (ckpt_writer_raw(w, data, len, cause));
}

int
ckpt_put_u8(struct ckpt_writer *w, uint8_t v, char **cause)
{
	return (ckpt_put_bytes(w, &v, 1, cause));
}

int
ckpt_put_u16(struct ckpt_writer *w, uint16_t v, char **cause)
{
	u_char	b[2];

	le16_encode(b, v);
	return (ckpt_put_bytes(w, b, sizeof b, cause));
}

int
ckpt_put_u32(struct ckpt_writer *w, uint32_t v, char **cause)
{
	u_char	b[4];

	le32_encode(b, v);
	return (ckpt_put_bytes(w, b, sizeof b, cause));
}

int
ckpt_put_u64(struct ckpt_writer *w, uint64_t v, char **cause)
{
	u_char	b[8];

	le64_encode(b, v);
	return (ckpt_put_bytes(w, b, sizeof b, cause));
}

int
ckpt_put_i32(struct ckpt_writer *w, int32_t v, char **cause)
{
	return (ckpt_put_u32(w, (uint32_t)v, cause));
}

int
ckpt_put_i64(struct ckpt_writer *w, int64_t v, char **cause)
{
	return (ckpt_put_u64(w, (uint64_t)v, cause));
}

int
ckpt_put_varint(struct ckpt_writer *w, uint64_t v, char **cause)
{
	u_char	b[10];
	size_t	n = 0;

	do {
		b[n] = (u_char)(v & 0x7fU);
		v >>= 7;
		if (v != 0)
			b[n] |= 0x80U;
		n++;
	} while (v != 0);
	return (ckpt_put_bytes(w, b, n, cause));
}

int
ckpt_put_str(struct ckpt_writer *w, const char *s, char **cause)
{
	size_t	len;

	if (s == NULL)
		s = "";
	len = strlen(s);
	if (len > CKPT_MAX_STRING) {
		xasprintf(cause, "checkpoint string too long (%zu)", len);
		return (-1);
	}
	if (ckpt_put_varint(w, len, cause) != 0)
		return (-1);
	return (ckpt_put_bytes(w, s, len, cause));
}

int
ckpt_put_optstr(struct ckpt_writer *w, const char *s, char **cause)
{
	if (s == NULL)
		return (ckpt_put_u8(w, 0, cause));
	if (ckpt_put_u8(w, 1, cause) != 0)
		return (-1);
	return (ckpt_put_str(w, s, cause));
}

int
ckpt_put_blob(struct ckpt_writer *w, const void *data, size_t len,
    char **cause)
{
	if (len > CKPT_MAX_BLOB) {
		xasprintf(cause, "checkpoint blob too large (%zu)", len);
		return (-1);
	}
	if (ckpt_put_varint(w, len, cause) != 0)
		return (-1);
	return (ckpt_put_bytes(w, data, len, cause));
}

/* Reader helpers. */
static void
ckpt_reader_commit_crc(struct ckpt_reader *r)
{
	if (r->in_chunk && r->buf_off > r->crc_start) {
		r->cur_crc = ckpt_crc32_update(r->cur_crc,
		    r->buf + r->crc_start, r->buf_off - r->crc_start);
		r->crc_start = r->buf_off;
	}
}

static int
ckpt_reader_fill(struct ckpt_reader *r, char **cause)
{
	ssize_t	n;

	ckpt_reader_commit_crc(r);
	for (;;) {
		n = read(r->fd, r->buf, CKPT_IO_BUFSIZE);
		if (n == -1) {
			if (errno == EINTR)
				continue;
			xasprintf(cause, "checkpoint read failed: %s",
			    strerror(errno));
			return (-1);
		}
		r->buf_off = 0;
		r->crc_start = 0;
		r->buf_len = (size_t)n;
		return (n == 0 ? 0 : 1);
	}
}

static int
ckpt_reader_raw(struct ckpt_reader *r, void *dst, size_t len, char **cause)
{
	u_char	*p = dst;
	size_t	 avail, take;
	int	 rc;

	while (len != 0) {
		avail = r->buf_len - r->buf_off;
		if (avail == 0) {
			rc = ckpt_reader_fill(r, cause);
			if (rc < 0)
				return (-1);
			if (rc == 0) {
				xasprintf(cause,
				    "unexpected EOF in checkpoint");
				return (-1);
			}
			avail = r->buf_len;
		}
		take = len < avail ? len : avail;
		if (p != NULL) {
			memcpy(p, r->buf + r->buf_off, take);
			p += take;
		}
		r->buf_off += take;
		len -= take;
	}
	return (0);
}

struct ckpt_reader *
ckpt_reader_open(int fd, struct ckpt_file_header *out_hdr, char **cause)
{
	struct ckpt_reader	*r;
	u_char			 hdr[CKPT_HEADER_SIZE];
	uint32_t		 want_crc, got_crc;
	uint16_t		 major, minor, min_reader, hflags;

	if (lseek(fd, 0, SEEK_SET) == -1 && errno != ESPIPE) {
		xasprintf(cause, "checkpoint seek failed: %s", strerror(errno));
		return (NULL);
	}

	r = xcalloc(1, sizeof *r);
	r->fd = fd;
	r->buf = xmalloc(CKPT_IO_BUFSIZE);

	if (ckpt_reader_raw(r, hdr, sizeof hdr, cause) != 0) {
		ckpt_reader_close(r);
		return (NULL);
	}
	if (memcmp(hdr, CKPT_MAGIC, CKPT_MAGIC_LEN) != 0) {
		xasprintf(cause, "invalid checkpoint magic");
		ckpt_reader_close(r);
		return (NULL);
	}
	want_crc = ckpt_crc32_update(0, hdr, 28);
	got_crc = le32_decode(hdr + 28);
	if (want_crc != got_crc) {
		xasprintf(cause, "checkpoint header CRC mismatch");
		ckpt_reader_close(r);
		return (NULL);
	}

	major = le16_decode(hdr + 8);
	minor = le16_decode(hdr + 10);
	min_reader = le16_decode(hdr + 12);
	hflags = le16_decode(hdr + 14);
	if (min_reader > CKPT_FORMAT_MAJOR) {
		xasprintf(cause,
		    "checkpoint requires reader v%u (this binary supports v%u)",
		    min_reader, CKPT_FORMAT_MAJOR);
		ckpt_reader_close(r);
		return (NULL);
	}
	if (out_hdr != NULL) {
		out_hdr->format_major = major;
		out_hdr->format_minor = minor;
		out_hdr->min_reader = min_reader;
		out_hdr->header_flags = hflags;
		out_hdr->created_sec = le64_decode(hdr + 16);
		out_hdr->generation = le32_decode(hdr + 24);
	}
	return (r);
}

int
ckpt_reader_next_chunk(struct ckpt_reader *r, struct ckpt_chunk_header *hdr,
    char **cause)
{
	u_char	raw[CKPT_CHUNK_HDR_SIZE];

	if (r->in_chunk) {
		xasprintf(cause, "previous checkpoint chunk not finished");
		return (-1);
	}
	if (r->seen_end)
		return (0);
	if (ckpt_reader_raw(r, raw, sizeof raw, cause) != 0)
		return (-1);

	memcpy(hdr->fourcc, raw, 4);
	hdr->flags = le16_decode(raw + 4);
	hdr->version = le16_decode(raw + 6);
	hdr->payload_len = le64_decode(raw + 8);
	hdr->payload_crc32 = le32_decode(raw + 16);
	hdr->reserved = le32_decode(raw + 20);

	r->cur_hdr = *hdr;
	r->cur_left = hdr->payload_len;
	r->cur_crc = 0;
	r->crc_start = r->buf_off;
	r->in_chunk = 1;

	if (memcmp(hdr->fourcc, "END0", 4) != 0) {
		r->chunk_count++;
		r->chain_crc = ckpt_crc32_update(r->chain_crc, raw, sizeof raw);
	}
	return (1);
}

int
ckpt_reader_finish_chunk(struct ckpt_reader *r, char **cause)
{
	if (!r->in_chunk) {
		xasprintf(cause, "no active checkpoint chunk to finish");
		return (-1);
	}
	if (r->cur_left != 0) {
		xasprintf(cause,
		    "chunk '%.4s' has %llu unread trailing bytes",
		    r->cur_hdr.fourcc, (unsigned long long)r->cur_left);
		return (-1);
	}
	ckpt_reader_commit_crc(r);
	if (r->cur_crc != r->cur_hdr.payload_crc32) {
		xasprintf(cause, "chunk '%.4s' CRC32 mismatch",
		    r->cur_hdr.fourcc);
		return (-1);
	}
	r->in_chunk = 0;
	return (0);
}

int
ckpt_reader_skip_chunk(struct ckpt_reader *r, char **cause)
{
	u_char	scratch[4096];
	size_t	take;

	if (!r->in_chunk) {
		xasprintf(cause, "no active checkpoint chunk to skip");
		return (-1);
	}
	while (r->cur_left != 0) {
		take = r->cur_left < sizeof scratch ? (size_t)r->cur_left :
		    sizeof scratch;
		if (ckpt_get_bytes(r, scratch, take, cause) != 0)
			return (-1);
	}
	return (ckpt_reader_finish_chunk(r, cause));
}

int
ckpt_reader_verify_end(struct ckpt_reader *r, char **cause)
{
	uint64_t	count;
	uint32_t	chain, reserved;
	int		rc;

	if (ckpt_get_u64(r, &count, cause) != 0 ||
	    ckpt_get_u32(r, &chain, cause) != 0 ||
	    ckpt_get_u32(r, &reserved, cause) != 0 ||
	    ckpt_reader_finish_chunk(r, cause) != 0)
		return (-1);
	if (count != r->chunk_count || chain != r->chain_crc) {
		xasprintf(cause, "checkpoint END0 trailer mismatch");
		return (-1);
	}
	if (r->buf_off < r->buf_len) {
		xasprintf(cause, "trailing bytes after END0 trailer");
		return (-1);
	}
	rc = ckpt_reader_fill(r, cause);
	if (rc < 0)
		return (-1);
	if (rc > 0) {
		xasprintf(cause, "trailing bytes after END0 trailer");
		return (-1);
	}
	r->seen_end = 1;
	return (0);
}

uint64_t
ckpt_reader_chunk_remaining(const struct ckpt_reader *r)
{
	return (r->in_chunk ? r->cur_left : 0);
}

size_t
ckpt_reader_peek(struct ckpt_reader *r, const u_char **ptr)
{
	size_t	avail;

	if (!r->in_chunk || r->cur_left == 0) {
		*ptr = NULL;
		return (0);
	}
	avail = r->buf_len - r->buf_off;
	if ((uint64_t)avail > r->cur_left)
		avail = (size_t)r->cur_left;
	*ptr = r->buf + r->buf_off;
	return (avail);
}

void
ckpt_reader_consume(struct ckpt_reader *r, size_t n)
{
	r->buf_off += n;
	r->cur_left -= n;
}

void
ckpt_reader_close(struct ckpt_reader *r)
{
	if (r == NULL)
		return;
	free(r->buf);
	free(r);
}

int
ckpt_get_bytes(struct ckpt_reader *r, void *dst, size_t len, char **cause)
{
	if (!r->in_chunk) {
		xasprintf(cause, "checkpoint read outside chunk");
		return (-1);
	}
	if (len > r->cur_left) {
		xasprintf(cause, "chunk '%.4s' truncated", r->cur_hdr.fourcc);
		return (-1);
	}
	if (len == 0)
		return (0);
	if (len <= r->buf_len - r->buf_off) {
		if (dst != NULL)
			memcpy(dst, r->buf + r->buf_off, len);
		r->buf_off += len;
		r->cur_left -= len;
		return (0);
	}
	if (ckpt_reader_raw(r, dst, len, cause) != 0)
		return (-1);
	r->cur_left -= len;
	return (0);
}

int
ckpt_get_u8(struct ckpt_reader *r, uint8_t *v, char **cause)
{
	return (ckpt_get_bytes(r, v, 1, cause));
}

int
ckpt_get_u16(struct ckpt_reader *r, uint16_t *v, char **cause)
{
	u_char	b[2];

	if (ckpt_get_bytes(r, b, sizeof b, cause) != 0)
		return (-1);
	*v = le16_decode(b);
	return (0);
}

int
ckpt_get_u32(struct ckpt_reader *r, uint32_t *v, char **cause)
{
	u_char	b[4];

	if (ckpt_get_bytes(r, b, sizeof b, cause) != 0)
		return (-1);
	*v = le32_decode(b);
	return (0);
}

int
ckpt_get_u64(struct ckpt_reader *r, uint64_t *v, char **cause)
{
	u_char	b[8];

	if (ckpt_get_bytes(r, b, sizeof b, cause) != 0)
		return (-1);
	*v = le64_decode(b);
	return (0);
}

int
ckpt_get_i32(struct ckpt_reader *r, int32_t *v, char **cause)
{
	uint32_t	u;

	if (ckpt_get_u32(r, &u, cause) != 0)
		return (-1);
	*v = (int32_t)u;
	return (0);
}

int
ckpt_get_i64(struct ckpt_reader *r, int64_t *v, char **cause)
{
	uint64_t	u;

	if (ckpt_get_u64(r, &u, cause) != 0)
		return (-1);
	*v = (int64_t)u;
	return (0);
}

int
ckpt_get_varint(struct ckpt_reader *r, uint64_t *out, char **cause)
{
	uint64_t	v = 0;
	u_int		shift = 0;
	uint8_t		b;

	for (;;) {
		if (ckpt_get_u8(r, &b, cause) != 0)
			return (-1);
		if (shift >= 64 || (shift == 63 && (b & 0x7fU) > 1)) {
			xasprintf(cause, "varint overflow in chunk '%.4s'",
			    r->cur_hdr.fourcc);
			return (-1);
		}
		v |= (uint64_t)(b & 0x7fU) << shift;
		if ((b & 0x80U) == 0) {
			*out = v;
			return (0);
		}
		shift += 7;
	}
}

int
ckpt_get_str(struct ckpt_reader *r, char **out, size_t maxlen, char **cause)
{
	uint64_t	 len;
	char		*s;

	*out = NULL;
	if (maxlen == 0 || maxlen > CKPT_MAX_STRING)
		maxlen = CKPT_MAX_STRING;
	if (ckpt_get_varint(r, &len, cause) != 0)
		return (-1);
	if (len > maxlen) {
		xasprintf(cause, "string too long (%llu > %zu) in '%.4s'",
		    (unsigned long long)len, maxlen, r->cur_hdr.fourcc);
		return (-1);
	}
	if (len > r->cur_left) {
		xasprintf(cause, "string length %llu exceeds chunk '%.4s'",
		    (unsigned long long)len, r->cur_hdr.fourcc);
		return (-1);
	}
	if (len + 1 > CKPT_MAX_TOTAL_ALLOC - r->total_alloc) {
		xasprintf(cause, "checkpoint staging memory budget exceeded");
		return (-1);
	}
	r->total_alloc += len + 1;
	s = xmalloc((size_t)len + 1);
	if (len != 0 && ckpt_get_bytes(r, s, (size_t)len, cause) != 0) {
		free(s);
		return (-1);
	}
	s[len] = '\0';
	*out = s;
	return (0);
}

int
ckpt_get_optstr(struct ckpt_reader *r, char **out, size_t maxlen, char **cause)
{
	uint8_t	present;

	*out = NULL;
	if (ckpt_get_u8(r, &present, cause) != 0)
		return (-1);
	if (present == 0)
		return (0);
	if (present != 1) {
		xasprintf(cause, "bad optional string flag %u in '%.4s'",
		    present, r->cur_hdr.fourcc);
		return (-1);
	}
	return (ckpt_get_str(r, out, maxlen, cause));
}

int
ckpt_reader_charge_alloc(struct ckpt_reader *r, size_t bytes, char **cause)
{
	if (bytes == 0)
		return (0);
	if (bytes > CKPT_MAX_TOTAL_ALLOC - r->total_alloc) {
		xasprintf(cause, "checkpoint staging memory budget exceeded");
		return (-1);
	}
	r->total_alloc += bytes;
	return (0);
}

int
ckpt_get_blob(struct ckpt_reader *r, u_char **out, size_t *outlen,
    size_t maxlen, char **cause)
{
	uint64_t	 len;
	u_char		*buf;

	*out = NULL;
	*outlen = 0;
	if (maxlen == 0 || maxlen > CKPT_MAX_BLOB)
		maxlen = CKPT_MAX_BLOB;
	if (ckpt_get_varint(r, &len, cause) != 0)
		return (-1);
	if (len > maxlen) {
		xasprintf(cause, "blob too large (%llu > %zu) in '%.4s'",
		    (unsigned long long)len, maxlen, r->cur_hdr.fourcc);
		return (-1);
	}
	if (len > r->cur_left) {
		xasprintf(cause, "blob length %llu exceeds chunk '%.4s'",
		    (unsigned long long)len, r->cur_hdr.fourcc);
		return (-1);
	}
	if (len == 0)
		return (0);
	if (ckpt_reader_charge_alloc(r, (size_t)len, cause) != 0)
		return (-1);
	buf = xmalloc((size_t)len);
	if (ckpt_get_bytes(r, buf, (size_t)len, cause) != 0) {
		free(buf);
		return (-1);
	}
	*out = buf;
	*outlen = (size_t)len;
	return (0);
}

int
ckpt_skip_blob(struct ckpt_reader *r, size_t *outlen, size_t maxlen,
    char **cause)
{
	uint64_t	len, left;
	size_t		take;

	if (outlen != NULL)
		*outlen = 0;
	if (maxlen == 0 || maxlen > CKPT_MAX_BLOB)
		maxlen = CKPT_MAX_BLOB;
	if (ckpt_get_varint(r, &len, cause) != 0)
		return (-1);
	if (len > maxlen) {
		xasprintf(cause, "blob too large (%llu > %zu) in '%.4s'",
		    (unsigned long long)len, maxlen, r->cur_hdr.fourcc);
		return (-1);
	}
	if (len > r->cur_left) {
		xasprintf(cause, "blob length %llu exceeds chunk '%.4s'",
		    (unsigned long long)len, r->cur_hdr.fourcc);
		return (-1);
	}
	/*
	 * Enforce the exact same logical staging allocation budget in probe
	 * mode as in real restore so probe never accepts a checkpoint that
	 * restore would reject for exceeding CKPT_MAX_TOTAL_ALLOC.
	 */
	if (ckpt_reader_charge_alloc(r, (size_t)len, cause) != 0)
		return (-1);
	left = len;
	while (left != 0) {
		take = left > CKPT_IO_BUFSIZE ? CKPT_IO_BUFSIZE : (size_t)left;
		if (ckpt_get_bytes(r, NULL, take, cause) != 0)
			return (-1);
		left -= take;
	}
	if (outlen != NULL)
		*outlen = (size_t)len;
	return (0);
}

/* Section registry. */
static const struct restart_section_ops *
restart_find_section(const char fourcc[4])
{
	size_t	i;

	for (i = 0; i < restart_section_count; i++) {
		if (memcmp(restart_sections[i]->fourcc, fourcc, 4) == 0)
			return (restart_sections[i]);
	}
	return (NULL);
}

void
restart_register_section(const struct restart_section_ops *ops)
{
	size_t	i;

	if (restart_find_section(ops->fourcc) != NULL)
		return;
	if (restart_section_count >= CKPT_MAX_SECTIONS)
		fatalx("too many restart checkpoint sections");
	/* Insert sorted by encode_order for deterministic wire order. */
	i = restart_section_count;
	while (i > 0 && restart_sections[i - 1]->encode_order >
	    ops->encode_order) {
		restart_sections[i] = restart_sections[i - 1];
		i--;
	}
	restart_sections[i] = ops;
	restart_section_count++;
}

int
restart_format_encode_all(int fd, uint32_t generation,
    const struct restart_encode_ctx *ctx, char **cause)
{
	struct ckpt_writer			*w;
	const struct restart_section_ops	*sec;
	size_t					 i;

	restart_sections_init();

	w = ckpt_writer_open(fd, generation, cause);
	if (w == NULL)
		return (-1);

	for (i = 0; i < restart_section_count; i++) {
		sec = restart_sections[i];
		if (sec->encode == NULL)
			continue;
		if (ckpt_writer_begin_chunk(w, sec->fourcc, sec->flags,
		    sec->schema_version, cause) != 0) {
			ckpt_writer_close(w);
			return (-1);
		}
		if (sec->encode(w, ctx, cause) != 0) {
			ckpt_writer_close(w);
			return (-1);
		}
		if (ckpt_writer_end_chunk(w, cause) != 0) {
			ckpt_writer_close(w);
			return (-1);
		}
	}

	if (ckpt_writer_finish(w, cause) != 0) {
		ckpt_writer_close(w);
		return (-1);
	}
	ckpt_writer_close(w);
	return (0);
}

int
restart_format_decode_all(int fd, struct restart_staging *st, int validate_only,
    uint32_t *out_generation, char **cause)
{
	struct ckpt_reader			*r;
	struct ckpt_file_header			 fhdr;
	struct ckpt_chunk_header		 chdr;
	const struct restart_section_ops	*sec;
	int					 rc;

	restart_sections_init();

	r = ckpt_reader_open(fd, &fhdr, cause);
	if (r == NULL)
		return (-1);
	if (out_generation != NULL)
		*out_generation = fhdr.generation;

	while ((rc = ckpt_reader_next_chunk(r, &chdr, cause)) > 0) {
		if (memcmp(chdr.fourcc, "END0", 4) == 0) {
			if (ckpt_reader_verify_end(r, cause) != 0) {
				ckpt_reader_close(r);
				return (-1);
			}
			ckpt_reader_close(r);
			return (0);
		}

		sec = restart_find_section(chdr.fourcc);
		if (sec == NULL) {
			if (chdr.flags & CKPT_CHUNK_CRITICAL) {
				xasprintf(cause,
				    "unknown critical checkpoint chunk '%.4s'",
				    chdr.fourcc);
				ckpt_reader_close(r);
				return (-1);
			}
			if (ckpt_reader_skip_chunk(r, cause) != 0) {
				ckpt_reader_close(r);
				return (-1);
			}
			continue;
		}
		if (chdr.version < sec->min_version ||
		    chdr.version > sec->schema_version) {
			if ((chdr.flags & CKPT_CHUNK_CRITICAL) ||
			    (sec->flags & CKPT_CHUNK_CRITICAL)) {
				xasprintf(cause,
				    "unsupported version %u for chunk '%.4s' "
				    "(supported %u..%u)", chdr.version,
				    chdr.fourcc, sec->min_version,
				    sec->schema_version);
				ckpt_reader_close(r);
				return (-1);
			}
			if (ckpt_reader_skip_chunk(r, cause) != 0) {
				ckpt_reader_close(r);
				return (-1);
			}
			continue;
		}
		if (sec->decode(r, chdr.version, st, validate_only,
		    cause) != 0 ||
		    ckpt_reader_finish_chunk(r, cause) != 0) {
			ckpt_reader_close(r);
			return (-1);
		}
	}

	if (rc == 0)
		xasprintf(cause, "checkpoint ended without END0 trailer");
	ckpt_reader_close(r);
	return (-1);
}
