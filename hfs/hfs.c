#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <unistd.h>
#include <hfs/hfsplus.h>
#include <dirent.h>
#include <zlib.h>

#include <hfs/hfslib.h>
#include "abstractfile.h"
#include <inttypes.h>
#include <iconv.h>
#include "manifest.h"
#include "format.h"
#include "verify.h"
#include "image.h"

int hfs_fit_command(int argc, const char **argv);

char endianness;

static int cmd_volname(Volume* volume) {
	HFSPlusCatalogKey key = {0};
	HFSPlusCatalogThread* thread;
	int exact = 0;
	char buffer[sizeof(thread->nodeName.unicode) * 2 + 1];
	char *input, *output = buffer;
	size_t inputSize, outputSize = sizeof(buffer) - 1;
	iconv_t codec;

	key.parentID = kHFSRootFolderID;
	key.keyLength = sizeof(key.parentID) + sizeof(key.nodeName.length);
	thread = search(volume->catalogTree, (BTKey*)&key, &exact, NULL, NULL);
	if(!thread || !exact || thread->recordType != kHFSPlusFolderThreadRecord ||
	   thread->parentID != kHFSRootParentID || thread->nodeName.length > 255) {
		fprintf(stderr, "volname: invalid root folder thread\n");
		free(thread);
		return 1;
	}

	input = (char*)thread->nodeName.unicode;
	inputSize = thread->nodeName.length * 2;
	codec = iconv_open("UTF-8", endianness == IS_LITTLE_ENDIAN ? "UTF-16LE" : "UTF-16BE");
	if(codec == (iconv_t)-1) {
		fprintf(stderr, "volname: cannot initialize UTF-8 conversion\n");
		free(thread);
		return 1;
	}
	if(iconv(codec, &input, &inputSize, &output, &outputSize) == (size_t)-1) {
		fprintf(stderr, "volname: invalid UTF-16 volume name\n");
		iconv_close(codec);
		free(thread);
		return 1;
	}
	iconv_close(codec);
	free(thread);
	*output = '\n';
	if(fwrite(buffer, 1, output - buffer + 1, stdout) != (size_t)(output - buffer + 1) ||
	   fflush(stdout) == EOF) {
		fprintf(stderr, "volname: cannot write volume name\n");
		return 1;
	}
	return 0;
}


void cmd_ls(Volume* volume, int argc, const char *argv[]) {
	if(argc > 1)
		hfs_ls(volume, argv[1]);
	else
		hfs_ls(volume, "/");
}

void cmd_cat(Volume* volume, int argc, const char *argv[]) {
	HFSPlusCatalogRecord* record;
	AbstractFile* stdoutFile;

	record = getRecordFromPath(argv[1], volume, NULL, NULL);

	stdoutFile = createAbstractFileFromFile(stdout);

	if(record != NULL) {
		if(record->recordType == kHFSPlusFileRecord)
			writeToFile((HFSPlusCatalogFile*)record, stdoutFile, volume);
		else
			printf("Not a file\n");
	} else {
		printf("No such file or directory\n");
	}

	free(record);
	free(stdoutFile);
}

void cmd_extract(Volume* volume, int argc, const char *argv[]) {
	HFSPlusCatalogRecord* record;
	AbstractFile *outFile;

	if(argc < 3) {
		printf("Not enough arguments\n");
		return;
	}

	outFile = createAbstractFileFromFile(fopen(argv[2], "wb"));

	if(outFile == NULL) {
		printf("cannot create file\n");
		return;
	}

	record = getRecordFromPath(argv[1], volume, NULL, NULL);

	if(record != NULL) {
		if(record->recordType == kHFSPlusFileRecord)
			writeToFile((HFSPlusCatalogFile*)record, outFile, volume);
		else
			printf("Not a file\n");
	} else {
		printf("No such file or directory\n");
	}

	outFile->close(outFile);
	free(record);
}

