/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Simulated VR Input for Tests
 *
 * See `wm_xr_test_input.hh`. The operators also write the state of the session as JSON files to
 * the folder in the environment variable `XR_STATE_DIR`, which the tests read.
 */

#include <cstdio>
#include <string>

#include "GHOST_Xr-api.hh"

#include "BKE_context.hh"
#include "BKE_global.hh"
#include "BKE_idprop.hh"
#include "BKE_main.hh"
#include "BKE_wm_runtime.hh"
#include "BLI_listbase.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_rotation_c.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_string.hh"
#include "BLI_time.hh"
#include "DNA_scene_types.h"
#include "DNA_screen_types.h"
#include "MEM_guardedalloc.h"
#include "RNA_access.hh"
#include "RNA_builder.hh"
#include "RNA_define.hh"
#include "WM_api.hh"
#include "WM_types.hh"
#include "wm_event_system.hh"
#include "wm_xr_intern.hh"
#include "wm_xr_test_input.hh"

namespace blender {

/** Per run, so that tests can run in parallel. */
static FILE *debug_open(const char *name)
{
  const char *dir = getenv("XR_STATE_DIR");
  char path[512];
  SNPRINTF(path, "%s/%s", dir ? dir : "/tmp", name);
  return fopen(path, "w");
}

/* Brush tests: aim pose and trigger value of each hand. */
static bool debug_pose_on[2] = {false, false};
static float debug_pose[2][4][4];
static bool debug_pose_grip = false;
static float debug_trigger[2] = {0.0f, 0.0f};

static float debug_roll = 0.0f;
static float debug_left_offset[3] = {0.0f, 0.0f, 0.0f};
static bool debug_stick_on = false;
static float debug_stick[2] = {0.0f, 0.0f};

static void debug_controller_apply(wmXrController &controller)
{
  const int hand = STREQ(controller.subaction_path, "/user/hand/right") ? 1 : 0;
  if (debug_pose_on[hand]) {
    copy_m4_m4(controller.aim_mat, debug_pose[hand]);
    /* Panels are hit in base space, the tests don't navigate. */
    copy_m4_m4(controller.aim_mat_base, debug_pose[hand]);
    /* For the operators that are given the pose of the action. */
    mat4_to_loc_quat(
        controller.aim_pose.position, controller.aim_pose.orientation_quat, debug_pose[hand]);
    controller.aim_active = true;
    controller.trigger_value = debug_trigger[hand];
    if (debug_pose_grip) {
      copy_m4_m4(controller.grip_mat, debug_pose[hand]);
      copy_m4_m4(controller.grip_mat_base, debug_pose[hand]);
      controller.grip_active = true;
    }
  }
  if (STREQ(controller.subaction_path, "/user/hand/right") && debug_roll != 0.0f) {
    /* Twist by debug_roll around the forward axis (-Z) = local rotation around Z by -roll. */
    float rot[4][4];
    unit_m4(rot);
    rotate_m4(rot, 'Z', -debug_roll);
    mul_m4_m4_post(controller.aim_mat, rot);
    float quat[4];
    mat4_to_quat(quat, rot);
    mul_qt_qtqt(controller.aim_pose.orientation_quat, controller.aim_pose.orientation_quat, quat);
  }
  if (STREQ(controller.subaction_path, "/user/hand/left")) {
    add_v3_v3(controller.grip_mat[3], debug_left_offset);
  }
}

static int debug_updates = 0;
/* Hands move in room space: offsets grow with the viewer. */
static float debug_viewer_scale = 1.0f;

void wm_xr_test_stick_apply(wmXrSessionState *state)
{
  debug_updates++;
  if (!debug_stick_on) {
    return;
  }
  for (wmXrController &controller : state->controllers) {
    const float zero[2] = {0.0f, 0.0f};
    copy_v2_v2(controller.stick,
               STREQ(controller.subaction_path, "/user/hand/right") ? debug_stick : zero);
  }
}

static wmOperatorStatus debug_gesture_exec(bContext *C, wmOperator *op)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  if (!wm->xr.runtime) {
    return OPERATOR_CANCELLED;
  }
  wmXrSessionState *state = &wm->xr.runtime->session_state;
  debug_roll = DEG2RADF(RNA_float_get(op->ptr, "roll"));
  RNA_float_get_array(op->ptr, "left_offset", debug_left_offset);
  debug_stick_on = RNA_boolean_get(op->ptr, "stick_on");
  RNA_float_get_array(op->ptr, "stick", debug_stick);
  const int grips = RNA_int_get(op->ptr, "grips");
  if (grips != -1) {
    for (wmXrController &controller : state->controllers) {
      controller.grip_held = grips != 0;
    }
  }
  const int mode = RNA_int_get(op->ptr, "tool_mode");
  if (mode >= 0) {
    state->tools.use_blender_tool = mode == 1;
  }
  const int undo = RNA_int_get(op->ptr, "undo");
  if (undo != -1) {
    wmXrAction action{};
    action.ot = WM_operatortype_find("WM_OT_xr_ui_undo_redo", false);
    wm_xr_gestures_action_handle(
        state, &action, "/user/hand/right", undo ? KM_PRESS : KM_RELEASE, false);
  }
  const int key = RNA_int_get(op->ptr, "key");
  if (key > 0) {
    /* At the tool window's cursor (event_simulate would move the mouse). */
    wm_xr_tool_window_key_send(state, key, 0);
  }
  const int command = RNA_int_get(op->ptr, "command");
  if (command > 0) {
    wm_xr_tools_command_add(state, command, nullptr);
  }
  for (const wmXrController &controller : state->controllers) {
    if (controller.gesture_action) {
      printf("GESTURE_ACTION %s %s\n", controller.subaction_path, controller.gesture_action->name);
    }
  }
  printf("GESTURE_UNDO path='%s' redo_done=%d\n",
         state->gestures.undo_path,
         state->gestures.redo_done);
  /* Report the state to Python. */
  const wmXrGesturesState &g = state->gestures;
  printf(
      "GESTURE_STATE transform=%d modal=%d axis=%d wrist=%d scale_hands=%d scale_active=%d "
      "pending=%d cursor=%d,%d mode=%d\n",
      g.transform_running,
      g.modal_running,
      g.axis_index,
      g.wrist_active,
      g.scale_hands,
      g.scale_active,
      g.scale_pending,
      state->tool_window.cursor_xy[0],
      state->tool_window.cursor_xy[1],
      int(state->tools.use_blender_tool));
  fflush(stdout);
  return OPERATOR_FINISHED;
}

