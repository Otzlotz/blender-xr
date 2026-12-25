/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Motion Tools (experimental)
 *
 * Tools for the hands that use the way the hand moves through the air while the trigger is held
 * (#eXrMotionTool). They only connect the hand with what Blender has already:
 *
 * - Draw: the "Draw" tool of curves, with the points from the hand instead of the mouse.
 * - Scrub: changing the current frame, like dragging in the timeline.
 * - Breakdown, Push, Relax, Blend to Neighbor: the operators of pose mode, pulling the hand
 *   sideways replaces moving the mouse.
 *
 * They run as part of #WM_OT_xr_hand_tool.
 */

#include <cfloat>

#include "BLI_listbase.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_rotation_c.hh"
#include "BLI_math_vector.hh"
#include "BLI_string.hh"
#include "BLI_vector.hh"

#include "BKE_context.hh"
#include "BKE_layer.hh"
#include "BKE_lib_id.hh"
#include "BKE_report.hh"

#include "DEG_depsgraph.hh"

#include "DNA_action_types.h"
#include "DNA_armature_types.h"
#include "DNA_curve_types.h"
#include "DNA_grease_pencil_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"

#include "ED_armature.hh"
#include "ED_keyframes_keylist.hh"
#include "ED_screen.hh"
#include "ED_sequencer.hh"
#include "ED_undo.hh"

#include "RNA_access.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "wm_xr_intern.hh"
#include "wm_xr_model.hh"

namespace blender {

/* Sizes in real meters, multiplied by the world scale of the session (#wm_xr_direct_scale). */

/** Movement before anything happens, a shorter one is a tap that only selects. */
static constexpr float motion_threshold = 0.015f;
/** Draw: distance between two points of the stroke. */
static constexpr float motion_draw_spacing = 0.002f;
/** Draw: the curve may differ this much from the hand, that also removes the shaking. */
static constexpr float motion_draw_error = 0.003f;
/** Draw: a stroke that ends this close to its start is closed, if it is long enough. */
static constexpr float motion_draw_close_distance = 0.02f;
static constexpr float motion_draw_close_length = 0.15f;
/** Draw: trigger value for the full pressure, few people squeeze it completely. */
static constexpr float motion_draw_pressure_max = 0.85f;
/** Scrub: movement for one frame. */
static constexpr float motion_scrub_frame = 0.005f;
/** Pose: movement from 0 to 100 %. */
static constexpr float motion_slide_range = 0.3f;
/** Radius of a curve after turning its thickness on. */
static constexpr float motion_curve_radius = 0.01f;
/** Shift (B/Y held): the hand has to move farther for the same change. */
static constexpr float motion_precision = 0.2f;

struct wmXrMotion {
  int tool;
  int hand;
  char user_path[64];
  /** Where the trigger was pressed, then (once started) where the threshold was passed. */
  float3 origin;
  float3 tip;
  /** To the right as seen by the viewer when the trigger was pressed (world space). */
  float3 right;
  float scale;
  /** The hand moved far enough, it is not a tap. */
  bool is_started = false;
  /** It can't do anything, e.g. there are no keyframes. */
  bool is_failed = false;
  /** To notice when something else changed the scene. */
  const void *undo_step = nullptr;
  char label[64] = "";

  /* Draw: points in world space. */
  Vector<float3> stroke;
  Vector<float> stroke_pressure;

  /* Scrub. */
  Scene *scene = nullptr;
  int frame_start = 0;
  float subframe_start = 0.0f;
  int frame = 0;
  /** Sorted frames of the keyframes. */
  Vector<float> keys;

  PoseSlideSession *slide = nullptr;
  float slide_factor = 0.0f;
  XrLiveRate rate;
};

/* -------------------------------------------------------------------- */
/** \name Tools
 * \{ */

bool wm_xr_motion_tool_is(const int tool)
{
  return tool >= XR_MOTION_TOOL_FIRST && tool <= XR_MOTION_TOOL_LAST;
}

bool wm_xr_motion_tool_supported(const wmXrSessionState *state, const int tool)
{
  const int ctx_mode = state->tools.ctx_mode;
  switch (eXrMotionTool(tool)) {
    case XR_MOTION_TOOL_DRAW:
      return ELEM(ctx_mode, CTX_MODE_EDIT_CURVE, CTX_MODE_EDIT_CURVES);
    case XR_MOTION_TOOL_SCRUB:
      return state->tools.hand_tools_supported;
    case XR_MOTION_TOOL_BREAKDOWN:
    case XR_MOTION_TOOL_PUSH:
    case XR_MOTION_TOOL_RELAX:
    case XR_MOTION_TOOL_BLEND_NEIGHBOR:
      return ctx_mode == CTX_MODE_POSE;
  }
  return false;
}

const char *wm_xr_motion_tool_label(const int tool)
{
  switch (eXrMotionTool(tool)) {
    case XR_MOTION_TOOL_DRAW:
      return "Draw";
    case XR_MOTION_TOOL_SCRUB:
      return "Scrub";
    case XR_MOTION_TOOL_BREAKDOWN:
      return "Breakdown";
    case XR_MOTION_TOOL_PUSH:
      return "Push";
    case XR_MOTION_TOOL_RELAX:
      return "Relax";
    case XR_MOTION_TOOL_BLEND_NEIGHBOR:
      return "Blend to Neighbor";
  }
  return "";
}

const char *wm_xr_motion_tool_hint(const int tool)
{
  switch (eXrMotionTool(tool)) {
    case XR_MOTION_TOOL_DRAW:
      return "Tap: select, drag: draw";
    case XR_MOTION_TOOL_SCRUB:
      return "Pull sideways: time";
    case XR_MOTION_TOOL_BREAKDOWN:
      return "Pull sideways: breakdown";
    case XR_MOTION_TOOL_PUSH:
      return "Pull sideways: push";
    case XR_MOTION_TOOL_RELAX:
      return "Pull sideways: relax";
    case XR_MOTION_TOOL_BLEND_NEIGHBOR:
      return "Pull sideways: blend";
  }
  return "";
}

/** Movement to the right since the start in real meters. */
static float wm_xr_motion_distance(const wmXrMotion &motion)
{
  return math::dot(motion.tip - motion.origin, motion.right) / motion.scale;
}

static bool wm_xr_motion_use_shift(const wmXrSessionState *state)
{
  return (wm_xr_ui_panel_modifier_for_hands(state->ui_panel) & KM_SHIFT) != 0;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Draw
 * \{ */

static void wm_xr_motion_draw_add(const wmXrSessionState *state, wmXrMotion &motion)
{
  if (!motion.stroke.is_empty() &&
      math::distance(motion.stroke.last(), motion.tip) < motion_draw_spacing * motion.scale)
  {
    return;
  }
  float pressure = 1.0f;
  for (const wmXrController &controller : state->controllers) {
    if (STREQ(controller.subaction_path, motion.user_path) && controller.trigger_value > 0.0f) {
      pressure = min_ff(controller.trigger_value / motion_draw_pressure_max, 1.0f);
    }
  }
  motion.stroke.append(motion.tip);
  motion.stroke_pressure.append(pressure);
}

/** Create the curve, in the active curve object. */
static bool wm_xr_motion_draw_finish(bContext *C, const wmXrMotion &motion)
{
  const Object *obedit = CTX_data_edit_object(C);
  if (!obedit || motion.stroke.size() < 2) {
    return false;
  }
  float length = 0.0f;
  for (const int i : motion.stroke.index_range().drop_front(1)) {
    length += math::distance(motion.stroke[i - 1], motion.stroke[i]);
  }
  const bool is_cyclic = length > motion_draw_close_length * motion.scale &&
                         math::distance(motion.stroke.first(), motion.stroke.last()) <
                             motion_draw_close_distance * motion.scale;
  const float object_scale = max_ff(mat4_to_scale(obedit->object_to_world().ptr()), 1e-6f);
  const char *idname = (obedit->type == OB_CURVES) ? "CURVES_OT_draw" : "CURVE_OT_draw";
  return wm_xr_model_operator_call(C, idname, [&](PointerRNA &ptr) {
    RNA_float_set(&ptr, "error_threshold", motion_draw_error * motion.scale / object_scale);
    RNA_boolean_set(&ptr, "use_cyclic", is_cyclic);
    RNA_boolean_set(&ptr, "wait_for_input", false);
    for (const int i : motion.stroke.index_range()) {
      PointerRNA itemptr;
      RNA_collection_add(&ptr, "stroke", &itemptr);
      RNA_float_set_array(&itemptr, "location", motion.stroke[i]);
      RNA_float_set(&itemptr, "pressure", motion.stroke_pressure[i]);
    }
  });
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Scrub
 * \{ */

/** Frames of the keyframes that are shown for the active object, like jumping to keyframes. */
static Vector<float> wm_xr_motion_scrub_keys(const bContext *C, Scene *scene)
{
  Vector<float> frames;
  /* Only of the selected bones and layers, of all if they have none. */
  for (const bool only_selected : {(scene->flag & SCE_KEYS_NO_SELONLY) == 0, false}) {
    bDopeSheet ads = {nullptr};
    if (only_selected) {
      ads.filterflag |= ADS_FILTER_ONLYSEL;
    }
    AnimKeylist *keylist = ED_keylist_create();
    scene_to_keylist(&ads, scene, keylist, 0, {-FLT_MAX, FLT_MAX});
    if (Object *ob = CTX_data_active_object(C)) {
      ob_to_keylist(&ads, ob, keylist, 0, {-FLT_MAX, FLT_MAX});
      if (ob->type == OB_GREASE_PENCIL) {
        grease_pencil_data_block_to_keylist(
            nullptr, id_cast<const GreasePencil *>(ob->data), keylist, 0, only_selected);
      }
    }
    ED_keylist_prepare_for_direct_access(keylist);
    for (const ActKeyColumn &column : *ED_keylist_listbase(keylist)) {
      frames.append(column.cfra);
    }
    ED_keylist_free(keylist);
    if (!frames.is_empty()) {
      break;
    }
  }
  return frames;
}

static void wm_xr_motion_scrub_set(bContext *C,
                                   Scene *scene,
                                   const int frame,
                                   const float subframe)
{
  if (scene->r.cfra == frame && scene->r.subframe == subframe) {
    return;
  }
  scene->r.cfra = frame;
  scene->r.subframe = subframe;
  FRAMENUMBER_MIN_CLAMP(scene->r.cfra);
  ed::vse::sync_active_scene_and_time_with_scene_strip(*C);
  DEG_id_tag_update(&scene->id, ID_RECALC_FRAME_CHANGE);
  WM_event_add_notifier(C, NC_SCENE | ND_FRAME, scene);
}

static void wm_xr_motion_scrub_update(bContext *C,
                                      const wmXrSessionState *state,
                                      wmXrMotion &motion)
{
  Scene *scene = motion.scene;
  float frame = float(motion.frame_start) + wm_xr_motion_distance(motion) / motion_scrub_frame;
  /* Not farther than the playback goes, but never jump away from where it starts. */
  frame = clamp_f(frame,
                  float(min_ii(scene->playback_start(), motion.frame_start)),
                  float(max_ii(scene->playback_end(), motion.frame_start)));
  if (wm_xr_motion_use_shift(state) && !motion.keys.is_empty()) {
    float closest = motion.keys.first();
    for (const float key : motion.keys) {
      if (fabsf(key - frame) < fabsf(closest - frame)) {
        closest = key;
      }
    }
    frame = closest;
  }
  const int frame_new = round_fl_to_int(frame);
  SNPRINTF(motion.label, "Frame %d", frame_new);
  if (frame_new == motion.frame) {
    return;
  }
  /* Feel the keyframes when passing or reaching them. */
  const float2 passed = (frame_new > motion.frame) ? float2(motion.frame, frame_new) :
                                                     float2(frame_new - 1, motion.frame - 1);
  for (const float key : motion.keys) {
    if (key > passed.x + 0.5f && key < passed.y + 0.5f) {
      wm_xr_tools_haptic(&CTX_wm_manager(C)->xr, state, motion.user_path, XR_HAPTIC_SNAP);
      break;
    }
  }
  motion.frame = frame_new;
  wm_xr_motion_scrub_set(C, scene, frame_new, 0.0f);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Poses
 * \{ */

static PoseSlideType wm_xr_motion_slide_type(const int tool)
{
  switch (tool) {
    case XR_MOTION_TOOL_PUSH:
      return PoseSlideType::Push;
    case XR_MOTION_TOOL_RELAX:
      return PoseSlideType::Relax;
    case XR_MOTION_TOOL_BLEND_NEIGHBOR:
      return PoseSlideType::BlendToNeighbor;
    default:
      return PoseSlideType::Breakdown;
  }
}

static void wm_xr_motion_slide_update(bContext *C,
                                      const wmXrSessionState *state,
                                      wmXrMotion &motion)
{
  const float amount = wm_xr_motion_distance(motion) / motion_slide_range *
                       (wm_xr_motion_use_shift(state) ? motion_precision : 1.0f);
  /* Breakdown and blend start in the middle: left is the previous keyframe, right the next one.
   * The other two only have an amount. */
  const bool has_sides = ELEM(
      motion.tool, XR_MOTION_TOOL_BREAKDOWN, XR_MOTION_TOOL_BLEND_NEIGHBOR);
  const float factor = clamp_f(has_sides ? 0.5f + amount : fabsf(amount), 0.0f, 1.0f);
  /* The end of the range can't be seen, but felt. */
  const bool is_end = ELEM(factor, 0.0f, 1.0f);
  if (is_end && !ELEM(motion.slide_factor, 0.0f, 1.0f)) {
    wm_xr_tools_haptic(&CTX_wm_manager(C)->xr, state, motion.user_path, XR_HAPTIC_SNAP);
  }
  motion.slide_factor = factor;

  const char *name = wm_xr_motion_tool_label(motion.tool);
  if (motion.tool == XR_MOTION_TOOL_BLEND_NEIGHBOR) {
    /* The operator changes nothing in the middle. */
    SNPRINTF(motion.label,
             "%s %d%%",
             factor < 0.5f ? "Previous" : "Next",
             round_fl_to_int(fabsf(factor - 0.5f) * 200.0f));
  }
  else {
    SNPRINTF(motion.label, "%s %d%%", name, round_fl_to_int(factor * 100.0f));
  }
  if (motion.rate.is_due()) {
    motion.rate.begin();
    ED_pose_slide_update(C, motion.slide, factor);
    motion.rate.end();
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Gesture
 * \{ */

/** Nothing else changed the scene since the start, e.g. undo in a desktop window. */
static bool wm_xr_motion_is_valid(const bContext *C, const wmXrMotion &motion)
{
  return motion.undo_step == wm_xr_tools_undo_step_get(C) &&
         (!motion.scene || motion.scene == CTX_data_scene(C));
}

wmXrMotion *wm_xr_motion_begin(const bContext *C,
                               wmXrSessionState *state,
                               const int tool,
                               const char *user_path,
                               const float3 &tip)
{
  wmXrMotion *motion = MEM_new<wmXrMotion>(__func__);
  motion->tool = tool;
  motion->hand = wm_xr_direct_hand_index(user_path);
  STRNCPY(motion->user_path, user_path);
  motion->origin = motion->tip = tip;
  motion->scale = wm_xr_direct_scale(CTX_wm_manager(C), state);
  float viewer_mat[3][3];
  quat_to_mat3(viewer_mat, state->viewer_pose.orientation_quat);
  motion->right = math::normalize(float3(viewer_mat[0]));
  motion->undo_step = wm_xr_tools_undo_step_get(C);
  state->tools.motions[motion->hand] = motion;
  return motion;
}

/** The hand moved far enough. */
static void wm_xr_motion_start(bContext *C,
                               const wmXrSessionState *state,
                               wmXrMotion &motion,
                               ReportList *reports)
{
  motion.is_started = true;
  if (motion.tool == XR_MOTION_TOOL_DRAW) {
    wm_xr_tools_haptic(&CTX_wm_manager(C)->xr, state, motion.user_path, XR_HAPTIC_GRAB);
    return;
  }
  /* Without a jump by the length of the threshold. */
  motion.origin = motion.tip;
  if (ED_screen_animation_playing(CTX_wm_manager(C))) {
    /* The playback would go on from the new frame, and overwrite the pose. */
    ED_screen_animation_play(C, 0, 0);
  }
  if (motion.tool == XR_MOTION_TOOL_SCRUB) {
    motion.scene = CTX_data_scene(C);
    motion.frame_start = motion.frame = motion.scene->r.cfra;
    motion.subframe_start = motion.scene->r.subframe;
    motion.keys = wm_xr_motion_scrub_keys(C, motion.scene);
  }
  else {
    motion.slide = ED_pose_slide_begin(C, wm_xr_motion_slide_type(motion.tool), reports);
    if (!motion.slide) {
      motion.is_failed = true;
      return;
    }
  }
  wm_xr_tools_haptic(&CTX_wm_manager(C)->xr, state, motion.user_path, XR_HAPTIC_GRAB);
}

void wm_xr_motion_update(bContext *C,
                         wmXrSessionState *state,
                         wmXrMotion *motion,
                         const float3 &tip,
                         ReportList *reports)
{
  if (motion->is_failed) {
    return;
  }
  if (!wm_xr_motion_is_valid(C, *motion)) {
    motion->is_failed = true;
    motion->label[0] = '\0';
    motion->stroke.clear();
    return;
  }
  motion->tip = tip;
  if (motion->tool == XR_MOTION_TOOL_DRAW) {
    /* Also before it starts, so that the curve begins where the trigger was pressed. */
    wm_xr_motion_draw_add(state, *motion);
  }
  if (!motion->is_started) {
    const float distance = (motion->tool == XR_MOTION_TOOL_DRAW) ?
                               math::distance(tip, motion->origin) / motion->scale :
                               fabsf(wm_xr_motion_distance(*motion));
    if (distance < motion_threshold) {
      return;
    }
    wm_xr_motion_start(C, state, *motion, reports);
    if (motion->is_failed) {
      return;
    }
  }
  if (motion->tool == XR_MOTION_TOOL_SCRUB) {
    wm_xr_motion_scrub_update(C, state, *motion);
  }
  else if (motion->slide) {
    wm_xr_motion_slide_update(C, state, *motion);
  }
}

bool wm_xr_motion_is_tap(const wmXrMotion *motion)
{
  return !motion->is_started && !motion->is_failed;
}

bool wm_xr_motion_finish(bContext *C, wmXrMotion *motion)
{
  if (!motion->is_started || motion->is_failed || !wm_xr_motion_is_valid(C, *motion)) {
    return false;
  }
  if (motion->tool == XR_MOTION_TOOL_DRAW) {
    return wm_xr_motion_draw_finish(C, *motion);
  }
  if (motion->tool == XR_MOTION_TOOL_SCRUB) {
    if (motion->frame != motion->frame_start) {
      /* One step for several movements, like in the timeline. */
      ED_undo_grouped_push(C, "Frame Change");
    }
    return false;
  }
  if (motion->slide) {
    /* The latest input may have been skipped. */
    ED_pose_slide_update(C, motion->slide, motion->slide_factor);
    ED_pose_slide_end(C, motion->slide, PoseSlideEnd::Confirm);
    motion->slide = nullptr;
    return true;
  }
  return false;
}

void wm_xr_motion_cancel(bContext *C, wmXrMotion *motion)
{
  if (motion->is_started && !motion->is_failed && wm_xr_motion_is_valid(C, *motion)) {
    if (motion->scene) {
      wm_xr_motion_scrub_set(C, motion->scene, motion->frame_start, motion->subframe_start);
    }
    if (motion->slide) {
      ED_pose_slide_end(C, motion->slide, PoseSlideEnd::Cancel);
      motion->slide = nullptr;
    }
  }
  motion->is_failed = true;
  motion->label[0] = '\0';
  motion->stroke.clear();
}

void wm_xr_motion_free(bContext *C, wmXrSessionState *state, wmXrMotion *motion)
{
  if (!motion) {
    return;
  }
  if (motion->slide) {
    ED_pose_slide_end(C, motion->slide, PoseSlideEnd::Discard);
  }
  if (state && state->tools.motions[motion->hand] == motion) {
    state->tools.motions[motion->hand] = nullptr;
  }
  MEM_delete(motion);
}

const char *wm_xr_motion_label(const wmXrSessionState *state, const int hand)
{
  const wmXrMotion *motion = state->tools.motions[hand];
  return (motion && motion->label[0]) ? motion->label : nullptr;
}

Span<float3> wm_xr_motion_stroke(const wmXrSessionState *state, const int hand)
{
  const wmXrMotion *motion = state->tools.motions[hand];
  return motion ? motion->stroke.as_span() : Span<float3>();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Menu Commands
 * \{ */

/** Turn the bevel on or off, without it a drawn curve is only a line. */
static void wm_xr_motion_curve_thickness_toggle(bContext *C,
                                                wmOperator *op,
                                                const wmXrSessionState *state)
{
  Object *ob = CTX_data_active_object(C);
  if (!ob || ob->type != OB_CURVES_LEGACY ||
      !BKE_id_is_editable(CTX_data_main(C), static_cast<const ID *>(ob->data)))
  {
    BKE_report(op->reports, RPT_WARNING, "Select a curve object");
    return;
  }
  Curve *cu = id_cast<Curve *>(ob->data);
  if (cu->bevel_radius > 0.0f) {
    cu->bevel_radius = 0.0f;
  }
  else {
    const float object_scale = max_ff(mat4_to_scale(ob->object_to_world().ptr()), 1e-6f);
    cu->bevel_radius = motion_curve_radius * wm_xr_direct_scale(CTX_wm_manager(C), state) /
                       object_scale;
    if (cu->flag & CU_3D) {
      /* All around, not only a half pipe. */
      cu->flag &= ~(CU_FRONT | CU_BACK);
    }
  }
  DEG_id_tag_update(&cu->id, ID_RECALC_GEOMETRY);
  WM_event_add_notifier(C, NC_GEOM | ND_DATA, cu);
  ED_undo_push(C, "Curve Thickness");
}

static void wm_xr_motion_armature_mirror_toggle(bContext *C)
{
  Object *ob = CTX_data_active_object(C);
  if (!ob || ob->type != OB_ARMATURE) {
    return;
  }
  if (ob->mode == OB_MODE_POSE && ob->pose) {
    ob->pose->flag ^= POSE_MIRROR_EDIT;
  }
  else {
    id_cast<bArmature *>(ob->data)->flag ^= ARM_MIRROR_EDIT;
  }
  WM_event_add_notifier(C, NC_GEOM | ND_DATA, ob->data);
}

/** Motion paths of the selected bones or objects. */
static void wm_xr_motion_path_command(bContext *C, wmOperator *op, const int command)
{
  const bool is_pose = CTX_data_mode_enum(C) == CTX_MODE_POSE;
  if (command == XR_UI_COMMAND_MOTION_PATH_CALCULATE) {
    if (!wm_xr_model_operator_call(
            C, is_pose ? "POSE_OT_paths_calculate" : "OBJECT_OT_paths_calculate", nullptr))
    {
      BKE_report(op->reports, RPT_WARNING, "Select something to calculate the motion path of");
    }
    return;
  }
  if (command == XR_UI_COMMAND_MOTION_PATH_UPDATE) {
    wm_xr_model_operator_call(
        C, is_pose ? "POSE_OT_paths_update" : "OBJECT_OT_paths_update", nullptr);
    return;
  }
  wm_xr_model_operator_call(
      C, is_pose ? "POSE_OT_paths_clear" : "OBJECT_OT_paths_clear", [](PointerRNA &ptr) {
        RNA_boolean_set(&ptr, "only_selected", false);
      });
}

bool wm_xr_motion_command_exec(bContext *C,
                               wmOperator *op,
                               wmXrSessionState *state,
                               const int command)
{
  switch (command) {
    case XR_UI_COMMAND_CURVE_THICKNESS:
      wm_xr_motion_curve_thickness_toggle(C, op, state);
      return true;
    case XR_UI_COMMAND_TRANSFORM_SIZE:
      state->tools.transform_size = !state->tools.transform_size;
      return true;
    case XR_UI_COMMAND_ARMATURE_MIRROR_X:
      wm_xr_motion_armature_mirror_toggle(C);
      return true;
    case XR_UI_COMMAND_POSE_PASTE_FLIPPED:
      wm_xr_model_operator_call(
          C, "POSE_OT_paste", [](PointerRNA &ptr) { RNA_boolean_set(&ptr, "flipped", true); });
      return true;
    case XR_UI_COMMAND_MOTION_PATH_CALCULATE:
    case XR_UI_COMMAND_MOTION_PATH_UPDATE:
    case XR_UI_COMMAND_MOTION_PATH_CLEAR:
      wm_xr_motion_path_command(C, op, command);
      return true;
    default:
      return false;
  }
}

bool wm_xr_motion_command_keeps_menu(const int command)
{
  return ELEM(command,
              XR_UI_COMMAND_CURVE_THICKNESS,
              XR_UI_COMMAND_TRANSFORM_SIZE,
              XR_UI_COMMAND_ARMATURE_MIRROR_X);
}

/** \} */

}  // namespace blender