void cmd_mv(Volume* volume, int argc, const char *argv[]) {
	if(argc > 2) {
		move(argv[1], argv[2], volume);
	} else {
		printf("Not enough arguments\n");
	}
}

void cmd_symlink(Volume* volume, int argc, const char *argv[]) {
	if(argc > 2) {
		makeSymlink(argv[1], argv[2], volume);
	} else {
		printf("Not enough arguments\n");
	}
}

void cmd_mkdir(Volume* volume, int argc, const char *argv[]) {
	if(argc > 1) {
		newFolder(argv[1], volume);
	} else {
		printf("Not enough arguments\n");
	}
}

void cmd_add(Volume* volume, int argc, const char *argv[]) {
	AbstractFile *inFile;

	if(argc < 3) {
		printf("Not enough arguments\n");
		return;
	}

	inFile = createAbstractFileFromFile(fopen(argv[1], "rb"));

	if(inFile == NULL) {
		printf("file to add not found\n");
		return;
	}

	add_hfs(volume, inFile, argv[2]);
}

/* Gzip-backed AbstractFile shared by untar (reading) and tar (writing).
 * The checked tar reader reads mostly sequentially, so gzseek suffices:
 * one counting pass for the decompressed length, then forward seeks.
 * The writer side only writes. */
static size_t gzFileReadWrapper(AbstractFile* file, void* data, size_t len) {
	gzFile gz = (gzFile)file->data;
	size_t done = 0;

	while(done < len) {
		unsigned int want = (len - done > 0x40000000) ? 0x40000000 : (unsigned int)(len - done);
		int got = gzread(gz, (char*)data + done, want);
		if(got <= 0) {
			break;
		}
		done += (size_t)got;
	}
	return done;
}

static size_t gzFileWriteWrapper(AbstractFile* file, const void* data, size_t len) {
	gzFile gz = (gzFile)file->data;
	size_t done = 0;

	while(done < len) {
		unsigned int want = (len - done > 0x40000000) ? 0x40000000 : (unsigned int)(len - done);
		int put = gzwrite(gz, (const char*)data + done, want);
		if(put <= 0) {
			break;
		}
		done += (size_t)put;
	}
	return done;
}

static int gzFileSeekWrapper(AbstractFile* file, off_t offset) {
	return gzseek((gzFile)file->data, offset, SEEK_SET) < 0 ? -1 : 0;
}

static off_t gzFileTellWrapper(AbstractFile* file) {
	return gztell((gzFile)file->data);
}

static off_t gzFileGetLengthWrapper(AbstractFile* file) {
	/* gzseek(SEEK_END) is not portable across zlib builds (observed
	 * returning -1), so count through the stream instead. The checked
	 * reader only ever needs the total decompressed size once. */
	gzFile gz = (gzFile)file->data;
	unsigned char sink[65536];
	off_t pos = gzseek(gz, 0, SEEK_CUR);
	off_t total = 0;
	int got;

	if(pos < 0 || gzseek(gz, 0, SEEK_SET) < 0) {
		return -1;
	}
	while((got = gzread(gz, sink, sizeof(sink))) > 0) {
		total += got;
	}
	if(got < 0 || gzseek(gz, pos, SEEK_SET) < 0) {
		return -1;
	}
	return total;
}

static void gzFileCloseWrapper(AbstractFile* file) {
	gzclose((gzFile)file->data);
	free(file);
}

static AbstractFile* createAbstractFileFromGzFile(gzFile gz) {
	AbstractFile* toReturn = (AbstractFile*)malloc(sizeof(AbstractFile));

	if(toReturn == NULL) {
		return NULL;
	}
	toReturn->data = gz;
	toReturn->read = &gzFileReadWrapper;
	toReturn->write = &gzFileWriteWrapper;
	toReturn->seek = &gzFileSeekWrapper;
	toReturn->tell = &gzFileTellWrapper;
	toReturn->getLength = &gzFileGetLengthWrapper;
	toReturn->close = &gzFileCloseWrapper;
	toReturn->type = AbstractFileTypeFile;
	return toReturn;
}

