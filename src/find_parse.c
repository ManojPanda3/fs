#define _GNU_SOURCE

#include "find.h"

#include "regex.h"

#include <ctype.h>
#include <errno.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

enum FindTypeBits {
  FT_FILE  = 1u << 0,
  FT_DIR   = 1u << 1,
  FT_LINK  = 1u << 2,
  FT_SOCK  = 1u << 3,
  FT_PIPE  = 1u << 4,
  FT_BLOCK = 1u << 5,
  FT_CHAR  = 1u << 6,
};

struct find_parser {
  struct arg_processed* argout;
  struct find_program*  prog;
  int                   argc;
  char**                argv;
  int                   pos;
  bool                  failed;
  time_t                now;
};

static void parse_error(struct find_parser* p, const char* fmt, ...)
{
  if(p->failed) return;
  p->failed= true;
  fputs("fs: ", stderr);
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}

static int add_node(struct find_parser* p, enum FindNodeKind kind)
{
  if(p->prog->node_count >= MAX_FIND_NODES) {
    parse_error(p, "expression is too complex (limit %d nodes)",
                MAX_FIND_NODES);
    return -1;
  }
  int idx= p->prog->node_count++;
  struct find_node* node= &p->prog->nodes[idx];
  memset(node, 0, sizeof(*node));
  node->kind = kind;
  node->left = -1;
  node->right= -1;
  node->ival = -1;
  node->field= 0;
  return idx;
}

static int add_binary(struct find_parser* p, enum FindNodeKind kind, int left,
                      int right)
{
  int idx= add_node(p, kind);
  if(idx < 0) return -1;
  p->prog->nodes[idx].left = left;
  p->prog->nodes[idx].right= right;
  return idx;
}

static int add_unary(struct find_parser* p, enum FindNodeKind kind, int child)
{
  int idx= add_node(p, kind);
  if(idx < 0) return -1;
  p->prog->nodes[idx].left= child;
  return idx;
}

static bool all_digits(const char* s)
{
  if(*s == '\0') return false;
  for(; *s; ++s) {
    if(!isdigit((unsigned char)*s)) return false;
  }
  return true;
}

static int parse_nonnegative_int(const char* s, int* out)
{
  if(!all_digits(s)) return 1;
  errno     = 0;
  char* end = NULL;
  long  v   = strtol(s, &end, 10);
  if(errno != 0 || end == s || *end != '\0' || v < 0 || v > 1000000) {
    return 1;
  }
  *out= (int)v;
  return 0;
}

static int parse_cmp_number(const char* s, long long* value, unsigned char* cmp)
{
  if(s == NULL || *s == '\0') return 1;
  *cmp= FIND_CMP_EQ;
  if(*s == '+') {
    *cmp= FIND_CMP_GT;
    s++;
  } else if(*s == '-') {
    *cmp= FIND_CMP_LT;
    s++;
  }
  if(!all_digits(s)) return 1;
  errno     = 0;
  char* end = NULL;
  long long v= strtoll(s, &end, 10);
  if(errno != 0 || end == s || *end != '\0' || v < 0) return 1;
  *value= v;
  return 0;
}

static int parse_size_spec_find(const char* spec, long long* value,
                                unsigned long long* unit, unsigned char* cmp)
{
  const char* s= spec;
  *cmp= FIND_CMP_EQ;
  if(*s == '+') {
    *cmp= FIND_CMP_GT;
    s++;
  } else if(*s == '-') {
    *cmp= FIND_CMP_LT;
    s++;
  }
  if(!isdigit((unsigned char)*s)) return 1;
  errno= 0;
  char* end= NULL;
  long long n= strtoll(s, &end, 10);
  if(errno != 0 || end == s || n < 0) return 1;
  unsigned long long mult= 512ULL; /* GNU find default: 512-byte blocks */
  if(*end != '\0') {
    if(end[1] != '\0') return 1;
    switch(*end) {
    case 'b': mult= 512ULL; break;
    case 'c': mult= 1ULL; break;
    case 'w': mult= 2ULL; break;
    case 'k': mult= 1024ULL; break;
    case 'M': mult= 1024ULL * 1024ULL; break;
    case 'G': mult= 1024ULL * 1024ULL * 1024ULL; break;
    case 'T': mult= 1024ULL * 1024ULL * 1024ULL * 1024ULL; break;
    default: return 1;
    }
  }
  *value= n;
  *unit = mult;
  return 0;
}

