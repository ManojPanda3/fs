#define _GNU_SOURCE

#include "find.h"

#include "regex.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/vfs.h>
#include <linux/magic.h>
#endif

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <process.h>
#include <windows.h>
#define access _access
#define F_OK 0
#define R_OK 4
#define W_OK 2
#define X_OK 1
#else
#include <sys/wait.h>
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

static void runtime_lock(struct find_runtime* rt)
{
#ifdef _WIN32
  EnterCriticalSection(&rt->mutex);
#else
  pthread_mutex_lock(&rt->mutex);
#endif
}

static void runtime_unlock(struct find_runtime* rt)
{
#ifdef _WIN32
  LeaveCriticalSection(&rt->mutex);
#else
  pthread_mutex_unlock(&rt->mutex);
#endif
}

/* ------------------------------------------------------------------------- */
/* Shell-style globbing for -name/-path/-lname and ignore-style patterns.     */
/* ------------------------------------------------------------------------- */

static char lower_ascii(char c, bool ci)
{
  return ci ? (char)tolower((unsigned char)c) : c;
}

static bool glob_class_match(const char** pat_io, char c, bool ci)
{
  const char* p= *pat_io;
  bool        negate= false;
  if(*p == '!' || *p == '^') {
    negate= true;
    p++;
  }
  bool matched= false;
  char lc     = lower_ascii(c, ci);
  bool first  = true;
  while(*p != '\0' && (*p != ']' || first)) {
    first= false;
    char start= *p++;
    if(*p == '-' && p[1] != '\0' && p[1] != ']') {
      p++;
      char end= *p++;
      char ls = lower_ascii(start, ci);
      char le = lower_ascii(end, ci);
      if(lc >= ls && lc <= le) matched= true;
    } else {
      if(lower_ascii(start, ci) == lc) matched= true;
    }
  }
  if(*p == ']') p++;
  *pat_io= p;
  return negate ? !matched : matched;
}

static bool find_glob_rec(const char* p, const char* t, bool ci,
                          bool pathname)
{
  while(*p != '\0') {
    if(*p == '*') {
      while(*p == '*') p++;
      /* Try matching the remaining pattern at zero or more characters. */
      for(;;) {
        if(find_glob_rec(p, t, ci, pathname)) return true;
        if(*t == '\0') return false;
        if(pathname && *t == '/') return false;
        t++;
      }
    }
    if(*t == '\0') return false;
    if(*p == '?') {
      if(pathname && *t == '/') return false;
      p++;
      t++;
      continue;
    }
    if(*p == '[') {
      if(pathname && *t == '/') return false;
      const char* next= p + 1;
      if(!glob_class_match(&next, *t, ci)) return false;
      p= next;
      t++;
      continue;
    }
    if(*p == '\\' && p[1] != '\0') p++;
    if(lower_ascii(*p, ci) != lower_ascii(*t, ci)) return false;
    p++;
    t++;
  }
  return *t == '\0';
}

static bool find_glob_match(const char* pattern, const char* text, bool ci,
                            bool pathname)
{
  if(pattern == NULL || text == NULL) return false;
  return find_glob_rec(pattern, text, ci, pathname);
}

/* ------------------------------------------------------------------------- */
/* Runtime actions: output files, batches, commands.                         */
/* ------------------------------------------------------------------------- */

static int find_runtime_init_internal(struct find_runtime* rt,
                                      const struct find_program* program)
{
  memset(rt, 0, sizeof(*rt));
#ifdef _WIN32
  InitializeCriticalSection(&rt->mutex);
#else
  if(pthread_mutex_init(&rt->mutex, NULL) != 0) return 1;
#endif
  rt->mutex_ready= true;
  atomic_init(&rt->action_failed, false);
  rt->initialized= true;

  for(int i= 0; i < program->node_count; ++i) {
    const struct find_node* node= &program->nodes[i];
    if(node->kind != FN_FPRINT && node->kind != FN_FPRINT0 &&
       node->kind != FN_FPRINTF && node->kind != FN_FLS) {
      continue;
    }
    const char* path= node->str2 != NULL ? node->str2 : node->str;
    if(node->ival < 0 || node->ival >= MAX_FIND_OUTPUTS) continue;
    FILE* fp= fopen(path, "w");
    if(fp == NULL) {
      fprintf(stderr, "fs: %s: %s\n", path, strerror(errno));
      return 1;
    }
    rt->files[node->ival].fp= fp;
  }
  return 0;
}

int find_runtime_init(struct find_runtime* runtime,
                      const struct find_program* program)
{
  int rc= find_runtime_init_internal(runtime, program);
  if(rc != 0) {
    for(int i= 0; i < MAX_FIND_OUTPUTS; ++i) {
      if(runtime->files[i].fp != NULL) fclose(runtime->files[i].fp);
    }
    if(runtime->mutex_ready) {
#ifdef _WIN32
      DeleteCriticalSection(&runtime->mutex);
#else
      pthread_mutex_destroy(&runtime->mutex);
#endif
    }
    memset(runtime, 0, sizeof(*runtime));
  }
  return rc;
}

static int spawn_command(char* const* cmd, const char* dir)
{
#ifdef _WIN32
  (void)dir;
  intptr_t rc= _spawnvp(_P_WAIT, cmd[0], (const char* const*)cmd);
  return rc == 0 ? 0 : 1;
#else
  pid_t pid= fork();
  if(pid < 0) {
    perror("fork");
    return 1;
  }
  if(pid == 0) {
    if(dir != NULL && dir[0] != '\0' && strcmp(dir, ".") != 0) {
      if(chdir(dir) != 0) {
        perror(dir);
        _exit(127);
      }
    }
    execvp(cmd[0], cmd);
    perror(cmd[0]);
    _exit(127);
  }
  int status= 0;
  while(waitpid(pid, &status, 0) < 0) {
    if(errno == EINTR) continue;
    perror("waitpid");
    return 1;
  }
  if(WIFEXITED(status)) return WEXITSTATUS(status) == 0 ? 0 : 1;
  return 1;
#endif
}

struct find_dir_parts {
  const char* dir;
  char        dir_buf[PATH_MAX];
  char        base_buf[PATH_MAX];
};

