/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Window Touch (experimental)
 *
 * Windows within reach are used like a tablet: when the tip of a controller (the end of the tool
 * in the hand) is at a window, the cursor follows the tip instead of the ray. Touching alone never
 * clicks, the trigger does. With both tips on the same view, holding both triggers and moving the
 * hands apart zooms and pans its contents.
 *
 * The tip is on the ray. So right at the window both give the same location, in front of it they
 * are blended by the distance, and the cursor never jumps.
 */

#include <algorithm>
#include <cmath>
#include <cstring>

#include "BLI_listbase.hh"
#include "BLI_math_base_c.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_rect.hh"
#include "BLI_string_utf8.hh"
#include "BLI_time.hh"

#include "BKE_context.hh"
#include "BKE_screen.hh"
#include "BKE_wm_runtime.hh"

#include "DNA_screen_types.h"
#include "DNA_space_types.h"
#include "DNA_windowmanager_types.h"

#include "ED_image.hh"
#include "ED_node.hh"
#include "ED_screen.hh"

#include "UI_interface.hh"
#include "UI_view2d.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "interface_intern.hh"
#include "wm_xr_intern.hh"

namespace blender {

/* Distances of the tip to the window in meters, positive in front of it. */

/** Up to here the cursor is exactly at the tip. */
static constexpr float touch_blend_near = 0.015f;
/** From here on only the ray counts. */
static constexpr float touch_blend_far = 0.04f;
/** The tip reaches the window (vibration), and leaves it again a bit further away. */
static constexpr float touch_start = 0.01f;
static constexpr float touch_end = 0.025f;
/** How far the tip can be pushed through the window, and at most to begin with. */
static constexpr float touch_depth_max = 0.08f;
static constexpr float touch_depth_start_max = 0.03f;
/** Behind the window the tip is blended out over this distance if the ray still hits it. */
static constexpr float touch_blend_behind = 0.02f;

/** Shortest time between vibrations for changed buttons (seconds). */
static constexpr double touch_haptic_interval = 0.06;
/** A menu opened in front of a window is at least this far in front of it. */
static constexpr float touch_menu_offset = 0.06f;
/** Snapping to sockets: largest distance in pixels, like for buttons. */
static constexpr float touch_socket_distance = 24.0f;
/** Two hands: below this distance (pixels) they don't zoom. */
static constexpr float pinch_distance_min = 30.0f;

/* -------------------------------------------------------------------- */
/** \name Touching
 * \{ */

/** Tip of the controller relative to a panel (meters, the origin is at the panel center). */
static void wm_xr_ui_touch_tip_local(const wmXrController &controller,
                                     const wmXrUiPanel &panel,
                                     float r_tip[3],
                                     float r_dir[3])
{
  float tip[3], imat[4][4];
  negate_v3_v3(r_dir, controller.aim_mat_base[2]);
  normalize_v3(r_dir);
  madd_v3_v3v3fl(tip, controller.aim_mat_base[3], r_dir, wm_xr_direct_tool_length_get());
  invert_m4_m4(imat, panel.mat_base);
  mul_v3_m4v3(r_tip, imat, tip);
  mul_mat3_m4_v3(imat, r_dir);
}

static bool wm_xr_ui_touch_tip_on_panel(const wmXrUiPanel &panel, const float tip[3])
{
  if (fabsf(tip[0]) <= panel.size[0] * 0.5f && fabsf(tip[1]) <= panel.size[1] * 0.5f) {
    return true;
  }
  if (BLI_rcti_is_empty(&panel.popup_rect)) {
    return false;
  }
  /* Menus can extend past the window. */
  return BLI_rcti_isect_pt(&panel.popup_rect,
                           int((tip[0] / panel.size[0] + 0.5f) * float(panel.win_size[0])),
                           int((tip[1] / panel.size[1] + 0.5f) * float(panel.win_size[1])));
}

bool wm_xr_ui_touch_hit(const wmXrController &controller,
                        const wmXrUiPanel &panel,
                        const int panel_index,
                        const bool is_forced,
                        const bool has_ray,
                        float local[3],
                        wmXrUiTouch *r_touch)
{
  *r_touch = {};

  if (STREQ(panel.grab_path, controller.subaction_path) ||
      (panel.anchor == XR_UI_PANEL_ANCHOR_HAND &&
       STREQ(panel.anchor_path, controller.subaction_path)))
  {
    /* The panel moves with this hand, it can't touch it. */
    return has_ray;
  }

  float tip[3], dir[3];
  wm_xr_ui_touch_tip_local(controller, panel, tip, dir);
  const bool was_used = controller.ui_touch.fac > 0.0f &&
                        controller.ui_touch.panel_index == panel_index;

  if (is_forced) {
    /* A button is held: keep what it started with, however the hand moves. */
    *r_touch = was_used ? controller.ui_touch : wmXrUiTouch{};
    r_touch->panel_index = panel_index;
    if (r_touch->fac <= 0.0f) {
      return has_ray;
    }
    if (!has_ray && r_touch->fac < 1.0f) {
      /* Stay where the cursor is. */
      local[0] = (controller.ui_panel_uv[0] - 0.5f) * panel.size[0];
      local[1] = (controller.ui_panel_uv[1] - 0.5f) * panel.size[1];
      local[2] = 0.0f;
      return true;
    }
  }
  else {
    const float depth_max = was_used ? touch_depth_max : touch_depth_start_max;
    if (tip[2] >= touch_blend_far || tip[2] <= -depth_max ||
        /* Not with the back of the controller. */
        dir[2] > 0.3f || !wm_xr_ui_touch_tip_on_panel(panel, tip))
    {
      return has_ray;
    }
    r_touch->panel_index = panel_index;
    r_touch->is_touching = tip[2] <= ((was_used && controller.ui_touch.is_touching) ? touch_end :
                                                                                      touch_start);
    r_touch->fac = 1.0f;
    /* If the ray misses the window there is nothing to blend with. */
    if (has_ray && fabsf(local[0]) <= panel.size[0] * 0.5f &&
        fabsf(local[1]) <= panel.size[1] * 0.5f)
    {
      float fac;
      if (tip[2] > 0.0f) {
        fac = (touch_blend_far - tip[2]) / (touch_blend_far - touch_blend_near);
      }
      else {
        fac = (tip[2] + touch_depth_max) / touch_blend_behind;
      }
      fac = clamp_f(fac, 0.0f, 1.0f);
      r_touch->fac = fac * fac * (3.0f - 2.0f * fac);
    }
  }

  if (has_ray) {
    interp_v2_v2v2(local, local, tip, r_touch->fac);
  }
  else {
    copy_v2_v2(local, tip);
  }
  local[2] = 0.0f;
  return true;
}

/** Identify the button at a location (window coordinates) by its center. */
static bool wm_xr_ui_touch_button_at(const wmWindow *win, const int xy[2], int r_center[2])
{
  const bScreen *screen = WM_window_get_active_screen(win);
  if (!screen) {
    return false;
  }
  auto test_region = [&](const ARegion &region) {
    for (const ui::Block &block : region.runtime->uiblocks) {
      for (const std::unique_ptr<ui::Button> &but : block.buttons_ptrs) {
        if (!ui::button_is_interactive(but.get(), false)) {
          continue;
        }
        rctf rect;
        ui::block_to_window_rctf(&region, &block, &rect, &but->rect);
        if (BLI_rctf_isect_pt(&rect, float(xy[0]), float(xy[1]))) {
          r_center[0] = int(BLI_rctf_cent_x(&rect));
          r_center[1] = int(BLI_rctf_cent_y(&rect));
          return true;
        }
      }
    }
    return false;
  };
  for (const ARegion &region : screen->regionbase) {
    if (region.runtime->visible && BLI_rcti_isect_pt_v(&region.winrct, xy)) {
      return test_region(region);
    }
  }
  const ScrArea *area = BKE_screen_find_area_xy(screen, SPACE_TYPE_ANY, xy);
  const ARegion *region = area ? ED_area_find_region_xy_visual(area, RGN_TYPE_ANY, xy) : nullptr;
  return region && test_region(*region);
}

void wm_xr_ui_touch_feedback(wmWindowManager *wm,
                             const wmXrSessionState *state,
                             wmXrController &controller,
                             const wmXrUiPanel &panel,
                             const int xy[2])
{
  if (!controller.ui_touch.is_touching || controller.gesture_action ||
      wm_xr_tool_window_is_pressed_by(state, controller))
  {
    /* Not close to it, or the hand works in the scene and only passes the window. */
    controller.ui_touch_felt = false;
    controller.ui_touch_has_button = false;
    return;
  }

  int center[2] = {0, 0};
  const bool has_button = wm_xr_ui_touch_button_at(panel.win, xy, center);
  const bool is_new_button = has_button && (!controller.ui_touch_has_button ||
                                            center[0] != controller.ui_touch_button[0] ||
                                            center[1] != controller.ui_touch_button[1]);
  const bool is_new_touch = !controller.ui_touch_felt;
  controller.ui_touch_felt = true;
  controller.ui_touch_has_button = has_button;
  copy_v2_v2_int(controller.ui_touch_button, center);

  if ((!is_new_touch && !is_new_button) || panel.press_path[0] != '\0') {
    return;
  }
  const double time = BLI_time_now_seconds();
  if (!is_new_touch && time - controller.ui_touch_haptic_time < touch_haptic_interval) {
    return;
  }
  controller.ui_touch_haptic_time = time;
  wm_xr_tools_haptic(&wm->xr, state, controller.subaction_path, XR_HAPTIC_HOVER);
}

void wm_xr_ui_touch_menu_location(const wmXrUiPanelState &ui,
                                  const wmXrController &controller,
                                  float location[3])
{
  if (ui.panels_hidden || controller.ui_panel_index == -1) {
    return;
  }
  const wmXrUiPanel &panel = ui.panels[controller.ui_panel_index];
  if (!panel.win || !panel.is_placed) {
    return;
  }
  float imat[4][4], local[3];
  invert_m4_m4(imat, panel.mat_base);
  mul_v3_m4v3(local, imat, location);
  if (local[2] < touch_menu_offset) {
    local[2] = touch_menu_offset;
    mul_v3_m4v3(location, panel.mat_base, local);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Views in Windows
 * \{ */

/** The region with contents that can be zoomed, null if there is none at the location. */
static ARegion *wm_xr_ui_touch_view_at(const wmWindow *win, const int xy[2], ScrArea **r_area)
{
  const bScreen *screen = WM_window_get_active_screen(win);
  if (!screen) {
    return nullptr;
  }
  for (const ARegion &region : screen->regionbase) {
    if (region.runtime->visible && BLI_rcti_isect_pt_v(&region.winrct, xy)) {
      /* A menu. */
      return nullptr;
    }
  }
  ScrArea *area = BKE_screen_find_area_xy(screen, SPACE_TYPE_ANY, xy);
  if (!area || !ELEM(area->spacetype,
                     SPACE_NODE,
                     SPACE_IMAGE,
                     SPACE_GRAPH,
                     SPACE_ACTION,
                     SPACE_NLA,
                     SPACE_SEQ))
  {
    return nullptr;
  }
  ARegion *region = ED_area_find_region_xy_visual(area, RGN_TYPE_ANY, xy);
  if (!region || !(region->regiontype == RGN_TYPE_WINDOW ||
                   (region->regiontype == RGN_TYPE_PREVIEW && area->spacetype == SPACE_SEQ)))
  {
    return nullptr;
  }
  *r_area = area;
  return region;
}

float wm_xr_ui_touch_socket_snap(const wmWindow *win, const int xy[2], int r_xy[2])
{
  ScrArea *area;
  ARegion *region = wm_xr_ui_touch_view_at(win, xy, &area);
  if (!region || area->spacetype != SPACE_NODE) {
    return FLT_MAX;
  }
  const int region_xy[2] = {xy[0] - region->winrct.xmin, xy[1] - region->winrct.ymin};
  int socket_xy[2];
  if (!ed::space_node::socket_region_location_near(
          *area->spacedata.first_as<SpaceNode>(), *region, region_xy, socket_xy))
  {
    return FLT_MAX;
  }
  r_xy[0] = socket_xy[0] + region->winrct.xmin;
  r_xy[1] = socket_xy[1] + region->winrct.ymin;
  const float delta[2] = {float(r_xy[0] - xy[0]), float(r_xy[1] - xy[1])};
  const float dist = len_v2(delta);
  return (dist <= touch_socket_distance && BLI_rcti_isect_pt_v(&region->winrct, r_xy)) ? dist :
                                                                                         FLT_MAX;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Zoom with Two Hands
 * \{ */

bool wm_xr_ui_touch_pinch_is_possible(const wmXrSessionState *state,
                                      const wmXrController &controller,
                                      const int panel_index,
                                      const int xy[2])
{
  const wmXrUiPanel &panel = state->ui_panel.panels[panel_index];
  ScrArea *area;
  if (!controller.ui_touch.is_touching || !wm_xr_ui_touch_view_at(panel.win, xy, &area)) {
    return false;
  }
  for (const wmXrController &other : state->controllers) {
    if (&other != &controller && other.ui_touch.is_touching && other.ui_panel_index == panel_index)
    {
      return true;
    }
  }
  return false;
}

static void wm_xr_ui_touch_window_xy(const wmXrUiPanel &panel,
                                     const wmXrController &controller,
                                     float r_xy[2])
{
  r_xy[0] = controller.ui_panel_uv[0] * float(panel.win_size[0]);
  r_xy[1] = controller.ui_panel_uv[1] * float(panel.win_size[1]);
}

static wmXrController *wm_xr_ui_touch_controller_find(wmXrSessionState *state, const char *path)
{
  for (wmXrController &controller : state->controllers) {
    if (STREQ(controller.subaction_path, path)) {
      return &controller;
    }
  }
  return nullptr;
}

bool wm_xr_ui_touch_pinch_begin(wmXrSessionState *state,
                                wmXrController &controller,
                                const int panel_index)
{
  wmXrUiPanelState &ui = state->ui_panel;
  wmXrUiPanel &panel = ui.panels[panel_index];
  wmXrController *first = wm_xr_ui_touch_controller_find(state, panel.press_path);
  if (!first || first == &controller || !controller.ui_touch.is_touching ||
      !panel.press_is_pending || panel.press_type != LEFTMOUSE)
  {
    return false;
  }

  wmXrUiPinch &pinch = ui.pinch;
  ScrArea *area_a, *area_b;
  float xy[2][2];
  wm_xr_ui_touch_window_xy(panel, *first, xy[0]);
  wm_xr_ui_touch_window_xy(panel, controller, xy[1]);
  const int xy_a[2] = {int(xy[0][0]), int(xy[0][1])};
  const int xy_b[2] = {int(xy[1][0]), int(xy[1][1])};
  ARegion *region = wm_xr_ui_touch_view_at(panel.win, xy_a, &area_a);
  if (!region || region != wm_xr_ui_touch_view_at(panel.win, xy_b, &area_b)) {
    return false;
  }

  for (int i = 0; i < 2; i++) {
    ui::view2d_region_to_view(&region->v2d,
                              xy[i][0] - float(region->winrct.xmin),
                              xy[i][1] - float(region->winrct.ymin),
                              &pinch.start_view[i][0],
                              &pinch.start_view[i][1]);
  }
  sub_v2_v2v2(pinch.start_delta, xy[1], xy[0]);
  pinch.start_cur = region->v2d.cur;
  pinch.start_zoom = (area_a->spacetype == SPACE_IMAGE) ?
                         area_a->spacedata.first_as<SpaceImage>()->zoom :
                         1.0f;
  pinch.panel = panel_index;
  STRNCPY_UTF8(pinch.path[0], first->subaction_path);
  STRNCPY_UTF8(pinch.path[1], controller.subaction_path);
  pinch.is_active = true;

  /* Nothing was sent for the first press yet, and nothing will be. */
  panel.press_is_pending = false;
  return true;
}

bool wm_xr_ui_touch_pinch_uses(const wmXrUiPanelState &ui, const char *subaction_path)
{
  return ui.pinch.is_active &&
         (STREQ(ui.pinch.path[0], subaction_path) || STREQ(ui.pinch.path[1], subaction_path));
}

void wm_xr_ui_touch_pinch_end(wmXrUiPanelState &ui)
{
  if (!ui.pinch.is_active) {
    return;
  }
  wmXrUiPanel &panel = ui.panels[ui.pinch.panel];
  if (STREQ(panel.press_path, ui.pinch.path[0])) {
    panel.press_path[0] = '\0';
    panel.press_is_drag = false;
    panel.press_is_pending = false;
    /* The next tap is not a double click. */
    panel.press_time = 0.0;
  }
  ui.pinch = {};
}

/**
 * Size of the visible part of a view along an axis, within the zoom limits of the view.
 */
static float wm_xr_ui_touch_pinch_size(const View2D &v2d, const int axis, float size)
{
  if (v2d.keepzoom & V2D_LIMITZOOM) {
    const float win_size = float((axis == 0) ? v2d.winx : v2d.winy);
    if (v2d.maxzoom > 0.0f) {
      size = max_ff(size, win_size / v2d.maxzoom);
    }
    if (v2d.minzoom > 0.0f) {
      size = min_ff(size, win_size / v2d.minzoom);
    }
  }
  if (v2d.max[axis] > 0.0f) {
    size = min_ff(size, v2d.max[axis]);
  }
  return max_ff(size, v2d.min[axis]);
}

/** Keep the point \a view of the contents at the location \a region_xy. */
static void wm_xr_ui_touch_pinch_view2d(const wmXrUiPinch &pinch,
                                        View2D &v2d,
                                        const float view[2],
                                        const float region_xy[2],
                                        const float delta[2])
{
  const bool is_uniform = (v2d.keepzoom & V2D_KEEPASPECT) != 0;
  const float start_abs[2] = {fabsf(pinch.start_delta[0]), fabsf(pinch.start_delta[1])};
  float size[2] = {BLI_rctf_size_x(&pinch.start_cur), BLI_rctf_size_y(&pinch.start_cur)};

  if (is_uniform) {
    const float fac = max_ff(len_v2(pinch.start_delta), pinch_distance_min) /
                      max_ff(len_v2(delta), pinch_distance_min);
    /* Limit one axis and apply the same factor to the other one. */
    const float limited = wm_xr_ui_touch_pinch_size(v2d, 0, size[0] * fac) / size[0];
    size[0] *= limited;
    size[1] *= limited;
  }
  else {
    const int lock[2] = {V2D_LOCKZOOM_X, V2D_LOCKZOOM_Y};
    for (int axis = 0; axis < 2; axis++) {
      /* Only zoom in the direction of the hands, unless they are diagonal. */
      if ((v2d.keepzoom & lock[axis]) || start_abs[axis] < pinch_distance_min ||
          start_abs[axis] * 2.0f < start_abs[1 - axis])
      {
        continue;
      }
      size[axis] = wm_xr_ui_touch_pinch_size(v2d,
                                             axis,
                                             size[axis] * start_abs[axis] /
                                                 max_ff(fabsf(delta[axis]), pinch_distance_min));
    }
  }

  if ((v2d.keepofs & V2D_LOCKOFS_X) == 0) {
    const float fac = (region_xy[0] - float(v2d.mask.xmin)) / float(BLI_rcti_size_x(&v2d.mask));
    v2d.cur.xmin = view[0] - fac * size[0];
    v2d.cur.xmax = v2d.cur.xmin + size[0];
  }
  if ((v2d.keepofs & V2D_LOCKOFS_Y) == 0) {
    const float fac = (region_xy[1] - float(v2d.mask.ymin)) / float(BLI_rcti_size_y(&v2d.mask));
    v2d.cur.ymin = view[1] - fac * size[1];
    v2d.cur.ymax = v2d.cur.ymin + size[1];
  }
}

/** The view of the image editor is defined by its zoom and offset, not by the #View2D. */
static void wm_xr_ui_touch_pinch_image(const wmXrUiPinch &pinch,
                                       SpaceImage &sima,
                                       const ARegion &region,
                                       const float view[2],
                                       const float region_xy[2],
                                       const float delta[2])
{
  int size[2];
  float aspect[2];
  ED_space_image_get_size(&sima, &size[0], &size[1]);
  ED_space_image_get_aspect(&sima, &aspect[0], &aspect[1]);
  const float win_size[2] = {float(BLI_rcti_size_x(&region.winrct) + 1),
                             float(BLI_rcti_size_y(&region.winrct) + 1)};
  /* Same limits as for the mouse wheel. */
  const float win_max = max_ff(win_size[0], win_size[1]);
  const float zoom_min = win_max * 0.01f / float(max_ii(max_ii(size[0], size[1]), 1));
  const float zoom_max = win_max * 10.0f;
  const float fac = max_ff(len_v2(delta), pinch_distance_min) /
                    max_ff(len_v2(pinch.start_delta), pinch_distance_min);
  sima.zoom = clamp_f(pinch.start_zoom * fac, zoom_min, zoom_max);

  /* The inverse of the view calculated in `space_image.cc`. */
  sima.xof = float(size[0]) * aspect[0] * (view[0] - 0.5f) - 0.5f -
             (region_xy[0] - win_size[0] * 0.5f) / sima.zoom;
  sima.yof = float(size[1]) * aspect[1] * (view[1] - 0.5f) - 0.5f -
             (region_xy[1] - win_size[1] * 0.5f) / sima.zoom;
}

void wm_xr_ui_touch_pinch_update(wmWindowManager *wm, wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;
  wmXrUiPinch &pinch = ui.pinch;
  if (!pinch.is_active) {
    return;
  }
  wmXrUiPanel &panel = ui.panels[pinch.panel];
  const wmXrController *hands[2] = {wm_xr_ui_touch_controller_find(state, pinch.path[0]),
                                    wm_xr_ui_touch_controller_find(state, pinch.path[1])};
  if (!panel.win || !hands[0] || !hands[1] || !hands[0]->aim_active || !hands[1]->aim_active ||
      hands[0]->ui_panel_index != pinch.panel || hands[1]->ui_panel_index != pinch.panel ||
      !STREQ(panel.press_path, pinch.path[0]))
  {
    wm_xr_ui_touch_pinch_end(ui);
    return;
  }

  /* Regions can be created anew at any time, look for the one where the first hand began. */
  ScrArea *area = nullptr;
  ARegion *region = wm_xr_ui_touch_view_at(panel.win, panel.press_xy, &area);
  if (!region) {
    wm_xr_ui_touch_pinch_end(ui);
    return;
  }

  float xy[2][2], delta[2], center[2], view[2];
  wm_xr_ui_touch_window_xy(panel, *hands[0], xy[0]);
  wm_xr_ui_touch_window_xy(panel, *hands[1], xy[1]);
  sub_v2_v2v2(delta, xy[1], xy[0]);
  mid_v2_v2v2(center, xy[0], xy[1]);
  center[0] -= float(region->winrct.xmin);
  center[1] -= float(region->winrct.ymin);
  mid_v2_v2v2(view, pinch.start_view[0], pinch.start_view[1]);

  if (area->spacetype == SPACE_IMAGE) {
    wm_xr_ui_touch_pinch_image(
        pinch, *area->spacedata.first_as<SpaceImage>(), *region, view, center, delta);
  }
  else {
    wm_xr_ui_touch_pinch_view2d(pinch, region->v2d, view, center, delta);

    bContext *C = wm->xr.runtime->b_context;
    wmWindow *win_prev = CTX_wm_window(C);
    ScrArea *area_prev = CTX_wm_area(C);
    ARegion *region_prev = CTX_wm_region(C);
    CTX_wm_window_set(C, panel.win);
    CTX_wm_area_set(C, area);
    CTX_wm_region_set(C, region);
    ui::view2d_curRect_changed(C, &region->v2d);
    ui::view2d_sync(WM_window_get_active_screen(panel.win), area, &region->v2d, V2D_LOCK_COPY);
    CTX_wm_window_set(C, win_prev);
    CTX_wm_area_set(C, area_prev);
    CTX_wm_region_set(C, region_prev);
  }
  ED_area_tag_redraw(area);
}

/** \} */

}  // namespace blender
