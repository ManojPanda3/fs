#include "dir_stack.h"

#include <string.h>

int stack_push_meta(struct dir_stack* stack, const char* path,
                    const struct queue_task_meta* meta)
{
  size_t len= strlen(path);
  if(stack->depth >= DIR_STACK_MAX_DEPTH ||
     len + 1 > DIR_STACK_BYTES - stack->arena_used) {
    return 1;
  }

  size_t idx= stack->depth;
  stack->offsets[idx]= stack->arena_used;
  stack->depths[idx] = meta->depth;
  stack->root_indices[idx]= meta->root_index;
  stack->root_devs[idx]= meta->root_dev;
  stack->modes[idx]     = meta->mode;
  stack->in_git_repos[idx]= meta->in_git_repo;
  memcpy(stack->arena + stack->arena_used, path, len + 1);
  stack->arena_used+= len + 1;
  stack->depth++;
  return 0;
}

int stack_push(struct dir_stack* stack, const char* path, int path_depth)
{
  struct queue_task_meta meta= {0};
  meta.depth= path_depth;
  return stack_push_meta(stack, path, &meta);
}

int stack_pop_meta(struct dir_stack* stack, char* out, size_t out_size,
                   struct queue_task_meta* meta)
{
  if(stack->depth == 0) return 1;

  size_t idx= --stack->depth;
  size_t off= stack->offsets[idx];
  size_t len= strlen(stack->arena + off);
  if(len + 1 > out_size) return 1;

  memcpy(out, stack->arena + off, len + 1);
  meta->depth      = stack->depths[idx];
  meta->root_index = stack->root_indices[idx];
  meta->root_dev   = stack->root_devs[idx];
  meta->mode       = stack->modes[idx];
  meta->in_git_repo= stack->in_git_repos[idx];
  stack->arena_used= off;
  return 0;
}

int stack_pop(struct dir_stack* stack, char* out, size_t out_size,
              int* path_depth)
{
  struct queue_task_meta meta;
  if(stack_pop_meta(stack, out, out_size, &meta) != 0) return 1;
  if(path_depth) *path_depth= meta.depth;
  return 0;
}