static void split_execdir_path(const char* path, struct find_dir_parts* out)
{
  size_t len= strlen(path);
  while(len > 1 && path[len - 1] == '/') len--;
  const char* slash= NULL;
  for(size_t i= 0; i < len; ++i) {
    if(path[i] == '/') slash= path + i;
  }
  if(slash == NULL) {
    out->dir= ".";
    size_t n= len < PATH_MAX - 1 ? len : PATH_MAX - 1;
    memcpy(out->base_buf, path, n);
    out->base_buf[n]= '\0';
  } else if(slash == path) {
    out->dir= "/";
    size_t n= len - 1;
    if(n >= PATH_MAX) n= PATH_MAX - 1;
    memcpy(out->base_buf, path + 1, n);
    out->base_buf[n]= '\0';
  } else {
    size_t dlen= (size_t)(slash - path);
    if(dlen >= sizeof(out->dir_buf)) dlen= sizeof(out->dir_buf) - 1;
    memcpy(out->dir_buf, path, dlen);
    out->dir_buf[dlen]= '\0';
    out->dir= out->dir_buf;
    size_t n= len - (size_t)(slash - path) - 1;
    if(n >= PATH_MAX) n= PATH_MAX - 1;
    memcpy(out->base_buf, slash + 1, n);
    out->base_buf[n]= '\0';
  }
}

static void make_execdir_replacement(const char* base, char* out,
                                     size_t out_size)
{
  if(strcmp(base, ".") == 0) {
    snprintf(out, out_size, "./.");
  } else if(strcmp(base, "/") == 0 || base[0] == '\0') {
    snprintf(out, out_size, "./");
  } else {
    snprintf(out, out_size, "./%s", base);
  }
}

static bool append_substituted_arg(const char* src, const char* replacement,
                                   char* arena, size_t arena_size,
                                   size_t* arena_used, const char** out)
{
  if(strstr(src, "{}") == NULL) {
    *out= src;
    return true;
  }
  size_t src_len  = strlen(src);
  size_t repl_len = strlen(replacement);
  size_t occurrences= 0;
  for(const char* p= src; (p= strstr(p, "{}")) != NULL; p+= 2) occurrences++;
  size_t need= src_len + 1;
  if(repl_len >= 2) {
    size_t extra= occurrences * (repl_len - 2);
    if(need > SIZE_MAX - extra) return false;
    need+= extra;
  } else {
    size_t remove= occurrences * (2 - repl_len);
    if(remove >= need) return false;
    need-= remove;
  }
  if(*arena_used > arena_size || need > arena_size - *arena_used) return false;
  char* dst= arena + *arena_used;
  const char* p= src;
  char* q= dst;
  while(*p) {
    if(p[0] == '{' && p[1] == '}') {
      memcpy(q, replacement, repl_len);
      q+= repl_len;
      p+= 2;
    } else {
      *q++= *p++;
    }
  }
  *q= '\0';
  *arena_used+= (size_t)(q - dst) + 1;
  *out= dst;
  return true;
}

static bool build_exec_argv(const struct find_node* node,
                            const char* replacement, char* arena,
                            size_t arena_size, char** argv, int* out_count)
{
  size_t used= 0;
  int    count= 0;
  for(int i= 0; i < node->argc; ++i) {
    if(count >= MAX_FIND_EXEC_ARGS) return false;
    const char* arg= NULL;
    if(!append_substituted_arg(node->argv[i], replacement, arena,
                               arena_size, &used, &arg)) {
      return false;
    }
    argv[count++]= (char*)arg;
  }
  argv[count]= NULL;
  *out_count= count;
  return true;
}

static int prompt_confirm(struct find_runtime* rt, char* const* argv)
{
  runtime_lock(rt);
  fputs("< ", stderr);
  for(int i= 0; argv[i] != NULL; ++i) {
    if(i > 0) fputc(' ', stderr);
    fputs(argv[i], stderr);
  }
  fputs(" > ? ", stderr);
  fflush(stderr);
  char line[256];
  bool yes= false;
  if(fgets(line, sizeof(line), stdin) != NULL) {
    yes= line[0] == 'y' || line[0] == 'Y';
  }
  runtime_unlock(rt);
  return yes ? 1 : 0;
}

static bool run_argv_with_ok(struct find_runtime* rt, char** argv,
                             const char* dir, bool ask)
{
  if(ask) {
    if(!prompt_confirm(rt, argv)) return false;
  }
  return spawn_command(argv, dir) == 0;
}

static bool run_exec_single(struct find_eval_env* env,
                            const struct find_node* node)
{
  const char* path= env->path;
  struct find_dir_parts parts;
  memset(&parts, 0, sizeof(parts));
  const char* replacement= path;
  const char* dir        = NULL;
  bool        is_dir_exec= node->kind == FN_EXECDIR || node->kind == FN_OKDIR;
  if(is_dir_exec) {
    split_execdir_path(path, &parts);
    char repl[PATH_MAX + 8];
    make_execdir_replacement(parts.base_buf, repl, sizeof(repl));
    char* argv[MAX_FIND_EXEC_ARGS + 1];
    char  subst_arena[32768];
    size_t used= 0;
    int count= 0;
    for(int i= 0; i < node->argc; ++i) {
      const char* arg= NULL;
      if(!append_substituted_arg(node->argv[i], repl, subst_arena,
                                 sizeof(subst_arena), &used, &arg)) {
        fprintf(stderr, "fs: command arguments are too long\n");
        return false;
      }
      argv[count++]= (char*)arg;
    }
    argv[count]= NULL;
    bool ask= node->kind == FN_OK || node->kind == FN_OKDIR;
    return run_argv_with_ok(env->runtime, argv, parts.dir, ask);
  }

  char* argv[MAX_FIND_EXEC_ARGS + 1];
  char  subst_arena[32768];
  size_t used= 0;
  int count= 0;
  if(!build_exec_argv(node, replacement, subst_arena, sizeof(subst_arena),
                      argv, &count)) {
    fprintf(stderr, "fs: command arguments are too long\n");
    return false;
  }
  bool ask= node->kind == FN_OK || node->kind == FN_OKDIR;
  return run_argv_with_ok(env->runtime, argv, dir, ask);
}

