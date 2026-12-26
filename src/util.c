/* Small portable helpers shared by the launcher, compositor and tests.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "lws.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static bool verbose;

void lws_log_set_verbose(bool on) { verbose = on; }

void lws_log(const struct lws *lws, const char *fmt, ...) {
  (void)lws;
  const int64_t ms = lws_now_ms();
  fprintf(stderr, "[lws %lld.%03d] ", (long long)(ms / 1000), (int)(ms % 1000));
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  fflush(stderr);
  (void)verbose;
}

int64_t lws_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

char *lws_strdup(const char *s) {
  if (!s)
    return NULL;
  const size_t n = strlen(s) + 1;
  char *copy = malloc(n);
  if (copy)
    memcpy(copy, s, n);
  return copy;
}

char *lws_strdup_printf(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  va_list copy;
  va_copy(copy, ap);
  const int n = vsnprintf(NULL, 0, fmt, copy);
  va_end(copy);
  if (n < 0) {
    va_end(ap);
    return NULL;
  }
  char *out = malloc((size_t)n + 1);
  if (out)
    vsnprintf(out, (size_t)n + 1, fmt, ap);
  va_end(ap);
  return out;
}

void lws_unlink_quiet(const char *path) {
  if (path && *path)
    unlink(path);
}

bool lws_mkdir_p(const char *path, int mode) {
  if (!path || !*path)
    return false;
  char *copy = lws_strdup(path);
  if (!copy)
    return false;
  size_t n = strlen(copy);
  while (n > 1 && copy[n - 1] == '/')
    copy[--n] = '\0';
  for (char *p = copy + 1; *p; p++) {
    if (*p != '/')
      continue;
    *p = '\0';
    if (mkdir(copy, (mode_t)mode) < 0 && errno != EEXIST) {
      free(copy);
      return false;
    }
    *p = '/';
  }
  if (mkdir(copy, (mode_t)mode) < 0 && errno != EEXIST) {
    free(copy);
    return false;
  }
  free(copy);
  return true;
}

int lws_bind_unix(const char *path) {
  struct sockaddr_un addr;
  if (!path || strlen(path) >= sizeof(addr.sun_path)) {
    errno = ENAMETOOLONG;
    return -1;
  }
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strcpy(addr.sun_path, path);
  unlink(path);
  const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return -1;
  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
      listen(fd, 64) < 0) {
    const int saved = errno;
    close(fd);
    unlink(path);
    errno = saved;
    return -1;
  }
  return fd;
}

int lws_bind_wayland(const char *runtime_dir, const char *name,
                     char **path_out) {
  if (!name || !*name) {
    errno = EINVAL;
    return -1;
  }
  char *path = strchr(name, '/') ? lws_strdup(name)
                                 : lws_strdup_printf("%s/%s", runtime_dir, name);
  if (!path)
    return -1;
  const int fd = lws_bind_unix(path);
  if (fd < 0) {
    free(path);
    return -1;
  }
  /* Zygone shares its socket with a container, so the socket is world
   * writable. The runtime directory is the gate. */
  chmod(path, 0666);
  if (path_out)
    *path_out = path;
  else
    free(path);
  return fd;
}

int lws_bind_control(const char *path) {
  if (!path || !*path) {
    errno = EINVAL;
    return -1;
  }
  const int fd = lws_bind_unix(path);
  if (fd < 0)
    return -1;
  /* Automation can inject keys and close windows; keep it to the owner. */
  chmod(path, 0600);
  return fd;
}

int lws_make_runtime_dir(const char *preferred, char **path_out) {
  /* Android's launcher always passes /data/local/lws explicitly for the
   * default output. Headless builds (including the ARM64 binary run on a Linux
   * host or under qemu) fall back to a per-user /tmp directory, which works
   * without root. */
  char temp[64];
  snprintf(temp, sizeof(temp), "/tmp/lws-%u", (unsigned)getuid());
  const char *fallback = temp;
  const char *dir = preferred;
  if (!dir || !*dir)
    dir = getenv("XDG_RUNTIME_DIR");
  if (!dir || !*dir)
    dir = fallback;
  if (!lws_mkdir_p(dir, 0755)) {
    fprintf(stderr, "lws: cannot create runtime directory %s: %s\n", dir,
            strerror(errno));
    return -1;
  }
  if (path_out) {
    *path_out = lws_strdup(dir);
    if (!*path_out)
      return -1;
  }
  return 0;
}
