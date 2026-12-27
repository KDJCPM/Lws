/* Temporary stub until the DRM/KMS backend lands (replaced by drmtwo). */
#include "backend.h"
#include "lws.h"
#include <stdio.h>
#include <string.h>

bool lws_drm_backend_open(struct lws_backend *backend,
                          const struct lws_config *config) {
  (void)config;
  if (backend)
    memset(backend, 0, sizeof(*backend));
  fprintf(stderr, "lws: drm: backend not built yet\n");
  return false;
}
