#include "dir_stack.h"

#include <string.h>

int stack_push(struct dir_stack* stack, const char* path, int path_depth)
{
  size_t len= strlen(path);
  if(stack->depth >= DIR_STACK_MAX_DEPTH ||
     len + 1 > DIR_STACK_BYTES - stack->arena_used) {
    return 1;
  }

  stack->offsets[stack->depth]= stack->arena_used;
  stack->depths[stack->depth] = path_depth;
  memcpy(stack->arena + stack->arena_used, path, len + 1);
  stack->arena_used+= len + 1;
  stack->depth++;
  return 0;
}

int stack_pop(struct dir_stack* stack, char* out, size_t out_size,
              int* path_depth)
{
  if(stack->depth == 0) return 1;

  stack->depth--;
  size_t off= stack->offsets[stack->depth];
  size_t len= strlen(stack->arena + off);
  if(len + 1 > out_size) return 1;

  memcpy(out, stack->arena + off, len + 1);
  if(path_depth) *path_depth= stack->depths[stack->depth];
  stack->arena_used= off;
  return 0;
}