/* Open an untar input by content, not by name: gzip streams are wrapped
 * for transparent decompression, plain tars as before. bzip2/xz inputs
 * get a clear refusal (only zlib is linked). The returned file is owned
 * by the caller; diagnostics are printed here on failure. */
static AbstractFile* openArchiveFile(const char* path) {
	unsigned char magic[6];
	size_t got;
	FILE* probe = fopen(path, "rb");

	if(probe == NULL) {
		fprintf(stderr, "untar: cannot open %s: %s\n", path, strerror(errno));
		return NULL;
	}

	got = fread(magic, 1, sizeof(magic), probe);
	fclose(probe);

	/* gzip: 1f 8b */
	if(got >= 2 && magic[0] == 0x1f && magic[1] == 0x8b) {
		gzFile gz = gzopen(path, "rb");
		if(gz == NULL) {
			fprintf(stderr, "untar: cannot open %s: %s\n", path, strerror(errno));
			return NULL;
		}
		return createAbstractFileFromGzFile(gz);
	}

	/* bzip2: "BZh" + level digit */
	if(got >= 3 && magic[0] == 'B' && magic[1] == 'Z' && magic[2] == 'h') {
		fprintf(stderr, "untar: %s is bzip2-compressed; decompress it first "
			"(only gzip tarballs are read directly)\n", path);
		return NULL;
	}

	/* xz: fd 37 7a 58 5a 00 */
	{
		static const unsigned char xzMagic[6] = {0xfd, '7', 'z', 'X', 'Z', 0x00};
		if(got >= 6 && memcmp(magic, xzMagic, 6) == 0) {
			fprintf(stderr, "untar: %s is xz-compressed; decompress it first "
				"(only gzip tarballs are read directly)\n", path);
			return NULL;
		}
	}

	return createAbstractFileFromFile(fopen(path, "rb"));
}

int cmd_untar(Volume* volume, int argc, const char *argv[]) {
	AbstractFile* input;
	int result;
	if(argc < 2) {
		fprintf(stderr, "untar: missing archive path\n");
		return 1;
	}
	input = openArchiveFile(argv[1]);
	if(!input) {
		return 1;
	}
	result = hfs_untar_checked(volume, input);
	input->close(input);
	return result ? 0 : 1;
}

/* Writing cannot sniff intent the way reading can, so gzip output is
 * selected by name: an output ending in .gz or .tgz (any case) is
 * written compressed. Stdout ("-") always stays plain; pipe it
 * through gzip(1) if a compressed stream is wanted there. */
static int hasGzipSuffix(const char* name) {
	size_t len = strlen(name);

	if(len >= 4 && strcasecmp(name + len - 4, ".tgz") == 0) {
		return TRUE;
	}
	if(len >= 3 && strcasecmp(name + len - 3, ".gz") == 0) {
		return TRUE;
	}
	return FALSE;
}

int cmd_tar(Volume* volume, int argc, const char *argv[]) {
	AbstractFile* output;
	int result;

	if(argc != 3) {
		fprintf(stderr, "usage: hfsplus <image-file> tar <vol-path> <archive.tar[.gz]|->\n");
		return 1;
	}

	if(strcmp(argv[2], "-") == 0) {
		output = createAbstractFileFromFile(stdout);
	} else if(hasGzipSuffix(argv[2])) {
		gzFile gz = gzopen(argv[2], "wb");
		output = gz ? createAbstractFileFromGzFile(gz) : NULL;
		if(gz && output == NULL) {
			gzclose(gz);
		}
	} else {
		output = createAbstractFileFromFile(fopen(argv[2], "wb"));
	}
	if(output == NULL) {
		fprintf(stderr, "tar: cannot create archive %s: %s\n", argv[2], strerror(errno));
		return 1;
	}

	result = hfs_tar_checked(volume, argv[1], output);
	output->close(output);
	return result ? 0 : 1;
}

