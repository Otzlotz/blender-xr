/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Direct Editing (experimental)
 *
 * Objects, and in mesh edit mode vertices, edges and faces, are edited directly in the scene.
 * - The control points of curves, joints of armatures etc. work the same in their edit modes, see
 *   `wm_xr_points.cc`.
 * - Each controller points at (ray) or touches (tip) something, it is highlighted (#wmXrHover).
 * - The trigger of an empty hand selects it with a tap and moves it by dragging, both hands also
 *   scale it, see #WM_OT_xr_transform_grab.
 * - Handles at the selection move along, rotate around and scale along an axis when dragged.
 * - With another tool in the hand (#eXrHandTool) the trigger uses it, see #WM_OT_xr_hand_tool:
 *   the brush paints a selection, the chisel cuts loops, the puller extrudes, the plane
 *   bevels and the stamp insets. More of them are in `wm_xr_mesh_tools.cc`. They run Blender's
 *   own operators on the real mesh while the trigger is held (see `wm_xr_model.cc`). The tools
 *   are drawn as simple line models.
 *
 * All other Blender tools are used through the VR Tool View (`wm_xr_tool_window.cc`), the trigger
 * is their mouse button then, see #wm_xr_tools_trigger_uses_blender().
 */

#include <memory>

#include "BLI_listbase.hh"
#include "BLI_math_base.hh"
#include "BLI_math_constants.hh"
#include "BLI_math_geom_c.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_rotation_c.hh"
#include "BLI_math_vector.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_string.hh"
#include "BLI_time.hh"
#include "BLI_vector.hh"

#include "ANIM_armature.hh"

#include "BKE_armature.hh"
#include "BKE_context.hh"
#include "BKE_editmesh.hh"
#include "BKE_layer.hh"
#include "BKE_object.hh"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_query.hh"

#include "DNA_action_types.h"
#include "DNA_armature_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_userdef_types.h"
#include "DNA_view3d_types.h"

#include "ED_armature.hh"
#include "ED_mesh.hh"
#include "ED_object.hh"
#include "ED_screen.hh"
#include "ED_select_utils.hh"

#include "GPU_immediate.hh"
#include "GPU_state.hh"
#include "GPU_viewport.hh"

#include "MEM_guardedalloc.h"

#include "RNA_access.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "bmesh.hh"

#include "wm_xr_intern.hh"
#include "wm_xr_mesh_tools.hh"
#include "wm_xr_model.hh"
#include "wm_xr_points.hh"

namespace blender {

static const char *ot_idname_hand_tool = "WM_OT_xr_hand_tool";

/* Sizes in real meters, multiplied by the world scale of the session (#wm_xr_direct_scale). */

/** Touching: distance of the tip to an object or element. */
static constexpr float direct_touch_radius = 0.035f;
/** Ray picking of bones: distance of the ray to the bone. */
static constexpr float direct_bone_pick = 0.03f;
/** Ray picking of points and objects without a surface: distance of the ray to them. */
static constexpr float direct_point_pick = 0.025f;
/** Handles whose axis points along the ray can't be pointed at (cosine of about 10 degrees). */
static constexpr float direct_handle_ray_parallel = 0.985f;
/** Length of the handle arrows at small selections. */
static constexpr float direct_handle_size = 0.15f;
/**
 * Farther away than this from the viewer the handles grow, to look (and be to hit) the same size
 * like the gizmos of the desktop.
 */
static constexpr float direct_handle_distance = 0.6f;
/** The handles are outside of selections up to this size (factor of the handle size). */
static constexpr float direct_handle_extent_max = 3.0f;
/** Ray picking of handles: distance of the ray to the handle (factor of the handle size). */
static constexpr float direct_handle_pick = 0.2f;
/** Length of the tools in the hand (the tip is this far in front of the aim pose). */
static constexpr float direct_tool_length = 0.08f;
/** Half size of the shown cutting plane of the bisect tool. */
static constexpr float direct_bisect_size = 0.12f;
/** Default and range of the selection brush radius. */
static constexpr float direct_brush_radius_default = 0.04f;
static constexpr float direct_brush_radius_min = 0.005f;
static constexpr float direct_brush_radius_max = 0.5f;
/**
 * Movement before the puller, plane and stamp change the mesh. A tap with them only selects, also
 * with a shaky hand, instead of creating doubled or tiny geometry.
 */
static constexpr float direct_pull_threshold = 0.01f;
/** A loop cut this close to the middle (0..1 along the edge) jumps to it. */
static constexpr float direct_slide_magnet = 0.04f;
/** Stick deflection that steps a count (cuts, segments) and the repeat time while held. */
static constexpr float direct_stick_step = 0.6f;
static constexpr double direct_stick_repeat = 0.3;
/** Shortest time (seconds) between two vibrations for hovering. */
static constexpr double direct_hover_haptic_interval = 0.12;

/* -------------------------------------------------------------------- */
/** \name Utilities
 * \{ */

float wm_xr_direct_scale(const wmWindowManager *wm, const wmXrSessionState *state)
{
  const float base_scale = wm ? wm->xr.session_settings.base_scale : 1.0f;
  return max_ff(base_scale, 1e-6f) * max_ff(state->viewer_scale, 1e-6f);
}

int wm_xr_direct_hand_index(const char *subaction_path)
{
  return (subaction_path && STREQ(subaction_path, "/user/hand/left")) ? 0 : 1;
}

const char *wm_xr_direct_hand_tool_label(const int tool)
{
  if (wm_xr_motion_tool_is(tool)) {
    return wm_xr_motion_tool_label(tool);
  }
  switch (eXrHandTool(tool)) {
    case XR_HAND_TOOL_HAND:
      return "Select & Move";
    case XR_HAND_TOOL_BRUSH:
      return "Select Brush";
    case XR_HAND_TOOL_CHISEL:
      return "Loop Cut";
    case XR_HAND_TOOL_PULL:
      return "Extrude";
    case XR_HAND_TOOL_PLANE:
      return "Bevel";
    case XR_HAND_TOOL_STAMP:
      return "Inset";
    case XR_HAND_TOOL_MESH_SLIDE:
      return "Slide";
    case XR_HAND_TOOL_SHRINK_FATTEN:
      return "Shrink/Fatten";
    case XR_HAND_TOOL_BISECT:
      return "Bisect";
    case XR_HAND_TOOL_SPIN:
      return "Spin";
    case XR_HAND_TOOL_RIP:
      return "Rip";
    case XR_HAND_TOOL_KNIFE:
      return "Knife";
  }
  return "";
}

static int wm_xr_direct_hand_tool_get(const wmXrSessionState *state, const char *subaction_path)
{
  const int tool = state->tools.hand_tool[wm_xr_direct_hand_index(subaction_path)];
  if (wm_xr_motion_tool_is(tool)) {
    return wm_xr_motion_tool_supported(state, tool) ? tool : int(XR_HAND_TOOL_HAND);
  }
  return (tool >= 0 && tool < XR_HAND_TOOL_COUNT) ? tool : XR_HAND_TOOL_HAND;
}

bool wm_xr_direct_hand_is_empty(const wmXrSessionState *state, const char *subaction_path)
{
  const int tool = wm_xr_direct_hand_tool_get(state, subaction_path);
  if (wm_xr_motion_tool_is(tool)) {
    return false;
  }
  /* The modeling tools are for meshes. */
  return tool == XR_HAND_TOOL_HAND ||
         (!ELEM(state->tools.ctx_mode, CTX_MODE_OBJECT, CTX_MODE_EDIT_MESH) &&
          tool != XR_HAND_TOOL_BRUSH);
}

static wmXrController *wm_xr_direct_controller_find(wmXrSessionState *state,
                                                    const char *subaction_path)
{
  return static_cast<wmXrController *>(BLI_findstring(
      &state->controllers, subaction_path, offsetof(wmXrController, subaction_path)));
}

static wmXrSessionState *wm_xr_direct_state_get(bContext *C)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  return wm->xr.runtime ? &wm->xr.runtime->session_state : nullptr;
}

/** Normalized aim axes of a controller: forward (along the ray), up and right. */
static void wm_xr_direct_aim_axes(const wmXrController &controller,
                                  float r_forward[3],
                                  float r_up[3],
                                  float r_right[3])
{
  negate_v3_v3(r_forward, controller.aim_mat[2]);
  normalize_v3(r_forward);
  normalize_v3_v3(r_up, controller.aim_mat[1]);
  normalize_v3_v3(r_right, controller.aim_mat[0]);
}

void wm_xr_direct_tip_get(const wmXrController &controller, const float scale, float r_tip[3])
{
  float forward[3], up[3], right[3];
  wm_xr_direct_aim_axes(controller, forward, up, right);
  madd_v3_v3v3fl(r_tip, controller.aim_mat[3], forward, direct_tool_length * scale);
}

float wm_xr_direct_tool_length_get()
{
  return direct_tool_length;
}

/** Pose mode of an armature: the direct tools work on its bones. */
static bool wm_xr_direct_pose_mode(const bContext *C)
{
  const Object *obact = CTX_data_active_object(C);
  return obact && (obact->mode & OB_MODE_POSE) && obact->type == OB_ARMATURE && obact->pose;
}

bool wm_xr_direct_mode_supported(const bContext *C)
{
  const Object *obact = CTX_data_active_object(C);
  if (!obact || obact->mode == OB_MODE_OBJECT) {
    return true;
  }
  if (wm_xr_direct_pose_mode(C)) {
    return true;
  }
  return (obact->mode == OB_MODE_EDIT) &&
         (obact->type == OB_MESH || wm_xr_points_supported(obact));
}

Vector<Object *> wm_xr_direct_edit_objects(const bContext *C)
{
  if (!CTX_data_edit_object(C)) {
    return {};
  }
  return BKE_view_layer_array_from_objects_in_edit_mode_unique_data(
      *CTX_data_main(C), CTX_data_scene(C), CTX_data_view_layer(C), CTX_wm_view3d(C));
}

/** The active object is in the edit mode of a type with points, see `wm_xr_points.hh`. */
static bool wm_xr_direct_points_mode(const bContext *C)
{
  return wm_xr_points_supported(CTX_data_edit_object(C));
}

static void wm_xr_direct_points_deselect_all(bContext *C)
{
  for (Object *ob : wm_xr_direct_edit_objects(C)) {
    wm_xr_points_select_by(C, *ob, false, [](const float3 & /*co*/) { return true; });
  }
}

bool wm_xr_direct_drag_extrudes(const bContext *C,
                                const wmXrSessionState *state,
                                const char *subaction_path)
{
  const Object *obedit = CTX_data_edit_object(C);
  return obedit && wm_xr_points_supported(obedit) &&
         !ELEM(obedit->type, OB_LATTICE, OB_MBALL, OB_POINTCLOUD) &&
         wm_xr_direct_hand_tool_get(state, subaction_path) == XR_HAND_TOOL_PULL;
}

/** Objects in pose mode (multi-object pose mode). */
static Vector<Object *> wm_xr_direct_pose_objects(bContext *C)
{
  return BKE_object_pose_array_get(
      *CTX_data_main(C), CTX_data_scene(C), CTX_data_view_layer(C), CTX_wm_view3d(C));
}

/** World space head and tail of a pose bone. */
static void wm_xr_direct_bone_world(const Object *ob,
                                    const bPoseChannel *pchan,
                                    float r_head[3],
                                    float r_tail[3])
{
  mul_v3_m4v3(r_head, ob->object_to_world().ptr(), pchan->pose_head);
  mul_v3_m4v3(r_tail, ob->object_to_world().ptr(), pchan->pose_tail);
}

/** Bones the direct tools can select: visible and not unselectable. */
static bool wm_xr_direct_bone_selectable(const Object *ob, const bPoseChannel *pchan)
{
  const Bone *bone = pchan->bone_get(*ob);
  return bone && animrig::bone_is_selectable(id_cast<const bArmature *>(ob->data),
                                             bke::PChanBoneConst{pchan, bone});
}

static Object *wm_xr_direct_edit_mesh_get(bContext *C)
{
  Object *obedit = CTX_data_edit_object(C);
  return (obedit && obedit->type == OB_MESH && BKE_editmesh_from_object(obedit)) ? obedit :
                                                                                   nullptr;
}

static void wm_xr_direct_hover_point_add(wmXrHover &hover, const float co[3])
{
  if (hover.points_len < XR_HOVER_POINTS_MAX) {
    copy_v3_v3(hover.points[hover.points_len++], co);
  }
}

/** Mark a vertex with a small cross (3 segments). */
static void wm_xr_direct_hover_cross_add(wmXrHover &hover, const float co[3], const float size)
{
  for (int axis = 0; axis < 3; axis++) {
    float a[3], b[3];
    copy_v3_v3(a, co);
    copy_v3_v3(b, co);
    a[axis] -= size;
    b[axis] += size;
    wm_xr_direct_hover_point_add(hover, a);
    wm_xr_direct_hover_point_add(hover, b);
  }
  hover.points_are_segments = true;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Hover: What a Controller Points at or Touches
 * \{ */

/** Element kind a hand tool works on in edit mode. */
static char wm_xr_direct_tool_elem_type(const int tool, const short selectmode)
{
  switch (eXrHandTool(tool)) {
    case XR_HAND_TOOL_CHISEL:
    case XR_HAND_TOOL_PLANE:
      return BM_EDGE;
    case XR_HAND_TOOL_PULL:
    case XR_HAND_TOOL_STAMP:
    case XR_HAND_TOOL_KNIFE:
      return BM_FACE;
    case XR_HAND_TOOL_MESH_SLIDE:
    case XR_HAND_TOOL_RIP:
      return (selectmode & SCE_SELECT_VERTEX) ? BM_VERT : BM_EDGE;
    case XR_HAND_TOOL_HAND:
    case XR_HAND_TOOL_BRUSH:
    case XR_HAND_TOOL_SHRINK_FATTEN:
    case XR_HAND_TOOL_BISECT:
    case XR_HAND_TOOL_SPIN:
      break;
  }
  /* The most precise active selection mode, like clicking. */
  return (selectmode & SCE_SELECT_VERTEX) ? BM_VERT :
         (selectmode & SCE_SELECT_EDGE)   ? BM_EDGE :
                                            BM_FACE;
}

struct XrHoverResult {
  wmXrHover hover;
  Object *ob = nullptr;
  BMElem *elem = nullptr;
  /** Pose mode: the bone (of #ob). */
  bPoseChannel *pchan = nullptr;
  /** Edit modes with points: the point (of #ob). */
  XrPointPick point;
};

/** Handles of the selection: touch or ray. \return True if one was found. */
static bool wm_xr_direct_hover_handle(const wmXrDirectHandles &handles,
                                      const float tip[3],
                                      const float origin[3],
                                      const float dir[3],
                                      const float scale,
                                      XrHoverResult &r_result)
{
  if (!handles.visible) {
    return false;
  }
  const float pick = direct_handle_pick * handles.size;
  const float touch = direct_touch_radius * scale;
  float best = FLT_MAX;
  int best_handle = -1;
  bool best_touch = false;
  float best_miss = 0.0f;
  float best_loc[3];

  for (int axis = 0; axis < 3; axis++) {
    const float *ax = handles.axes[axis];
    /* Arrow tip (move) and cube (scale) are points. */
    for (const int type : {XR_HANDLE_MOVE, XR_HANDLE_SCALE}) {
      float co[3];
      madd_v3_v3v3fl(co,
                     handles.center,
                     ax,
                     (type == XR_HANDLE_MOVE) ? handles.dist_move[axis] :
                                                handles.dist_scale[axis]);
      const float d_touch = len_v3v3(co, tip);
      if (d_touch < touch && d_touch < best) {
        best = d_touch;
        best_handle = type * 3 + axis;
        best_touch = true;
        copy_v3_v3(best_loc, co);
      }
      float rel[3];
      sub_v3_v3v3(rel, co, origin);
      const float t = dot_v3v3(rel, dir);
      /* Not along the ray, that can't be moved with it and is in the way of small objects. The
       * desktop gizmos hide in this case. */
      if (t > 0.0f && fabsf(dot_v3v3(dir, ax)) < direct_handle_ray_parallel) {
        float closest[3];
        madd_v3_v3v3fl(closest, origin, dir, t);
        const float d_ray = len_v3v3(closest, co);
        if (d_ray < pick && d_ray + touch < best) {
          best = d_ray + touch;
          best_handle = type * 3 + axis;
          best_touch = false;
          best_miss = d_ray;
          copy_v3_v3(best_loc, co);
        }
      }
    }
    /* Ring (rotate) around the axis. It can cross the arrows and cubes of the other axes, these
     * are smaller, so they are preferred there. */
    const float ring = handles.radius_rotate[axis];
    {
      float rel[3];
      sub_v3_v3v3(rel, tip, handles.center);
      const float h = dot_v3v3(rel, ax);
      float in_plane[3];
      madd_v3_v3v3fl(in_plane, rel, ax, -h);
      const float d_touch = sqrtf(square_f(len_v3(in_plane) - ring) + square_f(h));
      const float d = d_touch + touch * 0.25f;
      if (d_touch < touch && d < best) {
        best = d;
        best_handle = XR_HANDLE_ROTATE * 3 + axis;
        best_touch = true;
        copy_v3_v3(best_loc, tip);
      }
    }
    float plane[4];
    plane_from_point_normal_v3(plane, handles.center, ax);
    float lambda;
    if (isect_ray_plane_v3(origin, dir, plane, &lambda, true)) {
      float hit[3];
      madd_v3_v3v3fl(hit, origin, dir, lambda);
      const float d_ray = fabsf(len_v3v3(hit, handles.center) - ring);
      const float d = d_ray + pick * 0.25f + touch;
      if (d_ray < pick && d < best) {
        best = d;
        best_handle = XR_HANDLE_ROTATE * 3 + axis;
        best_touch = false;
        best_miss = d_ray;
        copy_v3_v3(best_loc, hit);
      }
    }
  }

  if (best_handle == -1) {
    return false;
  }
  r_result.hover.type = XR_HOVER_HANDLE;
  r_result.hover.handle = best_handle;
  r_result.hover.by_touch = best_touch;
  r_result.hover.ray_miss = best_miss;
  r_result.hover.is_selected = true;
  copy_v3_v3(r_result.hover.location, best_loc);
  return true;
}

bool wm_xr_direct_cursor_is_shown(const wmXrToolsState &tools)
{
  return tools.show_cursor || tools.menu.pivot == V3D_AROUND_CURSOR;
}

/** The 3D cursor: touch or ray. \return True if it was found. */
static bool wm_xr_direct_hover_cursor(const float location[3],
                                      const float tip[3],
                                      const float origin[3],
                                      const float dir[3],
                                      const float scale,
                                      XrHoverResult &r_result)
{
  const bool by_touch = len_v3v3(location, tip) < direct_touch_radius * scale;
  if (!by_touch) {
    float rel[3], closest[3];
    sub_v3_v3v3(rel, location, origin);
    const float t = dot_v3v3(rel, dir);
    madd_v3_v3v3fl(closest, origin, dir, t);
    if (t <= 0.0f || len_v3v3(closest, location) > direct_point_pick * scale) {
      return false;
    }
  }
  r_result.hover.type = XR_HOVER_CURSOR;
  r_result.hover.by_touch = by_touch;
  r_result.hover.is_selected = true;
  copy_v3_v3(r_result.hover.location, location);
  return true;
}

/** World space location of a vertex of the edited object. */
static void wm_xr_direct_vert_world(const float obmat[4][4], const BMVert *v, float r_co[3])
{
  mul_v3_m4v3(r_co, obmat, v->co);
}

static void wm_xr_direct_hover_elem_outline(wmXrHover &hover,
                                            const float obmat[4][4],
                                            BMElem *elem,
                                            const float scale)
{
  float co[3], co2[3];
  switch (elem->head.htype) {
    case BM_VERT:
      wm_xr_direct_vert_world(obmat, reinterpret_cast<BMVert *>(elem), co);
      wm_xr_direct_hover_cross_add(hover, co, 0.012f * scale);
      break;
    case BM_EDGE: {
      const BMEdge *e = reinterpret_cast<BMEdge *>(elem);
      wm_xr_direct_vert_world(obmat, e->v1, co);
      wm_xr_direct_vert_world(obmat, e->v2, co2);
      wm_xr_direct_hover_point_add(hover, co);
      wm_xr_direct_hover_point_add(hover, co2);
      hover.points_are_segments = true;
      break;
    }
    case BM_FACE: {
      const BMFace *f = reinterpret_cast<BMFace *>(elem);
      BMLoop *l_iter = f->l_first;
      for (int i = 0; i < f->len && i < XR_HOVER_POINTS_MAX; i++, l_iter = l_iter->next) {
        wm_xr_direct_vert_world(obmat, l_iter->v, co);
        wm_xr_direct_hover_point_add(hover, co);
      }
      hover.points_are_segments = false;
      break;
    }
  }
}

/** Edit mode: the element (of the kind \a elem_type) touched by the tip or hit by the ray. */
static bool wm_xr_direct_hover_edit_mesh(bContext *C,
                                         wmXrSessionState *state,
                                         const char elem_type,
                                         const float tip[3],
                                         const float origin[3],
                                         const float dir[3],
                                         const float scale,
                                         const eXrLookup lookup_type,
                                         XrHoverResult &r_result)
{
  Object *obedit = nullptr;
  BMElem *best = nullptr;
  bool by_touch = false;
  float best_loc[3];
  const Vector<Object *> objects = wm_xr_direct_edit_objects(C);

  /* Touch: nearest element within reach of the tip. */
  float best_dist = direct_touch_radius * scale;
  for (Object *ob : objects) {
    float location[3];
    if (BMElem *elem = wm_xr_scene_edit_mesh_nearest(
            C, state, ob, elem_type, tip, best_dist, lookup_type, location))
    {
      best = elem;
      obedit = ob;
      by_touch = true;
      best_dist = len_v3v3(tip, location);
      copy_v3_v3(best_loc, location);
    }
  }

  /* Ray: the nearest hit face, then its nearest vertex or edge. */
  if (!best) {
    BMFace *hit_face = nullptr;
    best_dist = FLT_MAX;
    for (Object *ob : objects) {
      float location[3];
      BMFace *f = wm_xr_scene_edit_mesh_ray_cast(C, state, ob, origin, dir, lookup_type, location);
      if (f && len_v3v3(origin, location) < best_dist) {
        hit_face = f;
        obedit = ob;
        best_dist = len_v3v3(origin, location);
        copy_v3_v3(best_loc, location);
      }
    }
    if (!hit_face) {
      return false;
    }
    if (elem_type == BM_FACE) {
      best = reinterpret_cast<BMElem *>(hit_face);
    }
    else {
      const float(*obmat)[4] = obedit->object_to_world().ptr();
      float best_d = FLT_MAX;
      BMLoop *l_iter = hit_face->l_first;
      for (int i = 0; i < hit_face->len; i++, l_iter = l_iter->next) {
        float a[3], b[3];
        wm_xr_direct_vert_world(obmat, l_iter->v, a);
        float d;
        if (elem_type == BM_VERT) {
          d = len_v3v3(a, best_loc);
        }
        else {
          wm_xr_direct_vert_world(obmat, l_iter->next->v, b);
          d = sqrtf(dist_squared_to_line_segment_v3(best_loc, a, b));
        }
        if (d < best_d) {
          best_d = d;
          best = (elem_type == BM_VERT) ? reinterpret_cast<BMElem *>(l_iter->v) :
                                          reinterpret_cast<BMElem *>(l_iter->e);
        }
      }
    }
  }
  if (!best) {
    return false;
  }

  r_result.ob = obedit;
  r_result.elem = best;
  r_result.hover.type = (best->head.htype == BM_VERT) ? XR_HOVER_VERT :
                        (best->head.htype == BM_EDGE) ? XR_HOVER_EDGE :
                                                        XR_HOVER_FACE;
  r_result.hover.by_touch = by_touch;
  r_result.hover.is_selected = BM_elem_flag_test(best, BM_ELEM_SELECT);
  copy_v3_v3(r_result.hover.location, best_loc);
  wm_xr_direct_hover_elem_outline(r_result.hover, obedit->object_to_world().ptr(), best, scale);
  return true;
}

/** Edit modes of other types: the control point, joint or bone touched or pointed at. */
static bool wm_xr_direct_hover_point(bContext *C,
                                     const float tip[3],
                                     const float origin[3],
                                     const float dir[3],
                                     const float scale,
                                     XrHoverResult &r_result)
{
  const Scene &scene = *CTX_data_scene(C);
  for (Object *ob : wm_xr_direct_edit_objects(C)) {
    XrPointPick pick;
    if (wm_xr_points_pick(scene,
                          *ob,
                          float3(tip),
                          float3(origin),
                          float3(dir),
                          direct_touch_radius * scale,
                          direct_point_pick * scale,
                          pick) &&
        (!r_result.ob || pick.score < r_result.point.score))
    {
      r_result.ob = ob;
      r_result.point = pick;
    }
  }
  if (!r_result.ob) {
    return false;
  }
  const XrPointPick &pick = r_result.point;
  wmXrHover &hover = r_result.hover;
  hover.type = XR_HOVER_POINT;
  hover.by_touch = pick.by_touch;
  hover.is_selected = pick.is_selected;
  copy_v3_v3(hover.location, pick.location);
  if (pick.index_head != -1) {
    wm_xr_direct_hover_point_add(hover, pick.co_head);
    wm_xr_direct_hover_point_add(hover, pick.co);
    hover.points_are_segments = true;
  }
  else {
    wm_xr_direct_hover_cross_add(hover, pick.co, 0.012f * scale);
  }
  return true;
}

/** Bounding box corners of an object (world space). \return False without bounds. */
static bool wm_xr_direct_object_corners(const Object *ob, float r_corners[8][3])
{
  const std::optional<Bounds<float3>> bounds = BKE_object_boundbox_eval_cached_get(ob);
  if (!bounds) {
    return false;
  }
  for (int i = 0; i < 8; i++) {
    const float co[3] = {(i & 1) ? bounds->max.x : bounds->min.x,
                         (i & 2) ? bounds->max.y : bounds->min.y,
                         (i & 4) ? bounds->max.z : bounds->min.z};
    mul_v3_m4v3(r_corners[i], ob->object_to_world().ptr(), co);
  }
  return true;
}

/** Is \a co inside the bounding box of \a ob (padded by \a pad world units)? */
static bool wm_xr_direct_object_contains(const Object *ob, const float co[3], const float pad)
{
  const std::optional<Bounds<float3>> bounds = BKE_object_boundbox_eval_cached_get(ob);
  if (!bounds) {
    return false;
  }
  float local[3], scale[3];
  mul_v3_m4v3(local, ob->world_to_object().ptr(), co);
  mat4_to_size(scale, ob->object_to_world().ptr());
  for (int i = 0; i < 3; i++) {
    const float pad_local = pad / max_ff(scale[i], 1e-6f);
    if (local[i] < bounds->min[i] - pad_local || local[i] > bounds->max[i] + pad_local) {
      return false;
    }
  }
  return true;
}

static void wm_xr_direct_hover_object_outline(
    bContext *C, wmXrSessionState *state, wmXrHover &hover, const Object *ob, const float scale)
{
  float corners[8][3];
  if (!wm_xr_direct_object_corners(ob, corners)) {
    /* Cameras, empties, ...: their lines, or a cross for a single point. */
    wm_xr_scene_helper_lines_foreach(C, state, ob, [&](const float3 &a, const float3 &b) {
      if (a != b) {
        wm_xr_direct_hover_point_add(hover, a);
        wm_xr_direct_hover_point_add(hover, b);
      }
    });
    hover.points_are_segments = true;
    if (hover.points_len == 0) {
      wm_xr_direct_hover_cross_add(hover, ob->object_to_world().location(), 0.05f * scale);
    }
    return;
  }
  /* The 12 edges of the box: pairs of corners differing in one bit. */
  for (int i = 0; i < 8; i++) {
    for (int bit = 1; bit < 8; bit <<= 1) {
      if ((i & bit) == 0) {
        wm_xr_direct_hover_point_add(hover, corners[i]);
        wm_xr_direct_hover_point_add(hover, corners[i | bit]);
      }
    }
  }
  hover.points_are_segments = true;
}

/** Object mode: the object touched by the tip (smallest box) or hit by the ray. */
static bool wm_xr_direct_hover_object(bContext *C,
                                      wmXrSessionState *state,
                                      const float tip[3],
                                      const float origin[3],
                                      const float dir[3],
                                      const float scale,
                                      const eXrLookup lookup_type,
                                      XrHoverResult &r_result)
{
  if (lookup_type == XR_LOOKUP_LIVE && !wm_xr_scene_objects_ready(C, state)) {
    return false;
  }
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  View3D *v3d = CTX_wm_view3d(C);
  BKE_view_layer_synced_ensure(*bmain, scene, view_layer);

  Object *best = nullptr;
  bool by_touch = false;
  float best_volume = FLT_MAX;
  const float pad = direct_touch_radius * scale * 0.5f;
  /* The padding is along the axes of the objects, so up to the diagonal of a cube away. */
  wm_xr_scene_objects_near(C, state, tip, pad * float(M_SQRT3) * 1.01f, [&](Object *ob) {
    const Base *base = BKE_view_layer_base_find(view_layer, ob);
    if (!base || !BASE_SELECTABLE(v3d, base)) {
      return;
    }
    if (!wm_xr_direct_object_contains(ob, tip, pad)) {
      return;
    }
    float corners[8][3];
    float volume = 0.0f;
    if (wm_xr_direct_object_corners(ob, corners)) {
      volume = len_v3v3(corners[0], corners[1]) * len_v3v3(corners[0], corners[2]) *
               len_v3v3(corners[0], corners[4]);
    }
    if (volume < best_volume) {
      best_volume = volume;
      best = ob;
    }
  });
  /* Objects without a surface. In the box of another object (an armature in a character) only the
   * ones that are single points or drawn in front, the others would be in the way. */
  if (Object *helper = wm_xr_scene_helper_nearest(C, state, tip, direct_touch_radius * scale)) {
    const bool is_surface = best && best != helper && !(helper->dtx & OB_DRAW_IN_FRONT) &&
                            helper->type != OB_EMPTY &&
                            BKE_object_boundbox_eval_cached_get(helper);
    if (!is_surface) {
      best = helper;
    }
  }
  float location[3];
  if (best) {
    by_touch = true;
    copy_v3_v3(location, tip);
  }
  else {
    float ray_dist = FLT_MAX;
    float normal[3];
    bool is_pending;
    if (const Object *ob_hit = wm_xr_scene_ray_cast(
            C, state, origin, dir, true, lookup_type, &is_pending, &ray_dist, location, normal))
    {
      Object *ob = const_cast<Object *>(ob_hit);
      Base *base = BKE_view_layer_base_find(view_layer, ob);
      if (base && BASE_SELECTABLE(v3d, base)) {
        best = ob;
      }
    }
    float location_helper[3];
    if (Object *helper = wm_xr_scene_helper_ray_cast(
            C, state, origin, dir, direct_point_pick * scale, ray_dist, location_helper))
    {
      best = helper;
      copy_v3_v3(location, location_helper);
    }
  }
  if (!best) {
    return false;
  }
  Base *base = BKE_view_layer_base_find(view_layer, best);
  r_result.ob = best;
  r_result.hover.type = XR_HOVER_OBJECT;
  r_result.hover.by_touch = by_touch;
  r_result.hover.is_selected = base && (base->flag & BASE_SELECTED);
  copy_v3_v3(r_result.hover.location, location);
  wm_xr_direct_hover_object_outline(C, state, r_result.hover, best, scale);
  return true;
}

float wm_xr_ray_segment_dist(
    const float origin[3], const float dir[3], const float a[3], const float b[3], float *r_lambda)
{
  float u[3], w0[3];
  sub_v3_v3v3(u, b, a);
  sub_v3_v3v3(w0, origin, a);
  const float uu = dot_v3v3(u, u);
  const float du = dot_v3v3(dir, u);
  const float denom = uu - du * du;
  /* Segment parameter of the closest points of both lines, clamped to the segment. */
  float s = (denom > 1e-12f) ?
                (uu > 1e-12f ? (dot_v3v3(u, w0) - du * dot_v3v3(dir, w0)) / denom : 0.0f) :
                0.0f;
  s = clamp_f(s, 0.0f, 1.0f);
  float seg[3];
  madd_v3_v3v3fl(seg, a, u, s);
  /* Ray parameter for that point, then the segment point for that ray point again. */
  float rel[3];
  sub_v3_v3v3(rel, seg, origin);
  const float t = max_ff(dot_v3v3(rel, dir), 0.0f);
  float ray[3];
  madd_v3_v3v3fl(ray, origin, dir, t);
  if (uu > 1e-12f) {
    sub_v3_v3v3(rel, ray, a);
    s = clamp_f(dot_v3v3(rel, u) / uu, 0.0f, 1.0f);
    madd_v3_v3v3fl(seg, a, u, s);
  }
  *r_lambda = t;
  return len_v3v3(ray, seg);
}

/** Outline of a bone: the octahedral shape Blender draws, from head to tail. */
static void wm_xr_direct_hover_bone_outline(wmXrHover &hover,
                                            const Object *ob,
                                            const bPoseChannel *pchan)
{
  float head[3], tail[3], mat[4][4];
  wm_xr_direct_bone_world(ob, pchan, head, tail);
  mul_m4_m4m4(mat, ob->object_to_world().ptr(), pchan->pose_mat);
  const float len = len_v3v3(head, tail);
  float ax_x[3], ax_z[3], ring_center[3];
  normalize_v3_v3(ax_x, mat[0]);
  normalize_v3_v3(ax_z, mat[2]);
  interp_v3_v3v3(ring_center, head, tail, 0.1f);
  float ring[4][3];
  for (int i = 0; i < 4; i++) {
    const float angle = float(i) * float(M_PI_2);
    copy_v3_v3(ring[i], ring_center);
    madd_v3_v3fl(ring[i], ax_x, cosf(angle) * len * 0.1f);
    madd_v3_v3fl(ring[i], ax_z, sinf(angle) * len * 0.1f);
  }
  for (int i = 0; i < 4; i++) {
    wm_xr_direct_hover_point_add(hover, head);
    wm_xr_direct_hover_point_add(hover, ring[i]);
    wm_xr_direct_hover_point_add(hover, ring[i]);
    wm_xr_direct_hover_point_add(hover, tail);
    wm_xr_direct_hover_point_add(hover, ring[i]);
    wm_xr_direct_hover_point_add(hover, ring[(i + 1) % 4]);
  }
  hover.points_are_segments = true;
}

/**
 * Pose mode: the bone touched by the tip (nearest) or hit by the ray (first along the ray). Bones
 * are thin, so they are a bit thicker for hitting (a tenth of their length, like their drawing).
 */
static bool wm_xr_direct_hover_bone(bContext *C,
                                    const float tip[3],
                                    const float origin[3],
                                    const float dir[3],
                                    const float scale,
                                    XrHoverResult &r_result)
{
  const float touch = direct_touch_radius * scale;
  const float pick = direct_bone_pick * scale;
  Object *best_ob = nullptr;
  bPoseChannel *best_pchan = nullptr;
  bool by_touch = false;
  float best = FLT_MAX;
  float best_loc[3];

  for (Object *ob : wm_xr_direct_pose_objects(C)) {
    for (bPoseChannel &pchan : ob->pose->chanbase) {
      if (!wm_xr_direct_bone_selectable(ob, &pchan)) {
        continue;
      }
      float head[3], tail[3];
      wm_xr_direct_bone_world(ob, &pchan, head, tail);
      const float thickness = len_v3v3(head, tail) * 0.1f;

      /* Touch: always preferred over the ray. */
      const float d_touch = sqrtf(dist_squared_to_line_segment_v3(tip, head, tail));
      if (d_touch < touch + thickness && (!by_touch || d_touch < best)) {
        best = d_touch;
        by_touch = true;
        best_ob = ob;
        best_pchan = &pchan;
        closest_to_line_segment_v3(best_loc, tip, head, tail);
        continue;
      }
      if (by_touch) {
        continue;
      }
      float lambda;
      const float d_ray = wm_xr_ray_segment_dist(origin, dir, head, tail, &lambda);
      if (d_ray < pick + thickness && lambda < best) {
        best = lambda;
        best_ob = ob;
        best_pchan = &pchan;
        madd_v3_v3v3fl(best_loc, origin, dir, lambda);
      }
    }
  }
  if (!best_pchan) {
    return false;
  }
  r_result.ob = best_ob;
  r_result.pchan = best_pchan;
  r_result.hover.type = XR_HOVER_BONE;
  r_result.hover.by_touch = by_touch;
  r_result.hover.is_selected = (best_pchan->flag & POSE_SELECTED) != 0;
  copy_v3_v3(r_result.hover.location, best_loc);
  wm_xr_direct_hover_bone_outline(r_result.hover, best_ob, best_pchan);
  return true;
}

/**
 * What \a controller points at or touches, for the tool \a tool. Handles are only found for
 * grabbing (\a with_handles).
 */
static void wm_xr_direct_hover_find(bContext *C,
                                    wmXrSessionState *state,
                                    const wmXrController &controller,
                                    const int tool,
                                    const bool with_handles,
                                    const eXrLookup lookup_type,
                                    XrHoverResult &r_result)
{
  r_result = XrHoverResult();
  if (!controller.aim_active || !wm_xr_direct_mode_supported(C)) {
    return;
  }
  const float scale = wm_xr_direct_scale(CTX_wm_manager(C), state);
  float tip[3], origin[3], dir[3];
  wm_xr_direct_tip_get(controller, scale, tip);
  copy_v3_v3(origin, controller.aim_mat[3]);
  negate_v3_v3(dir, controller.aim_mat[2]);
  normalize_v3(dir);

  if (with_handles &&
      wm_xr_direct_hover_handle(state->tools.handles, tip, origin, dir, scale, r_result))
  {
    return;
  }
  if (with_handles && wm_xr_direct_cursor_is_shown(state->tools) &&
      wm_xr_direct_hover_cursor(
          CTX_data_scene(C)->cursor.location, tip, origin, dir, scale, r_result))
  {
    return;
  }
  if (wm_xr_direct_pose_mode(C)) {
    wm_xr_direct_hover_bone(C, tip, origin, dir, scale, r_result);
    return;
  }
  if (wm_xr_direct_edit_mesh_get(C)) {
    const short selectmode = CTX_data_scene(C)->toolsettings->selectmode;
    wm_xr_direct_hover_edit_mesh(C,
                                 state,
                                 wm_xr_direct_tool_elem_type(tool, selectmode),
                                 tip,
                                 origin,
                                 dir,
                                 scale,
                                 lookup_type,
                                 r_result);
    return;
  }
  if (CTX_data_edit_object(C)) {
    wm_xr_direct_hover_point(C, tip, origin, dir, scale, r_result);
    return;
  }
  wm_xr_direct_hover_object(C, state, tip, origin, dir, scale, lookup_type, r_result);
}

BMFace *wm_xr_direct_face_pick(bContext *C,
                               const float4x4 &aim,
                               Object **r_obedit,
                               float3 &r_location)
{
  wmXrSessionState *state = wm_xr_direct_state_get(C);
  if (!state || !wm_xr_direct_edit_mesh_get(C)) {
    return nullptr;
  }
  const float scale = wm_xr_direct_scale(CTX_wm_manager(C), state);
  const float3 dir = -math::normalize(aim.z_axis());
  const float3 origin = aim.location();
  XrHoverResult result;
  if (!wm_xr_direct_hover_edit_mesh(C,
                                    state,
                                    BM_FACE,
                                    origin + dir * (direct_tool_length * scale),
                                    origin,
                                    dir,
                                    scale,
                                    XR_LOOKUP_EXACT,
                                    result))
  {
    return nullptr;
  }
  *r_obedit = result.ob;
  r_location = float3(result.hover.location);
  return reinterpret_cast<BMFace *>(result.elem);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Selection
 * \{ */

static void wm_xr_direct_edit_select_flush(bContext *C, Object *obedit)
{
  BMesh *bm = BKE_editmesh_from_object(obedit)->bm;
  EDBM_selectmode_flush(bm, CTX_data_scene(C)->toolsettings->selectmode);
  DEG_id_tag_update(static_cast<ID *>(obedit->data), ID_RECALC_SELECT);
  WM_event_add_notifier(C, NC_GEOM | ND_SELECT, obedit->data);
}

static void wm_xr_direct_elem_select(bContext *C, Object *obedit, BMElem *elem, const bool select)
{
  BMesh *bm = BKE_editmesh_from_object(obedit)->bm;
  switch (elem->head.htype) {
    case BM_VERT:
      BM_vert_select_set(bm, reinterpret_cast<BMVert *>(elem), select);
      break;
    case BM_EDGE:
      BM_edge_select_set(bm, reinterpret_cast<BMEdge *>(elem), select);
      break;
    case BM_FACE:
      BM_face_select_set(bm, reinterpret_cast<BMFace *>(elem), select);
      if (select) {
        BM_mesh_active_face_set(bm, reinterpret_cast<BMFace *>(elem));
      }
      break;
  }
  if (select) {
    BM_select_history_store(bm, elem);
  }
  else {
    BM_select_history_remove(bm, elem);
  }
  wm_xr_direct_edit_select_flush(C, obedit);
}

static void wm_xr_direct_objects_deselect_all(bContext *C)
{
  Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  BKE_view_layer_synced_ensure(*CTX_data_main(C), scene, view_layer);
  for (Base &base : *BKE_view_layer_object_bases_get(view_layer)) {
    if (base.flag & BASE_SELECTED) {
      ed::object::base_select(&base, ed::object::BA_DESELECT);
    }
  }
  DEG_id_tag_update(&scene->id, ID_RECALC_SELECT);
  WM_event_add_notifier(C, NC_SCENE | ND_OB_SELECT, scene);
}

static void wm_xr_direct_object_select(bContext *C, Object *ob, const bool select)
{
  Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  BKE_view_layer_synced_ensure(*CTX_data_main(C), scene, view_layer);
  Base *base = BKE_view_layer_base_find(view_layer, ob);
  if (!base) {
    return;
  }
  ed::object::base_select(base, select ? ed::object::BA_SELECT : ed::object::BA_DESELECT);
  if (select) {
    ed::object::base_activate(C, base);
  }
  DEG_id_tag_update(&scene->id, ID_RECALC_SELECT);
  WM_event_add_notifier(C, NC_SCENE | ND_OB_SELECT, scene);
}

/** Clicking an element makes its object the active one, like on the desktop. */
static void wm_xr_direct_edit_object_activate(bContext *C, Object *obedit)
{
  if (CTX_data_edit_object(C) == obedit) {
    return;
  }
  ViewLayer *view_layer = CTX_data_view_layer(C);
  BKE_view_layer_synced_ensure(*CTX_data_main(C), CTX_data_scene(C), view_layer);
  if (Base *base = BKE_view_layer_base_find(view_layer, obedit)) {
    ed::object::base_activate(C, base);
  }
}

static void wm_xr_direct_bone_select(Object *ob, bPoseChannel *pchan, const bool select)
{
  ED_pose_bone_select(ob, pchan, select, true);
  ED_pose_bone_select_tag_update(ob);
}

/** Number of selected objects, elements or bones. */
static int wm_xr_direct_selected_num(bContext *C)
{
  int count = 0;
  if (wm_xr_direct_pose_mode(C)) {
    for (const Object *ob : wm_xr_direct_pose_objects(C)) {
      for (const bPoseChannel &pchan : ob->pose->chanbase) {
        count += (pchan.flag & POSE_SELECTED) ? 1 : 0;
      }
    }
    return count;
  }
  if (wm_xr_direct_edit_mesh_get(C)) {
    for (Object *ob : wm_xr_direct_edit_objects(C)) {
      const BMesh *bm = BKE_editmesh_from_object(ob)->bm;
      count += bm->totvertsel + bm->totedgesel + bm->totfacesel;
    }
    return count;
  }
  if (wm_xr_direct_points_mode(C)) {
    for (Object *ob : wm_xr_direct_edit_objects(C)) {
      wm_xr_points_foreach(
          *CTX_data_scene(C), *ob, [&](const int /*index*/, const XrEditPoint &point) {
            count += point.select ? 1 : 0;
          });
    }
    return count;
  }
  ViewLayer *view_layer = CTX_data_view_layer(C);
  BKE_view_layer_synced_ensure(*CTX_data_main(C), CTX_data_scene(C), view_layer);
  for (const Base &base : *BKE_view_layer_object_bases_get(view_layer)) {
    count += (base.flag & BASE_SELECTED) ? 1 : 0;
  }
  return count;
}

/**
 * Select the hover result: replace the selection (\a toggle false) or toggle the element.
 * Without a result, \a deselect_all clears the selection.
 * \return True if the selection changed.
 */
static bool wm_xr_direct_select(bContext *C,
                                const XrHoverResult &result,
                                const bool toggle,
                                const bool deselect_all)
{
  const int num_prev = wm_xr_direct_selected_num(C);
  const Object *obact_prev = CTX_data_active_object(C);
  bool was_selected = result.hover.is_selected;
  if (result.pchan) {
    if (!toggle) {
      ED_pose_deselect_all_multi(C, SEL_DESELECT, false);
    }
    wm_xr_direct_bone_select(result.ob, result.pchan, toggle ? !result.hover.is_selected : true);
  }
  else if (result.elem) {
    was_selected = BM_elem_flag_test(result.elem, BM_ELEM_SELECT);
    if (!toggle) {
      EDBM_mesh_deselect_all_multi(C);
    }
    wm_xr_direct_elem_select(C, result.ob, result.elem, toggle ? !was_selected : true);
    wm_xr_direct_edit_object_activate(C, result.ob);
  }
  else if (result.ob && result.hover.type == XR_HOVER_POINT) {
    const bool select = toggle ? !result.hover.is_selected : true;
    if (!toggle) {
      wm_xr_direct_points_deselect_all(C);
    }
    wm_xr_points_select(C, *result.ob, result.point, select);
    wm_xr_direct_edit_object_activate(C, result.ob);
  }
  else if (result.ob && result.hover.type == XR_HOVER_OBJECT) {
    if (!toggle) {
      wm_xr_direct_objects_deselect_all(C);
    }
    wm_xr_direct_object_select(C, result.ob, toggle ? !result.hover.is_selected : true);
  }
  else if (deselect_all && !toggle && num_prev > 0) {
    was_selected = true;
    if (wm_xr_direct_pose_mode(C)) {
      ED_pose_deselect_all_multi(C, SEL_DESELECT, false);
    }
    else if (wm_xr_direct_edit_mesh_get(C)) {
      EDBM_mesh_deselect_all_multi(C);
    }
    else if (wm_xr_direct_points_mode(C)) {
      wm_xr_direct_points_deselect_all(C);
    }
    else if (!CTX_data_edit_object(C)) {
      wm_xr_direct_objects_deselect_all(C);
    }
  }
  else {
    return false;
  }
  return !was_selected || num_prev != wm_xr_direct_selected_num(C) ||
         obact_prev != CTX_data_active_object(C);
}

int wm_xr_direct_grab_select(bContext *C,
                             wmXrSessionState *state,
                             const char *subaction_path,
                             const bool toggle,
                             bool *r_was_selected)
{
  *r_was_selected = false;
  wmXrController *controller = wm_xr_direct_controller_find(state, subaction_path);
  if (!controller) {
    return XR_HOVER_NONE;
  }
  XrHoverResult result;
  wm_xr_direct_hover_find(C, state, *controller, XR_HAND_TOOL_HAND, true, XR_LOOKUP_EXACT, result);
  controller->hover = result.hover;
  if (ELEM(result.hover.type, XR_HOVER_NONE, XR_HOVER_HANDLE)) {
    return result.hover.type;
  }
  if (result.hover.type == XR_HOVER_CURSOR) {
    /* A tap selects what is behind it. */
    *r_was_selected = true;
    return result.hover.type;
  }
  /* Grabbing something unselected grabs only it (or adds it with the virtual Shift key). */
  *r_was_selected = result.hover.is_selected;
  if (!result.hover.is_selected) {
    wm_xr_direct_select(C, result, toggle, false);
  }
  else if (result.hover.type == XR_HOVER_POINT && result.point.circle != XrElementCircle::None) {
    /* Choose what scaling the element changes. */
    wm_xr_points_select(C, *result.ob, result.point, true);
  }
  return result.hover.type;
}

bool wm_xr_direct_tap_select(bContext *C,
                             wmXrSessionState *state,
                             const char *subaction_path,
                             const bool toggle)
{
  const wmXrController *controller = wm_xr_direct_controller_find(state, subaction_path);
  if (!controller) {
    return false;
  }
  XrHoverResult result;
  wm_xr_direct_hover_find(
      C, state, *controller, XR_HAND_TOOL_HAND, false, XR_LOOKUP_EXACT, result);
  if (result.hover.type == XR_HOVER_NONE) {
    return false;
  }
  return wm_xr_direct_select(C, result, toggle, false);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Per Update: Hover and Handles
 * \{ */

/**
 * Place the elements of the handles so that they are outside of the selection.
 * \param extent_min, extent_max: Extent of the selection along the axes, relative to the center.
 */
static void wm_xr_direct_handles_place(wmXrDirectHandles &handles,
                                       const float extent_min[3],
                                       const float extent_max[3])
{
  const float size = handles.size;
  /* At big objects (e.g. a building) they stay in reach of the center. */
  const float limit = size * direct_handle_extent_max;
  float outside[3];
  for (int axis = 0; axis < 3; axis++) {
    const float extent = clamp_f(extent_max[axis], 0.0f, limit);
    handles.dist_scale[axis] = max_ff(size * 0.6f, extent + size * 0.25f);
    handles.dist_move[axis] = handles.dist_scale[axis] + size * 0.4f;
    outside[axis] = max_ff(handles.dist_scale[axis],
                           clamp_f(-extent_min[axis], 0.0f, limit) + size * 0.25f);
  }
  for (int axis = 0; axis < 3; axis++) {
    handles.radius_rotate[axis] = max_ff(outside[(axis + 1) % 3], outside[(axis + 2) % 3]) +
                                  size * 0.2f;
  }
}

static void wm_xr_direct_handles_update(bContext *C, wmXrSessionState *state, const float scale)
{
  wmXrDirectHandles &handles = state->tools.handles;
  handles.visible = false;
  if (wm_xr_tools_trigger_uses_blender(state) || !wm_xr_direct_mode_supported(C)) {
    /* The active Blender tool shows its own gizmos. */
    return;
  }
  if (state->ui_panel.radial.is_visible) {
    /* They are drawn over the menu. */
    return;
  }
  if ((wm_xr_ui_panel_modifier_for_hands(state->ui_panel) & KM_SHIFT) &&
      !wm_xr_tools_gesture_running(state))
  {
    /* In the way of adding more to the selection. */
    return;
  }

  const bool is_pose = wm_xr_direct_pose_mode(C);
  Object *obedit = is_pose ? nullptr : CTX_data_edit_object(C);

  unit_m3(handles.axes);
  if (state->tools.constraint_local) {
    const Object *ob_axes = obedit ? obedit : CTX_data_active_object(C);
    const bPoseChannel *pchan_active = is_pose ? CTX_data_active_pose_bone(C) : nullptr;
    if (ob_axes && pchan_active) {
      float mat[4][4];
      mul_m4_m4m4(mat, ob_axes->object_to_world().ptr(), pchan_active->pose_mat);
      copy_m3_m4(handles.axes, mat);
    }
    else if (ob_axes) {
      copy_m3_m4(handles.axes, ob_axes->object_to_world().ptr());
    }
    normalize_m3(handles.axes);
  }

  float center[3] = {0.0f, 0.0f, 0.0f};
  int count = 0;
  /* Bounds of what #center is the median of, for the pivot "Bounding Box Center". */
  float3 points_min(FLT_MAX), points_max(-FLT_MAX);
  /* Extent of the selection along the axes. */
  float extent_min[3], extent_max[3];
  copy_v3_fl(extent_min, FLT_MAX);
  copy_v3_fl(extent_max, -FLT_MAX);
  auto extent_add = [&](const float co[3]) {
    for (int axis = 0; axis < 3; axis++) {
      const float d = dot_v3v3(co, handles.axes[axis]);
      extent_min[axis] = min_ff(extent_min[axis], d);
      extent_max[axis] = max_ff(extent_max[axis], d);
    }
  };

  if (is_pose) {
    for (Object *ob : wm_xr_direct_pose_objects(C)) {
      for (bPoseChannel &pchan : ob->pose->chanbase) {
        if ((pchan.flag & POSE_SELECTED) && wm_xr_direct_bone_selectable(ob, &pchan)) {
          float head[3], tail[3];
          wm_xr_direct_bone_world(ob, &pchan, head, tail);
          add_v3_v3(center, head);
          minmax_v3v3_v3(points_min, points_max, head);
          extent_add(head);
          extent_add(tail);
          count++;
        }
      }
    }
  }
  else if (obedit && obedit->type == OB_MESH) {
    for (Object *ob : wm_xr_direct_edit_objects(C)) {
      float median[3], ob_min[3], ob_max[3];
      const int num = wm_xr_scene_edit_mesh_selection_center(
          C, state, ob, handles.axes, median, ob_min, ob_max);
      if (num > 0) {
        madd_v3_v3fl(center, median, float(num));
        minmax_v3v3_v3(extent_min, extent_max, ob_min);
        minmax_v3v3_v3(extent_min, extent_max, ob_max);
        count += num;
      }
    }
  }
  else if (obedit) {
    for (Object *ob : wm_xr_direct_edit_objects(C)) {
      const float4x4 &obmat = ob->object_to_world();
      wm_xr_points_foreach(
          *CTX_data_scene(C), *ob, [&](const int /*index*/, const XrEditPoint &point) {
            if (point.select && !point.is_follower) {
              const float3 co = math::transform_point(obmat, point.co);
              add_v3_v3(center, co);
              minmax_v3v3_v3(points_min, points_max, co);
              extent_add(co);
              count++;
            }
          });
    }
  }
  else {
    Vector<PointerRNA> selected;
    CTX_data_selected_editable_objects(C, &selected);
    for (PointerRNA &ptr : selected) {
      const Object *ob = static_cast<const Object *>(ptr.data);
      add_v3_v3(center, ob->object_to_world().location());
      minmax_v3v3_v3(points_min, points_max, ob->object_to_world().location());
      extent_add(ob->object_to_world().location());
      float corners[8][3];
      if (wm_xr_direct_object_corners(ob, corners)) {
        for (const float *co : corners) {
          extent_add(co);
        }
      }
      count++;
    }
  }
  if (count == 0) {
    return;
  }
  mul_v3_v3fl(handles.center, center, 1.0f / float(count));
  switch (CTX_data_scene(C)->toolsettings->transform_pivot_point) {
    case V3D_AROUND_CENTER_BOUNDS:
      if (points_min.x <= points_max.x) {
        copy_v3_v3(handles.center, math::midpoint(points_min, points_max));
      }
      else {
        /* Meshes in edit mode, the extent is the one of the selected vertices. */
        zero_v3(handles.center);
        for (int axis = 0; axis < 3; axis++) {
          madd_v3_v3fl(
              handles.center, handles.axes[axis], (extent_min[axis] + extent_max[axis]) * 0.5f);
        }
      }
      break;
    case V3D_AROUND_CURSOR:
      copy_v3_v3(handles.center, CTX_data_scene(C)->cursor.location);
      break;
    case V3D_AROUND_ACTIVE:
      if (Object *ob_active = CTX_data_active_object(C)) {
        float location[3];
        if (ed::object::calc_active_center(ob_active, false, location)) {
          copy_v3_v3(handles.center, location);
        }
      }
      break;
    default:
      /* Median. Also for "Individual Origins": there is one set of handles for all of them. */
      break;
  }
  for (int axis = 0; axis < 3; axis++) {
    const float center_axis = dot_v3v3(handles.center, handles.axes[axis]);
    extent_min[axis] -= center_axis;
    extent_max[axis] -= center_axis;
  }

  handles.size = direct_handle_size * scale;
  if (state->is_view_data_set) {
    const float distance = len_v3v3(state->viewer_pose.position, handles.center);
    handles.size *= max_ff(1.0f, distance / (direct_handle_distance * scale));
  }
  wm_xr_direct_handles_place(handles, extent_min, extent_max);
  handles.visible = true;
}

/** Vibrate when the controller points at or touches something else than before. */
static void wm_xr_direct_hover_haptic(bContext *C,
                                      const wmXrSessionState *state,
                                      wmXrController &controller,
                                      const XrHoverResult &result)
{
  const wmXrHover &hover = result.hover;
  const void *target = nullptr;
  /* Moving along a mesh changes the element all the time: only the first one counts, unless the
   * hand touches them one by one. */
  bool is_continuous = false;
  switch (eXrHoverType(hover.type)) {
    case XR_HOVER_NONE:
      break;
    case XR_HOVER_OBJECT:
      target = result.ob;
      break;
    case XR_HOVER_VERT:
    case XR_HOVER_EDGE:
    case XR_HOVER_FACE:
      target = result.elem;
      is_continuous = !hover.by_touch;
      break;
    case XR_HOVER_HANDLE:
      target = POINTER_FROM_INT(hover.handle + 1);
      break;
    case XR_HOVER_BONE:
      target = result.pchan;
      break;
    case XR_HOVER_POINT:
      target = POINTER_FROM_INT(result.point.index * 2 + (result.point.index_head != -1) + 1);
      break;
    case XR_HOVER_CURSOR:
      target = &CTX_data_scene(C)->cursor;
      break;
  }
  const void *target_prev = controller.hover_target;
  controller.hover_target = target;
  if (!target || target == target_prev || (is_continuous && target_prev)) {
    return;
  }
  const double now = BLI_time_now_seconds();
  if (now - controller.hover_haptic_time < direct_hover_haptic_interval) {
    return;
  }
  controller.hover_haptic_time = now;
  wm_xr_tools_haptic(&CTX_wm_manager(C)->xr, state, controller.subaction_path, XR_HAPTIC_HOVER);
}

void wm_xr_direct_update(bContext *C, wmXrSessionState *state)
{
  const float scale = wm_xr_direct_scale(CTX_wm_manager(C), state);
  for (wmXrController &controller : state->controllers) {
    controller.hover = wmXrHover{};
    wm_xr_direct_tip_get(controller, scale, controller.tip);
  }
  if (!CTX_data_scene(C) || !CTX_data_view_layer(C)) {
    state->tools.handles.visible = false;
    return;
  }
  wm_xr_direct_handles_update(C, state, scale);
  if (state->tools.teleport_next || wm_xr_tools_trigger_uses_blender(state)) {
    /* The trigger teleports or uses the active Blender tool, which highlights things itself. */
    return;
  }
  /* The scene changes on every update. */
  bool is_live = ED_screen_animation_playing(CTX_wm_manager(C)) != nullptr;
  for (const wmXrController &controller : state->controllers) {
    is_live |= controller.gesture_action != nullptr;
  }
  for (wmXrController &controller : state->controllers) {
    /* Not while pointing at the VR UI or while a gesture (grab, hand tool) runs. */
    if (controller.ui_panel_hit || controller.gesture_action) {
      continue;
    }
    const int tool = wm_xr_direct_hand_tool_get(state, controller.subaction_path);
    if (tool == XR_HAND_TOOL_BISECT && wm_xr_direct_edit_mesh_get(C)) {
      /* It cuts at its plane, no matter what it points at. */
      continue;
    }
    XrHoverResult result;
    /* The handles would be in the way of the other tools, e.g. when extruding a face again. */
    const bool with_handles = wm_xr_direct_hand_is_empty(state, controller.subaction_path);
    wm_xr_direct_hover_find(C,
                            state,
                            controller,
                            tool,
                            with_handles,
                            is_live ? XR_LOOKUP_LIVE : XR_LOOKUP_HOVER,
                            result);
    controller.hover = result.hover;
    wm_xr_direct_hover_haptic(C, state, controller, result);
  }
}

void wm_xr_direct_free(wmXrSessionState *state)
{
  wmXrToolsState &tools = state->tools;
  tools.handles.visible = false;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Hand Tool Operator
 *
 * Uses the tool of the hand with the trigger, see #eXrHandTool.
 * \{ */

struct XrHandToolData {
  int tool;
  char user_path[64];
  /** Tip location at the start. */
  float3 tip_start;
  Object *obedit = nullptr;
  /** Cancelled or the mesh changed otherwise: does nothing until the trigger is released. */
  bool is_cancelled = false;
  /** Undo step at the start, to notice when something else changed the scene. */
  const void *undo_step = nullptr;
  /** Number of cuts (chisel) or segments (plane). */
  int count = 1;
  double stick_time = 0.0;

  XrLiveRate rate;
  /** The mesh doesn't show the latest input yet (skipped by #rate). */
  bool is_dirty = false;
  /** Latest input, for the final update on release. */
  float3 tip;

  /** The start state. The operator of chisel, plane and stamp runs again and again on it. */
  XrLiveOperator live;
  /** Chisel: ends of the touched edge (object space), its index and where it was touched. */
  float3 edge_a, edge_b;
  int edge_index = -1;
  float edge_factor = 0.5f;
  /** Number of cuts in the mesh, -1 for none yet. */
  int cuts_applied = -1;
  XrLoopSlide slide;

  /** World space normal of the face (puller). */
  float3 normal = float3(0.0f);
  /** Stamp: limit for a single face, so that it doesn't turn inside out. */
  float thickness_max = FLT_MAX;
  /** Puller: the moved vertices of each object, empty until the hand moved far enough. */
  struct Pull {
    Object *obedit;
    XrMeshDeform deform;
  };
  Vector<std::unique_ptr<Pull>> pulls;

  /** One of the tools of #eXrMotionTool. */
  wmXrMotion *motion = nullptr;
  /** Shift was held at the start: a tap adds to the selection. */
  bool motion_toggle = false;

  /** Tools of `wm_xr_mesh_tools.cc`, null for the others. */
  std::unique_ptr<XrMeshTool> mesh_tool;
  XrMeshToolInput input;
  /** Bisect: no face was selected, so everything was. */
  bool is_all_selected = false;
  /** The vertices and edges that were selected before that, if any. */
  XrLiveOperator selection;
  /** The tool changed the selection (or the mode). */
  bool is_selection_changed = false;
  /** Chisel, plane and stamp: the operator changed the mesh. */
  bool is_mesh_changed = false;
};

static bool wm_xr_hand_tool_test_event(const wmOperator *op, const wmEvent *event)
{
  if (event->type != EVT_XR_ACTION) {
    return false;
  }
  const wmXrActionData *actiondata = static_cast<const wmXrActionData *>(event->customdata);
  return actiondata && actiondata->ot == op->type;
}

/** Tip location of the controller of the action, from the event pose. */
static void wm_xr_hand_tool_tip(const wmXrSessionState *state,
                                const wmWindowManager *wm,
                                const wmXrActionData *actiondata,
                                float r_tip[3])
{
  float mat[3][3];
  quat_to_mat3(mat, actiondata->controller_rot);
  float forward[3];
  negate_v3_v3(forward, mat[2]);
  normalize_v3(forward);
  madd_v3_v3v3fl(r_tip,
                 actiondata->controller_loc,
                 forward,
                 direct_tool_length * wm_xr_direct_scale(wm, state));
}

/** Latest input for the tools of `wm_xr_mesh_tools.cc`. */
static void wm_xr_hand_tool_input_update(const bContext *C,
                                         const wmXrSessionState *state,
                                         const wmXrActionData *actiondata,
                                         XrHandToolData *data)
{
  XrMeshToolInput &input = data->input;
  const int modifier = wm_xr_ui_panel_modifier_for_hands(state->ui_panel);
  quat_to_mat4(input.aim.ptr(), actiondata->controller_rot);
  input.aim.location() = float3(actiondata->controller_loc);
  input.tip = data->tip;
  input.tip_start = data->tip_start;
  input.scale = wm_xr_direct_scale(CTX_wm_manager(C), state);
  input.precision = (modifier & KM_SHIFT) ? 0.2f : 1.0f;
  input.snap = (state->tools.snap &&
                (state->tools.snap_mode & (SCE_SNAP_TO_INCREMENT | SCE_SNAP_TO_GRID)) != 0) !=
               ((modifier & KM_CTRL) != 0);
  input.count = data->count;
}

/** Step a count with the thumbstick (up: more, down: less), with repeat while held. */
static void wm_xr_hand_tool_stick_count(const wmXrController *controller,
                                        XrHandToolData *data,
                                        const int min,
                                        const int max)
{
  if (!controller) {
    return;
  }
  const float y = controller->stick[1];
  const double now = BLI_time_now_seconds();
  if (fabsf(y) < direct_stick_step) {
    data->stick_time = 0.0;
    return;
  }
  if (data->stick_time != 0.0 && now < data->stick_time) {
    return;
  }
  data->count = clamp_i(data->count + (y > 0.0f ? 1 : -1), min, max);
  data->stick_time = now + direct_stick_repeat;
}

/** Uniform scale of the edited object, to convert world distances to object space. */
static float wm_xr_hand_tool_object_scale(const Object *ob)
{
  return max_ff(mat4_to_scale(ob->object_to_world().ptr()), 1e-6f);
}

/** Selected vertices of the edited mesh. */
static Vector<BMVert *> wm_xr_hand_tool_selected_verts(Object *obedit)
{
  Vector<BMVert *> verts;
  if (const EditMesh *em = BKE_editmesh_from_object(obedit)) {
    BMIter iter;
    BMVert *v;
    BM_ITER_MESH (v, &iter, em->bm, BM_VERTS_OF_MESH) {
      if (BM_elem_flag_test(v, BM_ELEM_SELECT) && !BM_elem_flag_test(v, BM_ELEM_HIDDEN)) {
        verts.append(v);
      }
    }
  }
  return verts;
}

/** Chisel: cut the edge ring, a single cut follows the hand along the edge. */
static void wm_xr_hand_tool_chisel_apply(bContext *C,
                                         const wmXrSessionState *state,
                                         XrHandToolData *data,
                                         const float precision,
                                         const bool snap)
{
  if (data->cuts_applied != data->count) {
    /* Index of the edited object among the objects in edit mode (as the loop cut tool). */
    const Vector<Base *> bases = BKE_view_layer_array_from_bases_in_edit_mode(
        *CTX_data_main(C), CTX_data_scene(C), CTX_data_view_layer(C), CTX_wm_view3d(C));
    int object_index = -1;
    for (const int i : bases.index_range()) {
      if (bases[i]->object == data->obedit) {
        object_index = i;
      }
    }
    if (object_index == -1) {
      return;
    }
    data->slide.clear();
    const bool is_cut = data->live.run(C, "MESH_OT_loopcut", [&](PointerRNA &ptr) {
      RNA_int_set(&ptr, "number_cuts", data->count);
      RNA_int_set(&ptr, "object_index", object_index);
      RNA_int_set(&ptr, "edge_index", data->edge_index);
    });
    data->cuts_applied = data->count;
    data->is_mesh_changed = is_cut;
    if (is_cut && data->count == 1) {
      data->slide.init(data->obedit, data->edge_a, data->edge_b);
    }
    wm_xr_tools_haptic(&CTX_wm_manager(C)->xr, state, data->user_path, XR_HAPTIC_GRAB);
  }
  if (!data->slide.is_valid()) {
    return;
  }
  const float4x4 &obmat = data->obedit->object_to_world();
  const float3 edge = math::transform_point(obmat, data->edge_b) -
                      math::transform_point(obmat, data->edge_a);
  float factor = data->edge_factor;
  factor += math::dot(data->tip - data->tip_start, edge) * precision /
            max_ff(math::length_squared(edge), 1e-12f);
  if (snap) {
    factor = roundf(factor * 10.0f) / 10.0f;
  }
  else if (fabsf(factor - 0.5f) < direct_slide_magnet) {
    factor = 0.5f;
  }
  data->slide.apply(C, clamp_f(factor, 0.01f, 0.99f));
}

/** Plane and stamp: distance moved (world space), starting at zero after the threshold. */
static float wm_xr_hand_tool_distance(const XrHandToolData *data,
                                      const float precision,
                                      const float scale)
{
  const float distance = math::distance(data->tip, data->tip_start);
  return max_ff(distance - direct_pull_threshold * scale, 0.0f) * precision;
}

/** Plane: bevel the selected edges, the distance moved is the width. */
static void wm_xr_hand_tool_plane_apply(bContext *C,
                                        XrHandToolData *data,
                                        const float precision,
                                        const float scale)
{
  const float amount = wm_xr_hand_tool_distance(data, precision, scale);
  const float offset = amount / wm_xr_hand_tool_object_scale(data->obedit);
  if (offset < 1e-6f) {
    data->live.restore(C);
    data->is_mesh_changed = false;
    return;
  }
  data->is_mesh_changed = data->live.run(C, "MESH_OT_bevel", [&](PointerRNA &ptr) {
    RNA_enum_set_identifier(C, &ptr, "affect", "EDGES");
    RNA_float_set(&ptr, "offset", offset);
    RNA_int_set(&ptr, "segments", data->count);
    /* Edges stop where they meet, so a large movement doesn't break the mesh. */
    RNA_boolean_set(&ptr, "clamp_overlap", true);
  });
}

/** Stamp: inset the selected faces, the distance moved is the thickness. */
static void wm_xr_hand_tool_stamp_apply(bContext *C,
                                        XrHandToolData *data,
                                        const float precision,
                                        const float scale)
{
  const float amount = wm_xr_hand_tool_distance(data, precision, scale);
  const float thickness = min_ff(amount / wm_xr_hand_tool_object_scale(data->obedit),
                                 data->thickness_max);
  if (thickness < 1e-6f) {
    data->live.restore(C);
    data->is_mesh_changed = false;
    return;
  }
  data->is_mesh_changed = data->live.run(C, "MESH_OT_inset", [&](PointerRNA &ptr) {
    RNA_float_set(&ptr, "thickness", thickness);
    RNA_float_set(&ptr, "depth", 0.0f);
  });
}

/** Largest inset of the selection, unlimited if it isn't a single face. */
static float wm_xr_hand_tool_stamp_limit(Object *obedit)
{
  BMesh *bm = BKE_editmesh_from_object(obedit)->bm;
  if (bm->totfacesel != 1) {
    return FLT_MAX;
  }
  BMIter iter;
  BMFace *f;
  BM_ITER_MESH (f, &iter, bm, BM_FACES_OF_MESH) {
    if (!BM_elem_flag_test(f, BM_ELEM_SELECT)) {
      continue;
    }
    float3 center;
    BM_face_calc_center_median(f, center);
    float dist = FLT_MAX;
    BMLoop *l_iter = f->l_first;
    for (int i = 0; i < f->len; i++, l_iter = l_iter->next) {
      dist = min_ff(
          dist,
          sqrtf(dist_squared_to_line_segment_v3(center, l_iter->v->co, l_iter->next->v->co)));
    }
    return dist * 0.98f;
  }
  return FLT_MAX;
}

/** Puller: extrude once the hand moved, then the new geometry follows it. */
static void wm_xr_hand_tool_pull_apply(bContext *C,
                                       const wmXrSessionState *state,
                                       XrHandToolData *data,
                                       const float precision,
                                       const float scale)
{
  const float dist = math::dot(data->tip - data->tip_start, data->normal) * precision;
  if (data->pulls.is_empty()) {
    if (fabsf(dist) <= direct_pull_threshold * scale) {
      return;
    }
    if (!wm_xr_model_operator_call(C, "MESH_OT_extrude_region", nullptr)) {
      return;
    }
    /* It extrudes the selection of all objects in edit mode. */
    for (Object *ob : wm_xr_direct_edit_objects(C)) {
      const Vector<BMVert *> verts = wm_xr_hand_tool_selected_verts(ob);
      if (!verts.is_empty()) {
        data->pulls.append(std::make_unique<XrHandToolData::Pull>());
        data->pulls.last()->obedit = ob;
        data->pulls.last()->deform.init(ob, verts);
      }
    }
    wm_xr_tools_haptic(&CTX_wm_manager(C)->xr, state, data->user_path, XR_HAPTIC_GRAB);
  }
  for (std::unique_ptr<XrHandToolData::Pull> &pull : data->pulls) {
    const float3 offset = math::transform_direction(pull->obedit->world_to_object(),
                                                    data->normal * dist);
    XrMeshDeform &deform = pull->deform;
    deform.apply(C, [&](const int i) { return deform.start[i] + offset; });
  }
}

/** Show the latest input on the mesh. */
static void wm_xr_hand_tool_apply(bContext *C, wmXrSessionState *state, XrHandToolData *data)
{
  const int modifier = wm_xr_ui_panel_modifier_for_hands(state->ui_panel);
  const float precision = (modifier & KM_SHIFT) ? 0.2f : 1.0f;
  const bool snap = (state->tools.snap &&
                     (state->tools.snap_mode & (SCE_SNAP_TO_INCREMENT | SCE_SNAP_TO_GRID)) != 0) !=
                    ((modifier & KM_CTRL) != 0);
  const float scale = wm_xr_direct_scale(CTX_wm_manager(C), state);

  data->is_dirty = false;
  data->rate.begin();
  switch (eXrHandTool(data->tool)) {
    case XR_HAND_TOOL_CHISEL:
      wm_xr_hand_tool_chisel_apply(C, state, data, precision, snap);
      break;
    case XR_HAND_TOOL_PULL:
      wm_xr_hand_tool_pull_apply(C, state, data, precision, scale);
      break;
    case XR_HAND_TOOL_PLANE:
      wm_xr_hand_tool_plane_apply(C, data, precision, scale);
      break;
    case XR_HAND_TOOL_STAMP:
      wm_xr_hand_tool_stamp_apply(C, data, precision, scale);
      break;
    case XR_HAND_TOOL_MESH_SLIDE:
    case XR_HAND_TOOL_SHRINK_FATTEN:
    case XR_HAND_TOOL_BISECT:
    case XR_HAND_TOOL_SPIN:
    case XR_HAND_TOOL_RIP:
    case XR_HAND_TOOL_KNIFE:
      data->mesh_tool->apply(C, data->input);
      STRNCPY(state->tools.hand_tool_text, data->mesh_tool->text().c_str());
      break;
    case XR_HAND_TOOL_HAND:
    case XR_HAND_TOOL_BRUSH:
      break;
  }
  data->rate.end();
}

static void wm_xr_hand_tool_mesh_tool_clear(bContext *C, XrHandToolData *data)
{
  if (!data->mesh_tool) {
    return;
  }
  if (wmXrSessionState *state = wm_xr_direct_state_get(C)) {
    const int hand = wm_xr_direct_hand_index(data->user_path);
    if (state->tools.mesh_tool[hand] == data->mesh_tool.get()) {
      state->tools.mesh_tool[hand] = nullptr;
      state->tools.hand_tool_text[0] = '\0';
    }
  }
  data->mesh_tool.reset();
}

/** Bisect: back to the selection from before the trigger was pressed. */
static void wm_xr_hand_tool_selection_restore(bContext *C, XrHandToolData *data)
{
  if (data->is_all_selected) {
    EDBM_mesh_deselect_all_multi(C);
    data->selection.restore(C);
  }
}

/** B/Y: back to the start state. A painted selection stays, it can be undone. */
static void wm_xr_hand_tool_restore(bContext *C, XrHandToolData *data)
{
  if (data->obedit) {
    data->slide.clear();
    data->pulls.clear();
    wm_xr_hand_tool_mesh_tool_clear(C, data);
    data->live.restore(C);
    wm_xr_hand_tool_selection_restore(C, data);
    data->is_cancelled = true;
  }
  data->tool = XR_HAND_TOOL_HAND;
}

static void wm_xr_hand_tool_exit(bContext *C, wmOperator *op)
{
  if (XrHandToolData *data = static_cast<XrHandToolData *>(op->customdata)) {
    wm_xr_motion_free(C, wm_xr_direct_state_get(C), data->motion);
    wm_xr_hand_tool_mesh_tool_clear(C, data);
    MEM_delete(data);
  }
  op->customdata = nullptr;
}

/** Start a tool of `wm_xr_mesh_tools.cc`, \a obedit is in edit mode. */
static bool wm_xr_hand_tool_mesh_tool_begin(bContext *C,
                                            wmXrSessionState *state,
                                            const wmXrActionData *actiondata,
                                            XrHandToolData *data,
                                            Object *obedit,
                                            const XrHoverResult &result,
                                            const bool toggle)
{
  if (!result.elem && wm_xr_mesh_tool_needs_element(data->tool)) {
    return false;
  }
  const Vector<Object *> objects = wm_xr_direct_edit_objects(C);
  switch (data->tool) {
    case XR_HAND_TOOL_MESH_SLIDE:
    case XR_HAND_TOOL_RIP:
      if ((CTX_data_scene(C)->toolsettings->selectmode & (SCE_SELECT_VERTEX | SCE_SELECT_EDGE)) ==
          0)
      {
        /* Faces can't slide or rip. */
        EDBM_selectmode_set_multi(C, SCE_SELECT_EDGE);
        data->is_selection_changed = true;
      }
      break;
    case XR_HAND_TOOL_BISECT: {
      /* It cuts the selected faces, or all if there are none. */
      const auto count_selected = [&]() {
        int num = 0;
        for (Object *ob : objects) {
          num += BKE_editmesh_from_object(ob)->bm->totfacesel;
        }
        return num;
      };
      if (count_selected() == 0) {
        data->is_all_selected = true;
        if (wm_xr_direct_selected_num(C) > 0) {
          data->selection.init(obedit, objects);
        }
        for (Object *ob : objects) {
          EDBM_flag_enable_all(BKE_editmesh_from_object(ob)->bm, BM_ELEM_SELECT);
        }
      }
      break;
    }
    case XR_HAND_TOOL_SPIN:
      /* The hand is in the center of the circle, usually not at the selection. */
      data->count = 12;
      if (wm_xr_direct_selected_num(C) == 0) {
        if (!result.elem) {
          return false;
        }
        wm_xr_direct_select(C, result, toggle, false);
        data->is_selection_changed = true;
      }
      break;
  }
  if (ELEM(data->tool,
           XR_HAND_TOOL_MESH_SLIDE,
           XR_HAND_TOOL_SHRINK_FATTEN,
           XR_HAND_TOOL_RIP) &&
      !BM_elem_flag_test(result.elem, BM_ELEM_SELECT))
  {
    /* An unselected element replaces the selection. */
    wm_xr_direct_select(C, result, toggle, false);
    data->is_selection_changed = true;
  }

  data->obedit = obedit;
  data->live.init(obedit, objects);
  wm_xr_hand_tool_input_update(C, state, actiondata, data);
  XrMeshToolTarget target;
  target.obedit = obedit;
  target.elem = result.elem;
  target.location = float3(result.hover.location);
  data->mesh_tool = wm_xr_mesh_tool_create(C, data->tool, data->live, target, data->input);
  state->tools.mesh_tool[wm_xr_direct_hand_index(data->user_path)] = data->mesh_tool.get();
  wm_xr_tools_haptic(&CTX_wm_manager(C)->xr, state, data->user_path, XR_HAPTIC_GRAB);
  if (data->tool == XR_HAND_TOOL_BISECT) {
    /* The cut is visible right away. */
    wm_xr_hand_tool_apply(C, state, data);
  }
  return true;
}

static wmOperatorStatus wm_xr_hand_tool_invoke(bContext *C, wmOperator *op, const wmEvent *event)
{
  if (!wm_xr_hand_tool_test_event(op, event)) {
    return OPERATOR_PASS_THROUGH;
  }
  const wmXrActionData *actiondata = static_cast<const wmXrActionData *>(event->customdata);
  wmXrSessionState *state = wm_xr_direct_state_get(C);
  if (!state) {
    return OPERATOR_PASS_THROUGH;
  }
  wmXrController *controller = wm_xr_direct_controller_find(state, actiondata->user_path);
  if (!controller) {
    return OPERATOR_PASS_THROUGH;
  }
  if (!wm_xr_direct_mode_supported(C)) {
    /* Sculpt, paint, ...: the trigger uses the Blender tools. */
    return OPERATOR_CANCELLED | OPERATOR_PASS_THROUGH;
  }

  const int tool = wm_xr_direct_hand_tool_get(state, actiondata->user_path);
  const bool toggle = (wm_xr_ui_panel_modifier_for_hands(state->ui_panel) & KM_SHIFT) != 0;
  state->ui_panel.context_hold_used = true;

  XrHandToolData *data = MEM_new<XrHandToolData>(__func__);
  data->tool = tool;
  STRNCPY(data->user_path, actiondata->user_path);
  wm_xr_hand_tool_tip(state, CTX_wm_manager(C), actiondata, data->tip);
  data->tip_start = data->tip;
  data->undo_step = wm_xr_tools_undo_step_get(C);
  op->customdata = data;

  XrHoverResult result;
  wm_xr_direct_hover_find(C, state, *controller, tool, false, XR_LOOKUP_EXACT, result);
  Object *obedit = wm_xr_direct_edit_mesh_get(C);
  if (obedit && result.ob) {
    /* Of several objects in edit mode the one that is used. */
    obedit = result.ob;
  }

  if (wm_xr_motion_tool_is(tool)) {
    /* Selects on release if it was a tap: pulling works on the selection, wherever it starts. */
    data->motion_toggle = toggle;
    data->motion = wm_xr_motion_begin(C, state, tool, data->user_path, data->tip);
    WM_event_add_modal_handler(C, op);
    return OPERATOR_RUNNING_MODAL;
  }

  /* Bones and points: only the hand and the selection brush work on them, the modeling tools
   * select like the hand. */
  if ((wm_xr_direct_pose_mode(C) || wm_xr_direct_points_mode(C)) && tool != XR_HAND_TOOL_BRUSH) {
    data->is_selection_changed = wm_xr_direct_select(C, result, toggle, true);
    data->tool = XR_HAND_TOOL_HAND;
    WM_event_add_modal_handler(C, op);
    return OPERATOR_RUNNING_MODAL;
  }

  switch (eXrHandTool(tool)) {
    case XR_HAND_TOOL_HAND:
      /* Tap: select what is pointed at or touched, nothing deselects. */
      data->is_selection_changed = wm_xr_direct_select(C, result, toggle, true);
      break;
    case XR_HAND_TOOL_BRUSH:
      /* Adds to the selection while held (see the modal callback). */
      break;
    case XR_HAND_TOOL_CHISEL:
    case XR_HAND_TOOL_PULL:
    case XR_HAND_TOOL_PLANE:
    case XR_HAND_TOOL_STAMP:
    case XR_HAND_TOOL_MESH_SLIDE:
    case XR_HAND_TOOL_SHRINK_FATTEN:
    case XR_HAND_TOOL_BISECT:
    case XR_HAND_TOOL_SPIN:
    case XR_HAND_TOOL_RIP:
    case XR_HAND_TOOL_KNIFE: {
      if (!obedit) {
        /* Object mode: touching a mesh with a modeling tool selects it and enters edit mode. */
        if (result.ob && result.ob->type == OB_MESH) {
          wm_xr_direct_select(C, result, false, false);
          wm_xr_model_operator_call(C, "OBJECT_OT_mode_set", [&](PointerRNA &ptr) {
            RNA_enum_set_identifier(C, &ptr, "mode", "EDIT");
          });
          data->is_selection_changed = true;
        }
        data->tool = XR_HAND_TOOL_HAND;
        break;
      }
      if (wm_xr_mesh_tool_is_supported(tool)) {
        if (!wm_xr_hand_tool_mesh_tool_begin(
                C, state, actiondata, data, obedit, result, toggle))
        {
          wm_xr_hand_tool_exit(C, op);
          return OPERATOR_CANCELLED;
        }
        break;
      }
      if (!result.elem) {
        wm_xr_hand_tool_exit(C, op);
        return OPERATOR_CANCELLED;
      }
      data->obedit = obedit;
      BMesh *bm = BKE_editmesh_from_object(obedit)->bm;
      if (tool == XR_HAND_TOOL_CHISEL) {
        BM_mesh_elem_index_ensure(bm, BM_EDGE);
        const BMEdge *e = reinterpret_cast<const BMEdge *>(result.elem);
        data->edge_index = BM_elem_index_get(e);
        data->edge_a = float3(e->v1->co);
        data->edge_b = float3(e->v2->co);
        /* The cut starts where the edge is touched. */
        const float4x4 &obmat = obedit->object_to_world();
        const float3 a = math::transform_point(obmat, data->edge_a);
        const float3 edge = math::transform_point(obmat, data->edge_b) - a;
        data->edge_factor = clamp_f(math::dot(float3(result.hover.location) - a, edge) /
                                        max_ff(math::length_squared(edge), 1e-12f),
                                    0.0f,
                                    1.0f);
        data->live.init(obedit, wm_xr_direct_edit_objects(C));
        wm_xr_hand_tool_apply(C, state, data);
        break;
      }
      /* The other tools work on the selection: an unselected element replaces it. */
      if (!BM_elem_flag_test(result.elem, BM_ELEM_SELECT)) {
        data->is_selection_changed = wm_xr_direct_select(C, result, toggle, false);
      }
      if (tool == XR_HAND_TOOL_PULL) {
        const BMFace *f = reinterpret_cast<const BMFace *>(result.elem);
        data->normal = math::normalize(
            math::transform_direction(math::transpose(obedit->world_to_object()), float3(f->no)));
      }
      if (tool == XR_HAND_TOOL_STAMP) {
        data->thickness_max = wm_xr_hand_tool_stamp_limit(obedit);
      }
      data->live.init(obedit, wm_xr_direct_edit_objects(C));
      wm_xr_tools_haptic(&CTX_wm_manager(C)->xr, state, data->user_path, XR_HAPTIC_GRAB);
      break;
    }
  }

  WM_event_add_modal_handler(C, op);
  return OPERATOR_RUNNING_MODAL;
}

/**
 * Select or deselect the elements of a mesh in edit mode within the brush.
 * \return True if the selection changed.
 */
static bool wm_xr_hand_tool_brush_mesh(
    bContext *C, Object *obedit, const float tip[3], const float radius, const bool deselect)
{
  BMesh *bm = BKE_editmesh_from_object(obedit)->bm;
  float obmat[4][4];
  copy_m4_m4(obmat, obedit->object_to_world().ptr());
  bool changed = false;
  const short selectmode = CTX_data_scene(C)->toolsettings->selectmode;
  BMIter iter;
  if (selectmode & SCE_SELECT_VERTEX) {
    BMVert *v;
    BM_ITER_MESH (v, &iter, bm, BM_VERTS_OF_MESH) {
      if (BM_elem_flag_test(v, BM_ELEM_HIDDEN) ||
          (BM_elem_flag_test(v, BM_ELEM_SELECT) != 0) == !deselect)
      {
        continue;
      }
      float co[3];
      mul_v3_m4v3(co, obmat, v->co);
      if (len_v3v3(co, tip) < radius) {
        BM_vert_select_set(bm, v, !deselect);
        changed = true;
      }
    }
  }
  else if (selectmode & SCE_SELECT_EDGE) {
    BMEdge *e;
    BM_ITER_MESH (e, &iter, bm, BM_EDGES_OF_MESH) {
      if (BM_elem_flag_test(e, BM_ELEM_HIDDEN) ||
          (BM_elem_flag_test(e, BM_ELEM_SELECT) != 0) == !deselect)
      {
        continue;
      }
      float a[3], b[3];
      mul_v3_m4v3(a, obmat, e->v1->co);
      mul_v3_m4v3(b, obmat, e->v2->co);
      if (dist_squared_to_line_segment_v3(tip, a, b) < square_f(radius)) {
        BM_edge_select_set(bm, e, !deselect);
        changed = true;
      }
    }
  }
  else {
    BMFace *f;
    BM_ITER_MESH (f, &iter, bm, BM_FACES_OF_MESH) {
      if (BM_elem_flag_test(f, BM_ELEM_HIDDEN) ||
          (BM_elem_flag_test(f, BM_ELEM_SELECT) != 0) == !deselect)
      {
        continue;
      }
      float center[3];
      BM_face_calc_center_median(f, center);
      mul_m4_v3(obmat, center);
      if (len_v3v3(center, tip) < radius) {
        BM_face_select_set(bm, f, !deselect);
        changed = true;
      }
    }
  }
  if (changed) {
    wm_xr_direct_edit_select_flush(C, obedit);
  }
  return changed;
}

/** \return True if the selection changed. */
static bool wm_xr_hand_tool_brush(bContext *C,
                                  wmXrSessionState *state,
                                  const float tip[3],
                                  const bool deselect)
{
  const float radius = (state->tools.brush_radius > 0.0f ? state->tools.brush_radius :
                                                           direct_brush_radius_default) *
                       wm_xr_direct_scale(CTX_wm_manager(C), state);
  bool is_changed = false;
  if (wm_xr_direct_pose_mode(C)) {
    for (Object *ob : wm_xr_direct_pose_objects(C)) {
      bool changed = false;
      for (bPoseChannel &pchan : ob->pose->chanbase) {
        if (!wm_xr_direct_bone_selectable(ob, &pchan) ||
            ((pchan.flag & POSE_SELECTED) != 0) == !deselect)
        {
          continue;
        }
        float head[3], tail[3];
        wm_xr_direct_bone_world(ob, &pchan, head, tail);
        if (dist_squared_to_line_segment_v3(tip, head, tail) < square_f(radius)) {
          ED_pose_bone_select(ob, &pchan, !deselect, false);
          changed = true;
        }
      }
      if (changed) {
        ED_pose_bone_select_tag_update(ob);
        is_changed = true;
      }
    }
    return is_changed;
  }
  if (wm_xr_direct_edit_mesh_get(C)) {
    for (Object *ob : wm_xr_direct_edit_objects(C)) {
      is_changed |= wm_xr_hand_tool_brush_mesh(C, ob, tip, radius, deselect);
    }
    return is_changed;
  }
  if (wm_xr_direct_points_mode(C)) {
    for (Object *ob : wm_xr_direct_edit_objects(C)) {
      is_changed |= wm_xr_points_select_by(C, *ob, !deselect, [&](const float3 &co) {
        return math::distance(co, float3(tip)) < radius;
      });
    }
    return is_changed;
  }
  if (CTX_data_edit_object(C)) {
    return false;
  }
  Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  View3D *v3d = CTX_wm_view3d(C);
  BKE_view_layer_synced_ensure(*CTX_data_main(C), scene, view_layer);
  for (Base &base : *BKE_view_layer_object_bases_get(view_layer)) {
    if (!BASE_SELECTABLE(v3d, &base) || ((base.flag & BASE_SELECTED) != 0) == !deselect) {
      continue;
    }
    if (wm_xr_direct_object_contains(base.object, tip, radius) ||
        (!BKE_object_boundbox_eval_cached_get(base.object) &&
         len_v3v3(base.object->object_to_world().location(), tip) < radius))
    {
      ed::object::base_select(&base, deselect ? ed::object::BA_DESELECT : ed::object::BA_SELECT);
      is_changed = true;
    }
  }
  if (is_changed) {
    DEG_id_tag_update(&scene->id, ID_RECALC_SELECT);
    WM_event_add_notifier(C, NC_SCENE | ND_OB_SELECT, scene);
  }
  return is_changed;
}

/** The tools of #eXrMotionTool. */
static wmOperatorStatus wm_xr_hand_tool_modal_motion(bContext *C,
                                                     wmOperator *op,
                                                     wmXrSessionState *state,
                                                     const wmXrActionData *actiondata,
                                                     const short event_val)
{
  XrHandToolData *data = static_cast<XrHandToolData *>(op->customdata);
  if (state->tools.gesture_cancel) {
    state->tools.gesture_cancel = false;
    wm_xr_motion_cancel(C, data->motion);
    data->is_cancelled = true;
    wm_xr_tools_haptic(&CTX_wm_manager(C)->xr, state, data->user_path, XR_HAPTIC_SNAP);
  }
  if (!data->is_cancelled) {
    wm_xr_hand_tool_tip(state, CTX_wm_manager(C), actiondata, data->tip);
    wm_xr_motion_update(C, state, data->motion, data->tip, op->reports);
  }
  if (event_val != KM_RELEASE) {
    return OPERATOR_RUNNING_MODAL;
  }
  wm_xr_ui_panel_modifier_once_clear(state->ui_panel);
  bool use_undo = false;
  if (!data->is_cancelled) {
    if (wm_xr_motion_is_tap(data->motion)) {
      if (const wmXrController *controller = wm_xr_direct_controller_find(state, data->user_path))
      {
        XrHoverResult result;
        wm_xr_direct_hover_find(C, state, *controller, data->tool, false, XR_LOOKUP_EXACT, result);
        use_undo = wm_xr_direct_select(C, result, data->motion_toggle, true);
      }
    }
    else {
      use_undo = wm_xr_motion_finish(C, data->motion);
    }
  }
  wm_xr_hand_tool_exit(C, op);
  return use_undo ? OPERATOR_FINISHED : OPERATOR_CANCELLED;
}

static wmOperatorStatus wm_xr_hand_tool_modal(bContext *C, wmOperator *op, const wmEvent *event)
{
  if (!wm_xr_hand_tool_test_event(op, event)) {
    return OPERATOR_PASS_THROUGH;
  }
  const wmXrActionData *actiondata = static_cast<const wmXrActionData *>(event->customdata);
  XrHandToolData *data = static_cast<XrHandToolData *>(op->customdata);
  wmXrSessionState *state = wm_xr_direct_state_get(C);
  if (!state || !data) {
    wm_xr_hand_tool_exit(C, op);
    return OPERATOR_CANCELLED;
  }
  if (data->motion) {
    return wm_xr_hand_tool_modal_motion(C, op, state, actiondata, event->val);
  }
  wmXrController *controller = wm_xr_direct_controller_find(state, data->user_path);

  if (data->obedit && !data->is_cancelled &&
      (data->undo_step != wm_xr_tools_undo_step_get(C) ||
       !wm_xr_direct_edit_objects(C).contains(data->obedit) || !data->live.is_valid()))
  {
    /* Undo or another operator (e.g. in a window) changed the mesh or left edit mode. */
    data->is_cancelled = true;
  }
  if (state->tools.gesture_cancel) {
    state->tools.gesture_cancel = false;
    if (!data->is_cancelled) {
      wm_xr_hand_tool_restore(C, data);
      wm_xr_tools_haptic(&CTX_wm_manager(C)->xr, state, data->user_path, XR_HAPTIC_SNAP);
    }
  }
  if (event->val == KM_RELEASE) {
    wm_xr_ui_panel_modifier_once_clear(state->ui_panel);
  }
  if (data->is_cancelled) {
    if (event->val != KM_RELEASE) {
      return OPERATOR_RUNNING_MODAL;
    }
    wm_xr_hand_tool_exit(C, op);
    return OPERATOR_CANCELLED;
  }

  if (event->val == KM_RELEASE && data->mesh_tool) {
    const bool is_changed = data->mesh_tool->finish(C, data->input);
    if (!is_changed) {
      wm_xr_hand_tool_selection_restore(C, data);
    }
    const bool is_selection_changed = data->is_selection_changed;
    wm_xr_hand_tool_exit(C, op);
    return (is_changed || is_selection_changed) ? OPERATOR_FINISHED : OPERATOR_CANCELLED;
  }
  if (event->val == KM_RELEASE) {
    /* Catch up if the last input was skipped. */
    if (data->is_dirty) {
      wm_xr_hand_tool_apply(C, state, data);
    }
    /* Without a change no undo step, or else undo seems to do nothing. */
    const bool is_changed = data->is_selection_changed || data->is_mesh_changed ||
                            !data->pulls.is_empty();
    wm_xr_hand_tool_exit(C, op);
    return is_changed ? OPERATOR_FINISHED : OPERATOR_CANCELLED;
  }

  const float3 tip_prev = data->tip;
  wm_xr_hand_tool_tip(state, CTX_wm_manager(C), actiondata, data->tip);
  if (data->tip != tip_prev) {
    data->is_dirty = true;
  }
  const int modifier = wm_xr_ui_panel_modifier_for_hands(state->ui_panel);
  /* Stick: size or count. */
  switch (eXrHandTool(data->tool)) {
    case XR_HAND_TOOL_HAND:
      return OPERATOR_RUNNING_MODAL;
    case XR_HAND_TOOL_BRUSH: {
      /* Stick up/down: brush size. */
      if (controller && fabsf(controller->stick[1]) > 0.3f) {
        float &radius = state->tools.brush_radius;
        if (radius <= 0.0f) {
          radius = direct_brush_radius_default;
        }
        radius = clamp_f(radius * (1.0f + controller->stick[1] * 0.03f),
                         direct_brush_radius_min,
                         direct_brush_radius_max);
      }
      data->is_selection_changed |= wm_xr_hand_tool_brush(
          C, state, data->tip, (modifier & KM_CTRL) != 0);
      return OPERATOR_RUNNING_MODAL;
    }
    case XR_HAND_TOOL_CHISEL:
    case XR_HAND_TOOL_PLANE: {
      const int count_prev = data->count;
      wm_xr_hand_tool_stick_count(
          controller, data, 1, (data->tool == XR_HAND_TOOL_CHISEL) ? 32 : 16);
      if (data->count != count_prev) {
        data->is_dirty = true;
      }
      break;
    }
    case XR_HAND_TOOL_SPIN: {
      const int count_prev = data->count;
      wm_xr_hand_tool_stick_count(controller, data, 1, 64);
      if (data->count != count_prev) {
        data->is_dirty = true;
      }
      break;
    }
    case XR_HAND_TOOL_PULL:
    case XR_HAND_TOOL_STAMP:
    case XR_HAND_TOOL_MESH_SLIDE:
    case XR_HAND_TOOL_SHRINK_FATTEN:
    case XR_HAND_TOOL_BISECT:
    case XR_HAND_TOOL_RIP:
    case XR_HAND_TOOL_KNIFE:
      break;
  }
  if (data->mesh_tool) {
    const float4x4 aim_prev = data->input.aim;
    wm_xr_hand_tool_input_update(C, state, actiondata, data);
    data->mesh_tool->track(C, data->input);
    /* Also turning the hand changes the result. */
    data->is_dirty |= data->input.aim != aim_prev;
  }
  if (data->is_dirty && data->rate.is_due()) {
    wm_xr_hand_tool_apply(C, state, data);
  }
  return OPERATOR_RUNNING_MODAL;
}

static wmOperatorStatus wm_xr_hand_tool_exec(bContext * /*C*/, wmOperator * /*op*/)
{
  /* Needs the controller pose of an XR action event. */
  return OPERATOR_CANCELLED;
}

static void wm_xr_hand_tool_cancel(bContext *C, wmOperator *op)
{
  /* Ended from outside, e.g. a file is loaded or the session stops: don't leave a half finished
   * change without an undo step. */
  XrHandToolData *data = static_cast<XrHandToolData *>(op->customdata);
  if (data && data->obedit && !data->is_cancelled &&
      data->undo_step == wm_xr_tools_undo_step_get(C) && CTX_data_view_layer(C) &&
      wm_xr_direct_edit_objects(C).contains(data->obedit))
  {
    wm_xr_hand_tool_restore(C, data);
  }
  if (data && data->motion && CTX_data_scene(C) && CTX_data_view_layer(C)) {
    wm_xr_motion_cancel(C, data->motion);
  }
  wm_xr_hand_tool_exit(C, op);
}

static bool wm_xr_hand_tool_poll(bContext *C)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  return WM_xr_session_is_ready(&wm->xr);
}

static void WM_OT_xr_hand_tool(wmOperatorType *ot)
{
  ot->name = "XR Hand Tool";
  ot->idname = ot_idname_hand_tool;
  ot->description =
      "Use the tool held in the VR controller: select by pointing or touching, paint a "
      "selection or change the mesh, e.g. cut loops, extrude, bevel, inset, slide or bisect";

  ot->invoke = wm_xr_hand_tool_invoke;
  ot->exec = wm_xr_hand_tool_exec;
  ot->modal = wm_xr_hand_tool_modal;
  ot->cancel = wm_xr_hand_tool_cancel;
  ot->poll = wm_xr_hand_tool_poll;

  ot->flag = OPTYPE_UNDO;
}

void wm_xr_direct_operatortypes_register()
{
  WM_operatortype_append(WM_OT_xr_hand_tool);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Drawing: Hover, Handles, Previews and Tool Models
 * \{ */

struct XrLineBatch {
  uint pos;
  uint col;
};

static XrLineBatch wm_xr_direct_lines_begin(const float width)
{
  XrLineBatch batch;
  GPUVertFormat *format = immVertexFormat();
  batch.pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32_32);
  batch.col = GPU_vertformat_attr_add(format, "color", gpu::VertAttrType::SFLOAT_32_32_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_POLYLINE_FLAT_COLOR);
  float viewport[4];
  GPU_viewport_size_get_f(viewport);
  immUniform2fv("viewportSize", &viewport[2]);
  immUniform1f("lineWidth", width * U.pixelsize);
  return batch;
}

/** One segment from \a a to \a b in \a color (immediate mode, between begin and end). */
static void wm_xr_direct_line(const XrLineBatch &batch,
                              const float a[3],
                              const float b[3],
                              const float color[4])
{
  immBegin(GPU_PRIM_LINES, 2);
  immAttr4fv(batch.col, color);
  immVertex3fv(batch.pos, a);
  immAttr4fv(batch.col, color);
  immVertex3fv(batch.pos, b);
  immEnd();
}

/** Circle around \a center in the plane of \a ax_u and \a ax_v. */
static void wm_xr_direct_circle(const XrLineBatch &batch,
                                const float center[3],
                                const float ax_u[3],
                                const float ax_v[3],
                                const float radius,
                                const float color[4],
                                const int segments = 32)
{
  immBegin(GPU_PRIM_LINES, segments * 2);
  for (int i = 0; i < segments; i++) {
    for (int k = 0; k < 2; k++) {
      const float angle = float(i + k) / float(segments) * 2.0f * float(M_PI);
      float co[3];
      copy_v3_v3(co, center);
      madd_v3_v3fl(co, ax_u, cosf(angle) * radius);
      madd_v3_v3fl(co, ax_v, sinf(angle) * radius);
      immAttr4fv(batch.col, color);
      immVertex3fv(batch.pos, co);
    }
  }
  immEnd();
}

/** Wire box with \a size around \a center, along the axes \a axes. */
static void wm_xr_direct_box(const XrLineBatch &batch,
                             const float center[3],
                             const float axes[3][3],
                             const float size[3],
                             const float color[4])
{
  float corners[8][3];
  for (int i = 0; i < 8; i++) {
    copy_v3_v3(corners[i], center);
    for (int axis = 0; axis < 3; axis++) {
      madd_v3_v3fl(corners[i], axes[axis], ((i >> axis) & 1) ? size[axis] : -size[axis]);
    }
  }
  for (int i = 0; i < 8; i++) {
    for (int bit = 1; bit < 8; bit <<= 1) {
      if ((i & bit) == 0) {
        wm_xr_direct_line(batch, corners[i], corners[i | bit], color);
      }
    }
  }
}

static void wm_xr_direct_hover_draw(const XrLineBatch &batch, const wmXrHover &hover)
{
  if (hover.type == XR_HOVER_NONE || hover.type == XR_HOVER_HANDLE || hover.points_len < 2) {
    return;
  }
  const float *color = hover.is_selected ? wmXrUiPanelState::hover_color :
                                           wmXrUiPanelState::accent_color;
  if (hover.points_are_segments) {
    for (int i = 0; i + 1 < hover.points_len; i += 2) {
      wm_xr_direct_line(batch, hover.points[i], hover.points[i + 1], color);
    }
  }
  else {
    for (int i = 0; i < hover.points_len; i++) {
      wm_xr_direct_line(batch, hover.points[i], hover.points[(i + 1) % hover.points_len], color);
    }
  }
}

static void wm_xr_direct_handles_draw(const XrLineBatch &batch, const wmXrSessionState *state)
{
  const wmXrDirectHandles &handles = state->tools.handles;
  if (!handles.visible) {
    return;
  }
  int hovered = -1;
  for (const wmXrController &controller : state->controllers) {
    if (controller.hover.type == XR_HOVER_HANDLE) {
      hovered = controller.hover.handle;
    }
  }
  /* Blender's axis colors, the hovered handle in orange. */
  const float axis_colors[3][4] = {
      {1.0f, 0.2f, 0.32f, 0.9f}, {0.55f, 0.86f, 0.0f, 0.9f}, {0.16f, 0.56f, 1.0f, 0.9f}};
  const float size = handles.size;
  for (int axis = 0; axis < 3; axis++) {
    const float *ax = handles.axes[axis];
    const float *ax_u = handles.axes[(axis + 1) % 3];
    const float *ax_v = handles.axes[(axis + 2) % 3];
    auto color = [&](const int type) -> const float * {
      return (hovered == type * 3 + axis) ? wmXrUiPanelState::hover_color : axis_colors[axis];
    };
    /* Move: arrow with a small cross as head. */
    float tip[3];
    madd_v3_v3v3fl(tip, handles.center, ax, handles.dist_move[axis]);
    wm_xr_direct_line(batch, handles.center, tip, color(XR_HANDLE_MOVE));
    for (const float *side : {ax_u, ax_v}) {
      for (const float sign : {-1.0f, 1.0f}) {
        float back[3];
        madd_v3_v3v3fl(back, tip, ax, -size * 0.15f);
        madd_v3_v3fl(back, side, sign * size * 0.06f);
        wm_xr_direct_line(batch, tip, back, color(XR_HANDLE_MOVE));
      }
    }
    /* Rotate: ring around the axis. */
    wm_xr_direct_circle(
        batch, handles.center, ax_u, ax_v, handles.radius_rotate[axis], color(XR_HANDLE_ROTATE));
    /* Scale: small cube on the axis. */
    float cube_center[3];
    madd_v3_v3v3fl(cube_center, handles.center, ax, handles.dist_scale[axis]);
    const float cube_size[3] = {size * 0.04f, size * 0.04f, size * 0.04f};
    wm_xr_direct_box(batch, cube_center, handles.axes, cube_size, color(XR_HANDLE_SCALE));
  }
}

/** The plane of the bisect tool, with arrows at the side that is removed. */
static void wm_xr_direct_bisect_draw(const bContext *C,
                                     const XrLineBatch &batch,
                                     const wmXrSessionState *state,
                                     const wmXrController &controller,
                                     const float scale)
{
  float forward[3], up[3], right[3];
  wm_xr_direct_aim_axes(controller, forward, up, right);
  const bool use_magnet = (wm_xr_ui_panel_modifier_for_hands(state->ui_panel) & KM_SHIFT) == 0;
  const float3 normal = wm_xr_mesh_tool_bisect_normal(C, float3(right), use_magnet);
  const float3 v = math::normalize(math::cross(normal, float3(forward)));
  const float3 u = math::cross(v, normal);
  const float3 tip = float3(controller.tip);
  const float size = direct_bisect_size * scale;
  const float *orange = wmXrUiPanelState::accent_color;
  const float faint[4] = {UNPACK3(orange), 0.35f};

  constexpr int lines = 4;
  for (int i = -lines; i <= lines; i++) {
    const float offset = size * float(i) / float(lines);
    const float *color = (abs(i) == lines || i == 0) ? orange : faint;
    wm_xr_direct_line(batch, tip + u * offset - v * size, tip + u * offset + v * size, color);
    wm_xr_direct_line(batch, tip + v * offset - u * size, tip + v * offset + u * size, color);
  }
  if (state->tools.bisect_clear) {
    const float *red = wmXrUiPanelState::hover_color;
    for (const float side_u : {-1.0f, 1.0f}) {
      for (const float side_v : {-1.0f, 1.0f}) {
        const float3 corner = tip + u * (size * side_u) + v * (size * side_v);
        const float3 end = corner + normal * (size * 0.4f);
        wm_xr_direct_line(batch, corner, end, red);
        wm_xr_direct_line(batch, end, end - normal * (size * 0.1f) + u * (size * 0.06f), red);
        wm_xr_direct_line(batch, end, end - normal * (size * 0.1f) - u * (size * 0.06f), red);
      }
    }
  }
}

/** Simple line models of the tools, at the aim pose, the working end at the tip. */
static void wm_xr_direct_tool_draw(const bContext *C,
                                   const XrLineBatch &batch,
                                   const wmXrSessionState *state,
                                   const wmXrController &controller,
                                   const int tool,
                                   const float scale)
{
  float forward[3], up[3], right[3];
  wm_xr_direct_aim_axes(controller, forward, up, right);
  const float *origin = controller.aim_mat[3];
  const float *tip = controller.tip;
  const float len = direct_tool_length * scale;
  const float grey[4] = {0.8f, 0.8f, 0.82f, 0.9f};
  const float *orange = wmXrUiPanelState::accent_color;

  /* The tip shows how far touching reaches. */
  const float touch = direct_touch_radius * scale;
  if (tool == XR_MOTION_TOOL_DRAW) {
    /* A pen. */
    const float w = len * 0.06f;
    float back[3];
    madd_v3_v3v3fl(back, tip, forward, -len * 0.25f);
    for (const float *side : {right, up}) {
      for (const float sign : {-1.0f, 1.0f}) {
        float a[3], b[3];
        madd_v3_v3v3fl(a, origin, side, sign * w);
        madd_v3_v3v3fl(b, back, side, sign * w);
        wm_xr_direct_line(batch, a, b, grey);
        wm_xr_direct_line(batch, b, tip, orange);
      }
    }
    return;
  }
  if (wm_xr_motion_tool_is(tool)) {
    /* An arrow to both sides. */
    wm_xr_direct_line(batch, origin, tip, grey);
    for (const float sign : {-1.0f, 1.0f}) {
      float end[3];
      madd_v3_v3v3fl(end, tip, right, sign * len * 0.4f);
      wm_xr_direct_line(batch, tip, end, orange);
      for (const float sign_up : {-1.0f, 1.0f}) {
        float barb[3];
        madd_v3_v3v3fl(barb, end, right, -sign * len * 0.12f);
        madd_v3_v3fl(barb, up, sign_up * len * 0.1f);
        wm_xr_direct_line(batch, end, barb, orange);
      }
    }
    return;
  }
  switch (eXrHandTool(tool)) {
    case XR_HAND_TOOL_HAND: {
      const float faint[4] = {UNPACK3(orange), 0.5f};
      wm_xr_direct_circle(batch, tip, right, up, touch * 0.3f, faint, 16);
      break;
    }
    case XR_HAND_TOOL_BRUSH: {
      const float radius = (state->tools.brush_radius > 0.0f ? state->tools.brush_radius :
                                                               direct_brush_radius_default) *
                           scale;
      wm_xr_direct_line(batch, origin, tip, grey);
      wm_xr_direct_circle(batch, tip, right, up, radius, orange, 24);
      wm_xr_direct_circle(batch, tip, right, forward, radius, orange, 24);
      wm_xr_direct_circle(batch, tip, up, forward, radius, orange, 24);
      break;
    }
    case XR_HAND_TOOL_CHISEL: {
      /* Flat blade: wide at the handle, a sharp edge at the tip. */
      const float w = len * 0.18f;
      float a[3], b[3], c[3], d[3];
      madd_v3_v3v3fl(a, origin, right, -w * 0.6f);
      madd_v3_v3v3fl(b, origin, right, w * 0.6f);
      madd_v3_v3v3fl(c, tip, right, w);
      madd_v3_v3v3fl(d, tip, right, -w);
      wm_xr_direct_line(batch, a, b, grey);
      wm_xr_direct_line(batch, b, c, grey);
      wm_xr_direct_line(batch, a, d, grey);
      wm_xr_direct_line(batch, c, d, orange);
      break;
    }
    case XR_HAND_TOOL_PULL: {
      /* Shaft with a hook at the tip. */
      wm_xr_direct_line(batch, origin, tip, grey);
      float hook[3], hook_end[3];
      madd_v3_v3v3fl(hook, tip, up, len * 0.15f);
      madd_v3_v3v3fl(hook_end, hook, forward, -len * 0.15f);
      wm_xr_direct_line(batch, tip, hook, orange);
      wm_xr_direct_line(batch, hook, hook_end, orange);
      break;
    }
    case XR_HAND_TOOL_PLANE: {
      /* Block with the blade at the bottom of the tip. */
      float axes[3][3], center[3];
      copy_v3_v3(axes[0], right);
      copy_v3_v3(axes[1], up);
      copy_v3_v3(axes[2], forward);
      mid_v3_v3v3(center, origin, tip);
      const float size[3] = {len * 0.15f, len * 0.08f, len * 0.5f};
      wm_xr_direct_box(batch, center, axes, size, grey);
      float a[3], b[3];
      madd_v3_v3v3fl(a, tip, right, -size[0]);
      madd_v3_v3v3fl(b, tip, right, size[0]);
      madd_v3_v3fl(a, up, -size[1]);
      madd_v3_v3fl(b, up, -size[1]);
      wm_xr_direct_line(batch, a, b, orange);
      break;
    }
    case XR_HAND_TOOL_STAMP: {
      /* Handle with a disc at the tip, facing forward. */
      wm_xr_direct_line(batch, origin, tip, grey);
      wm_xr_direct_circle(batch, tip, right, up, len * 0.25f, orange, 24);
      break;
    }
    case XR_HAND_TOOL_MESH_SLIDE: {
      /* Shaft with a rail across the tip. */
      wm_xr_direct_line(batch, origin, tip, grey);
      float a[3], b[3];
      madd_v3_v3v3fl(a, tip, right, -len * 0.3f);
      madd_v3_v3v3fl(b, tip, right, len * 0.3f);
      wm_xr_direct_line(batch, a, b, orange);
      for (const float sign : {-1.0f, 1.0f}) {
        /* Arrow heads. */
        const float *end = (sign < 0.0f) ? a : b;
        for (const float side : {-1.0f, 1.0f}) {
          float c[3];
          madd_v3_v3v3fl(c, end, right, -sign * len * 0.1f);
          madd_v3_v3fl(c, up, side * len * 0.07f);
          wm_xr_direct_line(batch, end, c, orange);
        }
      }
      break;
    }
    case XR_HAND_TOOL_SHRINK_FATTEN: {
      /* Two rings of different size. */
      wm_xr_direct_line(batch, origin, tip, grey);
      wm_xr_direct_circle(batch, tip, right, up, len * 0.12f, orange, 24);
      wm_xr_direct_circle(batch, tip, right, up, len * 0.28f, grey, 24);
      break;
    }
    case XR_HAND_TOOL_BISECT: {
      wm_xr_direct_line(batch, origin, tip, grey);
      if (state->tools.ctx_mode == CTX_MODE_EDIT_MESH) {
        wm_xr_direct_bisect_draw(C, batch, state, controller, scale);
      }
      break;
    }
    case XR_HAND_TOOL_SPIN: {
      /* Shaft with a ring around the axis and a mark that turns with the hand. */
      wm_xr_direct_line(batch, origin, tip, grey);
      wm_xr_direct_circle(batch, tip, right, up, len * 0.3f, orange, 24);
      float a[3];
      madd_v3_v3v3fl(a, tip, up, len * 0.3f);
      wm_xr_direct_line(batch, tip, a, orange);
      break;
    }
    case XR_HAND_TOOL_RIP: {
      /* Fork. */
      wm_xr_direct_line(batch, origin, tip, grey);
      for (const float side : {-1.0f, 1.0f}) {
        float a[3];
        madd_v3_v3v3fl(a, tip, right, side * len * 0.15f);
        madd_v3_v3fl(a, forward, len * 0.15f);
        wm_xr_direct_line(batch, tip, a, orange);
      }
      break;
    }
    case XR_HAND_TOOL_KNIFE: {
      /* Blade with the point at the tip. */
      float a[3], b[3], c[3];
      mid_v3_v3v3(a, origin, tip);
      madd_v3_v3v3fl(b, a, up, len * 0.1f);
      madd_v3_v3v3fl(c, a, up, -len * 0.05f);
      wm_xr_direct_line(batch, origin, a, grey);
      wm_xr_direct_line(batch, b, c, grey);
      wm_xr_direct_line(batch, b, tip, grey);
      wm_xr_direct_line(batch, c, tip, orange);
      break;
    }
  }
}

/** Geometry snapping of a running grab: a cross at the target and a line from the moved point. */
static void wm_xr_direct_snap_draw(const XrLineBatch &batch,
                                   const wmXrToolsState &tools,
                                   const float scale)
{
  if (!tools.snap_point_visible) {
    return;
  }
  const float *color = wmXrUiPanelState::hover_color;
  const float size = 0.02f * scale;
  for (int axis = 0; axis < 3; axis++) {
    float a[3], b[3];
    copy_v3_v3(a, tools.snap_point_target);
    copy_v3_v3(b, tools.snap_point_target);
    a[axis] -= size;
    b[axis] += size;
    wm_xr_direct_line(batch, a, b, color);
  }
  wm_xr_direct_line(batch, tools.snap_point_source, tools.snap_point_target, color);
}

/** Proportional editing of a running grab: the sphere that moves along. */
static void wm_xr_direct_proportional_draw(const XrLineBatch &batch, const wmXrToolsState &tools)
{
  if (!tools.proportional_visible) {
    return;
  }
  const float color[4] = {0.8f, 0.8f, 0.8f, 0.6f};
  const float axes[3][3] = {{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}};
  for (int axis = 0; axis < 3; axis++) {
    wm_xr_direct_circle(batch,
                        tools.proportional_center,
                        axes[(axis + 1) % 3],
                        axes[(axis + 2) % 3],
                        tools.proportional_size,
                        color,
                        64);
  }
}

/** The 3D cursor: a dashed circle facing the viewer and lines along its axes, like the desktop. */
static void wm_xr_direct_cursor_draw(const bContext *C,
                                     const XrLineBatch &batch,
                                     const wmXrSessionState *state,
                                     const float scale)
{
  if (!wm_xr_direct_cursor_is_shown(state->tools)) {
    return;
  }
  bool is_hovered = false;
  for (const wmXrController &controller : state->controllers) {
    is_hovered |= controller.hover.type == XR_HOVER_CURSOR;
  }
  const View3DCursor &cursor = CTX_data_scene(C)->cursor;
  const float3 center(cursor.location);
  float size = 0.025f * scale;
  float3 view = float3(0.0f, 0.0f, 1.0f);
  if (state->is_view_data_set) {
    const float distance = len_v3v3(state->viewer_pose.position, center);
    size *= max_ff(1.0f, distance / (direct_handle_distance * scale));
    view = math::normalize(float3(state->viewer_pose.position) - center);
    if (math::is_zero(view)) {
      view = float3(0.0f, 0.0f, 1.0f);
    }
  }
  float3 ax_u, ax_v;
  ortho_basis_v3v3_v3(ax_u, ax_v, view);
  const float white[4] = {1.0f, 1.0f, 1.0f, 0.9f};
  const float red[4] = {1.0f, 0.2f, 0.2f, 0.9f};
  constexpr int segments = 16;
  auto circle_co = [&](const int i) {
    const float angle = float(i) / float(segments) * 2.0f * float(M_PI);
    return center + (ax_u * cosf(angle) + ax_v * sinf(angle)) * size;
  };
  for (int i = 0; i < segments; i++) {
    wm_xr_direct_line(batch,
                      circle_co(i),
                      circle_co(i + 1),
                      is_hovered ? wmXrUiPanelState::hover_color : ((i & 1) ? red : white));
  }
  const float3x3 axes = cursor.matrix<float3x3>();
  for (int axis = 0; axis < 3; axis++) {
    const float3 dir = math::normalize(axes[axis]);
    for (const float sign : {-1.0f, 1.0f}) {
      wm_xr_direct_line(batch,
                        center + dir * sign * size * 0.6f,
                        center + dir * sign * size * 1.8f,
                        is_hovered ? wmXrUiPanelState::hover_color : white);
    }
  }
}

void wm_xr_direct_draw(const bContext *C, wmXrSessionState *state)
{
  const wmXrToolsState &tools = state->tools;
  const float scale = wm_xr_direct_scale(CTX_wm_manager(C), state);

  GPU_depth_test(GPU_DEPTH_NONE);
  GPU_blend(GPU_BLEND_ALPHA);

  const XrLineBatch batch = wm_xr_direct_lines_begin(3.0f);
  wm_xr_direct_cursor_draw(C, batch, state, scale);
  wm_xr_direct_snap_draw(batch, tools, scale);
  wm_xr_direct_proportional_draw(batch, tools);
  for (const wmXrController &controller : state->controllers) {
    wm_xr_direct_hover_draw(batch, controller.hover);
  }
  wm_xr_direct_handles_draw(batch, state);
  for (const int hand : IndexRange(2)) {
    const Span<float3> stroke = wm_xr_motion_stroke(state, hand);
    for (const int64_t i : stroke.index_range().drop_front(1)) {
      wm_xr_direct_line(batch, stroke[i - 1], stroke[i], wmXrUiPanelState::accent_color);
    }
  }
  const bool use_blender_tool = wm_xr_tools_trigger_uses_blender(state);
  for (const wmXrController &controller : state->controllers) {
    if (!controller.grip_active || !controller.aim_active || use_blender_tool) {
      continue;
    }
    wm_xr_direct_tool_draw(C,
                           batch,
                           state,
                           controller,
                           wm_xr_direct_hand_tool_get(state, controller.subaction_path),
                           scale);
  }
  for (const XrMeshTool *mesh_tool : tools.mesh_tool) {
    if (mesh_tool) {
      const float grey[4] = {0.8f, 0.8f, 0.82f, 0.9f};
      mesh_tool->draw([&](const float3 &a, const float3 &b, const bool is_accent) {
        wm_xr_direct_line(batch, a, b, is_accent ? wmXrUiPanelState::accent_color : grey);
      });
    }
  }
  immUnbindProgram();

  GPU_blend(GPU_BLEND_NONE);
}

/** \} */

}  // namespace blender
