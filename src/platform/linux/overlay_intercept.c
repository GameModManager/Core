#define _GNU_SOURCE
#include "engine/util/debug_env.h"
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static __thread int gmm_recursing = 0;
static int gmm_debug = 0;

static char *gmm_game_dir = NULL;
static size_t gmm_game_dir_len = 0;
static char *gmm_overwrite_dir = NULL;
static size_t gmm_overwrite_dir_len = 0;

static void gmm_log(const char *fmt, ...) {
  if (!gmm_debug)
    return;
  int saved_errno = errno;
  va_list ap;
  va_start(ap, fmt);
  fprintf(stderr, "[GMM] ");
  vfprintf(stderr, fmt, ap);
  fprintf(stderr, "\n");
  va_end(ap);
  errno = saved_errno;
}

typedef int (*real_open_t)(const char *, int, mode_t);
typedef int (*real_openat_t)(int, const char *, int, mode_t);
typedef int (*real_creat_t)(const char *, mode_t);
typedef FILE *(*real_fopen_t)(const char *, const char *);
typedef FILE *(*real_freopen_t)(const char *, const char *, FILE *);
typedef int (*real_rename_t)(const char *, const char *);
typedef int (*real_renameat_t)(int, const char *, int, const char *);
typedef int (*real_unlink_t)(const char *);
typedef int (*real_unlinkat_t)(int, const char *, int);
typedef int (*real_mkdir_t)(const char *, mode_t);
typedef int (*real_mkdirat_t)(int, const char *, mode_t);
typedef int (*real_rmdir_t)(const char *);
typedef int (*real_truncate_t)(const char *, off_t);
typedef int (*real_truncate64_t)(const char *, off64_t);
typedef int (*real_symlink_t)(const char *, const char *);
typedef int (*real_symlinkat_t)(const char *, int, const char *);
typedef int (*real_link_t)(const char *, const char *);
typedef int (*real_linkat_t)(int, const char *, int, const char *, int);
typedef int (*real_mknod_t)(const char *, mode_t, dev_t);
typedef int (*real_mknodat_t)(int, const char *, mode_t, dev_t);
typedef int (*real_stat_t)(const char *, struct stat *);
typedef int (*real_stat64_t)(const char *, struct stat64 *);
typedef int (*real_fstatat_t)(int, const char *, struct stat *, int);
typedef int (*real_fstatat64_t)(int, const char *, struct stat64 *, int);
typedef int (*real_statx_t)(int, const char *, int, unsigned int,
                            struct statx *);
typedef int (*real_access_t)(const char *, int);
typedef int (*real_faccessat_t)(int, const char *, int, int);
typedef ssize_t (*real_readlink_t)(const char *, char *, size_t);
typedef ssize_t (*real_readlinkat_t)(int, const char *, char *, size_t);
typedef int (*real_chmod_t)(const char *, mode_t);
typedef int (*real_fchmodat_t)(int, const char *, mode_t, int);
typedef int (*real_utimensat_t)(int, const char *, const struct timespec[2],
                                int);
typedef DIR *(*real_opendir_t)(const char *);

static real_open_t real_open = NULL;
static real_open_t real_open64 = NULL;
static real_openat_t real_openat = NULL;
static real_openat_t real_openat64 = NULL;
static real_creat_t real_creat = NULL;
static real_creat_t real_creat64 = NULL;
static real_fopen_t real_fopen = NULL;
static real_fopen_t real_fopen64 = NULL;
static real_freopen_t real_freopen = NULL;
static real_freopen_t real_freopen64 = NULL;
static real_rename_t real_rename = NULL;
static real_renameat_t real_renameat = NULL;
static real_unlink_t real_unlink = NULL;
static real_unlinkat_t real_unlinkat = NULL;
static real_mkdir_t real_mkdir = NULL;
static real_mkdirat_t real_mkdirat = NULL;
static real_rmdir_t real_rmdir = NULL;
static real_truncate_t real_truncate = NULL;
static real_truncate64_t real_truncate64 = NULL;
static real_symlink_t real_symlink = NULL;
static real_symlinkat_t real_symlinkat = NULL;
static real_link_t real_link = NULL;
static real_linkat_t real_linkat = NULL;
static real_mknod_t real_mknod = NULL;
static real_mknodat_t real_mknodat = NULL;
static real_stat_t real_stat = NULL;
static real_stat_t real_lstat = NULL;
static real_stat64_t real_stat64 = NULL;
static real_stat64_t real_lstat64 = NULL;
static real_fstatat_t real_fstatat = NULL;
static real_fstatat64_t real_fstatat64 = NULL;
static real_statx_t real_statx = NULL;
static real_access_t real_access = NULL;
static real_faccessat_t real_faccessat = NULL;
static real_readlink_t real_readlink = NULL;
static real_readlinkat_t real_readlinkat = NULL;
static real_chmod_t real_chmod = NULL;
static real_fchmodat_t real_fchmodat = NULL;
static real_utimensat_t real_utimensat = NULL;
static real_opendir_t real_opendir = NULL;