static void WM_OT_xr_debug_gesture(wmOperatorType *ot)
{
  ot->name = "XR Debug Gesture";
  ot->idname = "WM_OT_xr_debug_gesture";
  ot->exec = debug_gesture_exec;
  rna::StructBuilder srna = ot->srna;
  srna.add_float("roll").range(-360.0f, 360.0f);
  srna.add_float_array("left_offset", 3).range(-100.0f, 100.0f);
  srna.add_bool("stick_on").default_value(false);
  srna.add_float_array("stick", 2).range(-1.0f, 1.0f);
  srna.add_int("grips").default_value(-1).range(-1, 1);
  srna.add_int("undo").default_value(-1).range(-1, 1);
  srna.add_int("tool_mode").default_value(-1).range(-1, 10);
  srna.add_int("key").default_value(0).range(0, 1000);
  srna.add_int("command").default_value(0).range(0, 40000);
}

static wmOperatorStatus debug_exec(bContext *C, wmOperator *op)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  if (!wm->xr.runtime) {
    return OPERATOR_CANCELLED;
  }
  wmXrSessionState *state = &wm->xr.runtime->session_state;
  char idname[128], path[64];
  RNA_string_get(op->ptr, "idname", idname);
  RNA_string_get(op->ptr, "user_path", path);
  wmXrController *controller = static_cast<wmXrController *>(
      BLI_findstring(&state->controllers, path, offsetof(wmXrController, subaction_path)));
  const int tool = RNA_int_get(op->ptr, "hand_tool");
  if (tool >= 0) {
    state->tools.hand_tool[wm_xr_direct_hand_index(path)] = tool;
  }
  const int snap = RNA_int_get(op->ptr, "snap");
  if (snap >= 0) {
    ToolSettings *ts = CTX_data_scene(C)->toolsettings;
    SET_FLAG_FROM_TEST(ts->snap_flag, snap > 0, SCE_SNAP);
    ts->snap_mode = (snap == 2) ? SCE_SNAP_TO_VERTEX : SCE_SNAP_TO_INCREMENT;
    state->tools.snap = snap > 0;
    state->tools.snap_mode = ts->snap_mode;
  }
  const int mode = RNA_int_get(op->ptr, "tool_mode");
  if (mode >= 0) {
    state->tools.use_blender_tool = mode == 1;
  }
  if (controller && RNA_struct_property_is_set(op->ptr, "stick")) {
    float stick[2];
    RNA_float_get_array(op->ptr, "stick", stick);
    copy_v2_v2(controller->stick, stick);
  }
  if (idname[0] == '\0') {
    /* Report handles and snapping for the tests. */
    if (FILE *f = debug_open("xr_handles.json")) {
      const wmXrToolsState &t = state->tools;
      const wmXrDirectHandles &h = t.handles;
      const float *v = state->viewer_pose.position;
      const wmXrHover *hover = controller ? &controller->hover : nullptr;
      fprintf(f,
              "{\"visible\": %d, \"size\": %f, \"center\": [%f, %f, %f], \"move\": [%f, %f, %f], "
              "\"scale\": [%f, %f, %f], \"ring\": [%f, %f, %f], \"viewer\": [%f, %f, %f], "
              "\"snapped\": %d, \"snap_type\": %d, \"hover_type\": %d, \"hover_handle\": %d}\n",
              h.visible,
              h.size,
              UNPACK3(h.center),
              UNPACK3(h.dist_move),
              UNPACK3(h.dist_scale),
              UNPACK3(h.radius_rotate),
              UNPACK3(v),
              t.snap_point_visible,
              int(t.snap_point_type),
              hover ? hover->type : -1,
              hover ? hover->handle : -1);
      fclose(f);
    }
    return OPERATOR_FINISHED;
  }
  wmOperatorType *ot = WM_operatortype_find(idname, false);
  if (!ot) {
    return OPERATOR_CANCELLED;
  }
  const bool release = RNA_boolean_get(op->ptr, "release");
  const bool is_grab = STREQ(idname, "WM_OT_xr_transform_grab");
  static bool grab_pressed = false;
  /* A grab starts when the hand moved: press a bit away, then the location of the test. */
  const bool away = is_grab && !grab_pressed && !release && controller &&
                    controller->hover.type != XR_HOVER_HANDLE;
  if (is_grab) {
    grab_pressed = !release;
  }
  for (int pass = away ? 0 : 1; pass < 2; pass++) {
    wmXrActionData *data = MEM_new_zeroed<wmXrActionData>(__func__);
    STRNCPY(data->action, "debug");
    STRNCPY(data->user_path, path);
    data->type = XR_FLOAT_INPUT;
    RNA_float_get_array(op->ptr, "loc", data->controller_loc);
    RNA_float_get_array(op->ptr, "rot", data->controller_rot);
    if (pass == 0) {
      data->controller_loc[2] += 0.05f;
    }
    data->ot = ot;
    static IDProperty *props = nullptr;
    if (!props) {
      props = bke::idprop::create_group("debug_props").release();
    }
    data->op_properties = props;
    wm_event_add_xrevent(wm->windows.first(), data, release ? KM_RELEASE : KM_PRESS);
  }
  return OPERATOR_FINISHED;
}

