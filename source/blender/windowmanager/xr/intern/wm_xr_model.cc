/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Live Modeling (experimental)
 *
 * Building blocks of the hand tools (see `wm_xr_direct.cc`) that change the real mesh while the
 * trigger is held: moving vertices with partial updates, re-running mesh operators on a copy of
 * the start state, mirrored editing and sliding a loop cut.
 */

#include <cfloat>

#include "BLI_bit_vector.hh"
#include "BLI_map.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_set.hh"
#include "BLI_task.hh"
#include "BLI_time.hh"

#include "BKE_editmesh.hh"

#include "DEG_depsgraph.hh"

#include "DNA_mesh_types.h"
#include "DNA_object_types.h"

#include "RNA_access.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "bmesh.hh"

#include "wm_xr_model.hh"

namespace blender {

/* -------------------------------------------------------------------- */
/** \name Update Rate
 * \{ */

bool XrLiveRate::is_due() const
{
  return BLI_time_now_seconds() >= this->time_next;
}

void XrLiveRate::begin()
{
  this->time_start = BLI_time_now_seconds();
}

void XrLiveRate::end()
{
  const double now = BLI_time_now_seconds();
  this->time_next = now + (now - this->time_start);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Moving Vertices
 * \{ */

static EditMesh *wm_xr_model_editmesh(Object *obedit)
{
  return (obedit && obedit->type == OB_MESH) ? BKE_editmesh_from_object(obedit) : nullptr;
}

static void wm_xr_model_tag_geometry(bContext *C, Object *obedit)
{
  DEG_id_tag_update(static_cast<ID *>(obedit->data), ID_RECALC_GEOMETRY);
  WM_event_add_notifier(C, NC_GEOM | ND_DATA, obedit->data);
}

XrMeshDeform::~XrMeshDeform()
{
  this->clear();
}

void XrMeshDeform::clear()
{
  if (partial_) {
    BM_mesh_partial_destroy(partial_);
    partial_ = nullptr;
  }
  verts_.clear();
  this->start.clear();
  obedit_ = nullptr;
  em_ = nullptr;
  bm_ = nullptr;
}

void XrMeshDeform::init(Object *obedit, const Span<BMVert *> verts)
{
  this->clear();
  EditMesh *em = wm_xr_model_editmesh(obedit);
  if (!em || verts.is_empty()) {
    return;
  }
  BMesh *bm = em->bm;
  obedit_ = obedit;
  em_ = em;
  bm_ = bm;
  totvert_ = bm->totvert;
  totface_ = bm->totface;
  verts_.extend(verts);
  for (const BMVert *v : verts) {
    this->start.append(float3(v->co));
  }

  /* The partial update needs valid indices (they stay valid without topology changes). */
  BM_mesh_elem_index_ensure(bm, BM_VERT | BM_FACE | BM_LOOP);
  BitVector<> mask(bm->totvert, false);
  for (const BMVert *v : verts) {
    mask[BM_elem_index_get(v)].set();
  }
  BMPartialUpdate_Params params{};
  params.do_normals = true;
  params.do_tessellate = true;
  partial_ = BM_mesh_partial_create_from_verts(*bm, params, mask, verts.size());
}

bool XrMeshDeform::is_valid() const
{
  const EditMesh *em = wm_xr_model_editmesh(obedit_);
  return em && em == em_ && em->bm == bm_ && em->bm->totvert == totvert_ &&
         em->bm->totface == totface_;
}

void XrMeshDeform::apply(bContext *C, const FunctionRef<float3(int index)> co_fn)
{
  if (!this->is_valid()) {
    return;
  }
  threading::parallel_for(verts_.index_range(), 4096, [&](const IndexRange range) {
    for (const int64_t i : range) {
      copy_v3_v3(verts_[i]->co, co_fn(int(i)));
    }
  });
  EditMesh *em = wm_xr_model_editmesh(obedit_);
  BM_mesh_elem_index_ensure(em->bm, BM_VERT | BM_FACE | BM_LOOP);
  BKE_editmesh_looptris_and_normals_calc_with_partial(em, em->bm, partial_);
  wm_xr_model_tag_geometry(C, obedit_);
}

void XrMeshDeform::restore(bContext *C)
{
  this->apply(C, [&](const int i) { return this->start[i]; });
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Operators on the Live Mesh
 * \{ */

bool wm_xr_model_operator_call(bContext *C,
                               const char *idname,
                               const FunctionRef<void(PointerRNA &ptr)> set_props)
{
  wmOperatorType *ot = WM_operatortype_find(idname, false);
  if (!ot) {
    return false;
  }
  PointerRNA ptr = WM_operator_properties_create_ptr(ot);
  if (set_props) {
    set_props(ptr);
  }
  const wmOperatorStatus status = WM_operator_name_call_ptr(
      C, ot, wm::OpCallContext::ExecDefault, &ptr, nullptr);
  WM_operator_properties_free(&ptr);
  return (status & OPERATOR_FINISHED) != 0;
}

XrLiveOperator::~XrLiveOperator()
{
  this->clear();
}

void XrLiveOperator::clear()
{
  for (Item &item : items_) {
    EDBM_redo_state_free(&item.backup);
  }
  items_.clear();
}

void XrLiveOperator::init(Object *obedit, const Span<Object *> objects)
{
  this->clear();
  auto add = [&](Object *ob) {
    if (EditMesh *em = wm_xr_model_editmesh(ob)) {
      items_.append({ob, em, EDBM_redo_state_store(em->bm)});
    }
  };
  add(obedit);
  for (Object *ob : objects) {
    const EditMesh *em = (ob != obedit) ? wm_xr_model_editmesh(ob) : nullptr;
    if (em && em->bm->totvertsel > 0) {
      add(ob);
    }
  }
}

bool XrLiveOperator::is_valid() const
{
  for (const Item &item : items_) {
    const EditMesh *em = wm_xr_model_editmesh(item.obedit);
    if (!em || em != item.em || !item.backup.bmcopy) {
      return false;
    }
  }
  return !items_.is_empty();
}

static void wm_xr_model_editmesh_update(Object *obedit)
{
  EDBMUpdate_Params params{};
  params.calc_looptris = true;
  params.calc_normals = false;
  params.is_destructive = true;
  EDBM_update(id_cast<Mesh *>(obedit->data), &params);
}

bool XrLiveOperator::run(bContext *C,
                         const char *idname,
                         const FunctionRef<void(PointerRNA &ptr)> set_props)
{
  if (!this->is_valid()) {
    return false;
  }
  for (Item &item : items_) {
    EditMesh *em = wm_xr_model_editmesh(item.obedit);
    EDBM_redo_state_restore(&item.backup, em, em->bm, true);
  }
  const bool finished = wm_xr_model_operator_call(C, idname, set_props);
  for (const int i : items_.index_range()) {
    /* The operator didn't update the restored mesh, or maybe not of all objects. */
    if (!finished || i > 0) {
      wm_xr_model_editmesh_update(items_[i].obedit);
    }
  }
  return finished;
}

void XrLiveOperator::restore(bContext *C)
{
  if (!this->is_valid()) {
    return;
  }
  for (Item &item : items_) {
    EditMesh *em = wm_xr_model_editmesh(item.obedit);
    EDBM_redo_state_restore(&item.backup, em, em->bm, true);
    wm_xr_model_editmesh_update(item.obedit);
    wm_xr_model_tag_geometry(C, item.obedit);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Mirror
 * \{ */

bool wm_xr_model_mirror_enabled(const Object *obedit)
{
  if (!obedit || obedit->type != OB_MESH) {
    return false;
  }
  const Mesh *mesh = id_cast<const Mesh *>(obedit->data);
  return (mesh->symmetry & (ME_SYMMETRY_X | ME_SYMMETRY_Y | ME_SYMMETRY_Z)) != 0;
}

float3 wm_xr_model_mirror_co(float3 co, const int flip, const int on_plane)
{
  for (int axis = 0; axis < 3; axis++) {
    if (on_plane & (1 << axis)) {
      co[axis] = 0.0f;
    }
    else if (flip & (1 << axis)) {
      co[axis] = -co[axis];
    }
  }
  return co;
}

bool wm_xr_model_mirror_find(Object *obedit,
                             const Span<BMVert *> verts,
                             Vector<int> &r_on_plane,
                             Vector<XrMirrorVert> &r_mirror)
{
  r_mirror.clear();
  r_on_plane.clear();
  r_on_plane.append_n_times(0, verts.size());
  EditMesh *em = wm_xr_model_editmesh(obedit);
  if (!em) {
    return true;
  }
  const Mesh *mesh = id_cast<const Mesh *>(obedit->data);
  const bool use_topology = (mesh->editflag & ME_EDIT_MIRROR_TOPO) != 0;

  Set<BMVert *> used;
  Vector<XrMirrorVert> all;
  for (const int i : verts.index_range()) {
    used.add(verts[i]);
    all.append({verts[i], i, 0});
  }
  bool overlap = false;
  for (int axis = 0; axis < 3 && !overlap; axis++) {
    if ((mesh->symmetry & (ME_SYMMETRY_X << axis)) == 0) {
      continue;
    }
    EDBM_verts_mirror_cache_begin(em, em->bm, axis, true, false, true, use_topology);
    /* Also the mirrored vertices of the previous axes, e.g. four corners with X and Y. */
    const int64_t all_num = all.size();
    for (int64_t i = 0; i < all_num; i++) {
      const XrMirrorVert item = all[i];
      BMVert *v_mirror = EDBM_verts_mirror_get(em, em->bm, item.vert);
      if (!v_mirror) {
        continue;
      }
      if (v_mirror == item.vert) {
        r_on_plane[item.source] |= (1 << axis);
      }
      else if (used.add(v_mirror)) {
        all.append({v_mirror, item.source, item.flip | (1 << axis)});
      }
      else {
        overlap = true;
      }
    }
    EDBM_verts_mirror_cache_end(em);
  }
  if (overlap) {
    r_on_plane.fill(0);
    return false;
  }
  r_mirror.extend(all.as_span().drop_front(verts.size()));
  return true;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Loop Slide
 * \{ */

void XrLoopSlide::clear()
{
  deform_.clear();
  side_a_.clear();
  side_b_.clear();
}

void XrLoopSlide::init(Object *obedit, const float3 &co_a, const float3 &co_b)
{
  this->clear();
  EditMesh *em = wm_xr_model_editmesh(obedit);
  if (!em) {
    return;
  }
  /* The new vertex on the touched edge is in its middle. */
  const float3 middle = math::midpoint(co_a, co_b);
  BMVert *v_first = nullptr;
  float best = FLT_MAX;
  BMIter iter;
  BMVert *v;
  BM_ITER_MESH (v, &iter, em->bm, BM_VERTS_OF_MESH) {
    if (!BM_elem_flag_test(v, BM_ELEM_SELECT)) {
      continue;
    }
    const float dist = math::distance_squared(float3(v->co), middle);
    if (dist < best) {
      best = dist;
      v_first = v;
    }
  }
  if (!v_first) {
    return;
  }
  struct Sides {
    BMVert *a = nullptr;
    BMVert *b = nullptr;
  };
  /* The neighbors on the crossed edge. */
  Sides sides_first;
  float best_a = FLT_MAX, best_b = FLT_MAX;
  BMEdge *e;
  BM_ITER_ELEM (e, &iter, v_first, BM_EDGES_OF_VERT) {
    BMVert *v_other = BM_edge_other_vert(e, v_first);
    if (BM_elem_flag_test(v_other, BM_ELEM_SELECT)) {
      continue;
    }
    const float dist_a = math::distance_squared(float3(v_other->co), co_a);
    const float dist_b = math::distance_squared(float3(v_other->co), co_b);
    if (dist_a < best_a) {
      best_a = dist_a;
      sides_first.a = v_other;
    }
    if (dist_b < best_b) {
      best_b = dist_b;
      sides_first.b = v_other;
    }
  }
  if (!sides_first.a || !sides_first.b || sides_first.a == sides_first.b) {
    return;
  }

  /* Walk along the cut. In the faces next to it, the neighbors on the same side share a face. */
  Map<BMVert *, Sides> sides;
  Vector<BMVert *> verts;
  sides.add(v_first, sides_first);
  verts.append(v_first);
  for (int64_t i = 0; i < verts.size(); i++) {
    BMVert *v_cut = verts[i];
    const Sides v_sides = sides.lookup(v_cut);
    BM_ITER_ELEM (e, &iter, v_cut, BM_EDGES_OF_VERT) {
      BMVert *v_next = BM_edge_other_vert(e, v_cut);
      if (!BM_elem_flag_test(e, BM_ELEM_SELECT) || !e->l || sides.contains(v_next)) {
        continue;
      }
      Sides next;
      BMLoop *l_iter = e->l;
      do {
        BMVert *side_v = l_iter->prev->v;
        BMVert *side_next = l_iter->next->next->v;
        BMVert *side_cut = (l_iter->v == v_cut) ? side_v : side_next;
        BMVert *side_other = (l_iter->v == v_cut) ? side_next : side_v;
        if (side_cut == v_sides.a) {
          next.a = side_other;
        }
        else if (side_cut == v_sides.b) {
          next.b = side_other;
        }
      } while ((l_iter = l_iter->radial_next) != e->l);
      if (next.a && next.b) {
        sides.add(v_next, next);
        verts.append(v_next);
      }
    }
  }
  for (BMVert *v_cut : verts) {
    const Sides &v_sides = sides.lookup(v_cut);
    side_a_.append(float3(v_sides.a->co));
    side_b_.append(float3(v_sides.b->co));
  }
  deform_.init(obedit, verts);
}

void XrLoopSlide::apply(bContext *C, const float factor)
{
  deform_.apply(C, [&](const int i) { return math::interpolate(side_a_[i], side_b_[i], factor); });
}

/** \} */

}  // namespace blender
