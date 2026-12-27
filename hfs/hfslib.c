#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <time.h>
#include <sys/types.h>
#include "common.h"
#include <hfs/hfsplus.h>
#include <hfs/hfscompress.h>
#include "abstractfile.h"
#include <sys/stat.h>
#include <inttypes.h>

#define BUFSIZE 1024*1024

static int silence = 0;

void hfs_setsilence(int s) {
	silence = s;
}

void writeToFile(HFSPlusCatalogFile* file, AbstractFile* output, Volume* volume) {
	unsigned char* buffer;
	io_func* io;
	off_t curPosition;
	size_t bytesLeft;

	buffer = (unsigned char*) malloc(BUFSIZE);

	if(file->permissions.ownerFlags & UF_COMPRESSED) {
		io = openHFSPlusCompressed(volume, file);
		if(io == NULL) {
			hfs_panic("error opening file");
			free(buffer);
			return;
		}

		curPosition = 0;
		bytesLeft = ((HFSPlusCompressed*) io->data)->decmpfs->size;
	} else {
		io = openRawFile(file->fileID, &file->dataFork, (HFSPlusCatalogRecord*)file, volume);
		if(io == NULL) {
			hfs_panic("error opening file");
			free(buffer);
			return;
		}

		curPosition = 0;
		bytesLeft = file->dataFork.logicalSize;
	}
	while(bytesLeft > 0) {
		if(bytesLeft > BUFSIZE) {
			if(!READ(io, curPosition, BUFSIZE, buffer)) {
				hfs_panic("error reading");
			}
			if(output->write(output, buffer, BUFSIZE) != BUFSIZE) {
				hfs_panic("error writing");
			}
			curPosition += BUFSIZE;
			bytesLeft -= BUFSIZE;
		} else {
			if(!READ(io, curPosition, bytesLeft, buffer)) {
				hfs_panic("error reading");
			}
			if(output->write(output, buffer, bytesLeft) != bytesLeft) {
				hfs_panic("error writing");
			}
			curPosition += bytesLeft;
			bytesLeft -= bytesLeft;
		}
	}
	CLOSE(io);

	free(buffer);
}

void writeToHFSFile(HFSPlusCatalogFile* file, AbstractFile* input, Volume* volume) {
	unsigned char *buffer;
	io_func* io;
	off_t curPosition;
	off_t bytesLeft;

	buffer = (unsigned char*) malloc(BUFSIZE);

	bytesLeft = input->getLength(input);

	if(file->permissions.ownerFlags & UF_COMPRESSED) {
		io = openHFSPlusCompressed(volume, file);
		if(io == NULL) {
			hfs_panic("error opening file");
			free(buffer);
			return;
		}
	} else {
		io = openRawFile(file->fileID, &file->dataFork, (HFSPlusCatalogRecord*)file, volume);
		if(io == NULL) {
			hfs_panic("error opening file");
			free(buffer);
			return;
		}
		allocate((RawFile*)io->data, bytesLeft);
	}

	curPosition = 0;

	while(bytesLeft > 0) {
		if(bytesLeft > BUFSIZE) {
			if(input->read(input, buffer, BUFSIZE) != BUFSIZE) {
				hfs_panic("error reading");
			}
			if(!WRITE(io, curPosition, BUFSIZE, buffer)) {
				hfs_panic("error writing");
			}
			curPosition += BUFSIZE;
			bytesLeft -= BUFSIZE;
		} else {
			if(input->read(input, buffer, (size_t)bytesLeft) != (size_t)bytesLeft) {
				hfs_panic("error reading");
			}
			if(!WRITE(io, curPosition, (size_t)bytesLeft, buffer)) {
				hfs_panic("error reading");
			}
			curPosition += bytesLeft;
			bytesLeft -= bytesLeft;
		}
	}

	CLOSE(io);

	free(buffer);
}

void get_hfs(Volume* volume, const char* inFileName, AbstractFile* output) {
	HFSPlusCatalogRecord* record;

	record = getRecordFromPath(inFileName, volume, NULL, NULL);

	if(record != NULL) {
		if(record->recordType == kHFSPlusFileRecord)
			writeToFile((HFSPlusCatalogFile*)record,  output, volume);
		else {
			printf("Not a file\n");
			exit(0);
		}
	} else {
		printf("No such file or directory\n");
		exit(0);
	}

	free(record);
}

int add_hfs(Volume* volume, AbstractFile* inFile, const char* outFileName) {
	HFSPlusCatalogRecord* record;
	int ret;

	record = getRecordFromPath(outFileName, volume, NULL, NULL);

	if(record != NULL) {
		if(record->recordType == kHFSPlusFileRecord) {
			writeToHFSFile((HFSPlusCatalogFile*)record, inFile, volume);
			ret = TRUE;
		} else {
			printf("Not a file\n");
			exit(0);
		}
	} else {
		if(newFile(outFileName, volume)) {
			record = getRecordFromPath(outFileName, volume, NULL, NULL);
			writeToHFSFile((HFSPlusCatalogFile*)record, inFile, volume);
			ret = TRUE;
		} else {
			ret = FALSE;
		}
	}

	inFile->close(inFile);
	if(record != NULL) {
		free(record);
	}

	return ret;
}

int writeExtents(RawFile* rawFile);

static void growBitmapSet(unsigned char* bitmap, uint32_t block, int used) {
	unsigned char mask = (unsigned char)(0x80 >> (block % 8));
	if(used) {
		bitmap[block / 8] |= mask;
	} else {
		bitmap[block / 8] &= (unsigned char)~mask;
	}
}

