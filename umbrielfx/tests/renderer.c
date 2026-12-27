#include "render/egl.h"
#include "render/fx_renderer/fx_renderer.h"
#include "umbrielfx/render/fx_renderer/fx_renderer.h"

#include <dirent.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <xf86drm.h>

#define CREATE_CYCLES 8

static bool same_drm_device(int first_fd, int second_fd) {
  drmDevice* first = NULL;
  drmDevice* second = NULL;
  bool same = drmGetDevice2(first_fd, 0, &first) == 0
      && drmGetDevice2(second_fd, 0, &second) == 0
      && drmDevicesEqual(first, second);
  drmFreeDevice(&first);
  drmFreeDevice(&second);
  return same;
}

static int count_open_fds(void) {
  DIR* directory = opendir("/proc/self/fd");
  if (directory == NULL) {
    return -1;
  }

  int count = 0;
  struct dirent* entry;
  while ((entry = readdir(directory)) != NULL) {
    if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
      count++;
    }
  }
  closedir(directory);
  return count;
}

static void print_open_fds(void) {
  DIR* directory = opendir("/proc/self/fd");
  if (directory == NULL) {
    return;
  }
  struct dirent* entry;
  while ((entry = readdir(directory)) != NULL) {
    if (entry->d_name[0] == '.') {
      continue;
    }
    char target[256];
    ssize_t length = readlinkat(dirfd(directory), entry->d_name, target, sizeof(target) - 1);
    if (length >= 0) {
      target[length] = '\0';
      fprintf(stderr, "  fd %s: %s\n", entry->d_name, target);
    }
  }
  closedir(directory);
}

static struct wlr_renderer* create_owned_renderer(int drm_fd) {
  (void)drm_fd;
  return fx_renderer_create(NULL);
}

static bool renderer_matches(struct wlr_renderer* renderer, int drm_fd) {
  int renderer_fd = wlr_renderer_get_drm_fd(renderer);
  int flags = fcntl(renderer_fd, F_GETFD);
  return flags >= 0
      && (flags & FD_CLOEXEC)
      && drmGetNodeTypeFromFd(renderer_fd) == DRM_NODE_RENDER
      && same_drm_device(drm_fd, renderer_fd);
}

static bool lease_is_private(int drm_fd, int gbm_fd, int public_fd) {
  int fd_flags = fcntl(gbm_fd, F_GETFD);
  int flags = fcntl(drm_fd, F_GETFL);
  int public_flags = fcntl(public_fd, F_GETFL);
  if (gbm_fd == drm_fd
      || fd_flags < 0
      || !(fd_flags & FD_CLOEXEC)
      || flags < 0
      || public_flags < 0
      || fcntl(gbm_fd, F_GETFL) != flags) {
    return false;
  }

  // File status flags follow dup() but not an independent open().
  int toggled = flags ^ O_NONBLOCK;
  if (fcntl(drm_fd, F_SETFL, toggled) < 0) {
    return false;
  }
  bool isolated = fcntl(gbm_fd, F_GETFL) == toggled && fcntl(public_fd, F_GETFL) == public_flags;
  return fcntl(drm_fd, F_SETFL, flags) == 0 && isolated;
}

static struct wlr_renderer* create_private_renderer(int drm_fd) {
  // A borrowed render node stands in for a lease without taking display ownership.
  struct wlr_egl* egl = fx_egl_create_with_lease(drm_fd);
  if (egl == NULL) {
    return NULL;
  }
  struct wlr_renderer* renderer = fx_renderer_create_egl(egl);
  if (renderer == NULL) {
    wlr_egl_destroy(egl);
    return NULL;
  }

  if (!lease_is_private(drm_fd, gbm_device_get_fd(egl->gbm_device), fx_get_renderer(renderer)->drm_fd)) {
    fprintf(stderr, "FAIL: the renderer must keep the borrowed DRM connection private to GBM\n");
    wlr_renderer_destroy(renderer);
    return NULL;
  }
  return renderer;
}

static bool renderer_is_usable(struct wlr_renderer* renderer) {
  const uint32_t input = 0xFF224466;
  uint32_t output = 0;
  struct wlr_texture* texture = wlr_texture_from_pixels(renderer, DRM_FORMAT_ARGB8888, sizeof(input), 1, 1, &input);
  if (texture == NULL) {
    return false;
  }
  bool ok = wlr_texture_read_pixels(
      texture,
      &(struct wlr_texture_read_pixels_options){
          .data = &output,
          .format = DRM_FORMAT_ARGB8888,
          .stride = sizeof(output),
      }
  );
  wlr_texture_destroy(texture);
  return ok && output == input;
}