static int parse_time_argument(struct find_parser* p, const char* spec,
                               struct timespec* out)
{
  if(spec == NULL || *spec == '\0') return 1;
  if(spec[0] == '@') {
    errno      = 0;
    char* end  = NULL;
    long long s= strtoll(spec + 1, &end, 10);
    if(errno != 0 || end == spec + 1) return 1;
    long ns= 0;
    if(*end == '.') {
      const char* frac= end + 1;
      long        acc = 0;
      int         dig = 0;
      while(isdigit((unsigned char)*frac) && dig < 9) {
        acc= acc * 10 + (*frac - '0');
        frac++;
        dig++;
      }
      while(dig < 9) {
        acc*= 10;
        dig++;
      }
      ns= acc;
      if(*frac != '\0') return 1;
    } else if(*end != '\0') {
      return 1;
    }
    out->tv_sec = (time_t)s;
    out->tv_nsec= ns;
    return 0;
  }
  if(strcmp(spec, "now") == 0) {
    out->tv_sec = p->now;
    out->tv_nsec= 0;
    return 0;
  }
  time_t base= p->now;
  if(strcmp(spec, "yesterday") == 0) {
    out->tv_sec = base - 86400;
    out->tv_nsec= 0;
    return 0;
  }
  if(strcmp(spec, "today") == 0) {
    out->tv_sec = base;
    out->tv_nsec= 0;
    return 0;
  }
  if(strcmp(spec, "tomorrow") == 0) {
    out->tv_sec = base + 86400;
    out->tv_nsec= 0;
    return 0;
  }
  /* Relative forms such as "-1 day" or "2 hours ago". */
  if(spec[0] == '+' || spec[0] == '-' || isdigit((unsigned char)spec[0])) {
    long long amount= 0;
    char*     end   = NULL;
    errno           = 0;
    amount          = strtoll(spec, &end, 10);
    if(errno == 0 && end != spec) {
      while(*end == ' ') end++;
      const char* unit= end;
      size_t      len = strlen(unit);
      bool        ago = false;
      if(len > 3 && strcmp(unit + len - 4, " ago") == 0) {
        ago = true;
        len-= 4;
      }
      long long mult= -1;
      if((len == 1 && unit[0] == 's') ||
         (len == 3 && strncmp(unit, "sec", 3) == 0) ||
         (len == 6 && strncmp(unit, "second", 6) == 0)) {
        mult= 1;
      } else if((len == 3 && strncmp(unit, "min", 3) == 0) ||
                (len == 6 && strncmp(unit, "minute", 6) == 0)) {
        mult= 60;
      } else if((len == 1 && unit[0] == 'h') ||
                (len == 4 && strncmp(unit, "hour", 4) == 0)) {
        mult= 3600;
      } else if((len == 1 && unit[0] == 'd') ||
                (len == 3 && strncmp(unit, "day", 3) == 0)) {
        mult= 86400;
      } else if((len == 1 && unit[0] == 'w') ||
                (len == 4 && strncmp(unit, "week", 4) == 0)) {
        mult= 7 * 86400;
      } else if((len == 5 && strncmp(unit, "month", 5) == 0)) {
        mult= 30LL * 86400;
      } else if((len == 1 && unit[0] == 'y') ||
                (len == 4 && strncmp(unit, "year", 4) == 0)) {
        mult= 365LL * 86400;
      }
      if(mult > 0) {
        if(ago) amount= -amount;
        out->tv_sec = (time_t)(base + amount * mult);
        out->tv_nsec= 0;
        return 0;
      }
    }
  }

  static const char* const formats[]= {
      "%Y-%m-%d %H:%M:%S",
      "%Y-%m-%dT%H:%M:%S",
      "%Y-%m-%d %H:%M",
      "%Y-%m-%dT%H:%M",
      "%Y-%m-%d",
      "%Y%m%d%H%M.%S",
      "%Y%m%d%H%M%S",
      "%b %d %Y",
      "%b %d %H:%M %Y",
      NULL,
  };
  for(int i= 0; formats[i] != NULL; ++i) {
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_isdst= -1;
    char* end= strptime(spec, formats[i], &tm);
    if(end != NULL) {
      while(*end == ' ') end++;
      if(*end == '\0') {
        time_t t= mktime(&tm);
        if(t == (time_t)-1) return 1;
        out->tv_sec = t;
        out->tv_nsec= 0;
        return 0;
      }
    }
  }
  return 1;
}

static int parse_type_bits(const char* spec, unsigned long long* bits)
{
  unsigned long long mask= 0;
  if(spec == NULL || *spec == '\0') return 1;
  for(const char* p= spec; *p; ++p) {
    if(*p == ',') continue;
    switch(*p) {
    case 'f': mask|= FT_FILE; break;
    case 'd': mask|= FT_DIR; break;
    case 'l': mask|= FT_LINK; break;
    case 's': mask|= FT_SOCK; break;
    case 'p': mask|= FT_PIPE; break;
    case 'b': mask|= FT_BLOCK; break;
    case 'c': mask|= FT_CHAR; break;
    case 'D': mask|= 0; break; /* door: not available on this platform */
    default: return 1;
    }
  }
  if(mask == 0 && strchr(spec, 'D') == NULL) return 1;
  *bits= mask;
  return 0;
}

/* Symbolic/mode argument for -perm. */
static int parse_symbolic_mode(const char* spec, unsigned int* out)
{
  unsigned int mode= 0;
  const char*  p   = spec;
  while(*p) {
    const char* comma= strchr(p, ',');
    size_t      len  = comma ? (size_t)(comma - p) : strlen(p);
    if(len == 0) return 1;
    char clause[128];
    if(len >= sizeof(clause)) return 1;
    memcpy(clause, p, len);
    clause[len]= '\0';

    char* c= clause;
    int   who= 0;
    while(*c == 'u' || *c == 'g' || *c == 'o' || *c == 'a') {
      if(*c == 'u') who|= 1;
      else if(*c == 'g') who|= 2;
      else if(*c == 'o') who|= 4;
      else if(*c == 'a') who|= 7;
      c++;
    }
    if(who == 0) who= 7;

    bool saw_op= false;
    while(*c) {
      char op= *c++;
      if(op != '=' && op != '+' && op != '-') return 1;
      saw_op= true;
      unsigned int perms_r= 0, perms_w= 0, perms_x= 0;
      unsigned int special= 0;
      while(*c && *c != '=' && *c != '+' && *c != '-') {
        char ch= *c++;
        if(ch == 'r') perms_r= 1;
        else if(ch == 'w') perms_w= 1;
        else if(ch == 'x' || ch == 'X') perms_x= 1;
        else if(ch == 's') {
          if(who & 1) special|= 04000u;
          if(who & 2) special|= 02000u;
        } else if(ch == 't') {
          special|= 01000u;
        } else if(ch == 'u' || ch == 'g' || ch == 'o') {
          /* Copy bits from another permission class (from zero base). */
        } else {
          return 1;
        }
      }
      unsigned int bits= 0;
      if(who & 1) {
        if(perms_r) bits|= 0400u;
        if(perms_w) bits|= 0200u;
        if(perms_x) bits|= 0100u;
      }
      if(who & 2) {
        if(perms_r) bits|= 0040u;
        if(perms_w) bits|= 0020u;
        if(perms_x) bits|= 0010u;
      }
      if(who & 4) {
        if(perms_r) bits|= 0004u;
        if(perms_w) bits|= 0002u;
        if(perms_x) bits|= 0001u;
      }
      unsigned int who_bits= 0;
      if(who & 1) who_bits|= 0700u;
      if(who & 2) who_bits|= 0070u;
      if(who & 4) who_bits|= 0007u;
      unsigned int special_bits= 07000u;
      if(op == '=') {
        mode&= ~who_bits;
        if(who & 1) mode&= ~04000u;
        if(who & 2) mode&= ~02000u;
        if(who & 4) mode&= ~01000u;
        mode|= bits | (special & special_bits);
      } else if(op == '+') {
        mode|= bits | special;
      } else {
        mode&= ~(bits | special);
      }
    }
    if(!saw_op) return 1;
    if(comma == NULL) break;
    p= comma + 1;
  }
  *out= mode;
  return 0;
}