__attribute__((constructor)) void gmm_overlay_init(void) {
  const char *game = getenv("GMM_GAME_DIR");
  const char *overwrite = getenv("GMM_OVERWRITE_DIR");
  if (!game || !overwrite)
    return;

  gmm_debug = gmm_debug_enabled();

  gmm_game_dir = strdup(game);
  if (!gmm_game_dir)
    return;
  gmm_game_dir_len = strlen(gmm_game_dir);
  while (gmm_game_dir_len > 0 && gmm_game_dir[gmm_game_dir_len - 1] == '/')
    gmm_game_dir[--gmm_game_dir_len] = '\0';

  gmm_overwrite_dir = strdup(overwrite);
  if (!gmm_overwrite_dir) {
    free(gmm_game_dir);
    gmm_game_dir = NULL;
    gmm_game_dir_len = 0;
    return;
  }
  gmm_overwrite_dir_len = strlen(gmm_overwrite_dir);
  while (gmm_overwrite_dir_len > 0 &&
         gmm_overwrite_dir[gmm_overwrite_dir_len - 1] == '/')
    gmm_overwrite_dir[--gmm_overwrite_dir_len] = '\0';

  if (gmm_debug) {
    fprintf(stderr, "[GMM] Overlay debug enabled\n");
    fprintf(stderr, "[GMM]   game_dir=%s\n", gmm_game_dir);
    fprintf(stderr, "[GMM]   overwrite_dir=%s\n", gmm_overwrite_dir);
  }
}

/* Release the constructor's copies when the interposer is unloaded (the
 * tests dlclose() the .so; without this the two strdup()s are still live at
 * the LeakSanitizer exit check and the owning frames are already unmapped). */
__attribute__((destructor)) void gmm_overlay_fini(void) {
  free(gmm_game_dir);
  gmm_game_dir = NULL;
  gmm_game_dir_len = 0;
  free(gmm_overwrite_dir);
  gmm_overwrite_dir = NULL;
  gmm_overwrite_dir_len = 0;
}

static int is_under_game_dir(const char *path) {
  if (!path || !gmm_game_dir)
    return 0;
  if (strncmp(path, gmm_game_dir, gmm_game_dir_len) != 0)
    return 0;
  char c = path[gmm_game_dir_len];
  return c == '/' || c == '\0';
}

static char *normalize_absolute_path(const char *path) {
  if (!path || path[0] != '/')
    return NULL;
  gmm_recursing++;
  char *resolved = realpath(path, NULL);
  gmm_recursing--;
  if (resolved)
    return resolved;

  size_t len = strlen(path);
  char *out = (char *)malloc(len + 1);
  if (!out)
    return NULL;
  size_t out_len = 0;
  out[out_len++] = '/';
  const char *p = path;
  while (*p) {
    while (*p == '/')
      ++p;
    if (!*p)
      break;
    const char *start = p;
    while (*p && *p != '/')
      ++p;
    size_t comp_len = (size_t)(p - start);
    if (comp_len == 1 && start[0] == '.')
      continue;
    if (comp_len == 2 && start[0] == '.' && start[1] == '.') {
      while (out_len > 1) {
        --out_len;
        if (out[out_len] == '/')
          break;
      }
      continue;
    }
    if (out_len > 1)
      out[out_len++] = '/';
    memcpy(out + out_len, start, comp_len);
    out_len += comp_len;
  }
  if (out_len > 1 && out[out_len - 1] == '/')
    --out_len;
  out[out_len] = '\0';
  return out;
}

static char *rewrite_path(const char *path) {
  if (!path || !gmm_game_dir)
    return NULL;
  char *normalized = normalize_absolute_path(path);
  if (!normalized)
    return NULL;
  if (!is_under_game_dir(normalized)) {
    free(normalized);
    return NULL;
  }
  const char *rel = normalized + gmm_game_dir_len;
  if (*rel == '/')
    rel++;
  size_t new_len = gmm_overwrite_dir_len + 1 + strlen(rel) + 1;
  char *newpath = (char *)malloc(new_len);
  if (!newpath) {
    free(normalized);
    return NULL;
  }
  snprintf(newpath, new_len, "%s/%s", gmm_overwrite_dir, rel);
  free(normalized);
  return newpath;
}

static char *resolve_under_game_dir(const char *path) {
  char cwd[4096];
  if (path[0] == '/') {
    return rewrite_path(path);
  }
  if (!getcwd(cwd, sizeof(cwd)))
    return NULL;
  size_t len = strlen(cwd) + 1 + strlen(path) + 1;
  char *full = (char *)malloc(len);
  if (!full)
    return NULL;
  snprintf(full, len, "%s/%s", cwd, path);
  char *result = rewrite_path(full);
  free(full);
  return result;
}

static char *intercept_path(const char *path) {
  if (gmm_recursing || !gmm_game_dir || !path || path[0] == '\0')
    return NULL;
  return path[0] == '/' ? rewrite_path(path) : resolve_under_game_dir(path);
}

static void ensure_real_stat(void) {
  if (!real_stat)
    real_stat = (real_stat_t)dlsym(RTLD_NEXT, "stat");
}

static int ensure_parent_dir(const char *path) {
  if (!real_mkdir)
    real_mkdir = (real_mkdir_t)dlsym(RTLD_NEXT, "mkdir");
  char *copy = strdup(path);
  if (!copy)
    return -1;

  char *last = strrchr(copy, '/');
  if (!last || last == copy) {
    free(copy);
    return 0;
  }
  *last = '\0';
  gmm_recursing++;
  char *p = copy + 1;
  while (*p) {
    if (*p == '/') {
      *p = '\0';
      if (real_mkdir(copy, 0755) != 0 && errno != EEXIST) {
        gmm_recursing--;
        free(copy);
        return -1;
      }
      *p = '/';
    }
    ++p;
  }
  if (real_mkdir(copy, 0755) != 0 && errno != EEXIST) {
    gmm_recursing--;
    free(copy);
    return -1;
  }
  gmm_recursing--;
  free(copy);
  return 0;
}

