/* The Android screen helper packed into the single executable.
 * Copyright (C) 2026 KDJCPM and contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The launcher unpacks lws.jar and liblws.so into /data/local/lws on every
 * start, so that after the first copy only output/lws has to be pushed to the
 * phone. The files are rewritten atomically: a crashed unpack leaves the
 * previous complete copy in place, and a running screen helper keeps its
 * already-open mapping after the new files are renamed over the old ones.
 */
#include "lws.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef LWS_JAR
#define LWS_JAR "output/lws.jar"
#endif
#ifndef LWS_LIB
#define LWS_LIB "output/android64/liblws.so"
#endif

#define PACK(name, path)                                                       \
  __asm__(".section .rodata\n.balign 16\n.global " #name "\n" #name            \
          ":\n.incbin \"" path "\"\n.global " #name "_end\n" #name             \
          "_end:\n.previous\n");                                               \
  extern const unsigned char name[], name##_end[]

PACK(payload_jar, LWS_JAR);
PACK(payload_lib, LWS_LIB);

/* Writes data to dir/name without ever exposing a partial file under the final
 * name. The temp file lives in the same directory so rename() is atomic. */
static bool write_payload(const char *dir, const char *name,
                          const unsigned char *data, size_t size, mode_t mode) {
  /* The pid keeps two launchers started at once from writing into the same
   * temp file; the final rename is atomic either way. */
  char *temp = lws_strdup_printf("%s/.%s.%d.tmp", dir, name, (int)getpid());
  char *final = lws_strdup_printf("%s/%s", dir, name);
  bool ok = false;
  if (!temp || !final) {
    fprintf(stderr, "lws: payload: out of memory\n");
    goto out;
  }
  const int fd =
      open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0) {
    fprintf(stderr, "lws: payload: cannot write %s: %s\n", temp,
            strerror(errno));
    goto out;
  }
  size_t done = 0;
  while (done < size) {
    const ssize_t n = write(fd, data + done, size - done);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      fprintf(stderr, "lws: payload: cannot write %s: %s\n", temp,
              strerror(errno));
      close(fd);
      unlink(temp);
      goto out;
    }
    if (n == 0) {
      fprintf(stderr, "lws: payload: short write to %s\n", temp);
      close(fd);
      unlink(temp);
      goto out;
    }
    done += (size_t)n;
  }
  if (fchmod(fd, mode) < 0) {
    fprintf(stderr, "lws: payload: cannot set mode on %s: %s\n", temp,
            strerror(errno));
    close(fd);
    unlink(temp);
    goto out;
  }
  if (close(fd) < 0) {
    fprintf(stderr, "lws: payload: cannot close %s: %s\n", temp,
            strerror(errno));
    unlink(temp);
    goto out;
  }
  /* The helper runs as uid 1000 (system), not root. */
  if (rename(temp, final) < 0) {
    fprintf(stderr, "lws: payload: cannot move %s to %s: %s\n", temp, final,
            strerror(errno));
    unlink(temp);
    goto out;
  }
  ok = true;
out:
  free(temp);
  free(final);
  return ok;
}

bool lws_payload_unpack(const char *dir, char **jar_out, char **lib_out) {
  if (jar_out)
    *jar_out = NULL;
  if (lib_out)
    *lib_out = NULL;
  if (!dir || !*dir) {
    fprintf(stderr, "lws: payload: no directory\n");
    return false;
  }
  if (!lws_mkdir_p(dir, 0755)) {
    fprintf(stderr, "lws: payload: cannot create %s: %s\n", dir,
            strerror(errno));
    return false;
  }
  /* A pre-existing directory might have been created with a restrictiver
   * mode; the system-uid helper has to be able to read and execute there. */
  if (chmod(dir, 0755) < 0 && errno != EPERM)
    fprintf(stderr, "lws: payload: warning: cannot chmod %s: %s\n", dir,
            strerror(errno));
  if (!write_payload(dir, "lws.jar", payload_jar,
                     (size_t)(payload_jar_end - payload_jar), 0444) ||
      !write_payload(dir, "liblws.so", payload_lib,
                     (size_t)(payload_lib_end - payload_lib), 0555))
    return false;
  char *jar = lws_strdup_printf("%s/lws.jar", dir);
  char *lib = lws_strdup_printf("%s/liblws.so", dir);
  if (!jar || !lib) {
    fprintf(stderr, "lws: payload: out of memory\n");
    free(jar);
    free(lib);
    return false;
  }
  if (jar_out)
    *jar_out = jar;
  else
    free(jar);
  if (lib_out)
    *lib_out = lib;
  else
    free(lib);
  return true;
}