int grow_hfs(Volume* volume, uint64_t newSize) {
	HFSPlusVolumeHeader* header;
	RawFile* allocRaw;
	HFSPlusForkData* allocFork;
	uint64_t newBlocks64;
	uint64_t newMapBytes;
	uint64_t oldMapBytes;
	uint64_t newLogicalSize;
	uint64_t oldLogicalSize;
	uint32_t blockSize;
	uint32_t oldTotalBlocks;
	uint32_t newBlocks;
	uint32_t blocksToGrow;
	uint32_t oldAllocBlocks;
	uint32_t requiredAllocBlocks;
	uint32_t addedAllocBlocks;
	uint64_t oldFreeBlocks;
	unsigned char* bitmap = NULL;
	unsigned char* zeros = NULL;
	unsigned char zeroByte = 0;
	uint32_t i;
	int ok = FALSE;

	if(!volume || !volume->volumeHeader || !volume->image) {
		return FALSE;
	}
	header = volume->volumeHeader;
	blockSize = header->blockSize;
	if(blockSize == 0) {
		return FALSE;
	}

	oldTotalBlocks = header->totalBlocks;
	oldFreeBlocks = header->freeBlocks;
	oldAllocBlocks = header->allocationFile.totalBlocks;
	oldLogicalSize = header->allocationFile.logicalSize;

	if(newSize <= (uint64_t)oldTotalBlocks * blockSize) {
		fprintf(stderr, "grow: cannot shrink volume\n");
		return FALSE;
	}
	newBlocks64 = newSize / blockSize;
	if(newBlocks64 <= oldTotalBlocks) {
		fprintf(stderr, "grow: cannot shrink volume\n");
		return FALSE;
	}
	if(newBlocks64 > UINT32_MAX) {
		fprintf(stderr, "grow: volume size exceeds HFS+ block limit\n");
		return FALSE;
	}
	newBlocks = (uint32_t)newBlocks64;
	blocksToGrow = newBlocks - oldTotalBlocks;
	newMapBytes = ((uint64_t)newBlocks + 7) / 8;
	oldMapBytes = ((uint64_t)oldTotalBlocks + 7) / 8;
	requiredAllocBlocks = (uint32_t)((newMapBytes + blockSize - 1) / blockSize);
	addedAllocBlocks = requiredAllocBlocks > oldAllocBlocks ? requiredAllocBlocks - oldAllocBlocks : 0;

	if(oldLogicalSize < oldMapBytes) {
		fprintf(stderr, "grow: allocation file does not cover the current volume\n");
		return FALSE;
	}
	/* Newly added blocks are contiguous right after the old last block,
	 * which held the alternate volume header and becomes free on growth.
	 * Allocate any new allocation-map blocks from the start of that span;
	 * this works even when the volume has zero free blocks. */
	if(addedAllocBlocks > blocksToGrow) {
		fprintf(stderr, "grow: not enough new space for allocation map blocks\n");
		return FALSE;
	}
	newLogicalSize = oldLogicalSize > newMapBytes ? oldLogicalSize : newMapBytes;
	if(newLogicalSize > SIZE_MAX) {
		fprintf(stderr, "grow: allocation map too large\n");
		return FALSE;
	}

	/* Build the complete new allocation bitmap before modifying the image. */
	bitmap = (unsigned char*)calloc(1, (size_t)newLogicalSize);
	if(bitmap == NULL) {
		return FALSE;
	}
	if(!READ(volume->allocationFile, 0, (size_t)oldMapBytes, bitmap)) {
		fprintf(stderr, "grow: cannot read allocation bitmap\n");
		goto done;
	}
	/* Bits beyond the old block count in the last byte are padding: clear. */
	if(oldTotalBlocks % 8 != 0) {
		bitmap[oldTotalBlocks / 8] &= (unsigned char)(0xFFu << (8 - (oldTotalBlocks % 8)));
	}
	/* The old last block held the alternate volume header; it is no longer
	 * reserved, though it may become an allocation-map block below. */
	growBitmapSet(bitmap, oldTotalBlocks - 1, FALSE);
	for(i = 0; i < addedAllocBlocks; i++) {
		growBitmapSet(bitmap, oldTotalBlocks - 1 + i, TRUE);
	}
	/* The new last block is reserved for the relocated alternate header. */
	growBitmapSet(bitmap, newBlocks - 1, TRUE);

	/* Grow the backing store first so new blocks exist before use. */
	if(!WRITE(volume->image, (off_t)(newSize - 1), 1, &zeroByte)) {
		fprintf(stderr, "grow: cannot extend image file\n");
		goto done;
	}

	if(addedAllocBlocks > 0) {
		uint32_t firstNewBlock = oldTotalBlocks - 1;
		Extent* lastExtent;

		/* Zero the blocks that join the allocation file. */
		zeros = (unsigned char*)calloc(1, blockSize);
		if(zeros == NULL) {
			goto done;
		}
		for(i = 0; i < addedAllocBlocks; i++) {
			if(!WRITE(volume->image, (off_t)(firstNewBlock + i) * blockSize, blockSize, zeros)) {
				fprintf(stderr, "grow: cannot initialize allocation map blocks\n");
				goto done;
			}
		}
		free(zeros);
		zeros = NULL;

		allocRaw = (RawFile*)volume->allocationFile->data;
		allocFork = allocRaw->forkData;
		lastExtent = allocRaw->extents;
		while(lastExtent != NULL && lastExtent->next != NULL) {
			lastExtent = lastExtent->next;
		}
		if(lastExtent != NULL && lastExtent->startBlock + lastExtent->blockCount == firstNewBlock) {
			lastExtent->blockCount += addedAllocBlocks;
		} else {
			Extent* extent = (Extent*)malloc(sizeof(Extent));
			if(extent == NULL) {
				goto done;
			}
			extent->startBlock = firstNewBlock;
			extent->blockCount = addedAllocBlocks;
			extent->next = NULL;
			if(lastExtent != NULL) {
				lastExtent->next = extent;
			} else {
				allocRaw->extents = extent;
			}
		}
		if(!writeExtents(allocRaw)) {
			goto done;
		}
		allocFork->totalBlocks = oldAllocBlocks + addedAllocBlocks;
		allocFork->logicalSize = newLogicalSize;
	} else {
		header->allocationFile.logicalSize = newLogicalSize;
	}

	header->totalBlocks = newBlocks;
	header->freeBlocks = (uint32_t)(oldFreeBlocks + blocksToGrow - addedAllocBlocks);

	if(!WRITE(volume->allocationFile, 0, (size_t)newLogicalSize, bitmap)) {
		fprintf(stderr, "grow: cannot write allocation bitmap\n");
		goto done;
	}

	updateVolume(volume);
	ok = TRUE;

done:
	free(zeros);
	free(bitmap);
	return ok;
}

void removeAllInFolder(HFSCatalogNodeID folderID, Volume* volume, const char* parentName) {
	CatalogRecordList* list;
	CatalogRecordList* theList;
	char fullName[1024];
	char* name;
	char* pathComponent;
	int pathLen;
	char isRoot;

	HFSPlusCatalogFolder* folder;
	theList = list = getFolderContents(folderID, volume);

	strcpy(fullName, parentName);
	pathComponent = fullName + strlen(fullName);

	isRoot = FALSE;
	if(strcmp(fullName, "/") == 0) {
		isRoot = TRUE;
	}

	while(list != NULL) {
		name = unicodeToAscii(&list->name);
		if(isRoot && (name[0] == '\0' || strncmp(name, ".HFS+ Private Directory Data", sizeof(".HFS+ Private Directory Data") - 1) == 0)) {
			free(name);
			list = list->next;
			continue;
		}

		strcpy(pathComponent, name);
		pathLen = strlen(fullName);

		if(list->record->recordType == kHFSPlusFolderRecord) {
			folder = (HFSPlusCatalogFolder*)list->record;
			fullName[pathLen] = '/';
			fullName[pathLen + 1] = '\0';
			removeAllInFolder(folder->folderID, volume, fullName);
		} else {
			printf("%s\n", fullName);
			removeFile(fullName, volume);
		}

		free(name);
		list = list->next;
	}

	releaseCatalogRecordList(theList);

	if(!isRoot) {
		*(pathComponent - 1) = '\0';
		printf("%s\n", fullName);
		removeFile(fullName, volume);
	}
}


