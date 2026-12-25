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
 * The "VR Tool View" is a small window with a single 3D viewport, opened when it is first needed:
 * for a tool of the toolbar, a mode without hand tools (sculpt, paint, ...), a shortcut or the
 * context menu. While it is used, its view is placed at the aim pose of the pointing controller,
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
 * drawing) are drawn in VR as well, and so are its 2D overlays: gestures (box, circle, lasso, lines)
 * on the plane at the gesture depth, and the circle of a paint brush on the surface the ray points
 * at. Paint brushes keep their size in world units while the distance to the surface changes.
 * While the view moves with the hand, the window is redrawn a limited number of times a second,
 * so its image in VR follows the hand.
 */

#include "BLI_listbase.hh"
#include "BLI_math_constants.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_rect.hh"
#include "BLI_span.hh"
#include "BLI_string.hh"
#include "BLI_time.hh"
#include "BLI_vector.hh"

#include "BKE_brush.hh"
#include "BKE_context.hh"
#include "BKE_global.hh"
#include "BKE_main.hh"
#include "BKE_paint.hh"
#include "BKE_paint_types.hh"
#include "BKE_screen.hh"
#include "BKE_wm_runtime.hh"

#include "DEG_depsgraph.hh"

#include "DNA_brush_types.h"
#include "DNA_object_types.h"
#include "DNA_screen_types.h"
#include "DNA_space_types.h"
#include "DNA_userdef_types.h"
#include "DNA_view3d_types.h"

#include "ED_screen.hh"
#include "ED_space_api.hh"
#include "ED_view3d.hh"

#include "GPU_batch_presets.hh"
#include "GPU_immediate.hh"
#include "GPU_matrix.hh"
#include "GPU_state.hh"
#include "GPU_viewport.hh"

#include "WM_api.hh"
#include "WM_toolsystem.hh"
#include "WM_types.hh"

#include "wm_event_system.hh"
#include "wm_event_types.hh"
#include "wm_window.hh"
#include "wm_xr.hh"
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
/** Distance (real meters) at which a brush has its size in pixels when it is picked up. */
static constexpr float tool_window_brush_distance = 0.3f;
/** Size of the bundled grease pencil brushes in the hand, relative to their size on the desktop.
 */
static constexpr float tool_window_pen_size_factor = 0.15f;
/** Smallest radius (real meters) of the circle around the tip of a pen. */
static constexpr float tool_window_dot_circle_radius = 0.004f;
/** Updates the view stays frozen after a click or key, until the started operator is running. */
static constexpr int tool_window_hold_updates = 4;
/** Updates the panel stays after the menu it was shown for closed. */
static constexpr int tool_window_popup_hide_updates = 20;
/** Largest coordinate (pixels) of the cursor outside of the window. */
static constexpr float tool_window_cursor_max = 16000.0f;
/** Trigger value at which the press starts (action threshold), mapped to the lowest pressure. */
static constexpr float tool_window_trigger_threshold = 0.3f;
/** B/Y held longer than this doesn't open the context menu any more. */
static constexpr double tool_window_context_tap_time = 0.5;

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
  if (!screen) {
    return false;
  }
  /* Tooltips (e.g. of gizmos the hand points at) are not to be clicked at. */
  const ARegion *region_tip = screen->tool_tip ? screen->tool_tip->region : nullptr;
  for (const ARegion &region : screen->regionbase) {
    if (&region != region_tip) {
      return true;
    }
  }
  return false;
}

/** A modal operator (transform, stroke, box select, knife, gizmo tweak, ...) runs in the window. */
static bool wm_xr_tool_window_modal_running(const wmWindow *win)
{
  for (const wmEventHandler &handler : win->runtime->modalhandlers) {
    if (handler.type == WM_HANDLER_TYPE_OP) {
      const wmEventHandler_Op *op_handler = reinterpret_cast<const wmEventHandler_Op *>(&handler);
      /* Not a file browser opened from here, it waits in its own window. */
      if (op_handler->op && !op_handler->is_fileselect) {
        return true;
      }
    }
  }
  return false;
}

bool wm_xr_tool_window_operator_running(const wmWindowManager *wm)
{
  if (!wm->xr.runtime) {
    return false;
  }
  const wmWindow *tool_win = wm->xr.runtime->session_state.tool_window.win;
  if (!tool_win || BLI_findindex(&wm->windows, tool_win) == -1) {
    return false;
  }
  for (const wmEventHandler &handler : tool_win->runtime->modalhandlers) {
    if (handler.type != WM_HANDLER_TYPE_OP) {
      continue;
    }
    const wmEventHandler_Op &op_handler = reinterpret_cast<const wmEventHandler_Op &>(handler);
    /* Others only wait (e.g. rendering), the user interface stays usable. */
    if (op_handler.op && !op_handler.is_fileselect &&
        (op_handler.op->type->flag & (OPTYPE_BLOCKING | OPTYPE_UNDO)))
    {
      return true;
    }
  }
  return false;
}

