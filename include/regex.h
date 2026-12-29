#ifndef FS_REGEX_H
#define FS_REGEX_H

#include "args.h"

int  compile_regex(struct arg_processed* argout);
struct fs_regex_scratch* regex_scratch_create(const struct fs_regex* re);
struct fs_regex_scratch* regex_scratch_create_full(void);
void regex_scratch_destroy(struct fs_regex_scratch* scratch);
struct fs_regex* fs_regex_compile(const char* pattern, bool case_insensitive,
                                  bool full_match, const char** error_out);
bool fs_regex_matches(const struct fs_regex* re, const char* text,
                      struct fs_regex_scratch* scratch);
void fs_regex_free(struct fs_regex* re);
bool should_print(const struct arg_processed* argout, const char* text);
bool should_match_relative_path(const struct arg_processed* argout);
bool fs_glob_match(const char* pattern, const char* text, bool case_insensitive);
void free_regex(struct arg_processed* argout);

#endif// FS_REGEX_H