void addAllInFolder(HFSCatalogNodeID folderID, Volume* volume, const char* parentName) {
	CatalogRecordList* list;
	CatalogRecordList* theList;
	char cwd[1024];
	char fullName[1024];
	char testBuffer[1024];
	char* pathComponent;
	int pathLen;

	char* name;

	DIR* dir;
	DIR* tmp;

	HFSCatalogNodeID cnid;

	struct dirent* ent;

	AbstractFile* file;
	HFSPlusCatalogFile* outFile;

	strcpy(fullName, parentName);
	pathComponent = fullName + strlen(fullName);

	ASSERT(getcwd(cwd, 1024) != NULL, "cannot get current working directory");

	theList = list = getFolderContents(folderID, volume);

	ASSERT((dir = opendir(cwd)) != NULL, "opendir");

	while((ent = readdir(dir)) != NULL) {
		if(ent->d_name[0] == '.' && (ent->d_name[1] == '\0' || (ent->d_name[1] == '.' && ent->d_name[2] == '\0'))) {
			continue;
		}

		strcpy(pathComponent, ent->d_name);
		pathLen = strlen(fullName);

		cnid = 0;
		list = theList;
		while(list != NULL) {
			name = unicodeToAscii(&list->name);
			if(strcmp(name, ent->d_name) == 0) {
				cnid = (list->record->recordType == kHFSPlusFolderRecord) ? (((HFSPlusCatalogFolder*)list->record)->folderID)
				: (((HFSPlusCatalogFile*)list->record)->fileID);
				free(name);
				break;
			}
			free(name);
			list = list->next;
		}

        struct stat st;
        ASSERT (lstat(ent->d_name, &st) == 0, "lstat");

        if(S_ISLNK(st.st_mode))
        {
            printf("link: %s\n", fullName);	fflush(stdout);

            io_func* io;
            HFSPlusCatalogFile* record;

            record = (HFSPlusCatalogFile*) getRecordFromPath3(fullName, volume, NULL, NULL, TRUE, FALSE, kHFSRootFolderID);

            if(!record)
            {
                newFile(fullName, volume);
                record = (HFSPlusCatalogFile*) getRecordFromPath(fullName, volume, NULL, NULL);
                if(record)
                {
                    record->permissions.fileMode |= S_IFLNK;
                    record->userInfo.fileType = kSymLinkFileType;
                    record->userInfo.fileCreator = kSymLinkCreator;
                    updateCatalog(volume, (HFSPlusCatalogRecord*) record);

                    io = openRawFile(record->fileID, &record->dataFork, (HFSPlusCatalogRecord*) record, volume);

                    char target[1024 + 1] = {'\0'};
                    int rv = readlink(ent->d_name, target, 1024);

                    printf("file link: %s %s\n", ent->d_name, target);	fflush(stdout);

                    if (rv != -1)
                    {
                        WRITE(io, 0, strlen(target), (void*) target);
                    }
                    CLOSE(io);
                }
            }


            free(record);

        }
        else if((tmp = opendir(ent->d_name)) != NULL) {
			closedir(tmp);
			printf("folder: %s\n", fullName); fflush(stdout);

			if(cnid == 0) {
				cnid = newFolder(fullName, volume);
			}

			fullName[pathLen] = '/';
			fullName[pathLen + 1] = '\0';
			ASSERT(chdir(ent->d_name) == 0, "chdir");
			addAllInFolder(cnid, volume, fullName);
			ASSERT(chdir(cwd) == 0, "chdir");
		} else {
			printf("file: %s\n", fullName);	fflush(stdout);
			if(cnid == 0) {
				cnid = newFile(fullName, volume);
			}
			file = createAbstractFileFromFile(fopen(ent->d_name, "rb"));
			ASSERT(file != NULL, "fopen");
			outFile = (HFSPlusCatalogFile*)getRecordByCNID(cnid, volume);
			writeToHFSFile(outFile, file, volume);
			file->close(file);
			free(outFile);

            /* Copy permissions from the source file */
            struct stat st;
            ASSERT (lstat(ent->d_name, &st) == 0, "lstat");
            chmodFile(fullName, (int)st.st_mode, volume);
            printf("Setting permissions to %06o for %s\n", st.st_mode, fullName);

			if(strncmp(fullName, "/Applications/", sizeof("/Applications/") - 1) == 0) {
				testBuffer[0] = '\0';
				strcpy(testBuffer, "/Applications/");
				strcat(testBuffer, ent->d_name);
				strcat(testBuffer, ".app/");
				strcat(testBuffer, ent->d_name);
				if(strcmp(testBuffer, fullName) == 0) {
					if(strcmp(ent->d_name, "Installer") == 0
					|| strcmp(ent->d_name, "BootNeuter") == 0
					) {
						printf("Giving setuid permissions to %s...\n", fullName); fflush(stdout);
						chmodFile(fullName, 04755, volume);
					} else {
						printf("Giving permissions to %s\n", fullName); fflush(stdout);
						chmodFile(fullName, 0755, volume);
					}
				}
			} else if(strncmp(fullName, "/bin/", sizeof("/bin/") - 1) == 0
				|| strncmp(fullName, "/Applications/BootNeuter.app/bin/", sizeof("/Applications/BootNeuter.app/bin/") - 1) == 0
				|| strncmp(fullName, "/sbin/", sizeof("/sbin/") - 1) == 0
				|| strncmp(fullName, "/usr/sbin/", sizeof("/usr/sbin/") - 1) == 0
				|| strncmp(fullName, "/usr/bin/", sizeof("/usr/bin/") - 1) == 0
				|| strncmp(fullName, "/usr/libexec/", sizeof("/usr/libexec/") - 1) == 0
				|| strncmp(fullName, "/usr/local/bin/", sizeof("/usr/local/bin/") - 1) == 0
				|| strncmp(fullName, "/usr/local/sbin/", sizeof("/usr/local/sbin/") - 1) == 0
				|| strncmp(fullName, "/usr/local/libexec/", sizeof("/usr/local/libexec/") - 1) == 0
				) {
				chmodFile(fullName, 0755, volume);
				printf("Giving permissions to %s\n", fullName); fflush(stdout);
			}
		}
	}

	closedir(dir);

	releaseCatalogRecordList(theList);
}

void extractAllInFolder(HFSCatalogNodeID folderID, Volume* volume) {
	CatalogRecordList* list;
	CatalogRecordList* theList;
	char cwd[1024];
	char* name;
	HFSPlusCatalogFolder* folder;
	HFSPlusCatalogFile* file;
	AbstractFile* outFile;
	struct stat status;

	ASSERT(getcwd(cwd, 1024) != NULL, "cannot get current working directory");

	theList = list = getFolderContents(folderID, volume);

	while(list != NULL) {
		name = unicodeToAscii(&list->name);
		if(strncmp(name, ".HFS+ Private Directory Data", sizeof(".HFS+ Private Directory Data") - 1) == 0 || name[0] == '\0') {
			free(name);
			list = list->next;
			continue;
		}

		if(list->record->recordType == kHFSPlusFolderRecord) {
			folder = (HFSPlusCatalogFolder*)list->record;
			printf("folder: %s\n", name);
			if(stat(name, &status) != 0) {
				ASSERT(mkdir(name, 0755) == 0, "mkdir");
			}
			ASSERT(chdir(name) == 0, "chdir");
			extractAllInFolder(folder->folderID, volume);
			ASSERT(chdir(cwd) == 0, "chdir");
		} else if(list->record->recordType == kHFSPlusFileRecord) {
			printf("file: %s\n", name);
			file = (HFSPlusCatalogFile*)list->record;
			outFile = createAbstractFileFromFile(fopen(name, "wb"));
			if(outFile != NULL) {
				writeToFile(file, outFile, volume);
				outFile->close(outFile);
			} else {
				printf("WARNING: cannot fopen %s\n", name);
			}
		}

		free(name);
		list = list->next;
	}
	releaseCatalogRecordList(theList);
}


void addall_hfs(Volume* volume, const char* dirToMerge, const char* dest) {
	HFSPlusCatalogRecord* record;
	char* name;
	char cwd[1024];
	char initPath[1024];
	int lastCharOfPath;

	ASSERT(getcwd(cwd, 1024) != NULL, "cannot get current working directory");

	if(chdir(dirToMerge) != 0) {
		printf("Cannot open that directory: %s\n", dirToMerge);
		exit(0);
	}

	record = getRecordFromPath(dest, volume, &name, NULL);
	strcpy(initPath, dest);
	lastCharOfPath = strlen(dest) - 1;
	if(dest[lastCharOfPath] != '/') {
		initPath[lastCharOfPath + 1] = '/';
		initPath[lastCharOfPath + 2] = '\0';
	}

	if(record != NULL) {
		if(record->recordType == kHFSPlusFolderRecord)
			addAllInFolder(((HFSPlusCatalogFolder*)record)->folderID, volume, initPath);
		else {
			printf("Not a folder\n");
			exit(0);
		}
	} else {
		printf("No such file or directory\n");
		exit(0);
	}

	ASSERT(chdir(cwd) == 0, "chdir");
	free(record);

}

int copyAcrossVolumes(Volume* volume1, Volume* volume2, char* path1, char* path2) {
	void* buffer;
	size_t bufferSize;
	AbstractFile* tmpFile;
	int ret;

	buffer = malloc(1);
	bufferSize = 0;
	tmpFile = createAbstractFileFromMemoryFile((void**)&buffer, &bufferSize);

	if(!silence)
	{
		printf("retrieving... "); fflush(stdout);
	}

	get_hfs(volume1, path1, tmpFile);
	tmpFile->seek(tmpFile, 0);

	if(!silence)
	{
		printf("writing (%ld)... ", (long) tmpFile->getLength(tmpFile)); fflush(stdout);
	}

	ret = add_hfs(volume2, tmpFile, path2);

	if(!silence)
	{
		printf("done\n");
	}

	free(buffer);

	return ret;
}