static void WM_OT_xr_debug_action(wmOperatorType *ot)
{
  ot->name = "XR Debug Action";
  ot->idname = "WM_OT_xr_debug_action";
  ot->exec = debug_exec;
  rna::StructBuilder srna = ot->srna;
  srna.add_string("idname");
  srna.add_string("user_path");
  srna.add_float_array("loc", 3).range(-1e6f, 1e6f);
  srna.add_float_array("rot", 4).range(-1e6f, 1e6f);
  srna.add_float_array("stick", 2).range(-1.0f, 1.0f);
  srna.add_bool("release").default_value(false);
  srna.add_int("hand_tool").default_value(-1).range(-1, 127);
  srna.add_int("tool_mode").default_value(-1).range(-1, 10);
  srna.add_int("snap").default_value(-1).range(-1, 2);
}

/* Real input: overrides the action states of the right hand before they are interpreted, so the
 * whole dispatching (which action may start) is tested. */
static bool input_on = false;
static bool input_trigger = false, input_grip = false, input_context = false;
static float input_offset[3] = {0.0f, 0.0f, 0.0f};
/* Same for the left hand. */
static bool input_wrist = false;
static bool input_left_trigger = false, input_left_grip = false;
static float input_left_offset[3] = {0.0f, 0.0f, 0.0f};
static int haptic_count[3] = {0, 0, 0};

void wm_xr_test_haptic(int type)
{
  haptic_count[type]++;
}

void wm_xr_test_action_states_apply(wmXrAction *action)
{
  if (!input_on || !action->ot) {
    return;
  }
  const char *id = action->ot->idname;
  bool value, value_left = false;
  if (STR_ELEM(id,
               "WM_OT_xr_navigation_teleport",
               "WM_OT_xr_ui_click",
               "WM_OT_xr_hand_tool",
               "WM_OT_xr_transform_grab"))
  {
    value = input_trigger;
    value_left = input_left_trigger;
  }
  else if (STR_ELEM(id, "WM_OT_xr_ui_grab", "WM_OT_xr_navigation_grab")) {
    value = input_grip;
    value_left = input_left_grip;
  }
  else if (STR_ELEM(id, "WM_OT_xr_ui_context")) {
    value = input_context;
  }
  else {
    return;
  }
  const bool value_right = value;
  for (uint i = 0; i < action->count_subaction_paths; i++) {
    if (!STREQ(action->subaction_paths[i], "/user/hand/right")) {
      value = value_left;
    }
    else {
      value = value_right;
    }
    if (action->type == XR_FLOAT_INPUT) {
      static_cast<float *>(action->states)[i] = value ? 1.0f : 0.0f;
    }
    else if (action->type == XR_BOOLEAN_INPUT) {
      static_cast<bool *>(action->states)[i] = value;
    }
  }
}