static int copy_up(const char *source, const char *destination) {
  if (!real_open)
    real_open = (real_open_t)dlsym(RTLD_NEXT, "open");
  if (!real_unlink)
    real_unlink = (real_unlink_t)dlsym(RTLD_NEXT, "unlink");
  if (ensure_parent_dir(destination) != 0)
    return -1;

  /* Publish only a complete copy. Concurrent writers must never see a
   * partial file or have their successful writes removed by our cleanup. */
  char temporary[PATH_MAX];
  const char *leaf = strrchr(destination, '/');
  if (!leaf || snprintf(temporary, sizeof(temporary), "%.*s/.gmm-copy-XXXXXX",
                        (int)(leaf - destination), destination) >= PATH_MAX) {
    errno = ENAMETOOLONG;
    return -1;
  }
  gmm_recursing++;
  int src = real_open(source, O_RDONLY | O_CLOEXEC, 0);
  if (src < 0) {
    gmm_recursing--;
    return -1;
  }
  int dst = mkostemp(temporary, O_CLOEXEC);
  if (dst < 0) {
    int saved = errno;
    close(src);
    gmm_recursing--;
    errno = saved;
    return -1;
  }
  char buffer[8192];
  ssize_t count;
  int result = 0;
  while ((count = read(src, buffer, sizeof(buffer))) > 0) {
    ssize_t written = 0;
    while (written < count) {
      ssize_t n = write(dst, buffer + written, (size_t)(count - written));
      if (n <= 0) {
        if (n == 0)
          errno = EIO;
        result = -1;
        break;
      }
      written += n;
    }
    if (result != 0)
      break;
  }
  if (count < 0)
    result = -1;
  int saved = errno;
  close(src);
  if (close(dst) != 0 && result == 0) {
    result = -1;
    saved = errno;
  }
  if (result != 0 || renameat2(AT_FDCWD, temporary, AT_FDCWD, destination,
                               RENAME_NOREPLACE) != 0) {
    if (result == 0) {
      saved = errno;
      struct stat st;
      if (saved != EEXIST || real_lstat(destination, &st) != 0 ||
          !S_ISREG(st.st_mode))
        result = -1;
    }
    real_unlink(temporary);
  }
  gmm_recursing--;
  errno = saved;
  return result;
}

/* Never turn a failed copy into an empty O_CREAT/append file. */
static int prepare_write(const char *source, const char *destination, int flags) {
  ensure_real_stat();
  if (!real_lstat)
    real_lstat = (real_stat_t)dlsym(RTLD_NEXT, "lstat");
  struct stat st;
  if (real_lstat(destination, &st) == 0) {
    if (S_ISLNK(st.st_mode)) {
      errno = (flags & O_CREAT) && (flags & O_EXCL) ? EEXIST : ELOOP;
      return -1;
    }
    return 0;
  }
  if (errno != ENOENT)
    return -1;

  int exclusive = (flags & O_CREAT) && (flags & O_EXCL);
  int nofollow = exclusive || (flags & O_NOFOLLOW);
  if ((nofollow ? real_lstat : real_stat)(source, &st) != 0) {
    if (errno != ENOENT || !(flags & O_CREAT))
      return -1;
    return ensure_parent_dir(destination);
  }
  if (exclusive || S_ISLNK(st.st_mode)) {
    errno = exclusive ? EEXIST : ELOOP;
    return -1;
  }
  if (!S_ISREG(st.st_mode)) {
    errno = S_ISDIR(st.st_mode) ? EISDIR : EOPNOTSUPP;
    return -1;
  }
  if (flags & O_DIRECTORY) {
    errno = ENOTDIR;
    return -1;
  }
  if ((flags & (O_CREAT | O_TRUNC)) == (O_CREAT | O_TRUNC))
    return ensure_parent_dir(destination);
  return copy_up(source, destination);
}

/* Resolve relative names against the descriptor, never the process cwd.
 * A directory opened through the upper layer can still have lower children. */
static int open_source(int dirfd, const char *path, char *source) {
  struct stat st;
  if (fstat(dirfd, &st) != 0)
    return -1;
  if (!S_ISDIR(st.st_mode)) {
    errno = ENOTDIR;
    return -1;
  }
  char proc[64], base[PATH_MAX + 1];
  snprintf(proc, sizeof(proc), "/proc/self/fd/%d", dirfd);
  if (!real_readlink)
    real_readlink = (real_readlink_t)dlsym(RTLD_NEXT, "readlink");
  ssize_t n = real_readlink(proc, base, PATH_MAX);
  if (n < 0)
    return -1;
  base[n] = '\0';
  int upper = !strncmp(base, gmm_overwrite_dir, gmm_overwrite_dir_len) &&
              (base[gmm_overwrite_dir_len] == '/' ||
               base[gmm_overwrite_dir_len] == '\0');
  if (n == PATH_MAX ||
      snprintf(source, PATH_MAX, "%s%s/%s", upper ? gmm_game_dir : base,
               upper ? base + gmm_overwrite_dir_len : "", path) >= PATH_MAX) {
    errno = ENAMETOOLONG;
    return -1;
  }
  return 0;
}