void displayFolder(HFSCatalogNodeID folderID, Volume* volume) {
	CatalogRecordList* list;
	CatalogRecordList* theList;
	HFSPlusCatalogFolder* folder;
	HFSPlusCatalogFile* file;
	time_t fileTime;
	struct tm *date;
	HFSPlusDecmpfs* compressData;
	size_t attrSize;

	theList = list = getFolderContents(folderID, volume);

	while(list != NULL) {
		if(list->record->recordType == kHFSPlusFolderRecord) {
			folder = (HFSPlusCatalogFolder*)list->record;
			printf("%06o ", folder->permissions.fileMode);
			printf("%3d ", folder->permissions.ownerID);
			printf("%3d ", folder->permissions.groupID);
			printf("%12d ", folder->valence);
			fileTime = APPLE_TO_UNIX_TIME(folder->contentModDate);
		} else if(list->record->recordType == kHFSPlusFileRecord) {
			file = (HFSPlusCatalogFile*)list->record;
			printf("%06o ", file->permissions.fileMode);
			printf("%3d ", file->permissions.ownerID);
			printf("%3d ", file->permissions.groupID);
			if(file->permissions.ownerFlags & UF_COMPRESSED) {
				attrSize = getAttribute(volume, file->fileID, "com.apple.decmpfs", (uint8_t**)(&compressData));
				flipHFSPlusDecmpfs(compressData);
				printf("%12" PRId64 " ", compressData->size);
				free(compressData);
			} else {
				printf("%12" PRId64 " ", file->dataFork.logicalSize);
			}
			fileTime = APPLE_TO_UNIX_TIME(file->contentModDate);
		}

		date = localtime(&fileTime);
		if(date != NULL) {
			printf("%2d/%2d/%4d %02d:%02d ", date->tm_mon + 1, date->tm_mday, date->tm_year + 1900, date->tm_hour, date->tm_min);
		} else {
			printf("                 ");
		}

		printUnicode(&list->name);
		printf("\n");

		list = list->next;
	}

	releaseCatalogRecordList(theList);
}

void displayFileLSLine(Volume* volume, HFSPlusCatalogFile* file, const char* name) {
	time_t fileTime;
	struct tm *date;
	HFSPlusDecmpfs* compressData;

	printf("%06o ", file->permissions.fileMode);
	printf("%3d ", file->permissions.ownerID);
	printf("%3d ", file->permissions.groupID);

	if(file->permissions.ownerFlags & UF_COMPRESSED) {
		getAttribute(volume, file->fileID, "com.apple.decmpfs", (uint8_t**)(&compressData));
		flipHFSPlusDecmpfs(compressData);
		printf("%12" PRId64 " ", compressData->size);
		free(compressData);
	} else {
		printf("%12" PRId64 " ", file->dataFork.logicalSize);
	}

	fileTime = APPLE_TO_UNIX_TIME(file->contentModDate);
	date = localtime(&fileTime);
	if(date != NULL) {
		printf("%2d/%2d/%4d %02d:%02d ", date->tm_mon + 1, date->tm_mday, date->tm_year + 1900, date->tm_hour, date->tm_min);
	} else {
		printf("                 ");
	}
	printf("%s\n", name);

	XAttrList* next;
	XAttrList* attrs = getAllExtendedAttributes(file->fileID, volume);
	if(attrs != NULL) {
		printf("Extended attributes\n");
		while(attrs != NULL) {
			next = attrs->next;
			printf("\t%s\n", attrs->name);
			free(attrs->name);
			free(attrs);
			attrs = next;
		}
	}
}

void hfs_ls(Volume* volume, const char* path) {
	HFSPlusCatalogRecord* record;
	char* name;

	record = getRecordFromPath(path, volume, &name, NULL);

	printf("%s: \n", name);
	if(record != NULL) {
		if(record->recordType == kHFSPlusFolderRecord)
			displayFolder(((HFSPlusCatalogFolder*)record)->folderID, volume);
		else
			displayFileLSLine(volume, (HFSPlusCatalogFile*)record, name);
	} else {
		printf("No such file or directory\n");
	}

	printf("Total filesystem size: %" PRIu64 ", free: %" PRIu64 "\n", ((uint64_t)(volume->volumeHeader->totalBlocks - volume->volumeHeader->freeBlocks)) * volume->volumeHeader->blockSize, ((uint64_t)volume->volumeHeader->freeBlocks) * volume->volumeHeader->blockSize); // cast to uint64_t to be plateform independant.

	free(record);
}

/* Tar fields are fixed-width byte arrays, not C strings. */
#define TAR_PATH_SIZE 4096

static int tarNumber(const unsigned char* field, size_t length, uint64_t* value) {
	size_t i = 0;
	*value = 0;
	if(field[0] & 0x80) {
		/* GNU base-256, positive values only. */
		if(field[0] & 0x40) return FALSE;
		*value = field[0] & 0x3f;
		for(i = 1; i < length; i++) {
			if(*value > (UINT64_MAX - field[i]) / 256) return FALSE;
			*value = *value * 256 + field[i];
		}
		return TRUE;
	}
	while(i < length && field[i] == ' ') i++;
	for(; i < length && field[i] >= '0' && field[i] <= '7'; i++) {
		if(*value > (UINT64_MAX - (field[i] - '0')) / 8) return FALSE;
		*value = *value * 8 + field[i] - '0';
	}
	for(; i < length; i++)
		if(field[i] != 0 && field[i] != ' ') return FALSE;
	return TRUE;
}

static int tarRead(AbstractFile* file, off_t offset, void* data, size_t size) {
	return file->seek(file, offset) == 0 && file->read(file, data, size) == size;
}

static void tarString(char* dest, const unsigned char* field, size_t size) {
	size_t length = 0;
	while(length < size && field[length]) length++;
	memcpy(dest, field, length);
	dest[length] = 0;
}

/* Reject traversal and oversized components; strip leading slashes like GNU tar. */
static int tarPath(char* path) {
	char* src = path;
	char* dst = path;
	while(*src) {
		char* start;
		size_t length;
		while(*src == '/') src++;
		start = src;
		while(*src && *src != '/') src++;
		length = src - start;
		if(!length || (length == 1 && start[0] == '.')) continue;
		if(length > 255 || (length == 2 && start[0] == '.' && start[1] == '.')) return FALSE;
		if(dst != path) *dst++ = '/';
		memmove(dst, start, length);
		dst += length;
	}
	*dst = 0;
	return TRUE;
}

/* Check every parent without following symlinks, including links in the image. */
static int tarParents(char* path, Volume* volume) {
	char* p;
	for(p = path; *p; p++) {
		HFSPlusCatalogRecord* record;
		if(*p != '/') continue;
		*p = 0;
		record = getRecordFromPath3(path, volume, NULL, NULL, FALSE, FALSE, kHFSRootFolderID);
		if(!record) {
			if(!newFolder(path, volume)) { *p = '/'; return FALSE; }
		} else if(record->recordType != kHFSPlusFolderRecord) {
			free(record);
			*p = '/';
			return FALSE;
		}
		free(record);
		*p = '/';
	}
	return TRUE;
}

/* Validation-pass mirror of tarParents. */
static int tarCheckParents(const char* path, Volume* volume) {
	char* copy = strdup(path);
	char* p;
	int ok = TRUE;

	if(copy == NULL) {
		return FALSE;
	}

	for(p = copy; *p; p++) {
		HFSPlusCatalogRecord* record;
		if(*p != '/') {
			continue;
		}
		*p = '\0';
		if(copy[0] != '\0') {
			record = getRecordFromPath3(copy, volume, NULL, NULL, FALSE, FALSE, kHFSRootFolderID);
			if(record != NULL) {
				if(record->recordType != kHFSPlusFolderRecord) {
					free(record);
					ok = FALSE;
					break;
				}
				free(record);
			}
		}
		*p = '/';
	}

	free(copy);
	return ok;
}

