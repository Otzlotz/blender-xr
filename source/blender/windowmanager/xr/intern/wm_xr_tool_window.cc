/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Tool Window (experimental)
 *
 * Makes all regular Blender tools and 3D viewport shortcuts usable in VR, without porting them
 * one by one: the controller ray is turned into the mouse of a real 3D viewport.
 *
 * The "VR Tool View" is a small window with a single 3D viewport (opened when the VR tool mode
 * #XR_TOOL_MODE_BLENDER is used). Its view is placed at the aim pose of the pointing controller,
 * looking along the ray, so the center of its main region is exactly where the ray points. Mouse
 * events at that location are sent to the window: the active tool of the toolbar (select box,
 * extrude, knife, loop cut, sculpt and paint brushes, ...), gizmos, and every shortcut of the
 * 3D viewport key-map work as on the desktop, in every mode.
 *
 * While a mouse button is held or a modal operator runs in the window (e.g. a transform started
 * with G, a sculpt stroke, box select), the view stays frozen and the cursor follows the
 * projection of the ray (at the depth of what it pointed at when the gesture started) into the
 * frozen view. So mouse movement based operators follow the hand. The trigger value is passed
 * as tablet pressure (sculpt and paint brushes).
 *
 * The window is also shown as a panel in VR: its header (mode, tool settings) and toolbar are
 * the tool palette, and menus opened in the window (context menu, Shift-A, F3 search, pie menus)
 * appear there. 3D overlays of the window (gizmos of the active tool, knife and other operator
 * drawing) are drawn in VR as well.
 */

#include "BLI_kdopbvh.hh"
#include "BLI_listbase.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_rect.hh"
#include "BLI_string.hh"

#include "BKE_context.hh"
#include "BKE_global.hh"
#include "BKE_main.hh"
#include "BKE_screen.hh"
#include "BKE_wm_runtime.hh"

#include "DEG_depsgraph.hh"

#include "DNA_screen_types.h"
#include "DNA_space_types.h"
#include "DNA_view3d_types.h"

#include "ED_space_api.hh"
#include "ED_transform_snap_object_context.hh"
#include "ED_view3d.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "wm_event_system.hh"
#include "wm_window.hh"
#include "wm_xr_intern.hh"

namespace blender {

/** Size of the tool window (desktop pixels, before the VR UI scale). */
static constexpr int tool_window_size[2] = {960, 720};
/** UI scale of the tool window while shown in VR. */
static constexpr float tool_window_ui_scale = 1.5f;
/** Focal length (mm) of the tool view, wide enough that the cursor stays in view while moving. */
static constexpr float tool_window_lens = 18.0f;
/** Depth (meters, scaled with the navigation) when the ray hits nothing. */
static constexpr float tool_window_default_depth = 1.0f;
/** Updates the view stays frozen after a click or key, until the started operator is running. */
static constexpr int tool_window_hold_updates = 4;
/** Trigger value at which the press starts (action threshold), mapped to the lowest pressure. */
static constexpr float tool_window_trigger_threshold = 0.3f;

/* -------------------------------------------------------------------- */
/** \name Utilities
 * \{ */

static bool wm_xr_tool_window_is_valid(const wmWindowManager *wm, const wmWindow *win)
{
  return win && (BLI_findindex(&wm->windows, win) != -1);
}

wmWindow *wm_xr_tool_window_get(const wmWindowManager *wm, wmXrSessionState *state)
{
  wmXrToolWindowState &tw = state->tool_window;
  if (tw.win && !wm_xr_tool_window_is_valid(wm, tw.win)) {
    /* Closed by the user. */
    tw = wmXrToolWindowState{};
  }
  return tw.win;
}

/** The 3D viewport of the tool window and its main region, false if the layout was changed. */
static bool wm_xr_tool_window_view_get(wmWindow *win,
                                       ScrArea **r_area,
                                       ARegion **r_region,
                                       View3D **r_v3d)
{
  bScreen *screen = WM_window_get_active_screen(win);
  if (!screen) {
    return false;
  }
  ScrArea *area = screen->areabase.first();
  if (!area || area->spacetype != SPACE_VIEW3D || !area->spacedata.first_) {
    return false;
  }
  ARegion *region = BKE_area_find_region_type(area, RGN_TYPE_WINDOW);
  if (!region || !region->regiondata || region->winx < 16 || region->winy < 16) {
    return false;
  }
  *r_area = area;
  *r_region = region;
  *r_v3d = static_cast<View3D *>(area->spacedata.first_);
  return true;
}

/** Pop-up regions (menus, pie menus, popovers, search) are open in the window. */
static bool wm_xr_tool_window_has_popup(wmWindow *win)
{
  bScreen *screen = WM_window_get_active_screen(win);
  return screen && !BLI_listbase_is_empty(&screen->regionbase);
}

/** A modal operator (transform, stroke, box select, knife, gizmo tweak, ...) runs in the window. */
static bool wm_xr_tool_window_modal_running(wmWindow *win)
{
  for (wmEventHandler &handler : win->runtime->modalhandlers) {
    if (handler.type == WM_HANDLER_TYPE_OP) {
      const wmEventHandler_Op *op_handler = reinterpret_cast<const wmEventHandler_Op *>(&handler);
      if (op_handler->op) {
        return true;
      }
    }
  }
  return false;
}

static wmXrController *wm_xr_tool_window_controller_find(wmXrSessionState *state,
                                                         const char *subaction_path)
{
  if (subaction_path[0] == '\0') {
    return nullptr;
  }
  return static_cast<wmXrController *>(BLI_findstring(
      &state->controllers, subaction_path, offsetof(wmXrController, subaction_path)));
}

/** Virtual modifier keys of the VR UI. */
static wmEventModifierFlag wm_xr_tool_window_modifier_get(const wmXrSessionState *state)
{
  return wmEventModifierFlag(state->ui_panel.modifier_once | state->ui_panel.modifier_locked);
}

static void wm_xr_tool_window_modifier_once_clear(wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;
  if (ui.modifier_once != 0) {
    ui.modifier_once = 0;
    for (wmXrUiPanel &panel : ui.panels) {
      panel.toolbar.is_dirty = true;
    }
  }
}

/** Trigger value as tablet pressure of the window, so brushes with pressure follow the trigger. */
static void wm_xr_tool_window_pressure_set(wmWindow *win, const float trigger_value)
{
  wmTabletData &tablet = win->runtime->eventstate->tablet;
  if (trigger_value < 0.0f) {
    tablet.active = EVT_TABLET_NONE;
    tablet.pressure = 1.0f;
    return;
  }
  const float fac = (trigger_value - tool_window_trigger_threshold) /
                    (1.0f - tool_window_trigger_threshold);
  tablet.active = EVT_TABLET_STYLUS;
  tablet.pressure = 0.1f + 0.9f * clamp_f(fac, 0.0f, 1.0f);
}

/** Center of the main region in window coordinates. */
static void wm_xr_tool_window_region_center(const ARegion *region, int r_xy[2])
{
  r_xy[0] = BLI_rcti_cent_x(&region->winrct);
  r_xy[1] = BLI_rcti_cent_y(&region->winrct);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name View
 * \{ */

/** Place the view of the tool window at the aim pose of a controller (world space). */
static void wm_xr_tool_window_view_set(const wmWindowManager *wm,
                                       const wmXrSessionState *state,
                                       const Depsgraph *depsgraph,
                                       const Scene *scene,
                                       View3D *v3d,
                                       ARegion *region,
                                       const wmXrController &controller,
                                       const float depth)
{
  RegionView3D *rv3d = static_cast<RegionView3D *>(region->regiondata);

  float mat[4][4];
  copy_m4_m4(mat, controller.aim_mat);
  normalize_m4(mat);

  const float dist = max_ff(depth, 1e-3f);
  ED_view3d_from_m4(mat, rv3d->ofs, rv3d->viewquat, &dist, 0.0f);
  rv3d->dist = dist;
  rv3d->persp = RV3D_PERSP;
  rv3d->view = RV3D_VIEW_USER;
  rv3d->camzoom = 0.0f;

  /* Nothing may override the view. */
  v3d->camera = nullptr;
  v3d->ob_center = nullptr;
  v3d->ob_center_cursor = false;
  v3d->lens = tool_window_lens;
  const XrSessionSettings &settings = wm->xr.session_settings;
  const float scale = max_ff(state->viewer_scale, 1e-4f);
  v3d->clip_start = max_ff(settings.clip_start * scale, 1e-4f);
  v3d->clip_end = max_ff(settings.clip_end * scale, v3d->clip_start * 10.0f);

  /* Operators use the matrices of the last redraw, the window is not redrawn for this. */
  ED_view3d_update_viewmat(depsgraph, scene, v3d, region, nullptr, nullptr, nullptr, false);
}

/** Distance along the ray to the first surface, or a default distance. */
static float wm_xr_tool_window_ray_depth(bContext *C,
                                         const wmXrSessionState *state,
                                         const wmXrController &controller)
{
  const float fallback = tool_window_default_depth * max_ff(state->viewer_scale, 1e-4f);
  Depsgraph *depsgraph = CTX_data_depsgraph_pointer(C);
  if (!depsgraph) {
    return fallback;
  }
  float origin[3], dir[3];
  copy_v3_v3(origin, controller.aim_mat[3]);
  negate_v3_v3(dir, controller.aim_mat[2]);
  if (normalize_v3(dir) < 1e-6f) {
    return fallback;
  }

  ed::transform::SnapObjectContext *sctx = ed::transform::snap_object_context_create();
  ed::transform::SnapObjectParams params{};
  params.snap_target_select = SCE_SNAP_TARGET_ALL;
  /* Also hit the edited mesh (as it is drawn). */
  params.edit_mode_type = ed::transform::SNAP_GEOM_EDIT;
  float ray_dist = BVH_RAYCAST_DIST_MAX;
  float location[3], normal[3];
  const bool hit = ed::transform::snap_object_project_ray(
      sctx, depsgraph, nullptr, &params, origin, dir, &ray_dist, location, normal);
  ed::transform::snap_object_context_destroy(sctx);
  return hit ? ray_dist : fallback;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Opening and Closing
 * \{ */

void wm_xr_tool_window_open(bContext *C, wmXrSessionState *state)
{
  wmXrToolWindowState &tw = state->tool_window;
  tw.open_requested = false;
  wmWindowManager *wm = CTX_wm_manager(C);
  if (wm_xr_tool_window_get(wm, state)) {
    return;
  }

  wmWindow *win_prev = CTX_wm_window(C);
  ScrArea *area_prev = CTX_wm_area(C);
  ARegion *region_prev = CTX_wm_region(C);
  if (!win_prev) {
    return;
  }

  const rcti rect = {0, tool_window_size[0], 0, tool_window_size[1]};
  wmWindow *win = WM_window_open(C,
                                 "VR Tool View",
                                 &rect,
                                 SPACE_VIEW3D,
                                 false,
                                 false,
                                 true,
                                 WIN_ALIGN_PARENT_CENTER,
                                 nullptr,
                                 nullptr);

  /* #WM_window_open makes the new window active in the context. */
  CTX_wm_window_set(C, win_prev);
  CTX_wm_area_set(C, area_prev);
  CTX_wm_region_set(C, region_prev);

  if (!win) {
    return;
  }
  tw = wmXrToolWindowState{};
  tw.win = win;

  bScreen *screen = WM_window_get_active_screen(win);
  ScrArea *area = screen ? screen->areabase.first() : nullptr;
  if (area && area->spacetype == SPACE_VIEW3D && area->spacedata.first_) {
    View3D *v3d = static_cast<View3D *>(area->spacedata.first_);
    /* The navigation gizmo would catch clicks in the corner of the view. */
    v3d->gizmo_flag |= V3D_GIZMO_HIDE_NAVIGATE;
    v3d->lens = tool_window_lens;
  }

  /* Header, tool settings and toolbar of the window are the tool palette in VR. */
  tw.panel_requested = true;
}

void wm_xr_tool_window_close(bContext *C, wmWindowManager *wm)
{
  if (!wm->xr.runtime) {
    return;
  }
  wmXrSessionState *state = &wm->xr.runtime->session_state;
  wmWindow *win = wm_xr_tool_window_get(wm, state);
  state->tool_window = wmXrToolWindowState{};
  if (win) {
    wm_window_close(C, wm, win);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Input
 * \{ */

/** Send a mouse move to the window if the cursor changed. */
static void wm_xr_tool_window_cursor_move(wmXrSessionState *state,
                                          const int xy[2],
                                          const bool force)
{
  wmXrToolWindowState &tw = state->tool_window;
  if (!force && tw.has_cursor && xy[0] == tw.cursor_xy[0] && xy[1] == tw.cursor_xy[1]) {
    return;
  }
  const wmEventModifierFlag modifier = tw.press_path[0] ?
                                           wmEventModifierFlag(tw.press_modifier) :
                                           wm_xr_tool_window_modifier_get(state);
  wm_event_add_xr_ui(tw.win, MOUSEMOVE, KM_NOTHING, xy, modifier, nullptr);
  copy_v2_v2_int(tw.cursor_xy, xy);
  tw.has_cursor = true;
}

/** Whether any controller operates the tool window through its panel in VR (menus, header). */
static bool wm_xr_tool_window_panel_in_use(const wmXrSessionState *state)
{
  const wmXrToolWindowState &tw = state->tool_window;
  const wmXrUiPanelState &ui = state->ui_panel;
  for (int i = 0; i < XR_UI_PANELS_MAX; i++) {
    const wmXrUiPanel &panel = ui.panels[i];
    if (panel.win != tw.win) {
      continue;
    }
    if (panel.press_path[0] != '\0') {
      return true;
    }
    for (const wmXrController &controller : state->controllers) {
      if (controller.ui_panel_index == i &&
          ELEM(controller.ui_ray_target,
               XR_UI_RAY_TARGET_WINDOW,
               XR_UI_RAY_TARGET_WINDOW_BUTTON))
      {
        return true;
      }
    }
  }
  return false;
}

void wm_xr_tool_window_update(bContext *C, wmXrSessionState *state)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  wmXrToolWindowState &tw = state->tool_window;
  wmWindow *win = wm_xr_tool_window_get(wm, state);

  if (state->tools.mode != XR_TOOL_MODE_BLENDER) {
    if (win && tw.press_path[0] != '\0') {
      /* Mode changed while pressing: don't leave the button held. */
      wm_event_add_xr_ui(win,
                         wmEventType(tw.press_type),
                         KM_RELEASE,
                         tw.cursor_xy,
                         wmEventModifierFlag(tw.press_modifier),
                         nullptr);
      wm_xr_tool_window_pressure_set(win, -1.0f);
      tw.press_path[0] = '\0';
    }
    return;
  }

  if (!win) {
    /* Opened with a context by #WM_OT_xr_ui_command. */
    if (!tw.open_requested) {
      wm_xr_tools_command_add(state, XR_UI_COMMAND_TOOL_WINDOW_OPEN, nullptr);
      tw.open_requested = true;
    }
    return;
  }

  ScrArea *area;
  ARegion *region;
  View3D *v3d;
  if (!wm_xr_tool_window_view_get(win, &area, &region, &v3d)) {
    return;
  }

  /* Menus opened in the window are only visible (and usable) in its VR panel. */
  const bool has_popup = wm_xr_tool_window_has_popup(win);
  if (tw.panel_requested || has_popup) {
    tw.panel_requested = false;
    wm_xr_ui_panel_window_show(state, win, tool_window_ui_scale);
  }

  /* The controller that moves the cursor: the pressing one, else the last one that clicked in
   * the scene (so pointing at a menu with the other hand doesn't move the cursor). */
  wmXrController *pointer = wm_xr_tool_window_controller_find(state, tw.press_path);
  if (!pointer) {
    pointer = wm_xr_tool_window_controller_find(state, tw.pointer_path);
  }
  if (!pointer) {
    pointer = wm_xr_tool_window_controller_find(state, "/user/hand/right");
    if (!pointer) {
      pointer = state->controllers.first();
    }
    if (pointer) {
      STRNCPY(tw.pointer_path, pointer->subaction_path);
    }
  }
  if (!pointer || !pointer->aim_active) {
    return;
  }

  const bool is_pressed = tw.press_path[0] != '\0';
  if (tw.hold_updates > 0) {
    tw.hold_updates--;
  }
  const bool frozen = is_pressed || tw.hold_updates > 0 || wm_xr_tool_window_modal_running(win);

  if (has_popup || wm_xr_tool_window_panel_in_use(state)) {
    /* The window is operated through its VR panel, leave the cursor alone. */
    tw.is_frozen = frozen;
    return;
  }

  if (!frozen) {
    if (pointer->ui_ray_target != XR_UI_RAY_TARGET_NONE) {
      /* Pointing at the VR UI: keep the last location in the scene (e.g. for keys of the radial
       * menu). */
      return;
    }
    Scene *scene = CTX_data_scene(C);
    Depsgraph *depsgraph = CTX_data_depsgraph_pointer(C);
    tw.depth = wm_xr_tool_window_ray_depth(C, state, *pointer);
    wm_xr_tool_window_view_set(wm, state, depsgraph, scene, v3d, region, *pointer, tw.depth);
    copy_m4_m4(tw.view_mat, pointer->aim_mat);
    tw.is_frozen = false;

    int xy[2];
    wm_xr_tool_window_region_center(region, xy);
    /* The view moved, so the scene under the cursor changed even if the cursor did not: always
     * send the move (pre-selection highlight, gizmo highlight). */
    const bool moved = !equals_m4m4(tw.view_mat_sent, pointer->aim_mat);
    if (moved) {
      copy_m4_m4(tw.view_mat_sent, pointer->aim_mat);
    }
    wm_xr_tool_window_cursor_move(state, xy, moved);
    return;
  }

  int gesture_xy[2];
  if (wm_xr_gestures_tool_window_cursor(state, win, region, *pointer, gesture_xy)) {
    /* Frozen view, the cursor follows a gesture: rotating with the wrist, scaling with both
     * hands. */
    tw.is_frozen = true;
    wm_xr_tool_window_cursor_move(state, gesture_xy, false);
    return;
  }

  /* Frozen view: the cursor follows the projection of the ray at the gesture depth. */
  tw.is_frozen = true;
  float origin[3], dir[3], point[3];
  copy_v3_v3(origin, pointer->aim_mat[3]);
  negate_v3_v3(dir, pointer->aim_mat[2]);
  normalize_v3(dir);
  madd_v3_v3v3fl(point, origin, dir, tw.depth);

  float co[2];
  if (ED_view3d_project_float_global(region, point, co, V3D_PROJ_TEST_NOP) != V3D_PROJ_RET_OK) {
    return;
  }
  const int xy[2] = {region->winrct.xmin + int(co[0]), region->winrct.ymin + int(co[1])};
  if (is_pressed) {
    wm_xr_tool_window_pressure_set(win, pointer->trigger_value);
  }
  wm_xr_tool_window_cursor_move(state, xy, false);
}

bool wm_xr_tool_window_mouse_button(wmXrSessionState *state,
                                    wmXrController &controller,
                                    const int type,
                                    const short val)
{
  wmXrToolWindowState &tw = state->tool_window;
  if (!tw.win) {
    return false;
  }

  if (val == KM_RELEASE) {
    if (!STREQ(tw.press_path, controller.subaction_path) || tw.press_type != type) {
      return false;
    }
    wm_event_add_xr_ui(tw.win,
                       wmEventType(type),
                       KM_RELEASE,
                       tw.cursor_xy,
                       wmEventModifierFlag(tw.press_modifier),
                       nullptr);
    wm_xr_tool_window_pressure_set(tw.win, -1.0f);
    tw.press_path[0] = '\0';
    tw.hold_updates = tool_window_hold_updates;
    return true;
  }

  if (val != KM_PRESS || state->tools.mode != XR_TOOL_MODE_BLENDER) {
    return false;
  }
  if (tw.press_path[0] != '\0' || !controller.aim_active ||
      wm_xr_tool_window_has_popup(tw.win))
  {
    return false;
  }

  ScrArea *area;
  ARegion *region;
  View3D *v3d;
  if (!wm_xr_tool_window_view_get(tw.win, &area, &region, &v3d)) {
    return false;
  }

  if (!STREQ(tw.pointer_path, controller.subaction_path) && !tw.is_frozen) {
    /* The other hand clicks: move the view to it first (keeping the depth of the other ray). */
    const wmWindowManager *wm = G_MAIN ? G_MAIN->wm.first() : nullptr;
    const Scene *scene = WM_window_get_active_scene(tw.win);
    if (wm && scene) {
      wm_xr_tool_window_view_set(wm, state, nullptr, scene, v3d, region, controller, tw.depth);
      copy_m4_m4(tw.view_mat, controller.aim_mat);
      copy_m4_m4(tw.view_mat_sent, controller.aim_mat);
      int xy[2];
      wm_xr_tool_window_region_center(region, xy);
      wm_xr_tool_window_cursor_move(state, xy, true);
    }
  }
  STRNCPY(tw.pointer_path, controller.subaction_path);

  if (!tw.has_cursor) {
    int xy[2];
    wm_xr_tool_window_region_center(region, xy);
    wm_xr_tool_window_cursor_move(state, xy, true);
  }

  tw.press_type = type;
  tw.press_modifier = wm_xr_tool_window_modifier_get(state);
  STRNCPY(tw.press_path, controller.subaction_path);
  tw.is_frozen = true;
  if (type == LEFTMOUSE) {
    wm_xr_tool_window_pressure_set(tw.win, controller.trigger_value);
  }
  wm_event_add_xr_ui(tw.win,
                     wmEventType(type),
                     KM_PRESS,
                     tw.cursor_xy,
                     wmEventModifierFlag(tw.press_modifier),
                     nullptr);
  wm_xr_tool_window_modifier_once_clear(state);
  return true;
}

bool wm_xr_tool_window_key_send(wmXrSessionState *state,
                                const int type,
                                const int modifier)
{
  wmXrToolWindowState &tw = state->tool_window;
  if (!tw.win) {
    return false;
  }
  ScrArea *area;
  ARegion *region;
  View3D *v3d;
  if (!wm_xr_tool_window_view_get(tw.win, &area, &region, &v3d)) {
    return false;
  }
  if (!tw.has_cursor) {
    int xy[2];
    wm_xr_tool_window_region_center(region, xy);
    wm_xr_tool_window_cursor_move(state, xy, true);
  }
  const wmEventModifierFlag all_modifier = wmEventModifierFlag(
      modifier | wm_xr_tool_window_modifier_get(state));
  wm_event_add_xr_ui(tw.win, wmEventType(type), KM_PRESS, tw.cursor_xy, all_modifier, nullptr);
  wm_event_add_xr_ui(tw.win, wmEventType(type), KM_RELEASE, tw.cursor_xy, all_modifier, nullptr);
  wm_xr_tool_window_modifier_once_clear(state);
  /* Keep the view until the operator started by the key runs (e.g. G: transform). */
  tw.hold_updates = tool_window_hold_updates;
  return true;
}

bool wm_xr_tool_window_wheel(wmXrSessionState *state, const int direction)
{
  wmXrToolWindowState &tw = state->tool_window;
  if (!tw.win || state->tools.mode != XR_TOOL_MODE_BLENDER || !tw.has_cursor ||
      !wm_xr_tool_window_modal_running(tw.win))
  {
    return false;
  }
  wm_event_add_xr_ui(tw.win,
                     (direction > 0) ? WHEELUPMOUSE : WHEELDOWNMOUSE,
                     KM_PRESS,
                     tw.cursor_xy,
                     wm_xr_tool_window_modifier_get(state),
                     nullptr);
  return true;
}

bool wm_xr_tool_window_cursor_get(const wmXrSessionState *state,
                                  const wmWindow *win,
                                  int r_xy[2])
{
  const wmXrToolWindowState &tw = state->tool_window;
  if (!tw.win || tw.win != win || !tw.has_cursor) {
    return false;
  }
  copy_v2_v2_int(r_xy, tw.cursor_xy);
  return true;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Drawing in VR
 * \{ */

void wm_xr_tool_window_draw(const bContext *C, const wmXrSessionState *state)
{
  const wmXrToolWindowState &tw = state->tool_window;
  if (!tw.win || state->tools.mode != XR_TOOL_MODE_BLENDER) {
    return;
  }
  const wmWindowManager *wm = CTX_wm_manager(C);
  if (!wm_xr_tool_window_is_valid(wm, tw.win)) {
    return;
  }
  ScrArea *area;
  ARegion *region;
  View3D *v3d;
  if (!wm_xr_tool_window_view_get(tw.win, &area, &region, &v3d)) {
    return;
  }

  /* Draw with the context of the tool window, the matrices of the VR view are set already.
   * Not with a copy of the context: Python draw callbacks keep the context they ran with as the
   * Python context, a freed copy would be used later. */
  bContext *C_tool = const_cast<bContext *>(C);
  wmWindow *win_prev = CTX_wm_window(C_tool);
  ScrArea *area_prev = CTX_wm_area(C_tool);
  ARegion *region_prev = CTX_wm_region(C_tool);
  CTX_wm_window_set(C_tool, tw.win);
  CTX_wm_area_set(C_tool, area);
  CTX_wm_region_set(C_tool, region);

  /* Operator drawing in 3D (knife cuts, ruler, ...). */
  ED_region_draw_cb_draw(C_tool, region, REGION_DRAW_POST_VIEW);
  /* Gizmos of the active tool (transform, extrude, spin, ...). They are sized for the tool view,
   * which is at the controller: so they appear at a size relative to the distance from the hand.
   */
  if (region->runtime->gizmo_map && (v3d->gizmo_flag & V3D_GIZMO_HIDE) == 0) {
    WM_gizmomap_draw(region->runtime->gizmo_map, C_tool, WM_GIZMOMAP_DRAWSTEP_3D);
  }

  CTX_wm_window_set(C_tool, win_prev);
  CTX_wm_area_set(C_tool, area_prev);
  CTX_wm_region_set(C_tool, region_prev);
}

/** \} */

}  // namespace blender
