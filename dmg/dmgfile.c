/*
 *  dmgfile.c
 *  libdmg-hfsplus
 */

#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include <dmg/dmg.h>
#include <dmg/adc.h>
#include <dmg/dmgfile.h>

static void cacheRun(DMG* dmg, BLKXTable* blkx, int run) {
	size_t bufferSize;
	size_t inBufferSize;
	z_stream strm;
	void* inBuffer;
	int ret;
	size_t have;
	int slot;
	void* runData;

	bufferSize = SECTOR_SIZE * blkx->runs[run].sectorCount;
	/* Compressed runs can be larger than their decompressed output, so the
	 * input buffer must always hold the full compressed length. */
	inBufferSize = (blkx->runs[run].compLength > bufferSize) ? blkx->runs[run].compLength : bufferSize;

	/* Round-robin eviction; a hot run survives until the hand comes back. */
	slot = dmg->runNext;
	dmg->runNext = (slot + 1) % DMG_RUN_CACHE;

	runData = (void*) malloc(bufferSize);
	inBuffer = (void*) malloc(inBufferSize);
	ASSERT(runData != NULL, "malloc");
	ASSERT(inBuffer != NULL, "malloc");
	free(dmg->runs[slot].data);
	dmg->runs[slot].data = runData;
	memset(runData, 0, bufferSize);

	ASSERT(dmg->dmg->seek(dmg->dmg, blkx->dataStart + blkx->runs[run].compOffset) == 0, "fseeko");

	switch(blkx->runs[run].type) {
		case BLOCK_ADC:
		{
			/* One run is one ADC stream: consume it in a single pass and
			 * refuse truncated or corrupt data instead of looping on it. */
			size_t consumed;
			ASSERT(dmg->dmg->read(dmg->dmg, inBuffer, blkx->runs[run].compLength) == blkx->runs[run].compLength, "fread");
			consumed = adc_decompress(blkx->runs[run].compLength, inBuffer, bufferSize, runData, &have);
			ASSERT(consumed == blkx->runs[run].compLength, "adc_decompress");
			break;
		}

		case BLOCK_ZLIB:
			strm.zalloc = Z_NULL;
			strm.zfree = Z_NULL;
			strm.opaque = Z_NULL;
			strm.avail_in = 0;
			strm.next_in = Z_NULL;

			ASSERT(inflateInit(&strm) == Z_OK, "inflateInit");

			ASSERT((strm.avail_in = dmg->dmg->read(dmg->dmg, inBuffer, blkx->runs[run].compLength)) == blkx->runs[run].compLength, "fread");
			strm.next_in = (unsigned char*) inBuffer;

			do {
				strm.avail_out = bufferSize;
				strm.next_out = (unsigned char*) runData;
				ASSERT((ret = inflate(&strm, Z_NO_FLUSH)) != Z_STREAM_ERROR, "inflate/Z_STREAM_ERROR");
				if(ret != Z_OK && ret != Z_BUF_ERROR && ret != Z_STREAM_END) {
					ASSERT(FALSE, "inflate");
				}
				have = bufferSize - strm.avail_out;
			} while (strm.avail_out == 0);

			ASSERT(inflateEnd(&strm) == Z_OK, "inflateEnd");
			break;
		case BLOCK_RAW:
			ASSERT((have = dmg->dmg->read(dmg->dmg, runData, blkx->runs[run].compLength)) == blkx->runs[run].compLength, "fread");
			break;
		case BLOCK_IGNORE:
			break;
		case BLOCK_COMMENT:
			break;
		case BLOCK_TERMINATOR:
			break;
		default:
			break;
    }

	free(inBuffer);

	dmg->runs[slot].start = (blkx->runs[run].sectorStart + blkx->firstSectorNumber) * SECTOR_SIZE;
	dmg->runs[slot].end = dmg->runs[slot].start + (blkx->runs[run].sectorCount * SECTOR_SIZE);
	dmg->runData = dmg->runs[slot].data;
	dmg->runStart = dmg->runs[slot].start;
	dmg->runEnd = dmg->runs[slot].end;
	dmg->runCurrent = slot;
}

