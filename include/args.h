#ifndef FS_ARGS_H
#define FS_ARGS_H

#include <stdbool.h>

#define MAX_EXTENSIONS   64
#define MAX_IGNORE_FILES 32

enum ColorMode { COLOR_AUTO, COLOR_ALWAYS, COLOR_NEVER };
enum CaseMode { CASE_SMART, CASE_SENSITIVE, CASE_INSENSITIVE };

struct fs_regex;
struct fs_regex_scratch;
struct find_program;

enum TypeFilter {
  FILTER_FILE       = 1u << 0,
  FILTER_DIR        = 1u << 1,
  FILTER_SYMLINK    = 1u << 2,
  FILTER_EXECUTABLE = 1u << 3,
  FILTER_EMPTY      = 1u << 4,
  FILTER_SOCKET     = 1u << 5,
  FILTER_PIPE       = 1u << 6,
  FILTER_BLOCK      = 1u << 7,
  FILTER_CHAR       = 1u << 8,
};

struct arg_processed {
  unsigned        type_mask;
  enum ColorMode  color_mode;
  enum CaseMode   case_mode;
  char*           search_regex;
  bool            is_help;
  bool            hidden;
  bool            no_ignore;
  bool            use_fuzzy;
  bool            use_glob;
  bool            full_path;
  bool            case_insensitive;
  int             max_depth;
  int             threads;
  int             max_results;

  bool            follow_links;
  bool            follow_cmdline;
  bool            absolute_path;
  bool            print0;
  bool            find_mode;

  char* extensions[MAX_EXTENSIONS];
  int   extension_count;

  char* ignore_files[MAX_IGNORE_FILES];
  int   ignore_file_count;

  bool               has_size_filter;
  unsigned long long size_min;
  unsigned long long size_max;

  bool      has_changed_within;
  long long changed_within;
  bool      has_changed_before;
  long long changed_before;

  char** exec_argv;
  int    exec_argc;
  bool   exec_batch;

  struct fs_regex*         regex;
  struct fs_regex_scratch* scratch;

  struct find_program* find;
};

void print_help(void);
int  get_args(struct arg_processed* argout, int argc, char** argv);
int  process_args(const struct arg_processed* argout);

#endif// FS_ARGS_H