static bool flush_batch_locked(struct find_runtime* rt,
                               const struct find_program* program,
                               struct find_batch* batch)
{
  if(!batch->active) return true;
  const struct find_node* node= &program->nodes[batch->node_index];
  bool is_dir_exec= node->kind == FN_EXECDIR;
  char* argv[MAX_FIND_EXEC_ARGS + FIND_BATCH_MAX_PATHS + 1];
  int   count= 0;
  for(int i= 0; i < node->argc - 1; ++i) {
    argv[count++]= node->argv[i];
  }
  const char* paths[FIND_BATCH_MAX_PATHS];
  int         path_count= 0;
  size_t      pos= 0;
  while(pos < batch->used && path_count < FIND_BATCH_MAX_PATHS) {
    paths[path_count++]= batch->arena + pos;
    pos+= strlen(batch->arena + pos) + 1;
  }
  for(int i= 0; i < path_count; ++i) {
    argv[count++]= (char*)paths[i];
  }
  argv[count]= NULL;
  int rc= spawn_command(argv, is_dir_exec ? batch->dir : NULL);
  if(rc != 0) atomic_store(&rt->action_failed, true);
  batch->active= false;
  batch->used   = 0;
  batch->count  = 0;
  batch->dir_set= false;
  return true;
}

static bool add_to_batch(struct find_eval_env* env, const struct find_node* node,
                         int node_index, const char* path)
{
  struct find_runtime* rt= env->runtime;
  struct find_batch*   batch= &rt->batches[node->ival];
  bool                 is_dir_exec= node->kind == FN_EXECDIR;
  char                 dir[1024];
  char                 replacement[PATH_MAX + 8];
  const char*          stored= path;
  if(is_dir_exec) {
    struct find_dir_parts parts;
    memset(&parts, 0, sizeof(parts));
    split_execdir_path(path, &parts);
    snprintf(dir, sizeof(dir), "%s", parts.dir);
    make_execdir_replacement(parts.base_buf, replacement,
                             sizeof(replacement));
    stored= replacement;
  }
  size_t len= strlen(stored) + 1;

  bool ok= true;
  runtime_lock(rt);
  if(batch->active &&
     (batch->count >= FIND_BATCH_MAX_PATHS ||
      batch->used + len > FIND_BATCH_BYTES ||
      (is_dir_exec && (!batch->dir_set || strcmp(batch->dir, dir) != 0)))) {
    ok= flush_batch_locked(rt, env->program, batch);
  }
  if(!batch->active) {
    memset(batch, 0, sizeof(*batch));
    batch->active    = true;
    batch->node_index= node_index;
    if(is_dir_exec) {
      batch->dir_set= true;
      snprintf(batch->dir, sizeof(batch->dir), "%s", dir);
    }
  }
  if(ok && batch->used + len <= FIND_BATCH_BYTES &&
     batch->count < FIND_BATCH_MAX_PATHS) {
    memcpy(batch->arena + batch->used, stored, len);
    batch->used+= len;
    batch->count++;
  } else {
    ok= false;
  }
  runtime_unlock(rt);
  return ok;
}

int find_runtime_flush_batches(struct find_runtime* runtime,
                               const struct find_program* program)
{
  bool ok= true;
  for(int i= 0; i < MAX_FIND_BATCHES; ++i) {
    if(!runtime->batches[i].active) continue;
    runtime_lock(runtime);
    if(runtime->batches[i].active) {
      if(!flush_batch_locked(runtime, program, &runtime->batches[i])) ok= false;
    }
    runtime_unlock(runtime);
  }
  if(atomic_load(&runtime->action_failed)) ok= false;
  return ok ? 0 : 1;
}

void find_runtime_destroy(struct find_runtime* runtime,
                          const struct find_program* program)
{
  (void)program;
  if(!runtime->initialized) return;
  for(int i= 0; i < MAX_FIND_OUTPUTS; ++i) {
    if(runtime->files[i].fp != NULL) {
      fclose(runtime->files[i].fp);
      runtime->files[i].fp= NULL;
    }
  }
  if(runtime->mutex_ready) {
#ifdef _WIN32
    DeleteCriticalSection(&runtime->mutex);
#else
    pthread_mutex_destroy(&runtime->mutex);
#endif
  }
  runtime->mutex_ready= false;
  runtime->initialized = false;
}

/* ------------------------------------------------------------------------- */
/* Formatting helpers.                                                       */
/* ------------------------------------------------------------------------- */

struct fmt_sink {
  bool            to_file;
  struct out_buf* out;
  FILE*           file;
};

static int sink_write(struct fmt_sink* sink, const char* data, size_t len)
{
  if(len == 0) return 0;
  if(sink->to_file) {
    return fwrite(data, 1, len, sink->file) == len ? 0 : 1;
  }
  return out_data(sink->out, data, len);
}

static int sink_str(struct fmt_sink* sink, const char* s)
{
  return sink_write(sink, s, strlen(s));
}

static int sink_char(struct fmt_sink* sink, char c)
{
  return sink_write(sink, &c, 1);
}

static const char* entry_type_char(enum EntryKind kind)
{
  switch(kind) {
  case ENTRY_FILE: return "f";
  case ENTRY_DIR: return "d";
  case ENTRY_SYMLINK: return "l";
  case ENTRY_SOCKET: return "s";
  case ENTRY_PIPE: return "p";
  case ENTRY_BLOCK: return "b";
  case ENTRY_CHAR: return "c";
  default: return "?";
  }
}

static char mode_type_char(unsigned int mode)
{
  if(S_ISDIR(mode)) return 'd';
  if(S_ISLNK(mode)) return 'l';
  if(S_ISSOCK(mode)) return 's';
  if(S_ISFIFO(mode)) return 'p';
  if(S_ISBLK(mode)) return 'b';
  if(S_ISCHR(mode)) return 'c';
  if(S_ISREG(mode)) return '-';
  return '?';
}