/* Make the cached run covering location current, or -1 if none does. */
static int findRun(DMG* dmg, off_t location) {
	int i;

	for(i = 0; i < DMG_RUN_CACHE; i++) {
		if(dmg->runs[i].data != NULL && location >= dmg->runs[i].start && location < dmg->runs[i].end) {
			return i;
		}
	}

	return -1;
}

static void cacheOffset(DMG* dmg, off_t location) {
	int i;
	int j;
	uint64_t sector;

	sector = (uint64_t)(location / SECTOR_SIZE);

	for(i = 0; i < dmg->numBLKX; i++) {
		if(sector >= dmg->blkx[i]->firstSectorNumber && sector < (dmg->blkx[i]->firstSectorNumber + dmg->blkx[i]->sectorCount)) {
			/* A previously decompressed run may already cover this offset;
			 * finding it avoids repeating the decompression work. */
			int slot = findRun(dmg, location);
			if(slot >= 0) {
				dmg->runData = dmg->runs[slot].data;
				dmg->runStart = dmg->runs[slot].start;
				dmg->runEnd = dmg->runs[slot].end;
				dmg->runCurrent = slot;
				return;
			}
			for(j = 0; j < dmg->blkx[i]->blocksRunCount; j++) {
				if(sector >= (dmg->blkx[i]->firstSectorNumber + dmg->blkx[i]->runs[j].sectorStart) &&
					sector < (dmg->blkx[i]->firstSectorNumber + dmg->blkx[i]->runs[j].sectorStart + dmg->blkx[i]->runs[j].sectorCount)) {
					cacheRun(dmg, dmg->blkx[i], j);
				}
			}
		}
	}
}

static int dmgFileRead(io_func* io, off_t location, size_t size, void *buffer) {
	DMG* dmg;
	size_t toRead;

	dmg = (DMG*) io->data;

	location += dmg->offset;

	if(size == 0) {
		return TRUE;
	}

	if(location < dmg->runStart || location >= dmg->runEnd) {
		cacheOffset(dmg, location);
		/* A well-formed blkx covers every sector with some run type. If
		 * nothing covers this offset the image is corrupt or truncated;
		 * fail instead of spinning or serving uninitialized memory. */
		if(location < dmg->runStart || location >= dmg->runEnd) {
			fprintf(stderr, "Error: DMG block runs do not cover offset %lld\n", (long long)location);
			return FALSE;
		}
	}

	if((location + size) > dmg->runEnd) {
		toRead = dmg->runEnd - location;
	} else {
		toRead = size;
	}

	memcpy(buffer, (void*)((uint8_t*)dmg->runData + (location - dmg->runStart)), toRead);
	size -= toRead;
	location += toRead;
	buffer = (void*)((uint8_t*)buffer + toRead);

	if(size > 0) {
		return dmgFileRead(io, location - dmg->offset, size, buffer);
	} else {
		return TRUE;
	}
}

static int dmgFileWrite(io_func* io, off_t location, size_t size, void *buffer) {
	fprintf(stderr, "Error: writing to DMGs is not supported (impossible to achieve with compressed images and retain asr multicast ordering).\n");
	return FALSE;
}


static void closeDmgFile(io_func* io) {
	DMG* dmg;
	int i;

	dmg = (DMG*) io->data;

	for(i = 0; i < DMG_RUN_CACHE; i++) {
		if(dmg->runs[i].data) {
			free(dmg->runs[i].data);
		}
	}

	free(dmg->blkx);
	releaseResources(dmg->resources);
	dmg->dmg->close(dmg->dmg);
	free(dmg);
	free(io);
}