static int handle_open_common(real_open_t open_fn, real_openat_t openat_fn,
                              int use_at, int dirfd, const char *path,
                              int flags, mode_t mode) {
  char absolute[PATH_MAX];
  const char *source = path;
  if (use_at && dirfd != AT_FDCWD && !gmm_recursing && gmm_game_dir &&
      path && *path && *path != '/') {
    if (open_source(dirfd, path, absolute) != 0)
      return -1;
    source = absolute;
  }
  char *rw = intercept_path(source);
  if (!rw) {
    return use_at ? openat_fn(dirfd, path, flags, mode)
                  : open_fn(path, flags, mode);
  }

  if (!(flags & O_PATH) && (flags & (O_CREAT | O_WRONLY | O_RDWR | O_TRUNC))) {
    if (prepare_write(source, rw, flags) != 0) {
      free(rw);
      return -1;
    }
    gmm_recursing++;
    int ret = use_at ? openat_fn(AT_FDCWD, rw, flags, mode)
                     : open_fn(rw, flags, mode);
    gmm_recursing--;
    gmm_log("W %s -> %s (fd=%d)", path, rw, ret);
    free(rw);
    return ret;
  }

  /* Read-only: try overwrite first; only fall back to original on ENOENT. */
  gmm_recursing++;
  int ret =
      use_at ? openat_fn(AT_FDCWD, rw, flags, mode) : open_fn(rw, flags, mode);
  gmm_recursing--;
  int saved = errno;
  free(rw);
  if (ret >= 0) {
    gmm_log("R %s -> overwrite (fd=%d)", path, ret);
    return ret;
  }
  if (saved != ENOENT) {
    errno = saved;
    return -1;
  }
  gmm_recursing++;
  ret = use_at ? openat_fn(AT_FDCWD, source, flags, mode)
               : open_fn(path, flags, mode);
  gmm_recursing--;
  gmm_log("R %s -> original (fd=%d)", path, ret);
  return ret;
}

int open(const char *path, int flags, ...) {
  if (!real_open)
    real_open = (real_open_t)dlsym(RTLD_NEXT, "open");

  va_list ap;
  va_start(ap, flags);
  mode_t mode = (flags & O_CREAT) ? (mode_t)va_arg(ap, int) : 0;
  va_end(ap);

  return handle_open_common(real_open, NULL, 0, AT_FDCWD, path, flags, mode);
}

int open64(const char *path, int flags, ...) {
  if (!real_open64) {
    real_open64 = (real_open_t)dlsym(RTLD_NEXT, "open64");
    if (!real_open64)
      real_open64 = (real_open_t)dlsym(RTLD_NEXT, "open");
  }

  va_list ap;
  va_start(ap, flags);
  mode_t mode = (flags & O_CREAT) ? (mode_t)va_arg(ap, int) : 0;
  va_end(ap);

  return handle_open_common(real_open64, NULL, 0, AT_FDCWD, path, flags, mode);
}

int openat(int dirfd, const char *path, int flags, ...) {
  if (!real_openat)
    real_openat = (real_openat_t)dlsym(RTLD_NEXT, "openat");

  va_list ap;
  va_start(ap, flags);
  mode_t mode = (flags & O_CREAT) ? (mode_t)va_arg(ap, int) : 0;
  va_end(ap);

  return handle_open_common(NULL, real_openat, 1, dirfd, path, flags, mode);
}

int openat64(int dirfd, const char *path, int flags, ...) {
  if (!real_openat64) {
    real_openat64 = (real_openat_t)dlsym(RTLD_NEXT, "openat64");
    if (!real_openat64)
      real_openat64 = (real_openat_t)dlsym(RTLD_NEXT, "openat");
  }

  va_list ap;
  va_start(ap, flags);
  mode_t mode = (flags & O_CREAT) ? (mode_t)va_arg(ap, int) : 0;
  va_end(ap);

  return handle_open_common(NULL, real_openat64, 1, dirfd, path, flags, mode);
}

int creat(const char *path, mode_t mode) {
  if (!real_creat)
    real_creat = (real_creat_t)dlsym(RTLD_NEXT, "creat");
  char *rw = intercept_path(path);
  if (rw) {
    if (prepare_write(path, rw, O_CREAT | O_TRUNC) != 0) {
      free(rw);
      return -1;
    }
    gmm_recursing++;
    int ret = real_creat(rw, mode);
    gmm_recursing--;
    gmm_log("creat %s -> %s (fd=%d)", path, rw, ret);
    free(rw);
    return ret;
  }
  return real_creat(path, mode);
}

int creat64(const char *path, mode_t mode) {
  if (!real_creat64) {
    real_creat64 = (real_creat_t)dlsym(RTLD_NEXT, "creat64");
    if (!real_creat64)
      real_creat64 = (real_creat_t)dlsym(RTLD_NEXT, "creat");
  }
  char *rw = intercept_path(path);
  if (rw) {
    if (prepare_write(path, rw, O_CREAT | O_TRUNC) != 0) {
      free(rw);
      return -1;
    }
    gmm_recursing++;
    int ret = real_creat64(rw, mode);
    gmm_recursing--;
    gmm_log("creat64 %s -> %s (fd=%d)", path, rw, ret);
    free(rw);
    return ret;
  }
  return real_creat64(path, mode);
}

static FILE *handle_fopen_common(real_fopen_t fopen_fn,
                                 real_freopen_t freopen_fn, const char *path,
                                 const char *mode, FILE *stream) {
  char *rw = intercept_path(path);
  if (!rw)
    return stream ? freopen_fn(path, mode, stream) : fopen_fn(path, mode);

  if (mode && (*mode == 'w' || *mode == 'a' || strchr(mode, '+'))) {
    int flags = *mode == 'r' ? O_RDWR : O_CREAT;
    if (*mode == 'w')
      flags |= O_TRUNC;
    if (strchr(mode, 'x'))
      flags |= O_EXCL;
    if (prepare_write(path, rw, flags) != 0) {
      int saved = errno;
      if (stream)
        fclose(stream);
      free(rw);
      errno = saved;
      return NULL;
    }
    gmm_recursing++;
    FILE *ret = stream ? freopen_fn(rw, mode, stream) : fopen_fn(rw, mode);
    gmm_recursing--;
    gmm_log("fopen(W) %s -> %s (%p)", path, rw, (void *)ret);
    free(rw);
    return ret;
  }

  gmm_recursing++;
  FILE *ret = stream ? freopen_fn(rw, mode, stream) : fopen_fn(rw, mode);
  gmm_recursing--;
  int saved = errno;
  free(rw);
  if (ret) {
    gmm_log("fopen(R) %s -> overwrite (%p)", path, (void *)ret);
    return ret;
  }
  if (saved != ENOENT) {
    errno = saved;
    return NULL;
  }
  gmm_recursing++;
  ret = stream ? freopen_fn(path, mode, stream) : fopen_fn(path, mode);
  gmm_recursing--;
  return ret;
}

