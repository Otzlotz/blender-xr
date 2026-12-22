/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Scene Queries (experimental)
 *
 * What the controllers point at and touch is looked up on every update, for every controller.
 * Testing all objects or all elements of the mesh in edit mode each time takes longer than a VR
 * frame in large scenes. So the bounding boxes of the objects are kept in BVH trees until the
 * evaluated scene changes, and the elements of meshes in edit mode until their geometry changes.
 */

#include <algorithm>
#include <cmath>
#include <memory>

#include "BLI_array.hh"
#include "BLI_bounds.hh"
#include "BLI_function_ref.hh"
#include "BLI_kdopbvh.hh"
#include "BLI_listbase.hh"
#include "BLI_map.hh"
#include "BLI_math_geom_c.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_task.hh"
#include "BLI_vector.hh"

#include "BKE_attribute.hh"
#include "BKE_bvhutils.hh"
#include "BKE_context.hh"
#include "BKE_duplilist.hh"
#include "BKE_editmesh.hh"
#include "BKE_geometry_set_instances.hh"
#include "BKE_layer.hh"
#include "BKE_mesh_types.hh"
#include "BKE_mesh_wrapper.hh"
#include "BKE_object.hh"
#include "BKE_object_types.hh"
#include "BKE_paint.hh"
#include "BKE_paint_bvh.hh"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_query.hh"

#include "DNA_layer_types.h"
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

/** Something with a surface: an object or an instance, both evaluated. */
struct XrRayCastItem {
  const Object *ob_eval;
  const Mesh *mesh;
  float4x4 object_to_world;
  bool is_selectable;
  /** The original object if it is in sculpt mode. */
  Object *ob_sculpt;
};

/**
 * Elements of a mesh in edit mode, in world space. The trees only refer to elements by index and
 * the locations are read from the mesh, so nothing freed is accessed if a change was missed.
 */
struct XrEditMeshTrees {
  /** What this was built for. */
  uint64_t last_update_geometry = 0;
  const BMesh *bm = nullptr;
  int verts_num = 0;
  int edges_num = 0;
  int64_t tris_num = 0;
  float4x4 object_to_world;

  /** Bounds of all vertices. */
  Bounds<float3> bounds;
  std::unique_ptr<BVHTree, BVHTreeDeleter> tris;
  /** Only created when touching vertices or edges. */
  std::unique_ptr<BVHTree, BVHTreeDeleter> verts;
  std::unique_ptr<BVHTree, BVHTreeDeleter> edges;
};

/**
 * While the geometry changes on every update (a running gesture), larger meshes are not looked up
 * by the other hand: building the trees again each time would slow down the gesture.
 */
static constexpr int64_t edit_mesh_live_tris_max = 20000;

struct wmXrSceneCache {
  /** The evaluated scene this was built for. Update counts are unique among depsgraphs. */
  const Depsgraph *depsgraph = nullptr;
  uint64_t update_count = 0;

  /** #items, #objects and their trees are up to date, see #wm_xr_scene_objects_ensure. */
  bool has_objects = false;
  /** Surfaces for rays. */
  Vector<XrRayCastItem> items;
  std::unique_ptr<BVHTree, BVHTreeDeleter> items_tree;

  /** Original objects with bounds, for touching. */
  Vector<Object *> objects;
  std::unique_ptr<BVHTree, BVHTreeDeleter> objects_tree;

  /** Meshes in edit mode, by the session UID of the original object. */
  Vector<Object *> edit_objects;
  Map<uint, std::unique_ptr<XrEditMeshTrees>> edit_meshes;

  /** Sum of the selected vertices of #selection_object (object space). */
  const Object *selection_object = nullptr;
  double3 selection_sum;
  int selection_num = 0;
  /** Their extent (world space) along these axes. */
  float3x3 selection_axes;
  float3 selection_min;
  float3 selection_max;
};

/** The closest hit of a ray, \a fn sets the hit if an element is hit closer than it. */
static void wm_xr_bvhtree_ray_cast(
    const BVHTree &tree,
    const float3 &origin,
    const float3 &dir,
    const float dist_max,
    FunctionRef<void(int index, const BVHTreeRay &ray, BVHTreeRayHit &hit)> fn)
{
  BVHTreeRayHit hit{};
  hit.index = -1;
  hit.dist = dist_max;
  BLI_bvhtree_ray_cast(
      &tree,
      origin,
      dir,
      0.0f,
      &hit,
      [](void *userdata, const int index, const BVHTreeRay *ray, BVHTreeRayHit *hit) {
        (*static_cast<decltype(fn) *>(userdata))(index, *ray, *hit);
      },
      &fn);
}

