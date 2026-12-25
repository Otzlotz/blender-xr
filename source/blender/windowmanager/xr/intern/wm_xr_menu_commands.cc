/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Menu Commands (experimental)
 *
 * Commands of the "Modify", "Select", "Transform" and "View" radial menus (see
 * `wm_xr_ui_panel.cc`): the steps of modeling that would otherwise need several clicks in the
 * Properties editor or a header menu. They run Blender's own operators and change Blender's own
 * settings. The state that the menus show is copied by #wm_xr_menu_state_update(), as they are
 * built without a context.
 */

#include "BLI_bounds.hh"
#include "BLI_listbase.hh"
#include "BLI_math_base.hh"
#include "BLI_math_vector.hh"
#include "BLI_utildefines.hh"
#include "BLI_vector.hh"

#include "BLT_translation.hh"

#include "BKE_attribute.hh"
#include "BKE_context.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_mesh.hh"
#include "BKE_modifier.hh"
#include "BKE_object.hh"
#include "BKE_report.hh"
#include "BKE_scene.hh"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_build.hh"

#include "DNA_action_types.h"
#include "DNA_armature_types.h"
#include "DNA_curve_types.h"
#include "DNA_material_types.h"
#include "DNA_mesh_types.h"
#include "DNA_modifier_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_screen_types.h"
#include "DNA_space_types.h"
#include "DNA_view3d_types.h"
#include "DNA_windowmanager_types.h"

#include "ED_object.hh"
#include "ED_screen.hh"
#include "ED_undo.hh"

#include "NOD_defaults.hh"

#include "RNA_access.hh"
#include "RNA_prototypes.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "wm_xr_intern.hh"