static void debug_aim_apply(wmXrController &controller)
{
  if (const wmWindowManager *wm = G_MAIN ? G_MAIN->wm.first() : nullptr) {
    debug_viewer_scale = wm->xr.runtime->session_state.viewer_scale;
  }
  const float *offset = STREQ(controller.subaction_path, "/user/hand/right") ? input_offset :
                                                                               input_left_offset;
  if (input_wrist && STREQ(controller.subaction_path, "/user/hand/left")) {
    /* The back of the hand towards the face, to see the wrist menu. */
    const wmXrSessionState &state = G_MAIN->wm.first()->xr.runtime->session_state;
    const float(*view)[4] = state.viewer_mat_base;
    float m[4][4];
    unit_m4(m);
    /* -X (back of the hand) = view +Z (towards the head). */
    negate_v3_v3(m[0], view[2]);
    copy_v3_v3(m[1], view[1]);
    cross_v3_v3v3(m[2], m[0], m[1]);
    madd_v3_v3v3fl(m[3], view[3], view[2], -0.4f);
    copy_m4_m4(controller.grip_mat_base, m);
    controller.grip_active = true;
  }
  madd_v3_v3fl(controller.aim_mat[3], offset, debug_viewer_scale);
  add_v3_v3(controller.aim_mat_base[3], offset);
  madd_v3_v3fl(controller.aim_pose.position, offset, debug_viewer_scale);
}

