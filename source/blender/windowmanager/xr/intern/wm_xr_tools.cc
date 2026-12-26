/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Tools (experimental)
 *
 * VR tools for building a scene without leaving the headset:
 * - #WM_OT_xr_transform_grab: select with a tap, or drag the selection with the controller to
 *   move/rotate it, with both hands also scale it. Based on `xr-dev` (commit 5370da566e), extended
 *   with a precision mode (virtual Shift, the movement is damped), axis constraints and snapping to
 *   increments or geometry with the snap settings of the scene (virtual Ctrl inverts them, the
 *   radial menu changes them, see `wm_xr_snap.cc`). In pose mode it moves the selected bones,
 *   connected bones turn towards the hand. In edit mode it moves the points of all objects in edit
 *   mode (see `wm_xr_points.hh` for what is not a mesh). There and in object mode it uses the
 *   proportional editing settings of the scene, the thumbstick changes the size.
 * - #WM_OT_xr_ui_command: runs commands of VR-only buttons that need a context (undo, save, add
 *   objects, ...), queued by the radial and wrist menus (see `wm_xr_ui_panel.cc`).
 *
 * There are no modes to switch between, every button does the same everywhere, see
 * #wm_xr_tools_action_is_allowed():
 * - Trigger: use the tool, which is the one in the hand or the active Blender tool
 *   (#wm_xr_tools_trigger_uses_blender()). The empty hand selects with a tap and drags what it
 *   points at or touches, with both hands it also scales.
 * - Grip: hold on to the world and pull yourself through it, with both hands scale it.
 * - B/Y: context menu, or cancel the running grab, hand tool or Blender operator.
 * - A/X: undo and redo.
 * - Thumbstick: fly and turn, a click opens the menus.
 */

#include <algorithm>
#include <memory>
#include <optional>
#include <string>

#include "BLI_array.hh"
#include "BLI_bounds.hh"
#include "BLI_kdtree_new.hh"
#include "BLI_listbase.hh"
#include "BLI_map.hh"
#include "BLI_math_base.hh"
#include "BLI_math_constants.hh"
#include "BLI_math_geom_c.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_rotation_c.hh"
#include "BLI_math_vector.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_rand.hh"
#include "BLI_string.hh"
#include "BLI_task.hh"
#include "BLI_time.hh"
#include "BLI_vector.hh"

#include "ANIM_action.hh"
#include "ANIM_animdata.hh"
#include "ANIM_armature.hh"
#include "ANIM_keyframing.hh"
#include "ANIM_rna.hh"

#include "BKE_anim_data.hh"
#include "BKE_armature.hh"
#include "BKE_context.hh"
#include "BKE_editmesh.hh"
#include "BKE_fcurve.hh"
#include "BKE_global.hh"
#include "BKE_layer.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_object.hh"
#include "BKE_report.hh"
#include "BKE_screen.hh"
#include "BKE_undo_system.hh"
#include "BKE_wm_runtime.hh"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_build.hh"
#include "DEG_depsgraph_query.hh"

#include "DNA_action_types.h"
#include "DNA_anim_types.h"
#include "DNA_armature_types.h"
#include "DNA_mesh_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_screen_types.h"
#include "DNA_space_types.h"
#include "DNA_userdef_types.h"
#include "DNA_view3d_types.h"
#include "DNA_workspace_types.h"

#include "ED_image.hh"
#include "ED_mesh.hh"
#include "ED_object.hh"
#include "ED_screen.hh"
#include "ED_transform.hh"
#include "ED_undo.hh"

#include "MEM_guardedalloc.h"

#include "RNA_access.hh"
#include "RNA_builder.hh"
#include "RNA_define.hh"
#include "RNA_path.hh"

#include "WM_api.hh"
#include "WM_toolsystem.hh"
#include "WM_types.hh"

#include "bmesh.hh"

#include "wm_event_system.hh"
#include "wm_xr_intern.hh"
#include "wm_xr_model.hh"
#include "wm_xr_points.hh"
#include "wm_xr_test_input.hh"

namespace blender {

static const char *ot_idname_teleport = "WM_OT_xr_navigation_teleport";
static const char *ot_idname_nav_grab = "WM_OT_xr_navigation_grab";
static const char *ot_idname_transform = "WM_OT_xr_transform_grab";
static const char *ot_idname_command = "WM_OT_xr_ui_command";
static const char *ot_idname_hand_tool = "WM_OT_xr_hand_tool";

/** Movement factor of the precision mode (virtual Shift). */
static constexpr float tools_precision_factor = 0.2f;
/** Movement (real meters) and rotation (radians) of the hand that turn a tap into dragging. */
static constexpr float tools_drag_distance = 0.015f;
static constexpr float tools_drag_angle = DEG2RADF(6.0f);
/** Steps of the falloff for which the partial transform of proportional editing is computed. */
static constexpr int tools_falloff_steps = 32;
/** Pressing a handle for a shorter time (seconds) without moving selects what is behind it. */
static constexpr double tools_handle_tap_time = 0.35;

/* -------------------------------------------------------------------- */
/** \name Utilities
 * \{ */

static bool wm_xr_tools_sessionactive_poll(bContext *C)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  return WM_xr_session_is_ready(&wm->xr);
}

static bool wm_xr_tools_test_event(const wmOperator *op, const wmEvent *event)
{
  if (event->type != EVT_XR_ACTION) {
    return false;
  }
  const wmXrActionData *actiondata = static_cast<const wmXrActionData *>(event->customdata);
  return actiondata && actiondata->ot == op->type;
}

static wmXrSessionState *wm_xr_tools_state_get(bContext *C)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  return wm->xr.runtime ? &wm->xr.runtime->session_state : nullptr;
}

/** Virtual modifier keys of the VR UI (see `wm_xr_ui_panel.cc`). */
static int wm_xr_tools_modifier_get(const wmXrSessionState *state)
{
  return wm_xr_ui_panel_modifier_for_hands(state->ui_panel);
}

