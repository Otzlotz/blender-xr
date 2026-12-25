/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Gizmos (experimental)
 *
 * Blender's own gizmos of the active object (size of a light, focal length of a camera, strength
 * of a force field, gizmos of geometry nodes, ...) for the empty hand.
 *
 * They are the gizmos of the VR Tool View (see `wm_xr_tool_window.cc`). While the active object
 * has such gizmos, the view of the window follows a hand even if the trigger doesn't use the tools
 * of Blender. The gizmo in the center of the view is highlighted by the window like on the
 * desktop. With it under the ray, the trigger is a click in the window, which starts the drag.
 * Otherwise the trigger stays with the tools in the hands.
 */

#include <algorithm>
#include <cfloat>

#include "BLI_listbase.hh"
#include "BLI_math_base_safe.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_rotation_c.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_string.hh"
#include "BLI_string_utf8.hh"

#include "BKE_armature.hh"
#include "BKE_context.hh"
#include "BKE_main.hh"
#include "BKE_node_runtime.hh"
#include "BKE_object.hh"
#include "BKE_unit.hh"

#include "BLT_translation.hh"

#include "DNA_armature_types.h"
#include "DNA_modifier_types.h"
#include "DNA_object_force_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_userdef_types.h"

#include "NOD_geometry_nodes_gizmos.hh"

#include "RNA_access.hh"

#include "WM_api.hh"
#include "WM_gizmo_api.hh"
#include "WM_gizmo_types.hh"
#include "WM_types.hh"

#include "wm_gizmo_wmapi.hh"
#include "wm_xr.hh"
#include "wm_xr_intern.hh"

