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
 *
 * The trees of large meshes are built in the background, there is no snapping to these meshes
 * until they are ready (a few updates later).
 */

#include <algorithm>
#include <array>
#include <atomic>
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
#include "BLI_task.hh"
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

/** Meshes with more elements get their trees in the background. */
static constexpr int snap_background_elems_min = 20000;

/**
 * The mesh in edit mode: a copy of its state at the start of the grab, with trees that leave out
 * the moved (selected) and hidden elements.
 */
struct XrSnapEditMesh {
  Mesh *mesh = nullptr;
  Array<bool> verts_allowed;
  Array<bool> edges_allowed;
  Array<bool> faces_allowed;

  /** The data below is there. */
  std::atomic<bool> is_ready = false;
  IndexMaskMemory memory;
  IndexMask edges;
  IndexMask faces;
  std::optional<bke::bvh::Tree> tree_verts;
  std::optional<bke::bvh::Tree> tree_edges;
  std::optional<bke::bvh::Tree> tree_faces;

  ~XrSnapEditMesh()
  {
    if (mesh) {
      BKE_id_free(nullptr, mesh);
    }
  }

  void trees_build();
};

/** Centers of edges or faces: they are not cached on the mesh. */
struct XrSnapCenters {
  /**
   * The mesh data the centers were computed for, it changes when the object is evaluated again.
   * Not the address of the mesh, another one can get the same after this one was freed. Being a
   * user of the data makes sure that this doesn't happen here.
   */
  std::array<ImplicitSharingPtr<>, 3> mesh_data;

  /** One of these is what the centers are computed from. */
  Mesh *mesh_copy = nullptr;
  std::shared_ptr<const XrSnapEditMesh> edit;

  /** The data below is there. */
  std::atomic<bool> is_ready = false;
  Array<float3> positions;
  bke::bvh::Tree tree;

  ~XrSnapCenters()
  {
    if (mesh_copy) {
      BKE_id_free(nullptr, mesh_copy);
    }
  }

  void build(const Mesh &mesh, bool use_faces);
};

struct XrSnapObject {
  /** Original object, its evaluated mesh is looked up on every use (it may change). */
  const Object *ob = nullptr;

  /** Only for the mesh in edit mode, and objects that are targets as they were at the start. */
  std::shared_ptr<XrSnapEditMesh> edit;
  /** Matrix at the start, if the object moves away from its geometry. */
  std::optional<float4x4> object_to_world;