io_func* openDmgFile(AbstractFile* abstractIn) {
	off_t fileLength;
	UDIFResourceFile resourceFile;
	DMG* dmg;
	ResourceKey* blkxKey;
	ResourceData* blkx;
	ResourceData* curData;
	int i;

	io_func* toReturn;

	if(abstractIn == NULL) {
		return NULL;
	}

	fileLength = abstractIn->getLength(abstractIn);
	abstractIn->seek(abstractIn, fileLength - sizeof(UDIFResourceFile));
	readUDIFResourceFile(abstractIn, &resourceFile);

	dmg = (DMG*) malloc(sizeof(DMG));
	dmg->dmg = abstractIn;
	dmg->resources = readResources(abstractIn, &resourceFile);
	dmg->numBLKX = 0;

	blkxKey = getResourceByKey(dmg->resources, "blkx");
	if(blkxKey == NULL || blkxKey->data == NULL) {
		fprintf(stderr, "Error: DMG contains no blkx resources.\n");
		releaseResources(dmg->resources);
		free(dmg);
		return NULL;
	}
	blkx = blkxKey->data;

	curData = blkx;
	while(curData != NULL) {
		dmg->numBLKX++;
		curData = curData->next;
	}

	dmg->blkx = (BLKXTable**) malloc(sizeof(BLKXTable*) * dmg->numBLKX);
	ASSERT(dmg->blkx != NULL, "malloc");

	i = 0;
	while(blkx != NULL) {
		dmg->blkx[i] = (BLKXTable*)(blkx->data);
		i++;
		blkx = blkx->next;
	}

	dmg->offset = 0;

	{
		int slot;
		for(slot = 0; slot < DMG_RUN_CACHE; slot++) {
			dmg->runs[slot].data = NULL;
			dmg->runs[slot].start = 0;
			dmg->runs[slot].end = 0;
		}
	}
	dmg->runCurrent = -1;
	dmg->runNext = 0;
	dmg->runData = NULL;
	dmg->runStart = 0;
	dmg->runEnd = 0;
	cacheOffset(dmg, 0);

	toReturn = (io_func*) malloc(sizeof(io_func));
	ASSERT(toReturn != NULL, "malloc");

	toReturn->data = dmg;
	toReturn->read = &dmgFileRead;
	toReturn->write = &dmgFileWrite;
	toReturn->close = &closeDmgFile;

	return toReturn;
}

/* Locate the requested (or the first HFS/HFSX) partition in an image that
 * begins with a Driver Descriptor Record, and report its byte offset.
 * Images without a partition map are used whole. */
static int locatePartition(io_func* io, int partition, uint64_t* offsetOut) {
	Partition* partitions;
	Partition* partitionCursor;
	uint8_t ddmBuffer[SECTOR_SIZE];
	DriverDescriptorRecord* ddm;
	int numPartitions;
	int i;
	unsigned int BlockSize;

	if(!io->read(io, 0, SECTOR_SIZE, ddmBuffer)) {
		return FALSE;
	}
	ddm = (DriverDescriptorRecord*) ddmBuffer;
	flipDriverDescriptorRecord(ddm, FALSE);

	if(ddm->sbSig != DRIVER_DESCRIPTOR_SIGNATURE) {
		/* No partition map: the whole image is the volume. */
		*offsetOut = 0;
		return TRUE;
	}

	BlockSize = ddm->sbBlkSize;
	if(BlockSize < SECTOR_SIZE || BlockSize > (SECTOR_SIZE * 128) || (BlockSize & (BlockSize - 1)) != 0) {
		fprintf(stderr, "Error: invalid block size %u in driver descriptor record.\n", BlockSize);
		return FALSE;
	}

	partitions = (Partition*) malloc(BlockSize);
	if(partitions == NULL) {
		return FALSE;
	}

	if(!io->read(io, BlockSize, BlockSize, partitions)) {
		free(partitions);
		return FALSE;
	}
	flipPartitionMultiple(partitions, FALSE, FALSE, BlockSize);
	numPartitions = partitions->pmMapBlkCnt;

	/* A real Apple partition map has a handful of entries; anything wild
	 * here is corruption, not a map worth allocating. */
	if(numPartitions <= 0 || numPartitions > 1024) {
		fprintf(stderr, "Error: invalid partition count %d.\n", numPartitions);
		free(partitions);
		return FALSE;
	}

	{
		Partition* resized = (Partition*) realloc(partitions, numPartitions * BlockSize);
		if(resized == NULL) {
			free(partitions);
			return FALSE;
		}
		partitions = resized;
	}

	if(!io->read(io, BlockSize, numPartitions * BlockSize, partitions)) {
		free(partitions);
		return FALSE;
	}
	flipPartitionMultiple(partitions, TRUE, FALSE, BlockSize);

	if(partition >= 0) {
		if(partition >= numPartitions) {
			fprintf(stderr, "Error: partition %d out of range (%d entries).\n", partition, numPartitions);
			free(partitions);
			return FALSE;
		}
		*offsetOut = ((Partition*)((uint8_t*)partitions + (partition * BlockSize)))->pmPyPartStart * BlockSize;
	} else {
		int found = FALSE;

		partitionCursor = partitions;
		for(i = 0; i < numPartitions; i++) {
			if(strcmp((char*)partitionCursor->pmParType, "Apple_HFSX") == 0 || strcmp((char*)partitionCursor->pmParType, "Apple_HFS") == 0) {
				*offsetOut = partitionCursor->pmPyPartStart * BlockSize;
				found = TRUE;
				break;
			}
			partitionCursor = (Partition*)((uint8_t*)partitionCursor + BlockSize);
		}

		if(!found) {
			fprintf(stderr, "Error: no HFS/HFSX partition found in image.\n");
			free(partitions);
			return FALSE;
		}
	}

	free(partitions);
	return TRUE;
}