bool wm_xr_tool_window_blocks_event(const wmWindowManager *wm,
                                    const wmWindow *win,
                                    const wmEvent *event)
{
  if (!wm->xr.runtime || event->val == KM_RELEASE ||
      !(ISKEYBOARD_OR_BUTTON(event->type) || ISMOUSE_WHEEL(event->type)))
  {
    return false;
  }
  return win != wm->xr.runtime->session_state.tool_window.win &&
         wm_xr_tool_window_operator_running(wm);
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

/**
 * Place the view of the tool window at the aim pose of a controller (world space).
 * \param clip_start_min: Larger clipping distance than the one of the session, or 0.
 */
static void wm_xr_tool_window_view_set(const wmWindowManager *wm,
                                       const wmXrSessionState *state,
                                       const Depsgraph *depsgraph,
                                       const Scene *scene,
                                       View3D *v3d,
                                       ARegion *region,
                                       const float view_mat[4][4],
                                       const float depth,
                                       const float clip_start_min = 0.0f)
{
  RegionView3D *rv3d = static_cast<RegionView3D *>(region->regiondata);

  float mat[4][4];
  copy_m4_m4(mat, view_mat);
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
  v3d->clip_start = max_ff(max_ff(settings.clip_start * scale, 1e-4f), clip_start_min);
  v3d->clip_end = max_ff(settings.clip_end * scale, v3d->clip_start * 10.0f);

  /* Operators use the matrices of the last redraw, the window is not redrawn for this. */
  ED_view3d_update_viewmat(depsgraph, scene, v3d, region, nullptr, nullptr, nullptr, false);
}

/**
 * Distance along a ray to the first surface, or a default distance.
 * \param r_location, r_normal: The surface hit (world space), only set if true is returned.
 */
static bool wm_xr_tool_window_ray_cast(bContext *C,
                                       wmXrSessionState *state,
                                       const float origin[3],
                                       const float direction[3],
                                       const eXrLookup lookup_type,
                                       float *r_depth,
                                       float r_location[3],
                                       float r_normal[3])
{
  const float default_depth = tool_window_default_depth * max_ff(state->viewer_scale, 1e-4f);
  float dir[3];
  copy_v3_v3(dir, direction);
  if (normalize_v3(dir) < 1e-6f) {
    *r_depth = default_depth;
    return false;
  }

  float dist;
  bool is_pending;
  if (!wm_xr_scene_ray_cast(
          C, state, origin, dir, false, lookup_type, &is_pending, &dist, r_location, r_normal))
  {
    /* Most likely the surface is still where it was, until that is known again. */
    if (!is_pending || *r_depth <= 0.0f) {
      *r_depth = default_depth;
    }
    return false;
  }
  *r_depth = dist;
  return true;
}

/** Point at \a depth along the aim ray of \a aim_mat. */
static void wm_xr_tool_window_ray_point(const float aim_mat[4][4],
                                        const float depth,
                                        float r_point[3])
{
  float dir[3];
  negate_v3_v3(dir, aim_mat[2]);
  normalize_v3(dir);
  madd_v3_v3v3fl(r_point, aim_mat[3], dir, depth);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Context of the Tool Window
 * \{ */

/** Window, area and region of the context, to restore them after #wm_xr_tool_window_context_set. */
struct XrToolWindowContextPrev {
  wmWindow *win;
  ScrArea *area;
  ARegion *region;
};

/**
 * Use the context of the tool window (e.g. for the active tool of its 3D viewport). Not with a copy
 * of the context: Python callbacks keep the context they ran with as the Python context, a freed
 * copy would be used later.
 */
static XrToolWindowContextPrev wm_xr_tool_window_context_set(bContext *C,
                                                             wmWindow *win,
                                                             ScrArea *area,
                                                             ARegion *region)
{
  XrToolWindowContextPrev prev{CTX_wm_window(C), CTX_wm_area(C), CTX_wm_region(C)};
  CTX_wm_window_set(C, win);
  CTX_wm_area_set(C, area);
  CTX_wm_region_set(C, region);
  return prev;
}

static void wm_xr_tool_window_context_restore(bContext *C, const XrToolWindowContextPrev &prev)
{
  CTX_wm_window_set(C, prev.win);
  CTX_wm_area_set(C, prev.area);
  CTX_wm_region_set(C, prev.region);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Brush Size in World Units
 *
 * Brush sizes in pixels are sizes in the tool view, which is at the controller: the same size
 * would act larger on a surface far away from the hand. So while the ray points at a surface, the
 * pixel size is set such that the brush keeps its size in world units. A size changed by the user
 * (header, F) is taken over at the current distance. Brushes with the radius unit "Scene" already
 * have a size in world units and are left alone.
 * \{ */

/** Brush of the active tool in the tool window context, null if the tool is no paint brush. */
static Brush *wm_xr_tool_window_brush_get(const bContext *C_tool, Paint **r_paint)
{
  const Object *ob = CTX_data_active_object(C_tool);
  if (!ob || (ob->mode & OB_MODE_ALL_PAINT) == 0) {
    return nullptr;
  }
  Paint *paint = BKE_paint_get_active_from_context(C_tool);
  Brush *brush = paint ? BKE_paint_brush(paint) : nullptr;
  if (!brush || !WM_toolsystem_active_tool_is_brush(C_tool)) {
    return nullptr;
  }
  *r_paint = paint;
  return brush;
}

/**
 * Give the brush adjusted for VR its size from before back (pixel sizes are what the brush has on
 * the desktop). Not if the size was changed by the user since it was last set.
 */
static void wm_xr_tool_window_brush_restore(const bContext *C, wmXrToolWindowState &tw)
{
  const int size_orig = tw.brush_size_orig;
  const void *brush_key = tw.brush_key;
  const void *paint_key = tw.brush_paint;
  tw.brush_size_orig = 0;
  tw.brush_key = nullptr;
  tw.brush_paint = nullptr;
  if (size_orig <= 0 || !brush_key || !paint_key) {
    return;
  }
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  if (!bmain || !scene || BLI_findindex(&bmain->brushes, brush_key) == -1) {
    return;
  }
  Paint *paint = nullptr;
  for (int mode = 0; mode < int(PaintMode::Invalid); mode++) {
    Paint *candidate = BKE_paint_get_active_from_paintmode(scene, PaintMode(mode));
    if (candidate && candidate == paint_key) {
      paint = candidate;
      break;
    }
  }
  if (!paint) {
    return;
  }
  Brush *brush = static_cast<Brush *>(const_cast<void *>(brush_key));
  if (BKE_brush_size_get(paint, brush) == tw.brush_size_sent) {
    BKE_brush_size_set(paint, brush, size_orig);
  }
}

/**
 * Update the brush radius to draw in VR and, if \a adjust_size is set,
 * the pixel size of the brush for the distance to #wmXrToolWindowState.overlay_location.
 */
static void wm_xr_tool_window_brush_update(const bContext *C_tool,
                                           wmXrSessionState *state,
                                           const wmXrController &pointer,
                                           const RegionView3D *rv3d,
                                           const bool adjust_size)
{
  wmXrToolWindowState &tw = state->tool_window;
  Paint *paint = nullptr;
  Brush *brush = wm_xr_tool_window_brush_get(C_tool, &paint);
  tw.has_brush = brush != nullptr;
  if (!brush) {
    wm_xr_tool_window_brush_restore(C_tool, tw);
    return;
  }
  const float size_factor = adjust_size ? wm_xr_brush_stick_update(state, pointer, paint, brush) :
                                          1.0f;
  if (BKE_brush_use_locked_size(paint, brush)) {
    wm_xr_tool_window_brush_restore(C_tool, tw);
    if (adjust_size && state->tools.ctx_mode == CTX_MODE_PAINT_GREASE_PENCIL &&
        brush->gpencil_brush_type == GPAINT_BRUSH_TYPE_DRAW && ID_IS_LINKED(brush) &&
        !brush->has_unsaved_changes && !BKE_brush_use_unified_size(paint, brush))
    {
      /* The bundled brushes draw lines that are 6 cm thick or more, which fits a drawing that is
       * seen from some meters away. Start with a pen for the hand, until the size is changed. */
      BKE_brush_unprojected_size_set(paint,
                                     brush,
                                     brush->unprojected_size * tool_window_pen_size_factor *
                                         max_ff(state->viewer_scale, 1e-4f));
      WM_main_add_notifier(NC_BRUSH | NA_EDITED, brush);
    }
    if (size_factor != 1.0f) {
      BKE_brush_unprojected_size_set(
          paint, brush, BKE_brush_unprojected_size_get(paint, brush) * size_factor);
      WM_main_add_notifier(NC_BRUSH | NA_EDITED, brush);
    }
    tw.brush_radius_draw = BKE_brush_unprojected_radius_get(paint, brush);
    const Object *ob = CTX_data_active_object(C_tool);
    if (ob->mode == OB_MODE_SCULPT) {
      /* Sculpt mode uses the size in object space. */
      tw.brush_radius_draw *= mat4_to_scale(ob->object_to_world().ptr());
    }
    return;
  }

  /* World size of one pixel of the tool view at the surface. */
  const float pixel_size = ED_view3d_pixel_size_no_ui_scale(rv3d, tw.overlay_location);
  if (!(pixel_size > 1e-8f)) {
    tw.has_brush = false;
    return;
  }
  const int size = BKE_brush_size_get(paint, brush);
  if (!adjust_size || !tw.overlay_hit) {
    /* The size the brush acts with now. */
    tw.brush_radius_draw = float(size) * 0.5f * pixel_size;
    return;
  }
  /* A brush taken into the hand has its size at a fixed distance, not at the distance of what the
   * hand happens to point at: a common size in pixels would be huge on a surface far away. */
  const float pixel_size_ref = pixel_size *
                               (tool_window_brush_distance * max_ff(state->viewer_scale, 1e-4f) /
                                max_ff(rv3d->dist, 1e-6f));
  const bool is_picked_up = tw.brush_key != brush;
  if (is_picked_up || size != tw.brush_size_sent) {
    /* Other brush, or the size was changed by the user: that is kept at the current distance. */
    if (is_picked_up) {
      /* The previous brush gets its size back (with a unified size this is the size of the new
       * one too, so read it again). */
      wm_xr_tool_window_brush_restore(C_tool, tw);
    }
    const int size_user = BKE_brush_size_get(paint, brush);
    tw.brush_key = brush;
    tw.brush_paint = paint;
    tw.brush_size_orig = size_user;
    tw.brush_radius_world = float(size_user) * 0.5f * (is_picked_up ? pixel_size_ref : pixel_size);
  }
  if (size_factor != 1.0f) {
    /* Changed with the thumbstick: this is the size of the user from now on. */
    const float radius = tw.brush_radius_world * size_factor;
    const float size_user = radius * 2.0f / pixel_size_ref;
    if (size_user >= 2.0f && size_user <= float(MAX_BRUSH_PIXEL_DIAMETER)) {
      tw.brush_radius_world = radius;
      tw.brush_size_orig = int(roundf(size_user));
    }
  }
  const int size_new = int(roundf(tw.brush_radius_world * 2.0f / pixel_size));
  if (size_new != BKE_brush_size_get(paint, brush)) {
    BKE_brush_size_set(paint, brush, size_new);
  }
  tw.brush_size_sent = BKE_brush_size_get(paint, brush);
  /* Rounded and clamped: show what the brush does. */
  tw.brush_radius_draw = float(tw.brush_size_sent) * 0.5f * pixel_size;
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

  wmWindow *win = wm_xr_window_open(C, "VR Tool View", tool_window_size, SPACE_VIEW3D, 0);
  if (!win) {
    tw.pending_type = 0;
    return;
  }
  /* Keep what the window was opened for. */
  wmXrToolWindowState tw_new{};
  tw_new.panel_requested = tw.panel_requested;
  tw_new.pending_type = tw.pending_type;
  tw_new.pending_modifier = tw.pending_modifier;
  STRNCPY(tw_new.pending_path, tw.pending_path);
  STRNCPY(tw_new.drag_path, tw.drag_path);
  tw = tw_new;
  tw.win = win;

  bScreen *screen = WM_window_get_active_screen(win);
  ScrArea *area = screen ? screen->areabase.first() : nullptr;
  if (area && area->spacetype == SPACE_VIEW3D && area->spacedata.first_) {
    View3D *v3d = static_cast<View3D *>(area->spacedata.first_);
    /* The navigation gizmo would catch clicks in the corner of the view. */
    v3d->gizmo_flag |= V3D_GIZMO_HIDE_NAVIGATE;
    /* The gizmos of objects, see `wm_xr_gizmos.cc`. */
    v3d->gizmo_show_light |= V3D_GIZMO_SHOW_LIGHT_SIZE | V3D_GIZMO_SHOW_LIGHT_LOOK_AT;
    v3d->gizmo_show_camera |= V3D_GIZMO_SHOW_CAMERA_LENS | V3D_GIZMO_SHOW_CAMERA_DOF_DIST;
    v3d->gizmo_show_empty |= V3D_GIZMO_SHOW_EMPTY_IMAGE | V3D_GIZMO_SHOW_EMPTY_FORCE_FIELD;
    v3d->lens = tool_window_lens;
  }
}

void wm_xr_tool_window_close(bContext *C, wmWindowManager *wm)
{
  if (!wm->xr.runtime) {
    return;
  }
  wmXrSessionState *state = &wm->xr.runtime->session_state;
  wmWindow *win = wm_xr_tool_window_get(wm, state);
  /* The brush gets its desktop size back. */
  wm_xr_tool_window_brush_restore(C, state->tool_window);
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
static bool wm_xr_tool_window_panel_in_use(const wmXrSessionState *state,
                                           const char *subaction_path = nullptr)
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
      if (subaction_path && !STREQ(controller.subaction_path, subaction_path)) {
        continue;
      }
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

bool wm_xr_tool_window_cursor_is_locked(const wmXrSessionState *state,
                                        const wmWindow *win,
                                        const char *subaction_path)
{
  const wmXrToolWindowState &tw = state->tool_window;
  return win && win == tw.win && tw.is_active && tw.is_busy && !tw.has_popup &&
         !STREQ((tw.press_path[0] != '\0') ? tw.press_path : tw.pointer_path, subaction_path);
}

/** Update the brush for the overlays in VR, with the context of the tool window. */
static void wm_xr_tool_window_overlay_update(bContext *C,
                                             wmXrSessionState *state,
                                             const wmXrController &pointer,
                                             wmWindow *win,
                                             ScrArea *area,
                                             ARegion *region,
                                             const bool adjust_brush_size)
{
  const XrToolWindowContextPrev prev = wm_xr_tool_window_context_set(C, win, area, region);
  wm_xr_tool_window_brush_update(
      C, state, pointer, static_cast<const RegionView3D *>(region->regiondata), adjust_brush_size);
  wm_xr_tool_window_context_restore(C, prev);
}

/** Whether the tool window is shown as a panel in VR. */
static bool wm_xr_tool_window_panel_shown(const wmXrSessionState *state)
{
  for (const wmXrUiPanel &panel : state->ui_panel.panels) {
    if (panel.win && panel.win == state->tool_window.win) {
      return true;
    }
  }
  return false;
}

/**
 * Redraw the view of the tool window after it moved, so its image in VR follows the hand. How
 * often it is drawn is limited, see #wm_xr_view3d_redraw_test.
 */
static void wm_xr_tool_window_redraw_update(wmXrSessionState *state, ARegion *region)
{
  wmXrToolWindowState &tw = state->tool_window;
  if (tw.redraw_pending && wm_xr_tool_window_panel_shown(state)) {
    ED_region_tag_redraw_no_rebuild(region);
  }
  tw.redraw_pending = false;
}

/** Show and hide the VR panel of the window. */
static void wm_xr_tool_window_panel_update(const wmWindowManager *wm,
                                           wmXrSessionState *state,
                                           wmWindow *win)
{
  wmXrToolWindowState &tw = state->tool_window;
  if (tw.panel_requested) {
    if (!wm_xr_tool_window_panel_shown(state)) {
      tw.panel_for_text = tw.is_text_edit;
    }
    tw.panel_requested = false;
    tw.panel_for_popup = false;
    wm_xr_ui_panel_window_show(state, win, tool_window_ui_scale);
    return;
  }
  if (tw.panel_for_text && !tw.is_text_edit && !tw.has_popup) {
    tw.panel_for_text = false;
    wm_xr_ui_panel_window_hide(wm, state, win);
    return;
  }
  if (tw.has_popup) {
    /* Menus opened in the window are only visible (and usable) in its VR panel. */
    tw.popup_closed_updates = 0;
    if (!wm_xr_tool_window_panel_shown(state)) {
      tw.panel_for_popup = true;
      wm_xr_ui_panel_window_show(state, win, tool_window_ui_scale);
    }
    return;
  }
  if (!tw.panel_for_popup) {
    return;
  }
  /* Only the hand that opened the menu counts: the other one often rests pointing at the panel. */
  if (wm_xr_tool_window_panel_in_use(state, tw.pointer_path)) {
    tw.popup_closed_updates = 0;
  }
  else if (++tw.popup_closed_updates > tool_window_popup_hide_updates) {
    tw.panel_for_popup = false;
    wm_xr_ui_panel_window_hide(wm, state, win);
  }
}

/** Send the key or click that waited for the view to be at the controller. */
static void wm_xr_tool_window_pending_send(wmXrSessionState *state)
{
  wmXrToolWindowState &tw = state->tool_window;
  const wmEventType type = wmEventType(tw.pending_type);
  const wmEventModifierFlag modifier = wmEventModifierFlag(tw.pending_modifier |
                                                           wm_xr_tool_window_modifier_get(state));
  wm_event_add_xr_ui(tw.win, type, KM_PRESS, tw.cursor_xy, modifier, nullptr);
  wm_event_add_xr_ui(tw.win, type, KM_RELEASE, tw.cursor_xy, modifier, nullptr);
  wm_xr_ui_panel_modifier_once_clear(state->ui_panel);
  tw.pending_type = 0;
  /* Keep the view until the operator started by the key runs (e.g. G: transform). */
  tw.is_frozen = true;
  tw.hold_updates = tool_window_hold_updates;
}

static void wm_xr_tool_window_pending_set(wmXrToolWindowState &tw,
                                          const int type,
                                          const int modifier,
                                          const char *subaction_path)
{
  tw.pending_type = type;
  tw.pending_modifier = modifier;
  STRNCPY(tw.pending_path, subaction_path);
  /* From now on, the hand tools wait for the operator that is about to start. */
  tw.is_busy = true;
}

/** Update which brush is active, with the context of the tool window. */
static void wm_xr_tool_window_brush_type_update(
    bContext *C, wmXrSessionState *state, wmWindow *win, ScrArea *area, ARegion *region)
{
  const XrToolWindowContextPrev prev = wm_xr_tool_window_context_set(C, win, area, region);
  Paint *paint = nullptr;
  wm_xr_brush_type_update(
      C, state, wm_xr_brush_mode(state) ? wm_xr_tool_window_brush_get(C, &paint) : nullptr);
  wm_xr_tool_window_context_restore(C, prev);
}

/**
 * The brush needs #WM_xr_brush_point_get from the first to the last event of a stroke: grease
 * pencil draws there, and hair brushes move the hair by the distance to where the stroke started.
 */
static bool wm_xr_tool_window_brush_starts_at_point(const wmXrSessionState *state)
{
  return state->tool_window.brush.is_in_space || state->tools.ctx_mode == CTX_MODE_SCULPT_CURVES;
}

/** Press a mouse button at the cursor and freeze the view. */
static void wm_xr_tool_window_press_send(wmXrSessionState *state,
                                         const wmXrController &controller,
                                         const int type,
                                         const int modifier,
                                         const float pressure)
{
  wmXrToolWindowState &tw = state->tool_window;
  tw.press_type = type;
  tw.press_modifier = modifier;
  STRNCPY(tw.press_path, controller.subaction_path);
  tw.is_frozen = true;
  if (type == LEFTMOUSE) {
    wm_xr_tool_window_pressure_set(tw.win, pressure);
    if (wm_xr_tool_window_brush_starts_at_point(state)) {
      copy_v3_v3(tw.brush.point, tw.overlay_location);
      tw.brush.has_point = true;
    }
  }
  wm_event_add_xr_ui(tw.win,
                     wmEventType(type),
                     KM_PRESS,
                     tw.cursor_xy,
                     wmEventModifierFlag(tw.press_modifier),
                     nullptr);
  wm_xr_ui_panel_modifier_once_clear(state->ui_panel);
}

/** Release the pressed mouse button at the cursor. */
static void wm_xr_tool_window_release_send(wmXrSessionState *state)
{
  wmXrToolWindowState &tw = state->tool_window;
  wm_event_add_xr_ui(tw.win,
                     wmEventType(tw.press_type),
                     KM_RELEASE,
                     tw.cursor_xy,
                     wmEventModifierFlag(tw.press_modifier),
                     nullptr);
  wm_xr_tool_window_pressure_set(tw.win, -1.0f);
  tw.press_path[0] = '\0';
  tw.hold_updates = tool_window_hold_updates;
}

/**
 * Something is dragged over the scene: the cursor stays in the center of the view, which follows
 * the ray.
 */
static void wm_xr_tool_window_drag_move(bContext *C,
                                        wmXrSessionState *state,
                                        wmWindow *win,
                                        ScrArea *area,
                                        ARegion *region,
                                        const int center[2])
{
  wmXrToolWindowState &tw = state->tool_window;
  /* Alternate by a pixel: the snap cursor, which places dropped objects, only updates when the
   * cursor moves. */
  const int xy[2] = {center[0] + (tw.cursor_xy[0] == center[0] ? 1 : 0), center[1]};
  wm_xr_tool_window_cursor_move(state, xy, true);
  tw.drag_is_ready = true;

  if (ED_view3d_cursor_snap_state_active_get()) {
    /* On the desktop this happens when the cursor is drawn. */
    const XrToolWindowContextPrev prev = wm_xr_tool_window_context_set(C, win, area, region);
    ED_view3d_cursor_snap_data_update(
        nullptr, C, region, int2(xy[0] - region->winrct.xmin, xy[1] - region->winrct.ymin));
    wm_xr_tool_window_context_restore(C, prev);
  }

  /* The bounding box that is drawn at the cursor on the desktop. */
  const V3DSnapCursorState *snap_state = ED_view3d_cursor_snap_state_active_get();
  tw.drag_has_box = snap_state && snap_state->draw_box;
  if (tw.drag_has_box) {
    const V3DSnapCursorData *snap_data = ED_view3d_cursor_snap_data_get();
    copy_m4_m3(tw.drag_box_mat, snap_data->plane_omat);
    copy_v3_v3(tw.drag_box_mat[3], snap_data->loc);
    copy_v3_v3(tw.drag_box_dimensions, snap_state->box_dimensions);
  }
}

void wm_xr_tool_window_drag_set(wmXrSessionState *state, const char *subaction_path)
{
  wmXrToolWindowState &tw = state->tool_window;
  if (tw.drag_path[0] && !subaction_path[0] && tw.win && tw.has_cursor) {
    const int xy[2] = {-1, -1};
    wm_xr_tool_window_cursor_move(state, xy, true);
    tw.has_cursor = false;
  }
  STRNCPY(tw.drag_path, subaction_path);
  tw.drag_is_ready = false;
  tw.drag_has_box = false;
}

bool wm_xr_tool_window_drag_cursor_get(const wmXrSessionState *state, int r_xy[2])
{
  const wmXrToolWindowState &tw = state->tool_window;
  if (!tw.win || !tw.drag_path[0] || !tw.drag_is_ready) {
    return false;
  }
  copy_v2_v2_int(r_xy, tw.cursor_xy);
  return true;
}

bool wm_xr_tool_window_drag_drop(wmXrSessionState *state)
{
  wmXrToolWindowState &tw = state->tool_window;
  const bool is_ready = tw.win && tw.drag_path[0] && tw.drag_is_ready;
  if (is_ready) {
    wm_event_add_xr_ui(
        tw.win, LEFTMOUSE, KM_RELEASE, tw.cursor_xy, wmEventModifierFlag(0), nullptr);
    /* Keep the view until the drop is handled. */
    tw.is_frozen = true;
    tw.hold_updates = tool_window_hold_updates;
  }
  tw.drag_path[0] = '\0';
  tw.drag_is_ready = false;
  return is_ready;
}

/**
 * The view follows an empty hand, so that gizmos of the active object are highlighted when it
 * points at them (see `wm_xr_gizmos.cc`).
 */
static void wm_xr_tool_window_gizmos_follow(bContext *C,
                                            wmXrSessionState *state,
                                            ARegion *region,
                                            View3D *v3d)
{
  wmXrToolWindowState &tw = state->tool_window;
  wmXrGizmosState &gizmos = tw.gizmos;
  wmGizmoMap *gzmap = region->runtime->gizmo_map;
  wm_xr_gizmos_hover_update(C, state, region, gzmap);

  const wmXrController *pointer = wm_xr_gizmos_controller_find(state, gzmap);
  if (!pointer) {
    gizmos.path[0] = '\0';
    gizmos.is_hovered = false;
    gizmos.updates = 0;
    return;
  }
  if (!STREQ(gizmos.path, pointer->subaction_path)) {
    STRNCPY(gizmos.path, pointer->subaction_path);
    gizmos.is_hovered = false;
    gizmos.updates = 0;
  }

  const bool moved = !equals_m4m4(tw.view_mat_sent, pointer->aim_mat);
  if (moved || gizmos.updates == 0) {
    const float depth = gizmos.is_hovered ?
                            gizmos.distance :
                            tool_window_default_depth * max_ff(state->viewer_scale, 1e-4f);
    wm_xr_tool_window_view_set(CTX_wm_manager(C),
                               state,
                               CTX_data_depsgraph_pointer(C),
                               CTX_data_scene(C),
                               v3d,
                               region,
                               pointer->aim_mat,
                               depth);
    copy_m4_m4(tw.view_mat, pointer->aim_mat);
    copy_m4_m4(tw.view_mat_sent, pointer->aim_mat);
    tw.redraw_pending = true;
  }
  if (moved || wm_xr_gizmos_needs_cursor_move(state)) {
    int xy[2];
    wm_xr_tool_window_region_center(region, xy);
    wm_xr_tool_window_cursor_move(state, xy, true);
  }
  gizmos.updates++;
}

void wm_xr_tool_window_update(bContext *C, wmXrSessionState *state)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  wmXrToolWindowState &tw = state->tool_window;
  wmWindow *win = wm_xr_tool_window_get(wm, state);

  /* A stroke in space also ends there: the window may handle the press and release later. */
  tw.brush.has_point = tw.brush.has_point && wm_xr_tool_window_brush_starts_at_point(state) &&
                       tw.hold_updates > 0;
  for (wmXrController &controller : state->controllers) {
    if (controller.aim_active && controller.ui_ray_target == XR_UI_RAY_TARGET_NONE) {
      copy_m4_m4(controller.aim_mat_scene, controller.aim_mat);
      controller.has_aim_mat_scene = true;
    }
  }

  const bool is_pressed = tw.press_path[0] != '\0';
  const bool is_drag = tw.drag_path[0] != '\0';
  if (tw.hold_updates > 0) {
    tw.hold_updates--;
  }
  const bool frozen = win &&
                      (is_pressed || tw.hold_updates > 0 || wm_xr_tool_window_modal_running(win));
  tw.has_popup = win && wm_xr_tool_window_has_popup(win);
  tw.is_busy = frozen || tw.pending_type != 0 || is_drag;
  tw.is_active = wm_xr_tools_trigger_uses_blender(state);
  tw.gizmos.is_active = !tw.has_popup && wm_xr_gizmos_poll(C, state);
  tw.gizmos.is_dragging &= frozen;
  if (!tw.gizmos.is_active) {
    tw.gizmos.is_hovered = false;
    tw.gizmos.updates = 0;
    if (!tw.gizmos.is_dragging) {
      tw.gizmos.text[0] = '\0';
    }
  }

  if (tw.is_active && !tw.is_busy && !tw.panel_offered && !state->tools.teleport_next &&
      !wm_xr_brush_mode(state))
  {
    /* Header, tool settings and toolbar of the window are the tool palette in VR. With a brush in
     * the hand it would only be in the way, the radial menu shows it. */
    tw.panel_requested = true;
  }

  /* The text and the keyboard to type it are at the window. */
  const bool is_text_edit = state->tools.ctx_mode == CTX_MODE_EDIT_TEXT;
  if (is_text_edit && !tw.is_text_edit) {
    tw.panel_requested = true;
  }
  tw.is_text_edit = is_text_edit;

  if (!win) {
    /* Opened with a context by #WM_OT_xr_ui_command. */
    if ((tw.is_active || tw.gizmos.is_active) && !tw.open_requested) {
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

  wm_xr_tool_window_redraw_update(state, region);

  /* The active tool of Blender is not used with an empty hand, so its gizmos aren't either. */
  SET_FLAG_FROM_TEST(
      v3d->gizmo_flag, tw.gizmos.is_active || tw.gizmos.is_dragging, V3D_GIZMO_HIDE_TOOL);
  if (tw.gizmos.is_dragging) {
    wm_xr_gizmos_drag_update(C, state, region->runtime->gizmo_map);
  }

  const bool panel_in_use = wm_xr_tool_window_panel_in_use(state);
  if (tw.panel_requested) {
    tw.panel_offered = true;
  }
  wm_xr_tool_window_panel_update(wm, state, win);

  const bool is_pending = tw.pending_type != 0;
  /* The idle window is used through its panel: operators started there (e.g. from its menus) act
   * at the last location in the scene. */
  const bool is_panel_sync = !tw.is_active && panel_in_use && !tw.panel_view_synced;
  tw.panel_view_synced = panel_in_use;

  if (!tw.is_active) {
    /* The Blender tools are not used: the brush gets its desktop size back. */
    wm_xr_tool_window_brush_restore(C, tw);
    tw.has_brush = false;
    tw.is_frozen = false;
    if (!is_panel_sync) {
      if (tw.gizmos.is_active) {
        wm_xr_tool_window_gizmos_follow(C, state, region, v3d);
      }
      return;
    }
  }

  /* The controller that moves the cursor: the pressing one, else the last one that clicked in
   * the scene (so pointing at a menu with the other hand doesn't move the cursor). */
  wmXrController *pointer = wm_xr_tool_window_controller_find(
      state, is_drag ? tw.drag_path : tw.press_path);
  if (is_drag && pointer) {
    STRNCPY(tw.pointer_path, pointer->subaction_path);
  }
  wm_xr_tool_window_brush_type_update(C, state, win, area, region);
  if (!pointer && is_pending) {
    pointer = wm_xr_tool_window_controller_find(state, tw.pending_path);
    if (pointer) {
      STRNCPY(tw.pointer_path, pointer->subaction_path);
    }
  }
  if (!pointer) {
    if (const char *path = wm_xr_brush_pointer_path(state)) {
      pointer = wm_xr_tool_window_controller_find(state, path);
    }
  }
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

  /* While working in the scene, only the working hand counts: the other one often rests pointing
   * at the panel. */
  const bool panel_blocks = (is_pressed && tw.brush.is_in_space) ?
                                /* The ray doesn't matter for a stroke in space. */
                                false :
                                frozen ?
                                wm_xr_tool_window_panel_in_use(state, pointer->subaction_path) :
                                (panel_in_use && tw.brush.press_path[0] == '\0');
  if (!is_pending && !is_panel_sync && !is_drag && (tw.has_popup || panel_blocks)) {
    /* The window is operated through its VR panel, leave the cursor alone. */
    tw.is_frozen = frozen;
    return;
  }

  if (!frozen) {
    const bool use_scene_aim = (is_pending || is_panel_sync) && pointer->has_aim_mat_scene;
    const float (*aim_mat)[4] = use_scene_aim ? pointer->aim_mat_scene : pointer->aim_mat;
    if (!use_scene_aim && pointer->ui_ray_target != XR_UI_RAY_TARGET_NONE) {
      /* Pointing at the VR UI: keep the last location in the scene (e.g. for keys of the radial
       * menu). The brush doesn't act there. */
      tw.has_brush = false;
      return;
    }
    Scene *scene = CTX_data_scene(C);
    Depsgraph *depsgraph = CTX_data_depsgraph_pointer(C);
    float dir[3];
    negate_v3_v3(dir, aim_mat[2]);
    normalize_v3(dir);
    float view_mat[4][4];
    copy_m4_m4(view_mat, aim_mat);
    float clip_start = 0.0f;
    std::optional<bool> brush_hit;
    if (tw.brush.is_in_space) {
      wm_xr_brush_space_target(
          state, *pointer, &tw.depth, tw.overlay_location, tw.overlay_normal, view_mat);
      brush_hit = true;
    }
    else if (tw.brush.tool_is_brush) {
      brush_hit = wm_xr_brush_ray_cast(C,
                                       state,
                                       aim_mat,
                                       &tw.depth,
                                       tw.overlay_location,
                                       tw.overlay_normal,
                                       view_mat,
                                       &clip_start);
    }
    if (brush_hit) {
      tw.overlay_hit = *brush_hit;
      if (!tw.overlay_hit) {
        tw.depth = tool_window_default_depth * max_ff(state->viewer_scale, 1e-4f);
      }
    }
    else {
      /* A click has to be at the right depth. */
      tw.overlay_hit = wm_xr_tool_window_ray_cast(
          C,
          state,
          aim_mat[3],
          dir,
          (is_pending || tw.brush.press_path[0] != '\0') ? XR_LOOKUP_EXACT : XR_LOOKUP_HOVER,
          &tw.depth,
          tw.overlay_location,
          tw.overlay_normal);
    }
    if (!tw.overlay_hit) {
      wm_xr_tool_window_ray_point(aim_mat, tw.depth, tw.overlay_location);
    }
    wm_xr_tool_window_view_set(wm,
                               state,
                               depsgraph,
                               scene,
                               v3d,
                               region,
                               view_mat,
                               len_v3v3(view_mat[3], tw.overlay_location),
                               clip_start);
    copy_m4_m4(tw.view_mat, aim_mat);
    copy_v3_v3(tw.brush.view_dir, dir);
    copy_v3_v3(tw.brush.view_location, view_mat[3]);
    tw.is_frozen = false;
    if (is_panel_sync) {
      /* The cursor belongs to the panel. */
      return;
    }
    wm_xr_tool_window_overlay_update(C, state, *pointer, win, area, region, true);

    int xy[2];
    wm_xr_tool_window_region_center(region, xy);
    if (is_drag) {
      wm_xr_tool_window_drag_move(C, state, win, area, region, xy);
      return;
    }
    /* The view moved, so the scene under the cursor changed even if the cursor did not: always
     * send the move (pre-selection highlight, gizmo highlight). */
    const bool moved = !equals_m4m4(tw.view_mat_sent, aim_mat);
    if (moved) {
      copy_m4_m4(tw.view_mat_sent, aim_mat);
      /* The image of the window in VR follows the hand. */
      tw.redraw_pending = true;
    }
    wm_xr_tool_window_cursor_move(state, xy, moved || is_pending);
    if (is_pending) {
      wm_xr_tool_window_pending_send(state);
      return;
    }

    /* The view is at the hand that pressed the trigger: start the stroke. */
    const float pressure = max_ff(tw.brush.press_pressure, pointer->trigger_value);
    bool is_released;
    if (wm_xr_brush_press_take(state, *pointer, &is_released)) {
      wm_xr_tool_window_press_send(state, *pointer, LEFTMOUSE, tw.brush.press_modifier, pressure);
      if (is_released) {
        wm_xr_tool_window_release_send(state);
      }
    }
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
  float point[3];
  wm_xr_tool_window_ray_point(pointer->aim_mat, tw.depth, point);
  /* The surface is not hit again while the view is frozen (a stroke changes the mesh all the time,
   * which would rebuild the ray cast data every update): the overlays follow the ray. */
  copy_v3_v3(tw.overlay_location, point);
  wm_xr_tool_window_overlay_update(C, state, *pointer, win, area, region, false);

  float co[2];
  int xy[2];
  if (ED_view3d_project_float_global(region, point, co, V3D_PROJ_TEST_NOP) == V3D_PROJ_RET_OK) {
    xy[0] = region->winrct.xmin +
            int(clamp_f(co[0], -tool_window_cursor_max, tool_window_cursor_max));
    xy[1] = region->winrct.ymin +
            int(clamp_f(co[1], -tool_window_cursor_max, tool_window_cursor_max));
  }
  else if (is_pressed && tw.brush.is_in_space) {
    /* The hand was pulled back behind the view: only its position in space counts. */
    copy_v2_v2_int(xy, tw.cursor_xy);
  }
  else {
    return;
  }
  if (!is_pressed) {
    wm_xr_tool_window_cursor_move(state, xy, false);
    return;
  }
  if (wm_xr_brush_stroke_leaves_view(state, *pointer, region, xy)) {
    /* Continue with a new stroke, as soon as this one ended. */
    STRNCPY(tw.brush.press_path, tw.press_path);
    tw.brush.press_modifier = tw.press_modifier;
    tw.brush.press_pressure = 0.0f;
    tw.brush.press_released = false;
    wm_xr_tool_window_release_send(state);
    return;
  }
  wm_xr_tool_window_pressure_set(win, pointer->trigger_value);
  /* Moving along the view doesn't move the cursor, but the surface that a brush pulls. */
  const bool depth_moved = tw.brush.tool_is_brush &&
                           len_squared_v3v3(tw.brush.point, point) >
                               square_f(1e-4f * max_ff(state->viewer_scale, 1e-4f));
  copy_v3_v3(tw.brush.point, point);
  /* Drawing on a surface in grease pencil modes works like on the desktop. */
  tw.brush.has_point = tw.brush.is_in_space ||
                       !wm_xr_brush_mode_is_grease_pencil(state->tools.ctx_mode);
  wm_xr_tool_window_cursor_move(state, xy, depth_moved);
}

bool wm_xr_tool_window_is_pressed_by(const wmXrSessionState *state,
                                     const wmXrController &controller)
{
  const wmXrToolWindowState &tw = state->tool_window;
  if (!tw.win) {
    return false;
  }
  return (tw.gizmos.is_dragging && tw.press_path[0] != '\0') ||
         STREQ(tw.press_path, controller.subaction_path) ||
         STREQ(tw.brush.press_path, controller.subaction_path);
}

bool wm_xr_tool_window_mouse_button(wmXrSessionState *state,
                                    wmXrController &controller,
                                    const int type,
                                    const short val)
{
  wmXrToolWindowState &tw = state->tool_window;
  wmXrUiPanelState &ui = state->ui_panel;
  if (val == KM_RELEASE) {
    if (type == RIGHTMOUSE && STREQ(ui.context_hold_path, controller.subaction_path)) {
      const bool is_tap = !ui.context_hold_used && BLI_time_now_seconds() - ui.context_hold_time <
                                                       tool_window_context_tap_time;
      ui.context_hold_path[0] = '\0';
      if (is_tap && !tw.is_active && tw.pending_type == 0 && !wm_xr_tools_gesture_running(state))
      {
        /* The view has to be at the controller first. */
        wm_xr_tool_window_pending_set(tw, type, 0, controller.subaction_path);
      }
      return true;
    }
    if (wm_xr_brush_mouse_button(state, controller, type, val)) {
      return true;
    }
    if (!tw.win || !STREQ(tw.press_path, controller.subaction_path) || tw.press_type != type) {
      return false;
    }
    wm_xr_tool_window_release_send(state);
    return true;
  }

  if (val != KM_PRESS || !controller.aim_active) {
    return false;
  }
  if (type == RIGHTMOUSE && state->tools.teleport_next && !state->tools.teleport_running) {
    /* Cancel. */
    state->tools.teleport_next = false;
    return true;
  }
  if (tw.win && tw.has_popup) {
    /* Clicking outside of a menu closes it. */
    wm_event_add_xr_ui(
        tw.win, EVT_ESCKEY, KM_PRESS, tw.cursor_xy, wmEventModifierFlag(0), nullptr);
    wm_event_add_xr_ui(
        tw.win, EVT_ESCKEY, KM_RELEASE, tw.cursor_xy, wmEventModifierFlag(0), nullptr);
    return true;
  }
  if (type == RIGHTMOUSE && tw.win && tw.gizmos.is_dragging && tw.press_path[0] != '\0') {
    /* Cancel: the gizmo goes back to where it was, the trigger is still held. */
    wm_event_add_xr_ui(
        tw.win, EVT_ESCKEY, KM_PRESS, tw.cursor_xy, wmEventModifierFlag(0), nullptr);
    wm_event_add_xr_ui(
        tw.win, EVT_ESCKEY, KM_RELEASE, tw.cursor_xy, wmEventModifierFlag(0), nullptr);
    return true;
  }
  if (tw.press_path[0] != '\0' || wm_xr_tools_gesture_running(state)) {
    return false;
  }
  if (type == LEFTMOUSE && tw.gizmos.is_hovered) {
    ScrArea *area;
    ARegion *region;
    View3D *v3d;
    if (tw.win && wm_xr_tool_window_view_get(tw.win, &area, &region, &v3d) &&
        wm_xr_gizmos_press_test(state, controller, region->runtime->gizmo_map))
    {
      /* The view is still where the gizmo was highlighted. */
      STRNCPY(tw.pointer_path, controller.subaction_path);
      tw.depth = tw.gizmos.distance;
      tw.gizmos.is_dragging = true;
      tw.has_brush = false;
      wm_xr_tool_window_press_send(state, controller, LEFTMOUSE, 0, controller.trigger_value);
      return true;
    }
    tw.gizmos.is_hovered = false;
  }
  if (type == LEFTMOUSE && (state->tools.teleport_next || !tw.is_active)) {
    /* The trigger teleports or uses the tool in the hand. */
    return false;
  }
  if (type == RIGHTMOUSE && (!tw.win || !tw.is_active)) {
    /* With a hand tool: a tap opens the context menu, while held it is Shift for the tool. */
    STRNCPY(ui.context_hold_path, controller.subaction_path);
    ui.context_hold_time = BLI_time_now_seconds();
    ui.context_hold_used = false;
    return true;
  }
  if (!tw.win) {
    return false;
  }

  if (wm_xr_brush_mouse_button(state, controller, type, val)) {
    return true;
  }

  ScrArea *area;
  ARegion *region;
  View3D *v3d;
  if (!wm_xr_tool_window_view_get(tw.win, &area, &region, &v3d)) {
    return false;
  }

  if (!tw.is_frozen && (!STREQ(tw.pointer_path, controller.subaction_path) ||
                        wm_xr_tool_window_panel_in_use(state)))
  {
    /* The view didn't follow this hand, because the other one clicked last or points at the panel:
     * move the view to it first (keeping the depth of the other ray). */
    const wmWindowManager *wm = G_MAIN ? G_MAIN->wm.first() : nullptr;
    const Scene *scene = WM_window_get_active_scene(tw.win);
    if (wm && scene) {
      wm_xr_tool_window_view_set(
          wm, state, nullptr, scene, v3d, region, controller.aim_mat, tw.depth);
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

  wm_xr_tool_window_press_send(
      state, controller, type, wm_xr_tool_window_modifier_get(state), controller.trigger_value);
  return true;
}

bool wm_xr_tool_window_key_send(wmXrSessionState *state,
                                const int type,
                                const int modifier)
{
  wmXrToolWindowState &tw = state->tool_window;
  if (!tw.win || !tw.is_active) {
    if (tw.pending_type != 0 || wm_xr_tools_gesture_running(state)) {
      return false;
    }
    /* The right hand works, like with the hand tools. */
    wm_xr_tool_window_pending_set(tw, type, modifier, "/user/hand/right");
    return true;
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
  wm_xr_ui_panel_modifier_once_clear(state->ui_panel);
  /* Keep the view until the operator started by the key runs (e.g. G: transform). */
  tw.hold_updates = tool_window_hold_updates;
  return true;
}

bool wm_xr_tool_window_wheel(wmXrSessionState *state, const int direction)
{
  wmXrToolWindowState &tw = state->tool_window;
  if (!tw.win || !tw.has_cursor || !wm_xr_tool_window_modal_running(tw.win)) {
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
  if (!tw.win || tw.win != win) {
    return false;
  }
  if (tw.is_text_edit) {
    /* Typed text goes to the 3D viewport, wherever the ray points. */
    ScrArea *area;
    ARegion *region;
    View3D *v3d;
    if (wm_xr_tool_window_view_get(tw.win, &area, &region, &v3d)) {
      wm_xr_tool_window_region_center(region, r_xy);
      return true;
    }
  }
  if (!tw.has_cursor) {
    return false;
  }
  copy_v2_v2_int(r_xy, tw.cursor_xy);
  return true;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Drawing in VR
 * \{ */

/** Lines of the 2D overlays in VR: a dark outline under a light line, visible on any background. */
static void wm_xr_tool_window_lines_draw(const Span<float3> points,
                                         const bool closed,
                                         const float color[4])
{
  const int segments_num = points.size() - (closed ? 0 : 1);
  if (points.size() < 2 || segments_num < 1) {
    return;
  }
  const float outline_color[4] = {0.0f, 0.0f, 0.0f, 0.6f * color[3]};
  const float widths[2] = {4.0f, 2.0f};
  const float *colors[2] = {outline_color, color};

  GPUVertFormat *format = immVertexFormat();
  const uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_POLYLINE_UNIFORM_COLOR);
  float viewport[4];
  GPU_viewport_size_get_f(viewport);
  immUniform2fv("viewportSize", &viewport[2]);
  for (int pass = 0; pass < 2; pass++) {
    immUniform1f("lineWidth", widths[pass] * U.pixelsize);
    immUniformColor4fv(colors[pass]);
    immBegin(GPU_PRIM_LINES, segments_num * 2);
    for (int i = 0; i < segments_num; i++) {
      immVertex3fv(pos, points[i]);
      immVertex3fv(pos, points[(i + 1) % points.size()]);
    }
    immEnd();
  }
  immUnbindProgram();
}

/** Circle in world space around \a center, facing \a normal. */
static void wm_xr_tool_window_circle_points(const float center[3],
                                            const float normal[3],
                                            const float radius,
                                            Vector<float3> &r_points)
{
  constexpr int segments = 48;
  float ax_u[3], ax_v[3], nor[3];
  copy_v3_v3(nor, normal);
  if (normalize_v3(nor) < 1e-6f) {
    return;
  }
  ortho_basis_v3v3_v3(ax_u, ax_v, nor);
  for (int i = 0; i < segments; i++) {
    const float angle = float(i) / float(segments) * 2.0f * float(M_PI);
    float3 co;
    copy_v3_v3(co, center);
    madd_v3_v3fl(co, ax_u, cosf(angle) * radius);
    madd_v3_v3fl(co, ax_v, sinf(angle) * radius);
    r_points.append(co);
  }
}

/**
 * Gestures of the window (box, circle, lasso, lines) are drawn in its view, in pixels: in VR they
 * are drawn on the plane at the gesture depth, facing the (frozen) view. Seen from the hand they
 * cover exactly what the gesture selects.
 */
static void wm_xr_tool_window_gestures_draw(const wmXrToolWindowState &tw,
                                            wmWindow *win,
                                            const View3D *v3d,
                                            const ARegion *region)
{
  if (BLI_listbase_is_empty(&win->runtime->gesture)) {
    return;
  }
  float depth_pt[3];
  wm_xr_tool_window_ray_point(tw.view_mat, tw.depth, depth_pt);

  /* Gesture coordinates are relative to the gesture rectangle. */
  auto to_3d = [&](const wmGesture &gt, const float x, const float y) {
    const float mval[2] = {x + float(gt.winrct.xmin - region->winrct.xmin),
                           y + float(gt.winrct.ymin - region->winrct.ymin)};
    float3 co;
    ED_view3d_win_to_3d(v3d, region, depth_pt, mval, co);
    return co;
  };

  const float color[4] = {1.0f, 1.0f, 1.0f, 0.9f};
  for (const wmGesture &gt : win->runtime->gesture) {
    Vector<float3> points;
    bool closed = true;
    const rcti *rect = static_cast<const rcti *>(gt.customdata);
    switch (gt.type) {
      case WM_GESTURE_RECT:
      case WM_GESTURE_CROSS_RECT:
        if (!rect || (gt.type == WM_GESTURE_CROSS_RECT && !gt.is_active)) {
          break;
        }
        points.append(to_3d(gt, rect->xmin, rect->ymin));
        points.append(to_3d(gt, rect->xmax, rect->ymin));
        points.append(to_3d(gt, rect->xmax, rect->ymax));
        points.append(to_3d(gt, rect->xmin, rect->ymax));
        break;
      case WM_GESTURE_CIRCLE: {
        if (!rect) {
          break;
        }
        /* (xmin, ymin) is the center, xmax the radius. */
        const float3 center = to_3d(gt, rect->xmin, rect->ymin);
        const float3 edge = to_3d(gt, rect->xmin + rect->xmax, rect->ymin);
        float normal[3];
        negate_v3_v3(normal, tw.view_mat[2]);
        wm_xr_tool_window_circle_points(center, normal, len_v3v3(center, edge), points);
        break;
      }
      case WM_GESTURE_LASSO:
      case WM_GESTURE_LINES:
        closed = gt.type == WM_GESTURE_LASSO;
        for (const float2 &point : gt.lasso_points) {
          points.append(to_3d(gt, point.x, point.y));
        }
        break;
      case WM_GESTURE_STRAIGHTLINE:
        if (!rect) {
          break;
        }
        closed = false;
        points.append(to_3d(gt, rect->xmin, rect->ymin));
        points.append(to_3d(gt, rect->xmax, rect->ymax));
        break;
      case WM_GESTURE_POLYLINE:
        for (const short2 &point : gt.polyline_points) {
          points.append(to_3d(gt, point.x, point.y));
        }
        points.append(to_3d(gt, gt.mval.x, gt.mval.y));
        break;
      default:
        break;
    }
    wm_xr_tool_window_lines_draw(points, closed, color);
  }
}

/** Point at the tip of a pen, with the size and color of its stroke. */
static void wm_xr_tool_window_dot_draw(const float location[3],
                                       const float radius,
                                       const float color[4])
{
  GPU_matrix_push();
  GPU_matrix_translate_3fv(location);
  GPU_matrix_scale_1f(radius);
  gpu::Batch *sphere = GPU_batch_preset_sphere(1);
  GPU_batch_program_set_builtin(sphere, GPU_SHADER_3D_UNIFORM_COLOR);
  GPU_batch_uniform_4fv(sphere, "color", color);
  GPU_batch_draw(sphere);
  GPU_matrix_pop();
}

/** Circle of the paint brush on the surface the ray points at, at the size the brush acts with. */
static void wm_xr_tool_window_brush_draw(const wmXrToolWindowState &tw, const float viewer_scale)
{
  if (!tw.has_brush || !(tw.brush_radius_draw > 0.0f)) {
    return;
  }
  if (tw.brush.tool_is_brush && !tw.overlay_hit) {
    /* Pointing past the object, the brush does nothing there. */
    return;
  }
  float normal[3];
  if (tw.overlay_hit) {
    copy_v3_v3(normal, tw.overlay_normal);
  }
  else {
    /* Facing the hand. */
    negate_v3_v3(normal, tw.view_mat[2]);
  }
  Vector<float3> points;
  if (tw.brush.has_dot) {
    /* A pen: what it would draw, and a circle that is always large enough to be seen. */
    wm_xr_tool_window_dot_draw(tw.overlay_location, tw.brush_radius_draw, tw.brush.dot_color);
    const float radius_min = tool_window_dot_circle_radius * viewer_scale;
    if (tw.brush_radius_draw < radius_min) {
      const float color[4] = {1.0f, 1.0f, 1.0f, 0.5f};
      wm_xr_tool_window_circle_points(tw.overlay_location, normal, radius_min, points);
      wm_xr_tool_window_lines_draw(points, true, color);
      points.clear();
    }
  }
  wm_xr_tool_window_circle_points(tw.overlay_location, normal, tw.brush_radius_draw, points);
  const float color[4] = {1.0f, 1.0f, 1.0f, 0.8f};
  wm_xr_tool_window_lines_draw(points, true, color);

  if (BLI_time_now_seconds() < tw.brush.strength_draw_until) {
    /* The strength was just changed: inner circle, as large as the brush at full strength. */
    points.clear();
    wm_xr_tool_window_circle_points(tw.overlay_location,
                                    normal,
                                    tw.brush_radius_draw * min_ff(tw.brush.strength, 1.0f),
                                    points);
    wm_xr_tool_window_lines_draw(points, true, wmXrUiPanelState::hover_color);
  }
}

/** Where something that is dragged over the scene would be dropped. */
static void wm_xr_tool_window_drag_draw(const wmXrToolWindowState &tw, const float viewer_scale)
{
  if (!tw.drag_path[0] || !tw.drag_is_ready) {
    return;
  }
  float normal[3];
  if (tw.overlay_hit) {
    copy_v3_v3(normal, tw.overlay_normal);
  }
  else {
    negate_v3_v3(normal, tw.view_mat[2]);
  }
  if (tw.drag_has_box) {
    const float *size = tw.drag_box_dimensions;
    float3 corners[8];
    for (int i = 0; i < 8; i++) {
      /* The object stands on the surface. */
      const float corner[3] = {(i & 1) ? size[0] : -size[0],
                               (i & 2) ? size[1] : -size[1],
                               (i & 4) ? size[2] * 2.0f : 0.0f};
      mul_v3_m4v3(corners[i], tw.drag_box_mat, corner);
    }
    const float *color = wmXrUiPanelState::hover_color;
    for (const int i : {0, 4}) {
      wm_xr_tool_window_lines_draw(
          {corners[i], corners[i + 1], corners[i + 3], corners[i + 2]}, true, color);
    }
    for (int i = 0; i < 4; i++) {
      wm_xr_tool_window_lines_draw({corners[i], corners[i + 4]}, false, color);
    }
    return;
  }
  for (const float radius : {0.01f, 0.04f}) {
    Vector<float3> points;
    wm_xr_tool_window_circle_points(tw.overlay_location, normal, radius * viewer_scale, points);
    wm_xr_tool_window_lines_draw(points, true, wmXrUiPanelState::hover_color);
  }
}

void wm_xr_tool_window_draw(const bContext *C, const wmXrSessionState *state)
{
  const wmXrToolWindowState &tw = state->tool_window;
  if (!tw.win || !(tw.is_active || tw.gizmos.is_active)) {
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

  /* Draw with the context of the tool window, the matrices of the VR view are set already. */
  bContext *C_tool = const_cast<bContext *>(C);
  const XrToolWindowContextPrev prev = wm_xr_tool_window_context_set(
      C_tool, tw.win, area, region);

  /* Operator drawing in 3D (knife cuts, ruler, ...). */
  if (tw.is_active) {
    ED_region_draw_cb_draw(C_tool, region, REGION_DRAW_POST_VIEW);
  }
  /* Gizmos of the active tool (transform, extrude, spin, ...). They are sized for the tool view,
   * which is at the controller: so they appear at a size relative to the distance from the hand.
   */
  if (region->runtime->gizmo_map && (v3d->gizmo_flag & V3D_GIZMO_HIDE) == 0) {
    WM_gizmomap_draw(region->runtime->gizmo_map, C_tool, WM_GIZMOMAP_DRAWSTEP_3D);
  }

  wm_xr_tool_window_context_restore(C_tool, prev);
  if (!tw.is_active) {
    return;
  }

  /* 2D overlays of the view (box, lasso, circle select, brush circle), on top of the scene. */
  const GPUDepthTest depth_test_prev = GPU_depth_test_get();
  GPU_depth_test(GPU_DEPTH_NONE);
  GPU_blend(GPU_BLEND_ALPHA);
  wm_xr_tool_window_gestures_draw(tw, tw.win, v3d, region);
  wm_xr_tool_window_brush_draw(tw, max_ff(state->viewer_scale, 1e-4f));
  wm_xr_tool_window_drag_draw(tw, max_ff(state->viewer_scale, 1e-4f));
  GPU_blend(GPU_BLEND_NONE);
  GPU_depth_test(depth_test_prev);
}

/** \} */

}  // namespace blender
