/* Image detection for the hfsplus executable only, so the hfs library stays free of the dmg code. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>

#include "common.h"
#include "abstractfile.h"
#include <hfs/hfsplus.h>
#include <dmg/dmgfile.h>
#include <dmg/filevault.h>

#include "image.h"

#define UDIF_FOOTER_SIZE 512

static int readAt(AbstractFile* image, off_t offset, void* buffer, size_t size) {
	return image->seek(image, offset) == 0 && image->read(image, buffer, size) == size;
}

static int isFileVault(AbstractFile* image) {
	unsigned char buffer[8];

	return readAt(image, 0, buffer, sizeof(buffer)) && memcmp(buffer, "encrcdsa", sizeof(buffer)) == 0;
}

static int isUDIF(AbstractFile* image) {
	off_t length;
	unsigned char buffer[4];

	length = image->getLength(image);
	return length >= UDIF_FOOTER_SIZE && readAt(image, length - UDIF_FOOTER_SIZE, buffer, sizeof(buffer)) &&
		memcmp(buffer, "koly", sizeof(buffer)) == 0;
}

static int isPartitionedDisk(AbstractFile* image) {
	unsigned char buffer[2];

	return readAt(image, 0, buffer, sizeof(buffer)) && buffer[0] == 0x45 && buffer[1] == 0x52;
}

static int refuseWrite(io_func* io, off_t location, size_t size, void* buffer) {
	fprintf(stderr, "error: encrypted images are read-only\n");
	return FALSE;
}

/* Opens fileName read-only, decrypting it when it is a FileVault image and a key is given. */
static AbstractFile* openImageFile(const char* fileName, const char* key, int* encrypted) {
	AbstractFile* image;
	AbstractFile* decrypted;
	FILE* file;

	file = fopen(fileName, "rb");
	if(file == NULL) {
		fprintf(stderr, "error: cannot open image file %s\n", fileName);
		return NULL;
	}

	image = createAbstractFileFromFile(file);
	if(image == NULL) {
		return NULL;
	}

	*encrypted = isFileVault(image);
	if(!*encrypted) {
		if(key != NULL) {
			fprintf(stderr, "error: %s is not FileVault-encrypted\n", fileName);
			image->close(image);
			return NULL;
		}
		return image;
	}

	if(key == NULL) {
		fprintf(stderr, "error: %s is FileVault-encrypted; pass -k <key>\n", fileName);
		image->close(image);
		return NULL;
	}

	decrypted = createAbstractFileFromFileVault(image, key);
	if(decrypted == NULL) {
		fprintf(stderr, "error: cannot decrypt %s (wrong key or no crypto support)\n", fileName);
		image->close(image);
		return NULL;
	}
	return decrypted;
}

io_func* openDiskImage(const char* fileName, const char* key, int readOnly) {
	AbstractFile* image;
	io_func* io;
	FILE* file;
	int encrypted;

	image = openImageFile(fileName, key, &encrypted);
	if(image == NULL) {
		return NULL;
	}

	if(isUDIF(image)) {
		io = openDmgFilePartition(image, -1);
		if(io == NULL) {
			image->close(image);
		}
		return io;
	}

	if(!readOnly && !encrypted) {
		image->close(image);
		file = fopen(fileName, "rb+");
		if(file == NULL) {
			fprintf(stderr, "error: cannot open image file %s for writing\n", fileName);
			return NULL;
		}
		image = createAbstractFileFromFile(file);
		if(image == NULL) {
			return NULL;
		}
	}

	if(isPartitionedDisk(image)) {
		io = openFlatFilePartition(image, -1);
		if(io == NULL) {
			image->close(image);
			return NULL;
		}
	} else {
		io = IOFuncFromAbstractFile(image);
	}

	/* The FileVault layer sits on a read-only handle and would drop writes silently. */
	if(encrypted) {
		io->write = &refuseWrite;
	}
	return io;
}

int64_t udifUncompressedCapacity(const char* fileName, const char* key) {
	AbstractFile* image;
	uint8_t trailer[sizeof(UDIFResourceFile)];
	uint64_t sectorCount;
	off_t length;
	size_t i;
	int encrypted;

	image = openImageFile(fileName, key, &encrypted);
	if(image == NULL) {
		return -1;
	}

	length = image->getLength(image);
	if(length < (off_t)sizeof(UDIFResourceFile) ||
	   !readAt(image, length - (off_t)sizeof(UDIFResourceFile), trailer, sizeof(trailer))) {
		fprintf(stderr, "error: cannot read the image trailer of %s\n", fileName);
		image->close(image);
		return -1;
	}
	image->close(image);

	if(memcmp(trailer, "koly", 4) != 0) {
		fprintf(stderr, "error: %s is not a UDIF image\n", fileName);
		return -1;
	}

	sectorCount = 0;
	for(i = 0; i < 8; i++) {
		sectorCount = (sectorCount << 8) | trailer[offsetof(UDIFResourceFile, fUDIFSectorCount) + i];
	}

	if(sectorCount == 0) {
		fprintf(stderr, "error: %s records no uncompressed capacity\n", fileName);
		return -1;
	}

	return (int64_t)(sectorCount * SECTOR_SIZE);
}