void cmd_rm(Volume* volume, int argc, const char *argv[]) {
	if(argc > 1) {
		removeFile(argv[1], volume);
	} else {
		printf("Not enough arguments\n");
	}
}

void cmd_chmod(Volume* volume, int argc, const char *argv[]) {
	int argOff = 1;
	int mode;
	char recursive = FALSE;

	if(argc > argOff && strcmp(argv[argOff], "-R") == 0) {
		recursive = TRUE;
		++argOff;
	}

	if(argc > argOff + 1) {
		sscanf(argv[argOff], "%o", &mode);
		chmodPath(argv[argOff+1], mode, volume, recursive);
	} else {
		printf("Not enough arguments\n");
	}
}

void cmd_chown(Volume* volume, int argc, const char *argv[]) {
	int argOff = 1;
	uint32_t owner = 0, group = 0;
	char recursive = FALSE;

	if(argc > argOff && strcmp(argv[argOff], "-R") == 0) {
		recursive = TRUE;
		++argOff;
	}

	if(argc > argOff + 1) {
		sscanf(argv[argOff], "%u:%u", &owner, &group);
		chownPath(argv[argOff+1], owner, group, volume, recursive);
	} else {
		printf("Not enough arguments\n");
	}
}

void cmd_extractall(Volume* volume, int argc, const char *argv[]) {
	HFSPlusCatalogRecord* record;
	char cwd[1024];
	char* name;

	ASSERT(getcwd(cwd, 1024) != NULL, "cannot get current working directory");

	if(argc > 1)
		record = getRecordFromPath(argv[1], volume, &name, NULL);
	else
		record = getRecordFromPath("/", volume, &name, NULL);

	if(argc > 2) {
		ASSERT(chdir(argv[2]) == 0, "chdir");
	}

	if(record != NULL) {
		if(record->recordType == kHFSPlusFolderRecord)
			extractAllInFolder(((HFSPlusCatalogFolder*)record)->folderID, volume);
		else
			printf("Not a folder\n");
	} else {
		printf("No such file or directory\n");
	}
	free(record);

	ASSERT(chdir(cwd) == 0, "chdir");
}


void cmd_rmall(Volume* volume, int argc, const char *argv[]) {
	HFSPlusCatalogRecord* record;
	char* name;
	char initPath[1024];
	int lastCharOfPath;

	if(argc > 1) {
		record = getRecordFromPath(argv[1], volume, &name, NULL);
		strcpy(initPath, argv[1]);
		lastCharOfPath = strlen(argv[1]) - 1;
		if(argv[1][lastCharOfPath] != '/') {
			initPath[lastCharOfPath + 1] = '/';
			initPath[lastCharOfPath + 2] = '\0';
		}
	} else {
		record = getRecordFromPath("/", volume, &name, NULL);
		initPath[0] = '/';
		initPath[1] = '\0';
	}

	if(record != NULL) {
		if(record->recordType == kHFSPlusFolderRecord) {
			removeAllInFolder(((HFSPlusCatalogFolder*)record)->folderID, volume, initPath);
		} else {
			printf("Not a folder\n");
		}
	} else {
		printf("No such file or directory\n");
	}
	free(record);
}

void cmd_addall(Volume* volume, int argc, const char *argv[]) {
	if(argc < 2) {
		printf("Not enough arguments\n");
		return;
	}

	if(argc > 2) {
		addall_hfs(volume, argv[1], argv[2]);
	} else {
		addall_hfs(volume, argv[1], "/");
	}
}

int cmd_grow(Volume* volume, int argc, const char *argv[]) {
	uint64_t newSize;

	if(argc < 2) {
		printf("Not enough arguments\n");
		return 1;
	}

	if(!parse_size(argv[1], &newSize)) {
		fprintf(stderr, "grow: invalid size\n");
		return 1;
	}

	if(!grow_hfs(volume, newSize)) {
		return 1;
	}

	printf("grew volume: %" PRIu64 "\n", newSize);
	return 0;
}