static void format_mode_string(unsigned int mode, char out[11])
{
  out[0]= mode_type_char(mode);
  out[1]= (mode & 0400) ? 'r' : '-';
  out[2]= (mode & 0200) ? 'w' : '-';
  if(mode & 04000) out[3]= (mode & 0100) ? 's' : 'S';
  else out[3]= (mode & 0100) ? 'x' : '-';
  out[4]= (mode & 0040) ? 'r' : '-';
  out[5]= (mode & 0020) ? 'w' : '-';
  if(mode & 02000) out[6]= (mode & 0010) ? 's' : 'S';
  else out[6]= (mode & 0010) ? 'x' : '-';
  out[7]= (mode & 0004) ? 'r' : '-';
  out[8]= (mode & 0002) ? 'w' : '-';
  if(mode & 01000) out[9]= (mode & 0001) ? 't' : 'T';
  else out[9]= (mode & 0001) ? 'x' : '-';
  out[10]= '\0';
}

static bool cmp_u64(unsigned long long value, unsigned long long target,
                    unsigned char cmp)
{
  if(cmp == FIND_CMP_GT) return value > target;
  if(cmp == FIND_CMP_LT) return value < target;
  return value == target;
}

static bool timespec_after(const struct timespec* a, long long sec,
                           unsigned long long nsec)
{
  if((long long)a->tv_sec != sec) return (long long)a->tv_sec > sec;
  return (unsigned long long)a->tv_nsec > nsec;
}

static bool type_matches_bits(enum EntryKind kind, unsigned long long bits)
{
  switch(kind) {
  case ENTRY_FILE: return (bits & (1u << 0)) != 0;
  case ENTRY_DIR: return (bits & (1u << 1)) != 0;
  case ENTRY_SYMLINK: return (bits & (1u << 2)) != 0;
  case ENTRY_SOCKET: return (bits & (1u << 3)) != 0;
  case ENTRY_PIPE: return (bits & (1u << 4)) != 0;
  case ENTRY_BLOCK: return (bits & (1u << 5)) != 0;
  case ENTRY_CHAR: return (bits & (1u << 6)) != 0;
  default: return false;
  }
}

static enum EntryKind kind_from_mode(unsigned int mode)
{
  if(S_ISDIR(mode)) return ENTRY_DIR;
  if(S_ISLNK(mode)) return ENTRY_SYMLINK;
  if(S_ISSOCK(mode)) return ENTRY_SOCKET;
  if(S_ISFIFO(mode)) return ENTRY_PIPE;
  if(S_ISBLK(mode)) return ENTRY_BLOCK;
  if(S_ISCHR(mode)) return ENTRY_CHAR;
  if(S_ISREG(mode)) return ENTRY_FILE;
  return ENTRY_OTHER;
}

static bool uid_has_name(unsigned long long uid)
{
  char           buf[8192];
  struct passwd  pw;
  struct passwd* result= NULL;
  int rc= getpwuid_r((uid_t)uid, &pw, buf, sizeof(buf), &result);
  return rc == 0 && result != NULL;
}

static bool gid_has_name(unsigned long long gid)
{
  char          buf[8192];
  struct group  gr;
  struct group* result= NULL;
  int rc= getgrgid_r((gid_t)gid, &gr, buf, sizeof(buf), &result);
  return rc == 0 && result != NULL;
}

static void uid_to_name(unsigned long long uid, char* out, size_t size)
{
  char           buf[8192];
  struct passwd  pw;
  struct passwd* result= NULL;
  if(getpwuid_r((uid_t)uid, &pw, buf, sizeof(buf), &result) == 0 &&
     result != NULL && result->pw_name != NULL) {
    snprintf(out, size, "%s", result->pw_name);
  } else {
    snprintf(out, size, "%llu", uid);
  }
}

static void gid_to_name(unsigned long long gid, char* out, size_t size)
{
  char          buf[8192];
  struct group  gr;
  struct group* result= NULL;
  if(getgrgid_r((gid_t)gid, &gr, buf, sizeof(buf), &result) == 0 &&
     result != NULL && result->gr_name != NULL) {
    snprintf(out, size, "%s", result->gr_name);
  } else {
    snprintf(out, size, "%llu", gid);
  }
}

static const char* fstype_name(const char* path, char* buf, size_t size)
{
#ifdef __linux__
  struct statfs sfs;
  if(statfs(path, &sfs) != 0) return "unknown";
  switch((unsigned long)sfs.f_type) {
#ifdef PROC_SUPER_MAGIC
  case PROC_SUPER_MAGIC: return "proc";
#endif
#ifdef SYSFS_MAGIC
  case SYSFS_MAGIC: return "sysfs";
#endif
#ifdef TMPFS_MAGIC
  case TMPFS_MAGIC: return "tmpfs";
#endif
#ifdef EXT2_SUPER_MAGIC
  case EXT2_SUPER_MAGIC: return "ext2/ext3";
#endif
#ifdef BTRFS_SUPER_MAGIC
  case BTRFS_SUPER_MAGIC: return "btrfs";
#endif
#ifdef XFS_SUPER_MAGIC
  case XFS_SUPER_MAGIC: return "xfs";
#endif
#ifdef OVERLAYFS_SUPER_MAGIC
  case OVERLAYFS_SUPER_MAGIC: return "overlay";
#endif
#ifdef NFS_SUPER_MAGIC
  case NFS_SUPER_MAGIC: return "nfs";
#endif
#ifdef FUSE_SUPER_MAGIC
  case FUSE_SUPER_MAGIC: return "fuse";
#endif
  default:
    snprintf(buf, size, "0x%lx", (unsigned long)sfs.f_type);
    return buf;
  }
#else
  (void)path;
  snprintf(buf, size, "unknown");
  return buf;
#endif
}

static void path_dirname(const char* path, char* out, size_t out_size)
{
  size_t len= strlen(path);
  while(len > 1 && path[len - 1] == '/') len--;
  if(len == 0) {
    snprintf(out, out_size, ".");
    return;
  }
  if(len == 1 && path[0] == '/') {
    snprintf(out, out_size, "/");
    return;
  }
  const char* end= path + len;
  const char* slash= NULL;
  for(const char* q= end; q > path; --q) {
    if(q[-1] == '/') {
      slash= q - 1;
      break;
    }
  }
  if(slash == NULL) {
    snprintf(out, out_size, ".");
    return;
  }
  if(slash == path) {
    snprintf(out, out_size, "/");
    return;
  }
  size_t plen= (size_t)(slash - path);
  if(plen >= out_size) plen= out_size - 1;
  memcpy(out, path, plen);
  out[plen]= '\0';
}