FILE *fopen(const char *path, const char *mode) {
  if (!real_fopen)
    real_fopen = (real_fopen_t)dlsym(RTLD_NEXT, "fopen");
  return handle_fopen_common(real_fopen, NULL, path, mode, NULL);
}

FILE *fopen64(const char *path, const char *mode) {
  if (!real_fopen64) {
    real_fopen64 = (real_fopen_t)dlsym(RTLD_NEXT, "fopen64");
    if (!real_fopen64)
      real_fopen64 = (real_fopen_t)dlsym(RTLD_NEXT, "fopen");
  }
  return handle_fopen_common(real_fopen64, NULL, path, mode, NULL);
}

FILE *freopen(const char *path, const char *mode, FILE *stream) {
  if (!real_freopen)
    real_freopen = (real_freopen_t)dlsym(RTLD_NEXT, "freopen");
  if (!path)
    return real_freopen(path, mode, stream);
  return handle_fopen_common(NULL, real_freopen, path, mode, stream);
}

FILE *freopen64(const char *path, const char *mode, FILE *stream) {
  if (!real_freopen64) {
    real_freopen64 = (real_freopen_t)dlsym(RTLD_NEXT, "freopen64");
    if (!real_freopen64)
      real_freopen64 = (real_freopen_t)dlsym(RTLD_NEXT, "freopen");
  }
  if (!path)
    return real_freopen64(path, mode, stream);
  return handle_fopen_common(NULL, real_freopen64, path, mode, stream);
}

int rename(const char *oldpath, const char *newpath) {
  if (!real_rename)
    real_rename = (real_rename_t)dlsym(RTLD_NEXT, "rename");
  char *old_rw = intercept_path(oldpath);
  char *new_rw = intercept_path(newpath);
  if (old_rw || new_rw) {
    if (new_rw)
      ensure_parent_dir(new_rw);
    int ret = real_rename(old_rw ? old_rw : oldpath, new_rw ? new_rw : newpath);
    gmm_log("rename %s -> %s  (%s -> %s)", oldpath, newpath,
            old_rw ? old_rw : oldpath, new_rw ? new_rw : newpath);
    free(old_rw);
    free(new_rw);
    return ret;
  }
  return real_rename(oldpath, newpath);
}

int renameat(int olddirfd, const char *oldpath, int newdirfd,
             const char *newpath) {
  if (!real_renameat)
    real_renameat = (real_renameat_t)dlsym(RTLD_NEXT, "renameat");
  if (olddirfd != AT_FDCWD || newdirfd != AT_FDCWD)
    return real_renameat(olddirfd, oldpath, newdirfd, newpath);
  char *old_rw = intercept_path(oldpath);
  char *new_rw = intercept_path(newpath);
  if (old_rw || new_rw) {
    if (new_rw)
      ensure_parent_dir(new_rw);
    int ret = real_renameat(AT_FDCWD, old_rw ? old_rw : oldpath, AT_FDCWD,
                            new_rw ? new_rw : newpath);
    gmm_log("renameat %s -> %s", oldpath, newpath);
    free(old_rw);
    free(new_rw);
    return ret;
  }
  return real_renameat(AT_FDCWD, oldpath, AT_FDCWD, newpath);
}

int unlink(const char *path) {
  if (!real_unlink)
    real_unlink = (real_unlink_t)dlsym(RTLD_NEXT, "unlink");
  char *rw = intercept_path(path);
  if (rw) {
    int ret = real_unlink(rw);
    gmm_log("unlink %s -> %s (ret=%d)", path, rw, ret);
    free(rw);
    return ret;
  }
  return real_unlink(path);
}

int unlinkat(int dirfd, const char *path, int flags) {
  if (!real_unlinkat)
    real_unlinkat = (real_unlinkat_t)dlsym(RTLD_NEXT, "unlinkat");
  if (dirfd != AT_FDCWD)
    return real_unlinkat(dirfd, path, flags);
  char *rw = intercept_path(path);
  if (rw) {
    int ret = real_unlinkat(AT_FDCWD, rw, flags);
    gmm_log("unlinkat %s -> %s (ret=%d)", path, rw, ret);
    free(rw);
    return ret;
  }
  return real_unlinkat(AT_FDCWD, path, flags);
}

int mkdir(const char *path, mode_t mode) {
  if (!real_mkdir)
    real_mkdir = (real_mkdir_t)dlsym(RTLD_NEXT, "mkdir");
  char *rw = intercept_path(path);
  if (rw) {
    ensure_parent_dir(rw);
    int ret = real_mkdir(rw, mode);
    gmm_log("mkdir %s -> %s (ret=%d)", path, rw, ret);
    free(rw);
    return ret;
  }
  return real_mkdir(path, mode);
}