static int parse_perm_spec(const char* spec, unsigned int* mode,
                           unsigned char* perm_mode, unsigned char* cmp)
{
  if(spec == NULL || *spec == '\0') return 1;
  *cmp= FIND_CMP_EQ;
  const char* s= spec;
  *perm_mode= 0; /* exact */
  if(s[0] == '/' && s[1] != '\0') {
    *perm_mode= 2; /* any */
    s++;
  } else if(s[0] == '-' && s[1] != '\0') {
    *perm_mode= 1; /* all */
    s++;
  } else if(s[0] == '+' && s[1] != '\0' && isdigit((unsigned char)s[1])) {
    *perm_mode= 2; /* legacy any-bits numeric */
    s++;
  }
  if(*s == '\0') return 1;

  bool octal= true;
  for(const char* p= s; *p; ++p) {
    if(*p < '0' || *p > '7') {
      octal= false;
      break;
    }
  }
  if(octal) {
    errno          = 0;
    char*     end  = NULL;
    unsigned long v= strtoul(s, &end, 8);
    if(errno != 0 || end == s || *end != '\0' || v > 07777) return 1;
    *mode= (unsigned int)v;
    return 0;
  }
  return parse_symbolic_mode(s, mode);
}

static int add_root(struct find_parser* p, const char* path)
{
  if(p->prog->root_count >= MAX_FIND_ROOTS) {
    parse_error(p, "too many starting points (limit %d)", MAX_FIND_ROOTS);
    return 1;
  }
  size_t len= strlen(path);
  if(p->prog->root_arena_used + len + 1 > FIND_ROOT_ARENA_BYTES) {
    parse_error(p, "starting points exceed storage limit");
    return 1;
  }
  char* copy= p->prog->root_arena + p->prog->root_arena_used;
  memcpy(copy, path, len + 1);
  p->prog->root_arena_used+= len + 1;
  p->prog->roots[p->prog->root_count++]= copy;
  return 0;
}

static int load_files0_roots(struct find_parser* p)
{
  if(!p->prog->files0_from_seen) return 0;
  const char* path= p->prog->files0_from;
  FILE*       f   = NULL;
  bool        close_file= true;
  if(strcmp(path, "-") == 0) {
    f         = stdin;
    close_file= false;
  } else {
    f= fopen(path, "rb");
    if(f == NULL) {
      parse_error(p, "cannot open %s: %s", path, strerror(errno));
      return 1;
    }
  }

  char   buf[PATH_MAX];
  size_t len= 0;
  bool   any= false;
  int    ch;
  while((ch= fgetc(f)) != EOF) {
    if(ch == '\0') {
      buf[len]= '\0';
      if(len > 0) {
        if(add_root(p, buf) != 0) {
          if(close_file) fclose(f);
          return 1;
        }
        any= true;
      } else {
        parse_error(p, "empty path in -files0-from input");
        if(close_file) fclose(f);
        return 1;
      }
      len= 0;
      continue;
    }
    if(len + 1 >= sizeof(buf)) {
      parse_error(p, "path in -files0-from input is too long");
      if(close_file) fclose(f);
      return 1;
    }
    buf[len++]= (char)ch;
  }
  if(len > 0) {
    buf[len]= '\0';
    if(add_root(p, buf) != 0) {
      if(close_file) fclose(f);
      return 1;
    }
    any= true;
  }
  (void)any;
  if(close_file) fclose(f);
  return 0;
}

static const char* take_raw_arg(struct find_parser* p, const char* option)
{
  if(p->pos >= p->argc) {
    parse_error(p, "missing argument to `%s'", option);
    return NULL;
  }
  return p->argv[p->pos++];
}

