#include "common.h"
#include "hfsplus.h"
#include "abstractfile.h"

#ifdef __cplusplus
extern "C" {
#endif
	void writeToFile(HFSPlusCatalogFile* file, AbstractFile* output, Volume* volume);
	void writeToHFSFile(HFSPlusCatalogFile* file, AbstractFile* input, Volume* volume);
	void get_hfs(Volume* volume, const char* inFileName, AbstractFile* output);
	int add_hfs(Volume* volume, AbstractFile* inFile, const char* outFileName);
	int grow_hfs(Volume* volume, uint64_t newSize);
	void removeAllInFolder(HFSCatalogNodeID folderID, Volume* volume, const char* parentName);
	void addAllInFolder(HFSCatalogNodeID folderID, Volume* volume, const char* parentName);
	void addall_hfs(Volume* volume, const char* dirToMerge, const char* dest);
	void extractAllInFolder(HFSCatalogNodeID folderID, Volume* volume);
	int copyAcrossVolumes(Volume* volume1, Volume* volume2, char* path1, char* path2);

	/* Extracts regular files, directories and symlinks from V7/USTAR/GNU/PAX tar,
	 * tolerating non-fatal quirks GNU tar accepts: unknown PAX keywords, leading
	 * slashes in member names (made volume-root-relative), a lone or missing
	 * end-of-archive marker and trailing garbage after it.
	 * Validates the entire archive first; unsupported entry types fail validation.
	 * Paths are limited to 4095 bytes, components to 255, link targets to 1023.
	 * Applies each entry's mode, ownership and modification time.
	 * Returns FALSE on failure. Does not close tarFile or roll back prior writes. */
	int hfs_untar_checked(Volume* volume, AbstractFile* tarFile);
	void hfs_untar(Volume* volume, AbstractFile* tarFile);
	/* Writes the volume subtree at path (volume-root-relative entry names)
	 * as USTAR with GNU long-name extensions: directories, files including
	 * decmpfs-compressed ones (decoded), symlinks, permissions, ownership
	 * and modification times. Returns FALSE on failure; does not close output. */
	int hfs_tar_checked(Volume* volume, const char* path, AbstractFile* output);
	void hfs_ls(Volume* volume, const char* path);
	void hfs_setsilence(int s);
#ifdef __cplusplus
}
#endif
