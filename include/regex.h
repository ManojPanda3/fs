#ifndef FS_REGEX_H
#define FS_REGEX_H

#include "args.h"

int  compile_regex(struct arg_processed* argout);
struct fs_regex_scratch* regex_scratch_create(const struct fs_regex* re);
void regex_scratch_destroy(struct fs_regex_scratch* scratch);
bool should_print(const struct arg_processed* argout, const char* text);
bool fs_glob_match(const char* pattern, const char* text, bool case_insensitive);
void free_regex(struct arg_processed* argout);

#endif// FS_REGEX_H
