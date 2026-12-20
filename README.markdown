README
======

This project was first conceived to manipulate Apple's software restore
packages (IPSWs) and hence much of it is geared specifically toward that
format. Useful tools to read and manipulate the internal data structures of
those files have been created to that end, and with minor changes, more
generality can be achieved in the general utility. An inexhaustive list of
such changes would be selectively enabling folder counts in HFS+, switching
between case sensitivity and non-sensitivity, and more fine-grained control
over the layout of created dmgs.

**THE CODE HEREIN SHOULD BE CONSIDERED HIGHLY EXPERIMENTAL**

Extensive testing have not been done, but comparatively simple tasks like
adding and removing files from a mostly contiguous filesystem are well
proven.

Please note that these tools and routines are currently only suitable to be
accessed by other programs that know what they're doing. I.e., doing
something you "shouldn't" be able to do, like removing non-existent files is
probably not a very good idea.

LICENSE
-------

This work is released under the terms of the GNU General Public License,
version 3. The full text of the license can be found in the LICENSE file.

DEPENDENCIES
------------

The HFS portion will work on any platform that supports GNU C and POSIX
conventions. The dmg portion has dependencies on zlib and optionally on
libcrypto from openssl. If libcrypto is not available, then all FileVault
related actions will fail, but everything else should still work. To
deliberately disable FileVault support, use `CFLAGS=-UHAVE_CRYPT`.

The hfsplus command-line tool links the dmg code in order to open UDIF
(DMG) images and FileVault-encrypted images directly, so it inherits the
zlib dependency and the optional libcrypto dependency. The hfs library
itself still works without any of that.

The checked HFS+ manifest CLI additionally requires json-c and OpenSSL's
libcrypto. These dependencies do not change the core library API.

USING
-----

The targets of the current repository are two command-line utilities that
demonstrate the usage of the library functions. The dmg portion of the code
has dependencies on the HFS+ portion of the code. The hfsplus utility
detects bare HFS+/HFSX images and UDIF (DMG) images by content (not by
file name) and opens them transparently; FileVault images can be opened
with the optional `-k <key>` argument. Writing back into a UDIF image is
not possible, so commands that modify the volume only work on bare images.

To build everything:

    cmake -S . -B build -DCMAKE_POLICY_VERSION_MINIMUM=3.5
    cmake --build build

After running cmake, individual projects can also be built like:

    cmake --build build --target hfsplus
    cmake --build build --target dmg-bin

Create a fresh bare HFS+ or HFSX filesystem, check it, and convert it to a DMG:

    hfsplus root.raw create 2g -n Root -s -b 4096
    hfsplus root.raw verify
    hfsplus root.raw volname
    dmg dmg root.raw root.dmg

hfsplus also reads the resulting UDIF image directly, without converting
it back first:

    hfsplus root.dmg ls /
    hfsplus root.dmg extract /path/to/file out.bin

UDIF images opened this way are read-only: the DMG container cannot be
rewritten in place, so commands that modify the volume still require a
bare image. Bare whole-disk images that carry an Apple partition map
(for example `dmg iso` output, or a full-disk dump) are detected too, and
their HFS/HFSX partition is exposed for both reading and writing.
FileVault-encrypted images take `-k <key>`, and the same
manifest extraction, inventory and extractfiles commands work on both
plain and encrypted UDIF images. The structure-focused commands
(`create`, `verify`, `fit`, `shrink`) only apply to bare volumes.

`create` refuses existing paths and creates a sparse, unjournaled image. Sizes
accept k/m/g/t suffixes and must be block aligned.
Block sizes are powers of two from 512 through 1048576 bytes. The default is
case-insensitive HFS+ with 4096-byte blocks. Use `-s` for case-sensitive HFSX
or `-i` for HFS+. Volume names accept printable ASCII except slash and colon.
`verify` checks geometry, B-trees, catalog counts, fork allocation and clean
internal journals. It opens the image read-only and does not repair it.
Planned images (`fit`, `shrink`) are built in sparse files in the target's
directory first — no memory-image limit, only disk space — and published
atomically once verified; the minimum volume size comes from the
formatter itself rather than a fixed floor.

The legacy extraction commands decode decmpfs-compressed files natively,
with the same type coverage as the checked manifest CLI: raw inline (type 1),
zlib (3/4, including blocks stored raw behind the 0xff marker), LZVN (7/8,
including the 0x06 marker), always-raw (9/10) and LZFSE (11/12). Undecodable
or out-of-bounds decmpfs data is reported and stops the command instead of
writing garbage.

Native manifest interchange preserves Apple metadata without applying host
ownership or xattrs:

    hfsplus source.raw grow 2g
    hfsplus source.raw extractall tree --manifest manifest.json
    hfsplus source.raw inventory inventory.json [--metadata-only]
    hfsplus source.raw extractfiles tree --request request.json  # - reads JSON lines and returns file hashes
    hfsplus - validateall tree --manifest manifest.json
    hfsplus empty.raw addall tree / --manifest manifest.json
    hfsplus empty.raw verify
    hfsplus smaller.raw fit tree --manifest manifest.json [--size N] [--reserve N] [--maximum N]
    hfsplus root.raw shrink 64m
    hfsplus root.raw shrink
    hfsplus root.raw shrink +30m

`grow` extends a bare volume in place and accepts the same k/m/g/t size
suffixes; it refuses to shrink and reports failures with a nonzero status.
`shrink` without a size argument rebuilds the image at the minimum
capacity that still fits its contents, and `shrink +<size>` rebuilds at
that minimum with at least the given buffer left free (an explicit size
still works); sizes accept the same k/m/g/t suffixes throughout.
`capacity` prints a UDIF image's uncompressed disk capacity in bytes,
taken from the koly trailer, and needs `-k` for encrypted images. `tar`
archives a subtree (or the whole filesystem with `tar /`) as ustar with
GNU long-name extensions, preserving directories, files including
compressed ones, symlinks, permissions, ownership and modification
times; `untar` restores such archives in place, since entry paths are
volume-root-relative, and accepts gzip-compressed tarballs directly
(`.tar.gz`/`.tgz`, detected by content). It also accepts POSIX PAX
extended headers (honouring `path`, `linkpath`, `size`, `uid`, `gid`
and `mtime`, and ignoring metadata it does not model the way GNU tar
warns and skips), strips leading slashes from member names, and
tolerates trailing garbage after the archive end or gzip stream, like
GNU tar. bzip2/xz-compressed archives are refused with a pointer to
decompress them first. Symmetrically, giving `tar` an output name
ending in `.gz` or `.tgz` (any case) writes a gzip-compressed archive;
stdout stays uncompressed.

Export paths must be new. Keep `manifest.json.files/` beside the JSON file.
Import requires a fresh empty volume with matching case mode and block size.
The `apple-firmware.hfs-native/1` schema retains names, CNIDs, catalog timestamps,
BSD flags, FinderInfo, native file hardlinks, ASCII-named inline xattrs and fork
data. Allocation layout and volume UUIDs are rebuilt. Validation checks paths,
links and hashes, and decodes original compressed storage before import.
Supported decmpfs types are 1, 3/4, 7/8, 9/10 and 11/12.

Clean internal journals retain their data with relocated allocation addresses.
External journals, pending transactions and unsupported metadata fail explicitly.
These commands need no mount, driver, system formatter or root privileges.
