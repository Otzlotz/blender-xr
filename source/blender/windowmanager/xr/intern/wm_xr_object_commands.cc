/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Object Commands (experimental)
 *
 * Commands of the radial menus for the pivot, "Affect Only", the 3D cursor, parenting and physics.
 * Like the ones of `wm_xr_menu_commands.cc` they run Blender's own operators and change Blender's
 * own settings.
 */

#include "BLI_function_ref.hh"
#include "BLI_listbase.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_string_utf8.hh"
#include "BLI_vector.hh"

#include "BLT_translation.hh"

#include "BKE_context.hh"
#include "BKE_deform.hh"
#include "BKE_editmesh.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_modifier.hh"
#include "BKE_object.hh"
#include "BKE_pointcache.h"
#include "BKE_report.hh"

#include "DEG_depsgraph.hh"

#include "DNA_cloth_types.h"
#include "DNA_modifier_types.h"
#include "DNA_object_types.h"
#include "DNA_pointcache_types.h"
#include "DNA_rigidbody_types.h"
#include "DNA_scene_types.h"
#include "DNA_view3d_types.h"

#include "ED_object.hh"
#include "ED_screen.hh"
#include "ED_undo.hh"

#include "RNA_access.hh"
#include "RNA_prototypes.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "bmesh.hh"

#include "wm_xr_intern.hh"