static void wm_xr_tools_pose_to_mat(const float loc[3], const float rot[4], float r_mat[4][4])
{
  quat_to_mat4(r_mat, rot);
  copy_v3_v3(r_mat[3], loc);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Per Update: Mode and Active Tool
 * \{ */

/** Identifier of the active toolbar tool of the 3D viewport in the current mode. */
static const char *wm_xr_tools_active_tool_get(const WorkSpace *workspace, const int ctx_mode)
{
  if (!workspace) {
    return "";
  }
  for (const bToolRef &tref : workspace->tools) {
    if (tref.space_type == SPACE_VIEW3D && tref.mode == ctx_mode) {
      return tref.idname;
    }
  }
  return "";
}

void wm_xr_tools_update(bContext *C, wmXrSessionState *state)
{
  wmXrToolsState &tools = state->tools;
  tools.hand_tools_supported = wm_xr_direct_mode_supported(C);
  if (const Scene *scene = CTX_data_scene(C)) {
    tools.snap = (scene->toolsettings->snap_flag & SCE_SNAP) != 0;
    tools.snap_align_rotation = (scene->toolsettings->snap_flag & SCE_SNAP_ROTATE) != 0;
    tools.snap_mode = scene->toolsettings->snap_mode;
  }

  const int ctx_mode = CTX_data_mode_enum(C);
  const wmWindow *win = CTX_wm_window(C);
  const WorkSpace *workspace = win ? WM_window_get_active_workspace(win) : nullptr;
  const char *active_tool = wm_xr_tools_active_tool_get(workspace, ctx_mode);
  if (ctx_mode != tools.ctx_mode) {
    /* Every mode has its own toolbar tools: start with the tools in the hands. */
    tools.ctx_mode = ctx_mode;
    tools.use_blender_tool = false;
  }
  else if (workspace == tools.active_tool_workspace && tools.active_tool[0] != '\0' &&
           active_tool[0] != '\0' && !STREQ(tools.active_tool, active_tool))
  {
    /* A tool was chosen in a toolbar (in a mirrored window or with a shortcut): use it. */
    tools.use_blender_tool = true;
  }
  STRNCPY(tools.active_tool, active_tool);
  tools.active_tool_workspace = workspace;

  wm_xr_menu_state_update(C, state);

  /* Teleporting is done once the trigger is released. */
  bool teleport_running = false;
  for (const wmXrController &controller : state->controllers) {
    if (controller.gesture_action && controller.gesture_action->ot &&
        STREQ(controller.gesture_action->ot->idname, ot_idname_teleport))
    {
      teleport_running = true;
    }
  }
  if (!wm_xr_tools_gesture_running(state)) {
    tools.gesture_cancel = false;
    tools.grab_continue_path[0] = '\0';
  }
  if (tools.teleport_running && !teleport_running) {
    tools.teleport_next = false;
  }
  tools.teleport_running = teleport_running;
}

bool wm_xr_tools_trigger_uses_blender(const wmXrSessionState *state)
{
  return state->tools.use_blender_tool || !state->tools.hand_tools_supported ||
         state->tool_window.is_busy;
}

const void *wm_xr_tools_undo_step_get(const bContext *C)
{
  const wmWindowManager *wm = CTX_wm_manager(C);
  const UndoStack *ustack = wm->runtime->undo_stack;
  return ustack ? ustack->step_active : nullptr;
}

bool wm_xr_tools_gesture_running(const wmXrSessionState *state)
{
  for (const wmXrController &controller : state->controllers) {
    if (controller.gesture_action && controller.gesture_action->ot &&
        STR_ELEM(controller.gesture_action->ot->idname, ot_idname_transform, ot_idname_hand_tool))
    {
      return true;
    }
  }
  return false;
}

bool wm_xr_tools_action_is_allowed(const wmXrSessionState *state,
                                   const wmXrAction *action,
                                   const wmXrController *controller)
{
  if (!action->ot || !controller) {
    return true;
  }
  const char *idname = action->ot->idname;
  const wmXrToolsState &tools = state->tools;
  const wmXrToolWindowState &tw = state->tool_window;

  if (wm_xr_gestures_action_is_blocked(state, action) ||
      wm_xr_brush_action_is_blocked(state, action, controller))
  {
    return false;
  }
  if (STREQ(idname, ot_idname_teleport)) {
    return tools.teleport_next && !tw.is_busy;
  }
  if (STREQ(idname, ot_idname_nav_grab)) {
    /* The grip always holds on to the world, whatever the hand points at. */
    return true;
  }
  if (!STR_ELEM(idname, ot_idname_hand_tool, ot_idname_transform)) {
    return true;
  }

  /* The trigger either drags (transform) or uses the tool in the hand, never both. */
  if (wm_xr_gizmos_blocks_hand(state, controller)) {
    return false;
  }
  if (tools.teleport_next || tw.has_popup || wm_xr_tools_trigger_uses_blender(state)) {
    return false;
  }
  bool transform_running = false;
  bool hand_tool_running = false;
  for (const wmXrController &other : state->controllers) {
    if (other.gesture_action && other.gesture_action->ot) {
      transform_running |= STREQ(other.gesture_action->ot->idname, ot_idname_transform);
      hand_tool_running |= STREQ(other.gesture_action->ot->idname, ot_idname_hand_tool);
    }
  }
  bool use_transform = transform_running;
  if (!transform_running && !hand_tool_running) {
    use_transform = wm_xr_direct_hand_is_empty(state, controller->subaction_path) &&
                    controller->hover.type != XR_HOVER_NONE;
  }
  return STREQ(idname, ot_idname_transform) == use_transform;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Vibration
 * \{ */

void wm_xr_tools_haptic(wmXrData *xr,
                        const wmXrSessionState *state,
                        const char *subaction_path,
                        const eXrHaptic type)
{
  if (!state->active_action_set || !WM_xr_session_is_ready(xr)) {
    return;
  }
  wm_xr_test_haptic(type);
  /* Duration in nanoseconds. Hovering happens all the time, so it is the weakest. */
  int64_t duration = 0;
  float amplitude = 0.0f;
  switch (type) {
    case XR_HAPTIC_HOVER:
      duration = 10 * 1000 * 1000;
      amplitude = 0.15f;
      break;
    case XR_HAPTIC_GRAB:
      duration = 30 * 1000 * 1000;
      amplitude = 0.5f;
      break;
    case XR_HAPTIC_SNAP:
      duration = 15 * 1000 * 1000;
      amplitude = 0.35f;
      break;
  }
  /* Zero is `XR_FREQUENCY_UNSPECIFIED`: the runtime uses what suits the controller best. */
  const float frequency = 0.0f;
  /* The haptic output of the default action map, a custom one without it doesn't vibrate. */
  WM_xr_haptic_action_apply(xr,
                            state->active_action_set->name,
                            "haptic",
                            subaction_path,
                            &duration,
                            &frequency,
                            &amplitude);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name XR Transform Grab
 *
 * Transforms the selection relative to the XR controller's pose.
 * \{ */

/** Channels of a bone before the grab, to go back to them. */
struct XrPoseChannelStart {
  float3 loc, scale, eul, rot_axis;
  float4 quat;
  float rot_angle;
};

/** The bone on the other side of a moved one, it follows with X-axis mirror. */
struct XrPoseMirror {
  Object *ob;
  const bPoseChannel *pchan_from;
  bPoseChannel *pchan;
  bool is_connected;
  /** Moves its chain with Auto IK. */
  bool use_ik;
  XrPoseChannelStart start;
  /** Keeps the difference between both sides ("Relative Mirror"). */
  float4x4 offset;
};

/** What moves of one object in edit mode. */
struct XrTransformEdit {
  Object *ob = nullptr;
  /** The moved vertices of a mesh, or else the points (see `wm_xr_points.hh`). The selected ones
   * are followed by those moved by proportional editing. */
  Vector<BMVert *> verts;
  Vector<int> points;
  int selected_num = 0;
  /** Their locations in world space before the grab. */
  Vector<float3> start;
  /** How much each of them moves along (0..1), empty without proportional editing. */
  Vector<float> factors;
  /** Mirror options of the mesh: vertices that follow mirrored, and for each of #verts the bits
   * of the axes on whose mirror plane it stays. */
  Vector<XrMirrorVert> verts_mirror;
  Vector<int> verts_on_plane;
  /** Moves #verts and #verts_mirror. */
  XrMeshDeform deform;
  /** Moves #points. */
  XrPointsDeform points_deform;

  /** Something unselected that proportional editing can reach. */
  struct Neighbor {
    BMVert *vert = nullptr;
    int point = -1;
    /** World space. */
    float3 co;
    /** Distance from the selection (world space). */
    float dist = FLT_MAX;
    /** The closest selected vertex, null if it is part of another object. */
    const BMVert *closest = nullptr;
  };
  Vector<Neighbor> neighbors;

  int elems_num() const
  {
    return this->start.size();
  }
};

/** An unselected object that proportional editing can reach. */
struct XrTransformNeighbor {
  Object *ob;
  /** World space matrix and channels before the grab. */
  float4x4 start;
  ObjectTfmProtectedChannels channels;
  /** Distance from the closest moved object, and its index. */
  float dist;
  int closest;
  /** How much it moves along (0..1), zero if it is out of reach. */
  float factor = 0.0f;
};

/** The keyframes of an object before the movement was recorded. */
struct XrRecordBackup {
  Object *ob;
  /** It had an action. */
  bool has_action;
  struct Curve {
    std::string rna_path;
    int array_index;
    Vector<BezTriple> keys;
  };
  Vector<Curve> curves;
};

struct XrTransformData {
  char user_path[64];
  /** Moving, false as long as it can still be a tap. */
  bool is_started = false;
  /** Cancelled or the scene changed otherwise: does nothing until the trigger is released. */
  bool is_cancelled = false;
  /** What the hand pointed at was selected before the press. */
  bool was_selected = false;
  /** Time of the press on a handle, zero otherwise or once the hand moved: it can be a tap. */
  double handle_tap_time = 0.0;
  /** Frame that was keyed last while recording the movement during playback. */
  std::optional<int> recorded_frame;
  /** To take the recorded keyframes back, empty if nothing was recorded. */
  Vector<XrRecordBackup> record_backup;
  /** Undo step at the start, to notice when something else changed the scene. */
  const void *undo_step = nullptr;
  /** Controller pose of the press. */
  float3 press_loc;
  float4 press_rot;

  XrLiveRate rate;
  /** The latest input is not applied yet (skipped by #rate). */
  bool is_dirty = false;

  /** Controller frame at the start (or since the last change between one and two hands). */
  float frame_start[4][4];
  bool bimanual_prev;

  /* Object mode. */
  Vector<Object *> objects;
  Vector<float4x4> object_start;
  Vector<ObjectTfmProtectedChannels> object_channels;

  /** World space matrices before the grab, #object_start changes with the number of hands. */
  Vector<float4x4> object_original;
  Vector<XrTransformNeighbor> object_neighbors;

  /** "Affect Only": origins and parents. */
  XrAffectOnly affect;
  /** "Affect Only > Locations": the objects don't turn or scale. */
  bool only_locations = false;
  /** Selected rigid bodies follow the hand (#wm_xr_physics_grab_begin). */
  bool has_physics_grab = false;

  /** The 3D cursor is moved, nothing else. */
  bool is_cursor = false;
  View3DCursor cursor_original;
  float4x4 cursor_start;

  /** The pivot of the tool settings, for the handles and both hands. Median: like without. */
  eView3D_Around pivot_type = V3D_AROUND_CENTER_MEDIAN;
  /** Its location when the number of hands changed. */
  std::optional<float3> pivot;

  /* Edit mode. */
  bool is_edit = false;
  /** The objects of which something is moved. */
  Vector<std::unique_ptr<XrTransformEdit>> edits;
  /** The selected vertices or points of all objects before the grab (world space). */
  Vector<float3> selected_start;
  /** Change since the start (world space): the latest, and when the number of hands changed. */
  float4x4 edit_delta = float4x4::identity();
  float4x4 edit_delta_start = float4x4::identity();
  /** Direction the selection faces before the grab (world space). */
  float3 selected_normal;
  /**
   * A single control point of a curve or a bone that shows its size: pulling both hands apart
   * changes the radius or size, there is no distance to other points that could be scaled.
   */
  bool is_single_shape = false;
  /** The puller extruded the selection for this grab. */
  bool is_extruded = false;
  XrPointsExtrude extrude;

  /** Proportional editing (edit and object mode). */
  bool use_proportional = false;
  /** Center of the selection before the grab and now (world space). */
  float3 center;
  float3 center_current;

  /* Pose mode: the moved bones (their parents are not selected) and their armatures. */
  Vector<Object *> pchan_objects;
  Vector<bPoseChannel *> pchans;
  /** World space matrices of the bones (the head is the location). */
  Vector<float4x4> pchan_start;
  /** Connected to the parent: the head stays, the bone turns towards the hand. */
  Vector<bool> pchan_connected;
  Vector<XrPoseChannelStart> pchan_channels;
  Vector<XrPoseMirror> pchan_mirrors;
  /** Auto IK: the bone pulls its chain, its tail follows the hand. */
  Vector<bool> pchan_use_ik;
  /** Tail of the bone at the start (world space). */
  Vector<float3> pchan_ik_start;
  /** Armatures with temporary IK constraints, until the grab ends. */
  Vector<Object *> ik_objects;
  /** The bones of the chains, once they have the result. */
  Vector<std::pair<Object *, bPoseChannel *>> ik_changed;

  /** Grabbed a handle: `type * 3 + axis` (#eXrHandleType), -1 if none. */
  int handle = -1;
  float handle_center[3];
  float handle_axis[3];
  /** Controller location at the start of the handle grab. */
  float handle_loc_start[3];

  /* Geometry snapping (see `wm_xr_snap.cc`), collected when first needed. */
  bool snap_init = false;
  wmXrSnapTargets *snap_targets = nullptr;
  /** Moved points: in the space of their item (object, bone), world space in edit mode. */
  Vector<float3> snap_sources;
  /** Item of each moved point: index of the object or bone, zero in edit mode. */
  Vector<int> snap_source_items;

  /* What the controller vibrated for, to notice when the selection snaps to something else. */
  /** Snapped to geometry of this type (#eSnapMode), at this location. */
  bool haptic_snapped = false;
  int haptic_snap_type = 0;
  float3 haptic_target;
  /** Incremental snapping: matrix of the first item. */
  std::optional<float4x4> haptic_increment;
};

/** Number of transformed items: objects, bones or (edit mode) one for all vertices. */
static int wm_xr_transform_items_num(const XrTransformData *data)
{
  return (data->is_edit || data->is_cursor) ?
             1 :
             (!data->pchans.is_empty() ? data->pchans.size() : data->objects.size());
}

/**
 * Start matrix (world space) of an item. In edit mode the vertices are stored in world space, so
 * their item is the change since the start of the grab.
 */
static float4x4 wm_xr_transform_item_start(const XrTransformData *data, const int item)
{
  if (data->is_edit) {
    return data->edit_delta_start;
  }
  if (data->is_cursor) {
    return data->cursor_start;
  }
  return !data->pchans.is_empty() ? data->pchan_start[item] : data->object_start[item];
}

/**
 * Controller frame of the grab: the controller pose for one hand, for two hands a frame between
 * both controllers, scaled by their distance (see #wm_xr_grab_compute_bimanual()).
 */
static void wm_xr_transform_frame_get(const wmXrActionData *actiondata, float r_frame[4][4])
{
  if (!actiondata->bimanual) {
    wm_xr_tools_pose_to_mat(actiondata->controller_loc, actiondata->controller_rot, r_frame);
    return;
  }

  float m0[3][3], m1[3][3];
  quat_to_mat3(m0, actiondata->controller_rot);
  quat_to_mat3(m1, actiondata->controller_rot_other);

  float x_axis[3], y_axis[3], z_axis[3];
  /* X-axis is the base line between the two controllers. */
  sub_v3_v3v3(x_axis, actiondata->controller_loc, actiondata->controller_loc_other);
  const float dist = len_v3(x_axis);
  /* Y-axis is the average of the controllers' Y-axes. */
  add_v3_v3v3(y_axis, m0[1], m1[1]);
  cross_v3_v3v3(z_axis, x_axis, y_axis);
  cross_v3_v3v3(y_axis, z_axis, x_axis);

  unit_m4(r_frame);
  normalize_v3_v3(r_frame[0], x_axis);
  normalize_v3_v3(r_frame[1], y_axis);
  normalize_v3_v3(r_frame[2], z_axis);
  mul_v3_fl(r_frame[0], dist);
  mul_v3_fl(r_frame[1], dist);
  mul_v3_fl(r_frame[2], dist);
  /* Pivot between the hands. */
  mid_v3_v3v3(r_frame[3], actiondata->controller_loc, actiondata->controller_loc_other);
}

/** The current location of the pivot, nothing if everything turns around the hands. */
static std::optional<float3> wm_xr_transform_pivot_get(const bContext *C,
                                                       const XrTransformData *data)
{
  switch (data->pivot_type) {
    case V3D_AROUND_CURSOR:
      return float3(CTX_data_scene(C)->cursor.location);
    case V3D_AROUND_ACTIVE: {
      Object *ob = CTX_data_active_object(C);
      float3 location;
      if (ob && ed::object::calc_active_center(ob, false, location)) {
        return location;
      }
      return std::nullopt;
    }
    case V3D_AROUND_CENTER_BOUNDS: {
      Vector<float3> points;
      if (data->is_edit) {
        for (const float3 &co : data->selected_start) {
          points.append(math::transform_point(data->edit_delta_start, co));
        }
      }
      else {
        for (const int i : IndexRange(wm_xr_transform_items_num(data))) {
          points.append(wm_xr_transform_item_start(data, i).location());
        }
      }
      if (const std::optional<Bounds<float3>> bounds = bounds::min_max(points.as_span())) {
        return bounds->center();
      }
      return std::nullopt;
    }
    default:
      return std::nullopt;
  }
}

/** Store the current state of the selection as start of the grab. */
static void wm_xr_transform_start_store(const bContext *C,
                                        XrTransformData *data,
                                        const float frame[4][4])
{
  copy_m4_m4(data->frame_start, frame);
  if (data->is_cursor) {
    data->cursor_start = CTX_data_scene(C)->cursor.matrix<float4x4>();
    return;
  }
  for (int i = 0; i < data->objects.size(); i++) {
    data->object_start[i] = data->objects[i]->object_to_world();
  }
  for (int i = 0; i < data->pchans.size(); i++) {
    data->pchan_start[i] = data->pchan_objects[i]->object_to_world() *
                           float4x4(data->pchans[i]->pose_mat);
    if (data->pchan_use_ik[i]) {
      data->pchan_ik_start[i] = math::transform_point(
          data->pchan_objects[i]->object_to_world(),
          float3(ed::transform::pose_auto_ik_target_get(*data->pchans[i])));
    }
  }
  data->edit_delta_start = data->edit_delta;
  data->pivot = wm_xr_transform_pivot_get(C, data);
}

/** Snap \a value to multiples of \a increment. */
static float wm_xr_transform_snap(const float value, const float increment)
{
  return (increment > 0.0f) ? roundf(value / increment) * increment : value;
}

/** Increments the change of a transform is snapped to, zero for none. */
struct XrTransformSteps {
  float location = 0.0f;
  float rotation = 0.0f;
  float scale = 0.0f;
};

struct XrTransformSettings {
  int axes;
  bool local;
  XrTransformSteps steps;
};

/**
 * Constrain and snap the change of a transform from \a start to \a end (both world space, with
 * \a basis giving the axes of local constraints), the result is written to \a r_end.
 */
static void wm_xr_transform_constrain(const XrTransformSettings &settings,
                                      const float start[4][4],
                                      const float end[4][4],
                                      const float basis[3][3],
                                      float r_end[4][4])
{
  float loc0[3], loc1[3];
  copy_v3_v3(loc0, start[3]);
  copy_v3_v3(loc1, end[3]);

  /* Rotation and scale only as change, \a start may be mirrored or sheared (by a parent). */
  const float3x3 start_linear = float3x3(float4x4(start));
  const float3x3 end_linear = float3x3(float4x4(end));
  float dquat[4], scale_fac;
  bool can_invert;
  const float3x3 start_inv = math::invert(start_linear, can_invert);
  if (can_invert) {
    float rot[3][3], size[3];
    mat3_to_rot_size(rot, size, (end_linear * start_inv).ptr());
    mat3_normalized_to_quat(dquat, rot);
    scale_fac = size[0];
  }
  else {
    /* Without size along an axis. */
    float quat0[4], quat1[4], quat0_inv[4], loc[3], size0[3], size1[3];
    mat4_decompose(loc, quat0, size0, start);
    mat4_decompose(loc, quat1, size1, end);
    invert_qt_qt_normalized(quat0_inv, quat0);
    mul_qt_qtqt(dquat, quat1, quat0_inv);
    const float length = len_v3(size0);
    scale_fac = (length > 1e-8f) ? len_v3(size1) / length : 1.0f;
  }

  /* Constraint axes (global or local). */
  float axes[3][3];
  if (settings.local) {
    copy_m3_m3(axes, basis);
    normalize_m3(axes);
  }
  else {
    unit_m3(axes);
  }
  const int axis_mask = settings.axes;
  const int axes_len = count_bits_i(uint(axis_mask));

  /* Location. */
  float dloc[3];
  sub_v3_v3v3(dloc, loc1, loc0);
  float dloc_axes[3];
  for (int i = 0; i < 3; i++) {
    dloc_axes[i] = dot_v3v3(dloc, axes[i]);
    if (axis_mask && (axis_mask & (1 << i)) == 0) {
      dloc_axes[i] = 0.0f;
    }
    dloc_axes[i] = wm_xr_transform_snap(dloc_axes[i], settings.steps.location);
  }
  copy_v3_v3(loc1, loc0);
  for (int i = 0; i < 3; i++) {
    madd_v3_v3fl(loc1, axes[i], dloc_axes[i]);
  }

  /* Rotation: the change as axis-angle. */
  normalize_qt(dquat);
  float rot_axis[3], rot_angle;
  quat_to_axis_angle(rot_axis, &rot_angle, dquat);
  if (axis_mask && axes_len < 3) {
    /* One axis: rotate around it. Two axes (a plane): rotate around the plane normal. */
    int around = -1;
    for (int i = 0; i < 3; i++) {
      const bool in_mask = (axis_mask & (1 << i)) != 0;
      if ((axes_len == 1 && in_mask) || (axes_len == 2 && !in_mask)) {
        around = i;
      }
    }
    /* Twist part of the rotation around that axis. */
    const float proj = dot_v3v3(rot_axis, axes[around]) * sinf(rot_angle * 0.5f);
    const float twist_angle = 2.0f * atan2f(proj, cosf(rot_angle * 0.5f));
    copy_v3_v3(rot_axis, axes[around]);
    rot_angle = twist_angle;
  }
  rot_angle = wm_xr_transform_snap(rot_angle, settings.steps.rotation);
  float rot[3][3];
  axis_angle_to_mat3(rot, rot_axis, rot_angle);

  /* Scale (uniform change from two-handed grabbing). */
  if (settings.steps.scale > 0.0f) {
    scale_fac = max_ff(wm_xr_transform_snap(scale_fac, settings.steps.scale),
                       settings.steps.scale);
  }
  float3x3 end_new = float3x3(rot) * start_linear;
  for (int i = 0; i < 3; i++) {
    /* With local constraints only the constrained axes scale. */
    if (!(axis_mask && settings.local) || (axis_mask & (1 << i))) {
      end_new[i] *= scale_fac;
    }
  }
  copy_m4_m3(r_end, end_new.ptr());
  copy_v3_v3(r_end[3], loc1);
}

/** Is the active object an armature in pose mode? */
static bool wm_xr_tools_pose_mode(const bContext *C)
{
  const Object *obact = CTX_data_active_object(C);
  return obact && (obact->mode & OB_MODE_POSE) && obact->type == OB_ARMATURE && obact->pose;
}

static XrPoseChannelStart wm_xr_pose_channel_start_get(const bPoseChannel &pchan)
{
  return {float3(pchan.loc),
          float3(pchan.scale),
          float3(pchan.eul),
          float3(pchan.rotAxis),
          float4(pchan.quat),
          pchan.rotAngle};
}

static void wm_xr_pose_channel_start_restore(const XrPoseChannelStart &start, bPoseChannel &pchan)
{
  copy_v3_v3(pchan.loc, start.loc);
  copy_v3_v3(pchan.scale, start.scale);
  copy_v3_v3(pchan.eul, start.eul);
  copy_v3_v3(pchan.rotAxis, start.rot_axis);
  copy_qt_qt(pchan.quat, start.quat);
  pchan.rotAngle = start.rot_angle;
}

/** The channels of a bone as matrix, mirrored to the other side. */
static float4x4 wm_xr_pose_mirror_matrix(Object &ob, const bPoseChannel &pchan)
{
  float4x4 flip = float4x4::identity();
  flip[0][0] = -1.0f;
  float4x4 mat;
  BKE_pchan_to_mat4(bke::PChanBoneConst(&pchan, pchan.bone_get(ob)), mat.ptr());
  return flip * mat * flip;
}

/** With "X-Axis Mirror" of the pose, the bones on the other side follow, like the transform. */
static void wm_xr_pose_mirror_init(XrTransformData *data)
{
  for (const int i : data->pchans.index_range()) {
    Object *ob = data->pchan_objects[i];
    if (!(ob->pose->flag & POSE_MIRROR_EDIT)) {
      continue;
    }
    const bPoseChannel *pchan_from = data->pchans[i];
    /* Both sides are selected: the first one leads. */
    if (std::any_of(data->pchan_mirrors.begin(),
                    data->pchan_mirrors.end(),
                    [&](const XrPoseMirror &mirror) { return mirror.pchan == pchan_from; }))
    {
      continue;
    }
    bPoseChannel *pchan = BKE_pose_channel_get_mirrored(ob->pose, pchan_from->name);
    if (!pchan) {
      continue;
    }
    const Bone *bone = pchan->bone_get(*ob);
    XrPoseMirror mirror{};
    mirror.use_ik = data->pchan_use_ik[i] && ed::transform::pose_auto_ik_target_get(*pchan);
    mirror.ob = ob;
    mirror.pchan_from = pchan_from;
    mirror.pchan = pchan;
    mirror.is_connected = pchan->parent && bone && (bone->flag & BONE_CONNECTED);
    mirror.start = wm_xr_pose_channel_start_get(*pchan);
    mirror.offset = float4x4::identity();
    if (ob->pose->flag & POSE_MIRROR_RELATIVE) {
      float4x4 mat;
      BKE_pchan_to_mat4(bke::PChanBoneConst(pchan, bone), mat.ptr());
      mirror.offset = mat * math::invert(wm_xr_pose_mirror_matrix(*ob, *pchan_from));
    }
    data->pchan_mirrors.append(mirror);
  }
}

static void wm_xr_pose_mirror_apply(const XrTransformData *data)
{
  for (const XrPoseMirror &mirror : data->pchan_mirrors) {
    if (mirror.use_ik) {
      float *target = ed::transform::pose_auto_ik_target_get(*mirror.pchan);
      copy_v3_v3(
          target,
          ed::transform::pose_auto_ik_target_get(*const_cast<bPoseChannel *>(mirror.pchan_from)));
      target[0] = -target[0];
      continue;
    }
    const float4x4 mat = mirror.offset * wm_xr_pose_mirror_matrix(*mirror.ob, *mirror.pchan_from);
    float loc[3], rot[3][3], scale[3];
    mat4_to_loc_rot_size(loc, rot, scale, mat.ptr());
    BKE_pchan_protected_location_set(mirror.pchan, loc);
    BKE_pchan_protected_rotation_set(mirror.pchan, rot);
    BKE_pchan_protected_scale_set(mirror.pchan, scale);
  }
}

/** Pose mode: the selected bones whose parents are not selected (those move along). */
static bool wm_xr_transform_data_init_pose(bContext *C, XrTransformData *data)
{
  for (Object *ob : BKE_object_pose_array_get(
           *CTX_data_main(C), CTX_data_scene(C), CTX_data_view_layer(C), CTX_wm_view3d(C)))
  {
    if (!BKE_id_is_editable(CTX_data_main(C), &ob->id)) {
      continue;
    }
    auto is_selected = [&](const bPoseChannel *pchan) {
      return animrig::bone_is_selected(*ob, pchan);
    };
    for (bPoseChannel &pchan : ob->pose->chanbase) {
      if (!is_selected(&pchan)) {
        continue;
      }
      bool parent_selected = false;
      for (const bPoseChannel *parent = pchan.parent; parent; parent = parent->parent) {
        if (is_selected(parent)) {
          parent_selected = true;
          break;
        }
      }
      if (parent_selected) {
        continue;
      }
      const Bone *bone = pchan.bone_get(*ob);
      data->pchan_objects.append(ob);
      data->pchans.append(&pchan);
      data->pchan_connected.append(pchan.parent && bone && (bone->flag & BONE_CONNECTED));
    }
  }
  data->pchan_start.resize(data->pchans.size());
  for (const bPoseChannel *pchan : data->pchans) {
    data->pchan_channels.append(wm_xr_pose_channel_start_get(*pchan));
  }

  /* Auto IK is for moving, like the transform. */
  data->pchan_use_ik.append_n_times(false, data->pchans.size());
  data->pchan_ik_start.append_n_times(float3(0.0f), data->pchans.size());
  if (data->handle == -1 || data->handle / 3 == XR_HANDLE_MOVE) {
    for (const int i : data->pchans.index_range()) {
      Object *ob = data->pchan_objects[i];
      if (!data->ik_objects.contains(ob) &&
          ed::transform::pose_auto_ik_begin(
              *CTX_data_main(C), *ob, CTX_data_scene(C)->toolsettings->autoik_chainlen))
      {
        data->ik_objects.append(ob);
      }
    }
    for (const int i : data->pchans.index_range()) {
      if (ed::transform::pose_auto_ik_target_get(*data->pchans[i])) {
        data->pchan_use_ik[i] = true;
        /* The chain follows, it is not held by its parent. */
        data->pchan_connected[i] = false;
      }
    }
  }
  wm_xr_pose_mirror_init(data);
  return !data->pchans.is_empty();
}

/** Falloff of proportional editing, \a dist is 1 at the selection and 0 at the border. */
static float wm_xr_transform_falloff(const int prop_mode,
                                     const float dist,
                                     RandomNumberGenerator &rng)
{
  switch (prop_mode) {
    case PROP_SHARP:
      return dist * dist;
    case PROP_SMOOTH:
      return min_ff(1.0f, 3.0f * dist * dist - 2.0f * dist * dist * dist);
    case PROP_ROOT:
      return sqrtf(dist);
    case PROP_LIN:
      return dist;
    case PROP_CONST:
      return 1.0f;
    case PROP_SPHERE:
      return sqrtf(max_ff(2.0f * dist - dist * dist, 0.0f));
    case PROP_RANDOM:
      return rng.get_float() * dist;
    case PROP_INVSQUARE:
      return dist * (2.0f - dist);
  }
  return 1.0f;
}

/** Collect the vertices of a mesh in edit mode, \a use_proportional: also the unselected ones. */
static void wm_xr_transform_edit_init_mesh(XrTransformData *data, XrTransformEdit &edit)
{
  EditMesh *em = BKE_editmesh_from_object(edit.ob);
  if (!em) {
    return;
  }
  const float4x4 &obmat = edit.ob->object_to_world();
  const float4x4 normal_mat = math::transpose(edit.ob->world_to_object());
  BMIter iter;
  BMVert *v;
  BM_ITER_MESH (v, &iter, em->bm, BM_VERTS_OF_MESH) {
    if (BM_elem_flag_test(v, BM_ELEM_HIDDEN)) {
      continue;
    }
    const float3 co = math::transform_point(obmat, float3(v->co));
    if (BM_elem_flag_test(v, BM_ELEM_SELECT)) {
      edit.verts.append(v);
      edit.start.append(co);
      data->selected_start.append(co);
      data->selected_normal += math::normalize(
          math::transform_direction(normal_mat, float3(v->no)));
    }
    else if (data->use_proportional) {
      edit.neighbors.append({});
      edit.neighbors.last().vert = v;
      edit.neighbors.last().co = co;
    }
  }
}

/** Collect the points of an object in edit mode that is not a mesh. */
static void wm_xr_transform_edit_init_points(const Scene &scene,
                                             XrTransformData *data,
                                             XrTransformEdit &edit)
{
  const float4x4 &obmat = edit.ob->object_to_world();
  wm_xr_points_foreach(scene, *edit.ob, [&](const int index, const XrEditPoint &point) {
    const float3 co = math::transform_point(obmat, point.co);
    if (point.select || point.is_follower) {
      edit.points.append(index);
      edit.start.append(co);
      if (!point.is_follower) {
        data->selected_start.append(co);
      }
    }
    else if (data->use_proportional) {
      edit.neighbors.append({});
      edit.neighbors.last().point = index;
      edit.neighbors.last().co = co;
    }
  });
}

/** Distances of the vertices from the selection along the mesh, for "Connected Only". */
static void wm_xr_transform_edit_distances_mesh(XrTransformEdit &edit)
{
  BMesh *bm = BKE_editmesh_from_object(edit.ob)->bm;
  float mtx[3][3];
  copy_m3_m4(mtx, edit.ob->object_to_world().ptr());
  Array<float> dists(bm->totvert);
  Array<int> closest(bm->totvert);
  ed::transform::mesh_connectivity_distance(bm, mtx, dists.data(), closest.data());
  BM_mesh_elem_index_ensure(bm, BM_VERT);
  BM_mesh_elem_table_ensure(bm, BM_VERT);
  for (XrTransformEdit::Neighbor &neighbor : edit.neighbors) {
    const int index = BM_elem_index_get(neighbor.vert);
    neighbor.dist = dists[index];
    if (dists[index] != FLT_MAX) {
      neighbor.closest = BM_vert_at_index(bm, closest[index]);
    }
  }
}

/** Distances of the points from the selection along their curve, for "Connected Only". */
static void wm_xr_transform_edit_distances_points(const Scene &scene, XrTransformEdit &edit)
{
  struct Knot {
    int index;
    int strand;
    bool is_cyclic;
    float3 co;
    float dist;
  };
  const float4x4 &obmat = edit.ob->object_to_world();
  Vector<Knot> knots;
  /* Distance to the closest selected handle of a control point. */
  Map<int, float> handle_dists;
  Map<int, float3> knot_co;
  wm_xr_points_foreach(scene, *edit.ob, [&](const int index, const XrEditPoint &point) {
    if (!point.is_handle && point.strand != -1) {
      const float3 co = math::transform_point(obmat, point.co);
      knots.append(
          {index, point.strand, point.is_cyclic, co, point.select ? 0.0f : FLT_MAX});
      knot_co.add(index, co);
    }
  });
  wm_xr_points_foreach(scene, *edit.ob, [&](const int /*index*/, const XrEditPoint &point) {
    if (point.is_handle && point.select) {
      if (const float3 *co = knot_co.lookup_ptr(point.parent)) {
        const float dist = math::distance(*co, math::transform_point(obmat, point.co));
        float &handle_dist = handle_dists.lookup_or_add(point.parent, dist);
        handle_dist = min_ff(handle_dist, dist);
      }
    }
  });
  for (Knot &knot : knots) {
    knot.dist = min_ff(knot.dist, handle_dists.lookup_default(knot.index, FLT_MAX));
  }
  auto pass = [](Knot &knot, const Knot &other) {
    if (knot.strand == other.strand && other.dist != FLT_MAX) {
      knot.dist = min_ff(knot.dist, other.dist + math::distance(knot.co, other.co));
    }
  };
  auto pass_all = [&]() {
    for (int64_t i = 1; i < knots.size(); i++) {
      pass(knots[i], knots[i - 1]);
    }
    for (int64_t i = knots.size() - 2; i >= 0; i--) {
      pass(knots[i], knots[i + 1]);
    }
  };
  pass_all();
  /* Closed curves: continue at the other end. */
  bool has_cyclic = false;
  for (int64_t first = 0, last = 0; first < knots.size(); first = last + 1) {
    last = first;
    while (last + 1 < knots.size() && knots[last + 1].strand == knots[first].strand) {
      last++;
    }
    if (knots[first].is_cyclic) {
      pass(knots[first], knots[last]);
      pass(knots[last], knots[first]);
      has_cyclic = true;
    }
  }
  if (has_cyclic) {
    pass_all();
  }
  Map<int, float> dists;
  for (const Knot &knot : knots) {
    dists.add(knot.index, knot.dist);
  }
  for (XrTransformEdit::Neighbor &neighbor : edit.neighbors) {
    if (const float *dist = dists.lookup_ptr(neighbor.point)) {
      neighbor.dist = *dist;
    }
  }
}

/** The handles of a control point move as much as the control point itself. */
static void wm_xr_transform_edit_distances_handles(const Scene &scene, XrTransformEdit &edit)
{
  Map<int, float> dists;
  for (const XrTransformEdit::Neighbor &neighbor : edit.neighbors) {
    dists.add(neighbor.point, neighbor.dist);
  }
  Map<int, int> parents;
  wm_xr_points_foreach(scene, *edit.ob, [&](const int index, const XrEditPoint &point) {
    if (point.is_handle && point.parent != -1) {
      parents.add(index, point.parent);
    }
  });
  for (XrTransformEdit::Neighbor &neighbor : edit.neighbors) {
    if (const int *parent = parents.lookup_ptr(neighbor.point)) {
      neighbor.dist = dists.lookup_default(*parent, neighbor.dist);
    }
  }
}

/** Distances of what is not selected from the selection, for proportional editing. */
static void wm_xr_transform_edit_distances(const Scene &scene, XrTransformData *data)
{
  const bool use_connected = (scene.toolsettings->proportional_edit & PROP_EDIT_CONNECTED) != 0;
  Array<const BMVert *> selected_verts(data->selected_start.size(), nullptr);
  Array<const XrTransformEdit *> selected_edits(data->selected_start.size(), nullptr);
  int64_t selected_i = 0;
  for (const std::unique_ptr<XrTransformEdit> &edit : data->edits) {
    for (const int i : IndexRange(edit->verts.size())) {
      selected_verts[selected_i] = edit->verts[i];
      selected_edits[selected_i] = edit.get();
      selected_i++;
    }
  }

  const KDTree<float3> tree(data->selected_start.as_span());
  for (const std::unique_ptr<XrTransformEdit> &edit : data->edits) {
    const bool is_mesh = edit->ob->type == OB_MESH;
    const bool has_curves = ELEM(
        edit->ob->type, OB_CURVES_LEGACY, OB_SURF, OB_CURVES, OB_GREASE_PENCIL);
    if (use_connected && edit->selected_num == 0) {
      edit->neighbors.clear();
    }
    else if (use_connected && is_mesh) {
      wm_xr_transform_edit_distances_mesh(*edit);
    }
    else if (use_connected && has_curves) {
      wm_xr_transform_edit_distances_points(scene, *edit);
    }
    else {
      threading::parallel_for(edit->neighbors.index_range(), 1024, [&](const IndexRange range) {
        for (const int64_t i : range) {
          XrTransformEdit::Neighbor &neighbor = edit->neighbors[i];
          float dist_sq = 0.0f;
          const int index = tree.find_nearest(neighbor.co, FLT_MAX, &dist_sq);
          neighbor.dist = sqrtf(dist_sq);
          neighbor.closest = (index != -1 && selected_edits[index] == edit.get()) ?
                                 selected_verts[index] :
                                 nullptr;
        }
      });
    }
    if (!is_mesh) {
      wm_xr_transform_edit_distances_handles(scene, *edit);
    }
  }
}

/** Are \a a and \a b on different sides of an enabled mirror plane of the mesh? */
static bool wm_xr_transform_is_mirrored_side(const Mesh *mesh, const BMVert *a, const BMVert *b)
{
  for (int axis = 0; axis < 3; axis++) {
    if ((mesh->symmetry & (ME_SYMMETRY_X << axis)) && a->co[axis] * b->co[axis] < 0.0f) {
      return true;
    }
  }
  return false;
}

/**
 * Collect what moves: the selection, what is in the radius of proportional editing and their
 * mirrored counterparts. All of it has to be at the start locations.
 */
static void wm_xr_transform_edit_update(const Scene &scene, XrTransformData *data)
{
  const ToolSettings *ts = scene.toolsettings;
  const float size = max_ff(ts->proportional_size, 1e-6f);
  RandomNumberGenerator rng(uint32_t(0));
  for (const std::unique_ptr<XrTransformEdit> &edit_ptr : data->edits) {
    XrTransformEdit &edit = *edit_ptr;
    const bool is_mesh = edit.ob->type == OB_MESH;
    if (is_mesh) {
      edit.verts.resize(edit.selected_num);
    }
    else {
      edit.points.resize(edit.selected_num);
    }
    edit.start.resize(edit.selected_num);
    edit.factors.clear();
    edit.verts_mirror.clear();

    /* When both sides are selected, they are moved together without mirroring. */
    bool mirrored = is_mesh && wm_xr_model_mirror_enabled(edit.ob) &&
                    wm_xr_model_mirror_find(
                        edit.ob, edit.verts, edit.verts_on_plane, edit.verts_mirror);

    if (data->use_proportional) {
      const Mesh *mesh = is_mesh ? id_cast<const Mesh *>(edit.ob->data) : nullptr;
      edit.factors.append_n_times(1.0f, edit.selected_num);
      for (const XrTransformEdit::Neighbor &neighbor : edit.neighbors) {
        if (neighbor.dist > size) {
          continue;
        }
        if (mirrored && neighbor.closest &&
            wm_xr_transform_is_mirrored_side(mesh, neighbor.vert, neighbor.closest))
        {
          /* Follows its mirrored counterpart. */
          continue;
        }
        if (is_mesh) {
          edit.verts.append(neighbor.vert);
        }
        else {
          edit.points.append(neighbor.point);
        }
        edit.start.append(neighbor.co);
        edit.factors.append(
            wm_xr_transform_falloff(ts->prop_mode, 1.0f - neighbor.dist / size, rng));
      }
      if (mirrored) {
        mirrored = wm_xr_model_mirror_find(
            edit.ob, edit.verts, edit.verts_on_plane, edit.verts_mirror);
      }
    }
    if (!is_mesh) {
      edit.points_deform.init(scene, *edit.ob, edit.points);
      continue;
    }
    if (!mirrored) {
      edit.verts_on_plane.clear();
      edit.verts_on_plane.append_n_times(0, edit.verts.size());
      edit.verts_mirror.clear();
    }

    Vector<BMVert *> moved(edit.verts);
    for (const XrMirrorVert &mirror : edit.verts_mirror) {
      moved.append(mirror.vert);
    }
    edit.deform.init(edit.ob, moved);
  }
}

/** Is only one control point or bone selected whose radius or size the hands can change? */
static bool wm_xr_transform_edit_is_single_shape(const Scene &scene, const XrTransformData *data)
{
  int num = 0;
  bool is_supported = true;
  for (const std::unique_ptr<XrTransformEdit> &edit : data->edits) {
    const bool is_armature = edit->ob->type == OB_ARMATURE;
    if (edit->selected_num == 0) {
      continue;
    }
    if (!is_armature && !ELEM(edit->ob->type, OB_CURVES_LEGACY, OB_CURVES, OB_GREASE_PENCIL)) {
      return false;
    }
    bool is_head_selected = false;
    wm_xr_points_foreach(scene, *edit->ob, [&](const int index, const XrEditPoint &point) {
      if (is_armature) {
        /* The joint with the parent is also selected, only whole bones count. */
        if (point.parent == -1) {
          is_head_selected = point.select;
        }
        else if (is_head_selected && point.select) {
          num++;
          is_supported &= wm_xr_points_bone_shows_size(*edit->ob, index - 1);
        }
      }
      else if (point.select && !point.is_follower) {
        num++;
        is_supported &= !point.is_handle;
      }
    });
  }
  return num == 1 && is_supported;
}

static bool wm_xr_transform_data_init_edit(bContext *C, XrTransformData *data)
{
  const Scene &scene = *CTX_data_scene(C);
  data->use_proportional = (scene.toolsettings->proportional_edit & PROP_EDIT_USE) != 0;
  data->selected_normal = float3(0.0f);
  for (Object *ob : wm_xr_direct_edit_objects(C)) {
    if (!BKE_id_is_editable(CTX_data_main(C), static_cast<const ID *>(ob->data))) {
      continue;
    }
    std::unique_ptr<XrTransformEdit> edit = std::make_unique<XrTransformEdit>();
    edit->ob = ob;
    if (ob->type == OB_MESH) {
      wm_xr_transform_edit_init_mesh(data, *edit);
    }
    else if (wm_xr_points_supported(ob)) {
      wm_xr_transform_edit_init_points(scene, data, *edit);
    }
    edit->selected_num = edit->elems_num();
    if (edit->selected_num > 0 || !edit->neighbors.is_empty()) {
      data->edits.append(std::move(edit));
    }
  }
  if (data->selected_start.is_empty()) {
    data->edits.clear();
    return false;
  }
  data->is_edit = true;
  data->is_single_shape = wm_xr_transform_edit_is_single_shape(scene, data);
  data->center = float3(0.0f);
  for (const float3 &co : data->selected_start) {
    data->center += co;
  }
  data->center /= float(data->selected_start.size());
  data->center_current = data->center;
  if (math::length(data->selected_normal) < 1e-3f * float(data->selected_start.size())) {
    /* A closed surface, or no surface at all. */
    data->selected_normal = CTX_data_edit_object(C)->object_to_world().z_axis();
  }
  data->selected_normal = math::normalize(data->selected_normal);
  if (data->use_proportional) {
    wm_xr_transform_edit_distances(scene, data);
  }
  wm_xr_transform_edit_update(scene, data);
  return true;
}

/** How much the objects move along for the current size of proportional editing. */
static void wm_xr_transform_object_neighbors_update(const ToolSettings *ts, XrTransformData *data)
{
  const float size = max_ff(ts->proportional_size, 1e-6f);
  RandomNumberGenerator rng(uint32_t(0));
  for (XrTransformNeighbor &neighbor : data->object_neighbors) {
    neighbor.factor = (neighbor.dist > size) ?
                          0.0f :
                          wm_xr_transform_falloff(ts->prop_mode, 1.0f - neighbor.dist / size, rng);
  }
}

/** Proportional editing in object mode: the objects that are not selected. */
static void wm_xr_transform_object_neighbors_init(bContext *C,
                                                  XrTransformData *data,
                                                  const Set<Object *> &selected)
{
  Main *bmain = CTX_data_main(C);
  const Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  const View3D *v3d = CTX_wm_view3d(C);

  /* The parents of selected objects would move those a second time. */
  Set<const Object *> skip;
  for (Object *ob : selected) {
    for (const Object *parent = ob; parent; parent = parent->parent) {
      skip.add(parent);
    }
  }
  Vector<float3> locations;
  for (const float4x4 &mat : data->object_original) {
    locations.append(mat.location());
  }
  const KDTree<float3> tree(locations.as_span());

  BKE_view_layer_synced_ensure(*bmain, scene, view_layer);
  Set<const Object *> candidates;
  for (Base &base : *BKE_view_layer_object_bases_get(view_layer)) {
    if (!skip.contains(base.object) && BASE_SELECTABLE(v3d, &base) &&
        BKE_id_is_editable(bmain, &base.object->id))
    {
      candidates.add(base.object);
    }
  }
  for (Base &base : *BKE_view_layer_object_bases_get(view_layer)) {
    Object *ob = base.object;
    if (!candidates.contains(ob)) {
      continue;
    }
    /* Children move with their parent already. */
    bool parent_moves = false;
    for (Object *parent = ob->parent; parent && !parent_moves; parent = parent->parent) {
      parent_moves = selected.contains(parent) || candidates.contains(parent);
    }
    if (parent_moves) {
      continue;
    }
    XrTransformNeighbor neighbor;
    neighbor.ob = ob;
    neighbor.start = ob->object_to_world();
    BKE_object_tfm_protected_backup(ob, &neighbor.channels);
    float dist_sq = 0.0f;
    neighbor.closest = max_ii(0, tree.find_nearest(neighbor.start.location(), FLT_MAX, &dist_sq));
    neighbor.dist = sqrtf(dist_sq);
    data->object_neighbors.append(neighbor);
  }
  wm_xr_transform_object_neighbors_update(scene->toolsettings, data);
}

static bool wm_xr_transform_data_init(bContext *C, XrTransformData *data)
{
  if (!wm_xr_direct_mode_supported(C)) {
    return false;
  }
  Scene *scene = CTX_data_scene(C);
  if (data->is_cursor) {
    data->cursor_original = scene->cursor;
    return BKE_id_is_editable(CTX_data_main(C), &scene->id);
  }
  data->pivot_type = eView3D_Around(scene->toolsettings->transform_pivot_point);
  if (wm_xr_tools_pose_mode(C)) {
    return wm_xr_transform_data_init_pose(C, data);
  }
  if (CTX_data_edit_object(C)) {
    return wm_xr_transform_data_init_edit(C, data);
  }

  const bool only_origins = (scene->toolsettings->transform_flag & SCE_XFORM_DATA_ORIGIN) != 0;
  data->only_locations = (scene->toolsettings->transform_flag & SCE_XFORM_AXIS_ALIGN) != 0;

  Vector<PointerRNA> selected;
  CTX_data_selected_editable_objects(C, &selected);
  Set<Object *> selected_set;
  for (PointerRNA &ptr : selected) {
    selected_set.add(static_cast<Object *>(ptr.data));
  }
  for (Object *ob : selected_set) {
    /* Children move with their parent already. */
    bool parent_selected = false;
    for (Object *parent = ob->parent; parent; parent = parent->parent) {
      if (selected_set.contains(parent)) {
        parent_selected = true;
        break;
      }
    }
    if (!parent_selected && (!only_origins || XrAffectOnly::can_move_origin(CTX_data_main(C), ob)))
    {
      data->objects.append(ob);
    }
  }
  if (data->objects.is_empty()) {
    return false;
  }
  data->object_start.resize(data->objects.size());
  data->object_channels.resize(data->objects.size());
  data->center = float3(0.0f);
  for (const int i : data->objects.index_range()) {
    BKE_object_tfm_protected_backup(data->objects[i], &data->object_channels[i]);
    data->object_original.append(data->objects[i]->object_to_world());
    data->center += data->object_original[i].location() / float(data->objects.size());
  }
  data->center_current = data->center;
  data->use_proportional = scene->toolsettings->proportional_objects != 0;
  if (data->use_proportional) {
    wm_xr_transform_object_neighbors_init(C, data, selected_set);
  }
  Vector<Object *> moved = data->objects;
  for (const XrTransformNeighbor &neighbor : data->object_neighbors) {
    if (!only_origins || XrAffectOnly::can_move_origin(CTX_data_main(C), neighbor.ob)) {
      moved.append(neighbor.ob);
    }
  }
  data->affect.begin(C, moved);
  wm_xr_physics_grab_begin(scene, data->objects);
  data->has_physics_grab = true;
  return true;
}

/** Move the vertices and points by \a delta (world space), with proportional editing partially. */
static void wm_xr_transform_write_edit(bContext *C,
                                       XrTransformData *data,
                                       const float4x4 &delta_full)
{
  data->edit_delta = delta_full;
  data->center_current = math::transform_point(delta_full, data->center);

  /* The radius of curves and the size of bones. */
  const wmXrData *xr = &CTX_wm_manager(C)->xr;
  const bool use_shape = data->is_single_shape ||
                         (xr->runtime && xr->runtime->session_state.tools.transform_size);
  const float shape_size = use_shape ? cbrtf(fabsf(math::determinant(float3x3(delta_full)))) :
                                       1.0f;
  float4x4 delta = delta_full;
  if (data->is_single_shape) {
    /* Move and rotate without scaling, that is the size already. */
    delta = float4x4(math::normalize(float3x3(delta_full)));
    delta.location() = data->center_current - math::transform_direction(delta, data->center);
  }

  /* The partial transforms around the center, like the desktop transform: rotated by a part of
   * the angle. For a few steps of the falloff, in between they are blended. */
  Array<float4x4> partial;
  if (data->use_proportional) {
    partial.reinitialize(tools_falloff_steps + 1);
    const float4x4 from_center = math::from_location<float4x4>(data->center);
    const float4x4 to_center = math::from_location<float4x4>(-data->center);
    const float4x4 local = to_center * delta * from_center;
    const float4x4 identity = float4x4::identity();
    for (const int i : partial.index_range()) {
      float4x4 step;
      interp_m4_m4m4(
          step.ptr(), identity.ptr(), local.ptr(), float(i) / float(tools_falloff_steps));
      partial[i] = from_center * step * to_center;
    }
  }

  for (const std::unique_ptr<XrTransformEdit> &edit_ptr : data->edits) {
    XrTransformEdit &edit = *edit_ptr;
    const float4x4 &imat = edit.ob->world_to_object();
    /* New location in object space. */
    auto co_get = [&](const int i) {
      float3 co;
      if (partial.is_empty() || i < edit.selected_num) {
        co = math::transform_point(delta, edit.start[i]);
      }
      else {
        const float step = edit.factors[i] * float(tools_falloff_steps);
        const int step_i = clamp_i(int(step), 0, tools_falloff_steps - 1);
        co = math::interpolate(math::transform_point(partial[step_i], edit.start[i]),
                               math::transform_point(partial[step_i + 1], edit.start[i]),
                               step - float(step_i));
      }
      return math::transform_point(imat, co);
    };
    if (edit.elems_num() == 0) {
      continue;
    }
    if (edit.ob->type != OB_MESH) {
      XrPointsShape shape;
      shape.size = shape_size;
      shape.use_tilt = use_shape;
      shape.factors = edit.factors;
      edit.points_deform.apply(C, imat * delta * edit.ob->object_to_world(), co_get, shape);
      continue;
    }
    const int verts_num = edit.verts.size();
    edit.deform.apply(C, [&](const int i) {
      if (i < verts_num) {
        return wm_xr_model_mirror_co(co_get(i), 0, edit.verts_on_plane[i]);
      }
      const XrMirrorVert &mirror = edit.verts_mirror[i - verts_num];
      return wm_xr_model_mirror_co(
          co_get(mirror.source), mirror.flip, edit.verts_on_plane[mirror.source]);
    });
  }
}

/** Move the vertices and points back to their start locations. */
static void wm_xr_transform_restore_edit(bContext *C, XrTransformData *data)
{
  for (const std::unique_ptr<XrTransformEdit> &edit : data->edits) {
    edit->deform.restore(C);
    edit->points_deform.restore(C);
  }
}

/** Move an object, \a channels are its values before the grab. */
static void wm_xr_transform_write_object(bContext *C,
                                         Object *ob,
                                         const float4x4 &object_to_world,
                                         ObjectTfmProtectedChannels channels)
{
  BKE_object_apply_mat4(ob, object_to_world.ptr(), true, true);
  /* The locks of the object, from the values before the grab. */
  int protectflag = ob->protectflag;
  if ((protectflag & OB_LOCK_ROT) == OB_LOCK_ROT) {
    /* All of the rotation, also as quaternion and axis angle. */
    protectflag |= OB_LOCK_ROTW | OB_LOCK_ROT4D;
  }
  BKE_object_tfm_protected_restore(ob, &channels, short(protectflag));
  DEG_id_tag_update(&ob->id, ID_RECALC_TRANSFORM);
  WM_event_add_notifier(C, NC_OBJECT | ND_TRANSFORM, ob);
}

/** Move an object back to where it was before the grab. */
static void wm_xr_transform_restore_object(bContext *C,
                                           Object *ob,
                                           ObjectTfmProtectedChannels channels)
{
  BKE_object_tfm_protected_restore(
      ob, &channels, OB_LOCK_LOC | OB_LOCK_ROT | OB_LOCK_SCALE | OB_LOCK_ROTW | OB_LOCK_ROT4D);
  DEG_id_tag_update(&ob->id, ID_RECALC_TRANSFORM);
  WM_event_add_notifier(C, NC_OBJECT | ND_TRANSFORM, ob);
}

static void wm_xr_tools_cursor_tag_update(bContext *C)
{
  Scene *scene = CTX_data_scene(C);
  DEG_id_tag_update(&scene->id, ID_RECALC_SYNC_TO_EVAL);
  WM_event_add_notifier(C, NC_SCENE | NA_EDITED, scene);
}

/** Write the end matrices (world space) of the items to the objects, bones or vertices. */
static void wm_xr_transform_write(bContext *C, XrTransformData *data, Span<float4x4> ends)
{
  if (data->is_edit) {
    wm_xr_transform_write_edit(C, data, ends[0]);
    return;
  }
  if (data->is_cursor) {
    Scene *scene = CTX_data_scene(C);
    copy_v3_v3(scene->cursor.location, ends[0].location());
    scene->cursor.set_matrix(math::normalize(float3x3(ends[0])), true);
    wm_xr_tools_cursor_tag_update(C);
    return;
  }

  if (!data->pchans.is_empty()) {
    for (int i = 0; i < data->pchans.size(); i++) {
      Object *ob = data->pchan_objects[i];
      bPoseChannel *pchan = data->pchans[i];
      const Bone *bone = pchan->bone_get(*ob);
      if (!bone) {
        continue;
      }
      if (data->pchan_use_ik[i]) {
        const float3 target = math::transform_point(ob->world_to_object() * ends[i] *
                                                        math::invert(data->pchan_start[i]),
                                                    data->pchan_ik_start[i]);
        copy_v3_v3(ed::transform::pose_auto_ik_target_get(*pchan), target);
        continue;
      }
      /* World to pose space, then to the bone's own channels, respecting its locks. */
      const float4x4 pose_mat = ob->world_to_object() * ends[i];
      float local[4][4];
      BKE_armature_mat_pose_to_bone(bke::PChanBoneConst(pchan, bone), pose_mat.ptr(), local);
      float loc[3], rot[3][3], size[3];
      mat4_to_loc_rot_size(loc, rot, size, local);
      if (!data->pchan_connected[i]) {
        BKE_pchan_protected_location_set(pchan, loc);
      }
      BKE_pchan_protected_rotation_set(pchan, rot);
      BKE_pchan_protected_scale_set(pchan, size);
    }
    wm_xr_pose_mirror_apply(data);
    Object *ob_prev = nullptr;
    for (Object *ob : data->pchan_objects) {
      if (ob != ob_prev) {
        DEG_id_tag_update(&ob->id, ID_RECALC_GEOMETRY);
        WM_event_add_notifier(C, NC_OBJECT | ND_POSE, ob);
        ob_prev = ob;
      }
    }
    return;
  }

  data->center_current = float3(0.0f);
  for (const int i : data->objects.index_range()) {
    wm_xr_transform_write_object(C, data->objects[i], ends[i], data->object_channels[i]);
    data->center_current += ends[i].location() / float(ends.size());
  }

  /* Proportional editing: a part of the change of the closest object, like in edit mode. */
  const float4x4 from_center = math::from_location<float4x4>(data->center);
  const float4x4 to_center = math::from_location<float4x4>(-data->center);
  const float4x4 identity = float4x4::identity();
  for (const XrTransformNeighbor &neighbor : data->object_neighbors) {
    if (neighbor.factor == 0.0f) {
      continue;
    }
    const float4x4 local = to_center * ends[neighbor.closest] *
                           math::invert(data->object_original[neighbor.closest]) * from_center;
    float4x4 partial;
    interp_m4_m4m4(partial.ptr(), identity.ptr(), local.ptr(), neighbor.factor);
    wm_xr_transform_write_object(
        C, neighbor.ob, from_center * partial * to_center * neighbor.start, neighbor.channels);
  }
  data->affect.update(C);
}

/** Move the objects of proportional editing back to where they were before the grab. */
static void wm_xr_transform_restore_object_neighbors(bContext *C, const XrTransformData *data)
{
  for (const XrTransformNeighbor &neighbor : data->object_neighbors) {
    if (neighbor.factor != 0.0f) {
      wm_xr_transform_restore_object(C, neighbor.ob, neighbor.channels);
    }
  }
}

/** Remember the keyframes of everything that moves, before they are changed by recording. */
static void wm_xr_transform_record_backup_create(XrTransformData *data)
{
  auto add = [&](Object *ob) {
    for (const XrRecordBackup &backup : data->record_backup) {
      if (backup.ob == ob) {
        return;
      }
    }
    const AnimData *adt = BKE_animdata_from_id(&ob->id);
    XrRecordBackup backup{ob, adt && adt->action};
    for (const FCurve *fcu : animrig::fcurves_for_assigned_action(adt)) {
      if (fcu->fpt) {
        /* Baked samples, they can't be keyed. */
        continue;
      }
      backup.curves.append({fcu->rna_path(),
                            fcu->array_index,
                            Vector<BezTriple>(Span<BezTriple>(fcu->bezt, fcu->totvert))});
    }
    data->record_backup.append(std::move(backup));
  };
  for (Object *ob : data->objects) {
    add(ob);
  }
  for (Object *ob : data->pchan_objects) {
    add(ob);
  }
  for (const XrTransformNeighbor &neighbor : data->object_neighbors) {
    add(neighbor.ob);
  }
}

/** Take the keyframes back that were recorded during the grab. */
static void wm_xr_transform_record_restore(bContext *C, XrTransformData *data)
{
  if (data->record_backup.is_empty()) {
    return;
  }
  for (const XrRecordBackup &backup : data->record_backup) {
    AnimData *adt = BKE_animdata_from_id(&backup.ob->id);
    if (!adt || !adt->action) {
      continue;
    }
    animrig::Action &action = adt->action->wrap();
    /* A copy, removing changes the original. */
    const Vector<FCurve *> fcurves(animrig::fcurves_for_assigned_action(adt));
    for (FCurve *fcu : fcurves) {
      if (fcu->fpt) {
        continue;
      }
      const XrRecordBackup::Curve *curve = nullptr;
      for (const XrRecordBackup::Curve &iter : backup.curves) {
        if (iter.array_index == fcu->array_index && fcu->rna_path() == iter.rna_path) {
          curve = &iter;
          break;
        }
      }
      if (!curve) {
        animrig::action_fcurve_remove(action, *fcu);
        continue;
      }
      BKE_fcurve_bezt_resize(*fcu, curve->keys.size());
      std::copy(curve->keys.begin(), curve->keys.end(), fcu->bezt);
      fcu->active_keyframe_index = FCURVE_ACTIVE_KEYFRAME_NONE;
    }
    DEG_id_tag_update(&action.id, ID_RECALC_ANIMATION_NO_FLUSH);
    if (!backup.has_action && !animrig::unassign_action(backup.ob->id)) {
      BKE_report(CTX_wm_reports(C), RPT_WARNING, "Could not remove the recorded action");
    }
    DEG_id_tag_update(&backup.ob->id, ID_RECALC_ANIMATION);
  }
  data->record_backup.clear();
  DEG_relations_tag_update(CTX_data_main(C));
  WM_event_add_notifier(C, NC_ANIMATION | ND_KEYFRAME | NA_EDITED, nullptr);
}

/** Remove the temporary IK constraints. \param apply: Give the bones the pose of the chains. */
static void wm_xr_transform_ik_end(bContext *C, XrTransformData *data, const bool apply)
{
  if (data->ik_objects.is_empty()) {
    return;
  }
  Main *bmain = CTX_data_main(C);
  if (apply) {
    /* The solved chains with the last location of the hand. */
    CTX_data_ensure_evaluated_depsgraph(C);
  }
  for (Object *ob : data->ik_objects) {
    /* Undo or loading a file may have removed the armature. */
    if (BLI_findindex(&bmain->objects, ob) == -1 || ob->type != OB_ARMATURE || !ob->pose) {
      continue;
    }
    for (bPoseChannel *pchan : ed::transform::pose_auto_ik_end(*bmain, *ob, apply)) {
      data->ik_changed.append({ob, pchan});
    }
    WM_event_add_notifier(C, NC_OBJECT | ND_POSE, ob);
  }
  data->ik_objects.clear();
}

/**
 * Physics that depend on the moved objects have to be simulated again.
 * \return True if there is a bake that does not fit anymore.
 */
static bool wm_xr_transform_physics_reset(bContext *C, const XrTransformData *data)
{
  Scene *scene = CTX_data_scene(C);
  bool is_bake_outdated = false;
  for (Object *ob : data->objects) {
    is_bake_outdated |= wm_xr_physics_caches_reset(scene, ob);
  }
  for (const XrTransformNeighbor &neighbor : data->object_neighbors) {
    if (neighbor.factor != 0.0f) {
      is_bake_outdated |= wm_xr_physics_caches_reset(scene, neighbor.ob);
    }
  }
  return is_bake_outdated;
}

/** Go back to the state before the grab. */
static void wm_xr_transform_restore(bContext *C, XrTransformData *data)
{
  wm_xr_transform_ik_end(C, data, false);
  wm_xr_transform_record_restore(C, data);
  if (data->is_cursor) {
    CTX_data_scene(C)->cursor = data->cursor_original;
    wm_xr_tools_cursor_tag_update(C);
    return;
  }
  for (const XrPoseMirror &mirror : data->pchan_mirrors) {
    wm_xr_pose_channel_start_restore(mirror.start, *mirror.pchan);
  }
  if (data->is_edit) {
    wm_xr_transform_restore_edit(C, data);
    if (data->is_extruded) {
      data->extrude.cancel(C);
    }
    return;
  }
  for (const int i : data->pchans.index_range()) {
    bPoseChannel *pchan = data->pchans[i];
    wm_xr_pose_channel_start_restore(data->pchan_channels[i], *pchan);
    Object *ob = data->pchan_objects[i];
    DEG_id_tag_update(&ob->id, ID_RECALC_GEOMETRY);
    WM_event_add_notifier(C, NC_OBJECT | ND_POSE, ob);
  }
  for (const int i : data->objects.index_range()) {
    wm_xr_transform_restore_object(C, data->objects[i], data->object_channels[i]);
    wm_xr_physics_grab_cancel(
        CTX_data_scene(C), data->objects[i], data->object_original[i], data->object_channels[i]);
  }
  wm_xr_transform_restore_object_neighbors(C, data);
  data->affect.restore();
  wm_xr_transform_physics_reset(C, data);
}

/**
 * Can the grab go on? Not after something else changed the scene, e.g. undo on the desktop or a
 * mode change in a window that the other hand clicked: the objects and vertices may be gone.
 */
static bool wm_xr_transform_is_valid(const bContext *C, const XrTransformData *data)
{
  if (data->undo_step != wm_xr_tools_undo_step_get(C)) {
    return false;
  }
  const Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  if (!scene || !view_layer) {
    return false;
  }
  BKE_view_layer_synced_ensure(*CTX_data_main(C), scene, view_layer);
  for (const Span<Object *> objects : {data->objects.as_span(), data->pchan_objects.as_span()}) {
    for (Object *ob : objects) {
      /* Only compares the pointer, a deleted object is not in the view layer. */
      if (!BKE_view_layer_base_find(view_layer, ob)) {
        return false;
      }
    }
  }
  for (const XrTransformNeighbor &neighbor : data->object_neighbors) {
    if (!BKE_view_layer_base_find(view_layer, neighbor.ob)) {
      return false;
    }
  }
  if (data->is_started && !data->is_cursor) {
    const Vector<Object *> edit_objects = wm_xr_direct_edit_objects(C);
    if (data->is_edit == edit_objects.is_empty()) {
      return false;
    }
    for (const std::unique_ptr<XrTransformEdit> &edit : data->edits) {
      if (!edit_objects.contains(edit->ob)) {
        return false;
      }
      if (edit->elems_num() > 0 &&
          !(edit->ob->type == OB_MESH ? edit->deform.is_valid() :
                                        edit->points_deform.is_valid(*scene)))
      {
        return false;
      }
    }
  }
  return true;
}

/**
 * Handle grab: move along, rotate around or scale along one axis, following the
 * controller location relative to the handle center. The change in world space is written to
 * \a r_delta.
 * \param item_center, item_axis: What turns or scales around another point than the handles (the
 * pivot "Individual Origins"). Otherwise the center and axis of the handles.
 */
static void wm_xr_transform_handle_delta(const XrTransformData *data,
                                         const wmXrActionData *actiondata,
                                         const XrTransformSteps &steps,
                                         const bool precision,
                                         const float item_center[3],
                                         const float item_axis[3],
                                         float r_delta[4][4])
{
  const int type = data->handle / 3;
  const float *axis = data->handle_axis;
  const float *center = data->handle_center;
  float loc[3];
  copy_v3_v3(loc, actiondata->controller_loc);
  if (precision) {
    interp_v3_v3v3(loc, data->handle_loc_start, loc, tools_precision_factor);
  }

  unit_m4(r_delta);
  switch (eXrHandleType(type)) {
    case XR_HANDLE_MOVE: {
      float d[3];
      sub_v3_v3v3(d, loc, data->handle_loc_start);
      const float dist = wm_xr_transform_snap(dot_v3v3(d, axis), steps.location);
      mul_v3_v3fl(r_delta[3], axis, dist);
      break;
    }
    case XR_HANDLE_ROTATE: {
      float v0[3], v1[3];
      sub_v3_v3v3(v0, data->handle_loc_start, center);
      sub_v3_v3v3(v1, loc, center);
      madd_v3_v3fl(v0, axis, -dot_v3v3(v0, axis));
      madd_v3_v3fl(v1, axis, -dot_v3v3(v1, axis));
      if (normalize_v3(v0) < 1e-6f || normalize_v3(v1) < 1e-6f) {
        break;
      }
      float cross[3];
      cross_v3_v3v3(cross, v0, v1);
      float angle = atan2f(dot_v3v3(cross, axis), dot_v3v3(v0, v1));
      angle = wm_xr_transform_snap(angle, steps.rotation);
      float rot[3][3], rot4[4][4], pivot[4][4], pivot_inv[4][4];
      axis_angle_normalized_to_mat3(rot, item_axis, angle);
      copy_m4_m3(rot4, rot);
      unit_m4(pivot);
      copy_v3_v3(pivot[3], item_center);
      invert_m4_m4(pivot_inv, pivot);
      mul_m4_series(r_delta, pivot, rot4, pivot_inv);
      break;
    }
    case XR_HANDLE_SCALE: {
      float d0[3], d1[3];
      sub_v3_v3v3(d0, data->handle_loc_start, center);
      sub_v3_v3v3(d1, loc, center);
      const float p0 = dot_v3v3(d0, axis);
      const float p1 = dot_v3v3(d1, axis);
      if (fabsf(p0) < 1e-6f) {
        break;
      }
      const float fac = wm_xr_transform_snap(p1 / p0, steps.scale);
      /* Scale along the axis around the center: I + (fac - 1) * axis * axis^T. */
      float scale[4][4], pivot[4][4], pivot_inv[4][4];
      unit_m4(scale);
      for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
          scale[i][j] += (fac - 1.0f) * item_axis[i] * item_axis[j];
        }
      }
      unit_m4(pivot);
      copy_v3_v3(pivot[3], item_center);
      invert_m4_m4(pivot_inv, pivot);
      mul_m4_series(r_delta, pivot, scale, pivot_inv);
      break;
    }
  }
}

/** Upper limit of moved points tested for geometry snapping (per update). */
static constexpr int tools_snap_sources_max = 4096;

/** Collect the moved points and the objects to snap to, at the first use in a grab. */
static void wm_xr_transform_snap_init(bContext *C, wmXrSessionState *state, XrTransformData *data)
{
  data->snap_init = true;
  Vector<const Object *> exclude;
  Vector<const Object *> frozen;
  if (data->is_cursor) {
    data->snap_sources.append(float3(0.0f));
    data->snap_source_items.append(0);
  }
  else if (data->is_edit) {
    for (Object *ob : wm_xr_direct_edit_objects(C)) {
      /* Of meshes the part that doesn't move is left. */
      if (data->use_proportional || ob->type != OB_MESH) {
        exclude.append(ob);
      }
    }
    const int64_t stride = std::max<int64_t>(1,
                                             data->selected_start.size() / tools_snap_sources_max);
    for (int64_t i = 0; i < data->selected_start.size(); i += stride) {
      data->snap_sources.append(data->selected_start[i]);
      data->snap_source_items.append(0);
    }
  }
  else if (!data->pchans.is_empty()) {
    /* Heads of the bones (connected bones keep their head). The armatures and their children
     * are left out: they move or deform with the bones. */
    for (int i = 0; i < data->pchans.size(); i++) {
      if (!data->pchan_connected[i]) {
        /* Auto IK moves the tail. */
        data->snap_sources.append(data->pchan_use_ik[i] ?
                                      math::transform_point(math::invert(data->pchan_start[i]),
                                                            data->pchan_ik_start[i]) :
                                      float3(0.0f));
        data->snap_source_items.append(i);
      }
      exclude.append_non_duplicates(data->pchan_objects[i]);
    }
  }
  else if (data->affect.moves_origins()) {
    /* The origins move, the geometry around them stays and is the main thing to snap to. */
    for (const int i : data->objects.index_range()) {
      data->snap_sources.append(float3(0.0f));
      data->snap_source_items.append(i);
      frozen.append(data->objects[i]);
    }
    for (const XrTransformNeighbor &neighbor : data->object_neighbors) {
      if (neighbor.factor != 0.0f) {
        frozen.append(neighbor.ob);
      }
    }
  }
  else {
    /* Vertices of the evaluated meshes (object space), the origin of other objects. */
    Depsgraph *depsgraph = CTX_data_ensure_evaluated_depsgraph(C);
    Vector<const Mesh *> meshes;
    int64_t total = 0;
    for (Object *ob : data->objects) {
      const Object *ob_eval = DEG_get_evaluated(depsgraph, ob);
      const Mesh *mesh = ob_eval ? BKE_object_get_evaluated_mesh(ob_eval) : nullptr;
      meshes.append((mesh && mesh->verts_num > 0) ? mesh : nullptr);
      total += mesh ? mesh->verts_num : 1;
      exclude.append(ob);
    }
    for (const XrTransformNeighbor &neighbor : data->object_neighbors) {
      if (neighbor.factor != 0.0f) {
        exclude.append(neighbor.ob);
      }
    }
    const int64_t stride = std::max<int64_t>(1, total / tools_snap_sources_max);
    for (int i = 0; i < data->objects.size(); i++) {
      if (!meshes[i]) {
        data->snap_sources.append(float3(0.0f));
        data->snap_source_items.append(i);
        continue;
      }
      const Span<float3> positions = meshes[i]->vert_positions();
      for (int64_t v = 0; v < positions.size(); v += stride) {
        data->snap_sources.append(positions[v]);
        data->snap_source_items.append(i);
      }
    }
  }
  data->snap_targets = wm_xr_snap_targets_create(C, state, exclude, frozen);
}

static void wm_xr_transform_snap_uninit(XrTransformData *data)
{
  wm_xr_snap_targets_free(data->snap_targets);
  data->snap_targets = nullptr;
  data->snap_sources.clear();
  data->snap_source_items.clear();
  data->snap_init = false;
}

/** Index of the active object if it is moved, otherwise the first one. */
static int wm_xr_transform_active_item(const bContext *C, const XrTransformData *data)
{
  return max_ii(0, int(data->objects.first_index_of_try(CTX_data_active_object(C))));
}

/**
 * The points that may snap, for the items at \a ends: all moved points, or one point following
 * \a source, the "Snap Base" setting of the scene.
 */
static Vector<float3> wm_xr_transform_snap_points(bContext *C,
                                                  const XrTransformData *data,
                                                  const eSnapSourceOP source,
                                                  const Span<float4x4> ends)
{
  Vector<float3> points;
  if (source == SCE_SNAP_SOURCE_CLOSEST) {
    points.resize(data->snap_sources.size());
    for (const int i : points.index_range()) {
      points[i] = math::transform_point(ends[data->snap_source_items[i]], data->snap_sources[i]);
    }
    return points;
  }

  if (data->is_edit) {
    for (const float3 &co : data->selected_start) {
      points.append(math::transform_point(ends[0], co));
    }
  }
  else if (data->is_cursor) {
    return {ends[0].location()};
  }
  else {
    const Object *obact = CTX_data_active_object(C);
    const bPoseChannel *pchan_active = CTX_data_active_pose_bone(C);
    for (const int i : ends.index_range()) {
      if (!data->pchans.is_empty() && data->pchan_connected[i]) {
        continue;
      }
      const float3 co = (!data->pchans.is_empty() && data->pchan_use_ik[i]) ?
                            math::transform_point(ends[i] * math::invert(data->pchan_start[i]),
                                                  data->pchan_ik_start[i]) :
                            ends[i].location();
      if (source == SCE_SNAP_SOURCE_ACTIVE &&
          (data->pchans.is_empty() ? data->objects[i] == obact : data->pchans[i] == pchan_active))
      {
        return {co};
      }
      points.append(co);
    }
  }
  if (points.is_empty()) {
    return points;
  }
  if (source == SCE_SNAP_SOURCE_CENTER) {
    return {bounds::min_max(points.as_span())->center()};
  }
  /* Median, also when nothing active is moved. */
  float3 center(0.0f);
  for (const float3 &co : points) {
    center += co;
  }
  return {center / float(points.size())};
}

/**
 * Geometry snapping: the offset (world space) that moves the moved point closest to an element in
 * \a mode onto it, for the items at \a ends. \return False if nothing is close enough.
 * \param r_item: Index of the item of that point.
 * \param r_normal: Normal of the element, zero if it has none.
 */
static bool wm_xr_transform_snap_geometry(bContext *C,
                                          wmXrSessionState *state,
                                          XrTransformData *data,
                                          const eSnapMode mode,
                                          Span<float4x4> ends,
                                          float r_offset[3],
                                          int &r_item,
                                          float3 &r_normal)
{
  if (!data->snap_init) {
    wm_xr_transform_snap_init(C, state, data);
  }
  const eSnapSourceOP source_type = CTX_data_scene(C)->toolsettings->snap_target;
  const Vector<float3> points = wm_xr_transform_snap_points(C, data, source_type, ends);
  int source;
  float target[3];
  const eSnapMode type = wm_xr_snap_targets_find(C,
                                                 state,
                                                 data->snap_targets,
                                                 mode,
                                                 points,
                                                 wm_xr_snap_radius(CTX_wm_manager(C), state),
                                                 &source,
                                                 target,
                                                 r_normal);
  if (type == SCE_SNAP_TO_NONE) {
    return false;
  }
  sub_v3_v3v3(r_offset, target, points[source]);
  copy_v3_v3(state->tools.snap_point_source, points[source]);
  copy_v3_v3(state->tools.snap_point_target, target);
  state->tools.snap_point_type = type;
  r_item = (source_type == SCE_SNAP_SOURCE_CLOSEST) ? data->snap_source_items[source] :
                                                      wm_xr_transform_active_item(C, data);
  return true;
}

/** The offset (world space) that moves the selection onto the grid of the world. */
static bool wm_xr_transform_snap_grid(bContext *C,
                                      const XrTransformData *data,
                                      const float step,
                                      const Span<float4x4> ends,
                                      float r_offset[3])
{
  /* There is no closest target, use the origin (of an object) or the center. */
  const eSnapSourceOP source = CTX_data_scene(C)->toolsettings->snap_target;
  const Vector<float3> points = wm_xr_transform_snap_points(
      C, data, (source == SCE_SNAP_SOURCE_CLOSEST) ? SCE_SNAP_SOURCE_MEDIAN : source, ends);
  if (points.is_empty()) {
    return false;
  }
  for (const int i : IndexRange(3)) {
    r_offset[i] = wm_xr_transform_snap(points[0][i], step) - points[0][i];
  }
  return true;
}

/** "Align Rotation to Target": turn the Z axis of the item \a item towards \a normal. */
static void wm_xr_transform_align_rotation(const XrTransformData *data,
                                           const int item,
                                           const float3 &pivot,
                                           const float3 &normal,
                                           MutableSpan<float4x4> ends)
{
  const float3 z_axis = math::normalize(
      data->is_edit ? math::transform_direction(ends[item], data->selected_normal) :
                      ends[item].z_axis());
  if (math::is_zero(z_axis)) {
    return;
  }
  float rot[3][3];
  float4x4 rot4;
  rotation_between_vecs_to_mat3(rot, z_axis, normal);
  copy_m4_m3(rot4.ptr(), rot);
  /* All items together, so that they keep their arrangement. */
  const float4x4 rotation = math::from_location<float4x4>(pivot) * rot4 *
                            math::from_location<float4x4>(-pivot);
  for (float4x4 &end : ends) {
    end = rotation * end;
  }
}

/** Vibrate when the selection snaps to something else or to the next increment. */
static void wm_xr_transform_snap_haptic(bContext *C,
                                        const wmXrSessionState *state,
                                        XrTransformData *data,
                                        const wmXrActionData *actiondata,
                                        const Span<float4x4> ends,
                                        const bool snapped_geometry,
                                        const bool snapped_increment)
{
  bool changed = false;
  if (snapped_geometry) {
    const float3 target(state->tools.snap_point_target);
    const int type = state->tools.snap_point_type;
    changed = !data->haptic_snapped || type != data->haptic_snap_type;
    /* On edges and faces the target slides along with the hand. */
    if (!ELEM(type, SCE_SNAP_TO_EDGE, SCE_SNAP_TO_FACE)) {
      const float epsilon = 1e-4f * max_ff(state->viewer_scale, 1e-4f);
      changed |= math::distance(target, data->haptic_target) > epsilon;
    }
    data->haptic_target = target;
    data->haptic_snap_type = type;
  }
  data->haptic_snapped = snapped_geometry;

  if (snapped_increment && !ends.is_empty()) {
    changed |= data->haptic_increment &&
               !math::is_equal(*data->haptic_increment, ends[0], 1e-4f);
    data->haptic_increment = ends[0];
  }
  else {
    data->haptic_increment.reset();
  }

  if (changed) {
    wmXrData *xr = &CTX_wm_manager(C)->xr;
    wm_xr_tools_haptic(xr, state, actiondata->user_path, XR_HAPTIC_SNAP);
    if (actiondata->bimanual) {
      wm_xr_tools_haptic(xr, state, actiondata->user_path_other, XR_HAPTIC_SNAP);
    }
  }
}

/**
 * Both hands with a pivot: turn and scale around it by the change \a delta of the hands, without
 * moving along with them.
 * \param basis: Axes of local constraints.
 * \return The change in world space.
 */
static float4x4 wm_xr_transform_pivot_delta(const XrTransformSettings &settings,
                                            const float delta[4][4],
                                            const float3 &pivot,
                                            const float basis[3][3])
{
  /* Along the axes of the constraint, so that it also limits scaling to them. */
  float4x4 start = float4x4::identity();
  if (settings.local) {
    copy_m4_m3(start.ptr(), basis);
    normalize_m4(start.ptr());
  }
  float4x4 end = float4x4(delta) * start;
  start.location() = pivot;
  end.location() = pivot;
  float4x4 end_constrained;
  wm_xr_transform_constrain(settings, start.ptr(), end.ptr(), basis, end_constrained.ptr());
  return end_constrained * math::invert(start);
}

/** "Affect Only > Locations": the objects keep their rotation and scale. */
static void wm_xr_transform_only_locations(const XrTransformData *data, MutableSpan<float4x4> ends)
{
  if (!data->only_locations || data->objects.is_empty()) {
    return;
  }
  for (const int i : ends.index_range()) {
    const float3 location = ends[i].location();
    ends[i] = data->object_original[i];
    ends[i].location() = location;
  }
}

/**
 * World space matrices of the moved items for the pose of the controllers, with the axis
 * constraints and snapped to increments.
 * \param r_axis_mask, r_axes: Axes the geometry snapping offset is limited to.
 * \param r_can_snap_location: False when the location doesn't change (rotate and scale handles).
 */
static void wm_xr_transform_ends_calc(bContext *C,
                                      const wmXrSessionState *state,
                                      XrTransformData *data,
                                      const wmXrActionData *actiondata,
                                      const XrTransformSteps &steps,
                                      MutableSpan<float4x4> r_ends,
                                      int &r_axis_mask,
                                      float r_axes[3][3],
                                      bool &r_can_snap_location)
{
  const int modifier = state ? wm_xr_tools_modifier_get(state) : 0;
  const int items_num = r_ends.size();
  r_axis_mask = 0;
  unit_m3(r_axes);
  r_can_snap_location = true;

  if (data->handle != -1) {
    const bool use_individual = data->pivot_type == V3D_AROUND_LOCAL_ORIGINS && !data->is_edit;
    for (int i = 0; i < items_num; i++) {
      const float4x4 start = wm_xr_transform_item_start(data, i);
      float3 center(data->handle_center);
      float3 axis(data->handle_axis);
      if (use_individual) {
        center = start.location();
        if (state && state->tools.constraint_local) {
          axis = math::normalize(start[data->handle % 3].xyz());
        }
      }
      float delta[4][4];
      wm_xr_transform_handle_delta(
          data, actiondata, steps, (modifier & KM_SHIFT) != 0, center, axis, delta);
      r_ends[i] = float4x4(delta) * start;
    }
    if (data->handle / 3 == XR_HANDLE_MOVE) {
      r_axis_mask = 1;
      copy_v3_v3(r_axes[0], data->handle_axis);
    }
    else {
      r_can_snap_location = false;
    }
  }
  else {
    float frame[4][4];
    wm_xr_transform_frame_get(actiondata, frame);

    /* Switching between one and two hands starts a new grab from the current state, so nothing
     * jumps. */
    if (actiondata->bimanual != data->bimanual_prev) {
      if (actiondata->bimanual && state) {
        wm_xr_tools_haptic(
            &CTX_wm_manager(C)->xr, state, actiondata->user_path_other, XR_HAPTIC_GRAB);
      }
      wm_xr_transform_start_store(C, data, frame);
      data->bimanual_prev = actiondata->bimanual;
    }

    /* Precision mode (virtual Shift): damp the controller movement. */
    if (modifier & KM_SHIFT) {
      float damped[4][4];
      interp_m4_m4m4(damped, data->frame_start, frame, tools_precision_factor);
      copy_m4_m4(frame, damped);
    }

    float frame_start_inv[4][4], delta[4][4];
    invert_m4_m4(frame_start_inv, data->frame_start);
    mul_m4_m4m4(delta, frame, frame_start_inv);

    XrTransformSettings settings;
    settings.axes = state ? state->tools.constraint_axes : 0;
    settings.local = state ? state->tools.constraint_local : false;
    settings.steps = steps;

    if (actiondata->bimanual && data->pivot) {
      float basis[3][3];
      const Object *ob_basis = data->is_edit ? CTX_data_edit_object(C) : nullptr;
      copy_m3_m4(basis,
                 (ob_basis ?
                      ob_basis->object_to_world() :
                      wm_xr_transform_item_start(data, wm_xr_transform_active_item(C, data)))
                     .ptr());
      const float4x4 pivot_delta = wm_xr_transform_pivot_delta(
          settings, delta, *data->pivot, basis);
      for (int i = 0; i < items_num; i++) {
        r_ends[i] = pivot_delta * wm_xr_transform_item_start(data, i);
      }
      r_can_snap_location = false;
    }
    else if (data->is_edit) {
      /* Edit mode: transform the selection as one rigid piece around its center. */
      const float3 center = math::transform_point(data->edit_delta_start, data->center);
      float start[4][4], end[4][4], end_constrained[4][4];
      unit_m4(start);
      copy_v3_v3(start[3], center);
      mul_m4_m4m4(end, delta, start);
      float basis[3][3];
      copy_m3_m4(basis, CTX_data_edit_object(C)->object_to_world().ptr());
      wm_xr_transform_constrain(settings, start, end, basis, end_constrained);

      float start_inv[4][4], vert_delta[4][4];
      invert_m4_m4(start_inv, start);
      mul_m4_m4m4(vert_delta, end_constrained, start_inv);
      r_ends[0] = float4x4(vert_delta) * data->edit_delta_start;
      if (settings.local) {
        copy_m3_m3(r_axes, basis);
      }
    }
    else {
      for (int i = 0; i < items_num; i++) {
        const float4x4 start = wm_xr_transform_item_start(data, i);
        float end[4][4], end_constrained[4][4], basis[3][3];
        if (!data->pchans.is_empty() && data->pchan_connected[i]) {
          /* Connected bone: the head stays, the bone turns towards the hand. */
          float head[3], v0[3], v1[3];
          copy_v3_v3(head, start.location());
          sub_v3_v3v3(v0, data->frame_start[3], head);
          sub_v3_v3v3(v1, frame[3], head);
          copy_m4_m4(end, start.ptr());
          if (normalize_v3(v0) > 1e-6f && normalize_v3(v1) > 1e-6f) {
            float rot[3][3], rot4[4][4], pivot[4][4], pivot_inv[4][4], swing[4][4];
            rotation_between_vecs_to_mat3(rot, v0, v1);
            copy_m4_m3(rot4, rot);
            unit_m4(pivot);
            copy_v3_v3(pivot[3], head);
            invert_m4_m4(pivot_inv, pivot);
            mul_m4_series(swing, pivot, rot4, pivot_inv);
            mul_m4_m4m4(end, swing, start.ptr());
          }
        }
        else {
          mul_m4_m4m4(end, delta, start.ptr());
        }
        if (actiondata->bimanual && data->pivot_type == V3D_AROUND_LOCAL_ORIGINS) {
          /* Each around its own origin, they don't move. */
          copy_v3_v3(end[3], start.location());
          r_can_snap_location = false;
        }
        copy_m3_m4(basis, start.ptr());
        wm_xr_transform_constrain(settings, start.ptr(), end, basis, end_constrained);
        r_ends[i] = float4x4(end_constrained);
        if (i == 0 && settings.local) {
          copy_m3_m3(r_axes, basis);
        }
      }
    }
    r_axis_mask = settings.axes;
  }
  wm_xr_transform_only_locations(data, r_ends);
}

static void wm_xr_transform_apply(bContext *C,
                                  wmOperator *op,
                                  XrTransformData *data,
                                  const wmXrActionData *actiondata)
{
  wmXrSessionState *state = wm_xr_tools_state_get(C);
  const int modifier = state ? wm_xr_tools_modifier_get(state) : 0;
  /* The snap settings of the scene, shared with the desktop transform. */
  const ToolSettings *ts = CTX_data_scene(C)->toolsettings;
  const bool snap = ((ts->snap_flag & SCE_SNAP) != 0) != ((modifier & KM_CTRL) != 0);
  const eSnapMode snap_mode = snap ? ts->snap_mode : SCE_SNAP_TO_NONE;
  const bool snap_increment = (snap_mode & (SCE_SNAP_TO_INCREMENT | SCE_SNAP_TO_GRID)) != 0;
  /* Geometry snapping moves only. */
  const bool snap_geometry = state && wm_xr_snap_mode_is_geometry(snap_mode) &&
                             (ts->snap_transform_mode_flag & SCE_SNAP_TRANSFORM_MODE_TRANSLATE);

  /* The grid gets coarser when the viewer is larger, like it does when zooming out. */
  XrTransformSteps steps;
  if (snap_increment) {
    steps.location = RNA_float_get(op->ptr, "snap_location") *
                     (state ? powf(10.0f, roundf(log10f(max_ff(state->viewer_scale, 1e-6f)))) :
                              1.0f);
    steps.rotation = RNA_float_get(op->ptr, "snap_rotation");
    steps.scale = RNA_float_get(op->ptr, "snap_scale");
  }
  const float grid_step = (snap_mode & SCE_SNAP_TO_GRID) ? steps.location : 0.0f;
  if (grid_step != 0.0f) {
    /* The location is snapped, not its change. */
    steps.location = 0.0f;
  }

  Vector<float4x4> ends(wm_xr_transform_items_num(data));
  int axis_mask;
  float axes[3][3];
  bool can_snap_location;
  wm_xr_transform_ends_calc(C,
                            state,
                            data,
                            actiondata,
                            snap_geometry ? XrTransformSteps() : steps,
                            ends,
                            axis_mask,
                            axes,
                            can_snap_location);

  bool snapped = false;
  bool has_offset = false;
  float offset[3];
  int snap_item = 0;
  float3 snap_normal(0.0f);
  if (snap_geometry && can_snap_location && !ends.is_empty() &&
      wm_xr_transform_snap_geometry(
          C, state, data, snap_mode, ends, offset, snap_item, snap_normal))
  {
    snapped = has_offset = true;
  }
  else if (snap_increment) {
    if (snap_geometry) {
      /* Both enabled and no geometry in reach: increments. */
      wm_xr_transform_ends_calc(
          C, state, data, actiondata, steps, ends, axis_mask, axes, can_snap_location);
    }
    has_offset = grid_step != 0.0f && can_snap_location &&
                 wm_xr_transform_snap_grid(C, data, grid_step, ends, offset);
  }
  if (has_offset) {
    if (axis_mask) {
      /* Only along the constraint axes. */
      normalize_m3(axes);
      float limited[3] = {0.0f, 0.0f, 0.0f};
      for (int i = 0; i < 3; i++) {
        if (axis_mask & (1 << i)) {
          madd_v3_v3fl(limited, axes[i], dot_v3v3(offset, axes[i]));
        }
      }
      copy_v3_v3(offset, limited);
    }
    for (float4x4 &end : ends) {
      end.location() += float3(offset);
    }
  }
  if (snapped && (ts->snap_flag & SCE_SNAP_ROTATE) && !axis_mask && data->pchans.is_empty() &&
      !data->only_locations && !math::is_zero(snap_normal))
  {
    wm_xr_transform_align_rotation(
        data, snap_item, float3(state->tools.snap_point_target), snap_normal, ends);
  }
  if (state) {
    state->tools.snap_point_visible = snapped;
    wm_xr_transform_snap_haptic(C, state, data, actiondata, ends, snapped, snap_increment && !snapped);
  }
  wm_xr_transform_write(C, data, ends);
}

/** RNA paths of the transform channels to key (location, rotation for \a rotmode, scale). */
static Vector<RNAPath> wm_xr_transform_key_paths(const short rotmode, const bool location)
{
  Vector<RNAPath> paths;
  if (location) {
    paths.append({"location"});
  }
  paths.append({animrig::get_rotation_mode_path(eRotationModes(rotmode))});
  paths.append({"scale"});
  return paths;
}

/** Auto-keying (when enabled in the scene): key the moved objects or bones, like the transform. */
static void wm_xr_transform_autokey(bContext *C, XrTransformData *data)
{
  Scene *scene = CTX_data_scene(C);
  if (!scene || data->is_edit || data->is_cursor || !animrig::is_autokey_on(scene)) {
    return;
  }
  for (int i = 0; i < data->pchans.size(); i++) {
    bPoseChannel *pchan = data->pchans[i];
    if (data->pchan_use_ik[i]) {
      continue;
    }
    animrig::autokeyframe_pose_channel(
        C,
        scene,
        data->pchan_objects[i],
        pchan,
        wm_xr_transform_key_paths(pchan->rotmode, !data->pchan_connected[i]),
        0);
  }
  for (const auto &[ob, pchan] : data->ik_changed) {
    animrig::autokeyframe_pose_channel(
        C, scene, ob, pchan, wm_xr_transform_key_paths(pchan->rotmode, false), 0);
  }
  for (const XrPoseMirror &mirror : data->pchan_mirrors) {
    if (mirror.use_ik) {
      continue;
    }
    animrig::autokeyframe_pose_channel(
        C,
        scene,
        mirror.ob,
        mirror.pchan,
        wm_xr_transform_key_paths(mirror.pchan->rotmode, !mirror.is_connected),
        0);
  }
  for (Object *ob : data->objects) {
    animrig::autokeyframe_object(C, scene, ob, wm_xr_transform_key_paths(ob->rotmode, true));
  }
  for (const XrTransformNeighbor &neighbor : data->object_neighbors) {
    if (neighbor.factor != 0.0f) {
      animrig::autokeyframe_object(
          C, scene, neighbor.ob, wm_xr_transform_key_paths(neighbor.ob->rotmode, true));
    }
  }
  WM_event_add_notifier(C, NC_ANIMATION | ND_KEYFRAME | NA_EDITED, nullptr);
}

/** "Auto Merge" of the tool settings: merge the moved vertices with others, like the transform. */
static void wm_xr_transform_automerge(bContext *C, XrTransformData *data)
{
  const ToolSettings &ts = *CTX_data_scene(C)->toolsettings;
  if (!data->is_edit || !(ts.automerge & AUTO_MERGE)) {
    return;
  }
  for (const std::unique_ptr<XrTransformEdit> &edit : data->edits) {
    if (edit->ob->type != OB_MESH) {
      continue;
    }
    EditMesh *em = BKE_editmesh_from_object(edit->ob);
    BMesh *bm = em->bm;
    const bool has_face_select = bm->totfacesel != 0;
    BM_mesh_elem_hflag_disable_all(bm, BM_VERT, BM_ELEM_TAG, false);
    for (const XrMirrorVert &mirror : edit->verts_mirror) {
      BM_elem_flag_enable(mirror.vert, BM_ELEM_TAG);
    }
    const char hflag = BM_ELEM_SELECT | BM_ELEM_TAG;
    /* Merged vertices are freed. */
    edit->deform.clear();
    edit->verts.clear();
    edit->verts_mirror.clear();
    if (ts.automerge & AUTO_MERGE_AND_SPLIT) {
      EDBM_automerge_and_split(edit->ob, true, true, true, hflag, ts.doublimit);
    }
    else {
      EDBM_automerge(edit->ob, true, hflag, ts.doublimit, false);
    }
    if (has_face_select && em->selectmode == SCE_SELECT_FACE) {
      EDBM_selectmode_flush_ex(bm, SCE_SELECT_EDGE);
    }
  }
}

static void wm_xr_transform_uninit(bContext *C, wmOperator *op)
{
  XrTransformData *data = static_cast<XrTransformData *>(op->customdata);
  if (data) {
    wm_xr_transform_ik_end(C, data, false);
    wm_xr_transform_snap_uninit(data);
    if (data->has_physics_grab) {
      wm_xr_physics_grab_end();
    }
  }
  if (wmXrSessionState *state = wm_xr_tools_state_get(C)) {
    state->tools.snap_point_visible = false;
    state->tools.proportional_visible = false;
  }
  MEM_delete(data);
  op->customdata = nullptr;
}

/** Start moving the selection, or the handle \a handle of it (-1 for none). */
static bool wm_xr_transform_start(bContext *C,
                                  const wmXrSessionState *state,
                                  XrTransformData *data,
                                  const wmXrActionData *actiondata,
                                  const int handle)
{
  if (handle != -1) {
    const wmXrDirectHandles &handles = state->tools.handles;
    data->handle = handle;
    copy_v3_v3(data->handle_center, handles.center);
    copy_v3_v3(data->handle_axis, handles.axes[handle % 3]);
    copy_v3_v3(data->handle_loc_start, actiondata->controller_loc);
  }
  if (!wm_xr_transform_data_init(C, data)) {
    return false;
  }
  float frame[4][4];
  wm_xr_transform_frame_get(actiondata, frame);
  wm_xr_transform_start_store(C, data, frame);
  data->bimanual_prev = actiondata->bimanual;
  data->is_started = true;
  wm_xr_tools_haptic(&CTX_wm_manager(C)->xr, state, data->user_path, XR_HAPTIC_GRAB);
  return true;
}

/** Did the hand move far enough since the press to drag instead of tapping? */
static bool wm_xr_transform_is_drag(bContext *C,
                                    const wmXrSessionState *state,
                                    const XrTransformData *data,
                                    const wmXrActionData *actiondata)
{
  if (actiondata->bimanual) {
    return true;
  }
  const float distance = tools_drag_distance * wm_xr_direct_scale(CTX_wm_manager(C), state);
  if (len_v3v3(data->press_loc, actiondata->controller_loc) > distance) {
    return true;
  }
  float rot[4];
  rotation_between_quats_to_quat(rot, data->press_rot, actiondata->controller_rot);
  return 2.0f * acosf(min_ff(fabsf(rot[0]), 1.0f)) > tools_drag_angle;
}

/**
 * Proportional editing: the thumbstick of the hand changes the size, which is the setting of the
 * scene.
 */
static void wm_xr_transform_proportional_update(bContext *C,
                                                wmXrSessionState *state,
                                                XrTransformData *data)
{
  if (!data->use_proportional) {
    return;
  }
  ToolSettings *ts = CTX_data_scene(C)->toolsettings;
  const wmXrController *controller = static_cast<const wmXrController *>(BLI_findstring(
      &state->controllers, data->user_path, offsetof(wmXrController, subaction_path)));
  /* Changing the size collects what moves along again. */
  if (controller && fabsf(controller->stick[1]) > 0.3f && data->rate.is_due()) {
    ts->proportional_size = clamp_f(
        ts->proportional_size * (1.0f + controller->stick[1] * 0.03f), 1e-4f, 1e5f);
    if (data->is_edit) {
      wm_xr_transform_restore_edit(C, data);
      wm_xr_transform_edit_update(*CTX_data_scene(C), data);
    }
    else {
      wm_xr_transform_restore_object_neighbors(C, data);
      wm_xr_transform_object_neighbors_update(ts, data);
      /* Other objects are left to snap to. */
      wm_xr_transform_snap_uninit(data);
    }
    data->is_dirty = true;
    WM_event_add_notifier(C, NC_SCENE | ND_TOOLSETTINGS, nullptr);
  }
  copy_v3_v3(state->tools.proportional_center, data->center_current);
  state->tools.proportional_size = ts->proportional_size;
  state->tools.proportional_visible = true;
}

static wmOperatorStatus wm_xr_transform_grab_invoke(bContext *C,
                                                    wmOperator *op,
                                                    const wmEvent *event)
{
  if (!wm_xr_tools_test_event(op, event)) {
    return OPERATOR_PASS_THROUGH;
  }
  const wmXrActionData *actiondata = static_cast<const wmXrActionData *>(event->customdata);
  wmXrSessionState *state = wm_xr_tools_state_get(C);
  if (!state) {
    return OPERATOR_PASS_THROUGH;
  }
  wmXrToolsState &tools = state->tools;

  XrTransformData *data = MEM_new<XrTransformData>(__func__);
  op->customdata = data;
  state->ui_panel.context_hold_used = true;
  STRNCPY(data->user_path, actiondata->user_path);
  copy_v3_v3(data->press_loc, actiondata->controller_loc);
  copy_qt_qt(data->press_rot, actiondata->controller_rot);
  data->undo_step = wm_xr_tools_undo_step_get(C);

  /* From here on the operator always runs until the trigger is released, also if there is nothing
   * to do. Otherwise the held trigger would start it again. */
  if (STREQ(tools.grab_continue_path, data->user_path)) {
    /* The other hand let go, this one still holds the selection. */
    data->is_cursor = tools.grab_continue_cursor;
    data->is_cancelled = tools.grab_continue_cancelled ||
                         !wm_xr_transform_start(C, state, data, actiondata, -1);
  }
  else {
    const bool toggle = (wm_xr_tools_modifier_get(state) & KM_SHIFT) != 0;
    const int hover = wm_xr_direct_grab_select(
        C, state, data->user_path, toggle, &data->was_selected);
    if (hover == XR_HOVER_NONE) {
      data->is_cancelled = true;
    }
    else if (hover == XR_HOVER_CURSOR) {
      data->is_cursor = true;
    }
    else if (hover == XR_HOVER_HANDLE) {
      const wmXrController *controller = static_cast<const wmXrController *>(BLI_findstring(
          &state->controllers, data->user_path, offsetof(wmXrController, subaction_path)));
      data->is_cancelled = !wm_xr_transform_start(
          C, state, data, actiondata, controller->hover.handle);
      data->handle_tap_time = BLI_time_now_seconds();
    }
  }
  tools.grab_continue_path[0] = '\0';

  WM_event_add_modal_handler(C, op);
  return OPERATOR_RUNNING_MODAL;
}

static wmOperatorStatus wm_xr_transform_grab_exec(bContext * /*C*/, wmOperator * /*op*/)
{
  return OPERATOR_CANCELLED;
}

static void wm_xr_transform_grab_cancel(bContext *C, wmOperator *op)
{
  /* Also called when the session ends while the trigger is held. */
  XrTransformData *data = static_cast<XrTransformData *>(op->customdata);
  if (data && data->is_started && !data->is_cancelled && wm_xr_transform_is_valid(C, data)) {
    wm_xr_transform_restore(C, data);
  }
  wm_xr_transform_uninit(C, op);
}

/** The trigger is held: move the selection once the hand moved. */
static void wm_xr_transform_grab_update(bContext *C,
                                        wmOperator *op,
                                        wmXrSessionState *state,
                                        XrTransformData *data,
                                        const wmXrActionData *actiondata)
{
  if (data->handle_tap_time != 0.0 && wm_xr_transform_is_drag(C, state, data, actiondata)) {
    data->handle_tap_time = 0.0;
  }
  if (!data->is_started) {
    if (!wm_xr_transform_is_drag(C, state, data, actiondata)) {
      return;
    }
    /* The puller extrudes curves and bones, then the new points follow the hand. */
    data->is_extruded = !data->is_cursor &&
                        wm_xr_direct_drag_extrudes(C, state, data->user_path) &&
                        data->extrude.run(C);
    /* From here, so that nothing jumps. */
    if (!wm_xr_transform_start(C, state, data, actiondata, -1)) {
      if (data->is_extruded) {
        data->extrude.cancel(C);
      }
      data->is_cancelled = true;
      return;
    }
  }
  wm_xr_transform_proportional_update(C, state, data);
  data->is_dirty = true;
  /* Dense meshes take longer to update. */
  if ((!data->is_edit && !data->affect.is_used()) || data->rate.is_due()) {
    data->rate.begin();
    wm_xr_transform_apply(C, op, data, actiondata);
    data->rate.end();
    data->is_dirty = false;
  }
  /* Auto-keying during playback records the movement of the hand, like the desktop transform. */
  const Scene *scene = CTX_data_scene(C);
  if (!data->is_edit && data->recorded_frame != scene->r.cfra &&
      ED_screen_animation_no_scrub(CTX_wm_manager(C)))
  {
    if (data->record_backup.is_empty() && animrig::is_autokey_on(scene)) {
      wm_xr_transform_record_backup_create(data);
    }
    data->recorded_frame = scene->r.cfra;
    wm_xr_transform_autokey(C, data);
  }
}

/** The trigger was released. \return True if something changed. */
static bool wm_xr_transform_grab_finish(bContext *C,
                                        wmOperator *op,
                                        wmXrSessionState *state,
                                        XrTransformData *data,
                                        const wmXrActionData *actiondata)
{
  if (data->is_cancelled) {
    return false;
  }
  const bool is_handle_tap = data->handle_tap_time != 0.0 &&
                             BLI_time_now_seconds() - data->handle_tap_time <
                                 tools_handle_tap_time;
  if (is_handle_tap) {
    /* The handle was only in the way of what is behind it. */
    wm_xr_transform_restore(C, data);
  }
  if (!data->is_started || is_handle_tap) {
    /* A tap: what was not selected is since the press. */
    const bool toggle = (wm_xr_tools_modifier_get(state) & KM_SHIFT) != 0;
    if ((data->was_selected || is_handle_tap) &&
        !wm_xr_direct_tap_select(C, state, data->user_path, toggle))
    {
      return false;
    }
    ED_undo_push(C, "XR Select");
    return true;
  }
  if (data->is_dirty) {
    /* Catch up if the last input was skipped. */
    wm_xr_transform_apply(C, op, data, actiondata);
  }
  if (data->is_cursor) {
    /* No undo step: undo never changes the 3D cursor. */
    return false;
  }
  wm_xr_transform_ik_end(C, data, true);
  wm_xr_transform_autokey(C, data);
  wm_xr_transform_automerge(C, data);
  if (wm_xr_transform_physics_reset(C, data)) {
    BKE_report(
        op->reports, RPT_WARNING, "The physics bake is outdated, delete it to simulate again");
  }
  ED_undo_push(C,
               data->is_edit            ? "XR Transform Mesh" :
               !data->pchans.is_empty() ? "XR Transform Pose" :
                                          "XR Transform");
  return true;
}

static wmOperatorStatus wm_xr_transform_grab_modal(bContext *C,
                                                   wmOperator *op,
                                                   const wmEvent *event)
{
  if (!wm_xr_tools_test_event(op, event)) {
    return OPERATOR_PASS_THROUGH;
  }
  const wmXrActionData *actiondata = static_cast<const wmXrActionData *>(event->customdata);
  XrTransformData *data = static_cast<XrTransformData *>(op->customdata);
  wmXrSessionState *state = wm_xr_tools_state_get(C);
  if (!state) {
    wm_xr_transform_uninit(C, op);
    return OPERATOR_CANCELLED;
  }
  wmXrToolsState &tools = state->tools;

  if (!data->is_cancelled && !wm_xr_transform_is_valid(C, data)) {
    data->is_cancelled = true;
    tools.snap_point_visible = false;
    tools.proportional_visible = false;
  }
  if (tools.gesture_cancel) {
    tools.gesture_cancel = false;
    if (!data->is_cancelled) {
      if (data->is_started) {
        wm_xr_transform_restore(C, data);
      }
      data->is_cancelled = true;
      tools.snap_point_visible = false;
      tools.proportional_visible = false;
      wm_xr_tools_haptic(&CTX_wm_manager(C)->xr, state, data->user_path, XR_HAPTIC_SNAP);
    }
  }

  switch (event->val) {
    case KM_PRESS:
      if (!data->is_cancelled) {
        wm_xr_transform_grab_update(C, op, state, data, actiondata);
      }
      return OPERATOR_RUNNING_MODAL;
    case KM_RELEASE: {
      const bool finished = wm_xr_transform_grab_finish(C, op, state, data, actiondata);
      if (actiondata->bimanual) {
        STRNCPY(tools.grab_continue_path, actiondata->user_path_other);
        tools.grab_continue_cancelled = data->is_cancelled;
        tools.grab_continue_cursor = data->is_cursor;
      }
      else {
        wm_xr_ui_panel_modifier_once_clear(state->ui_panel);
      }
      wm_xr_transform_uninit(C, op);
      return finished ? OPERATOR_FINISHED : OPERATOR_CANCELLED;
    }
    default:
      /* XR events currently only support press and release. */
      BLI_assert_unreachable();
      wm_xr_transform_uninit(C, op);
      return OPERATOR_CANCELLED;
  }
}

static void WM_OT_xr_transform_grab(wmOperatorType *ot)
{
  ot->name = "XR Select and Transform";
  ot->idname = ot_idname_transform;
  ot->description =
      "Select with the VR controller by tapping, or drag the selection to move and rotate it, "
      "with both hands also scale it. The virtual Shift key damps the movement for precise "
      "placement, the virtual Ctrl key toggles snapping";

  ot->invoke = wm_xr_transform_grab_invoke;
  ot->exec = wm_xr_transform_grab_exec;
  ot->modal = wm_xr_transform_grab_modal;
  ot->cancel = wm_xr_transform_grab_cancel;
  ot->poll = wm_xr_tools_sessionactive_poll;

  rna::StructBuilder srna = ot->srna;
  srna.add_float("snap_location")
      .label("Location Increment")
      .description("Location snapping increment (meters)")
      .default_value(0.1f)
      .range(0.0f, 100.0f);
  srna.add_float("snap_rotation")
      .label("Rotation Increment")
      .description("Rotation snapping increment (radians)")
      .default_value(DEG2RADF(15.0f))
      .range(0.0f, float(M_PI));
  srna.add_float("snap_scale")
      .label("Scale Increment")
      .description("Scale snapping increment (factor)")
      .default_value(0.1f)
      .range(0.0f, 10.0f);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Toolbar Tools for the VR "Tools" Radial Menu
 *
 * The toolbar of the 3D viewport is defined in Python (`space_toolsystem_toolbar.py`), these are
 * the tools of the most used modes, by their identifiers. All other tools are reachable through
 * the toolbar of the VR Tool View window and the "Toolbar" shortcut (Shift Space).
 * \{ */

enum eXrToolGroup {
  XR_TOOL_GROUP_OBJECT = 1 << 0,
  XR_TOOL_GROUP_EDIT_MESH = 1 << 1,
  XR_TOOL_GROUP_SCULPT = 1 << 2,
  XR_TOOL_GROUP_PAINT = 1 << 3,
  /** Edit modes without own tools. */
  XR_TOOL_GROUP_OTHER = 1 << 4,
  /** Curves, and the newer curves (hair). */
  XR_TOOL_GROUP_EDIT_CURVE = 1 << 5,
  XR_TOOL_GROUP_EDIT_CURVES = 1 << 6,
  /** Surfaces, metaballs and lattices. */
  XR_TOOL_GROUP_EDIT_SHEAR = 1 << 7,
  XR_TOOL_GROUP_EDIT_TEXT = 1 << 8,
  XR_TOOL_GROUP_EDIT_ARMATURE = 1 << 9,
  XR_TOOL_GROUP_POSE = 1 << 10,
  XR_TOOL_GROUP_SCULPT_CURVES = 1 << 11,
  XR_TOOL_GROUP_PARTICLE = 1 << 12,
  XR_TOOL_GROUP_GP_DRAW = 1 << 13,
  XR_TOOL_GROUP_GP_EDIT = 1 << 14,
  XR_TOOL_GROUP_GP_SCULPT = 1 << 15,
  XR_TOOL_GROUP_GP_WEIGHT = 1 << 16,
  XR_TOOL_GROUP_GP_VERTEX = 1 << 17,
};

struct XrToolDef {
  /** #eXrToolGroup flags: modes in which the tool is listed. */
  int groups;
  const char *idname;
  const char *label;
};

static constexpr int G_OB = XR_TOOL_GROUP_OBJECT;
static constexpr int G_EM = XR_TOOL_GROUP_EDIT_MESH;
static constexpr int G_SC = XR_TOOL_GROUP_SCULPT;
static constexpr int G_PT = XR_TOOL_GROUP_PAINT;
static constexpr int G_OT = XR_TOOL_GROUP_OTHER;
static constexpr int G_CU = XR_TOOL_GROUP_EDIT_CURVE;
static constexpr int G_CS = XR_TOOL_GROUP_EDIT_CURVES;
static constexpr int G_SH = XR_TOOL_GROUP_EDIT_SHEAR;
static constexpr int G_TX = XR_TOOL_GROUP_EDIT_TEXT;
static constexpr int G_AR = XR_TOOL_GROUP_EDIT_ARMATURE;
static constexpr int G_PO = XR_TOOL_GROUP_POSE;
static constexpr int G_HA = XR_TOOL_GROUP_SCULPT_CURVES;
static constexpr int G_PA = XR_TOOL_GROUP_PARTICLE;
static constexpr int G_GD = XR_TOOL_GROUP_GP_DRAW;
static constexpr int G_GE = XR_TOOL_GROUP_GP_EDIT;
static constexpr int G_GS = XR_TOOL_GROUP_GP_SCULPT;
static constexpr int G_GW = XR_TOOL_GROUP_GP_WEIGHT;
static constexpr int G_GV = XR_TOOL_GROUP_GP_VERTEX;
/** Modes in which elements are selected and moved. */
static constexpr int G_MOVE = G_OB | G_EM | G_OT | G_CU | G_CS | G_SH | G_AR | G_PO | G_GE;

static const XrToolDef xr_toolbar_tools[] = {
    /* Sculpt and paint: brushes first. */
    {G_SC | G_PT | G_HA | G_GD | G_GS | G_GW | G_GV, "builtin.brush", "Brush"},
    {G_SC, "builtin_brush.mask", "Mask"},
    {G_SC, "builtin_brush.draw_face_sets", "Face Sets"},
    {G_SC, "builtin.box_mask", "Box Mask"},
    {G_SC, "builtin.lasso_mask", "Lasso Mask"},
    {G_SC, "builtin.box_hide", "Box Hide"},
    {G_SC, "builtin.box_face_set", "Box Face Set"},
    {G_SC, "builtin.box_trim", "Box Trim"},
    {G_SC, "builtin.lasso_trim", "Lasso Trim"},
    {G_SC, "builtin.line_project", "Line Project"},
    {G_SC, "builtin.mesh_filter", "Mesh Filter"},
    {G_SC, "builtin.face_set_edit", "Edit Face Set"},
    /* Grease Pencil and hair. */
    {G_HA, "builtin_brush.selection_paint", "Select Hair"},
    {G_HA, "builtin_brush.density", "Density"},
    {G_HA, "builtin_brush.add", "Add"},
    {G_HA, "builtin_brush.delete", "Delete"},
    {G_GD, "builtin_brush.Erase", "Erase"},
    {G_GD, "builtin.line", "Line"},
    {G_GD, "builtin.polyline", "Polyline"},
    {G_GD, "builtin.arc", "Arc"},
    {G_GD, "builtin.curve", "Curve"},
    {G_GD, "builtin.box", "Box"},
    {G_GD, "builtin.circle", "Circle"},
    {G_GD, "builtin.trim", "Trim"},
    {G_GD, "builtin.eyedropper", "Eyedropper"},
    {G_GS, "builtin_brush.clone", "Clone"},
    {G_GW | G_GV, "builtin_brush.blur", "Blur"},
    {G_GW | G_GV, "builtin_brush.average", "Average"},
    {G_GW | G_GV, "builtin_brush.smear", "Smear"},
    {G_GV, "builtin_brush.replace", "Replace"},
    /* Particle edit. */
    {G_PA, "builtin_brush.Comb", "Comb"},
    {G_PA, "builtin_brush.Smooth", "Smooth"},
    {G_PA, "builtin_brush.Add", "Add"},
    {G_PA, "builtin_brush.Length", "Length"},
    {G_PA, "builtin_brush.Puff", "Puff"},
    {G_PA, "builtin_brush.Cut", "Cut"},
    {G_PA, "builtin_brush.Weight", "Weight"},
    /* Common tools. */
    {G_TX, "builtin.select_text", "Select Text"},
    {G_MOVE | G_PA, "builtin.select_box", "Select Box"},
    {G_MOVE | G_PA | G_TX | G_GD, "builtin.cursor", "Cursor"},
    {G_MOVE | G_SC, "builtin.move", "Move"},
    {G_MOVE | G_SC, "builtin.rotate", "Rotate"},
    {G_MOVE | G_SC, "builtin.scale", "Scale"},
    {G_MOVE, "builtin.transform", "Transform"},
    /* Curves, armatures and Grease Pencil strokes. */
    {G_CU | G_CS, "builtin.draw", "Draw"},
    {G_CU | G_CS | G_GE, "builtin.pen", "Pen"},
    {G_CU | G_AR, "builtin.extrude", "Extrude"},
    {G_CU | G_CS | G_GE, "builtin.radius", "Radius"},
    {G_CU | G_CS, "builtin.tilt", "Tilt"},
    {G_CU, "builtin.randomize", "Randomize"},
    {G_AR, "builtin.roll", "Roll"},
    {G_AR, "builtin.bone_size", "B-Bone Size"},
    {G_AR, "builtin.bone_envelope", "Envelope"},
    {G_PO, "builtin.breakdowner", "Breakdowner"},
    {G_PO, "builtin.push", "Push"},
    {G_PO, "builtin.relax", "Relax"},
    {G_GE, "builtin.bend", "Bend"},
    {G_GE, "builtin.to_sphere", "To Sphere"},
    {G_GE, "builtin.texture_gradient", "Gradient"},
    {G_GD | G_GE, "builtin.interpolate", "Interpolate"},
    /* Mesh editing. */
    {G_EM, "builtin.extrude_region", "Extrude"},
    {G_EM, "builtin.extrude_along_normals", "Extrude Normals"},
    {G_EM, "builtin.inset_faces", "Inset"},
    {G_EM, "builtin.bevel", "Bevel"},
    {G_EM, "builtin.loop_cut", "Loop Cut"},
    {G_EM, "builtin.offset_edge_loop_cut", "Offset Loop"},
    {G_EM, "builtin.knife", "Knife"},
    {G_EM, "builtin.bisect", "Bisect"},
    {G_EM, "builtin.poly_build", "Poly Build"},
    {G_EM, "builtin.spin", "Spin"},
    {G_EM, "builtin.smooth", "Smooth"},
    {G_EM, "builtin.randomize", "Randomize"},
    {G_EM, "builtin.edge_slide", "Edge Slide"},
    {G_EM, "builtin.vertex_slide", "Vertex Slide"},
    {G_EM, "builtin.shrink_fatten", "Shrink/Fatten"},
    {G_EM, "builtin.push_pull", "Push/Pull"},
    {G_EM | G_CU | G_SH | G_AR | G_GE, "builtin.shear", "Shear"},
    {G_EM, "builtin.to_sphere", "To Sphere"},
    {G_EM, "builtin.rip_region", "Rip"},
    {G_EM, "builtin.rip_edge", "Rip Edge"},
    /* Interactive add. */
    {G_OB | G_EM, "builtin.primitive_cube_add", "Add Cube"},
    {G_OB | G_EM, "builtin.primitive_cylinder_add", "Add Cylinder"},
    {G_OB | G_EM, "builtin.primitive_uv_sphere_add", "Add Sphere"},
    /* Annotations and measuring. */
    {G_MOVE | G_SC | G_PT | G_TX | G_HA | G_GS | G_GW | G_GV, "builtin.annotate", "Annotate"},
    {(G_MOVE & ~G_GE) | G_TX, "builtin.measure", "Measure"},
};

static int wm_xr_tools_group_from_mode(const int ctx_mode)
{
  switch (eContextObjectMode(ctx_mode)) {
    case CTX_MODE_OBJECT:
      return XR_TOOL_GROUP_OBJECT;
    case CTX_MODE_EDIT_MESH:
      return XR_TOOL_GROUP_EDIT_MESH;
    case CTX_MODE_SCULPT:
      return XR_TOOL_GROUP_SCULPT;
    case CTX_MODE_PAINT_VERTEX:
    case CTX_MODE_PAINT_WEIGHT:
    case CTX_MODE_PAINT_TEXTURE:
      return XR_TOOL_GROUP_PAINT;
    case CTX_MODE_EDIT_CURVE:
      return XR_TOOL_GROUP_EDIT_CURVE;
    case CTX_MODE_EDIT_CURVES:
      return XR_TOOL_GROUP_EDIT_CURVES;
    case CTX_MODE_EDIT_SURFACE:
    case CTX_MODE_EDIT_METABALL:
    case CTX_MODE_EDIT_LATTICE:
      return XR_TOOL_GROUP_EDIT_SHEAR;
    case CTX_MODE_EDIT_TEXT:
      return XR_TOOL_GROUP_EDIT_TEXT;
    case CTX_MODE_EDIT_ARMATURE:
      return XR_TOOL_GROUP_EDIT_ARMATURE;
    case CTX_MODE_POSE:
      return XR_TOOL_GROUP_POSE;
    case CTX_MODE_SCULPT_CURVES:
      return XR_TOOL_GROUP_SCULPT_CURVES;
    case CTX_MODE_PARTICLE:
      return XR_TOOL_GROUP_PARTICLE;
    case CTX_MODE_PAINT_GREASE_PENCIL:
      return XR_TOOL_GROUP_GP_DRAW;
    case CTX_MODE_EDIT_GREASE_PENCIL:
      return XR_TOOL_GROUP_GP_EDIT;
    case CTX_MODE_SCULPT_GREASE_PENCIL:
      return XR_TOOL_GROUP_GP_SCULPT;
    case CTX_MODE_WEIGHT_GREASE_PENCIL:
      return XR_TOOL_GROUP_GP_WEIGHT;
    case CTX_MODE_VERTEX_GREASE_PENCIL:
      return XR_TOOL_GROUP_GP_VERTEX;
    default:
      return XR_TOOL_GROUP_OTHER;
  }
}

int wm_xr_tools_toolbar_count(const int ctx_mode)
{
  const int group = wm_xr_tools_group_from_mode(ctx_mode);
  int count = 0;
  for (const XrToolDef &tool : xr_toolbar_tools) {
    if (tool.groups & group) {
      count++;
    }
  }
  return count;
}

int wm_xr_tools_toolbar_get(const int ctx_mode,
                            const int index,
                            const char **r_idname,
                            const char **r_label)
{
  const int group = wm_xr_tools_group_from_mode(ctx_mode);
  int count = 0;
  for (int i = 0; i < int(ARRAY_SIZE(xr_toolbar_tools)); i++) {
    if ((xr_toolbar_tools[i].groups & group) == 0) {
      continue;
    }
    if (count == index) {
      *r_idname = xr_toolbar_tools[i].idname;
      *r_label = xr_toolbar_tools[i].label;
      return i;
    }
    count++;
  }
  return -1;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name VR UI Commands
 *
 * Buttons of the radial and wrist menus are handled while XR actions are processed, where no
 * context is available. Commands that need one are queued and run by an internal operator, which
 * is called through a regular XR event (so the context is the XR one, and undo is handled like
 * for other XR operators).
 * \{ */

void wm_xr_tools_command_add(wmXrSessionState *state, const int command, const float location[3])
{
  wmXrToolsState &tools = state->tools;
  if (tools.commands_len >= XR_UI_COMMANDS_MAX) {
    return;
  }
  if ((state->tool_window.is_busy || wm_xr_tools_gesture_running(state)) &&
      !ELEM(command,
            XR_UI_COMMAND_TOOL_WINDOW_OPEN,
            XR_UI_COMMAND_NAV_RESET_SCALE,
            XR_UI_COMMAND_DESKTOP))
  {
    /* Something is grabbed or an operator runs: e.g. deleting or undo would free the data that is
     * being edited. */
    return;
  }
  tools.commands[tools.commands_len] = command;
  if (location) {
    copy_v3_v3(tools.command_locations[tools.commands_len], location);
  }
  else {
    zero_v3(tools.command_locations[tools.commands_len]);
  }
  tools.commands_len++;
}

void wm_xr_tools_command_event_ensure(const wmWindowManager *wm,
                                      wmXrSessionState *state,
                                      wmWindow *win)
{
  if (state->tools.commands_len == 0 || !win) {
    return;
  }
  wmOperatorType *ot = WM_operatortype_find(ot_idname_command, false);
  if (!ot) {
    return;
  }
  /* Look for the event instead of remembering that it was added: it is lost when its window is
   * closed before the event is handled. */
  for (const wmWindow &win_iter : wm->windows) {
    for (const wmEvent &event : win_iter.runtime->event_queue) {
      if (event.type == EVT_XR_ACTION &&
          static_cast<const wmXrActionData *>(event.customdata)->ot == ot)
      {
        return;
      }
    }
  }
  wmXrActionData *actiondata = MEM_new_zeroed<wmXrActionData>(__func__);
  STRNCPY(actiondata->action, "ui_command");
  actiondata->type = XR_BOOLEAN_INPUT;
  actiondata->ot = ot;
  wm_event_add_xrevent(win, actiondata, KM_PRESS);
}

void wm_xr_tools_snap_settings_change(const eSnapMode mode,
                                      const bool extend,
                                      bool &r_snap,
                                      eSnapMode &r_snap_mode)
{
  if (mode == SCE_SNAP_TO_NONE) {
    r_snap = false;
    return;
  }
  /* When snapping was off, extending starts with only the new element. */
  const eSnapMode mode_new = !(extend && r_snap)  ? mode :
                             (r_snap_mode & mode) ? (r_snap_mode & ~mode) :
                                                    (r_snap_mode | mode);
  if (mode_new == SCE_SNAP_TO_NONE) {
    /* The last element was removed, the setting must not be empty. */
    r_snap = false;
    return;
  }
  r_snap = true;
  r_snap_mode = mode_new;
}

/** Call an operator by name with properties set by \a set_props. */
static void wm_xr_tools_operator_call(bContext *C,
                                      const char *idname,
                                      FunctionRef<void(PointerRNA &ptr)> set_props)
{
  wmOperatorType *ot = WM_operatortype_find(idname, false);
  if (!ot) {
    return;
  }
  PointerRNA ptr = WM_operator_properties_create_ptr(ot);
  if (set_props) {
    set_props(ptr);
  }
  WM_operator_name_call_ptr(C, ot, wm::OpCallContext::ExecDefault, &ptr, nullptr);
  WM_operator_properties_free(&ptr);
}

/** Delete or duplicate in the edit modes of objects that are not meshes. */
static void wm_xr_tools_points_operator_call(bContext *C,
                                             const Object &obedit,
                                             const XrPointsOperator type)
{
  if (wm_xr_points_supported(&obedit)) {
    wm_xr_points_operator_call(C, obedit, type);
  }
}

void wm_xr_tools_tool_window_call(bContext *C, FunctionRef<void()> fn)
{
  wmXrSessionState *state = wm_xr_tools_state_get(C);
  wmWindow *tool_win = state ? wm_xr_tool_window_get(CTX_wm_manager(C), state) : nullptr;
  bScreen *screen = tool_win ? WM_window_get_active_screen(tool_win) : nullptr;
  ScrArea *area = screen ? screen->areabase.first() : nullptr;
  if (!area || area->spacetype != SPACE_VIEW3D) {
    fn();
    return;
  }
  wmWindow *win_prev = CTX_wm_window(C);
  ScrArea *area_prev = CTX_wm_area(C);
  ARegion *region_prev = CTX_wm_region(C);
  CTX_wm_window_set(C, tool_win);
  CTX_wm_area_set(C, area);
  CTX_wm_region_set(C, BKE_area_find_region_type(area, RGN_TYPE_WINDOW));
  fn();
  CTX_wm_window_set(C, win_prev);
  CTX_wm_area_set(C, area_prev);
  CTX_wm_region_set(C, region_prev);
}

/**
 * Invoke an operator that opens a window (file browser, preferences, render result) and show that
 * window in VR.
 * \param use_fullscreen: The operator opens it in the window it is called from instead.
 */
static void wm_xr_tools_window_operator_call(
    bContext *C,
    const char *idname,
    const bool use_fullscreen = false,
    const FunctionRef<void(PointerRNA &ptr)> set_props = nullptr)
{
  wmXrSessionState *state = wm_xr_tools_state_get(C);
  wmWindow *win = CTX_wm_window(C);
  wmOperatorType *ot = WM_operatortype_find(idname, false);
  if (!state || !win || !ot) {
    return;
  }
  if (use_fullscreen) {
    /* It opens in the window itself. */
    wm_xr_ui_panel_window_show(state, win, 1.5f);
    state->ui_panel.panels_hidden = false;
  }
  else {
    wm_xr_ui_panel_next_window_show(CTX_wm_manager(C), state);
  }

  /* The file browser returns to the context it was opened from, so this has to be an area of the
   * window and not the VR view. */
  ScrArea *area_prev = CTX_wm_area(C);
  ARegion *region_prev = CTX_wm_region(C);
  CTX_wm_area_set(C, WM_window_get_active_screen(win)->areabase.first());
  CTX_wm_region_set(C, nullptr);
  PointerRNA ptr = WM_operator_properties_create_ptr(ot);
  if (set_props) {
    set_props(ptr);
  }
  WM_operator_name_call_ptr(C, ot, wm::OpCallContext::InvokeDefault, &ptr, nullptr);
  WM_operator_properties_free(&ptr);
  CTX_wm_window_set(C, win);
  CTX_wm_area_set(C, area_prev);
  CTX_wm_region_set(C, region_prev);
}

/** Images with changes that are not saved together with the file (e.g. painted textures). */
static bool wm_xr_tools_save_asks_images(const Main *bmain)
{
  return U.save_modified_images == USER_SAVE_MODIFIED_IMAGES_ASK &&
         ED_image_save_all_modified_info(bmain, nullptr) > 0;
}

/** Open Blender's file browser to save a new file and show its window in VR. */
static void wm_xr_tools_save_as(bContext *C)
{
  const bool ask_images = wm_xr_tools_save_asks_images(CTX_data_main(C));
  const bool is_fullscreen = U.filebrowser_display_type == USER_TEMP_SPACE_DISPLAY_FULLSCREEN;
  if (ask_images && !is_fullscreen) {
    /* The dialog comes first, in the window itself. The file browser follows from there. */
    if (wmXrSessionState *state = wm_xr_tools_state_get(C)) {
      wm_xr_ui_panel_next_window_show(CTX_wm_manager(C), state);
    }
  }
  wm_xr_tools_window_operator_call(
      C, "WM_OT_save_as_mainfile", ask_images || is_fullscreen, [&](PointerRNA &ptr) {
        RNA_boolean_set(&ptr, "show_save_modified_images_dialog", ask_images);
      });
}

/**
 * Save the file at its location. When the desktop would ask first, that dialog is shown in VR:
 * painted images that are not saved with the file, or overwriting a file that would lose data
 * (e.g. saved with a newer version of Blender).
 */
static void wm_xr_tools_save(bContext *C)
{
  const Main *bmain = CTX_data_main(C);
  const bool ask_images = wm_xr_tools_save_asks_images(bmain);
  if (!ask_images && !BKE_main_needs_overwrite_confirm(bmain)) {
    wm_xr_tools_operator_call(C, "WM_OT_save_mainfile", nullptr);
    return;
  }
  wm_xr_tools_window_operator_call(C, "WM_OT_save_mainfile", true, [&](PointerRNA &ptr) {
    RNA_boolean_set(&ptr, "show_save_modified_images_dialog", ask_images);
  });
}

/**
 * Size of new objects: comfortable to hold with both hands, also when the user is scaled. A round
 * number (1, 2 or 5 times a power of ten).
 */
static float wm_xr_tools_add_size(const bContext *C)
{
  const wmWindowManager *wm = CTX_wm_manager(C);
  const float size = 0.25f * (wm->xr.runtime ?
                                  wm_xr_direct_scale(wm, &wm->xr.runtime->session_state) :
                                  1.0f);
  const float power = powf(10.0f, floorf(log10f(size)));
  const float factor = size / power;
  return power * ((factor < 2.0f) ? 1.0f : (factor < 5.0f) ? 2.0f : 5.0f);
}

static void wm_xr_tools_command_exec(bContext *C,
                                     wmOperator *op,
                                     const int command,
                                     const float location[3])
{
  Object *obedit = CTX_data_edit_object(C);

  if (wm_xr_animation_command_exec(C, op, command)) {
    return;
  }
  wmXrSessionState *xr_state = wm_xr_tools_state_get(C);
  if (xr_state && wm_xr_ui_bars_command_exec(C, op, xr_state, command)) {
    return;
  }
  if (xr_state && wm_xr_menu_command_exec(C, op, xr_state, command)) {
    return;
  }
  if (xr_state && wm_xr_motion_command_exec(C, op, xr_state, command)) {
    return;
  }
  if (xr_state && wm_xr_object_command_exec(C, op, xr_state, command, location)) {
    return;
  }

  if (wm_xr_add_command_exec(C, op, command, location, wm_xr_tools_add_size(C))) {
    return;
  }

  switch (command) {
    case XR_UI_COMMAND_UNDO:
      wm_xr_tools_operator_call(C, "ED_OT_undo", nullptr);
      break;
    case XR_UI_COMMAND_REDO:
      wm_xr_tools_operator_call(C, "ED_OT_redo", nullptr);
      break;
    case XR_UI_COMMAND_NAV_RESET_SCALE:
      wm_xr_tools_operator_call(C, "WM_OT_xr_navigation_reset", [](PointerRNA &ptr) {
        RNA_boolean_set(&ptr, "location", false);
        RNA_boolean_set(&ptr, "rotation", false);
        RNA_boolean_set(&ptr, "scale", true);
      });
      break;
    case XR_UI_COMMAND_SAVE: {
      Main *bmain = CTX_data_main(C);
      if (bmain->filepath[0] == '\0') {
        wm_xr_tools_save_as(C);
        break;
      }
      wm_xr_tools_save(C);
      break;
    }
    case XR_UI_COMMAND_DESKTOP:
      /* The VR add-on saves the window layout for the next start and stops the session. */
      if (WM_operatortype_find("WM_OT_xr_mode_switch", true)) {
        wm_xr_tools_operator_call(C, "WM_OT_xr_mode_switch", nullptr);
      }
      else {
        BKE_report(op->reports, RPT_WARNING, "Enable the VR add-on to switch to the desktop");
      }
      break;
    case XR_UI_COMMAND_DELETE:
      if (obedit && obedit->type == OB_MESH) {
        const short selectmode = CTX_data_scene(C)->toolsettings->selectmode;
        wm_xr_tools_operator_call(C, "MESH_OT_delete", [&](PointerRNA &ptr) {
          RNA_enum_set_identifier(C,
                                  &ptr,
                                  "type",
                                  (selectmode & SCE_SELECT_VERTEX) ? "VERT" :
                                  (selectmode & SCE_SELECT_EDGE)   ? "EDGE" :
                                                                     "FACE");
        });
      }
      else if (obedit) {
        wm_xr_tools_points_operator_call(C, *obedit, XrPointsOperator::Delete);
      }
      else {
        wm_xr_tools_operator_call(C, "OBJECT_OT_delete", [](PointerRNA &ptr) {
          RNA_boolean_set(&ptr, "confirm", false);
        });
      }
      break;
    case XR_UI_COMMAND_DUPLICATE:
      /* The copy stays in place, it can be grabbed right away. */
      if (obedit && obedit->type == OB_MESH) {
        wm_xr_tools_operator_call(C, "MESH_OT_duplicate", nullptr);
      }
      else if (obedit) {
        wm_xr_tools_points_operator_call(C, *obedit, XrPointsOperator::Duplicate);
      }
      else {
        wm_xr_tools_operator_call(C, "OBJECT_OT_duplicate", nullptr);
      }
      break;
    case XR_UI_COMMAND_SELECT_MODE_VERT:
    case XR_UI_COMMAND_SELECT_MODE_EDGE:
    case XR_UI_COMMAND_SELECT_MODE_FACE:
      if (obedit && obedit->type == OB_MESH) {
        const char *type = (command == XR_UI_COMMAND_SELECT_MODE_VERT) ? "VERT" :
                           (command == XR_UI_COMMAND_SELECT_MODE_EDGE) ? "EDGE" :
                                                                         "FACE";
        wm_xr_tools_operator_call(C, "MESH_OT_select_mode", [&](PointerRNA &ptr) {
          RNA_enum_set_identifier(C, &ptr, "type", type);
        });
      }
      break;
    case XR_UI_COMMAND_PREFERENCES:
      wm_xr_tools_window_operator_call(C, "SCREEN_OT_userpref_show");
      break;
    case XR_UI_COMMAND_RENDER:
      wm_xr_tools_window_operator_call(C, "RENDER_OT_render");
      break;
    case XR_UI_COMMAND_TOOL_WINDOW_OPEN:
      if (wmXrSessionState *state = wm_xr_tools_state_get(C)) {
        wm_xr_tool_window_open(C, state);
      }
      break;
    case XR_UI_COMMAND_SNAP_ALIGN_ROTATION:
      CTX_data_scene(C)->toolsettings->snap_flag ^= SCE_SNAP_ROTATE;
      WM_event_add_notifier(C, NC_SCENE | ND_TOOLSETTINGS, nullptr);
      break;
    default:
      if (command >= XR_UI_COMMAND_SNAP_SET_FIRST) {
        const bool extend = command >= XR_UI_COMMAND_SNAP_EXTEND_FIRST;
        const eSnapMode mode = eSnapMode(
            command - (extend ? XR_UI_COMMAND_SNAP_EXTEND_FIRST : XR_UI_COMMAND_SNAP_SET_FIRST));
        ToolSettings *ts = CTX_data_scene(C)->toolsettings;
        bool snap = (ts->snap_flag & SCE_SNAP) != 0;
        wm_xr_tools_snap_settings_change(mode, extend, snap, ts->snap_mode);
        SET_FLAG_FROM_TEST(ts->snap_flag, snap, SCE_SNAP);
        /* Also redraws the header of the 3D viewports. */
        WM_event_add_notifier(C, NC_SCENE | ND_TOOLSETTINGS, nullptr);
      }
      else if (command >= XR_UI_COMMAND_EDITOR_FIRST) {
        if (wmXrSessionState *state = wm_xr_tools_state_get(C)) {
          wm_xr_editor_toggle(C, state, command - XR_UI_COMMAND_EDITOR_FIRST);
        }
      }
      else if (command >= XR_UI_COMMAND_BRUSH_SET_FIRST) {
        /* Same as clicking the brush in the asset shelf of the VR Tool View. */
        char identifier[256];
        if (wm_xr_brush_list_identifier(
                command - XR_UI_COMMAND_BRUSH_SET_FIRST, identifier, sizeof(identifier)))
        {
          wm_xr_tools_tool_window_call(C, [&]() {
            wm_xr_tools_operator_call(C, "BRUSH_OT_asset_activate", [&](PointerRNA &ptr) {
              RNA_enum_set_identifier(C, &ptr, "asset_library_type", "ESSENTIALS");
              RNA_string_set(&ptr, "relative_asset_identifier", identifier);
            });
          });
        }
      }
      else if (command >= XR_UI_COMMAND_TOOL_SET_FIRST &&
               command < XR_UI_COMMAND_TOOL_SET_FIRST + int(ARRAY_SIZE(xr_toolbar_tools)))
      {
        /* Same as clicking the tool in the toolbar of the VR Tool View. */
        const char *idname = xr_toolbar_tools[command - XR_UI_COMMAND_TOOL_SET_FIRST].idname;
        wm_xr_tools_tool_window_call(C, [&]() { WM_toolsystem_ref_set_by_id(C, idname); });
      }
      break;
  }
}

static wmOperatorStatus wm_xr_ui_command_exec(bContext *C, wmOperator *op)
{
  wmXrSessionState *state = wm_xr_tools_state_get(C);
  if (!state) {
    return OPERATOR_CANCELLED;
  }
  wmXrToolsState &tools = state->tools;

  /* Copy first, commands may queue new ones (not currently, but keep it safe). */
  const int len = tools.commands_len;
  int commands[XR_UI_COMMANDS_MAX];
  float locations[XR_UI_COMMANDS_MAX][3];
  memcpy(commands, tools.commands, sizeof(int) * len);
  memcpy(locations, tools.command_locations, sizeof(float[3]) * len);
  tools.commands_len = 0;

  for (int i = 0; i < len; i++) {
    wm_xr_tools_command_exec(C, op, commands[i], locations[i]);
  }
  return OPERATOR_FINISHED;
}

static void WM_OT_xr_ui_command(wmOperatorType *ot)
{
  ot->name = "XR UI Command";
  ot->idname = ot_idname_command;
  ot->description = "Run the commands of VR-only buttons (radial and wrist menu)";

  ot->exec = wm_xr_ui_command_exec;
  ot->poll = wm_xr_tools_sessionactive_poll;
  ot->flag = OPTYPE_INTERNAL;
}

/** \} */

void wm_xr_tools_operatortypes_register()
{
  WM_operatortype_append(WM_OT_xr_transform_grab);
  WM_operatortype_append(WM_OT_xr_ui_command);
  wm_xr_direct_operatortypes_register();
}

}  // namespace blender
