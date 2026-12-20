/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Vertex Snapping (experimental)
 *
 * Snapping of the VR transform tools to vertices (#XR_SNAP_TARGET_VERTEX): while grabbing, the
 * moved point (vertex, object origin or bone head) closest to a vertex of the other geometry jumps
 * onto it once they are within a few centimeters (real space). The targets are collected once at
 * the start of a grab into a KD-tree, so each update only searches it.
 */

#include <memory>

#include "BLI_kdtree_new.hh"
#include "BLI_listbase.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_set.hh"
#include "BLI_vector.hh"

#include "BKE_context.hh"
#include "BKE_editmesh.hh"
#include "BKE_layer.hh"
#include "BKE_mesh.hh"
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
/** Upper limit of target vertices (memory and build time at the start of a grab). */
static constexpr int snap_targets_max = 2000000;

struct wmXrSnapTargets {
  Vector<float3> points;
  std::unique_ptr<KDTree<float3>> tree;
};

float wm_xr_snap_radius(const wmWindowManager *wm, const wmXrSessionState *state)
{
  return snap_radius * wm_xr_direct_scale(wm, state);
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

wmXrSnapTargets *wm_xr_snap_targets_create(bContext *C, Span<const Object *> exclude)
{
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  const View3D *v3d = CTX_wm_view3d(C);
  if (!bmain || !scene || !view_layer) {
    return nullptr;
  }
  Depsgraph *depsgraph = CTX_data_ensure_evaluated_depsgraph(C);
  Object *obedit = CTX_data_edit_object(C);

  Set<const Object *> exclude_set;
  for (const Object *ob : exclude) {
    exclude_set.add(ob);
  }

  wmXrSnapTargets *targets = MEM_new<wmXrSnapTargets>(__func__);
  BKE_view_layer_synced_ensure(*bmain, scene, view_layer);
  for (Base &base : *BKE_view_layer_object_bases_get(view_layer)) {
    if (targets->points.size() >= snap_targets_max) {
      break;
    }
    if (!BKE_base_is_visible(v3d, &base)) {
      continue;
    }
    const Object *ob = base.object;
    if (wm_xr_snap_object_excluded(ob, exclude_set)) {
      continue;
    }
    const float4x4 &obmat = ob->object_to_world();

    /* The mesh in edit mode: its unselected vertices (the selected ones move). */
    if (ob == obedit && ob->type == OB_MESH) {
      if (EditMesh *em = BKE_editmesh_from_object(obedit)) {
        BMIter iter;
        BMVert *v;
        BM_ITER_MESH (v, &iter, em->bm, BM_VERTS_OF_MESH) {
          if (!BM_elem_flag_test(v, BM_ELEM_SELECT) && !BM_elem_flag_test(v, BM_ELEM_HIDDEN)) {
            targets->points.append(math::transform_point(obmat, float3(v->co)));
          }
        }
      }
      continue;
    }

    const Object *ob_eval = DEG_get_evaluated(depsgraph, ob);
    const Mesh *mesh = ob_eval ? BKE_object_get_evaluated_mesh(ob_eval) : nullptr;
    if (mesh && mesh->verts_num > 0) {
      const float4x4 &obmat_eval = ob_eval->object_to_world();
      const Span<float3> positions = mesh->vert_positions();
      const int64_t len = std::min<int64_t>(positions.size(),
                                            snap_targets_max - targets->points.size());
      for (const int64_t i : IndexRange(len)) {
        targets->points.append(math::transform_point(obmat_eval, positions[i]));
      }
    }
    else {
      /* Empties, lights, cameras, ...: their origin. */
      targets->points.append(obmat.location());
    }
  }

  if (!targets->points.is_empty()) {
    targets->tree = std::make_unique<KDTree<float3>>(targets->points.as_span());
  }
  return targets;
}

void wm_xr_snap_targets_free(wmXrSnapTargets *targets)
{
  MEM_delete(targets);
}

bool wm_xr_snap_targets_find(const wmXrSnapTargets *targets,
                             Span<float3> sources,
                             const float radius,
                             int *r_source,
                             float r_target[3])
{
  if (!targets || !targets->tree) {
    return false;
  }
  float best_dist_sq = radius * radius;
  int best_source = -1;
  int best_target = -1;
  for (const int i : sources.index_range()) {
    float dist_sq;
    const int index = targets->tree->find_nearest(sources[i], best_dist_sq, &dist_sq);
    if (index != -1 && dist_sq < best_dist_sq) {
      best_dist_sq = dist_sq;
      best_source = i;
      best_target = index;
    }
  }
  if (best_source == -1) {
    return false;
  }
  *r_source = best_source;
  copy_v3_v3(r_target, targets->points[best_target]);
  return true;
}

}  // namespace blender