/* Unlike add_hfs, keep write/allocation errors in the checked tar API. */
static int tarWrite(Volume* volume, const char* name, FILE* data, const char* target, off_t size) {
	HFSPlusCatalogFile* record;
	io_func* io;
	unsigned char buffer[65536];
	off_t offset = 0;
	int result;
	if(!newFile(name, volume)) return FALSE;
	record = (HFSPlusCatalogFile*)getRecordFromPath3(name, volume, NULL, NULL, FALSE, FALSE, kHFSRootFolderID);
	if(!record) return FALSE;
	io = openRawFile(record->fileID, &record->dataFork, (HFSPlusCatalogRecord*)record, volume);
	if(!io) {
		free(record);
		removeFile(name, volume);
		return FALSE;
	}
	result = allocate((RawFile*)io->data, size);
	while(result && offset < size) {
		size_t count = (uint64_t)(size - offset) > sizeof(buffer) ? sizeof(buffer) : (size_t)(size - offset);
		if(data) {
			result = fread(buffer, 1, count, data) == count;
		} else {
			memcpy(buffer, target + offset, count);
		}
		if(result) result = WRITE(io, offset, count, buffer);
		offset += count;
	}
	CLOSE(io);
	free(record);
	if(!result) removeFile(name, volume);
	return result;
}

static int tarExtract(Volume* volume, char* name, const char* target, char type,
		uint64_t mode, uint64_t uid, uint64_t gid, uint64_t mtime, FILE* data, off_t size) {
	HFSPlusCatalogRecord* record;
	HFSPlusBSDInfo* permissions;
	int exists;
	if(!tarParents(name, volume)) return FALSE;
	record = getRecordFromPath3(name, volume, NULL, NULL, FALSE, FALSE, kHFSRootFolderID);
	exists = record != NULL;
	if(record && (record->recordType == kHFSPlusFolderRecord || type == '5')) {
		int compatible = record->recordType == kHFSPlusFolderRecord && type == '5';
		if(!compatible) { free(record); return FALSE; }
	}
	if(type != '5') {
		uint64_t blockSize = volume->volumeHeader->blockSize;
		uint64_t available = volume->volumeHeader->freeBlocks;
		if(type == '2') size = (off_t)strlen(target);
		if(record && record->recordType == kHFSPlusFileRecord) {
			available += ((HFSPlusCatalogFile*)record)->dataFork.totalBlocks;
			available += ((HFSPlusCatalogFile*)record)->resourceFork.totalBlocks;
		}
		if(size < 0 || !blockSize || (uint64_t)size / blockSize + ((uint64_t)size % blockSize != 0) > available) {
			free(record);
			return FALSE;
		}
	}
	free(record);
	if(type == '5') {
		if(!exists && !newFolder(name, volume)) return FALSE;
	} else {
		if(exists && !removeFile(name, volume)) return FALSE;
		if(!tarWrite(volume, name, data, target, size)) return FALSE;
	}
	record = getRecordFromPath3(name, volume, NULL, NULL, FALSE, FALSE, kHFSRootFolderID);
	if(!record) return FALSE;
	if(record->recordType == kHFSPlusFolderRecord) {
		permissions = &((HFSPlusCatalogFolder*)record)->permissions;
		((HFSPlusCatalogFolder*)record)->contentModDate = (uint32_t)UNIX_TO_APPLE_TIME(mtime);
	} else if(record->recordType == kHFSPlusFileRecord) {
		HFSPlusCatalogFile* file = (HFSPlusCatalogFile*)record;
		permissions = &file->permissions;
		file->contentModDate = (uint32_t)UNIX_TO_APPLE_TIME(mtime);
		if(type == '2') {
			permissions->fileMode = S_IFLNK;
			file->userInfo.fileType = kSymLinkFileType;
			file->userInfo.fileCreator = kSymLinkCreator;
		}
	} else { free(record); return FALSE; }
	/* Updating the record directly also handles dangling links and never chmods their targets. */
	permissions->fileMode = (permissions->fileMode & S_IFMT) | (mode & 07777);
	permissions->ownerID = uid;
	permissions->groupID = gid;
	{
		int result = updateCatalog(volume, record);
		free(record);
		return result;
	}
}

/* PAX x/g headers. Keywords we do not model are ignored, as GNU tar does. */
typedef struct {
	int havePath, haveLinkpath, haveSize, haveUid, haveGid, haveMtime;
	char path[TAR_PATH_SIZE];
	char linkpath[1024];
	uint64_t size;
	uint32_t uid, gid;
	uint64_t mtime;
} TarPaxFields;

static int tarPaxUnsigned(const unsigned char* value, size_t length, uint64_t* out) {
	size_t i;
	uint64_t v = 0;

	if(length == 0) return FALSE;
	for(i = 0; i < length; i++) {
		if(value[i] < '0' || value[i] > '9') return FALSE;
		if(v > (UINT64_MAX - 9) / 10) return FALSE;
		v = v * 10 + (uint64_t)(value[i] - '0');
	}
	*out = v;
	return TRUE;
}

static int tarPaxTime(const unsigned char* value, size_t length, uint64_t* out) {
	size_t i = 0, digits = 0;
	uint64_t v = 0;

	if(length == 0) return FALSE;
	if(value[0] == '+') i = 1;
	while(i < length && value[i] >= '0' && value[i] <= '9') {
		if(v > (UINT64_MAX - 9) / 10) return FALSE;
		v = v * 10 + (uint64_t)(value[i] - '0');
		i++;
		digits++;
	}
	if(digits == 0) return FALSE;
	if(i < length) {
		if(value[i] != '.' || i + 1 >= length) return FALSE;
		i++;
		while(i < length) {
			if(value[i] < '0' || value[i] > '9') return FALSE;
			i++;
		}
	}
	*out = v;
	return TRUE;
}

static int tarPaxKey(const unsigned char* body, size_t keyLength, const char* key) {
	size_t length = strlen(key);
	return keyLength == length && memcmp(body, key, length) == 0;
}

static int tarPaxApply(TarPaxFields* f, const unsigned char* data, size_t length) {
	size_t pos = 0;

	while(pos < length) {
		size_t start = pos, digits = 0, end, bodyLength, keyLength, valueLength;
		uint64_t recordLength = 0;
		const unsigned char *body, *eq, *value;

		while(pos < length && data[pos] >= '0' && data[pos] <= '9') {
			if(recordLength > (UINT64_MAX - 9) / 10) return FALSE;
			recordLength = recordLength * 10 + (uint64_t)(data[pos] - '0');
			pos++;
			digits++;
		}
		if(digits == 0 || pos >= length || data[pos] != ' ') return FALSE;
		if(recordLength < (uint64_t)digits + 2 || recordLength > (uint64_t)(length - start)) return FALSE;
		end = start + (size_t)recordLength;
		if(data[end - 1] != '\n') return FALSE;
		body = data + pos + 1;
		bodyLength = end - 1 - (pos + 1);
		eq = memchr(body, '=', bodyLength);
		if(eq == NULL) return FALSE;
		keyLength = (size_t)(eq - body);
		value = eq + 1;
		valueLength = bodyLength - keyLength - 1;
		if(keyLength == 0) return FALSE;

		if(tarPaxKey(body, keyLength, "path")) {
			if(valueLength == 0) {
				f->havePath = 0;
			} else {
				if(valueLength >= sizeof(f->path)) return FALSE;
				memcpy(f->path, value, valueLength);
				f->path[valueLength] = '\0';
				f->havePath = 1;
			}
		} else if(tarPaxKey(body, keyLength, "linkpath")) {
			if(valueLength == 0) {
				f->haveLinkpath = 0;
			} else {
				if(valueLength >= sizeof(f->linkpath)) return FALSE;
				memcpy(f->linkpath, value, valueLength);
				f->linkpath[valueLength] = '\0';
				f->haveLinkpath = 1;
			}
		} else if(tarPaxKey(body, keyLength, "size")) {
			uint64_t v;
			if(valueLength == 0) f->haveSize = 0;
			else if(tarPaxUnsigned(value, valueLength, &v)) { f->size = v; f->haveSize = 1; }
		} else if(tarPaxKey(body, keyLength, "uid")) {
			uint64_t v;
			if(valueLength == 0) f->haveUid = 0;
			else if(tarPaxUnsigned(value, valueLength, &v) && v <= UINT32_MAX) { f->uid = (uint32_t)v; f->haveUid = 1; }
		} else if(tarPaxKey(body, keyLength, "gid")) {
			uint64_t v;
			if(valueLength == 0) f->haveGid = 0;
			else if(tarPaxUnsigned(value, valueLength, &v) && v <= UINT32_MAX) { f->gid = (uint32_t)v; f->haveGid = 1; }
		} else if(tarPaxKey(body, keyLength, "mtime")) {
			uint64_t v;
			if(valueLength == 0) f->haveMtime = 0;
			else if(tarPaxTime(value, valueLength, &v) && v <= 0x7FFFFFFF) { f->mtime = v; f->haveMtime = 1; }
		}
		pos = end;
	}
	return TRUE;
}