static void path_basename_printf(const char* path, char* out, size_t out_size)
{
  size_t len= strlen(path);
  if(len == 0) {
    out[0]= '\0';
    return;
  }
  size_t core= len;
  while(core > 0 && path[core - 1] == '/') core--;
  bool trailing= core < len;
  if(core == 0) {
    snprintf(out, out_size, "/");
    return;
  }
  const char* end= path + core;
  const char* start= end;
  while(start > path && start[-1] != '/') start--;
  size_t blen= (size_t)(end - start);
  size_t need= blen + (trailing ? 1 : 0);
  if(need >= out_size) need= out_size - 1;
  memcpy(out, start, blen < need ? blen : need);
  size_t pos= blen < need ? blen : need;
  if(trailing && pos < out_size - 1) out[pos++]= '/';
  out[pos]= '\0';
}

static const char* path_relative_to_root(const char* path,
                                         const char* root,
                                         char* tmp, size_t tmp_size)
{
  (void)tmp;
  (void)tmp_size;
  if(root == NULL || root[0] == '\0') return path;
  size_t rlen= strlen(root);
  if(strcmp(path, root) == 0) return "";
  if(rlen > 0 && root[rlen - 1] == '/') {
    if(strncmp(path, root, rlen) == 0) return path + rlen;
  } else if(strncmp(path, root, rlen) == 0 && path[rlen] == '/') {
    return path + rlen + 1;
  }
  return path;
}

static int write_padded(struct fmt_sink* sink, const char* value, int width,
                        bool left, int precision, bool zero_pad)
{
  size_t len= strlen(value);
  if(precision >= 0 && (size_t)precision < len) len= (size_t)precision;
  int pad= width - (int)len;
  if(pad > 0 && !left) {
    char fill= zero_pad ? '0' : ' ';
    for(int i= 0; i < pad; ++i) {
      if(sink_char(sink, fill) != 0) return 1;
    }
  }
  if(sink_write(sink, value, len) != 0) return 1;
  if(pad > 0 && left) {
    for(int i= 0; i < pad; ++i) {
      if(sink_char(sink, ' ') != 0) return 1;
    }
  }
  return 0;
}

static int write_number(struct fmt_sink* sink, unsigned long long value,
                        bool is_signed, long long svalue, char conv,
                        const char* flags, int width, int precision,
                        bool left, bool zero_pad)
{
  char spec[32];
  size_t n= 0;
  spec[n++]= '%';
  if(flags != NULL) {
    for(const char* f= flags; *f; ++f) spec[n++]= *f;
  }
  if(width > 0) {
    n+= (size_t)snprintf(spec + n, sizeof(spec) - n, "%d", width);
  }
  if(precision >= 0) {
    n+= (size_t)snprintf(spec + n, sizeof(spec) - n, ".%d", precision);
  }
  if(is_signed) {
    spec[n++]= 'l';
    spec[n++]= 'l';
    spec[n++]= conv;
    spec[n]= '\0';
    char buf[128];
    int  len= snprintf(buf, sizeof(buf), spec, svalue);
    if(len < 0) return 1;
    if(len >= (int)sizeof(buf)) len= (int)sizeof(buf) - 1;
    return sink_write(sink, buf, (size_t)len);
  }
  spec[n++]= 'l';
  spec[n++]= 'l';
  spec[n++]= conv;
  spec[n]= '\0';
  char buf[128];
  int  len= snprintf(buf, sizeof(buf), spec, value);
  if(len < 0) return 1;
  if(len >= (int)sizeof(buf)) len= (int)sizeof(buf) - 1;
  return sink_write(sink, buf, (size_t)len);
  (void)left;
  (void)zero_pad;
}

static int format_time_frac(const struct timespec* ts, char directive,
                            char* out, size_t out_size)
{
  time_t t= ts->tv_sec;
  struct tm tm;
  if(localtime_r(&t, &tm) == NULL) {
    out[0]= '\0';
    return 1;
  }
  unsigned long long frac10= (unsigned long long)ts->tv_nsec * 10ULL;
  if(directive == '@') {
    snprintf(out, out_size, "%lld.%010llu", (long long)ts->tv_sec, frac10);
    return 0;
  }
  if(directive == '+') {
    char date[64];
    strftime(date, sizeof(date), "%Y-%m-%d+%H:%M:%S", &tm);
    snprintf(out, out_size, "%s.%010llu", date, frac10);
    return 0;
  }
  if(directive == 'S') {
    snprintf(out, out_size, "%02d.%010llu", tm.tm_sec, frac10);
    return 0;
  }
  char fmt[4]= {'%', directive, '\0', '\0'};
  size_t len= strftime(out, out_size, fmt, &tm);
  if(len == 0 && directive != '\0') {
    if(out_size > 1) {
      out[0]= directive;
      out[1]= '\0';
    }
  }
  return 0;
}

static int format_ctime_into(const struct timespec* ts, char* out,
                             size_t out_size)
{
  time_t t= ts->tv_sec;
  struct tm tm;
  if(localtime_r(&t, &tm) == NULL) {
    out[0]= '\0';
    return 1;
  }
  char date[64];
  strftime(date, sizeof(date), "%a %b %e %H:%M:%S", &tm);
  snprintf(out, out_size, "%s.%010llu %04d", date,
           (unsigned long long)ts->tv_nsec * 10ULL, tm.tm_year + 1900);
  return 0;
}

static int write_ctime_style(struct fmt_sink* sink, const struct timespec* ts)
{
  char buf[160];
  if(format_ctime_into(ts, buf, sizeof(buf)) != 0) return 1;
  return sink_str(sink, buf);
}

