/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Button Hints (experimental)
 *
 * What the buttons of a controller do right now, shown above it when the user holds it upright and
 * looks at it. The texts depend on the mode and the tool in the hand. They describe the default
 * action maps of the VR add-on.
 */

#include "BLI_index_range.hh"
#include "BLI_listbase.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_rect.hh"
#include "BLI_string.hh"
#include "BLI_time.hh"

#include "BKE_context.hh"

#include "DNA_windowmanager_types.h"

#include "GPU_viewport.hh"

#include "wm_xr.hh"
#include "wm_xr_intern.hh"

namespace blender {

static constexpr int hints_width_px = 400;
static constexpr int hints_row_height_px = 30;
/** Where the text starts, right of the name of the button. */
static constexpr int hints_text_x_px = 130;
static constexpr float hints_px_size = 0.00032f;
/** The value of a running tool is larger, it is read while working. */
static constexpr int hints_value_width_px = 230;
static constexpr float hints_value_px_size = 0.0006f;
/** Distance (meters) of the lower edge above the grip pose. */
static constexpr float hints_offset = 0.09f;

/** Looking at the controller: distance to the head (meters) and angle to the view (cosine). */
static constexpr float hints_distance_max = 0.75f;
static constexpr float hints_view_show = 0.92f;
static constexpr float hints_view_hide = 0.85f;
/**
 * The controller has to be turned up: cosine between its ray and the view. While working it points
 * away from the viewer.
 */
static constexpr float hints_aim_show = 0.5f;
static constexpr float hints_aim_hide = 0.65f;
/** Time (seconds) to look at it first, so that the hints don't flash up while moving. */
static constexpr double hints_delay = 0.5;

struct XrHint {
  const char *button;
  const char *text;
};

/** Names of the buttons for undo and for the context menu. */
static void wm_xr_hints_button_names(const char *profile,
                                     const bool is_left,
                                     const char **r_undo,
                                     const char **r_context)
{
  if (strstr(profile, "oculus") || strstr(profile, "hp/") || strstr(profile, "cosmos") ||
      strstr(profile, "focus3"))
  {
    *r_undo = is_left ? "X" : "A";
    *r_context = is_left ? "Y" : "B";
  }
  else if (strstr(profile, "index_controller")) {
    *r_undo = "A";
    *r_context = "B";
  }
  else {
    *r_undo = "A / X";
    *r_context = "B / Y";
  }
}

static const char *wm_xr_hints_trigger_text(const wmXrSessionState *state,
                                            const char *subaction_path)
{
  const wmXrToolsState &tools = state->tools;
  if (tools.teleport_next) {
    return "Teleport";
  }
  if (wm_xr_brush_mode(state)) {
    const bool is_brush_hand = tools.brush_left_hand ==
                               (wm_xr_direct_hand_index(subaction_path) == 0);
    if (is_brush_hand) {
      return tools.ctx_mode == CTX_MODE_PAINT_GREASE_PENCIL ? "Draw" : "Use brush";
    }
    return "Smooth";
  }
  if (wm_xr_tools_trigger_uses_blender(state)) {
    return "Use tool";
  }
  if (wm_xr_direct_hand_is_empty(state, subaction_path)) {
    return "Tap: select, drag: move";
  }
  const int tool = tools.hand_tool[wm_xr_direct_hand_index(subaction_path)];
  if (wm_xr_motion_tool_is(tool)) {
    return wm_xr_motion_tool_hint(tool);
  }
  switch (eXrHandTool(tool)) {
    case XR_HAND_TOOL_BRUSH:
      return "Hold: paint selection";
    case XR_HAND_TOOL_CHISEL:
      return "Cut loop, drag: slide";
    case XR_HAND_TOOL_PULL:
      return "Tap: select, drag: extrude";
    case XR_HAND_TOOL_PLANE:
      return "Tap: select, drag: bevel";
    case XR_HAND_TOOL_STAMP:
      return "Tap: select, drag: inset";
    case XR_HAND_TOOL_MESH_SLIDE:
      return "Tap: select, drag: slide";
    case XR_HAND_TOOL_SHRINK_FATTEN:
      return "Tap: select, drag: fatten";
    case XR_HAND_TOOL_BISECT:
      return "Cut at the plane";
    case XR_HAND_TOOL_SPIN:
      return "Hold and turn: spin";
    case XR_HAND_TOOL_RIP:
      return "Tap: select, drag: rip";
    case XR_HAND_TOOL_KNIFE:
      return "Draw over faces: cut";
    case XR_HAND_TOOL_HAND:
      break;
  }
  return "";
}

static void wm_xr_hints_build(const wmXrSessionState *state,
                              const char *subaction_path,
                              const char *profile,
                              wmXrUiSurface &surface)
{
  const bool is_left = STREQ(subaction_path, "/user/hand/left");
  const char *undo, *context;
  wm_xr_hints_button_names(profile, is_left, &undo, &context);

  const bool is_drawing = state->tools.ctx_mode == CTX_MODE_PAINT_GREASE_PENCIL;
  const char *context_text = wm_xr_brush_mode(state) ? (is_drawing ? "Settings, hold: erase" :
                                                                     "Settings, hold: invert") :
                             wm_xr_tools_trigger_uses_blender(state) ?
                                                       "Right click" :
                                                       "Menu, hold: add to selection";
  const XrHint hints[] = {
      {"Trigger", wm_xr_hints_trigger_text(state, subaction_path)},
      {"Grip", "Move yourself, both: scale"},
      {"Stick", is_left ? "Fly" : "Up / down, turn"},
      {"Stick click", is_left ? "Tools" : "Main menu"},
      {undo, "Undo, hold: redo"},
      {context, context_text},
  };
  const int hints_len = int(ARRAY_SIZE(hints));

  /* Only redraw if something changed. */
  bool changed = surface.buttons_len != hints_len * 2;
  for (int i = 0; !changed && i < hints_len; i++) {
    changed = !STREQ(surface.buttons[i * 2].label, hints[i].button) ||
              !STREQ(surface.buttons[i * 2 + 1].label, hints[i].text);
  }
  if (!changed) {
    return;
  }
  wm_xr_ui_surface_reset(surface, hints_width_px, hints_row_height_px * hints_len, hints_px_size);
  for (int i = 0; i < hints_len; i++) {
    const int y = (hints_len - 1 - i) * hints_row_height_px;
    const rcti rect_button = {0, hints_text_x_px, y, y + hints_row_height_px};
    const rcti rect_text = {hints_text_x_px, hints_width_px, y, y + hints_row_height_px};
    wm_xr_ui_surface_button_add(surface, 0, rect_button, hints[i].button, XR_UI_BUTTON_LABEL);
    wm_xr_ui_surface_button_add(surface, 0, rect_text, hints[i].text, XR_UI_BUTTON_LABEL);
  }
}

/** Only one text, the value of a running tool (e.g. the current frame). */
static void wm_xr_hints_build_value(const char *text, wmXrUiSurface &surface)
{
  if (surface.buttons_len == 1 && STREQ(surface.buttons[0].label, text)) {
    return;
  }
  wm_xr_ui_surface_reset(surface, hints_value_width_px, hints_row_height_px, hints_value_px_size);
  const rcti rect = {0, hints_value_width_px, 0, hints_row_height_px};
  wm_xr_ui_surface_button_add(surface, 0, rect, text, XR_UI_BUTTON_LABEL);
}

/** Place it above the controller, facing the viewer. */
static void wm_xr_hints_show(const wmXrSessionState *state,
                             const wmXrController &controller,
                             wmXrUiSurface &surface)
{
  /* Base space is Z-up. */
  float location[3];
  copy_v3_v3(location, controller.grip_mat_base[3]);
  location[2] += hints_offset + float(surface.size_px[1]) * surface.px_size * 0.5f;
  wm_xr_ui_mat_facing(
      location, state->viewer_mat_base[3], state->viewer_mat_base[2], surface.mat_base);
  surface.is_visible = true;
}

/** The viewer looks at the controller, which is held up and not used for anything. */
static bool wm_xr_hints_is_looked_at(const wmXrSessionState *state,
                                     const wmXrController &controller,
                                     const bool is_visible)
{
  const wmXrUiPanelState &ui = state->ui_panel;
  if (!controller.grip_active || !controller.aim_active || controller.gesture_action ||
      controller.ui_panel_hit || ui.radial.is_visible)
  {
    return false;
  }
  if (ui.wrist.is_visible && STREQ(controller.subaction_path, "/user/hand/left")) {
    return false;
  }
  float view[3], aim[3], to_hand[3];
  negate_v3_v3(view, state->viewer_mat_base[2]);
  normalize_v3(view);
  negate_v3_v3(aim, controller.aim_mat_base[2]);
  normalize_v3(aim);
  sub_v3_v3v3(to_hand, controller.grip_mat_base[3], state->viewer_mat_base[3]);
  const float distance = normalize_v3(to_hand);
  return distance < hints_distance_max &&
         dot_v3v3(view, to_hand) > (is_visible ? hints_view_hide : hints_view_show) &&
         dot_v3v3(view, aim) < (is_visible ? hints_aim_hide : hints_aim_show);
}

void wm_xr_hints_update(const wmWindowManager *wm, wmXrSessionState *state)
{
  wmXrUiPanelState &ui = state->ui_panel;
  const double now = BLI_time_now_seconds();
  bool was_visible[2];
  for (const int i : IndexRange(2)) {
    was_visible[i] = ui.hints[i].is_visible;
    ui.hints[i].is_visible = false;
  }
  if (!state->is_view_data_set) {
    return;
  }
  for (const wmXrController &controller : state->controllers) {
    const int hand = wm_xr_direct_hand_index(controller.subaction_path);
    if (const char *value = wm_xr_motion_label(state, hand)) {
      /* Not only a help, also without the hints. */
      wm_xr_hints_build_value(value, ui.hints[hand]);
      wm_xr_hints_show(state, controller, ui.hints[hand]);
      ui.hints_look_time[hand] = 0.0;
      continue;
    }
    if (ui.hints_disabled) {
      continue;
    }
    if (!wm_xr_hints_is_looked_at(state, controller, was_visible[hand])) {
      ui.hints_look_time[hand] = 0.0;
      continue;
    }
    if (ui.hints_look_time[hand] == 0.0) {
      ui.hints_look_time[hand] = now;
    }
    if (now - ui.hints_look_time[hand] < hints_delay) {
      continue;
    }
    wmXrUiSurface &surface = ui.hints[hand];
    char profile[256];
    wm_xr_session_interaction_profile_get(
        &wm->xr, controller.subaction_path, profile, sizeof(profile));
    wm_xr_hints_build(state, controller.subaction_path, profile, surface);
    wm_xr_hints_show(state, controller, surface);
  }
}

}  // namespace blender