/* First pass validates the whole archive before any image changes. The second
 * stages each regular file on disk before replacing an existing catalog entry. */
static int tarPass(Volume* volume, AbstractFile* tarFile, int extract) {
	off_t length = tarFile->getLength(tarFile);
	uint64_t offset = 0;
	uint64_t needed = 0;
	uint64_t credit = 0;
	uint32_t blockSize;
	char longName[TAR_PATH_SIZE] = {0};
	char longLink[1024] = {0};
	int haveName = FALSE, haveLink = FALSE;
	int sawEntry = FALSE;
	TarPaxFields paxGlobal, paxPending;
	if(length < 0) return FALSE;
	memset(&paxGlobal, 0, sizeof(paxGlobal));
	memset(&paxPending, 0, sizeof(paxPending));
	blockSize = volume->volumeHeader->blockSize;
	while(offset < (uint64_t)length) {
		unsigned char block[512];
		unsigned char buffer[65536];
		char name[TAR_PATH_SIZE], target[1024];
		uint64_t size, mode, uid, gid, mtime, checksum, padded, pos;
		unsigned int sum = 0;
		int signedSum = 0;
		size_t i;
		char type;
		FILE* staging = NULL;
		if((uint64_t)length - offset < 512 || !tarRead(tarFile, (off_t)offset, block, 512)) return FALSE;
		for(i = 0; i < 512 && !block[i]; i++) { }
		if(i == 512) {
			if(haveName || haveLink) return FALSE;
			/* Like GNU tar, stop at the first zero block and ignore what follows. */
			if(!extract && needed > credit &&
			   needed - credit > volume->volumeHeader->freeBlocks) {
				/* Catalog and B-tree growth is not counted. */
				fprintf(stderr, "untar: archive needs %" PRIu64 " blocks; volume has %u free"
					" (grow the volume first if the contents do not replace existing files)\n",
					needed - credit, volume->volumeHeader->freeBlocks);
				return FALSE;
			}
			return TRUE;
		}
		if(!tarNumber(block + 148, 8, &checksum)) return FALSE;
		for(i = 0; i < 512; i++) {
			unsigned char c = i >= 148 && i < 156 ? ' ' : block[i];
			sum += c;
			signedSum += (signed char)c;
		}
		if(checksum != sum && (signedSum < 0 || checksum != (uint64_t)signedSum)) return FALSE;
		if(!tarNumber(block + 124, 12, &size) ||
		   !tarNumber(block + 100, 8, &mode) || mode > 07777 ||
		   !tarNumber(block + 108, 8, &uid) || uid > UINT32_MAX ||
		   !tarNumber(block + 116, 8, &gid) || gid > UINT32_MAX ||
		   !tarNumber(block + 136, 12, &mtime) || mtime > 0x7FFFFFFF) return FALSE;
		type = block[156] ? block[156] : '0';
		if(type == 'x' || type == 'g') {
			unsigned char* paxData;
			if(size > 16U * 1024U * 1024U || size > (uint64_t)length - offset - 512) return FALSE;
			padded = size + ((512 - size % 512) % 512);
			if(padded < size || padded > (uint64_t)length - offset - 512) return FALSE;
			paxData = (unsigned char*)malloc(size ? (size_t)size : 1);
			if(paxData == NULL) return FALSE;
			if(!tarRead(tarFile, (off_t)(offset + 512), paxData, (size_t)size) ||
			   !tarPaxApply(type == 'g' ? &paxGlobal : &paxPending, paxData, (size_t)size)) {
				free(paxData);
				return FALSE;
			}
			free(paxData);
			offset += 512 + padded;
			continue;
		}
		if(type == 'L' || type == 'K') {
			char* dest = type == 'L' ? longName : longLink;
			size_t capacity = type == 'L' ? sizeof(longName) : sizeof(longLink);
			if(size > (uint64_t)length - offset - 512) return FALSE;
			padded = size + ((512 - size % 512) % 512);
			if(padded < size || padded > (uint64_t)length - offset - 512) return FALSE;
			if(!size || size > capacity || (type == 'L' ? haveName : haveLink)) return FALSE;
			if(!tarRead(tarFile, (off_t)(offset + 512), dest, (size_t)size) || dest[size - 1] != 0 ||
			   memchr(dest, 0, (size_t)size - 1)) return FALSE;
			if(type == 'L') haveName = TRUE; else haveLink = TRUE;
			offset += 512 + padded;
			continue;
		}
		/* Fail explicitly for hardlinks, sparse files and special files. */
		if(type != '0' && type != '2' && type != '5') return FALSE;
		/* PAX overrides: per-entry x wins over global g. */
		if(paxGlobal.haveSize) size = paxGlobal.size;
		if(paxPending.haveSize) size = paxPending.size;
		if(paxGlobal.haveUid) uid = paxGlobal.uid;
		if(paxPending.haveUid) uid = paxPending.uid;
		if(paxGlobal.haveGid) gid = paxGlobal.gid;
		if(paxPending.haveGid) gid = paxPending.gid;
		if(paxGlobal.haveMtime) mtime = paxGlobal.mtime;
		if(paxPending.haveMtime) mtime = paxPending.mtime;
		if(size > (uint64_t)length - offset - 512) return FALSE;
		padded = size + ((512 - size % 512) % 512);
		if(padded < size || padded > (uint64_t)length - offset - 512) return FALSE;
		if(type != '0' && size) return FALSE;
		if(haveLink && type != '2') return FALSE;
		tarString(name, block, 100);
		if(!haveName && !memcmp(block + 257, "ustar\0", 6) && block[345]) {
			char prefix[156], base[101];
			tarString(prefix, block + 345, 155);
			tarString(base, block, 100);
			snprintf(name, sizeof(name), "%s/%s", prefix, base);
		} else if(haveName) {
			strcpy(name, longName);
		}
		tarString(target, block + 157, 100);
		if(haveLink) strcpy(target, longLink);
		if(paxGlobal.havePath) strcpy(name, paxGlobal.path);
		if(paxPending.havePath) strcpy(name, paxPending.path);
		if(paxGlobal.haveLinkpath) strcpy(target, paxGlobal.linkpath);
		if(paxPending.haveLinkpath) strcpy(target, paxPending.linkpath);
		haveName = haveLink = FALSE;
		memset(&paxPending, 0, sizeof(paxPending));
		sawEntry = TRUE;
		if(!name[0] || !tarPath(name) || (!name[0] && type != '5') ||
		   (type == '2' && !target[0])) return FALSE;
		if(!extract) {
			HFSPlusCatalogRecord* existing;
			if(!tarCheckParents(name, volume)) {
				fprintf(stderr, "untar: a parent of %s exists and is not a folder\n", name);
				return FALSE;
			}
			existing = getRecordFromPath3(name, volume, NULL, NULL, FALSE, FALSE, kHFSRootFolderID);
			if(existing != NULL) {
				int compatible = (existing->recordType == kHFSPlusFolderRecord) == (type == '5');
				if(!compatible) {
					fprintf(stderr, "untar: %s exists with a different type\n", name);
					free(existing);
					return FALSE;
				}
				if(existing->recordType == kHFSPlusFileRecord && (type == '0' || type == '2')) {
					HFSPlusCatalogFile* file = (HFSPlusCatalogFile*)existing;
					credit += (uint64_t)file->dataFork.totalBlocks + file->resourceFork.totalBlocks;
				}
				free(existing);
			}
			if(blockSize != 0) {
				uint64_t footprint = (type == '2') ? strlen(target) : ((type == '0') ? size : 0);
				needed += (footprint + blockSize - 1) / blockSize;
			}
		}
		if(extract && type == '0') {
			staging = tmpfile();
			if(!staging) return FALSE;
		}
		for(pos = 0; pos < size;) {
			size_t count = size - pos > sizeof(buffer) ? sizeof(buffer) : (size_t)(size - pos);
			if(!tarRead(tarFile, (off_t)(offset + 512 + pos), buffer, count) ||
			   (staging && fwrite(buffer, 1, count, staging) != count)) {
				if(staging) fclose(staging);
				return FALSE;
			}
			pos += count;
		}
		if(staging && (fflush(staging) || fseeko(staging, 0, SEEK_SET))) {
			fclose(staging);
			return FALSE;
		}
		if(extract && name[0] && !tarExtract(volume, name, target, type, mode, uid, gid, mtime, staging, (off_t)size)) {
			fprintf(stderr, "untar: cannot extract %s\n", name);
			if(staging) fclose(staging);
			return FALSE;
		}
		if(staging) fclose(staging);
		offset += 512 + padded;
	}
	return sawEntry; /* Tolerate EOF after complete entries, like GNU tar. */
}

