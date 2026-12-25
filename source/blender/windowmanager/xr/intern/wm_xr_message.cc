/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Messages (experimental)
 *
 * What the desktop shows in the status bar and the header of the 3D viewport, for VR: reports
 * (errors, warnings, "Saved ..."), the values and keys of a running operator, and what a dragged
 * item does where it is dropped. Shown above the window the controller points at, otherwise above
 * the hand that was used last.
 */

#include <string>

#include "BLI_listbase.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_rect.hh"
#include "BLI_string.hh"
#include "BLI_string_ref.hh"
#include "BLI_string_utf8.hh"
#include "BLI_vector.hh"

#include "BLF_api.hh"

#include "BKE_report.hh"
#include "BKE_screen.hh"
#include "BKE_wm_runtime.hh"
#include "BKE_workspace.hh"

#include "BLT_translation.hh"

#include "DNA_screen_types.h"
#include "DNA_windowmanager_types.h"
#include "DNA_workspace_types.h"

#include "UI_resources.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "wm_xr_intern.hh"

namespace blender {

static constexpr int message_line_height = 30;
/** Width at which lines are wrapped (pixels). */
static constexpr int message_width_max = 720;
static constexpr int message_padding = 14;
static constexpr int message_lines_max = 6;
/** Base space units per pixel above a hand. */
static constexpr float message_hand_px_size = 0.00032f;
/** Distance above the hand and the radial menu (base space units). */
static constexpr float message_hand_offset = 0.09f;
static constexpr float message_gap = 0.015f;

/* -------------------------------------------------------------------- */
/** \name Contents
 * \{ */

struct XrMessageLine {
  std::string text;
  /** #eXrUiButtonFlag. */
  int flag = 0;
};

/** What to press in VR for an icon of the status bar, empty if there is nothing to say. */
static std::string wm_xr_message_icon_label(const int icon)
{
  switch (icon) {
    case ICON_MOUSE_LMB:
    case ICON_MOUSE_LMB_DRAG:
    case ICON_MOUSE_LMB_2X:
      return "Trigger";
    case ICON_MOUSE_RMB:
    case ICON_MOUSE_RMB_DRAG:
      return "B/Y";
    case ICON_MOUSE_MMB_SCROLL:
      return "Stick";
    case ICON_EVENT_SHIFT:
      return "Shift";
    case ICON_EVENT_CTRL:
      return "Ctrl";
    case ICON_EVENT_ALT:
      return "Alt";
    case ICON_EVENT_ESC:
      return "Esc";
    case ICON_EVENT_TAB:
      return "Tab";
    case ICON_EVENT_RETURN:
      return "Enter";
    case ICON_EVENT_SPACEKEY:
      return "Space";
    case ICON_EVENT_BACKSPACE:
      return "Back";
    default:
      break;
  }
  if (icon >= ICON_EVENT_A && icon <= ICON_EVENT_Z) {
    return std::string(1, char('A' + (icon - ICON_EVENT_A)));
  }
  if (icon >= ICON_EVENT_ZEROKEY && icon <= ICON_EVENT_NINEKEY) {
    return std::string(1, char('0' + (icon - ICON_EVENT_ZEROKEY)));
  }
  return "";
}

/** The status bar of a workspace as text, e.g. "Trigger Confirm  B/Y Cancel". */
static std::string wm_xr_message_status_text(const WorkSpace *workspace)
{
  std::string text;
  if (!workspace || !workspace->runtime) {
    return text;
  }
  auto append = [&](const StringRef part) {
    if (part.is_empty()) {
      return;
    }
    if (!text.empty() && text.back() != ' ') {
      text += ' ';
    }
    text += part;
  };
  for (const bke::WorkSpaceStatusItem &item : workspace->runtime->status) {
    if (item.space_factor >= 0.5f) {
      /* Between two hints. */
      append(" ");
      continue;
    }
    append(wm_xr_message_icon_label(item.icon));
    append(item.text);
  }
  return StringRef(text).trim();
}

/** Text that a running operator shows in the headers of the window (e.g. "D: 0.5 m"). */
static std::string wm_xr_message_header_text(const wmWindow *win)
{
  const bScreen *screen = WM_window_get_active_screen(win);
  if (!screen) {
    return "";
  }
  for (const ScrArea &area : screen->areabase) {
    for (const ARegion &region : area.regionbase) {
      if (region.runtime->headerstr && region.runtime->headerstr[0]) {
        return region.runtime->headerstr;
      }
    }
  }
  return "";
}

static void wm_xr_message_lines_add(Vector<XrMessageLine> &lines,
                                    const StringRef text,
                                    const int flag = 0)
{
  if (text.is_empty()) {
    return;
  }
  BLFStyle style = BLF_default_style();
  style.size = wm_xr_ui_surface_text_size;
  for (const StringRef line : BLF_string_wrap(style, text, message_width_max)) {
    if (lines.size() == message_lines_max) {
      lines.last().text += " ...";
      return;
    }
    lines.append({std::string(line.trim()), flag});
  }
}

/** The last report, as long as the desktop shows it. */
static void wm_xr_message_report_add(const wmWindowManager *wm, Vector<XrMessageLine> &lines)
{
  ReportList &reports = wm->runtime->reports;
  const Report *report = reports.reporttimer ? BKE_reports_last_displayable(&reports) : nullptr;
  if (!report || !report->message) {
    return;
  }
  wm_xr_message_lines_add(lines,
                          report->message,
                          (report->type & RPT_ERROR_ALL) ? XR_UI_BUTTON_ERROR :
                          (report->type & RPT_WARNING)   ? XR_UI_BUTTON_WARNING :
                                                           XR_UI_BUTTON_INFO);
}

/** What is dragged, and what happens when it is dropped into the scene. */
static void wm_xr_message_drag_add(const wmWindowManager *wm, Vector<XrMessageLine> &lines)
{
  wmDrag *drag = wm->runtime->drags.first();
  if (!drag) {
    return;
  }
  wm_xr_message_lines_add(lines, WM_drag_get_item_name(drag));
  wm_xr_message_lines_add(lines,
                          drag->drop_state.disabled_info.value_or(drag->drop_state.tooltip));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Update
 * \{ */

/** The panel a controller points at, preferably the one of the hand that was used last. */
static const wmXrUiPanel *wm_xr_message_panel_find(const wmXrSessionState *state)
{
  const wmXrUiPanelState &ui = state->ui_panel;
  const wmXrUiPanel *result = nullptr;
  for (const wmXrController &controller : state->controllers) {
    if (!controller.ui_panel_hit || controller.ui_panel_index == -1) {
      continue;
    }
    const wmXrUiPanel &panel = ui.panels[controller.ui_panel_index];
    if (!panel.win || !panel.is_placed || ui.panels_hidden) {
      continue;
    }
    if (!result || STREQ(controller.subaction_path, ui.message_path)) {
      result = &panel;
    }
  }
  return result;
}

static const wmXrController *wm_xr_message_hand_find(const wmXrSessionState *state)
{
  /* The value of a gizmo is shown where it is changed. */
  const wmXrGizmosState &gizmos = state->tool_window.gizmos;
  const char *path = gizmos.text[0] ? gizmos.path : state->ui_panel.message_path;
  const wmXrController *result = nullptr;
  for (const wmXrController &controller : state->controllers) {
    if (!controller.aim_active) {
      continue;
    }
    if (STREQ(controller.subaction_path, path)) {
      return &controller;
    }
    if (!result || STREQ(controller.subaction_path, "/user/hand/right")) {
      result = &controller;
    }
  }
  return result;
}

static void wm_xr_message_surface_build(wmXrUiSurface &surface,
                                        const Span<XrMessageLine> lines,
                                        const float px_size)
{
  bool changed = surface.buttons_len != lines.size() || surface.px_size != px_size;
  for (int i = 0; !changed && i < lines.size(); i++) {
    const wmXrUiButton &button = surface.buttons[i];
    /* The label can be shorter than the line. */
    char label[sizeof(button.label)];
    STRNCPY_UTF8(label, lines[i].text.c_str());
    changed = !STREQ(button.label, label) || button.flag != (lines[i].flag | XR_UI_BUTTON_LABEL);
  }
  if (!changed) {
    return;
  }

  BLFStyle style = BLF_default_style();
  style.size = wm_xr_ui_surface_text_size;
  float width = 0.0f;
  for (const XrMessageLine &line : lines) {
    width = std::max(width, BLF_width(style, line.text));
  }
  const int size_x = int(width) + 2 * message_padding;
  wm_xr_ui_surface_reset(surface, size_x, message_line_height * int(lines.size()), px_size);
  for (const int i : lines.index_range()) {
    const int y = (int(lines.size()) - 1 - i) * message_line_height;
    const rcti rect = {0, size_x, y, y + message_line_height};
    wm_xr_ui_surface_button_add(
        surface, 0, rect, lines[i].text.c_str(), lines[i].flag | XR_UI_BUTTON_LABEL);
  }
}

void wm_xr_message_update(const wmWindowManager *wm, wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;
  const wmXrToolWindowState &tw = state->tool_window;
  const wmXrUiPanel *panel = wm_xr_message_panel_find(state);

  Vector<XrMessageLine> lines;
  wm_xr_message_report_add(wm, lines);
  if (ui.eyedropper_win) {
    wm_xr_message_lines_add(
        lines, wm_xr_message_status_text(WM_window_get_active_workspace(ui.eyedropper_win)));
  }
  else if (tw.drag_path[0]) {
    wm_xr_message_drag_add(wm, lines);
  }
  else if (panel) {
    if (wm_xr_ui_panel_window_modal_running(panel->win)) {
      wm_xr_message_lines_add(
          lines, wm_xr_message_status_text(WM_window_get_active_workspace(panel->win)));
    }
  }
  else if (tw.gizmos.text[0]) {
    wm_xr_message_lines_add(lines, tw.gizmos.text);
  }
  else if (state->tools.hand_tool_text[0]) {
    wm_xr_message_lines_add(lines, state->tools.hand_tool_text);
  }
  else if (tw.is_busy) {
    /* The window can be closed since the last update of the tool window. */
    if (const wmWindow *win = wm_xr_tool_window_get(wm, state)) {
      wm_xr_message_lines_add(lines, wm_xr_message_header_text(win));
      wm_xr_message_lines_add(lines,
                              wm_xr_message_status_text(WM_window_get_active_workspace(win)));
    }
  }

  if (lines.is_empty() && !panel && state->tools.hand_tools_supported &&
      state->tools.ctx_mode == CTX_MODE_OBJECT)
  {
    /* Grabbing objects does something else than usual, that has to be seen all the time. */
    wm_xr_message_lines_add(
        lines, wm_xr_affect_only_text(state->tools.menu), XR_UI_BUTTON_WARNING);
  }

  wmXrUiSurface &surface = ui.message;
  const wmXrController *hand = panel ? nullptr : wm_xr_message_hand_find(state);
  if (lines.is_empty() || !(panel || hand)) {
    surface.is_visible = false;
    return;
  }

  wm_xr_message_surface_build(
      surface, lines, panel ? wm_xr_ui_panel_px_size_get(*panel) : message_hand_px_size);
  const float half_height = float(surface.size_px[1]) * surface.px_size * 0.5f;

  if (panel) {
    float offset = panel->size[1] * 0.5f + message_gap * panel->scale + half_height;
    if (ui.info.is_visible && ui.info_panel != -1 && &ui.panels[ui.info_panel] == panel) {
      offset += float(ui.info.size_px[1]) * ui.info.px_size + message_gap * panel->scale;
    }
    copy_m4_m4(surface.mat_base, panel->mat_base);
    madd_v3_v3fl(surface.mat_base[3], panel->mat_base[1], offset);
  }
  else if (ui.radial.is_visible && STREQ(ui.radial_path, hand->subaction_path)) {
    copy_m4_m4(surface.mat_base, ui.radial.mat_base);
    madd_v3_v3fl(surface.mat_base[3],
                 surface.mat_base[1],
                 float(ui.radial.size_px[1]) * ui.radial.px_size * 0.5f + message_gap +
                     half_height);
  }
  else if (const wmXrUiSurface &hints = ui.hints[wm_xr_direct_hand_index(hand->subaction_path)];
           hints.is_visible)
  {
    copy_m4_m4(surface.mat_base, hints.mat_base);
    madd_v3_v3fl(surface.mat_base[3],
                 surface.mat_base[1],
                 float(hints.size_px[1]) * hints.px_size * 0.5f + message_gap + half_height);
  }
  else {
    float location[3];
    copy_v3_v3(location, hand->aim_mat_base[3]);
    /* Base space is Z-up. */
    location[2] += message_hand_offset + half_height;
    const float *target = state->is_view_data_set ? state->viewer_mat_base[3] :
                                                    hand->aim_mat_base[3];
    wm_xr_ui_mat_facing(location, target, hand->aim_mat_base[2], surface.mat_base);
  }
  surface.is_visible = true;
}

/** \} */

}  // namespace blender
