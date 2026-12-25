/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Add and Mode Menus (experimental)
 *
 * What the "Add" and "Mode" radial menus list (see `wm_xr_ui_panel.cc`): the objects of the "Add"
 * menu of the 3D viewport in the same groups, and the modes that the active object has. Both run
 * Blender's own operators.
 */

#include "BLI_math_vector.hh"
#include "BLI_string.hh"
#include "BLI_utildefines.hh"

#include "BKE_context.hh"
#include "BKE_main.hh"
#include "BKE_report.hh"

#include "DNA_mesh_types.h"
#include "DNA_object_types.h"
#include "DNA_pointcloud_types.h"

#include "DEG_depsgraph.hh"

#include "BKE_attribute.hh"
#include "BKE_pointcloud.hh"

#include "ED_object.hh"

#include "RNA_access.hh"
#include "RNA_enum_types.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "wm_xr_intern.hh"

namespace blender {

/* -------------------------------------------------------------------- */
/** \name Add
 * \{ */

struct XrAddItem {
  eXrAddGroup group;
  const char *label;
  /** Null for the camera, which looks where the user looks. */
  const char *idname;
  /** The value of the property "type", null if there is none. */
  const char *type = nullptr;
  /** Properties for the size, as factors of the size of new objects. */
  const char *size_prop = nullptr;
  float size_factor = 0.0f;
  const char *size_prop_b = nullptr;
  float size_factor_b = 0.0f;
};

static constexpr const char *RADIUS = "radius";

static const XrAddItem add_items[] = {
    {XR_ADD_GROUP_MESH, "Cube", "MESH_OT_primitive_cube_add", nullptr, "size", 1.0f},
    {XR_ADD_GROUP_MESH, "Sphere", "MESH_OT_primitive_uv_sphere_add", nullptr, RADIUS, 0.5f},
    {XR_ADD_GROUP_MESH,
     "Cylinder",
     "MESH_OT_primitive_cylinder_add",
     nullptr,
     RADIUS,
     0.5f,
     "depth",
     1.0f},
    {XR_ADD_GROUP_MESH, "Plane", "MESH_OT_primitive_plane_add", nullptr, "size", 1.0f},
    {XR_ADD_GROUP_MESH,
     "Cone",
     "MESH_OT_primitive_cone_add",
     nullptr,
     "radius1",
     0.5f,
     "depth",
     1.0f},
    {XR_ADD_GROUP_MESH,
     "Torus",
     "MESH_OT_primitive_torus_add",
     nullptr,
     "major_radius",
     0.5f,
     "minor_radius",
     0.15f},
    {XR_ADD_GROUP_MESH, "Circle", "MESH_OT_primitive_circle_add", nullptr, RADIUS, 0.5f},
    {XR_ADD_GROUP_MESH, "Grid", "MESH_OT_primitive_grid_add", nullptr, "size", 1.0f},
    {XR_ADD_GROUP_MESH, "Quad Sphere", "MESH_OT_primitive_quad_sphere_add", nullptr, RADIUS, 0.5f},
    {XR_ADD_GROUP_MESH, "Ico Sphere", "MESH_OT_primitive_ico_sphere_add", nullptr, RADIUS, 0.5f},
    {XR_ADD_GROUP_MESH, "Monkey", "MESH_OT_primitive_monkey_add", nullptr, "size", 1.0f},

    {XR_ADD_GROUP_CURVE, "Bezier", "CURVE_OT_primitive_bezier_curve_add", nullptr, RADIUS, 0.5f},
    {XR_ADD_GROUP_CURVE, "Circle", "CURVE_OT_primitive_bezier_circle_add", nullptr, RADIUS, 0.5f},
    {XR_ADD_GROUP_CURVE,
     "Nurbs Curve",
     "CURVE_OT_primitive_nurbs_curve_add",
     nullptr,
     RADIUS,
     0.5f},
    {XR_ADD_GROUP_CURVE,
     "Nurbs Circle",
     "CURVE_OT_primitive_nurbs_circle_add",
     nullptr,
     RADIUS,
     0.5f},
    {XR_ADD_GROUP_CURVE, "Path", "CURVE_OT_primitive_nurbs_path_add", nullptr, RADIUS, 0.25f},
    {XR_ADD_GROUP_CURVE, "Hair", "OBJECT_OT_curves_empty_hair_add"},
    {XR_ADD_GROUP_CURVE, "Text", "OBJECT_OT_text_add", nullptr, RADIUS, 0.5f},

    {XR_ADD_GROUP_SURFACE,
     "Sphere",
     "SURFACE_OT_primitive_nurbs_surface_sphere_add",
     nullptr,
     RADIUS,
     0.5f},
    {XR_ADD_GROUP_SURFACE,
     "Cylinder",
     "SURFACE_OT_primitive_nurbs_surface_cylinder_add",
     nullptr,
     RADIUS,
     0.5f},
    {XR_ADD_GROUP_SURFACE,
     "Torus",
     "SURFACE_OT_primitive_nurbs_surface_torus_add",
     nullptr,
     RADIUS,
     0.5f},
    {XR_ADD_GROUP_SURFACE,
     "Patch",
     "SURFACE_OT_primitive_nurbs_surface_surface_add",
     nullptr,
     RADIUS,
     0.5f},
    {XR_ADD_GROUP_SURFACE,
     "Curve",
     "SURFACE_OT_primitive_nurbs_surface_curve_add",
     nullptr,
     RADIUS,
     0.5f},
    {XR_ADD_GROUP_SURFACE,
     "Circle",
     "SURFACE_OT_primitive_nurbs_surface_circle_add",
     nullptr,
     RADIUS,
     0.5f},

    {XR_ADD_GROUP_METABALL, "Ball", "OBJECT_OT_metaball_add", "BALL", RADIUS, 1.0f},
    {XR_ADD_GROUP_METABALL, "Capsule", "OBJECT_OT_metaball_add", "CAPSULE", RADIUS, 1.0f},
    {XR_ADD_GROUP_METABALL, "Plane", "OBJECT_OT_metaball_add", "PLANE", RADIUS, 1.0f},
    {XR_ADD_GROUP_METABALL, "Ellipsoid", "OBJECT_OT_metaball_add", "ELLIPSOID", RADIUS, 1.0f},
    {XR_ADD_GROUP_METABALL, "Cube", "OBJECT_OT_metaball_add", "CUBE", RADIUS, 1.0f},

    {XR_ADD_GROUP_GREASE_PENCIL, "Blank", "OBJECT_OT_grease_pencil_add", "EMPTY"},
    {XR_ADD_GROUP_GREASE_PENCIL, "Stroke", "OBJECT_OT_grease_pencil_add", "STROKE", RADIUS, 0.5f},
    {XR_ADD_GROUP_GREASE_PENCIL, "Monkey", "OBJECT_OT_grease_pencil_add", "MONKEY", RADIUS, 0.5f},
    {XR_ADD_GROUP_GREASE_PENCIL, "Line Art Scene", "OBJECT_OT_grease_pencil_add", "LINEART_SCENE"},
    {XR_ADD_GROUP_GREASE_PENCIL,
     "Line Art Coll.",
     "OBJECT_OT_grease_pencil_add",
     "LINEART_COLLECTION"},
    {XR_ADD_GROUP_GREASE_PENCIL,
     "Line Art Object",
     "OBJECT_OT_grease_pencil_add",
     "LINEART_OBJECT"},

    {XR_ADD_GROUP_LIGHT, "Point Light", "OBJECT_OT_light_add", "POINT"},
    {XR_ADD_GROUP_LIGHT, "Sun", "OBJECT_OT_light_add", "SUN"},
    {XR_ADD_GROUP_LIGHT, "Spot Light", "OBJECT_OT_light_add", "SPOT"},
    {XR_ADD_GROUP_LIGHT, "Area Light", "OBJECT_OT_light_add", "AREA"},
    {XR_ADD_GROUP_LIGHT, "Sphere Probe", "OBJECT_OT_lightprobe_add", "SPHERE", RADIUS, 0.5f},
    {XR_ADD_GROUP_LIGHT, "Plane Probe", "OBJECT_OT_lightprobe_add", "PLANE", RADIUS, 0.5f},
    {XR_ADD_GROUP_LIGHT, "Volume Probe", "OBJECT_OT_lightprobe_add", "VOLUME", RADIUS, 0.5f},

    {XR_ADD_GROUP_EMPTY, "Plain Axes", "OBJECT_OT_empty_add", "PLAIN_AXES", RADIUS, 0.5f},
    {XR_ADD_GROUP_EMPTY, "Arrows", "OBJECT_OT_empty_add", "ARROWS", RADIUS, 0.5f},
    {XR_ADD_GROUP_EMPTY, "Single Arrow", "OBJECT_OT_empty_add", "SINGLE_ARROW", RADIUS, 0.5f},
    {XR_ADD_GROUP_EMPTY, "Circle", "OBJECT_OT_empty_add", "CIRCLE", RADIUS, 0.5f},
    {XR_ADD_GROUP_EMPTY, "Cube", "OBJECT_OT_empty_add", "CUBE", RADIUS, 0.5f},
    {XR_ADD_GROUP_EMPTY, "Sphere", "OBJECT_OT_empty_add", "SPHERE", RADIUS, 0.5f},
    {XR_ADD_GROUP_EMPTY, "Cone", "OBJECT_OT_empty_add", "CONE", RADIUS, 0.5f},
    {XR_ADD_GROUP_EMPTY, "Image", "OBJECT_OT_empty_add", "IMAGE", RADIUS, 1.0f},

    /* The often used ones first, the others are on the second page. */
    {XR_ADD_GROUP_FORCE, "Force", "OBJECT_OT_effector_add", "FORCE", RADIUS, 0.5f},
    {XR_ADD_GROUP_FORCE, "Wind", "OBJECT_OT_effector_add", "WIND", RADIUS, 0.5f},
    {XR_ADD_GROUP_FORCE, "Vortex", "OBJECT_OT_effector_add", "VORTEX", RADIUS, 0.5f},
    {XR_ADD_GROUP_FORCE, "Turbulence", "OBJECT_OT_effector_add", "TURBULENCE", RADIUS, 0.5f},
    {XR_ADD_GROUP_FORCE, "Drag", "OBJECT_OT_effector_add", "DRAG", RADIUS, 0.5f},
    {XR_ADD_GROUP_FORCE, "Magnetic", "OBJECT_OT_effector_add", "MAGNET", RADIUS, 0.5f},
    {XR_ADD_GROUP_FORCE, "Harmonic", "OBJECT_OT_effector_add", "HARMONIC", RADIUS, 0.5f},
    {XR_ADD_GROUP_FORCE, "Curve Guide", "OBJECT_OT_effector_add", "GUIDE", RADIUS, 0.5f},
    {XR_ADD_GROUP_FORCE, "Charge", "OBJECT_OT_effector_add", "CHARGE", RADIUS, 0.5f},
    {XR_ADD_GROUP_FORCE, "Lennard-Jones", "OBJECT_OT_effector_add", "LENNARDJ", RADIUS, 0.5f},
    {XR_ADD_GROUP_FORCE, "Texture", "OBJECT_OT_effector_add", "TEXTURE", RADIUS, 0.5f},
    {XR_ADD_GROUP_FORCE, "Boid", "OBJECT_OT_effector_add", "BOID", RADIUS, 0.5f},
    {XR_ADD_GROUP_FORCE, "Fluid Flow", "OBJECT_OT_effector_add", "FLUID", RADIUS, 0.5f},

    {XR_ADD_GROUP_OTHER, "Lattice", "OBJECT_OT_add", "LATTICE", RADIUS, 1.0f},
    {XR_ADD_GROUP_OTHER, "Volume", "OBJECT_OT_volume_add"},
    {XR_ADD_GROUP_OTHER, "Point Cloud", "OBJECT_OT_pointcloud_random_add"},
    {XR_ADD_GROUP_OTHER, "Speaker", "OBJECT_OT_speaker_add"},
    {XR_ADD_GROUP_OTHER, "Instance", "OBJECT_OT_collection_instance_add"},

    /* Without a submenu. */
    {XR_ADD_GROUP_NONE, "Camera", nullptr},
    {XR_ADD_GROUP_NONE, "Armature", "OBJECT_OT_armature_add", nullptr, RADIUS, 1.0f},
};

static constexpr int add_items_per_page = 8;

/** More than this don't fit around the radial menu, together with "Back". */
static constexpr int add_items_max = 11;

const char *wm_xr_add_group_label(const eXrAddGroup group)
{
  switch (group) {
    case XR_ADD_GROUP_MESH:
      return "Mesh";
    case XR_ADD_GROUP_CURVE:
      return "Curve";
    case XR_ADD_GROUP_SURFACE:
      return "Surface";
    case XR_ADD_GROUP_METABALL:
      return "Metaball";
    case XR_ADD_GROUP_GREASE_PENCIL:
      return "Grease Pencil";
    case XR_ADD_GROUP_LIGHT:
      return "Light";
    case XR_ADD_GROUP_EMPTY:
      return "Empty";
    case XR_ADD_GROUP_FORCE:
      return "Force Field";
    case XR_ADD_GROUP_OTHER:
      return "More";
    case XR_ADD_GROUP_NONE:
      break;
  }
  return "Add";
}

static int wm_xr_add_group_count(const eXrAddGroup group)
{
  int count = 0;
  for (const XrAddItem &item : add_items) {
    count += item.group == group;
  }
  return count;
}

int wm_xr_add_pages(const eXrAddGroup group)
{
  const int count = wm_xr_add_group_count(group);
  return (count <= add_items_max) ? 1 : (count + add_items_per_page - 1) / add_items_per_page;
}

int wm_xr_add_item_get(const eXrAddGroup group,
                       const int page,
                       const int index,
                       const char **r_label)
{
  const int pages = wm_xr_add_pages(group);
  if (pages > 1 && index >= add_items_per_page) {
    return -1;
  }
  const int index_in_group = (page % pages) * add_items_per_page + index;
  int count = 0;
  for (int i = 0; i < int(ARRAY_SIZE(add_items)); i++) {
    if (add_items[i].group == group && count++ == index_in_group) {
      *r_label = add_items[i].label;
      return i;
    }
  }
  return -1;
}

/** Whether the new geometry becomes part of the edited object, like on the desktop. */
static bool wm_xr_add_is_into_edited(const Object &obedit, const eXrAddGroup group)
{
  switch (group) {
    case XR_ADD_GROUP_MESH:
      return obedit.type == OB_MESH;
    case XR_ADD_GROUP_CURVE:
      return obedit.type == OB_CURVES_LEGACY;
    case XR_ADD_GROUP_SURFACE:
      return obedit.type == OB_SURF;
    case XR_ADD_GROUP_METABALL:
      return obedit.type == OB_MBALL;
    default:
      return false;
  }
}

/** The operator adds points in a cube with an edge length of 2, and can't change that. */
static void wm_xr_add_pointcloud_scale(Object &ob, const float size)
{
  PointCloud &pointcloud = *id_cast<PointCloud *>(ob.data);
  for (float3 &position : pointcloud.positions_for_write()) {
    position *= size * 0.5f;
  }
  for (float &radius : pointcloud.radius_for_write()) {
    radius *= size * 0.5f;
  }
  pointcloud.tag_positions_changed();
  pointcloud.tag_radii_changed();
  DEG_id_tag_update(&pointcloud.id, ID_RECALC_GEOMETRY);
}

static bool wm_xr_add_item_exec(
    bContext *C, wmOperator *op, const XrAddItem &item, const float location[3], const float size)
{
  /* Most objects can only be added in object mode. Go there, as the menu is available in all. */
  Object *obedit = CTX_data_edit_object(C);
  const Object *obact = CTX_data_active_object(C);
  const bool is_hair = item.idname && STREQ(item.idname, "OBJECT_OT_curves_empty_hair_add");
  if (is_hair && (!obact || obact->type != OB_MESH)) {
    BKE_report(op->reports, RPT_WARNING, "Select the mesh that the hair should grow on");
    return false;
  }
  const bool into_edited = obedit && !is_hair && wm_xr_add_is_into_edited(*obedit, item.group) &&
                           !(item.idname && STREQ(item.idname, "OBJECT_OT_text_add"));
  if (obact && obact->mode != OB_MODE_OBJECT && !into_edited) {
    if (!ed::object::mode_set(C, OB_MODE_OBJECT)) {
      BKE_report(op->reports, RPT_WARNING, "Leave the current mode to add objects");
      return false;
    }
  }

  if (!item.idname) {
    wm_xr_animation_camera_add(C, op, location);
    return true;
  }
  wmOperatorType *ot = WM_operatortype_find(item.idname, false);
  if (!ot) {
    return false;
  }
  if (!WM_operator_poll(C, ot)) {
    BKE_reportf(op->reports, RPT_WARNING, "%s can't be added here", item.label);
    return false;
  }

  const bool is_instance = STREQ(item.idname, "OBJECT_OT_collection_instance_add");
  if (is_instance && CTX_data_main(C)->collections.is_empty()) {
    BKE_report(op->reports, RPT_WARNING, "There is no collection to add an instance of");
    return false;
  }

  PointerRNA ptr = WM_operator_properties_create_ptr(ot);
  RNA_float_set_array(&ptr, "location", location);
  RNA_enum_set_identifier(C, &ptr, "align", "WORLD");
  if (item.type) {
    RNA_enum_set_identifier(C, &ptr, "type", item.type);
  }
  if (item.size_prop) {
    RNA_float_set(&ptr, item.size_prop, size * item.size_factor);
  }
  if (item.size_prop_b) {
    RNA_float_set(&ptr, item.size_prop_b, size * item.size_factor_b);
  }
  wmOperatorStatus result = OPERATOR_CANCELLED;
  if (is_instance) {
    /* Opens a list of the collections in the VR Tool View, which is shown while it is open. */
    wm_xr_tools_tool_window_call(C, [&]() {
      result = WM_operator_name_call_ptr(C, ot, wm::OpCallContext::InvokeDefault, &ptr, nullptr);
    });
  }
  else {
    result = WM_operator_name_call_ptr(C, ot, wm::OpCallContext::ExecDefault, &ptr, nullptr);
  }
  WM_operator_properties_free(&ptr);
  if ((result & OPERATOR_FINISHED) == 0) {
    return false;
  }

  Object *ob = CTX_data_active_object(C);
  if (ob && ob->type == OB_POINTCLOUD && STREQ(item.idname, "OBJECT_OT_pointcloud_random_add")) {
    wm_xr_add_pointcloud_scale(*ob, size);
  }
  return true;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Modes
 * \{ */

int wm_xr_modes_get(const Object *ob)
{
  int modes = 0;
  if (ob) {
    for (const EnumPropertyItem &item : rna_enum_object_mode_items) {
      if (item.value != OB_MODE_OBJECT &&
          ed::object::mode_compat_test(ob, eObjectMode(item.value)))
      {
        modes |= item.value;
      }
    }
  }
  return modes;
}

int wm_xr_mode_item_get(const int modes, const int index, int *r_mode, const char **r_label)
{
  int count = 0;
  for (const int i : rna_enum_object_mode_items.index_range()) {
    const EnumPropertyItem &item = rna_enum_object_mode_items[i];
    if ((item.value != OB_MODE_OBJECT && (item.value & modes) == 0) || count++ != index) {
      continue;
    }
    *r_mode = item.value;
    /* The names in Blender, without "Mode" as this is the title of the menu. */
    switch (eObjectMode(item.value)) {
      case OB_MODE_OBJECT:
        *r_label = "Object";
        break;
      case OB_MODE_EDIT:
        *r_label = "Edit";
        break;
      case OB_MODE_POSE:
        *r_label = "Pose";
        break;
      case OB_MODE_SCULPT:
      case OB_MODE_SCULPT_GREASE_PENCIL:
      case OB_MODE_SCULPT_CURVES:
        *r_label = "Sculpt";
        break;
      case OB_MODE_PAINT_GREASE_PENCIL:
        *r_label = "Draw";
        break;
      default:
        *r_label = item.name;
        break;
    }
    return i;
  }
  return -1;
}

static void wm_xr_mode_set(bContext *C, wmOperator *op, const int index)
{
  if (!rna_enum_object_mode_items.index_range().contains(index)) {
    return;
  }
  const Object *ob = CTX_data_active_object(C);
  const eObjectMode mode = eObjectMode(rna_enum_object_mode_items[index].value);
  if (!ob) {
    BKE_report(op->reports, RPT_WARNING, "No active object to change the mode of");
    return;
  }
  wmOperatorType *ot = WM_operatortype_find("OBJECT_OT_mode_set", false);
  if (!ed::object::mode_compat_test(ob, mode) || !WM_operator_poll(C, ot)) {
    /* The menu may be a few updates old. */
    BKE_report(op->reports, RPT_WARNING, "The active object doesn't have this mode");
    return;
  }
  PointerRNA ptr = WM_operator_properties_create_ptr(ot);
  RNA_enum_set(&ptr, "mode", mode);
  WM_operator_name_call_ptr(C, ot, wm::OpCallContext::ExecDefault, &ptr, nullptr);
  WM_operator_properties_free(&ptr);
}

/** \} */

bool wm_xr_add_command_exec(
    bContext *C, wmOperator *op, const int command, const float location[3], const float size)
{
  if (command >= XR_UI_COMMAND_ADD_FIRST &&
      command < XR_UI_COMMAND_ADD_FIRST + int(ARRAY_SIZE(add_items)))
  {
    wm_xr_add_item_exec(C, op, add_items[command - XR_UI_COMMAND_ADD_FIRST], location, size);
    return true;
  }
  if (command >= XR_UI_COMMAND_MODE_SET_FIRST && command < XR_UI_COMMAND_MODE_SET_FIRST + 50) {
    wm_xr_mode_set(C, op, command - XR_UI_COMMAND_MODE_SET_FIRST);
    return true;
  }
  return false;
}

}  // namespace blender