static int handle_global(struct find_parser* p, const char* tok)
{
  struct find_program* prog= p->prog;
  if(strcmp(tok, "-H") == 0) {
    p->argout->follow_links  = false;
    p->argout->follow_cmdline= true;
    p->pos++;
    return 1;
  }
  if(strcmp(tok, "-L") == 0) {
    p->argout->follow_links  = true;
    p->argout->follow_cmdline= true;
    p->pos++;
    return 1;
  }
  if(strcmp(tok, "-P") == 0) {
    p->argout->follow_links  = false;
    p->argout->follow_cmdline= false;
    p->pos++;
    return 1;
  }
  if(strcmp(tok, "-maxdepth") == 0) {
    p->pos++;
    const char* v= take_raw_arg(p, tok);
    if(v == NULL) return -1;
    if(parse_nonnegative_int(v, &prog->maxdepth) != 0) {
      parse_error(p, "invalid argument `%s' to `-maxdepth'", v);
      return -1;
    }
    return 1;
  }
  if(strcmp(tok, "-mindepth") == 0) {
    p->pos++;
    const char* v= take_raw_arg(p, tok);
    if(v == NULL) return -1;
    if(parse_nonnegative_int(v, &prog->mindepth) != 0) {
      parse_error(p, "invalid argument `%s' to `-mindepth'", v);
      return -1;
    }
    return 1;
  }
  if(strcmp(tok, "-depth") == 0) {
    prog->depth_first= true;
    p->pos++;
    return 1;
  }
  if(strcmp(tok, "-xdev") == 0 || strcmp(tok, "-mount") == 0) {
    prog->xdev= true;
    prog->need_flags|= FIND_REQ_META;
    p->pos++;
    return 1;
  }
  if(strcmp(tok, "-follow") == 0) {
    p->argout->follow_links  = true;
    p->argout->follow_cmdline= true;
    p->pos++;
    return 1;
  }
  if(strcmp(tok, "-daystart") == 0) {
    prog->daystart= true;
    p->pos++;
    return 1;
  }
  if(strcmp(tok, "-ignore_readdir_race") == 0) {
    prog->ignore_readdir_race= true;
    p->pos++;
    return 1;
  }
  if(strcmp(tok, "-noignore_readdir_race") == 0) {
    prog->ignore_readdir_race= false;
    p->pos++;
    return 1;
  }
  if(strcmp(tok, "-noleaf") == 0) {
    p->pos++;
    return 1;
  }
  if(strcmp(tok, "-warn") == 0) {
    prog->warn= true;
    p->pos++;
    return 1;
  }
  if(strcmp(tok, "-nowarn") == 0) {
    prog->warn= false;
    p->pos++;
    return 1;
  }
  if(strcmp(tok, "-regextype") == 0) {
    p->pos++;
    const char* v= take_raw_arg(p, tok);
    if(v == NULL) return -1;
    static const char* const types[]= {
        "findutils-default", "ed", "emacs", "gnu-awk", "grep",
        "posix-awk", "awk", "posix-basic", "posix-egrep", "egrep",
        "posix-extended", "posix-minimal-basic", "sed", NULL,
    };
    bool ok= false;
    for(int i= 0; types[i] != NULL; ++i) {
      if(strcmp(v, types[i]) == 0) {
        ok= true;
        break;
      }
    }
    if(!ok) {
      parse_error(p, "unknown regular expression type `%s'", v);
      return -1;
    }
    return 1;
  }
  if(strcmp(tok, "-files0-from") == 0) {
    p->pos++;
    const char* v= take_raw_arg(p, tok);
    if(v == NULL) return -1;
    if(prog->files0_from_seen) {
      parse_error(p, "only one -files0-from option is allowed");
      return -1;
    }
    prog->files0_from_seen= true;
    prog->files0_from= v;
    return 1;
  }
  return 0;
}

static const char* peek_token(struct find_parser* p)
{
  while(p->pos < p->argc) {
    int rc= handle_global(p, p->argv[p->pos]);
    if(rc < 0) return NULL;
    if(rc > 0) continue;
    return p->argv[p->pos];
  }
  return NULL;
}

static int parse_comma(struct find_parser* p);

static int add_predicate_value(struct find_parser* p, enum FindNodeKind kind,
                               const char* token)
{
  p->pos++; /* consume predicate token */
  const char* value= take_raw_arg(p, token);
  if(value == NULL) return -1;
  int idx= add_node(p, kind);
  if(idx < 0) return -1;
  p->prog->nodes[idx].str= value;
  return idx;
}

static int parse_exec(struct find_parser* p, const char* tok,
                      enum FindNodeKind kind, bool is_ok)
{
  p->pos++;
  int start= p->pos;
  bool batch= false;
  bool terminated= false;
  while(p->pos < p->argc) {
    const char* a= p->argv[p->pos];
    if(strcmp(a, ";") == 0) {
      terminated= true;
      break;
    }
    if(strcmp(a, "+") == 0 && !is_ok) {
      batch    = true;
      terminated= true;
      break;
    }
    p->pos++;
  }
  if(!terminated) {
    parse_error(p, "%s: missing terminating `;' or `+'", tok);
    return -1;
  }
  int count= p->pos - start;
  p->pos++; /* consume terminator */
  if(count <= 0) {
    parse_error(p, "%s: missing command", tok);
    return -1;
  }
  if(count > MAX_FIND_EXEC_ARGS) {
    parse_error(p, "%s: too many command arguments", tok);
    return -1;
  }
  if(batch) {
    if(strcmp(p->argv[start + count - 1], "{}") != 0) {
      parse_error(p, "%s: `+' must be preceded by `{}'", tok);
      return -1;
    }
    for(int i= 0; i < count - 1; ++i) {
      if(strstr(p->argv[start + i], "{}") != NULL) {
        parse_error(p,
                    "%s: only one `{}' is allowed with `+' and it must be "
                    "the last command argument",
                    tok);
        return -1;
      }
    }
    if(p->prog->batch_count >= MAX_FIND_BATCHES) {
      parse_error(p, "too many batch actions (limit %d)", MAX_FIND_BATCHES);
      return -1;
    }
  }
  int idx= add_node(p, kind);
  if(idx < 0) return -1;
  struct find_node* node= &p->prog->nodes[idx];
  node->argv= &p->argv[start];
  node->argc= count;
  if(batch) {
    node->flags|= FIND_FLAG_EXEC_BATCH;
    node->ival= p->prog->batch_count++;
  }
  p->prog->has_action= true;
  return idx;
}

