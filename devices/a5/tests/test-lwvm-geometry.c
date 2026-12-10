// SPDX-License-Identifier: GPL-2.0-only
/* Offline LwVM geometry regression. No device access or NAND writes. */
#include "sftl.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static u8 primary[SFTL_LBA_SIZE];
static u8 backup[SFTL_LBA_SIZE];
static u32 last_read;

int sftl_read_lba(struct sftl *fs, u32 lba, u8 *out, u8 *meta16)
{
	(void)fs;
	(void)meta16;
	last_read = lba;
	if (lba == 0)
		memcpy(out, primary, sizeof(primary));
	else if (lba == 4095 || lba == 8191 || lba == 16383)
		memcpy(out, backup, sizeof(backup));
	else
		return -EINVAL;
	return 0;
}

static void synthetic_16gb(void)
{
	struct sftl_lwvm lv;
	struct sftl fs = {0};
	u32 lba;

	memset(primary, 0, sizeof(primary));
	sftl_put32(primary, 0xcf88906a);
	sftl_put32(primary + 0x20, (u32)16000000000ull);
	sftl_put32(primary + 0x24, (u32)(16000000000ull >> 32));
	sftl_put32(primary + 0x28, 1);
	sftl_put32(primary + 0x200 + 40, 16u * 1024 * 1024);
	for (u32 i = 0; i < SFTL_LWVM_CHUNKS; i++)
		sftl_put16(primary + 0x800 + 2 * i, 0xf3ff);
	sftl_put16(primary + 0x800, 0xf000);
	sftl_put16(primary + 0x802, 0);
	sftl_put32(primary + 0x2c, sftl_crc32(primary, sizeof(primary)));
	memcpy(backup, primary, sizeof(backup));
	assert(sftl_lwvm_parse(primary, backup, &lv) == 0);
	assert(lv.part[0].chunk_lbas == 4096);
	assert(sftl_part_lba(&lv.part[0], 4095, &lba) == 0 && lba == 8191);
	fs.total_lbas = 3906266;
	assert(sftl_lwvm_load(&fs, &lv) == 0 && last_read == 4095);
}

static void synthetic_32gb(void)
{
	struct sftl_lwvm lv;
	struct sftl fs = {0};
	u32 lba;

	memset(primary, 0, sizeof(primary));
	sftl_put32(primary, 0xcf88906a);
	sftl_put32(primary + 0x20, (u32)32000000000ull);
	sftl_put32(primary + 0x24, (u32)(32000000000ull >> 32));
	sftl_put32(primary + 0x28, 2);
	sftl_put32(primary + 0x200 + 32, 0x6000);
	sftl_put32(primary + 0x200 + 40, 0x6000 + 32u * 1024 * 1024);
	sftl_put32(primary + 0x280 + 32, 0x6000 + 32u * 1024 * 1024);
	sftl_put32(primary + 0x280 + 40, 0x6000 + 96u * 1024 * 1024);
	for (u32 i = 0; i < SFTL_LWVM_CHUNKS; i++)
		sftl_put16(primary + 0x800 + 2 * i, 0xf3ff);
	sftl_put16(primary + 0x800, 0xf000);
	sftl_put16(primary + 0x802, 0);
	sftl_put16(primary + 0x804, 0x1000);
	sftl_put16(primary + 0x806, 0x1001);
	sftl_put32(primary + 0x2c, sftl_crc32(primary, sizeof(primary)));
	memcpy(backup, primary, sizeof(backup));
	assert(sftl_lwvm_parse(primary, backup, &lv) == 0);
	assert(lv.part[1].chunk_lbas == 8192);
	assert(sftl_part_lba(&lv.part[1], 8192, &lba) == 0 && lba == 3 * 8192);
	fs.total_lbas = 3906266;
	last_read = 0;
	assert(sftl_lwvm_load(&fs, &lv) == -ENODEV && last_read == 0);
	fs.total_lbas = 7812516;
	assert(sftl_lwvm_load(&fs, &lv) == 0 && last_read == 8191);
}

static void real_32gb(const char *path)
{
	struct sftl_lwvm lv;
	struct sftl fs = {0};
	u32 lba;
	FILE *f = fopen(path, "rb");

	assert(f);
	assert(fread(primary, 1, sizeof(primary), f) == sizeof(primary));
	assert(fgetc(f) == EOF);
	assert(fclose(f) == 0);
	memcpy(backup, primary, sizeof(backup));
	assert(sftl_lwvm_parse(primary, backup, &lv) == 0);
	assert(lv.media_size == 32000000000ull && lv.nparts == 2);
	assert(lv.part[1].chunk_lbas == 8192);
	assert(sftl_part_lba(&lv.part[1], 8192, &lba) == 0);
	assert(lba == (u32)lv.part[1].chunk[1] * 8192);
	fs.total_lbas = 3906266; /* Current 16 GB FTL profile must refuse. */
	last_read = 0;
	assert(sftl_lwvm_load(&fs, &lv) == -ENODEV && last_read == 0);
	fs.total_lbas = 7812516; /* The eight-bank 32 GB FTL profile. */
	assert(sftl_lwvm_load(&fs, &lv) == 0 && last_read == 8191);
}

static void synthetic_64gb(void)
{
	struct sftl_lwvm lv;
	struct sftl fs = {0};
	u32 lba;

	memset(primary, 0, sizeof(primary));
	sftl_put32(primary, 0xcf88906a);
	sftl_put32(primary + 0x20, (u32)64000000000ull);
	sftl_put32(primary + 0x24, (u32)(64000000000ull >> 32));
	sftl_put32(primary + 0x28, 1);
	sftl_put32(primary + 0x200 + 40, 64u * 1024 * 1024);
	for (u32 i = 0; i < SFTL_LWVM_CHUNKS; i++)
		sftl_put16(primary + 0x800 + 2 * i, 0xf3ff);
	sftl_put16(primary + 0x800, 0xf000);
	sftl_put16(primary + 0x802, 0);
	sftl_put32(primary + 0x2c, sftl_crc32(primary, sizeof(primary)));
	memcpy(backup, primary, sizeof(backup));
	assert(sftl_lwvm_parse(primary, backup, &lv) == 0);
	assert(lv.chunk_lbas == 16384 && lv.part[0].chunk_lbas == 16384);
	assert(sftl_part_lba(&lv.part[0], 16383, &lba) == 0 && lba == 32767);
	fs.total_lbas = 7812516;
	last_read = 0;
	assert(sftl_lwvm_load(&fs, &lv) == -ENODEV && last_read == 0);
	fs.total_lbas = 15625016;
	assert(sftl_lwvm_load(&fs, &lv) == 0 && last_read == 16383);
}

int main(int argc, char **argv)
{
	assert(argc == 1 || argc == 2);
	synthetic_16gb();
	synthetic_32gb();
	synthetic_64gb();
	if (argc == 2)
		real_32gb(argv[1]);
	puts("LwVM 16/32/64 GB geometry and guarded load: PASS");
	return 0;
}