namespace blender {

/** The subdivision command goes up to this level, higher ones are too slow in VR. */
static constexpr int menu_subdivision_max = 3;
/** Width of a new bevel or solidify modifier, as factor of the size of the object. */
static constexpr float menu_modifier_size_factor = 0.05f;
static constexpr int menu_bevel_segments = 3;

/* -------------------------------------------------------------------- */
/** \name Operators
 * \{ */

struct XrMenuOperator {
  eXrMenuOperators type;
  const char *label;
  const char *idname;
  /** Enum property to set, null if none. */
  const char *enum_prop;
  const char *enum_value;
  /** The menu stays open, e.g. to grow the selection further. */
  bool keeps_menu;
};

static const XrMenuOperator menu_operators[] = {
    {XR_MENU_OPERATORS_MESH, "Fill", "MESH_OT_edge_face_add"},
    {XR_MENU_OPERATORS_MESH, "Connect", "MESH_OT_vert_connect_path"},
    {XR_MENU_OPERATORS_MESH, "Merge", "MESH_OT_merge", "type", "CENTER"},
    {XR_MENU_OPERATORS_MESH, "Bridge Loops", "MESH_OT_bridge_edge_loops"},
    {XR_MENU_OPERATORS_MESH, "Subdivide", "MESH_OT_subdivide"},
    {XR_MENU_OPERATORS_MESH, "Dissolve", "MESH_OT_dissolve_mode"},
    {XR_MENU_OPERATORS_MESH, "Separate", "MESH_OT_separate", "type", "SELECTED"},
    {XR_MENU_OPERATORS_MESH, "Fix Normals", "MESH_OT_normals_make_consistent"},

    {XR_MENU_OPERATORS_SELECT, "All", "MESH_OT_select_all", "action", "SELECT"},
    {XR_MENU_OPERATORS_SELECT, "Linked", "MESH_OT_select_linked"},
    {XR_MENU_OPERATORS_SELECT, "Edge Loop", "MESH_OT_select_edge_loop_multi"},
    {XR_MENU_OPERATORS_SELECT, "Edge Ring", "MESH_OT_select_edge_ring_multi"},
    {XR_MENU_OPERATORS_SELECT, "Grow", "MESH_OT_select_more", nullptr, nullptr, true},
    {XR_MENU_OPERATORS_SELECT, "Shrink", "MESH_OT_select_less", nullptr, nullptr, true},
    {XR_MENU_OPERATORS_SELECT, "Invert", "MESH_OT_select_all", "action", "INVERT"},
    {XR_MENU_OPERATORS_SELECT, "None", "MESH_OT_select_all", "action", "DESELECT"},

    {XR_MENU_OPERATORS_OBJECT, "Join", "OBJECT_OT_join"},
    {XR_MENU_OPERATORS_OBJECT, "Apply Scale", "OBJECT_OT_transform_apply"},
    {XR_MENU_OPERATORS_OBJECT, "Center Origin", "OBJECT_OT_origin_set", "type", "ORIGIN_GEOMETRY"},

    {XR_MENU_OPERATORS_CURVE, "Auto", "CURVE_OT_handle_type_set", "type", "AUTOMATIC"},
    {XR_MENU_OPERATORS_CURVE, "Vector", "CURVE_OT_handle_type_set", "type", "VECTOR"},
    {XR_MENU_OPERATORS_CURVE, "Aligned", "CURVE_OT_handle_type_set", "type", "ALIGNED"},
    {XR_MENU_OPERATORS_CURVE, "Free", "CURVE_OT_handle_type_set", "type", "FREE_ALIGN"},
    {XR_MENU_OPERATORS_CURVE, "Close Curve", "CURVE_OT_cyclic_toggle"},
    {XR_MENU_OPERATORS_CURVE, "Reverse", "CURVE_OT_switch_direction"},

    {XR_MENU_OPERATORS_CURVES, "Auto", "CURVES_OT_handle_type_set", "type", "AUTO"},
    {XR_MENU_OPERATORS_CURVES, "Vector", "CURVES_OT_handle_type_set", "type", "VECTOR"},
    {XR_MENU_OPERATORS_CURVES, "Aligned", "CURVES_OT_handle_type_set", "type", "ALIGN"},
    {XR_MENU_OPERATORS_CURVES, "Free", "CURVES_OT_handle_type_set", "type", "FREE_ALIGN"},
    {XR_MENU_OPERATORS_CURVES, "Close Curve", "CURVES_OT_cyclic_toggle"},
    {XR_MENU_OPERATORS_CURVES, "Reverse", "CURVES_OT_switch_direction"},

    {XR_MENU_OPERATORS_ARMATURE, "Parent", "ARMATURE_OT_parent_set", "type", "OFFSET"},
    {XR_MENU_OPERATORS_ARMATURE, "Connect", "ARMATURE_OT_parent_set", "type", "CONNECTED"},
    {XR_MENU_OPERATORS_ARMATURE, "Clear Parent", "ARMATURE_OT_parent_clear", "type", "CLEAR"},
    {XR_MENU_OPERATORS_ARMATURE, "Symmetrize", "ARMATURE_OT_symmetrize"},
    {XR_MENU_OPERATORS_ARMATURE,
     "Recalc Roll",
     "ARMATURE_OT_calculate_roll",
     "type",
     "GLOBAL_POS_Z"},

    {XR_MENU_OPERATORS_POSE, "Copy Pose", "POSE_OT_copy"},
    {XR_MENU_OPERATORS_POSE, "Paste Pose", "POSE_OT_paste"},
};

int wm_xr_menu_operator_get(const eXrMenuOperators type, const int index, const char **r_label)
{
  int count = 0;
  for (int i = 0; i < int(ARRAY_SIZE(menu_operators)); i++) {
    if (menu_operators[i].type == type && count++ == index) {
      *r_label = menu_operators[i].label;
      return i;
    }
  }
  return -1;
}

static void wm_xr_menu_operator_call(bContext *C, const XrMenuOperator &item)
{
  wmOperatorType *ot = WM_operatortype_find(item.idname, false);
  if (!ot) {
    return;
  }
  PointerRNA ptr = WM_operator_properties_create_ptr(ot);
  if (item.enum_prop) {
    RNA_enum_set_identifier(C, &ptr, item.enum_prop, item.enum_value);
  }
  if (STREQ(item.idname, "OBJECT_OT_transform_apply")) {
    RNA_boolean_set(&ptr, "location", false);
    RNA_boolean_set(&ptr, "rotation", false);
  }
  WM_operator_name_call_ptr(C, ot, wm::OpCallContext::ExecDefault, &ptr, nullptr);
  WM_operator_properties_free(&ptr);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name State for the Menus
 * \{ */

static ModifierData *wm_xr_menu_modifier_find(const Object *ob, const ModifierType type)
{
  return BKE_modifiers_findby_type(ob, type);
}

static bool wm_xr_menu_modifier_is_shown(const Object *ob, const ModifierType type)
{
  const ModifierData *md = wm_xr_menu_modifier_find(ob, type);
  return md && (md->mode & eModifierMode_Realtime);
}

static int wm_xr_menu_subdivision_get(const Object *ob)
{
  return wm_xr_menu_modifier_is_shown(ob, eModifierType_Subsurf) ?
             reinterpret_cast<const SubsurfModifierData *>(
                 wm_xr_menu_modifier_find(ob, eModifierType_Subsurf))
                 ->levels :
             0;
}

static bool wm_xr_menu_mesh_is_smooth(const Mesh &mesh)
{
  if (mesh.faces_num == 0) {
    return false;
  }
  /* Faces are smooth without the attribute. The first face stands for all. */
  const VArray<bool> sharp_faces = *mesh.attributes().lookup<bool>("sharp_face",
                                                                   bke::AttrDomain::Face);
  return !sharp_faces || !sharp_faces[0];
}

void wm_xr_menu_state_update(const bContext *C, wmXrSessionState *state)
{
  wmXrMenuState menu{};
  const Scene *scene = CTX_data_scene(C);
  const Object *ob = CTX_data_active_object(C);
  const wmWindowManager *wm = CTX_wm_manager(C);
  if (ob) {
    menu.object_mode = ob->mode;
    menu.object_modes = wm_xr_modes_get(ob);
    menu.has_edit_mode = OB_TYPE_SUPPORT_EDITMODE(ob->type);
    menu.is_mesh = ob->type == OB_MESH;
    menu.has_modifiers = BKE_object_support_modifier_type_check(ob, eModifierType_Subsurf);
    menu.has_materials = BKE_object_supports_material_slots(const_cast<Object *>(ob));
    menu.subdivision = wm_xr_menu_subdivision_get(ob);
    menu.use_mirror = wm_xr_menu_modifier_is_shown(ob, eModifierType_Mirror);
    menu.use_bevel = wm_xr_menu_modifier_is_shown(ob, eModifierType_Bevel);
    menu.use_solidify = wm_xr_menu_modifier_is_shown(ob, eModifierType_Solidify);
    if (menu.is_mesh) {
      const Mesh &mesh = *id_cast<const Mesh *>(ob->data);
      menu.mesh_mirror_x = (mesh.symmetry & ME_SYMMETRY_X) != 0;
      if (ob->mode == OB_MODE_OBJECT) {
        menu.is_smooth = wm_xr_menu_mesh_is_smooth(mesh);
      }
    }
    if (ob->type == OB_ARMATURE) {
      menu.armature_mirror_x = (ob->mode == OB_MODE_POSE && ob->pose) ?
                                   (ob->pose->flag & POSE_MIRROR_EDIT) != 0 :
                                   (id_cast<const bArmature *>(ob->data)->flag &
                                    ARM_MIRROR_EDIT) != 0;
    }
    if (ob->type == OB_CURVES_LEGACY) {
      menu.curve_thickness = id_cast<const Curve *>(ob->data)->bevel_radius > 0.0f;
    }
  }
  menu.transform_size = state->tools.transform_size;
  if (scene) {
    const ToolSettings &ts = *scene->toolsettings;
    menu.select_mode = ts.selectmode;
    menu.proportional = (state->tools.ctx_mode == CTX_MODE_OBJECT) ?
                            ts.proportional_objects != 0 :
                            (ts.proportional_edit & PROP_EDIT_USE) != 0;
    menu.proportional_connected = (ts.proportional_edit & PROP_EDIT_CONNECTED) != 0;
    menu.pivot = ts.transform_pivot_point;
    menu.affect_origins = (ts.transform_flag & SCE_XFORM_DATA_ORIGIN) != 0;
    menu.affect_locations = (ts.transform_flag & SCE_XFORM_AXIS_ALIGN) != 0;
    menu.affect_parents = (ts.transform_flag & SCE_XFORM_SKIP_CHILDREN) != 0;
    menu.uv_live_unwrap = ts.edge_mode_live_unwrap;
    menu.stroke_on_surface = (ts.gpencil_v3d_align & GP_PROJECT_DEPTH_VIEW) != 0;
  }
  const XrSessionSettings &settings = wm->xr.session_settings;
  menu.shading = settings.shading.type;
  menu.xray = (settings.shading.type == OB_WIRE) ?
                  (settings.shading.flag & V3D_SHADING_XRAY_WIREFRAME) != 0 :
              (settings.shading.type == OB_SOLID) ?
                  (settings.shading.flag & V3D_SHADING_XRAY) != 0 :
                  0;
  menu.object_extras = (settings.draw_flags & V3D_OFSDRAW_SHOW_OBJECT_EXTRAS) != 0;
  menu.floor = (settings.draw_flags & V3D_OFSDRAW_SHOW_GRIDFLOOR) != 0;
  wm_xr_object_menu_state_update(C, menu);
  menu.uv_grid = (settings.flag & XR_SESSION_SHOW_UV_GRID) != 0;
  menu.bisect_fill = state->tools.bisect_fill;
  menu.bisect_clear = state->tools.bisect_clear;
  state->tools.menu = menu;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Modifiers
 * \{ */

/**
 * The selected objects, like the operators of the 3D viewport. The active one in edit mode or
 * without a selection, like the Properties editor.
 */
static Vector<Object *> wm_xr_menu_modifier_objects(bContext *C, const ModifierType type)
{
  Vector<Object *> objects;
  auto add = [&](Object *ob) {
    if (BKE_id_is_editable(CTX_data_main(C), &ob->id) &&
        BKE_object_support_modifier_type_check(ob, type))
    {
      objects.append_non_duplicates(ob);
    }
  };
  Vector<PointerRNA> selected;
  CTX_data_selected_editable_objects(C, &selected);
  for (const PointerRNA &ptr : selected) {
    add(static_cast<Object *>(ptr.data));
  }
  Object *obact = CTX_data_active_object(C);
  if (obact && (selected.is_empty() || obact->mode != OB_MODE_OBJECT)) {
    add(obact);
  }
  return objects;
}

static void wm_xr_menu_modifier_show(ModifierData *md, const bool show)
{
  SET_FLAG_FROM_TEST(md->mode, show, eModifierMode_Realtime | eModifierMode_Render);
}

/** A useful start for the size of the object. */
static void wm_xr_menu_modifier_init(const Object *ob, ModifierData *md)
{
  /* Modifiers work in object space, before the scale of the object. */
  float size_min = 0.0f, size_max = 0.0f;
  if (const std::optional<Bounds<float3>> bounds = BKE_object_boundbox_get(ob)) {
    const float3 size = bounds->size();
    size_max = math::reduce_max(size);
    size_min = size_max;
    for (const int axis : IndexRange(3)) {
      /* Flat in this direction, e.g. a plane. */
      if (size[axis] > size_max * 1e-3f) {
        size_min = math::min(size_min, size[axis]);
      }
    }
  }
  switch (ModifierType(md->type)) {
    case eModifierType_Mirror: {
      /* Cut away the other half. Otherwise it would be there twice, as new objects are not modeled
       * as half ones. */
      reinterpret_cast<MirrorModifierData *>(md)->flag |= MOD_MIR_BISECT_AXIS_X;
      break;
    }
    case eModifierType_Bevel: {
      BevelModifierData *bmd = reinterpret_cast<BevelModifierData *>(md);
      bmd->res = menu_bevel_segments;
      if (size_min > 0.0f) {
        bmd->value = size_min * menu_modifier_size_factor;
      }
      break;
    }
    case eModifierType_Solidify:
      if (size_max > 0.0f) {
        reinterpret_cast<SolidifyModifierData *>(md)->offset = size_max *
                                                               menu_modifier_size_factor;
      }
      break;
    default:
      break;
  }
}

/**
 * Add the modifier if there is none yet and show or hide it. The subdivision surface goes to its
 * next level instead.
 */
static void wm_xr_menu_modifier_change(
    bContext *C, wmOperator *op, const ModifierType type, const char *undo_name, const bool show)
{
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  const Vector<Object *> objects = wm_xr_menu_modifier_objects(C, type);
  if (objects.is_empty()) {
    BKE_report(op->reports, RPT_WARNING, "Select an object that can have this modifier");
    return;
  }
  Object *obact = CTX_data_active_object(C);
  /* All get the same level, also if they had different ones. */
  const Object *ob_state = objects.contains(obact) ? obact : objects[0];
  const int level = (wm_xr_menu_subdivision_get(ob_state) + 1) % (menu_subdivision_max + 1);

  bool changed = false;
  for (Object *ob : objects) {
    const bool show_modifier = (type == eModifierType_Subsurf) ? level > 0 : show;
    ModifierData *md = wm_xr_menu_modifier_find(ob, type);
    if (!md) {
      if (!show_modifier) {
        continue;
      }
      md = ed::object::modifier_add(op->reports, bmain, scene, ob, nullptr, type);
      if (!md) {
        continue;
      }
      wm_xr_menu_modifier_init(ob, md);
      if (type == eModifierType_Mirror) {
        /* Before the others, so that e.g. a subdivision surface is smooth in the middle. */
        ed::object::modifier_move_to_index(op->reports, RPT_WARNING, ob, md, 0, true);
      }
    }
    wm_xr_menu_modifier_show(md, show_modifier);
    if (type == eModifierType_Subsurf && show_modifier) {
      SubsurfModifierData *smd = reinterpret_cast<SubsurfModifierData *>(md);
      smd->levels = short(level);
      smd->renderLevels = short(math::max(int(smd->renderLevels), level));
    }
    DEG_id_tag_update(&ob->id, ID_RECALC_GEOMETRY);
    WM_event_add_notifier(C, NC_OBJECT | ND_MODIFIER, ob);
    changed = true;
  }
  if (changed) {
    ED_undo_push(C, undo_name);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Properties Editor
 * \{ */

/** Show the Properties editor with the tab \a tab. */
static void wm_xr_menu_properties_show(bContext *C,
                                       wmXrSessionState *state,
                                       const eSpaceButtons_Context tab)
{
  wmWindow *win = wm_xr_editor_show(C, state, wm_xr_editor_from_identifier("PROPERTIES"));
  bScreen *screen = win ? WM_window_get_active_screen(win) : nullptr;
  ScrArea *area = screen ? screen->areabase.first() : nullptr;
  if (!area || area->spacetype != SPACE_PROPERTIES) {
    return;
  }
  SpaceProperties *sbuts = reinterpret_cast<SpaceProperties *>(area->spacedata.first());
  sbuts->mainb = tab;
  sbuts->mainbuser = tab;
  ED_area_tag_redraw(area);
}

/** Give the active object a material if it has none, so its color can be changed right away. */
static void wm_xr_menu_material_ensure(bContext *C, wmOperator *op)
{
  Main *bmain = CTX_data_main(C);
  Object *ob = CTX_data_active_object(C);
  if (!ob || !BKE_object_supports_material_slots(ob)) {
    BKE_report(op->reports, RPT_WARNING, "Select an object that can have a material");
    return;
  }
  const short slot = short(math::max(ob->actcol, 1));
  if (BKE_object_material_get(ob, slot) || !BKE_id_is_editable(bmain, &ob->id) || !ob->data ||
      !BKE_id_is_editable(bmain, ob->data))
  {
    return;
  }
  Material *ma;
  if (ob->type == OB_GREASE_PENCIL) {
    ma = BKE_gpencil_material_add(bmain, DATA_("Material"));
  }
  else {
    ma = BKE_material_add(bmain, DATA_("Material"));
    nodes::node_tree_shader_default(C, bmain, &ma->id);
  }
  /* Assigning adds a user. */
  id_us_min(&ma->id);
  BKE_object_material_assign(bmain, ob, ma, slot, BKE_MAT_ASSIGN_USERPREF);
  DEG_id_tag_update(&ob->id, ID_RECALC_GEOMETRY | ID_RECALC_SHADING);
  DEG_relations_tag_update(bmain);
  WM_event_add_notifier(C, NC_MATERIAL | NA_ADDED, ma);
  WM_event_add_notifier(C, NC_OBJECT | ND_OB_SHADING, ob);
  ED_undo_push(C, "New Material");
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name View
 * \{ */

/**
 * Settings of the VR view. It copies the shading of the viewport the session was started from
 * (#ED_view3d_xr_shading_update), so that one has to change if it is still there.
 */
void wm_xr_menu_shading_change(bContext *C, FunctionRef<void(PointerRNA &ptr)> fn)
{
  PointerRNA ptr{};
  for (bScreen &screen : CTX_data_main(C)->screens) {
    for (ScrArea &area : screen.areabase) {
      for (SpaceLink &sl : area.spacedata) {
        if (sl.spacetype == SPACE_VIEW3D) {
          View3D &v3d = reinterpret_cast<View3D &>(sl);
          if (v3d.runtime.flag & V3D_RUNTIME_XR_SESSION_ROOT) {
            ptr = RNA_pointer_create_discrete(&screen.id, RNA_View3DShading, &v3d.shading);
          }
        }
      }
    }
  }
  if (ptr.data) {
    fn(ptr);
  }
  /* Also directly: the viewport is not updated while its workspace is not visible. */
  wmWindowManager *wm = CTX_wm_manager(C);
  PointerRNA ptr_xr = RNA_pointer_create_discrete(
      &wm->id, RNA_View3DShading, &wm->xr.session_settings.shading);
  fn(ptr_xr);
  WM_event_add_notifier(C, NC_WM | ND_XR_DATA_CHANGED, nullptr);
}

static void wm_xr_menu_shading_type_set(bContext *C, wmOperator *op, const char *identifier)
{
  const Scene *scene = CTX_data_scene(C);
  if (STREQ(identifier, "RENDERED") && !BKE_scene_uses_blender_eevee(scene) &&
      !BKE_scene_uses_blender_workbench(scene))
  {
    BKE_report(op->reports, RPT_WARNING, "Rendered view in VR needs EEVEE as render engine");
    return;
  }
  wm_xr_menu_shading_change(C, [&](PointerRNA &ptr) {
    PropertyRNA *prop = RNA_struct_find_property(&ptr, "type");
    RNA_enum_set_identifier(C, &ptr, "type", identifier);
    RNA_property_update(C, &ptr, prop);
  });
}

static void wm_xr_menu_xray_toggle(bContext *C, const wmXrMenuState &menu)
{
  if (!ELEM(menu.shading, OB_WIRE, OB_SOLID)) {
    /* Only these two draw it. */
    return;
  }
  const char *identifier = (menu.shading == OB_WIRE) ? "show_xray_wireframe" : "show_xray";
  wm_xr_menu_shading_change(C, [&](PointerRNA &ptr) {
    PropertyRNA *prop = RNA_struct_find_property(&ptr, identifier);
    RNA_property_boolean_set(&ptr, prop, !menu.xray);
    RNA_property_update(C, &ptr, prop);
  });
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Commands
 * \{ */

static void wm_xr_menu_mode_toggle(bContext *C, wmOperator *op)
{
  const Object *ob = CTX_data_active_object(C);
  if (!ob || !OB_TYPE_SUPPORT_EDITMODE(ob->type)) {
    BKE_report(op->reports, RPT_WARNING, "Select an object that can be edited");
    return;
  }
  wmOperatorType *ot = WM_operatortype_find("OBJECT_OT_mode_set", false);
  PointerRNA ptr = WM_operator_properties_create_ptr(ot);
  RNA_enum_set_identifier(C, &ptr, "mode", (ob->mode == OB_MODE_OBJECT) ? "EDIT" : "OBJECT");
  WM_operator_name_call_ptr(C, ot, wm::OpCallContext::ExecDefault, &ptr, nullptr);
  WM_operator_properties_free(&ptr);
}

bool wm_xr_menu_command_exec(bContext *C,
                             wmOperator *op,
                             wmXrSessionState *state,
                             const int command)
{
  if (command >= XR_UI_COMMAND_OPERATOR_FIRST &&
      command < XR_UI_COMMAND_OPERATOR_FIRST + int(ARRAY_SIZE(menu_operators)))
  {
    wm_xr_menu_operator_call(C, menu_operators[command - XR_UI_COMMAND_OPERATOR_FIRST]);
    return true;
  }

  /* The menu may be a few updates old. */
  wm_xr_menu_state_update(C, state);
  if (command >= XR_UI_COMMAND_UV_FIRST && command <= XR_UI_COMMAND_UV_LAST) {
    wm_xr_uv_action(C, op, state, eXrUvAction(command - XR_UI_COMMAND_UV_FIRST));
    return true;
  }
  const wmXrMenuState &menu = state->tools.menu;
  ToolSettings *ts = CTX_data_scene(C)->toolsettings;
  wmWindowManager *wm = CTX_wm_manager(C);

  switch (command) {
    case XR_UI_COMMAND_MODE_TOGGLE:
      wm_xr_menu_mode_toggle(C, op);
      return true;
    case XR_UI_COMMAND_SUBDIVISION:
      wm_xr_menu_modifier_change(C, op, eModifierType_Subsurf, "Subdivision Level", true);
      return true;
    case XR_UI_COMMAND_MIRROR:
      wm_xr_menu_modifier_change(C, op, eModifierType_Mirror, "Mirror Modifier", !menu.use_mirror);
      return true;
    case XR_UI_COMMAND_BEVEL:
      wm_xr_menu_modifier_change(C, op, eModifierType_Bevel, "Bevel Modifier", !menu.use_bevel);
      return true;
    case XR_UI_COMMAND_SOLIDIFY:
      wm_xr_menu_modifier_change(
          C, op, eModifierType_Solidify, "Solidify Modifier", !menu.use_solidify);
      return true;
    case XR_UI_COMMAND_SHADE_SMOOTH:
      WM_operator_name_call(C,
                            menu.is_smooth ? "OBJECT_OT_shade_flat" : "OBJECT_OT_shade_smooth",
                            wm::OpCallContext::ExecDefault,
                            nullptr,
                            nullptr);
      return true;
    case XR_UI_COMMAND_MODIFIERS_EDIT:
      wm_xr_menu_properties_show(C, state, BCONTEXT_MODIFIER);
      return true;
    case XR_UI_COMMAND_MATERIAL_EDIT:
      wm_xr_menu_material_ensure(C, op);
      wm_xr_menu_properties_show(C, state, BCONTEXT_MATERIAL);
      return true;
    case XR_UI_COMMAND_PROPORTIONAL:
      if (state->tools.ctx_mode == CTX_MODE_OBJECT) {
        ts->proportional_objects = !ts->proportional_objects;
      }
      else {
        ts->proportional_edit ^= PROP_EDIT_USE;
      }
      WM_event_add_notifier(C, NC_SCENE | ND_TOOLSETTINGS, nullptr);
      return true;
    case XR_UI_COMMAND_PROPORTIONAL_CONNECTED:
      ts->proportional_edit ^= PROP_EDIT_CONNECTED;
      WM_event_add_notifier(C, NC_SCENE | ND_TOOLSETTINGS, nullptr);
      return true;
    case XR_UI_COMMAND_STROKE_ON_SURFACE:
      /* "Stroke Placement" of the header: surface, or the origin of the object. */
      ts->gpencil_v3d_align = menu.stroke_on_surface ?
                                  GP_PROJECT_VIEWSPACE :
                                  (GP_PROJECT_VIEWSPACE | GP_PROJECT_DEPTH_VIEW);
      WM_event_add_notifier(C, NC_SCENE | ND_TOOLSETTINGS, nullptr);
      return true;
    case XR_UI_COMMAND_LAYER_MENU:
      wm_xr_tool_window_key_send(state, EVT_YKEY, 0);
      return true;
    case XR_UI_COMMAND_MESH_MIRROR_X: {
      Object *ob = CTX_data_active_object(C);
      if (ob && ob->type == OB_MESH) {
        Mesh *mesh = id_cast<Mesh *>(ob->data);
        mesh->symmetry ^= ME_SYMMETRY_X;
        WM_event_add_notifier(C, NC_GEOM | ND_DATA, mesh);
      }
      return true;
    }
    case XR_UI_COMMAND_VIEW_WIREFRAME:
      wm_xr_menu_shading_type_set(C, op, "WIREFRAME");
      return true;
    case XR_UI_COMMAND_VIEW_SOLID:
      wm_xr_menu_shading_type_set(C, op, "SOLID");
      return true;
    case XR_UI_COMMAND_VIEW_MATERIAL:
      wm_xr_menu_shading_type_set(C, op, "MATERIAL");
      return true;
    case XR_UI_COMMAND_VIEW_RENDERED:
      wm_xr_menu_shading_type_set(C, op, "RENDERED");
      return true;
    case XR_UI_COMMAND_VIEW_XRAY:
      wm_xr_menu_xray_toggle(C, menu);
      return true;
    case XR_UI_COMMAND_VIEW_OBJECT_EXTRAS:
      wm->xr.session_settings.draw_flags ^= V3D_OFSDRAW_SHOW_OBJECT_EXTRAS;
      WM_event_add_notifier(C, NC_WM | ND_XR_DATA_CHANGED, nullptr);
      return true;
    case XR_UI_COMMAND_VIEW_FLOOR:
      wm->xr.session_settings.draw_flags ^= V3D_OFSDRAW_SHOW_GRIDFLOOR;
      WM_event_add_notifier(C, NC_WM | ND_XR_DATA_CHANGED, nullptr);
      return true;
    case XR_UI_COMMAND_BISECT_FILL:
      state->tools.bisect_fill = !state->tools.bisect_fill;
      return true;
    case XR_UI_COMMAND_BISECT_CLEAR:
      state->tools.bisect_clear = !state->tools.bisect_clear;
      return true;
    default:
      return false;
  }
}

bool wm_xr_menu_command_keeps_menu(const int command)
{
  if (command >= XR_UI_COMMAND_OPERATOR_FIRST &&
      command < XR_UI_COMMAND_OPERATOR_FIRST + int(ARRAY_SIZE(menu_operators)))
  {
    return menu_operators[command - XR_UI_COMMAND_OPERATOR_FIRST].keeps_menu;
  }
  if (wm_xr_object_command_keeps_menu(command)) {
    return true;
  }
  if (ELEM(command,
           XR_UI_COMMAND_UV_LIVE_UNWRAP,
           XR_UI_COMMAND_UV_GRID,
           XR_UI_COMMAND_BISECT_FILL,
           XR_UI_COMMAND_BISECT_CLEAR))
  {
    return true;
  }
  return (command >= XR_UI_COMMAND_SUBDIVISION && command <= XR_UI_COMMAND_SHADE_SMOOTH) ||
         (command >= XR_UI_COMMAND_PROPORTIONAL && command <= XR_UI_COMMAND_VIEW_FLOOR) ||
         command == XR_UI_COMMAND_STROKE_ON_SURFACE;
}

/** \} */

}  // namespace blender