static bool printf_requires_meta(const char* fmt)
{
  if(fmt == NULL) return false;
  for(const char* p= fmt; *p; ++p) {
    if(*p != '%') continue;
    p++;
    if(*p == '%') continue;
    /* Skip flags, width and precision. */
    while(*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') p++;
    while(isdigit((unsigned char)*p)) p++;
    if(*p == '.') {
      p++;
      while(isdigit((unsigned char)*p)) p++;
    }
    if(*p == '\0') break;
    char spec= *p;
    if(spec == 'T' || spec == 'A' || spec == 'C') {
      if(p[1] != '\0') p++;
      continue;
    }
    switch(spec) {
    case 'p':
    case 'f':
    case 'h':
    case 'H':
    case 'P':
    case 'd':
    case 'y':
    case 'l':
    case '%':
      break;
    default: return true;
    }
  }
  return false;
}

static bool printf_requires_link(const char* fmt)
{
  if(fmt == NULL) return false;
  for(const char* p= fmt; *p; ++p) {
    if(*p == '%' && p[1] != '%') {
      const char* q= p + 1;
      while(*q == '-' || *q == '+' || *q == ' ' || *q == '#' || *q == '0') q++;
      while(isdigit((unsigned char)*q)) q++;
      if(*q == '.') {
        q++;
        while(isdigit((unsigned char)*q)) q++;
      }
      if(*q == 'l') return true;
    }
  }
  return false;
}

static void require_printf_fields(struct find_parser* p, const char* fmt)
{
  if(fmt == NULL) return;
  if(printf_requires_meta(fmt)) p->prog->need_flags|= FIND_REQ_META;
  if(printf_requires_link(fmt)) p->prog->need_flags|= FIND_REQ_LINK;
}

static int parse_printf_node(struct find_parser* p, const char* tok,
                             enum FindNodeKind kind, bool takes_file)
{
  p->pos++;
  const char* file= NULL;
  if(takes_file) {
    file= take_raw_arg(p, tok);
    if(file == NULL) return -1;
  }
  const char* fmt= take_raw_arg(p, tok);
  if(fmt == NULL) return -1;
  int idx= add_node(p, kind);
  if(idx < 0) return -1;
  struct find_node* node= &p->prog->nodes[idx];
  node->str = fmt;
  node->str2= file;
  if(takes_file) {
    if(p->prog->output_count >= MAX_FIND_OUTPUTS) {
      parse_error(p, "too many output files (limit %d)", MAX_FIND_OUTPUTS);
      return -1;
    }
    node->ival= p->prog->output_count++;
  }
  require_printf_fields(p, fmt);
  p->prog->has_action= true;
  return idx;
}

static int parse_simple_output_file(struct find_parser* p, const char* tok,
                                    enum FindNodeKind kind)
{
  p->pos++;
  const char* file= take_raw_arg(p, tok);
  if(file == NULL) return -1;
  int idx= add_node(p, kind);
  if(idx < 0) return -1;
  struct find_node* node= &p->prog->nodes[idx];
  node->str= file;
  if(p->prog->output_count >= MAX_FIND_OUTPUTS) {
    parse_error(p, "too many output files (limit %d)", MAX_FIND_OUTPUTS);
    return -1;
  }
  node->ival= p->prog->output_count++;
  if(kind == FN_FLS || kind == FN_FPRINTF) p->prog->need_flags|= FIND_REQ_META;
  if(kind == FN_FLS) p->prog->need_flags|= FIND_REQ_LINK;
  p->prog->has_action= true;
  return idx;
}

static int parse_regex_node(struct find_parser* p, const char* tok, bool icase)
{
  p->pos++;
  const char* pattern= take_raw_arg(p, tok);
  if(pattern == NULL) return -1;
  const char* error= NULL;
  struct fs_regex* re=
      fs_regex_compile(pattern, icase, true, &error);
  if(re == NULL) {
    parse_error(p, "invalid regular expression `%s': %s", pattern,
                error != NULL ? error : "parse error");
    return -1;
  }
  int idx= add_node(p, icase ? FN_IREGEX : FN_REGEX);
  if(idx < 0) {
    fs_regex_free(re);
    return -1;
  }
  p->prog->nodes[idx].regex= re;
  p->prog->nodes[idx].str  = pattern;
  p->prog->regex_count++;
  return idx;
}

static int parse_newer_node(struct find_parser* p, const char* tok)
{
  enum FindNodeKind unused_kind= FN_NEWER;
  (void)unused_kind;
  p->pos++;
  unsigned char x_field= FIND_TIME_MTIME;
  unsigned char y_field= FIND_TIME_MTIME;
  bool          y_is_time= false;
  bool          is_ref_file= false;

  if(strcmp(tok, "-newer") == 0) {
    is_ref_file= true;
  } else if(strcmp(tok, "-anewer") == 0) {
    x_field= FIND_TIME_ATIME;
    is_ref_file= true;
  } else if(strcmp(tok, "-cnewer") == 0) {
    x_field= FIND_TIME_CTIME;
    is_ref_file= true;
  } else if(strncmp(tok, "-newer", 6) == 0 && strlen(tok) == 8) {
    char x= tok[6];
    char y= tok[7];
    if(x == 'a') x_field= FIND_TIME_ATIME;
    else if(x == 'c') x_field= FIND_TIME_CTIME;
    else if(x == 'm') x_field= FIND_TIME_MTIME;
    else {
      parse_error(p, "unsupported timestamp field in `%s'", tok);
      return -1;
    }
    if(y == 't') y_is_time= true;
    else if(y == 'a') y_field= FIND_TIME_ATIME;
    else if(y == 'c') y_field= FIND_TIME_CTIME;
    else if(y == 'm') y_field= FIND_TIME_MTIME;
    else {
      parse_error(p, "unsupported timestamp field in `%s'", tok);
      return -1;
    }
  } else {
    parse_error(p, "unknown predicate `%s'", tok);
    return -1;
  }

  const char* value= take_raw_arg(p, tok);
  if(value == NULL) return -1;

  struct timespec ts;
  memset(&ts, 0, sizeof(ts));
  if(y_is_time) {
    if(parse_time_argument(p, value, &ts) != 0) {
      parse_error(p, "invalid timestamp `%s'", value);
      return -1;
    }
  } else if(is_ref_file) {
    struct stat st;
    if(stat(value, &st) != 0) {
      parse_error(p, "cannot stat `%s': %s", value, strerror(errno));
      return -1;
    }
    if(y_field == FIND_TIME_ATIME) ts= st.st_atim;
    else if(y_field == FIND_TIME_CTIME) ts= st.st_ctim;
    else ts= st.st_mtim;
  } else {
    struct stat st;
    if(stat(value, &st) != 0) {
      parse_error(p, "cannot stat `%s': %s", value, strerror(errno));
      return -1;
    }
    if(y_field == FIND_TIME_ATIME) ts= st.st_atim;
    else if(y_field == FIND_TIME_CTIME) ts= st.st_ctim;
    else ts= st.st_mtim;
  }

  int idx= add_node(p, FN_NEWER);
  if(idx < 0) return -1;
  struct find_node* node= &p->prog->nodes[idx];
  node->field = x_field;
  node->ival64= (long long)ts.tv_sec;
  node->uval  = (unsigned long long)ts.tv_nsec;
  p->prog->need_flags|= FIND_REQ_META;
  return idx;
}

static int parse_primary(struct find_parser* p)
{
  const char* tok= peek_token(p);
  if(tok == NULL) {
    if(!p->failed) parse_error(p, "expected an expression");
    return -1;
  }
  if(strcmp(tok, "(") == 0) {
    p->pos++;
    int child= parse_comma(p);
    if(child < 0) return -1;
    const char* close= peek_token(p);
    if(close == NULL || strcmp(close, ")") != 0) {
      parse_error(p, "missing `)'");
      return -1;
    }
    p->pos++;
    return child;
  }
  if(strcmp(tok, "!") == 0 || strcmp(tok, "-not") == 0) {
    p->pos++;
    int child= parse_primary(p);
    if(child < 0) return -1;
    return add_unary(p, FN_NOT, child);
  }
  if(strcmp(tok, ")") == 0 || strcmp(tok, ",") == 0 ||
     strcmp(tok, "-a") == 0 || strcmp(tok, "-and") == 0 ||
     strcmp(tok, "-o") == 0 || strcmp(tok, "-or") == 0) {
    parse_error(p, "unexpected operator `%s'", tok);
    return -1;
  }

  if(strcmp(tok, "-name") == 0) {
    return add_predicate_value(p, FN_NAME, tok);
  }
  if(strcmp(tok, "-iname") == 0) {
    return add_predicate_value(p, FN_INAME, tok);
  }
  if(strcmp(tok, "-path") == 0 || strcmp(tok, "-wholename") == 0) {
    return add_predicate_value(p, FN_PATH, tok);
  }
  if(strcmp(tok, "-ipath") == 0 || strcmp(tok, "-iwholename") == 0) {
    return add_predicate_value(p, FN_IPATH, tok);
  }
  if(strcmp(tok, "-lname") == 0) {
    int idx= add_predicate_value(p, FN_LNAME, tok);
    if(idx >= 0) p->prog->need_flags|= FIND_REQ_LINK;
    return idx;
  }
  if(strcmp(tok, "-ilname") == 0) {
    int idx= add_predicate_value(p, FN_ILNAME, tok);
    if(idx >= 0) p->prog->need_flags|= FIND_REQ_LINK;
    return idx;
  }
  if(strcmp(tok, "-regex") == 0) return parse_regex_node(p, tok, false);
  if(strcmp(tok, "-iregex") == 0) return parse_regex_node(p, tok, true);

  if(strcmp(tok, "-type") == 0 || strcmp(tok, "-xtype") == 0) {
    bool is_xtype= strcmp(tok, "-xtype") == 0;
    p->pos++;
    const char* value= take_raw_arg(p, tok);
    if(value == NULL) return -1;
    unsigned long long bits;
    if(parse_type_bits(value, &bits) != 0) {
      parse_error(p, "invalid argument `%s' to `%s'", value, tok);
      return -1;
    }
    int idx= add_node(p, is_xtype ? FN_XTYPE : FN_TYPE);
    if(idx < 0) return -1;
    p->prog->nodes[idx].uval= bits;
    if(is_xtype) p->prog->need_flags|= FIND_REQ_TARGET;
    return idx;
  }
  if(strcmp(tok, "-size") == 0) {
    p->pos++;
    const char* value= take_raw_arg(p, tok);
    if(value == NULL) return -1;
    long long n;
    unsigned long long unit;
    unsigned char cmp;
    if(parse_size_spec_find(value, &n, &unit, &cmp) != 0) {
      parse_error(p, "invalid argument `%s' to `-size'", value);
      return -1;
    }
    int idx= add_node(p, FN_SIZE);
    if(idx < 0) return -1;
    struct find_node* node= &p->prog->nodes[idx];
    node->ival64= n;
    node->uval  = unit;
    node->cmp   = cmp;
    p->prog->need_flags|= FIND_REQ_META;
    return idx;
  }
  if(strcmp(tok, "-empty") == 0) {
    p->pos++;
    p->prog->need_flags|= FIND_REQ_META | FIND_REQ_EMPTYDIR;
    return add_node(p, FN_EMPTY);
  }
  if(strcmp(tok, "-perm") == 0) {
    p->pos++;
    const char* value= take_raw_arg(p, tok);
    if(value == NULL) return -1;
    unsigned int mode;
    unsigned char perm_mode, cmp;
    if(parse_perm_spec(value, &mode, &perm_mode, &cmp) != 0) {
      parse_error(p, "invalid mode `%s' for -perm", value);
      return -1;
    }
    int idx= add_node(p, FN_PERM);
    if(idx < 0) return -1;
    p->prog->nodes[idx].uval = mode;
    p->prog->nodes[idx].field= perm_mode;
    p->prog->nodes[idx].cmp  = cmp;
    p->prog->need_flags|= FIND_REQ_META;
    return idx;
  }
  if(strcmp(tok, "-user") == 0 || strcmp(tok, "-group") == 0) {
    bool is_user= strcmp(tok, "-user") == 0;
    p->pos++;
    const char* value= take_raw_arg(p, tok);
    if(value == NULL) return -1;
    unsigned long long id= 0;
    if(all_digits(value)) {
      errno          = 0;
      char*     end  = NULL;
      unsigned long long v= strtoull(value, &end, 10);
      if(errno != 0 || end == value || *end != '\0') {
        parse_error(p, "invalid %s `%s'", is_user ? "user" : "group", value);
        return -1;
      }
      id= v;
    } else if(is_user) {
      struct passwd* pw= getpwnam(value);
      if(pw == NULL) {
        parse_error(p, "unknown user `%s'", value);
        return -1;
      }
      id= (unsigned long long)pw->pw_uid;
    } else {
      struct group* gr= getgrnam(value);
      if(gr == NULL) {
        parse_error(p, "unknown group `%s'", value);
        return -1;
      }
      id= (unsigned long long)gr->gr_gid;
    }
    int idx= add_node(p, is_user ? FN_USER : FN_GROUP);
    if(idx < 0) return -1;
    p->prog->nodes[idx].uval= id;
    p->prog->need_flags|= FIND_REQ_META;
    return idx;
  }
  if(strcmp(tok, "-uid") == 0 || strcmp(tok, "-gid") == 0) {
    bool is_uid= strcmp(tok, "-uid") == 0;
    p->pos++;
    const char* value= take_raw_arg(p, tok);
    if(value == NULL) return -1;
    long long n;
    unsigned char cmp;
    if(parse_cmp_number(value, &n, &cmp) != 0) {
      parse_error(p, "invalid argument `%s' to `%s'", value, tok);
      return -1;
    }
    int idx= add_node(p, is_uid ? FN_UID : FN_GID);
    if(idx < 0) return -1;
    p->prog->nodes[idx].uval= (unsigned long long)n;
    p->prog->nodes[idx].cmp = cmp;
    p->prog->need_flags|= FIND_REQ_META;
    return idx;
  }
  if(strcmp(tok, "-nouser") == 0) {
    p->pos++;
    p->prog->need_flags|= FIND_REQ_META;
    return add_node(p, FN_NOUSER);
  }
  if(strcmp(tok, "-nogroup") == 0) {
    p->pos++;
    p->prog->need_flags|= FIND_REQ_META;
    return add_node(p, FN_NOGROUP);
  }
  if(strcmp(tok, "-readable") == 0 || strcmp(tok, "-writable") == 0 ||
     strcmp(tok, "-executable") == 0) {
    enum FindNodeKind kind= FN_READABLE;
    if(strcmp(tok, "-writable") == 0) kind= FN_WRITABLE;
    else if(strcmp(tok, "-executable") == 0) kind= FN_EXECUTABLE;
    p->pos++;
    return add_node(p, kind);
  }
  if(strcmp(tok, "-links") == 0) {
    p->pos++;
    const char* value= take_raw_arg(p, tok);
    if(value == NULL) return -1;
    long long n;
    unsigned char cmp;
    if(parse_cmp_number(value, &n, &cmp) != 0) {
      parse_error(p, "invalid argument `%s' to `-links'", value);
      return -1;
    }
    int idx= add_node(p, FN_LINKS);
    if(idx < 0) return -1;
    p->prog->nodes[idx].ival64= n;
    p->prog->nodes[idx].cmp   = cmp;
    p->prog->need_flags|= FIND_REQ_META;
    return idx;
  }
  if(strcmp(tok, "-inum") == 0) {
    p->pos++;
    const char* value= take_raw_arg(p, tok);
    if(value == NULL) return -1;
    long long n;
    unsigned char cmp;
    if(parse_cmp_number(value, &n, &cmp) != 0) {
      parse_error(p, "invalid argument `%s' to `-inum'", value);
      return -1;
    }
    int idx= add_node(p, FN_INUM);
    if(idx < 0) return -1;
    p->prog->nodes[idx].uval= (unsigned long long)n;
    p->prog->nodes[idx].cmp = cmp;
    p->prog->need_flags|= FIND_REQ_META;
    return idx;
  }
  if(strcmp(tok, "-samefile") == 0) {
    p->pos++;
    const char* value= take_raw_arg(p, tok);
    if(value == NULL) return -1;
    struct stat st;
    if(stat(value, &st) != 0) {
      parse_error(p, "cannot stat `%s': %s", value, strerror(errno));
      return -1;
    }
    int idx= add_node(p, FN_SAMEFILE);
    if(idx < 0) return -1;
    p->prog->nodes[idx].uval = (unsigned long long)st.st_dev;
    p->prog->nodes[idx].uval2= (unsigned long long)st.st_ino;
    p->prog->need_flags|= FIND_REQ_META;
    return idx;
  }
  if(strncmp(tok, "-newer", 6) == 0) {
    return parse_newer_node(p, tok);
  }
  if(strcmp(tok, "-mtime") == 0 || strcmp(tok, "-atime") == 0 ||
     strcmp(tok, "-ctime") == 0 || strcmp(tok, "-mmin") == 0 ||
     strcmp(tok, "-amin") == 0 || strcmp(tok, "-cmin") == 0) {
    p->pos++;
    const char* value= take_raw_arg(p, tok);
    if(value == NULL) return -1;
    long long n;
    unsigned char cmp;
    if(parse_cmp_number(value, &n, &cmp) != 0) {
      parse_error(p, "invalid argument `%s' to `%s'", value, tok);
      return -1;
    }
    int idx= add_node(p, FN_TIME);
    if(idx < 0) return -1;
    struct find_node* node= &p->prog->nodes[idx];
    if(tok[1] == 'm') node->field= FIND_TIME_MTIME;
    else if(tok[1] == 'a') node->field= FIND_TIME_ATIME;
    else node->field= FIND_TIME_CTIME;
    node->ival64= n;
    node->uval  = (tok[2] == 'm' && tok[3] == 'i') ? 60ULL : 86400ULL;
    node->cmp   = cmp;
    p->prog->need_flags|= FIND_REQ_META;
    return idx;
  }
  if(strcmp(tok, "-fstype") == 0) {
    int idx= add_predicate_value(p, FN_FSTYPE, tok);
    if(idx >= 0) p->prog->need_flags|= FIND_REQ_META;
    return idx;
  }
  if(strcmp(tok, "-printf") == 0) {
    return parse_printf_node(p, tok, FN_PRINTF, false);
  }
  if(strcmp(tok, "-fprintf") == 0) {
    return parse_printf_node(p, tok, FN_FPRINTF, true);
  }
  if(strcmp(tok, "-fprint") == 0) {
    return parse_simple_output_file(p, tok, FN_FPRINT);
  }
  if(strcmp(tok, "-fprint0") == 0) {
    return parse_simple_output_file(p, tok, FN_FPRINT0);
  }
  if(strcmp(tok, "-fls") == 0) {
    return parse_simple_output_file(p, tok, FN_FLS);
  }
  if(strcmp(tok, "-ls") == 0) {
    p->pos++;
    p->prog->need_flags|= FIND_REQ_META | FIND_REQ_LINK;
    p->prog->has_action= true;
    return add_node(p, FN_LS);
  }
  if(strcmp(tok, "-print") == 0) {
    p->pos++;
    p->prog->has_action= true;
    return add_node(p, FN_PRINT);
  }
  if(strcmp(tok, "-print0") == 0) {
    p->pos++;
    p->prog->has_action= true;
    return add_node(p, FN_PRINT0);
  }
  if(strcmp(tok, "-exec") == 0) {
    return parse_exec(p, tok, FN_EXEC, false);
  }
  if(strcmp(tok, "-execdir") == 0) {
    return parse_exec(p, tok, FN_EXECDIR, false);
  }
  if(strcmp(tok, "-ok") == 0) {
    return parse_exec(p, tok, FN_OK, true);
  }
  if(strcmp(tok, "-okdir") == 0) {
    return parse_exec(p, tok, FN_OKDIR, true);
  }
  if(strcmp(tok, "-delete") == 0) {
    p->pos++;
    p->prog->depth_first= true;
    p->prog->need_flags|= FIND_REQ_META;
    p->prog->has_action= true;
    return add_node(p, FN_DELETE);
  }
  if(strcmp(tok, "-prune") == 0) {
    p->pos++;
    return add_node(p, FN_PRUNE);
  }
  if(strcmp(tok, "-quit") == 0) {
    p->pos++;
    p->prog->has_action= true;
    return add_node(p, FN_QUIT);
  }
  if(strcmp(tok, "-true") == 0) {
    p->pos++;
    return add_node(p, FN_TRUE);
  }
  if(strcmp(tok, "-false") == 0) {
    p->pos++;
    return add_node(p, FN_FALSE);
  }

  parse_error(p, "unknown predicate `%s'", tok);
  return -1;
}

static int parse_not(struct find_parser* p)
{
  const char* tok= peek_token(p);
  if(tok != NULL && (strcmp(tok, "!") == 0 || strcmp(tok, "-not") == 0)) {
    p->pos++;
    int child= parse_not(p);
    if(child < 0) return -1;
    return add_unary(p, FN_NOT, child);
  }
  return parse_primary(p);
}

static bool is_and_terminator(const char* tok)
{
  return tok == NULL || strcmp(tok, ")") == 0 || strcmp(tok, ",") == 0 ||
         strcmp(tok, "-o") == 0 || strcmp(tok, "-or") == 0;
}

static int parse_and(struct find_parser* p)
{
  int left= parse_not(p);
  if(left < 0) return -1;
  for(;;) {
    const char* tok= peek_token(p);
    if(is_and_terminator(tok)) break;
    if(strcmp(tok, "-a") == 0 || strcmp(tok, "-and") == 0) p->pos++;
    int right= parse_not(p);
    if(right < 0) return -1;
    left= add_binary(p, FN_AND, left, right);
    if(left < 0) return -1;
  }
  return left;
}

static int parse_or(struct find_parser* p)
{
  int left= parse_and(p);
  if(left < 0) return -1;
  for(;;) {
    const char* tok= peek_token(p);
    if(tok == NULL || (strcmp(tok, "-o") != 0 && strcmp(tok, "-or") != 0)) {
      break;
    }
    p->pos++;
    int right= parse_and(p);
    if(right < 0) return -1;
    left= add_binary(p, FN_OR, left, right);
    if(left < 0) return -1;
  }
  return left;
}

static int parse_comma(struct find_parser* p)
{
  int left= parse_or(p);
  if(left < 0) return -1;
  for(;;) {
    const char* tok= peek_token(p);
    if(tok == NULL || strcmp(tok, ",") != 0) break;
    p->pos++;
    int right= parse_or(p);
    if(right < 0) return -1;
    left= add_binary(p, FN_COMMA, left, right);
    if(left < 0) return -1;
  }
  return left;
}

void find_program_free(struct find_program* program)
{
  if(program == NULL) return;
  for(int i= 0; i < program->node_count; ++i) {
    if(program->nodes[i].regex != NULL) {
      fs_regex_free(program->nodes[i].regex);
      program->nodes[i].regex= NULL;
    }
  }
  free(program);
}

int find_parse_args(struct arg_processed* argout, int argc, char** argv)
{
  struct find_program* prog= calloc(1, sizeof(*prog));
  if(prog == NULL) {
    fprintf(stderr, "fs: out of memory\n");
    return 1;
  }
  prog->maxdepth= -1;
  prog->root= -1;
  argout->find_mode= true;
  argout->find     = prog;

  struct find_parser p;
  memset(&p, 0, sizeof(p));
  p.argout= argout;
  p.prog  = prog;
  p.argc  = argc;
  p.argv  = argv;
  p.pos   = 1;
  p.now   = time(NULL);

  /* Leading options and starting points. */
  while(p.pos < p.argc) {
    const char* tok= p.argv[p.pos];
    if(tok[0] == '-' || tok[0] == '!' || tok[0] == '(' || tok[0] == ')' ||
       tok[0] == ',') {
      int g= handle_global(&p, tok);
      if(g < 0) goto fail;
      if(g > 0) continue;
      break;
    }
    if(add_root(&p, tok) != 0) goto fail;
    p.pos++;
  }
  if(p.pos < p.argc && strcmp(p.argv[p.pos], "--") == 0) p.pos++;

  int root= -1;
  if(p.pos < p.argc) {
    root= parse_comma(&p);
    if(root < 0) goto fail;
    if(p.pos < p.argc && !p.failed) {
      parse_error(&p, "paths must precede expression: `%s'", p.argv[p.pos]);
      goto fail;
    }
  } else {
    root= add_node(&p, FN_TRUE);
    if(root < 0) goto fail;
  }
  if(p.failed) goto fail;

  if(load_files0_roots(&p) != 0 || p.failed) goto fail;
  if(prog->root_count == 0 && !prog->files0_from_seen) {
    if(add_root(&p, ".") != 0) goto fail;
  }

  if(!prog->has_action) {
    int print= add_node(&p, FN_PRINT);
    if(print < 0) goto fail;
    root= add_binary(&p, FN_AND, root, print);
    if(root < 0) goto fail;
  }
  prog->root= root;
  return 0;

fail:
  find_program_free(prog);
  argout->find= NULL;
  return 1;
}