int mkdirat(int dirfd, const char *path, mode_t mode) {
  if (!real_mkdirat)
    real_mkdirat = (real_mkdirat_t)dlsym(RTLD_NEXT, "mkdirat");
  if (dirfd != AT_FDCWD)
    return real_mkdirat(dirfd, path, mode);
  char *rw = intercept_path(path);
  if (rw) {
    ensure_parent_dir(rw);
    int ret = real_mkdirat(AT_FDCWD, rw, mode);
    gmm_log("mkdirat %s -> %s (ret=%d)", path, rw, ret);
    free(rw);
    return ret;
  }
  return real_mkdirat(AT_FDCWD, path, mode);
}

int rmdir(const char *path) {
  if (!real_rmdir)
    real_rmdir = (real_rmdir_t)dlsym(RTLD_NEXT, "rmdir");
  char *rw = intercept_path(path);
  if (rw) {
    int ret = real_rmdir(rw);
    gmm_log("rmdir %s -> %s (ret=%d)", path, rw, ret);
    free(rw);
    return ret;
  }
  return real_rmdir(path);
}

int truncate(const char *path, off_t length) {
  if (!real_truncate)
    real_truncate = (real_truncate_t)dlsym(RTLD_NEXT, "truncate");
  char *rw = intercept_path(path);
  if (rw) {
    if (prepare_write(path, rw, 0) != 0) {
      free(rw);
      return -1;
    }
    gmm_recursing++;
    int ret = real_truncate(rw, length);
    gmm_recursing--;
    gmm_log("truncate %s -> %s (ret=%d)", path, rw, ret);
    free(rw);
    return ret;
  }
  return real_truncate(path, length);
}

int truncate64(const char *path, off64_t length) {
  if (!real_truncate64) {
    real_truncate64 = (real_truncate64_t)dlsym(RTLD_NEXT, "truncate64");
    if (!real_truncate64)
      return truncate(path, (off_t)length);
  }
  char *rw = intercept_path(path);
  if (rw) {
    if (prepare_write(path, rw, 0) != 0) {
      free(rw);
      return -1;
    }
    gmm_recursing++;
    int ret = real_truncate64(rw, length);
    gmm_recursing--;
    gmm_log("truncate64 %s -> %s (ret=%d)", path, rw, ret);
    free(rw);
    return ret;
  }
  return real_truncate64(path, length);
}

int symlink(const char *target, const char *linkpath) {
  if (!real_symlink)
    real_symlink = (real_symlink_t)dlsym(RTLD_NEXT, "symlink");
  char *rw = intercept_path(linkpath);
  if (rw) {
    ensure_parent_dir(rw);
    int ret = real_symlink(target, rw);
    gmm_log("symlink %s -> %s  (target=%s)", linkpath, rw, target);
    free(rw);
    return ret;
  }
  return real_symlink(target, linkpath);
}

int symlinkat(const char *target, int newdirfd, const char *linkpath) {
  if (!real_symlinkat)
    real_symlinkat = (real_symlinkat_t)dlsym(RTLD_NEXT, "symlinkat");
  if (newdirfd != AT_FDCWD)
    return real_symlinkat(target, newdirfd, linkpath);
  char *rw = intercept_path(linkpath);
  if (rw) {
    ensure_parent_dir(rw);
    int ret = real_symlinkat(target, AT_FDCWD, rw);
    gmm_log("symlinkat %s -> %s  (target=%s)", linkpath, rw, target);
    free(rw);
    return ret;
  }
  return real_symlinkat(target, AT_FDCWD, linkpath);
}

int link(const char *oldpath, const char *newpath) {
  if (!real_link)
    real_link = (real_link_t)dlsym(RTLD_NEXT, "link");
  char *new_rw = intercept_path(newpath);
  if (new_rw) {
    ensure_parent_dir(new_rw);
    int ret = real_link(oldpath, new_rw);
    gmm_log("link %s -> %s  (target=%s)", newpath, new_rw, oldpath);
    free(new_rw);
    return ret;
  }
  return real_link(oldpath, newpath);
}

int linkat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath,
           int flags) {
  if (!real_linkat)
    real_linkat = (real_linkat_t)dlsym(RTLD_NEXT, "linkat");
  if (olddirfd != AT_FDCWD || newdirfd != AT_FDCWD)
    return real_linkat(olddirfd, oldpath, newdirfd, newpath, flags);
  char *new_rw = intercept_path(newpath);
  if (new_rw) {
    ensure_parent_dir(new_rw);
    int ret = real_linkat(AT_FDCWD, oldpath, AT_FDCWD, new_rw, flags);
    gmm_log("linkat %s -> %s  (target=%s)", newpath, new_rw, oldpath);
    free(new_rw);
    return ret;
  }
  return real_linkat(AT_FDCWD, oldpath, AT_FDCWD, newpath, flags);
}

int mknod(const char *path, mode_t mode, dev_t dev) {
  if (!real_mknod)
    real_mknod = (real_mknod_t)dlsym(RTLD_NEXT, "mknod");
  char *rw = intercept_path(path);
  if (rw) {
    ensure_parent_dir(rw);
    int ret = real_mknod(rw, mode, dev);
    gmm_log("mknod %s -> %s (ret=%d)", path, rw, ret);
    free(rw);
    return ret;
  }
  return real_mknod(path, mode, dev);
}

int mknodat(int dirfd, const char *path, mode_t mode, dev_t dev) {
  if (!real_mknodat)
    real_mknodat = (real_mknodat_t)dlsym(RTLD_NEXT, "mknodat");
  if (dirfd != AT_FDCWD)
    return real_mknodat(dirfd, path, mode, dev);
  char *rw = intercept_path(path);
  if (rw) {
    ensure_parent_dir(rw);
    int ret = real_mknodat(AT_FDCWD, rw, mode, dev);
    gmm_log("mknodat %s -> %s (ret=%d)", path, rw, ret);
    free(rw);
    return ret;
  }
  return real_mknodat(AT_FDCWD, path, mode, dev);
}

