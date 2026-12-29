#ifndef FS_DIR_STACK_H
#define FS_DIR_STACK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DIR_STACK_BYTES     65536
#define DIR_STACK_MAX_DEPTH 512

struct queue_task_meta {
  int           depth;
  int           root_index;
  uint64_t      root_dev;
  unsigned char mode;
  bool          in_git_repo;
};

struct dir_stack {
  char     arena[DIR_STACK_BYTES];
  size_t   offsets[DIR_STACK_MAX_DEPTH];
  int      depths[DIR_STACK_MAX_DEPTH];
  int      root_indices[DIR_STACK_MAX_DEPTH];
  uint64_t root_devs[DIR_STACK_MAX_DEPTH];
  unsigned char modes[DIR_STACK_MAX_DEPTH];
  unsigned char in_git_repos[DIR_STACK_MAX_DEPTH];
  size_t   arena_used;
  size_t   depth;
};

int stack_push(struct dir_stack* stack, const char* path, int path_depth);
int stack_push_meta(struct dir_stack* stack, const char* path,
                    const struct queue_task_meta* meta);
int stack_pop(struct dir_stack* stack, char* out, size_t out_size,
              int* path_depth);
int stack_pop_meta(struct dir_stack* stack, char* out, size_t out_size,
                   struct queue_task_meta* meta);

#endif// FS_DIR_STACK_H
