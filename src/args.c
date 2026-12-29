#include "args.h"

#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void print_help(void)
{
  fputs("Usage: fs [OPTIONS] [PATTERN] [PATH...]\n"
        "\n"
        "Search directories recursively for entries matching PATTERN.\n"
        "Patterns use smart case and regex syntax, glob with -g, fixed strings\n"
        "with -F, or fast fuzzy subsequence matching by default.\n"
        "If PATTERN is omitted or empty, every entry matches.\n"
        "\n"
        "Options:\n"
        "  -t, --type <TYPE>       Filter by type: f,file d,dir l,symlink x,exec\n"
        "                            e,empty s,socket p,pipe b,block c,char\n"
        "  -e, --extension <EXT>   Filter by file extension (repeatable)\n"
        "  -g, --glob              Treat patterns as globs instead of regex/fuzzy\n"
        "  -F, --fixed-strings     Treat patterns as literal strings\n"
        "  -p, --full-path         Match patterns against the relative path\n"
        "  -d, --max-depth <N>     Maximum traversal depth\n"
        "      --min-depth <N>     Only report results at or below depth N\n"
        "  -j, --threads <N>       Maximum worker threads (default: auto, max 64)\n"
        "  -L, --follow            Follow symbolic links (with cycle detection)\n"
        "      --one-file-system   Do not descend into other filesystems\n"
        "      --same-file-system  Alias for --one-file-system\n"
        "  -S, --size <SPEC>       Size filter: [+-]<N>[b|k|m|g|t]\n"
        "      --changed-within <D> Entries modified within duration D\n"
        "      --changed-before <D> Entries older than duration D\n"
        "  -H, --hidden            Include hidden files and directories\n"
        "  -I, --no-ignore         Do not respect ignore files or default ignores\n"
        "      --read-ignore-files Read per-directory .gitignore/.ignore/.fdignore\n"
        "  -u, --unrestricted      Alias for --hidden --no-ignore\n"
        "      --ignore-file <PATH> Add a custom ignore file (repeatable)\n"
        "  -E, --exclude <PATTERN> Exclude matching paths/names (repeatable)\n"
        "      --ignore <PATTERN>  Alias for --exclude\n"
        "      --ignore-contain <S> Exclude paths containing S (repeatable)\n"
        "      --and <PATTERN>     Require an additional matching pattern\n"
        "  -a, --absolute-path     Print absolute paths\n"
        "  -0, --print0            Use NUL instead of newline as separator\n"
        "  -Q, --quoted            Shell-quote printed paths\n"
        "  -l, --long-listing      Print detailed metadata for each match\n"
        "  -o, --owner             Include owner/group in long listing\n"
        "      --format <FMT>      Custom output template ({} {/} {//} {/.} {.})\n"
        "      --sort              Sort results before printing\n"
        "      --hyperlink         Print OSC 8 terminal hyperlinks\n"
        "      --max-results <N>   Stop after N results\n"
        "  -x, --exec <CMD...>     Execute command for each match ({} = path)\n"
        "  -X, --exec-batch <CMD..> Execute command once with all match paths\n"
        "  -s, --case-sensitive    Force case-sensitive matching\n"
        "  -i, --ignore-case       Force case-insensitive matching\n"
        "  -c, --color <WHEN>      auto, always, never (default: auto)\n"
        "  -h, --help              Show this help and exit\n"
        "\n"
        "Durations: 10s, 5min, 2h, 7d, 2w, 1M (month), 1y\n"
        "Ignored by default: hidden entries and common dirs like .git, node_modules,\n"
        "vendor, tmp, coverage, target, build, dist, venv, __pycache__.\n"
        "Per-directory ignore files are only read with --read-ignore-files.\n"
        "\n"
        "Examples:\n"
        "  fs readme\n"
        "  fs '*.c' -g --type file\n"
        "  fs -u '^src$' --type dir\n"
        "  fs -F 'literal.name' src include\n"
        "  fs --and test --and 'c$' -t f\n"
        "  fs logs --size +10m --changed-within 7d\n"
        "  fs '[.]tmp$' -x rm -- {}\n"
        "  fs '[.]log$' -X wc -l\n",
        stdout);
}