void cmd_getattr(Volume* volume, int argc, const char *argv[]) {
	HFSPlusCatalogRecord* record;

	if(argc < 3) {
		printf("Not enough arguments\n");
		return;
	}

	record = getRecordFromPath(argv[1], volume, NULL, NULL);

	if(record != NULL) {
		HFSCatalogNodeID id;
		uint8_t* data;
		size_t size;
		if(record->recordType == kHFSPlusFileRecord)
			id = ((HFSPlusCatalogFile*)record)->fileID;
		else
			id = ((HFSPlusCatalogFolder*)record)->folderID;

		size = getAttribute(volume, id, argv[2], &data);

		if(size > 0) {
			fwrite(data, size, 1, stdout);
			free(data);
		} else {
			printf("No such attribute\n");
		}
	} else {
		printf("No such file or directory\n");
	}

	free(record);
}

void TestByteOrder()
{
	short int word = 0x0001;
	char *byte = (char *) &word;
	endianness = byte[0] ? IS_LITTLE_ENDIAN : IS_BIG_ENDIAN;
}


int main(int argc, const char *argv[]) {
	io_func* io;
	Volume* volume;
	const char* fvKey = NULL;
	int status = 0;

	TestByteOrder();

	/* Optional FileVault key: hfsplus <image-file> -k <key> <command> ...
	 * The vector is compacted in place so that every command below still
	 * sees the image path in argv[1] and its own arguments from argv[2]. */
	if(argc >= 3 && strcmp(argv[2], "-k") == 0) {
		int i;

		if(argc < 5) {
			fprintf(stderr, "usage: %s <image-file> -k <key> <command> <arguments>\n", argv[0]);
			return 1;
		}
		fvKey = argv[3];
		for(i = 4; i < argc; i++) {
			argv[i - 2] = argv[i];
		}
		argc -= 2;
	}

	if(argc >= 3 && (!strcmp(argv[2], "fit") || !strcmp(argv[2], "shrink")))
		return hfs_fit_command(argc,argv);
	if(argc >= 3 && strcmp(argv[2], "create") == 0)
		return hfs_format_command(argc, argv);
	if(argc == 3 && strcmp(argv[2], "verify") == 0)
		return hfs_verify_image(argv[1]);
	/* Checked manifest mode is deliberately separate from the legacy heuristics. */
	if(argc == 3 && strcmp(argv[2], "manifest-version") == 0) {
		puts("apple-firmware.hfs-native/1");
		return 0;
	}
	if(argc == 3 && strcmp(argv[2], "capacity") == 0) {
		int64_t capacity = udifUncompressedCapacity(argv[1], fvKey);
		if(capacity < 0) {
			return 1;
		}
		printf("%" PRId64 "\n", capacity);
		return 0;
	}
	if(argc >= 3 && (!strcmp(argv[2], "inventory") || !strcmp(argv[2], "extractfiles")))
		return hfs_manifest_command_key(argc, argv, fvKey);
	if(argc >= 5 && (strcmp(argv[2], "extractall") == 0 || strcmp(argv[2], "addall") == 0 || strcmp(argv[2], "validateall") == 0)) {
		int i;
		for(i = 3; i < argc; i++)
			if(strcmp(argv[i], "--manifest") == 0)
				return hfs_manifest_command_key(argc, argv, fvKey);
	}

	if(argc < 3) {
		printf("usage: %s <image-file> (-k <key>) <create|verify|volname|capacity|ls|cat|tar|untar|mv|symlink|mkdir|add|rm|chmod|chown|extract|extractall|rmall|addall|grow|shrink|fit|getattr|debug> <arguments>\n", argv[0]);
		printf("  (-k <key>): decrypt a FileVault image before opening it\n");
		printf("  bare HFS+/HFSX and UDIF (DMG) images are detected by content; UDIF images are read-only\n");
		printf("  capacity: print the UDIF uncompressed disk capacity in bytes (koly trailer)\n");
		printf("  tar <vol-path> <archive.tar[.gz]|->: archive a subtree (ustar; \"/\" for the full filesystem; .gz suffix writes gzip)\n");
		printf("  create <size> [-n ASCII-name] [-s|-i] [-b blocksize]: fresh bare HFS+/HFSX\n");
		printf("  shrink [size|+buffer]: rebuild a bare HFS+/HFSX image smaller; no size means the minimum that fits\n");
		printf("  fit TREE --manifest JSON [--size N] [--reserve N] [--maximum N]: plan in memory and write once\n");
		printf("  verify: read-only native structure/allocation/journal checks\n");
		printf("  grow <size>: extend the volume in place; sizes accept k/m/g/t\n");
		printf("  volname: print the volume name as UTF-8, read-only\n");
		printf("  inventory JSON [--metadata-only]: native metadata and optional logical hashes\n");
		printf("  extractfiles TREE --request JSON|-: extract {files: [{id, path}]} and return hashes\n");
		return 0;
	}

	if(strcmp(argv[2], "volname") == 0 && argc != 3) {
		fprintf(stderr, "usage: hfsplus <image-file> volname\n");
		return 1;
	}
	io = openDiskImage(argv[1], fvKey, strcmp(argv[2], "volname") == 0);
	if(io == NULL) {
		return 1;
	}

	volume = openVolume(io);
	if(volume == NULL) {
		fprintf(stderr, "error: Cannot open volume.\n");
		CLOSE(io);
		return 1;
	}

	if(argc > 1) {
		if(strcmp(argv[2], "volname") == 0) {
			status = cmd_volname(volume);
		} else if(strcmp(argv[2], "ls") == 0) {
			cmd_ls(volume, argc - 2, argv + 2);
		} else if(strcmp(argv[2], "cat") == 0) {
			cmd_cat(volume, argc - 2, argv + 2);
		} else if(strcmp(argv[2], "mv") == 0) {
			cmd_mv(volume, argc - 2, argv + 2);
		} else if(strcmp(argv[2], "symlink") == 0) {
			cmd_symlink(volume, argc - 2, argv + 2);
		} else if(strcmp(argv[2], "mkdir") == 0) {
			cmd_mkdir(volume, argc - 2, argv + 2);
		} else if(strcmp(argv[2], "add") == 0) {
			cmd_add(volume, argc - 2, argv + 2);
		} else if(strcmp(argv[2], "rm") == 0) {
			cmd_rm(volume, argc - 2, argv + 2);
		} else if(strcmp(argv[2], "chmod") == 0) {
			cmd_chmod(volume, argc - 2, argv + 2);
		} else if(strcmp(argv[2], "chown") == 0) {
			cmd_chown(volume, argc - 2, argv + 2);
		} else if(strcmp(argv[2], "extract") == 0) {
			cmd_extract(volume, argc - 2, argv + 2);
		} else if(strcmp(argv[2], "extractall") == 0) {
			cmd_extractall(volume, argc - 2, argv + 2);
		} else if(strcmp(argv[2], "rmall") == 0) {
			cmd_rmall(volume, argc - 2, argv + 2);
		} else if(strcmp(argv[2], "addall") == 0) {
			cmd_addall(volume, argc - 2, argv + 2);
		} else if(strcmp(argv[2], "grow") == 0) {
			status = cmd_grow(volume, argc - 2, argv + 2);
		} else if(strcmp(argv[2], "untar") == 0) {
			status = cmd_untar(volume, argc - 2, argv + 2);
		} else if(strcmp(argv[2], "tar") == 0) {
			status = cmd_tar(volume, argc - 2, argv + 2);
		} else if(strcmp(argv[2], "getattr") == 0) {
			cmd_getattr(volume, argc - 2, argv + 2);
		} else if(strcmp(argv[2], "debug") == 0) {
			if(argc > 3 && strcmp(argv[3], "verbose") == 0) {
				debugBTree(volume->catalogTree, TRUE);
			} else {
				debugBTree(volume->catalogTree, FALSE);
			}
		}
	}

	closeVolume(volume);
	CLOSE(io);

	return status;
}