static wmOperatorStatus debug_input_exec(bContext *C, wmOperator *op)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  if (!wm->xr.runtime) {
    return OPERATOR_CANCELLED;
  }
  wmXrSessionState *state = &wm->xr.runtime->session_state;
  input_on = true;
  input_trigger = RNA_boolean_get(op->ptr, "trigger");
  input_grip = RNA_boolean_get(op->ptr, "grip");
  input_context = RNA_boolean_get(op->ptr, "context");
  RNA_float_get_array(op->ptr, "offset", input_offset);
  input_wrist = RNA_boolean_get(op->ptr, "wrist");
  input_left_trigger = RNA_boolean_get(op->ptr, "left_trigger");
  input_left_grip = RNA_boolean_get(op->ptr, "left_grip");
  RNA_float_get_array(op->ptr, "left_offset", input_left_offset);
  const int menu = RNA_int_get(op->ptr, "menu");
  if (menu >= 0) {
    wm_xr_test_menu_item_exec(state, menu, "/user/hand/left");
  }
  const int snap = RNA_int_get(op->ptr, "snap");
  if (snap >= 0) {
    ToolSettings *ts = CTX_data_scene(C)->toolsettings;
    SET_FLAG_FROM_TEST(ts->snap_flag, snap > 0, SCE_SNAP);
    ts->snap_mode = (snap == 2) ? SCE_SNAP_TO_VERTEX : SCE_SNAP_TO_INCREMENT;
    state->tools.snap = snap > 0;
    state->tools.snap_mode = ts->snap_mode;
  }
  const wmXrController *right = nullptr;
  for (const wmXrController &c : state->controllers) {
    if (STREQ(c.subaction_path, "/user/hand/right")) {
      right = &c;
    }
  }
  const wmXrToolWindowState &tw = state->tool_window;
  bool panel = false;
  int panels = 0;
  for (const wmXrUiPanel &p : state->ui_panel.panels) {
    panels += p.win != nullptr;
  }
  float panel_mat[4][4];
  zero_m4(panel_mat);
  for (const wmXrUiPanel &p : state->ui_panel.panels) {
    if (p.win && p.win == tw.win) {
      panel = true;
      float nav_mat[4][4];
      wm_xr_pose_scale_to_mat(&state->nav_pose, state->viewer_scale, nav_mat);
      mul_m4_m4m4(panel_mat, nav_mat, p.mat_base);
    }
  }
  const wmXrController *left = nullptr;
  for (const wmXrController &c : state->controllers) {
    if (STREQ(c.subaction_path, "/user/hand/left")) {
      left = &c;
    }
  }
  const char *motion_label = wm_xr_motion_label(state, 1);
  FILE *file = debug_open("xr_state.json");
  fprintf(file,
          "{\"blender\":%d,\"supported\":%d,\"uses\":%d,\"teleport\":%d,\"win\":%d,\"active\":%d,"
          "\"busy\":%d,\"popup\":%d,\"panel\":%d,\"pending\":%d,\"hover\":%d,\"ui\":%d,"
          "\"gesture\":\"%s\",\"haptic\":[%d,%d,%d],\"handles\":%d,\"nav\":[%f,%f,%f],"
          "\"tool\":\"%s\",\"updates\":%d,\"for_popup\":%d,\"closed\":%d,\"offered\":%d,"
          "\"handle\":%d,\"snapped\":%d,\"snap_type\":%d,\"left_ui\":%d,"
          "\"panel_loc\":[%f,%f,%f],\"panel_z\":[%f,%f,%f],\"press\":\"%s\","
          "\"left_gesture\":\"%s\",\"viewer_scale\":%f,\"mod_once\":%d,\"mod_locked\":%d,"
          "\"prop\":%d,\"prop_size\":%f,\"panels\":%d,\"wrist\":%d,"
          "\"hand_tool\":%d,\"motion\":\"%s\","
          "\"gizmo\":%d,\"gizmo_hover\":%d,\"gizmo_drag\":%d,\"gizmo_text\":\"%s\",\"cursor\":%d,"
          "\"center\":[%f,%f,%f]}",
          state->tools.use_blender_tool,
          state->tools.hand_tools_supported,
          wm_xr_tools_trigger_uses_blender(state),
          state->tools.teleport_next,
          tw.win != nullptr,
          tw.is_active,
          tw.is_busy,
          tw.has_popup,
          panel,
          tw.pending_type,
          right ? right->hover.type : -1,
          right ? right->ui_ray_target : -1,
          right && right->gesture_action ? right->gesture_action->name : "",
          haptic_count[0],
          haptic_count[1],
          haptic_count[2],
          state->tools.handles.visible,
          UNPACK3(state->nav_pose.position),
          state->tools.active_tool,
          debug_updates,
          tw.panel_for_popup,
          tw.popup_closed_updates,
          tw.panel_offered,
          right ? right->hover.handle : -1,
          state->tools.snap_point_visible,
          int(state->tools.snap_point_type),
          left ? left->ui_ray_target : -1,
          UNPACK3(panel_mat[3]),
          UNPACK3(panel_mat[2]),
          tw.press_path,
          left && left->gesture_action ? left->gesture_action->name : "",
          state->viewer_scale,
          state->ui_panel.modifier_once,
          state->ui_panel.modifier_locked,
          state->tools.proportional_visible,
          state->tools.proportional_size,
          panels,
          state->ui_panel.wrist.buttons_len,
          state->tools.hand_tool[1],
          motion_label ? motion_label : "",
          tw.gizmos.is_active,
          tw.gizmos.is_hovered,
          tw.gizmos.is_dragging,
          tw.gizmos.text,
          state->tools.show_cursor,
          UNPACK3(state->tools.handles.center));
  fclose(file);
  if (FILE *f = debug_open("xr_anim.json")) {
    const wmXrAnimationState &an = state->animation;
    const wmXrUiPanelState &ui = state->ui_panel;
    fprintf(f,
            "{\"frame\":%d,\"playing\":%d,\"autokey\":%d,\"has_camera\":%d,\"can_set\":%d,"
            "\"radial\":%d,\"menu\":%d,\"title\":\"%s\",\"labels\":[",
            an.frame,
            an.is_playing,
            an.use_autokey,
            an.has_camera,
            an.can_set_camera,
            ui.radial.is_visible,
            ui.radial_menu,
            ui.radial.title);
    for (int i = 0; i < ui.radial.buttons_len; i++) {
      fprintf(f,
              "%s\"%s%s\"",
              i ? "," : "",
              ui.radial.buttons[i].flag & XR_UI_BUTTON_ACTIVE ? "*" : "",
              ui.radial.buttons[i].label);
    }
    fprintf(f,
            "],\"hints\":[%d,%d],\"viewer\":[%f,%f,%f],\"viewer_quat\":[%f,%f,%f,%f],\"panels\":{",
            ui.hints[0].is_visible,
            ui.hints[1].is_visible,
            UNPACK3(state->viewer_pose.position),
            UNPACK4(state->viewer_pose.orientation_quat));
    bool first = true;
    for (const wmXrUiPanel &p : ui.panels) {
      if (!p.win) {
        continue;
      }
      const char *name = p.win == an.timeline_win ? "timeline" :
                         p.win == an.camera_win   ? "camera" :
                         p.win == tw.win          ? "tool" :
                                                    "other";
      fprintf(f,
              "%s\"%s\":{\"loc\":[%f,%f,%f],\"x\":[%f,%f,%f],\"y\":[%f,%f,%f],\"z\":[%f,%f,%f],"
              "\"size\":[%f,%f],\"px\":[%d,%d]}",
              first ? "" : ",",
              name,
              UNPACK3(p.mat_base[3]),
              UNPACK3(p.mat_base[0]),
              UNPACK3(p.mat_base[1]),
              UNPACK3(p.mat_base[2]),
              p.size[0],
              p.size[1],
              p.win_size[0],
              p.win_size[1]);
      first = false;
    }
    fprintf(f, "}}");
    fclose(f);
  }
  if (RNA_boolean_get(op->ptr, "radial_press")) {
    wmXrAction action{};
    action.type = XR_BOOLEAN_INPUT;
    action.ot = WM_operatortype_find("WM_OT_xr_ui_radial", false);
    wm_xr_ui_panel_action_handle(wm, state, &action, "/user/hand/right", KM_PRESS, false);
    wm_xr_ui_panel_action_handle(wm, state, &action, "/user/hand/right", KM_RELEASE, false);
  }
  return OPERATOR_FINISHED;
}

