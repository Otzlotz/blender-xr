/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Controller Gestures (experimental)
 *
 * Gestures that make running tools quicker to use with controllers:
 *
 * - A/X: tap = undo, hold = redo (repeats while held).
 * - Thumbstick left/right while a transform runs in the VR Tool View: axis constraint
 *   X -> Y -> Z (right) or Z -> Y -> X (left). Flying is paused while a transform runs.
 * - Rotate (R, rotate gizmo): the rotation angle comes from turning the wrist (roll of the
 *   pointing controller around its ray), instead of moving the ray around the center.
 * - Both grips while a transform runs (e.g. extrude, move in edit mode): switch to scale (S) and
 *   scale by the distance of the hands. Letting go keeps the scale until the transform is
 *   confirmed (trigger) or cancelled. Navigation does not grab while a transform runs.
 *
 * The transform keeps running as a regular Blender operator in the VR Tool View: the gestures
 * only send keys and move its cursor, so numeric input, snapping and the header keep working.
 */

#include <cmath>

#include "BLI_listbase.hh"
#include "BLI_math_base.hh"
#include "BLI_math_constants.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_rotation_c.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_string.hh"
#include "BLI_time.hh"

#include "BKE_wm_runtime.hh"

#include "DNA_screen_types.h"
#include "DNA_windowmanager_types.h"

#include "ED_transform.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "wm_event_system.hh"
#include "wm_event_types.hh"
#include "wm_xr_intern.hh"

