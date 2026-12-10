#ifndef HFS_FORMAT_COMMAND_H
#define HFS_FORMAT_COMMAND_H
#include "common.h"
int hfs_format_command(int argc, const char* argv[]);
uint64_t hfs_minimum_size(uint32_t bs);
int hfs_format_memory(io_func *io, uint64_t size, uint32_t bs, const char *name, int sensitive);
/* Parse a byte size with optional k/m/g/t suffix; returns 0 on error. */
int parse_size(const char* s, uint64_t* out);
#endif