namespace blender {

/** The gizmo groups for the empty hand. Not the ones of tools, navigation and VR landmarks. */
static constexpr const char *gizmo_groups[] = {
    "VIEW3D_GGT_light_spot",
    "VIEW3D_GGT_light_point",
    "VIEW3D_GGT_light_area",
    "VIEW3D_GGT_light_target",
    "VIEW3D_GGT_camera",
    "VIEW3D_GGT_force_field",
    "VIEW3D_GGT_empty_image",
    "VIEW3D_GGT_armature_spline",
    "VIEW3D_GGT_geometry_nodes",
};

/**
 * Radii (pixels of the tool view, before the UI scale) around the ray in which gizmos are found,
 * the first ones that find something are used. The hand is less steady than a mouse, so there is a
 * larger one than on the desktop.
 */
static constexpr float gizmo_radii[] = {3.0f, 10.0f, 24.0f};
/** The other hand has to point this much closer at a gizmo to take over. */
static constexpr float gizmo_hand_switch_factor = 0.7f;
/** Updates in which the cursor is moved even if the hand doesn't, until gizmos are highlighted. */
static constexpr int gizmo_settle_updates = 12;

/* -------------------------------------------------------------------- */
/** \name Which Objects Have Gizmos
 * \{ */

static bool wm_xr_gizmos_nodes_poll(const Object &ob)
{
  for (const ModifierData &md : ob.modifiers) {
    if (md.type != eModifierType_Nodes || !(md.mode & eModifierMode_Realtime)) {
      continue;
    }
    const bNodeTree *tree = reinterpret_cast<const NodesModifierData &>(md).node_group;
    if (tree && tree->runtime->gizmo_propagation &&
        !tree->runtime->gizmo_propagation->gizmo_nodes.is_empty())
    {
      return true;
    }
  }
  return false;
}

/** Whether the active object has gizmos. Cheap: the gizmo groups themselves decide in detail. */
static bool wm_xr_gizmos_object_poll(const bContext *C)
{
  const Object *ob = CTX_data_active_object(C);
  if (!ob) {
    return false;
  }
  if (ob->mode == OB_MODE_POSE) {
    if (ob->type != OB_ARMATURE ||
        id_cast<const bArmature *>(ob->data)->drawtype != ARM_DRAW_TYPE_B_BONE)
    {
      return false;
    }
    const bPoseChannel *pchan = CTX_data_active_pose_bone(C);
    return pchan && pchan->bone_get(*ob) && pchan->bone_get(*ob)->segments > 1;
  }
  if (ob->mode == OB_MODE_EDIT) {
    return wm_xr_gizmos_nodes_poll(*ob);
  }
  if (ob->mode != OB_MODE_OBJECT || (ob->base_flag & BASE_SELECTED) == 0) {
    return false;
  }
  if (ELEM(ob->type, OB_LAMP, OB_CAMERA)) {
    return true;
  }
  if (ob->type == OB_EMPTY && ob->empty_drawtype == OB_EMPTY_IMAGE) {
    return true;
  }
  return (ob->pd && ob->pd->forcefield != PFIELD_NULL) || wm_xr_gizmos_nodes_poll(*ob);
}

bool wm_xr_gizmos_poll(const bContext *C, const wmXrSessionState *state)
{
  const wmXrToolsState &tools = state->tools;
  if (wm_xr_tools_trigger_uses_blender(state) || tools.teleport_next ||
      wm_xr_tools_gesture_running(state) || state->ui_panel.radial.is_visible)
  {
    return false;
  }
  if (wm_xr_ui_panel_modifier_for_hands(state->ui_panel) & KM_SHIFT) {
    /* In the way of adding more to the selection. */
    return false;
  }
  return wm_xr_gizmos_object_poll(C);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Finding Gizmos
 * \{ */

static bool wm_xr_gizmos_group_is_used(const wmGizmoGroup &gzgroup)
{
  for (const char *idname : gizmo_groups) {
    if (STREQ(gzgroup.type->idname, idname)) {
      return true;
    }
  }
  return false;
}

/** The gizmo that is highlighted in the window, null if it is none for the empty hand. */
static wmGizmo *wm_xr_gizmos_highlight_get(wmGizmoMap *gzmap)
{
  wmGizmo *gz = gzmap ? wm_gizmomap_highlight_get(gzmap) : nullptr;
  if (!gz || !gz->parent_gzgroup || !wm_xr_gizmos_group_is_used(*gz->parent_gzgroup)) {
    return nullptr;
  }
  return gz;
}

/** Distance along the aim ray of \a controller to \a gz (world space). */
static float wm_xr_gizmos_ray_distance(const wmXrController &controller,
                                       const wmGizmo *gz,
                                       float *r_angle_cos = nullptr)
{
  float mat[4][4];
  WM_gizmo_calc_matrix_final(gz, mat);
  float dir[3], rel[3];
  negate_v3_v3(dir, controller.aim_mat[2]);
  normalize_v3(dir);
  sub_v3_v3v3(rel, mat[3], controller.aim_mat[3]);
  const float distance = dot_v3v3(rel, dir);
  if (r_angle_cos) {
    const float len = len_v3(rel);
    *r_angle_cos = len > 1e-8f ? distance / len : 1.0f;
  }
  return distance;
}

/** Angle between the ray of \a controller and the closest gizmo. */
static float wm_xr_gizmos_controller_angle(const wmXrController &controller,
                                           const wmGizmoMap *gzmap)
{
  float best_cos = -1.0f;
  const ListBaseT<wmGizmoGroup> *groups = WM_gizmomap_group_list(const_cast<wmGizmoMap *>(gzmap));
  for (const wmGizmoGroup &gzgroup : *groups) {
    if (!wm_xr_gizmos_group_is_used(gzgroup) || !(gzgroup.init_flag & WM_GIZMOGROUP_INIT_SETUP)) {
      continue;
    }
    for (const wmGizmo &gz : gzgroup.gizmos) {
      if (gz.flag & (WM_GIZMO_HIDDEN | WM_GIZMO_HIDDEN_SELECT)) {
        continue;
      }
      float angle_cos;
      wm_xr_gizmos_ray_distance(controller, &gz, &angle_cos);
      best_cos = max_ff(best_cos, angle_cos);
    }
  }
  return safe_acosf(best_cos);
}

wmXrController *wm_xr_gizmos_controller_find(wmXrSessionState *state, const wmGizmoMap *gzmap)
{
  const wmXrGizmosState &gizmos = state->tool_window.gizmos;
  wmXrController *result = nullptr;
  float best = FLT_MAX;
  for (wmXrController &controller : state->controllers) {
    if (!controller.aim_active || controller.ui_panel_hit || controller.gesture_action ||
        !wm_xr_direct_hand_is_empty(state, controller.subaction_path))
    {
      continue;
    }
    float angle = gzmap ? wm_xr_gizmos_controller_angle(controller, gzmap) : 0.0f;
    if (STREQ(controller.subaction_path, gizmos.path)) {
      angle *= gizmo_hand_switch_factor;
    }
    /* The right hand if there is no difference. */
    if (angle < best || (angle == best && STREQ(controller.subaction_path, "/user/hand/right"))) {
      best = angle;
      result = &controller;
    }
  }
  return result;
}

int wm_xr_gizmos_select_radius(const wmWindowManager *wm, const wmWindow *win)
{
  if (!wm->xr.runtime) {
    return 0;
  }
  const wmXrToolWindowState &tw = wm->xr.runtime->session_state.tool_window;
  if (!win || tw.win != win || !tw.gizmos.is_active) {
    return 0;
  }
  return int(gizmo_radii[ARRAY_SIZE(gizmo_radii) - 1] * UI_SCALE_FAC);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Value of a Gizmo
 * \{ */

static std::string wm_xr_gizmos_value_text(const Scene *scene,
                                           PointerRNA &ptr,
                                           PropertyRNA *prop,
                                           const int index)
{
  if (RNA_property_type(prop) != PROP_FLOAT) {
    return "";
  }
  const float value = RNA_property_array_check(prop) ?
                          RNA_property_float_get_index(&ptr, prop, max_ii(index, 0)) :
                          RNA_property_float_get(&ptr, prop);
  char text[64];
  const int unit = RNA_SUBTYPE_UNIT_VALUE(RNA_property_subtype(prop));
  if (unit != 0) {
    BKE_unit_value_as_string_scaled(text, value, 3, unit, scene->unit, false, false);
  }
  else {
    SNPRINTF(text, "%.3f", value);
  }
  return std::string(RNA_property_ui_name(prop, &ptr)) + ": " + text;
}

/** What \a gz changes and the current value, e.g. "Spot Size: 45°". */
static std::string wm_xr_gizmos_text(const Scene *scene, wmGizmo *gz)
{
  std::string text;
  auto prop_add = [&](PointerRNA &ptr, PropertyRNA *prop, const int index) {
    const std::string value = wm_xr_gizmos_value_text(scene, ptr, prop, index);
    if (!value.empty()) {
      text += (text.empty() ? "" : "  ") + value;
    }
  };
  for (wmGizmoProperty &gz_prop : gz->target_properties) {
    if (!WM_gizmo_target_property_is_valid(&gz_prop)) {
      continue;
    }
    if (gz_prop.prop) {
      prop_add(gz_prop.ptr, gz_prop.prop, gz_prop.index);
    }
    else if (gz_prop.custom_func.foreach_rna_prop_fn) {
      gz_prop.custom_func.foreach_rna_prop_fn(&gz_prop, prop_add);
    }
    else if ((gz->state & WM_GIZMO_STATE_MODAL) && gz_prop.type->data_type == PROP_FLOAT &&
             gz_prop.type->array_length == 1)
    {
      /* Geometry nodes: the gizmo only knows by how much it changes the value. */
      char value[64];
      const bool is_angle = STREQ(gz->type->idname, "GIZMO_GT_dial_3d");
      BKE_unit_value_as_string_scaled(value,
                                      WM_gizmo_target_property_float_get(gz, &gz_prop),
                                      3,
                                      is_angle ? B_UNIT_ROTATION : B_UNIT_LENGTH,
                                      scene->unit,
                                      false,
                                      false);
      text += (text.empty() ? "" : "  ") + std::string(IFACE_("Change")) + ": " + value;
    }
  }
  return text;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Update
 * \{ */

/** Angle (radians) of a radius in pixels in the center of the tool view. */
static float wm_xr_gizmos_pixels_to_angle(const ARegion *region, const float pixels)
{
  const RegionView3D *rv3d = static_cast<const RegionView3D *>(region->regiondata);
  return pixels * UI_SCALE_FAC * 2.0f / (max_ff(rv3d->winmat[0][0], 1e-4f) * float(region->winx));
}

/**
 * Whether the trigger is for the highlighted gizmo rather than for what the hand tools found under
 * the same ray.
 */
static bool wm_xr_gizmos_wins(const wmXrController &controller,
                              const ARegion *region,
                              const float distance,
                              const float radius)
{
  const wmXrHover &hover = controller.hover;
  if (hover.type == XR_HOVER_NONE) {
    return true;
  }
  if (hover.by_touch) {
    /* The hand is at it, a gizmo in the direction of the ray is not meant. */
    return false;
  }
  const float hover_distance = len_v3v3(hover.location, controller.aim_mat[3]);
  /* The ray missed the gizmo by at least the next smaller radius, or else it would have been found
   * with that one. */
  const float miss_min = (radius <= gizmo_radii[0]) ? 0.0f :
                         (radius <= gizmo_radii[1]) ? gizmo_radii[0] :
                                                      gizmo_radii[1];
  if (hover.type == XR_HOVER_HANDLE) {
    const float miss_gizmo = wm_xr_gizmos_pixels_to_angle(region, miss_min);
    const float miss_handle = hover.ray_miss / max_ff(hover_distance, 1e-6f);
    if (fabsf(miss_gizmo - miss_handle) > wm_xr_gizmos_pixels_to_angle(region, gizmo_radii[0])) {
      return miss_gizmo < miss_handle;
    }
    return distance < hover_distance;
  }
  if (miss_min >= gizmo_radii[1]) {
    /* Only near the gizmo: don't get in the way of selecting something else. */
    return hover.type == XR_HOVER_OBJECT && hover.is_selected;
  }
  /* Not through something else in front of it. */
  return hover.is_selected || distance < hover_distance * 1.05f;
}

void wm_xr_gizmos_hover_update(bContext *C,
                               wmXrSessionState *state,
                               const ARegion *region,
                               wmGizmoMap *gzmap)
{
  wmXrGizmosState &gizmos = state->tool_window.gizmos;
  gizmos.is_hovered = false;
  gizmos.text[0] = '\0';
  /* The highlight belongs to the view of the previous update. */
  wmGizmo *gz = gizmos.updates > 0 ? wm_xr_gizmos_highlight_get(gzmap) : nullptr;
  wmXrController *controller = static_cast<wmXrController *>(
      BLI_findstring(&state->controllers, gizmos.path, offsetof(wmXrController, subaction_path)));
  if (gz && controller && controller->aim_active && !controller->ui_panel_hit &&
      !controller->gesture_action)
  {
    const float distance = wm_xr_gizmos_ray_distance(*controller, gz);
    const float radius = float(wm_gizmomap_highlight_radius_get(gzmap)) / UI_SCALE_FAC;
    if (wm_xr_gizmos_wins(*controller, region, distance, radius)) {
      gizmos.is_hovered = true;
      gizmos.distance = max_ff(distance, 1e-3f);
      controller->hover = wmXrHover{};
      STRNCPY_UTF8(gizmos.text, wm_xr_gizmos_text(CTX_data_scene(C), gz).c_str());
    }
  }

  const void *target = gizmos.is_hovered ? gz : nullptr;
  if (target && target != gizmos.hover_target) {
    wm_xr_tools_haptic(
        &CTX_wm_manager(C)->xr, state, controller->subaction_path, XR_HAPTIC_HOVER);
  }
  gizmos.hover_target = target;
}

void wm_xr_gizmos_drag_update(bContext *C, wmXrSessionState *state, wmGizmoMap *gzmap)
{
  wmXrGizmosState &gizmos = state->tool_window.gizmos;
  gizmos.is_hovered = false;
  gizmos.hover_target = nullptr;
  gizmos.updates = 0;
  if (wmGizmo *gz = wm_xr_gizmos_highlight_get(gzmap)) {
    STRNCPY_UTF8(gizmos.text, wm_xr_gizmos_text(CTX_data_scene(C), gz).c_str());
  }
  else {
    gizmos.text[0] = '\0';
  }
}

bool wm_xr_gizmos_needs_cursor_move(const wmXrSessionState *state)
{
  return state->tool_window.gizmos.updates < gizmo_settle_updates;
}

bool wm_xr_gizmos_blocks_hand(const wmXrSessionState *state, const wmXrController *controller)
{
  const wmXrGizmosState &gizmos = state->tool_window.gizmos;
  return gizmos.is_dragging ||
         (gizmos.is_hovered && STREQ(gizmos.path, controller->subaction_path));
}

bool wm_xr_gizmos_press_test(const wmXrSessionState *state,
                             const wmXrController &controller,
                             wmGizmoMap *gzmap)
{
  const wmXrGizmosState &gizmos = state->tool_window.gizmos;
  return gizmos.is_active && gizmos.is_hovered &&
         STREQ(gizmos.path, controller.subaction_path) &&
         wm_xr_gizmos_highlight_get(gzmap) != nullptr;
}

/** \} */

}  // namespace blender