static int parse_color_mode(const char* value, enum ColorMode* out)
{
  if(strcmp(value, "auto") == 0) {
    *out= COLOR_AUTO;
  } else if(strcmp(value, "always") == 0) {
    *out= COLOR_ALWAYS;
  } else if(strcmp(value, "never") == 0) {
    *out= COLOR_NEVER;
  } else {
    fprintf(stderr, "Please provide a valid color mode\n");
    return 1;
  }
  return 0;
}

static int parse_one_type(const char* value, size_t len, unsigned* mask)
{
  struct TypeName {
    const char* name;
    unsigned    bit;
  };
  static const struct TypeName names[]= {
      {"f", FILTER_FILE},          {"file", FILTER_FILE},
      {"d", FILTER_DIR},           {"dir", FILTER_DIR},
      {"directory", FILTER_DIR},   {"l", FILTER_SYMLINK},
      {"symlink", FILTER_SYMLINK}, {"x", FILTER_EXECUTABLE},
      {"executable", FILTER_EXECUTABLE}, {"e", FILTER_EMPTY},
      {"empty", FILTER_EMPTY},     {"s", FILTER_SOCKET},
      {"socket", FILTER_SOCKET},   {"p", FILTER_PIPE},
      {"pipe", FILTER_PIPE},       {"fifo", FILTER_PIPE},
      {"b", FILTER_BLOCK},         {"block", FILTER_BLOCK},
      {"block-device", FILTER_BLOCK}, {"c", FILTER_CHAR},
      {"char", FILTER_CHAR},       {"char-device", FILTER_CHAR},
  };

  for(size_t i= 0; i < sizeof(names) / sizeof(names[0]); ++i) {
    if(strlen(names[i].name) == len &&
       memcmp(names[i].name, value, len) == 0) {
      *mask|= names[i].bit;
      return 0;
    }
  }
  return 1;
}

static int parse_types(const char* value, unsigned* mask)
{
  const char* pos= value;
  while(*pos) {
    const char* comma= strchr(pos, ',');
    size_t      len  = comma ? (size_t)(comma - pos) : strlen(pos);
    if(len == 0 || parse_one_type(pos, len, mask) != 0) return 1;
    if(!comma) break;
    pos= comma + 1;
  }
  return 0;
}

static int parse_positive(const char* value, int* out)
{
  errno        = 0;
  char* end    = NULL;
  long  parsed = strtol(value, &end, 10);
  if(errno != 0 || end == value || *end != '\0' || parsed < 1 ||
     parsed > 1000000) {
    return 1;
  }
  *out= (int)parsed;
  return 0;
}

static int parse_size_value(const char* text, unsigned long long* out)
{
  if(*text == '\0') return 1;
  errno                     = 0;
  char*               end   = NULL;
  unsigned long long  value = strtoull(text, &end, 10);
  if(errno != 0 || end == text) return 1;

  unsigned long long multiplier= 1;
  if(*end != '\0') {
    if(end[1] != '\0') return 1;
    switch(tolower((unsigned char)*end)) {
    case 'b': multiplier= 1ULL; break;
    case 'k': multiplier= 1024ULL; break;
    case 'm': multiplier= 1024ULL * 1024ULL; break;
    case 'g': multiplier= 1024ULL * 1024ULL * 1024ULL; break;
    case 't': multiplier= 1024ULL * 1024ULL * 1024ULL * 1024ULL; break;
    default: return 1;
    }
  }
  if(value > ULLONG_MAX / multiplier) return 1;
  *out= value * multiplier;
  return 0;
}

static int parse_size_spec(struct arg_processed* argout, const char* spec)
{
  char prefix= '\0';
  if(*spec == '+' || *spec == '-') {
    prefix= *spec;
    spec++;
  }

  unsigned long long value;
  if(parse_size_value(spec, &value) != 0) return 1;

  argout->has_size_filter= true;
  if(prefix == '+') {
    argout->size_min= value;
  } else if(prefix == '-') {
    argout->size_max= value;
  } else {
    argout->size_min= value;
    argout->size_max= value;
  }
  return 0;
}

