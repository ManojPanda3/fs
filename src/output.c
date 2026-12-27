#include "output.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define COLOR_RESET "\x1b[0m"

#if defined(_WIN32)
#define write _write
#endif

int out_flush(struct out_buf* out)
{
  size_t pos= 0;
  while(pos < out->len) {
    ssize_t n= write(STDOUT_FILENO, out->data + pos, out->len - pos);
    if(n < 0) {
      if(errno == EINTR) continue;
      perror("write");
      return 1;
    }
    pos+= (size_t)n;
  }
  out->len= 0;
  return 0;
}

int out_line(struct out_buf* out, const char* line, size_t len,
             const char* color, const char* reset)
{
  if(color != NULL && color[0] == '\0') color= NULL;
  if(reset == NULL || reset[0] == '\0') reset= COLOR_RESET;

  size_t color_len= color ? strlen(color) : 0;
  size_t reset_len= color ? strlen(reset) : 0;
  size_t total    = color_len + len + reset_len + 1;

  if(out->len + total > OUT_BUF_SIZE) {
    if(out_flush(out) != 0) return 1;
  }
  if(total > OUT_BUF_SIZE) return 1;

  if(color) {
    memcpy(out->data + out->len, color, color_len);
    out->len+= color_len;
  }
  memcpy(out->data + out->len, line, len);
  out->len+= len;
  if(color) {
    memcpy(out->data + out->len, reset, reset_len);
    out->len+= reset_len;
  }
  out->data[out->len++]= out->terminator;
  return 0;
}