int hfs_untar_checked(Volume* volume, AbstractFile* tarFile) {
	if(!volume || !tarFile || !tarFile->getLength || !tarFile->read || !tarFile->seek ||
	   !tarPass(volume, tarFile, FALSE)) {
		fprintf(stderr, "untar: invalid, truncated, or unsupported archive\n");
		return FALSE;
	}
	if(!tarPass(volume, tarFile, TRUE)) {
		fprintf(stderr, "untar: extraction failed\n");
		return FALSE;
	}
	return TRUE;
}

void hfs_untar(Volume* volume, AbstractFile* tarFile) {
	(void)hfs_untar_checked(volume, tarFile);
}


static int tarPutNumber(char* field, size_t len, uint64_t value) {
	uint64_t capacity = 1;
	size_t i;

	for(i = 1; i < len; i++) {
		capacity *= 8;
	}

	if(value < capacity) {
		char* p = field + len - 1;
		*p = '\0';
		do {
			*--p = (char)('0' + (value % 8));
			value /= 8;
		} while(value);
		while(p > field) {
			*--p = '0';
		}
	} else {
		/* GNU base-256, positive values only, as read by tarNumber. */
		if(len < 2 || value >= (UINT64_C(1) << (8 * (len - 1) + 6))) {
			return FALSE;
		}
		field[0] = (char)(0x80 | ((value >> (8 * (len - 1))) & 0x3F));
		for(i = 1; i < len; i++) {
			field[i] = (char)((value >> (8 * (len - 1 - i))) & 0xFF);
		}
	}
	return TRUE;
}

static void tarFinishHeader(unsigned char block[512]) {
	unsigned int sum = 0;
	size_t i;

	memset(block + 148, ' ', 8);
	for(i = 0; i < 512; i++) {
		sum += block[i];
	}
	/* six octal digits, then NUL and space, like GNU tar writes */
	block[148] = '0' + (char)((sum >> 15) & 7);
	block[149] = '0' + (char)((sum >> 12) & 7);
	block[150] = '0' + (char)((sum >> 9) & 7);
	block[151] = '0' + (char)((sum >> 6) & 7);
	block[152] = '0' + (char)((sum >> 3) & 7);
	block[153] = '0' + (char)(sum & 7);
	block[154] = '\0';
	block[155] = ' ';
}

static int tarWriteHeaderBlock(AbstractFile* out, const char* name, uint64_t mode, uint32_t uid, uint32_t gid,
	uint64_t size, uint64_t mtime, char type, const char* linkname) {
	unsigned char block[512];
	size_t length;

	memset(block, 0, sizeof(block));

	length = strlen(name);
	if(length > 99) {
		/* The preceding GNU long-name entry carries the full name. */
		length = 99;
	}
	memcpy(block, name, length);

	if(!tarPutNumber((char*)block + 100, 8, mode & 07777) ||
	   !tarPutNumber((char*)block + 108, 8, uid) ||
	   !tarPutNumber((char*)block + 116, 8, gid) ||
	   !tarPutNumber((char*)block + 124, 12, size) ||
	   !tarPutNumber((char*)block + 136, 12, mtime)) {
		return FALSE;
	}

	block[156] = (unsigned char)type;
	if(linkname != NULL) {
		length = strlen(linkname);
		if(length > 99) {
			/* The preceding GNU long-link entry carries the full target. */
			length = 99;
		}
		memcpy(block + 157, linkname, length);
	}

	memcpy(block + 257, "ustar", 6);
	memcpy(block + 263, "00", 2);

	tarFinishHeader(block);
	return out->write(out, block, 512) == 512;
}

/* The size counts the trailing NUL, as tarPass requires. */
static int tarWriteLongEntry(AbstractFile* out, char type, const char* value) {
	size_t size = strlen(value) + 1;
	unsigned char block[512];
	unsigned char pad[512];
	size_t padded;

	memset(block, 0, sizeof(block));
	memcpy(block, "././@LongLink", sizeof("././@LongLink") - 1);
	if(!tarPutNumber((char*)block + 100, 8, 0644) ||
	   !tarPutNumber((char*)block + 124, 12, (uint64_t)size)) {
		return FALSE;
	}
	block[156] = (unsigned char)type;
	memcpy(block + 257, "ustar", 6);
	memcpy(block + 263, "00", 2);
	tarFinishHeader(block);
	if(out->write(out, block, 512) != 512) {
		return FALSE;
	}

	memset(pad, 0, sizeof(pad));
	memcpy(pad, value, size - 1);
	padded = (size + 511) & ~((size_t)512 - 1);
	return out->write(out, pad, padded) == padded;
}

static int tarEntry(AbstractFile* out, const char* name, uint64_t mode, uint32_t uid, uint32_t gid,
	uint64_t size, uint64_t mtime, char type, const char* linkname) {
	if(strlen(name) > 99 && !tarWriteLongEntry(out, 'L', name)) {
		return FALSE;
	}
	if(linkname != NULL && strlen(linkname) > 99 && !tarWriteLongEntry(out, 'K', linkname)) {
		return FALSE;
	}
	return tarWriteHeaderBlock(out, name, mode, uid, gid, size, mtime, type, linkname);
}

static uint64_t tarFileSize(Volume* volume, HFSPlusCatalogFile* file) {
	if(file->permissions.ownerFlags & UF_COMPRESSED) {
		HFSPlusDecmpfs* decmpfs;
		uint64_t size;
		size_t attrSize = getAttribute(volume, file->fileID, "com.apple.decmpfs", (uint8_t**)(&decmpfs));
		if(attrSize < sizeof(HFSPlusDecmpfs)) {
			return 0;
		}
		flipHFSPlusDecmpfs(decmpfs);
		size = decmpfs->size;
		free(decmpfs);
		return size;
	}
	return file->dataFork.logicalSize;
}

