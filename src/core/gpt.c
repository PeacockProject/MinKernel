#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mk/hal.h"
#include "gpt.h"

#define GPT_HEADER_LBA 1U
#define GPT_SIGNATURE "EFI PART"
#define GPT_ENTRY_MIN_SIZE 128U
#define GPT_ENTRY_NAME_U16_COUNT 36U
#define GPT_MAX_ENTRIES 4096U

static uint32_t le32_read(const uint8_t *buf)
{
	return (uint32_t) buf[0] |
	       ((uint32_t) buf[1] << 8) |
	       ((uint32_t) buf[2] << 16) |
	       ((uint32_t) buf[3] << 24);
}

static uint64_t le64_read(const uint8_t *buf)
{
	return (uint64_t) le32_read(buf) | ((uint64_t) le32_read(buf + 4) << 32);
}

static bool guid_is_zero(const uint8_t *buf, size_t len)
{
	size_t i;
	for (i = 0; i < len; i++) {
		if (buf[i] != 0U) {
			return false;
		}
	}
	return true;
}

static void utf16le_name_to_ascii(const uint8_t *in_u16, char *out, size_t out_len)
{
	size_t i;
	size_t j = 0U;

	if (out_len == 0U) {
		return;
	}

	for (i = 0; i < GPT_ENTRY_NAME_U16_COUNT && j + 1U < out_len; i++) {
		uint16_t cp = (uint16_t) in_u16[i * 2U] | ((uint16_t) in_u16[i * 2U + 1U] << 8);
		if (cp == 0U) {
			break;
		}
		/* Keep names ASCII-only for early bring-up logs. */
		out[j++] = (cp >= 0x20U && cp < 0x7FU) ? (char) cp : '?';
	}
	out[j] = '\0';
}

typedef struct {
	uint64_t entries_lba;
	uint32_t num_entries;
	uint32_t entry_size;
} gpt_layout_t;

static mk_status_t gpt_read_layout(gpt_layout_t *out)
{
	uint8_t sector[512];
	uint32_t header_size;

	if (out == NULL) {
		return MK_ERR;
	}

	if (mk_hal_block_size() != sizeof(sector)) {
		fprintf(stderr, "mk_gpt: unsupported block size %u (expected 512)\n", mk_hal_block_size());
		return MK_ERR;
	}

	if (mk_hal_read_blocks(GPT_HEADER_LBA, 1U, sector, sizeof(sector)) != MK_OK) {
		fprintf(stderr, "mk_gpt: failed reading GPT header\n");
		return MK_ERR;
	}

	if (memcmp(sector, GPT_SIGNATURE, 8) != 0) {
		fprintf(stderr, "mk_gpt: bad GPT signature\n");
		return MK_ERR_PARSE;
	}

	header_size = le32_read(sector + 12);
	if (header_size < 92U || header_size > 512U) {
		fprintf(stderr, "mk_gpt: invalid header size %u\n", header_size);
		return MK_ERR_PARSE;
	}

	out->entries_lba = le64_read(sector + 72);
	out->num_entries = le32_read(sector + 80);
	out->entry_size = le32_read(sector + 84);

	if (out->entry_size < GPT_ENTRY_MIN_SIZE) {
		fprintf(stderr, "mk_gpt: invalid entry size %u\n", out->entry_size);
		return MK_ERR_PARSE;
	}
	if (out->num_entries == 0U || out->num_entries > GPT_MAX_ENTRIES) {
		fprintf(stderr, "mk_gpt: suspicious entry count %u\n", out->num_entries);
		return MK_ERR_PARSE;
	}

	return MK_OK;
}

static mk_status_t gpt_read_entry(const gpt_layout_t *layout, uint32_t index, uint8_t *entry_buf)
{
	uint64_t byte_offset;
	uint64_t lba;
	uint32_t in_sector;
	uint8_t sector[512];

	if (layout == NULL || entry_buf == NULL || index >= layout->num_entries) {
		return MK_ERR;
	}

	byte_offset = (uint64_t) index * (uint64_t) layout->entry_size;
	lba = layout->entries_lba + (byte_offset / 512U);
	in_sector = (uint32_t) (byte_offset % 512U);

	if (in_sector + layout->entry_size > 512U) {
		/* Keep parser simple for now: require entry to fit in one sector. */
		return MK_ERR_PARSE;
	}

	if (mk_hal_read_blocks(lba, 1U, sector, sizeof(sector)) != MK_OK) {
		return MK_ERR;
	}

	memcpy(entry_buf, sector + in_sector, layout->entry_size);
	return MK_OK;
}

mk_status_t mk_gpt_find_partition(const char *label, mk_partition_t *out_partition)
{
	gpt_layout_t layout;
	uint8_t *entry;
	uint32_t i;

	if (label == NULL || out_partition == NULL) {
		return MK_ERR;
	}

	if (gpt_read_layout(&layout) != MK_OK) {
		return MK_ERR_PARSE;
	}

	entry = (uint8_t *) malloc(layout.entry_size);
	if (entry == NULL) {
		return MK_ERR;
	}

	for (i = 0; i < layout.num_entries; i++) {
		char name[80];
		uint64_t first_lba;
		uint64_t last_lba;
		mk_status_t rc = gpt_read_entry(&layout, i, entry);
		if (rc != MK_OK) {
			free(entry);
			return rc;
		}
		/* Empty entry if partition type GUID is zero. */
		if (guid_is_zero(entry, 16U)) {
			continue;
		}

		utf16le_name_to_ascii(entry + 56U, name, sizeof(name));
		if (strcmp(name, label) != 0) {
			continue;
		}

		first_lba = le64_read(entry + 32U);
		last_lba = le64_read(entry + 40U);
		out_partition->label = label;
		out_partition->lba_start = first_lba;
		out_partition->lba_count = (last_lba >= first_lba) ? (last_lba - first_lba + 1U) : 0U;
		free(entry);
		return MK_OK;
	}

	free(entry);
	fprintf(stderr, "mk_gpt: partition not found: %s\n", label);
	return MK_ERR_NOT_FOUND;
}

mk_status_t mk_gpt_list_partitions(void)
{
	gpt_layout_t layout;
	uint8_t *entry;
	uint32_t i;

	if (gpt_read_layout(&layout) != MK_OK) {
		return MK_ERR_PARSE;
	}

	entry = (uint8_t *) malloc(layout.entry_size);
	if (entry == NULL) {
		return MK_ERR;
	}

	printf("mk_gpt: entries=%u entry_size=%u entries_lba=%llu\n",
	       layout.num_entries,
	       layout.entry_size,
	       (unsigned long long) layout.entries_lba);

	for (i = 0; i < layout.num_entries; i++) {
		char name[80];
		uint64_t first_lba;
		uint64_t last_lba;
		if (gpt_read_entry(&layout, i, entry) != MK_OK) {
			break;
		}
		if (guid_is_zero(entry, 16U)) {
			continue;
		}
		first_lba = le64_read(entry + 32U);
		last_lba = le64_read(entry + 40U);
		utf16le_name_to_ascii(entry + 56U, name, sizeof(name));
		printf("  - %s (lba=%llu..%llu)\n",
		       name[0] != '\0' ? name : "<unnamed>",
		       (unsigned long long) first_lba,
		       (unsigned long long) last_lba);
	}

	free(entry);
	return MK_OK;
}
