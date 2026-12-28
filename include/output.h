#ifndef FS_OUTPUT_H
#define FS_OUTPUT_H

#include <stddef.h>

#define OUT_BUF_SIZE 32768

struct out_buf {
  char   data[OUT_BUF_SIZE];
  size_t len;
  char   terminator;
};

int out_flush(struct out_buf* out);
int out_data(struct out_buf* out, const char* data, size_t len);
int out_line(struct out_buf* out, const char* line, size_t len,
             const char* color, const char* reset);

#endif// FS_OUTPUT_H