static bool replacement_survives_old_renderer_destroy(int drm_fd, struct wlr_renderer* (*create_renderer)(int)) {
  struct wlr_renderer* old_renderer = create_renderer(drm_fd);
  struct wlr_renderer* replacement = create_renderer(drm_fd);
  if (old_renderer == NULL || replacement == NULL) {
    if (old_renderer != NULL) {
      wlr_renderer_destroy(old_renderer);
    }
    if (replacement != NULL) {
      wlr_renderer_destroy(replacement);
    }
    return false;
  }

  wlr_renderer_destroy(old_renderer);
  bool ok = renderer_matches(replacement, drm_fd) && renderer_is_usable(replacement);
  wlr_renderer_destroy(replacement);
  return ok;
}

static bool descriptors_are_stable(int drm_fd, struct wlr_renderer* (*create_renderer)(int)) {
  struct wlr_renderer* renderer = create_renderer(drm_fd);
  if (renderer == NULL) {
    fprintf(stderr, "FAIL: renderer creation failed\n");
    return false;
  }
  if (!renderer_matches(renderer, drm_fd)) {
    fprintf(stderr, "FAIL: renderer used a different DRM device\n");
    wlr_renderer_destroy(renderer);
    return false;
  }
  if (!renderer_is_usable(renderer)) {
    fprintf(stderr, "FAIL: renderer could not upload and read back a texture\n");
    wlr_renderer_destroy(renderer);
    return false;
  }
  wlr_renderer_destroy(renderer);

  int before = count_open_fds();
  if (before < 0) {
    fprintf(stderr, "FAIL: could not inspect /proc/self/fd\n");
    return false;
  }
  for (int i = 0; i < CREATE_CYCLES; i++) {
    renderer = create_renderer(drm_fd);
    if (renderer == NULL) {
      fprintf(stderr, "FAIL: renderer creation failed in cycle %d\n", i + 1);
      return false;
    }
    if (!renderer_matches(renderer, drm_fd)) {
      fprintf(stderr, "FAIL: renderer changed DRM device in cycle %d\n", i + 1);
      wlr_renderer_destroy(renderer);
      return false;
    }
    wlr_renderer_destroy(renderer);
  }
  int after = count_open_fds();
  if (after != before) {
    fprintf(stderr, "FAIL: open descriptor count changed from %d to %d\n", before, after);
    print_open_fds();
    return false;
  }
  return true;
}

static bool test_device(const char* path) {
  fprintf(stderr, "Testing DRM render node %s\n", path);
  int drm_fd = open(path, O_RDWR | O_CLOEXEC);
  if (drm_fd < 0) {
    perror("FAIL: could not open selected DRM render node");
    return false;
  }
  if (drmGetNodeTypeFromFd(drm_fd) != DRM_NODE_RENDER) {
    fprintf(stderr, "FAIL: %s is not a DRM render node\n", path);
    close(drm_fd);
    return false;
  }
  if (setenv("WLR_RENDER_DRM_DEVICE", path, 1) != 0) {
    perror("FAIL: could not select renderer device");
    close(drm_fd);
    return false;
  }

  bool passed = false;
  if (!replacement_survives_old_renderer_destroy(drm_fd, fx_renderer_create_with_drm_fd_gbm)
      || !replacement_survives_old_renderer_destroy(drm_fd, create_private_renderer)) {
    fprintf(
        stderr,
        "FAIL: replacement renderer could not be created or did not "
        "survive old renderer teardown\n"
    );
  } else if (
      descriptors_are_stable(drm_fd, fx_renderer_create_with_drm_fd_gbm)
      && descriptors_are_stable(drm_fd, create_private_renderer)
  ) {
    passed = descriptors_are_stable(drm_fd, create_owned_renderer);
  }
  close(drm_fd);
  return passed;
}

int main(int argc, char** argv) {
  // GPU access is explicit: pass every render node to check as a separate
  // argument. A selected node that cannot initialize is a failure.
  if (argc == 1) {
    fprintf(stderr, "usage: %s <drm-render-node>...\n", argv[0]);
    return EXIT_FAILURE;
  }

  bool passed = true;
  for (int i = 1; i < argc; i++) {
    if (!test_device(argv[i])) {
      passed = false;
    }
  }
  return passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