namespace blender {

static const char *undo_redo_ot_idname = "WM_OT_xr_ui_undo_redo";
static const char *ui_grab_ot_idname = "WM_OT_xr_ui_grab";

/** Holding the undo button longer than this (seconds) redoes instead. */
static constexpr double gesture_redo_hold_time = 0.5;
/** Interval (seconds) of repeated redo steps while the button stays held. */
static constexpr double gesture_redo_repeat_time = 0.4;
/** Thumbstick deflection that switches the axis, and below which it counts as centered. */
static constexpr float gesture_axis_stick_on = 0.7f;
static constexpr float gesture_axis_stick_off = 0.3f;
/** Updates to wait for the transform to switch to scale after sending S. */
static constexpr int gesture_scale_pending_updates = 10;
/** Distance (region pixels) of the cursor from the center for a scale of 1 (two-handed). */
static constexpr float gesture_scale_radius = 100.0f;
/** Smallest distance (region pixels) of the cursor from the rotation center. */
static constexpr float gesture_wrist_radius_min = 80.0f;

/* -------------------------------------------------------------------- */
/** \name Utilities
 * \{ */

static wmXrController *wm_xr_gestures_controller_find(wmXrSessionState *state,
                                                      const char *subaction_path)
{
  return static_cast<wmXrController *>(BLI_findstring(
      &state->controllers, subaction_path, offsetof(wmXrController, subaction_path)));
}

/**
 * Find the transform operator running in \a win.
 * \param r_modal_running: Set to whether any modal operator runs in the window.
 */
static bool wm_xr_gestures_transform_get(wmWindow *win,
                                         ed::transform::ModalMouseInput &r_input,
                                         bool &r_modal_running,
                                         const wmOperator **r_op = nullptr)
{
  r_modal_running = false;
  bool found = false;
  for (wmEventHandler &handler : win->runtime->modalhandlers) {
    if (handler.type != WM_HANDLER_TYPE_OP) {
      continue;
    }
    const wmEventHandler_Op *op_handler = reinterpret_cast<const wmEventHandler_Op *>(&handler);
    if (!op_handler->op) {
      continue;
    }
    r_modal_running = true;
    if (!found && ed::transform::modal_mouse_input_get(op_handler->op, r_input)) {
      found = true;
      if (r_op) {
        *r_op = op_handler->op;
      }
    }
  }
  return found;
}

/** Distance (world space) between the two hands, 0 if not both are tracked. */
static float wm_xr_gestures_hands_distance(const wmXrSessionState *state)
{
  const float *loc[2] = {nullptr, nullptr};
  int count = 0;
  for (const wmXrController &controller : state->controllers) {
    if (count < 2 && controller.grip_active) {
      loc[count++] = controller.grip_mat[3];
    }
  }
  return (count == 2) ? len_v3v3(loc[0], loc[1]) : 0.0f;
}

static int wm_xr_gestures_grips_held(const wmXrSessionState *state)
{
  int count = 0;
  for (const wmXrController &controller : state->controllers) {
    if (controller.grip_held) {
      count++;
    }
  }
  return count;
}

/** Orientation (world space) of the controller's aim pose. */
static void wm_xr_gestures_aim_quat(const wmXrController &controller, float r_quat[4])
{
  float mat[3][3];
  copy_m3_m4(mat, controller.aim_mat);
  normalize_m3(mat);
  mat3_normalized_to_quat(r_quat, mat);
}

/** Undo/redo are not used while a tool or a controller gesture (grabbing, ...) runs. */
static bool wm_xr_gestures_undo_allowed(const wmXrSessionState *state)
{
  if (state->gestures.modal_running) {
    return false;
  }
  for (const wmXrController &controller : state->controllers) {
    if (controller.gesture_action) {
      return false;
    }
  }
  return true;
}

static void wm_xr_gestures_tool_reset(wmXrGesturesState &gestures)
{
  gestures.axis_index = -1;
  gestures.axis_stick_dir = 0;
  gestures.wrist_active = false;
  gestures.scale_pending = false;
  gestures.scale_active = false;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Actions
 * \{ */

bool wm_xr_gestures_action_handle(wmXrSessionState *state,
                                  const wmXrAction *action,
                                  const char *subaction_path,
                                  const short val,
                                  const bool is_repeat)
{
  if (!action->ot) {
    return false;
  }
  const char *idname = action->ot->idname;

  if (STREQ(idname, ui_grab_ot_idname)) {
    /* Only track the grip, the grab itself is handled by the VR UI. */
    if (wmXrController *controller = wm_xr_gestures_controller_find(state, subaction_path)) {
      if (val == KM_PRESS) {
        controller->grip_held = true;
      }
      else if (val == KM_RELEASE) {
        controller->grip_held = false;
      }
    }
    return false;
  }

  if (!STREQ(idname, undo_redo_ot_idname)) {
    return false;
  }
  wmXrGesturesState &gestures = state->gestures;
  if (val == KM_PRESS && !is_repeat && gestures.undo_path[0] == '\0') {
    STRNCPY(gestures.undo_path, subaction_path);
    gestures.undo_press_time = BLI_time_now_seconds();
    gestures.redo_next_time = gestures.undo_press_time + gesture_redo_hold_time;
    gestures.redo_done = false;
  }
  else if (val == KM_RELEASE && STREQ(gestures.undo_path, subaction_path)) {
    if (!gestures.redo_done && wm_xr_gestures_undo_allowed(state)) {
      wm_xr_tools_command_add(state, XR_UI_COMMAND_UNDO, nullptr);
    }
    gestures.undo_path[0] = '\0';
  }
  return true;
}

bool wm_xr_gestures_action_is_blocked(const wmXrSessionState *state, const wmXrAction *action)
{
  if (!state->gestures.transform_running || !action->ot) {
    return false;
  }
  /* While a transform runs in the VR Tool View, the thumbstick switches axes and both grips
   * scale. */
  return STR_ELEM(action->ot->idname,
                  "WM_OT_xr_navigation_fly",
                  "WM_OT_xr_navigation_grab",
                  "WM_OT_xr_transform_grab");
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Update
 * \{ */

/** Thumbstick left/right switches the axis constraint of the running transform. */
static void wm_xr_gestures_axis_update(wmXrSessionState *state)
{
  wmXrGesturesState &gestures = state->gestures;
  if (state->ui_panel.radial.is_visible) {
    /* The thumbstick chooses in the radial menu. */
    gestures.axis_stick_dir = 0;
    return;
  }
  float x = 0.0f;
  bool sideways = false;
  for (const wmXrController &controller : state->controllers) {
    if (fabsf(controller.stick[0]) > fabsf(x)) {
      x = controller.stick[0];
      sideways = fabsf(controller.stick[0]) > fabsf(controller.stick[1]);
    }
  }
  if (gestures.axis_stick_dir != 0) {
    if (fabsf(x) < gesture_axis_stick_off) {
      gestures.axis_stick_dir = 0;
    }
    return;
  }
  if (fabsf(x) < gesture_axis_stick_on || !sideways) {
    return;
  }
  gestures.axis_stick_dir = (x > 0.0f) ? 1 : -1;
  if (gestures.axis_index == -1) {
    gestures.axis_index = (x > 0.0f) ? 0 : 2;
  }
  else {
    gestures.axis_index = (gestures.axis_index + ((x > 0.0f) ? 1 : 2)) % 3;
  }
  const int keys[3] = {EVT_XKEY, EVT_YKEY, EVT_ZKEY};
  wm_xr_tool_window_key_send(state, keys[gestures.axis_index], 0);
}

/** Both grips: switch the running transform to scale. */
static void wm_xr_gestures_scale_update(wmXrSessionState *state,
                                        const ed::transform::ModalMouseInput &input)
{
  wmXrGesturesState &gestures = state->gestures;
  const bool hands = wm_xr_gestures_grips_held(state) >= 2;

  if (!hands) {
    /* Let go: an active scaling keeps its cursor (see #wm_xr_gestures_tool_window_cursor). */
    gestures.scale_hands = false;
    gestures.scale_pending = false;
  }
  else if (!gestures.scale_hands) {
    gestures.scale_hands = true;
    /* Start again from the current scale (also after letting go once). */
    gestures.scale_active = false;
    gestures.scale_switched = false;
    if (input.mode != ed::transform::TFM_RESIZE) {
      wm_xr_tool_window_key_send(state, EVT_SKEY, 0);
      gestures.scale_switched = true;
      gestures.scale_pending = true;
      gestures.scale_pending_updates = 0;
    }
  }
  else if (gestures.scale_pending) {
    if (input.mode == ed::transform::TFM_RESIZE) {
      gestures.scale_pending = false;
    }
    else if (gestures.scale_pending_updates < gesture_scale_pending_updates) {
      gestures.scale_pending_updates++;
    }
    /* Else the transform can't switch to scale (e.g. edge slide): stay pending until let go. */
  }

  if (input.mode != ed::transform::TFM_RESIZE && !gestures.scale_pending) {
    /* Switched to another mode (e.g. G, R). */
    gestures.scale_active = false;
  }
}

void wm_xr_gestures_update(const wmWindowManager *wm, wmXrSessionState *state)
{
  wmXrGesturesState &gestures = state->gestures;

  /* Holding the undo button: redo, repeated. */
  if (gestures.undo_path[0] != '\0') {
    const double now = BLI_time_now_seconds();
    if (now >= gestures.redo_next_time) {
      if (wm_xr_gestures_undo_allowed(state)) {
        wm_xr_tools_command_add(state, XR_UI_COMMAND_REDO, nullptr);
      }
      gestures.redo_done = true;
      gestures.redo_next_time = now + gesture_redo_repeat_time;
    }
  }

  wmWindow *win = (state->tools.mode == XR_TOOL_MODE_BLENDER) ? wm_xr_tool_window_get(wm, state) :
                                                                nullptr;
  ed::transform::ModalMouseInput input;
  bool modal_running = false;
  const bool transform_running = win && wm_xr_gestures_transform_get(win, input, modal_running);
  gestures.modal_running = modal_running;
  gestures.transform_running = transform_running;
  if (!transform_running) {
    wm_xr_gestures_tool_reset(gestures);
    gestures.scale_hands = false;
    return;
  }

  wm_xr_gestures_axis_update(state);
  wm_xr_gestures_scale_update(state, input);
  if (input.mode != ed::transform::TFM_ROTATION) {
    gestures.wrist_active = false;
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Cursor of the VR Tool View
 * \{ */

bool wm_xr_gestures_tool_window_cursor(wmXrSessionState *state,
                                       wmWindow *win,
                                       const ARegion *region,
                                       const wmXrController &pointer,
                                       int r_xy[2])
{
  wmXrGesturesState &gestures = state->gestures;
  const wmXrToolWindowState &tw = state->tool_window;
  if (!gestures.transform_running || !tw.has_cursor) {
    return false;
  }
  ed::transform::ModalMouseInput input;
  bool modal_running;
  const wmOperator *op = nullptr;
  if (!wm_xr_gestures_transform_get(win, input, modal_running, &op)) {
    return false;
  }

  /* Cursor and center in region pixels. */
  const float center[2] = {input.center[0], input.center[1]};
  float rel[2] = {float(tw.cursor_xy[0] - region->winrct.xmin) - center[0],
                  float(tw.cursor_xy[1] - region->winrct.ymin) - center[1]};
  float cursor[2];

  if (input.mode == ed::transform::TFM_RESIZE && !gestures.scale_pending &&
      (gestures.scale_hands || gestures.scale_active))
  {
    if (!gestures.scale_active) {
      /* Start: the current distance of the hands is the current scale. */
      const float hands_dist = wm_xr_gestures_hands_distance(state);
      if (hands_dist < 1e-4f || input.factor <= 0.0f) {
        return false;
      }
      gestures.scale_hands_dist = hands_dist;
      const float len = len_v2(rel);
      /* Just switched to scale: 1. Else (S pressed before) the current value, unless the cursor
       * started at the center (no usable value). */
      gestures.scale_value_start = (gestures.scale_switched || input.factor <= 1.0f) ?
                                       1.0f :
                                       len / input.factor;
      if (len > 1.0f) {
        mul_v2_v2fl(gestures.scale_dir, rel, 1.0f / len);
      }
      else {
        gestures.scale_dir[0] = 1.0f;
        gestures.scale_dir[1] = 0.0f;
      }
      /* The transform may have started with the cursor at (or near) the center, where scaling
       * with the cursor is too sensitive: use a fixed distance for a scale of 1. */
      const float2 start = float2(center[0], center[1]) +
                           float2(gestures.scale_dir[0], gestures.scale_dir[1]) *
                               gesture_scale_radius;
      if (!ed::transform::modal_mouse_input_start_set(op, start)) {
        return false;
      }
      mul_v2_v2fl(gestures.scale_cursor,
                  gestures.scale_dir,
                  gestures.scale_value_start * gesture_scale_radius);
      gestures.scale_active = true;
    }
    if (gestures.scale_hands) {
      const float hands_dist = wm_xr_gestures_hands_distance(state);
      if (hands_dist > 1e-4f) {
        const float value = gestures.scale_value_start * hands_dist / gestures.scale_hands_dist;
        mul_v2_v2fl(gestures.scale_cursor, gestures.scale_dir, value * gesture_scale_radius);
      }
    }
    add_v2_v2v2(cursor, center, gestures.scale_cursor);
  }
  else if (input.mode == ed::transform::TFM_ROTATION && pointer.aim_active) {
    float quat[4];
    wm_xr_gestures_aim_quat(pointer, quat);
    if (!gestures.wrist_active || !STREQ(gestures.wrist_path, pointer.subaction_path)) {
      /* Start: keep the cursor's angle, so the rotation doesn't jump. */
      gestures.wrist_active = true;
      STRNCPY(gestures.wrist_path, pointer.subaction_path);
      copy_qt_qt(gestures.wrist_quat_start, quat);
      const float len = len_v2(rel);
      gestures.wrist_cursor_angle = (len > 1.0f) ? atan2f(rel[1], rel[0]) : 0.0f;
      gestures.wrist_cursor_radius = max_ff(len, gesture_wrist_radius_min);
      const float2 start = float2(center[0], center[1]) +
                           float2(cosf(gestures.wrist_cursor_angle),
                                  sinf(gestures.wrist_cursor_angle)) *
                               gestures.wrist_cursor_radius;
      ed::transform::modal_mouse_input_start_set(op, start);
    }
    /* Roll of the controller around its ray since the start (twist of the relative rotation). */
    float quat_start_inv[4], quat_delta[4], forward[3];
    invert_qt_qt_normalized(quat_start_inv, gestures.wrist_quat_start);
    mul_qt_qtqt(quat_delta, quat, quat_start_inv);
    negate_v3_v3(forward, pointer.aim_mat[2]);
    normalize_v3(forward);
    const float twist = 2.0f * atan2f(dot_v3v3(&quat_delta[1], forward), quat_delta[0]);
    /* A clockwise turn of the wrist (seen from behind the hand, along the ray, which is how the
     * frozen view looks) moves the cursor clockwise around the center. */
    const float angle = gestures.wrist_cursor_angle - twist;
    cursor[0] = center[0] + cosf(angle) * gestures.wrist_cursor_radius;
    cursor[1] = center[1] + sinf(angle) * gestures.wrist_cursor_radius;
  }
  else {
    return false;
  }

  r_xy[0] = region->winrct.xmin + int(roundf(cursor[0]));
  r_xy[1] = region->winrct.ymin + int(roundf(cursor[1]));
  return true;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Operators
 * \{ */

/**
 * The gesture actions are handled by the XR session directly (see
 * #wm_xr_gestures_action_handle()), their operators only need to exist (and be modal, so the XR
 * action reports both press and release).
 */
static wmOperatorStatus wm_xr_gestures_action_invoke(bContext * /*C*/,
                                                     wmOperator * /*op*/,
                                                     const wmEvent * /*event*/)
{
  return OPERATOR_PASS_THROUGH;
}

static wmOperatorStatus wm_xr_gestures_action_modal(bContext * /*C*/,
                                                    wmOperator * /*op*/,
                                                    const wmEvent * /*event*/)
{
  return OPERATOR_PASS_THROUGH;
}

static void WM_OT_xr_ui_undo_redo(wmOperatorType *ot)
{
  ot->name = "VR Undo/Redo";
  ot->idname = undo_redo_ot_idname;
  ot->description =
      "Tap to undo, hold to redo (repeats while held). Meant to be assigned to an XR action";
  ot->invoke = wm_xr_gestures_action_invoke;
  ot->modal = wm_xr_gestures_action_modal;
  ot->flag = OPTYPE_INTERNAL;
}

void wm_xr_gestures_operatortypes_register()
{
  WM_operatortype_append(WM_OT_xr_ui_undo_redo);
}

/** \} */

}  // namespace blender