static void WM_OT_xr_debug_input(wmOperatorType *ot)
{
  ot->name = "XR Debug Input";
  ot->idname = "WM_OT_xr_debug_input";
  ot->exec = debug_input_exec;
  rna::StructBuilder srna = ot->srna;
  srna.add_bool("trigger").default_value(false);
  srna.add_bool("grip").default_value(false);
  srna.add_bool("context").default_value(false);
  srna.add_float_array("offset", 3).range(-100.0f, 100.0f);
  srna.add_bool("wrist").default_value(false);
  srna.add_bool("left_trigger").default_value(false);
  srna.add_bool("left_grip").default_value(false);
  srna.add_float_array("left_offset", 3).range(-100.0f, 100.0f);
  srna.add_bool("radial_press").default_value(false);
  srna.add_int("menu").default_value(-1).range(-1, 40000);
  srna.add_int("snap").default_value(-1).range(-1, 2);
}

static wmOperatorStatus debug_brush_exec(bContext *C, wmOperator *op)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  if (!wm->xr.runtime) {
    return OPERATOR_CANCELLED;
  }
  wmXrSessionState *state = &wm->xr.runtime->session_state;
  const int hand = RNA_int_get(op->ptr, "hand");
  const char *path = hand ? "/user/hand/right" : "/user/hand/left";
  if (RNA_struct_property_is_set(op->ptr, "loc")) {
    float loc[3], dir[3], z[3], quat[4];
    RNA_float_get_array(op->ptr, "loc", loc);
    RNA_float_get_array(op->ptr, "dir", dir);
    normalize_v3(dir);
    negate_v3_v3(z, dir);
    vec_to_quat(quat, dir, 2, 1);
    quat_to_mat4(debug_pose[hand], quat);
    copy_v3_v3(debug_pose[hand][3], loc);
    debug_pose_on[hand] = true;
  }
  debug_trigger[hand] = RNA_float_get(op->ptr, "trigger");
  debug_pose_grip = RNA_boolean_get(op->ptr, "grip");
  const int button = RNA_int_get(op->ptr, "button");
  if (button != 0) {
    wmXrAction action{};
    action.type = XR_BOOLEAN_INPUT;
    action.ot = WM_operatortype_find(
        abs(button) == 1 ? "WM_OT_xr_ui_click" : "WM_OT_xr_ui_context", false);
    wm_xr_ui_panel_action_handle(
        wm, state, &action, path, button > 0 ? KM_PRESS : KM_RELEASE, false);
  }
  const int grab = RNA_int_get(op->ptr, "grab");
  if (grab != 0) {
    wmXrAction action{};
    action.type = XR_BOOLEAN_INPUT;
    action.ot = WM_operatortype_find("WM_OT_xr_ui_grab", false);
    wm_xr_ui_panel_action_handle(
        wm, state, &action, path, grab > 0 ? KM_PRESS : KM_RELEASE, false);
  }
  const wmXrToolWindowState &tw = state->tool_window;
  printf(
      "BRUSH_STATE active=%d name='%s' hit=%d depth=%.4f radius=%.5f strength=%.3f press='%s' "
      "pending='%s' pointer='%s' stick=%d modal=%d popup=%d\n",
      tw.brush.tool_is_brush,
      tw.brush.name,
      tw.overlay_hit,
      tw.depth,
      tw.brush_radius_draw,
      tw.brush.strength,
      tw.press_path,
      tw.brush.press_path,
      tw.pointer_path,
      tw.brush.stick,
      state->gestures.modal_running,
      tw.win && !BLI_listbase_is_empty(&WM_window_get_active_screen(tw.win)->regionbase));
  fflush(stdout);
  return OPERATOR_FINISHED;
}

