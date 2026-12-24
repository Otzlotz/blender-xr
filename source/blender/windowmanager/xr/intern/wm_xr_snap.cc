/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Geometry Snapping (experimental)
 *
 * Snapping of the VR transform tools to vertices, edges and faces, following the snap settings of
 * the scene (#ToolSettings::snap_mode, #ToolSettings::snap_flag): while grabbing, the moved point
 * (vertex, object origin or bone head) closest to the other geometry jumps onto it once they are
 * within a few centimeters (real space).
 *
 * The snapping of the desktop transform (`ED_transform_snap_object_context.hh`) finds vertices and
 * edges by their distance in pixels to the cursor of a region. In VR there is no such region and
 * the hand moves in 3D, so the distance in space is used instead, with the same BVH-trees that
 * are cached on the evaluated meshes. Instances are found through the lookup data of
 * `wm_xr_ray_cast.cc`, they only exist until the scene is evaluated again.
 */

#include <algorithm>
#include <array>
#include <memory>
#include <optional>

#include "BLI_array.hh"
#include "BLI_bounds.hh"
#include "BLI_implicit_sharing_ptr.hh"
#include "BLI_index_mask.hh"
#include "BLI_listbase.hh"
#include "BLI_map.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_vector.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_set.hh"
#include "BLI_vector.hh"

#include "BKE_attribute.hh"
#include "BKE_bvh.hh"
#include "BKE_context.hh"
#include "BKE_duplilist.hh"
#include "BKE_editmesh.hh"
#include "BKE_geometry_set_instances.hh"
#include "BKE_layer.hh"
#include "BKE_lib_id.hh"
#include "BKE_mesh.h"
#include "BKE_mesh.hh"
#include "BKE_mesh_wrapper.hh"
#include "BKE_object.hh"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_query.hh"

#include "DNA_mesh_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_view3d_types.h"

#include "GPU_viewport.hh"

#include "MEM_guardedalloc.h"

#include "WM_types.hh"

#include "bmesh.hh"

#include "wm_xr_intern.hh"

namespace blender {

/** Snap distance in real meters. */
static constexpr float snap_radius = 0.04f;

/* The kinds of elements, in the order they are preferred when several are enabled: faces are
 * always at least as close as their edges, and edges as their vertices. */
static constexpr eSnapMode snap_mode_points = SCE_SNAP_TO_VERTEX | SCE_SNAP_TO_EDGE_MIDPOINT |
                                              SCE_SNAP_TO_FACE_MIDPOINT | SCE_SNAP_TO_ORIGIN;
static constexpr eSnapMode snap_mode_edges = SCE_SNAP_TO_EDGE | SCE_SNAP_TO_EDGE_PERPENDICULAR;
static constexpr eSnapMode snap_mode_faces = SCE_SNAP_TO_FACE | SCE_SNAP_INDIVIDUAL_NEAREST |
                                             SCE_SNAP_INDIVIDUAL_PROJECT;

/** Centers of edges or faces: they are not cached on the mesh. */
struct XrSnapCenters {
  /**
   * The mesh data the centers were computed for, it changes when the object is evaluated again.
   * Not the address of the mesh, another one can get the same after this one was freed. Being a
   * user of the data makes sure that this doesn't happen here.
   */
  std::array<ImplicitSharingPtr<>, 3> mesh_data;
  bool is_valid = false;
  Array<float3> positions;
  bke::bvh::Tree tree;
};

struct XrSnapObject {
  /** Original object, its evaluated mesh is looked up on every use (it may change). */
  const Object *ob = nullptr;

  /* The mesh in edit mode: a copy of its state at the start of the grab, with trees that leave out
   * the moved (selected) and hidden elements. */
  Mesh *edit_mesh = nullptr;
  IndexMaskMemory edit_memory;
  IndexMask edit_edges;
  IndexMask edit_faces;
  std::optional<bke::bvh::Tree> edit_tree_verts;
  std::optional<bke::bvh::Tree> edit_tree_edges;
  std::optional<bke::bvh::Tree> edit_tree_faces;

  XrSnapCenters edge_centers;
  XrSnapCenters face_centers;

  ~XrSnapObject()
  {
    if (edit_mesh) {
      BKE_id_free(nullptr, edit_mesh);
    }
  }
};

struct wmXrSnapTargets {
  Vector<std::unique_ptr<XrSnapObject>> objects;

  /** Objects that create instances to snap to. */
  Set<const Object *> instancers;
  /** Moved objects, their instances move along. */
  Set<const Object *> exclude;
  /** Centers of edges and faces of instanced meshes. */
  Map<const Mesh *, std::unique_ptr<XrSnapObject>> instance_centers;
};

float wm_xr_snap_radius(const wmWindowManager *wm, const wmXrSessionState *state)
{
  return snap_radius * wm_xr_direct_scale(wm, state);
}

bool wm_xr_snap_mode_is_geometry(const eSnapMode mode)
{
  return (mode & (snap_mode_points | snap_mode_edges | snap_mode_faces)) != 0;
}

/** Is \a ob or one of its parents in \a exclude (children move with their parents)? */
static bool wm_xr_snap_object_excluded(const Object *ob, const Set<const Object *> &exclude)
{
  for (const Object *iter = ob; iter; iter = iter->parent) {
    if (exclude.contains(iter)) {
      return true;
    }
  }
  return false;
}

/** The target options of the snap settings, like `snap_object_is_snappable()`. */
static bool wm_xr_snap_base_allowed(const Base &base, const Base *base_act, const eSnapFlag flag)
{
  if ((flag & SCE_SNAP_TO_ONLY_SELECTABLE) && !(base.flag & BASE_SELECTABLE)) {
    return false;
  }
  if (!base_act || base_act->object->mode == OB_MODE_OBJECT) {
    return true;
  }
  if (&base == base_act) {
    return !(flag & SCE_SNAP_NOT_TO_ACTIVE);
  }
  return (flag & ((base.object->mode == OB_MODE_EDIT) ? SCE_SNAP_TO_INCLUDE_EDITED :
                                                        SCE_SNAP_TO_INCLUDE_NONEDITED)) != 0;
}

/** Copy the mesh in edit mode, only its elements without selected vertices are targets. */
static void wm_xr_snap_edit_mesh_init(XrSnapObject &target, BMesh *bm)
{
  Mesh *mesh = BKE_mesh_from_bmesh_for_eval_nomain(
      bm, nullptr, id_cast<const Mesh *>(target.ob->data));
  target.edit_mesh = mesh;

  Array<bool> verts_allowed(mesh->verts_num);
  Array<bool> edges_allowed(mesh->edges_num);
  Array<bool> faces_allowed(mesh->faces_num);
  auto vert_allowed = [](const BMVert *v) {
    return !BM_elem_flag_test(v, BM_ELEM_SELECT) && !BM_elem_flag_test(v, BM_ELEM_HIDDEN);
  };
  BMIter iter;
  int i;
  BMVert *v;
  BM_ITER_MESH_INDEX (v, &iter, bm, BM_VERTS_OF_MESH, i) {
    verts_allowed[i] = vert_allowed(v);
  }
  BMEdge *e;
  BM_ITER_MESH_INDEX (e, &iter, bm, BM_EDGES_OF_MESH, i) {
    edges_allowed[i] = !BM_elem_flag_test(e, BM_ELEM_HIDDEN) && vert_allowed(e->v1) &&
                       vert_allowed(e->v2);
  }
  BMFace *f;
  BM_ITER_MESH_INDEX (f, &iter, bm, BM_FACES_OF_MESH, i) {
    bool allowed = !BM_elem_flag_test(f, BM_ELEM_HIDDEN);
    BMIter viter;
    BM_ITER_ELEM (v, &viter, f, BM_VERTS_OF_FACE) {
      allowed &= vert_allowed(v);
    }
    faces_allowed[i] = allowed;
  }

  IndexMaskMemory &memory = target.edit_memory;
  const IndexMask verts = IndexMask::from_bools(verts_allowed, memory);
  target.edit_edges = IndexMask::from_bools(edges_allowed, memory);
  target.edit_faces = IndexMask::from_bools(faces_allowed, memory);
  if (!verts.is_empty()) {
    target.edit_tree_verts = bke::bvh::Tree::from_points(mesh->vert_positions(), verts);
  }
  if (!target.edit_edges.is_empty()) {
    target.edit_tree_edges = bke::bvh::Tree::from_edges(
        mesh->vert_positions(), mesh->edges(), target.edit_edges);
  }
  if (!target.edit_faces.is_empty()) {
    target.edit_tree_faces = bke::bvh::Tree::from_tris(*mesh, target.edit_faces, true);
  }
}

wmXrSnapTargets *wm_xr_snap_targets_create(bContext *C, Span<const Object *> exclude)
{
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  const View3D *v3d = CTX_wm_view3d(C);
  if (!bmain || !scene || !view_layer) {
    return nullptr;
  }
  const Vector<Object *> edit_objects = wm_xr_direct_edit_objects(C);
  const Depsgraph *depsgraph = CTX_data_ensure_evaluated_depsgraph(C);

  wmXrSnapTargets *targets = MEM_new<wmXrSnapTargets>(__func__);
  Set<const Object *> exclude_set;
  for (const Object *ob : exclude) {
    exclude_set.add(ob);
  }
  targets->exclude = exclude_set;
  for (const Object *ob : edit_objects) {
    targets->exclude.add(ob);
  }

  BKE_view_layer_synced_ensure(*bmain, scene, view_layer);
  const Base *base_act = BKE_view_layer_active_base_get(view_layer);
  for (Base &base : *BKE_view_layer_object_bases_get(view_layer)) {
    if (!BKE_base_is_visible(v3d, &base) ||
        !wm_xr_snap_base_allowed(base, base_act, scene->toolsettings->snap_flag) ||
        wm_xr_snap_object_excluded(base.object, exclude_set))
    {
      continue;
    }
    const Object *ob_eval = DEG_get_evaluated(depsgraph, base.object);
    if (ob_eval && !targets->exclude.contains(base.object) &&
        ((ob_eval->transflag & OB_DUPLI) || bke::object_has_geometry_set_instances(*ob_eval)))
    {
      targets->instancers.add(base.object);
    }
    std::unique_ptr<XrSnapObject> target = std::make_unique<XrSnapObject>();
    target->ob = base.object;
    if (base.object->type == OB_MESH && edit_objects.contains(base.object)) {
      EditMesh *em = BKE_editmesh_from_object(base.object);
      if (!em) {
        continue;
      }
      wm_xr_snap_edit_mesh_init(*target, em->bm);
    }
    targets->objects.append(std::move(target));
  }
  return targets;
}

void wm_xr_snap_targets_free(wmXrSnapTargets *targets)
{
  MEM_delete(targets);
}

/** The data the edge or face centers depend on. */
static std::array<ImplicitSharingPtr<>, 3> wm_xr_snap_mesh_data_get(const Mesh &mesh,
                                                                    const bool use_faces)
{
  auto user_add = [](const ImplicitSharingInfo *sharing_info) {
    if (sharing_info) {
      sharing_info->add_user();
    }
    return ImplicitSharingPtr<>(sharing_info);
  };
  const bke::AttributeAccessor attributes = mesh.attributes();
  return {user_add(attributes.lookup("position").sharing_info),
          user_add(attributes.lookup(use_faces ? ".corner_vert" : ".edge_verts").sharing_info),
          user_add(use_faces ? mesh.runtime->face_offsets_sharing_info : nullptr)};
}

/** Tree of the edge or face centers of \a mesh, null if there are none. */
static const bke::bvh::Tree *wm_xr_snap_centers_ensure(XrSnapObject &target,
                                                       const Mesh &mesh,
                                                       const bool use_faces)
{
  XrSnapCenters &centers = use_faces ? target.face_centers : target.edge_centers;
  std::array<ImplicitSharingPtr<>, 3> mesh_data = wm_xr_snap_mesh_data_get(mesh, use_faces);
  /* Without sharing info it is not known if the data is the same. */
  const bool is_known = mesh_data[0] && mesh_data[1] && (mesh_data[2] || !use_faces);
  if (!centers.is_valid || !is_known || centers.mesh_data != mesh_data) {
    centers.mesh_data = std::move(mesh_data);
    centers.is_valid = true;
    const Span<float3> positions = mesh.vert_positions();
    if (use_faces) {
      const OffsetIndices<int> faces = mesh.faces();
      const Span<int> corner_verts = mesh.corner_verts();
      centers.positions.reinitialize(faces.size());
      for (const int i : faces.index_range()) {
        centers.positions[i] = bke::mesh::face_center_calc(positions,
                                                           corner_verts.slice(faces[i]));
      }
    }
    else {
      const Span<int2> edges = mesh.edges();
      centers.positions.reinitialize(edges.size());
      for (const int i : edges.index_range()) {
        centers.positions[i] = math::midpoint(positions[edges[i][0]], positions[edges[i][1]]);
      }
    }
    const IndexMask mask = !target.edit_mesh ? IndexMask(centers.positions.size()) :
                           use_faces         ? target.edit_faces :
                                               target.edit_edges;
    centers.tree = mask.is_empty() ? bke::bvh::Tree() :
                                     bke::bvh::Tree::from_points(centers.positions, mask);
    if (mask.is_empty()) {
      centers.positions = {};
    }
  }
  return centers.positions.is_empty() ? nullptr : &centers.tree;
}

enum class XrSnapElem { Vert, Edge, Tri, Face };

/** A tree and what its indices refer to. */
struct XrSnapTree {
  const bke::bvh::Tree *tree;
  XrSnapElem elem;
};

/** The trees to search for the elements in \a mode. */
static Vector<XrSnapTree, 4> wm_xr_snap_trees_get(XrSnapObject &target,
                                                  const Mesh &mesh,
                                                  const eSnapMode mode)
{
  Vector<XrSnapTree, 4> trees;
  const bool is_edit = target.edit_mesh != nullptr;
  auto add_edit = [&](const std::optional<bke::bvh::Tree> &tree, const XrSnapElem elem) {
    if (tree) {
      trees.append({&*tree, elem});
    }
  };
  if ((mode & SCE_SNAP_TO_VERTEX) && mesh.verts_num > 0) {
    is_edit ? add_edit(target.edit_tree_verts, XrSnapElem::Vert) :
              trees.append({&mesh.bvh_verts(), XrSnapElem::Vert});
  }
  if ((mode & snap_mode_edges) && mesh.edges_num > 0) {
    is_edit ? add_edit(target.edit_tree_edges, XrSnapElem::Edge) :
              trees.append({&mesh.bvh_edges(), XrSnapElem::Edge});
  }
  if ((mode & snap_mode_faces) && mesh.faces_num > 0) {
    is_edit ? add_edit(target.edit_tree_faces, XrSnapElem::Tri) :
              trees.append({&mesh.bvh_tris(), XrSnapElem::Tri});
  }
  for (const bool use_faces : {false, true}) {
    if (mode & (use_faces ? SCE_SNAP_TO_FACE_MIDPOINT : SCE_SNAP_TO_EDGE_MIDPOINT)) {
      if (const bke::bvh::Tree *tree = wm_xr_snap_centers_ensure(target, mesh, use_faces)) {
        trees.append({tree, use_faces ? XrSnapElem::Face : XrSnapElem::Edge});
      }
    }
  }
  return trees;
}

/** Normal of an element (object space, not normalized). */
static float3 wm_xr_snap_normal_get(const Mesh &mesh, const XrSnapElem elem, const int index)
{
  switch (elem) {
    case XrSnapElem::Vert:
      return mesh.vert_normals()[index];
    case XrSnapElem::Edge: {
      const int2 edge = mesh.edges()[index];
      return mesh.vert_normals()[edge[0]] + mesh.vert_normals()[edge[1]];
    }
    case XrSnapElem::Tri:
      return mesh.face_normals()[mesh.corner_tri_faces()[index]];
    case XrSnapElem::Face:
      return mesh.face_normals()[index];
  }
  return float3(0.0f);
}

/** The closest pair so far. */
struct XrSnapBest {
  float dist;
  int source = -1;
  float3 target;
  /** World space, zero if unknown. */
  float3 normal;

  /** \return True if this is the best one now. */
  bool test(const int source_index, const float3 &source_co, const float3 &target_co)
  {
    const float d = math::distance(source_co, target_co);
    if (d < dist) {
      dist = d;
      source = source_index;
      target = target_co;
      normal = float3(0.0f);
      return true;
    }
    return false;
  }
};

/** Search one mesh for the elements in \a mode. */
static void wm_xr_snap_mesh_find(XrSnapObject &target,
                                 const Mesh &mesh,
                                 const float4x4 &obmat,
                                 const eSnapMode mode,
                                 const Span<float3> sources,
                                 const Bounds<float3> &sources_bounds,
                                 XrSnapBest &best)
{
  /* Skip objects that are out of reach. */
  const std::optional<Bounds<float3>> bounds = mesh.bounds_min_max();
  if (!bounds) {
    return;
  }
  const Bounds<float3> bounds_world = bounds::transform_bounds(obmat, *bounds);
  for (int axis = 0; axis < 3; axis++) {
    if (bounds_world.min[axis] > sources_bounds.max[axis] + best.dist ||
        bounds_world.max[axis] < sources_bounds.min[axis] - best.dist)
    {
      return;
    }
  }

  /* The trees are in object space. Like for the nearest face snapping of the desktop, the closest
   * element is searched there, which is only approximate for non-uniformly scaled objects. */
  float size[3];
  mat4_to_size(size, obmat.ptr());
  const float scale_min = std::min({size[0], size[1], size[2]});
  bool invertible;
  const float4x4 imat = math::invert(obmat, invertible);
  if (!invertible || scale_min < 1e-8f) {
    return;
  }

  const Vector<XrSnapTree, 4> trees = wm_xr_snap_trees_get(target, mesh, mode);
  for (const int i : sources.index_range()) {
    const float3 co = math::transform_point(imat, sources[i]);
    const float radius = best.dist / scale_min;
    if (math::distance_squared(co, math::clamp(co, bounds->min, bounds->max)) >= radius * radius) {
      continue;
    }
    for (const XrSnapTree &item : trees) {
      const std::optional<bke::bvh::ClosestPointResult> result = item.tree->closest_point(co,
                                                                                          radius);
      if (result && best.test(i, sources[i], math::transform_point(obmat, result->position))) {
        best.normal = math::normalize(math::transform_direction(
            math::transpose(imat), wm_xr_snap_normal_get(mesh, item.elem, int(result->index))));
      }
    }
  }
}

/** Search one object for the elements in \a mode. */
static void wm_xr_snap_object_find(const Depsgraph *depsgraph,
                                   XrSnapObject &target,
                                   const eSnapMode mode,
                                   const Span<float3> sources,
                                   const Bounds<float3> &sources_bounds,
                                   XrSnapBest &best)
{
  const Mesh *mesh = target.edit_mesh;
  const Object *ob = target.ob;
  if (!mesh) {
    ob = DEG_get_evaluated(depsgraph, target.ob);
    if (Mesh *mesh_eval = ob ? BKE_object_get_evaluated_mesh(ob) : nullptr) {
      /* Meshes of other objects in edit mode. */
      BKE_mesh_wrapper_ensure_mdata(mesh_eval);
      mesh = mesh_eval;
    }
    if (!ob) {
      return;
    }
  }
  const float4x4 &obmat = ob->object_to_world();

  const bool has_geometry = mesh && mesh->verts_num > 0;
  /* Empties, lights, cameras, ... have only their origin. */
  if ((mode & SCE_SNAP_TO_ORIGIN) || (!has_geometry && (mode & SCE_SNAP_TO_VERTEX))) {
    for (const int i : sources.index_range()) {
      best.test(i, sources[i], obmat.location());
    }
  }
  if (!has_geometry) {
    return;
  }

  wm_xr_snap_mesh_find(target, *mesh, obmat, mode, sources, sources_bounds, best);
}

/** Search the instances for the elements in \a mode. */
static void wm_xr_snap_instances_find(bContext *C,
                                      wmXrSessionState *state,
                                      wmXrSnapTargets &targets,
                                      const eSnapMode mode,
                                      const Span<float3> sources,
                                      const Bounds<float3> &sources_bounds,
                                      XrSnapBest &best)
{
  if (targets.instancers.is_empty()) {
    return;
  }
  Bounds<float3> reach = sources_bounds;
  reach.pad(best.dist);
  wm_xr_scene_instances_foreach(
      C,
      state,
      reach,
      [&](const Object *instancer,
          const Object *ob,
          const Mesh &mesh,
          const float4x4 &object_to_world) {
        if (!targets.instancers.contains(instancer) ||
            wm_xr_snap_object_excluded(ob, targets.exclude)) {
          return;
        }
        std::unique_ptr<XrSnapObject> &centers = targets.instance_centers.lookup_or_add_cb(
            &mesh, []() { return std::make_unique<XrSnapObject>(); });
        wm_xr_snap_mesh_find(*centers, mesh, object_to_world, mode, sources, sources_bounds, best);
      });
}

eSnapMode wm_xr_snap_targets_find(bContext *C,
                                  wmXrSessionState *state,
                                  wmXrSnapTargets *targets,
                                  const eSnapMode mode,
                                  Span<float3> sources,
                                  const float radius,
                                  int *r_source,
                                  float r_target[3],
                                  float r_normal[3])
{
  if (!targets || sources.is_empty()) {
    return SCE_SNAP_TO_NONE;
  }
  const Depsgraph *depsgraph = CTX_data_ensure_evaluated_depsgraph(C);
  const Bounds<float3> sources_bounds = *bounds::min_max(sources);

  for (const eSnapMode kind : {snap_mode_points, snap_mode_edges, snap_mode_faces}) {
    const eSnapMode kind_mode = mode & kind;
    if (kind_mode == SCE_SNAP_TO_NONE) {
      continue;
    }
    XrSnapBest best{radius};
    for (std::unique_ptr<XrSnapObject> &target : targets->objects) {
      wm_xr_snap_object_find(depsgraph, *target, kind_mode, sources, sources_bounds, best);
    }
    wm_xr_snap_instances_find(C, state, *targets, kind_mode, sources, sources_bounds, best);
    if (best.source != -1) {
      *r_source = best.source;
      copy_v3_v3(r_target, best.target);
      copy_v3_v3(r_normal, best.normal);
      return (kind == snap_mode_points) ? SCE_SNAP_TO_POINT :
             (kind == snap_mode_edges)  ? SCE_SNAP_TO_EDGE :
                                          SCE_SNAP_TO_FACE;
    }
  }
  return SCE_SNAP_TO_NONE;
}

}  // namespace blender