/* -------------------------------------------------------------------- */
/** \name Building
 * \{ */

/** Tree of world space boxes. Boxes that are not finite are left out. */
static std::unique_ptr<BVHTree, BVHTreeDeleter> wm_xr_scene_tree_create(
    const Span<Bounds<float3>> boxes)
{
  std::unique_ptr<BVHTree, BVHTreeDeleter> tree;
  if (boxes.is_empty()) {
    return tree;
  }
  tree.reset(BLI_bvhtree_new(boxes.size(), 0.0f, 4, 6));
  if (!tree) {
    return tree;
  }
  bool is_empty = true;
  for (const int i : boxes.index_range()) {
    /* Pad for the limited precision, so flat boxes are never missed. */
    const float3 size = math::max(math::abs(boxes[i].min), math::abs(boxes[i].max));
    const float pad = math::reduce_max(size) * 1e-5f + 1e-6f;
    const float3 co[2] = {boxes[i].min - pad, boxes[i].max + pad};
    if (!std::isfinite(math::reduce_add(co[0])) || !std::isfinite(math::reduce_add(co[1]))) {
      continue;
    }
    BLI_bvhtree_insert(tree.get(), i, co[0], 2);
    is_empty = false;
  }
  if (is_empty) {
    tree.reset();
    return tree;
  }
  BLI_bvhtree_balance(tree.get());
  return tree;
}

static void wm_xr_scene_item_add(wmXrSceneCache &cache,
                                 Vector<Bounds<float3>> &boxes,
                                 const Object *ob_eval,
                                 const ID *data,
                                 const float4x4 &object_to_world,
                                 const bool is_selectable,
                                 Object *ob_sculpt)
{
  if (!data || GS(data->name) != ID_ME || (ob_eval->visibility_flag & OB_HIDE_SURFACE_PICK)) {
    return;
  }
  const Mesh *mesh = id_cast<const Mesh *>(data);
  if (mesh->faces_num == 0 || mesh->runtime->wrapper_type == ME_WRAPPER_TYPE_BMESH) {
    return;
  }
  const std::optional<Bounds<float3>> bounds = mesh->bounds_min_max();
  if (!bounds) {
    return;
  }
  cache.items.append({ob_eval, mesh, object_to_world, is_selectable, ob_sculpt});
  boxes.append(bounds::transform_bounds(object_to_world, *bounds));
}

/**
 * Update the cache for the current state of the scene, if it changed.
 */
static wmXrSceneCache *wm_xr_scene_cache_ensure(bContext *C, wmXrSessionState *state)
{
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  if (!bmain || !scene || !view_layer) {
    return nullptr;
  }
  /* This also makes sure that nothing in the cache was freed since the last evaluation: any
   * change of the data or the relations is tagged and increases the update count. */
  Depsgraph *depsgraph = CTX_data_ensure_evaluated_depsgraph(C);
  if (!depsgraph) {
    return nullptr;
  }
  if (!state->scene_cache) {
    state->scene_cache = MEM_new<wmXrSceneCache>(__func__);
  }
  wmXrSceneCache &cache = *state->scene_cache;
  const uint64_t update_count = DEG_get_update_count(depsgraph);
  if (cache.depsgraph == depsgraph && cache.update_count == update_count) {
    return &cache;
  }
  cache.depsgraph = depsgraph;
  cache.update_count = update_count;
  cache.has_objects = false;
  cache.selection_object = nullptr;

  cache.edit_objects.clear();
  BKE_view_layer_synced_ensure(*bmain, scene, view_layer);
  const View3D *v3d_none = nullptr;
  for (Base &base : *BKE_view_layer_object_bases_get(view_layer)) {
    Object *ob = base.object;
    if (ob->type == OB_MESH && (ob->mode & OB_MODE_EDIT) && BASE_VISIBLE(v3d_none, &base) &&
        BKE_editmesh_from_object(ob))
    {
      cache.edit_objects.append(ob);
    }
  }
  cache.edit_meshes.remove_if([&](const auto item) {
    return std::none_of(cache.edit_objects.begin(),
                        cache.edit_objects.end(),
                        [&](const Object *ob) { return ob->id.session_uid == item.key; });
  });
  return &cache;
}