static void WM_OT_xr_debug_brush(wmOperatorType *ot)
{
  ot->name = "XR Debug Brush";
  ot->idname = "WM_OT_xr_debug_brush";
  ot->exec = debug_brush_exec;
  rna::StructBuilder srna = ot->srna;
  srna.add_bool("grip").default_value(false);
  srna.add_int("hand").default_value(1).range(0, 1);
  srna.add_float_array("loc", 3).range(-1e6f, 1e6f);
  srna.add_float_array("dir", 3).range(-1e6f, 1e6f);
  srna.add_float("trigger").range(0.0f, 1.0f);
  srna.add_int("button").default_value(0).range(-2, 2);
  srna.add_int("grab").default_value(0).range(-1, 1);
}

static wmOperatorStatus debug_panels_exec(bContext *C, wmOperator * /*op*/)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  FILE *f = debug_open("xr_panels.json");
  if (!wm->xr.runtime) {
    fprintf(f, "null");
    fclose(f);
    return OPERATOR_FINISHED;
  }
  const wmXrSessionState &state = wm->xr.runtime->session_state;
  const wmXrUiPanelState &ui = state.ui_panel;
  auto mat = [&](const float m[4][4]) {
    fprintf(f, "[");
    for (int i = 0; i < 16; i++) {
      fprintf(f, "%s%f", i ? "," : "", m[i / 4][i % 4]);
    }
    fprintf(f, "]");
  };
  const wmDrag *drag = wm->runtime->drags.first();
  fprintf(f,
          "{\"drag\":%d,\"drop\":\"%s\",\"drag_path\":\"%s\",\"drag_panel\":%d,\"tw_drag\":\"%s\","
          "\"tw_ready\":%d,\"tw_popup\":%d,\"tw_busy\":%d,\"keyboard\":%d,\"radial\":%d,"
          "\"overlay\":[%f,%f,%f],\"windows\":%d,\"panels\":[",
          drag != nullptr,
          (drag && drag->drop_state.active_dropbox && drag->drop_state.active_dropbox->ot) ?
              drag->drop_state.active_dropbox->ot->idname :
              "",
          ui.drag_path,
          ui.drag_panel,
          state.tool_window.drag_path,
          state.tool_window.drag_is_ready,
          state.tool_window.has_popup,
          state.tool_window.is_busy,
          ui.keyboard.is_visible,
          ui.radial.buttons_len,
          UNPACK3(state.tool_window.overlay_location),
          BLI_listbase_count(&wm->windows));
  bool first = true;
  for (int i = 0; i < XR_UI_PANELS_MAX; i++) {
    const wmXrUiPanel &p = ui.panels[i];
    if (!p.win) {
      continue;
    }
    const bScreen *screen = WM_window_get_active_screen(p.win);
    fprintf(
        f,
        "%s{\"index\":%d,\"winid\":%d,\"editor\":%d,\"tool\":%d,\"popup\":%d,\"size\":[%f,%f],"
        "\"win_size\":[%d,%d],\"cursor\":[%d,%d],\"press\":\"%s\",\"press_type\":%d,\"scale\":%f,"
        "\"ui_scale\":%f,\"tb_px\":%f,\"tb_size\":[%d,%d],\"popup_rect\":[%d,%d,%d,%d],"
        "\"margin\":%d,\"bar\":\"%s\",\"anchor\":%d,\"tb_visible\":%d,\"grab\":\"%s\",\"mat\":",
        first ? "" : ",",
        i,
        p.win->winid,
        wm_xr_editor_from_window(ui, p.win),
        p.win == state.tool_window.win,
        !BLI_listbase_is_empty(&screen->regionbase),
        UNPACK2(p.size),
        UNPACK2(p.win_size),
        UNPACK2(p.cursor_xy),
        p.press_path,
        p.press_type,
        p.scale,
        p.win->runtime->xr_ui_scale,
        p.toolbar.px_size,
        UNPACK2(p.toolbar.size_px),
        p.popup_rect.xmin,
        p.popup_rect.xmax,
        p.popup_rect.ymin,
        p.popup_rect.ymax,
        p.win->runtime->xr_popup_margin,
        p.win->runtime->xr_panel_idname.c_str(),
        p.anchor,
        p.toolbar.is_visible,
        p.grab_path);
    first = false;
    mat(p.mat_base);
    fprintf(f, ",\"tb_mat\":");
    mat(p.toolbar.mat_base);
    fprintf(f, ",\"buttons\":{");
    for (int b = 0; b < p.toolbar.buttons_len; b++) {
      const wmXrUiButton &button = p.toolbar.buttons[b];
      fprintf(f,
              "%s\"%s\":[%d,%d]",
              b ? "," : "",
              button.label,
              (button.rect.xmin + button.rect.xmax) / 2,
              (button.rect.ymin + button.rect.ymax) / 2);
    }
    fprintf(f, "}}");
  }
  auto surface = [&](const char *name, const wmXrUiSurface &surf) {
    fprintf(f,
            "\"%s\":{\"visible\":%d,\"px\":%f,\"size\":[%d,%d],\"mat\":",
            name,
            surf.is_visible,
            surf.px_size,
            UNPACK2(surf.size_px));
    mat(surf.mat_base);
    fprintf(f, ",\"buttons\":[");
    for (int b = 0; b < surf.buttons_len; b++) {
      const wmXrUiButton &button = surf.buttons[b];
      std::string label;
      for (const char *c = button.label; *c; c++) {
        if (ELEM(*c, '"', '\\')) {
          label += '\\';
        }
        label += *c;
      }
      fprintf(f,
              "%s[\"%s\",%d,%d,%d]",
              b ? "," : "",
              label.c_str(),
              int(button.flag),
              (button.rect.xmin + button.rect.xmax) / 2,
              (button.rect.ymin + button.rect.ymax) / 2);
    }
    fprintf(f, "]}");
  };
  fprintf(f, "],");
  surface("message", ui.message);
  fprintf(f, ",");
  surface("keys", ui.keyboard);
  fprintf(f, ",");
  surface("hints_right", ui.hints[1]);
  const wmXrToolWindowState &tw = state.tool_window;
  bool touch[2] = {false, false};
  for (const wmXrController &controller : state.controllers) {
    touch[STREQ(controller.subaction_path, "/user/hand/right")] = controller.ui_touch.is_touching;
  }
  fprintf(f,
          ",\"touch\":[%d,%d],\"pinch\":%d,\"haptic\":%d,\"box\":%d,\"box_dim\":[%f,%f,%f],\"box_"
          "loc\":[%f,%f,%f],\"eyedropper\":%d,"
          "\"eyedropper_target\":%d,\"text_edit\":%d}",
          touch[0],
          touch[1],
          ui.pinch.is_active,
          haptic_count[0],
          tw.drag_has_box,
          UNPACK3(tw.drag_box_dimensions),
          UNPACK3(tw.drag_box_mat[3]),
          ui.eyedropper_win != nullptr,
          ui.eyedropper_target ? ui.eyedropper_target->winid : -1,
          tw.is_text_edit);
  fclose(f);
  return OPERATOR_FINISHED;
}

