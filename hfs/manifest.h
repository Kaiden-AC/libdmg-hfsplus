#ifndef HFS_MANIFEST_H
#define HFS_MANIFEST_H
#include "common.h"
/* These checked commands open the image themselves, after input validation.
 * The _key variant additionally unlocks FileVault images for read commands. */
int hfs_manifest_command(int argc, const char** argv);
int hfs_manifest_command_key(int argc, const char** argv, const char* key);
int hfs_manifest_import_memory(io_func *io, const char *tree, const char *manifest);
int hfs_manifest_export_memory(io_func *io, const char *tree, const char *manifest);
#endif