static int str_ieq(const char* a, const char* b)
{
  while(*a != '\0' && *b != '\0') {
    if(tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static int parse_duration(const char* spec, long long* out)
{
  if(*spec == '\0') return 1;
  errno         = 0;
  char*     end = NULL;
  long long n   = strtoll(spec, &end, 10);
  if(errno != 0 || end == spec || n < 0) return 1;

  const char* unit= end;
  long long   mult= 1;
  if(*unit != '\0') {
    if(strcmp(unit, "M") == 0 || str_ieq(unit, "month") ||
       str_ieq(unit, "months")) {
      mult= 30LL * 24 * 60 * 60;
    } else if(str_ieq(unit, "s") || str_ieq(unit, "sec") ||
              str_ieq(unit, "secs") || str_ieq(unit, "second") ||
              str_ieq(unit, "seconds")) {
      mult= 1;
    } else if(str_ieq(unit, "m") || str_ieq(unit, "min") ||
              str_ieq(unit, "mins") || str_ieq(unit, "minute") ||
              str_ieq(unit, "minutes")) {
      mult= 60;
    } else if(str_ieq(unit, "h") || str_ieq(unit, "hour") ||
              str_ieq(unit, "hours")) {
      mult= 60 * 60;
    } else if(str_ieq(unit, "d") || str_ieq(unit, "day") ||
              str_ieq(unit, "days")) {
      mult= 24 * 60 * 60;
    } else if(str_ieq(unit, "w") || str_ieq(unit, "week") ||
              str_ieq(unit, "weeks")) {
      mult= 7LL * 24 * 60 * 60;
    } else if(str_ieq(unit, "y") || str_ieq(unit, "year") ||
              str_ieq(unit, "years")) {
      mult= 365LL * 24 * 60 * 60;
    } else {
      return 1;
    }
  }
  if(n > LLONG_MAX / mult) return 1;
  *out= n * mult;
  return 0;
}

static int add_extension(struct arg_processed* argout, const char* value)
{
  while(*value == '.') value++;
  if(*value == '\0') return 1;
  if(argout->extension_count >= MAX_EXTENSIONS) return 1;
  argout->extensions[argout->extension_count++]= (char*)value;
  return 0;
}

static int add_ignore_file(struct arg_processed* argout, const char* value)
{
  if(*value == '\0') return 1;
  if(argout->ignore_file_count >= MAX_IGNORE_FILES) return 1;
  argout->ignore_files[argout->ignore_file_count++]= (char*)value;
  return 0;
}

static int parse_nonnegative(const char* value, int* out)
{
  errno        = 0;
  char* end    = NULL;
  long  parsed = strtol(value, &end, 10);
  if(errno != 0 || end == value || *end != '\0' || parsed < 0 ||
     parsed > 1000000) {
    return 1;
  }
  *out= (int)parsed;
  return 0;
}

static int add_and_pattern(struct arg_processed* argout, const char* value)
{
  if(strlen(value) > 1024) {
    fprintf(stderr, "search pattern should be within 1024 characters\n");
    return 1;
  }
  if(argout->and_pattern_count >= MAX_AND_PATTERNS) {
    fprintf(stderr, "too many --and patterns (max %d)\n", MAX_AND_PATTERNS);
    return 1;
  }
  argout->and_patterns[argout->and_pattern_count++]= (char*)value;
  return 0;
}

static int add_exclude_pattern(struct arg_processed* argout, const char* value)
{
  if(*value == '\0') return 1;
  if(argout->exclude_pattern_count >= MAX_EXCLUDE_PATTERNS) {
    fprintf(stderr, "too many exclude patterns (max %d)\n",
            MAX_EXCLUDE_PATTERNS);
    return 1;
  }
  argout->exclude_patterns[argout->exclude_pattern_count++]= (char*)value;
  return 0;
}

static int add_ignore_contain(struct arg_processed* argout, const char* value)
{
  if(*value == '\0') return 1;
  if(argout->ignore_contain_count >= MAX_IGNORE_CONTAINS) {
    fprintf(stderr, "too many --ignore-contain patterns (max %d)\n",
            MAX_IGNORE_CONTAINS);
    return 1;
  }
  argout->ignore_contains[argout->ignore_contain_count++]= (char*)value;
  return 0;
}

static int add_search_path(struct arg_processed* argout, const char* value)
{
  if(argout->search_path_count >= MAX_SEARCH_PATHS) {
    fprintf(stderr, "too many search paths (max %d)\n", MAX_SEARCH_PATHS);
    return 1;
  }
  argout->search_paths[argout->search_path_count++]= (char*)value;
  return 0;
}

static int get_args_impl(struct arg_processed* argout, int argc, char** argv)
{
  bool options_done= false;
  bool have_pattern= false;
  argout->search_regex= (char*)"";

  for(int i= 1; i < argc; ++i) {
    const char* arg= argv[i];
    if(!options_done && strcmp(arg, "--") == 0) {
      options_done= true;
      continue;
    }
    if(!options_done && arg[0] == '-' && arg[1] != '\0') {
      if(arg[1] != '-' && arg[2] != '\0') {
        bool combined_ok= true;
        for(const char* p= arg + 1; *p != '\0'; ++p) {
          switch(*p) {
          case 'H': argout->hidden= true; break;
          case 'I': argout->no_ignore= true; break;
          case 'u':
            argout->hidden   = true;
            argout->no_ignore= true;
            break;
          case 'g': argout->use_glob= true; break;
          case 'F': argout->fixed_strings= true; break;
          case 'p': argout->full_path= true; break;
          case 's': argout->case_mode= CASE_SENSITIVE; break;
          case 'i': argout->case_mode= CASE_INSENSITIVE; break;
          case 'L': argout->follow_links= true; break;
          case 'a': argout->absolute_path= true; break;
          case '0': argout->print0= true; break;
          case 'l': argout->long_listing= true; break;
          case 'o':
            argout->show_owner  = true;
            argout->long_listing= true;
            break;
          case 'Q': argout->quoted= true; break;
          default: combined_ok= false; break;
          }
          if(!combined_ok) break;
        }
        if(combined_ok) continue;
      }
      if(strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
        argout->is_help= true;
        return 0;
      } else if(strcmp(arg, "--hidden") == 0 || strcmp(arg, "-H") == 0) {
        argout->hidden= true;
      } else if(strcmp(arg, "--no-ignore") == 0 || strcmp(arg, "-I") == 0) {
        argout->no_ignore= true;
      } else if(strcmp(arg, "--read-ignore-files") == 0) {
        argout->read_ignore_files= true;
      } else if(strcmp(arg, "--unrestricted") == 0 || strcmp(arg, "-u") == 0) {
        argout->hidden   = true;
        argout->no_ignore= true;
      } else if(strcmp(arg, "--glob") == 0 || strcmp(arg, "-g") == 0) {
        argout->use_glob= true;
      } else if(strcmp(arg, "--fixed-strings") == 0 || strcmp(arg, "-F") == 0) {
        argout->fixed_strings= true;
      } else if(strcmp(arg, "--full-path") == 0 || strcmp(arg, "-p") == 0) {
        argout->full_path= true;
      } else if(strcmp(arg, "--case-sensitive") == 0 || strcmp(arg, "-s") == 0) {
        argout->case_mode= CASE_SENSITIVE;
      } else if(strcmp(arg, "--ignore-case") == 0 || strcmp(arg, "-i") == 0) {
        argout->case_mode= CASE_INSENSITIVE;
      } else if(strcmp(arg, "--follow") == 0 || strcmp(arg, "-L") == 0) {
        argout->follow_links= true;
      } else if(strcmp(arg, "--absolute-path") == 0 ||
                strcmp(arg, "-a") == 0) {
        argout->absolute_path= true;
      } else if(strcmp(arg, "--print0") == 0 || strcmp(arg, "-0") == 0) {
        argout->print0= true;
      } else if(strcmp(arg, "--colour") == 0 || strcmp(arg, "--color") == 0 ||
                strcmp(arg, "-c") == 0) {
        if(i + 1 >= argc) {
          fprintf(stderr, "Please provide the color mode\n");
          return 1;
        }
        if(parse_color_mode(argv[++i], &argout->color_mode) != 0) return 1;
      } else if(strncmp(arg, "--color=", 8) == 0) {
        if(parse_color_mode(arg + 8, &argout->color_mode) != 0) return 1;
      } else if(strncmp(arg, "--colour=", 9) == 0) {
        if(parse_color_mode(arg + 9, &argout->color_mode) != 0) return 1;
      } else if(strcmp(arg, "--max-depth") == 0 || strcmp(arg, "-d") == 0) {
        if(i + 1 >= argc ||
           parse_positive(argv[i + 1], &argout->max_depth) != 0) {
          fprintf(stderr, "Please provide a valid maximum depth\n");
          return 1;
        }
        i++;
      } else if(strncmp(arg, "--max-depth=", 12) == 0) {
        if(parse_positive(arg + 12, &argout->max_depth) != 0) {
          fprintf(stderr, "Please provide a valid maximum depth\n");
          return 1;
        }
      } else if(strcmp(arg, "--min-depth") == 0) {
        if(i + 1 >= argc ||
           parse_nonnegative(argv[i + 1], &argout->min_depth) != 0) {
          fprintf(stderr, "Please provide a valid minimum depth\n");
          return 1;
        }
        i++;
      } else if(strncmp(arg, "--min-depth=", 12) == 0) {
        if(parse_nonnegative(arg + 12, &argout->min_depth) != 0) {
          fprintf(stderr, "Please provide a valid minimum depth\n");
          return 1;
        }
      } else if(strcmp(arg, "--threads") == 0 || strcmp(arg, "-j") == 0) {
        if(i + 1 >= argc ||
           parse_positive(argv[i + 1], &argout->threads) != 0) {
          fprintf(stderr, "Please provide a valid thread count\n");
          return 1;
        }
        i++;
      } else if(strncmp(arg, "--threads=", 10) == 0) {
        if(parse_positive(arg + 10, &argout->threads) != 0) {
          fprintf(stderr, "Please provide a valid thread count\n");
          return 1;
        }
      } else if(strcmp(arg, "--max-results") == 0) {
        if(i + 1 >= argc ||
           parse_positive(argv[i + 1], &argout->max_results) != 0) {
          fprintf(stderr, "Please provide a valid result limit\n");
          return 1;
        }
        i++;
      } else if(strncmp(arg, "--max-results=", 14) == 0) {
        if(parse_positive(arg + 14, &argout->max_results) != 0) {
          fprintf(stderr, "Please provide a valid result limit\n");
          return 1;
        }
      } else if(strcmp(arg, "--size") == 0 || strcmp(arg, "-S") == 0) {
        if(i + 1 >= argc) {
          fprintf(stderr, "Please provide a size filter\n");
          return 1;
        }
        if(parse_size_spec(argout, argv[++i]) != 0) {
          fprintf(stderr, "Please provide a valid size filter\n");
          return 1;
        }
      } else if(strncmp(arg, "--size=", 7) == 0) {
        if(parse_size_spec(argout, arg + 7) != 0) {
          fprintf(stderr, "Please provide a valid size filter\n");
          return 1;
        }
      } else if(strcmp(arg, "--changed-within") == 0) {
        if(i + 1 >= argc ||
           parse_duration(argv[++i], &argout->changed_within) != 0) {
          fprintf(stderr, "Please provide a valid duration\n");
          return 1;
        }
        argout->has_changed_within= true;
      } else if(strncmp(arg, "--changed-within=", 17) == 0) {
        if(parse_duration(arg + 17, &argout->changed_within) != 0) {
          fprintf(stderr, "Please provide a valid duration\n");
          return 1;
        }
        argout->has_changed_within= true;
      } else if(strcmp(arg, "--changed-before") == 0) {
        if(i + 1 >= argc ||
           parse_duration(argv[++i], &argout->changed_before) != 0) {
          fprintf(stderr, "Please provide a valid duration\n");
          return 1;
        }
        argout->has_changed_before= true;
      } else if(strncmp(arg, "--changed-before=", 17) == 0) {
        if(parse_duration(arg + 17, &argout->changed_before) != 0) {
          fprintf(stderr, "Please provide a valid duration\n");
          return 1;
        }
        argout->has_changed_before= true;
      } else if(strcmp(arg, "--extension") == 0 || strcmp(arg, "-e") == 0) {
        if(i + 1 >= argc || add_extension(argout, argv[i + 1]) != 0) {
          fprintf(stderr, "Please provide a valid extension\n");
          return 1;
        }
        i++;
      } else if(strncmp(arg, "--extension=", 12) == 0) {
        if(add_extension(argout, arg + 12) != 0) {
          fprintf(stderr, "Please provide a valid extension\n");
          return 1;
        }
      } else if(strcmp(arg, "--ignore-file") == 0) {
        if(i + 1 >= argc || add_ignore_file(argout, argv[i + 1]) != 0) {
          fprintf(stderr, "Please provide a valid ignore file\n");
          return 1;
        }
        i++;
      } else if(strncmp(arg, "--ignore-file=", 14) == 0) {
        if(add_ignore_file(argout, arg + 14) != 0) {
          fprintf(stderr, "Please provide a valid ignore file\n");
          return 1;
        }
      } else if(strcmp(arg, "--exclude") == 0 || strcmp(arg, "-E") == 0 ||
                strcmp(arg, "--ignore") == 0 || strcmp(arg, "--ignoreg") == 0) {
        if(i + 1 >= argc || add_exclude_pattern(argout, argv[i + 1]) != 0) {
          fprintf(stderr, "Please provide a valid exclude pattern\n");
          return 1;
        }
        i++;
      } else if(strncmp(arg, "--exclude=", 10) == 0) {
        if(add_exclude_pattern(argout, arg + 10) != 0) {
          fprintf(stderr, "Please provide a valid exclude pattern\n");
          return 1;
        }
      } else if(strcmp(arg, "--ignore-contain") == 0) {
        if(i + 1 >= argc || add_ignore_contain(argout, argv[i + 1]) != 0) {
          fprintf(stderr, "Please provide a valid ignore-contain pattern\n");
          return 1;
        }
        i++;
      } else if(strncmp(arg, "--ignore-contain=", 17) == 0) {
        if(add_ignore_contain(argout, arg + 17) != 0) {
          fprintf(stderr, "Please provide a valid ignore-contain pattern\n");
          return 1;
        }
      } else if(strcmp(arg, "--and") == 0) {
        if(i + 1 >= argc || add_and_pattern(argout, argv[i + 1]) != 0) {
          return 1;
        }
        i++;
      } else if(strncmp(arg, "--and=", 6) == 0) {
        if(add_and_pattern(argout, arg + 6) != 0) return 1;
      } else if(strcmp(arg, "--one-file-system") == 0 ||
                strcmp(arg, "--same-file-system") == 0) {
        argout->one_file_system= true;
      } else if(strcmp(arg, "--long-listing") == 0 || strcmp(arg, "-l") == 0) {
        argout->long_listing= true;
      } else if(strcmp(arg, "--owner") == 0 || strcmp(arg, "-o") == 0) {
        argout->show_owner  = true;
        argout->long_listing= true;
      } else if(strcmp(arg, "--format") == 0) {
        if(i + 1 >= argc) {
          fprintf(stderr, "Please provide a format template\n");
          return 1;
        }
        argout->format= argv[++i];
      } else if(strncmp(arg, "--format=", 9) == 0) {
        argout->format= (char*)(arg + 9);
      } else if(strcmp(arg, "--sort") == 0 ||
                strcmp(arg, "--sorted") == 0) {
        argout->sort_output= true;
      } else if(strcmp(arg, "--quoted") == 0 || strcmp(arg, "-Q") == 0) {
        argout->quoted= true;
      } else if(strcmp(arg, "--hyperlink") == 0 ||
                strcmp(arg, "--hyperlinks") == 0) {
        argout->hyperlink= true;
      } else if(strcmp(arg, "--completions") == 0 ||
                strcmp(arg, "--generate-completions") == 0) {
        if(i + 1 >= argc) {
          fprintf(stderr, "Please provide a shell name\n");
          return 1;
        }
        argout->completions= argv[++i];
      } else if(strncmp(arg, "--completions=", 14) == 0) {
        argout->completions= (char*)(arg + 14);
      } else if(strcmp(arg, "--exec") == 0 || strcmp(arg, "-x") == 0) {
        if(i + 1 >= argc) {
          fprintf(stderr, "Please provide a command to execute\n");
          return 1;
        }
        argout->exec_argv = &argv[i + 1];
        argout->exec_argc = argc - i - 1;
        argout->exec_batch= false;
        break;
      } else if(strcmp(arg, "--exec-batch") == 0 || strcmp(arg, "-X") == 0) {
        if(i + 1 >= argc) {
          fprintf(stderr, "Please provide a command to execute\n");
          return 1;
        }
        argout->exec_argv = &argv[i + 1];
        argout->exec_argc = argc - i - 1;
        argout->exec_batch= true;
        break;
      } else if(strcmp(arg, "--type") == 0 || strcmp(arg, "-t") == 0) {
        if(i + 1 >= argc ||
           parse_types(argv[i + 1], &argout->type_mask) != 0) {
          fprintf(stderr, "Please provide a valid search file type\n");
          return 1;
        }
        i++;
      } else if(strncmp(arg, "--type=", 7) == 0) {
        if(parse_types(arg + 7, &argout->type_mask) != 0) {
          fprintf(stderr, "Please provide a valid search file type\n");
          return 1;
        }
      }
      continue;
    }

    if(!have_pattern) {
      if(strlen(arg) > 1024) {
        fprintf(stderr, "search pattern should be within 1024 characters\n");
        return 1;
      }
      argout->search_regex= (char*)arg;
      have_pattern= true;
    } else if(add_search_path(argout, arg) != 0) {
      return 1;
    }
  }
  return 0;
}

int get_args(struct arg_processed* argout, int argc, char** argv)
{
  assert(argout != NULL && "argout can't be null");
  argout->size_min= 0;
  argout->size_max= ULLONG_MAX;
  return get_args_impl(argout, argc, argv);
}

static void print_completions(const char* shell)
{
  if(shell == NULL) return;
  if(strcmp(shell, "bash") == 0) {
    fputs("_fs_complete() {\n"
          "  local cur=\"${COMP_WORDS[COMP_CWORD]}\"\n"
          "  COMPREPLY=( $(compgen -W \"--hidden --no-ignore --read-ignore-files --unrestricted "
          "--glob --fixed-strings --full-path --type --extension --max-depth "
          "--min-depth --threads --follow --one-file-system --size "
          "--changed-within --changed-before --exclude --ignore --ignore-file "
          "--and --absolute-path --print0 --quoted --long-listing --owner "
          "--format --sort --hyperlink --max-results --exec --exec-batch "
          "--case-sensitive --ignore-case --color --help\" -- \"$cur\") )\n"
          "}\n"
          "complete -F _fs_complete fs\n",
          stdout);
  } else if(strcmp(shell, "zsh") == 0) {
    fputs("#compdef fs\n"
          "_fs() {\n"
          "  _arguments '*: :->files'\n"
          "}\n"
          "_fs \"$@\"\n",
          stdout);
  } else if(strcmp(shell, "fish") == 0) {
    fputs("complete -c fs -l hidden -s H -d 'Include hidden entries'\n"
          "complete -c fs -l no-ignore -s I -d 'Do not respect ignore files'\n"
          "complete -c fs -l read-ignore-files -d 'Read per-directory ignore files'\n"
          "complete -c fs -l glob -s g -d 'Use glob matching'\n"
          "complete -c fs -l fixed-strings -s F -d 'Use literal matching'\n"
          "complete -c fs -l help -s h -d 'Show help'\n",
          stdout);
  }
}

int process_args(const struct arg_processed* argout)
{
  if(argout->completions != NULL) {
    print_completions(argout->completions);
  }
  if(argout->is_help) {
    print_help();
  }
  return 0;
}
