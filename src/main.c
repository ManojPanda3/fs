#include "args.h"
#include "regex.h"
#include "search.h"

#include <stddef.h>

/**
 * Rule 1: Never Allocate Heap memory for memory safety
 */
int main(int argc, char* argv[])
{
  struct arg_processed argout= {0};
  argout.color_mode         = COLOR_AUTO;

  if(get_args(&argout, argc, argv) == 1) goto exit_fail;
  if(process_args(&argout) == 1) goto exit_fail;
  if(argout.is_help || argout.completions != NULL) {
    free_regex(&argout);
    return 0;
  }
  if(compile_regex(&argout) == 1) goto exit_fail;
  if(reg_search(&argout) == 1) goto exit_fail;

  free_regex(&argout);
  return 0;

exit_fail:
  free_regex(&argout);
  return 1;
}
