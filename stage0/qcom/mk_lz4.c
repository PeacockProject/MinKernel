/*
 * LZ4 legacy-frame decompressor for stage0.
 *
 * The boot path has no libc and stage0 runs with the MMU and D-cache off, so
 * every load/store must be naturally aligned and the hot copy loops should
 * move 8 bytes at a time instead of one. The input and output are both plain
 * DRAM; literals are copied with aligned destination stores fed by a
 * two-word unaligned read, and matches with an offset >= 8 use the same
 * path. Only the rare short-offset matches fall back to byte copies because
 * their source overlaps the bytes being produced.
 *
 * This file deliberately has no UART or platform dependency; mk_boot does the
 * logging.
 */

#include <stddef.h>
#include <stdint.h>

#include "mk_lz4.h"

#define MK_LZ4_MIN_MATCH 4U
#define MK_LZ4_MAX_OFFSET 65535U

static uint32_t mk_lz4_rd32(const uint8_t *p)
{
	return (uint32_t) p[0] |
	       ((uint32_t) p[1] << 8) |
	       ((uint32_t) p[2] << 16) |
	       ((uint32_t) p[3] << 24);
}

/* The destination is aligned before every wide store. The compiler may then
 * emit a single ldr/str instead of eight byte accesses. */
static uint64_t mk_lz4_load64(const uint8_t *p)
{
	return *(const uint64_t *) (const void *) p;
}

static void mk_lz4_store64(uint8_t *p, uint64_t v)
{
	*(uint64_t *) (void *) p = v;
}

/* Read 8 bytes from an arbitrary address using two naturally aligned loads.
 * With MMU/caches off an unaligned ldr is not safe, but the extra bytes the
 * second load fetches are shifted out; only bytes p..p+7 contribute to the
 * result. */
static uint64_t mk_lz4_ld64(const uint8_t *p)
{
	uintptr_t addr = (uintptr_t) p & ~(uintptr_t) 7U;
	uint32_t shift = (uint32_t) ((uintptr_t) p & 7U) * 8U;
	uint64_t lo = mk_lz4_load64((const uint8_t *) addr);
	uint64_t hi;

	if (shift == 0U) {
		return lo;
	}
	hi = mk_lz4_load64((const uint8_t *) (addr + 8U));
	return (lo >> shift) | (hi << (64U - shift));
}

/* Copy literals from the compressed stream. The raw input comes from the
 * kernel staging buffer, so reading a few bytes past the literal run is safe
 * as long as the caller still has them; the bound check keeps that true for
 * the final run. */
static void mk_lz4_copy_literals(uint8_t *dst, const uint8_t *src,
				 uint32_t len, const uint8_t *in_end)
{
	uint32_t i = 0U;

	while (i < len && (((uintptr_t) (dst + i)) & 7U) != 0U) {
		dst[i] = src[i];
		i++;
	}
	while (i + 8U <= len) {
		if ((uint32_t) (in_end - (src + i)) < 16U) {
			break;
		}
		mk_lz4_store64(dst + i, mk_lz4_ld64(src + i));
		i += 8U;
	}
	while (i < len) {
		dst[i] = src[i];
		i++;
	}
}

/* Copy a match. dst - offset is always inside the output buffer. Offsets of
 * eight or more cannot overlap the 8-byte source read, so they take the wide
 * path. Shorter offsets are periodic and are expanded byte by byte; they are
 * under 15% of match bytes in the daisy kernel. */
static void mk_lz4_copy_match(uint8_t *dst, uint32_t offset, uint32_t len)
{
	const uint8_t *src = dst - offset;
	uint32_t i = 0U;

	while (i < len && (((uintptr_t) (dst + i)) & 7U) != 0U) {
		dst[i] = src[i];
		i++;
	}
	if (offset >= 8U) {
		while (i + 8U <= len) {
			mk_lz4_store64(dst + i, mk_lz4_ld64(src + i));
			i += 8U;
		}
	}
	while (i < len) {
		dst[i] = src[i];
		i++;
	}
}

/* Decode one raw LZ4 block. Returns the number of bytes produced, or -1. */
static int32_t mk_lz4_block(const uint8_t *ip, const uint8_t *iend,
			    uint8_t *op, const uint8_t *oend)
{
	uint8_t *ostart = op;

	while (ip < iend) {
		uint32_t token = *ip++;
		uint32_t lit = token >> 4;
		uint32_t off;
		uint32_t mlen;
		uint8_t s;

		if (lit == 15U) {
			do {
				if (ip >= iend) {
					return -1;
				}
				s = *ip++;
				lit += s;
			} while (s == 255U);
		}
		if ((uint32_t) (iend - ip) < lit ||
		    (uint32_t) (oend - op) < lit) {
			return -1;
		}
		mk_lz4_copy_literals(op, ip, lit, iend);
		ip += lit;
		op += lit;

		/* A block may end immediately after its last literal run. */
		if (ip == iend) {
			break;
		}
		if ((uint32_t) (iend - ip) < 2U) {
			return -1;
		}
		off = (uint32_t) ip[0] | ((uint32_t) ip[1] << 8);
		ip += 2;
		if (off == 0U || off > MK_LZ4_MAX_OFFSET ||
		    (uint32_t) (op - ostart) < off) {
			return -1;
		}

		mlen = token & 15U;
		if (mlen == 15U) {
			do {
				if (ip >= iend) {
					return -1;
				}
				s = *ip++;
				mlen += s;
			} while (s == 255U);
		}
		mlen += MK_LZ4_MIN_MATCH;
		if ((uint32_t) (oend - op) < mlen) {
			return -1;
		}
		mk_lz4_copy_match(op, off, mlen);
		op += mlen;
	}

	return (int32_t) (op - ostart);
}

int mk_lz4_is_legacy(const uint8_t *buf, uint32_t len)
{
	if (buf == NULL || len < 4U) {
		return 0;
	}
	return (mk_lz4_rd32(buf) == MK_LZ4_LEGACY_MAGIC) ? 1 : 0;
}

int mk_lz4_decompress_legacy(const uint8_t *in_buf, uint32_t in_len,
			     uint8_t *out_buf, uint32_t out_buf_len,
			     uint32_t *consumed_len, uint32_t *out_len)
{
	const uint8_t *ip;
	const uint8_t *iend;
	uint8_t *op;
	uint8_t *oend;

	if (consumed_len != NULL) {
		*consumed_len = 0U;
	}
	if (out_len != NULL) {
		*out_len = 0U;
	}
	if (in_buf == NULL || out_buf == NULL || in_len < 4U ||
	    out_buf_len == 0U ||
	    mk_lz4_rd32(in_buf) != MK_LZ4_LEGACY_MAGIC) {
		return -1;
	}

	ip = in_buf + 4U;
	iend = in_buf + in_len;
	op = out_buf;
	oend = out_buf + out_buf_len;

	while ((uint32_t) (iend - ip) >= 4U) {
		uint32_t block_size = mk_lz4_rd32(ip);
		int32_t produced;

		ip += 4U;
		if (block_size == 0U) {
			break;
		}
		if ((uint32_t) (iend - ip) < block_size) {
			return -1;
		}
		produced = mk_lz4_block(ip, ip + block_size, op, oend);
		if (produced < 0) {
			return -1;
		}
		ip += block_size;
		op += (uint32_t) produced;
	}

	if (consumed_len != NULL) {
		*consumed_len = (uint32_t) (ip - in_buf);
	}
	if (out_len != NULL) {
		*out_len = (uint32_t) (op - out_buf);
	}
	return 0;
}
