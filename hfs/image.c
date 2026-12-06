/* Open a disk image for the hfsplus tool: bare HFS+/HFSX images, UDIF (DMG)
 * images and FileVault-encrypted images, detected by content instead of by
 * file name. This translation unit belongs to the hfsplus executable only,
 * so the hfs library itself keeps working without the dmg code. */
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

/* The UDIF footer is exactly 512 bytes and starts with the signature. */
#define UDIF_FOOTER_SIZE 512

static int readAt(AbstractFile* image, off_t offset, void* buffer, size_t size) {
	return image->seek(image, offset) == 0 && image->read(image, buffer, size) == size;
}

static int isFileVault(AbstractFile* image) {
	/* FileVault v2 images begin with "encrcdsa"; compare the raw on-disk
	 * bytes so this works regardless of host endianness. */
	static const unsigned char signature[8] = {'e', 'n', 'c', 'r', 'c', 'd', 's', 'a'};
	unsigned char buffer[8];

	return readAt(image, 0, buffer, sizeof(buffer)) && memcmp(buffer, signature, sizeof(signature)) == 0;
}

static int isUDIF(AbstractFile* image) {
	off_t length;
	unsigned char buffer[4];

	length = image->getLength(image);
	if(length < UDIF_FOOTER_SIZE) {
		return FALSE;
	}

	/* Sniff through the (possibly decrypted) file so encrypted DMGs work. */
	if(!readAt(image, length - UDIF_FOOTER_SIZE, buffer, sizeof(buffer))) {
		return FALSE;
	}

	return buffer[0] == 'k' && buffer[1] == 'o' && buffer[2] == 'l' && buffer[3] == 'y';
}

static int isPartitionedDisk(AbstractFile* image) {
	/* Whole-disk flat images begin with a Driver Descriptor Record whose
	 * signature 0x4552 ("ER") is stored big-endian in the first sector. */
	unsigned char buffer[2];

	if(!readAt(image, 0, buffer, sizeof(buffer))) {
		return FALSE;
	}

	return buffer[0] == 0x45 && buffer[1] == 0x52;
}

io_func* openDiskImage(const char* fileName, const char* key, int readOnly) {
	AbstractFile* image;
	io_func* io;
	FILE* file;
	int encrypted;

	/* Open read-only first so that read commands also work on images
	 * without write permission; write access is only needed for bare
	 * images, whose io writes through to the file. */
	file = fopen(fileName, "rb");
	if(file == NULL) {
		fprintf(stderr, "error: cannot open image file %s\n", fileName);
		return NULL;
	}

	image = createAbstractFileFromFile(file);
	if(image == NULL) {
		return NULL;
	}

	encrypted = isFileVault(image);
	if(encrypted) {
		AbstractFile* decrypted;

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
		image = decrypted;
	} else if(key != NULL) {
		fprintf(stderr, "error: %s is not FileVault-encrypted\n", fileName);
		image->close(image);
		return NULL;
	}

	if(isUDIF(image)) {
		/* The returned io takes ownership of the (possibly decrypted)
		 * image and closes it when the volume is closed. Writes to a
		 * UDIF image fail at the io layer, which never rewrites DMGs. */
		io = openDmgFilePartition(image, -1);
		if(io == NULL) {
			image->close(image);
		}
		return io;
	}

	/* Bare image: reopen for writing unless a read-only handle was
	 * requested. Encrypted images keep their decrypting wrapper. */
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

	/* A bare whole-disk image carries an Apple partition map; expose its
	 * HFS/HFSX partition (reads and writes are offset into it). */
	if(isPartitionedDisk(image)) {
		io = openFlatFilePartition(image, -1);
		if(io == NULL) {
			image->close(image);
		}
		return io;
	}

	return IOFuncFromAbstractFile(image);
}

/* Uncompressed disk capacity of a UDIF image: the total sector count from
 * the koly trailer (fUDIFSectorCount * 512), not the size of the contents
 * nor of the compressed file. Works for FileVault images via -k. Returns
 * the capacity in bytes, or -1 after printing a diagnostic. */
int64_t udifUncompressedCapacity(const char* fileName, const char* key) {
	FILE* file;
	AbstractFile* image;
	uint8_t trailer[sizeof(UDIFResourceFile)];
	uint64_t sectorCount;
	off_t length;
	size_t i;

	file = fopen(fileName, "rb");
	if(file == NULL) {
		fprintf(stderr, "error: cannot open image file %s\n", fileName);
		return -1;
	}

	image = createAbstractFileFromFile(file);
	if(image == NULL) {
		return -1;
	}

	if(isFileVault(image)) {
		AbstractFile* decrypted;

		if(key == NULL) {
			fprintf(stderr, "error: %s is FileVault-encrypted; pass -k <key>\n", fileName);
			image->close(image);
			return -1;
		}
		decrypted = createAbstractFileFromFileVault(image, key);
		if(decrypted == NULL) {
			fprintf(stderr, "error: cannot decrypt %s (wrong key or no crypto support)\n", fileName);
			image->close(image);
			return -1;
		}
		image = decrypted;
	} else if(key != NULL) {
		fprintf(stderr, "error: %s is not FileVault-encrypted\n", fileName);
		image->close(image);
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

	if(trailer[0] != 'k' || trailer[1] != 'o' || trailer[2] != 'l' || trailer[3] != 'y') {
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