/**
 * Update the objects in \a cache (from #wm_xr_scene_cache_ensure), if the scene changed. Not done
 * right away, the tools for edit and pose mode don't need them.
 * \note The same objects are used as by #ed::transform::snap_object_project_ray().
 */
static void wm_xr_scene_objects_ensure(bContext *C, wmXrSceneCache &cache)
{
  if (cache.has_objects) {
    return;
  }
  cache.has_objects = true;
  cache.items.clear();
  cache.objects.clear();

  Vector<Bounds<float3>> item_boxes;
  Vector<Bounds<float3>> object_boxes;
  DupliList duplilist;

  Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  Depsgraph *depsgraph = CTX_data_depsgraph_pointer(C);
  BKE_view_layer_synced_ensure(*CTX_data_main(C), scene, view_layer);
  const View3D *v3d_none = nullptr;
  for (Base &base : *BKE_view_layer_object_bases_get(view_layer)) {
    if (!BASE_VISIBLE(v3d_none, &base)) {
      continue;
    }
    Object *ob = base.object;
    const bool is_selectable = (base.flag & BASE_SELECTABLE) != 0;

    if (const std::optional<Bounds<float3>> bounds = BKE_object_boundbox_eval_cached_get(ob)) {
      cache.objects.append(ob);
      object_boxes.append(bounds::transform_bounds(ob->object_to_world(), *bounds));
    }

    Object *ob_eval = DEG_get_evaluated(depsgraph, ob);
    if (!ob_eval) {
      continue;
    }
    if ((ob_eval->transflag & OB_DUPLI) || bke::object_has_geometry_set_instances(*ob_eval)) {
      object_duplilist(depsgraph, ob_eval, nullptr, duplilist);
      for (const DupliObject &dupli : duplilist) {
        const ID *data = dupli.ob_data;
        if (data && GS(data->name) == ID_ME) {
          data = &BKE_mesh_wrapper_ensure_subdivision(id_cast<Mesh *>(dupli.ob_data))->id;
        }
        wm_xr_scene_item_add(
            cache, item_boxes, dupli.ob, data, float4x4(dupli.mat), is_selectable, nullptr);
      }
      duplilist.clear();
    }

    if (ELEM(ob_eval->type, OB_MESH, OB_CURVES_LEGACY, OB_SURF) &&
        BKE_object_is_in_editmode(ob_eval))
    {
      /* Meshes in edit mode are in #wmXrSceneCache.edit_meshes. */
      continue;
    }
    const Mesh *mesh = BKE_object_get_evaluated_mesh(ob_eval);
    wm_xr_scene_item_add(cache,
                         item_boxes,
                         ob_eval,
                         mesh ? &mesh->id : static_cast<const ID *>(ob_eval->data),
                         ob_eval->object_to_world(),
                         is_selectable,
                         (ob->mode & OB_MODE_SCULPT) ? ob : nullptr);
  }

  cache.items_tree = wm_xr_scene_tree_create(item_boxes);
  cache.objects_tree = wm_xr_scene_tree_create(object_boxes);
}

