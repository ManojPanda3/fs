#ifndef FS_DIR_STACK_H
#define FS_DIR_STACK_H

#include <stddef.h>

#define DIR_STACK_BYTES     65536
#define DIR_STACK_MAX_DEPTH 512

struct dir_stack {
  char   arena[DIR_STACK_BYTES];
  size_t offsets[DIR_STACK_MAX_DEPTH];
  int    depths[DIR_STACK_MAX_DEPTH];
  size_t arena_used;
  size_t depth;
};

int stack_push(struct dir_stack* stack, const char* path, int path_depth);
int stack_pop(struct dir_stack* stack, char* out, size_t out_size,
              int* path_depth);

#endif// FS_DIR_STACK_H
