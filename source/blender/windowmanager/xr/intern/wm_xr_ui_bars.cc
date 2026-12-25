/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Floating Bars (experimental)
 *
 * Small panels with a few settings that float in the room or are attached to a hand. Each one is
 * a temporary window with a Properties editor that shows a single panel of Blender (see
 * #bke::WindowRuntime::xr_panel_idname): either one of the ready-made bars, which the VR add-on
 * defines as regular Python panels, or any panel that was pulled out of a Properties editor.
 *
 * So everything that works in the Properties editor also works in a bar. The window is as high as
 * its contents. When that changes, the upper edge stays in place.
 */

#include <string>

#include "BLI_listbase.hh"
#include "BLI_math_base_c.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_rect.hh"
#include "BLI_string.hh"
#include "BLI_string_ref.hh"
#include "BLI_time.hh"

#include "BKE_context.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_report.hh"
#include "BKE_screen.hh"
#include "BKE_wm_runtime.hh"

#include "DNA_screen_types.h"
#include "DNA_space_types.h"
#include "DNA_windowmanager_types.h"

#include "ED_screen.hh"

#include "RNA_access.hh"
#include "RNA_builder.hh"
#include "RNA_enum_types.hh"

#include "UI_interface.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "wm.hh"
#include "wm_window.hh"
#include "wm_xr.hh"

#include "interface_intern.hh"
#include "wm_xr_intern.hh"

namespace blender {

/** Interface scale of the bars. */
static constexpr float bar_ui_scale = 1.5f;
/** Width of the windows in pixels, the height follows the contents. */
static constexpr int bar_width = 460;
static constexpr int bar_width_detached = 560;
static constexpr int bar_height_min = 48;
static constexpr int bar_height_max = 1000;
/** Shortest time between two changes of the window size (seconds). */
static constexpr double bar_resize_interval = 0.2;
/** The buttons of a bar stay for a moment after pointing at it (seconds). */
static constexpr double bar_toolbar_time = 0.6;
/** A panel follows the hand once it was pulled this far (meters). */
static constexpr float bar_detach_distance = 0.04f;
/** Let go of a bar this close to the other hand to attach it (meters). */
static constexpr float bar_attach_distance = 0.1f;

struct XrUiBar {
  /** Name in the menu. */
  const char *label;
  /** Identifier of the operator property. */
  const char *identifier;
  /** #PanelType::idname, defined by the VR add-on. */
  const char *panel_idname;
  /** Place when it is opened, see #wmXrUiPanel::has_placement. */
  float yaw;
  float height;
};

static const XrUiBar ui_bars[] = {
    {"Tool", "TOOL", "VR_PT_bar_tool", 32.0f, -0.2f},
    {"Object", "OBJECT", "VR_PT_bar_object", -32.0f, -0.2f},
    {"Scene", "SCENE", "VR_PT_bar_scene", 68.0f, -0.2f},
    {"Quick Favorites", "FAVORITES", "VR_PT_bar_favorites", -68.0f, -0.2f},
};
static constexpr float bar_placement_distance = 0.5f;

/** Separates the parts of the identifier in a VR layout. */
static constexpr char bar_identifier_separator = '\x1f';

/* -------------------------------------------------------------------- */
/** \name Utilities
 * \{ */

int wm_xr_ui_bar_count()
{
  return int(ARRAY_SIZE(ui_bars));
}

const char *wm_xr_ui_bar_label(const int index)
{
  return ui_bars[index].label;
}

bool wm_xr_ui_bar_window_is_bar(const wmWindow *win)
{
  return win && win->runtime && !win->runtime->xr_panel_idname.empty();
}

static bool wm_xr_ui_bar_window_is_valid(const wmWindowManager *wm, const wmWindow *win)
{
  return win && BLI_findindex(&wm->windows, win) != -1;
}

static ScrArea *wm_xr_ui_bar_area_get(const wmWindow *win)
{
  const bScreen *screen = WM_window_get_active_screen(win);
  ScrArea *area = screen ? screen->areabase.first() : nullptr;
  return (area && area->spacetype == SPACE_PROPERTIES) ? area : nullptr;
}

static bool wm_xr_ui_bar_is_shown_in_panel(const wmXrUiPanelState &ui, const wmWindow *win)
{
  for (const wmXrUiPanel &panel : ui.panels) {
    if (panel.win == win) {
      return true;
    }
  }
  return false;
}

static wmWindow *wm_xr_ui_bar_find(const wmWindowManager *wm,
                                   const wmXrUiPanelState &ui,
                                   const int index)
{
  for (wmWindow *win : ui.bar_windows) {
    if (wm_xr_ui_bar_window_is_valid(wm, win) && wm_xr_ui_bar_window_is_bar(win) &&
        win->runtime->xr_panel_idname == ui_bars[index].panel_idname)
    {
      return win;
    }
  }
  return nullptr;
}

bool wm_xr_ui_bar_is_shown(const wmWindowManager *wm, const wmXrUiPanelState &ui, const int index)
{
  const wmWindow *win = wm_xr_ui_bar_find(wm, ui, index);
  return win && wm_xr_ui_bar_is_shown_in_panel(ui, win);
}

static wmXrController *wm_xr_ui_bar_controller_find(wmXrSessionState *state, const char *path)
{
  for (wmXrController &controller : state->controllers) {
    if (STREQ(controller.subaction_path, path)) {
      return &controller;
    }
  }
  return nullptr;
}

static void wm_xr_ui_bar_aim_mat(const wmXrController &controller, float r_mat[4][4])
{
  copy_m4_m4(r_mat, controller.aim_mat_base);
  normalize_m4(r_mat);
}

/** Move a bar along its height, whatever it is attached to. */
static void wm_xr_ui_bar_shift(wmXrUiPanel &panel, const float distance)
{
  for (float(*mat)[4] :
       {panel.mat_base, panel.grab_offset, panel.anchor_offset, panel.anchor_mat_world})
  {
    madd_v3_v3fl(mat[3], mat[1], distance);
  }
}

/** Distance between a point (base space) and the bar. */
static float wm_xr_ui_bar_distance(const wmXrUiPanel &panel, const float co[3])
{
  float imat[4][4], local[3], closest[3];
  invert_m4_m4(imat, panel.mat_base);
  mul_v3_m4v3(local, imat, co);
  closest[0] = clamp_f(local[0], -panel.size[0] * 0.5f, panel.size[0] * 0.5f);
  closest[1] = clamp_f(local[1], -panel.size[1] * 0.5f, panel.size[1] * 0.5f);
  closest[2] = 0.0f;
  return len_v3v3(local, closest);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Windows
 * \{ */

/** Close a window, keeping the context if it is a different window. */
static void wm_xr_ui_bar_window_close(bContext *C, wmWindowManager *wm, wmWindow *win)
{
  wmWindow *win_prev = CTX_wm_window(C);
  ScrArea *area_prev = CTX_wm_area(C);
  ARegion *region_prev = CTX_wm_region(C);
  wm_window_close(C, wm, win);
  if (wm_xr_ui_bar_window_is_valid(wm, win_prev)) {
    CTX_wm_window_set(C, win_prev);
    CTX_wm_area_set(C, area_prev);
    CTX_wm_region_set(C, region_prev);
  }
}

void wm_xr_ui_bars_close_hidden(bContext *C, wmXrSessionState *state)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  wmXrUiPanelState &ui = state->ui_panel;
  for (wmWindow *&win : ui.bar_windows) {
    if (!win || wm_xr_ui_bar_is_shown_in_panel(ui, win)) {
      continue;
    }
    wmWindow *win_close = win;
    win = nullptr;
    if (wm_xr_ui_bar_window_is_valid(wm, win_close) && wm_xr_ui_bar_window_is_bar(win_close)) {
      wm_xr_ui_bar_window_close(C, wm, win_close);
    }
  }
}

void wm_xr_ui_bars_close(bContext *C, wmWindowManager *wm)
{
  wmXrSessionState *state = &wm->xr.runtime->session_state;
  for (wmWindow *win : state->ui_panel.bar_windows) {
    if (wm_xr_ui_bar_window_is_valid(wm, win)) {
      wm_xr_ui_panel_window_hide(wm, state, win);
    }
  }
  wm_xr_ui_bars_close_hidden(C, state);
}

/** What a bar shows. */
struct XrUiBarContent {
  std::string panel_idname;
  /** Name of the modifier, constraint, ... */
  std::string item;
  eSpaceButtons_Context tab = BCONTEXT_SCENE;
  /** Data-block to show instead of the active one. */
  ID *pin_id = nullptr;
};

/** Open the window of a bar and show it in VR. \return The index of its panel or -1. */
static int wm_xr_ui_bar_open(bContext *C,
                             wmXrSessionState *state,
                             ReportList *reports,
                             const XrUiBarContent &content,
                             const char *title,
                             const int width,
                             const float ui_scale)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  wmXrUiPanelState &ui = state->ui_panel;

  wm_xr_ui_bars_close_hidden(C, state);
  wmWindow **slot = nullptr;
  for (wmWindow *&win : ui.bar_windows) {
    if (!win) {
      slot = &win;
      break;
    }
  }
  if (!slot) {
    BKE_reportf(reports, RPT_ERROR, "At most %d bars can be shown in VR", XR_UI_BARS_MAX);
    return -1;
  }

  const int size[2] = {width, 200};
  wmWindow *win = wm_xr_window_open(C, title, size, SPACE_PROPERTIES, 0);
  if (!win) {
    BKE_report(reports, RPT_ERROR, "Could not open the bar");
    return -1;
  }
  win->runtime->xr_panel_idname = content.panel_idname;
  win->runtime->xr_panel_item = content.item;
  win->runtime->xr_panel_open = true;
  *slot = win;

  if (ScrArea *area = wm_xr_ui_bar_area_get(win)) {
    SpaceProperties *sbuts = area->spacedata.first_as<SpaceProperties>();
    sbuts->mainb = sbuts->mainbuser = content.tab;
    if (content.pin_id) {
      sbuts->pinid = content.pin_id;
      sbuts->flag |= SB_PIN_CONTEXT;
    }
    wmWindow *win_prev = CTX_wm_window(C);
    ScrArea *area_prev = CTX_wm_area(C);
    ARegion *region_prev = CTX_wm_region(C);
    CTX_wm_window_set(C, win);
    CTX_wm_area_set(C, area);
    for (ARegion &region : area->regionbase) {
      if (region.regiontype != RGN_TYPE_WINDOW && !(region.flag & RGN_FLAG_HIDDEN)) {
        region.flag |= RGN_FLAG_HIDDEN;
        ED_region_visibility_change_update(C, area, &region);
      }
    }
    CTX_wm_window_set(C, win_prev);
    CTX_wm_area_set(C, area_prev);
    CTX_wm_region_set(C, region_prev);
  }

  const int index = wm_xr_ui_panel_window_show(state, win, ui_scale);
  if (index == -1) {
    wm_xr_ui_bars_close_hidden(C, state);
    BKE_reportf(reports, RPT_ERROR, "At most %d bars can be shown in VR", XR_UI_BARS_MAX);
  }
  UNUSED_VARS(wm);
  return index;
}

/** Show or hide one of the ready-made bars. */
static bool wm_xr_ui_bar_toggle(
    bContext *C, wmXrSessionState *state, ReportList *reports, const int index, const bool toggle)
{
  wmXrUiPanelState &ui = state->ui_panel;
  wmWindowManager *wm = CTX_wm_manager(C);
  const XrUiBar &bar = ui_bars[index];
  if (wm_xr_ui_bar_is_shown(wm, ui, index)) {
    if (toggle && !ui.panels_hidden) {
      wm_xr_ui_panel_window_hide(wm, state, wm_xr_ui_bar_find(wm, ui, index));
      wm_xr_ui_bars_close_hidden(C, state);
    }
    ui.panels_hidden = false;
    return true;
  }
  if (!WM_paneltype_find(bar.panel_idname, true)) {
    BKE_report(reports, RPT_ERROR, "The bars need the VR add-on");
    return false;
  }
  XrUiBarContent content;
  content.panel_idname = bar.panel_idname;
  const int panel_index = wm_xr_ui_bar_open(
      C, state, reports, content, bar.label, bar_width, bar_ui_scale);
  if (panel_index == -1) {
    return false;
  }
  wmXrUiPanel &panel = ui.panels[panel_index];
  panel.has_placement = true;
  panel.placement_yaw = bar.yaw;
  panel.placement_height = bar.height;
  panel.placement_distance = bar_placement_distance;
  return true;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Pull a Panel out of the Properties Editor
 * \{ */

static bool wm_xr_ui_bar_panel_header_test(const ARegion &region, const int xy[2], Panel *&r_panel)
{
  for (const ui::Block &block : region.runtime->uiblocks) {
    if (!block.panel || !block.panel->type || !block.active ||
        (block.panel->type->flag & PANEL_TYPE_NO_HEADER))
    {
      continue;
    }
    /* The header is above the block. */
    rctf header = block.rect;
    header.ymin = block.rect.ymax;
    header.ymax = block.rect.ymax + float(PNL_HEADER);
    rctf rect;
    ui::block_to_window_rctf(&region, &block, &rect, &header);
    if (BLI_rctf_isect_pt(&rect, float(xy[0]), float(xy[1]))) {
      r_panel = block.panel;
      return true;
    }
  }
  return false;
}

static bool wm_xr_ui_bar_panel_has_child(const Panel &panel, const Panel *child)
{
  for (const Panel &iter : panel.children) {
    if (&iter == child || wm_xr_ui_bar_panel_has_child(iter, child)) {
      return true;
    }
  }
  return false;
}

bool wm_xr_ui_bar_detach_begin(wmXrUiPanelState &ui,
                               const wmXrController &controller,
                               const float hit_base[3])
{
  const wmXrUiPanel &panel = ui.panels[controller.ui_panel_index];
  if (panel.is_bar || ui.detach.path[0] || ui.detach.is_open_pending ||
      !ELEM(controller.ui_ray_target, XR_UI_RAY_TARGET_WINDOW, XR_UI_RAY_TARGET_WINDOW_BUTTON))
  {
    return false;
  }
  const int xy[2] = {int(controller.ui_panel_uv[0] * float(panel.win_size[0])),
                     int(controller.ui_panel_uv[1] * float(panel.win_size[1]))};
  const bScreen *screen = WM_window_get_active_screen(panel.win);
  const ScrArea *area = screen ? BKE_screen_find_area_xy(screen, SPACE_PROPERTIES, xy) : nullptr;
  const ARegion *region = area ? ED_area_find_region_xy_visual(area, RGN_TYPE_WINDOW, xy) :
                                 nullptr;
  Panel *header_panel = nullptr;
  if (!region || !wm_xr_ui_bar_panel_header_test(*region, xy, header_panel)) {
    return false;
  }
  const Panel *top_panel = nullptr;
  for (const Panel &iter : region->panels) {
    if (&iter == header_panel || wm_xr_ui_bar_panel_has_child(iter, header_panel)) {
      top_panel = &iter;
      break;
    }
  }
  if (!top_panel || !top_panel->type) {
    return false;
  }

  wmXrUiDetach &detach = ui.detach;
  detach = {};
  STRNCPY(detach.path, controller.subaction_path);
  STRNCPY(detach.panel_idname, top_panel->type->idname);
  if (top_panel->type->flag & PANEL_TYPE_INSTANCED) {
    const PointerRNA *ptr = ui::panel_custom_data_get(top_panel);
    if (ptr && ptr->data) {
      char *name = RNA_struct_name_get_alloc(const_cast<PointerRNA *>(ptr), detach.item, nullptr);
      if (name && name != detach.item) {
        STRNCPY(detach.item, name);
        MEM_delete(name);
      }
    }
  }
  const SpaceProperties *sbuts = area->spacedata.first_as<SpaceProperties>();
  detach.tab = sbuts->mainb;
  detach.pin_id = (sbuts->flag & SB_PIN_CONTEXT) ? sbuts->pinid : nullptr;
  detach.scale = panel.scale;
  detach.ui_scale = panel.win->runtime->xr_ui_scale;

  /* The upper edge of the new bar is where the header was grabbed. */
  float aim_mat[4][4], aim_imat[4][4];
  copy_m4_m4(detach.mat, panel.mat_base);
  copy_v3_v3(detach.mat[3], hit_base);
  madd_v3_v3fl(detach.mat[3], panel.mat_base[1], 0.01f);
  copy_v3_v3(detach.start, detach.mat[3]);
  wm_xr_ui_bar_aim_mat(controller, aim_mat);
  invert_m4_m4(aim_imat, aim_mat);
  mul_m4_m4m4(detach.offset, aim_imat, detach.mat);
  return true;
}

bool wm_xr_ui_bar_detach_uses(const wmXrUiPanelState &ui, const char *subaction_path)
{
  return ui.detach.path[0] && STREQ(ui.detach.path, subaction_path);
}

void wm_xr_ui_bar_detach_end(wmXrUiPanelState &ui, const char *subaction_path)
{
  if (wm_xr_ui_bar_detach_uses(ui, subaction_path)) {
    /* If it was pulled far enough, it still opens where the hand let go. */
    ui.detach.path[0] = '\0';
  }
}

static void wm_xr_ui_bar_detach_update(wmXrSessionState *state)
{
  wmXrUiDetach &detach = state->ui_panel.detach;
  if (!detach.path[0]) {
    return;
  }
  const wmXrController *controller = wm_xr_ui_bar_controller_find(state, detach.path);
  if (!controller) {
    detach.path[0] = '\0';
    return;
  }
  if (!controller->aim_active) {
    return;
  }
  float aim_mat[4][4];
  wm_xr_ui_bar_aim_mat(*controller, aim_mat);
  mul_m4_m4m4(detach.mat, aim_mat, detach.offset);
  if (len_v3v3(detach.mat[3], detach.start) > bar_detach_distance) {
    detach.is_open_pending = true;
  }
}

/** Open the bar for the panel that was pulled out, in the hand that pulled it. */
static void wm_xr_ui_bar_detach_open(bContext *C, wmXrSessionState *state, ReportList *reports)
{
  wmXrUiPanelState &ui = state->ui_panel;
  const wmXrUiDetach detach = ui.detach;
  ui.detach = {};

  const PanelType *pt = WM_paneltype_find(detach.panel_idname, true);
  XrUiBarContent content;
  content.panel_idname = detach.panel_idname;
  content.item = detach.item;
  content.tab = eSpaceButtons_Context(detach.tab);
  /* It can be deleted since then. */
  if (detach.pin_id && BKE_id_is_in_main(CTX_data_main(C), detach.pin_id)) {
    content.pin_id = detach.pin_id;
  }
  const int index = wm_xr_ui_bar_open(C,
                                      state,
                                      reports,
                                      content,
                                      detach.item[0] ? detach.item : (pt ? pt->label : ""),
                                      bar_width_detached,
                                      detach.ui_scale);
  if (index == -1) {
    return;
  }
  wmXrUiPanel &panel = ui.panels[index];
  panel.scale = detach.scale;
  copy_m4_m4(panel.mat_base, detach.mat);
  copy_m4_m4(panel.grab_offset, detach.offset);
  STRNCPY(panel.grab_path, detach.path);
  panel.is_placed = true;
  if (detach.path[0]) {
    wm_xr_tools_haptic(&CTX_wm_manager(C)->xr, state, detach.path, XR_HAPTIC_GRAB);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Update
 * \{ */

/** Make the window as high as its contents. */
static void wm_xr_ui_bar_fit(wmXrUiPanel &panel)
{
  const ScrArea *area = wm_xr_ui_bar_area_get(panel.win);
  const ARegion *region = area ? BKE_area_find_region_type(area, RGN_TYPE_WINDOW) : nullptr;
  if (!region || panel.press_path[0] || region->v2d.tot.ymin >= 0.0f || region->winy <= 1) {
    return;
  }
  if (!region->runtime->uiblocks.first()) {
    /* Not drawn yet. */
    return;
  }
  const int border = max_ii(panel.win->sizey - region->winy, 0);
  const int height = clamp_i(
      int(ceilf(-region->v2d.tot.ymin)) + border, bar_height_min, bar_height_max);
  if (abs(height - panel.win->sizey) <= 2) {
    return;
  }
  const double time = BLI_time_now_seconds();
  if (time - panel.bar_resize_time < bar_resize_interval) {
    return;
  }
  panel.bar_resize_time = time;
  wm_window_set_size(panel.win, panel.win->sizex, height);
}

/** The hand a bar would be attached to when letting go of it, null if none is close. */
static const wmXrController *wm_xr_ui_bar_attach_find(const wmXrSessionState *state,
                                                      const wmXrUiPanel &panel,
                                                      const char *grab_path)
{
  for (const wmXrController &controller : state->controllers) {
    if (controller.grip_active && !STREQ(controller.subaction_path, grab_path) &&
        wm_xr_ui_bar_distance(panel, controller.grip_mat_base[3]) < bar_attach_distance)
    {
      return &controller;
    }
  }
  return nullptr;
}

void wm_xr_ui_bar_released(wmXrSessionState *state,
                           wmXrUiPanel &panel,
                           const wmXrController &controller)
{
  if (!panel.is_bar) {
    return;
  }
  panel.bar_attach_ready = false;
  if (const wmXrController *other = wm_xr_ui_bar_attach_find(
          state, panel, controller.subaction_path))
  {
    panel.anchor = XR_UI_PANEL_ANCHOR_HAND;
    STRNCPY(panel.anchor_path, other->subaction_path);
  }
  else if (panel.anchor == XR_UI_PANEL_ANCHOR_HAND) {
    panel.anchor = XR_UI_PANEL_ANCHOR_ROOM;
    panel.anchor_path[0] = '\0';
  }
}

void wm_xr_ui_bars_update(wmWindowManager *wm, wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;

  bool has_hidden = false;
  for (wmWindow *&win : ui.bar_windows) {
    if (win && !(wm_xr_ui_bar_window_is_valid(wm, win) && wm_xr_ui_bar_window_is_bar(win))) {
      win = nullptr;
    }
    has_hidden |= win && !wm_xr_ui_bar_is_shown_in_panel(ui, win);
  }

  wm_xr_ui_bar_detach_update(state);

  bool has_pin_request = false;
  for (int i = 0; i < XR_UI_PANELS_MAX; i++) {
    wmXrUiPanel &panel = ui.panels[i];
    if (!panel.win || !panel.is_bar) {
      continue;
    }
    has_pin_request |= panel.bar_pin_request;

    wm_xr_ui_bar_fit(panel);
    if (panel.is_placed && panel.win_size[1] > 0 && panel.win_size[1] != panel.bar_height) {
      /* The upper edge stays. */
      wm_xr_ui_bar_shift(panel,
                         float(panel.bar_height - panel.win_size[1]) * 0.5f *
                             wm_xr_ui_panel_px_size_get(panel));
      panel.bar_height = panel.win_size[1];
    }

    const bool was_ready = panel.bar_attach_ready;
    panel.bar_attach_ready = panel.grab_path[0] &&
                             wm_xr_ui_bar_attach_find(state, panel, panel.grab_path) != nullptr;
    if (panel.bar_attach_ready && !was_ready) {
      wm_xr_tools_haptic(&wm->xr, state, panel.grab_path, XR_HAPTIC_SNAP);
    }

    bool is_used = panel.grab_path[0] || panel.resize_path[0] || ui.keyboard_panel == i;
    for (const wmXrController &controller : state->controllers) {
      is_used |= controller.ui_panel_index == i || controller.ui_press_surface == &panel.toolbar;
    }
    if (is_used) {
      panel.bar_used_time = BLI_time_now_seconds();
    }
  }

  if (has_hidden || ui.detach.is_open_pending || has_pin_request) {
    /* Windows can only be opened and closed with a context. */
    bool is_queued = false;
    for (int i = 0; i < state->tools.commands_len; i++) {
      is_queued |= state->tools.commands[i] == XR_UI_COMMAND_BARS_UPDATE;
    }
    if (!is_queued) {
      wm_xr_tools_command_add(state, XR_UI_COMMAND_BARS_UPDATE, nullptr);
    }
  }
}

bool wm_xr_ui_bar_toolbar_is_visible(const wmXrUiPanel &panel)
{
  return BLI_time_now_seconds() - panel.bar_used_time < bar_toolbar_time;
}

/** Keep showing the data-block, or follow the active one again. */
static void wm_xr_ui_bar_pin_toggle(bContext *C, wmXrUiPanel &panel)
{
  ScrArea *area = wm_xr_ui_bar_area_get(panel.win);
  ARegion *region = area ? BKE_area_find_region_type(area, RGN_TYPE_WINDOW) : nullptr;
  wmOperatorType *ot = WM_operatortype_find("BUTTONS_OT_toggle_pin", true);
  if (!region || !ot) {
    return;
  }
  wmWindow *win_prev = CTX_wm_window(C);
  ScrArea *area_prev = CTX_wm_area(C);
  ARegion *region_prev = CTX_wm_region(C);
  CTX_wm_window_set(C, panel.win);
  CTX_wm_area_set(C, area);
  CTX_wm_region_set(C, region);
  WM_operator_name_call_ptr(C, ot, wm::OpCallContext::ExecDefault, nullptr, nullptr);
  CTX_wm_window_set(C, win_prev);
  CTX_wm_area_set(C, area_prev);
  CTX_wm_region_set(C, region_prev);
}

bool wm_xr_ui_bar_is_detached(const wmXrUiPanel &panel)
{
  if (!panel.is_bar) {
    return false;
  }
  for (const XrUiBar &bar : ui_bars) {
    if (panel.win->runtime->xr_panel_idname == bar.panel_idname) {
      return false;
    }
  }
  return true;
}

bool wm_xr_ui_bar_is_pinned(const wmXrUiPanel &panel)
{
  const ScrArea *area = wm_xr_ui_bar_area_get(panel.win);
  return area && (area->spacedata.first_as<SpaceProperties>()->flag & SB_PIN_CONTEXT);
}

bool wm_xr_ui_bars_command_exec(bContext *C,
                                wmOperator *op,
                                wmXrSessionState *state,
                                const int command)
{
  if (command >= XR_UI_COMMAND_BAR_FIRST &&
      command < XR_UI_COMMAND_BAR_FIRST + wm_xr_ui_bar_count())
  {
    wm_xr_ui_bar_toggle(C, state, op->reports, command - XR_UI_COMMAND_BAR_FIRST, true);
    return true;
  }
  if (command != XR_UI_COMMAND_BARS_UPDATE) {
    return false;
  }
  for (wmXrUiPanel &panel : state->ui_panel.panels) {
    if (panel.win && panel.is_bar && panel.bar_pin_request) {
      panel.bar_pin_request = false;
      wm_xr_ui_bar_pin_toggle(C, panel);
    }
  }
  wm_xr_ui_bars_close_hidden(C, state);
  if (state->ui_panel.detach.is_open_pending) {
    wm_xr_ui_bar_detach_open(C, state, op->reports);
  }
  return true;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name VR Window Layouts
 * \{ */

std::string wm_xr_ui_bar_identifier_get(const wmXrUiPanel &panel)
{
  const ScrArea *area = wm_xr_ui_bar_area_get(panel.win);
  if (!area) {
    return "";
  }
  const SpaceProperties *sbuts = area->spacedata.first_as<SpaceProperties>();
  const ID *pin_id = (sbuts->flag & SB_PIN_CONTEXT) ? sbuts->pinid : nullptr;
  /* The tab that was chosen, not the one shown because e.g. there is no active object. */
  std::string result = panel.win->runtime->xr_panel_idname;
  result += bar_identifier_separator;
  result += std::to_string(int(sbuts->mainbuser));
  result += bar_identifier_separator;
  result += pin_id ? pin_id->name : "";
  result += bar_identifier_separator;
  result += panel.win->runtime->xr_panel_item;
  return result;
}

int wm_xr_ui_bar_from_identifier(bContext *C,
                                 wmXrSessionState *state,
                                 ReportList *reports,
                                 const char *identifier,
                                 const float ui_scale)
{
  std::string fields[4];
  int field = 0;
  for (const char *c = identifier; *c; c++) {
    if (*c == bar_identifier_separator && field < 3) {
      field++;
    }
    else {
      fields[field] += *c;
    }
  }
  const PanelType *pt = WM_paneltype_find(fields[0], true);
  if (!pt) {
    return -1;
  }
  XrUiBarContent content;
  content.panel_idname = fields[0];
  content.item = fields[3];
  const int tab = atoi(fields[1].c_str());
  if (tab >= 0 && tab < BCONTEXT_TOT) {
    content.tab = eSpaceButtons_Context(tab);
  }
  if (fields[2].size() > 2) {
    content.pin_id = BKE_libblock_find_name(
        CTX_data_main(C), GS(fields[2].c_str()), fields[2].c_str() + 2);
  }
  const char *title = pt->label;
  int width = bar_width_detached;
  for (const XrUiBar &bar : ui_bars) {
    if (fields[0] == bar.panel_idname) {
      title = bar.label;
      width = bar_width;
    }
  }
  return wm_xr_ui_bar_open(C, state, reports, content, title, width, ui_scale);
}

void wm_xr_ui_bar_origin_top(wmXrUiPanel &panel, const bool use_top)
{
  const float half = float(panel.bar_height) * 0.5f * wm_xr_ui_panel_px_size_get(panel);
  wm_xr_ui_bar_shift(panel, use_top ? half : -half);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Operator
 * \{ */

static wmOperatorStatus wm_xr_ui_bar_exec(bContext *C, wmOperator *op)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  if (!WM_xr_session_is_ready(&wm->xr)) {
    BKE_report(op->reports, RPT_ERROR, "Start a VR session first");
    return OPERATOR_CANCELLED;
  }
  return wm_xr_ui_bar_toggle(C,
                             &wm->xr.runtime->session_state,
                             op->reports,
                             RNA_enum_get(op->ptr, "type"),
                             RNA_boolean_get(op->ptr, "toggle")) ?
             OPERATOR_FINISHED :
             OPERATOR_CANCELLED;
}

static bool wm_xr_ui_bar_poll(bContext *C)
{
  return CTX_wm_window(C) != nullptr;
}

void WM_OT_xr_ui_bar(wmOperatorType *ot)
{
  ot->name = "Toggle VR Bar";
  ot->idname = "WM_OT_xr_ui_bar";
  ot->description =
      "Show or hide a floating bar with the most used settings inside the running VR session. "
      "Move it by grabbing it, let go of it at the other hand to attach it there";

  ot->exec = wm_xr_ui_bar_exec;
  ot->poll = wm_xr_ui_bar_poll;

  /* Same order as #ui_bars. */
  static const EnumPropertyItem types[] = {
      {0, "TOOL", 0, "Tool", "Active tool or brush"},
      {1, "OBJECT", 0, "Object", "Size, color and display of the active object"},
      {2, "SCENE", 0, "Scene", "Frame, light and view"},
      {3, "FAVORITES", 0, "Quick Favorites", "Everything added to the Quick Favorites menu"},
  };
  static_assert(ARRAY_SIZE(types) == ARRAY_SIZE(ui_bars));
  rna::StructBuilder srna = ot->srna;
  srna.add_enum("type").label("Type").description("Bar to show").items(types).default_value(0);
  srna.add_bool("toggle")
      .label("Toggle")
      .description("Hide the bar if it is shown already")
      .default_value(true);
}

/** \} */

}  // namespace blender
