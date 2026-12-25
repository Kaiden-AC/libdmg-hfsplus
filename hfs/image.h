#ifndef HFS_IMAGE_H
#define HFS_IMAGE_H

#include "common.h"

/* Opens a bare, partitioned, UDIF or (with key) FileVault image, detected by content.
 * UDIF and encrypted images refuse writes. Returns NULL after printing a diagnostic. */
io_func* openDiskImage(const char* fileName, const char* key, int readOnly);

/* Uncompressed capacity in bytes from the koly trailer, or -1 after printing a diagnostic. */
int64_t udifUncompressedCapacity(const char* fileName, const char* key);

#endif
