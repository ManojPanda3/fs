#include "regex.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Lightweight byte-oriented regex engine for short strings (file names and
 * relative paths). Patterns are compiled to a Thompson NFA and simulated in
 * linear time with a per-worker scratch space; there is no backtracking and
 * no allocation during matching.
 */

#define REGEX_MAX_AST_NODES 4096
#define REGEX_MAX_STATES    4096
#define REGEX_MAX_REPEAT    1024

enum RegexOp {
  RX_CHAR,
  RX_CLASS,
  RX_ANY,
  RX_SPLIT,
  RX_JMP,
  RX_BOL,
  RX_EOL,
  RX_WORD_BOUNDARY,
  RX_NOT_WORD_BOUNDARY,
  RX_MATCH,
};

struct regex_inst {
  uint8_t  op;
  uint8_t  ch;
  int      x;
  int      y;
  uint64_t bits[4];
};

struct fs_regex {
  struct regex_inst inst[REGEX_MAX_STATES];
  int               count;
  int               start;
  bool              case_insensitive;
};

struct fs_regex_scratch {
  int*     list_a;
  int*     list_b;
  int*     stack;
  uint32_t* visited;
  uint32_t generation;
  int      capacity;
};

enum AstType {
  AST_EMPTY,
  AST_CHAR,
  AST_CLASS,
  AST_ANY,
  AST_BOL,
  AST_EOL,
  AST_WORD_BOUNDARY,
  AST_NOT_WORD_BOUNDARY,
  AST_CONCAT,
  AST_ALT,
  AST_REPEAT,
};

struct regex_ast_node {
  uint8_t  type;
  uint8_t  ch;
  int      a;
  int      b;
  int      min;
  int      max;
  uint64_t bits[4];
};

struct regex_parser {
  const char*           p;
  const char*           error;
  bool                  case_insensitive;
  struct regex_ast_node nodes[REGEX_MAX_AST_NODES];
  int                   node_count;
};

static void rp_error(struct regex_parser* ps, const char* message)
{
  if(ps->error == NULL) ps->error= message;
}

static unsigned char fold_byte(unsigned char c)
{
  return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + ('a' - 'A')) : c;
}

