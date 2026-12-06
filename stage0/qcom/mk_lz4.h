#ifndef MK_LZ4_H
#define MK_LZ4_H

#include <stdint.h>

/* LZ4 "legacy" frame: 4-byte magic, then repeated [u32 block_size][block].
 * The kernel's `Image.lz4` target and `lz4 -l` both write this format. It has
 * no checksum and no content size, so decoding ends at input exhaustion or a
 * zero-size block. */
#define MK_LZ4_LEGACY_MAGIC 0x184C2102U

int mk_lz4_is_legacy(const uint8_t *buf, uint32_t len);

/*
 * Decompress a legacy LZ4 stream.
 * Returns 0 on success, -1 on malformed input or output overflow.
 * consumed_len receives the number of input bytes used, out_len the number of
 * bytes written. Both are optional.
 */
int mk_lz4_decompress_legacy(const uint8_t *in_buf, uint32_t in_len,
			     uint8_t *out_buf, uint32_t out_buf_len,
			     uint32_t *consumed_len, uint32_t *out_len);

#endif /* MK_LZ4_H */
