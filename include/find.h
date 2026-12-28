#ifndef FS_FIND_H
#define FS_FIND_H

#include "args.h"
#include "output.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

#define MAX_FIND_NODES        1024
#define MAX_FIND_ROOTS        256
#define FIND_ROOT_ARENA_BYTES (128 * 1024)
#define MAX_FIND_EXEC_ARGS    256
#define MAX_FIND_OUTPUTS      32
#define MAX_FIND_BATCHES      16
#define FIND_BATCH_BYTES      12288
#define FIND_BATCH_MAX_PATHS  128

/* Requirements collected while parsing the expression. */
#define FIND_REQ_META     (1u << 0)
#define FIND_REQ_EMPTYDIR (1u << 1)
#define FIND_REQ_LINK     (1u << 2)
#define FIND_REQ_TARGET   (1u << 3)

/* Node flags. */
#define FIND_FLAG_ICASE       (1u << 0)
#define FIND_FLAG_EXEC_BATCH  (1u << 1)
#define FIND_FLAG_TYPE_BITS   (1u << 2)

/* Comparison kinds. */
enum FindCmp { FIND_CMP_EQ, FIND_CMP_GT, FIND_CMP_LT };

/* Time field selector. */
enum FindTimeField {
  FIND_TIME_MTIME = 0,
  FIND_TIME_ATIME = 1,
  FIND_TIME_CTIME = 2,
};

enum EntryKind {
  ENTRY_FILE,
  ENTRY_DIR,
  ENTRY_SYMLINK,
  ENTRY_SOCKET,
  ENTRY_PIPE,
  ENTRY_BLOCK,
  ENTRY_CHAR,
  ENTRY_OTHER,
};

struct entry_info {
  enum EntryKind kind;
  bool           executable;
  bool           empty;
  bool           link_to_dir;
  bool           has_meta;
  bool           is_symlink;
  bool           broken_link;
  bool           follow_active;
  bool           followed;
  bool           target_known;
  enum EntryKind target_kind;
  unsigned long long size;
  long long          mtime;

  bool               has_stat;
  unsigned int       mode;
  unsigned long long uid;
  unsigned long long gid;
  unsigned long long nlink;
  unsigned long long ino;
  unsigned long long dev;
  unsigned long long rdev;
  unsigned long long blocks;
  struct timespec    mtim;
  struct timespec    atim;
  struct timespec    ctim;
};

enum FindNodeKind {
  FN_AND,
  FN_OR,
  FN_NOT,
  FN_COMMA,
  FN_TRUE,
  FN_FALSE,
  FN_NAME,
  FN_INAME,
  FN_PATH,
  FN_IPATH,
  FN_LNAME,
  FN_ILNAME,
  FN_REGEX,
  FN_IREGEX,
  FN_TYPE,
  FN_XTYPE,
  FN_SIZE,
  FN_EMPTY,
  FN_PERM,
  FN_USER,
  FN_GROUP,
  FN_UID,
  FN_GID,
  FN_NOUSER,
  FN_NOGROUP,
  FN_READABLE,
  FN_WRITABLE,
  FN_EXECUTABLE,
  FN_LINKS,
  FN_INUM,
  FN_SAMEFILE,
  FN_NEWER,
  FN_TIME,
  FN_FSTYPE,
  FN_PRINT,
  FN_PRINT0,
  FN_PRINTF,
  FN_FPRINT,
  FN_FPRINT0,
  FN_FPRINTF,
  FN_LS,
  FN_FLS,
  FN_EXEC,
  FN_EXECDIR,
  FN_OK,
  FN_OKDIR,
  FN_DELETE,
  FN_PRUNE,
  FN_QUIT,
};

struct find_node {
  enum FindNodeKind kind;
  unsigned char     flags;
  unsigned char     cmp;
  unsigned char     field;
  int               left;
  int               right;
  int               ival;
  long long         ival64;
  unsigned long long uval;
  unsigned long long uval2;
  const char*       str;
  const char*       str2;
  char**            argv;
  int               argc;
  struct fs_regex*  regex;
};

struct find_program {
  struct find_node nodes[MAX_FIND_NODES];
  int               node_count;
  int               root;
  unsigned          need_flags;
  bool              has_action;
  bool              depth_first;
  bool              xdev;
  bool              daystart;
  bool              ignore_readdir_race;
  bool              warn;
  bool              files0_from_seen;
  int               maxdepth; /* -1 means unlimited */
  int               mindepth;
  int               output_count;
  int               batch_count;
  int               regex_count;
  char              root_arena[FIND_ROOT_ARENA_BYTES];
  size_t            root_arena_used;
  const char*       roots[MAX_FIND_ROOTS];
  int               root_count;
  const char*       files0_from;
};

struct find_output_file {
  FILE* fp;
};

struct find_batch {
  bool           active;
  int            node_index;
  bool           dir_set;
  char           dir[1024];
  char           arena[FIND_BATCH_BYTES];
  size_t         used;
  int            count;
};

struct find_runtime {
  struct find_output_file files[MAX_FIND_OUTPUTS];
  struct find_batch       batches[MAX_FIND_BATCHES];
  bool                    initialized;
  bool                    mutex_ready;
  atomic_bool             action_failed;
#ifdef _WIN32
  CRITICAL_SECTION mutex;
#else
  pthread_mutex_t mutex;
#endif
};

struct fs_regex_scratch;

struct find_eval_env {
  const struct find_program* program;
  const struct arg_processed* argout;
  const struct entry_info* info;
  const char* path;
  const char* name;
  const char* root_path;
  int         depth;
  long long   now;
  struct out_buf* out;
  struct find_runtime* runtime;
  struct fs_regex_scratch* scratch;
  atomic_bool* abort_search;
  bool prune;
  bool quit;
};

int  find_parse_args(struct arg_processed* argout, int argc, char** argv);
void find_program_free(struct find_program* program);

int  find_runtime_init(struct find_runtime* runtime,
                       const struct find_program* program);
void find_runtime_destroy(struct find_runtime* runtime,
                          const struct find_program* program);
int  find_runtime_flush_batches(struct find_runtime* runtime,
                                const struct find_program* program);
bool find_eval(struct find_eval_env* env, int node_index);

#endif// FS_FIND_H
