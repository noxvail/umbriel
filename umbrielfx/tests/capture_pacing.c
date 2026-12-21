// Exercise the real scene-surface listeners with two scenes sharing a surface.
// No renderer or running desktop is required.
#undef NDEBUG
#include "umbrielfx/types/scene/blur.h"
#include "umbrielfx/types/scene/clip.h"
#include "umbrielfx/types/scene/input.h"
#include "umbrielfx/types/scene/output.h"
#include "umbrielfx/types/scene/update.h"
#include "umbrielfx/types/wlr_scene.h"

#include <assert.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>

static int failures;
#define CHECK(condition)                                                                                               \
  do {                                                                                                                 \
    if (!(condition)) {                                                                                                \
      fprintf(stderr, "%d: %s\n", __LINE__, #condition);                                                               \
      failures++;                                                                                                      \
    }                                                                                                                  \
  } while (0)

static void update(struct wlr_scene_surface* surface, struct wlr_scene_output* output) {
  struct wlr_scene_outputs_update_event event = {.active = &output, .size = output ? 1 : 0};
  wl_signal_emit_mutable(&surface->buffer->events.outputs_update, &event);
}

static struct wlr_surface_output* membership(struct wlr_surface* surface, struct wlr_output* output) {
  struct wlr_surface_output* item;
  wl_list_for_each(item, &surface->current_outputs, link) {
    if (item->output == output) {
      return item;
    }
  }
  return NULL;
}

static int callbacks;
static void callback_destroy(struct wl_resource* resource) {
  wl_list_remove(wl_resource_get_link(resource));
  callbacks++;
}

static void request_frame(struct wlr_surface* surface, struct wl_client* client) {
  struct wl_resource* callback = wl_resource_create(client, &wl_callback_interface, 1, 0);
  assert(callback);
  wl_resource_set_implementation(callback, NULL, NULL, callback_destroy);
  wl_list_insert(&surface->current.frame_callback_list, wl_resource_get_link(callback));
}

static int scene_updates, scene_inputs;
static void count_scene_update(struct wl_listener* listener, void* data) {
  (void)listener;
  (void)data;
  scene_updates++;
}
static void count_scene_input(struct wl_listener* listener, void* data) {
  (void)listener;
  (void)data;
  scene_inputs++;
}

static void commit(struct wlr_surface* surface, uint32_t committed) {
  surface->current.committed = committed;
  wl_signal_emit_mutable(&surface->events.commit, NULL);
}

static void frame(struct wlr_scene_surface* surface, struct wlr_scene_output* output) {
  struct wlr_scene_frame_done_event event = {.output = output, .when = {1, 0}};
  wl_signal_emit_mutable(&surface->buffer->events.frame_done, &event);
}

static void check_cursor_damage(struct wlr_scene_output* scene) {
  struct wlr_output* output = scene->output;
  struct wlr_output_cursor* cursor = wlr_output_cursor_create(output);
  assert(cursor);
  cursor->enabled = true;
  cursor->width = cursor->height = 8;
  cursor->x = cursor->y = 10;
  output->needs_frame = false;
  pixman_region32_clear(&scene->pending_commit_damage);
  pixman_region32_clear(&scene->damage_ring.current);
  pixman_region32_union_rect(&scene->damage_ring.current, &scene->damage_ring.current, 100, 100, 8, 8);
  for (int i = 20; i <= 400; i += 10) {
    CHECK(wlr_scene_output_begin_cursor_move(scene));
    CHECK(wlr_output_cursor_move(cursor, i, i));
    CHECK(wlr_scene_output_end_cursor_move(scene));
    CHECK(!wlr_scene_output_needs_frame(scene));
  }
  wlr_scene_output_flush_paced_updates(scene);
  CHECK(wlr_scene_output_needs_frame(scene));
  CHECK(pixman_region32_contains_point(&scene->damage_ring.current, 100, 100, NULL));
  CHECK(pixman_region32_n_rects(&scene->pending_commit_damage) == 2);
  pixman_region32_t* regions[] = {&scene->pending_commit_damage, &scene->damage_ring.current};
  for (int i = 0; i < 2; ++i) {
    CHECK(pixman_region32_contains_point(regions[i], 10, 10, NULL));
    CHECK(pixman_region32_contains_point(regions[i], 407, 407, NULL));
    CHECK(!pixman_region32_contains_point(regions[i], 200, 200, NULL));
  }

  output->needs_frame = false;
  pixman_region32_clear(&scene->pending_commit_damage);
  output->transform = WL_OUTPUT_TRANSFORM_180;
  CHECK(wlr_scene_output_begin_cursor_move(scene));
  CHECK(wlr_output_cursor_move(cursor, -4, -4));
  CHECK(wlr_scene_output_end_cursor_move(scene));
  const struct wlr_box unrelated = {.x = 50, .y = 50, .width = 8, .height = 8};
  wlr_scene_output_damage_box(scene, &unrelated);
  CHECK(wlr_scene_output_needs_frame(scene));
  wlr_scene_output_flush_paced_updates(scene);
  CHECK(pixman_region32_contains_point(&scene->pending_commit_damage, 799, 599, NULL));
  CHECK(!pixman_region32_contains_point(&scene->pending_commit_damage, 800, 600, NULL));
  CHECK(pixman_region32_contains_point(&scene->pending_commit_damage, 749, 549, NULL));
  output->transform = WL_OUTPUT_TRANSFORM_NORMAL;
  wlr_output_cursor_destroy(cursor);
}

static struct wlr_scene_buffer* overlay;
static struct wlr_scene_tree* layer;

static bool defer_overlay(struct wlr_scene_output* scene, struct wlr_scene_node* node) {
  (void)scene;
  return (overlay && node == &overlay->node) || (layer && (node == &layer->node || node->parent == layer));
}

static void destroy_buffer(struct wlr_buffer* buffer) { (void)buffer; }

static void check_overlay_blur(struct wlr_scene_output* scene) {
  struct wlr_scene_blur* blur = wlr_scene_blur_create(&scene->scene->tree, 32, 32);
  assert(blur);
  pixman_region32_t clip;
  pixman_region32_init_rect(&clip, 0, 0, 12, 12);
  scene->output->needs_frame = false;
  CHECK(wlr_scene_node_set_clip_region(&blur->node, &clip));
  CHECK(wlr_scene_output_needs_frame(scene));

  wlr_scene_blur_set_transparency_mask_source(blur, overlay);
  scene->output->needs_frame = false;
  pixman_region32_clear(&scene->pending_commit_damage);
  for (int i = 0; i < 3; ++i) {
    pixman_region32_translate(&clip, 4, 0);
    CHECK(wlr_scene_node_set_clip_region(&blur->node, &clip));
    const struct wlr_box source = {.width = 32, .height = 32};
    CHECK(wlr_scene_blur_set_region(blur, &clip, &source));
    CHECK(!wlr_scene_output_needs_frame(scene));
  }
  CHECK(pixman_region32_contains_point(&scene->pending_commit_damage, 2, 2, NULL));
  CHECK(pixman_region32_contains_point(&scene->pending_commit_damage, 22, 2, NULL));
  wlr_scene_output_flush_paced_updates(scene);
  CHECK(wlr_scene_output_needs_frame(scene));

  scene->output->needs_frame = false;
  wlr_scene_node_set_enabled(&blur->node, false);
  CHECK(wlr_scene_output_needs_frame(scene));
  pixman_region32_fini(&clip);
  wlr_scene_node_destroy(&blur->node);
}

static void check_backdrop_pacing(struct wlr_scene_output* scene) {
  struct wlr_scene_optimized_blur* marker = wlr_scene_optimized_blur_create(&scene->scene->tree, 64, 64);
  assert(marker);
  scene->output->needs_frame = false;
  pixman_region32_clear(&scene->pending_commit_damage);
  wlr_scene_optimized_blur_mark_dirty_from(marker, &overlay->node);
  CHECK(marker->dirty);
  CHECK(!wlr_scene_output_needs_frame(scene));
  CHECK(pixman_region32_contains_point(&scene->pending_commit_damage, 40, 40, NULL));
  wlr_scene_optimized_blur_mark_dirty(marker);
  CHECK(wlr_scene_output_needs_frame(scene));
  wlr_scene_output_flush_paced_updates(scene);
  wlr_scene_node_destroy(&marker->node);
}

static void check_layer_lifecycle(struct wlr_scene_output* scene) {
  layer = wlr_scene_tree_create(&scene->scene->tree);
  assert(layer);
  scene->output->needs_frame = false;
  pixman_region32_clear(&scene->pending_commit_damage);
  const float color[4] = {1, 0, 0, 1};
  struct wlr_scene_rect* rect = wlr_scene_rect_create(layer, 12, 12, color);
  assert(rect);
  CHECK(!wlr_scene_output_needs_frame(scene));
  wlr_scene_node_set_position(&layer->node, 20, 10);
  wlr_scene_rect_set_size(rect, 20, 20);
  CHECK(!wlr_scene_output_needs_frame(scene));
  wlr_scene_node_set_enabled(&layer->node, false);
  CHECK(!wlr_scene_output_needs_frame(scene));
  CHECK(pixman_region32_contains_point(&scene->pending_commit_damage, 2, 2, NULL));
  CHECK(pixman_region32_contains_point(&scene->pending_commit_damage, 38, 28, NULL));
  wlr_scene_output_flush_paced_updates(scene);
  CHECK(wlr_scene_output_needs_frame(scene));

  scene->output->needs_frame = false;
  pixman_region32_clear(&scene->pending_commit_damage);
  wlr_scene_node_set_enabled(&layer->node, true);
  CHECK(!wlr_scene_output_needs_frame(scene));
  wlr_scene_node_destroy(&layer->node);
  layer = NULL;
  CHECK(!wlr_scene_output_needs_frame(scene));
  CHECK(pixman_region32_contains_point(&scene->pending_commit_damage, 38, 28, NULL));
  wlr_scene_output_flush_paced_updates(scene);
  CHECK(wlr_scene_output_needs_frame(scene));
}

static void
check_buffer_pacing(struct wlr_scene_output* scene, struct wlr_scene_surface* real, struct wl_client* client) {
  struct wlr_output* output = scene->output;
  const bool enabled = output->enabled;
  output->enabled = true;
  wlr_scene_output_set_node_pacing(scene, defer_overlay);
  check_layer_lifecycle(scene);
  overlay = real->buffer;
  output->needs_frame = false;
  pixman_region32_clear(&scene->pending_commit_damage);
  const int before = callbacks;
  request_frame(real->surface, client);
  commit(real->surface, 0);
  CHECK(!wlr_scene_output_needs_frame(scene));
  frame(real, scene);
  CHECK(callbacks == before);
  wlr_scene_output_flush_paced_updates(scene);
  CHECK(wlr_scene_output_needs_frame(scene));
  frame(real, scene);
  CHECK(callbacks == before + 1);

  const struct wlr_buffer_impl impl = {.destroy = destroy_buffer};
  struct wlr_buffer pixels;
  wlr_buffer_init(&pixels, &impl, 32, 32);
  overlay = wlr_scene_buffer_create(&scene->scene->tree, &pixels);
  assert(overlay);
  check_overlay_blur(scene);
  check_backdrop_pacing(scene);
  output->needs_frame = false;
  pixman_region32_clear(&scene->pending_commit_damage);
  wlr_scene_buffer_set_buffer(overlay, &pixels);
  CHECK(!wlr_scene_output_needs_frame(scene));
  CHECK(pixman_region32_contains_point(&scene->pending_commit_damage, 10, 10, NULL));
  CHECK(wlr_scene_output_needs_redraw(scene));
  scene->gamma_lut_changed = true;
  CHECK(wlr_scene_output_needs_frame(scene));
  scene->gamma_lut_changed = false;
  CHECK(!wlr_scene_output_needs_frame(scene));
  const struct wlr_box game = {.x = 48, .y = 48, .width = 12, .height = 12};
  wlr_scene_output_damage_box(scene, &game);
  CHECK(wlr_scene_output_needs_frame(scene));
  CHECK(pixman_region32_contains_point(&scene->pending_commit_damage, 10, 10, NULL));
  CHECK(pixman_region32_contains_point(&scene->pending_commit_damage, 50, 50, NULL));
  wlr_scene_output_flush_paced_updates(scene);
  output->needs_frame = false;
  pixman_region32_clear(&scene->pending_commit_damage);
  wlr_scene_buffer_set_buffer(overlay, &pixels);
  CHECK(!wlr_scene_output_needs_frame(scene));
  check_cursor_damage(scene);
  wlr_scene_output_set_node_pacing(scene, NULL);
  wlr_scene_node_destroy(&overlay->node);
  overlay = NULL;
  wlr_buffer_drop(&pixels);
  output->enabled = enabled;
}

static void check_cursor_pacing(struct wlr_scene_output* scene) {
  struct wlr_output* output = scene->output;
  const bool enabled = output->enabled;
  output->enabled = true;
  output->needs_frame = false;
  pixman_region32_clear(&scene->pending_commit_damage);

  CHECK(wlr_scene_output_begin_cursor_move(scene));
  wlr_output_update_needs_frame(output);
  CHECK(wlr_scene_output_end_cursor_move(scene));
  CHECK(!wlr_scene_output_needs_frame(scene));
  wlr_scene_output_flush_paced_updates(scene);
  CHECK(wlr_scene_output_needs_frame(scene));
  CHECK(!wlr_scene_output_begin_cursor_move(scene));

  output->needs_frame = false;
  CHECK(wlr_scene_output_begin_cursor_move(scene));
  wlr_output_update_needs_frame(output);
  CHECK(wlr_scene_output_end_cursor_move(scene));
  CHECK(!wlr_scene_output_needs_frame(scene));
  wlr_output_update_needs_frame(output);
  CHECK(wlr_scene_output_needs_frame(scene));
  wlr_scene_output_flush_paced_updates(scene);

  output->needs_frame = false;
  CHECK(wlr_scene_output_begin_cursor_move(scene));
  const struct wlr_box before = {.x = 4, .y = 5, .width = 10, .height = 10};
  const struct wlr_box after = {.x = 24, .y = 25, .width = 10, .height = 10};
  wlr_scene_output_damage_box(scene, &before);
  wlr_scene_output_damage_box(scene, &after);
  CHECK(wlr_scene_output_end_cursor_move(scene));
  CHECK(!wlr_scene_output_needs_frame(scene));
  CHECK(pixman_region32_contains_point(&scene->pending_commit_damage, 4, 5, NULL));
  CHECK(pixman_region32_contains_point(&scene->pending_commit_damage, 24, 25, NULL));
  wlr_scene_output_damage_box(scene, &before);
  CHECK(wlr_scene_output_needs_frame(scene));
  CHECK(!wlr_scene_output_begin_cursor_move(scene));
  wlr_scene_output_flush_paced_updates(scene);
  check_cursor_damage(scene);
  output->enabled = enabled;
}

int main(void) {
  struct wl_display* display = wl_display_create();
  assert(display);
  int sockets[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
  struct wl_client* client = wl_client_create(display, sockets[0]);
  assert(client);
  struct wlr_backend* backend = wlr_headless_backend_create(wl_display_get_event_loop(display));
  assert(backend);
  struct wlr_output* monitor = wlr_headless_add_output(backend, 800, 600);
  struct wlr_output* capture = wlr_headless_add_output(backend, 800, 600);
  assert(monitor && capture);
  monitor->refresh = 60000;
  capture->refresh = 0;
  struct wlr_scene *desktop = wlr_scene_create(), *mirror = wlr_scene_create();
  assert(desktop && mirror);
  struct wlr_scene_output* desktop_output = wlr_scene_output_create(desktop, monitor);
  struct wlr_scene_output* capture_output = wlr_scene_output_create(mirror, capture);
  assert(desktop_output && capture_output);
  // Hand-built surface: only the fields the scene-surface listeners and
  // wlr_surface_send_enter/leave touch. A wlroots bump can add more.
  struct wlr_surface surface = {0};
  surface.resource = wl_resource_create(client, &wl_surface_interface, 1, 0);
  assert(surface.resource);
  wl_list_init(&surface.current_outputs);
  wl_list_init(&surface.current.frame_callback_list);
  wl_signal_init(&surface.events.destroy);
  wl_signal_init(&surface.events.commit);
  wlr_addon_set_init(&surface.addons);
  pixman_region32_init(&surface.opaque_region);
  struct wlr_scene_surface* real = wlr_scene_surface_create(&desktop->tree, &surface);
  assert(real);
  update(real, desktop_output);
  check_buffer_pacing(desktop_output, real, client);
  callbacks = 0;
  struct wlr_scene_surface* copy = wlr_scene_surface_create(&mirror->tree, &surface);
  assert(copy);
  CHECK(membership(&surface, monitor) != NULL);
  // Starting capture must preserve membership and frame pacing on the monitor.
  update(copy, capture_output);
  CHECK(membership(&surface, monitor) != NULL);
  CHECK(membership(&surface, capture) != NULL);
  request_frame(&surface, client);
  frame(real, desktop_output);
  CHECK(callbacks == 1);
  update(real, desktop_output);
  CHECK(membership(&surface, capture) != NULL);
  // Stopping capture must not prevent the next desktop frame callback.
  update(copy, NULL);
  struct wlr_surface_output* capture_member = membership(&surface, capture);
  CHECK(capture_member != NULL && capture_member->suspended);
  frame(real, desktop_output);
  CHECK(callbacks == 1);
  request_frame(&surface, client);
  frame(real, desktop_output);
  CHECK(callbacks == 2);
  // A hidden window can be paced by capture; once capture stops, neither output
  // may deliver callbacks until the desktop or capture scene is active again.
  update(real, NULL);
  update(copy, capture_output);
  request_frame(&surface, client);
  frame(real, desktop_output);
  CHECK(callbacks == 2);
  frame(copy, capture_output);
  CHECK(callbacks == 3);
  update(copy, NULL);
  request_frame(&surface, client);
  frame(copy, capture_output);
  CHECK(callbacks == 3);
  update(real, desktop_output);
  frame(real, desktop_output);
  CHECK(callbacks == 4);
  // Plane-cursor damage must arrive unchanged on an untransformed output.
  pixman_region32_clear(&capture_output->pending_commit_damage);
  // The output may need to move the hardware plane without redrawing the scene. A gamma
  // change or a capture which needs the cursor pixels must still force a redraw.
  capture->needs_frame = true;
  capture_output->gamma_lut_changed = false;
  CHECK(wlr_scene_output_needs_frame(capture_output));
  CHECK(!wlr_scene_output_needs_redraw(capture_output));
  capture_output->gamma_lut_changed = true;
  CHECK(wlr_scene_output_needs_redraw(capture_output));
  capture_output->gamma_lut_changed = false;
  struct wlr_box cursor_box = {.x = 40, .y = 30, .width = 24, .height = 24};
  wlr_scene_output_damage_box(capture_output, &cursor_box);
  CHECK(wlr_scene_output_needs_redraw(capture_output));
  pixman_box32_t* extents = pixman_region32_extents(&capture_output->pending_commit_damage);
  CHECK(extents->x1 == 40 && extents->y1 == 30 && extents->x2 == 64 && extents->y2 == 54);
  // Transformed output: same box must still produce a deliverable frame.
  capture->transform = WL_OUTPUT_TRANSFORM_90;
  pixman_region32_clear(&capture_output->pending_commit_damage);
  wlr_scene_output_damage_box(capture_output, &cursor_box);
  CHECK(!pixman_region32_empty(&capture_output->pending_commit_damage));
  extents = pixman_region32_extents(&capture_output->pending_commit_damage);
  CHECK((extents->x2 - extents->x1) * (extents->y2 - extents->y1) == 24 * 24);
  capture->transform = WL_OUTPUT_TRANSFORM_NORMAL;

  // The input region decides what the pointer hits without changing a pixel:
  // a commit that changes only it reaches input listeners, but no update
  // listener and no damage, not even where capture exclusion repaints the
  // whole output on every visual update.
  struct wl_listener scene_update = {.notify = count_scene_update};
  struct wl_listener scene_input = {.notify = count_scene_input};
  CHECK(wlr_scene_node_add_update_listener(&desktop->tree.node, &scene_update));
  CHECK(wlr_scene_node_add_input_listener(&desktop->tree.node, &scene_input));
  desktop_output->capture_exclusion_active = true;
  pixman_region32_clear(&desktop_output->pending_commit_damage);
  commit(&surface, 0);
  CHECK(scene_updates == 0 && scene_inputs == 0);
  commit(&surface, WLR_SURFACE_STATE_INPUT_REGION);
  CHECK(scene_inputs == 1);
  CHECK(scene_updates == 0);
  CHECK(pixman_region32_empty(&desktop_output->pending_commit_damage));
  desktop_output->capture_exclusion_active = false;
  wl_list_remove(&scene_input.link);
  wl_list_remove(&scene_update.link);

  check_cursor_pacing(desktop_output);
  wl_signal_emit_mutable(&surface.events.destroy, &surface);
  wlr_scene_node_destroy(&desktop->tree.node);
  wlr_scene_node_destroy(&mirror->tree.node);
  wlr_backend_destroy(backend);
  pixman_region32_fini(&surface.opaque_region);
  wlr_addon_set_finish(&surface.addons);
  wl_display_destroy_clients(display);
  wl_display_destroy(display);
  close(sockets[1]);
  return failures ? 1 : 0;
}
