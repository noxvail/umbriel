#define _GNU_SOURCE
#include "presentation-time-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#include <err.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

enum { side = 512, bytes = side * side * 4, second = 1000000000 };
static struct wl_compositor* compositor;
static struct wl_shm* shm;
static struct xdg_wm_base* shell;
static struct wp_presentation* presentation;
static bool ready, monotonic, configured;
static uint64_t submitted, last;

static void global(void*, struct wl_registry* registry, uint32_t id, const char* name, uint32_t) {
  if (!strcmp(name, "wl_compositor")) {
    compositor = wl_registry_bind(registry, id, &wl_compositor_interface, 1);
  } else if (!strcmp(name, "wl_shm")) {
    shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
  } else if (!strcmp(name, "xdg_wm_base")) {
    shell = wl_registry_bind(registry, id, &xdg_wm_base_interface, 1);
  } else if (!strcmp(name, "wp_presentation")) {
    presentation = wl_registry_bind(registry, id, &wp_presentation_interface, 1);
  }
}

static void ping(void*, struct xdg_wm_base* base, uint32_t serial) { xdg_wm_base_pong(base, serial); }

static void clock_id(void*, struct wp_presentation*, uint32_t id) { monotonic = id == CLOCK_MONOTONIC; }

static void configure(void*, struct xdg_surface* xdg, uint32_t serial) {
  xdg_surface_ack_configure(xdg, serial);
  configured = true;
}

static void sync_output(void*, struct wp_presentation_feedback*, struct wl_output*) {}

static void presented(
    void*, struct wp_presentation_feedback* feedback, uint32_t hi, uint32_t lo, uint32_t ns, uint32_t, uint32_t seq_hi,
    uint32_t seq_lo, uint32_t flags
) {
  last = (((uint64_t)hi << 32) | lo) * second + ns;
  printf(
      "feedback %" PRIu64 " %" PRIu64 " %" PRIu64 " %u\n", submitted, last, ((uint64_t)seq_hi << 32) | seq_lo, flags
  );
  wp_presentation_feedback_destroy(feedback);
  ready = true;
}

static void discarded(void*, struct wp_presentation_feedback* feedback) {
  printf("feedback %" PRIu64 " 0 0 0\n", submitted);
  wp_presentation_feedback_destroy(feedback);
  last = 0;
  ready = true;
}

int main(int argc, char** argv) {
  char* end;
  long phase = argc == 2 ? strtol(argv[1], &end, 10) : -1;
  if (phase < 0 || phase > 4000 || *end || end == argv[1]) {
    errx(1, "expected phase in microseconds (0 to 4000)");
  }
  setlinebuf(stdout);
  struct wl_display* display = wl_display_connect(NULL);
  if (!display) {
    err(1, "connect");
  }
  struct wl_registry* registry = wl_display_get_registry(display);
  wl_registry_add_listener(registry, &(const struct wl_registry_listener){.global = global}, NULL);
  if (wl_display_roundtrip(display) < 0 || !compositor || !shm || !shell || !presentation) {
    errx(1, "missing globals");
  }
  wl_registry_destroy(registry);
  xdg_wm_base_add_listener(shell, &(const struct xdg_wm_base_listener){.ping = ping}, NULL);
  wp_presentation_add_listener(presentation, &(const struct wp_presentation_listener){.clock_id = clock_id}, NULL);
  struct wl_surface* surface = wl_compositor_create_surface(compositor);
  struct xdg_surface* xdg = xdg_wm_base_get_xdg_surface(shell, surface);
  xdg_surface_add_listener(xdg, &(const struct xdg_surface_listener){.configure = configure}, NULL);
  struct xdg_toplevel* top = xdg_surface_get_toplevel(xdg);
  xdg_toplevel_set_app_id(top, "rolling-feedback");
  xdg_toplevel_set_title(top, "Presentation feedback");
  wl_surface_commit(surface);
  if (wl_display_roundtrip(display) < 0 || !monotonic) {
    errx(1, "need monotonic presentation clock");
  }
  while (!configured) {
    if (wl_display_dispatch(display) < 0) {
      err(1, "initial configure");
    }
  }
  int fd = memfd_create("feedback", MFD_CLOEXEC);
  if (fd < 0 || ftruncate(fd, 2 * bytes) < 0) {
    err(1, "shm");
  }
  unsigned char* pixels = mmap(NULL, 2 * bytes, PROT_WRITE, MAP_SHARED, fd, 0);
  if (pixels == MAP_FAILED) {
    err(1, "mmap");
  }
  struct wl_shm_pool* pool = wl_shm_create_pool(shm, fd, 2 * bytes);
  struct wl_buffer* buffers[2];
  for (int i = 0; i < 2; ++i) {
    memset(pixels + i * bytes, 60 + i * 3, bytes);
    buffers[i] = wl_shm_pool_create_buffer(pool, i * bytes, side, side, side * 4, WL_SHM_FORMAT_XRGB8888);
  }
  wl_shm_pool_destroy(pool);
  munmap(pixels, 2 * bytes);
  close(fd);
  static const struct wp_presentation_feedback_listener listener = {sync_output, presented, discarded};
  for (unsigned i = 0;; ++i) {
    if (last && phase) {
      uint64_t target = last + (uint64_t)phase * 1000;
      struct timespec until = {.tv_sec = target / second, .tv_nsec = target % second};
      int status;
      do {
        status = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL);
      } while (status == EINTR);
      if (status) {
        errx(1, "phase wait failed");
      }
    }
    ready = false;
    wp_presentation_feedback_add_listener(wp_presentation_feedback(presentation, surface), &listener, NULL);
    wl_surface_attach(surface, buffers[i % 2], 0, 0);
    wl_surface_damage(surface, 0, 0, side, side);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    submitted = (uint64_t)ts.tv_sec * second + ts.tv_nsec;
    wl_surface_commit(surface);
    while (!ready) {
      if (wl_display_dispatch(display) < 0) {
        err(1, "dispatch");
      }
    }
  }
}