static int format_printf_text(struct find_eval_env* env, char directive,
                              char* out, size_t out_size, bool* is_number,
                              unsigned long long* uval, bool* is_signed,
                              long long* sval, char* conv)
{
  const struct entry_info* info= env->info;
  *is_number= false;
  *is_signed= false;
  *conv     = 's';
  out[0]    = '\0';
  switch(directive) {
  case 'p':
    snprintf(out, out_size, "%s", env->path);
    return 0;
  case 'f':
    path_basename_printf(env->path, out, out_size);
    return 0;
  case 'h':
    path_dirname(env->path, out, out_size);
    return 0;
  case 'H':
    snprintf(out, out_size, "%s",
             env->root_path != NULL ? env->root_path : "");
    return 0;
  case 'P':
    snprintf(out, out_size, "%s",
             path_relative_to_root(env->path, env->root_path, out,
                                   out_size));
    return 0;
  case 'd':
    *is_number= true;
    *is_signed= true;
    *sval     = env->depth;
    *conv     = 'd';
    return 0;
  case 'y':
    snprintf(out, out_size, "%s", entry_type_char(info->kind));
    return 0;
  case 'Y':
    if(info->is_symlink) {
      if(info->target_known) {
        snprintf(out, out_size, "%s",
                 entry_type_char(info->target_kind));
      } else {
        snprintf(out, out_size, "N");
      }
    } else {
      snprintf(out, out_size, "%s", entry_type_char(info->kind));
    }
    return 0;
  case 'l':
    if(info->kind == ENTRY_SYMLINK) {
      char target[PATH_MAX];
      ssize_t len= readlink(env->path, target, sizeof(target) - 1);
      if(len >= 0) {
        target[len]= '\0';
        snprintf(out, out_size, "%s", target);
      }
    }
    return 0;
  case 'm':
    *is_number= true;
    *uval     = info->mode & 07777u;
    *conv     = 'o';
    return 0;
  case 'M': {
    char m[11];
    format_mode_string(info->mode, m);
    snprintf(out, out_size, "%s", m);
    return 0;
  }
  case 'u':
    uid_to_name(info->uid, out, out_size);
    return 0;
  case 'g':
    gid_to_name(info->gid, out, out_size);
    return 0;
  case 'U':
    *is_number= true;
    *uval     = info->uid;
    *conv     = 'u';
    return 0;
  case 'G':
    *is_number= true;
    *uval     = info->gid;
    *conv     = 'u';
    return 0;
  case 's':
    *is_number= true;
    *uval     = info->size;
    *conv     = 'u';
    return 0;
  case 'b':
    *is_number= true;
    *uval     = info->blocks;
    *conv     = 'u';
    return 0;
  case 'k':
    *is_number= true;
    *uval     = (info->blocks + 1) / 2;
    *conv     = 'u';
    return 0;
  case 'i':
    *is_number= true;
    *uval     = info->ino;
    *conv     = 'u';
    return 0;
  case 'n':
    *is_number= true;
    *uval     = info->nlink;
    *conv     = 'u';
    return 0;
  case 'D':
    *is_number= true;
    *uval     = info->dev;
    *conv     = 'u';
    return 0;
  case 'F': {
    char        fb[64];
    const char* name= fstype_name(env->path, fb, sizeof(fb));
    snprintf(out, out_size, "%s", name != NULL ? name : "unknown");
    return 0;
  }
  case 'S': {
    double ratio= 0.0;
    if(info->size > 0) {
      ratio= (double)(info->blocks * 512ULL) / (double)info->size;
    }
    snprintf(out, out_size, "%g", ratio);
    return 0;
  }
  default: return 1;
  }
}

static int write_printf_format(struct find_eval_env* env, const char* fmt,
                               struct fmt_sink* sink)
{
  const char* p= fmt;
  while(*p) {
    if(*p == '\\') {
      p++;
      char ch= *p++;
      switch(ch) {
      case 'a': if(sink_char(sink, '\a') != 0) return 1; break;
      case 'b': if(sink_char(sink, '\b') != 0) return 1; break;
      case 'f': if(sink_char(sink, '\f') != 0) return 1; break;
      case 'n': if(sink_char(sink, '\n') != 0) return 1; break;
      case 'r': if(sink_char(sink, '\r') != 0) return 1; break;
      case 't': if(sink_char(sink, '\t') != 0) return 1; break;
      case 'v': if(sink_char(sink, '\v') != 0) return 1; break;
      case '\\': if(sink_char(sink, '\\') != 0) return 1; break;
      case 'c': return 0;
      case '\0': return 0;
      case '0':
      case '1':
      case '2':
      case '3':
      case '4':
      case '5':
      case '6':
      case '7': {
        unsigned int value= (unsigned int)(ch - '0');
        int          digits= 1;
        while(digits < 3 && *p >= '0' && *p <= '7') {
          value= value * 8u + (unsigned int)(*p - '0');
          p++;
          digits++;
        }
        if(sink_char(sink, (char)value) != 0) return 1;
        break;
      }
      default:
        if(sink_char(sink, ch) != 0) return 1;
        break;
      }
      continue;
    }
    if(*p != '%') {
      if(sink_char(sink, *p++) != 0) return 1;
      continue;
    }
    p++;
    if(*p == '%') {
      if(sink_char(sink, '%') != 0) return 1;
      p++;
      continue;
    }
    char   flags[16];
    size_t flags_len= 0;
    bool   left= false;
    bool   zero_pad= false;
    while(*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') {
      if(*p == '-') left= true;
      if(*p == '0') zero_pad= true;
      if(flags_len + 1 < sizeof(flags)) flags[flags_len++]= *p;
      p++;
    }
    flags[flags_len]= '\0';
    int width= 0;
    if(isdigit((unsigned char)*p)) {
      while(isdigit((unsigned char)*p)) {
        if(width < 10000) width= width * 10 + (*p - '0');
        p++;
      }
    }
    int precision= -1;
    if(*p == '.') {
      p++;
      precision= 0;
      while(isdigit((unsigned char)*p)) {
        if(precision < 10000) precision= precision * 10 + (*p - '0');
        p++;
      }
    }
    if(*p == '\0') break;
    char directive= *p++;
    if(directive == 'T' || directive == 'A' || directive == 'C') {
      if(*p == '\0') break;
      char sub= *p++;
      const struct timespec* ts= directive == 'T' ? &env->info->mtim :
                                 (directive == 'A' ? &env->info->atim :
                                                     &env->info->ctim);
      char text[160];
      format_time_frac(ts, sub, text, sizeof(text));
      if(write_padded(sink, text, width, left, precision, false) != 0) {
        return 1;
      }
      continue;
    }
    if(directive == 't' || directive == 'a' || directive == 'c') {
      const struct timespec* ts= directive == 't' ? &env->info->mtim :
                                 (directive == 'a' ? &env->info->atim :
                                                     &env->info->ctim);
      char text[160];
      format_ctime_into(ts, text, sizeof(text));
      if(write_padded(sink, text, width, left, precision, false) != 0) {
        return 1;
      }
      continue;
    }
    char               text[PATH_MAX + 64];
    bool               is_number= false;
    bool               is_signed= false;
    unsigned long long uval= 0;
    long long          sval= 0;
    char               conv= 's';
    if(format_printf_text(env, directive, text, sizeof(text), &is_number,
                          &uval, &is_signed, &sval, &conv) != 0) {
      char lit[2]= {'%', directive};
      if(sink_write(sink, lit, 2) != 0) return 1;
      continue;
    }
    if(is_number) {
      if(write_number(sink, uval, is_signed, sval, conv, flags, width,
                      precision, left, zero_pad) != 0) {
        return 1;
      }
    } else {
      if(write_padded(sink, text, width, left, precision, false) != 0) {
        return 1;
      }
    }
  }
  return 0;
}

