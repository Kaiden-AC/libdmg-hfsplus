/*
 *  dmgfile.h
 *  libdmg-hfsplus
 *
 */

#include <dmg/dmg.h>

io_func* openDmgFile(AbstractFile* dmg);
io_func* openDmgFilePartition(AbstractFile* dmg, int partition);
io_func* openFlatFilePartition(AbstractFile* file, int partition);

typedef struct DMG {
	AbstractFile* dmg;
	ResourceKey* resources;
	uint32_t numBLKX;
	BLKXTable** blkx;
	/* Decompressed-run cache. runData/runStart/runEnd always mirror the
	 * current slot, whose data the cache owns; callers must not free it. */
#define DMG_RUN_CACHE 8
	struct {
		void* data;
		uint64_t start;
		uint64_t end;
	} runs[DMG_RUN_CACHE];
	int runCurrent;
	int runNext;
	void* runData;
	uint64_t runStart;
	uint64_t runEnd;
	uint64_t offset;
} DMG;