  std::shared_ptr<XrSnapCenters> edge_centers;
  std::shared_ptr<XrSnapCenters> face_centers;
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

void XrSnapEditMesh::trees_build()
{
  const IndexMask verts = IndexMask::from_bools(verts_allowed, memory);
  edges = IndexMask::from_bools(edges_allowed, memory);
  faces = IndexMask::from_bools(faces_allowed, memory);
  if (!verts.is_empty()) {
    tree_verts = bke::bvh::Tree::from_points(mesh->vert_positions(), verts);
  }
  if (!edges.is_empty()) {
    tree_edges = bke::bvh::Tree::from_edges(mesh->vert_positions(), mesh->edges(), edges);
  }
  if (!faces.is_empty()) {
    tree_faces = bke::bvh::Tree::from_tris(*mesh, faces, true);
  }
  /* For #wm_xr_snap_normal_get. */
  mesh->vert_normals();
  mesh->face_normals();
  mesh->corner_tri_faces();
  is_ready = true;
}

/** Copy the mesh in edit mode, only its elements without selected vertices are targets. */
static void wm_xr_snap_edit_mesh_init(bContext *C,
                                      wmXrSessionState *state,
                                      XrSnapObject &target,
                                      BMesh *bm)
{
  std::shared_ptr<XrSnapEditMesh> edit = std::make_shared<XrSnapEditMesh>();
  target.edit = edit;
  edit->mesh = BKE_mesh_from_bmesh_for_eval_nomain(
      bm, nullptr, id_cast<const Mesh *>(target.ob->data));

  edit->verts_allowed.reinitialize(bm->totvert);
  edit->edges_allowed.reinitialize(bm->totedge);
  edit->faces_allowed.reinitialize(bm->totface);
  auto vert_allowed = [](const BMVert *v) {
    return !BM_elem_flag_test(v, BM_ELEM_SELECT) && !BM_elem_flag_test(v, BM_ELEM_HIDDEN);
  };
  BM_mesh_elem_table_ensure(bm, BM_VERT | BM_EDGE | BM_FACE);
  threading::parallel_for(IndexRange(bm->totvert), 4096, [&](const IndexRange range) {
    for (const int i : range) {
      edit->verts_allowed[i] = vert_allowed(BM_vert_at_index(bm, i));
    }
  });
  threading::parallel_for(IndexRange(bm->totedge), 4096, [&](const IndexRange range) {
    for (const int i : range) {
      const BMEdge *e = BM_edge_at_index(bm, i);
      edit->edges_allowed[i] = !BM_elem_flag_test(e, BM_ELEM_HIDDEN) && vert_allowed(e->v1) &&
                               vert_allowed(e->v2);
    }
  });
  threading::parallel_for(IndexRange(bm->totface), 4096, [&](const IndexRange range) {
    for (const int i : range) {
      BMFace *f = BM_face_at_index(bm, i);
      bool allowed = !BM_elem_flag_test(f, BM_ELEM_HIDDEN);
      BMIter iter;
      BMVert *v;
      BM_ITER_ELEM (v, &iter, f, BM_VERTS_OF_FACE) {
        allowed &= vert_allowed(v);
      }
      edit->faces_allowed[i] = allowed;
    }
  });

  if (std::max(bm->totvert, bm->totedge) < snap_background_elems_min) {
    edit->trees_build();
  }
  else {
    wm_xr_scene_background_run(C, state, [edit]() { edit->trees_build(); });
  }
}

/** Copy the evaluated mesh of an object whose origin moves, all of it is a target. */
static bool wm_xr_snap_frozen_mesh_init(bContext *C,
                                        wmXrSessionState *state,
                                        XrSnapObject &target,
                                        const Object &ob_eval)
{
  const Mesh *mesh = BKE_object_get_evaluated_mesh(&ob_eval);
  if (!mesh || mesh->verts_num == 0) {
    return false;
  }
  std::shared_ptr<XrSnapEditMesh> edit = std::make_shared<XrSnapEditMesh>();
  target.edit = edit;
  target.object_to_world = ob_eval.object_to_world();
  edit->mesh = BKE_mesh_copy_for_eval(*mesh);
  edit->verts_allowed.reinitialize(mesh->verts_num);
  edit->edges_allowed.reinitialize(mesh->edges_num);
  edit->faces_allowed.reinitialize(mesh->faces_num);
  edit->verts_allowed.fill(true);
  edit->edges_allowed.fill(true);
  edit->faces_allowed.fill(true);
  if (std::max(mesh->verts_num, mesh->edges_num) < snap_background_elems_min) {
    edit->trees_build();
  }
  else {
    wm_xr_scene_background_run(C, state, [edit]() { edit->trees_build(); });
  }
  return true;
}

wmXrSnapTargets *wm_xr_snap_targets_create(bContext *C,
                                           wmXrSessionState *state,
                                           Span<const Object *> exclude,
                                           Span<const Object *> frozen)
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
  for (const Object *ob : frozen) {
    exclude_set.add(ob);
    const Object *ob_eval = DEG_get_evaluated(depsgraph, ob);
    std::unique_ptr<XrSnapObject> target = std::make_unique<XrSnapObject>();
    target->ob = ob;
    if (ob_eval && wm_xr_snap_frozen_mesh_init(C, state, *target, *ob_eval)) {
      targets->objects.append(std::move(target));
    }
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
      wm_xr_snap_edit_mesh_init(C, state, *target, em->bm);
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

void XrSnapCenters::build(const Mesh &mesh, const bool use_faces)
{
  const Span<float3> vert_positions = mesh.vert_positions();
  if (use_faces) {
    const OffsetIndices<int> faces = mesh.faces();
    const Span<int> corner_verts = mesh.corner_verts();
    positions.reinitialize(faces.size());
    threading::parallel_for(faces.index_range(), 4096, [&](const IndexRange range) {
      for (const int i : range) {
        positions[i] = bke::mesh::face_center_calc(vert_positions, corner_verts.slice(faces[i]));
      }
    });
  }
  else {
    const Span<int2> edges = mesh.edges();
    positions.reinitialize(edges.size());
    threading::parallel_for(edges.index_range(), 4096, [&](const IndexRange range) {
      for (const int i : range) {
        positions[i] = math::midpoint(vert_positions[edges[i][0]], vert_positions[edges[i][1]]);
      }
    });
  }
  const IndexMask mask = !edit     ? IndexMask(positions.size()) :
                         use_faces ? edit->faces :
                                     edit->edges;
  if (mask.is_empty()) {
    positions = {};
  }
  else {
    tree = bke::bvh::Tree::from_points(positions, mask);
  }
  is_ready = true;
}

/** Tree of the edge or face centers of \a mesh, null if there are none or not yet. */
static const bke::bvh::Tree *wm_xr_snap_centers_ensure(bContext *C,
                                                       wmXrSessionState *state,
                                                       XrSnapObject &target,
                                                       const Mesh &mesh,
                                                       const bool use_faces)
{
  std::shared_ptr<XrSnapCenters> &centers = use_faces ? target.face_centers : target.edge_centers;
  std::array<ImplicitSharingPtr<>, 3> mesh_data = wm_xr_snap_mesh_data_get(mesh, use_faces);
  /* Without sharing info it is not known if the data is the same. */
  const bool is_known = mesh_data[0] && mesh_data[1] && (mesh_data[2] || !use_faces);
  if (!centers || !is_known || centers->mesh_data != mesh_data) {
    if (centers && !centers->is_ready) {
      /* The mesh changes faster than its centers are computed. */
      return nullptr;
    }
    centers = std::make_shared<XrSnapCenters>();
    centers->mesh_data = std::move(mesh_data);
    centers->edit = target.edit;
    if (!is_known || mesh.edges_num < snap_background_elems_min) {
      centers->build(mesh, use_faces);
    }
    else {
      if (!target.edit) {
        centers->mesh_copy = BKE_mesh_copy_for_eval(mesh);
      }
      wm_xr_scene_background_run(C, state, [centers, use_faces]() {
        centers->build(centers->edit ? *centers->edit->mesh : *centers->mesh_copy, use_faces);
      });
    }
  }
  if (!centers->is_ready || centers->positions.is_empty()) {
    return nullptr;
  }
  return &centers->tree;
}

enum class XrSnapElem { Vert, Edge, Tri, Face };

/** A tree and what its indices refer to. */
struct XrSnapTree {
  const bke::bvh::Tree *tree;
  XrSnapElem elem;
};

/** The trees to search for the elements in \a mode. */
static Vector<XrSnapTree, 4> wm_xr_snap_trees_get(bContext *C,
                                                  wmXrSessionState *state,
                                                  XrSnapObject &target,
                                                  const Mesh &mesh,
                                                  const eSnapMode mode)
{
  Vector<XrSnapTree, 4> trees;
  if (const XrSnapEditMesh *edit = target.edit.get()) {
    if (!edit->is_ready) {
      return trees;
    }
    if ((mode & SCE_SNAP_TO_VERTEX) && edit->tree_verts) {
      trees.append({&*edit->tree_verts, XrSnapElem::Vert});
    }
    if ((mode & snap_mode_edges) && edit->tree_edges) {
      trees.append({&*edit->tree_edges, XrSnapElem::Edge});
    }
    if ((mode & snap_mode_faces) && edit->tree_faces) {
      trees.append({&*edit->tree_faces, XrSnapElem::Tri});
    }
  }
  else {
    if ((mode & SCE_SNAP_TO_VERTEX) && mesh.verts_num > 0 &&
        wm_xr_scene_mesh_tree_ready(C, state, mesh, XR_MESH_TREE_VERTS))
    {
      trees.append({&mesh.bvh_verts(), XrSnapElem::Vert});
    }
    if ((mode & snap_mode_edges) && mesh.edges_num > 0 &&
        wm_xr_scene_mesh_tree_ready(C, state, mesh, XR_MESH_TREE_EDGES))
    {
      trees.append({&mesh.bvh_edges(), XrSnapElem::Edge});
    }
    if ((mode & snap_mode_faces) && mesh.faces_num > 0 &&
        wm_xr_scene_mesh_tree_ready(C, state, mesh, XR_MESH_TREE_TRIS))
    {
      trees.append({&mesh.bvh_tris(), XrSnapElem::Tri});
    }
  }
  for (const bool use_faces : {false, true}) {
    if (mode & (use_faces ? SCE_SNAP_TO_FACE_MIDPOINT : SCE_SNAP_TO_EDGE_MIDPOINT)) {
      if (const bke::bvh::Tree *tree = wm_xr_snap_centers_ensure(
              C, state, target, mesh, use_faces))
      {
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
static void wm_xr_snap_mesh_find(bContext *C,
                                 wmXrSessionState *state,
                                 XrSnapObject &target,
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

  const Vector<XrSnapTree, 4> trees = wm_xr_snap_trees_get(C, state, target, mesh, mode);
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
static void wm_xr_snap_object_find(bContext *C,
                                   wmXrSessionState *state,
                                   const Depsgraph *depsgraph,
                                   XrSnapObject &target,
                                   const eSnapMode mode,
                                   const Span<float3> sources,
                                   const Bounds<float3> &sources_bounds,
                                   XrSnapBest &best)
{
  const Mesh *mesh = target.edit ? target.edit->mesh : nullptr;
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
  const float4x4 obmat = target.object_to_world.value_or(ob->object_to_world());

  const bool has_geometry = mesh && mesh->verts_num > 0;
  /* Empties, lights, cameras, ... have only their origin. */
  if (((mode & SCE_SNAP_TO_ORIGIN) && !target.object_to_world) ||
      (!has_geometry && (mode & SCE_SNAP_TO_VERTEX)))
  {
    for (const int i : sources.index_range()) {
      best.test(i, sources[i], obmat.location());
    }
  }
  if (!has_geometry) {
    return;
  }

  wm_xr_snap_mesh_find(C, state, target, *mesh, obmat, mode, sources, sources_bounds, best);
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
        wm_xr_snap_mesh_find(
            C, state, *centers, mesh, object_to_world, mode, sources, sources_bounds, best);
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
      wm_xr_snap_object_find(
          C, state, depsgraph, *target, kind_mode, sources, sources_bounds, best);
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
