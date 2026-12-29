#ifndef FS_ARGS_H
#define FS_ARGS_H

#include <stdbool.h>

#define MAX_EXTENSIONS        64
#define MAX_IGNORE_FILES      32
#define MAX_AND_PATTERNS      16
#define MAX_EXCLUDE_PATTERNS  64
#define MAX_IGNORE_CONTAINS   32
#define MAX_SEARCH_PATHS      64
#define MAX_MATCH_PATTERNS    (MAX_AND_PATTERNS + 1)

enum ColorMode { COLOR_AUTO, COLOR_ALWAYS, COLOR_NEVER };
enum CaseMode { CASE_SMART, CASE_SENSITIVE, CASE_INSENSITIVE };
enum MatchKind { MATCH_FUZZY, MATCH_GLOB, MATCH_LITERAL, MATCH_REGEX };

struct fs_regex;
struct fs_regex_scratch;
struct find_program;

struct match_pattern {
  const char*                    text;
  enum MatchKind                 kind;
  bool                           case_insensitive;
  struct fs_regex*               regex;
  struct fs_regex_scratch*       scratch;
};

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
  bool            read_ignore_files;
  bool            use_fuzzy;
  bool            use_glob;
  bool            use_literal;
  bool            fixed_strings;
  bool            full_path;
  bool            case_insensitive;
  int             max_depth;
  int             min_depth;
  int             threads;
  int             max_results;

  bool            follow_links;
  bool            follow_cmdline;
  bool            absolute_path;
  bool            print0;
  bool            find_mode;
  bool            one_file_system;
  bool            long_listing;
  bool            show_owner;
  bool            sort_output;
  bool            quoted;
  bool            hyperlink;
  bool            match_relative_path;

  char*           format;
  char*           completions;

  char*           and_patterns[MAX_AND_PATTERNS];
  int             and_pattern_count;

  char*           exclude_patterns[MAX_EXCLUDE_PATTERNS];
  int             exclude_pattern_count;

  char*           ignore_contains[MAX_IGNORE_CONTAINS];
  int             ignore_contain_count;

  char*           search_paths[MAX_SEARCH_PATHS];
  int             search_path_count;

  struct match_pattern patterns[MAX_MATCH_PATTERNS];
  int                  pattern_count;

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
