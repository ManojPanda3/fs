#define _GNU_SOURCE

#include "search.h"

#include "dir_stack.h"
#include "output.h"
#include "regex.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifndef _WIN32
#include <grp.h>
#include <pwd.h>
#endif

#ifdef __linux__
#include <linux/limits.h>
#endif
#ifdef _WIN32
#include <direct.h>
#include <process.h>
#include <windows.h>
#define getcwd _getcwd
#else
#include <pthread.h>
#include <sys/wait.h>
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifdef _WIN32
#define PATH_SEP '\\'
#else
#define PATH_SEP '/'
#endif

#define RAW_BUF_SIZE 32768
#define COLOR_FIELD_SIZE 64
#define MAX_THREADS_LIMIT 64
#define MAX_EXEC_ARGS 256
#define VISITED_TABLE_SIZE 8192
#define MAX_IGNORE_RULES 1024
#define MAX_IGNORE_GROUPS 256
#define IGNORE_GROUP_TABLE 512
#define IGNORE_PATTERN_MAX 256
#define IGNORE_BASE_MAX 512
#define MAX_EXT_COLOR_RULES 128
#define MAX_NAME_COLOR_RULES 32
#define EXT_NAME_MAX 24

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
  bool           has_stat;
  unsigned long long size;
  long long          mtime;
  unsigned int       mode;
  unsigned long long uid;
  unsigned long long gid;
  unsigned long long nlink;
  unsigned long long blocks;
};

struct visited_entry {
  uint64_t dev;
  uint64_t ino;
  bool     used;
};

struct visited_set {
  struct visited_entry entries[VISITED_TABLE_SIZE];
};

struct color_ext_rule {
  char ext[EXT_NAME_MAX];
  char color[COLOR_FIELD_SIZE];
};

struct color_name_rule {
  char name[EXT_NAME_MAX];
  char color[COLOR_FIELD_SIZE];
};

struct color_theme {
  char                   dir[COLOR_FIELD_SIZE];
  char                   link[COLOR_FIELD_SIZE];
  char                   exec[COLOR_FIELD_SIZE];
  char                   fifo[COLOR_FIELD_SIZE];
  char                   sock[COLOR_FIELD_SIZE];
  char                   dev[COLOR_FIELD_SIZE];
  char                   file[COLOR_FIELD_SIZE];
  char                   reset[COLOR_FIELD_SIZE];
  struct color_ext_rule  exts[MAX_EXT_COLOR_RULES];
  int                    ext_count;
  struct color_name_rule names[MAX_NAME_COLOR_RULES];
  int                    name_count;
};

enum IgnoreMatchKind {
  IGNORE_MATCH_LITERAL,
  IGNORE_MATCH_GLOB,
  IGNORE_MATCH_SUFFIX,
  IGNORE_MATCH_PREFIX,
  IGNORE_MATCH_CONTAINS,
};

struct ignore_rule {
  char       pattern[IGNORE_PATTERN_MAX];
  atomic_int next;
  uint16_t   match_len;
  uint8_t    match_kind;
  bool       negated;
  bool       dir_only;
  bool       has_slash;
};

struct ignore_group {
  char       base[IGNORE_BASE_MAX];
  size_t     base_len;
  atomic_int head;
  int        tail;// writer-only, protected by ignore_mutex
};

struct ignore_store {
  struct ignore_rule  rules[MAX_IGNORE_RULES];
  struct ignore_group groups[MAX_IGNORE_GROUPS];
  atomic_int          table[IGNORE_GROUP_TABLE];
  atomic_size_t       count;
  atomic_size_t       group_count;
};

static struct ignore_store g_ignores;

struct dir_overflow_node {
  struct dir_overflow_node* next;
  struct queue_task_meta    meta;
  size_t                    len;
  char                      path[];
};

struct work_queue {
  struct dir_stack          stack;
  struct dir_overflow_node* overflow;
  size_t                    overflow_count;
  int                       max_threads;
  int              total_threads;
  int              busy;
  bool             stop;
  bool             failed;
#ifdef _WIN32
  CRITICAL_SECTION   mutex;
  CONDITION_VARIABLE cond;
  HANDLE             workers[MAX_THREADS_LIMIT];
  int                num_workers;
#else
  pthread_mutex_t mutex;
  pthread_cond_t  cond;
  pthread_t       workers[MAX_THREADS_LIMIT];
  int             num_workers;
#endif
};

struct search_shared {
  struct work_queue           queue;
  const struct arg_processed* argout;
  bool                        use_color;
  struct color_theme          theme;
  struct visited_set          visited;
  char                        cwd[PATH_MAX];
  long long                   now;
  atomic_size_t               result_count;
  atomic_bool                 abort_search;
  char**                      batch_paths;
  size_t                      batch_count;
  size_t                      batch_cap;
  char**                      sorted_lines;
  size_t                      sorted_count;
  size_t                      sorted_cap;
#ifdef _WIN32
  CRITICAL_SECTION ignore_mutex;
#else
  pthread_mutex_t ignore_mutex;
#endif
};

static void queue_push_task(struct search_shared* shared, const char* path,
                            const struct queue_task_meta* meta);
static void worker_run(struct search_shared* shared);
static bool search_should_abort(const struct search_shared* shared);

#ifdef __linux__
struct linux_dirent64 {
  uint64_t       d_ino;   // 64-bit inode number
  int64_t        d_off;   // 64-bit offset to next structure
  unsigned short d_reclen;// Size of this dirent
  unsigned char  d_type;  // File type (DT_REG, DT_DIR, etc.)
  char           d_name[];// Filename (null-terminated)
};
#endif

static void set_ansi_code(char* dst, size_t dst_size, const char* code)
{
  if(code == NULL || code[0] == '\0' || strcmp(code, "0") == 0 ||
     strcmp(code, "00") == 0) {
    dst[0]= '\0';
    return;
  }
  snprintf(dst, dst_size, "\x1b[%sm", code);
}

static void set_ext_color(struct color_theme* theme, const char* ext,
                          const char* code)
{
  size_t len= strlen(ext);
  if(len == 0 || len >= EXT_NAME_MAX) return;
  for(int i= 0; i < theme->ext_count; ++i) {
    if(strcmp(theme->exts[i].ext, ext) == 0) {
      set_ansi_code(theme->exts[i].color, COLOR_FIELD_SIZE, code);
      return;
    }
  }
  if(theme->ext_count >= MAX_EXT_COLOR_RULES) return;
  struct color_ext_rule* rule= &theme->exts[theme->ext_count++];
  memcpy(rule->ext, ext, len + 1);
  set_ansi_code(rule->color, sizeof(rule->color), code);
}

static void set_name_color(struct color_theme* theme, const char* name,
                           const char* code)
{
  size_t len= strlen(name);
  if(len == 0 || len >= EXT_NAME_MAX) return;
  if(theme->name_count >= MAX_NAME_COLOR_RULES) return;
  struct color_name_rule* rule= &theme->names[theme->name_count++];
  memcpy(rule->name, name, len + 1);
  set_ansi_code(rule->color, sizeof(rule->color), code);
}

static void init_builtin_colors(struct color_theme* theme)
{
  // Built-in palette used when LS_COLORS is absent (common in fish) or does
  // not define a given extension. LS_COLORS entries loaded below override it.
  set_ext_color(theme, "md", "38;5;185");
  set_ext_color(theme, "markdown", "38;5;185");
  set_ext_color(theme, "rst", "38;5;185");
  set_ext_color(theme, "txt", "38;5;249");
  set_ext_color(theme, "c", "38;5;149");
  set_ext_color(theme, "cc", "38;5;149");
  set_ext_color(theme, "cpp", "38;5;149");
  set_ext_color(theme, "cxx", "38;5;149");
  set_ext_color(theme, "h", "38;5;81");
  set_ext_color(theme, "hh", "38;5;81");
  set_ext_color(theme, "hpp", "38;5;81");
  set_ext_color(theme, "hxx", "38;5;81");
  set_ext_color(theme, "py", "38;5;221");
  set_ext_color(theme, "js", "38;5;221");
  set_ext_color(theme, "jsx", "38;5;221");
  set_ext_color(theme, "mjs", "38;5;221");
  set_ext_color(theme, "cjs", "38;5;221");
  set_ext_color(theme, "ts", "38;5;221");
  set_ext_color(theme, "tsx", "38;5;221");
  set_ext_color(theme, "go", "38;5;216");
  set_ext_color(theme, "rs", "38;5;216");
  set_ext_color(theme, "java", "38;5;216");
  set_ext_color(theme, "kt", "38;5;216");
  set_ext_color(theme, "swift", "38;5;216");
  set_ext_color(theme, "rb", "38;5;204");
  set_ext_color(theme, "php", "38;5;204");
  set_ext_color(theme, "pl", "38;5;204");
  set_ext_color(theme, "sh", "38;5;149");
  set_ext_color(theme, "bash", "38;5;149");
  set_ext_color(theme, "zsh", "38;5;149");
  set_ext_color(theme, "fish", "38;5;149");
  set_ext_color(theme, "lua", "38;5;81");
  set_ext_color(theme, "sql", "38;5;213");
  set_ext_color(theme, "json", "38;5;114");
  set_ext_color(theme, "yaml", "38;5;114");
  set_ext_color(theme, "yml", "38;5;114");
  set_ext_color(theme, "toml", "38;5;114");
  set_ext_color(theme, "ini", "38;5;114");
  set_ext_color(theme, "conf", "38;5;114");
  set_ext_color(theme, "cfg", "38;5;114");
  set_ext_color(theme, "xml", "38;5;114");
  set_ext_color(theme, "cmake", "38;5;81");
  set_ext_color(theme, "html", "38;5;213");
  set_ext_color(theme, "htm", "38;5;213");
  set_ext_color(theme, "css", "38;5;213");
  set_ext_color(theme, "scss", "38;5;213");
  set_ext_color(theme, "sass", "38;5;213");
  set_ext_color(theme, "lock", "38;5;245");
  set_ext_color(theme, "log", "38;5;245");
  set_ext_color(theme, "tmp", "38;5;245");
  set_ext_color(theme, "bak", "38;5;245");
  set_ext_color(theme, "patch", "38;5;114");
  set_ext_color(theme, "diff", "38;5;114");
  set_ext_color(theme, "zip", "1;38;5;203");
  set_ext_color(theme, "tar", "1;38;5;203");
  set_ext_color(theme, "gz", "1;38;5;203");
  set_ext_color(theme, "bz2", "1;38;5;203");
  set_ext_color(theme, "xz", "1;38;5;203");
  set_ext_color(theme, "zst", "1;38;5;203");
  set_ext_color(theme, "7z", "1;38;5;203");
  set_ext_color(theme, "rar", "1;38;5;203");
  set_ext_color(theme, "pdf", "1;38;5;203");
  set_ext_color(theme, "png", "38;5;213");
  set_ext_color(theme, "jpg", "38;5;213");
  set_ext_color(theme, "jpeg", "38;5;213");
  set_ext_color(theme, "gif", "38;5;213");
  set_ext_color(theme, "svg", "38;5;213");
  set_ext_color(theme, "webp", "38;5;213");
  set_ext_color(theme, "bmp", "38;5;213");
  set_ext_color(theme, "ico", "38;5;213");
  set_ext_color(theme, "avif", "38;5;213");
  set_ext_color(theme, "mp3", "38;5;204");
  set_ext_color(theme, "flac", "38;5;204");
  set_ext_color(theme, "wav", "38;5;204");
  set_ext_color(theme, "ogg", "38;5;204");
  set_ext_color(theme, "mp4", "38;5;204");
  set_ext_color(theme, "mkv", "38;5;204");
  set_ext_color(theme, "mov", "38;5;204");
  set_ext_color(theme, "avi", "38;5;204");
  set_ext_color(theme, "webm", "38;5;204");

  set_name_color(theme, "Makefile", "38;5;149");
  set_name_color(theme, "makefile", "38;5;149");
  set_name_color(theme, "GNUmakefile", "38;5;149");
  set_name_color(theme, "CMakeLists.txt", "38;5;149");
  set_name_color(theme, "Dockerfile", "38;5;81");
  set_name_color(theme, "Containerfile", "38;5;81");
  set_name_color(theme, "LICENSE", "38;5;249");
  set_name_color(theme, "LICENCE", "38;5;249");
  set_name_color(theme, "COPYING", "38;5;249");
  set_name_color(theme, "NOTICE", "38;5;249");
  set_name_color(theme, "Justfile", "38;5;149");
  set_name_color(theme, "Rakefile", "38;5;149");
  set_name_color(theme, "Gemfile", "38;5;149");
}

