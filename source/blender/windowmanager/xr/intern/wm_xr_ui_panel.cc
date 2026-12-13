/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR UI Panel (experimental)
 *
 * Shows a regular Blender window as a floating panel inside the VR session, and lets the VR
 * controllers operate it:
 * - The window is composited into an off-screen texture every time it is redrawn
 *   (#wm_xr_ui_panel_window_draw_post), the texture is drawn as a quad in VR.
 * - The aim ray of a controller acts as mouse cursor (#wm_xr_ui_panel_actions_update): the hit
 *   location on the quad is converted to window coordinates and sent to the window as
 *   #MOUSEMOVE event.
 * - Dedicated XR actions are handled directly (#wm_xr_ui_panel_action_handle):
 *   - #WM_OT_xr_ui_click (trigger): #LEFTMOUSE press/release.
 *   - #WM_OT_xr_ui_grab (grip): move the panel with the controller.
 *   - #WM_OT_xr_ui_scroll (thumbstick up/down): repeated mouse wheel events.
 * - To make the desktop UI easier to use with a shaky ray, the cursor is smoothed, snaps to the
 *   nearest interactive button when close to it, and the window can use a larger UI scale
 *   (#wmWindowRuntime::xr_ui_scale).
 *
 * Since the window is real, everything inside it works as usual: buttons, sliders, menus,
 * pop-ups, tooltips, add-on panels, any editor type.
 */

#include "BLI_listbase.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_rect.hh"
#include "BLI_string.hh"
#include "BLI_time.hh"

#include "BKE_context.hh"
#include "BKE_global.hh"
#include "BKE_idprop.hh"
#include "BKE_main.hh"
#include "BKE_report.hh"
#include "BKE_screen.hh"
#include "BKE_wm_runtime.hh"

#include "DNA_screen_types.h"
#include "DNA_windowmanager_types.h"

#include "GPU_framebuffer.hh"
#include "GPU_immediate.hh"
#include "GPU_immediate_util.hh"
#include "GPU_matrix.hh"
#include "GPU_state.hh"
#include "GPU_texture.hh"

#include "ED_screen.hh"

#include "RNA_access.hh"
#include "RNA_builder.hh"
#include "RNA_define.hh"

#include "UI_interface_c.hh"
#include "interface_intern.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "wm_draw.hh"
#include "wm_event_system.hh"
#include "wm_event_types.hh"
#include "wm_xr.hh"
#include "wm_xr_intern.hh"

namespace blender {

/** Panel size per window pixel, in base space units (meters at the default scale). */
static constexpr float ui_panel_size_per_pixel = 0.0006f;
/** Distance from the viewer at which the panel is placed. */
static constexpr float ui_panel_distance = 0.7f;
/** How far below eye level the panel center is placed. */
static constexpr float ui_panel_height_offset = 0.15f;

/** Maximum distance (window pixels) at which the cursor snaps to a button. */
static constexpr float ui_panel_snap_radius = 14.0f;
/** Cursor smoothing: movements below this distance (window pixels) are damped. */
static constexpr float ui_panel_smooth_distance = 40.0f;
static constexpr float ui_panel_smooth_min_factor = 0.2f;
/** Interval of repeated scroll steps while the thumbstick is held (seconds). */
static constexpr double ui_panel_scroll_interval = 0.08;

static const char *ui_click_ot_idname = "WM_OT_xr_ui_click";
static const char *ui_grab_ot_idname = "WM_OT_xr_ui_grab";
static const char *ui_scroll_ot_idname = "WM_OT_xr_ui_scroll";

enum eXrUiScrollDirection {
  XR_UI_SCROLL_UP = 0,
  XR_UI_SCROLL_DOWN = 1,
};

/* -------------------------------------------------------------------- */
/** \name Utilities
 * \{ */

static bool wm_xr_ui_panel_window_is_valid(const wmWindowManager *wm, const wmWindow *win)
{
  return win && (BLI_findindex(&wm->windows, win) != -1);
}

static void wm_xr_ui_panel_window_tag_redraw(wmWindow *win)
{
  if (bScreen *screen = WM_window_get_active_screen(win)) {
    screen->do_draw = true;
  }
}

/** Set the extra UI scale of a window and refresh its layout. */
static void wm_xr_ui_panel_window_ui_scale_set(wmWindow *win, const float scale)
{
  if (win->runtime->xr_ui_scale == scale) {
    return;
  }
  win->runtime->xr_ui_scale = scale;
  /* Same as changing the UI scale preference: full redraw and refresh of region sizes. */
  WM_main_add_notifier(NC_WINDOW, nullptr);
  WM_main_add_notifier(NC_SCREEN | NA_EDITED, nullptr);
}

static void wm_xr_ui_panel_disable(wmXrSessionState *state)
{
  wmXrUiPanelState &panel = state->ui_panel;
  panel.is_enabled = false;
  panel.is_placed = false;
  panel.win = nullptr;
  panel.has_cursor = false;
  panel.press_path[0] = '\0';
  panel.pointer_path[0] = '\0';
  panel.grab_path[0] = '\0';
  /* The off-screen buffer is kept until the session ends, it has to be freed with a GPU context
   * active, see #wm_xr_ui_panel_free(). */

  for (wmXrController &controller : state->controllers) {
    controller.ui_panel_hit = false;
    controller.ui_panel_uv_valid = false;
    controller.ui_panel_scroll_dir = 0;
  }
}

/** Disable the panel and restore the UI scale of its window (if still open). */
static void wm_xr_ui_panel_disable_and_restore(const wmWindowManager *wm, wmXrSessionState *state)
{
  wmWindow *win = state->ui_panel.win;
  if (wm_xr_ui_panel_window_is_valid(wm, win)) {
    wm_xr_ui_panel_window_ui_scale_set(win, 1.0f);
  }
  wm_xr_ui_panel_disable(state);
}

void wm_xr_ui_panel_free(wmXrSessionState *state)
{
  wmXrUiPanelState &panel = state->ui_panel;
  if (panel.offscreen) {
    GPU_offscreen_free(panel.offscreen);
    panel.offscreen = nullptr;
  }
  if (const wmWindowManager *wm = G_MAIN ? G_MAIN->wm.first() : nullptr) {
    wm_xr_ui_panel_disable_and_restore(wm, state);
  }
  else {
    wm_xr_ui_panel_disable(state);
  }
}

/**
 * Place the panel in front of the viewer, upright and facing the viewer.
 * Base space is Z-up (see #wm_xr_session_base_pose_calc()).
 */
static bool wm_xr_ui_panel_place(wmXrSessionState *state)
{
  if (!state->is_view_data_set) {
    return false;
  }

  const float(*viewer_mat)[4] = state->viewer_mat_base;
  float forward[3];
  negate_v3_v3(forward, viewer_mat[2]);
  forward[2] = 0.0f;
  if (normalize_v3(forward) < 1e-4f) {
    /* Looking straight up or down. */
    copy_v3_fl3(forward, 0.0f, 1.0f, 0.0f);
  }

  const float up[3] = {0.0f, 0.0f, 1.0f};
  float x_axis[3], y_axis[3], z_axis[3];
  negate_v3_v3(z_axis, forward);
  cross_v3_v3v3(x_axis, up, z_axis);
  normalize_v3(x_axis);
  cross_v3_v3v3(y_axis, z_axis, x_axis);

  float(*mat)[4] = state->ui_panel.mat_base;
  unit_m4(mat);
  copy_v3_v3(mat[0], x_axis);
  copy_v3_v3(mat[1], y_axis);
  copy_v3_v3(mat[2], z_axis);
  madd_v3_v3v3fl(mat[3], viewer_mat[3], forward, ui_panel_distance);
  mat[3][2] -= ui_panel_height_offset;

  state->ui_panel.is_placed = true;
  return true;
}

/**
 * Intersect a controller aim ray (base space) with the panel.
 * \param unbounded: Also return hits outside of the panel rectangle (for dragging).
 */
static bool wm_xr_ui_panel_ray_hit(const wmXrUiPanelState &panel,
                                   const float panel_imat[4][4],
                                   const float aim_mat_base[4][4],
                                   const bool unbounded,
                                   float r_uv[2],
                                   float r_hit_base[3])
{
  float origin[3], dir[3];
  mul_v3_m4v3(origin, panel_imat, aim_mat_base[3]);
  /* The aim pose points along its negative Z axis. */
  negate_v3_v3(dir, aim_mat_base[2]);
  mul_mat3_m4_v3(panel_imat, dir);

  if (fabsf(dir[2]) < 1e-6f) {
    return false;
  }
  const float t = -origin[2] / dir[2];
  if (t <= 0.0f) {
    return false;
  }

  float hit[3];
  madd_v3_v3v3fl(hit, origin, dir, t);

  r_uv[0] = hit[0] / panel.size[0] + 0.5f;
  r_uv[1] = hit[1] / panel.size[1] + 0.5f;
  if (!unbounded && (r_uv[0] < 0.0f || r_uv[0] > 1.0f || r_uv[1] < 0.0f || r_uv[1] > 1.0f)) {
    return false;
  }

  mul_v3_m4v3(r_hit_base, panel.mat_base, hit);
  return true;
}

static void wm_xr_ui_panel_uv_to_window_xy(const wmXrUiPanelState &panel,
                                           const float uv[2],
                                           int r_xy[2])
{
  r_xy[0] = int(uv[0] * float(panel.win_size[0]));
  r_xy[1] = int(uv[1] * float(panel.win_size[1]));
}

static wmXrController *wm_xr_ui_panel_controller_find(wmXrSessionState *state,
                                                      const char *subaction_path)
{
  if (subaction_path[0] == '\0') {
    return nullptr;
  }
  return static_cast<wmXrController *>(BLI_findstring(
      &state->controllers, subaction_path, offsetof(wmXrController, subaction_path)));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Window Capture
 * \{ */

void wm_xr_ui_panel_window_draw_post(bContext *C, wmWindowManager *wm, wmWindow *win)
{
  if (!wm->xr.runtime) {
    return;
  }
  wmXrUiPanelState &panel = wm->xr.runtime->session_state.ui_panel;
  if (!panel.is_enabled || panel.win != win) {
    return;
  }

  wm_draw_window_to_offscreen(C, win, &panel.offscreen);
  if (panel.offscreen) {
    panel.win_size[0] = GPU_offscreen_width(panel.offscreen);
    panel.win_size[1] = GPU_offscreen_height(panel.offscreen);
    panel.size[0] = float(panel.win_size[0]) * ui_panel_size_per_pixel;
    panel.size[1] = float(panel.win_size[1]) * ui_panel_size_per_pixel;
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Input
 * \{ */

/** Controller aim matrix in base space, with scale removed. */
static void wm_xr_ui_panel_controller_mat_get(const wmXrController &controller, float r_mat[4][4])
{
  copy_m4_m4(r_mat, controller.aim_mat_base);
  normalize_m4(r_mat);
}

/**
 * Find the closest interactive button to \a xy (window coordinates) and move \a xy onto it, if
 * \a xy is not over a button already and the button is within #ui_panel_snap_radius.
 * Pop-up regions (menus) are tested first, since they are drawn on top.
 */
static void wm_xr_ui_panel_snap_to_button(wmWindow *win, int xy[2])
{
  bScreen *screen = WM_window_get_active_screen(win);
  if (!screen) {
    return;
  }

  const float pt[2] = {float(xy[0]), float(xy[1])};
  float best_dist = ui_panel_snap_radius;
  float best_pt[2];
  bool found = false;
  bool inside = false;

  auto test_region = [&](ARegion *region) {
    if (inside || !region->runtime->visible) {
      return;
    }
    rcti region_rect = region->winrct;
    BLI_rcti_pad(&region_rect, int(ui_panel_snap_radius), int(ui_panel_snap_radius));
    if (!BLI_rcti_isect_pt_v(&region_rect, xy)) {
      return;
    }
    rctf region_rctf;
    BLI_rctf_rcti_copy(&region_rctf, &region->winrct);

    for (ui::Block &block : region->runtime->uiblocks) {
      for (const std::unique_ptr<ui::Button> &but : block.buttons_ptrs) {
        if (!ui::button_is_interactive(but.get(), false)) {
          continue;
        }
        rctf rect;
        ui::block_to_window_rctf(region, &block, &rect, &but->rect);
        /* Only the part of the button that is visible in the region. */
        if (!BLI_rctf_isect(&rect, &region_rctf, &rect)) {
          continue;
        }
        if (BLI_rctf_isect_pt_v(&rect, pt)) {
          inside = true;
          return;
        }
        /* Closest point inside the button, slightly inset so it is not on the edge. */
        const float inset_x = min_ff(2.0f, BLI_rctf_size_x(&rect) * 0.5f);
        const float inset_y = min_ff(2.0f, BLI_rctf_size_y(&rect) * 0.5f);
        const float closest[2] = {clamp_f(pt[0], rect.xmin + inset_x, rect.xmax - inset_x),
                                  clamp_f(pt[1], rect.ymin + inset_y, rect.ymax - inset_y)};
        const float dist = len_v2v2(pt, closest);
        if (dist < best_dist) {
          best_dist = dist;
          copy_v2_v2(best_pt, closest);
          found = true;
        }
      }
    }
  };

  /* Pop-ups (menus, search, tooltips) take precedence: when the cursor is over one, don't snap
   * to buttons underneath it. */
  for (ARegion &region : screen->regionbase) {
    if (region.runtime->visible && BLI_rcti_isect_pt_v(&region.winrct, xy)) {
      found = false;
      best_dist = ui_panel_snap_radius;
      test_region(&region);
      if (found && !inside) {
        xy[0] = int(best_pt[0]);
        xy[1] = int(best_pt[1]);
      }
      return;
    }
  }
  for (ARegion &region : screen->regionbase) {
    test_region(&region);
  }
  ED_screen_areas_iter (win, screen, area) {
    for (ARegion &region : area->regionbase) {
      test_region(&region);
    }
  }

  if (found && !inside) {
    xy[0] = int(best_pt[0]);
    xy[1] = int(best_pt[1]);
  }
}

static void wm_xr_ui_panel_cursor_move(wmXrUiPanelState &panel, const int xy[2])
{
  if (!panel.has_cursor || xy[0] != panel.cursor_xy[0] || xy[1] != panel.cursor_xy[1]) {
    wm_event_add_xr_ui_mouse(panel.win, MOUSEMOVE, KM_NOTHING, xy);
    copy_v2_v2_int(panel.cursor_xy, xy);
    panel.has_cursor = true;
  }
}

/** Cursor position for a controller: smoothed hit location, snapped unless dragging. */
static void wm_xr_ui_panel_controller_cursor_get(const wmXrUiPanelState &panel,
                                                 const wmXrController &controller,
                                                 int r_xy[2])
{
  wm_xr_ui_panel_uv_to_window_xy(panel, controller.ui_panel_uv, r_xy);
  if (panel.press_path[0] == '\0') {
    wm_xr_ui_panel_snap_to_button(panel.win, r_xy);
  }
}

void wm_xr_ui_panel_actions_update(const wmWindowManager *wm, wmXrSessionState *state)
{
  wmXrUiPanelState &panel = state->ui_panel;

  for (wmXrController &controller : state->controllers) {
    controller.ui_panel_hit = false;
  }

  if (!panel.is_enabled) {
    return;
  }
  if (!wm_xr_ui_panel_window_is_valid(wm, panel.win)) {
    /* Window was closed. */
    wm_xr_ui_panel_disable(state);
    return;
  }
  if (!panel.is_placed && !wm_xr_ui_panel_place(state)) {
    return;
  }
  if (panel.win_size[0] < 1 || panel.win_size[1] < 1) {
    /* Window not captured yet. */
    return;
  }

  /* Move the panel with the grabbing controller. */
  if (panel.grab_path[0] != '\0') {
    const wmXrController *controller = wm_xr_ui_panel_controller_find(state, panel.grab_path);
    if (!controller) {
      panel.grab_path[0] = '\0';
    }
    else if (controller->aim_active) {
      float controller_mat[4][4];
      wm_xr_ui_panel_controller_mat_get(*controller, controller_mat);
      mul_m4_m4m4(panel.mat_base, controller_mat, panel.grab_offset);
    }
  }

  float panel_imat[4][4], nav_mat[4][4];
  invert_m4_m4(panel_imat, panel.mat_base);
  wm_xr_pose_scale_to_mat(&state->nav_pose, state->viewer_scale, nav_mat);

  wmXrController *pointer = nullptr;
  for (wmXrController &controller : state->controllers) {
    const bool was_hit = controller.ui_panel_uv_valid;
    controller.ui_panel_uv_valid = false;
    if (!controller.aim_active) {
      continue;
    }
    const bool is_pressing = STREQ(panel.press_path, controller.subaction_path);
    float uv[2], hit_base[3];
    if (!wm_xr_ui_panel_ray_hit(
            panel, panel_imat, controller.aim_mat_base, is_pressing, uv, hit_base))
    {
      continue;
    }

    /* Smooth small movements (hand tremor), follow large ones directly. */
    if (was_hit) {
      const float delta_px[2] = {(uv[0] - controller.ui_panel_uv[0]) * float(panel.win_size[0]),
                                 (uv[1] - controller.ui_panel_uv[1]) * float(panel.win_size[1])};
      const float fac = clamp_f(
          len_v2(delta_px) / ui_panel_smooth_distance, ui_panel_smooth_min_factor, 1.0f);
      interp_v2_v2v2(controller.ui_panel_uv, controller.ui_panel_uv, uv, fac);
    }
    else {
      copy_v2_v2(controller.ui_panel_uv, uv);
    }
    controller.ui_panel_uv_valid = true;
    controller.ui_panel_hit = true;

    /* Ray end point (world space) at the smoothed location. */
    const float local[3] = {(controller.ui_panel_uv[0] - 0.5f) * panel.size[0],
                            (controller.ui_panel_uv[1] - 0.5f) * panel.size[1],
                            0.0f};
    mul_v3_m4v3(hit_base, panel.mat_base, local);
    mul_v3_m4v3(controller.ui_panel_hit_loc, nav_mat, hit_base);

    /* The pressing controller always wins, then the one that moved the cursor last. */
    if (is_pressing) {
      pointer = &controller;
    }
    else if (panel.press_path[0] == '\0' &&
             (!pointer || STREQ(panel.pointer_path, controller.subaction_path)))
    {
      pointer = &controller;
    }
  }

  if (pointer) {
    int xy[2];
    wm_xr_ui_panel_controller_cursor_get(panel, *pointer, xy);
    wm_xr_ui_panel_cursor_move(panel, xy);
    STRNCPY(panel.pointer_path, pointer->subaction_path);

    /* Repeated scrolling while the thumbstick is held. */
    if (pointer->ui_panel_scroll_dir != 0) {
      const double time = BLI_time_now_seconds();
      if (time >= pointer->ui_panel_scroll_next_time) {
        wm_event_add_xr_ui_mouse(panel.win,
                                 (pointer->ui_panel_scroll_dir > 0) ? WHEELUPMOUSE :
                                                                      WHEELDOWNMOUSE,
                                 KM_PRESS,
                                 panel.cursor_xy);
        pointer->ui_panel_scroll_next_time = time + ui_panel_scroll_interval;
      }
    }
  }
  else if (panel.has_cursor && panel.press_path[0] == '\0') {
    /* Cursor left the panel: move it out of the window so hover highlights are cleared. */
    const int xy[2] = {-1, -1};
    wm_event_add_xr_ui_mouse(panel.win, MOUSEMOVE, KM_NOTHING, xy);
    panel.has_cursor = false;
  }
}

static void wm_xr_ui_panel_click(wmXrSessionState *state,
                                 const char *subaction_path,
                                 const short val)
{
  wmXrUiPanelState &panel = state->ui_panel;

  if (val == KM_PRESS) {
    /* Modal XR actions send press events every update while held, only use the first one. */
    if (panel.press_path[0] != '\0') {
      return;
    }
    const wmXrController *controller = wm_xr_ui_panel_controller_find(state, subaction_path);
    if (!controller || !controller->ui_panel_hit) {
      return;
    }
    if (!STREQ(panel.pointer_path, subaction_path) || !panel.has_cursor) {
      int xy[2];
      wm_xr_ui_panel_controller_cursor_get(panel, *controller, xy);
      wm_xr_ui_panel_cursor_move(panel, xy);
    }
    wm_event_add_xr_ui_mouse(panel.win, LEFTMOUSE, KM_PRESS, panel.cursor_xy);
    STRNCPY(panel.press_path, subaction_path);
    STRNCPY(panel.pointer_path, subaction_path);
  }
  else if (val == KM_RELEASE && STREQ(panel.press_path, subaction_path)) {
    wm_event_add_xr_ui_mouse(panel.win, LEFTMOUSE, KM_RELEASE, panel.cursor_xy);
    panel.press_path[0] = '\0';
  }
}

static void wm_xr_ui_panel_grab(wmXrSessionState *state,
                                const char *subaction_path,
                                const short val)
{
  wmXrUiPanelState &panel = state->ui_panel;

  if (val == KM_PRESS) {
    if (panel.grab_path[0] != '\0') {
      return;
    }
    const wmXrController *controller = wm_xr_ui_panel_controller_find(state, subaction_path);
    if (!controller || !controller->ui_panel_hit || !panel.is_placed) {
      return;
    }
    float controller_mat[4][4], controller_imat[4][4];
    wm_xr_ui_panel_controller_mat_get(*controller, controller_mat);
    invert_m4_m4(controller_imat, controller_mat);
    mul_m4_m4m4(panel.grab_offset, controller_imat, panel.mat_base);
    STRNCPY(panel.grab_path, subaction_path);
  }
  else if (val == KM_RELEASE && STREQ(panel.grab_path, subaction_path)) {
    panel.grab_path[0] = '\0';
  }
}

static void wm_xr_ui_panel_scroll(wmXrSessionState *state,
                                  const wmXrAction *action,
                                  const char *subaction_path,
                                  const short val)
{
  wmXrController *controller = wm_xr_ui_panel_controller_find(state, subaction_path);
  if (!controller) {
    return;
  }

  int direction = XR_UI_SCROLL_UP;
  if (action->op_properties) {
    if (const IDProperty *prop = IDP_GetPropertyFromGroup_null(action->op_properties, "direction"))
    {
      if (prop->type == IDP_INT) {
        direction = IDP_int_get(prop);
      }
    }
  }
  const int dir = (direction == XR_UI_SCROLL_DOWN) ? -1 : 1;

  if (val == KM_PRESS) {
    if (controller->ui_panel_scroll_dir == 0 && controller->ui_panel_hit) {
      controller->ui_panel_scroll_dir = dir;
      /* First step on the next update. */
      controller->ui_panel_scroll_next_time = 0.0;
    }
  }
  else if (val == KM_RELEASE && controller->ui_panel_scroll_dir == dir) {
    controller->ui_panel_scroll_dir = 0;
  }
}

bool wm_xr_ui_panel_action_handle(const wmWindowManager *wm,
                                  wmXrSessionState *state,
                                  const wmXrAction *action,
                                  const char *subaction_path,
                                  const short val)
{
  if (!action->ot) {
    return false;
  }
  const char *idname = action->ot->idname;
  const bool is_click = STREQ(idname, ui_click_ot_idname);
  const bool is_grab = STREQ(idname, ui_grab_ot_idname);
  const bool is_scroll = STREQ(idname, ui_scroll_ot_idname);
  if (!(is_click || is_grab || is_scroll)) {
    return false;
  }

  wmXrUiPanelState &panel = state->ui_panel;
  if (val == KM_NOTHING || !panel.is_enabled || !wm_xr_ui_panel_window_is_valid(wm, panel.win)) {
    return true;
  }

  if (is_click) {
    wm_xr_ui_panel_click(state, subaction_path, val);
  }
  else if (is_grab) {
    wm_xr_ui_panel_grab(state, subaction_path, val);
  }
  else {
    wm_xr_ui_panel_scroll(state, action, subaction_path, val);
  }
  return true;
}

bool wm_xr_ui_panel_controller_is_captured(const wmXrSessionState *state,
                                           const char *subaction_path)
{
  const wmXrUiPanelState &panel = state->ui_panel;
  if (!panel.is_enabled) {
    return false;
  }
  if (STREQ(panel.press_path, subaction_path) || STREQ(panel.grab_path, subaction_path)) {
    return true;
  }
  const wmXrController *controller = static_cast<const wmXrController *>(BLI_findstring(
      &state->controllers, subaction_path, offsetof(wmXrController, subaction_path)));
  return controller && controller->ui_panel_hit;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Drawing
 * \{ */

void wm_xr_ui_panel_draw(const wmXrSessionState *state)
{
  const wmXrUiPanelState &panel = state->ui_panel;
  if (!panel.is_enabled || !panel.is_placed || !panel.offscreen) {
    return;
  }

  float nav_mat[4][4], mat[4][4];
  wm_xr_pose_scale_to_mat(
      &state->nav_pose_last_actions_sync, state->viewer_scale_last_actions_sync, nav_mat);
  mul_m4_m4m4(mat, nav_mat, panel.mat_base);

  const float half_x = panel.size[0] * 0.5f;
  const float half_y = panel.size[1] * 0.5f;

  GPU_matrix_push();
  GPU_matrix_mul(mat);
  GPU_depth_test(GPU_DEPTH_LESS_EQUAL);

  /* Opaque backdrop (also outlines the panel), the window texture may contain transparency. */
  {
    const float border = (panel.grab_path[0] != '\0') ? 0.008f : 0.004f;
    uint pos = GPU_vertformat_attr_add(immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);
    immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
    if (panel.grab_path[0] != '\0') {
      /* Highlight the frame while the panel is moved. */
      immUniformColor4fv(wmXrUiPanelState::accent_color);
    }
    else {
      immUniformColor4f(0.1f, 0.1f, 0.1f, 1.0f);
    }
    GPU_blend(GPU_BLEND_NONE);
    immRectf(pos, -half_x - border, -half_y - border, half_x + border, half_y + border);
    immUnbindProgram();
  }

  /* Window contents. */
  {
    GPUVertFormat *format = immVertexFormat();
    uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);
    uint texco = GPU_vertformat_attr_add(format, "texCoord", gpu::VertAttrType::SFLOAT_32_32);

    GPU_blend(GPU_BLEND_ALPHA_PREMULT);
    immBindBuiltinProgram(GPU_SHADER_3D_IMAGE_COLOR);
    immUniformColor4f(1.0f, 1.0f, 1.0f, 1.0f);

    gpu::Texture *texture = GPU_offscreen_color_texture(panel.offscreen);
    const GPUSamplerExtendMode extend = GPU_SAMPLER_EXTEND_MODE_CLAMP_TO_BORDER;
    immBindTextureSampler("image", texture, {GPU_SAMPLER_FILTERING_LINEAR, extend, extend});

    GPU_matrix_translate_3f(0.0f, 0.0f, 0.0005f);
    const rctf rect = {-half_x, half_x, -half_y, half_y};
    const rctf uv = {0.0f, 1.0f, 0.0f, 1.0f};
    immRectf_with_texco(pos, texco, rect, uv);

    immUnbindProgram();
  }

  /* Cursor dots where controllers point at the panel. */
  {
    uint pos = GPU_vertformat_attr_add(immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);
    immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
    GPU_blend(GPU_BLEND_NONE);
    GPU_matrix_translate_3f(0.0f, 0.0f, 0.0005f);

    const float dot = 0.003f;
    for (const wmXrController &controller : state->controllers) {
      if (!controller.ui_panel_hit) {
        continue;
      }
      const bool is_pressing = STREQ(panel.press_path, controller.subaction_path);
      if (is_pressing) {
        immUniformColor4fv(wmXrUiPanelState::accent_color);
      }
      else {
        immUniformColor4fv(wmXrUiPanelState::hover_color);
      }
      const float x = (controller.ui_panel_uv[0] - 0.5f) * panel.size[0];
      const float y = (controller.ui_panel_uv[1] - 0.5f) * panel.size[1];
      immRectf(pos, x - dot, y - dot, x + dot, y + dot);
    }
    immUnbindProgram();
  }

  GPU_matrix_pop();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Operators
 * \{ */

static bool wm_xr_ui_panel_toggle_poll(bContext *C)
{
  return CTX_wm_window(C) != nullptr;
}

static wmOperatorStatus wm_xr_ui_panel_toggle_exec(bContext *C, wmOperator *op)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  wmWindow *win = CTX_wm_window(C);

  if (!WM_xr_session_is_ready(&wm->xr)) {
    BKE_report(op->reports, RPT_ERROR, "Start a VR session first");
    return OPERATOR_CANCELLED;
  }

  wmXrSessionState *state = &wm->xr.runtime->session_state;
  wmXrUiPanelState &panel = state->ui_panel;

  if (panel.is_enabled && panel.win == win) {
    wm_xr_ui_panel_disable_and_restore(wm, state);
    return OPERATOR_FINISHED;
  }

  wm_xr_ui_panel_disable_and_restore(wm, state);
  panel.is_enabled = true;
  panel.win = win;
  panel.win_size[0] = panel.win_size[1] = 0;
  /* Placed in front of the viewer on the next actions update. */
  panel.is_placed = false;

  wm_xr_ui_panel_window_ui_scale_set(win, RNA_float_get(op->ptr, "ui_scale"));
  /* Make sure the window is redrawn, so its contents are captured. */
  wm_xr_ui_panel_window_tag_redraw(win);

  return OPERATOR_FINISHED;
}

static void WM_OT_xr_ui_panel_toggle(wmOperatorType *ot)
{
  ot->name = "Toggle Window in VR";
  ot->idname = "WM_OT_xr_ui_panel_toggle";
  ot->description =
      "Show this window as a panel inside the running VR session and operate it with the "
      "controllers (experimental), or hide it if already shown";

  ot->exec = wm_xr_ui_panel_toggle_exec;
  ot->poll = wm_xr_ui_panel_toggle_poll;

  rna::StructBuilder srna = ot->srna;
  srna.add_float("ui_scale")
      .label("UI Scale")
      .description(
          "Interface scale of this window while it is shown in VR, on top of the preference "
          "(larger buttons are easier to hit with a controller)")
      .default_value(1.5f)
      .range(0.5f, 4.0f)
      .soft_range(0.5f, 3.0f);
}

/**
 * The panel actions are handled by the XR session directly (see
 * #wm_xr_ui_panel_action_handle()), their operators only need to exist (and be modal, so the
 * XR action reports both press and release).
 */
static wmOperatorStatus wm_xr_ui_action_invoke(bContext * /*C*/,
                                               wmOperator * /*op*/,
                                               const wmEvent * /*event*/)
{
  return OPERATOR_PASS_THROUGH;
}

static wmOperatorStatus wm_xr_ui_action_modal(bContext * /*C*/,
                                              wmOperator * /*op*/,
                                              const wmEvent * /*event*/)
{
  return OPERATOR_PASS_THROUGH;
}

static void wm_xr_ui_action_ot_init(wmOperatorType *ot)
{
  ot->invoke = wm_xr_ui_action_invoke;
  ot->modal = wm_xr_ui_action_modal;
  ot->flag = OPTYPE_INTERNAL;
}

static void WM_OT_xr_ui_click(wmOperatorType *ot)
{
  ot->name = "XR UI Click";
  ot->idname = ui_click_ot_idname;
  ot->description =
      "Click on the window shown in VR with the controller that points at it. Meant to be "
      "assigned to an XR action";
  wm_xr_ui_action_ot_init(ot);
}

static void WM_OT_xr_ui_grab(wmOperatorType *ot)
{
  ot->name = "XR UI Grab";
  ot->idname = ui_grab_ot_idname;
  ot->description =
      "Move the window shown in VR with the controller that points at it. Meant to be "
      "assigned to an XR action";
  wm_xr_ui_action_ot_init(ot);
}

static void WM_OT_xr_ui_scroll(wmOperatorType *ot)
{
  ot->name = "XR UI Scroll";
  ot->idname = ui_scroll_ot_idname;
  ot->description =
      "Scroll the window shown in VR at the location the controller points at. Meant to be "
      "assigned to an XR action";
  wm_xr_ui_action_ot_init(ot);

  static const EnumPropertyItem directions[] = {
      {XR_UI_SCROLL_UP, "UP", 0, "Up", "Scroll up (mouse wheel up)"},
      {XR_UI_SCROLL_DOWN, "DOWN", 0, "Down", "Scroll down (mouse wheel down)"},
      {0, nullptr, 0, nullptr, nullptr},
  };
  rna::StructBuilder srna = ot->srna;
  srna.add_enum("direction")
      .label("Direction")
      .description("Scroll direction")
      .items(directions)
      .default_value(XR_UI_SCROLL_UP);
}

void wm_xr_ui_panel_operatortypes_register()
{
  WM_operatortype_append(WM_OT_xr_ui_panel_toggle);
  WM_operatortype_append(WM_OT_xr_ui_click);
  WM_operatortype_append(WM_OT_xr_ui_grab);
  WM_operatortype_append(WM_OT_xr_ui_scroll);
}

/** \} */

}  // namespace blender