io_func* openDmgFilePartition(AbstractFile* abstractIn, int partition) {
	io_func* toReturn;

	toReturn = openDmgFile(abstractIn);

	if(toReturn == NULL) {
		return NULL;
	}

	if(!locatePartition(toReturn, partition, &((DMG*)toReturn->data)->offset)) {
		toReturn->close(toReturn);
		return NULL;
	}

	return toReturn;
}

/* Passthrough io for whole-disk flat images: reads and writes are offset
 * into the located HFS/HFSX partition of the underlying file. */
static int plainFileRead(io_func* io, off_t location, size_t size, void *buffer) {
	DMG* dmg = (DMG*) io->data;
	AbstractFile* file = dmg->dmg;

	if(size == 0) {
		return TRUE;
	}

	if(file->seek(file, location + dmg->offset) != 0) {
		return FALSE;
	}

	return file->read(file, buffer, size) == size;
}

static int plainFileWrite(io_func* io, off_t location, size_t size, void *buffer) {
	DMG* dmg = (DMG*) io->data;
	AbstractFile* file = dmg->dmg;

	if(size == 0) {
		return TRUE;
	}

	if(file->seek(file, location + dmg->offset) != 0) {
		return FALSE;
	}

	return file->write(file, buffer, size) == size;
}

/* Open a bare whole-disk image (one that starts with a Driver Descriptor
 * Record and an Apple partition map) and expose its HFS/HFSX partition.
 * A negative partition selects the first HFS/HFSX entry, like the DMG
 * counterpart. */
io_func* openFlatFilePartition(AbstractFile* abstractIn, int partition) {
	io_func* toReturn;
	DMG* dmg;

	if(abstractIn == NULL) {
		return NULL;
	}

	dmg = (DMG*) malloc(sizeof(DMG));
	ASSERT(dmg != NULL, "malloc");
	dmg->dmg = abstractIn;
	dmg->resources = NULL;
	dmg->numBLKX = 0;
	dmg->blkx = NULL;
	{
		int slot;
		for(slot = 0; slot < DMG_RUN_CACHE; slot++) {
			dmg->runs[slot].data = NULL;
			dmg->runs[slot].start = 0;
			dmg->runs[slot].end = 0;
		}
	}
	dmg->runCurrent = -1;
	dmg->runNext = 0;
	dmg->runData = NULL;
	dmg->runStart = 0;
	dmg->runEnd = 0;
	dmg->offset = 0;

	toReturn = (io_func*) malloc(sizeof(io_func));
	ASSERT(toReturn != NULL, "malloc");
	toReturn->data = dmg;
	toReturn->read = &plainFileRead;
	toReturn->write = &plainFileWrite;
	toReturn->close = &closeDmgFile;

	if(!locatePartition(toReturn, partition, &dmg->offset)) {
		toReturn->close(toReturn);
		return NULL;
	}

	return toReturn;
}