static void init_color_theme(struct color_theme* theme)
{
  memset(theme, 0, sizeof(*theme));
  set_ansi_code(theme->dir, sizeof(theme->dir), "38;5;81");
  set_ansi_code(theme->link, sizeof(theme->link), "38;5;51");
  set_ansi_code(theme->exec, sizeof(theme->exec), "1;38;5;203");
  set_ansi_code(theme->fifo, sizeof(theme->fifo), "38;5;185");
  set_ansi_code(theme->sock, sizeof(theme->sock), "38;5;213");
  set_ansi_code(theme->dev, sizeof(theme->dev), "38;5;220");
  set_ansi_code(theme->file, sizeof(theme->file), "");
  snprintf(theme->reset, sizeof(theme->reset), "\x1b[0m");
  init_builtin_colors(theme);

  const char* env= getenv("LS_COLORS");
  if(env == NULL || env[0] == '\0') return;

  const char* pos= env;
  while(*pos) {
    const char* end= strchr(pos, ':');
    size_t      len= end ? (size_t)(end - pos) : strlen(pos);
    const char* eq = memchr(pos, '=', len);
    if(eq != NULL && eq > pos) {
      size_t key_len  = (size_t)(eq - pos);
      size_t code_len = len - key_len - 1;
      if(code_len < COLOR_FIELD_SIZE) {
        char code[COLOR_FIELD_SIZE];
        memcpy(code, eq + 1, code_len);
        code[code_len]= '\0';

        if(key_len == 2) {
          char* dst= NULL;
          if(pos[0] == 'd' && pos[1] == 'i') dst= theme->dir;
          else if(pos[0] == 'l' && pos[1] == 'n') dst= theme->link;
          else if(pos[0] == 'e' && pos[1] == 'x') dst= theme->exec;
          else if(pos[0] == 'p' && pos[1] == 'i') dst= theme->fifo;
          else if(pos[0] == 's' && pos[1] == 'o') dst= theme->sock;
          else if(pos[0] == 'f' && pos[1] == 'i') dst= theme->file;
          else if((pos[0] == 'b' && pos[1] == 'd') ||
                  (pos[0] == 'c' && pos[1] == 'd')) {
            dst= theme->dev;
          } else if(pos[0] == 'r' && pos[1] == 's') {
            if(strcmp(code, "0") == 0 || strcmp(code, "00") == 0) {
              snprintf(theme->reset, sizeof(theme->reset), "\x1b[0m");
            } else {
              set_ansi_code(theme->reset, sizeof(theme->reset), code);
              if(theme->reset[0] == '\0') {
                snprintf(theme->reset, sizeof(theme->reset), "\x1b[0m");
              }
            }
          }
          if(dst != NULL) set_ansi_code(dst, COLOR_FIELD_SIZE, code);
        } else if(key_len > 2 && pos[0] == '*' && pos[1] == '.') {
          size_t ext_len= key_len - 2;
          if(ext_len < EXT_NAME_MAX) {
            char ext[EXT_NAME_MAX];
            memcpy(ext, pos + 2, ext_len);
            ext[ext_len]= '\0';
            set_ext_color(theme, ext, code);
          }
        }
      }
    }
    if(end == NULL) break;
    pos= end + 1;
  }
}

static const char* entry_color(const struct color_theme* theme,
                               const struct entry_info* info,
                               const char* name)
{
  const char* color= NULL;
  switch(info->kind) {
  case ENTRY_DIR: color= theme->dir; break;
  case ENTRY_SYMLINK: color= theme->link; break;
  case ENTRY_SOCKET: color= theme->sock; break;
  case ENTRY_PIPE: color= theme->fifo; break;
  case ENTRY_BLOCK:
  case ENTRY_CHAR: color= theme->dev; break;
  case ENTRY_FILE:
    if(!info->executable && name != NULL) {
      for(int i= 0; i < theme->name_count; ++i) {
        if(strcmp(name, theme->names[i].name) == 0) {
          color= theme->names[i].color;
          break;
        }
      }
      if(color == NULL) {
        const char* dot= strrchr(name, '.');
        if(dot != NULL && dot != name) {
          dot++;
          for(int i= 0; i < theme->ext_count; ++i) {
            if(strcmp(dot, theme->exts[i].ext) == 0) {
              color= theme->exts[i].color;
              break;
            }
          }
        }
      }
    }
    if(color == NULL) {
      if(info->executable) color= theme->exec;
      else color= theme->file;
    }
    break;
  default: break;
  }
  return (color != NULL && color[0] != '\0') ? color : NULL;
}

static void queue_lock(struct work_queue* queue)
{
#ifdef _WIN32
  EnterCriticalSection(&queue->mutex);
#else
  pthread_mutex_lock(&queue->mutex);
#endif
}

static void queue_unlock(struct work_queue* queue)
{
#ifdef _WIN32
  LeaveCriticalSection(&queue->mutex);
#else
  pthread_mutex_unlock(&queue->mutex);
#endif
}

static void queue_signal(struct work_queue* queue)
{
#ifdef _WIN32
  WakeAllConditionVariable(&queue->cond);
#else
  pthread_cond_broadcast(&queue->cond);
#endif
}

#ifdef _WIN32
static DWORD WINAPI worker_thread(LPVOID arg)
{
  worker_run((struct search_shared*)arg);
  return 0;
}
#else
static void* worker_thread(void* arg)
{
  worker_run((struct search_shared*)arg);
  return NULL;
}
#endif

static void queue_spawn_if_needed(struct search_shared* shared)
{
  struct work_queue* queue= &shared->queue;
  while(queue->total_threads < queue->max_threads) {
    int pending= (int)(queue->stack.depth + queue->overflow_count);
    int idle   = queue->total_threads - queue->busy;
    if(pending <= idle) break;
    if(queue->num_workers >= MAX_THREADS_LIMIT - 1) break;

#ifdef _WIN32
    HANDLE handle= CreateThread(NULL, 0, worker_thread, shared, 0, NULL);
    if(handle == NULL) break;
    queue->workers[queue->num_workers++]= handle;
#else
    pthread_t tid;
    if(pthread_create(&tid, NULL, worker_thread, shared) != 0) break;
    queue->workers[queue->num_workers++]= tid;
#endif
    queue->total_threads++;
  }
}

static int overflow_push(struct work_queue* queue, const char* path,
                         const struct queue_task_meta* meta)
{
  size_t len= strlen(path);
  struct dir_overflow_node* node=
      (struct dir_overflow_node*)malloc(sizeof(*node) + len + 1);
  if(node == NULL) return 1;
  node->next= queue->overflow;
  node->meta= *meta;
  node->len = len;
  memcpy(node->path, path, len + 1);
  queue->overflow= node;
  queue->overflow_count++;
  return 0;
}

static int overflow_pop(struct work_queue* queue, char* out, size_t out_size,
                        struct queue_task_meta* meta)
{
  struct dir_overflow_node* node= queue->overflow;
  if(node == NULL) return 1;
  queue->overflow= node->next;
  queue->overflow_count--;
  if(node->len + 1 > out_size) {
    free(node);
    return 1;
  }
  memcpy(out, node->path, node->len + 1);
  *meta= node->meta;
  free(node);
  return 0;
}

static void overflow_free_all(struct work_queue* queue)
{
  struct dir_overflow_node* node= queue->overflow;
  while(node != NULL) {
    struct dir_overflow_node* next= node->next;
    free(node);
    node= next;
  }
  queue->overflow      = NULL;
  queue->overflow_count= 0;
}

static void queue_push_task(struct search_shared* shared, const char* path,
                            const struct queue_task_meta* meta)
{
  if(search_should_abort(shared)) return;
  struct work_queue* queue= &shared->queue;
  queue_lock(queue);
  if(stack_push_meta(&queue->stack, path, meta) == 0 ||
     overflow_push(queue, path, meta) == 0) {
    queue_spawn_if_needed(shared);
    queue_signal(queue);
  }
  queue_unlock(queue);
}

static void queue_mark_failed(struct search_shared* shared)
{
  queue_lock(&shared->queue);
  shared->queue.failed= true;
  queue_unlock(&shared->queue);
}