int stat(const char *path, struct stat *buf) {
  ensure_real_stat();
  char *rw = intercept_path(path);
  if (!rw)
    return real_stat(path, buf);
  gmm_recursing++;
  int ret = real_stat(rw, buf);
  gmm_recursing--;
  int saved = errno;
  free(rw);
  if (ret == 0 || saved != ENOENT) {
    errno = ret == 0 ? 0 : saved;
    return ret;
  }
  gmm_recursing++;
  ret = real_stat(path, buf);
  gmm_recursing--;
  return ret;
}

int lstat(const char *path, struct stat *buf) {
  if (!real_lstat)
    real_lstat = (real_stat_t)dlsym(RTLD_NEXT, "lstat");
  char *rw = intercept_path(path);
  if (!rw)
    return real_lstat(path, buf);
  gmm_recursing++;
  int ret = real_lstat(rw, buf);
  gmm_recursing--;
  int saved = errno;
  free(rw);
  if (ret == 0 || saved != ENOENT) {
    errno = ret == 0 ? 0 : saved;
    return ret;
  }
  gmm_recursing++;
  ret = real_lstat(path, buf);
  gmm_recursing--;
  return ret;
}

int stat64(const char *path, struct stat64 *buf) {
  if (!real_stat64)
    real_stat64 = (real_stat64_t)dlsym(RTLD_NEXT, "stat64");
  char *rw = intercept_path(path);
  if (!rw)
    return real_stat64(path, buf);
  gmm_recursing++;
  int ret = real_stat64(rw, buf);
  gmm_recursing--;
  int saved = errno;
  free(rw);
  if (ret == 0 || saved != ENOENT) {
    errno = ret == 0 ? 0 : saved;
    return ret;
  }
  gmm_recursing++;
  ret = real_stat64(path, buf);
  gmm_recursing--;
  return ret;
}

int lstat64(const char *path, struct stat64 *buf) {
  if (!real_lstat64)
    real_lstat64 = (real_stat64_t)dlsym(RTLD_NEXT, "lstat64");
  char *rw = intercept_path(path);
  if (!rw)
    return real_lstat64(path, buf);
  gmm_recursing++;
  int ret = real_lstat64(rw, buf);
  gmm_recursing--;
  int saved = errno;
  free(rw);
  if (ret == 0 || saved != ENOENT) {
    errno = ret == 0 ? 0 : saved;
    return ret;
  }
  gmm_recursing++;
  ret = real_lstat64(path, buf);
  gmm_recursing--;
  return ret;
}

int fstatat(int dirfd, const char *path, struct stat *buf, int flags) {
  if (!real_fstatat)
    real_fstatat = (real_fstatat_t)dlsym(RTLD_NEXT, "fstatat");
  if (dirfd != AT_FDCWD || (flags & AT_EMPTY_PATH))
    return real_fstatat(dirfd, path, buf, flags);
  char *rw = intercept_path(path);
  if (!rw)
    return real_fstatat(dirfd, path, buf, flags);
  gmm_recursing++;
  int ret = real_fstatat(AT_FDCWD, rw, buf, flags);
  gmm_recursing--;
  int saved = errno;
  free(rw);
  if (ret == 0 || saved != ENOENT) {
    errno = ret == 0 ? 0 : saved;
    return ret;
  }
  gmm_recursing++;
  ret = real_fstatat(AT_FDCWD, path, buf, flags);
  gmm_recursing--;
  return ret;
}

int fstatat64(int dirfd, const char *path, struct stat64 *buf, int flags) {
  if (!real_fstatat64)
    real_fstatat64 = (real_fstatat64_t)dlsym(RTLD_NEXT, "fstatat64");
  if (dirfd != AT_FDCWD || (flags & AT_EMPTY_PATH))
    return real_fstatat64(dirfd, path, buf, flags);
  char *rw = intercept_path(path);
  if (!rw)
    return real_fstatat64(dirfd, path, buf, flags);
  gmm_recursing++;
  int ret = real_fstatat64(AT_FDCWD, rw, buf, flags);
  gmm_recursing--;
  int saved = errno;
  free(rw);
  if (ret == 0 || saved != ENOENT) {
    errno = ret == 0 ? 0 : saved;
    return ret;
  }
  gmm_recursing++;
  ret = real_fstatat64(AT_FDCWD, path, buf, flags);
  gmm_recursing--;
  return ret;
}

int statx(int dirfd, const char *path, int flags, unsigned int mask,
          struct statx *buf) {
  if (!real_statx)
    real_statx = (real_statx_t)dlsym(RTLD_NEXT, "statx");
  if (dirfd != AT_FDCWD || (flags & AT_EMPTY_PATH))
    return real_statx(dirfd, path, flags, mask, buf);
  char *rw = intercept_path(path);
  if (!rw)
    return real_statx(dirfd, path, flags, mask, buf);
  gmm_recursing++;
  int ret = real_statx(AT_FDCWD, rw, flags, mask, buf);
  gmm_recursing--;
  int saved = errno;
  free(rw);
  if (ret == 0 || saved != ENOENT) {
    errno = ret == 0 ? 0 : saved;
    return ret;
  }
  gmm_recursing++;
  ret = real_statx(AT_FDCWD, path, flags, mask, buf);
  gmm_recursing--;
  return ret;
}