static int tarFileContent(Volume* volume, HFSPlusCatalogFile* file, uint64_t logicalSize, AbstractFile* out) {
	io_func* io;
	unsigned char* buffer;
	uint64_t position = 0;
	int ok = TRUE;
	static const unsigned char zero[512];

	if(logicalSize == 0) {
		return TRUE;
	}

	if(file->permissions.ownerFlags & UF_COMPRESSED) {
		io = openHFSPlusCompressed(volume, file);
	} else {
		io = openRawFile(file->fileID, &file->dataFork, (HFSPlusCatalogRecord*)file, volume);
	}
	if(io == NULL) {
		return FALSE;
	}

	buffer = (unsigned char*) malloc(BUFSIZE);
	if(buffer == NULL) {
		CLOSE(io);
		return FALSE;
	}

	while(position < logicalSize) {
		size_t chunk = (logicalSize - position) > BUFSIZE ? BUFSIZE : (size_t)(logicalSize - position);
		if(!READ(io, (off_t)position, chunk, buffer) || out->write(out, buffer, chunk) != chunk) {
			ok = FALSE;
			break;
		}
		position += chunk;
	}
	CLOSE(io);
	free(buffer);

	if(ok && (logicalSize % 512) != 0) {
		size_t pad = 512 - (logicalSize % 512);
		if(out->write(out, zero, pad) != pad) {
			ok = FALSE;
		}
	}
	return ok;
}

static int tarSymlinkTarget(Volume* volume, HFSPlusCatalogFile* file, char* target, size_t capacity) {
	io_func* io;
	uint64_t size = file->dataFork.logicalSize;
	int ok;

	if(size == 0 || size >= capacity) {
		return FALSE;
	}

	io = openRawFile(file->fileID, &file->dataFork, (HFSPlusCatalogRecord*)file, volume);
	if(io == NULL) {
		return FALSE;
	}
	ok = READ(io, 0, (size_t)size, target);
	CLOSE(io);

	if(ok) {
		target[size] = '\0';
		if(strlen(target) != size) {
			return FALSE;
		}
	}
	return ok;
}

static int tarWalkFolder(Volume* volume, HFSCatalogNodeID folderID, const char* prefix, AbstractFile* out);

static int tarWalkEntry(Volume* volume, CatalogRecordList* list, const char* prefix, const char* name, AbstractFile* out) {
	size_t length = strlen(prefix) + strlen(name) + 2;
	char* entry = (char*) malloc(length);
	int ok;

	if(entry == NULL) {
		return FALSE;
	}
	if(prefix[0] != '\0') {
		sprintf(entry, "%s/%s", prefix, name);
	} else {
		strcpy(entry, name);
	}

	if(list->record->recordType == kHFSPlusFolderRecord) {
		HFSPlusCatalogFolder* folder = (HFSPlusCatalogFolder*)list->record;
		ok = tarEntry(out, entry, folder->permissions.fileMode, folder->permissions.ownerID, folder->permissions.groupID,
			0, APPLE_TO_UNIX_TIME(folder->contentModDate), '5', NULL);
		if(ok) {
			ok = tarWalkFolder(volume, folder->folderID, entry, out);
		}
	} else if(list->record->recordType == kHFSPlusFileRecord) {
		HFSPlusCatalogFile* file = (HFSPlusCatalogFile*)list->record;
		if((file->permissions.fileMode & S_IFMT) == S_IFLNK) {
			char target[1024];
			ok = tarSymlinkTarget(volume, file, target, sizeof(target));
			if(ok) {
				ok = tarEntry(out, entry, file->permissions.fileMode, file->permissions.ownerID, file->permissions.groupID,
					0, APPLE_TO_UNIX_TIME(file->contentModDate), '2', target);
			} else {
				fprintf(stderr, "tar: cannot read symlink %s\n", entry);
			}
		} else {
			uint64_t size = tarFileSize(volume, file);
			ok = tarEntry(out, entry, file->permissions.fileMode, file->permissions.ownerID, file->permissions.groupID,
				size, APPLE_TO_UNIX_TIME(file->contentModDate), '0', NULL);
			if(ok) {
				ok = tarFileContent(volume, file, size, out);
			}
		}
	} else {
		ok = TRUE;
	}

	free(entry);
	return ok;
}

static int tarNameIsAscii(const HFSUniStr255* name) {
	uint16_t i;
	for(i = 0; i < name->length; i++) {
		if(name->unicode[i] > 0x7F) return FALSE;
	}
	return TRUE;
}

static int tarWalkFolder(Volume* volume, HFSCatalogNodeID folderID, const char* prefix, AbstractFile* out) {
	CatalogRecordList* list;
	CatalogRecordList* theList;
	int ok = TRUE;

	theList = list = getFolderContents(folderID, volume);

	while(list != NULL && ok) {
		char* name = unicodeToAscii(&list->name);
		if(!tarNameIsAscii(&list->name)) {
			fprintf(stderr, "tar: warning: non-ASCII name stored lossily under %s/: %s\n", prefix[0] ? prefix : "", name);
		}
		if(name[0] == '\0' || strncmp(name, ".HFS+ Private Directory Data", sizeof(".HFS+ Private Directory Data") - 1) == 0) {
			free(name);
			list = list->next;
			continue;
		}
		ok = tarWalkEntry(volume, list, prefix, name, out);
		free(name);
		list = list->next;
	}

	releaseCatalogRecordList(theList);
	return ok;
}

int hfs_tar_checked(Volume* volume, const char* path, AbstractFile* output) {
	HFSPlusCatalogRecord* record;
	char prefix[1024];
	const char* src;
	char* dst;
	int isRoot;
	static const unsigned char end[1024];
	int ok;

	if(!volume || !output || !output->write) {
		return FALSE;
	}

	src = path;
	while(*src == '/') {
		src++;
	}
	dst = prefix;
	while(*src != '\0' && (size_t)(dst - prefix) < (sizeof(prefix) - 1)) {
		*dst++ = *src++;
	}
	*dst = '\0';
	while(dst > prefix && dst[-1] == '/') {
		*--dst = '\0';
	}
	isRoot = (prefix[0] == '\0');

	record = getRecordFromPath(path, volume, NULL, NULL);
	if(record == NULL) {
		fprintf(stderr, "tar: no such file or directory: %s\n", path);
		return FALSE;
	}

	if(record->recordType == kHFSPlusFolderRecord) {
		HFSPlusCatalogFolder* folder = (HFSPlusCatalogFolder*)record;
		if(!isRoot) {
			ok = tarEntry(output, prefix, folder->permissions.fileMode, folder->permissions.ownerID,
				folder->permissions.groupID, 0, APPLE_TO_UNIX_TIME(folder->contentModDate), '5', NULL);
		} else {
			ok = TRUE;
		}
		if(ok) {
			ok = tarWalkFolder(volume, folder->folderID, prefix, output);
		}
	} else if(record->recordType == kHFSPlusFileRecord) {
		HFSPlusCatalogFile* file = (HFSPlusCatalogFile*)record;
		if(isRoot) {
			fprintf(stderr, "tar: empty entry name\n");
			ok = FALSE;
		} else if((file->permissions.fileMode & S_IFMT) == S_IFLNK) {
			char target[1024];
			ok = tarSymlinkTarget(volume, file, target, sizeof(target));
			if(ok) {
				ok = tarEntry(output, prefix, file->permissions.fileMode, file->permissions.ownerID,
					file->permissions.groupID, 0, APPLE_TO_UNIX_TIME(file->contentModDate), '2', target);
			}
		} else {
			uint64_t size = tarFileSize(volume, file);
			ok = tarEntry(output, prefix, file->permissions.fileMode, file->permissions.ownerID,
				file->permissions.groupID, size, APPLE_TO_UNIX_TIME(file->contentModDate), '0', NULL);
			if(ok) {
				ok = tarFileContent(volume, file, size, output);
			}
		}
	} else {
		fprintf(stderr, "tar: not a file or folder\n");
		ok = FALSE;
	}

	free(record);

	if(ok && output->write(output, end, sizeof(end)) != sizeof(end)) {
		ok = FALSE;
	}
	if(!ok) {
		fprintf(stderr, "tar: failed\n");
	}
	return ok;
}
