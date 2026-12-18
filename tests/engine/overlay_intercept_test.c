#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *expected_syms[] = {
    "open",       "open64",   "openat",   "openat64",   "creat",
    "creat64",    "fopen",    "fopen64",  "freopen",    "freopen64",
    "rename",     "renameat", "unlink",   "unlinkat",   "mkdir",
    "mkdirat",    "rmdir",    "truncate", "truncate64", "symlink",
    "symlinkat",  "link",     "linkat",   "mknod",      "mknodat",
    "stat",       "lstat",    "stat64",   "lstat64",    "fstatat",
    "fstatat64",  "statx",    "access",   "faccessat",  "readlink",
    "readlinkat", "chmod",    "fchmodat", "utimensat",  "opendir",
    NULL};

static int run_child_probe(const char *game_dir, const char *ow_dir) {
  char orig_file[512];
  char new_file[512];
  char trunc_file[512];
  char eacces_file[512];
  snprintf(orig_file, sizeof(orig_file), "%s/base.txt", game_dir);
  snprintf(new_file, sizeof(new_file), "%s/sub/written.txt", game_dir);
  snprintf(trunc_file, sizeof(trunc_file), "%s/trunc.txt", game_dir);
  snprintf(eacces_file, sizeof(eacces_file), "%s/locked.txt", game_dir);

  /* 1. Write via fopen -> lands in overwrite, visible to stat/access/fopen. */
  FILE *fp = fopen(new_file, "w");
  if (!fp) {
    fprintf(stderr, "child: fopen write failed: %s\n", strerror(errno));
    return 1;
  }
  fputs("hello-shim", fp);
  fclose(fp);

  struct stat st;
  if (stat(new_file, &st) != 0 || st.st_size != 10) {
    fprintf(stderr, "child: stat on redirected file failed\n");
    return 2;
  }
  if (access(new_file, R_OK) != 0) {
    fprintf(stderr, "child: access on redirected file failed\n");
    return 3;
  }

  /* 2. truncate copies up from game_dir without touching original. */
  if (truncate(trunc_file, 3) != 0) {
    fprintf(stderr, "child: truncate failed: %s\n", strerror(errno));
    return 4;
  }

  /* 3. Non-ENOENT error (EACCES) in overwrite must NOT fall back to original.
   */
  if (geteuid() != 0) {
    int fd = open(eacces_file, O_RDONLY);
    if (fd >= 0) {
      close(fd);
      fprintf(stderr,
              "child: EACCES overwrite unexpectedly fell back to original\n");
      return 5;
    }
    if (errno != EACCES) {
      fprintf(stderr, "child: expected EACCES, got %d (%s)\n", errno,
              strerror(errno));
      return 6;
    }
  }

  (void)ow_dir;
  return 0;
}

