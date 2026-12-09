/* $OpenBSD$ */

/*
 * Versioned streaming chunked binary TLV format and section codec registry
 * for tmux live upgrade checkpoints.
 *
 * File layout (all integers little-endian):
 *   File Header (32 bytes):
 *     magic[8]        = "TMUXCKPT"
 *     format_major    : u16 (1)
 *     format_minor    : u16 (0)
 *     min_reader      : u16 (1)
 *     header_flags    : u16 (0)
 *     created_sec     : u64
 *     generation      : u32
 *     header_crc32    : u32 (CRC32 of preceding 28 bytes)
 *
 *   Chunk 0..N (24-byte header + payload_len bytes):
 *     fourcc[4]       : 4 ASCII bytes (e.g. "FDMN", "GLOB", "TERM", "GRID")
 *     flags           : u16 (CKPT_CHUNK_CRITICAL or CKPT_CHUNK_ANCILLARY)
 *     version         : u16 (section-local schema version)
 *     payload_len     : u64
 *     payload_crc32   : u32 (CRC32 of payload[0..payload_len-1])
 *     reserved        : u32 (0)
 *     payload[...]
 *
 *   End Chunk ("END0", CRITICAL, version=1, payload_len=16):
 *     chunk_count     : u64 (number of preceding chunks)
 *     chain_crc32     : u32 (running CRC32 over all preceding chunk headers)
 *     reserved        : u32 (0)
 */

#ifndef TMUX_RESTART_FORMAT_H
#define TMUX_RESTART_FORMAT_H

#include <sys/types.h>
#include <stddef.h>
#include <stdint.h>

#define CKPT_MAGIC		"TMUXCKPT"
#define CKPT_MAGIC_LEN		8
#define CKPT_HEADER_SIZE	32
#define CKPT_CHUNK_HDR_SIZE	24
#define CKPT_FORMAT_MAJOR	1
#define CKPT_FORMAT_MINOR	0
#define CKPT_MIN_READER		1

#define CKPT_CHUNK_CRITICAL	0x0001
#define CKPT_CHUNK_ANCILLARY	0x0002

#define CKPT_MAX_STRING		(16U * 1024U * 1024U)
#define CKPT_MAX_BLOB		(256U * 1024U * 1024U)
#define CKPT_MAX_TOTAL_ALLOC	(1024ULL * 1024ULL * 1024ULL)

struct ckpt_writer;
struct ckpt_reader;
struct restart_encode_ctx;
struct restart_staging;

struct ckpt_file_header {
	uint16_t	 format_major;
	uint16_t	 format_minor;
	uint16_t	 min_reader;
	uint16_t	 header_flags;
	uint64_t	 created_sec;
	uint32_t	 generation;
};

struct ckpt_chunk_header {
	char		 fourcc[4];
	uint16_t	 flags;
	uint16_t	 version;
	uint64_t	 payload_len;
	uint32_t	 payload_crc32;
	uint32_t	 reserved;
};

/*
 * Firewall 2: Every subsystem registers one or more sections implementing this
 * interface. Core framing never reaches inside subsystem data structures.
 */
struct restart_section_ops {
	char		 fourcc[5];
	uint16_t	 schema_version;
	uint16_t	 min_version;
	uint16_t	 flags;
	int		 encode_order;

	int (*encode)(struct ckpt_writer *, const struct restart_encode_ctx *,
	    char **);
	int (*decode)(struct ckpt_reader *, uint16_t, struct restart_staging *,
	    int, char **);
};

/* CRC32 helper (zlib-backed when available, table fallback otherwise). */
uint32_t	 ckpt_crc32_update(uint32_t, const void *, size_t);

/* Streaming writer API. */
struct ckpt_writer *ckpt_writer_open(int, uint32_t, char **);
int		 ckpt_writer_begin_chunk(struct ckpt_writer *,
		     const char[4], uint16_t, uint16_t, char **);
int		 ckpt_writer_end_chunk(struct ckpt_writer *, char **);
int		 ckpt_writer_finish(struct ckpt_writer *, char **);
void		 ckpt_writer_close(struct ckpt_writer *);

int		 ckpt_put_bytes(struct ckpt_writer *, const void *, size_t,
		     char **);
int		 ckpt_put_u8(struct ckpt_writer *, uint8_t, char **);
int		 ckpt_put_u16(struct ckpt_writer *, uint16_t, char **);
int		 ckpt_put_u32(struct ckpt_writer *, uint32_t, char **);
int		 ckpt_put_u64(struct ckpt_writer *, uint64_t, char **);
int		 ckpt_put_i32(struct ckpt_writer *, int32_t, char **);
int		 ckpt_put_i64(struct ckpt_writer *, int64_t, char **);
int		 ckpt_put_varint(struct ckpt_writer *, uint64_t, char **);
int		 ckpt_put_str(struct ckpt_writer *, const char *, char **);
int		 ckpt_put_optstr(struct ckpt_writer *, const char *, char **);
int		 ckpt_put_blob(struct ckpt_writer *, const void *, size_t,
		     char **);

/* Streaming reader API. */
struct ckpt_reader *ckpt_reader_open(int, struct ckpt_file_header *, char **);
int		 ckpt_reader_next_chunk(struct ckpt_reader *,
		     struct ckpt_chunk_header *, char **);
int		 ckpt_reader_finish_chunk(struct ckpt_reader *, char **);
int		 ckpt_reader_skip_chunk(struct ckpt_reader *, char **);
int		 ckpt_reader_verify_end(struct ckpt_reader *, char **);
uint64_t	 ckpt_reader_chunk_remaining(const struct ckpt_reader *);
size_t		 ckpt_reader_peek(struct ckpt_reader *, const u_char **);
void		 ckpt_reader_consume(struct ckpt_reader *, size_t);
void		 ckpt_reader_close(struct ckpt_reader *);

int		 ckpt_get_bytes(struct ckpt_reader *, void *, size_t, char **);
int		 ckpt_get_u8(struct ckpt_reader *, uint8_t *, char **);
int		 ckpt_get_u16(struct ckpt_reader *, uint16_t *, char **);
int		 ckpt_get_u32(struct ckpt_reader *, uint32_t *, char **);
int		 ckpt_get_u64(struct ckpt_reader *, uint64_t *, char **);
int		 ckpt_get_i32(struct ckpt_reader *, int32_t *, char **);
int		 ckpt_get_i64(struct ckpt_reader *, int64_t *, char **);
int		 ckpt_get_varint(struct ckpt_reader *, uint64_t *, char **);
int		 ckpt_get_str(struct ckpt_reader *, char **, size_t, char **);
int		 ckpt_get_optstr(struct ckpt_reader *, char **, size_t,
		     char **);
int		 ckpt_get_blob(struct ckpt_reader *, u_char **, size_t *,
		     size_t, char **);
int		 ckpt_skip_blob(struct ckpt_reader *, size_t *, size_t,
		     char **);
int		 ckpt_reader_charge_alloc(struct ckpt_reader *, size_t,
		     char **);

/* Section registry API. */
void		 restart_sections_init(void);
void		 restart_register_section(const struct restart_section_ops *);
int		 restart_format_encode_all(int, uint32_t,
		     const struct restart_encode_ctx *, char **);
int		 restart_format_decode_all(int, struct restart_staging *, int,
		     uint32_t *, char **);

#endif /* TMUX_RESTART_FORMAT_H */