static int resolve_max_threads(const struct arg_processed* argout)
{
  int threads= argout->threads;
  if(threads <= 0) {
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    threads= si.dwNumberOfProcessors > 0 ? (int)si.dwNumberOfProcessors : 1;
#else
    long online= sysconf(_SC_NPROCESSORS_ONLN);
    threads= online > 0 ? (int)online : 1;
#endif
  }
  if(threads < 1) threads= 1;
  if(threads > MAX_THREADS_LIMIT) threads= MAX_THREADS_LIMIT;
  return threads;
}

static int join_path(const char* dir, size_t dir_len, const char* name,
                     char* out, size_t out_size, size_t* out_len)
{
  size_t name_len= strlen(name);
  size_t need= dir_len + (dir_len > 0 ? 1 : 0) + name_len;

  if(need + 1 > out_size) return 1;

  if(dir_len > 0) {
    memcpy(out, dir, dir_len);
    out[dir_len]= PATH_SEP;
    memcpy(out + dir_len + 1, name, name_len);
  } else {
    memcpy(out, name, name_len);
  }
  out[need]= '\0';
  *out_len= need;
  return 0;
}

static bool color_enabled(const struct arg_processed* argout)
{
  if(argout->color_mode == COLOR_NEVER) return false;
  if(argout->color_mode == COLOR_ALWAYS) return true;
  if(getenv("NO_COLOR") != NULL) return false;
  return isatty(STDOUT_FILENO) != 0;
}

static const char* const IGNORED_DIRS[]= {
    "node_modules", "vendor",   "tmp",  "coverage", "target",
    "build",        "dist",     "venv", "__pycache__", ".git",
};

static bool is_ignored(const struct arg_processed* argout, const char* name,
                       const char* relative, bool is_dir, const int* groups,
                       int group_count);