void wm_xr_scene_cache_free(wmXrSessionState *state)
{
  MEM_SAFE_DELETE(state->scene_cache);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Meshes in Edit Mode
 * \{ */

static float3 wm_xr_edit_vert_world(const XrEditMeshTrees &trees, const BMVert *v)
{
  return math::transform_point(trees.object_to_world, float3(v->co));
}

/**
 * The trees of an object in edit mode, updated if its geometry changed.
 * \return Null if there is nothing to look up (see #edit_mesh_live_tris_max).
 */
static XrEditMeshTrees *wm_xr_edit_mesh_ensure(bContext *C,
                                               wmXrSceneCache &cache,
                                               Object *obedit,
                                               const bool allow_rebuild)
{
  EditMesh *em = BKE_editmesh_from_object(obedit);
  const Object *ob_eval = DEG_get_evaluated(CTX_data_depsgraph_pointer(C), obedit);
  if (!em || !em->bm || !ob_eval || !cache.edit_objects.contains(obedit)) {
    return nullptr;
  }
  BMesh *bm = em->bm;
  const uint64_t last_update_geometry = ob_eval->runtime->last_update_geometry;
  std::unique_ptr<XrEditMeshTrees> &trees_ptr = cache.edit_meshes.lookup_or_add_default(
      obedit->id.session_uid);
  if (trees_ptr && trees_ptr->last_update_geometry == last_update_geometry &&
      trees_ptr->bm == bm && trees_ptr->verts_num == bm->totvert &&
      trees_ptr->edges_num == bm->totedge && trees_ptr->tris_num == em->looptris.size() &&
      trees_ptr->object_to_world == obedit->object_to_world())
  {
    return trees_ptr.get();
  }
  if (!allow_rebuild && em->looptris.size() > edit_mesh_live_tris_max) {
    return nullptr;
  }

  trees_ptr = std::make_unique<XrEditMeshTrees>();
  XrEditMeshTrees &trees = *trees_ptr;
  trees.last_update_geometry = last_update_geometry;
  trees.bm = bm;
  trees.verts_num = bm->totvert;
  trees.edges_num = bm->totedge;
  trees.tris_num = em->looptris.size();
  trees.object_to_world = obedit->object_to_world();
  if (bm->totvert == 0) {
    return &trees;
  }

  BM_mesh_elem_index_ensure(bm, BM_VERT);
  BM_mesh_elem_table_ensure(bm, BM_VERT);
  Array<float3> positions(bm->totvert);
  threading::parallel_for(positions.index_range(), 4096, [&](const IndexRange range) {
    for (const int i : range) {
      positions[i] = wm_xr_edit_vert_world(trees, BM_vert_at_index(bm, i));
    }
  });
  trees.bounds = *bounds::min_max(positions.as_span());

  if (!em->looptris.is_empty()) {
    trees.tris.reset(BLI_bvhtree_new(em->looptris.size(), 0.0f, 2, 6));
    bool is_empty = true;
    for (const int i : em->looptris.index_range()) {
      const std::array<BMLoop *, 3> &tri = em->looptris[i];
      if (BM_elem_flag_test(tri[0]->f, BM_ELEM_HIDDEN)) {
        continue;
      }
      const float3 co[3] = {positions[BM_elem_index_get(tri[0]->v)],
                            positions[BM_elem_index_get(tri[1]->v)],
                            positions[BM_elem_index_get(tri[2]->v)]};
      BLI_bvhtree_insert(trees.tris.get(), i, co[0], 3);
      is_empty = false;
    }
    if (is_empty) {
      trees.tris.reset();
    }
    else {
      BLI_bvhtree_balance(trees.tris.get());
    }
  }
  return &trees;
}

static const BVHTree *wm_xr_edit_mesh_verts_ensure(XrEditMeshTrees &trees, BMesh *bm)
{
  BM_mesh_elem_table_ensure(bm, BM_VERT);
  if (!trees.verts && bm->totvert > 0) {
    trees.verts.reset(BLI_bvhtree_new(bm->totvert, 0.0f, 2, 6));
    /* Hidden vertices are skipped in the lookup, there may be no others. */
    for (const int i : IndexRange(bm->totvert)) {
      BLI_bvhtree_insert(
          trees.verts.get(), i, wm_xr_edit_vert_world(trees, BM_vert_at_index(bm, i)), 1);
    }
    BLI_bvhtree_balance(trees.verts.get());
  }
  return trees.verts.get();
}

static const BVHTree *wm_xr_edit_mesh_edges_ensure(XrEditMeshTrees &trees, BMesh *bm)
{
  BM_mesh_elem_table_ensure(bm, BM_EDGE);
  if (!trees.edges && bm->totedge > 0) {
    trees.edges.reset(BLI_bvhtree_new(bm->totedge, 0.0f, 2, 6));
    for (const int i : IndexRange(bm->totedge)) {
      const BMEdge *e = BM_edge_at_index(bm, i);
      const float3 co[2] = {wm_xr_edit_vert_world(trees, e->v1),
                            wm_xr_edit_vert_world(trees, e->v2)};
      BLI_bvhtree_insert(trees.edges.get(), i, co[0], 2);
    }
    BLI_bvhtree_balance(trees.edges.get());
  }
  return trees.edges.get();
}

BMElem *wm_xr_scene_edit_mesh_nearest(bContext *C,
                                      wmXrSessionState *state,
                                      Object *obedit,
                                      const char elem_type,
                                      const float co[3],
                                      const float radius,
                                      const bool allow_rebuild,
                                      float r_location[3])
{
  wmXrSceneCache *cache = wm_xr_scene_cache_ensure(C, state);
  XrEditMeshTrees *trees = cache ? wm_xr_edit_mesh_ensure(C, *cache, obedit, allow_rebuild) :
                                   nullptr;
  if (!trees || trees->verts_num == 0) {
    return nullptr;
  }
  /* Mostly the hand is not near the mesh, then the other trees are not needed. */
  const float3 center(co);
  if (math::distance_squared(math::clamp(center, trees->bounds.min, trees->bounds.max), center) >
      radius * radius)
  {
    return nullptr;
  }

  EditMesh *em = BKE_editmesh_from_object(obedit);
  BMesh *bm = em->bm;
  const BVHTree *tree = (elem_type == BM_VERT) ? wm_xr_edit_mesh_verts_ensure(*trees, bm) :
                        (elem_type == BM_EDGE) ? wm_xr_edit_mesh_edges_ensure(*trees, bm) :
                                                 trees->tris.get();
  if (!tree) {
    return nullptr;
  }

  /* Closest point of an element, false if it is hidden. */
  auto closest_get = [&](const int index, float3 &r_closest) {
    if (elem_type == BM_VERT) {
      const BMVert *v = BM_vert_at_index(bm, index);
      r_closest = wm_xr_edit_vert_world(*trees, v);
      return !BM_elem_flag_test(v, BM_ELEM_HIDDEN);
    }
    if (elem_type == BM_EDGE) {
      const BMEdge *e = BM_edge_at_index(bm, index);
      closest_to_line_segment_v3(r_closest,
                                 center,
                                 wm_xr_edit_vert_world(*trees, e->v1),
                                 wm_xr_edit_vert_world(*trees, e->v2));
      return !BM_elem_flag_test(e, BM_ELEM_HIDDEN);
    }
    const std::array<BMLoop *, 3> &tri = em->looptris[index];
    closest_on_tri_to_point_v3(r_closest,
                               center,
                               wm_xr_edit_vert_world(*trees, tri[0]->v),
                               wm_xr_edit_vert_world(*trees, tri[1]->v),
                               wm_xr_edit_vert_world(*trees, tri[2]->v));
    return !BM_elem_flag_test(tri[0]->f, BM_ELEM_HIDDEN);
  };

  BVHTreeNearest nearest{};
  nearest.index = -1;
  nearest.dist_sq = radius * radius;
  BLI_bvhtree_find_nearest(
      tree,
      co,
      &nearest,
      [](void *userdata, const int index, const float co[3], BVHTreeNearest *nearest) {
        float3 closest;
        if (!(*static_cast<decltype(closest_get) *>(userdata))(index, closest)) {
          return;
        }
        const float dist_sq = math::distance_squared(closest, float3(co));
        /* The lower index for equal distances (e.g. faces next to each other). */
        if (dist_sq < nearest->dist_sq ||
            (dist_sq == nearest->dist_sq && nearest->index != -1 && index < nearest->index))
        {
          nearest->index = index;
          nearest->dist_sq = dist_sq;
          copy_v3_v3(nearest->co, closest);
        }
      },
      &closest_get);
  if (nearest.index == -1) {
    return nullptr;
  }
  copy_v3_v3(r_location, nearest.co);
  if (elem_type == BM_VERT) {
    return reinterpret_cast<BMElem *>(BM_vert_at_index(bm, nearest.index));
  }
  if (elem_type == BM_EDGE) {
    return reinterpret_cast<BMElem *>(BM_edge_at_index(bm, nearest.index));
  }
  return reinterpret_cast<BMElem *>(em->looptris[nearest.index][0]->f);
}

/** \param r_dist: Only faces closer than its value are hit. */
static BMFace *wm_xr_edit_mesh_ray_cast(const XrEditMeshTrees &trees,
                                        const EditMesh &em,
                                        const float3 &origin,
                                        const float3 &dir,
                                        float &r_dist,
                                        float r_location[3],
                                        float r_normal[3])
{
  if (!trees.tris) {
    return nullptr;
  }
  int tri_index = -1;
  wm_xr_bvhtree_ray_cast(
      *trees.tris,
      origin,
      dir,
      r_dist,
      [&](const int index, const BVHTreeRay &ray, BVHTreeRayHit &hit) {
        const std::array<BMLoop *, 3> &tri = em.looptris[index];
        if (BM_elem_flag_test(tri[0]->f, BM_ELEM_HIDDEN)) {
          return;
        }
        float dist;
        if (isect_ray_tri_watertight_v3(ray.origin,
                                        ray.isect_precalc,
                                        wm_xr_edit_vert_world(trees, tri[0]->v),
                                        wm_xr_edit_vert_world(trees, tri[1]->v),
                                        wm_xr_edit_vert_world(trees, tri[2]->v),
                                        &dist,
                                        nullptr) &&
            dist > 0.0f && dist < hit.dist)
        {
          hit.index = index;
          hit.dist = dist;
          tri_index = index;
          r_dist = dist;
        }
      });
  if (tri_index == -1) {
    return nullptr;
  }
  const std::array<BMLoop *, 3> &tri = em.looptris[tri_index];
  copy_v3_v3(r_location, origin + dir * r_dist);
  normal_tri_v3(r_normal,
                wm_xr_edit_vert_world(trees, tri[0]->v),
                wm_xr_edit_vert_world(trees, tri[1]->v),
                wm_xr_edit_vert_world(trees, tri[2]->v));
  return tri[0]->f;
}

BMFace *wm_xr_scene_edit_mesh_ray_cast(bContext *C,
                                       wmXrSessionState *state,
                                       Object *obedit,
                                       const float origin[3],
                                       const float dir[3],
                                       const bool allow_rebuild,
                                       float r_location[3])
{
  wmXrSceneCache *cache = wm_xr_scene_cache_ensure(C, state);
  const XrEditMeshTrees *trees = cache ?
                                     wm_xr_edit_mesh_ensure(C, *cache, obedit, allow_rebuild) :
                                     nullptr;
  if (!trees) {
    return nullptr;
  }
  float dist = BVH_RAYCAST_DIST_MAX;
  float normal[3];
  return wm_xr_edit_mesh_ray_cast(
      *trees, *BKE_editmesh_from_object(obedit), origin, dir, dist, r_location, normal);
}

int wm_xr_scene_edit_mesh_selection_center(bContext *C,
                                           wmXrSessionState *state,
                                           Object *obedit,
                                           const float axes[3][3],
                                           float r_center[3],
                                           float r_extent_min[3],
                                           float r_extent_max[3])
{
  wmXrSceneCache *cache = wm_xr_scene_cache_ensure(C, state);
  BMesh *bm = BKE_editmesh_from_object(obedit)->bm;
  if (!cache || bm->totvertsel == 0) {
    return 0;
  }
  const float3x3 axes_mat(axes);
  if (cache->selection_object != obedit || cache->selection_axes != axes_mat) {
    struct Sum {
      double3 co = double3(0.0);
      int num = 0;
      float3 min = float3(FLT_MAX);
      float3 max = float3(-FLT_MAX);
    };
    /* From object space to distances along the axes. */
    const float4x4 to_axes = float4x4(math::transpose(axes_mat)) * obedit->object_to_world();
    BM_mesh_elem_table_ensure(bm, BM_VERT);
    const Sum sum = threading::parallel_reduce(
        IndexRange(bm->totvert),
        8192,
        Sum(),
        [&](const IndexRange range, Sum sum) {
          for (const int i : range) {
            const BMVert *v = BM_vert_at_index(bm, i);
            if (BM_elem_flag_test(v, BM_ELEM_SELECT) && !BM_elem_flag_test(v, BM_ELEM_HIDDEN)) {
              const float3 co(v->co);
              sum.co += double3(co);
              sum.num++;
              math::min_max(math::transform_point(to_axes, co), sum.min, sum.max);
            }
          }
          return sum;
        },
        [](const Sum &a, const Sum &b) {
          return Sum{
              a.co + b.co, a.num + b.num, math::min(a.min, b.min), math::max(a.max, b.max)};
        });
    cache->selection_object = obedit;
    cache->selection_sum = sum.co;
    cache->selection_num = sum.num;
    cache->selection_axes = axes_mat;
    cache->selection_min = sum.min;
    cache->selection_max = sum.max;
  }
  if (cache->selection_num > 0) {
    copy_v3_v3(r_center,
               math::transform_point(obedit->object_to_world(),
                                     float3(cache->selection_sum / double(cache->selection_num))));
    copy_v3_v3(r_extent_min, cache->selection_min);
    copy_v3_v3(r_extent_max, cache->selection_max);
  }
  return cache->selection_num;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Queries
 * \{ */

/**
 * Cast a ray (object space) on a mesh in sculpt mode, using the tree sculpting keeps up to date.
 * The tree of the evaluated mesh would have to be built again after every stroke.
 * \param r_dist: Only hits closer than its value are used.
 * \return No value if the sculpted surface isn't the evaluated mesh (modifiers, other types).
 */
static std::optional<bool> wm_xr_ray_cast_sculpt(Object &ob,
                                                 const float3 &origin,
                                                 const float3 &dir,
                                                 float &r_dist,
                                                 float3 &r_normal)
{
  bke::pbvh::Tree *pbvh = bke::object::pbvh_get(ob);
  if (!pbvh || pbvh->type() != bke::pbvh::Type::Mesh ||
      !BKE_sculptsession_use_pbvh_draw(&ob, nullptr))
  {
    return std::nullopt;
  }
  const Mesh &mesh = *id_cast<const Mesh *>(ob.data);
  const Span<float3> positions = mesh.vert_positions();
  const OffsetIndices<int> faces = mesh.faces();
  const Span<int> corner_verts = mesh.corner_verts();
  const Span<int3> corner_tris = mesh.corner_tris();
  const VArraySpan<bool> hide_poly = *mesh.attributes().lookup<bool>(".hide_poly",
                                                                    bke::AttrDomain::Face);
  IsectRayPrecalc isect_precalc;
  isect_ray_tri_watertight_v3_precalc(&isect_precalc, dir);
  bool is_hit = false;
  bke::pbvh::raycast(
      *pbvh,
      [&](bke::pbvh::Node &node, float *tmin) {
        int vert, face;
        if (bke::pbvh::node_raycast_mesh(static_cast<const bke::pbvh::MeshNode &>(node),
                                         {},
                                         positions,
                                         faces,
                                         corner_verts,
                                         corner_tris,
                                         hide_poly,
                                         origin,
                                         dir,
                                         &isect_precalc,
                                         &r_dist,
                                         vert,
                                         face,
                                         r_normal))
        {
          is_hit = true;
          *tmin = r_dist;
        }
      },
      origin,
      dir,
      false);
  return is_hit;
}

/**
 * Cast a ray on one mesh, like the ray cast of the snapping code.
 * \param r_dist: World space distance, only hits closer than its value are used.
 */
static bool wm_xr_ray_cast_mesh(const XrRayCastItem &item,
                                const float3 &origin,
                                const float3 &dir,
                                float &r_dist,
                                float3 &r_location,
                                float3 &r_normal)
{
  const float4x4 world_to_object = math::invert(item.object_to_world);
  float3 local_origin = math::transform_point(world_to_object, origin);
  float local_scale;
  const float3 local_dir = math::normalize_and_get_length(
      math::transform_direction(world_to_object, dir), local_scale);
  if (!(local_scale > 0.0f) || !std::isfinite(local_scale)) {
    return false;
  }

  const Bounds<float3> bounds = *item.mesh->bounds_min_max();
  float offset = 0.0f;
  if (!isect_ray_aabb_v3_simple(
          local_origin, local_dir, bounds.min, bounds.max, &offset, nullptr))
  {
    return false;
  }
  /* Start close to the mesh when it is far away, for precision. */
  if (offset > 400.0f) {
    offset -= local_scale;
    local_origin += local_dir * offset;
  }
  else {
    offset = 0.0f;
  }

  if (item.ob_sculpt) {
    float dist = (r_dist == BVH_RAYCAST_DIST_MAX) ? BVH_RAYCAST_DIST_MAX :
                                                    r_dist * local_scale - offset;
    float3 normal;
    if (const std::optional<bool> is_hit = wm_xr_ray_cast_sculpt(
            *item.ob_sculpt, local_origin, local_dir, dist, normal))
    {
      if (!*is_hit) {
        return false;
      }
      r_dist = (dist + offset) / local_scale;
      r_location = math::transform_point(item.object_to_world, local_origin + local_dir * dist);
      r_normal = math::normalize(
          math::transform_direction_transposed(float3x3(world_to_object), normal));
      return true;
    }
  }

  bke::BVHTreeFromMesh data = item.mesh->bvh_corner_tris();
  if (!data.tree) {
    return false;
  }
  BVHTreeRayHit hit{};
  hit.index = -1;
  hit.dist = (r_dist == BVH_RAYCAST_DIST_MAX) ? BVH_RAYCAST_DIST_MAX :
                                                r_dist * local_scale - offset;
  if (BLI_bvhtree_ray_cast(
          data.tree, local_origin, local_dir, 0.0f, &hit, data.raycast_callback, &data) == -1)
  {
    return false;
  }
  const float dist = (hit.dist + offset) / local_scale;
  if (dist > r_dist) {
    return false;
  }
  r_dist = dist;
  r_location = math::transform_point(item.object_to_world, float3(hit.co));
  r_normal = math::normalize(
      math::transform_direction_transposed(float3x3(world_to_object), float3(hit.no)));
  return true;
}

const Object *wm_xr_scene_ray_cast(bContext *C,
                                   wmXrSessionState *state,
                                   const float origin[3],
                                   const float dir[3],
                                   const bool only_selectable,
                                   float *r_dist,
                                   float r_location[3],
                                   float r_normal[3])
{
  wmXrSceneCache *cache = wm_xr_scene_cache_ensure(C, state);
  if (!cache) {
    return nullptr;
  }
  wm_xr_scene_objects_ensure(C, *cache);
  float dist = BVH_RAYCAST_DIST_MAX;
  const Object *ob_hit = nullptr;

  if (cache->items_tree) {
    wm_xr_bvhtree_ray_cast(
        *cache->items_tree,
        origin,
        dir,
        BVH_RAYCAST_DIST_MAX,
        [&](const int index, const BVHTreeRay & /*ray*/, BVHTreeRayHit &hit) {
          const XrRayCastItem &item = cache->items[index];
          if (only_selectable && !item.is_selectable) {
            return;
          }
          float3 location, normal;
          if (wm_xr_ray_cast_mesh(item, origin, dir, dist, location, normal)) {
            copy_v3_v3(r_location, location);
            copy_v3_v3(r_normal, normal);
            ob_hit = DEG_get_original(item.ob_eval);
            hit.index = index;
            hit.dist = dist;
          }
        });
  }

  /* The meshes in edit mode as they are drawn. */
  for (Object *ob : cache->edit_objects) {
    if (only_selectable && (ob->visibility_flag & OB_HIDE_SELECT)) {
      continue;
    }
    if (const XrEditMeshTrees *trees = wm_xr_edit_mesh_ensure(C, *cache, ob, true)) {
      if (wm_xr_edit_mesh_ray_cast(*trees,
                                   *BKE_editmesh_from_object(ob),
                                   origin,
                                   dir,
                                   dist,
                                   r_location,
                                   r_normal))
      {
        ob_hit = ob;
      }
    }
  }

  if (!ob_hit) {
    return nullptr;
  }
  *r_dist = dist;
  return ob_hit;
}

void wm_xr_scene_objects_near(bContext *C,
                              wmXrSessionState *state,
                              const float co[3],
                              const float radius,
                              const FunctionRef<void(Object *ob)> fn)
{
  wmXrSceneCache *cache = wm_xr_scene_cache_ensure(C, state);
  if (!cache) {
    return;
  }
  wm_xr_scene_objects_ensure(C, *cache);
  if (!cache->objects_tree) {
    return;
  }
  Vector<int> indices;
  BLI_bvhtree_range_query_cpp(
      *cache->objects_tree,
      co,
      radius,
      [&](const int index, const float3 & /*co*/, const float /*dist_sq*/) {
        indices.append(index);
      });
  /* In the order of the view layer, so the result doesn't depend on the tree. */
  std::sort(indices.begin(), indices.end());
  for (const int index : indices) {
    fn(cache->objects[index]);
  }
}

/** \} */

}  // namespace blender