static bool is_word_byte(unsigned char c)
{
  unsigned char f= fold_byte(c);
  return (f >= 'a' && f <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

static void bits_set(uint64_t bits[4], unsigned char c)
{
  bits[c >> 6]|= 1ULL << (c & 63);
}

static bool bits_test(const uint64_t bits[4], unsigned char c)
{
  return (bits[c >> 6] & (1ULL << (c & 63))) != 0;
}

static void bits_add_range(uint64_t bits[4], unsigned int first,
                           unsigned int last)
{
  for(unsigned int c= first; c <= last; ++c) {
    bits_set(bits, (unsigned char)c);
  }
}

static void bits_fold_ascii(uint64_t bits[4])
{
  for(unsigned char c= 'a'; c <= 'z'; ++c) {
    unsigned char upper= (unsigned char)(c - ('a' - 'A'));
    if(bits_test(bits, c) || bits_test(bits, upper)) {
      bits_set(bits, c);
      bits_set(bits, upper);
    }
  }
}

static void bits_add_shorthand(uint64_t bits[4], unsigned char esc)
{
  uint64_t tmp[4]= {0, 0, 0, 0};
  unsigned char lower= (unsigned char)tolower(esc);
  if(lower == 'd') {
    bits_add_range(tmp, '0', '9');
  } else if(lower == 'w') {
    bits_add_range(tmp, 'a', 'z');
    bits_add_range(tmp, 'A', 'Z');
    bits_add_range(tmp, '0', '9');
    bits_set(tmp, '_');
  } else if(lower == 's') {
    bits_set(tmp, ' ');
    bits_set(tmp, '\t');
    bits_set(tmp, '\n');
    bits_set(tmp, '\r');
    bits_set(tmp, '\f');
    bits_set(tmp, '\v');
  }
  if(esc >= 'A' && esc <= 'Z') {
    for(int i= 0; i < 4; ++i) tmp[i]= ~tmp[i];
  }
  for(int i= 0; i < 4; ++i) bits[i]|= tmp[i];
}

static bool is_shorthand_escape(unsigned char c)
{
  return c == 'd' || c == 'D' || c == 'w' || c == 'W' || c == 's' ||
         c == 'S';
}

static int ast_new(struct regex_parser* ps, enum AstType type)
{
  if(ps->node_count >= REGEX_MAX_AST_NODES) {
    rp_error(ps, "pattern too complex");
    return -1;
  }
  int idx= ps->node_count++;
  struct regex_ast_node* node= &ps->nodes[idx];
  memset(node, 0, sizeof(*node));
  node->type= (uint8_t)type;
  node->a   = -1;
  node->b   = -1;
  node->min = 0;
  node->max = 0;
  return idx;
}

static int ast_char(struct regex_parser* ps, unsigned char ch)
{
  int idx= ast_new(ps, AST_CHAR);
  if(idx >= 0) ps->nodes[idx].ch= ch;
  return idx;
}

static int ast_class(struct regex_parser* ps, const uint64_t bits[4])
{
  int idx= ast_new(ps, AST_CLASS);
  if(idx >= 0) memcpy(ps->nodes[idx].bits, bits, sizeof(ps->nodes[idx].bits));
  return idx;
}

static bool hex_value(unsigned char c, unsigned int* value)
{
  if(c >= '0' && c <= '9') {
    *value= (unsigned int)(c - '0');
    return true;
  }
  if(c >= 'a' && c <= 'f') {
    *value= (unsigned int)(c - 'a' + 10);
    return true;
  }
  if(c >= 'A' && c <= 'F') {
    *value= (unsigned int)(c - 'A' + 10);
    return true;
  }
  return false;
}

static int parse_hex_escape(struct regex_parser* ps, unsigned char* out)
{
  unsigned int value= 0;
  int          digits= 0;
  if(*ps->p == '{') {
    ps->p++;
    while(*ps->p != '\0' && *ps->p != '}') {
      unsigned int digit;
      if(!hex_value((unsigned char)*ps->p, &digit) || digits >= 2) {
        rp_error(ps, "invalid hex escape");
        return -1;
      }
      value= value * 16u + digit;
      digits++;
      ps->p++;
    }
    if(*ps->p != '}' || digits == 0) {
      rp_error(ps, "invalid hex escape");
      return -1;
    }
    ps->p++;
  } else {
    while(digits < 2) {
      unsigned int digit;
      if(!hex_value((unsigned char)*ps->p, &digit)) break;
      value= value * 16u + digit;
      digits++;
      ps->p++;
    }
    if(digits == 0) {
      rp_error(ps, "invalid hex escape");
      return -1;
    }
  }
  if(value > 255u) {
    rp_error(ps, "hex escape is out of range");
    return -1;
  }
  *out= (unsigned char)value;
  return 0;
}

static bool simple_escape_byte(unsigned char esc, unsigned char* out)
{
  switch(esc) {
  case 'n': *out= '\n'; return true;
  case 'r': *out= '\r'; return true;
  case 't': *out= '\t'; return true;
  case 'f': *out= '\f'; return true;
  case 'v': *out= '\v'; return true;
  case 'a': *out= '\a'; return true;
  case 'e': *out= 27; return true;
  case 'b': *out= '\b'; return true;
  default: return false;
  }
}

static bool add_posix_class(uint64_t bits[4], const char* name, size_t len)
{
#define POSIX_NAME(s) (len == sizeof(s) - 1 && memcmp(name, s, sizeof(s) - 1) == 0)
  if(POSIX_NAME("alpha")) {
    bits_add_range(bits, 'a', 'z');
    bits_add_range(bits, 'A', 'Z');
  } else if(POSIX_NAME("digit")) {
    bits_add_range(bits, '0', '9');
  } else if(POSIX_NAME("alnum")) {
    bits_add_range(bits, 'a', 'z');
    bits_add_range(bits, 'A', 'Z');
    bits_add_range(bits, '0', '9');
  } else if(POSIX_NAME("space")) {
    bits_set(bits, ' ');
    bits_set(bits, '\t');
    bits_set(bits, '\n');
    bits_set(bits, '\r');
    bits_set(bits, '\f');
    bits_set(bits, '\v');
  } else if(POSIX_NAME("upper")) {
    bits_add_range(bits, 'A', 'Z');
  } else if(POSIX_NAME("lower")) {
    bits_add_range(bits, 'a', 'z');
  } else if(POSIX_NAME("xdigit")) {
    bits_add_range(bits, '0', '9');
    bits_add_range(bits, 'a', 'f');
    bits_add_range(bits, 'A', 'F');
  } else if(POSIX_NAME("blank")) {
    bits_set(bits, ' ');
    bits_set(bits, '\t');
  } else if(POSIX_NAME("cntrl")) {
    bits_add_range(bits, 0, 31);
    bits_set(bits, 127);
  } else if(POSIX_NAME("print")) {
    bits_add_range(bits, 32, 126);
  } else if(POSIX_NAME("graph")) {
    bits_add_range(bits, 33, 126);
  } else if(POSIX_NAME("punct")) {
    for(unsigned int c= 33; c <= 126; ++c) {
      if(!isalnum((int)c)) bits_set(bits, (unsigned char)c);
    }
  } else if(POSIX_NAME("word")) {
    bits_add_range(bits, 'a', 'z');
    bits_add_range(bits, 'A', 'Z');
    bits_add_range(bits, '0', '9');
    bits_set(bits, '_');
  } else {
    return false;
  }
#undef POSIX_NAME
  return true;
}

static int parse_class_item(struct regex_parser* ps, unsigned char* out,
                            uint64_t bits[4], bool* is_set)
{
  *is_set= false;
  if(*ps->p == '\\') {
    ps->p++;
    if(*ps->p == '\0') {
      rp_error(ps, "trailing backslash");
      return -1;
    }
    unsigned char esc= (unsigned char)*ps->p++;
    if(is_shorthand_escape(esc)) {
      bits_add_shorthand(bits, esc);
      *is_set= true;
      return 0;
    }
    if(esc == 'x') return parse_hex_escape(ps, out);
    if(simple_escape_byte(esc, out)) return 0;
    *out= esc;
    return 0;
  }
  if(*ps->p == '\0') {
    rp_error(ps, "unterminated character class");
    return -1;
  }
  *out= (unsigned char)*ps->p++;
  return 0;
}

static int parse_class(struct regex_parser* ps)
{
  bool     negate= false;
  bool     first = true;
  uint64_t bits[4]= {0, 0, 0, 0};
  if(*ps->p == '^') {
    negate= true;
    ps->p++;
  }
  while(*ps->p != '\0' && (*ps->p != ']' || first)) {
    first= false;
    if(ps->p[0] == '[' && ps->p[1] == ':') {
      const char* name= ps->p + 2;
      const char* end = strstr(name, ":]");
      if(end != NULL) {
        if(!add_posix_class(bits, name, (size_t)(end - name))) {
          rp_error(ps, "unknown POSIX character class");
          return -1;
        }
        ps->p= end + 2;
        continue;
      }
    }

    unsigned char start= 0;
    bool          is_set= false;
    if(parse_class_item(ps, &start, bits, &is_set) != 0) return -1;
    if(is_set) continue;

    if(*ps->p == '-' && ps->p[1] != '\0' && ps->p[1] != ']') {
      ps->p++;
      unsigned char finish= 0;
      bool          finish_set= false;
      if(parse_class_item(ps, &finish, bits, &finish_set) != 0) return -1;
      if(finish_set) {
        rp_error(ps, "invalid character class range");
        return -1;
      }
      if(finish < start) {
        rp_error(ps, "invalid character class range");
        return -1;
      }
      bits_add_range(bits, start, finish);
    } else {
      bits_set(bits, start);
    }
  }
  if(*ps->p != ']') {
    rp_error(ps, "unterminated character class");
    return -1;
  }
  ps->p++;
  if(ps->case_insensitive) bits_fold_ascii(bits);
  if(negate) {
    for(int i= 0; i < 4; ++i) bits[i]= ~bits[i];
  }
  return ast_class(ps, bits);
}

static int parse_alt(struct regex_parser* ps);

static int parse_escape_atom(struct regex_parser* ps)
{
  if(*ps->p == '\0') {
    rp_error(ps, "trailing backslash");
    return -1;
  }
  unsigned char esc= (unsigned char)*ps->p++;
  switch(esc) {
  case 'b': return ast_new(ps, AST_WORD_BOUNDARY);
  case 'B': return ast_new(ps, AST_NOT_WORD_BOUNDARY);
  case 'A': return ast_new(ps, AST_BOL);
  case 'z':
  case 'Z': return ast_new(ps, AST_EOL);
  case 'd':
  case 'D':
  case 'w':
  case 'W':
  case 's':
  case 'S': {
    uint64_t bits[4]= {0, 0, 0, 0};
    bits_add_shorthand(bits, esc);
    return ast_class(ps, bits);
  }
  case 'x': {
    unsigned char c;
    if(parse_hex_escape(ps, &c) != 0) return -1;
    return ast_char(ps, c);
  }
  case 'Q': {
    // \Q...\E quotes everything until \E (or end of pattern).
    int result= -1;
    while(*ps->p != '\0') {
      if(ps->p[0] == '\\' && ps->p[1] == 'E') {
        ps->p+= 2;
        break;
      }
      int ch= ast_char(ps, (unsigned char)*ps->p++);
      if(ch < 0) return -1;
      if(result < 0) {
        result= ch;
      } else {
        int concat= ast_new(ps, AST_CONCAT);
        if(concat < 0) return -1;
        ps->nodes[concat].a= result;
        ps->nodes[concat].b= ch;
        result= concat;
      }
    }
    if(result < 0) return ast_new(ps, AST_EMPTY);
    return result;
  }
  default: {
    unsigned char c;
    if(simple_escape_byte(esc, &c)) return ast_char(ps, c);
    if(esc >= '1' && esc <= '9') {
      rp_error(ps, "backreferences are not supported");
      return -1;
    }
    return ast_char(ps, esc);
  }
  }
}

static int parse_atom(struct regex_parser* ps)
{
  if(ps->error != NULL) return -1;
  unsigned char c= (unsigned char)*ps->p;
  if(c == '\0') return -1;
  ps->p++;

  switch(c) {
  case '(': {
    if(*ps->p == '?') {
      ps->p++;
      if(*ps->p != ':') {
        rp_error(ps, "unsupported group syntax (only (?:...) is supported)");
        return -1;
      }
      ps->p++;
    }
    int inner= parse_alt(ps);
    if(ps->error != NULL) return -1;
    if(*ps->p != ')') {
      rp_error(ps, "missing closing parenthesis");
      return -1;
    }
    ps->p++;
    return inner;
  }
  case '[': return parse_class(ps);
  case '.': return ast_new(ps, AST_ANY);
  case '^': return ast_new(ps, AST_BOL);
  case '$': return ast_new(ps, AST_EOL);
  case '\\': return parse_escape_atom(ps);
  case ')':
    rp_error(ps, "unmatched closing parenthesis");
    return -1;
  case '*':
  case '+':
  case '?':
    rp_error(ps, "quantifier without a target");
    return -1;
  default: return ast_char(ps, c);
  }
}

static int parse_quantifier(struct regex_parser* ps, int min, int max,
                            int atom)
{
  int idx= ast_new(ps, AST_REPEAT);
  if(idx < 0) return -1;
  ps->nodes[idx].a  = atom;
  ps->nodes[idx].min= min;
  ps->nodes[idx].max= max;
  return idx;
}

static int parse_repeat(struct regex_parser* ps)
{
  int atom= parse_atom(ps);
  if(ps->error != NULL) return -1;
  if(atom < 0) return -1;

  for(;;) {
    int min= 0;
    int max= 0;
    if(*ps->p == '*') {
      ps->p++;
      min= 0;
      max= -1;
    } else if(*ps->p == '+') {
      ps->p++;
      min= 1;
      max= -1;
    } else if(*ps->p == '?') {
      ps->p++;
      min= 0;
      max= 1;
    } else if(*ps->p == '{' && isdigit((unsigned char)ps->p[1])) {
      int save_min= 0;
      int save_max= 0;
      // Parse bounds directly into min/max.
      ps->p++;
      while(isdigit((unsigned char)*ps->p)) {
        save_min= save_min * 10 + (*ps->p - '0');
        if(save_min > REGEX_MAX_REPEAT) {
          rp_error(ps, "repetition count is too large");
          return -1;
        }
        ps->p++;
      }
      save_max= save_min;
      if(*ps->p == ',') {
        ps->p++;
        if(*ps->p == '}') {
          save_max= -1;
        } else {
          save_max= 0;
          if(!isdigit((unsigned char)*ps->p)) {
            rp_error(ps, "invalid repetition");
            return -1;
          }
          while(isdigit((unsigned char)*ps->p)) {
            save_max= save_max * 10 + (*ps->p - '0');
            if(save_max > REGEX_MAX_REPEAT) {
              rp_error(ps, "repetition count is too large");
              return -1;
            }
            ps->p++;
          }
        }
      }
      if(*ps->p != '}') {
        rp_error(ps, "invalid repetition");
        return -1;
      }
      ps->p++;
      if(save_max >= 0 && save_max < save_min) {
        rp_error(ps, "repetition range is reversed");
        return -1;
      }
      min= save_min;
      max= save_max;
    } else {
      break;
    }

    // Lazy quantifiers do not change existence-of-match semantics.
    if(*ps->p == '?') {
      ps->p++;
    } else if(*ps->p == '+') {
      rp_error(ps, "possessive quantifiers are not supported");
      return -1;
    }

    atom= parse_quantifier(ps, min, max, atom);
    if(ps->error != NULL) return -1;

    if(*ps->p == '*' || *ps->p == '+' || *ps->p == '?' ||
       (*ps->p == '{' && isdigit((unsigned char)ps->p[1]))) {
      rp_error(ps, "nested quantifier");
      return -1;
    }
  }
  return atom;
}

static int parse_concat(struct regex_parser* ps)
{
  int  result= -1;
  bool any   = false;
  while(*ps->p != '\0' && *ps->p != ')' && *ps->p != '|') {
    int node= parse_repeat(ps);
    if(ps->error != NULL) return -1;
    if(node < 0) return -1;
    if(!any) {
      result= node;
      any   = true;
    } else {
      int concat= ast_new(ps, AST_CONCAT);
      if(concat < 0) return -1;
      ps->nodes[concat].a= result;
      ps->nodes[concat].b= node;
      result            = concat;
    }
  }
  if(!any) return ast_new(ps, AST_EMPTY);
  return result;
}

static int parse_alt(struct regex_parser* ps)
{
  int left= parse_concat(ps);
  if(ps->error != NULL) return -1;
  if(left < 0) return -1;

  while(*ps->p == '|') {
    ps->p++;
    int right= parse_concat(ps);
    if(ps->error != NULL) return -1;
    if(right < 0) return -1;
    int alt= ast_new(ps, AST_ALT);
    if(alt < 0) return -1;
    ps->nodes[alt].a= left;
    ps->nodes[alt].b= right;
    left            = alt;
  }
  return left;
}

static int emit_inst(struct fs_regex* re, enum RegexOp op,
                     const char** error)
{
  if(re->count >= REGEX_MAX_STATES) {
    if(error != NULL && *error == NULL) *error= "pattern too complex";
    return -1;
  }
  int idx= re->count++;
  struct regex_inst* inst= &re->inst[idx];
  memset(inst, 0, sizeof(*inst));
  inst->op= (uint8_t)op;
  inst->x = -1;
  inst->y = -1;
  return idx;
}

static int compile_node(struct regex_parser* ps, struct fs_regex* re,
                        int node_idx, int next)
{
  if(node_idx < 0) return -1;
  const struct regex_ast_node* node= &ps->nodes[node_idx];
  switch((enum AstType)node->type) {
  case AST_EMPTY: return next;
  case AST_CHAR: {
    int idx= emit_inst(re, RX_CHAR, &ps->error);
    if(idx < 0) return -1;
    re->inst[idx].ch= node->ch;
    re->inst[idx].x = next;
    return idx;
  }
  case AST_CLASS: {
    int idx= emit_inst(re, RX_CLASS, &ps->error);
    if(idx < 0) return -1;
    memcpy(re->inst[idx].bits, node->bits, sizeof(re->inst[idx].bits));
    re->inst[idx].x= next;
    return idx;
  }
  case AST_ANY: {
    int idx= emit_inst(re, RX_ANY, &ps->error);
    if(idx < 0) return -1;
    re->inst[idx].x= next;
    return idx;
  }
  case AST_BOL:
  case AST_EOL:
  case AST_WORD_BOUNDARY:
  case AST_NOT_WORD_BOUNDARY: {
    enum RegexOp op= RX_BOL;
    if(node->type == AST_EOL) op= RX_EOL;
    else if(node->type == AST_WORD_BOUNDARY) op= RX_WORD_BOUNDARY;
    else if(node->type == AST_NOT_WORD_BOUNDARY) op= RX_NOT_WORD_BOUNDARY;
    int idx= emit_inst(re, op, &ps->error);
    if(idx < 0) return -1;
    re->inst[idx].x= next;
    return idx;
  }
  case AST_CONCAT: {
    int right= compile_node(ps, re, node->b, next);
    if(right < 0) return -1;
    return compile_node(ps, re, node->a, right);
  }
  case AST_ALT: {
    int left = compile_node(ps, re, node->a, next);
    if(left < 0) return -1;
    int right= compile_node(ps, re, node->b, next);
    if(right < 0) return -1;
    int split= emit_inst(re, RX_SPLIT, &ps->error);
    if(split < 0) return -1;
    re->inst[split].x= left;
    re->inst[split].y= right;
    return split;
  }
  case AST_REPEAT: {
    int atom= node->a;
    int min = node->min;
    int max = node->max;
    int start= next;

    if(max < 0) {
      if(min == 0) {
        int split= emit_inst(re, RX_SPLIT, &ps->error);
        if(split < 0) return -1;
        int body= compile_node(ps, re, atom, split);
        if(body < 0) return -1;
        re->inst[split].x= body;
        re->inst[split].y= next;
        start             = split;
      } else {
        int split= emit_inst(re, RX_SPLIT, &ps->error);
        if(split < 0) return -1;
        int body= compile_node(ps, re, atom, split);
        if(body < 0) return -1;
        re->inst[split].x= body;
        re->inst[split].y= next;
        start             = body;
        for(int i= 1; i < min; ++i) {
          start= compile_node(ps, re, atom, start);
          if(start < 0) return -1;
        }
      }
    } else if(max == 0) {
      start= next;
    } else {
      for(int i= 0; i < max - min; ++i) {
        int split= emit_inst(re, RX_SPLIT, &ps->error);
        if(split < 0) return -1;
        int body= compile_node(ps, re, atom, start);
        if(body < 0) return -1;
        re->inst[split].x= body;
        re->inst[split].y= start;
        start             = split;
      }
      for(int i= 0; i < min; ++i) {
        start= compile_node(ps, re, atom, start);
        if(start < 0) return -1;
      }
    }
    return start;
  }
  default: return -1;
  }
}

static bool ast_anchored_start(const struct regex_parser* ps, int node_idx)
{
  if(node_idx < 0) return false;
  const struct regex_ast_node* node= &ps->nodes[node_idx];
  switch((enum AstType)node->type) {
  case AST_BOL: return true;
  case AST_CONCAT:
    if(ast_anchored_start(ps, node->a)) return true;
    return node->a >= 0 &&
           ps->nodes[node->a].type == AST_EMPTY &&
           ast_anchored_start(ps, node->b);
  case AST_ALT:
    return ast_anchored_start(ps, node->a) &&
           ast_anchored_start(ps, node->b);
  case AST_REPEAT:
    return node->min > 0 && ast_anchored_start(ps, node->a);
  default: return false;
  }
}

static bool push_state(struct fs_regex_scratch* scratch, int state,
                       uint32_t generation, int* top)
{
  if(state < 0 || state >= scratch->capacity) return false;
  if(scratch->visited[state] == generation) return false;
  scratch->visited[state]= generation;
  scratch->stack[(*top)++]= state;
  return true;
}

static bool add_thread(const struct fs_regex* re,
                       struct fs_regex_scratch* scratch, int* list,
                       int* list_count, int state, size_t pos, size_t len,
                       const unsigned char* text, uint32_t generation)
{
  int top= 0;
  push_state(scratch, state, generation, &top);
  while(top > 0) {
    int                 idx = scratch->stack[--top];
    const struct regex_inst* inst= &re->inst[idx];
    switch((enum RegexOp)inst->op) {
    case RX_MATCH: return true;
    case RX_JMP:
      push_state(scratch, inst->x, generation, &top);
      break;
    case RX_SPLIT:
      push_state(scratch, inst->y, generation, &top);
      push_state(scratch, inst->x, generation, &top);
      break;
    case RX_BOL:
      if(pos == 0) push_state(scratch, inst->x, generation, &top);
      break;
    case RX_EOL:
      if(pos == len) push_state(scratch, inst->x, generation, &top);
      break;
    case RX_WORD_BOUNDARY:
    case RX_NOT_WORD_BOUNDARY: {
      bool before= pos > 0 && is_word_byte(text[pos - 1]);
      bool after = pos < len && is_word_byte(text[pos]);
      bool boundary= before != after;
      bool wanted= inst->op == RX_WORD_BOUNDARY ? boundary : !boundary;
      if(wanted) push_state(scratch, inst->x, generation, &top);
      break;
    }
    case RX_CHAR:
    case RX_CLASS:
    case RX_ANY:
      list[(*list_count)++]= idx;
      break;
    }
  }
  return false;
}

static bool regex_matches_raw(const struct fs_regex* re, const char* text,
                              size_t len, struct fs_regex_scratch* scratch)
{
  if(re == NULL || scratch == NULL) return false;
  const unsigned char* bytes= (const unsigned char*)text;

  uint32_t generation= ++scratch->generation;
  if(generation == 0) {
    memset(scratch->visited, 0,
           (size_t)scratch->capacity * sizeof(scratch->visited[0]));
    generation= ++scratch->generation;
  }

  int* current= scratch->list_a;
  int* next   = scratch->list_b;
  int  current_count= 0;
  if(add_thread(re, scratch, current, &current_count, re->start, 0, len,
                bytes, generation)) {
    return true;
  }

  for(size_t pos= 0; pos < len; ++pos) {
    if(current_count == 0) break;

    generation= ++scratch->generation;
    if(generation == 0) {
      memset(scratch->visited, 0,
             (size_t)scratch->capacity * sizeof(scratch->visited[0]));
      generation= ++scratch->generation;
    }

    int                 next_count= 0;
    unsigned char       c         = bytes[pos];
    for(int i= 0; i < current_count; ++i) {
      const struct regex_inst* inst= &re->inst[current[i]];
      bool                     matched= false;
      if(inst->op == RX_CHAR) {
        matched= re->case_insensitive ?
                     (fold_byte(c) == fold_byte(inst->ch)) :
                     (c == inst->ch);
      } else if(inst->op == RX_CLASS) {
        matched= bits_test(inst->bits, c);
      } else if(inst->op == RX_ANY) {
        matched= true;
      }
      if(matched &&
         add_thread(re, scratch, next, &next_count, inst->x, pos + 1, len,
                    bytes, generation)) {
        return true;
      }
    }

    int* tmp= current;
    current  = next;
    next     = tmp;
    current_count= next_count;
  }
  return false;
}

static struct fs_regex_scratch* regex_scratch_create_capacity(int capacity)
{
  if(capacity < 1) capacity= REGEX_MAX_STATES;
  if(capacity > REGEX_MAX_STATES) capacity= REGEX_MAX_STATES;

  struct fs_regex_scratch* scratch= calloc(1, sizeof(*scratch));
  if(scratch == NULL) return NULL;

  size_t int_count= (size_t)capacity * 3u;
  size_t total     = int_count * sizeof(int) +
                 (size_t)capacity * sizeof(uint32_t);
  unsigned char* memory= calloc(1, total);
  if(memory == NULL) {
    free(scratch);
    return NULL;
  }

  scratch->list_a   = (int*)memory;
  scratch->list_b   = scratch->list_a + capacity;
  scratch->stack    = scratch->list_b + capacity;
  scratch->visited  = (uint32_t*)(scratch->stack + capacity);
  scratch->capacity = capacity;
  return scratch;
}

struct fs_regex_scratch* regex_scratch_create(const struct fs_regex* re)
{
  if(re == NULL) return NULL;
  int capacity= re->count > 0 ? re->count : REGEX_MAX_STATES;
  return regex_scratch_create_capacity(capacity);
}

struct fs_regex_scratch* regex_scratch_create_full(void)
{
  return regex_scratch_create_capacity(REGEX_MAX_STATES);
}

void regex_scratch_destroy(struct fs_regex_scratch* scratch)
{
  if(scratch == NULL) return;
  free(scratch->list_a);
  free(scratch);
}

static bool needs_regex(const char* pattern)
{
  return strpbrk(pattern, ".^$*+?()[]{}|\\") != NULL;
}

static bool literal_match(const char* pattern, const char* text,
                          bool case_insensitive)
{
  if(!case_insensitive) return strstr(text, pattern) != NULL;
  size_t plen= strlen(pattern);
  if(plen == 0) return true;
  for(const char* p= text; *p != '\0'; ++p) {
    size_t i= 0;
    while(i < plen && p[i] != '\0' &&
          tolower((unsigned char)p[i]) ==
              tolower((unsigned char)pattern[i])) {
      i++;
    }
    if(i == plen) return true;
  }
  return false;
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

static void free_compiled_regex(struct fs_regex* re)
{
  free(re);
}

static struct fs_regex* compile_regex_impl(const char* pattern,
                                            bool case_insensitive,
                                            bool full_match,
                                            const char** error_out)
{
  struct regex_parser* ps= calloc(1, sizeof(*ps));
  struct fs_regex*     re= calloc(1, sizeof(*re));
  if(ps == NULL || re == NULL) {
    free(ps);
    free(re);
    *error_out= "out of memory";
    return NULL;
  }

  ps->p                = pattern;
  ps->case_insensitive = case_insensitive;
  int root= parse_alt(ps);
  if(ps->error == NULL && *ps->p != '\0') {
    rp_error(ps, "unmatched closing parenthesis");
  }
  if(ps->error != NULL || root < 0) {
    *error_out= ps->error != NULL ? ps->error : "parse error";
    free(ps);
    free(re);
    return NULL;
  }

  re->case_insensitive= case_insensitive;
  int match_idx= emit_inst(re, RX_MATCH, &ps->error);
  if(match_idx < 0) {
    *error_out= ps->error != NULL ? ps->error : "pattern too complex";
    free(ps);
    free(re);
    return NULL;
  }

  int pattern_start= -1;
  if(full_match) {
    // Match the complete path: anchor the end before accepting.
    int end_anchor= emit_inst(re, RX_EOL, &ps->error);
    if(end_anchor < 0) {
      *error_out= ps->error != NULL ? ps->error : "pattern too complex";
      free(ps);
      free(re);
      return NULL;
    }
    re->inst[end_anchor].x= match_idx;
    pattern_start= compile_node(ps, re, root, end_anchor);
  } else {
    pattern_start= compile_node(ps, re, root, match_idx);
  }
  if(pattern_start < 0 || ps->error != NULL) {
    *error_out= ps->error != NULL ? ps->error : "pattern too complex";
    free(ps);
    free(re);
    return NULL;
  }

  if(full_match || ast_anchored_start(ps, root)) {
    re->start= pattern_start;
  } else {
    // Prefix loop: try the pattern at every byte offset.
    int any_loop= emit_inst(re, RX_ANY, &ps->error);
    int split   = emit_inst(re, RX_SPLIT, &ps->error);
    if(any_loop < 0 || split < 0) {
      *error_out= ps->error != NULL ? ps->error : "pattern too complex";
      free(ps);
      free(re);
      return NULL;
    }
    re->inst[any_loop].x= split;
    re->inst[split].x   = any_loop;
    re->inst[split].y   = pattern_start;
    re->start           = split;
  }
  free(ps);
  return re;
}

struct fs_regex* fs_regex_compile(const char* pattern, bool case_insensitive,
                                  bool full_match, const char** error_out)
{
  if(pattern == NULL) {
    if(error_out != NULL) *error_out= "null pattern";
    return NULL;
  }
  if(strlen(pattern) > 1024) {
    if(error_out != NULL) *error_out= "pattern exceeds 1024 characters";
    return NULL;
  }
  const char* error= NULL;
  struct fs_regex* re=
      compile_regex_impl(pattern, case_insensitive, full_match, &error);
  if(error_out != NULL) *error_out= error;
  return re;
}

bool fs_regex_matches(const struct fs_regex* re, const char* text,
                      struct fs_regex_scratch* scratch)
{
  if(text == NULL) return false;
  return regex_matches_raw(re, text, strlen(text), scratch);
}

void fs_regex_free(struct fs_regex* re)
{
  free_compiled_regex(re);
}

static int compile_match_pattern(struct arg_processed* argout,
                                 struct match_pattern* mp, const char* text)
{
  memset(mp, 0, sizeof(*mp));
  mp->text= text;
  if(argout->case_mode == CASE_INSENSITIVE) {
    mp->case_insensitive= true;
  } else if(argout->case_mode == CASE_SENSITIVE) {
    mp->case_insensitive= false;
  } else {
    mp->case_insensitive= !pattern_has_upper(text);
  }

  if(argout->use_glob) {
    mp->kind= MATCH_GLOB;
    return 0;
  }
  if(argout->fixed_strings) {
    mp->kind= MATCH_LITERAL;
    return 0;
  }
  if(!needs_regex(text)) {
    mp->kind= MATCH_FUZZY;
    return 0;
  }

  mp->kind = MATCH_REGEX;
  const char* error= NULL;
  mp->regex= compile_regex_impl(text, mp->case_insensitive, false, &error);
  if(mp->regex == NULL) {
    fprintf(stderr, "Invalid regex: %s\n",
            error != NULL ? error : "parse error");
    return 1;
  }
  return 0;
}

int compile_regex(struct arg_processed* argout)
{
  argout->pattern_count  = 0;
  argout->use_fuzzy      = false;
  argout->use_literal    = false;

  int count= 1 + argout->and_pattern_count;
  if(count > MAX_MATCH_PATTERNS) count= MAX_MATCH_PATTERNS;
  for(int i= 0; i < count; ++i) {
    const char* text= i == 0 ? argout->search_regex : argout->and_patterns[i - 1];
    argout->pattern_count= i + 1;
    if(compile_match_pattern(argout, &argout->patterns[i], text) != 0) {
      return 1;
    }
  }
  if(argout->pattern_count > 0) {
    argout->case_insensitive= argout->patterns[0].case_insensitive;
    argout->use_literal     = argout->patterns[0].kind == MATCH_LITERAL;
    argout->use_fuzzy       = argout->patterns[0].kind == MATCH_FUZZY;
  }
  argout->match_relative_path= argout->full_path;
  for(int i= 0; i < argout->pattern_count && !argout->match_relative_path;
      ++i) {
    if(argout->patterns[i].kind == MATCH_GLOB &&
       strchr(argout->patterns[i].text, '/') != NULL) {
      argout->match_relative_path= true;
    }
  }
  return 0;
}

static bool match_pattern(const struct match_pattern* mp, const char* text)
{
  switch(mp->kind) {
  case MATCH_GLOB:
    return fs_glob_match(mp->text, text, mp->case_insensitive);
  case MATCH_LITERAL:
    return literal_match(mp->text, text, mp->case_insensitive);
  case MATCH_FUZZY:
    return fuzzy_match(mp->text, text, mp->case_insensitive);
  case MATCH_REGEX:
    if(mp->regex == NULL || mp->scratch == NULL) return false;
    return regex_matches_raw(mp->regex, text, strlen(text), mp->scratch);
  }
  return false;
}

bool should_print(const struct arg_processed* argout, const char* text)
{
  if(argout->pattern_count == 0) return true;
  if(argout->pattern_count == 1 &&
     argout->patterns[0].kind == MATCH_FUZZY) {
    return fuzzy_match(argout->patterns[0].text, text,
                       argout->patterns[0].case_insensitive);
  }
  for(int i= 0; i < argout->pattern_count; ++i) {
    if(!match_pattern(&argout->patterns[i], text)) return false;
  }
  return true;
}

bool should_match_relative_path(const struct arg_processed* argout)
{
  return argout->match_relative_path;
}

void free_regex(struct arg_processed* argout)
{
  for(int i= 0; i < argout->pattern_count; ++i) {
    if(argout->patterns[i].scratch != NULL) {
      regex_scratch_destroy(argout->patterns[i].scratch);
      argout->patterns[i].scratch= NULL;
    }
    if(argout->patterns[i].regex != NULL) {
      free_compiled_regex(argout->patterns[i].regex);
      argout->patterns[i].regex= NULL;
    }
  }
  argout->pattern_count= 0;
}