namespace blender {

/* -------------------------------------------------------------------- */
/** \name State for the Menus
 * \{ */

void wm_xr_object_menu_state_update(const bContext *C, wmXrMenuState &menu)
{
  Scene *scene = CTX_data_scene(C);
  Object *ob = CTX_data_active_object(C);
  if (!scene || !ob) {
    return;
  }
  menu.is_armature = ob->type == OB_ARMATURE;
  if (const RigidBodyOb *rbo = ob->rigidbody_object) {
    menu.rigid_body = (rbo->type == RBO_TYPE_ACTIVE) ? 1 : 2;
    menu.rigid_body_animated = (rbo->flag & RBO_FLAG_KINEMATIC) != 0;
  }
  menu.use_cloth = BKE_modifiers_findby_type(ob, eModifierType_Cloth) != nullptr;
  menu.use_collision = BKE_modifiers_findby_type(ob, eModifierType_Collision) != nullptr;
  menu.use_soft_body = BKE_modifiers_findby_type(ob, eModifierType_Softbody) != nullptr;

  ListBaseT<PTCacheID> pidlist;
  BKE_ptcache_ids_from_object(&pidlist, ob, scene, 0);
  for (const PTCacheID &pid : pidlist) {
    menu.physics_baked |= (pid.cache->flag & PTCACHE_BAKED) != 0;
    menu.physics_outdated |= (pid.cache->flag & PTCACHE_OUTDATED) != 0;
  }
  pidlist.free_no_destruct();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Commands
 * \{ */

static void wm_xr_object_operator_call(bContext *C,
                                       const char *idname,
                                       const FunctionRef<void(PointerRNA &ptr)> set_props = {})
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

static void wm_xr_object_transform_flag_toggle(bContext *C, const char flag)
{
  CTX_data_scene(C)->toolsettings->transform_flag ^= flag;
  WM_event_add_notifier(C, NC_SCENE | ND_TOOLSETTINGS, nullptr);
}

static void wm_xr_object_pivot_set(bContext *C, const eView3D_Around pivot)
{
  CTX_data_scene(C)->toolsettings->transform_pivot_point = pivot;
  WM_event_add_notifier(C, NC_SCENE | ND_TOOLSETTINGS, nullptr);
}

static void wm_xr_object_cursor_to_hand(bContext *C, const float location[3])
{
  Scene *scene = CTX_data_scene(C);
  copy_v3_v3(scene->cursor.location, location);
  DEG_id_tag_update(&scene->id, ID_RECALC_SYNC_TO_EVAL);
  /* No undo step: undo never changes the 3D cursor. */
  WM_event_add_notifier(C, NC_SCENE | NA_EDITED, scene);
}

static void wm_xr_object_parent_set(bContext *C, wmOperator *op, const char *type)
{
  Vector<PointerRNA> selected;
  CTX_data_selected_editable_objects(C, &selected);
  const Object *parent = CTX_data_active_object(C);
  int children = 0;
  for (const PointerRNA &ptr : selected) {
    children += ptr.data != parent;
  }
  if (!parent || children == 0) {
    BKE_report(op->reports, RPT_WARNING, "Select the children first and then the parent");
    return;
  }
  wm_xr_object_operator_call(C, "OBJECT_OT_parent_set", [&](PointerRNA &ptr) {
    RNA_enum_set_identifier(C, &ptr, "type", type);
    RNA_boolean_set(&ptr, "keep_transform", true);
  });
}

/** Make the selected objects rigid bodies of this type, or remove them if the active one is. */
static void wm_xr_object_rigid_body_set(bContext *C, wmOperator *op, const eRigidBodyOb_Type type)
{
  const Object *ob = CTX_data_active_object(C);
  if (!ob || ob->type != OB_MESH) {
    BKE_report(op->reports, RPT_WARNING, "Rigid bodies need an active mesh object");
    return;
  }
  if (ob->rigidbody_object && ob->rigidbody_object->type == type) {
    wm_xr_object_operator_call(C, "RIGIDBODY_OT_objects_remove");
    return;
  }
  Vector<PointerRNA> selected;
  CTX_data_selected_editable_objects(C, &selected);
  for (const PointerRNA &ptr : selected) {
    Object *ob_selected = static_cast<Object *>(ptr.data);
    if (ob_selected->rigidbody_object && ob_selected->rigidbody_object->type != type) {
      PointerRNA ptr_rb = RNA_pointer_create_discrete(
          &ob_selected->id, RNA_RigidBodyObject, ob_selected->rigidbody_object);
      PropertyRNA *prop = RNA_struct_find_property(&ptr_rb, "type");
      RNA_property_enum_set(&ptr_rb, prop, type);
      RNA_property_update(C, &ptr_rb, prop);
    }
  }
  /* This adds the undo step, also if all of them are rigid bodies already. */
  wm_xr_object_operator_call(
      C, "RIGIDBODY_OT_objects_add", [&](PointerRNA &ptr) { RNA_enum_set(&ptr, "type", type); });
}

/** Whether the selected rigid bodies are moved by hand and animation instead of the simulation. */
static void wm_xr_object_rigid_body_animated_toggle(bContext *C, wmOperator *op)
{
  const Object *ob_active = CTX_data_active_object(C);
  if (!ob_active || !ob_active->rigidbody_object) {
    BKE_report(op->reports, RPT_WARNING, "The active object is not a rigid body");
    return;
  }
  const bool is_animated = (ob_active->rigidbody_object->flag & RBO_FLAG_KINEMATIC) != 0;
  Vector<PointerRNA> selected;
  CTX_data_selected_editable_objects(C, &selected);
  for (const PointerRNA &ptr : selected) {
    Object *ob = static_cast<Object *>(ptr.data);
    if (ob->rigidbody_object) {
      PointerRNA ptr_rb = RNA_pointer_create_discrete(
          &ob->id, RNA_RigidBodyObject, ob->rigidbody_object);
      PropertyRNA *prop = RNA_struct_find_property(&ptr_rb, "kinematic");
      RNA_property_boolean_set(&ptr_rb, prop, !is_animated);
      RNA_property_update(C, &ptr_rb, prop);
    }
  }
  ED_undo_push(C, "Rigid Body Animated");
}

/** Add the physics modifier to the selected objects, or remove it if the active one has it. */
static void wm_xr_object_physics_modifier_toggle(bContext *C,
                                                 wmOperator *op,
                                                 const ModifierType type,
                                                 const char *undo_name)
{
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  const Object *ob_active = CTX_data_active_object(C);
  const bool remove = ob_active && BKE_modifiers_findby_type(ob_active, type);
  Vector<PointerRNA> selected;
  CTX_data_selected_editable_objects(C, &selected);
  bool changed = false;
  for (const PointerRNA &ptr : selected) {
    Object *ob = static_cast<Object *>(ptr.data);
    ModifierData *md = BKE_modifiers_findby_type(ob, type);
    if ((md != nullptr) != remove || !BKE_object_support_modifier_type_check(ob, type)) {
      continue;
    }
    if (remove) {
      changed |= ed::object::modifier_remove(op->reports, bmain, scene, ob, md);
    }
    else {
      changed |= ed::object::modifier_add(op->reports, bmain, scene, ob, nullptr, type) != nullptr;
    }
    DEG_id_tag_update(&ob->id, ID_RECALC_GEOMETRY);
    WM_event_add_notifier(C, NC_OBJECT | ND_MODIFIER, ob);
  }
  if (!changed) {
    BKE_report(op->reports, RPT_WARNING, "Select an object that can have this physics type");
    return;
  }
  ED_undo_push(C, undo_name);
}

/** The selected vertices of the edited mesh hold the cloth. */
static void wm_xr_object_cloth_pin(bContext *C, wmOperator *op)
{
  Object *ob = CTX_data_edit_object(C);
  ModifierData *md = ob ? BKE_modifiers_findby_type(ob, eModifierType_Cloth) : nullptr;
  if (!md) {
    BKE_report(op->reports, RPT_WARNING, "Add cloth to the object first");
    return;
  }
  if (ob->type != OB_MESH || BKE_editmesh_from_object(ob)->bm->totvertsel == 0) {
    BKE_report(op->reports, RPT_WARNING, "Select the vertices that hold the cloth first");
    return;
  }
  ClothModifierData *clmd = reinterpret_cast<ClothModifierData *>(md);
  const int groups_num = BKE_object_defgroup_count(ob);
  wmWindowManager *wm = CTX_wm_manager(C);
  /* One undo step for the group and the setting. */
  wm->op_undo_depth++;
  wm_xr_object_operator_call(C, "OBJECT_OT_vertex_group_assign_new");
  wm->op_undo_depth--;
  if (BKE_object_defgroup_count(ob) == groups_num) {
    return;
  }
  const int index = BKE_object_defgroup_active_index_get(ob);
  bDeformGroup *group = static_cast<bDeformGroup *>(
      BLI_findlink(BKE_object_defgroup_list(ob), index - 1));
  if (!group) {
    return;
  }
  STRNCPY_UTF8(group->name, DATA_("Pin"));
  BKE_object_defgroup_unique_name(group, ob);
  clmd->sim_parms->vgroup_mass = short(index);
  DEG_id_tag_update(&ob->id, ID_RECALC_GEOMETRY);
  WM_event_add_notifier(C, NC_OBJECT | ND_MODIFIER, ob);
  ED_undo_push(C, "Pin Cloth");
}

/**
 * Calculate all frames of the physics. Not as a job in the background: it evaluates the scene that
 * is drawn in VR. The view stands still until it is done.
 */
static void wm_xr_object_physics_bake(bContext *C)
{
  if (ED_screen_animation_playing(CTX_wm_manager(C))) {
    ED_screen_animation_play(C, 0, 0);
  }
  /* An older bake would stay. Only one undo step for both. */
  wmWindowManager *wm = CTX_wm_manager(C);
  wm->op_undo_depth++;
  wm_xr_object_operator_call(C, "PTCACHE_OT_free_bake_all");
  wm->op_undo_depth--;
  wm_xr_object_operator_call(
      C, "PTCACHE_OT_bake_all", [](PointerRNA &ptr) { RNA_boolean_set(&ptr, "bake", true); });
}

/** The objects stay where the simulation moved them, it starts from there the next time. */
static void wm_xr_object_physics_apply(bContext *C, wmOperator *op)
{
  Vector<PointerRNA> selected;
  CTX_data_selected_editable_objects(C, &selected);
  if (selected.is_empty()) {
    BKE_report(op->reports, RPT_WARNING, "Select the objects to apply the simulation to");
    return;
  }
  wm_xr_object_operator_call(C, "OBJECT_OT_visual_transform_apply");
  Scene *scene = CTX_data_scene(C);
  bool is_bake_outdated = false;
  for (const PointerRNA &ptr : selected) {
    is_bake_outdated |= wm_xr_physics_caches_reset(scene, static_cast<Object *>(ptr.data));
  }
  if (is_bake_outdated) {
    BKE_report(
        op->reports, RPT_WARNING, "The physics bake is outdated, delete it to simulate again");
  }
}

bool wm_xr_object_command_exec(bContext *C,
                               wmOperator *op,
                               wmXrSessionState *state,
                               const int command,
                               const float location[3])
{
  wmXrToolsState &tools = state->tools;
  switch (command) {
    case XR_UI_COMMAND_AFFECT_ORIGINS:
      wm_xr_object_transform_flag_toggle(C, SCE_XFORM_DATA_ORIGIN);
      return true;
    case XR_UI_COMMAND_AFFECT_LOCATIONS:
      wm_xr_object_transform_flag_toggle(C, SCE_XFORM_AXIS_ALIGN);
      return true;
    case XR_UI_COMMAND_AFFECT_PARENTS:
      wm_xr_object_transform_flag_toggle(C, SCE_XFORM_SKIP_CHILDREN);
      return true;
    case XR_UI_COMMAND_PIVOT_BOUNDS:
      wm_xr_object_pivot_set(C, V3D_AROUND_CENTER_BOUNDS);
      return true;
    case XR_UI_COMMAND_PIVOT_CURSOR:
      wm_xr_object_pivot_set(C, V3D_AROUND_CURSOR);
      return true;
    case XR_UI_COMMAND_PIVOT_INDIVIDUAL:
      wm_xr_object_pivot_set(C, V3D_AROUND_LOCAL_ORIGINS);
      return true;
    case XR_UI_COMMAND_PIVOT_MEDIAN:
      wm_xr_object_pivot_set(C, V3D_AROUND_CENTER_MEDIAN);
      return true;
    case XR_UI_COMMAND_PIVOT_ACTIVE:
      wm_xr_object_pivot_set(C, V3D_AROUND_ACTIVE);
      return true;
    case XR_UI_COMMAND_CURSOR_SHOW:
      tools.show_cursor = !tools.show_cursor;
      return true;
    case XR_UI_COMMAND_CURSOR_TO_HAND:
      wm_xr_object_cursor_to_hand(C, location);
      tools.show_cursor = true;
      return true;
    case XR_UI_COMMAND_CURSOR_TO_SELECTION:
      wm_xr_tools_tool_window_call(
          C, [&]() { wm_xr_object_operator_call(C, "VIEW3D_OT_snap_cursor_to_selected"); });
      tools.show_cursor = true;
      return true;
    case XR_UI_COMMAND_SELECTION_TO_CURSOR:
      wm_xr_tools_tool_window_call(C, [&]() {
        wm_xr_object_operator_call(C, "VIEW3D_OT_snap_selected_to_cursor", [](PointerRNA &ptr) {
          RNA_boolean_set(&ptr, "use_offset", false);
        });
      });
      tools.show_cursor = true;
      return true;
    case XR_UI_COMMAND_PARENT_SET:
      wm_xr_object_parent_set(C, op, "OBJECT");
      return true;
    case XR_UI_COMMAND_PARENT_SET_WEIGHTS:
      wm_xr_object_parent_set(C, op, "ARMATURE_AUTO");
      return true;
    case XR_UI_COMMAND_PARENT_CLEAR:
      wm_xr_object_operator_call(C, "OBJECT_OT_parent_clear", [&](PointerRNA &ptr) {
        RNA_enum_set_identifier(C, &ptr, "type", "CLEAR_KEEP_TRANSFORM");
      });
      return true;
    case XR_UI_COMMAND_RIGID_BODY_ACTIVE:
      wm_xr_object_rigid_body_set(C, op, RBO_TYPE_ACTIVE);
      return true;
    case XR_UI_COMMAND_RIGID_BODY_PASSIVE:
      wm_xr_object_rigid_body_set(C, op, RBO_TYPE_PASSIVE);
      return true;
    case XR_UI_COMMAND_RIGID_BODY_ANIMATED:
      wm_xr_object_rigid_body_animated_toggle(C, op);
      return true;
    case XR_UI_COMMAND_PHYSICS_CLOTH:
      wm_xr_object_physics_modifier_toggle(C, op, eModifierType_Cloth, "Cloth");
      return true;
    case XR_UI_COMMAND_PHYSICS_COLLISION:
      wm_xr_object_physics_modifier_toggle(C, op, eModifierType_Collision, "Collision");
      return true;
    case XR_UI_COMMAND_PHYSICS_SOFT_BODY:
      wm_xr_object_physics_modifier_toggle(C, op, eModifierType_Softbody, "Soft Body");
      return true;
    case XR_UI_COMMAND_PHYSICS_PIN:
      wm_xr_object_cloth_pin(C, op);
      return true;
    case XR_UI_COMMAND_PHYSICS_BAKE:
      wm_xr_object_physics_bake(C);
      return true;
    case XR_UI_COMMAND_PHYSICS_BAKE_DELETE:
      wm_xr_object_operator_call(C, "PTCACHE_OT_free_bake_all");
      return true;
    case XR_UI_COMMAND_PHYSICS_APPLY:
      wm_xr_object_physics_apply(C, op);
      return true;
    default:
      return false;
  }
}

bool wm_xr_object_command_keeps_menu(const int command)
{
  return (command >= XR_UI_COMMAND_AFFECT_ORIGINS && command <= XR_UI_COMMAND_CURSOR_SHOW) ||
         (command >= XR_UI_COMMAND_RIGID_BODY_ACTIVE &&
          command <= XR_UI_COMMAND_PHYSICS_SOFT_BODY);
}

/** \} */

}  // namespace blender