static bool ascii_ieq(const char* a, const char* b)
{
  while(*a && *b) {
    if(tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static bool extension_matches(const struct arg_processed* argout,
                              const char* name)
{
  if(argout->extension_count == 0) return true;
  const char* dot= strrchr(name, '.');
  if(dot == NULL || dot == name || dot[1] == '\0') return false;
  const char* ext= dot + 1;
  for(int i= 0; i < argout->extension_count; ++i) {
    if(ascii_ieq(ext, argout->extensions[i])) return true;
  }
  return false;
}

static void ignore_lock(struct search_shared* shared)
{
#ifdef _WIN32
  EnterCriticalSection(&shared->ignore_mutex);
#else
  pthread_mutex_lock(&shared->ignore_mutex);
#endif
}

static void ignore_unlock(struct search_shared* shared)
{
#ifdef _WIN32
  LeaveCriticalSection(&shared->ignore_mutex);
#else
  pthread_mutex_unlock(&shared->ignore_mutex);
#endif
}

static void init_ignore_store(void)
{
  memset(&g_ignores, 0, sizeof(g_ignores));
  for(size_t i= 0; i < IGNORE_GROUP_TABLE; ++i) {
    atomic_init(&g_ignores.table[i], -1);
  }
  atomic_init(&g_ignores.count, 0);
  atomic_init(&g_ignores.group_count, 0);
}

static uint32_t ignore_hash(const char* data, size_t len)
{
  uint32_t h= 2166136261u;
  for(size_t i= 0; i < len; ++i) {
    h^= (unsigned char)data[i];
    h*= 16777619u;
  }
  return h;
}

static int find_ignore_group(const char* base, size_t base_len)
{
  size_t slot= (size_t)(ignore_hash(base, base_len) & (IGNORE_GROUP_TABLE - 1));
  for(size_t probe= 0; probe < IGNORE_GROUP_TABLE; ++probe) {
    int idx= atomic_load_explicit(&g_ignores.table[slot], memory_order_acquire);
    if(idx < 0) return -1;
    const struct ignore_group* group= &g_ignores.groups[idx];
    if(group->base_len == base_len &&
       memcmp(group->base, base, base_len) == 0) {
      return idx;
    }
    slot= (slot + 1) & (IGNORE_GROUP_TABLE - 1);
  }
  return -1;
}

static int create_ignore_group(const char* base, size_t base_len)
{
  size_t group_count=
      atomic_load_explicit(&g_ignores.group_count, memory_order_relaxed);
  if(group_count >= MAX_IGNORE_GROUPS) return -1;

  int                 idx  = (int)group_count;
  struct ignore_group* group= &g_ignores.groups[idx];
  memcpy(group->base, base, base_len);
  group->base[base_len]= '\0';
  group->base_len      = base_len;
  atomic_init(&group->head, -1);
  group->tail= -1;

  size_t slot= (size_t)(ignore_hash(base, base_len) & (IGNORE_GROUP_TABLE - 1));
  while(atomic_load_explicit(&g_ignores.table[slot], memory_order_relaxed) >=
        0) {
    slot= (slot + 1) & (IGNORE_GROUP_TABLE - 1);
  }
  atomic_store_explicit(&g_ignores.table[slot], idx, memory_order_release);
  atomic_store_explicit(&g_ignores.group_count, group_count + 1,
                        memory_order_release);
  return idx;
}

static void add_ignore_rule(struct search_shared* shared, const char* base,
                            const char* pattern, bool negated, bool dir_only,
                            bool has_slash)
{
  ignore_lock(shared);
  size_t pattern_len= strlen(pattern);
  size_t base_len   = strlen(base);
  if(pattern_len >= IGNORE_PATTERN_MAX || base_len >= IGNORE_BASE_MAX) {
    ignore_unlock(shared);
    return;
  }

  int group_idx= find_ignore_group(base, base_len);
  if(group_idx < 0) group_idx= create_ignore_group(base, base_len);
  if(group_idx < 0) {
    ignore_unlock(shared);
    return;
  }

  size_t idx= atomic_load_explicit(&g_ignores.count, memory_order_relaxed);
  if(idx < MAX_IGNORE_RULES) {
    struct ignore_rule* rule= &g_ignores.rules[idx];
    memcpy(rule->pattern, pattern, pattern_len + 1);
    rule->negated  = negated;
    rule->dir_only = dir_only;
    rule->has_slash= has_slash;

    const char* any_wild= strpbrk(pattern, "*?[]\\");
    if(any_wild == NULL) {
      rule->match_kind= IGNORE_MATCH_LITERAL;
      rule->match_len = (uint16_t)pattern_len;
    } else if(pattern[0] == '*' &&
              strpbrk(pattern + 1, "*?[]\\") == NULL) {
      rule->match_kind= IGNORE_MATCH_SUFFIX;
      rule->match_len = (uint16_t)(pattern_len - 1);
    } else if(pattern_len > 1 && pattern[pattern_len - 1] == '*' &&
              strpbrk(pattern, "*?[]\\") == pattern + pattern_len - 1) {
      // Only the final '*' is special.
      rule->match_kind= IGNORE_MATCH_PREFIX;
      rule->match_len = (uint16_t)(pattern_len - 1);
    } else if(pattern_len >= 2 && pattern[0] == '*' &&
              pattern[pattern_len - 1] == '*' &&
              strpbrk(pattern + 1, "*?[]\\") == pattern + pattern_len - 1) {
      // Check the inner part has no special characters.
      bool inner_clean= true;
      for(size_t i= 1; i + 1 < pattern_len; ++i) {
        if(strchr("*?[]\\", pattern[i]) != NULL) {
          inner_clean= false;
          break;
        }
      }
      if(inner_clean) {
        rule->match_kind= IGNORE_MATCH_CONTAINS;
        rule->match_len = (uint16_t)(pattern_len - 2);
      } else {
        rule->match_kind= IGNORE_MATCH_GLOB;
        rule->match_len = 0;
      }
    } else {
      rule->match_kind= IGNORE_MATCH_GLOB;
      rule->match_len = 0;
    }
    if(rule->match_kind == IGNORE_MATCH_SUFFIX ||
       rule->match_kind == IGNORE_MATCH_CONTAINS) {
      size_t keep= rule->match_len;
      memmove(rule->pattern, rule->pattern + 1, keep);
      rule->pattern[keep]= '\0';
    } else if(rule->match_kind == IGNORE_MATCH_PREFIX) {
      rule->pattern[rule->match_len]= '\0';
    }
    atomic_init(&rule->next, -1);

    struct ignore_group* group= &g_ignores.groups[group_idx];
    if(group->tail < 0) {
      atomic_store_explicit(&group->head, (int)idx, memory_order_release);
    } else {
      atomic_store_explicit(&g_ignores.rules[group->tail].next, (int)idx,
                            memory_order_release);
    }
    group->tail= (int)idx;
    atomic_store_explicit(&g_ignores.count, idx + 1, memory_order_release);
  }
  ignore_unlock(shared);
}

static void load_ignore_stream(struct search_shared* shared, FILE* f,
                               const char* base)
{
  char line[1024];
  while(fgets(line, sizeof(line), f) != NULL) {
    size_t len= strlen(line);
    while(len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
      line[--len]= '\0';
    }
    // Trim unescaped trailing spaces.
    while(len > 0 && line[len - 1] == ' ' &&
          (len < 2 || line[len - 2] != '\\')) {
      line[--len]= '\0';
    }
    if(len == 0 || line[0] == '#') continue;

    bool  negated= false;
    char* p      = line;
    if(*p == '!') {
      negated= true;
      p++;
    } else if(*p == '\\' && (p[1] == '#' || p[1] == '!')) {
      p++;
    }
    if(*p == '\0') continue;

    len= strlen(p);
    bool dir_only= false;
    if(len > 0 && p[len - 1] == '/') {
      dir_only= true;
      p[--len]  = '\0';
    }
    if(len == 0) continue;

    bool has_slash= false;
    if(*p == '/') {
      has_slash= true;
      p++;
    }
    if(strchr(p, '/') != NULL) has_slash= true;
    if(*p == '\0') continue;

    add_ignore_rule(shared, base, p, negated, dir_only, has_slash);
  }
}

static void load_ignore_file(struct search_shared* shared, const char* path,
                             const char* base)
{
  FILE* f= fopen(path, "r");
  if(f == NULL) return;
  load_ignore_stream(shared, f, base);
  fclose(f);
}

static void load_dir_ignores(struct search_shared* shared, const char* dir_path,
                             bool in_git_repo)
{
  const struct arg_processed* argout= shared->argout;
  if(argout->no_ignore || !in_git_repo) return;

  size_t      dir_len= strlen(dir_path);
  static const char* const names[]= {".gitignore", ".ignore", ".fdignore"};
  for(size_t i= 0; i < sizeof(names) / sizeof(names[0]); ++i) {
    char   file[PATH_MAX];
    size_t file_len;
    if(join_path(dir_path, dir_len, names[i], file, sizeof(file), &file_len) ==
       0) {
      load_ignore_file(shared, file, dir_path);
    }
  }
}

#ifndef _WIN32
static bool dir_has_git_fd(int dir_fd)
{
  struct stat st;
  return fstatat(dir_fd, ".git", &st, AT_SYMLINK_NOFOLLOW) == 0 &&
         S_ISDIR(st.st_mode);
}

static void load_dir_ignores_fd(struct search_shared* shared, int dir_fd,
                                const char* dir_path, bool in_git_repo)
{
  const struct arg_processed* argout= shared->argout;
  if(argout->no_ignore || !in_git_repo) return;

  static const char* const names[]= {".gitignore", ".ignore", ".fdignore"};
  for(size_t i= 0; i < sizeof(names) / sizeof(names[0]); ++i) {
#ifdef O_CLOEXEC
    int fd= openat(dir_fd, names[i], O_RDONLY | O_CLOEXEC);
#else
    int fd= openat(dir_fd, names[i], O_RDONLY);
#endif
    if(fd < 0) continue;
    FILE* f= fdopen(fd, "r");
    if(f == NULL) {
      close(fd);
      continue;
    }
    load_ignore_stream(shared, f, dir_path);
    fclose(f);
  }
}
#endif

static bool apply_ignore_group(int group_idx, const char* relative,
                               const char* name, bool is_dir, bool ignored)
{
  const struct ignore_group* group= &g_ignores.groups[group_idx];
  const char* rel= relative;
  if(group->base_len > 0) {
    rel= relative + group->base_len;
    if(*rel != PATH_SEP && *rel != '/') return ignored;
    rel++;
  }

  int idx= atomic_load_explicit(&group->head, memory_order_acquire);
  while(idx >= 0) {
    const struct ignore_rule* rule= &g_ignores.rules[idx];
    if(!(rule->dir_only && !is_dir)) {
      const char* target= rule->has_slash ? rel : name;
      bool        matched= false;
      switch(rule->match_kind) {
      case IGNORE_MATCH_LITERAL: matched= strcmp(rule->pattern, target) == 0; break;
      case IGNORE_MATCH_SUFFIX: {
        size_t tlen= strlen(target);
        size_t plen= rule->match_len;
        matched= tlen >= plen &&
                 memcmp(target + tlen - plen, rule->pattern, plen) == 0;
        break;
      }
      case IGNORE_MATCH_PREFIX: {
        size_t plen= rule->match_len;
        matched= strncmp(target, rule->pattern, plen) == 0;
        break;
      }
      case IGNORE_MATCH_CONTAINS: {
        size_t plen= rule->match_len;
        if(plen == 0) {
          matched= true;
        } else {
          size_t tlen= strlen(target);
          for(size_t pos= 0; pos + plen <= tlen; ++pos) {
            if(memcmp(target + pos, rule->pattern, plen) == 0) {
              matched= true;
              break;
            }
          }
        }
        break;
      }
      default:
        matched= fs_glob_match(rule->pattern, target, false);
        break;
      }
      if(matched) ignored= !rule->negated;
    }
    idx= atomic_load_explicit(&rule->next, memory_order_acquire);
  }
  return ignored;
}

static void collect_ignore_groups(const char* dir_path, int* groups,
                                  int max_groups, int* out_count)
{
  int count= 0;
  if(atomic_load_explicit(&g_ignores.group_count, memory_order_acquire) == 0) {
    *out_count= 0;
    return;
  }

  int group_idx= find_ignore_group("", 0);
  if(group_idx >= 0 && count < max_groups) groups[count++]= group_idx;

  size_t dir_len= strlen(dir_path);
  for(size_t i= 0; i < dir_len; ++i) {
    if(dir_path[i] == PATH_SEP || dir_path[i] == '/') {
      if(i > 0) {
        group_idx= find_ignore_group(dir_path, i);
        if(group_idx >= 0 && count < max_groups) {
          groups[count++]= group_idx;
        }
      }
    }
  }
  if(dir_len > 0) {
    group_idx= find_ignore_group(dir_path, dir_len);
    if(group_idx >= 0 && count < max_groups) groups[count++]= group_idx;
  }
  *out_count= count;
}

static bool ascii_icontains(const char* text, const char* needle)
{
  size_t nlen= strlen(needle);
  if(nlen == 0) return true;
  for(const char* p= text; *p != '\0'; ++p) {
    size_t i= 0;
    while(i < nlen && p[i] != '\0' &&
          tolower((unsigned char)p[i]) ==
              tolower((unsigned char)needle[i])) {
      i++;
    }
    if(i == nlen) return true;
  }
  return false;
}

static bool cli_excluded(const struct arg_processed* argout, const char* name,
                         const char* relative)
{
  for(int i= 0; i < argout->exclude_pattern_count; ++i) {
    const char* pattern= argout->exclude_patterns[i];
    if(fs_glob_match(pattern, name, false) ||
       (strchr(pattern, '/') != NULL &&
        fs_glob_match(pattern, relative, false))) {
      return true;
    }
  }
  for(int i= 0; i < argout->ignore_contain_count; ++i) {
    const char* needle= argout->ignore_contains[i];
    if(ascii_icontains(name, needle) ||
       ascii_icontains(relative, needle)) {
      return true;
    }
  }
  return false;
}

static bool is_ignored(const struct arg_processed* argout, const char* name,
                       const char* relative, bool is_dir, const int* groups,
                       int group_count)
{
  if((argout->exclude_pattern_count > 0 ||
      argout->ignore_contain_count > 0) &&
     cli_excluded(argout, name, relative)) {
    return true;
  }
  if(!argout->hidden && name[0] == '.') return true;
  if(argout->no_ignore) return false;

  if(is_dir) {
    for(size_t i= 0; i < sizeof(IGNORED_DIRS) / sizeof(IGNORED_DIRS[0]); ++i) {
      if(strcmp(name, IGNORED_DIRS[i]) == 0) return true;
    }
  }

  bool ignored= false;
  for(int i= 0; i < group_count; ++i) {
    ignored= apply_ignore_group(groups[i], relative, name, is_dir, ignored);
  }
  return ignored;
}

static bool visited_seen_or_add(struct search_shared* shared, uint64_t dev,
                                uint64_t ino)
{
  struct visited_set* set= &shared->visited;
  size_t idx= (size_t)((dev * 1099511628211ULL) ^ ino) &
              (VISITED_TABLE_SIZE - 1);

  for(size_t i= 0; i < VISITED_TABLE_SIZE; ++i) {
    size_t               slot= (idx + i) & (VISITED_TABLE_SIZE - 1);
    struct visited_entry* e= &set->entries[slot];
    if(!e->used) {
      e->used= true;
      e->dev = dev;
      e->ino = ino;
      return false;
    }
    if(e->dev == dev && e->ino == ino) return true;
  }
  return true;// table full: skip to avoid unbounded loops
}

static void info_from_stat(struct entry_info* info, const struct stat* st)
{
  info->executable= false;
  info->empty     = false;

  if(S_ISDIR(st->st_mode)) {
    info->kind= ENTRY_DIR;
  } else if(S_ISLNK(st->st_mode)) {
    info->kind= ENTRY_SYMLINK;
  } else if(S_ISSOCK(st->st_mode)) {
    info->kind= ENTRY_SOCKET;
  } else if(S_ISFIFO(st->st_mode)) {
    info->kind= ENTRY_PIPE;
  } else if(S_ISBLK(st->st_mode)) {
    info->kind= ENTRY_BLOCK;
  } else if(S_ISCHR(st->st_mode)) {
    info->kind= ENTRY_CHAR;
  } else if(S_ISREG(st->st_mode)) {
    info->kind       = ENTRY_FILE;
    info->executable = (st->st_mode & 0111) != 0;
    info->empty      = st->st_size == 0;
  } else {
    info->kind= ENTRY_OTHER;
  }

  info->has_meta= true;
  info->has_stat= true;
  info->size    = (unsigned long long)st->st_size;
  info->mtime   = (long long)st->st_mtime;
  info->mode    = (unsigned int)st->st_mode;
  info->uid     = (unsigned long long)st->st_uid;
  info->gid     = (unsigned long long)st->st_gid;
  info->nlink   = (unsigned long long)st->st_nlink;
  info->blocks  = (unsigned long long)st->st_blocks;
}

static bool type_matches(const struct arg_processed* argout,
                         const struct entry_info* info)
{
  unsigned mask= argout->type_mask;
  if(mask == 0) return true;

  if((mask & FILTER_FILE) && info->kind == ENTRY_FILE) return true;
  if((mask & FILTER_DIR) &&
     (info->kind == ENTRY_DIR || info->link_to_dir)) {
    return true;
  }
  if((mask & FILTER_SYMLINK) && info->kind == ENTRY_SYMLINK) return true;
  if((mask & FILTER_EXECUTABLE) && info->executable) return true;
  if((mask & FILTER_EMPTY) && info->empty) return true;
  if((mask & FILTER_SOCKET) && info->kind == ENTRY_SOCKET) return true;
  if((mask & FILTER_PIPE) && info->kind == ENTRY_PIPE) return true;
  if((mask & FILTER_BLOCK) && info->kind == ENTRY_BLOCK) return true;
  if((mask & FILTER_CHAR) && info->kind == ENTRY_CHAR) return true;
  return false;
}

static bool filters_match(const struct arg_processed* argout,
                          const struct entry_info* info, long long now)
{
  if(!type_matches(argout, info)) return false;

  if(argout->has_size_filter) {
    if(!info->has_meta) return false;
    if(info->size < argout->size_min || info->size > argout->size_max) {
      return false;
    }
  }

  if(argout->has_changed_within || argout->has_changed_before) {
    if(!info->has_meta) return false;
    long long age= now >= info->mtime ? now - info->mtime : 0;
    if(argout->has_changed_within && age > argout->changed_within) return false;
    if(argout->has_changed_before && age < argout->changed_before) return false;
  }

  return true;
}

static int make_output_path(const struct search_shared* shared,
                            const char* relative, size_t relative_len,
                            char* out, size_t out_size, size_t* out_len)
{
  if(!shared->argout->absolute_path ||
     (relative_len > 0 && relative[0] == PATH_SEP)) {
    if(relative_len + 1 > out_size) return 1;
    memcpy(out, relative, relative_len);
    out[relative_len]= '\0';
    *out_len         = relative_len;
    return 0;
  }

  size_t cwd_len= strlen(shared->cwd);
  if(cwd_len == 1 && shared->cwd[0] == PATH_SEP) {
    if(relative_len + 2 > out_size) return 1;
    out[0]= PATH_SEP;
    memcpy(out + 1, relative, relative_len);
    out[relative_len + 1]= '\0';
    *out_len             = relative_len + 1;
    return 0;
  }
  return join_path(shared->cwd, cwd_len, relative, out, out_size, out_len);
}

static int spawn_cmd(char* const* cmd)
{
#ifdef _WIN32
  intptr_t rc= _spawnvp(_P_WAIT, cmd[0], (const char* const*)cmd);
  if(rc < 0) {
    perror("exec");
    return 1;
  }
#else
  pid_t pid= fork();
  if(pid < 0) {
    perror("fork");
    return 1;
  }
  if(pid == 0) {
    execvp(cmd[0], cmd);
    perror("execvp");
    _exit(127);
  }
  int status;
  while(waitpid(pid, &status, 0) < 0) {
    if(errno == EINTR) continue;
    perror("waitpid");
    return 1;
  }
#endif
  return 0;
}

static int run_command(const struct arg_processed* argout, const char* path)
{
  char* cmd[MAX_EXEC_ARGS + 1];
  int   count      = 0;
  bool  replaced   = false;

  for(int i= 0; i < argout->exec_argc; ++i) {
    if(count >= MAX_EXEC_ARGS) {
      fprintf(stderr, "too many command arguments\n");
      return 1;
    }
    if(strcmp(argout->exec_argv[i], "{}") == 0) {
      cmd[count++]= (char*)path;
      replaced   = true;
    } else {
      cmd[count++]= argout->exec_argv[i];
    }
  }
  if(!replaced) {
    if(count >= MAX_EXEC_ARGS) {
      fprintf(stderr, "too many command arguments\n");
      return 1;
    }
    cmd[count++]= (char*)path;
  }
  cmd[count]= NULL;
  return spawn_cmd(cmd);
}

static int run_command_batch(const struct arg_processed* argout, char** paths,
                             size_t path_count)
{
  if(path_count == 0) return 0;

  size_t placeholder_count= 0;
  for(int i= 0; i < argout->exec_argc; ++i) {
    if(strcmp(argout->exec_argv[i], "{}") == 0) placeholder_count++;
  }

  size_t extra= placeholder_count > 0 ? placeholder_count * path_count
                                      : path_count;
  if(extra > ((size_t)-1 - (size_t)argout->exec_argc - 1) / sizeof(char*)) {
    fprintf(stderr, "too many command arguments\n");
    return 1;
  }
  size_t total= (size_t)argout->exec_argc + extra + 1;
  char** cmd  = malloc(total * sizeof(char*));
  if(cmd == NULL) {
    perror("malloc");
    return 1;
  }

  size_t count    = 0;
  bool   replaced = false;
  for(int i= 0; i < argout->exec_argc; ++i) {
    if(strcmp(argout->exec_argv[i], "{}") == 0) {
      for(size_t j= 0; j < path_count; ++j) cmd[count++]= paths[j];
      replaced= true;
    } else {
      cmd[count++]= argout->exec_argv[i];
    }
  }
  if(!replaced) {
    for(size_t j= 0; j < path_count; ++j) cmd[count++]= paths[j];
  }
  cmd[count]= NULL;

  int rc= spawn_cmd(cmd);
  free(cmd);
  return rc;
}

static bool reserve_result(struct search_shared* shared)
{
  int max_results= shared->argout->max_results;
  if(max_results <= 0) return true;
  if(atomic_load_explicit(&shared->abort_search, memory_order_acquire)) {
    return false;
  }

  size_t prev= atomic_fetch_add_explicit(&shared->result_count, 1,
                                         memory_order_acq_rel);
  if(prev >= (size_t)max_results) return false;

  if(prev + 1 >= (size_t)max_results) {
    atomic_store_explicit(&shared->abort_search, true, memory_order_release);
    struct work_queue* queue= &shared->queue;
    queue_lock(queue);
    queue->stop= true;
    queue_signal(queue);
    queue_unlock(queue);
  }
  return true;
}

static bool collect_batch_path(struct search_shared* shared, const char* path)
{
  size_t len = strlen(path) + 1;
  char*  copy= malloc(len);
  if(copy == NULL) return false;
  memcpy(copy, path, len);

  struct work_queue* queue= &shared->queue;
  queue_lock(queue);
  if(shared->batch_count == shared->batch_cap) {
    size_t new_cap= shared->batch_cap == 0 ? 64 : shared->batch_cap * 2;
    char** grown = realloc(shared->batch_paths, new_cap * sizeof(char*));
    if(grown == NULL) {
      queue_unlock(queue);
      free(copy);
      return false;
    }
    shared->batch_paths= grown;
    shared->batch_cap  = new_cap;
  }
  shared->batch_paths[shared->batch_count++]= copy;
  queue_unlock(queue);
  return true;
}

static bool search_should_abort(const struct search_shared* shared)
{
  return atomic_load_explicit(&shared->abort_search, memory_order_acquire);
}

static bool collect_result_line(struct search_shared* shared, const char* line,
                                size_t len)
{
  char* copy= (char*)malloc(len + 1);
  if(copy == NULL) return false;
  memcpy(copy, line, len);
  copy[len]= '\0';

  struct work_queue* queue= &shared->queue;
  queue_lock(queue);
  if(shared->sorted_count == shared->sorted_cap) {
    size_t new_cap= shared->sorted_cap == 0 ? 64 : shared->sorted_cap * 2;
    char** grown=
        (char**)realloc(shared->sorted_lines, new_cap * sizeof(char*));
    if(grown == NULL) {
      queue_unlock(queue);
      free(copy);
      return false;
    }
    shared->sorted_lines= grown;
    shared->sorted_cap  = new_cap;
  }
  shared->sorted_lines[shared->sorted_count++]= copy;
  queue_unlock(queue);
  return true;
}

static void free_sorted_lines(struct search_shared* shared)
{
  for(size_t i= 0; i < shared->sorted_count; ++i) {
    free(shared->sorted_lines[i]);
  }
  free(shared->sorted_lines);
  shared->sorted_lines= NULL;
  shared->sorted_count= 0;
  shared->sorted_cap  = 0;
}

static int cmp_line_ptr(const void* a, const void* b)
{
  const char* const* pa= (const char* const*)a;
  const char* const* pb= (const char* const*)b;
  return strcmp(*pa, *pb);
}

static int flush_sorted_lines(struct search_shared* shared,
                              const struct arg_processed* argout)
{
  if(shared->sorted_count > 1) {
    qsort(shared->sorted_lines, shared->sorted_count, sizeof(char*),
          cmp_line_ptr);
  }
  struct out_buf out= {0};
  out.terminator= argout->print0 ? '\0' : '\n';
  for(size_t i= 0; i < shared->sorted_count; ++i) {
    const char* line= shared->sorted_lines[i];
    if(out_line(&out, line, strlen(line), NULL, NULL) != 0) {
      free_sorted_lines(shared);
      return 1;
    }
  }
  int rc= out_flush(&out);
  free_sorted_lines(shared);
  return rc;
}

static int append_bytes(char* out, size_t out_size, size_t* used,
                        const char* data, size_t len)
{
  if(*used + len >= out_size) return 1;
  memcpy(out + *used, data, len);
  *used+= len;
  out[*used]= '\0';
  return 0;
}

static int append_str(char* out, size_t out_size, size_t* used,
                      const char* text)
{
  return append_bytes(out, out_size, used, text, strlen(text));
}

static int quote_path(const char* path, char* out, size_t out_size)
{
  size_t used= 0;
  bool   safe= path[0] != '\0';
  for(const unsigned char* p= (const unsigned char*)path; *p; ++p) {
    if(!(isalnum(*p) || *p == '_' || *p == '-' || *p == '.' || *p == '/' ||
         *p == '+' || *p == ',' || *p == '@' || *p == '%' || *p == ':')) {
      safe= false;
      break;
    }
  }
  if(safe) {
    if(append_str(out, out_size, &used, path) != 0) return 1;
    return 0;
  }
  if(append_bytes(out, out_size, &used, "'", 1) != 0) return 1;
  for(const char* p= path; *p; ++p) {
    if(*p == '\'') {
      if(append_str(out, out_size, &used, "'\\''") != 0) return 1;
    } else if(append_bytes(out, out_size, &used, p, 1) != 0) {
      return 1;
    }
  }
  if(append_bytes(out, out_size, &used, "'", 1) != 0) return 1;
  return 0;
}

static void format_mode_string(unsigned int mode, enum EntryKind kind,
                               char out[11])
{
  if(mode == 0) {
    out[0]= kind == ENTRY_DIR ? 'd'
          : kind == ENTRY_SYMLINK ? 'l'
          : kind == ENTRY_SOCKET ? 's'
          : kind == ENTRY_PIPE ? 'p'
          : kind == ENTRY_BLOCK ? 'b'
          : kind == ENTRY_CHAR ? 'c'
          : '-';
  } else if(S_ISDIR(mode)) {
    out[0]= 'd';
  } else if(S_ISLNK(mode)) {
    out[0]= 'l';
  } else if(S_ISSOCK(mode)) {
    out[0]= 's';
  } else if(S_ISFIFO(mode)) {
    out[0]= 'p';
  } else if(S_ISBLK(mode)) {
    out[0]= 'b';
  } else if(S_ISCHR(mode)) {
    out[0]= 'c';
  } else {
    out[0]= '-';
  }
  out[1]= (mode & S_IRUSR) ? 'r' : '-';
  out[2]= (mode & S_IWUSR) ? 'w' : '-';
  out[3]= (mode & S_IXUSR) ? 'x' : '-';
  out[4]= (mode & S_IRGRP) ? 'r' : '-';
  out[5]= (mode & S_IWGRP) ? 'w' : '-';
  out[6]= (mode & S_IXGRP) ? 'x' : '-';
  out[7]= (mode & S_IROTH) ? 'r' : '-';
  out[8]= (mode & S_IWOTH) ? 'w' : '-';
  out[9]= (mode & S_IXOTH) ? 'x' : '-';
  if(mode & S_ISUID) out[3]= (mode & S_IXUSR) ? 's' : 'S';
  if(mode & S_ISGID) out[6]= (mode & S_IXGRP) ? 's' : 'S';
  if(mode & S_ISVTX) out[9]= (mode & S_IXOTH) ? 't' : 'T';
  out[10]= '\0';
}

static void uid_to_name(unsigned long long uid, char* out, size_t out_size)
{
#ifndef _WIN32
  struct passwd pwd;
  struct passwd* result= NULL;
  char           buf[1024];
  if(getpwuid_r((uid_t)uid, &pwd, buf, sizeof(buf), &result) == 0 &&
     result != NULL) {
    snprintf(out, out_size, "%s", result->pw_name);
    return;
  }
#endif
  snprintf(out, out_size, "%llu", uid);
}

static void gid_to_name(unsigned long long gid, char* out, size_t out_size)
{
#ifndef _WIN32
  struct group grp;
  struct group* result= NULL;
  char          buf[1024];
  if(getgrgid_r((gid_t)gid, &grp, buf, sizeof(buf), &result) == 0 &&
     result != NULL) {
    snprintf(out, out_size, "%s", result->gr_name);
    return;
  }
#endif
  snprintf(out, out_size, "%llu", gid);
}

static void format_mtime(long long mtime, char* out, size_t out_size)
{
  time_t t= (time_t)mtime;
#ifdef _WIN32
  struct tm tm_buf;
  localtime_s(&tm_buf, &t);
  struct tm* tm= &tm_buf;
#else
  struct tm tm_buf;
  struct tm* tm= localtime_r(&t, &tm_buf);
#endif
  if(tm == NULL || strftime(out, out_size, "%Y-%m-%d %H:%M", tm) == 0) {
    snprintf(out, out_size, "%lld", mtime);
  }
}

static int format_long_entry(const struct arg_processed* argout,
                             const struct entry_info* info, const char* path,
                             char* out, size_t out_size)
{
  char modes[11];
  format_mode_string(info->has_stat ? info->mode : 0, info->kind, modes);
  char time_buf[32];
  format_mtime(info->mtime, time_buf, sizeof(time_buf));
  unsigned long long nlink= info->has_stat ? info->nlink : 1;
  unsigned long long size = info->has_stat ? info->size : 0;
  int written;
  if(argout->show_owner) {
    char owner[64];
    char group[64];
    uid_to_name(info->uid, owner, sizeof(owner));
    gid_to_name(info->gid, group, sizeof(group));
    written= snprintf(out, out_size, "%s %3llu %s %s %10llu %s %s", modes,
                      nlink, owner, group, size, time_buf, path);
  } else {
    written= snprintf(out, out_size, "%s %3llu %10llu %s %s", modes, nlink,
                      size, time_buf, path);
  }
  return written < 0 || (size_t)written >= out_size;
}

static size_t path_parent_len(const char* path)
{
  const char* slash= strrchr(path, '/');
  if(slash == NULL) return 0;
  if(slash == path) return 1;
  return (size_t)(slash - path);
}

static size_t path_stem_len(const char* name)
{
  const char* dot= strrchr(name, '.');
  if(dot == NULL || dot == name) return strlen(name);
  return (size_t)(dot - name);
}

static int format_entry_template(const char* fmt, const char* full,
                                 const char* name, char* out, size_t out_size)
{
  size_t used= 0;
  for(const char* p= fmt; *p != '\0';) {
    if(*p == '{') {
      const char* close= strchr(p + 1, '}');
      if(close != NULL) {
        size_t      tlen= (size_t)(close - (p + 1));
        const char* tok = p + 1;
        if(tlen == 0 || (tlen == 4 && memcmp(tok, "path", 4) == 0)) {
          if(append_str(out, out_size, &used, full) != 0) return 1;
        } else if((tlen == 1 && tok[0] == '/') ||
                  (tlen == 4 && memcmp(tok, "name", 4) == 0)) {
          if(append_str(out, out_size, &used, name) != 0) return 1;
        } else if((tlen == 2 && memcmp(tok, "//", 2) == 0) ||
                  (tlen == 3 && memcmp(tok, "dir", 3) == 0)) {
          size_t plen= path_parent_len(full);
          if(plen == 0) {
            if(append_bytes(out, out_size, &used, ".", 1) != 0) return 1;
          } else if(append_bytes(out, out_size, &used, full, plen) != 0) {
            return 1;
          }
        } else if((tlen == 2 && memcmp(tok, "/.", 2) == 0) ||
                  (tlen == 4 && memcmp(tok, "stem", 4) == 0)) {
          size_t slen= path_stem_len(name);
          if(append_bytes(out, out_size, &used, name, slen) != 0) return 1;
        } else if(tlen == 1 && tok[0] == '.') {
          size_t flen= strlen(full);
          size_t parent= path_parent_len(full);
          size_t base_off= parent == 0 ? 0 : parent + (parent == 1 ? 0 : 1);
          size_t baselen= flen - base_off;
          size_t slen   = path_stem_len(full + base_off);
          if(slen > baselen) slen= baselen;
          if(append_bytes(out, out_size, &used, full, base_off + slen) != 0) {
            return 1;
          }
        } else {
          if(append_bytes(out, out_size, &used, p,
                          (size_t)(close + 1 - p)) != 0) {
            return 1;
          }
        }
        p= close + 1;
        continue;
      }
    } else if(*p == '}' && p[1] == '}') {
      if(append_bytes(out, out_size, &used, "}", 1) != 0) return 1;
      p+= 2;
      continue;
    }
    if(append_bytes(out, out_size, &used, p, 1) != 0) return 1;
    p++;
  }
  return 0;
}

static int write_hyperlink_line(struct search_shared* shared,
                                struct out_buf* out, const char* full,
                                const char* color)
{
  char abs[PATH_MAX];
  size_t used= 0;
  if(full[0] == PATH_SEP) {
    if(append_str(abs, sizeof(abs), &used, full) != 0) return 1;
  } else {
    if(append_str(abs, sizeof(abs), &used, shared->cwd) != 0) return 1;
    if(used > 0 && abs[used - 1] != PATH_SEP) {
      if(append_bytes(abs, sizeof(abs), &used, &(char){PATH_SEP}, 1) != 0) {
        return 1;
      }
    }
    if(append_str(abs, sizeof(abs), &used, full) != 0) return 1;
  }

  char line[PATH_MAX + 128];
  size_t pos= 0;
  if(append_str(line, sizeof(line), &pos, "\x1b]8;;file://") != 0) return 1;
  if(append_str(line, sizeof(line), &pos, abs) != 0) return 1;
  if(append_str(line, sizeof(line), &pos, "\x1b\\") != 0) return 1;
  if(append_str(line, sizeof(line), &pos, full) != 0) return 1;
  if(append_str(line, sizeof(line), &pos, "\x1b]8;;\x1b\\") != 0) {
    return 1;
  }
  return out_line(out, line, pos, color, shared->theme.reset);
}

static int process_entry(const struct arg_processed* argout, const char* name,
                         const struct entry_info* info,
                         const char* dir_path, size_t dir_len, int dir_depth,
                         const int* ignore_groups, int ignore_group_count,
                         struct search_shared* shared, struct out_buf* out,
                         const struct queue_task_meta* meta)
{
  if(strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return 0;
  if(search_should_abort(shared)) return 0;

  bool is_dir= info->kind == ENTRY_DIR ||
               (argout->follow_links && info->link_to_dir);

  char   relative[PATH_MAX];
  size_t relative_len;
  if(join_path(dir_path, dir_len, name, relative, sizeof(relative),
               &relative_len) != 0) {
    return 0;
  }

  if(is_ignored(argout, name, relative, is_dir, ignore_groups,
                ignore_group_count)) {
    return 0;
  }

  int entry_depth= dir_depth + 1;

  const char* match_target= name;
  if(should_match_relative_path(argout)) match_target= relative;

  if(entry_depth >= argout->min_depth &&
     filters_match(argout, info, shared->now) &&
     extension_matches(argout, name) && should_print(argout, match_target) &&
     reserve_result(shared)) {
    char   full[PATH_MAX];
    size_t full_len;
    if(make_output_path(shared, relative, relative_len, full, sizeof(full),
                        &full_len) == 0) {
      if(argout->exec_argc > 0) {
        if(argout->exec_batch) {
          if(!collect_batch_path(shared, full)) return 1;
        } else {
          if(run_command(argout, full) != 0) return 1;
        }
      } else if(argout->format == NULL && !argout->long_listing &&
                !argout->quoted && !argout->sort_output &&
                !argout->hyperlink) {
        const char* color=
            shared->use_color ? entry_color(&shared->theme, info, name) : NULL;
        if(out_line(out, full, full_len, color, shared->theme.reset) != 0) {
          return 1;
        }
      } else {
        char        line[PATH_MAX * 2 + 256];
        const char* display   = full;
        size_t      display_len= full_len;
        bool        plain_color= true;

        if(argout->format != NULL) {
          if(format_entry_template(argout->format, full, name, line,
                                   sizeof(line)) != 0) {
            return 1;
          }
          display    = line;
          display_len= strlen(line);
          plain_color= false;
        } else if(argout->long_listing) {
          if(format_long_entry(argout, info, full, line, sizeof(line)) != 0) {
            return 1;
          }
          display    = line;
          display_len= strlen(line);
          plain_color= false;
        } else if(argout->quoted) {
          if(quote_path(full, line, sizeof(line)) != 0) return 1;
          display    = line;
          display_len= strlen(line);
        }

        if(argout->sort_output) {
          if(!collect_result_line(shared, display, display_len)) return 1;
        } else if(argout->hyperlink && plain_color && !argout->quoted) {
          if(write_hyperlink_line(shared, out, full, NULL) != 0) return 1;
        } else {
          const char* color=
              (shared->use_color && plain_color)
                  ? entry_color(&shared->theme, info, name)
                  : NULL;
          if(out_line(out, display, display_len, color, shared->theme.reset) !=
             0) {
            return 1;
          }
        }
      }
    }
  }

  if(!search_should_abort(shared) && is_dir &&
     (argout->max_depth == 0 || entry_depth < argout->max_depth)) {
    char   child[PATH_MAX];
    size_t child_len;
    if(join_path(dir_path, dir_len, name, child, sizeof(child), &child_len) ==
       0) {
      struct queue_task_meta child_meta= *meta;
      child_meta.depth= entry_depth;
      queue_push_task(shared, child, &child_meta);
    }
  }
  return 0;
}

#if defined(__linux__)

static bool linux_dir_is_empty(int fd, const char* name)
{
  int sub_fd= openat(fd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if(sub_fd < 0) return false;

  char raw_buf[512];
  bool empty= true;
  for(;;) {
    ssize_t nread= getdents64(sub_fd, (void*)raw_buf, sizeof(raw_buf));
    if(nread <= 0) break;
    long buf_pos= 0;
    while(buf_pos < nread) {
      struct linux_dirent64* d=
          (struct linux_dirent64*)(raw_buf + buf_pos);
      if(d->d_reclen == 0) break;
      if(strcmp(d->d_name, ".") != 0 && strcmp(d->d_name, "..") != 0) {
        empty= false;
        break;
      }
      buf_pos+= d->d_reclen;
    }
    if(!empty) break;
  }
  close(sub_fd);
  return empty;
}

static void fill_info_linux(const struct arg_processed* argout, int fd,
                            const struct linux_dirent64* d, bool use_color,
                            struct entry_info* info)
{
  memset(info, 0, sizeof(*info));
  switch(d->d_type) {
  case DT_DIR: info->kind= ENTRY_DIR; break;
  case DT_LNK: info->kind= ENTRY_SYMLINK; break;
  case DT_SOCK: info->kind= ENTRY_SOCKET; break;
  case DT_FIFO: info->kind= ENTRY_PIPE; break;
  case DT_BLK: info->kind= ENTRY_BLOCK; break;
  case DT_CHR: info->kind= ENTRY_CHAR; break;
  case DT_REG: info->kind= ENTRY_FILE; break;
  default: info->kind= ENTRY_OTHER; break;
  }

  bool need_meta= argout->has_size_filter || argout->has_changed_within ||
                  argout->has_changed_before;
  bool need_stat= d->d_type == DT_UNKNOWN ||
                  (argout->type_mask & (FILTER_EXECUTABLE | FILTER_EMPTY)) ||
                  (use_color && d->d_type == DT_REG) || need_meta ||
                  argout->long_listing || argout->show_owner ||
                  argout->format != NULL;
  if(need_stat) {
    struct stat st;
    if(fstatat(fd, d->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
      info_from_stat(info, &st);
    }
  }

  if(argout->follow_links && info->kind == ENTRY_SYMLINK) {
    struct stat target;
    if(fstatat(fd, d->d_name, &target, 0) == 0 && S_ISDIR(target.st_mode)) {
      info->link_to_dir= true;
    }
  }

  if((argout->type_mask & FILTER_EMPTY) && info->kind == ENTRY_DIR) {
    info->empty= linux_dir_is_empty(fd, d->d_name);
  }
}

static int process_dir_linux(const struct arg_processed* argout, int fd,
                             const char* dir_path, int dir_depth,
                             struct search_shared* shared, struct out_buf* out,
                             const struct queue_task_meta* meta)
{
  char   raw_buf[RAW_BUF_SIZE];
  size_t dir_len= strlen(dir_path);
  bool   in_git_repo= meta->in_git_repo || dir_has_git_fd(fd);
  struct queue_task_meta dir_meta= *meta;
  dir_meta.in_git_repo= in_git_repo;
  load_dir_ignores_fd(shared, fd, dir_path, in_git_repo);
  int ignore_groups[MAX_IGNORE_GROUPS];
  int ignore_group_count= 0;
  collect_ignore_groups(dir_path, ignore_groups, MAX_IGNORE_GROUPS,
                        &ignore_group_count);

  for(;;) {
    if(search_should_abort(shared)) break;
    ssize_t nread= getdents64(fd, (void*)raw_buf, sizeof(raw_buf));
    if(nread < 0) {
      if(errno == EINTR) continue;
      perror("getdents64");
      return 1;
    }
    if(nread == 0) break;

    long buf_pos= 0;
    while(buf_pos < nread) {
      if(search_should_abort(shared)) break;
      struct linux_dirent64* d= (struct linux_dirent64*)(raw_buf + buf_pos);
      if(d->d_reclen == 0) break;

      struct entry_info info;
      fill_info_linux(argout, fd, d, shared->use_color, &info);
      if(process_entry(argout, d->d_name, &info, dir_path, dir_len, dir_depth,
                       ignore_groups, ignore_group_count, shared, out,
                       &dir_meta) != 0) {
        return 1;
      }
      buf_pos+= d->d_reclen;
    }
  }
  return 0;
}

#elif defined(_WIN32)

static bool win_is_executable(const char* name)
{
  const char* ext= strrchr(name, '.');
  if(ext == NULL) return false;
  return _stricmp(ext, ".exe") == 0 || _stricmp(ext, ".bat") == 0 ||
         _stricmp(ext, ".cmd") == 0 || _stricmp(ext, ".com") == 0;
}

static long long win_filetime_to_unix(const FILETIME* ft)
{
  ULARGE_INTEGER value;
  value.LowPart = ft->dwLowDateTime;
  value.HighPart= ft->dwHighDateTime;
  const unsigned long long epoch_diff= 116444736000000000ULL;
  if(value.QuadPart < epoch_diff) return 0;
  return (long long)((value.QuadPart - epoch_diff) / 10000000ULL);
}

static bool win_dir_has_git(const char* dir_path)
{
  char   path[PATH_MAX];
  size_t path_len;
  if(join_path(dir_path, strlen(dir_path), ".git", path, sizeof(path),
               &path_len) != 0) {
    return false;
  }
  DWORD attrs= GetFileAttributesA(path);
  return attrs != INVALID_FILE_ATTRIBUTES &&
         (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
         (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
}

static int process_dir_win(const struct arg_processed* argout,
                           const char* dir_path, int dir_depth,
                           struct search_shared* shared, struct out_buf* out,
                           const struct queue_task_meta* meta)
{
  char   pattern[PATH_MAX];
  size_t dir_len= strlen(dir_path);
  size_t pattern_len;
  bool   in_git_repo= meta->in_git_repo || win_dir_has_git(dir_path);
  struct queue_task_meta dir_meta= *meta;
  dir_meta.in_git_repo= in_git_repo;
  load_dir_ignores(shared, dir_path, in_git_repo);
  int ignore_groups[MAX_IGNORE_GROUPS];
  int ignore_group_count= 0;
  collect_ignore_groups(dir_path, ignore_groups, MAX_IGNORE_GROUPS,
                        &ignore_group_count);
  if(join_path(dir_path, dir_len, "*", pattern, sizeof(pattern),
               &pattern_len) != 0) {
    return 1;
  }

  WIN32_FIND_DATAA data;
  HANDLE handle= FindFirstFileA(pattern, &data);
  if(handle == INVALID_HANDLE_VALUE) {
    if(GetLastError() != ERROR_FILE_NOT_FOUND) {
      fprintf(stderr, "cannot open directory: %s\n", dir_path);
      return 1;
    }
    return 0;
  }

  do {
    if(search_should_abort(shared)) break;
    struct entry_info info;
    memset(&info, 0, sizeof(info));
    if(data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
      info.kind= ENTRY_SYMLINK;
      info.link_to_dir=
          (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    } else if(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      info.kind= ENTRY_DIR;
    } else {
      info.kind       = ENTRY_FILE;
      info.executable = win_is_executable(data.cFileName);
      info.empty= data.nFileSizeHigh == 0 && data.nFileSizeLow == 0;
    }
    info.has_meta= true;
    info.size= ((unsigned long long)data.nFileSizeHigh << 32) |
               (unsigned long long)data.nFileSizeLow;
    info.mtime= win_filetime_to_unix(&data.ftLastWriteTime);

    if(process_entry(argout, data.cFileName, &info, dir_path, dir_len,
                     dir_depth, ignore_groups, ignore_group_count, shared,
                     out, &dir_meta) != 0) {
      FindClose(handle);
      return 1;
    }
  } while(FindNextFileA(handle, &data));

  FindClose(handle);
  return 0;
}

#elif defined(__APPLE__)

static bool apple_dir_is_empty(int fd, const char* name)
{
  int sub_fd= openat(fd, name, O_RDONLY | O_DIRECTORY);
  if(sub_fd < 0) return false;
  DIR* dir= fdopendir(sub_fd);
  if(dir == NULL) {
    close(sub_fd);
    return false;
  }

  bool empty= true;
  struct dirent* d;
  while((d= readdir(dir)) != NULL) {
    if(strcmp(d->d_name, ".") != 0 && strcmp(d->d_name, "..") != 0) {
      empty= false;
      break;
    }
  }
  closedir(dir);
  return empty;
}

static void fill_info_apple(const struct arg_processed* argout, int fd,
                            const struct dirent* d, bool use_color,
                            struct entry_info* info)
{
  memset(info, 0, sizeof(*info));
  switch(d->d_type) {
  case DT_DIR: info->kind= ENTRY_DIR; break;
  case DT_LNK: info->kind= ENTRY_SYMLINK; break;
  case DT_SOCK: info->kind= ENTRY_SOCKET; break;
  case DT_FIFO: info->kind= ENTRY_PIPE; break;
  case DT_BLK: info->kind= ENTRY_BLOCK; break;
  case DT_CHR: info->kind= ENTRY_CHAR; break;
  case DT_REG: info->kind= ENTRY_FILE; break;
  default: info->kind= ENTRY_OTHER; break;
  }

  bool need_meta= argout->has_size_filter || argout->has_changed_within ||
                  argout->has_changed_before;
  bool need_stat= d->d_type == DT_UNKNOWN ||
                  (argout->type_mask & (FILTER_EXECUTABLE | FILTER_EMPTY)) ||
                  (use_color && d->d_type == DT_REG) || need_meta ||
                  argout->long_listing || argout->show_owner ||
                  argout->format != NULL;
  if(need_stat) {
    struct stat st;
    if(fstatat(fd, d->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
      info_from_stat(info, &st);
    }
  }

  if(argout->follow_links && info->kind == ENTRY_SYMLINK) {
    struct stat target;
    if(fstatat(fd, d->d_name, &target, 0) == 0 && S_ISDIR(target.st_mode)) {
      info->link_to_dir= true;
    }
  }

  if((argout->type_mask & FILTER_EMPTY) && info->kind == ENTRY_DIR) {
    info->empty= apple_dir_is_empty(fd, d->d_name);
  }
}

static int process_dir_apple(const struct arg_processed* argout, DIR* dir,
                             int fd, const char* dir_path, int dir_depth,
                             struct search_shared* shared, struct out_buf* out,
                             const struct queue_task_meta* meta)
{
  size_t dir_len= strlen(dir_path);
  bool   in_git_repo= meta->in_git_repo || dir_has_git_fd(fd);
  struct queue_task_meta dir_meta= *meta;
  dir_meta.in_git_repo= in_git_repo;
  load_dir_ignores_fd(shared, fd, dir_path, in_git_repo);
  int ignore_groups[MAX_IGNORE_GROUPS];
  int ignore_group_count= 0;
  collect_ignore_groups(dir_path, ignore_groups, MAX_IGNORE_GROUPS,
                        &ignore_group_count);

  for(;;) {
    if(search_should_abort(shared)) break;
    errno        = 0;
    struct dirent* d= readdir(dir);
    if(d == NULL) {
      if(errno != 0) {
        perror("readdir");
        return 1;
      }
      break;
    }

    struct entry_info info;
    fill_info_apple(argout, fd, d, shared->use_color, &info);
    if(process_entry(argout, d->d_name, &info, dir_path, dir_len, dir_depth,
                     ignore_groups, ignore_group_count, shared, out,
                     &dir_meta) != 0) {
      return 1;
    }
  }
  return 0;
}

#endif

static void worker_run(struct search_shared* shared)
{
  struct out_buf       out= {0};
  struct arg_processed local_args= *shared->argout;
  out.terminator= local_args.print0 ? '\0' : '\n';
  local_args.scratch= NULL;

  // Regex scratch space is per-worker; matching allocates nothing.
  for(int i= 0; i < local_args.pattern_count; ++i) {
    local_args.patterns[i].scratch= NULL;
    if(local_args.patterns[i].kind != MATCH_REGEX) continue;
    local_args.patterns[i].scratch=
        regex_scratch_create(local_args.patterns[i].regex);
    if(local_args.patterns[i].scratch == NULL) {
      for(int j= 0; j < i; ++j) {
        if(local_args.patterns[j].scratch != NULL) {
          regex_scratch_destroy(local_args.patterns[j].scratch);
          local_args.patterns[j].scratch= NULL;
        }
      }
      queue_mark_failed(shared);
      return;
    }
  }

  for(;;) {
    char                  current[PATH_MAX];
    struct queue_task_meta meta;
    int                   depth;
    struct work_queue*    queue= &shared->queue;

    queue_lock(queue);
#ifdef _WIN32
    while(queue->stack.depth == 0 && queue->overflow_count == 0 &&
          !queue->stop) {
      SleepConditionVariableCS(&queue->cond, &queue->mutex, INFINITE);
    }
#else
    while(queue->stack.depth == 0 && queue->overflow_count == 0 &&
          !queue->stop) {
      pthread_cond_wait(&queue->cond, &queue->mutex);
    }
#endif
    if(queue->stop ||
       (queue->stack.depth == 0 && queue->overflow_count == 0)) {
      queue_unlock(queue);
      break;
    }
    if(stack_pop_meta(&queue->stack, current, sizeof(current), &meta) != 0 &&
       overflow_pop(queue, current, sizeof(current), &meta) != 0) {
      queue_unlock(queue);
      break;
    }
    depth= meta.depth;
    queue->busy++;
    queue_unlock(queue);

    int rc= 1;
#if defined(__linux__)
    int fd= open(current[0] ? current : ".",
                 O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if(fd < 0) {
      perror(current[0] ? current : ".");
    } else {
      bool skip= false;
      struct stat st;
      bool need_dir_stat= local_args.one_file_system || local_args.follow_links;
      bool have_stat= need_dir_stat && fstat(fd, &st) == 0;
      if(have_stat && local_args.one_file_system && meta.root_dev != 0 &&
         (uint64_t)st.st_dev != meta.root_dev) {
        skip= true;
      }
      if(!skip && local_args.follow_links && have_stat) {
        queue_lock(queue);
        skip= visited_seen_or_add(shared, (uint64_t)st.st_dev,
                                  (uint64_t)st.st_ino);
        queue_unlock(queue);
      }
      if(skip) {
        rc= 0;
      } else {
        rc= process_dir_linux(&local_args, fd, current, depth, shared, &out,
                              &meta);
      }
      close(fd);
    }
#elif defined(_WIN32)
    rc= process_dir_win(&local_args, current, depth, shared, &out, &meta);
#elif defined(__APPLE__)
    const char* path= current[0] ? current : ".";
    DIR*        dir = opendir(path);
    if(dir == NULL) {
      perror(path);
    } else {
      bool skip= false;
      struct stat st;
      bool need_dir_stat= local_args.one_file_system || local_args.follow_links;
      bool have_stat= need_dir_stat && fstat(dirfd(dir), &st) == 0;
      if(have_stat && local_args.one_file_system && meta.root_dev != 0 &&
         (uint64_t)st.st_dev != meta.root_dev) {
        skip= true;
      }
      if(!skip && local_args.follow_links && have_stat) {
        queue_lock(queue);
        skip= visited_seen_or_add(shared, (uint64_t)st.st_dev,
                                  (uint64_t)st.st_ino);
        queue_unlock(queue);
      }
      if(skip) {
        rc= 0;
      } else {
        rc= process_dir_apple(&local_args, dir, dirfd(dir), current, depth,
                              shared, &out, &meta);
      }
      closedir(dir);
    }
#else
#error "Unsupported OS"
#endif

    queue_lock(queue);
    queue->busy--;
    if(rc != 0) queue->failed= true;
    if(queue->stack.depth == 0 && queue->overflow_count == 0 &&
       queue->busy == 0) {
      queue->stop= true;
      queue_signal(queue);
    }
    queue_unlock(queue);
  }

  if(out_flush(&out) != 0) queue_mark_failed(shared);
  for(int i= 0; i < local_args.pattern_count; ++i) {
    if(local_args.patterns[i].scratch != NULL) {
      regex_scratch_destroy(local_args.patterns[i].scratch);
      local_args.patterns[i].scratch= NULL;
    }
  }
}

static void load_global_ignores(struct search_shared* shared)
{
  if(shared->argout->no_ignore) return;

  for(int i= 0; i < shared->argout->ignore_file_count; ++i) {
    load_ignore_file(shared, shared->argout->ignore_files[i], "");
  }

  char path[PATH_MAX];
  const char* xdg= getenv("XDG_CONFIG_HOME");
  const char* home= getenv("HOME");
  if(xdg != NULL && xdg[0] != '\0') {
    snprintf(path, sizeof(path), "%s/git/ignore", xdg);
    load_ignore_file(shared, path, "");
  } else if(home != NULL && home[0] != '\0') {
    snprintf(path, sizeof(path), "%s/.config/git/ignore", home);
    load_ignore_file(shared, path, "");
  }
  if(home != NULL && home[0] != '\0') {
    snprintf(path, sizeof(path), "%s/.gitignore_global", home);
    load_ignore_file(shared, path, "");
  }
  load_ignore_file(shared, ".git/info/exclude", "");
}

static void free_batch_paths(struct search_shared* shared)
{
  for(size_t i= 0; i < shared->batch_count; ++i) {
    free(shared->batch_paths[i]);
  }
  free(shared->batch_paths);
  shared->batch_paths= NULL;
  shared->batch_count= 0;
  shared->batch_cap  = 0;
}

static int read_batch(const struct arg_processed* argout)
{
  struct search_shared shared;
  memset(&shared, 0, sizeof(shared));
  shared.argout   = argout;
  shared.use_color= color_enabled(argout);
  shared.now      = time(NULL);
  init_color_theme(&shared.theme);
  shared.queue.max_threads  = resolve_max_threads(argout);
  shared.queue.total_threads= 1;
  atomic_init(&shared.result_count, 0);
  atomic_init(&shared.abort_search, false);
  init_ignore_store();

  if(argout->absolute_path || argout->hyperlink) {
    if(getcwd(shared.cwd, sizeof(shared.cwd)) == NULL) {
      perror("getcwd");
      return 1;
    }
  }

#ifdef _WIN32
  InitializeCriticalSection(&shared.queue.mutex);
  InitializeConditionVariable(&shared.queue.cond);
  InitializeCriticalSection(&shared.ignore_mutex);
#else
  pthread_mutex_init(&shared.queue.mutex, NULL);
  pthread_cond_init(&shared.queue.cond, NULL);
  pthread_mutex_init(&shared.ignore_mutex, NULL);
#endif

  load_global_ignores(&shared);

  int root_count= argout->search_path_count > 0 ? argout->search_path_count : 1;
  bool roots_ok= true;
  for(int i= 0; i < root_count; ++i) {
    const char* root= argout->search_path_count > 0 ? argout->search_paths[i] : "";
    struct stat st;
    struct queue_task_meta meta= {0};
    meta.depth     = 0;
    meta.root_index= i;
    if(stat(root[0] ? root : ".", &st) == 0) {
      meta.root_dev= (uint64_t)st.st_dev;
    }
    if(stack_push_meta(&shared.queue.stack, root, &meta) != 0) {
      roots_ok= false;
      break;
    }
  }
  if(!roots_ok) {
#ifdef _WIN32
    DeleteCriticalSection(&shared.ignore_mutex);
    DeleteCriticalSection(&shared.queue.mutex);
#else
    pthread_mutex_destroy(&shared.ignore_mutex);
    pthread_cond_destroy(&shared.queue.cond);
    pthread_mutex_destroy(&shared.queue.mutex);
#endif
    return 1;
  }

  worker_run(&shared);

#ifdef _WIN32
  if(shared.queue.num_workers > 0) {
    WaitForMultipleObjects((DWORD)shared.queue.num_workers,
                           shared.queue.workers, TRUE, INFINITE);
    for(int i= 0; i < shared.queue.num_workers; ++i) {
      CloseHandle(shared.queue.workers[i]);
    }
  }
  overflow_free_all(&shared.queue);
  DeleteCriticalSection(&shared.ignore_mutex);
  DeleteCriticalSection(&shared.queue.mutex);
#else
  for(int i= 0; i < shared.queue.num_workers; ++i) {
    pthread_join(shared.queue.workers[i], NULL);
  }
  overflow_free_all(&shared.queue);
  pthread_mutex_destroy(&shared.ignore_mutex);
  pthread_cond_destroy(&shared.queue.cond);
  pthread_mutex_destroy(&shared.queue.mutex);
#endif

  if(argout->sort_output && flush_sorted_lines(&shared, argout) != 0) {
    shared.queue.failed= true;
  }

  int rc= shared.queue.failed ? 1 : 0;
  if(argout->exec_batch && argout->exec_argc > 0 && shared.batch_count > 0) {
    if(run_command_batch(argout, shared.batch_paths, shared.batch_count) != 0) {
      rc= 1;
    }
  }
  free_batch_paths(&shared);
  return rc;
}

int reg_search(const struct arg_processed* argout)
{
  return read_batch(argout);
}
