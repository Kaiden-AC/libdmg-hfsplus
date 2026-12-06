#include <string.h>
#include <zlib.h>
#include "common.h"
#include <hfs/hfsplus.h>
#include <hfs/hfscompress.h>
#include "lzfse.h"
#define insert lzfse_insert_bits
#include "lzvn_decode_base.h"
#undef insert

void flipHFSPlusDecmpfs(HFSPlusDecmpfs* compressData) {
	FLIPENDIANLE(compressData->magic);
	FLIPENDIANLE(compressData->flags);
	FLIPENDIANLE(compressData->size);
}

void flipRsrcHead(HFSPlusCmpfRsrcHead* data) {
	FLIPENDIAN(data->headerSize);
	FLIPENDIAN(data->totalSize);
	FLIPENDIAN(data->dataSize);
	FLIPENDIAN(data->flags);
}

void flipRsrcBlockHead(HFSPlusCmpfRsrcBlockHead* data) {
	FLIPENDIAN(data->dataSize);
	FLIPENDIANLE(data->numBlocks);
}

void flipRsrcBlock(HFSPlusCmpfRsrcBlock* data) {
	FLIPENDIANLE(data->offset);
	FLIPENDIANLE(data->size);
}

void flipHFSPlusCmpfEnd(HFSPlusCmpfEnd* data) {
	FLIPENDIAN(data->unk1);
	FLIPENDIAN(data->unk2);
	FLIPENDIAN(data->unk3);
	FLIPENDIAN(data->magic);
	FLIPENDIAN(data->flags);
	FLIPENDIANLE(data->size);
	FLIPENDIANLE(data->unk4);
}