static void WM_OT_xr_debug_panels(wmOperatorType *ot)
{
  ot->name = "XR Debug Panels";
  ot->idname = "WM_OT_xr_debug_panels";
  ot->exec = debug_panels_exec;
}

/** Ends the running modal operators through their cancel callbacks, as when the session ends. */
static wmOperatorStatus debug_cancel_exec(bContext *C, wmOperator * /*op*/)
{
  wmWindow *win = CTX_wm_manager(C)->windows.first();
  wmWindow *win_prev = CTX_wm_window(C);
  CTX_wm_window_set(C, win);
  WM_event_remove_handlers(C, &win->runtime->modalhandlers);
  CTX_wm_window_set(C, win_prev);
  return OPERATOR_FINISHED;
}

static void WM_OT_xr_debug_cancel(wmOperatorType *ot)
{
  ot->name = "XR Debug Cancel";
  ot->idname = "WM_OT_xr_debug_cancel";
  ot->exec = debug_cancel_exec;
}

/** End the session like the headset does it (Quest: quit in the system menu): without going
 * through the operator that toggles the session. */
static wmOperatorStatus debug_end_exec(bContext *C, wmOperator * /*op*/)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  if (!wm->xr.runtime) {
    return OPERATOR_CANCELLED;
  }
  GHOST_XrSessionEnd(wm->xr.runtime->ghost_context);
  return OPERATOR_FINISHED;
}

static void WM_OT_xr_debug_end(wmOperatorType *ot)
{
  ot->name = "XR Debug End";
  ot->idname = "WM_OT_xr_debug_end";
  ot->exec = debug_end_exec;
}

void wm_xr_test_controller_apply(wmXrController &controller)
{
  debug_controller_apply(controller);
  debug_aim_apply(controller);
}

void wm_xr_test_operatortypes_register()
{
  WM_operatortype_append(WM_OT_xr_debug_panels);
  WM_operatortype_append(WM_OT_xr_debug_cancel);
  WM_operatortype_append(WM_OT_xr_debug_end);
  WM_operatortype_append(WM_OT_xr_debug_brush);
  WM_operatortype_append(WM_OT_xr_debug_input);
  WM_operatortype_append(WM_OT_xr_debug_action);
  WM_operatortype_append(WM_OT_xr_debug_gesture);
}

}  // namespace blender
