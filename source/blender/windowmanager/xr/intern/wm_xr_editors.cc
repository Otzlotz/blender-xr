/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Editors (experimental)
 *
 * Opens Blender's editors from inside VR ("Windows" radial menu): each one is a regular window
 * with a single area, shown as a panel (see `wm_xr_ui_panel.cc`). The windows are temporary ones,
 * so they are not saved in the file and don't change the workspaces. They are closed when the VR
 * session ends.
 */

#include "BLI_listbase.hh"
#include "BLI_rect.hh"
#include "BLI_string.hh"

#include "BKE_context.hh"
#include "BKE_wm_runtime.hh"

#include "DNA_screen_types.h"
#include "DNA_space_types.h"
#include "DNA_windowmanager_types.h"

#include "RNA_access.hh"
#include "RNA_prototypes.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "wm_window.hh"
#include "wm_xr.hh"
#include "wm_xr_intern.hh"

namespace blender {

/** Interface scale of the windows while shown in VR. */
static constexpr float editor_ui_scale = 1.5f;

struct XrEditor {
  /** Name in the radial menu. */
  const char *label;
  /** Identifier of the `ui_type` of the area. */
  const char *identifier;
  int space_type;
  /** Window size in pixels. */
  int size[2];
  /** Physical size factor of the panel. */
  float panel_scale;
  /** Frame the content when the editor opens. */
  bool use_view_all;
};

/** In the order of the menu, the most used ones first. */
static const XrEditor xr_editors[] = {
    {"Properties", "PROPERTIES", SPACE_PROPERTIES, {620, 900}, 1.0f, false},
    {"Outliner", "OUTLINER", SPACE_OUTLINER, {620, 800}, 1.0f, false},
    {"Shader Nodes", "ShaderNodeTree", SPACE_NODE, {1200, 800}, 1.1f, true},
    {"Geometry Nodes", "GeometryNodeTree", SPACE_NODE, {1200, 800}, 1.1f, true},
    {"UV Editor", "UV", SPACE_IMAGE, {900, 800}, 1.0f, true},
    {"Asset Browser", "ASSETS", SPACE_FILE, {1100, 750}, 1.0f, false},
    {"Image Editor", "IMAGE_EDITOR", SPACE_IMAGE, {1000, 800}, 1.0f, true},
    {"Compositor", "CompositorNodeTree", SPACE_NODE, {1200, 800}, 1.1f, true},
    {"Dope Sheet", "DOPESHEET", SPACE_ACTION, {1200, 700}, 1.1f, true},
    {"Graph Editor", "FCURVES", SPACE_GRAPH, {1200, 700}, 1.1f, true},
    {"NLA Editor", "NLA_EDITOR", SPACE_NLA, {1200, 700}, 1.1f, true},
    {"Spreadsheet", "SPREADSHEET", SPACE_SPREADSHEET, {1000, 700}, 1.0f, false},
};
static_assert(ARRAY_SIZE(xr_editors) <= XR_UI_EDITORS_MAX);

/* -------------------------------------------------------------------- */
/** \name List of Editors
 * \{ */

int wm_xr_editor_count()
{
  return int(ARRAY_SIZE(xr_editors));
}

const char *wm_xr_editor_label(const int index)
{
  return xr_editors[index].label;
}

const char *wm_xr_editor_identifier(const int index)
{
  return xr_editors[index].identifier;
}

bool wm_xr_editor_use_view_all(const int index)
{
  return xr_editors[index].use_view_all;
}

float wm_xr_editor_panel_scale(const int index)
{
  return xr_editors[index].panel_scale;
}

int wm_xr_editor_from_identifier(const char *identifier)
{
  for (int i = 0; i < wm_xr_editor_count(); i++) {
    if (STREQ(xr_editors[i].identifier, identifier)) {
      return i;
    }
  }
  return -1;
}

int wm_xr_editor_from_window(const wmXrUiPanelState &ui, const wmWindow *win)
{
  if (win) {
    for (int i = 0; i < wm_xr_editor_count(); i++) {
      if (ui.editors[i] == win) {
        return i;
      }
    }
  }
  return -1;
}

bool wm_xr_editor_is_shown(const wmXrUiPanelState &ui, const int index)
{
  const wmWindow *win = ui.editors[index];
  if (!win) {
    return false;
  }
  for (const wmXrUiPanel &panel : ui.panels) {
    if (panel.win == win) {
      return true;
    }
  }
  return false;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Windows
 * \{ */

void wm_xr_editors_validate(const wmWindowManager *wm, wmXrUiPanelState &ui)
{
  for (wmWindow *&win : ui.editors) {
    if (win && BLI_findindex(&wm->windows, win) == -1) {
      win = nullptr;
    }
  }
}

bool wm_xr_editor_window_is_used(const wmWindowManager *wm, const wmWindow *win)
{
  return wm->xr.runtime &&
         wm_xr_editor_from_window(wm->xr.runtime->session_state.ui_panel, win) != -1;
}

wmWindow *wm_xr_editor_window_ensure(bContext *C, wmXrSessionState *state, const int index)
{
  wmXrUiPanelState &ui = state->ui_panel;
  if (index < 0 || index >= wm_xr_editor_count()) {
    return nullptr;
  }
  wm_xr_editors_validate(CTX_wm_manager(C), ui);
  if (ui.editors[index]) {
    return ui.editors[index];
  }
  const XrEditor &editor = xr_editors[index];

  wmWindow *win_prev = CTX_wm_window(C);
  ScrArea *area_prev = CTX_wm_area(C);
  ARegion *region_prev = CTX_wm_region(C);
  if (!win_prev) {
    return nullptr;
  }

  const rcti rect = {0, editor.size[0], 0, editor.size[1]};
  wmWindow *win = WM_window_open(C,
                                 editor.label,
                                 &rect,
                                 editor.space_type,
                                 false,
                                 false,
                                 true,
                                 WIN_ALIGN_PARENT_CENTER,
                                 nullptr,
                                 nullptr);
  if (win) {
    bScreen *screen = WM_window_get_active_screen(win);
    if (ScrArea *area = screen ? screen->areabase.first() : nullptr) {
      /* Same as choosing the editor in the header of the area. */
      CTX_wm_window_set(C, win);
      CTX_wm_area_set(C, area);
      PointerRNA ptr = RNA_pointer_create_discrete(&screen->id, RNA_Area, area);
      PropertyRNA *prop = RNA_struct_find_property(&ptr, "ui_type");
      RNA_enum_set_identifier(C, &ptr, "ui_type", editor.identifier);
      RNA_property_update(C, &ptr, prop);
    }
    ui.editors[index] = win;
  }

  /* #WM_window_open makes the new window active in the context. */
  CTX_wm_window_set(C, win_prev);
  CTX_wm_area_set(C, area_prev);
  CTX_wm_region_set(C, region_prev);
  return win;
}

/** Close a window, keeping the context if it is a different window. */
static void wm_xr_editor_window_close(bContext *C, wmWindowManager *wm, wmWindow *win)
{
  wmWindow *win_prev = CTX_wm_window(C);
  ScrArea *area_prev = CTX_wm_area(C);
  ARegion *region_prev = CTX_wm_region(C);
  wm_window_close(C, wm, win);
  if (win_prev && BLI_findindex(&wm->windows, win_prev) != -1) {
    CTX_wm_window_set(C, win_prev);
    CTX_wm_area_set(C, area_prev);
    CTX_wm_region_set(C, region_prev);
  }
}

void wm_xr_editor_toggle(bContext *C, wmXrSessionState *state, const int index)
{
  wmXrUiPanelState &ui = state->ui_panel;
  if (index < 0 || index >= wm_xr_editor_count()) {
    return;
  }
  wmWindowManager *wm = CTX_wm_manager(C);
  wm_xr_editors_validate(wm, ui);

  if (wm_xr_editor_is_shown(ui, index) && !ui.panels_hidden) {
    wmWindow *win = ui.editors[index];
    wm_xr_ui_panel_window_hide(wm, state, win);
    ui.editors[index] = nullptr;
    wm_xr_editor_window_close(C, wm, win);
    return;
  }

  wmWindow *win = wm_xr_editor_window_ensure(C, state, index);
  if (!win) {
    WM_global_report(RPT_ERROR, "Could not open the editor");
    return;
  }
  const int panel_index = wm_xr_ui_panel_window_show(state, win, editor_ui_scale);
  if (panel_index == -1) {
    /* Don't leave a window behind that is only visible on the desktop. */
    ui.editors[index] = nullptr;
    wm_xr_editor_window_close(C, wm, win);
    WM_global_reportf(
        RPT_ERROR, "At most %d windows can be shown in VR, close one first", XR_UI_PANELS_MAX);
    return;
  }
  ui.panels_hidden = false;
  wmXrUiPanel &panel = ui.panels[panel_index];
  if (!panel.is_placed) {
    panel.scale = xr_editors[index].panel_scale;
    panel.view_all_pending = xr_editors[index].use_view_all;
  }
}

void wm_xr_editors_close(bContext *C, wmWindowManager *wm)
{
  if (!wm->xr.runtime) {
    return;
  }
  wmXrSessionState *state = &wm->xr.runtime->session_state;
  wmXrUiPanelState &ui = state->ui_panel;
  wm_xr_editors_validate(wm, ui);
  for (wmWindow *&win : ui.editors) {
    if (!win) {
      continue;
    }
    wmWindow *win_close = win;
    win = nullptr;
    wm_xr_ui_panel_window_hide(wm, state, win_close);
    wm_xr_editor_window_close(C, wm, win_close);
  }
}

/** \} */

}  // namespace blender