int access(const char *path, int mode) {
  if (!real_access)
    real_access = (real_access_t)dlsym(RTLD_NEXT, "access");
  char *rw = intercept_path(path);
  if (!rw)
    return real_access(path, mode);
  gmm_recursing++;
  int ret = real_access(rw, mode);
  gmm_recursing--;
  int saved = errno;
  free(rw);
  if (ret == 0 || saved != ENOENT) {
    errno = ret == 0 ? 0 : saved;
    return ret;
  }
  gmm_recursing++;
  ret = real_access(path, mode);
  gmm_recursing--;
  return ret;
}

int faccessat(int dirfd, const char *path, int mode, int flags) {
  if (!real_faccessat)
    real_faccessat = (real_faccessat_t)dlsym(RTLD_NEXT, "faccessat");
  if (dirfd != AT_FDCWD)
    return real_faccessat(dirfd, path, mode, flags);
  char *rw = intercept_path(path);
  if (!rw)
    return real_faccessat(dirfd, path, mode, flags);
  gmm_recursing++;
  int ret = real_faccessat(AT_FDCWD, rw, mode, flags);
  gmm_recursing--;
  int saved = errno;
  free(rw);
  if (ret == 0 || saved != ENOENT) {
    errno = ret == 0 ? 0 : saved;
    return ret;
  }
  gmm_recursing++;
  ret = real_faccessat(AT_FDCWD, path, mode, flags);
  gmm_recursing--;
  return ret;
}

ssize_t readlink(const char *path, char *buf, size_t bufsiz) {
  if (!real_readlink)
    real_readlink = (real_readlink_t)dlsym(RTLD_NEXT, "readlink");
  char *rw = intercept_path(path);
  if (!rw)
    return real_readlink(path, buf, bufsiz);
  gmm_recursing++;
  ssize_t ret = real_readlink(rw, buf, bufsiz);
  gmm_recursing--;
  int saved = errno;
  free(rw);
  if (ret >= 0 || saved != ENOENT) {
    errno = ret >= 0 ? 0 : saved;
    return ret;
  }
  gmm_recursing++;
  ret = real_readlink(path, buf, bufsiz);
  gmm_recursing--;
  return ret;
}

ssize_t readlinkat(int dirfd, const char *path, char *buf, size_t bufsiz) {
  if (!real_readlinkat)
    real_readlinkat = (real_readlinkat_t)dlsym(RTLD_NEXT, "readlinkat");
  if (dirfd != AT_FDCWD)
    return real_readlinkat(dirfd, path, buf, bufsiz);
  char *rw = intercept_path(path);
  if (!rw)
    return real_readlinkat(dirfd, path, buf, bufsiz);
  gmm_recursing++;
  ssize_t ret = real_readlinkat(AT_FDCWD, rw, buf, bufsiz);
  gmm_recursing--;
  int saved = errno;
  free(rw);
  if (ret >= 0 || saved != ENOENT) {
    errno = ret >= 0 ? 0 : saved;
    return ret;
  }
  gmm_recursing++;
  ret = real_readlinkat(AT_FDCWD, path, buf, bufsiz);
  gmm_recursing--;
  return ret;
}

int chmod(const char *path, mode_t mode) {
  if (!real_chmod)
    real_chmod = (real_chmod_t)dlsym(RTLD_NEXT, "chmod");
  char *rw = intercept_path(path);
  if (!rw)
    return real_chmod(path, mode);
  if (prepare_write(path, rw, 0) != 0) {
    free(rw);
    return -1;
  }
  gmm_recursing++;
  int ret = real_chmod(rw, mode);
  gmm_recursing--;
  free(rw);
  return ret;
}

int fchmodat(int dirfd, const char *path, mode_t mode, int flags) {
  if (!real_fchmodat)
    real_fchmodat = (real_fchmodat_t)dlsym(RTLD_NEXT, "fchmodat");
  if (dirfd != AT_FDCWD)
    return real_fchmodat(dirfd, path, mode, flags);
  char *rw = intercept_path(path);
  if (!rw)
    return real_fchmodat(dirfd, path, mode, flags);
  if (prepare_write(path, rw, 0) != 0) {
    free(rw);
    return -1;
  }
  gmm_recursing++;
  int ret = real_fchmodat(AT_FDCWD, rw, mode, flags);
  gmm_recursing--;
  free(rw);
  return ret;
}

int utimensat(int dirfd, const char *path, const struct timespec times[2],
              int flags) {
  if (!real_utimensat)
    real_utimensat = (real_utimensat_t)dlsym(RTLD_NEXT, "utimensat");
  if (dirfd != AT_FDCWD || !path)
    return real_utimensat(dirfd, path, times, flags);
  char *rw = intercept_path(path);
  if (!rw)
    return real_utimensat(dirfd, path, times, flags);
  if (prepare_write(path, rw, 0) != 0) {
    free(rw);
    return -1;
  }
  gmm_recursing++;
  int ret = real_utimensat(AT_FDCWD, rw, times, flags);
  gmm_recursing--;
  free(rw);
  return ret;
}

/* Note: opendir does not merge directory streams across game_dir and
 * overwrite_dir; when a directory exists only in overwrite_dir (newly created
 * by the child), we fall back to overwrite_dir on ENOENT from game_dir. */
DIR *opendir(const char *path) {
  if (!real_opendir)
    real_opendir = (real_opendir_t)dlsym(RTLD_NEXT, "opendir");
  char *rw = intercept_path(path);
  if (!rw)
    return real_opendir(path);
  gmm_recursing++;
  DIR *d = real_opendir(path);
  gmm_recursing--;
  if (d || errno != ENOENT) {
    free(rw);
    return d;
  }
  gmm_recursing++;
  d = real_opendir(rw);
  gmm_recursing--;
  free(rw);
  return d;
}