static int write_ls_line(struct find_eval_env* env, struct fmt_sink* sink)
{
  const struct entry_info* info= env->info;
  char                     mode[11];
  format_mode_string(info->mode, mode);
  char user[128];
  char group[128];
  uid_to_name(info->uid, user, sizeof(user));
  gid_to_name(info->gid, group, sizeof(group));
  time_t t= info->mtim.tv_sec;
  struct tm tm;
  if(localtime_r(&t, &tm) == NULL) memset(&tm, 0, sizeof(tm));
  char date[64];
  long long age= (long long)env->now - (long long)t;
  if(age > 6LL * 30 * 86400 || age < -3600) {
    strftime(date, sizeof(date), "%b %e  %Y", &tm);
  } else {
    strftime(date, sizeof(date), "%b %e %H:%M", &tm);
  }
  char head[512];
  snprintf(head, sizeof(head), "%9llu %6llu %s %3llu %-8s %-8s %8llu %s ",
           info->ino, (info->blocks + 1) / 2, mode, info->nlink, user, group,
           info->size, date);
  if(sink_str(sink, head) != 0) return 1;
  if(sink_str(sink, env->path) != 0) return 1;
  if(info->kind == ENTRY_SYMLINK) {
    char target[PATH_MAX];
    ssize_t len= readlink(env->path, target, sizeof(target) - 1);
    if(len >= 0) {
      if(sink_str(sink, " -> ") != 0) return 1;
      if(sink_write(sink, target, (size_t)len) != 0) return 1;
    }
  }
  return sink_char(sink, '\n');
}

/* ------------------------------------------------------------------------- */
/* Expression evaluation.                                                    */
/* ------------------------------------------------------------------------- */

static void note_action_failure(struct find_eval_env* env)
{
  if(env->runtime != NULL) {
    atomic_store(&env->runtime->action_failed, true);
  }
}

static bool time_predicate_matches(const struct find_eval_env* env,
                                   const struct find_node* node)
{
  const struct entry_info* info= env->info;
  const struct timespec* ts= node->field == FIND_TIME_ATIME ? &info->atim :
                             (node->field == FIND_TIME_CTIME ? &info->ctim :
                                                               &info->mtim);
  long long ref= env->now;
  if(env->program->daystart) {
    time_t now= (time_t)env->now;
    struct tm tm;
    if(localtime_r(&now, &tm) != NULL) {
      tm.tm_hour= 0;
      tm.tm_min= 0;
      tm.tm_sec= 0;
      tm.tm_isdst= -1;
      time_t start= mktime(&tm);
      if(start != (time_t)-1) ref= (long long)start + 86400;
    }
  }
  long long sec_diff= ref - (long long)ts->tv_sec;
  long long nsec_diff= -(long long)ts->tv_nsec;
  if(nsec_diff < 0) {
    sec_diff--;
    nsec_diff+= 1000000000LL;
  }
  long long unit= (long long)node->uval;
  if(unit <= 0) unit= 1;
  long long quot= sec_diff / unit;
  long long rem = sec_diff % unit;
  if(rem < 0) quot--;
  long long target= node->ival64;
  if(node->cmp == FIND_CMP_GT) return quot > target;
  if(node->cmp == FIND_CMP_LT) return quot < target;
  return quot == target;
}

static bool overflow_or_empty_name(const char* s)
{
  return s == NULL || s[0] == '\0';
}

