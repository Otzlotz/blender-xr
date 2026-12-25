/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR UI Panels (experimental)
 *
 * Shows regular Blender windows as floating panels inside the VR session, and lets the VR
 * controllers operate them:
 * - Each window is composited into an off-screen texture every time it is redrawn
 *   (#wm_xr_ui_panel_window_draw_post), the texture is drawn as a quad in VR. Up to
 *   #XR_UI_PANELS_MAX windows can be shown at the same time.
 * - The aim ray of a controller acts as mouse cursor (#wm_xr_ui_panel_actions_update): the hit
 *   location on the quad is converted to window coordinates and sent to the window as
 *   #MOUSEMOVE event.
 * - Dedicated XR actions are handled directly (#wm_xr_ui_panel_action_handle):
 *   - #WM_OT_xr_ui_click (trigger): #LEFTMOUSE press/release, presses VR-only buttons.
 *   - #WM_OT_xr_ui_context (B/Y button): #RIGHTMOUSE click (context menus). Held and moved it
 *     is the #MIDDLEMOUSE button, which pans node editors, images and lists.
 *   - #WM_OT_xr_ui_grab (grip): move the panel with the controller.
 *   - #WM_OT_xr_ui_scroll (thumbstick up/down): repeated mouse wheel events. Left/right scrolls
 *     sideways.
 * - Dragging (assets, materials, files, ...) works between windows, and from a window into the
 *   scene (#wm_xr_ui_panel_drag_update).
 * - To make the desktop UI easier to use with a shaky ray, the cursor is smoothed, snaps to the
 *   nearest interactive button when close to it, stays at the pressed location until the ray
 *   moved clearly (so clicks don't turn into drags), and the window can use a larger UI scale
 *   (#wmWindowRuntime::xr_ui_scale).
 * - VR-only widgets (see `wm_xr_ui_surface.cc`):
 *   - A toolbar below each panel: virtual Ctrl/Shift/Alt keys, keyboard, pin mode (room, world,
 *     hand), diagnostics, close.
 *   - A virtual keyboard that opens automatically while a text or number field is edited.
 *   - A resize handle at the bottom right corner of each panel.
 *
 * Since the windows are real, everything inside them works as usual: buttons, sliders, menus,
 * pop-ups, tooltips, add-on panels, any editor type.
 */

#include "BLI_fileops.hh"
#include "BLI_listbase.hh"
#include "BLI_math_constants.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_rotation_c.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_path_utils.hh"
#include "BLI_rect.hh"
#include "BLI_string.hh"
#include "BLI_time.hh"
#include "BLI_vector.hh"
#include "BLO_readfile.hh"
#include "BLT_translation.hh"

#include "BKE_appdir.hh"
#include "BKE_context.hh"
#include "BKE_global.hh"
#include "BKE_idprop.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_report.hh"
#include "BKE_screen.hh"
#include "BKE_wm_runtime.hh"

#include "DNA_screen_types.h"
#include "DNA_userdef_types.h"
#include "DNA_windowmanager_types.h"
#include "DNA_workspace_types.h"

#include "GPU_context.hh"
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
#include "UI_view2d.hh"
#include "interface_intern.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "wm_draw.hh"
#include "wm_event_system.hh"
#include "wm_event_types.hh"
#include "wm_window.hh"
#include "wm_xr.hh"
#include "wm_xr_intern.hh"
#include "wm_xr_test_input.hh"

namespace blender {

/** Panel size per window pixel, in base space units (meters at the default scale). */
static constexpr float ui_panel_size_per_pixel = 0.0006f;
/** Distance from the viewer at which new panels are placed. */
static constexpr float ui_panel_distance = 0.7f;
/** How far below eye level new panels are placed. */
static constexpr float ui_panel_height_offset = 0.15f;
/** Horizontal angle between panels placed next to each other (degrees). */
static constexpr float ui_panel_placement_angle = 40.0f;
/** Range of the physical size factor of a panel. */
static constexpr float ui_panel_scale_min = 0.3f;
static constexpr float ui_panel_scale_max = 4.0f;

/** Maximum distance (window pixels) at which the cursor snaps to a button. */
static constexpr float ui_panel_snap_radius = 14.0f;
/** Cursor smoothing: movements below this distance (window pixels) are damped. */
static constexpr float ui_panel_smooth_distance = 40.0f;
static constexpr float ui_panel_smooth_min_factor = 0.2f;
/** The tip of the controller is steadier than the end of the ray. */
static constexpr float ui_panel_smooth_min_factor_touch = 0.5f;
/**
 * While a mouse button is held, the cursor stays at the pressed location until the ray moved
 * this far (window pixels), then the press becomes a drag. Avoids accidental drags when clicking
 * with a shaky ray, while dragging number fields or sliders still works.
 */
static constexpr float ui_panel_drag_threshold = 12.0f;
/** Interval of repeated scroll steps while the thumbstick is held (seconds). */
static constexpr double ui_panel_scroll_interval = 0.08;
/** Interval when the thumbstick is only pushed a little, for scrolling step by step. */
static constexpr double ui_panel_scroll_interval_slow = 0.25;
/** Thumbstick deflection that scrolls sideways. */
static constexpr float ui_panel_scroll_side_threshold = 0.6f;
/**
 * Presses in quick succession within this distance (window pixels) are at the same location:
 * otherwise double clicks fail with a shaky ray.
 */
static constexpr float ui_panel_double_click_radius = 30.0f;
/** Steps and range of the interface scale of a window. */
static constexpr float ui_panel_ui_scale_step = 0.15f;
static constexpr float ui_panel_ui_scale_min = 0.75f;
static constexpr float ui_panel_ui_scale_max = 3.0f;

/** Gap between a panel and the widgets attached to it (base space units, unscaled). */
static constexpr float ui_panel_widget_gap = 0.01f;
/** Size of the resize handle at the bottom right corner (base space units, unscaled). */
static constexpr float ui_panel_handle_size = 0.035f;
/** Interval of updates of the diagnostics text (seconds). */
static constexpr double ui_panel_info_interval = 0.5;
/** Distance of menus and other pop-ups in front of their window (base space units, unscaled). */
static constexpr float ui_panel_popup_offset = 0.004f;
/** B/Y pressed shorter than this while dragging in a window cancels the drag. */
static constexpr double ui_panel_drag_cancel_tap_time = 0.5;
/** Cursor location outside of the window and everything that can extend past its borders. */
static constexpr int ui_panel_outside_xy[2] = {-20000, -20000};

static const char *ui_click_ot_idname = "WM_OT_xr_ui_click";
static const char *ui_context_ot_idname = "WM_OT_xr_ui_context";
static const char *ui_grab_ot_idname = "WM_OT_xr_ui_grab";
static const char *ui_scroll_ot_idname = "WM_OT_xr_ui_scroll";
static const char *ui_radial_ot_idname = "WM_OT_xr_ui_radial";
static const char *ui_radial_stick_ot_idname = "WM_OT_xr_ui_radial_stick";

enum eXrUiScrollDirection {
  XR_UI_SCROLL_UP = 0,
  XR_UI_SCROLL_DOWN = 1,
};

/** Button IDs of the panel toolbar. */
enum eXrUiToolbarButton {
  XR_UI_TOOLBAR_CTRL = 1,
  XR_UI_TOOLBAR_SHIFT,
  XR_UI_TOOLBAR_ALT,
  XR_UI_TOOLBAR_KEYBOARD,
  XR_UI_TOOLBAR_TEXT_SMALLER,
  XR_UI_TOOLBAR_TEXT_LARGER,
  XR_UI_TOOLBAR_VIEW_ALL,
  XR_UI_TOOLBAR_PIN,
  XR_UI_TOOLBAR_INFO,
  XR_UI_TOOLBAR_CLOSE,
  /** Bars: keep showing the same data-block. */
  XR_UI_TOOLBAR_PIN_DATA,
};

/** Result of #wm_xr_ui_panel_snap_to_button(). */
enum eXrUiSnapResult {
  XR_UI_SNAP_NONE = 0,
  /** The cursor is over an interactive button already. */
  XR_UI_SNAP_INSIDE,
  /** The cursor was moved onto a nearby button. */
  XR_UI_SNAP_SNAPPED,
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

static wmXrController *wm_xr_ui_panel_controller_find(wmXrSessionState *state,
                                                      const char *subaction_path)
{
  if (subaction_path[0] == '\0') {
    return nullptr;
  }
  return static_cast<wmXrController *>(BLI_findstring(
      &state->controllers, subaction_path, offsetof(wmXrController, subaction_path)));
}

static int wm_xr_ui_panel_index_of_window(const wmXrUiPanelState &ui, const wmWindow *win)
{
  for (int i = 0; i < XR_UI_PANELS_MAX; i++) {
    if (ui.panels[i].win == win) {
      return i;
    }
  }
  return -1;
}

bool wm_xr_ui_panel_window_modal_running(const wmWindow *win)
{
  for (const wmEventHandler &handler : win->runtime->modalhandlers) {
    if (handler.type == WM_HANDLER_TYPE_OP) {
      const wmEventHandler_Op &op_handler = reinterpret_cast<const wmEventHandler_Op &>(handler);
      if (op_handler.op && !op_handler.is_fileselect) {
        return true;
      }
    }
  }
  return false;
}

/** Like above, or a button is dragged (e.g. a number field), which is not an operator. */
static bool wm_xr_ui_panel_window_drag_running(const wmWindow *win)
{
  for (const wmEventHandler &handler : win->runtime->modalhandlers) {
    if (handler.type == WM_HANDLER_TYPE_UI) {
      return true;
    }
  }
  return wm_xr_ui_panel_window_modal_running(win);
}

float wm_xr_ui_panel_px_size_get(const wmXrUiPanel &panel)
{
  return ui_panel_size_per_pixel * panel.scale;
}

static int wm_xr_ui_panel_count(const wmXrUiPanelState &ui)
{
  int count = 0;
  for (const wmXrUiPanel &panel : ui.panels) {
    if (panel.win) {
      count++;
    }
  }
  return count;
}

/** Virtual modifier keys that apply to the next event. */
static wmEventModifierFlag wm_xr_ui_panel_modifier_get(const wmXrUiPanelState &ui)
{
  return wmEventModifierFlag(ui.modifier_once | ui.modifier_locked);
}

int wm_xr_ui_panel_modifier_for_hands(const wmXrUiPanelState &ui)
{
  return ui.modifier_once | ui.modifier_locked | (ui.context_hold_path[0] ? KM_SHIFT : 0);
}

static void wm_xr_ui_panel_toolbars_tag(wmXrUiPanelState &ui)
{
  for (wmXrUiPanel &panel : ui.panels) {
    panel.toolbar.is_dirty = true;
  }
}

void wm_xr_ui_panel_modifier_once_clear(wmXrUiPanelState &ui)
{
  if (ui.modifier_once != 0) {
    ui.modifier_once = 0;
    wm_xr_ui_panel_toolbars_tag(ui);
  }
}

/** Matrix with scale removed. */
static void wm_xr_ui_panel_mat_normalized(const float mat[4][4], float r_mat[4][4])
{
  copy_m4_m4(r_mat, mat);
  normalize_m4(r_mat);
}

/** Matrix of \a parent translated by \a x, \a y in its local XY plane. */
static void wm_xr_ui_panel_mat_offset(const float parent[4][4],
                                      const float x,
                                      const float y,
                                      float r_mat[4][4])
{
  copy_m4_m4(r_mat, parent);
  madd_v3_v3fl(r_mat[3], parent[0], x);
  madd_v3_v3fl(r_mat[3], parent[1], y);
  /* Slightly in front, avoids z-fighting with the panel backdrop. */
  madd_v3_v3fl(r_mat[3], parent[2], 0.0005f);
}

/** Remove a panel. The toolbar GPU data stays allocated for reuse, see #wm_xr_ui_panel_free(). */
static void wm_xr_ui_panel_remove(const wmWindowManager *wm, wmXrSessionState *state, int index)
{
  wmXrUiPanelState &ui = state->ui_panel;
  wmXrUiPanel &panel = ui.panels[index];
  if (ui.pinch.is_active && ui.pinch.panel == index) {
    wm_xr_ui_touch_pinch_end(ui);
  }
  if (wm_xr_ui_panel_window_is_valid(wm, panel.win)) {
    if (ui.drag_path[0] && ui.drag_panel == index) {
      /* The release of the button below must not drop it here. Not with an event, the window may
       * be closed before it is handled. */
      wm_drags_exit(const_cast<wmWindowManager *>(wm), panel.win);
      WM_drag_free_list(&wm->runtime->drags);
    }
    if (panel.press_path[0] != '\0' && !panel.press_is_pending) {
      /* Don't leave the window with a mouse button that is held down forever. */
      wm_event_add_xr_ui(panel.win,
                         wmEventType(panel.press_type),
                         KM_RELEASE,
                         panel.cursor_xy,
                         wmEventModifierFlag(panel.press_modifier),
                         nullptr);
    }
    if (panel.has_cursor) {
      const int *xy = ui_panel_outside_xy;
      wm_event_add_xr_ui(panel.win, MOUSEMOVE, KM_NOTHING, xy, wmEventModifierFlag(0), nullptr);
    }
    wm_xr_ui_panel_window_ui_scale_set(panel.win, 1.0f);
    panel.win->runtime->xr_popup_margin = 0;
  }

  /* The window contents are drawn in the GPU context of the window: don't reuse them for another
   * window, an off-screen buffer supports only a few contexts (loading layouts one after another
   * would exceed that). The toolbar is drawn in the XR context and stays allocated for reuse. */
  if (panel.offscreen) {
    GPU_offscreen_free(panel.offscreen);
  }
  if (panel.popup_offscreen) {
    GPU_offscreen_free(panel.popup_offscreen);
  }
  GPUOffScreen *toolbar_offscreen = panel.toolbar.offscreen;
  panel = wmXrUiPanel{};
  panel.toolbar.offscreen = toolbar_offscreen;

  if (ui.keyboard_panel == index) {
    ui.keyboard_panel = -1;
    ui.keyboard_forced = false;
  }
  if (ui.info_panel == index) {
    ui.info_panel = -1;
  }
  if (ui.drag_panel == index) {
    ui.drag_path[0] = '\0';
  }

  for (wmXrController &controller : state->controllers) {
    if (controller.ui_panel_index == index) {
      controller.ui_panel_index = -1;
      controller.ui_panel_hit = false;
      controller.ui_ray_target = XR_UI_RAY_TARGET_NONE;
    }
    if (controller.ui_panel_uv_index == index) {
      controller.ui_panel_uv_index = -1;
    }
    if (controller.ui_press_surface == &panel.toolbar) {
      controller.ui_press_surface = nullptr;
    }
    if (controller.ui_surface == &panel.toolbar) {
      controller.ui_surface = nullptr;
    }
  }
}

static void wm_xr_ui_panel_remove_all(const wmWindowManager *wm, wmXrSessionState *state)
{
  for (int i = 0; i < XR_UI_PANELS_MAX; i++) {
    if (state->ui_panel.panels[i].win) {
      wm_xr_ui_panel_remove(wm, state, i);
    }
  }
}

void wm_xr_ui_panel_free(wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;
  if (const wmWindowManager *wm = G_MAIN ? G_MAIN->wm.first() : nullptr) {
    wm_xr_ui_panel_remove_all(wm, state);
  }
  for (wmXrUiPanel &panel : ui.panels) {
    if (panel.offscreen) {
      GPU_offscreen_free(panel.offscreen);
    }
    if (panel.popup_offscreen) {
      GPU_offscreen_free(panel.popup_offscreen);
    }
    wm_xr_ui_surface_free(panel.toolbar);
    panel = wmXrUiPanel{};
  }
  wm_xr_ui_surface_free(ui.keyboard);
  wm_xr_ui_surface_free(ui.info);
  wm_xr_ui_surface_free(ui.radial);
  wm_xr_ui_surface_free(ui.wrist);
  wm_xr_ui_surface_free(ui.message);
  for (wmXrUiSurface &hints : ui.hints) {
    wm_xr_ui_surface_free(hints);
  }
  ui = wmXrUiPanelState{};
  ui.keyboard_panel = -1;
  ui.info_panel = -1;
  ui.radial_stick_button = -1;
}

/**
 * Place a new panel in front of the viewer, upright and facing the viewer. Further panels are
 * placed next to it, alternating right and left. Base space is Z-up (see
 * #wm_xr_session_base_pose_calc()).
 */
static bool wm_xr_ui_panel_place(wmXrSessionState *state, wmXrUiPanel &panel)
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

  float yaw = 0.0f, height = -ui_panel_height_offset, distance = ui_panel_distance;
  if (panel.has_placement) {
    /* From a layout template. */
    yaw = panel.placement_yaw;
    height = panel.placement_height;
    distance = panel.placement_distance;
  }
  else {
    /* 0, +1, -1, +2, -2, ... steps, until the place is free. */
    for (int i = 0; i <= XR_UI_PANELS_MAX; i++) {
      const int step = (i + 1) / 2 * ((i % 2) ? -1 : 1);
      yaw = ui_panel_placement_angle * float(step);
      float rot[3][3], dir[3];
      axis_angle_to_mat3_single(rot, 'Z', DEG2RADF(yaw));
      mul_v3_m3v3(dir, rot, forward);
      bool is_free = true;
      for (const wmXrUiPanel &other : state->ui_panel.panels) {
        if (!other.win || !other.is_placed || &other == &panel || other.is_bar) {
          continue;
        }
        float to_other[3];
        sub_v3_v3v3(to_other, other.mat_base[3], viewer_mat[3]);
        to_other[2] = 0.0f;
        /* Panels far away are not in the way. */
        const float other_distance = normalize_v3(to_other);
        if (other_distance > 1e-4f && other_distance < distance * 2.5f &&
            dot_v3v3(dir, to_other) > cosf(DEG2RADF(ui_panel_placement_angle * 0.7f)))
        {
          is_free = false;
          break;
        }
      }
      if (is_free) {
        break;
      }
    }
  }
  if (yaw != 0.0f) {
    float rot[3][3];
    axis_angle_to_mat3_single(rot, 'Z', DEG2RADF(yaw));
    mul_m3_v3(rot, forward);
  }

  const float up[3] = {0.0f, 0.0f, 1.0f};
  float x_axis[3], y_axis[3], z_axis[3];
  negate_v3_v3(z_axis, forward);
  cross_v3_v3v3(x_axis, up, z_axis);
  normalize_v3(x_axis);
  cross_v3_v3v3(y_axis, z_axis, x_axis);

  float(*mat)[4] = panel.mat_base;
  unit_m4(mat);
  copy_v3_v3(mat[0], x_axis);
  copy_v3_v3(mat[1], y_axis);
  copy_v3_v3(mat[2], z_axis);
  madd_v3_v3v3fl(mat[3], viewer_mat[3], forward, distance);
  mat[3][2] += height;

  panel.is_placed = true;
  panel.has_placement = false;
  return true;
}

static void wm_xr_ui_panel_uv_to_window_xy(const wmXrUiPanel &panel,
                                           const float uv[2],
                                           int r_xy[2])
{
  /* Menus can be left of and below the window. */
  r_xy[0] = int(floorf(uv[0] * float(panel.win_size[0])));
  r_xy[1] = int(floorf(uv[1] * float(panel.win_size[1])));
}

/** Whether any button of the window is in text or number editing. */
static bool wm_xr_ui_panel_window_is_text_editing(wmWindow *win)
{
  bScreen *screen = WM_window_get_active_screen(win);
  if (!screen) {
    return false;
  }
  auto region_is_editing = [](ARegion *region) {
    ui::Button *but = ui::region_find_active_but(region);
    return but && ui::button_is_editing(but);
  };
  for (ARegion &region : screen->regionbase) {
    if (region_is_editing(&region)) {
      return true;
    }
  }
  ED_screen_areas_iter (win, screen, area) {
    for (ARegion &region : area->regionbase) {
      if (region_is_editing(&region)) {
        return true;
      }
    }
  }
  return false;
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
  wmXrUiPanelState &ui = wm->xr.runtime->session_state.ui_panel;
  const int index = wm_xr_ui_panel_index_of_window(ui, win);
  if (index == -1) {
    return;
  }
  wmXrUiPanel &panel = ui.panels[index];

  wm_draw_window_to_offscreen(C, win, &panel.offscreen);
  wm_draw_window_popups_to_offscreen(win, &panel.popup_offscreen, &panel.popup_rect);
  if (panel.offscreen) {
    panel.win_size[0] = GPU_offscreen_width(panel.offscreen);
    panel.win_size[1] = GPU_offscreen_height(panel.offscreen);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name VR-only Widgets (toolbar, keyboard, diagnostics)
 * \{ */

/** Height of the toolbar in pixels. */
static constexpr int ui_toolbar_height = 48;

static void wm_xr_ui_panel_toolbar_build(const wmXrUiPanelState &ui,
                                         wmXrUiPanel &panel,
                                         const int index)
{
  wmXrUiSurface &toolbar = panel.toolbar;
  const int hover = toolbar.hover_button;
  const int press = toolbar.press_button;

  struct ToolbarItem {
    int id;
    int width;
    const char *label;
  };
  const char *pin_label = (panel.anchor == XR_UI_PANEL_ANCHOR_HAND)  ? "Pin: Hand" :
                          (panel.anchor == XR_UI_PANEL_ANCHOR_WORLD) ? "Pin: World" :
                                                                       "Pin: Room";
  Vector<ToolbarItem, 16> items;
  if (panel.is_bar) {
    if (wm_xr_ui_bar_is_detached(panel)) {
      items.append({XR_UI_TOOLBAR_PIN_DATA, 104, "Pin Data"});
    }
    items.append({XR_UI_TOOLBAR_PIN, 126, pin_label});
    items.append({XR_UI_TOOLBAR_CLOSE, 72, "Close"});
  }
  else {
    items.extend({
        {XR_UI_TOOLBAR_CTRL, 64, "Ctrl"},
        {XR_UI_TOOLBAR_SHIFT, 68, "Shift"},
        {XR_UI_TOOLBAR_ALT, 56, "Alt"},
        {0, 8, nullptr},
        {XR_UI_TOOLBAR_KEYBOARD, 110, "Keyboard"},
        {XR_UI_TOOLBAR_TEXT_SMALLER, 48, "A-"},
        {XR_UI_TOOLBAR_TEXT_LARGER, 48, "A+"},
        {XR_UI_TOOLBAR_VIEW_ALL, 96, "View All"},
        {0, 8, nullptr},
        {XR_UI_TOOLBAR_PIN, 126, pin_label},
        {XR_UI_TOOLBAR_INFO, 60, "Info"},
        {XR_UI_TOOLBAR_CLOSE, 72, "Close"},
    });
  }

  int width = 0;
  for (const auto &item : items) {
    width += item.width;
  }
  wm_xr_ui_surface_reset(toolbar, width, ui_toolbar_height, ui_panel_size_per_pixel * panel.scale);

  const int modifier_items[][2] = {
      {XR_UI_TOOLBAR_CTRL, KM_CTRL}, {XR_UI_TOOLBAR_SHIFT, KM_SHIFT}, {XR_UI_TOOLBAR_ALT, KM_ALT}};

  int x = 0;
  for (const auto &item : items) {
    if (item.label) {
      int flag = 0;
      for (const auto &modifier_item : modifier_items) {
        if (modifier_item[0] == item.id) {
          if (ui.modifier_locked & modifier_item[1]) {
            flag |= XR_UI_BUTTON_LOCKED;
          }
          else if (ui.modifier_once & modifier_item[1]) {
            flag |= XR_UI_BUTTON_ACTIVE;
          }
        }
      }
      if ((item.id == XR_UI_TOOLBAR_KEYBOARD && ui.keyboard_panel == index) ||
          (item.id == XR_UI_TOOLBAR_INFO && ui.info_panel == index) ||
          (item.id == XR_UI_TOOLBAR_PIN_DATA && wm_xr_ui_bar_is_pinned(panel)))
      {
        flag |= XR_UI_BUTTON_ACTIVE;
      }
      const rcti rect = {x, x + item.width, 0, ui_toolbar_height};
      wm_xr_ui_surface_button_add(toolbar, item.id, rect, item.label, flag);
    }
    x += item.width;
  }

  /* Keep the hover and press state (same layout every time). */
  toolbar.hover_button = (hover < toolbar.buttons_len) ? hover : -1;
  toolbar.press_button = (press < toolbar.buttons_len) ? press : -1;
}

/** Special keys of the virtual keyboard (character keys use their index in #keyboard_keys). */
enum eXrUiKey {
  XR_UI_KEY_ESC = 1000,
  XR_UI_KEY_BACKSPACE,
  XR_UI_KEY_TAB,
  XR_UI_KEY_ENTER,
  XR_UI_KEY_SHIFT,
  XR_UI_KEY_SPACE,
  XR_UI_KEY_LEFT,
  XR_UI_KEY_RIGHT,
  XR_UI_KEY_UP,
  XR_UI_KEY_DOWN,
  XR_UI_KEY_HOME,
  XR_UI_KEY_END,
  XR_UI_KEY_DELETE,
  XR_UI_KEY_HIDE,
};

struct XrUiKeyDef {
  /** Row, from the top. */
  int row;
  /** Width in key units. */
  float width;
  /** #eXrUiKey for special keys, 0 for character keys. */
  int special;
  const char *label;
  const char *label_shift;
  /** Event type (e.g. #EVT_AKEY), #EVT_UNKNOWNKEY for characters without own key type. */
  int type;
};

/* German (QWERTZ) layout, with keys for text editing and navigation. */
static const XrUiKeyDef keyboard_keys[] = {
    {0, 1.25f, XR_UI_KEY_ESC, "Esc", "Esc", EVT_ESCKEY},
    {0, 1, 0, "1", "!", EVT_ONEKEY},
    {0, 1, 0, "2", "\"", EVT_TWOKEY},
    {0, 1, 0, "3", "§", EVT_THREEKEY},
    {0, 1, 0, "4", "$", EVT_FOURKEY},
    {0, 1, 0, "5", "%", EVT_FIVEKEY},
    {0, 1, 0, "6", "&", EVT_SIXKEY},
    {0, 1, 0, "7", "/", EVT_SEVENKEY},
    {0, 1, 0, "8", "(", EVT_EIGHTKEY},
    {0, 1, 0, "9", ")", EVT_NINEKEY},
    {0, 1, 0, "0", "=", EVT_ZEROKEY},
    {0, 1, 0, "ß", "?", EVT_UNKNOWNKEY},
    {0, 1.75f, XR_UI_KEY_BACKSPACE, "Back", "Back", EVT_BACKSPACEKEY},

    {1, 1.5f, XR_UI_KEY_TAB, "Tab", "Tab", EVT_TABKEY},
    {1, 1, 0, "q", "Q", EVT_QKEY},
    {1, 1, 0, "w", "W", EVT_WKEY},
    {1, 1, 0, "e", "E", EVT_EKEY},
    {1, 1, 0, "r", "R", EVT_RKEY},
    {1, 1, 0, "t", "T", EVT_TKEY},
    {1, 1, 0, "z", "Z", EVT_ZKEY},
    {1, 1, 0, "u", "U", EVT_UKEY},
    {1, 1, 0, "i", "I", EVT_IKEY},
    {1, 1, 0, "o", "O", EVT_OKEY},
    {1, 1, 0, "p", "P", EVT_PKEY},
    {1, 1, 0, "ü", "Ü", EVT_UNKNOWNKEY},
    {1, 1.5f, 0, "+", "*", EVT_UNKNOWNKEY},

    {2, 1.75f, XR_UI_KEY_DELETE, "Del", "Del", EVT_DELKEY},
    {2, 1, 0, "a", "A", EVT_AKEY},
    {2, 1, 0, "s", "S", EVT_SKEY},
    {2, 1, 0, "d", "D", EVT_DKEY},
    {2, 1, 0, "f", "F", EVT_FKEY},
    {2, 1, 0, "g", "G", EVT_GKEY},
    {2, 1, 0, "h", "H", EVT_HKEY},
    {2, 1, 0, "j", "J", EVT_JKEY},
    {2, 1, 0, "k", "K", EVT_KKEY},
    {2, 1, 0, "l", "L", EVT_LKEY},
    {2, 1, 0, "ö", "Ö", EVT_UNKNOWNKEY},
    {2, 1, 0, "ä", "Ä", EVT_UNKNOWNKEY},
    {2, 1.25f, XR_UI_KEY_ENTER, "Enter", "Enter", EVT_RETKEY},

    {3, 1.5f, XR_UI_KEY_SHIFT, "Shift", "Shift", EVT_LEFTSHIFTKEY},
    {3, 1, 0, "<", ">", EVT_UNKNOWNKEY},
    {3, 1, 0, "y", "Y", EVT_YKEY},
    {3, 1, 0, "x", "X", EVT_XKEY},
    {3, 1, 0, "c", "C", EVT_CKEY},
    {3, 1, 0, "v", "V", EVT_VKEY},
    {3, 1, 0, "b", "B", EVT_BKEY},
    {3, 1, 0, "n", "N", EVT_NKEY},
    {3, 1, 0, "m", "M", EVT_MKEY},
    {3, 1, 0, ",", ";", EVT_COMMAKEY},
    {3, 1, 0, ".", ":", EVT_PERIODKEY},
    {3, 1, 0, "-", "_", EVT_MINUSKEY},
    {3, 1.5f, 0, "#", "'", EVT_UNKNOWNKEY},

    {4, 1.25f, XR_UI_KEY_HIDE, "Hide", "Hide", EVENT_NONE},
    {4, 1, 0, "@", "€", EVT_UNKNOWNKEY},
    {4, 1, 0, "[", "{", EVT_LEFTBRACKETKEY},
    {4, 1, 0, "]", "}", EVT_RIGHTBRACKETKEY},
    {4, 1, 0, "\\", "|", EVT_BACKSLASHKEY},
    {4, 2.5f, XR_UI_KEY_SPACE, "Space", "Space", EVT_SPACEKEY},
    {4, 1, XR_UI_KEY_LEFT, "Left", "Left", EVT_LEFTARROWKEY},
    {4, 1, XR_UI_KEY_RIGHT, "Right", "Right", EVT_RIGHTARROWKEY},
    {4, 1, XR_UI_KEY_UP, "Up", "Up", EVT_UPARROWKEY},
    {4, 1.15f, XR_UI_KEY_DOWN, "Down", "Down", EVT_DOWNARROWKEY},
    {4, 1.15f, XR_UI_KEY_HOME, "Home", "Home", EVT_HOMEKEY},
    {4, 0.95f, XR_UI_KEY_END, "End", "End", EVT_ENDKEY},
};

/** Size of one key unit in pixels. */
static constexpr int ui_keyboard_key_size = 56;
static constexpr int ui_keyboard_rows = 5;

static void wm_xr_ui_panel_keyboard_build(wmXrUiPanelState &ui, const float scale)
{
  wmXrUiSurface &keyboard = ui.keyboard;
  const int hover = keyboard.hover_button;
  const int press = keyboard.press_button;

  /* Width of the widest row. */
  float row_width[ui_keyboard_rows] = {0.0f};
  for (const XrUiKeyDef &key : keyboard_keys) {
    row_width[key.row] += key.width;
  }
  float max_width = 0.0f;
  for (const float width : row_width) {
    max_width = max_ff(max_width, width);
  }
  const int width = int(max_width * float(ui_keyboard_key_size));
  const int height = ui_keyboard_rows * ui_keyboard_key_size;
  wm_xr_ui_surface_reset(keyboard, width, height, ui_panel_size_per_pixel * scale);

  float x = 0.0f;
  int row = -1;
  for (int i = 0; i < int(ARRAY_SIZE(keyboard_keys)); i++) {
    const XrUiKeyDef &key = keyboard_keys[i];
    if (key.row != row) {
      row = key.row;
      /* Center the row. */
      x = (max_width - row_width[row]) * 0.5f * float(ui_keyboard_key_size);
    }
    const int key_width = int(key.width * float(ui_keyboard_key_size));
    const int y = height - (row + 1) * ui_keyboard_key_size;
    const rcti rect = {int(x), int(x) + key_width, y, y + ui_keyboard_key_size};
    int flag = 0;
    if (key.special == XR_UI_KEY_SHIFT && ui.keyboard_shift) {
      flag |= XR_UI_BUTTON_ACTIVE;
    }
    wm_xr_ui_surface_button_add(keyboard,
                                key.special ? key.special : i,
                                rect,
                                ui.keyboard_shift ? key.label_shift : key.label,
                                flag);
    x += float(key_width);
  }

  keyboard.hover_button = (hover < keyboard.buttons_len) ? hover : -1;
  keyboard.press_button = (press < keyboard.buttons_len) ? press : -1;
}

/** Short name of a controller ("Left", "Right") for the diagnostics. */
static const char *wm_xr_ui_panel_controller_name(const char *subaction_path)
{
  if (STREQ(subaction_path, "/user/hand/left")) {
    return "Left";
  }
  if (STREQ(subaction_path, "/user/hand/right")) {
    return "Right";
  }
  return subaction_path;
}

static void wm_xr_ui_panel_info_update(const wmWindowManager *wm, wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;
  const double time = BLI_time_now_seconds();
  if (time < ui.info_update_time && ui.info.buttons_len > 0) {
    return;
  }
  ui.info_update_time = time + ui_panel_info_interval;

  /* Collect the lines first, only redraw if something changed. */
  char lines[4][96];
  int lines_len = 0;

  char runtime_name[128];
  WM_xr_session_runtime_name_get(&wm->xr, runtime_name);
  SNPRINTF(lines[lines_len], "OpenXR runtime: %s", runtime_name[0] ? runtime_name : "-");
  lines_len++;

  for (const wmXrController &controller : state->controllers) {
    if (lines_len >= int(ARRAY_SIZE(lines))) {
      break;
    }
    char profile[256];
    wm_xr_session_interaction_profile_get(
        &wm->xr, controller.subaction_path, profile, sizeof(profile));
    /* Strip the common prefix. */
    const char *prefix = "/interaction_profiles/";
    const char *profile_short = STRPREFIX(profile, prefix) ? profile + strlen(prefix) : profile;
    SNPRINTF(lines[lines_len],
             "%s: %s%s",
             wm_xr_ui_panel_controller_name(controller.subaction_path),
             profile_short[0] ? profile_short : "-",
             controller.aim_active ? "" : " (not tracked)");
    lines_len++;
  }

  bool changed = (ui.info.buttons_len != lines_len);
  for (int i = 0; !changed && i < lines_len; i++) {
    changed = !STREQ(ui.info.buttons[i].label, lines[i]);
  }
  if (!changed) {
    return;
  }

  const int line_height = 30;
  const int width = 640;
  wm_xr_ui_surface_reset(ui.info, width, line_height * lines_len, ui.info.px_size);
  for (int i = 0; i < lines_len; i++) {
    const int y = (lines_len - 1 - i) * line_height;
    const rcti rect = {0, width, y, y + line_height};
    wm_xr_ui_surface_button_add(ui.info, 0, rect, lines[i], XR_UI_BUTTON_LABEL);
  }
}

/** Update visibility, contents and placement of all VR-only widgets. */
static void wm_xr_ui_panel_widgets_update(const wmWindowManager *wm, wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;

  /* Show the keyboard while text is edited in one of the windows. */
  int editing_panel = -1;
  for (int i = 0; i < XR_UI_PANELS_MAX; i++) {
    wmXrUiPanel &panel = ui.panels[i];
    if (panel.win && wm_xr_ui_panel_window_is_text_editing(panel.win)) {
      editing_panel = i;
      break;
    }
  }
  const int tool_panel = state->tool_window.win ?
                             wm_xr_ui_panel_index_of_window(ui, state->tool_window.win) :
                             -1;
  if (!state->tool_window.is_text_edit) {
    ui.keyboard_text_hidden = false;
  }
  if (editing_panel != -1) {
    ui.keyboard_panel = editing_panel;
  }
  else if (state->tool_window.is_text_edit && tool_panel != -1 && !ui.keyboard_forced &&
           !ui.keyboard_text_hidden)
  {
    /* The text object gets what is typed. */
    ui.keyboard_panel = tool_panel;
  }
  else if (!ui.keyboard_forced) {
    ui.keyboard_panel = -1;
  }

  for (int i = 0; i < XR_UI_PANELS_MAX; i++) {
    wmXrUiPanel &panel = ui.panels[i];
    if (!panel.win || !panel.is_placed || panel.win_size[0] < 1 || ui.panels_hidden) {
      panel.toolbar.is_visible = false;
      continue;
    }
    /* Rebuilding is cheap, the texture is only redrawn if the buttons changed. */
    wmXrUiSurface previous = panel.toolbar;
    wm_xr_ui_panel_toolbar_build(ui, panel, i);
    bool changed = previous.buttons_len != panel.toolbar.buttons_len ||
                   previous.px_size != panel.toolbar.px_size;
    for (int b = 0; !changed && b < panel.toolbar.buttons_len; b++) {
      changed = panel.toolbar.buttons[b].flag != previous.buttons[b].flag ||
                !STREQ(panel.toolbar.buttons[b].label, previous.buttons[b].label);
    }
    panel.toolbar.is_dirty = changed || previous.is_dirty;
    panel.toolbar.is_visible = !panel.is_bar || wm_xr_ui_bar_toolbar_is_visible(panel);

    const float half_y = panel.size[1] * 0.5f;
    const float gap = ui_panel_widget_gap * panel.scale;
    const float toolbar_h = float(panel.toolbar.size_px[1]) * panel.toolbar.px_size;
    wm_xr_ui_panel_mat_offset(
        panel.mat_base, 0.0f, -half_y - gap - toolbar_h * 0.5f, panel.toolbar.mat_base);
  }

  /* Keyboard below the toolbar of its panel. */
  if (ui.keyboard_panel != -1 && ui.panels[ui.keyboard_panel].toolbar.is_visible) {
    wmXrUiPanel &panel = ui.panels[ui.keyboard_panel];
    const float px_size = ui_panel_size_per_pixel * panel.scale;
    if (ui.keyboard.buttons_len == 0 || ui.keyboard.px_size != px_size) {
      wm_xr_ui_panel_keyboard_build(ui, panel.scale);
    }
    const float half_y = panel.size[1] * 0.5f;
    const float gap = ui_panel_widget_gap * panel.scale;
    const float toolbar_h = float(panel.toolbar.size_px[1]) * panel.toolbar.px_size;
    const float keyboard_h = float(ui.keyboard.size_px[1]) * ui.keyboard.px_size;
    wm_xr_ui_panel_mat_offset(panel.mat_base,
                              0.0f,
                              -half_y - gap - toolbar_h - gap - keyboard_h * 0.5f,
                              ui.keyboard.mat_base);
    ui.keyboard.is_visible = true;
  }
  else {
    ui.keyboard.is_visible = false;
  }

  /* Diagnostics above the panel. */
  if (ui.info_panel != -1 && ui.panels[ui.info_panel].toolbar.is_visible) {
    wmXrUiPanel &panel = ui.panels[ui.info_panel];
    const float px_size = ui_panel_size_per_pixel * panel.scale;
    if (ui.info.px_size != px_size) {
      ui.info.px_size = px_size;
      ui.info.buttons_len = 0;
    }
    wm_xr_ui_panel_info_update(wm, state);
    const float half_y = panel.size[1] * 0.5f;
    const float gap = ui_panel_widget_gap * panel.scale;
    const float info_h = float(ui.info.size_px[1]) * ui.info.px_size;
    wm_xr_ui_panel_mat_offset(
        panel.mat_base, 0.0f, half_y + gap + info_h * 0.5f, ui.info.mat_base);
    ui.info.is_visible = true;
  }
  else {
    ui.info.is_visible = false;
  }
}

void wm_xr_ui_panel_surfaces_render(wmWindowManager *wm)
{
  if (!wm->xr.runtime || !WM_xr_session_is_ready(&wm->xr)) {
    return;
  }
  /* Always render in the context of the same window: the active context is the one of the window
   * drawn last, and an off-screen buffer supports only a few contexts (with several windows shown
   * in VR that limit was exceeded). */
  for (wmWindow &win : wm->windows) {
    if (win.runtime->ghostwin) {
      wm_window_make_drawable(wm, &win);
      break;
    }
  }
  if (GPU_context_active_get() == nullptr) {
    /* Try again on the next redraw. */
    return;
  }
  wmXrUiPanelState &ui = wm->xr.runtime->session_state.ui_panel;
  for (wmXrUiPanel &panel : ui.panels) {
    if (panel.win) {
      wm_xr_ui_surface_render(panel.toolbar);
    }
  }
  wm_xr_ui_surface_render(ui.keyboard);
  wm_xr_ui_surface_render(ui.info);
  wm_xr_ui_surface_render(ui.radial);
  wm_xr_ui_surface_render(ui.wrist);
  wm_xr_ui_surface_render(ui.message);
  for (wmXrUiSurface &hints : ui.hints) {
    wm_xr_ui_surface_render(hints);
  }
}

/**
 * While an operator runs in the VR Tool View (e.g. a stroke or transform), clicks and keys would
 * still work in the other windows: undo or a mode change there would free the data it uses.
 */
static bool wm_xr_ui_panel_window_is_blocked(const wmXrSessionState *state, const wmWindow *win)
{
  return state->tool_window.win && win != state->tool_window.win && state->tool_window.is_busy;
}

/** Send a key press and release of the virtual keyboard to the window of its panel. */
static void wm_xr_ui_panel_keyboard_key_send(wmXrSessionState *state, const int button_index)
{
  wmXrUiPanelState &ui = state->ui_panel;
  if (ui.keyboard_panel == -1) {
    return;
  }
  wmXrUiPanel &panel = ui.panels[ui.keyboard_panel];
  const wmXrUiButton &button = ui.keyboard.buttons[button_index];

  if (button.id == XR_UI_KEY_HIDE) {
    ui.keyboard_forced = false;
    ui.keyboard_panel = -1;
    ui.keyboard_text_hidden = state->tool_window.is_text_edit;
    /* Stays hidden only if no text is edited, end text editing like the escape key would. */
  }
  if (button.id == XR_UI_KEY_SHIFT) {
    ui.keyboard_shift = !ui.keyboard_shift;
    ui.keyboard.buttons_len = 0; /* Rebuild with the other labels. */
    return;
  }
  if (button.id != XR_UI_KEY_HIDE && wm_xr_ui_panel_window_is_blocked(state, panel.win)) {
    return;
  }

  const XrUiKeyDef *key = nullptr;
  if (button.id >= 0 && button.id < int(ARRAY_SIZE(keyboard_keys))) {
    key = &keyboard_keys[button.id];
  }
  else {
    for (const XrUiKeyDef &key_def : keyboard_keys) {
      if (key_def.special == button.id) {
        key = &key_def;
        break;
      }
    }
  }
  if (!key) {
    return;
  }

  wmEventType type = wmEventType(key->type);
  if (button.id == XR_UI_KEY_HIDE) {
    /* Hiding also ends text editing (keeping the edited text), like confirming with enter. */
    type = wm_xr_ui_panel_window_is_text_editing(panel.win) ? EVT_RETKEY : EVENT_NONE;
  }
  if (type == EVENT_NONE) {
    return;
  }

  wmEventModifierFlag modifier = wm_xr_ui_panel_modifier_get(ui);
  const char *utf8 = nullptr;
  if (key->special == 0) {
    utf8 = ui.keyboard_shift ? key->label_shift : key->label;
    if (ui.keyboard_shift) {
      modifier = wmEventModifierFlag(modifier | KM_SHIFT);
    }
  }
  else if (key->special == XR_UI_KEY_SPACE) {
    utf8 = " ";
  }
  /* Typing with the cursor outside of the window would send key presses nowhere (e.g. for
   * shortcuts), use the last location inside the window. */
  int xy[2];
  copy_v2_v2_int(xy, panel.last_inside_xy);
  /* Keys typed for the VR Tool View go to where the ray points in the scene (shortcuts like G or
   * E, numbers while transforming). */
  if (!wm_xr_ui_panel_window_is_text_editing(panel.win)) {
    wm_xr_tool_window_cursor_get(state, panel.win, xy);
  }
  wm_event_add_xr_ui(panel.win, type, KM_PRESS, xy, modifier, utf8);
  wm_event_add_xr_ui(panel.win, type, KM_RELEASE, xy, modifier, nullptr);

  /* Like on phone keyboards, shift only applies to the next character. */
  if (key->special == 0 && ui.keyboard_shift) {
    ui.keyboard_shift = false;
    ui.keyboard.buttons_len = 0;
  }
  wm_xr_ui_panel_modifier_once_clear(ui);
}

/** Cycle a virtual modifier key: off, next event only, locked. */
static void wm_xr_ui_panel_modifier_toggle(wmXrUiPanelState &ui, const int modifier)
{
  if (ui.modifier_locked & modifier) {
    ui.modifier_locked &= ~modifier;
  }
  else if (ui.modifier_once & modifier) {
    ui.modifier_once &= ~modifier;
    ui.modifier_locked |= modifier;
  }
  else {
    ui.modifier_once |= modifier;
  }
  wm_xr_ui_panel_toolbars_tag(ui);
}

/** Cycle the pin mode of a panel: room, world, hand. */
static void wm_xr_ui_panel_pin_toggle(wmXrSessionState *state,
                                      wmXrUiPanel &panel,
                                      const wmXrController &clicking_controller)
{
  float nav_mat[4][4];
  wm_xr_pose_scale_to_mat(&state->nav_pose, state->viewer_scale, nav_mat);

  switch (panel.anchor) {
    case XR_UI_PANEL_ANCHOR_ROOM: {
      panel.anchor = XR_UI_PANEL_ANCHOR_WORLD;
      mul_m4_m4m4(panel.anchor_mat_world, nav_mat, panel.mat_base);
      break;
    }
    case XR_UI_PANEL_ANCHOR_WORLD: {
      /* Follow the other hand (the one that does not click), so the panel can be held like a
       * tablet and operated with the clicking hand. */
      const wmXrController *anchor = nullptr;
      for (const wmXrController &controller : state->controllers) {
        if (&controller != &clicking_controller && controller.grip_active) {
          anchor = &controller;
          break;
        }
      }
      if (!anchor) {
        anchor = &clicking_controller;
      }
      float grip_mat[4][4], grip_imat[4][4];
      wm_xr_ui_panel_mat_normalized(anchor->grip_mat_base, grip_mat);
      invert_m4_m4(grip_imat, grip_mat);
      mul_m4_m4m4(panel.anchor_offset, grip_imat, panel.mat_base);
      STRNCPY(panel.anchor_path, anchor->subaction_path);
      panel.anchor = XR_UI_PANEL_ANCHOR_HAND;
      break;
    }
    default: {
      panel.anchor = XR_UI_PANEL_ANCHOR_ROOM;
      panel.anchor_path[0] = '\0';
      break;
    }
  }
  panel.toolbar.is_dirty = true;
}

/**
 * Frame everything in the largest editor of the window (Home key), or the one last pointed at.
 */
static void wm_xr_ui_panel_view_all(const wmXrUiPanel &panel)
{
  bScreen *screen = WM_window_get_active_screen(panel.win);
  ScrArea *area = screen ? BKE_screen_find_area_xy(screen, SPACE_TYPE_ANY, panel.last_inside_xy) :
                           nullptr;
  if (screen && !area) {
    area = BKE_screen_find_big_area(screen, SPACE_TYPE_ANY, 0);
  }
  const ARegion *region = area ? BKE_area_find_region_type(area, RGN_TYPE_WINDOW) : nullptr;
  if (!region) {
    return;
  }
  const int xy[2] = {BLI_rcti_cent_x(&region->winrct), BLI_rcti_cent_y(&region->winrct)};
  wm_event_add_xr_ui(panel.win, EVT_HOMEKEY, KM_PRESS, xy, wmEventModifierFlag(0), nullptr);
  wm_event_add_xr_ui(panel.win, EVT_HOMEKEY, KM_RELEASE, xy, wmEventModifierFlag(0), nullptr);
}

/** A toolbar button was clicked. */
static void wm_xr_ui_panel_toolbar_exec(const wmWindowManager *wm,
                                        wmXrSessionState *state,
                                        const int panel_index,
                                        const int button_id,
                                        const wmXrController &controller)
{
  wmXrUiPanelState &ui = state->ui_panel;
  wmXrUiPanel &panel = ui.panels[panel_index];
  switch (button_id) {
    case XR_UI_TOOLBAR_CTRL:
      wm_xr_ui_panel_modifier_toggle(ui, KM_CTRL);
      break;
    case XR_UI_TOOLBAR_SHIFT:
      wm_xr_ui_panel_modifier_toggle(ui, KM_SHIFT);
      break;
    case XR_UI_TOOLBAR_ALT:
      wm_xr_ui_panel_modifier_toggle(ui, KM_ALT);
      break;
    case XR_UI_TOOLBAR_KEYBOARD:
      ui.keyboard_text_hidden = state->tool_window.is_text_edit &&
                                ui.keyboard_panel == panel_index;
      if (ui.keyboard_panel == panel_index && (ui.keyboard_forced || ui.keyboard_text_hidden)) {
        ui.keyboard_forced = false;
        ui.keyboard_panel = -1;
      }
      else {
        ui.keyboard_forced = true;
        ui.keyboard_panel = panel_index;
      }
      break;
    case XR_UI_TOOLBAR_TEXT_SMALLER:
    case XR_UI_TOOLBAR_TEXT_LARGER: {
      const float step = (button_id == XR_UI_TOOLBAR_TEXT_LARGER) ? ui_panel_ui_scale_step :
                                                                    -ui_panel_ui_scale_step;
      wm_xr_ui_panel_window_ui_scale_set(panel.win,
                                         clamp_f(panel.win->runtime->xr_ui_scale + step,
                                                 ui_panel_ui_scale_min,
                                                 ui_panel_ui_scale_max));
      break;
    }
    case XR_UI_TOOLBAR_VIEW_ALL:
      wm_xr_ui_panel_view_all(panel);
      break;
    case XR_UI_TOOLBAR_PIN:
      wm_xr_ui_panel_pin_toggle(state, panel, controller);
      break;
    case XR_UI_TOOLBAR_INFO:
      ui.info_panel = (ui.info_panel == panel_index) ? -1 : panel_index;
      ui.info.buttons_len = 0;
      ui.info_update_time = 0.0;
      break;
    case XR_UI_TOOLBAR_PIN_DATA:
      panel.bar_pin_request = true;
      break;
    case XR_UI_TOOLBAR_CLOSE:
      wm_xr_ui_panel_remove(wm, state, panel_index);
      break;
    default:
      break;
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Input
 * \{ */

/**
 * Find the closest interactive button to \a xy (window coordinates) and move \a xy onto it, if
 * \a xy is not over a button already and the button is within #ui_panel_snap_radius.
 * Pop-up regions (menus) are tested first, since they are drawn on top.
 */
static eXrUiSnapResult wm_xr_ui_panel_snap_to_button(wmWindow *win, int xy[2])
{
  bScreen *screen = WM_window_get_active_screen(win);
  if (!screen) {
    return XR_UI_SNAP_NONE;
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

  auto result = [&]() {
    if (inside) {
      return XR_UI_SNAP_INSIDE;
    }
    if (found) {
      xy[0] = int(best_pt[0]);
      xy[1] = int(best_pt[1]);
      return XR_UI_SNAP_SNAPPED;
    }
    return XR_UI_SNAP_NONE;
  };

  /* Pop-ups (menus, search, tooltips) take precedence: when the cursor is over one, don't snap
   * to buttons underneath it. */
  for (ARegion &region : screen->regionbase) {
    if (region.runtime->visible && BLI_rcti_isect_pt_v(&region.winrct, xy)) {
      test_region(&region);
      return result();
    }
  }
  for (ARegion &region : screen->regionbase) {
    test_region(&region);
  }
  ED_screen_areas_iter (win, screen, area) {
    if (!ELEM(area->spacetype, SPACE_ACTION, SPACE_GRAPH, SPACE_NLA, SPACE_SEQ)) {
      continue;
    }
    /* The scrubbing area is a narrow strip next to the header, dragging there changes the frame.
     * Don't move the cursor to the header buttons. */
    for (const ARegion &region : area->regionbase) {
      if (region.regiontype == RGN_TYPE_WINDOW && region.runtime->visible &&
          BLI_rcti_isect_pt_v(&region.winrct, xy) &&
          xy[1] > region.winrct.ymax - int(UI_TIME_SCRUB_MARGIN_Y))
      {
        return XR_UI_SNAP_NONE;
      }
    }
  }
  ED_screen_areas_iter (win, screen, area) {
    for (ARegion &region : area->regionbase) {
      test_region(&region);
    }
  }
  return result();
}

static void wm_xr_ui_panel_cursor_move(const wmXrUiPanelState &ui,
                                       wmXrUiPanel &panel,
                                       const int xy[2])
{
  if (!panel.has_cursor || xy[0] != panel.cursor_xy[0] || xy[1] != panel.cursor_xy[1]) {
    const wmEventModifierFlag modifier = (panel.press_path[0] != '\0') ?
                                             wmEventModifierFlag(panel.press_modifier) :
                                             wm_xr_ui_panel_modifier_get(ui);
    wm_event_add_xr_ui(panel.win, MOUSEMOVE, KM_NOTHING, xy, modifier, nullptr);
    copy_v2_v2_int(panel.cursor_xy, xy);
    panel.has_cursor = true;
  }
  if (xy[0] >= 0 && xy[1] >= 0 && xy[0] < panel.win_size[0] && xy[1] < panel.win_size[1]) {
    copy_v2_v2_int(panel.last_inside_xy, xy);
  }
}

/**
 * Cursor position for a controller: smoothed hit location, snapped to buttons. While pressing,
 * the cursor stays at the pressed location until the ray moved by #ui_panel_drag_threshold.
 */
static eXrUiSnapResult wm_xr_ui_panel_controller_cursor_get(wmXrUiPanel &panel,
                                                            const wmXrController &controller,
                                                            int r_xy[2])
{
  wm_xr_ui_panel_uv_to_window_xy(panel, controller.ui_panel_uv, r_xy);

  if (STREQ(panel.press_path, controller.subaction_path)) {
    if (!panel.press_is_drag) {
      const float delta[2] = {float(r_xy[0] - panel.press_raw_xy[0]),
                              float(r_xy[1] - panel.press_raw_xy[1])};
      if (len_v2(delta) < ui_panel_drag_threshold) {
        copy_v2_v2_int(r_xy, panel.press_xy);
        return XR_UI_SNAP_INSIDE;
      }
      panel.press_is_drag = true;
    }
    /* Keep the offset of a snapped press, so a drag doesn't jump. */
    r_xy[0] += panel.press_xy[0] - panel.press_raw_xy[0];
    r_xy[1] += panel.press_xy[1] - panel.press_raw_xy[1];
    return XR_UI_SNAP_NONE;
  }

  /* Sockets of nodes can be closer than the fields next to them. */
  int socket_xy[2];
  const int raw_xy[2] = {r_xy[0], r_xy[1]};
  const float socket_dist = wm_xr_ui_touch_socket_snap(panel.win, raw_xy, socket_xy);
  const eXrUiSnapResult result = wm_xr_ui_panel_snap_to_button(panel.win, r_xy);
  if (socket_dist != FLT_MAX && result != XR_UI_SNAP_INSIDE) {
    const float delta[2] = {float(r_xy[0] - raw_xy[0]), float(r_xy[1] - raw_xy[1])};
    if (result == XR_UI_SNAP_NONE || socket_dist < len_v2(delta)) {
      copy_v2_v2_int(r_xy, socket_xy);
      return XR_UI_SNAP_SNAPPED;
    }
  }
  return result;
}

/** Apply the pin mode of a panel (follow the anchor), unless the panel is moved by hand. */
static void wm_xr_ui_panel_anchor_apply(wmXrSessionState *state,
                                        wmXrUiPanel &panel,
                                        const float nav_mat[4][4])
{
  if (panel.grab_path[0] != '\0') {
    return;
  }
  switch (panel.anchor) {
    case XR_UI_PANEL_ANCHOR_WORLD: {
      float nav_imat[4][4], mat[4][4];
      invert_m4_m4(nav_imat, nav_mat);
      mul_m4_m4m4(mat, nav_imat, panel.anchor_mat_world);
      /* Keep the physical size when the navigation scale changes. */
      wm_xr_ui_panel_mat_normalized(mat, panel.mat_base);
      break;
    }
    case XR_UI_PANEL_ANCHOR_HAND: {
      const wmXrController *controller = wm_xr_ui_panel_controller_find(state, panel.anchor_path);
      if (controller && controller->grip_active) {
        float grip_mat[4][4];
        wm_xr_ui_panel_mat_normalized(controller->grip_mat_base, grip_mat);
        mul_m4_m4m4(panel.mat_base, grip_mat, panel.anchor_offset);
      }
      break;
    }
    default:
      break;
  }
}

/** After moving a panel by hand, store its new location relative to its anchor. */
static void wm_xr_ui_panel_anchor_store(wmXrSessionState *state,
                                        wmXrUiPanel &panel,
                                        const float nav_mat[4][4])
{
  switch (panel.anchor) {
    case XR_UI_PANEL_ANCHOR_WORLD: {
      mul_m4_m4m4(panel.anchor_mat_world, nav_mat, panel.mat_base);
      break;
    }
    case XR_UI_PANEL_ANCHOR_HAND: {
      const wmXrController *controller = wm_xr_ui_panel_controller_find(state, panel.anchor_path);
      if (controller) {
        float grip_mat[4][4], grip_imat[4][4];
        wm_xr_ui_panel_mat_normalized(controller->grip_mat_base, grip_mat);
        invert_m4_m4(grip_imat, grip_mat);
        mul_m4_m4m4(panel.anchor_offset, grip_imat, panel.mat_base);
      }
      break;
    }
    default:
      break;
  }
}

/** Whether the controller is busy with any VR UI interaction (press, drag, grab, resize). */
static bool wm_xr_ui_panel_controller_is_busy(const wmXrUiPanelState &ui,
                                              const wmXrController &controller)
{
  if (controller.ui_press_surface || wm_xr_ui_touch_pinch_uses(ui, controller.subaction_path) ||
      wm_xr_ui_bar_detach_uses(ui, controller.subaction_path) ||
      (ui.drag_path[0] && STREQ(ui.drag_path, controller.subaction_path)))
  {
    return true;
  }
  for (const wmXrUiPanel &panel : ui.panels) {
    if (panel.win && (STREQ(panel.press_path, controller.subaction_path) ||
                      STREQ(panel.grab_path, controller.subaction_path) ||
                      STREQ(panel.resize_path, controller.subaction_path)))
    {
      return true;
    }
  }
  return false;
}

/* -------------------------------------------------------------------- */
/** \name Radial Menu and Wrist Menu
 *
 * VR-only tools that don't need a mirrored window: a radial (pie) menu that opens in front of a
 * controller (thumbstick click) and a small menu on the back of the left hand. Their commands
 * that need a context are queued with #wm_xr_tools_command_add().
 * \{ */

enum eXrUiRadialMenu {
  XR_UI_RADIAL_MENU_ROOT = 0,
  XR_UI_RADIAL_MENU_ADD,
  XR_UI_RADIAL_MENU_CONSTRAINT,
  XR_UI_RADIAL_MENU_SNAP,
  XR_UI_RADIAL_MENU_KEYS,
  XR_UI_RADIAL_MENU_ANIMATION,
  XR_UI_RADIAL_MENU_CAMERA,
  /** Tools of the toolbar for the current mode (opened with the left hand). */
  XR_UI_RADIAL_MENU_TOOLS,
  XR_UI_RADIAL_MENU_MODES,
  /** Tools for the other hand (opened with the left hand). */
  XR_UI_RADIAL_MENU_HAND_TOOLS,
  /** Brushes in sculpt and paint modes (opened with the left hand). */
  XR_UI_RADIAL_MENU_BRUSHES,
  /** Blender's editors, file menu, preferences and render. */
  XR_UI_RADIAL_MENU_WINDOWS,
  /** Mesh operators, modifiers, material. */
  XR_UI_RADIAL_MENU_MODIFY,
  /** Change the selection of a mesh. */
  XR_UI_RADIAL_MENU_SELECT,
  /** Axes, snapping, proportional editing and mirroring. */
  XR_UI_RADIAL_MENU_TRANSFORM,
  /** How the scene is drawn in VR. */
  XR_UI_RADIAL_MENU_VIEW,
  XR_UI_RADIAL_MENU_MOTION_PATH = 60,
  XR_UI_RADIAL_MENU_PIVOT = 30,
  XR_UI_RADIAL_MENU_AFFECT,
  XR_UI_RADIAL_MENU_CURSOR,
  XR_UI_RADIAL_MENU_PHYSICS,
  /** Floating bars. */
  XR_UI_RADIAL_MENU_BARS = 50,
  /** Seams and unwrapping. */
  XR_UI_RADIAL_MENU_UV = 40,

  /* Fixed ranges for every group of features, like the commands (#XR_UI_COMMAND_DIRECT_FIRST). */
  /** Submenus of "Add": the group (#eXrAddGroup) is added to this. */
  XR_UI_RADIAL_MENU_ADD_GROUP = 20,
};

/** Button IDs of the radial and wrist menus that are not an #eXrUiCommand. */
enum eXrUiMenuItem {
  XR_UI_MENU_ITEM_SUBMENU_ADD = 100,
  XR_UI_MENU_ITEM_SUBMENU_CONSTRAINT,
  XR_UI_MENU_ITEM_BACK,
  XR_UI_MENU_ITEM_MORE,
  XR_UI_MENU_ITEM_TELEPORT,
  XR_UI_MENU_ITEM_SUBMENU_SNAP,
  XR_UI_MENU_ITEM_CONSTRAINT_SPACE,
  XR_UI_MENU_ITEM_WINDOWS,
  XR_UI_MENU_ITEM_SUBMENU_KEYS,
  XR_UI_MENU_ITEM_TOOL_WINDOW,
  XR_UI_MENU_ITEM_SUBMENU_TOOLS,
  XR_UI_MENU_ITEM_SUBMENU_MODES,
  XR_UI_MENU_ITEM_SUBMENU_HAND_TOOLS,
  /** Use the tools in the hands again instead of the active Blender tool. */
  XR_UI_MENU_ITEM_USE_HAND_TOOLS,
  XR_UI_MENU_ITEM_SUBMENU_BRUSHES,
  /** Settings panel of the brush (context menu of the tool window). */
  XR_UI_MENU_ITEM_BRUSH_SETTINGS,
  /** Take the color or weight under the brush. */
  XR_UI_MENU_ITEM_BRUSH_SAMPLE,
  /** Which hand holds the brush. */
  XR_UI_MENU_ITEM_BRUSH_HAND,
  /** Virtual modifier keys on the wrist menu: off, once, locked. */
  XR_UI_MENU_ITEM_MODIFIER_SHIFT,
  XR_UI_MENU_ITEM_MODIFIER_CTRL,
  XR_UI_MENU_ITEM_SUBMENU_ANIMATION,
  XR_UI_MENU_ITEM_SUBMENU_CAMERA,
  XR_UI_MENU_ITEM_SUBMENU_WINDOWS,
  /** Blender's File menu, in the tool window. */
  XR_UI_MENU_ITEM_FILE_MENU,
  XR_UI_MENU_ITEM_SUBMENU_MODIFY,
  XR_UI_MENU_ITEM_SUBMENU_SELECT,
  XR_UI_MENU_ITEM_SUBMENU_TRANSFORM,
  XR_UI_MENU_ITEM_SUBMENU_VIEW,
  /** Hints at the controllers. */
  XR_UI_MENU_ITEM_BUTTON_HINTS,
  /** Motion paths, and the tools of #eXrMotionTool. */
  XR_UI_MENU_ITEM_SUBMENU_MOTION_PATH = 170,
  XR_UI_MENU_ITEM_MOTION_DRAW,
  XR_UI_MENU_ITEM_MOTION_SCRUB,
  XR_UI_MENU_ITEM_MOTION_BREAKDOWN,
  XR_UI_MENU_ITEM_MOTION_PUSH,
  XR_UI_MENU_ITEM_MOTION_RELAX,
  XR_UI_MENU_ITEM_MOTION_BLEND_NEIGHBOR,
  XR_UI_MENU_ITEM_SUBMENU_PIVOT = 140,
  XR_UI_MENU_ITEM_SUBMENU_AFFECT,
  XR_UI_MENU_ITEM_SUBMENU_CURSOR,
  XR_UI_MENU_ITEM_SUBMENU_PHYSICS,
  XR_UI_MENU_ITEM_SUBMENU_BARS = 160,
  XR_UI_MENU_ITEM_SUBMENU_UV = 150,
  /** Submenus of "Add": the group (#eXrAddGroup) is added to this. */
  XR_UI_MENU_ITEM_SUBMENU_ADD_GROUP = 130,
  /** Hand tool (#eXrHandTool) for the other hand: the tool is added to this. */
  XR_UI_MENU_ITEM_HAND_TOOL = 180,
  /** Constraint axes: the bit mask is added to this. */
  XR_UI_MENU_ITEM_AXES = 200,
  /** Snapping: the index into #radial_snap_items is added to this. */
  XR_UI_MENU_ITEM_SNAP = 250,
  /** Shortcut sent to the VR Tool View: the index into #radial_shortcuts is added to this. */
  XR_UI_MENU_ITEM_KEY = 300,
  /** Toolbar tool: the index into the mode's tool list is added to this. */
  XR_UI_MENU_ITEM_TOOL = 400,
  /** Brush: the index into the mode's brush list is added to this. */
  XR_UI_MENU_ITEM_BRUSH = 500,
  /** Editor: the #wm_xr_editor_count() index is added to this. */
  XR_UI_MENU_ITEM_EDITOR = 700,
  /** Operator: the #wm_xr_menu_operator_get() index is added to this. */
  XR_UI_MENU_ITEM_OPERATOR = 800,
  /* IDs from #XR_UI_COMMAND_DIRECT_FIRST on are the command itself. */
};

/** Pages of the "Windows" menu: the editors, and at the end the other windows. */
static constexpr int radial_editors_per_page = 6;

static int wm_xr_ui_radial_windows_pages()
{
  return int(divide_ceil_u(uint(wm_xr_editor_count()), uint(radial_editors_per_page))) + 1;
}

/** The "Snap" radial menu: elements of the snap settings of the scene, "Off" disables it. */
struct XrUiSnapItem {
  const char *label;
  eSnapMode mode;
};
static const XrUiSnapItem radial_snap_items[] = {
    {"Off", SCE_SNAP_TO_NONE},
    {"Increment", SCE_SNAP_TO_INCREMENT},
    {"Grid", SCE_SNAP_TO_GRID},
    {"Vertex", SCE_SNAP_TO_VERTEX},
    {"Edge", SCE_SNAP_TO_EDGE},
    {"Face", SCE_SNAP_TO_FACE},
    {"Edge Center", SCE_SNAP_TO_EDGE_MIDPOINT},
    {"Face Center", SCE_SNAP_TO_FACE_MIDPOINT},
};

/**
 * Shortcuts of the "Keys" radial menu, sent to the VR Tool View at the location the ray points
 * at, so they act like on the desktop (the default key-map is assumed). Pages of 8.
 */
struct XrUiShortcut {
  const char *label;
  int type;
  int modifier;
};
static const XrUiShortcut radial_shortcuts[] = {
    /* Modeling. */
    {"Move G", EVT_GKEY, 0},
    {"Rotate R", EVT_RKEY, 0},
    {"Scale S", EVT_SKEY, 0},
    {"Extrude E", EVT_EKEY, 0},
    {"Inset I", EVT_IKEY, 0},
    {"Bevel Ctrl B", EVT_BKEY, KM_CTRL},
    {"Loop Cut Ctrl R", EVT_RKEY, KM_CTRL},
    {"Knife K", EVT_KKEY, 0},
    /* Modes and objects. */
    {"Edit Mode Tab", EVT_TABKEY, 0},
    {"Add Shift A", EVT_AKEY, KM_SHIFT},
    {"Search F3", EVT_F3KEY, 0},
    {"Delete X", EVT_XKEY, 0},
    {"Duplicate Shift D", EVT_DKEY, KM_SHIFT},
    {"Subdivide Ctrl 2", EVT_TWOKEY, KM_CTRL},
    {"Proportional O", EVT_OKEY, 0},
    {"Merge M", EVT_MKEY, 0},
    /* Selection. */
    {"Vertex 1", EVT_ONEKEY, 0},
    {"Edge 2", EVT_TWOKEY, 0},
    {"Face 3", EVT_THREEKEY, 0},
    {"Select All A", EVT_AKEY, 0},
    {"Linked L", EVT_LKEY, 0},
    {"Hide H", EVT_HKEY, 0},
    {"Reveal Alt H", EVT_HKEY, KM_ALT},
    {"Fill F", EVT_FKEY, 0},
    /* Menus and object operations. */
    {"Toolbar Shift Space", EVT_SPACEKEY, KM_SHIFT},
    {"Snap Shift S", EVT_SKEY, KM_SHIFT},
    {"Pivot .", EVT_PERIODKEY, 0},
    {"Shading Z", EVT_ZKEY, 0},
    {"Apply Ctrl A", EVT_AKEY, KM_CTRL},
    {"Join Ctrl J", EVT_JKEY, KM_CTRL},
    {"Separate P", EVT_PKEY, 0},
    {"Mirror Ctrl M", EVT_MKEY, KM_CTRL},
};
static constexpr int radial_shortcuts_per_page = 8;
static constexpr int radial_shortcuts_pages = int(ARRAY_SIZE(radial_shortcuts)) /
                                              radial_shortcuts_per_page;

/** Tools per page of the "Tools" radial menu (plus "Mode...", "More..." and "Back"). */
static constexpr int radial_tools_per_page = 6;
/** Brushes per page of the "Brushes" radial menu. */
static constexpr int radial_brushes_per_page = 6;
/** The menu has more entries for grease pencil. */
static constexpr int radial_brushes_per_page_grease_pencil = 5;

static int wm_xr_ui_radial_tools_pages(const wmXrSessionState *state)
{
  const int count = wm_xr_tools_toolbar_count(state->tools.ctx_mode);
  return max_ii(1, (count + radial_tools_per_page - 1) / radial_tools_per_page);
}

/** Pages of the "Modify" menu. */
enum eXrUiModifyPage {
  XR_UI_MODIFY_PAGE_MESH = 0,
  XR_UI_MODIFY_PAGE_MODIFIERS,
  XR_UI_MODIFY_PAGE_OBJECT,
  /** Only the shortcuts, for objects without modifiers. */
  XR_UI_MODIFY_PAGE_KEYS,
  /** Points of curves, bones in edit mode and in pose mode. */
  XR_UI_MODIFY_PAGE_CURVE,
  XR_UI_MODIFY_PAGE_ARMATURE,
  XR_UI_MODIFY_PAGE_POSE,
};

/** The pages for the active object and its mode. */
static Vector<eXrUiModifyPage, 3> wm_xr_ui_radial_modify_pages(const wmXrToolsState &tools)
{
  Vector<eXrUiModifyPage, 3> pages;
  if (tools.ctx_mode == CTX_MODE_EDIT_MESH) {
    pages.append(XR_UI_MODIFY_PAGE_MESH);
  }
  if (ELEM(tools.ctx_mode, CTX_MODE_EDIT_CURVE, CTX_MODE_EDIT_CURVES)) {
    pages.append(XR_UI_MODIFY_PAGE_CURVE);
  }
  if (tools.ctx_mode == CTX_MODE_EDIT_ARMATURE) {
    pages.append(XR_UI_MODIFY_PAGE_ARMATURE);
  }
  if (tools.ctx_mode == CTX_MODE_POSE) {
    pages.append(XR_UI_MODIFY_PAGE_POSE);
  }
  if (tools.menu.has_modifiers || tools.menu.has_materials) {
    pages.append(XR_UI_MODIFY_PAGE_MODIFIERS);
  }
  if (tools.ctx_mode == CTX_MODE_OBJECT) {
    pages.append(XR_UI_MODIFY_PAGE_OBJECT);
  }
  if (pages.is_empty()) {
    pages.append(XR_UI_MODIFY_PAGE_KEYS);
  }
  return pages;
}

/** Name of the "Modify" menu, its place in the main menu is the same in every mode. */
static const char *wm_xr_ui_radial_modify_name(const wmXrToolsState &tools)
{
  switch (tools.ctx_mode) {
    case CTX_MODE_EDIT_CURVE:
    case CTX_MODE_EDIT_CURVES:
      return "Curve";
    case CTX_MODE_EDIT_ARMATURE:
      return "Armature";
    case CTX_MODE_POSE:
      return "Pose";
    default:
      return "Modify";
  }
}

static int wm_xr_ui_radial_brushes_per_page(const wmXrSessionState *state)
{
  return wm_xr_brush_mode_is_grease_pencil(state->tools.ctx_mode) ?
             radial_brushes_per_page_grease_pencil :
             radial_brushes_per_page;
}

static int wm_xr_ui_radial_brushes_pages(const wmXrSessionState *state)
{
  const int count = wm_xr_brush_list_count(state->tools.ctx_mode);
  const int per_page = wm_xr_ui_radial_brushes_per_page(state);
  return max_ii(1, (count + per_page - 1) / per_page);
}

/** Whether the active tool of the toolbar is in use, and not the tools in the hands. */
static bool wm_xr_ui_blender_tool_in_use(const wmXrToolsState &tools)
{
  return tools.use_blender_tool || !tools.hand_tools_supported;
}

/** Radial menu with the tools for the current mode. */
static int wm_xr_ui_radial_menu_tools_get(const wmXrSessionState *state)
{
  return wm_xr_brush_mode(state)                    ? XR_UI_RADIAL_MENU_BRUSHES :
         wm_xr_ui_blender_tool_in_use(state->tools) ? XR_UI_RADIAL_MENU_TOOLS :
                                                      XR_UI_RADIAL_MENU_HAND_TOOLS;
}

/** Identifier of the active tool of the VR Tool View (shares the workspace), null if unknown. */
static const char *wm_xr_ui_active_tool_idname(const wmXrSessionState *state)
{
  wmWindow *win = state->tool_window.win;
  if (!win) {
    return nullptr;
  }
  const wmWindowManager *wm = G_MAIN ? G_MAIN->wm.first() : nullptr;
  if (!wm || !wm_xr_ui_panel_window_is_valid(wm, win)) {
    return nullptr;
  }
  WorkSpace *workspace = WM_window_get_active_workspace(win);
  if (!workspace) {
    return nullptr;
  }
  for (const bToolRef &tref : workspace->tools) {
    if (tref.space_type == SPACE_VIEW3D && tref.mode == state->tools.ctx_mode) {
      return tref.idname;
    }
  }
  return nullptr;
}

/**
 * The hand (#wm_xr_direct_hand_index) that gets a tool of the radial menu. With the tools button
 * the left hand chooses and the right hand works. Through the main menu the working hand itself
 * chooses.
 */
static int wm_xr_ui_radial_tools_hand(const wmXrUiPanelState &ui)
{
  const int hand = wm_xr_direct_hand_index(ui.radial_path);
  return ui.radial_tools_own_hand ? hand : 1 - hand;
}

static const char *wm_xr_ui_teleport_label(const wmXrToolsState &tools)
{
  return tools.teleport_next ? "Cancel Teleport" : "Teleport";
}

/** Distance of the radial menu in front of the controller and its size. */
static constexpr float ui_radial_distance = 0.25f;
static constexpr int ui_radial_size_px = 480;
static constexpr float ui_radial_px_size = 0.00035f;
/** A shorter press of the radial button keeps the menu open for trigger clicks. */
static constexpr double ui_radial_tap_time = 0.35;

static constexpr int ui_wrist_width_px = 280;
static constexpr int ui_wrist_button_height_px = 52;
static constexpr float ui_wrist_px_size = 0.00028f;
/** Distance of the wrist menu from the grip pose, towards the back of the hand. */
static constexpr float ui_wrist_offset = 0.06f;
/** The wrist menu shows when the back of the hand faces the head (cosine, with hysteresis). */
static constexpr float ui_wrist_show_threshold = 0.6f;
static constexpr float ui_wrist_hide_threshold = 0.35f;

void wm_xr_ui_mat_facing(const float location[3],
                         const float target[3],
                         const float fallback_z[3],
                         float r_mat[4][4])
{
  float z_axis[3];
  sub_v3_v3v3(z_axis, target, location);
  if (normalize_v3(z_axis) < 1e-4f) {
    normalize_v3_v3(z_axis, fallback_z);
  }
  const float up[3] = {0.0f, 0.0f, 1.0f};
  float x_axis[3], y_axis[3];
  cross_v3_v3v3(x_axis, up, z_axis);
  if (normalize_v3(x_axis) < 1e-4f) {
    /* Looking straight up or down. */
    copy_v3_fl3(x_axis, 1.0f, 0.0f, 0.0f);
  }
  cross_v3_v3v3(y_axis, z_axis, x_axis);
  unit_m4(r_mat);
  copy_v3_v3(r_mat[0], x_axis);
  copy_v3_v3(r_mat[1], y_axis);
  copy_v3_v3(r_mat[2], z_axis);
  copy_v3_v3(r_mat[3], location);
}

/** The submenu of "Add" that this menu (#eXrUiRadialMenu) is, if it is one. */
static std::optional<eXrAddGroup> wm_xr_ui_radial_add_group(const int radial_menu)
{
  const int group = radial_menu - XR_UI_RADIAL_MENU_ADD_GROUP;
  if (group > XR_ADD_GROUP_NONE && group < XR_ADD_GROUP_COUNT) {
    return eXrAddGroup(group);
  }
  return std::nullopt;
}

static void wm_xr_ui_radial_build(wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;
  const wmXrToolsState &tools = state->tools;
  wmXrUiSurface &radial = ui.radial;

  wm_xr_ui_surface_reset(radial, ui_radial_size_px, ui_radial_size_px, ui_radial_px_size);
  radial.is_radial = true;
  const rcti rect = {0, 0, 0, 0}; /* Set by the radial layout. */
  auto add = [&](const int id, const char *label, const bool is_on = false) {
    wm_xr_ui_surface_button_add(radial, id, rect, label, is_on ? XR_UI_BUTTON_ACTIVE : 0);
  };
  auto add_operators = [&](const eXrMenuOperators type) {
    const char *label;
    for (int i = 0, index; (index = wm_xr_menu_operator_get(type, i, &label)) != -1; i++) {
      add(XR_UI_MENU_ITEM_OPERATOR + index, label);
    }
  };
  const wmXrMenuState &menu = tools.menu;
  ui.radial_menu_state = menu;
  /* The tools of #eXrMotionTool are next to the operators for the same things. */
  auto add_motion = [&](const eXrUiMenuItem item) {
    const int tool = XR_MOTION_TOOL_FIRST + (item - XR_UI_MENU_ITEM_MOTION_DRAW);
    add(item,
        wm_xr_motion_tool_label(tool),
        !wm_xr_ui_blender_tool_in_use(tools) &&
            tools.hand_tool[wm_xr_ui_radial_tools_hand(ui)] == tool);
  };

  auto add_objects = [&](const eXrAddGroup group) {
    const char *label;
    for (int i = 0, index; (index = wm_xr_add_item_get(group, ui.radial_page, i, &label)) != -1;
         i++)
    {
      add(XR_UI_COMMAND_ADD_FIRST + index, label);
    }
  };

  if (const std::optional<eXrAddGroup> group = wm_xr_ui_radial_add_group(ui.radial_menu)) {
    const int pages = wm_xr_add_pages(*group);
    STRNCPY(radial.title, wm_xr_add_group_label(*group));
    add_objects(*group);
    if (pages > 1) {
      add(XR_UI_MENU_ITEM_MORE, "More...");
    }
    add(XR_UI_MENU_ITEM_BACK, "Back");
    wm_xr_ui_surface_radial_layout(radial);
    return;
  }

  switch (eXrUiRadialMenu(ui.radial_menu)) {
    case XR_UI_RADIAL_MENU_ROOT: {
      /* The items stay at the same place in every mode, to find them without looking. */
      STRNCPY(radial.title, "VR Tools");
      ui.radial_tools_own_hand = true;
      add(XR_UI_COMMAND_MODE_TOGGLE,
          (tools.ctx_mode == CTX_MODE_OBJECT) ? "Edit Mode" : "Object Mode");
      add(XR_UI_MENU_ITEM_SUBMENU_ADD, "Add...");
      char modify_label[32];
      SNPRINTF(modify_label, "%s...", wm_xr_ui_radial_modify_name(tools));
      add(XR_UI_MENU_ITEM_SUBMENU_MODIFY, modify_label);
      add(XR_UI_MENU_ITEM_SUBMENU_TRANSFORM,
          "Transform...",
          tools.constraint_axes != 0 || tools.snap || menu.proportional);
      add(XR_UI_COMMAND_DUPLICATE, "Duplicate");
      add(XR_UI_COMMAND_DELETE, "Delete");
      if (wm_xr_brush_mode(state)) {
        add(XR_UI_MENU_ITEM_SUBMENU_BRUSHES, "Brushes...");
      }
      else if (tools.hand_tools_supported) {
        add(XR_UI_MENU_ITEM_SUBMENU_HAND_TOOLS, "Hand Tools...");
      }
      else {
        add(XR_UI_MENU_ITEM_SUBMENU_TOOLS, "Tools...");
      }
      add(XR_UI_MENU_ITEM_SUBMENU_VIEW, "View...", tools.teleport_next);
      add(XR_UI_MENU_ITEM_SUBMENU_WINDOWS, "Windows...");
      if (tools.ctx_mode == CTX_MODE_EDIT_MESH) {
        add(XR_UI_MENU_ITEM_SUBMENU_SELECT, "Select...");
      }
      else {
        add(XR_UI_MENU_ITEM_SUBMENU_ANIMATION, "Animation...", state->animation.is_playing);
      }
      break;
    }
    case XR_UI_RADIAL_MENU_MODIFY: {
      const Vector<eXrUiModifyPage, 3> pages = wm_xr_ui_radial_modify_pages(tools);
      const int page = ui.radial_page % int(pages.size());
      if (pages.size() > 1) {
        SNPRINTF(radial.title,
                 "%s %d/%d",
                 wm_xr_ui_radial_modify_name(tools),
                 page + 1,
                 int(pages.size()));
      }
      else {
        STRNCPY(radial.title, wm_xr_ui_radial_modify_name(tools));
      }
      switch (pages[page]) {
        case XR_UI_MODIFY_PAGE_MESH:
          add_operators(XR_MENU_OPERATORS_MESH);
          add(XR_UI_MENU_ITEM_SUBMENU_UV, "UV...");
          break;
        case XR_UI_MODIFY_PAGE_MODIFIERS:
          if (menu.has_modifiers) {
            const char *subdivision_labels[] = {
                "Subdivision", "Subdivision 1", "Subdivision 2", "Subdivision 3"};
            const int level = clamp_i(menu.subdivision, 0, 3);
            if (menu.is_mesh && tools.ctx_mode == CTX_MODE_OBJECT) {
              add(XR_UI_COMMAND_SHADE_SMOOTH, "Smooth", menu.is_smooth);
            }
            add(XR_UI_COMMAND_SUBDIVISION, subdivision_labels[level], level > 0);
            if (menu.is_mesh) {
              add(XR_UI_COMMAND_MIRROR, "Mirror X", menu.use_mirror);
              add(XR_UI_COMMAND_BEVEL, "Round Edges", menu.use_bevel);
              add(XR_UI_COMMAND_SOLIDIFY, "Solidify", menu.use_solidify);
            }
            add(XR_UI_COMMAND_MODIFIERS_EDIT, "Modifiers...");
          }
          if (menu.has_materials) {
            add(XR_UI_COMMAND_MATERIAL_EDIT, "Material...");
          }
          if (menu.use_cloth && tools.ctx_mode == CTX_MODE_EDIT_MESH) {
            add(XR_UI_COMMAND_PHYSICS_PIN, "Pin Cloth");
          }
          break;
        case XR_UI_MODIFY_PAGE_OBJECT:
          add_operators(XR_MENU_OPERATORS_OBJECT);
          add(XR_UI_COMMAND_PARENT_SET, "Parent");
          if (menu.is_armature) {
            add(XR_UI_COMMAND_PARENT_SET_WEIGHTS, "Parent (Weights)");
          }
          add(XR_UI_COMMAND_PARENT_CLEAR, "Clear Parent");
          add(XR_UI_MENU_ITEM_SUBMENU_PHYSICS, "Physics...");
          break;
        case XR_UI_MODIFY_PAGE_CURVE:
          add_motion(XR_UI_MENU_ITEM_MOTION_DRAW);
          if (tools.ctx_mode == CTX_MODE_EDIT_CURVE) {
            add(XR_UI_COMMAND_CURVE_THICKNESS, "Thickness", menu.curve_thickness);
            add_operators(XR_MENU_OPERATORS_CURVE);
          }
          else {
            add_operators(XR_MENU_OPERATORS_CURVES);
          }
          break;
        case XR_UI_MODIFY_PAGE_ARMATURE:
          add_operators(XR_MENU_OPERATORS_ARMATURE);
          break;
        case XR_UI_MODIFY_PAGE_POSE:
          add_motion(XR_UI_MENU_ITEM_MOTION_BREAKDOWN);
          add_motion(XR_UI_MENU_ITEM_MOTION_PUSH);
          add_motion(XR_UI_MENU_ITEM_MOTION_RELAX);
          add_motion(XR_UI_MENU_ITEM_MOTION_BLEND_NEIGHBOR);
          add_operators(XR_MENU_OPERATORS_POSE);
          add(XR_UI_COMMAND_POSE_PASTE_FLIPPED, "Paste Flipped");
          break;
        case XR_UI_MODIFY_PAGE_KEYS:
          break;
      }
      add(XR_UI_MENU_ITEM_SUBMENU_KEYS, "Keys...");
      if (pages.size() > 1) {
        add(XR_UI_MENU_ITEM_MORE, "More...");
      }
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    }
    case XR_UI_RADIAL_MENU_UV:
      STRNCPY(radial.title, "UV");
      add(XR_UI_COMMAND_UV_MARK_SEAM, "Mark Seam");
      add(XR_UI_COMMAND_UV_CLEAR_SEAM, "Clear Seam");
      add(XR_UI_COMMAND_UV_LIVE_UNWRAP, "Live Unwrap", menu.uv_live_unwrap);
      add(XR_UI_COMMAND_UV_UNWRAP, "Unwrap");
      add(XR_UI_COMMAND_UV_SMART_PROJECT, "Smart UV");
      add(XR_UI_COMMAND_UV_PACK_ISLANDS, "Pack Islands");
      add(XR_UI_COMMAND_UV_GRID, "UV Grid", menu.uv_grid);
      add(XR_UI_COMMAND_UV_EDITOR, "UV Editor");
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    case XR_UI_RADIAL_MENU_SELECT:
      STRNCPY(radial.title, "Select");
      add_operators(XR_MENU_OPERATORS_SELECT);
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    case XR_UI_RADIAL_MENU_TRANSFORM:
      STRNCPY(radial.title, "Transform");
      add(XR_UI_MENU_ITEM_SUBMENU_CONSTRAINT, "Axes...", tools.constraint_axes != 0);
      add(XR_UI_MENU_ITEM_SUBMENU_SNAP, "Snap...", tools.snap);
      add(XR_UI_COMMAND_PROPORTIONAL, "Proportional", menu.proportional);
      if (!ELEM(tools.ctx_mode, CTX_MODE_OBJECT, CTX_MODE_POSE)) {
        add(XR_UI_COMMAND_PROPORTIONAL_CONNECTED, "Connected Only", menu.proportional_connected);
      }
      if (tools.ctx_mode == CTX_MODE_EDIT_MESH) {
        add(XR_UI_COMMAND_MESH_MIRROR_X, "Mirror X", menu.mesh_mirror_x);
      }
      if (ELEM(tools.ctx_mode, CTX_MODE_EDIT_ARMATURE, CTX_MODE_POSE)) {
        add(XR_UI_COMMAND_ARMATURE_MIRROR_X, "Mirror X", menu.armature_mirror_x);
      }
      if (ELEM(tools.ctx_mode,
               CTX_MODE_EDIT_CURVE,
               CTX_MODE_EDIT_CURVES,
               CTX_MODE_EDIT_GREASE_PENCIL,
               CTX_MODE_EDIT_ARMATURE))
      {
        add(XR_UI_COMMAND_TRANSFORM_SIZE,
            (tools.ctx_mode == CTX_MODE_EDIT_ARMATURE) ? "Scale Bone Size" : "Scale Radius",
            menu.transform_size);
      }
      if (tools.ctx_mode == CTX_MODE_OBJECT) {
        add(XR_UI_MENU_ITEM_SUBMENU_AFFECT,
            "Affect Only...",
            menu.affect_origins || menu.affect_locations || menu.affect_parents);
      }
      add(XR_UI_MENU_ITEM_SUBMENU_PIVOT, "Pivot...", menu.pivot != V3D_AROUND_CENTER_MEDIAN);
      add(XR_UI_MENU_ITEM_SUBMENU_CURSOR, "3D Cursor...", tools.show_cursor);
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    case XR_UI_RADIAL_MENU_VIEW:
      STRNCPY(radial.title, "View");
      add(XR_UI_COMMAND_VIEW_SOLID, "Solid", menu.shading == OB_SOLID);
      add(XR_UI_COMMAND_VIEW_MATERIAL, "Material", menu.shading == OB_MATERIAL);
      add(XR_UI_COMMAND_VIEW_RENDERED, "Rendered", menu.shading == OB_RENDER);
      add(XR_UI_COMMAND_VIEW_WIREFRAME, "Wireframe", menu.shading == OB_WIRE);
      add(XR_UI_COMMAND_VIEW_XRAY, "X-Ray", menu.xray);
      add(XR_UI_COMMAND_VIEW_OBJECT_EXTRAS, "Object Extras", menu.object_extras);
      add(XR_UI_COMMAND_VIEW_FLOOR, "Floor", menu.floor);
      if (menu.uv_grid) {
        /* It is turned on in the UV menu of edit mode, but stays on. */
        add(XR_UI_COMMAND_UV_GRID, "UV Grid", true);
      }
      add(XR_UI_MENU_ITEM_BUTTON_HINTS, "Button Hints", !ui.hints_disabled);
      add(XR_UI_MENU_ITEM_TELEPORT, wm_xr_ui_teleport_label(tools), tools.teleport_next);
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    case XR_UI_RADIAL_MENU_ADD: {
      STRNCPY(radial.title, "Add");
      for (int i = XR_ADD_GROUP_NONE + 1; i < XR_ADD_GROUP_COUNT; i++) {
        char label[32];
        SNPRINTF(label, "%s...", wm_xr_add_group_label(eXrAddGroup(i)));
        add(XR_UI_MENU_ITEM_SUBMENU_ADD_GROUP + i, label);
      }
      add_objects(XR_ADD_GROUP_NONE);
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    }
    case XR_UI_RADIAL_MENU_ADD_GROUP:
      /* Handled above. */
      break;
    case XR_UI_RADIAL_MENU_ANIMATION: {
      const wmXrAnimationState &animation = state->animation;
      SNPRINTF(radial.title, "Frame %d", animation.frame);
      add(XR_UI_COMMAND_ANIM_PLAY, animation.is_playing ? "Pause" : "Play", animation.is_playing);
      add(XR_UI_COMMAND_ANIM_KEY_NEXT, "Next Key");
      add(XR_UI_COMMAND_ANIM_KEY_INSERT, "Insert Key");
      add(XR_UI_COMMAND_ANIM_KEY_DELETE, "Delete Key");
      add(XR_UI_COMMAND_ANIM_AUTOKEY, "Auto Key", animation.use_autokey);
      add(XR_UI_COMMAND_ANIM_TIMELINE,
          "Timeline",
          wm_xr_ui_panel_window_is_shown(state, animation.timeline_win));
      add(XR_UI_MENU_ITEM_SUBMENU_CAMERA, "Camera...");
      add(XR_UI_MENU_ITEM_BACK, "Back");
      add(XR_UI_COMMAND_ANIM_START, "To Start");
      add(XR_UI_COMMAND_ANIM_KEY_PREV, "Prev Key");
      add_motion(XR_UI_MENU_ITEM_MOTION_SCRUB);
      add(XR_UI_MENU_ITEM_SUBMENU_MOTION_PATH, "Motion Path...");
      break;
    }
    case XR_UI_RADIAL_MENU_MOTION_PATH:
      STRNCPY(radial.title, "Motion Path");
      add(XR_UI_COMMAND_MOTION_PATH_CALCULATE, "Calculate");
      add(XR_UI_COMMAND_MOTION_PATH_UPDATE, "Update");
      add(XR_UI_COMMAND_MOTION_PATH_CLEAR, "Clear");
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    case XR_UI_RADIAL_MENU_CAMERA: {
      const wmXrAnimationState &animation = state->animation;
      STRNCPY(radial.title, "Camera");
      if (animation.has_camera) {
        add(XR_UI_COMMAND_CAMERA_VIEW,
            "Preview",
            wm_xr_ui_panel_window_is_shown(state, animation.camera_win));
        add(XR_UI_COMMAND_CAMERA_TO_VIEW, "Move to Me");
        add(XR_UI_COMMAND_CAMERA_GO_TO, "Go to Camera");
      }
      if (animation.can_set_camera) {
        add(XR_UI_COMMAND_CAMERA_SET_ACTIVE, "Use Selected");
      }
      add(XR_UI_COMMAND_CAMERA_ADD_AT_VIEW, "New Camera");
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    }
    case XR_UI_RADIAL_MENU_CONSTRAINT: {
      STRNCPY(radial.title, tools.constraint_local ? "Axes (Local)" : "Axes (Global)");
      struct {
        int axes;
        const char *label;
      } axes_items[] = {
          {0, "Free"}, {1, "X"}, {2, "Y"}, {4, "Z"}, {1 | 2, "XY"}, {2 | 4, "YZ"}, {1 | 4, "XZ"}};
      for (const auto &item : axes_items) {
        add(XR_UI_MENU_ITEM_AXES + item.axes, item.label, tools.constraint_axes == item.axes);
      }
      add(XR_UI_MENU_ITEM_CONSTRAINT_SPACE, tools.constraint_local ? "Local" : "Global");
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    }
    case XR_UI_RADIAL_MENU_SNAP:
      STRNCPY(radial.title, "Snap");
      for (const int i : IndexRange(ARRAY_SIZE(radial_snap_items))) {
        const XrUiSnapItem &item = radial_snap_items[i];
        add(XR_UI_MENU_ITEM_SNAP + i,
            item.label,
            (item.mode == SCE_SNAP_TO_NONE) ? !tools.snap :
                                              tools.snap && (tools.snap_mode & item.mode));
      }
      add(XR_UI_COMMAND_SNAP_ALIGN_ROTATION, "Align Rotation", tools.snap_align_rotation);
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    case XR_UI_RADIAL_MENU_KEYS: {
      STRNCPY(radial.title, "Keys");
      const int page = ui.radial_page % radial_shortcuts_pages;
      for (int i = 0; i < radial_shortcuts_per_page; i++) {
        const int index = page * radial_shortcuts_per_page + i;
        add(XR_UI_MENU_ITEM_KEY + index, radial_shortcuts[index].label);
      }
      add(XR_UI_MENU_ITEM_MORE, "More...");
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    }
    case XR_UI_RADIAL_MENU_TOOLS: {
      const int pages = wm_xr_ui_radial_tools_pages(state);
      const int page = ui.radial_page % pages;
      if (pages > 1) {
        SNPRINTF(radial.title, "Tools %d/%d", page + 1, pages);
      }
      else {
        STRNCPY(radial.title, "Tools");
      }
      const bool in_use = wm_xr_ui_blender_tool_in_use(tools);
      const char *active = in_use ? wm_xr_ui_active_tool_idname(state) : nullptr;
      if (tools.hand_tools_supported) {
        add(XR_UI_MENU_ITEM_USE_HAND_TOOLS, "Hand Tools", !in_use);
      }
      for (int i = 0; i < radial_tools_per_page; i++) {
        const int index = page * radial_tools_per_page + i;
        const char *idname, *label;
        if (wm_xr_tools_toolbar_get(tools.ctx_mode, index, &idname, &label) == -1) {
          break;
        }
        add(XR_UI_MENU_ITEM_TOOL + index, label, active && STREQ(active, idname));
      }
      add(XR_UI_MENU_ITEM_SUBMENU_MODES, "Mode...");
      if (pages > 1) {
        add(XR_UI_MENU_ITEM_MORE, "More...");
      }
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    }
    case XR_UI_RADIAL_MENU_MODES: {
      STRNCPY(radial.title, "Mode");
      const char *label;
      for (int i = 0, mode, index;
           (index = wm_xr_mode_item_get(menu.object_modes, i, &mode, &label)) != -1;
           i++)
      {
        add(XR_UI_COMMAND_MODE_SET_FIRST + index, label, menu.object_mode == mode);
      }
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    }
    case XR_UI_RADIAL_MENU_HAND_TOOLS: {
      const int hand = wm_xr_ui_radial_tools_hand(ui);
      STRNCPY(radial.title, hand == 1 ? "Right Hand" : "Left Hand");
      /* The tools that are used most are on the first page. */
      const bool is_first_page = ui.radial_page == 0 || tools.ctx_mode == CTX_MODE_POSE;
      const int tool_first = is_first_page ? 0 : int(XR_HAND_TOOL_MESH_SLIDE);
      const int tool_end = is_first_page ? int(XR_HAND_TOOL_MESH_SLIDE) : XR_HAND_TOOL_COUNT;
      for (int tool = tool_first; tool < tool_end; tool++) {
        /* Pose mode: the modeling tools don't work on bones. */
        if (tools.ctx_mode == CTX_MODE_POSE && tool > XR_HAND_TOOL_BRUSH) {
          continue;
        }
        add(XR_UI_MENU_ITEM_HAND_TOOL + tool,
            wm_xr_direct_hand_tool_label(tool),
            !wm_xr_ui_blender_tool_in_use(tools) && tools.hand_tool[hand] == tool);
      }
      if (tools.ctx_mode == CTX_MODE_EDIT_MESH) {
        add(XR_UI_COMMAND_SELECT_MODE_VERT, "Vertex", menu.select_mode & SCE_SELECT_VERTEX);
        add(XR_UI_COMMAND_SELECT_MODE_EDGE, "Edge", menu.select_mode & SCE_SELECT_EDGE);
        add(XR_UI_COMMAND_SELECT_MODE_FACE, "Face", menu.select_mode & SCE_SELECT_FACE);
      }
      if (tools.ctx_mode != CTX_MODE_POSE) {
        add(XR_UI_MENU_ITEM_MORE, "More...");
      }
      if (!is_first_page) {
        add(XR_UI_COMMAND_BISECT_FILL, "Bisect: Fill", menu.bisect_fill);
        add(XR_UI_COMMAND_BISECT_CLEAR, "Bisect: Clear", menu.bisect_clear);
        break;
      }
      add(XR_UI_MENU_ITEM_SUBMENU_MODES, "Mode...");
      add(XR_UI_MENU_ITEM_SUBMENU_TOOLS, "Blender Tools...", wm_xr_ui_blender_tool_in_use(tools));
      break;
    }
    case XR_UI_RADIAL_MENU_WINDOWS: {
      const int pages = wm_xr_ui_radial_windows_pages();
      const int page = ui.radial_page % pages;
      SNPRINTF(radial.title, "Windows %d/%d", page + 1, pages);
      if (page < pages - 1) {
        for (int i = 0; i < radial_editors_per_page; i++) {
          const int index = page * radial_editors_per_page + i;
          if (index >= wm_xr_editor_count()) {
            break;
          }
          add(XR_UI_MENU_ITEM_EDITOR + index,
              wm_xr_editor_label(index),
              wm_xr_editor_is_shown(ui, index));
        }
      }
      else {
        add(XR_UI_MENU_ITEM_FILE_MENU, "File Menu");
        add(XR_UI_COMMAND_SAVE, "Save");
        add(XR_UI_COMMAND_RENDER, "Render Image");
        add(XR_UI_COMMAND_PREFERENCES, "Preferences");
        add(XR_UI_MENU_ITEM_TOOL_WINDOW,
            "Tool Window",
            state->tool_window.win &&
                wm_xr_ui_panel_index_of_window(ui, state->tool_window.win) != -1);
        add(XR_UI_MENU_ITEM_SUBMENU_BARS, "Bars...");
      }
      add(XR_UI_MENU_ITEM_MORE, "More...");
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    }
    case XR_UI_RADIAL_MENU_BARS: {
      STRNCPY(radial.title, "Bars");
      const wmWindowManager *wm = G_MAIN ? G_MAIN->wm.first() : nullptr;
      for (int i = 0; i < wm_xr_ui_bar_count(); i++) {
        add(XR_UI_COMMAND_BAR_FIRST + i,
            wm_xr_ui_bar_label(i),
            wm && wm_xr_ui_bar_is_shown(wm, ui, i));
      }
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    }
    case XR_UI_RADIAL_MENU_BRUSHES: {
      const wmXrBrushState &brush = state->tool_window.brush;
      const int pages = wm_xr_ui_radial_brushes_pages(state);
      const int page = ui.radial_page % pages;
      if (pages > 1) {
        SNPRINTF(radial.title, "Brushes %d/%d", page + 1, pages);
      }
      else {
        STRNCPY(radial.title, "Brushes");
      }
      const int per_page = wm_xr_ui_radial_brushes_per_page(state);
      for (int i = 0; i < per_page; i++) {
        const int index = page * per_page + i;
        const char *name;
        if (wm_xr_brush_list_get(tools.ctx_mode, index, &name) == -1) {
          break;
        }
        add(XR_UI_MENU_ITEM_BRUSH + index, name, brush.tool_is_brush && STREQ(brush.name, name));
      }
      if (pages > 1) {
        add(XR_UI_MENU_ITEM_MORE, "More...");
      }
      add(XR_UI_MENU_ITEM_BRUSH_SETTINGS, "Settings");
      if (wm_xr_brush_mode_is_grease_pencil(tools.ctx_mode)) {
        add(XR_UI_COMMAND_LAYER_MENU, "Layer...");
      }
      if (tools.ctx_mode == CTX_MODE_PAINT_GREASE_PENCIL) {
        add(XR_UI_COMMAND_STROKE_ON_SURFACE, "On Surface", menu.stroke_on_surface);
      }
      if (ELEM(tools.ctx_mode,
               CTX_MODE_PAINT_VERTEX,
               CTX_MODE_PAINT_WEIGHT,
               CTX_MODE_PAINT_TEXTURE,
               CTX_MODE_PAINT_GREASE_PENCIL,
               CTX_MODE_VERTEX_GREASE_PENCIL))
      {
        add(XR_UI_MENU_ITEM_BRUSH_SAMPLE,
            (tools.ctx_mode == CTX_MODE_PAINT_WEIGHT) ? "Pick Weight" : "Pick Color");
      }
      add(XR_UI_MENU_ITEM_BRUSH_HAND, tools.brush_left_hand ? "Hand: Left" : "Hand: Right");
      add(XR_UI_MENU_ITEM_SUBMENU_MODES, "Mode...");
      add(XR_UI_MENU_ITEM_SUBMENU_TOOLS, "Tools...");
      break;
    }
    case XR_UI_RADIAL_MENU_PIVOT:
      STRNCPY(radial.title, "Pivot");
      add(XR_UI_COMMAND_PIVOT_MEDIAN, "Median", menu.pivot == V3D_AROUND_CENTER_MEDIAN);
      add(XR_UI_COMMAND_PIVOT_BOUNDS, "Bounding Box", menu.pivot == V3D_AROUND_CENTER_BOUNDS);
      add(XR_UI_COMMAND_PIVOT_CURSOR, "3D Cursor", menu.pivot == V3D_AROUND_CURSOR);
      add(XR_UI_COMMAND_PIVOT_ACTIVE, "Active", menu.pivot == V3D_AROUND_ACTIVE);
      add(XR_UI_COMMAND_PIVOT_INDIVIDUAL, "Individual", menu.pivot == V3D_AROUND_LOCAL_ORIGINS);
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    case XR_UI_RADIAL_MENU_AFFECT:
      STRNCPY(radial.title, "Affect Only");
      add(XR_UI_COMMAND_AFFECT_ORIGINS, "Origins", menu.affect_origins);
      add(XR_UI_COMMAND_AFFECT_LOCATIONS, "Locations", menu.affect_locations);
      add(XR_UI_COMMAND_AFFECT_PARENTS, "Parents", menu.affect_parents);
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    case XR_UI_RADIAL_MENU_CURSOR:
      STRNCPY(radial.title, "3D Cursor");
      add(XR_UI_COMMAND_CURSOR_SHOW, "Show", wm_xr_direct_cursor_is_shown(tools));
      add(XR_UI_COMMAND_CURSOR_TO_HAND, "To Hand");
      add(XR_UI_COMMAND_CURSOR_TO_SELECTION, "To Selection");
      add(XR_UI_COMMAND_SELECTION_TO_CURSOR, "Selection Here");
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
    case XR_UI_RADIAL_MENU_PHYSICS:
      STRNCPY(radial.title,
              !menu.physics_outdated ? "Physics" :
              menu.physics_baked     ? "Bake Outdated" :
                                       "Physics Outdated");
      if (ui.radial_page == 0) {
        add(XR_UI_COMMAND_RIGID_BODY_ACTIVE, "Rigid Active", menu.rigid_body == 1);
        add(XR_UI_COMMAND_RIGID_BODY_PASSIVE, "Rigid Passive", menu.rigid_body == 2);
        if (menu.rigid_body != 0) {
          add(XR_UI_COMMAND_RIGID_BODY_ANIMATED, "Animated", menu.rigid_body_animated);
        }
        add(XR_UI_COMMAND_PHYSICS_CLOTH, "Cloth", menu.use_cloth);
        add(XR_UI_COMMAND_PHYSICS_COLLISION, "Collision", menu.use_collision);
        add(XR_UI_COMMAND_PHYSICS_SOFT_BODY, "Soft Body", menu.use_soft_body);
      }
      else {
        const bool is_playing = state->animation.is_playing;
        add(XR_UI_COMMAND_ANIM_PLAY, is_playing ? "Pause" : "Play", is_playing);
        add(XR_UI_COMMAND_ANIM_START, "To Start");
        add(XR_UI_COMMAND_PHYSICS_BAKE, "Bake", menu.physics_baked);
        add(XR_UI_COMMAND_PHYSICS_BAKE_DELETE, "Delete Bake");
        add(XR_UI_COMMAND_PHYSICS_APPLY, "Apply Transform");
      }
      add(XR_UI_MENU_ITEM_MORE, "More...");
      add(XR_UI_MENU_ITEM_BACK, "Back");
      break;
  }
  wm_xr_ui_surface_radial_layout(radial);
}

static void wm_xr_ui_radial_close(wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;
  ui.radial.is_visible = false;
  ui.radial_path[0] = '\0';
  ui.radial_held = false;
  ui.radial_stick_button = -1;
  ui.radial_menu = XR_UI_RADIAL_MENU_ROOT;
  ui.radial_page = 0;
  for (wmXrController &controller : state->controllers) {
    if (controller.ui_press_surface == &ui.radial) {
      controller.ui_press_surface = nullptr;
    }
  }
}

static void wm_xr_ui_radial_open(wmXrSessionState *state, const wmXrController &controller)
{
  wmXrUiPanelState &ui = state->ui_panel;
  /* Left hand: tools of the toolbar, right hand: everything else (both reach all menus). */
  ui.radial_menu = !STREQ(controller.subaction_path, "/user/hand/left") ?
                       XR_UI_RADIAL_MENU_ROOT :
                       wm_xr_ui_radial_menu_tools_get(state);
  ui.radial_tools_own_hand = false;
  STRNCPY(ui.radial_path, controller.subaction_path);
  ui.radial_page = 0;
  ui.radial_stick_button = -1;
  wm_xr_ui_radial_build(state);

  /* In front of the controller, facing the viewer. */
  float location[3], forward[3];
  negate_v3_v3(forward, controller.aim_mat_base[2]);
  normalize_v3(forward);
  madd_v3_v3v3fl(location, controller.aim_mat_base[3], forward, ui_radial_distance);
  wm_xr_ui_touch_menu_location(ui, controller, location);
  const float *target = state->is_view_data_set ? state->viewer_mat_base[3] :
                                                  controller.aim_mat_base[3];
  float fallback_z[3];
  negate_v3_v3(fallback_z, forward);
  wm_xr_ui_mat_facing(location, target, fallback_z, ui.radial.mat_base);

  ui.radial.is_visible = true;
  ui.radial_open_time = BLI_time_now_seconds();
}

/** The menu that "Back" returns to. */
static int wm_xr_ui_radial_menu_parent_get(const wmXrSessionState *state, const int menu)
{
  if (wm_xr_ui_radial_add_group(menu)) {
    return XR_UI_RADIAL_MENU_ADD;
  }
  switch (menu) {
    case XR_UI_RADIAL_MENU_MODES:
      return wm_xr_ui_radial_menu_tools_get(state);
    case XR_UI_RADIAL_MENU_CAMERA:
    case XR_UI_RADIAL_MENU_MOTION_PATH:
      return XR_UI_RADIAL_MENU_ANIMATION;
    case XR_UI_RADIAL_MENU_CONSTRAINT:
    case XR_UI_RADIAL_MENU_SNAP:
    case XR_UI_RADIAL_MENU_PIVOT:
    case XR_UI_RADIAL_MENU_AFFECT:
    case XR_UI_RADIAL_MENU_CURSOR:
      return XR_UI_RADIAL_MENU_TRANSFORM;
    case XR_UI_RADIAL_MENU_KEYS:
    case XR_UI_RADIAL_MENU_PHYSICS:
    case XR_UI_RADIAL_MENU_UV:
      return XR_UI_RADIAL_MENU_MODIFY;
    case XR_UI_RADIAL_MENU_BARS:
      return XR_UI_RADIAL_MENU_WINDOWS;
    default:
      return XR_UI_RADIAL_MENU_ROOT;
  }
}

/** Run a toggle or command of the radial or wrist menu. \return True if the menu stays open. */
static bool wm_xr_ui_menu_item_exec(wmXrSessionState *state,
                                    const int id,
                                    const float location_base[3])
{
  wmXrUiPanelState &ui = state->ui_panel;
  wmXrToolsState &tools = state->tools;

  if ((id > XR_UI_COMMAND_NONE && id < XR_UI_MENU_ITEM_SUBMENU_ADD) ||
      id >= XR_UI_COMMAND_DIRECT_FIRST)
  {
    float location[3];
    if (location_base) {
      float nav_mat[4][4];
      wm_xr_pose_scale_to_mat(&state->nav_pose, state->viewer_scale, nav_mat);
      mul_v3_m4v3(location, nav_mat, location_base);
    }
    wm_xr_tools_command_add(state, id, location_base ? location : nullptr);
    if (id == XR_UI_COMMAND_SNAP_ALIGN_ROTATION) {
      /* The command runs later, show the result in the menu now. */
      tools.snap_align_rotation = !tools.snap_align_rotation;
      return true;
    }
    return wm_xr_animation_command_keeps_menu(id) || wm_xr_menu_command_keeps_menu(id);
  }
  if (id >= XR_UI_COMMAND_DIRECT_FIRST) {
    float location[3];
    if (location_base) {
      float nav_mat[4][4];
      wm_xr_pose_scale_to_mat(&state->nav_pose, state->viewer_scale, nav_mat);
      mul_v3_m4v3(location, nav_mat, location_base);
    }
    wm_xr_tools_command_add(state, id, location_base ? location : nullptr);
    return wm_xr_motion_command_keeps_menu(id) || wm_xr_menu_command_keeps_menu(id);
  }
  if (id >= XR_UI_MENU_ITEM_OPERATOR) {
    const int command = XR_UI_COMMAND_OPERATOR_FIRST + (id - XR_UI_MENU_ITEM_OPERATOR);
    wm_xr_tools_command_add(state, command, nullptr);
    return wm_xr_menu_command_keeps_menu(command);
  }
  if (id >= XR_UI_MENU_ITEM_EDITOR) {
    wm_xr_tools_command_add(
        state, XR_UI_COMMAND_EDITOR_FIRST + (id - XR_UI_MENU_ITEM_EDITOR), nullptr);
    return false;
  }
  if (id >= XR_UI_MENU_ITEM_BRUSH) {
    const char *name;
    const int brush = wm_xr_brush_list_get(tools.ctx_mode, id - XR_UI_MENU_ITEM_BRUSH, &name);
    if (brush != -1) {
      wm_xr_tools_command_add(state, XR_UI_COMMAND_BRUSH_SET_FIRST + brush, nullptr);
    }
    return false;
  }
  if (id >= XR_UI_MENU_ITEM_TOOL) {
    const char *idname, *label;
    const int tool = wm_xr_tools_toolbar_get(
        tools.ctx_mode, id - XR_UI_MENU_ITEM_TOOL, &idname, &label);
    if (tool != -1) {
      wm_xr_tools_command_add(state, XR_UI_COMMAND_TOOL_SET_FIRST + tool, nullptr);
      tools.use_blender_tool = true;
    }
    return false;
  }
  if (id >= XR_UI_MENU_ITEM_KEY) {
    const int index = id - XR_UI_MENU_ITEM_KEY;
    if (index < int(ARRAY_SIZE(radial_shortcuts))) {
      wm_xr_tool_window_key_send(
          state, radial_shortcuts[index].type, radial_shortcuts[index].modifier);
    }
    return false;
  }
  if (id >= XR_UI_MENU_ITEM_SNAP) {
    const int index = id - XR_UI_MENU_ITEM_SNAP;
    if (index < int(ARRAY_SIZE(radial_snap_items))) {
      const eSnapMode mode = radial_snap_items[index].mode;
      const bool extend = (wm_xr_ui_panel_modifier_get(ui) & KM_SHIFT) != 0;
      wm_xr_tools_command_add(
          state,
          (extend ? XR_UI_COMMAND_SNAP_EXTEND_FIRST : XR_UI_COMMAND_SNAP_SET_FIRST) + int(mode),
          nullptr);
      /* The command runs later, show the result in the menu now. */
      wm_xr_tools_snap_settings_change(mode, extend, tools.snap, tools.snap_mode);
    }
    return true;
  }
  if (id >= XR_UI_MENU_ITEM_AXES) {
    tools.constraint_axes = id - XR_UI_MENU_ITEM_AXES;
    return true;
  }
  if (id >= XR_UI_MENU_ITEM_HAND_TOOL) {
    const int tool = id - XR_UI_MENU_ITEM_HAND_TOOL;
    if (tool < XR_HAND_TOOL_COUNT) {
      tools.hand_tool[wm_xr_ui_radial_tools_hand(ui)] = tool;
      tools.use_blender_tool = false;
    }
    return false;
  }
  if (id > XR_UI_MENU_ITEM_SUBMENU_ADD_GROUP &&
      id < XR_UI_MENU_ITEM_SUBMENU_ADD_GROUP + XR_ADD_GROUP_COUNT)
  {
    ui.radial_menu = XR_UI_RADIAL_MENU_ADD_GROUP + (id - XR_UI_MENU_ITEM_SUBMENU_ADD_GROUP);
    ui.radial_page = 0;
    return true;
  }
  switch (eXrUiMenuItem(id)) {
    case XR_UI_MENU_ITEM_SUBMENU_ADD:
      ui.radial_menu = XR_UI_RADIAL_MENU_ADD;
      ui.radial_page = 0;
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_CONSTRAINT:
      ui.radial_menu = XR_UI_RADIAL_MENU_CONSTRAINT;
      return true;
    case XR_UI_MENU_ITEM_BACK:
      ui.radial_menu = wm_xr_ui_radial_menu_parent_get(state, ui.radial_menu);
      ui.radial_page = 0;
      return true;
    case XR_UI_MENU_ITEM_MORE:
      ui.radial_page = (ui.radial_page + 1) %
                       ((ui.radial_menu == XR_UI_RADIAL_MENU_KEYS) ?
                            radial_shortcuts_pages :
                        (ui.radial_menu == XR_UI_RADIAL_MENU_TOOLS) ?
                            wm_xr_ui_radial_tools_pages(state) :
                        (ui.radial_menu == XR_UI_RADIAL_MENU_BRUSHES) ?
                            wm_xr_ui_radial_brushes_pages(state) :
                        (ui.radial_menu == XR_UI_RADIAL_MENU_WINDOWS) ?
                            wm_xr_ui_radial_windows_pages() :
                        (ui.radial_menu == XR_UI_RADIAL_MENU_MODIFY) ?
                            int(wm_xr_ui_radial_modify_pages(tools).size()) :
                        wm_xr_ui_radial_add_group(ui.radial_menu) ?
                            wm_xr_add_pages(*wm_xr_ui_radial_add_group(ui.radial_menu)) :
                            2);
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_TOOLS:
      ui.radial_menu = XR_UI_RADIAL_MENU_TOOLS;
      ui.radial_page = 0;
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_MODES:
      ui.radial_menu = XR_UI_RADIAL_MENU_MODES;
      ui.radial_page = 0;
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_HAND_TOOLS:
      ui.radial_menu = XR_UI_RADIAL_MENU_HAND_TOOLS;
      ui.radial_page = 0;
      return true;
    case XR_UI_MENU_ITEM_USE_HAND_TOOLS:
      tools.use_blender_tool = false;
      return false;
    case XR_UI_MENU_ITEM_SUBMENU_BRUSHES:
      ui.radial_menu = XR_UI_RADIAL_MENU_BRUSHES;
      ui.radial_page = 0;
      return true;
    case XR_UI_MENU_ITEM_BRUSH_SETTINGS:
      wm_xr_tool_window_key_send(state, RIGHTMOUSE, 0);
      return false;
    case XR_UI_MENU_ITEM_BRUSH_SAMPLE:
      wm_xr_tool_window_key_send(state, EVT_XKEY, KM_SHIFT);
      return false;
    case XR_UI_MENU_ITEM_BRUSH_HAND:
      state->tools.brush_left_hand = !state->tools.brush_left_hand;
      return true;
    case XR_UI_MENU_ITEM_MODIFIER_SHIFT:
      wm_xr_ui_panel_modifier_toggle(ui, KM_SHIFT);
      return true;
    case XR_UI_MENU_ITEM_MODIFIER_CTRL:
      wm_xr_ui_panel_modifier_toggle(ui, KM_CTRL);
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_KEYS:
      ui.radial_menu = XR_UI_RADIAL_MENU_KEYS;
      ui.radial_page = 0;
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_ANIMATION:
      ui.radial_menu = XR_UI_RADIAL_MENU_ANIMATION;
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_CAMERA:
      ui.radial_menu = XR_UI_RADIAL_MENU_CAMERA;
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_WINDOWS:
      ui.radial_menu = XR_UI_RADIAL_MENU_WINDOWS;
      ui.radial_page = 0;
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_BARS:
      ui.radial_menu = XR_UI_RADIAL_MENU_BARS;
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_MODIFY:
      ui.radial_menu = XR_UI_RADIAL_MENU_MODIFY;
      ui.radial_page = 0;
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_UV:
      ui.radial_menu = XR_UI_RADIAL_MENU_UV;
      ui.radial_page = 0;
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_SELECT:
      ui.radial_menu = XR_UI_RADIAL_MENU_SELECT;
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_TRANSFORM:
      ui.radial_menu = XR_UI_RADIAL_MENU_TRANSFORM;
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_VIEW:
      ui.radial_menu = XR_UI_RADIAL_MENU_VIEW;
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_PIVOT:
      ui.radial_menu = XR_UI_RADIAL_MENU_PIVOT;
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_AFFECT:
      ui.radial_menu = XR_UI_RADIAL_MENU_AFFECT;
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_CURSOR:
      ui.radial_menu = XR_UI_RADIAL_MENU_CURSOR;
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_PHYSICS:
      ui.radial_menu = XR_UI_RADIAL_MENU_PHYSICS;
      ui.radial_page = 0;
      return true;
    case XR_UI_MENU_ITEM_BUTTON_HINTS:
      ui.hints_disabled = !ui.hints_disabled;
      return true;
    case XR_UI_MENU_ITEM_FILE_MENU:
      /* Its window is shown in VR while a menu is open. File browsers opened from there are shown
       * next to it. */
      if (const wmWindowManager *wm = G_MAIN ? G_MAIN->wm.first() : nullptr) {
        wm_xr_ui_panel_next_window_show(wm, state);
      }
      wm_xr_tool_window_key_send(state, EVT_F4KEY, 0);
      return false;
    case XR_UI_MENU_ITEM_TELEPORT:
      /* Only for the next trigger press. */
      tools.teleport_next = !tools.teleport_next;
      return false;
    case XR_UI_MENU_ITEM_TOOL_WINDOW: {
      wmWindow *win = state->tool_window.win;
      const int index = win ? wm_xr_ui_panel_index_of_window(ui, win) : -1;
      if (index != -1) {
        if (const wmWindowManager *wm = G_MAIN ? G_MAIN->wm.first() : nullptr) {
          wm_xr_ui_panel_remove(wm, state, index);
        }
      }
      else if (win) {
        wm_xr_ui_panel_window_show(state, win, 1.5f);
      }
      else {
        /* Opens (and is shown) on the next update. */
        state->tool_window.panel_requested = true;
        if (!state->tool_window.open_requested) {
          state->tool_window.open_requested = true;
          wm_xr_tools_command_add(state, XR_UI_COMMAND_TOOL_WINDOW_OPEN, nullptr);
        }
      }
      return false;
    }
    case XR_UI_MENU_ITEM_SUBMENU_SNAP:
      ui.radial_menu = XR_UI_RADIAL_MENU_SNAP;
      return true;
    case XR_UI_MENU_ITEM_SUBMENU_MOTION_PATH:
      ui.radial_menu = XR_UI_RADIAL_MENU_MOTION_PATH;
      return true;
    case XR_UI_MENU_ITEM_MOTION_DRAW:
    case XR_UI_MENU_ITEM_MOTION_SCRUB:
    case XR_UI_MENU_ITEM_MOTION_BREAKDOWN:
    case XR_UI_MENU_ITEM_MOTION_PUSH:
    case XR_UI_MENU_ITEM_MOTION_RELAX:
    case XR_UI_MENU_ITEM_MOTION_BLEND_NEIGHBOR: {
      const int tool = XR_MOTION_TOOL_FIRST + (id - XR_UI_MENU_ITEM_MOTION_DRAW);
      int &hand_tool = tools.hand_tool[wm_xr_ui_radial_tools_hand(ui)];
      /* Choosing it again puts it away. */
      hand_tool = (hand_tool == tool && !tools.use_blender_tool) ? int(XR_HAND_TOOL_HAND) : tool;
      tools.use_blender_tool = false;
      return false;
    }
    case XR_UI_MENU_ITEM_CONSTRAINT_SPACE:
      tools.constraint_local = !tools.constraint_local;
      return true;
    case XR_UI_MENU_ITEM_WINDOWS:
      ui.panels_hidden = !ui.panels_hidden;
      return true;
    case XR_UI_MENU_ITEM_AXES:
    case XR_UI_MENU_ITEM_SNAP:
    case XR_UI_MENU_ITEM_KEY:
    case XR_UI_MENU_ITEM_TOOL:
    case XR_UI_MENU_ITEM_HAND_TOOL:
    case XR_UI_MENU_ITEM_BRUSH:
    case XR_UI_MENU_ITEM_EDITOR:
    case XR_UI_MENU_ITEM_OPERATOR:
    case XR_UI_MENU_ITEM_SUBMENU_ADD_GROUP:
      /* Handled above. */
      break;
  }
  return false;
}

/**
 * The commands of the animation menu run later and the frame changes during playback: update the
 * labels of the open menu.
 */
static void wm_xr_ui_radial_animation_update(wmXrSessionState *state)
{
  wmXrUiSurface &radial = state->ui_panel.radial;
  if (!radial.is_visible || state->ui_panel.radial_menu != XR_UI_RADIAL_MENU_ANIMATION ||
      radial.buttons_len == 0)
  {
    return;
  }
  const wmXrAnimationState &animation = state->animation;
  char title[sizeof(radial.title)];
  SNPRINTF(title, "Frame %d", animation.frame);
  bool changed = !STREQ(title, radial.title);
  for (int i = 0; i < radial.buttons_len; i++) {
    const wmXrUiButton &button = radial.buttons[i];
    const bool is_on = (button.flag & XR_UI_BUTTON_ACTIVE) != 0;
    changed |= (button.id == XR_UI_COMMAND_ANIM_PLAY && is_on != animation.is_playing) ||
               (button.id == XR_UI_COMMAND_ANIM_AUTOKEY && is_on != animation.use_autokey);
  }
  if (!changed) {
    return;
  }
  /* The items stay the same, so does what is pointed at. */
  const int hover = radial.hover_button;
  const int press = radial.press_button;
  wm_xr_ui_radial_build(state);
  radial.hover_button = hover;
  radial.press_button = press;
}

/**
 * Most commands of the menus run later, and settings can change elsewhere: show the current ones
 * in the open menu.
 */
static void wm_xr_ui_radial_settings_update(wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;
  if (!ui.radial.is_visible ||
      memcmp(&ui.radial_menu_state, &state->tools.menu, sizeof(wmXrMenuState)) == 0)
  {
    return;
  }
  const int buttons_len = ui.radial.buttons_len;
  const int hover = ui.radial.hover_button;
  const int press = ui.radial.press_button;
  wm_xr_ui_radial_build(state);
  if (ui.radial.buttons_len == buttons_len) {
    ui.radial.hover_button = hover;
    ui.radial.press_button = press;
  }
}

#ifdef WITH_XR_TEST_INPUT
bool wm_xr_test_menu_item_exec(wmXrSessionState *state, const int id, const char *subaction_path)
{
  wmXrUiPanelState &ui = state->ui_panel;
  char path_prev[sizeof(ui.radial_path)];
  STRNCPY(path_prev, ui.radial_path);
  STRNCPY(ui.radial_path, subaction_path);
  const bool result = wm_xr_ui_menu_item_exec(state, id, nullptr);
  /* Like a click if the menu is open. */
  STRNCPY(ui.radial_path, ui.radial.is_visible ? path_prev : "");
  if (ui.radial.is_visible && result) {
    wm_xr_ui_radial_build(state);
  }
  return result;
}
#endif

static void wm_xr_ui_radial_activate(wmXrSessionState *state, const int button_index)
{
  wmXrUiPanelState &ui = state->ui_panel;
  if (button_index < 0 || button_index >= ui.radial.buttons_len) {
    return;
  }
  const int id = ui.radial.buttons[button_index].id;
  if (wm_xr_ui_menu_item_exec(state, id, ui.radial.mat_base[3])) {
    /* Submenus and toggles: keep the menu open for further clicks with the trigger. */
    ui.radial_held = false;
    wm_xr_ui_radial_build(state);
  }
  else {
    wm_xr_ui_radial_close(state);
  }
}

/** Center of the radial menu clicked: back to the root menu, or close it. */
static void wm_xr_ui_radial_center_click(wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;
  if (ui.radial_menu != XR_UI_RADIAL_MENU_ROOT) {
    ui.radial_menu = XR_UI_RADIAL_MENU_ROOT;
    ui.radial_page = 0;
    wm_xr_ui_radial_build(state);
  }
  else {
    wm_xr_ui_radial_close(state);
  }
}

/** The radial button (thumbstick click) of a controller. */
static void wm_xr_ui_radial_button(wmXrSessionState *state,
                                   const wmXrController &controller,
                                   const short val)
{
  wmXrUiPanelState &ui = state->ui_panel;

  if (val == KM_PRESS) {
    if (ui.radial_button_down) {
      return;
    }
    ui.radial_button_down = true;
    if (ui.radial.is_visible) {
      if (ui.radial_stick_button != -1 && STREQ(controller.subaction_path, ui.radial_path)) {
        /* Stick pushed towards an item and clicked: choose it. */
        const int button = ui.radial_stick_button;
        ui.radial_stick_button = -1;
        wm_xr_ui_radial_activate(state, button);
      }
      else {
        /* Pressing again closes the menu. */
        wm_xr_ui_radial_close(state);
      }
    }
    else if (controller.aim_active) {
      wm_xr_ui_radial_open(state, controller);
      ui.radial_held = true;
    }
    return;
  }

  if (val != KM_RELEASE) {
    return;
  }
  ui.radial_button_down = false;
  if (!ui.radial.is_visible || !ui.radial_held) {
    return;
  }
  ui.radial_held = false;

  /* Releasing selects the item chosen with the stick or the one the opening controller points
   * at. */
  const wmXrController *opener = wm_xr_ui_panel_controller_find(state, ui.radial_path);
  int hovered = (opener && opener->ui_surface == &ui.radial) ? opener->ui_surface_button : -1;
  if (ui.radial_stick_button != -1) {
    hovered = ui.radial_stick_button;
    ui.radial_stick_button = -1;
  }
  if (hovered != -1) {
    wm_xr_ui_radial_activate(state, hovered);
  }
  else if (BLI_time_now_seconds() - ui.radial_open_time > ui_radial_tap_time) {
    /* Held and released in the center: cancel. */
    wm_xr_ui_radial_close(state);
  }
}

/** Stick deflection that selects a radial menu item, and below which the item is activated. */
static constexpr float ui_radial_stick_select = 0.55f;
static constexpr float ui_radial_stick_release = 0.2f;

/**
 * Radial menu with the thumbstick of the controller that opened it: pushing the stick towards an
 * item selects it, letting the stick go back to the center activates it (like a marking menu).
 * Clicking the stick or the trigger also activates the selected item.
 */
static void wm_xr_ui_radial_stick_update(wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;
  if (!ui.radial.is_visible) {
    ui.radial_stick_button = -1;
    return;
  }
  const wmXrController *opener = wm_xr_ui_panel_controller_find(state, ui.radial_path);
  if (!opener) {
    return;
  }
  const float deflection = len_v2(opener->stick);
  if (deflection >= ui_radial_stick_select) {
    /* Same hit test as the ray, at the outer ring (with its hysteresis). */
    const float center[2] = {ui.radial.size_px[0] * 0.5f, ui.radial.size_px[1] * 0.5f};
    const float radius = min_ff(center[0], center[1]);
    float dir[2];
    normalize_v2_v2(dir, opener->stick);
    const float xy[2] = {center[0] + dir[0] * radius * 0.9f, center[1] + dir[1] * radius * 0.9f};
    const int button = wm_xr_ui_surface_button_at(ui.radial, xy);
    if (button != -1) {
      ui.radial_stick_button = button;
    }
  }
  else if (deflection < ui_radial_stick_release && ui.radial_stick_button != -1) {
    const int button = ui.radial_stick_button;
    ui.radial_stick_button = -1;
    wm_xr_ui_radial_activate(state, button);
    return;
  }
  if (ui.radial_stick_button != -1) {
    wm_xr_ui_surface_hover_set(ui.radial, ui.radial_stick_button);
  }
}

/** Label of a virtual modifier key on the wrist menu, with its state. */
static const char *wm_xr_ui_wrist_modifier_label(const wmXrUiPanelState &ui, const int modifier)
{
  const bool is_shift = modifier == KM_SHIFT;
  if (ui.modifier_locked & modifier) {
    return is_shift ? "Shift: On" : "Ctrl: On";
  }
  if (ui.modifier_once & modifier) {
    return is_shift ? "Shift: 1x" : "Ctrl: 1x";
  }
  return is_shift ? "Shift" : "Ctrl";
}

static void wm_xr_ui_wrist_build(wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;
  const wmXrToolsState &tools = state->tools;

  struct {
    int id;
    const char *label;
  } items[] = {
      {XR_UI_COMMAND_UNDO, "Undo"},
      {XR_UI_COMMAND_REDO, "Redo"},
      {XR_UI_COMMAND_SAVE, "Save"},
      {XR_UI_COMMAND_NAV_RESET_SCALE, "Reset Scale"},
      /* Next to each other in one row. */
      {XR_UI_MENU_ITEM_MODIFIER_SHIFT, wm_xr_ui_wrist_modifier_label(ui, KM_SHIFT)},
      {XR_UI_MENU_ITEM_MODIFIER_CTRL, wm_xr_ui_wrist_modifier_label(ui, KM_CTRL)},
      {XR_UI_MENU_ITEM_TELEPORT, wm_xr_ui_teleport_label(tools)},
      {XR_UI_MENU_ITEM_WINDOWS, ui.panels_hidden ? "Show Windows" : "Hide Windows"},
      {XR_UI_COMMAND_DESKTOP, "Back to Desktop"},
  };
  const int items_len = int(ARRAY_SIZE(items));

  /* Only redraw if something changed. */
  bool changed = ui.wrist.buttons_len != items_len;
  for (int i = 0; !changed && i < items_len; i++) {
    changed = !STREQ(ui.wrist.buttons[i].label, items[i].label);
  }
  if (!changed) {
    return;
  }

  const int hover = ui.wrist.hover_button;
  const int press = ui.wrist.press_button;
  const int rows_len = items_len - 1;
  const int height = ui_wrist_button_height_px * rows_len;
  wm_xr_ui_surface_reset(ui.wrist, ui_wrist_width_px, height, ui_wrist_px_size);
  int row = 0;
  for (int i = 0; i < items_len; i++) {
    const int y = (rows_len - 1 - row) * ui_wrist_button_height_px;
    rcti rect = {0, ui_wrist_width_px, y, y + ui_wrist_button_height_px};
    int modifier = 0;
    if (items[i].id == XR_UI_MENU_ITEM_MODIFIER_SHIFT) {
      modifier = KM_SHIFT;
      rect.xmax = ui_wrist_width_px / 2;
    }
    else {
      if (items[i].id == XR_UI_MENU_ITEM_MODIFIER_CTRL) {
        modifier = KM_CTRL;
        rect.xmin = ui_wrist_width_px / 2;
      }
      row++;
    }
    const int flag = (ui.modifier_locked & modifier) ? XR_UI_BUTTON_LOCKED :
                     (ui.modifier_once & modifier)   ? XR_UI_BUTTON_ACTIVE :
                                                       0;
    wm_xr_ui_surface_button_add(ui.wrist, items[i].id, rect, items[i].label, flag);
  }
  ui.wrist.hover_button = hover;
  ui.wrist.press_button = press;
}

/** Show the wrist menu on the left hand while its back faces the head. */
static void wm_xr_ui_wrist_update(wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;
  const wmXrController *hand = wm_xr_ui_panel_controller_find(state, "/user/hand/left");
  if (!hand || !hand->grip_active || !state->is_view_data_set) {
    ui.wrist.is_visible = false;
    return;
  }

  /* OpenXR grip pose of the left hand: +X points out of the palm, so -X is the back of the hand.
   */
  float back[3], to_head[3];
  negate_v3_v3(back, hand->grip_mat_base[0]);
  normalize_v3(back);
  sub_v3_v3v3(to_head, state->viewer_mat_base[3], hand->grip_mat_base[3]);
  normalize_v3(to_head);
  const float facing = dot_v3v3(back, to_head);

  bool is_pressed = false;
  for (const wmXrController &controller : state->controllers) {
    if (controller.ui_press_surface == &ui.wrist) {
      is_pressed = true;
    }
  }
  const bool show = is_pressed || facing > (ui.wrist.is_visible ? ui_wrist_hide_threshold :
                                                                  ui_wrist_show_threshold);
  if (!show) {
    ui.wrist.is_visible = false;
    return;
  }

  wm_xr_ui_wrist_build(state);
  float location[3];
  madd_v3_v3v3fl(location, hand->grip_mat_base[3], back, ui_wrist_offset);
  wm_xr_ui_mat_facing(location, state->viewer_mat_base[3], back, ui.wrist.mat_base);
  ui.wrist.is_visible = true;
}

static void wm_xr_ui_wrist_activate(wmXrSessionState *state, const int button_index)
{
  wmXrUiPanelState &ui = state->ui_panel;
  if (button_index < 0 || button_index >= ui.wrist.buttons_len) {
    return;
  }
  wm_xr_ui_menu_item_exec(state, ui.wrist.buttons[button_index].id, nullptr);
  wm_xr_ui_wrist_build(state);
}

/** \} */

static int wm_xr_ui_panel_add(wmXrSessionState *state, wmWindow *win, float ui_scale);

/** Is there a menu or other pop-up at the location (window coordinates)? */
static bool wm_xr_ui_panel_popup_at(const wmXrUiPanel &panel, const float xy[2])
{
  if (!BLI_rcti_isect_pt(&panel.popup_rect, int(floorf(xy[0])), int(floorf(xy[1])))) {
    return false;
  }
  const bScreen *screen = WM_window_get_active_screen(panel.win);
  if (!screen) {
    return false;
  }
  for (const ARegion &region : screen->regionbase) {
    if (region.runtime->visible &&
        BLI_rcti_isect_pt(&region.winrct, int(floorf(xy[0])), int(floorf(xy[1]))))
    {
      return true;
    }
  }
  return false;
}

/** Hit test of one controller against all panels and widgets, the closest hit wins. */
static void wm_xr_ui_panel_controller_hit_test(wmXrSessionState *state,
                                               wmXrController &controller,
                                               const float nav_mat[4][4])
{
  wmXrUiPanelState &ui = state->ui_panel;

  const int prev_uv_index = controller.ui_panel_uv_index;
  controller.ui_panel_hit = false;
  controller.ui_ray_target = XR_UI_RAY_TARGET_NONE;
  controller.ui_panel_index = -1;
  controller.ui_surface = nullptr;
  controller.ui_surface_button = -1;
  controller.ui_panel_uv_index = -1;

  if (!controller.aim_active) {
    controller.ui_touch = {};
    return;
  }

  float best_dist = FLT_MAX;
  float best_hit[3];
  float best_uv[2];
  wmXrUiTouch best_touch{};

  /* Mouse button held on a window: keep using that window, also outside of it (dragging). */
  int force_panel = -1;
  bool force_resize = false;
  for (int i = 0; i < XR_UI_PANELS_MAX; i++) {
    const wmXrUiPanel &panel = ui.panels[i];
    if (!panel.win) {
      continue;
    }
    if (STREQ(panel.press_path, controller.subaction_path)) {
      if (!STREQ(ui.drag_path, controller.subaction_path)) {
        force_panel = i;
      }
      /* Else something is dragged, it can be dropped anywhere. */
    }
    else if (STREQ(panel.resize_path, controller.subaction_path)) {
      force_panel = i;
      force_resize = true;
    }
  }
  if (wm_xr_ui_touch_pinch_uses(ui, controller.subaction_path)) {
    force_panel = ui.pinch.panel;
  }

  for (int i = 0; i < XR_UI_PANELS_MAX; i++) {
    wmXrUiPanel &panel = ui.panels[i];
    if (!panel.win || !panel.is_placed || panel.win_size[0] < 1 || panel.win_size[1] < 1 ||
        ui.panels_hidden)
    {
      continue;
    }
    if (force_panel != -1 && force_panel != i) {
      continue;
    }

    float imat[4][4];
    invert_m4_m4(imat, panel.mat_base);
    float origin[3], dir[3];
    mul_v3_m4v3(origin, imat, controller.aim_mat_base[3]);
    negate_v3_v3(dir, controller.aim_mat_base[2]);
    mul_mat3_m4_v3(imat, dir);
    const float t = (fabsf(dir[2]) < 1e-6f) ? 0.0f : -origin[2] / dir[2];
    float local[3];
    madd_v3_v3v3fl(local, origin, dir, t);
    wmXrUiTouch touch;
    if (force_resize ?
            t <= 0.0f :
            !wm_xr_ui_touch_hit(controller, panel, i, force_panel == i, t > 0.0f, local, &touch))
    {
      continue;
    }
    float hit_base[3];
    mul_v3_m4v3(hit_base, panel.mat_base, local);
    const float dist = len_v3v3(controller.aim_mat_base[3], hit_base);

    const float half_x = panel.size[0] * 0.5f;
    const float half_y = panel.size[1] * 0.5f;
    const float handle = ui_panel_handle_size * panel.scale;
    const float uv[2] = {local[0] / panel.size[0] + 0.5f, local[1] / panel.size[1] + 0.5f};

    const float xy[2] = {uv[0] * float(panel.win_size[0]), uv[1] * float(panel.win_size[1])};
    const bool in_popup = wm_xr_ui_panel_popup_at(panel, xy);
    const bool in_window = uv[0] >= 0.0f && uv[0] <= 1.0f && uv[1] >= 0.0f && uv[1] <= 1.0f;
    const bool in_handle = local[0] >= half_x && local[0] <= half_x + handle &&
                           local[1] <= -half_y && local[1] >= -half_y - handle;

    if (force_panel == i || ((in_popup || in_window || in_handle) && dist < best_dist)) {
      /* Menus are in front of the widgets next to the window. */
      best_dist = in_popup ? dist - ui_panel_popup_offset * 2.0f * panel.scale : dist;
      copy_v3_v3(best_hit, hit_base);
      copy_v2_v2(best_uv, uv);
      best_touch = touch;
      controller.ui_panel_index = i;
      controller.ui_surface = nullptr;
      controller.ui_ray_target = (force_resize || (force_panel != i && in_handle && !in_popup)) ?
                                     XR_UI_RAY_TARGET_HANDLE :
                                     XR_UI_RAY_TARGET_WINDOW;
    }
  }

  if (force_panel == -1) {
    /* VR-only widgets. */
    auto test_surface = [&](wmXrUiSurface &surface, const int panel_index) {
      float xy[2], hit_base[3], dist;
      if (wm_xr_ui_surface_ray_hit(surface, controller.aim_mat_base, xy, hit_base, &dist) &&
          dist < best_dist)
      {
        best_dist = dist;
        copy_v3_v3(best_hit, hit_base);
        controller.ui_panel_index = panel_index;
        controller.ui_surface = &surface;
        controller.ui_surface_button = wm_xr_ui_surface_button_at(surface, xy);
        controller.ui_ray_target = XR_UI_RAY_TARGET_WIDGET;
      }
    };
    for (int i = 0; i < XR_UI_PANELS_MAX; i++) {
      if (ui.panels[i].win) {
        test_surface(ui.panels[i].toolbar, i);
      }
    }
    test_surface(ui.keyboard, ui.keyboard_panel);
    test_surface(ui.info, ui.info_panel);
    test_surface(ui.radial, -1);
    test_surface(ui.wrist, -1);
  }

  controller.ui_touch = (controller.ui_ray_target == XR_UI_RAY_TARGET_WINDOW) ? best_touch :
                                                                                wmXrUiTouch{};
  if (controller.ui_ray_target == XR_UI_RAY_TARGET_NONE) {
    return;
  }
  controller.ui_panel_hit = true;

  if (controller.ui_ray_target == XR_UI_RAY_TARGET_WINDOW) {
    wmXrUiPanel &panel = ui.panels[controller.ui_panel_index];
    /* Smooth small movements (hand tremor), follow large ones directly. */
    if (prev_uv_index == controller.ui_panel_index) {
      const float delta_px[2] = {
          (best_uv[0] - controller.ui_panel_uv[0]) * float(panel.win_size[0]),
          (best_uv[1] - controller.ui_panel_uv[1]) * float(panel.win_size[1])};
      const float fac = clamp_f(len_v2(delta_px) / ui_panel_smooth_distance,
                                (best_touch.fac > 0.5f) ? ui_panel_smooth_min_factor_touch :
                                                          ui_panel_smooth_min_factor,
                                1.0f);
      interp_v2_v2v2(controller.ui_panel_uv, controller.ui_panel_uv, best_uv, fac);
    }
    else {
      copy_v2_v2(controller.ui_panel_uv, best_uv);
    }
    controller.ui_panel_uv_index = controller.ui_panel_index;

    /* Ray end point at the smoothed location. */
    const float local[3] = {(controller.ui_panel_uv[0] - 0.5f) * panel.size[0],
                            (controller.ui_panel_uv[1] - 0.5f) * panel.size[1],
                            0.0f};
    mul_v3_m4v3(best_hit, panel.mat_base, local);
  }

  /* Ray end point in world space. */
  mul_v3_m4v3(controller.ui_panel_hit_loc, nav_mat, best_hit);
}

/** Forget closed windows: a new window can get the same address. */
static void wm_xr_ui_panel_auto_seen_validate(wmXrUiPanelState &ui, const wmWindowManager *wm)
{
  int len = 0;
  for (int i = 0; i < ui.auto_seen_len; i++) {
    if (wm_xr_ui_panel_window_is_valid(wm, ui.auto_seen[i])) {
      ui.auto_seen[len++] = ui.auto_seen[i];
    }
  }
  ui.auto_seen_len = len;
}

/** Remember a window as checked. \return False if it was already. */
static bool wm_xr_ui_panel_auto_seen_add(wmXrUiPanelState &ui, const wmWindow *win)
{
  for (int i = 0; i < ui.auto_seen_len; i++) {
    if (ui.auto_seen[i] == win) {
      return false;
    }
  }
  if (ui.auto_seen_len == int(ARRAY_SIZE(ui.auto_seen))) {
    /* Forget the oldest. */
    memmove(ui.auto_seen, ui.auto_seen + 1, sizeof(ui.auto_seen[0]) * (ui.auto_seen_len - 1));
    ui.auto_seen_len--;
  }
  ui.auto_seen[ui.auto_seen_len++] = win;
  return true;
}

/**
 * Windows opened from a window shown in VR (preferences, render result, file browser, ...) would
 * otherwise only appear on the desktop. Show them in VR too, once: closing the panel keeps the
 * window on the desktop only.
 */
static void wm_xr_ui_panel_child_windows_show(const wmWindowManager *wm, wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;
  if (wm_xr_ui_panel_count(ui) == 0 && !ui.show_next_window) {
    ui.auto_seen_len = 0;
    return;
  }
  wm_xr_ui_panel_auto_seen_validate(ui, wm);
  for (const wmWindow &win : wm->windows) {
    if (!win.parent || wm_xr_ui_panel_index_of_window(ui, &win) != -1 ||
        wm_xr_ui_bar_window_is_bar(&win))
    {
      continue;
    }
    const int parent_index = wm_xr_ui_panel_index_of_window(ui, win.parent);
    if ((parent_index == -1 && !ui.show_next_window) || !wm_xr_ui_panel_auto_seen_add(ui, &win)) {
      continue;
    }
    const float ui_scale = (parent_index != -1) ?
                               ui.panels[parent_index].win->runtime->xr_ui_scale :
                               0.0f;
    wm_xr_ui_panel_add(state, const_cast<wmWindow *>(&win), ui_scale > 0.0f ? ui_scale : 1.5f);
    ui.show_next_window = false;
  }
}

void wm_xr_ui_panel_next_window_show(const wmWindowManager *wm, wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;
  /* Not the ones that are open already. */
  for (const wmWindow &win : wm->windows) {
    if (win.parent) {
      wm_xr_ui_panel_auto_seen_add(ui, &win);
    }
  }
  ui.show_next_window = true;
  ui.panels_hidden = false;
}

/** End a drag that can't be dropped. */
static void wm_xr_ui_panel_drag_cancel(wmXrSessionState *state)
{
  const wmXrUiPanelState &ui = state->ui_panel;
  /* Any window can end it, the drag is global. */
  wmWindow *win = (ui.drag_panel != -1) ? ui.panels[ui.drag_panel].win : nullptr;
  if (!win) {
    for (const wmXrUiPanel &panel : ui.panels) {
      if (panel.win) {
        win = panel.win;
        break;
      }
    }
  }
  if (!win) {
    win = state->tool_window.win;
  }
  if (win) {
    const int *xy = ui_panel_outside_xy;
    wm_event_add_xr_ui(win, EVT_ESCKEY, KM_PRESS, xy, wmEventModifierFlag(0), nullptr);
    wm_event_add_xr_ui(win, EVT_ESCKEY, KM_RELEASE, xy, wmEventModifierFlag(0), nullptr);
  }
}

/**
 * Something is dragged (asset, material, file, data-block, ...): the events go to the window the
 * ray points at, or to the VR Tool View while it points into the scene. So the drop is handled by
 * Blender like on the desktop when dragging from one window to another.
 */
static void wm_xr_ui_panel_drag_update(const wmWindowManager *wm, wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;
  if (wm->runtime->drags.is_empty()) {
    if (ui.drag_path[0]) {
      ui.drag_path[0] = '\0';
      wm_xr_tool_window_drag_set(state, "");
    }
    return;
  }
  if (ui.drag_path[0] == '\0') {
    for (int i = 0; i < XR_UI_PANELS_MAX; i++) {
      const wmXrUiPanel &panel = ui.panels[i];
      if (panel.win && panel.press_path[0] && panel.press_type == LEFTMOUSE) {
        STRNCPY(ui.drag_path, panel.press_path);
        ui.drag_panel = i;
        break;
      }
    }
    /* The ray is free to leave the window from the next update on. */
    return;
  }

  wmXrController *controller = wm_xr_ui_panel_controller_find(state, ui.drag_path);
  if (!controller || !controller->aim_active) {
    return;
  }
  int target = ui.drag_panel;
  if (controller->ui_ray_target == XR_UI_RAY_TARGET_NONE) {
    target = -1;
  }
  else if (ELEM(
               controller->ui_ray_target, XR_UI_RAY_TARGET_WINDOW, XR_UI_RAY_TARGET_WINDOW_BUTTON))
  {
    target = controller->ui_panel_index;
  }
  if (target == ui.drag_panel || (target != -1 && ui.panels[target].press_path[0] != '\0')) {
    return;
  }

  int modifier = 0;
  if (ui.drag_panel != -1) {
    /* Leave the window, it doesn't get the release of the button. */
    wmXrUiPanel &panel = ui.panels[ui.drag_panel];
    modifier = panel.press_modifier;
    panel.press_path[0] = '\0';
    panel.press_is_drag = false;
    panel.has_cursor = false;
    const int *xy = ui_panel_outside_xy;
    wm_event_add_xr_ui(panel.win, MOUSEMOVE, KM_NOTHING, xy, wmEventModifierFlag(0), nullptr);
    panel.win->runtime->eventstate->type = LEFTMOUSE;
    panel.win->runtime->eventstate->val = KM_RELEASE;
  }
  else {
    wm_xr_tool_window_drag_set(state, "");
  }

  if (target != -1) {
    wmXrUiPanel &panel = ui.panels[target];
    STRNCPY(panel.press_path, ui.drag_path);
    STRNCPY(panel.pointer_path, ui.drag_path);
    panel.press_type = LEFTMOUSE;
    panel.press_modifier = modifier;
    panel.press_is_pending = false;
    /* The cursor follows the ray, there is no press to stay at. */
    panel.press_is_drag = true;
    zero_v2_int(panel.press_xy);
    zero_v2_int(panel.press_raw_xy);
  }
  else {
    wm_xr_tool_window_drag_set(state, ui.drag_path);
  }
  ui.drag_panel = target;
}

/** Scroll with the thumbstick of the controller that points at a window. */
static void wm_xr_ui_panel_scroll_update(const wmXrUiPanelState &ui,
                                         const wmXrUiPanel &panel,
                                         wmXrController &pointer)
{
  /* (+-2 is a single wheel step for the VR Tool View, see #wm_xr_ui_panel_scroll().) */
  const bool is_vertical = ELEM(pointer.ui_panel_scroll_dir, 1, -1);
  const bool is_side = pointer.ui_panel_scroll_dir == 0 &&
                       fabsf(pointer.stick[0]) > ui_panel_scroll_side_threshold &&
                       fabsf(pointer.stick[0]) > fabsf(pointer.stick[1]);
  if (!is_vertical && !is_side) {
    return;
  }
  const double time = BLI_time_now_seconds();
  if (time < pointer.ui_panel_scroll_next_time) {
    return;
  }
  const wmEventType type = is_side ?
                               ((pointer.stick[0] > 0.0f) ? WHEELRIGHTMOUSE : WHEELLEFTMOUSE) :
                               ((pointer.ui_panel_scroll_dir > 0) ? WHEELUPMOUSE : WHEELDOWNMOUSE);
  wm_event_add_xr_ui(
      panel.win, type, KM_PRESS, panel.cursor_xy, wm_xr_ui_panel_modifier_get(ui), nullptr);
  /* Faster the further the stick is pushed. Its position is unknown (zero) with action maps saved
   * by older versions. */
  const float deflection = max_ff(fabsf(pointer.stick[0]), fabsf(pointer.stick[1]));
  const double fac = (deflection > 0.0f) ? clamp_f((deflection - 0.3f) / 0.5f, 0.0f, 1.0f) : 1.0f;
  pointer.ui_panel_scroll_next_time = time + ui_panel_scroll_interval_slow +
                                      (ui_panel_scroll_interval - ui_panel_scroll_interval_slow) *
                                          fac;
}

/** The window in which an eyedropper runs. */
static wmWindow *wm_xr_ui_panel_eyedropper_find(const wmXrUiPanelState &ui)
{
  for (const wmXrUiPanel &panel : ui.panels) {
    if (!panel.win) {
      continue;
    }
    for (const wmEventHandler &handler : panel.win->runtime->modalhandlers) {
      if (handler.type != WM_HANDLER_TYPE_OP) {
        continue;
      }
      const wmEventHandler_Op &op_handler = reinterpret_cast<const wmEventHandler_Op &>(handler);
      if (op_handler.op && op_handler.op->type &&
          STR_ELEM(op_handler.op->type->idname,
                   "UI_OT_eyedropper_id",
                   "UI_OT_eyedropper_bone",
                   "UI_OT_eyedropper_color"))
      {
        return panel.win;
      }
    }
  }
  return nullptr;
}

/**
 * While an eyedropper runs in a window, that window gets the events of the controller, also when
 * it points into the scene or at another window. #wm_xr_ui_panel_eyedropper_window_find tells the
 * eyedropper what that is.
 */
static void wm_xr_ui_panel_eyedropper_update(const wmWindowManager *wm, wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;
  wmWindow *win = wm_xr_ui_panel_eyedropper_find(ui);
  wmWindow *target = nullptr;
  int target_xy[2] = {0, 0};
  bool in_scene = false;

  if (win) {
    if (win != ui.eyedropper_win) {
      /* The hand that started it. */
      const wmXrUiPanel &panel = ui.panels[wm_xr_ui_panel_index_of_window(ui, win)];
      STRNCPY(ui.eyedropper_path, panel.pointer_path);
      ui.eyedropper_is_pressed = false;
    }
    const wmXrController *controller = wm_xr_ui_panel_controller_find(state, ui.eyedropper_path);
    if (controller && controller->aim_active) {
      if (controller->ui_ray_target == XR_UI_RAY_TARGET_NONE) {
        in_scene = true;
        if (wm_xr_tool_window_drag_cursor_get(state, target_xy)) {
          target = wm_xr_tool_window_get(wm, state);
        }
      }
      else if (ELEM(controller->ui_ray_target,
                    XR_UI_RAY_TARGET_WINDOW,
                    XR_UI_RAY_TARGET_WINDOW_BUTTON))
      {
        const wmXrUiPanel &panel = ui.panels[controller->ui_panel_index];
        if (panel.win != win) {
          target = panel.win;
          wm_xr_ui_panel_uv_to_window_xy(panel, controller->ui_panel_uv, target_xy);
        }
      }
    }
  }

  /* The view of the VR Tool View follows the ray, like when something is dragged. */
  if (in_scene != ui.eyedropper_in_scene) {
    wm_xr_tool_window_drag_set(state, in_scene ? ui.eyedropper_path : "");
    ui.eyedropper_in_scene = in_scene;
  }

  ui.eyedropper_win = win;
  ui.eyedropper_target = target;
  if (!target) {
    return;
  }
  copy_v2_v2_int(ui.eyedropper_xy, target_xy);
  /* The scene can move under the cursor: alternate the location, so this counts as movement. */
  wmXrUiPanel &panel = ui.panels[wm_xr_ui_panel_index_of_window(ui, win)];
  const int xy[2] = {ui_panel_outside_xy[0] -
                         (panel.cursor_xy[0] == ui_panel_outside_xy[0] ? 1 : 0),
                     ui_panel_outside_xy[1]};
  wm_event_add_xr_ui(win, MOUSEMOVE, KM_NOTHING, xy, wmEventModifierFlag(0), nullptr);
  copy_v2_v2_int(panel.cursor_xy, xy);
}

/** \return True if the button is used by a running eyedropper. */
static bool wm_xr_ui_panel_eyedropper_button(wmXrSessionState *state,
                                             const wmXrController &controller,
                                             const wmEventType type,
                                             const short val)
{
  wmXrUiPanelState &ui = state->ui_panel;
  if (!ui.eyedropper_win || !STREQ(ui.eyedropper_path, controller.subaction_path) ||
      wm_xr_ui_panel_index_of_window(ui, ui.eyedropper_win) == -1)
  {
    return false;
  }
  if (val == KM_PRESS) {
    if (type == RIGHTMOUSE) {
      wm_event_add_xr_ui(ui.eyedropper_win,
                         EVT_ESCKEY,
                         KM_PRESS,
                         ui_panel_outside_xy,
                         wmEventModifierFlag(0),
                         nullptr);
      wm_event_add_xr_ui(ui.eyedropper_win,
                         EVT_ESCKEY,
                         KM_RELEASE,
                         ui_panel_outside_xy,
                         wmEventModifierFlag(0),
                         nullptr);
      return true;
    }
    if (!ui.eyedropper_target) {
      /* The window of the eyedropper itself, or nothing to pick from yet. */
      return controller.ui_ray_target == XR_UI_RAY_TARGET_NONE;
    }
  }
  else if (type != LEFTMOUSE || !ui.eyedropper_is_pressed) {
    return false;
  }
  wm_event_add_xr_ui(
      ui.eyedropper_win, type, val, ui_panel_outside_xy, wmEventModifierFlag(0), nullptr);
  ui.eyedropper_is_pressed = (val == KM_PRESS);
  return true;
}

wmWindow *wm_xr_ui_panel_eyedropper_window_find(const wmWindow *win,
                                                const int event_xy[2],
                                                int r_event_xy[2])
{
  if (event_xy[0] > ui_panel_outside_xy[0] || event_xy[1] > ui_panel_outside_xy[1]) {
    return nullptr;
  }
  const wmWindowManager *wm = G_MAIN->wm.first();
  if (!wm || !wm->xr.runtime) {
    return nullptr;
  }
  const wmXrUiPanelState &ui = wm->xr.runtime->session_state.ui_panel;
  if (!win || win != ui.eyedropper_win ||
      !wm_xr_ui_panel_window_is_valid(wm, ui.eyedropper_target))
  {
    return nullptr;
  }
  copy_v2_v2_int(r_event_xy, ui.eyedropper_xy);
  return ui.eyedropper_target;
}

void wm_xr_ui_panel_actions_update(wmWindowManager *wm, wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;

  /* Windows may be closed at any time. */
  for (int i = 0; i < XR_UI_PANELS_MAX; i++) {
    if (ui.panels[i].win && !wm_xr_ui_panel_window_is_valid(wm, ui.panels[i].win)) {
      ui.panels[i].win = nullptr; /* Don't touch the closed window. */
      wm_xr_ui_panel_remove(wm, state, i);
    }
  }

  wm_xr_editors_validate(wm, ui);
  wm_xr_ui_panel_child_windows_show(wm, state);

  /* Panels may be closed at any time, the radial and wrist menus work without them. */
  if (wm_xr_ui_panel_count(ui) == 0) {
    ui.keyboard.is_visible = false;
    ui.info.is_visible = false;
  }

  float nav_mat[4][4];
  wm_xr_pose_scale_to_mat(&state->nav_pose, state->viewer_scale, nav_mat);

  wm_xr_ui_bars_update(wm, state);

  /* Placement, pin mode, moving by hand, resizing. */
  for (wmXrUiPanel &panel : ui.panels) {
    if (!panel.win) {
      continue;
    }
    if (panel.scale <= 0.0f) {
      panel.scale = 1.0f;
    }
    if (!panel.is_placed && !wm_xr_ui_panel_place(state, panel)) {
      continue;
    }

    wm_xr_ui_panel_anchor_apply(state, panel, nav_mat);

    if (panel.grab_path[0] != '\0') {
      const wmXrController *controller = wm_xr_ui_panel_controller_find(state, panel.grab_path);
      if (!controller) {
        panel.grab_path[0] = '\0';
      }
      else if (controller->aim_active) {
        float controller_mat[4][4];
        wm_xr_ui_panel_mat_normalized(controller->aim_mat_base, controller_mat);
        mul_m4_m4m4(panel.mat_base, controller_mat, panel.grab_offset);
      }
    }

    if (panel.resize_path[0] != '\0') {
      const wmXrController *controller = wm_xr_ui_panel_controller_find(state, panel.resize_path);
      float imat[4][4], origin[3], dir[3];
      invert_m4_m4(imat, panel.mat_base);
      if (controller && controller->aim_active) {
        mul_v3_m4v3(origin, imat, controller->aim_mat_base[3]);
        negate_v3_v3(dir, controller->aim_mat_base[2]);
        mul_mat3_m4_v3(imat, dir);
        if (fabsf(dir[2]) > 1e-6f) {
          const float t = -origin[2] / dir[2];
          if (t > 0.0f) {
            float local[3];
            madd_v3_v3v3fl(local, origin, dir, t);
            const float dist = len_v2(local);
            if (panel.resize_start_dist > 1e-4f) {
              panel.scale = clamp_f(panel.resize_start_scale * dist / panel.resize_start_dist,
                                    ui_panel_scale_min,
                                    ui_panel_scale_max);
            }
          }
        }
      }
    }

    panel.size[0] = float(panel.win_size[0]) * ui_panel_size_per_pixel * panel.scale;
    panel.size[1] = float(panel.win_size[1]) * ui_panel_size_per_pixel * panel.scale;
  }

  wm_xr_ui_panel_widgets_update(wm, state);
  wm_xr_ui_wrist_update(state);
  if (ui.radial.is_visible && !wm_xr_ui_panel_controller_find(state, ui.radial_path)) {
    wm_xr_ui_radial_close(state);
  }
  wm_xr_ui_radial_animation_update(state);
  wm_xr_ui_radial_settings_update(state);

  for (wmXrController &controller : state->controllers) {
    wm_xr_ui_panel_controller_hit_test(state, controller, nav_mat);
  }
  wm_xr_ui_touch_pinch_update(wm, state);
  wm_xr_ui_panel_drag_update(wm, state);
  wm_xr_ui_panel_eyedropper_update(wm, state);
  if (ui.context_hold_path[0]) {
    /* Without its controller there is no release, Shift would stay on. */
    const wmXrController *controller = wm_xr_ui_panel_controller_find(state, ui.context_hold_path);
    if (!controller || !controller->aim_active) {
      ui.context_hold_path[0] = '\0';
    }
  }
  wm_xr_hints_update(wm, state);
  /* After the hints, the message is shown above them. */
  wm_xr_message_update(wm, state);

  /* Hover highlight of VR-only buttons (only changes tag the surface for redraw). */
  auto surface_hover_update = [&](wmXrUiSurface &surface) {
    int hover = -1;
    for (const wmXrController &controller : state->controllers) {
      if (controller.ui_surface == &surface) {
        hover = controller.ui_surface_button;
      }
    }
    wm_xr_ui_surface_hover_set(surface, hover);
  };
  for (wmXrUiPanel &panel : ui.panels) {
    surface_hover_update(panel.toolbar);
  }
  surface_hover_update(ui.keyboard);
  surface_hover_update(ui.wrist);
  {
    /* While the radial button is held, only the controller that opened the menu selects. */
    int hover = -1;
    for (const wmXrController &controller : state->controllers) {
      if (controller.ui_surface == &ui.radial &&
          (!ui.radial_held || STREQ(controller.subaction_path, ui.radial_path)))
      {
        hover = controller.ui_surface_button;
      }
    }
    wm_xr_ui_surface_hover_set(ui.radial, hover);
  }
  wm_xr_ui_radial_stick_update(state);

  /* Move the cursor of each window to the controller that points at it. */
  for (int i = 0; i < XR_UI_PANELS_MAX; i++) {
    wmXrUiPanel &panel = ui.panels[i];
    if (!panel.win || panel.win_size[0] < 1) {
      continue;
    }
    if (panel.view_all_pending) {
      panel.view_all_pending = false;
      wm_xr_ui_panel_view_all(panel);
    }
    if (ui.pinch.is_active && ui.pinch.panel == i) {
      continue;
    }

    wmXrController *pointer = nullptr;
    for (wmXrController &controller : state->controllers) {
      if (controller.ui_panel_index != i || controller.ui_ray_target != XR_UI_RAY_TARGET_WINDOW) {
        continue;
      }
      /* The pressing controller always wins, then the one that touches the window, then the one
       * that moved the cursor last. */
      if (STREQ(panel.press_path, controller.subaction_path)) {
        pointer = &controller;
        break;
      }
      if (panel.press_path[0] == '\0' &&
          (!pointer || controller.ui_touch.is_touching > pointer->ui_touch.is_touching ||
           (controller.ui_touch.is_touching == pointer->ui_touch.is_touching &&
            STREQ(panel.pointer_path, controller.subaction_path))))
      {
        pointer = &controller;
      }
    }

    if (pointer && panel.press_path[0] == '\0' &&
        wm_xr_tool_window_cursor_is_locked(state, panel.win, pointer->subaction_path))
    {
      continue;
    }

    if (pointer) {
      int xy[2];
      if (wm_xr_ui_panel_controller_cursor_get(panel, *pointer, xy) != XR_UI_SNAP_NONE &&
          !panel.press_is_drag)
      {
        pointer->ui_ray_target = XR_UI_RAY_TARGET_WINDOW_BUTTON;
      }
      if (panel.press_is_pending && panel.press_is_drag) {
        /* B/Y is held and moved: pan the view, from where the button was pressed. The trigger only
         * waited for the other hand, see #wm_xr_ui_touch_pinch_begin(). */
        panel.press_is_pending = false;
        if (panel.press_type == RIGHTMOUSE) {
          panel.press_type = MIDDLEMOUSE;
        }
        wm_event_add_xr_ui(panel.win,
                           wmEventType(panel.press_type),
                           KM_PRESS,
                           panel.press_xy,
                           wmEventModifierFlag(panel.press_modifier),
                           nullptr);
      }
      wm_xr_ui_panel_cursor_move(ui, panel, xy);
      wm_xr_ui_touch_feedback(wm, state, *pointer, panel, xy);
      STRNCPY(panel.pointer_path, pointer->subaction_path);

      /* Repeated scrolling while the thumbstick is held. */
      wm_xr_ui_panel_scroll_update(ui, panel, *pointer);
    }
    else if (panel.has_cursor && panel.press_path[0] == '\0') {
      /* Cursor left the window: move it out so hover highlights are cleared. */
      const int *xy = ui_panel_outside_xy;
      wm_event_add_xr_ui(panel.win, MOUSEMOVE, KM_NOTHING, xy, wmEventModifierFlag(0), nullptr);
      panel.has_cursor = false;
    }
  }
}

/** Mouse button press or release (trigger: left, B/Y: right) for a controller. */
static void wm_xr_ui_panel_mouse_button(const wmWindowManager *wm,
                                        wmXrSessionState *state,
                                        wmXrController &controller,
                                        const wmEventType type,
                                        const short val)
{
  wmXrUiPanelState &ui = state->ui_panel;

  if (wm_xr_ui_panel_eyedropper_button(state, controller, type, val)) {
    return;
  }

  if (val == KM_PRESS) {
    /* Repeated presses of a held button are filtered out already, see
     * #wm_xr_ui_panel_action_handle(). */
    if (type == RIGHTMOUSE && controller.ui_panel_index != -1 && !ui.drag_path[0]) {
      /* B/Y while dragging with the trigger: finer steps while it is held, a tap cancels. Before
       * the other uses: this hand is at the window, whatever the other one does in the scene. */
      wmXrUiPanel &panel = ui.panels[controller.ui_panel_index];
      if (panel.press_type == LEFTMOUSE && !panel.press_is_pending &&
          STREQ(panel.press_path, controller.subaction_path) && !ui.pinch.is_active)
      {
        panel.press_modifier |= KM_SHIFT;
        panel.press_shift_time = BLI_time_now_seconds();
        /* Running operators wait for the key, buttons look at the modifier of the event. */
        wm_event_add_xr_ui(panel.win,
                           EVT_LEFTSHIFTKEY,
                           KM_PRESS,
                           panel.cursor_xy,
                           wmEventModifierFlag(panel.press_modifier),
                           nullptr);
        return;
      }
    }
    if (type == RIGHTMOUSE && wm_xr_tools_gesture_running(state)) {
      /* Either hand cancels a running grab or hand tool, like the right mouse button cancels a
       * transform. */
      state->tools.gesture_cancel = true;
      return;
    }
    if (type == RIGHTMOUSE && ui.drag_path[0]) {
      wm_xr_ui_panel_drag_cancel(state);
      return;
    }
    if (type == RIGHTMOUSE && wm_xr_tool_window_is_pressed_by(state, controller)) {
      /* The hand works in the scene (gizmo, brush, tool of Blender) and only passes a window, e.g.
       * a floating bar. */
      wm_xr_tool_window_mouse_button(state, controller, type, val);
      return;
    }
    if (wm_xr_ui_panel_controller_is_busy(ui, controller) || controller.gesture_action) {
      return;
    }
    const int index = controller.ui_panel_index;
    switch (controller.ui_ray_target) {
      case XR_UI_RAY_TARGET_WINDOW:
      case XR_UI_RAY_TARGET_WINDOW_BUTTON: {
        wmXrUiPanel &panel = ui.panels[index];
        if (panel.press_path[0] != '\0') {
          /* The other controller is pressing already. */
          if (type == LEFTMOUSE && wm_xr_ui_touch_pinch_begin(state, controller, index)) {
            wmWindowManager *wm_mut = G_MAIN->wm.first();
            wm_xr_tools_haptic(&wm_mut->xr, state, controller.subaction_path, XR_HAPTIC_GRAB);
          }
          return;
        }
        if (wm_xr_ui_panel_window_is_blocked(state, panel.win)) {
          return;
        }
        int xy[2];
        const eXrUiSnapResult snap = wm_xr_ui_panel_controller_cursor_get(panel, controller, xy);
        const double time = BLI_time_now_seconds();
        int raw_xy[2];
        wm_xr_ui_panel_uv_to_window_xy(panel, controller.ui_panel_uv, raw_xy);
        if (type == LEFTMOUSE && panel.press_type == LEFTMOUSE &&
            (time - panel.press_time) * 1000.0 < double(U.dbl_click_time))
        {
          const float delta[2] = {float(raw_xy[0] - panel.press_raw_xy[0]),
                                  float(raw_xy[1] - panel.press_raw_xy[1])};
          if (len_v2(delta) < ui_panel_double_click_radius) {
            /* Double click: at the location of the first one. */
            copy_v2_v2_int(xy, panel.press_xy);
          }
        }
        wm_xr_ui_panel_cursor_move(ui, panel, xy);
        STRNCPY(panel.pointer_path, controller.subaction_path);

        panel.press_type = type;
        panel.press_time = time;
        panel.press_modifier = wm_xr_ui_panel_modifier_get(ui);
        copy_v2_v2_int(panel.press_xy, panel.cursor_xy);
        copy_v2_v2_int(panel.press_raw_xy, raw_xy);
        panel.press_is_drag = false;
        /* Decide later whether this is a click or pans the view. A running operator is cancelled
         * right away, and with a modifier key Blender has its own actions (e.g. cutting links). */
        panel.press_is_pending = type == RIGHTMOUSE && panel.press_modifier == 0 &&
                                 !wm_xr_ui_panel_window_modal_running(panel.win);
        if (type == LEFTMOUSE && snap == XR_UI_SNAP_NONE && panel.press_modifier == 0 &&
            wm_xr_ui_touch_pinch_is_possible(state, controller, index, xy) &&
            !wm_xr_ui_panel_window_modal_running(panel.win))
        {
          /* Both hands are on the view, the other one may press too. */
          panel.press_is_pending = true;
        }
        if (!panel.press_is_pending) {
          wm_event_add_xr_ui(panel.win,
                             type,
                             KM_PRESS,
                             panel.cursor_xy,
                             wmEventModifierFlag(panel.press_modifier),
                             nullptr);
        }
        STRNCPY(panel.press_path, controller.subaction_path);
        break;
      }
      case XR_UI_RAY_TARGET_WIDGET: {
        if (type == LEFTMOUSE && controller.ui_surface == &ui.radial &&
            controller.ui_surface_button == -1)
        {
          wm_xr_ui_radial_center_click(state);
          return;
        }
        if (type != LEFTMOUSE || !controller.ui_surface || controller.ui_surface_button == -1) {
          return;
        }
        wmXrUiSurface &surface = *controller.ui_surface;
        wm_xr_ui_surface_press_set(surface, controller.ui_surface_button);
        controller.ui_press_surface = &surface;
        if (&surface == &ui.keyboard) {
          /* Keys act on press, for faster typing. */
          wm_xr_ui_panel_keyboard_key_send(state, controller.ui_surface_button);
        }
        break;
      }
      case XR_UI_RAY_TARGET_HANDLE: {
        if (type != LEFTMOUSE) {
          return;
        }
        wmXrUiPanel &panel = ui.panels[index];
        float imat[4][4], local[3];
        invert_m4_m4(imat, panel.mat_base);
        float hit_base[3], nav_mat[4][4], nav_imat[4][4];
        wm_xr_pose_scale_to_mat(&state->nav_pose, state->viewer_scale, nav_mat);
        invert_m4_m4(nav_imat, nav_mat);
        mul_v3_m4v3(hit_base, nav_imat, controller.ui_panel_hit_loc);
        mul_v3_m4v3(local, imat, hit_base);
        panel.resize_start_dist = len_v2(local);
        panel.resize_start_scale = panel.scale;
        STRNCPY(panel.resize_path, controller.subaction_path);
        break;
      }
      case XR_UI_RAY_TARGET_NONE:
        /* Pointing into the scene: mouse button of the VR Tool View (Blender tools). */
        wm_xr_tool_window_mouse_button(state, controller, type, val);
        break;
      default:
        break;
    }
    return;
  }

  if (val != KM_RELEASE) {
    return;
  }

  if (type == LEFTMOUSE && ui.drag_path[0] && STREQ(ui.drag_path, controller.subaction_path)) {
    /* The drop itself is handled by the window, below or here for the scene. */
    if (ui.drag_panel == -1 && !wm_xr_tool_window_drag_drop(state)) {
      wm_xr_ui_panel_drag_cancel(state);
    }
    ui.drag_path[0] = '\0';
  }

  wm_xr_tool_window_mouse_button(state, controller, type, val);

  if (type == LEFTMOUSE && wm_xr_ui_touch_pinch_uses(ui, controller.subaction_path)) {
    wm_xr_ui_touch_pinch_end(ui);
    return;
  }

  for (int i = 0; i < XR_UI_PANELS_MAX; i++) {
    wmXrUiPanel &panel = ui.panels[i];
    if (!panel.win) {
      continue;
    }
    if (type == RIGHTMOUSE && panel.press_type == LEFTMOUSE &&
        STREQ(panel.press_path, controller.subaction_path) && (panel.press_modifier & KM_SHIFT) &&
        !(wm_xr_ui_panel_modifier_get(ui) & KM_SHIFT))
    {
      /* No finer steps anymore. */
      panel.press_modifier &= ~KM_SHIFT;
      wm_event_add_xr_ui(panel.win,
                         EVT_LEFTSHIFTKEY,
                         KM_RELEASE,
                         panel.cursor_xy,
                         wmEventModifierFlag(panel.press_modifier),
                         nullptr);
      if (BLI_time_now_seconds() - panel.press_shift_time < ui_panel_drag_cancel_tap_time &&
          wm_xr_ui_panel_window_drag_running(panel.win))
      {
        /* The right mouse button is ignored while the left one is pressed. */
        for (const short key_val : {KM_PRESS, KM_RELEASE}) {
          wm_event_add_xr_ui(
              panel.win, EVT_ESCKEY, key_val, panel.cursor_xy, wmEventModifierFlag(0), nullptr);
        }
      }
    }
    if (STREQ(panel.press_path, controller.subaction_path) &&
        (panel.press_type == type || (type == RIGHTMOUSE && panel.press_type == MIDDLEMOUSE)))
    {
      if (panel.press_is_pending) {
        /* Not moved: a click. */
        panel.press_is_pending = false;
        wm_event_add_xr_ui(panel.win,
                           type,
                           KM_PRESS,
                           panel.cursor_xy,
                           wmEventModifierFlag(panel.press_modifier),
                           nullptr);
      }
      wm_event_add_xr_ui(panel.win,
                         wmEventType(panel.press_type),
                         KM_RELEASE,
                         panel.cursor_xy,
                         wmEventModifierFlag(panel.press_modifier),
                         nullptr);
      panel.press_path[0] = '\0';
      panel.press_is_drag = false;
      wm_xr_ui_panel_modifier_once_clear(ui);
    }
    if (type == LEFTMOUSE && STREQ(panel.resize_path, controller.subaction_path)) {
      panel.resize_path[0] = '\0';
    }
  }

  if (type == LEFTMOUSE && controller.ui_press_surface) {
    wmXrUiSurface &surface = *controller.ui_press_surface;
    const int button = surface.press_button;
    wm_xr_ui_surface_press_set(surface, -1);
    controller.ui_press_surface = nullptr;
    /* Toolbar buttons act on release, if the ray is still on the button. */
    if (button != -1 && controller.ui_surface == &surface &&
        controller.ui_surface_button == button)
    {
      if (&surface == &ui.radial) {
        wm_xr_ui_radial_activate(state, button);
      }
      else if (&surface == &ui.wrist) {
        wm_xr_ui_wrist_activate(state, button);
      }
      for (int i = 0; i < XR_UI_PANELS_MAX; i++) {
        if (&ui.panels[i].toolbar == &surface && ui.panels[i].win) {
          wm_xr_ui_panel_toolbar_exec(wm, state, i, surface.buttons[button].id, controller);
          break;
        }
      }
    }
  }
}

static void wm_xr_ui_panel_grab(wmXrSessionState *state,
                                wmXrController &controller,
                                const short val)
{
  wmXrUiPanelState &ui = state->ui_panel;

  if (val == KM_PRESS) {
    if (wm_xr_ui_panel_controller_is_busy(ui, controller) || controller.gesture_action ||
        controller.ui_panel_index == -1)
    {
      return;
    }
    wmXrUiPanel &panel = ui.panels[controller.ui_panel_index];
    if (panel.grab_path[0] != '\0' || !panel.is_placed) {
      return;
    }
    float nav_mat[4][4], nav_imat[4][4], hit_base[3];
    wm_xr_pose_scale_to_mat(&state->nav_pose, state->viewer_scale, nav_mat);
    invert_m4_m4(nav_imat, nav_mat);
    mul_v3_m4v3(hit_base, nav_imat, controller.ui_panel_hit_loc);
    if (wm_xr_ui_bar_detach_begin(ui, controller, hit_base)) {
      return;
    }
    float controller_mat[4][4], controller_imat[4][4];
    wm_xr_ui_panel_mat_normalized(controller.aim_mat_base, controller_mat);
    invert_m4_m4(controller_imat, controller_mat);
    mul_m4_m4m4(panel.grab_offset, controller_imat, panel.mat_base);
    STRNCPY(panel.grab_path, controller.subaction_path);
  }
  else if (val == KM_RELEASE) {
    float nav_mat[4][4];
    wm_xr_pose_scale_to_mat(&state->nav_pose, state->viewer_scale, nav_mat);
    wm_xr_ui_bar_detach_end(ui, controller.subaction_path);
    for (wmXrUiPanel &panel : ui.panels) {
      if (panel.win && STREQ(panel.grab_path, controller.subaction_path)) {
        panel.grab_path[0] = '\0';
        wm_xr_ui_bar_released(state, panel, controller);
        wm_xr_ui_panel_anchor_store(state, panel, nav_mat);
      }
    }
  }
}

static void wm_xr_ui_panel_scroll(wmXrSessionState *state,
                                  wmXrController &controller,
                                  const wmXrAction *action,
                                  const short val)
{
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

  if (state->ui_panel.radial.is_visible &&
      STREQ(state->ui_panel.radial_path, controller.subaction_path))
  {
    /* The thumbstick chooses in the radial menu. */
    return;
  }
  if (val == KM_PRESS && controller.ui_ray_target == XR_UI_RAY_TARGET_NONE &&
      controller.ui_panel_scroll_dir == 0)
  {
    /* While a Blender tool runs in the scene: mouse wheel (loop cut count, bevel segments,
     * proportional size). One step per push of the thumbstick. */
    if (wm_xr_tool_window_wheel(state, dir)) {
      controller.ui_panel_scroll_dir = dir * 2;
      return;
    }
  }
  if (val == KM_RELEASE && controller.ui_panel_scroll_dir == dir * 2) {
    controller.ui_panel_scroll_dir = 0;
    return;
  }

  if (val == KM_PRESS) {
    if (controller.ui_panel_scroll_dir == 0 && !controller.gesture_action &&
        ELEM(controller.ui_ray_target, XR_UI_RAY_TARGET_WINDOW, XR_UI_RAY_TARGET_WINDOW_BUTTON))
    {
      controller.ui_panel_scroll_dir = dir;
      /* First step on the next update. */
      controller.ui_panel_scroll_next_time = 0.0;
    }
  }
  else if (val == KM_RELEASE && controller.ui_panel_scroll_dir == dir) {
    controller.ui_panel_scroll_dir = 0;
  }
}

bool wm_xr_ui_panel_action_handle(const wmWindowManager *wm,
                                  wmXrSessionState *state,
                                  const wmXrAction *action,
                                  const char *subaction_path,
                                  const short val,
                                  const bool is_repeat)
{
  if (!action->ot) {
    return false;
  }
  const char *idname = action->ot->idname;
  const bool is_click = STREQ(idname, ui_click_ot_idname);
  const bool is_context = STREQ(idname, ui_context_ot_idname);
  const bool is_grab = STREQ(idname, ui_grab_ot_idname);
  const bool is_scroll = STREQ(idname, ui_scroll_ot_idname);
  const bool is_radial = STREQ(idname, ui_radial_ot_idname);
  const bool is_stick = STREQ(idname, ui_radial_stick_ot_idname);
  if (!(is_click || is_context || is_grab || is_scroll || is_radial || is_stick)) {
    return false;
  }

  wmXrController *controller = wm_xr_ui_panel_controller_find(state, subaction_path);
  if (controller && is_stick) {
    /* Thumbstick position, for choosing radial menu items. Stored on every update. */
    zero_v2(controller->stick);
    if (action->type == XR_VECTOR2F_INPUT && action->states && val != KM_RELEASE) {
      for (uint i = 0; i < action->count_subaction_paths; i++) {
        if (STREQ(action->subaction_paths[i], subaction_path)) {
          copy_v2_v2(controller->stick, static_cast<const float(*)[2]>(action->states)[i]);
          break;
        }
      }
    }
    return true;
  }
  if (controller && is_click && action->type == XR_FLOAT_INPUT && action->states) {
    /* Trigger value, used as pen pressure by the VR Tool View. */
    for (uint i = 0; i < action->count_subaction_paths; i++) {
      if (STREQ(action->subaction_paths[i], subaction_path)) {
        controller->trigger_value = static_cast<const float *>(action->states)[i];
        break;
      }
    }
  }
  if (val == KM_NOTHING || !controller) {
    return true;
  }
  if (val == KM_PRESS && !is_repeat) {
    STRNCPY(state->ui_panel.message_path, subaction_path);
  }
  if (is_radial) {
    wm_xr_ui_radial_button(state, *controller, val);
    return true;
  }
  if (is_repeat && (is_click || is_context || is_grab)) {
    /* Only the first press of a held button clicks or grabs. Otherwise e.g. a click that closed
     * the radial menu would click on the window behind it on the next update, or holding the
     * trigger while moving the ray onto a window would press there. */
    return true;
  }

  if (is_click) {
    wm_xr_ui_panel_mouse_button(wm, state, *controller, LEFTMOUSE, val);
  }
  else if (is_context) {
    wm_xr_ui_panel_mouse_button(wm, state, *controller, RIGHTMOUSE, val);
  }
  else if (is_grab) {
    wm_xr_ui_panel_grab(state, *controller, val);
  }
  else {
    wm_xr_ui_panel_scroll(state, *controller, action, val);
  }
  return true;
}

bool wm_xr_ui_panel_controller_is_captured(const wmXrSessionState *state,
                                           const char *subaction_path)
{
  const wmXrUiPanelState &ui = state->ui_panel;
  if (wm_xr_ui_panel_count(ui) == 0 && !ui.radial.is_visible && !ui.wrist.is_visible) {
    return false;
  }
  if (ui.radial.is_visible && STREQ(ui.radial_path, subaction_path)) {
    /* The controller selects in the radial menu (ray or thumbstick), it doesn't fly. */
    return true;
  }
  const wmXrController *controller = static_cast<const wmXrController *>(BLI_findstring(
      &state->controllers, subaction_path, offsetof(wmXrController, subaction_path)));
  if (!controller) {
    return false;
  }
  return controller->ui_panel_hit || wm_xr_ui_panel_controller_is_busy(ui, *controller);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Drawing
 * \{ */

static void wm_xr_ui_panel_draw_one(const wmXrSessionState *state,
                                    const int index,
                                    const float nav_mat[4][4])
{
  const wmXrUiPanel &panel = state->ui_panel.panels[index];

  float mat[4][4];
  mul_m4_m4m4(mat, nav_mat, panel.mat_base);

  const float half_x = panel.size[0] * 0.5f;
  const float half_y = panel.size[1] * 0.5f;
  const bool is_grabbed = panel.grab_path[0] != '\0';

  GPU_matrix_push();
  GPU_matrix_mul(mat);
  GPU_depth_test(GPU_DEPTH_LESS_EQUAL);

  uint pos = GPU_vertformat_attr_add(immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);

  /* Opaque backdrop (also outlines the panel), the window texture may contain transparency. */
  {
    const float border = (is_grabbed ? 0.008f : 0.004f) * panel.scale;
    immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
    if (is_grabbed) {
      /* Highlight the frame while the panel is moved. */
      immUniformColor4fv(panel.bar_attach_ready ? wmXrUiPanelState::accent_color :
                                                  wmXrUiPanelState::handle_color);
    }
    else {
      immUniformColor4f(0.1f, 0.1f, 0.1f, 1.0f);
    }
    GPU_blend(GPU_BLEND_NONE);
    immRectf(pos, -half_x - border, -half_y - border, half_x + border, half_y + border);

    /* Resize handle: a triangle at the bottom right corner. */
    bool handle_active = panel.resize_path[0] != '\0';
    for (const wmXrController &controller : state->controllers) {
      if (controller.ui_panel_index == index &&
          controller.ui_ray_target == XR_UI_RAY_TARGET_HANDLE)
      {
        handle_active = true;
      }
    }
    const bool show_handle = !panel.is_bar || panel.toolbar.is_visible;
    const float handle = show_handle ? ui_panel_handle_size * panel.scale : 0.0f;
    if (handle_active) {
      immUniformColor4fv(wmXrUiPanelState::handle_color);
    }
    else {
      immUniformColor4f(0.35f, 0.35f, 0.35f, 1.0f);
    }
    immBegin(GPU_PRIM_TRIS, 3);
    immVertex2f(pos, half_x + handle, -half_y);
    immVertex2f(pos, half_x + handle, -half_y - handle);
    immVertex2f(pos, half_x, -half_y - handle);
    immEnd();
    immUnbindProgram();
  }

  /* Window contents. */
  if (panel.offscreen) {
    GPUVertFormat *format = immVertexFormat();
    uint tex_pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);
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
    immRectf_with_texco(tex_pos, texco, rect, uv);

    immUnbindProgram();
  }

  /* Cursor dots where controllers point at the window. */
  {
    pos = GPU_vertformat_attr_add(immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);
    immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
    GPU_blend(GPU_BLEND_NONE);
    GPU_matrix_translate_3f(0.0f, 0.0f, 0.0005f);

    const float dot = 0.003f * panel.scale;
    for (const wmXrController &controller : state->controllers) {
      if (controller.ui_panel_index != index ||
          !ELEM(controller.ui_ray_target, XR_UI_RAY_TARGET_WINDOW, XR_UI_RAY_TARGET_WINDOW_BUTTON))
      {
        continue;
      }
      const bool is_pressing = STREQ(panel.press_path, controller.subaction_path);
      immUniformColor4fv(is_pressing ? wmXrUiPanelState::accent_color :
                                       wmXrUiPanelState::hover_color);
      const float x = (controller.ui_panel_uv[0] - 0.5f) * panel.size[0];
      const float y = (controller.ui_panel_uv[1] - 0.5f) * panel.size[1];
      immRectf(pos, x - dot, y - dot, x + dot, y + dot);
    }
    immUnbindProgram();
  }

  GPU_matrix_pop();

  wm_xr_ui_surface_draw(panel.toolbar, nav_mat);
}

/** Draw the menus and other pop-ups of a window, which can cover the widgets next to it. */
static void wm_xr_ui_panel_draw_popups(const wmXrUiPanel &panel, const float nav_mat[4][4])
{
  if (!panel.popup_offscreen || BLI_rcti_is_empty(&panel.popup_rect)) {
    return;
  }
  float mat[4][4];
  mul_m4_m4m4(mat, nav_mat, panel.mat_base);

  GPU_matrix_push();
  GPU_matrix_mul(mat);
  GPU_matrix_translate_3f(0.0f, 0.0f, ui_panel_popup_offset * panel.scale);
  GPU_depth_test(GPU_DEPTH_LESS_EQUAL);
  GPU_blend(GPU_BLEND_ALPHA_PREMULT);

  GPUVertFormat *format = immVertexFormat();
  const uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);
  const uint texco = GPU_vertformat_attr_add(format, "texCoord", gpu::VertAttrType::SFLOAT_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_IMAGE_COLOR);
  immUniformColor4f(1.0f, 1.0f, 1.0f, 1.0f);
  gpu::Texture *texture = GPU_offscreen_color_texture(panel.popup_offscreen);
  const GPUSamplerExtendMode extend = GPU_SAMPLER_EXTEND_MODE_CLAMP_TO_BORDER;
  immBindTextureSampler("image", texture, {GPU_SAMPLER_FILTERING_LINEAR, extend, extend});

  const float px_size = panel.size[0] / float(panel.win_size[0]);
  const float half_x = panel.size[0] * 0.5f;
  const float half_y = panel.size[1] * 0.5f;
  const rctf rect = {float(panel.popup_rect.xmin) * px_size - half_x,
                     float(panel.popup_rect.xmax) * px_size - half_x,
                     float(panel.popup_rect.ymin) * px_size - half_y,
                     float(panel.popup_rect.ymax) * px_size - half_y};
  const rctf uv = {0.0f, 1.0f, 0.0f, 1.0f};
  immRectf_with_texco(pos, texco, rect, uv);
  immUnbindProgram();

  /* The cursor is on the menu. */
  const uint pos_dot = GPU_vertformat_attr_add(
      immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
  GPU_blend(GPU_BLEND_NONE);
  GPU_matrix_translate_3f(0.0f, 0.0f, 0.0005f);
  if (panel.has_cursor) {
    const float xy[2] = {float(panel.cursor_xy[0]), float(panel.cursor_xy[1])};
    if (wm_xr_ui_panel_popup_at(panel, xy)) {
      const float dot = 0.003f * panel.scale;
      const float x = xy[0] * px_size - half_x;
      const float y = xy[1] * px_size - half_y;
      immUniformColor4fv((panel.press_path[0] != '\0') ? wmXrUiPanelState::accent_color :
                                                         wmXrUiPanelState::hover_color);
      immRectf(pos_dot, x - dot, y - dot, x + dot, y + dot);
    }
  }
  immUnbindProgram();
  GPU_matrix_pop();
}

void wm_xr_ui_panel_draw(const wmXrSessionState *state)
{
  const wmXrUiPanelState &ui = state->ui_panel;

  float nav_mat[4][4];
  wm_xr_pose_scale_to_mat(
      &state->nav_pose_last_actions_sync, state->viewer_scale_last_actions_sync, nav_mat);

  /* A window can be closed after the last update of the panels, which removes its panel. */
  const wmWindowManager *wm = G_MAIN->wm.first();
  auto panel_is_visible = [&](const wmXrUiPanel &panel) {
    return wm_xr_ui_panel_window_is_valid(wm, panel.win) && panel.is_placed &&
           panel.win_size[0] > 0 && !ui.panels_hidden;
  };

  for (int i = 0; i < XR_UI_PANELS_MAX; i++) {
    const wmXrUiPanel &panel = ui.panels[i];
    if (panel_is_visible(panel)) {
      wm_xr_ui_panel_draw_one(state, i, nav_mat);
    }
  }
  wm_xr_ui_surface_draw(ui.keyboard, nav_mat);
  wm_xr_ui_surface_draw(ui.info, nav_mat);
  for (const wmXrUiPanel &panel : ui.panels) {
    if (panel_is_visible(panel)) {
      wm_xr_ui_panel_draw_popups(panel, nav_mat);
    }
  }
  wm_xr_ui_surface_draw(ui.wrist, nav_mat);
  wm_xr_ui_surface_draw(ui.message, nav_mat);
  for (const wmXrUiSurface &hints : ui.hints) {
    wm_xr_ui_surface_draw(hints, nav_mat);
  }
  /* Last: the radial menu is transparent outside of its ring. */
  wm_xr_ui_surface_draw(ui.radial, nav_mat);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Operators
 * \{ */

/** Show \a win as a new panel, placed in front of the viewer. \return The index or -1 if full. */
int wm_xr_ui_panel_window_show(wmXrSessionState *state, wmWindow *win, const float ui_scale)
{
  const int index = wm_xr_ui_panel_index_of_window(state->ui_panel, win);
  if (index != -1) {
    return index;
  }
  /* When its panel is closed, the window must not come back as child of another one. */
  wm_xr_ui_panel_auto_seen_add(state->ui_panel, win);
  return wm_xr_ui_panel_add(state, win, ui_scale);
}

bool wm_xr_ui_panel_window_is_shown(const wmXrSessionState *state, const wmWindow *win)
{
  return win && wm_xr_ui_panel_index_of_window(state->ui_panel, win) != -1;
}

void wm_xr_session_windows_close(bContext *C, wmWindowManager *wm)
{
  if (!wm->xr.runtime) {
    return;
  }
  if (wm->xr.runtime->session_state.ui_panel.drag_path[0]) {
    /* No controller can drop it anymore. */
    if (wmWindow *win = wm->windows.first()) {
      wm_drags_exit(wm, win);
    }
    WM_drag_free_list(&wm->runtime->drags);
  }
  wm_xr_tool_window_close(C, wm);
  wm_xr_animation_windows_close(C, wm);
  wm_xr_editors_close(C, wm);
  wm_xr_ui_bars_close(C, wm);
}

void wm_xr_ui_panel_window_hide(const wmWindowManager *wm, wmXrSessionState *state, wmWindow *win)
{
  const int index = win ? wm_xr_ui_panel_index_of_window(state->ui_panel, win) : -1;
  if (index != -1) {
    wm_xr_ui_panel_remove(wm, state, index);
  }
}

static int wm_xr_ui_panel_add(wmXrSessionState *state, wmWindow *win, const float ui_scale)
{
  wmXrUiPanelState &ui = state->ui_panel;
  /* Bars have their own places, so they don't take one from the windows. */
  const bool is_bar = wm_xr_ui_bar_window_is_bar(win);
  const int first = is_bar ? XR_UI_WINDOWS_MAX : 0;
  const int len = is_bar ? XR_UI_BARS_MAX : XR_UI_WINDOWS_MAX;
  int index = -1;
  for (int i = first; i < first + len; i++) {
    if (!ui.panels[i].win) {
      index = i;
      break;
    }
  }
  if (index == -1) {
    return -1;
  }
  if (wm_xr_ui_panel_count(ui) == 0) {
    /* First panel: start with a clean state. */
    ui.keyboard_panel = -1;
    ui.info_panel = -1;
    ui.keyboard_forced = false;
  }
  /* A new window should be visible right away. */
  ui.panels_hidden = false;

  wmXrUiPanel &panel = ui.panels[index];
  panel.win = win;
  panel.win_size[0] = panel.win_size[1] = 0;
  panel.scale = 1.0f;
  panel.is_bar = is_bar;
  panel.anchor = XR_UI_PANEL_ANCHOR_ROOM;
  /* Placed in front of the viewer on the next actions update. */
  panel.is_placed = false;
  panel.toolbar.hover_button = panel.toolbar.press_button = -1;

  wm_xr_ui_panel_window_ui_scale_set(win, ui_scale);
  /* Make sure the window is redrawn, so its contents are captured. */
  wm_xr_ui_panel_window_tag_redraw(win);
  return index;
}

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
  wmXrUiPanelState &ui = state->ui_panel;

  const int existing = wm_xr_ui_panel_index_of_window(ui, win);
  if (existing != -1) {
    wm_xr_ui_panel_remove(wm, state, existing);
    return OPERATOR_FINISHED;
  }

  const int index = wm_xr_ui_panel_add(state, win, RNA_float_get(op->ptr, "ui_scale"));
  if (index == -1) {
    BKE_reportf(
        op->reports, RPT_ERROR, "At most %d windows can be shown in VR", XR_UI_WINDOWS_MAX);
    return OPERATOR_CANCELLED;
  }

  return OPERATOR_FINISHED;
}

static void WM_OT_xr_ui_panel_toggle(wmOperatorType *ot)
{
  ot->name = "Toggle Window in VR";
  ot->idname = "WM_OT_xr_ui_panel_toggle";
  ot->description =
      "Show this window as a panel inside the running VR session and operate it with the "
      "controllers (experimental), or hide it if already shown. Several windows can be shown at "
      "the same time";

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
      "Click on the window shown in VR with the controller that points at it (left mouse "
      "button), or press a VR toolbar or keyboard button. Meant to be assigned to an XR action";
  wm_xr_ui_action_ot_init(ot);
}

static void WM_OT_xr_ui_context(wmOperatorType *ot)
{
  ot->name = "XR UI Context Click";
  ot->idname = ui_context_ot_idname;
  ot->description =
      "Right click on the window shown in VR with the controller that points at it (e.g. to "
      "open context menus). Meant to be assigned to an XR action";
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
  };
  rna::StructBuilder srna = ot->srna;
  srna.add_enum("direction")
      .label("Direction")
      .description("Scroll direction")
      .items(directions)
      .default_value(XR_UI_SCROLL_UP);
}

/* -------------------------------------------------------------------- */
/** \name VR Window Layouts
 *
 * Save and load which windows are shown in VR and where (a "VR workspace"). A layout is a text
 * file in the user configuration (`vr_layouts/<name>.txt`), one line per window:
 * workspace name (or editor type, see `wm_xr_editors.cc`), size, UI scale, pin mode and
 * transforms. Windows are matched by the name of their workspace; missing windows are opened.
 * \{ */

static constexpr const char *ui_layout_header = "# Blender VR window layout 1";

static std::optional<std::string> wm_xr_ui_layout_filepath(const char *name, const bool create)
{
  std::optional<std::string> dir = create ?
                                       BKE_appdir_folder_id_create(BLENDER_USER_CONFIG,
                                                                   "vr_layouts") :
                                       BKE_appdir_folder_id(BLENDER_USER_CONFIG, "vr_layouts");
  if (!dir) {
    return std::nullopt;
  }
  char filename[FILE_MAXFILE];
  SNPRINTF(filename, "%s.txt", (name && name[0]) ? name : "Default");
  BLI_path_make_safe_filename(filename);
  char filepath[FILE_MAX];
  BLI_path_join(filepath, dir->c_str(), filename);
  return std::string(filepath);
}

static void wm_xr_ui_layout_write_mat(FILE *fp, const float mat[4][4])
{
  for (int i = 0; i < 4; i++) {
    for (int j = 0; j < 4; j++) {
      fprintf(fp, " %.6f", mat[i][j]);
    }
  }
}

static bool wm_xr_ui_layout_read_mat(const char **str, float r_mat[4][4])
{
  for (int i = 0; i < 4; i++) {
    for (int j = 0; j < 4; j++) {
      char *end;
      r_mat[i][j] = strtof(*str, &end);
      if (end == *str) {
        return false;
      }
      *str = end;
    }
  }
  return true;
}

static wmOperatorStatus wm_xr_ui_layout_save_exec(bContext *C, wmOperator *op)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  if (!WM_xr_session_is_ready(&wm->xr)) {
    BKE_report(op->reports, RPT_ERROR, "Start a VR session first");
    return OPERATOR_CANCELLED;
  }
  wmXrSessionState *state = &wm->xr.runtime->session_state;
  wmXrUiPanelState &ui = state->ui_panel;

  char name[MAX_NAME];
  RNA_string_get(op->ptr, "name", name);
  const std::optional<std::string> filepath = wm_xr_ui_layout_filepath(name, true);
  if (!filepath) {
    BKE_report(op->reports, RPT_ERROR, "No user configuration folder");
    return OPERATOR_CANCELLED;
  }
  FILE *fp = BLI_fopen(filepath->c_str(), "w");
  if (!fp) {
    BKE_reportf(op->reports, RPT_ERROR, "Cannot write \"%s\"", filepath->c_str());
    return OPERATOR_CANCELLED;
  }

  /* Keep the world transform of world-pinned panels up to date. */
  float nav_mat[4][4];
  wm_xr_pose_scale_to_mat(&state->nav_pose, state->viewer_scale, nav_mat);

  fprintf(fp, "%s\n", ui_layout_header);
  int count = 0;
  for (wmXrUiPanel &panel : ui.panels) {
    const int editor = wm_xr_editor_from_window(ui, panel.win);
    const char *editor_identifier = (editor != -1) ?
                                        wm_xr_editor_identifier(editor) :
                                        wm_xr_animation_window_identifier(state, panel.win);
    if (!panel.win || !panel.is_placed ||
        (!editor_identifier && !panel.is_bar && WM_window_is_temp_screen(panel.win)))
    {
      /* Temporary windows (VR Tool View, file browser) would come back as a whole workspace. */
      continue;
    }
    const WorkSpace *workspace = WM_window_get_active_workspace(panel.win);
    if (!workspace) {
      continue;
    }
    wm_xr_ui_panel_anchor_store(state, panel, nav_mat);
    std::string bar_identifier;
    if (panel.is_bar) {
      bar_identifier = wm_xr_ui_bar_identifier_get(panel);
      wm_xr_ui_bar_origin_top(panel, true);
    }
    /* Tab separated: the workspace name may contain spaces. */
    fprintf(fp,
            "%s\t%s\t%.4f\t%.4f\t%d\t%s\t",
            panel.is_bar      ? "bar" :
            editor_identifier ? "editor" :
                                "panel",
            panel.is_bar      ? bar_identifier.c_str() :
            editor_identifier ? editor_identifier :
                                workspace->id.name + 2,
            panel.scale,
            panel.win->runtime->xr_ui_scale,
            panel.anchor,
            panel.anchor_path[0] ? panel.anchor_path : "-");
    wm_xr_ui_layout_write_mat(fp, panel.mat_base);
    wm_xr_ui_layout_write_mat(fp, panel.anchor_offset);
    wm_xr_ui_layout_write_mat(fp, panel.anchor_mat_world);
    fprintf(fp, "\n");
    if (panel.is_bar) {
      wm_xr_ui_bar_origin_top(panel, false);
    }
    count++;
  }
  fclose(fp);

  BKE_reportf(op->reports, RPT_INFO, "Saved VR layout \"%s\" with %d window(s)", name, count);
  return OPERATOR_FINISHED;
}

struct XrUiLayoutEntry {
  /** A single editor (#wm_xr_editor_identifier) instead of a window with a workspace. */
  bool is_editor;
  /** A floating bar (#wm_xr_ui_bar_identifier_get). */
  bool is_bar;
  char workspace[1024];
  float scale;
  float ui_scale;
  int anchor;
  char anchor_path[64];
  float mat_base[4][4];
  float anchor_offset[4][4];
  float anchor_mat_world[4][4];
};

static bool wm_xr_ui_layout_parse_line(const char *line, XrUiLayoutEntry &r_entry)
{
  /* panel (or editor) \t workspace (or editor type) \t scale \t ui_scale \t anchor \t
   * anchor_path \t matrices. */
  r_entry.is_editor = STRPREFIX(line, "editor\t");
  r_entry.is_bar = STRPREFIX(line, "bar\t");
  if (!r_entry.is_editor && !r_entry.is_bar && !STRPREFIX(line, "panel\t")) {
    return false;
  }
  const char *fields[6];
  int fields_len = 0;
  const char *str = line;
  fields[fields_len++] = str;
  while (fields_len < 6 && (str = strchr(str, '\t'))) {
    str++;
    fields[fields_len++] = str;
  }
  if (fields_len < 6) {
    return false;
  }
  auto field_copy = [&](const int index, char *dst, const size_t dst_maxncpy) {
    const char *start = fields[index];
    const char *end = strchr(start, '\t');
    const size_t len = end ? size_t(end - start) : strlen(start);
    BLI_strncpy(dst, start, std::min(len + 1, dst_maxncpy));
  };
  field_copy(1, r_entry.workspace, sizeof(r_entry.workspace));
  char number[32];
  field_copy(2, number, sizeof(number));
  r_entry.scale = clamp_f(float(atof(number)), ui_panel_scale_min, ui_panel_scale_max);
  field_copy(3, number, sizeof(number));
  r_entry.ui_scale = clamp_f(float(atof(number)), 0.5f, 4.0f);
  field_copy(4, number, sizeof(number));
  r_entry.anchor = clamp_i(atoi(number), XR_UI_PANEL_ANCHOR_ROOM, XR_UI_PANEL_ANCHOR_HAND);
  field_copy(5, r_entry.anchor_path, sizeof(r_entry.anchor_path));
  if (STREQ(r_entry.anchor_path, "-")) {
    r_entry.anchor_path[0] = '\0';
  }
  const char *mats = strchr(fields[5], '\t');
  if (!mats) {
    return false;
  }
  mats++;
  return wm_xr_ui_layout_read_mat(&mats, r_entry.mat_base) &&
         wm_xr_ui_layout_read_mat(&mats, r_entry.anchor_offset) &&
         wm_xr_ui_layout_read_mat(&mats, r_entry.anchor_mat_world);
}

/**
 * A window showing \a workspace that is not shown in VR yet, or a new window (a copy of
 * \a win_ctx) switched to the workspace.
 */
static wmWindow *wm_xr_ui_layout_window_ensure(bContext *C,
                                               wmWindowManager *wm,
                                               const wmXrUiPanelState &ui,
                                               wmWindow *win_ctx,
                                               WorkSpace *workspace)
{
  for (wmWindow &other : wm->windows) {
    if (WM_window_get_active_workspace(&other) == workspace &&
        wm_xr_ui_panel_index_of_window(ui, &other) == -1 && !other.parent)
    {
      return &other;
    }
  }
  if (!win_ctx) {
    return nullptr;
  }
  wmWindow *win = wm_window_copy_test(C, win_ctx, true, false);
  if (win) {
    WM_window_set_active_workspace(C, win, workspace);
  }
  return win;
}

/** Windows with another workspace can change the object mode, which frees the data of a stroke. */
static bool wm_xr_ui_layout_change_poll(bContext *C)
{
  if (!wm_xr_ui_panel_toggle_poll(C)) {
    return false;
  }
  if (wm_xr_tool_window_operator_running(CTX_wm_manager(C))) {
    CTX_wm_operator_poll_msg_set(C, "Finish the running tool first");
    return false;
  }
  return true;
}

static wmOperatorStatus wm_xr_ui_layout_load_exec(bContext *C, wmOperator *op)
{
  Main *bmain = CTX_data_main(C);
  wmWindowManager *wm = CTX_wm_manager(C);
  wmWindow *win_ctx = CTX_wm_window(C);
  if (!WM_xr_session_is_ready(&wm->xr)) {
    BKE_report(op->reports, RPT_ERROR, "Start a VR session first");
    return OPERATOR_CANCELLED;
  }
  wmXrSessionState *state = &wm->xr.runtime->session_state;
  wmXrUiPanelState &ui = state->ui_panel;

  char name[MAX_NAME];
  RNA_string_get(op->ptr, "name", name);
  const std::optional<std::string> filepath = wm_xr_ui_layout_filepath(name, false);
  FILE *fp = filepath ? BLI_fopen(filepath->c_str(), "r") : nullptr;
  if (!fp) {
    BKE_reportf(op->reports, RPT_ERROR, "VR layout \"%s\" not found", name);
    return OPERATOR_CANCELLED;
  }

  Vector<XrUiLayoutEntry> entries;
  char line[4096];
  while (fgets(line, sizeof(line), fp)) {
    line[strcspn(line, "\r\n")] = '\0';
    XrUiLayoutEntry entry = {};
    if (wm_xr_ui_layout_parse_line(line, entry) && entries.size() < XR_UI_PANELS_MAX) {
      entries.append(entry);
    }
  }
  fclose(fp);

  wm_xr_ui_panel_remove_all(wm, state);
  wm_xr_ui_bars_close_hidden(C, state);

  int loaded = 0, skipped = 0;
  for (const XrUiLayoutEntry &entry : entries) {
    wmWindow *win = nullptr;
    int index = -1;
    if (entry.is_bar) {
      index = wm_xr_ui_bar_from_identifier(C, state, op->reports, entry.workspace, entry.ui_scale);
      if (index != -1) {
        win = ui.panels[index].win;
      }
    }
    else if (entry.is_editor) {
      const int editor = wm_xr_editor_from_identifier(entry.workspace);
      win = (editor != -1) ? wm_xr_editor_window_ensure(C, state, editor) :
                             wm_xr_animation_window_from_identifier(C, state, entry.workspace);
    }
    else if (WorkSpace *workspace = static_cast<WorkSpace *>(
                 BLI_findstring(&bmain->workspaces, entry.workspace, offsetof(ID, name) + 2)))
    {
      win = wm_xr_ui_layout_window_ensure(C, wm, ui, win_ctx, workspace);
    }
    if (!win) {
      skipped++;
      continue;
    }
    if (index == -1) {
      index = wm_xr_ui_panel_add(state, win, entry.ui_scale);
    }
    if (index == -1) {
      skipped++;
      continue;
    }
    wmXrUiPanel &panel = ui.panels[index];
    panel.scale = entry.scale;
    panel.anchor = entry.anchor;
    STRNCPY(panel.anchor_path, entry.anchor_path);
    copy_m4_m4(panel.mat_base, entry.mat_base);
    copy_m4_m4(panel.anchor_offset, entry.anchor_offset);
    copy_m4_m4(panel.anchor_mat_world, entry.anchor_mat_world);
    if (panel.anchor == XR_UI_PANEL_ANCHOR_HAND && panel.anchor_path[0] == '\0') {
      panel.anchor = XR_UI_PANEL_ANCHOR_ROOM;
    }
    panel.is_placed = true;
    loaded++;
  }

  if (skipped) {
    BKE_reportf(op->reports,
                RPT_WARNING,
                "Loaded VR layout \"%s\": %d window(s), %d skipped (workspace missing)",
                name,
                loaded,
                skipped);
  }
  else {
    BKE_reportf(op->reports, RPT_INFO, "Loaded VR layout \"%s\": %d window(s)", name, loaded);
  }
  return OPERATOR_FINISHED;
}

static void wm_xr_ui_layout_name_prop(wmOperatorType *ot)
{
  rna::StructBuilder srna = ot->srna;
  srna.add_string("name")
      .maxlength(MAX_NAME)
      .label("Name")
      .description("Name of the VR window layout")
      .default_value("Default");
}

static void WM_OT_xr_ui_layout_save(wmOperatorType *ot)
{
  ot->name = "Save VR Window Layout";
  ot->idname = "WM_OT_xr_ui_layout_save";
  ot->description =
      "Save which windows are shown in VR, where and how large, under a name in the user "
      "configuration";
  ot->exec = wm_xr_ui_layout_save_exec;
  ot->poll = wm_xr_ui_panel_toggle_poll;
  wm_xr_ui_layout_name_prop(ot);
}

static void WM_OT_xr_ui_layout_load(wmOperatorType *ot)
{
  ot->name = "Load VR Window Layout";
  ot->idname = "WM_OT_xr_ui_layout_load";
  ot->description =
      "Show the windows of a saved VR layout at their saved places (windows are matched by "
      "workspace name, missing ones are opened)";
  ot->exec = wm_xr_ui_layout_load_exec;
  ot->poll = wm_xr_ui_layout_change_poll;
  wm_xr_ui_layout_name_prop(ot);
}

/**
 * Built-in VR layouts ("VR workspace templates"): windows of the default workspaces, placed
 * around the viewer so the scene in front stays free for direct editing. Workspaces missing in
 * the file are appended from the default startup file, like "Add Workspace > General" does.
 */
struct XrUiLayoutTemplateWindow {
  /** Name of a workspace of the default startup file. */
  const char *workspace;
  /** Degrees around the viewer, positive is to the left. */
  float yaw;
  /** Height of the panel center relative to the eyes. */
  float height;
  float distance;
  /** Physical panel size factor and interface scale of the window. */
  float scale;
  float ui_scale;
};

struct XrUiLayoutTemplate {
  /** For reports, the RNA enum of the operator has the UI names. */
  const char *label;
  Span<XrUiLayoutTemplateWindow> windows;
};

static const XrUiLayoutTemplateWindow ui_template_modeling[] = {
    {"Modeling", -40.0f, -0.15f, 0.8f, 1.2f, 1.5f},
};
static const XrUiLayoutTemplateWindow ui_template_sculpting[] = {
    {"Sculpting", -55.0f, -0.2f, 0.75f, 1.0f, 1.5f},
};
static const XrUiLayoutTemplateWindow ui_template_shading[] = {
    {"Shading", -35.0f, -0.05f, 0.9f, 1.4f, 1.4f},
    {"Layout", 50.0f, -0.2f, 0.75f, 0.9f, 1.5f},
};
static const XrUiLayoutTemplateWindow ui_template_animation[] = {
    {"Animation", 0.0f, -0.4f, 0.8f, 1.3f, 1.4f},
    {"Layout", 50.0f, -0.2f, 0.75f, 0.9f, 1.5f},
};
static const XrUiLayoutTemplateWindow ui_template_uv[] = {
    {"UV Editing", -35.0f, -0.1f, 0.85f, 1.3f, 1.5f},
};

/** Same order as the "template" enum of #WM_OT_xr_ui_layout_template. */
static const XrUiLayoutTemplate ui_layout_templates[] = {
    {"Modeling", ui_template_modeling},
    {"Sculpting", ui_template_sculpting},
    {"Shading", ui_template_shading},
    {"Animation", ui_template_animation},
    {"UV Editing", ui_template_uv},
};

/** Find a workspace by its (untranslated or translated) name, append it if missing. */
static WorkSpace *wm_xr_ui_layout_template_workspace_ensure(bContext *C, const char *name)
{
  Main *bmain = CTX_data_main(C);
  const char *name_translated = CTX_DATA_(BLT_I18NCONTEXT_ID_WORKSPACE, name);
  for (const char *candidate : {name, name_translated}) {
    if (WorkSpace *workspace = static_cast<WorkSpace *>(
            BLI_findstring(&bmain->workspaces, candidate, offsetof(ID, name) + 2)))
    {
      return workspace;
    }
  }

  WorkSpace *workspace = reinterpret_cast<WorkSpace *>(
      WM_file_append_datablock(bmain,
                               CTX_data_scene(C),
                               CTX_data_view_layer(C),
                               nullptr,
                               BLO_EMBEDDED_STARTUP_BLEND,
                               ID_WS,
                               name,
                               BLO_LIBLINK_APPEND_RECURSIVE));
  if (!workspace) {
    return nullptr;
  }
  if (BLT_translate_new_dataname()) {
    BKE_libblock_rename(*bmain, workspace->id, name_translated);
  }
  BLO_update_defaults_workspace(workspace, nullptr);
  return workspace;
}

static wmOperatorStatus wm_xr_ui_layout_template_exec(bContext *C, wmOperator *op)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  wmWindow *win_ctx = CTX_wm_window(C);
  if (!WM_xr_session_is_ready(&wm->xr)) {
    BKE_report(op->reports, RPT_ERROR, "Start a VR session first");
    return OPERATOR_CANCELLED;
  }
  wmXrSessionState *state = &wm->xr.runtime->session_state;
  wmXrUiPanelState &ui = state->ui_panel;

  const int template_index = RNA_enum_get(op->ptr, "template");
  if (template_index < 0 || template_index >= int(ARRAY_SIZE(ui_layout_templates))) {
    return OPERATOR_CANCELLED;
  }
  const XrUiLayoutTemplate &layout_template = ui_layout_templates[template_index];

  /* The bars stay where they are, templates only arrange windows. */
  for (int i = 0; i < XR_UI_WINDOWS_MAX; i++) {
    if (ui.panels[i].win) {
      wm_xr_ui_panel_remove(wm, state, i);
    }
  }

  int loaded = 0, skipped = 0;
  for (const XrUiLayoutTemplateWindow &entry : layout_template.windows) {
    WorkSpace *workspace = wm_xr_ui_layout_template_workspace_ensure(C, entry.workspace);
    wmWindow *win = workspace ? wm_xr_ui_layout_window_ensure(C, wm, ui, win_ctx, workspace) :
                                nullptr;
    const int index = win ? wm_xr_ui_panel_add(state, win, entry.ui_scale) : -1;
    if (index == -1) {
      skipped++;
      continue;
    }
    /* Placed around the viewer on the next update, once the viewer pose is known. */
    wmXrUiPanel &panel = ui.panels[index];
    panel.scale = entry.scale;
    panel.has_placement = true;
    panel.placement_yaw = entry.yaw;
    panel.placement_height = entry.height;
    panel.placement_distance = entry.distance;
    loaded++;
  }

  if (skipped) {
    BKE_reportf(op->reports,
                RPT_WARNING,
                "VR layout template \"%s\": %d window(s), %d failed",
                layout_template.label,
                loaded,
                skipped);
  }
  return OPERATOR_FINISHED;
}

static void WM_OT_xr_ui_layout_template(wmOperatorType *ot)
{
  ot->name = "Load VR Layout Template";
  ot->idname = "WM_OT_xr_ui_layout_template";
  ot->description =
      "Show a ready-made arrangement of windows in VR (missing workspaces are added to the "
      "file)";
  ot->exec = wm_xr_ui_layout_template_exec;
  ot->poll = wm_xr_ui_layout_change_poll;
  ot->flag = OPTYPE_REGISTER;

  /* Same order as #ui_layout_templates. */
  static const EnumPropertyItem templates[] = {
      {0,
       "MODELING",
       0,
       "Modeling",
       "Modeling workspace to the right, the scene in front stays free for direct editing"},
      {1, "SCULPTING", 0, "Sculpting", "Sculpting workspace to the right, out of the way"},
      {2,
       "SHADING",
       0,
       "Shading",
       "Large Shading workspace (shader editor, material preview) to the right, Layout to the "
       "left"},
      {3,
       "ANIMATION",
       0,
       "Animation",
       "Animation workspace (dope sheet, timeline) low in front, Layout to the left"},
      {4, "UV", 0, "UV Editing", "UV Editing workspace to the right"},
  };
  static_assert(ARRAY_SIZE(templates) == ARRAY_SIZE(ui_layout_templates));
  rna::StructBuilder srna = ot->srna;
  srna.add_enum("template")
      .label("Template")
      .description("Arrangement of windows to show in VR")
      .items(templates)
      .default_value(0);
}

/** \} */

static void WM_OT_xr_ui_radial_stick(wmOperatorType *ot)
{
  ot->name = "VR Radial Menu Stick";
  ot->idname = ui_radial_stick_ot_idname;
  ot->description =
      "Choose items of the open VR radial menu with the thumbstick: push it towards an item, "
      "let it go back to the center (or click it) to activate the item";
  wm_xr_ui_action_ot_init(ot);
}

static void WM_OT_xr_ui_radial(wmOperatorType *ot)
{
  ot->name = "VR Radial Menu";
  ot->idname = ui_radial_ot_idname;
  ot->description =
      "Open the VR radial menu in front of the controller (add objects, tool, axes, snapping, "
      "undo); release over an item or click it with the trigger";
  wm_xr_ui_action_ot_init(ot);
}

void wm_xr_ui_panel_operatortypes_register()
{
  WM_operatortype_append(WM_OT_xr_ui_panel_toggle);
  WM_operatortype_append(WM_OT_xr_ui_click);
  WM_operatortype_append(WM_OT_xr_ui_context);
  WM_operatortype_append(WM_OT_xr_ui_grab);
  WM_operatortype_append(WM_OT_xr_ui_scroll);
  WM_operatortype_append(WM_OT_xr_ui_radial);
  WM_operatortype_append(WM_OT_xr_ui_radial_stick);
  WM_operatortype_append(WM_OT_xr_ui_bar);
  WM_operatortype_append(WM_OT_xr_ui_layout_save);
  WM_operatortype_append(WM_OT_xr_ui_layout_load);
  WM_operatortype_append(WM_OT_xr_ui_layout_template);
}

/** \} */

}  // namespace blender
