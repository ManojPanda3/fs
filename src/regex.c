#include "regex.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static int on_match(unsigned int id, unsigned long long from,
                    unsigned long long to, unsigned int flags, void* ctx)
{
  (void)id;
  (void)from;
  (void)to;
  (void)flags;

  *(bool*)ctx= true;
  return 1;// stop scanning after first match
}

static bool needs_regex(const char* pattern)
{
  return strpbrk(pattern, ".^$*+?()[]{}|\\") != NULL;
}

static bool fuzzy_match(const char* pattern, const char* text,
                        bool case_insensitive)
{
  while(*pattern) {
    char pc= *pattern;
    if(case_insensitive) pc= (char)tolower((unsigned char)pc);
    while(*text) {
      char tc= *text;
      if(case_insensitive) tc= (char)tolower((unsigned char)tc);
      if(tc == pc) break;
      text++;
    }
    if(*text == '\0') return false;
    text++;
    pattern++;
  }
  return true;
}

static char lower_ch(char c, bool ci)
{
  return ci ? (char)tolower((unsigned char)c) : c;
}

static bool class_match(const char** pat_io, char c, bool ci)
{
  const char* p= *pat_io;
  // p points just after '['
  bool negate= false;
  if(*p == '!' || *p == '^') {
    negate= true;
    p++;
  }

  bool matched= false;
  char lc     = lower_ch(c, ci);
  bool first  = true;
  while(*p != '\0' && (*p != ']' || first)) {
    first= false;
    char start= *p++;
    if(*p == '-' && p[1] != '\0' && p[1] != ']') {
      p++;
      char end= *p++;
      char ls = lower_ch(start, ci);
      char le = lower_ch(end, ci);
      if(lc >= ls && lc <= le) matched= true;
    } else {
      if(lower_ch(start, ci) == lc) matched= true;
    }
  }
  if(*p == ']') p++;
  *pat_io= p;
  return negate ? !matched : matched;
}

static bool glob_here(const char* p, const char* t, bool ci)
{
  while(*p != '\0') {
    if(*p == '*') {
      bool double_star= p[1] == '*';
      while(*p == '*') p++;
      if(double_star) {
        // "**/" matches zero or more directories.
        if(*p == '/') {
          const char* rest= p + 1;
          if(glob_here(rest, t, ci)) return true;
          const char* scan= t;
          while(*scan != '\0') {
            if(*scan == '/') {
              if(glob_here(rest, scan + 1, ci)) return true;
            }
            scan++;
          }
          return false;
        }
        // "**" matches anything, including path separators.
        for(;;) {
          if(glob_here(p, t, ci)) return true;
          if(*t == '\0') return false;
          t++;
        }
      }
      // Single '*': do not cross path separators.
      if(glob_here(p, t, ci)) return true;
      const char* scan= t;
      while(*scan != '\0' && *scan != '/') {
        if(glob_here(p, scan + 1, ci)) return true;
        scan++;
      }
      return false;
    }

    if(*t == '\0') return false;

    if(*p == '?') {
      if(*t == '/') return false;
      p++;
      t++;
      continue;
    }

    if(*p == '[') {
      if(*t == '/') return false;
      const char* next= p + 1;
      if(!class_match(&next, *t, ci)) return false;
      p= next;
      t++;
      continue;
    }

    if(*p == '\\' && p[1] != '\0') p++;

    if(lower_ch(*p, ci) != lower_ch(*t, ci)) return false;
    p++;
    t++;
  }
  return *t == '\0';
}

bool fs_glob_match(const char* pattern, const char* text,
                   bool case_insensitive)
{
  if(pattern == NULL || text == NULL) return false;
  return glob_here(pattern, text, case_insensitive);
}

static bool pattern_has_upper(const char* pattern)
{
  for(const unsigned char* p= (const unsigned char*)pattern; *p; ++p) {
    if(isupper(*p)) return true;
  }
  return false;
}

int compile_regex(struct arg_processed* argout)
{
  if(argout->case_mode == CASE_SENSITIVE) {
    argout->case_insensitive= false;
  } else if(argout->case_mode == CASE_INSENSITIVE) {
    argout->case_insensitive= true;
  } else {
    // Smart case: uppercase in the pattern means case-sensitive.
    argout->case_insensitive= !pattern_has_upper(argout->search_regex);
  }

  if(argout->use_glob) {
    argout->use_fuzzy= false;
    return 0;
  }

  if(!needs_regex(argout->search_regex)) {
    argout->use_fuzzy= true;
    return 0;
  }

  argout->use_fuzzy= false;

  hs_compile_error_t* compile_err= NULL;
  unsigned int        flags      = HS_FLAG_DOTALL;
  if(argout->case_insensitive) flags|= HS_FLAG_CASELESS;

  if(hs_compile(argout->search_regex, flags, HS_MODE_BLOCK, NULL,
                &argout->db, &compile_err)) {
    fprintf(stderr, "Invalid regex: %s\n", compile_err->message);
    hs_free_compile_error(compile_err);
    return 1;
  }

  // Each worker owns a scratch space; the database is shared read-only.
  return 0;
}

bool should_print(const struct arg_processed* argout, const char* text)
{
  if(argout->use_glob) {
    return fs_glob_match(argout->search_regex, text,
                         argout->case_insensitive);
  }

  if(argout->use_fuzzy) {
    return fuzzy_match(argout->search_regex, text, argout->case_insensitive);
  }

  bool matched= false;

  hs_error_t err= hs_scan(argout->db, text, (unsigned)strlen(text), 0,
                          argout->scratch, on_match, &matched);

  if(err != HS_SUCCESS && err != HS_SCAN_TERMINATED) {
    fprintf(stderr, "hs_scan failed: %d\n", err);
    return false;
  }

  return matched;
}

void free_regex(struct arg_processed* argout)
{
  if(argout->scratch) hs_free_scratch(argout->scratch);
  if(argout->db) hs_free_database(argout->db);
  argout->scratch= NULL;
  argout->db     = NULL;
}
