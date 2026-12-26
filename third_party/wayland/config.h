/* Minimal config.h for the vendored Wayland 1.23.1 server, matching what
 * meson would find on Linux with glibc or musl and on Android 10+. */
#define PACKAGE "wayland"
#define PACKAGE_VERSION "1.23.1"
#define HAVE_SYS_PRCTL_H 1
#define HAVE_ACCEPT4 1
#define HAVE_MKOSTEMP 1
#define HAVE_POSIX_FALLOCATE 1
#define HAVE_PRCTL 1
#define HAVE_MEMFD_CREATE 1
#define HAVE_MREMAP 1
#define HAVE_STRNDUP 1