static bool eval_node(struct find_eval_env* env, int index)
{
  const struct find_program* prog= env->program;
  if(index < 0 || index >= prog->node_count) return false;
  if(env->quit) return false;
  if(env->abort_search != NULL &&
     atomic_load_explicit(env->abort_search, memory_order_acquire)) {
    return false;
  }
  const struct find_node*  node= &prog->nodes[index];
  const struct entry_info* info= env->info;

  switch(node->kind) {
  case FN_AND:
    if(!eval_node(env, node->left)) return false;
    return eval_node(env, node->right);
  case FN_OR:
    if(eval_node(env, node->left)) return true;
    return eval_node(env, node->right);
  case FN_NOT:
    return !eval_node(env, node->left);
  case FN_COMMA:
    (void)eval_node(env, node->left);
    return eval_node(env, node->right);
  case FN_TRUE: return true;
  case FN_FALSE: return false;

  case FN_NAME:
    return find_glob_match(node->str, env->name, false, false);
  case FN_INAME:
    return find_glob_match(node->str, env->name, true, false);
  case FN_PATH:
    return find_glob_match(node->str, env->path, false, false);
  case FN_IPATH:
    return find_glob_match(node->str, env->path, true, false);
  case FN_LNAME:
  case FN_ILNAME: {
    if(info->kind != ENTRY_SYMLINK) return false;
    char target[PATH_MAX];
    ssize_t len= readlink(env->path, target, sizeof(target) - 1);
    if(len < 0) return false;
    target[len]= '\0';
    return find_glob_match(node->str, target, node->kind == FN_ILNAME,
                           false);
  }
  case FN_REGEX:
  case FN_IREGEX:
    if(node->regex == NULL || env->scratch == NULL) return false;
    return fs_regex_matches(node->regex, env->path, env->scratch);
  case FN_TYPE:
    return type_matches_bits(info->kind, node->uval);
  case FN_XTYPE: {
    enum EntryKind kind= info->kind;
    if(info->is_symlink) {
      if(info->follow_active) {
        kind= ENTRY_SYMLINK;
      } else if(info->target_known) {
        kind= info->target_kind;
      } else {
        kind= ENTRY_SYMLINK;
      }
    }
    return type_matches_bits(kind, node->uval);
  }
  case FN_SIZE: {
    unsigned long long unit= node->uval;
    if(unit == 0) unit= 1;
    unsigned long long units= info->size / unit;
    if(info->size % unit != 0) units++;
    return cmp_u64(units, (unsigned long long)node->ival64, node->cmp);
  }
  case FN_EMPTY:
    return info->empty;
  case FN_PERM: {
    unsigned long long mode= info->mode & 07777u;
    unsigned long long target= node->uval;
    if(node->field == 1) return (mode & target) == target;
    if(node->field == 2) return target == 0 ? true : (mode & target) != 0;
    return mode == target;
  }
  case FN_USER:
    return info->uid == node->uval;
  case FN_GROUP:
    return info->gid == node->uval;
  case FN_UID:
    return cmp_u64(info->uid, node->uval, node->cmp);
  case FN_GID:
    return cmp_u64(info->gid, node->uval, node->cmp);
  case FN_NOUSER:
    return !uid_has_name(info->uid);
  case FN_NOGROUP:
    return !gid_has_name(info->gid);
  case FN_READABLE:
    return access(env->path, R_OK) == 0;
  case FN_WRITABLE:
    return access(env->path, W_OK) == 0;
  case FN_EXECUTABLE:
    return access(env->path, X_OK) == 0;
  case FN_LINKS:
    return cmp_u64(info->nlink, (unsigned long long)node->ival64, node->cmp);
  case FN_INUM:
    return cmp_u64(info->ino, node->uval, node->cmp);
  case FN_SAMEFILE:
    return info->dev == node->uval && info->ino == node->uval2;
  case FN_NEWER: {
    const struct timespec* ts= node->field == FIND_TIME_ATIME ? &info->atim :
                               (node->field == FIND_TIME_CTIME ? &info->ctim :
                                                                 &info->mtim);
    return timespec_after(ts, node->ival64, node->uval);
  }
  case FN_TIME:
    return time_predicate_matches(env, node);
  case FN_FSTYPE: {
    char        buf[64];
    const char* name= fstype_name(env->path, buf, sizeof(buf));
    return name != NULL && strcmp(name, node->str) == 0;
  }

  case FN_PRINT:
  case FN_PRINT0: {
    char term= node->kind == FN_PRINT0 ? '\0' : '\n';
    struct fmt_sink sink= {.to_file= false, .out= env->out};
    if(sink_write(&sink, env->path, strlen(env->path)) != 0 ||
       sink_write(&sink, &term, 1) != 0) {
      note_action_failure(env);
      return false;
    }
    return true;
  }
  case FN_PRINTF: {
    struct fmt_sink sink= {.to_file= false, .out= env->out};
    if(write_printf_format(env, node->str != NULL ? node->str : "", &sink) !=
       0) {
      note_action_failure(env);
      return false;
    }
    return true;
  }
  case FN_FPRINT:
  case FN_FPRINT0:
  case FN_FPRINTF:
  case FN_FLS: {
    struct find_runtime* rt= env->runtime;
    if(rt == NULL || node->ival < 0 || node->ival >= MAX_FIND_OUTPUTS ||
       rt->files[node->ival].fp == NULL) {
      note_action_failure(env);
      return false;
    }
    FILE* fp= rt->files[node->ival].fp;
    struct fmt_sink sink= {.to_file= true, .out= NULL, .file= fp};
    runtime_lock(rt);
    int rc= 0;
    if(node->kind == FN_FPRINT || node->kind == FN_FPRINT0) {
      char term= node->kind == FN_FPRINT0 ? '\0' : '\n';
      if(sink_write(&sink, env->path, strlen(env->path)) != 0 ||
         sink_write(&sink, &term, 1) != 0) {
        rc= 1;
      }
    } else if(node->kind == FN_FPRINTF) {
      rc= write_printf_format(env, node->str != NULL ? node->str : "", &sink);
    } else {
      rc= write_ls_line(env, &sink);
    }
    if(rc == 0) fflush(fp);
    runtime_unlock(rt);
    if(rc != 0) {
      note_action_failure(env);
      return false;
    }
    return true;
  }
  case FN_LS: {
    struct fmt_sink sink= {.to_file= false, .out= env->out};
    if(write_ls_line(env, &sink) != 0) {
      note_action_failure(env);
      return false;
    }
    return true;
  }
  case FN_EXEC:
  case FN_EXECDIR:
    if(node->flags & FIND_FLAG_EXEC_BATCH) {
      if(!add_to_batch(env, node, index, env->path)) {
        note_action_failure(env);
        return false;
      }
      return true;
    }
    return run_exec_single(env, node);
  case FN_OK:
  case FN_OKDIR:
    return run_exec_single(env, node);
  case FN_DELETE: {
    int rc;
    if(info->is_symlink) {
      rc= unlink(env->path);
    } else if(info->kind == ENTRY_DIR) {
      rc= rmdir(env->path);
    } else {
      rc= unlink(env->path);
    }
    if(rc != 0) {
      if(prog->ignore_readdir_race && errno == ENOENT) return true;
      fprintf(stderr, "fs: cannot delete '%s': %s\n", env->path,
              strerror(errno));
      note_action_failure(env);
      return false;
    }
    return true;
  }
  case FN_PRUNE:
    if(!prog->depth_first) env->prune= true;
    return true;
  case FN_QUIT:
    env->quit= true;
    if(env->abort_search != NULL) {
      atomic_store_explicit(env->abort_search, true, memory_order_release);
    }
    return true;
  }
  (void)overflow_or_empty_name;
  return false;
}

bool find_eval(struct find_eval_env* env, int node_index)
{
  if(env == NULL || env->program == NULL) return false;
  return eval_node(env, node_index);
}