int main(int argc, char **argv) {
  if (argc == 4 && strcmp(argv[1], "--child-probe") == 0) {
    return run_child_probe(argv[2], argv[3]);
  }

  setenv("GMM_GAME_DIR", "/tmp/gmm_test_game", 1);
  setenv("GMM_OVERWRITE_DIR", "/tmp/gmm_test_overwrite", 1);

  void *so = dlopen(GMM_INTERCEPT_SO, RTLD_NOW);
  if (!so) {
    fprintf(stderr, "FAIL: dlopen failed: %s\n", dlerror());
    return 1;
  }

  int count = 0;
  int failures = 0;
  for (int i = 0; expected_syms[i]; i++) {
    count++;
    void *sym = dlsym(so, expected_syms[i]);
    if (!sym) {
      fprintf(stderr, "FAIL: missing symbol '%s': %s\n", expected_syms[i],
              dlerror());
      failures++;
    }
  }

  dlclose(so);

  if (failures > 0) {
    fprintf(stderr, "FAIL: %d symbol(s) missing\n", failures);
    return 1;
  }

  /* Behavioral probe in an LD_PRELOAD'd child process. */
  char tmpl[] = "/tmp/gmm_intercept_probe_XXXXXX";
  char *root = mkdtemp(tmpl);
  if (!root) {
    perror("mkdtemp");
    return 1;
  }
  char game_dir[512];
  char ow_dir[512];
  snprintf(game_dir, sizeof(game_dir), "%s/game", root);
  snprintf(ow_dir, sizeof(ow_dir), "%s/ow", root);
  mkdir(game_dir, 0755);
  mkdir(ow_dir, 0755);

  char path[512];
  snprintf(path, sizeof(path), "%s/trunc.txt", game_dir);
  FILE *f = fopen(path, "w");
  if (!f)
    return 1;
  fputs("123456", f);
  fclose(f);

  snprintf(path, sizeof(path), "%s/locked.txt", game_dir);
  f = fopen(path, "w");
  if (!f)
    return 1;
  fputs("orig", f);
  fclose(f);

  snprintf(path, sizeof(path), "%s/locked.txt", ow_dir);
  f = fopen(path, "w");
  if (!f)
    return 1;
  fputs("ow", f);
  fclose(f);
  chmod(path, 0000);

  pid_t pid = fork();
  if (pid == 0) {
    setenv("GMM_GAME_DIR", game_dir, 1);
    setenv("GMM_OVERWRITE_DIR", ow_dir, 1);
    setenv("LD_PRELOAD", GMM_INTERCEPT_SO, 1);
    execl(argv[0], argv[0], "--child-probe", game_dir, ow_dir, NULL);
    _exit(127);
  }
  int status = 0;
  if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
      WEXITSTATUS(status) != 0) {
    fprintf(stderr, "FAIL: child behavioral probe failed (status=%d)\n",
            status);
    return 1;
  }

  /* Verify game_dir/sub/written.txt was NOT created, ow_dir/sub/written.txt
   * WAS. */
  snprintf(path, sizeof(path), "%s/sub/written.txt", game_dir);
  if (access(path, F_OK) == 0) {
    fprintf(stderr, "FAIL: written.txt leaked into game_dir\n");
    return 1;
  }
  snprintf(path, sizeof(path), "%s/sub/written.txt", ow_dir);
  if (access(path, F_OK) != 0) {
    fprintf(stderr, "FAIL: written.txt missing from overwrite_dir\n");
    return 1;
  }
  /* Verify game_dir/trunc.txt stayed 6 bytes while ow_dir/trunc.txt became 3.
   */
  struct stat st;
  snprintf(path, sizeof(path), "%s/trunc.txt", game_dir);
  if (stat(path, &st) != 0 || st.st_size != 6) {
    fprintf(stderr, "FAIL: game_dir/trunc.txt was modified\n");
    return 1;
  }
  snprintf(path, sizeof(path), "%s/trunc.txt", ow_dir);
  if (stat(path, &st) != 0 || st.st_size != 3) {
    fprintf(stderr, "FAIL: ow_dir/trunc.txt was not truncated\n");
    return 1;
  }

  /* Cleanup */
  snprintf(path, sizeof(path), "%s/locked.txt", ow_dir);
  chmod(path, 0644);
  unlink(path);
  snprintf(path, sizeof(path), "%s/trunc.txt", ow_dir);
  unlink(path);
  snprintf(path, sizeof(path), "%s/sub/written.txt", ow_dir);
  unlink(path);
  snprintf(path, sizeof(path), "%s/sub", ow_dir);
  rmdir(path);
  rmdir(ow_dir);
  snprintf(path, sizeof(path), "%s/locked.txt", game_dir);
  unlink(path);
  snprintf(path, sizeof(path), "%s/trunc.txt", game_dir);
  unlink(path);
  rmdir(game_dir);
  rmdir(root);

  printf("PASS: all %d symbols resolved + behavioral probe succeeded\n", count);
  return 0;
}
