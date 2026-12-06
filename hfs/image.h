#ifndef HFS_IMAGE_H
#define HFS_IMAGE_H

#include "common.h"

/* Open a disk image for the hfsplus tool. Recognizes, by content rather than
 * by file name, bare HFS+/HFSX images and UDIF (DMG) images, optionally
 * FileVault-encrypted with the -k <key> argument. readOnly requests a
 * write-refusing handle; UDIF images are always read-only because the DMG
 * io cannot write compressed images back. Returns NULL after printing a
 * diagnostic, without leaking the underlying file handle. */
io_func* openDiskImage(const char* fileName, const char* key, int readOnly);

/* Uncompressed disk capacity of a UDIF image, in bytes, from the koly
 * trailer's total sector count. Returns -1 after printing a diagnostic.
 * Requires -k for FileVault images. */
int64_t udifUncompressedCapacity(const char* fileName, const char* key);

#endif