static uint32_t le32read(const uint8_t* p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Decode one compressed block of expected uncompressed length into out,
 * which must have room for expected + 1 bytes. The raw-prefix and codec
 * selection mirrors the checked manifest decoder: blocks that would grow
 * under compression are stored raw behind a one-byte marker (0xff for the
 * zlib/LZFSE families, 0x06 for LZVN), and types 9/10 are always raw. */
static void decodeBlock(HFSPlusCompressed* data, const uint8_t* p, size_t size, uint32_t expected, uint8_t* out) {
	uint32_t type = data->decmpfs->flags;
	uLongf n = expected;

	if(expected > 0x10000) {
		hfs_panic("decmpfs: compressed block too large");
	}

	if(type == 1) {
		if(size != (size_t)expected) {
			hfs_panic("decmpfs: inline uncompressed size mismatch");
		}
		memcpy(out, p, expected);
	} else if(type == 9 || type == 10 ||
	          ((type == 3 || type == 4 || type == 11 || type == 12) && size > 0 && p[0] == 0xff) ||
	          ((type == 7 || type == 8) && size > 0 && p[0] == 0x06)) {
		if((size - 1) != (size_t)expected) {
			hfs_panic("decmpfs: uncompressed block size mismatch");
		}
		memcpy(out, p + 1, expected);
	} else if(type == 3 || type == 4) {
		if(uncompress(out, &n, p, size) != Z_OK || n != (uLongf)expected) {
			hfs_panic("decmpfs: invalid zlib stream");
		}
	} else if(type == 7 || type == 8) {
		lzvn_decoder_state state;
		memset(&state, 0, sizeof(state));
		state.src = (unsigned char*)p;
		state.src_end = (unsigned char*)p + size;
		state.dst = state.dst_begin = state.dst_current = out;
		state.dst_end = out + expected + 1;
		lzvn_decode(&state);
		if((size_t)(state.dst - out) != (size_t)expected || !state.end_of_stream) {
			hfs_panic("decmpfs: invalid LZVN stream");
		}
	} else if(type == 11 || type == 12) {
		if(lzfse_decode_buffer(out, expected + 1, p, size, NULL) != (size_t)expected) {
			hfs_panic("decmpfs: invalid LZFSE stream");
		}
	} else {
		hfs_panic("decmpfs: unsupported compression type");
	}
}

static int compressedRead(io_func* io, off_t location, size_t size, void *buffer) {
	HFSPlusCompressed* data = (HFSPlusCompressed*) io->data;
	size_t toRead;

	while(size > 0) {
		if(data->cached && location >= data->cachedStart && location < data->cachedEnd) {
			if((data->cachedEnd - location) < size)
				toRead = data->cachedEnd - location;
			else
				toRead = size;

			memcpy(buffer, data->cached + (location - data->cachedStart), toRead);

			size -= toRead;
			location += toRead;
			buffer = ((uint8_t*) buffer) + toRead;
		}

		if(size == 0)
			break;

		/* Inline types are fully cached when the file is opened, so only
		 * resource-fork based types ever get here. */
		if(!data->io) {
			hfs_panic("decmpfs: read past the end of an inline compressed file");
		}

		/* Cache one 64 KiB block from the resource fork. */
		{
			uint32_t type = data->decmpfs->flags;
			uint64_t declared = data->decmpfs->size;
			uint64_t resourceSize = data->file->resourceFork.logicalSize;
			uint32_t block = location / 0x10000;
			uint32_t expected;
			uint8_t* compressed;
			uint64_t offset;
			size_t length;

			if(((uint64_t)block * 0x10000) >= declared) {
				hfs_panic("decmpfs: read past the end of compressed data");
			}
			expected = (declared - ((uint64_t)block * 0x10000)) > 0x10000 ? 0x10000
				: (uint32_t)(declared - ((uint64_t)block * 0x10000));

			if(type == 4) {
				if(block >= data->blocks->numBlocks) {
					hfs_panic("decmpfs: block number out of range");
				}
				offset = data->rsrcHead.headerSize + sizeof(uint32_t) + data->blocks->blocks[block].offset;
				length = data->blocks->blocks[block].size;
				if(length > 131072 || (offset + length) > resourceSize) {
					hfs_panic("decmpfs: compressed block out of bounds");
				}
			} else {
				/* Types 8/10/12: the resource fork starts with a table of
				 * (blocks + 1) little-endian offsets; block i spans
				 * offsets[i]..offsets[i+1]. */
				uint64_t blocks = (declared + 0xFFFF) / 0x10000;
				uint8_t pair[8];
				uint32_t start;
				uint32_t end;

				if((uint64_t)block >= blocks || blocks > (UINT32_MAX / 4) - 1 ||
				   ((blocks + 1) * 4) > resourceSize) {
					hfs_panic("decmpfs: invalid compressed resource offsets");
				}
				if(!READ(data->io, (off_t)(block * 4), sizeof(pair), pair)) {
					hfs_panic("error reading");
				}
				start = le32read(pair);
				end = le32read(pair + 4);
				if((uint64_t)start < ((blocks + 1) * 4) || end < start || (uint64_t)end > resourceSize || (end - start) > 131072) {
					hfs_panic("decmpfs: compressed block out of bounds");
				}
				offset = start;
				length = end - start;
			}

			compressed = (uint8_t*) malloc(length ? length : 1);
			if(compressed == NULL) {
				hfs_panic("malloc");
			}
			if(!READ(data->io, (off_t)offset, length, compressed)) {
				hfs_panic("error reading");
			}

			if(data->cached)
				free(data->cached);

			data->cached = (uint8_t*) malloc(0x10001);
			if(data->cached == NULL) {
				hfs_panic("malloc");
			}
			decodeBlock(data, compressed, length, expected, data->cached);
			free(compressed);

			data->cachedStart = block * 0x10000;
			data->cachedEnd = data->cachedStart + expected;
		}
	}

	return TRUE;
}

static int compressedWrite(io_func* io, off_t location, size_t size, void *buffer) {
	HFSPlusCompressed* data = (HFSPlusCompressed*) io->data;

	if(data->cachedStart != 0 || data->cachedEnd != data->decmpfs->size) {
		// Cache entire file
		uint8_t* newCache = (uint8_t*) malloc(data->decmpfs->size);
		compressedRead(io, 0, data->decmpfs->size, newCache);
		if(data->cached)
			free(data->cached);

		data->cached = newCache;
		data->cachedStart = 0;
		data->cachedEnd = data->decmpfs->size;
	}

	if((location + size) > data->decmpfs->size) {
		data->decmpfs->size = location + size;
		data->cached = (uint8_t*) realloc(data->cached, data->decmpfs->size);
		data->cachedEnd = data->decmpfs->size;
	}

	memcpy(data->cached + location, buffer, size);

	data->dirty = TRUE;
	return TRUE;
}

static void closeHFSPlusCompressed(io_func* io) {
	HFSPlusCompressed* data = (HFSPlusCompressed*) io->data;

	if(data->io)
		CLOSE(data->io);

	if(data->dirty) {
		if(data->blocks)
			free(data->blocks);

		data->decmpfs->magic = CMPFS_MAGIC;
		data->decmpfs->flags = 0x4;
		data->decmpfsSize = sizeof(HFSPlusDecmpfs);

		uint32_t numBlocks = (data->decmpfs->size + 0xFFFF) / 0x10000;
		uint32_t blocksSize = sizeof(HFSPlusCmpfRsrcBlockHead) + (numBlocks * sizeof(HFSPlusCmpfRsrcBlock));
		data->blocks = (HFSPlusCmpfRsrcBlockHead*) malloc(sizeof(HFSPlusCmpfRsrcBlockHead) + (numBlocks * sizeof(HFSPlusCmpfRsrcBlock)));
		data->blocks->numBlocks = numBlocks;
		data->blocks->dataSize = blocksSize - sizeof(uint32_t); // without the front dataSize in BlockHead.

		data->rsrcHead.headerSize = 0x100;
		data->rsrcHead.dataSize = blocksSize;
		data->rsrcHead.totalSize = data->rsrcHead.headerSize + data->rsrcHead.dataSize;
		data->rsrcHead.flags = 0x32;

		uint8_t* buffer = (uint8_t*) malloc((0x10000 * 1.1) + 12);
		uint32_t curFileOffset = data->blocks->dataSize;
		uint32_t i;
		for(i = 0; i < numBlocks; i++) {
			data->blocks->blocks[i].offset = curFileOffset;
			uLongf actualSize = (0x10000 * 1.1) + 12;
			compress(buffer, &actualSize, data->cached + (0x10000 * i),
					(data->decmpfs->size - (0x10000 * i)) > 0x10000 ? 0x10000 : (data->decmpfs->size - (0x10000 * i)));
			data->blocks->blocks[i].size = actualSize;

			// check if we can fit the whole thing into an inline extended attribute
			// a little fudge factor here since sizeof(HFSPlusAttrKey) is bigger than it ought to be, since only 127 characters are strictly allowed
			if(numBlocks <= 1 && (actualSize + sizeof(HFSPlusDecmpfs) + sizeof(HFSPlusAttrKey)) <= 0x1000) {
				data->decmpfs->flags = 0x3;
				memcpy(data->decmpfs->data, buffer, actualSize);
				data->decmpfsSize = sizeof(HFSPlusDecmpfs) + actualSize;
				printf("inline data\n");
				break;
			} else {
				if(i == 0) {
					data->io = openRawFile(data->file->fileID, &data->file->resourceFork, (HFSPlusCatalogRecord*)data->file, data->volume);
					if(!data->io) {
						hfs_panic("error opening resource fork");
					}
				}

				WRITE(data->io, data->rsrcHead.headerSize + sizeof(uint32_t) + data->blocks->blocks[i].offset, data->blocks->blocks[i].size, buffer);

				curFileOffset += data->blocks->blocks[i].size;
				data->blocks->dataSize += data->blocks->blocks[i].size;
				data->rsrcHead.dataSize += data->blocks->blocks[i].size;
				data->rsrcHead.totalSize += data->blocks->blocks[i].size;
			}
		}

		free(buffer);

		if(data->decmpfs->flags == 0x4) {
			flipRsrcHead(&data->rsrcHead);
			WRITE(data->io, 0, sizeof(HFSPlusCmpfRsrcHead), &data->rsrcHead);
			flipRsrcHead(&data->rsrcHead);

			for(i = 0; i < data->blocks->numBlocks; i++) {
				flipRsrcBlock(&data->blocks->blocks[i]);
			}
			flipRsrcBlockHead(data->blocks);
			WRITE(data->io, data->rsrcHead.headerSize, blocksSize, data->blocks);
			flipRsrcBlockHead(data->blocks);
			for(i = 0; i < data->blocks->numBlocks; i++) {
				flipRsrcBlock(&data->blocks->blocks[i]);
			}

			HFSPlusCmpfEnd end;
			memset(&end, 0, sizeof(HFSPlusCmpfEnd));
			end.unk1 = 0x1C;
			end.unk2 = 0x32;
			end.unk3 = 0x0;
			end.magic = CMPFS_MAGIC;
			end.flags = 0xA;
			end.size = 0xFFFF01;
			end.unk4 = 0x0;

			flipHFSPlusCmpfEnd(&end);
			WRITE(data->io, data->rsrcHead.totalSize, sizeof(HFSPlusCmpfEnd), &end);
			flipHFSPlusCmpfEnd(&end);

			CLOSE(data->io);
		}

		flipHFSPlusDecmpfs(data->decmpfs);
		setAttribute(data->volume, data->file->fileID, "com.apple.decmpfs", (uint8_t*)(data->decmpfs), data->decmpfsSize);
		flipHFSPlusDecmpfs(data->decmpfs);
	}

	if(data->cached)
		free(data->cached);

	if(data->blocks)
		free(data->blocks);

	free(data->decmpfs);
	free(data);
	free(io);
}

io_func* openHFSPlusCompressed(Volume* volume, HFSPlusCatalogFile* file) {
	io_func* io;
	HFSPlusCompressed* data;
	uint32_t type;

	io = (io_func*) malloc(sizeof(io_func));
	data = (HFSPlusCompressed*) malloc(sizeof(HFSPlusCompressed));

	data->volume = volume;
	data->file = file;
	io->data = data;
	io->read = &compressedRead;
	io->write = &compressedWrite;
	io->close = &closeHFSPlusCompressed;

	data->cached = NULL;
	data->cachedStart = 0;
	data->cachedEnd = 0;
	data->io = NULL;
	data->blocks = NULL;
	data->dirty = FALSE;

	data->decmpfsSize = getAttribute(volume, file->fileID, "com.apple.decmpfs", (uint8_t**)(&data->decmpfs));
	if(data->decmpfsSize == 0) {
		data->decmpfs = (HFSPlusDecmpfs*) malloc(0x1000);
		data->decmpfs->size = 0;
		return io;		// previously not compressed file
	}

	flipHFSPlusDecmpfs(data->decmpfs);

	if(data->decmpfsSize < sizeof(HFSPlusDecmpfs) || data->decmpfs->magic != CMPFS_MAGIC) {
		hfs_panic("decmpfs: invalid header");
	}

	type = data->decmpfs->flags;
	if(type == 1 || type == 3 || type == 7 || type == 9 || type == 11) {
		/* Inline: the payload after the 16-byte header is the whole file. */
		data->cached = (uint8_t*) malloc(data->decmpfs->size + 1);
		if(data->cached == NULL) {
			hfs_panic("malloc");
		}
		decodeBlock(data, data->decmpfs->data, data->decmpfsSize - sizeof(HFSPlusDecmpfs),
			(uint32_t)data->decmpfs->size, data->cached);
		data->cachedStart = 0;
		data->cachedEnd = data->decmpfs->size;
	} else if(type == 4) {
		uint64_t resourceSize = file->resourceFork.logicalSize;

		data->io = openRawFile(file->fileID, &file->resourceFork, (HFSPlusCatalogRecord*)file, volume);
		if(!data->io) {
			hfs_panic("error opening resource fork");
		}

		if(!READ(data->io, 0, sizeof(HFSPlusCmpfRsrcHead), &data->rsrcHead)) {
			hfs_panic("error reading");
		}

		flipRsrcHead(&data->rsrcHead);

		if(data->rsrcHead.headerSize > resourceSize) {
			hfs_panic("decmpfs: resource header out of bounds");
		}

		data->blocks = (HFSPlusCmpfRsrcBlockHead*) malloc(sizeof(HFSPlusCmpfRsrcBlockHead));
		if(data->blocks == NULL) {
			hfs_panic("malloc");
		}
		if(!READ(data->io, data->rsrcHead.headerSize, sizeof(HFSPlusCmpfRsrcBlockHead), data->blocks)) {
			hfs_panic("error reading");
		}

		flipRsrcBlockHead(data->blocks);

		if(data->blocks->numBlocks != ((data->decmpfs->size + 0xFFFF) / 0x10000) ||
		   (uint64_t)data->rsrcHead.headerSize + sizeof(HFSPlusCmpfRsrcBlockHead) +
			((uint64_t)data->blocks->numBlocks * sizeof(HFSPlusCmpfRsrcBlock)) > resourceSize) {
			hfs_panic("decmpfs: invalid resource block table");
		}

		data->blocks = (HFSPlusCmpfRsrcBlockHead*) realloc(data->blocks,
			sizeof(HFSPlusCmpfRsrcBlockHead) + (sizeof(HFSPlusCmpfRsrcBlock) * data->blocks->numBlocks));
		if(data->blocks == NULL) {
			hfs_panic("malloc");
		}
		if(!READ(data->io, data->rsrcHead.headerSize + sizeof(HFSPlusCmpfRsrcBlockHead),
				sizeof(HFSPlusCmpfRsrcBlock) * data->blocks->numBlocks, data->blocks->blocks)) {
			hfs_panic("error reading");
		}

		int i;
		for(i = 0; i < data->blocks->numBlocks; i++) {
			flipRsrcBlock(&data->blocks->blocks[i]);
		}
	} else if(type == 8 || type == 10 || type == 12) {
		/* The block offsets live in the resource fork itself and are
		 * fetched per block while reading. */
		data->io = openRawFile(file->fileID, &file->resourceFork, (HFSPlusCatalogRecord*)file, volume);
		if(!data->io) {
			hfs_panic("error opening resource fork");
		}
	} else {
		hfs_panic("decmpfs: unsupported compression type");
	}

	return io;
}
