/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Mesh Tools (experimental)
 *
 * Mesh tools in the hand, see `wm_xr_mesh_tools.hh`. All of them but the knife run Blender's own
 * operator, so the result is the same as with these values on the desktop. The knife cuts the
 * faces along the path that was drawn with the functions the operators use too, because
 * #MESH_OT_knife_tool only works with a mouse in a flat view.
 */

#include <algorithm>
#include <cfloat>

#include <fmt/format.h>

#include "BLI_array.hh"
#include "BLI_map.hh"
#include "BLI_math_geom_c.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_rotation.hh"
#include "BLI_math_rotation_c.hh"
#include "BLI_math_vector.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_vector.hh"

#include "BKE_context.hh"
#include "BKE_editmesh.hh"

#include "DEG_depsgraph.hh"

#include "DNA_mesh_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"

#include "ED_mesh.hh"

#include "RNA_access.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "bmesh.hh"

#include "wm_xr_intern.hh"
#include "wm_xr_mesh_tools.hh"
#include "wm_xr_model.hh"

namespace blender {

/** Movement (real meters) before a tool changes the mesh, a tap with it only selects. */
static constexpr float mesh_tool_threshold = 0.01f;
/** Turning the wrist by this angle (radians) turns the spin #spin_gain times as far. */
static constexpr float spin_gain = 3.0f;
/** Smaller angles don't change the mesh, a tap with the tool only selects. */
static constexpr float spin_angle_min = DEG2RADF(4.0f);
/** The spin jumps to multiples of 45 degrees if it is this close. */
static constexpr float spin_magnet = DEG2RADF(4.0f);
/** The axis of the spin and the plane of the bisect jump to the axes if they are this close. */
static constexpr float spin_axis_magnet = DEG2RADF(12.0f);
static constexpr float bisect_magnet = DEG2RADF(7.0f);
/** The knife jumps to vertices and edges this close to it (real meters). */
static constexpr float knife_snap_radius = 0.015f;
/** A knife cut this close to the middle of an edge (0..1) jumps to it. */
static constexpr float knife_middle_magnet = 0.04f;
/** Faces the knife can skip between two events of a fast movement. */
static constexpr int knife_substeps = 24;

/* -------------------------------------------------------------------- */
/** \name Utilities
 * \{ */

float3 XrMeshToolInput::forward() const
{
  return -math::normalize(this->aim.z_axis());
}

float3 XrMeshToolInput::up() const
{
  return math::normalize(this->aim.y_axis());
}

float3 XrMeshToolInput::right() const
{
  return math::normalize(this->aim.x_axis());
}

/** The tip moved far enough, it is not just a tap. */
static bool mesh_tool_moved(const XrMeshToolInput &input)
{
  return math::distance(input.tip, input.tip_start) > mesh_tool_threshold * input.scale;
}

static BMesh *mesh_tool_bmesh(Object *obedit)
{
  const EditMesh *em = BKE_editmesh_from_object(obedit);
  return em ? em->bm : nullptr;
}

/** World space normal of an element of the mesh. */
static float3 mesh_tool_elem_normal(const Object *obedit, const BMElem *elem)
{
  float3 normal(0.0f);
  switch (elem->head.htype) {
    case BM_VERT:
      normal = float3(reinterpret_cast<const BMVert *>(elem)->no);
      break;
    case BM_EDGE: {
      const BMEdge *e = reinterpret_cast<const BMEdge *>(elem);
      normal = float3(e->v1->no) + float3(e->v2->no);
      break;
    }
    case BM_FACE:
      normal = float3(reinterpret_cast<const BMFace *>(elem)->no);
      break;
  }
  return math::normalize(
      math::transform_direction(math::transpose(obedit->world_to_object()), normal));
}

/** The vertex of an element that is closest to \a location (world space). */
static BMVert *mesh_tool_elem_vert(const Object *obedit, BMElem *elem, const float3 &location)
{
  BMVert *best = nullptr;
  float best_dist = FLT_MAX;
  auto add = [&](BMVert *v) {
    const float dist = math::distance_squared(
        math::transform_point(obedit->object_to_world(), float3(v->co)), location);
    if (dist < best_dist) {
      best_dist = dist;
      best = v;
    }
  };
  switch (elem->head.htype) {
    case BM_VERT:
      return reinterpret_cast<BMVert *>(elem);
    case BM_EDGE:
      add(reinterpret_cast<BMEdge *>(elem)->v1);
      add(reinterpret_cast<BMEdge *>(elem)->v2);
      break;
    case BM_FACE: {
      BMLoop *l_first = reinterpret_cast<BMFace *>(elem)->l_first;
      BMLoop *l_iter = l_first;
      do {
        add(l_iter->v);
      } while ((l_iter = l_iter->next) != l_first);
      break;
    }
  }
  return best;
}

static int mesh_tool_vert_index(BMesh *bm, const BMVert *v)
{
  BM_mesh_elem_index_ensure(bm, BM_VERT);
  return BM_elem_index_get(v);
}

/** Jump to the closest of \a axes (or its opposite) within \a angle_max. */
static float3 mesh_tool_axis_magnet(const float3 &dir,
                                    const Span<float3> axes,
                                    const float angle_max)
{
  float3 result = dir;
  float best = cosf(angle_max);
  for (const float3 &axis : axes) {
    const float dot = math::dot(dir, axis);
    if (fabsf(dot) > best) {
      best = fabsf(dot);
      result = (dot < 0.0f) ? -axis : axis;
    }
  }
  return result;
}

/** Axes of the world and of the active object. */
static Vector<float3> mesh_tool_axes(const bContext *C)
{
  Vector<float3> axes = {{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}};
  if (const Object *ob = CTX_data_active_object(C)) {
    const float4x4 &obmat = ob->object_to_world();
    for (const float3 &axis : {obmat.x_axis(), obmat.y_axis(), obmat.z_axis()}) {
      if (!math::is_zero(axis)) {
        axes.append(math::normalize(axis));
      }
    }
  }
  return axes;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Moving along Straight Lines
 * \{ */

/**
 * Preview for transform operators that move each vertex along a straight line, in proportion to
 * one value. The operator runs only once for each direction, then the vertices are moved directly.
 */
class XrLinearMove {
 private:
  struct Item {
    Object *obedit;
    /** Indices and movements (object space) of the moved vertices for the values 1 and -1. */
    Vector<int> verts;
    Vector<float3> plus;
    Vector<float3> minus;
    XrMeshDeform deform;
  };
  Vector<std::unique_ptr<Item>> items_;

  static Array<float3> positions(Object *obedit)
  {
    BMesh *bm = mesh_tool_bmesh(obedit);
    Array<float3> result(bm->totvert);
    BMIter iter;
    BMVert *v;
    int i;
    BM_ITER_MESH_INDEX (v, &iter, bm, BM_VERTS_OF_MESH, i) {
      result[i] = float3(v->co);
    }
    return result;
  }

 public:
  /**
   * \param run_fn: Run the operator with a value on the start state.
   * \return False if the operator doesn't work with the selection. The mesh is in the start state
   * in both cases.
   */
  bool init(bContext *C, XrLiveOperator &live, const FunctionRef<bool(float value)> run_fn)
  {
    const Vector<Object *> objects = wm_xr_direct_edit_objects(C);
    Vector<Array<float3>> plus, minus;
    bool ok = run_fn(1.0f);
    if (ok) {
      for (Object *ob : objects) {
        plus.append(positions(ob));
      }
      ok = run_fn(-1.0f);
    }
    if (ok) {
      for (Object *ob : objects) {
        minus.append(positions(ob));
      }
    }
    live.restore(C);
    if (!ok) {
      return false;
    }
    for (const int ob_index : objects.index_range()) {
      Object *ob = objects[ob_index];
      BMesh *bm = mesh_tool_bmesh(ob);
      if (plus[ob_index].size() != bm->totvert || minus[ob_index].size() != bm->totvert) {
        return false;
      }
      std::unique_ptr<Item> item = std::make_unique<Item>();
      item->obedit = ob;
      Vector<BMVert *> verts;
      BMIter iter;
      BMVert *v;
      int i;
      BM_ITER_MESH_INDEX (v, &iter, bm, BM_VERTS_OF_MESH, i) {
        const float3 co(v->co);
        if (plus[ob_index][i] != co || minus[ob_index][i] != co) {
          item->verts.append(i);
          item->plus.append(plus[ob_index][i] - co);
          item->minus.append(minus[ob_index][i] - co);
          verts.append(v);
        }
      }
      if (!verts.is_empty()) {
        item->deform.init(ob, verts);
        items_.append(std::move(item));
      }
    }
    return !items_.is_empty();
  }

  /** World space movement of a vertex for the value 1 and -1. */
  void movement(const Object *obedit, const int vert, float3 &r_plus, float3 &r_minus) const
  {
    r_plus = float3(0.0f);
    r_minus = float3(0.0f);
    for (const std::unique_ptr<Item> &item : items_) {
      const int i = (item->obedit == obedit) ? int(item->verts.first_index_of_try(vert)) : -1;
      if (i != -1) {
        r_plus = math::transform_direction(obedit->object_to_world(), item->plus[i]);
        r_minus = math::transform_direction(obedit->object_to_world(), item->minus[i]);
      }
    }
  }

  void apply(bContext *C, const float value)
  {
    for (std::unique_ptr<Item> &item : items_) {
      const Span<float3> offsets = (value < 0.0f) ? item->minus : item->plus;
      const float factor = fabsf(value);
      XrMeshDeform &deform = item->deform;
      deform.apply(C, [&](const int i) { return deform.start[i] + offsets[i] * factor; });
    }
  }
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Slide
 *
 * Selected edges slide with #TRANSFORM_OT_edge_slide, single vertices along the edge the hand
 * moves along with #TRANSFORM_OT_vert_slide.
 * \{ */

class XrMeshToolSlide : public XrMeshTool {
 private:
  XrLiveOperator &live_;
  Object *obedit_;
  float3 origin_;
  bool use_edges_ = false;
  bool is_started_ = false;
  bool is_valid_ = true;
  float value_ = 0.0f;

  /** Edges: movement of the touched location for the values 1 and -1. */
  XrLinearMove move_;
  int verts_[2];
  float edge_factor_ = 0.0f;
  float3 plus_ = float3(0.0f);
  float3 minus_ = float3(0.0f);

  /** Vertices: the edges (world space) of the touched vertex. */
  Vector<float3> links_;
  float3 direction_ = float3(0.0f);

  bool run_edges(bContext *C, const float value)
  {
    return live_.run(C, "TRANSFORM_OT_edge_slide", [&](PointerRNA &ptr) {
      RNA_float_set(&ptr, "value", value);
      RNA_float_set_array(&ptr, "slide_origin", origin_);
    });
  }

  bool run_verts(bContext *C, const float value)
  {
    return live_.run(C, "TRANSFORM_OT_vert_slide", [&](PointerRNA &ptr) {
      RNA_float_set(&ptr, "value", value);
      RNA_float_set_array(&ptr, "direction", direction_);
    });
  }

  void start(bContext *C)
  {
    is_started_ = true;
    if (!use_edges_) {
      return;
    }
    if (!move_.init(C, live_, [&](const float value) { return this->run_edges(C, value); })) {
      /* E.g. edges that cross, their vertices can still slide. */
      use_edges_ = false;
      return;
    }
    float3 plus[2], minus[2];
    for (const int i : IndexRange(2)) {
      move_.movement(obedit_, verts_[i], plus[i], minus[i]);
    }
    plus_ = math::interpolate(plus[0], plus[1], edge_factor_);
    minus_ = math::interpolate(minus[0], minus[1], edge_factor_);
  }

  static float snap_value(const float value, const bool snap)
  {
    return std::clamp(snap ? roundf(value * 10.0f) / 10.0f : value, 0.0f, 1.0f);
  }

  void update(bContext *C, const XrMeshToolInput &input)
  {
    if (!is_started_ && mesh_tool_moved(input)) {
      this->start(C);
    }
    if (!is_started_) {
      return;
    }
    const float3 delta = (input.tip - input.tip_start) * input.precision;
    if (use_edges_) {
      /* Towards the side the hand moved to. */
      const float len_plus = math::length(plus_);
      const float len_minus = math::length(minus_);
      const float dist_plus = len_plus > 0.0f ? math::dot(delta, plus_) / len_plus : 0.0f;
      const float dist_minus = len_minus > 0.0f ? math::dot(delta, minus_) / len_minus : 0.0f;
      if (std::max(dist_plus, dist_minus) <= 0.0f) {
        value_ = 0.0f;
      }
      else if (dist_plus >= dist_minus) {
        value_ = snap_value(dist_plus / len_plus, input.snap);
      }
      else {
        value_ = -snap_value(dist_minus / len_minus, input.snap);
      }
      return;
    }
    /* The operator chooses the edge in the same way. */
    direction_ = math::normalize(delta);
    float best = -FLT_MAX;
    value_ = 0.0f;
    for (const float3 &link : links_) {
      const float len = math::length(link);
      const float dot = len > 0.0f ? math::dot(direction_, link) / len : -FLT_MAX;
      if (dot > best) {
        best = dot;
        value_ = snap_value(math::dot(delta, link) / math::square(len), input.snap);
      }
    }
  }

 public:
  XrMeshToolSlide(bContext *C,
                  XrLiveOperator &live,
                  const XrMeshToolTarget &target,
                  const XrMeshToolInput & /*input*/)
      : live_(live), obedit_(target.obedit), origin_(target.location)
  {
    for (Object *ob : wm_xr_direct_edit_objects(C)) {
      use_edges_ |= mesh_tool_bmesh(ob)->totedgesel > 0;
    }
    BMesh *bm = mesh_tool_bmesh(obedit_);
    const float4x4 &obmat = obedit_->object_to_world();
    BMVert *v = mesh_tool_elem_vert(obedit_, target.elem, target.location);
    verts_[0] = verts_[1] = mesh_tool_vert_index(bm, v);
    if (target.elem->head.htype == BM_EDGE) {
      const BMEdge *e = reinterpret_cast<const BMEdge *>(target.elem);
      verts_[0] = mesh_tool_vert_index(bm, e->v1);
      verts_[1] = mesh_tool_vert_index(bm, e->v2);
      edge_factor_ = std::clamp(line_point_factor_v3(target.location,
                                                     math::transform_point(obmat, float3(e->v1->co)),
                                                     math::transform_point(obmat, float3(e->v2->co))),
                                0.0f,
                                1.0f);
    }
    BMIter iter;
    BMEdge *e;
    BM_ITER_ELEM (e, &iter, v, BM_EDGES_OF_VERT) {
      if (!BM_elem_flag_test(e, BM_ELEM_HIDDEN)) {
        const BMVert *v_other = BM_edge_other_vert(e, v);
        links_.append(math::transform_direction(obmat, float3(v_other->co) - float3(v->co)));
      }
    }
  }

  void apply(bContext *C, const XrMeshToolInput &input) override
  {
    this->update(C, input);
    if (!is_started_ || !is_valid_) {
      return;
    }
    if (use_edges_) {
      move_.apply(C, value_);
    }
    else {
      is_valid_ = this->run_verts(C, value_);
    }
  }

  bool finish(bContext *C, const XrMeshToolInput &input) override
  {
    this->update(C, input);
    if (!is_started_ || !is_valid_ || value_ == 0.0f) {
      live_.restore(C);
      return false;
    }
    /* The operator also corrects the UV map. */
    return use_edges_ ? this->run_edges(C, value_) : this->run_verts(C, value_);
  }

  std::string text() const override
  {
    return is_started_ ? fmt::format("Slide {:.0f}%", fabsf(value_) * 100.0f) : "";
  }
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Shrink/Fatten
 * \{ */

class XrMeshToolShrinkFatten : public XrMeshTool {
 private:
  XrLiveOperator &live_;
  XrLinearMove move_;
  Object *obedit_;
  int vert_;
  float3 normal_;
  /** World space distance for the value 1. */
  float unit_ = 1.0f;
  bool is_started_ = false;
  bool is_valid_ = true;
  float value_ = 0.0f;

  bool run(bContext *C, const float value)
  {
    return live_.run(C, "TRANSFORM_OT_shrink_fatten", [&](PointerRNA &ptr) {
      RNA_float_set(&ptr, "value", value);
    });
  }

  void update(bContext *C, const XrMeshToolInput &input)
  {
    if (!is_started_ && mesh_tool_moved(input)) {
      is_started_ = true;
      is_valid_ = move_.init(C, live_, [&](const float value) { return this->run(C, value); });
      float3 plus, minus;
      move_.movement(obedit_, vert_, plus, minus);
      unit_ = math::length(plus);
      if (unit_ < 1e-12f) {
        is_valid_ = false;
      }
    }
    if (is_started_ && is_valid_) {
      value_ = math::dot(input.tip - input.tip_start, normal_) * input.precision / unit_;
    }
  }

 public:
  XrMeshToolShrinkFatten(XrLiveOperator &live, const XrMeshToolTarget &target)
      : live_(live), obedit_(target.obedit)
  {
    vert_ = mesh_tool_vert_index(mesh_tool_bmesh(obedit_),
                                 mesh_tool_elem_vert(obedit_, target.elem, target.location));
    normal_ = mesh_tool_elem_normal(obedit_, target.elem);
  }

  void apply(bContext *C, const XrMeshToolInput &input) override
  {
    this->update(C, input);
    if (is_started_ && is_valid_) {
      move_.apply(C, value_);
    }
  }

  bool finish(bContext *C, const XrMeshToolInput &input) override
  {
    this->update(C, input);
    if (!is_started_ || !is_valid_ || value_ == 0.0f) {
      live_.restore(C);
      return false;
    }
    return this->run(C, value_);
  }

  std::string text() const override
  {
    return is_started_ ? fmt::format("{} {:.3f}", value_ < 0.0f ? "Shrink" : "Fatten", value_) :
                         "";
  }
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Bisect
 * \{ */

float3 wm_xr_mesh_tool_bisect_normal(const bContext *C, const float3 &right, const bool use_magnet)
{
  return use_magnet ? mesh_tool_axis_magnet(right, mesh_tool_axes(C), bisect_magnet) : right;
}

class XrMeshToolBisect : public XrMeshTool {
 private:
  XrLiveOperator &live_;

  bool run(bContext *C, const XrMeshToolInput &input)
  {
    const wmXrSessionState &state = CTX_wm_manager(C)->xr.runtime->session_state;
    const float3 normal = wm_xr_mesh_tool_bisect_normal(C, input.right(), input.precision == 1.0f);
    return live_.run(C, "MESH_OT_bisect", [&](PointerRNA &ptr) {
      RNA_float_set_array(&ptr, "plane_co", input.tip);
      RNA_float_set_array(&ptr, "plane_no", normal);
      RNA_boolean_set(&ptr, "use_fill", state.tools.bisect_fill);
      RNA_boolean_set(&ptr, "clear_outer", state.tools.bisect_clear);
    });
  }

 public:
  XrMeshToolBisect(XrLiveOperator &live) : live_(live) {}

  void apply(bContext *C, const XrMeshToolInput &input) override
  {
    this->run(C, input);
  }

  bool finish(bContext *C, const XrMeshToolInput &input) override
  {
    /* The operator always finishes, but the plane may not go through the mesh. */
    auto elem_num = [&]() {
      int num = 0;
      for (Object *ob : wm_xr_direct_edit_objects(C)) {
        const BMesh *bm = mesh_tool_bmesh(ob);
        num += bm->totvert + bm->totedge + bm->totface;
      }
      return num;
    };
    live_.restore(C);
    const int num_prev = elem_num();
    if (this->run(C, input)) {
      int selected_num = 0;
      for (Object *ob : wm_xr_direct_edit_objects(C)) {
        selected_num += mesh_tool_bmesh(ob)->totvertsel;
      }
      if (selected_num > 0 || elem_num() != num_prev) {
        return true;
      }
    }
    live_.restore(C);
    return false;
  }
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Spin
 * \{ */

class XrMeshToolSpin : public XrMeshTool {
 private:
  XrLiveOperator &live_;
  float3 center_;
  float3 axis_;
  /** Reference for the rotation of the hand, perpendicular to the axis. */
  float3 up_prev_;
  /** Rotation of the hand with the gain, not limited to a full turn. */
  float turned_ = 0.0f;
  float angle_ = 0.0f;
  int steps_ = 0;
  float radius_;

  float3 up_on_plane(const float3 &up) const
  {
    return math::normalize(up - axis_ * math::dot(up, axis_));
  }

  void update(const XrMeshToolInput &input)
  {
    steps_ = input.count;
    angle_ = turned_;
    if (input.snap) {
      angle_ = roundf(angle_ / DEG2RADF(15.0f)) * DEG2RADF(15.0f);
    }
    else {
      const float magnet = roundf(angle_ / DEG2RADF(45.0f)) * DEG2RADF(45.0f);
      if (magnet != 0.0f && fabsf(angle_ - magnet) < spin_magnet) {
        angle_ = magnet;
      }
    }
    if (fabsf(angle_) < spin_angle_min) {
      angle_ = 0.0f;
    }
  }

  bool run(bContext *C)
  {
    return live_.run(C, "MESH_OT_spin", [&](PointerRNA &ptr) {
      RNA_int_set(&ptr, "steps", steps_);
      /* The operator turns the other way around the axis. */
      RNA_float_set(&ptr, "angle", -angle_);
      RNA_float_set_array(&ptr, "center", center_);
      RNA_float_set_array(&ptr, "axis", axis_);
    });
  }

 public:
  XrMeshToolSpin(bContext *C, XrLiveOperator &live, const XrMeshToolInput &input)
      : live_(live), center_(input.tip), radius_(0.05f * input.scale)
  {
    axis_ = mesh_tool_axis_magnet(input.forward(), mesh_tool_axes(C), spin_axis_magnet);
    up_prev_ = this->up_on_plane(input.up());
  }

  void track(bContext * /*C*/, const XrMeshToolInput &input) override
  {
    const float3 up = this->up_on_plane(input.up());
    if (math::is_zero(up)) {
      return;
    }
    const float angle = atan2f(math::dot(axis_, math::cross(up_prev_, up)),
                               math::dot(up_prev_, up));
    turned_ = std::clamp(
        turned_ + angle * spin_gain * input.precision, -2.0f * float(M_PI), 2.0f * float(M_PI));
    up_prev_ = up;
  }

  void apply(bContext *C, const XrMeshToolInput &input) override
  {
    this->update(input);
    if (angle_ == 0.0f) {
      live_.restore(C);
    }
    else {
      this->run(C);
    }
  }

  bool finish(bContext *C, const XrMeshToolInput &input) override
  {
    this->update(input);
    if (angle_ == 0.0f) {
      live_.restore(C);
      return false;
    }
    return this->run(C);
  }

  void draw(const XrMeshToolLineFn line_fn) const override
  {
    line_fn(center_ - axis_ * radius_ * 2.0f, center_ + axis_ * radius_ * 2.0f, true);
    const float3 u = up_prev_;
    const float3 v = math::cross(axis_, u);
    constexpr int segments = 32;
    float3 prev = center_ + u * radius_;
    for (const int i : IndexRange(1, segments)) {
      const float angle = float(i) / float(segments) * 2.0f * float(M_PI);
      const float3 co = center_ + (u * cosf(angle) + v * sinf(angle)) * radius_;
      line_fn(prev, co, false);
      prev = co;
    }
    line_fn(center_, center_ + u * radius_, true);
  }

  std::string text() const override
  {
    return fmt::format("Spin {:.0f}\u00b0, {} steps", RAD2DEGF(angle_), steps_);
  }
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Rip
 * \{ */

class XrMeshToolRip : public XrMeshTool {
 private:
  XrLiveOperator &live_;
  float3 origin_;
  float3 normal_;
  /** Distance from the touched vertex to a location beside it (world space). */
  float side_;
  bool is_ripped_ = false;
  bool is_valid_ = true;
  /** The side that follows the hand. */
  struct Item {
    Object *obedit;
    XrMeshDeform deform;
  };
  Vector<std::unique_ptr<Item>> items_;

  void rip(bContext *C, const XrMeshToolInput &input)
  {
    const float3 delta = input.tip - input.tip_start;
    /* Like clicking beside the vertex or edge on the desktop, the side the hand pulls to moves. */
    float3 dir = delta - normal_ * math::dot(delta, normal_);
    if (math::length(dir) < math::length(delta) * 0.05f) {
      dir = delta;
    }
    const float3 beside = origin_ + math::normalize(dir) * side_;
    is_ripped_ = live_.run(C, "MESH_OT_rip", [&](PointerRNA &ptr) {
      RNA_float_set_array(&ptr, "ray_start", beside + normal_ * side_);
      RNA_float_set_array(&ptr, "ray_dir", -normal_);
    });
    if (!is_ripped_) {
      live_.restore(C);
      is_valid_ = false;
      return;
    }
    for (Object *ob : wm_xr_direct_edit_objects(C)) {
      Vector<BMVert *> verts;
      BMIter iter;
      BMVert *v;
      BM_ITER_MESH (v, &iter, mesh_tool_bmesh(ob), BM_VERTS_OF_MESH) {
        if (BM_elem_flag_test(v, BM_ELEM_SELECT) && !BM_elem_flag_test(v, BM_ELEM_HIDDEN)) {
          verts.append(v);
        }
      }
      if (!verts.is_empty()) {
        std::unique_ptr<Item> item = std::make_unique<Item>();
        item->obedit = ob;
        item->deform.init(ob, verts);
        items_.append(std::move(item));
      }
    }
  }

 public:
  XrMeshToolRip(XrLiveOperator &live, const XrMeshToolTarget &target) : live_(live)
  {
    const float4x4 &obmat = target.obedit->object_to_world();
    BMVert *v = mesh_tool_elem_vert(target.obedit, target.elem, target.location);
    const bool is_edge = target.elem->head.htype == BM_EDGE;
    origin_ = is_edge ? target.location : math::transform_point(obmat, float3(v->co));
    normal_ = mesh_tool_elem_normal(target.obedit, target.elem);
    side_ = FLT_MAX;
    BMIter iter;
    BMEdge *e;
    BM_ITER_ELEM (e, &iter, v, BM_EDGES_OF_VERT) {
      side_ = std::min(side_,
                       math::distance(math::transform_point(obmat, float3(e->v1->co)),
                                      math::transform_point(obmat, float3(e->v2->co))));
    }
    side_ = (side_ == FLT_MAX) ? 0.01f : side_ * 0.25f;
  }

  void apply(bContext *C, const XrMeshToolInput &input) override
  {
    if (!is_ripped_ && is_valid_ && mesh_tool_moved(input)) {
      this->rip(C, input);
    }
    const float3 delta = (input.tip - input.tip_start) * input.precision;
    for (std::unique_ptr<Item> &item : items_) {
      const float3 offset = math::transform_direction(item->obedit->world_to_object(), delta);
      XrMeshDeform &deform = item->deform;
      deform.apply(C, [&](const int i) { return deform.start[i] + offset; });
    }
  }

  bool finish(bContext *C, const XrMeshToolInput &input) override
  {
    this->apply(C, input);
    return is_ripped_;
  }
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Knife
 *
 * The path goes from edge to edge over the faces that were touched, straight within each face.
 * \{ */

class XrMeshToolKnife : public XrMeshTool {
 private:
  /** A corner of the path: a vertex, or a location on an edge. */
  struct Point {
    BMVert *vert = nullptr;
    BMEdge *edge = nullptr;
    /** Location on the edge, from its first vertex. */
    float factor = 0.0f;
    /** The face before the point, null at the start. */
    BMFace *face = nullptr;
    /** World space. */
    float3 co = float3(0.0f);
  };

  Object *obedit_;
  /** The mesh doesn't change until the cut. */
  const BMesh *bm_;
  int totedge_, totface_;

  Vector<Point> points_;
  /** Where the knife is. */
  BMFace *face_;
  float3 location_;
  float4x4 aim_;
  /** The path starts within a face, that part doesn't cut. */
  float3 start_;

  float3 world(const BMVert *v) const
  {
    return math::transform_point(obedit_->object_to_world(), float3(v->co));
  }

  Point point_on_vert(BMVert *v, BMFace *face) const
  {
    Point point;
    point.vert = v;
    point.face = face;
    point.co = this->world(v);
    return point;
  }

  /** The point at \a factor along \a e, or one of its vertices if it is close. */
  Point point_on_edge(BMEdge *e, float factor, BMFace *face, const XrMeshToolInput &input) const
  {
    const float3 a = this->world(e->v1);
    const float3 b = this->world(e->v2);
    const float len = math::distance(a, b);
    factor = std::clamp(factor, 0.0f, 1.0f);
    const float snap_factor = len > 0.0f ?
                                  std::min(knife_snap_radius * input.scale / len, 0.2f) :
                                  1.0f;
    if (input.snap) {
      /* Like the knife of the desktop with Shift. */
      factor = 0.5f;
    }
    else if (factor < snap_factor) {
      return this->point_on_vert(e->v1, face);
    }
    else if (factor > 1.0f - snap_factor) {
      return this->point_on_vert(e->v2, face);
    }
    else if (fabsf(factor - 0.5f) < knife_middle_magnet) {
      factor = 0.5f;
    }
    Point point;
    point.edge = e;
    point.factor = factor;
    point.face = face;
    point.co = math::interpolate(a, b, factor);
    return point;
  }

  /** The edge or vertex of \a face at \a location, for the ends of the path. */
  bool snap(BMFace *face,
            const float3 &location,
            const XrMeshToolInput &input,
            Point &r_point) const
  {
    BMEdge *best = nullptr;
    float best_dist = FLT_MAX;
    float len_min = FLT_MAX;
    BMLoop *l_iter = face->l_first;
    do {
      const float3 a = this->world(l_iter->e->v1);
      const float3 b = this->world(l_iter->e->v2);
      len_min = std::min(len_min, math::distance(a, b));
      const float dist = sqrtf(dist_squared_to_line_segment_v3(location, a, b));
      if (dist < best_dist) {
        best_dist = dist;
        best = l_iter->e;
      }
    } while ((l_iter = l_iter->next) != face->l_first);
    if (best_dist > std::min(knife_snap_radius * input.scale, len_min * 0.25f)) {
      return false;
    }
    const float factor = line_point_factor_v3(
        location, this->world(best->v1), this->world(best->v2));
    r_point = this->point_on_edge(best, factor, face, input);
    return true;
  }

  static bool points_equal(const Point &a, const Point &b)
  {
    return a.vert == b.vert && a.edge == b.edge;
  }

  /** Go on to \a location in \a face. \return False if it is not next to the current face. */
  bool extend(BMFace *face, const float3 &location, const XrMeshToolInput &input)
  {
    if (face == face_) {
      location_ = location;
      return true;
    }
    Point point;
    float best_dist = FLT_MAX;
    BMLoop *l_iter = face_->l_first;
    do {
      if (!BM_edge_in_face(l_iter->e, face)) {
        continue;
      }
      /* Where the movement crosses the shared edge. */
      const float3 a = this->world(l_iter->e->v1);
      const float3 b = this->world(l_iter->e->v2);
      float3 on_path, on_edge;
      if (!isect_line_line_v3(location_, location, a, b, on_path, on_edge)) {
        on_edge = location;
      }
      const float factor = std::clamp(line_point_factor_v3(on_edge, a, b), 0.0f, 1.0f);
      const float dist = math::distance_squared(math::interpolate(a, b, factor),
                                                math::midpoint(location_, location));
      if (dist < best_dist) {
        best_dist = dist;
        point = this->point_on_edge(l_iter->e, factor, face_, input);
      }
    } while ((l_iter = l_iter->next) != face_->l_first);

    if (best_dist == FLT_MAX) {
      /* Over a corner. */
      l_iter = face_->l_first;
      do {
        if (BM_vert_in_face(l_iter->v, face)) {
          const float dist = math::distance_squared(this->world(l_iter->v), location);
          if (dist < best_dist) {
            best_dist = dist;
            point = this->point_on_vert(l_iter->v, face_);
          }
        }
      } while ((l_iter = l_iter->next) != face_->l_first);
    }
    if (best_dist == FLT_MAX) {
      return false;
    }
    if (points_.is_empty() || !points_equal(points_.last(), point)) {
      points_.append(point);
    }
    else if (points_.last().face == face) {
      /* Back again. */
      points_.remove_last();
    }
    face_ = face;
    location_ = location;
    return true;
  }

  /** Split the edges at the points. \return The vertex of each point. */
  Vector<BMVert *> cut_edges(BMesh *bm) const
  {
    Vector<BMVert *> verts;
    Map<BMEdge *, Vector<int>> edges;
    for (const int i : points_.index_range()) {
      verts.append(points_[i].vert);
      if (points_[i].edge) {
        edges.lookup_or_add_default(points_[i].edge).append(i);
      }
    }
    for (auto item : edges.items()) {
      BMEdge *e = item.key;
      Vector<int> &indices = item.value;
      std::sort(indices.begin(), indices.end(), [&](const int a, const int b) {
        return points_[a].factor < points_[b].factor;
      });
      BMVert *v_from = e->v1;
      float factor_from = 0.0f;
      for (const int i : indices) {
        const float factor = points_[i].factor;
        if (factor - factor_from > 1e-4f) {
          BMEdge *e_new;
          v_from = BM_edge_split(
              bm, e, v_from, &e_new, (factor - factor_from) / (1.0f - factor_from));
          factor_from = factor;
        }
        verts[i] = v_from;
      }
    }
    return verts;
  }

  /** Connect two vertices over the face they share. */
  static void cut_face(BMesh *bm, BMVert *v_a, BMVert *v_b, BMFace *face, Vector<BMEdge *> &r_edges)
  {
    if (v_a == v_b) {
      return;
    }
    if (BMEdge *e = BM_edge_exists(v_a, v_b)) {
      r_edges.append(e);
      return;
    }
    BMFace *best = nullptr;
    BMIter iter;
    BMFace *f;
    BM_ITER_ELEM (f, &iter, v_a, BM_FACES_OF_VERT) {
      if (BM_elem_flag_test(f, BM_ELEM_HIDDEN) || !BM_vert_in_face(v_b, f)) {
        continue;
      }
      BMLoop *loops[1][2] = {
          {BM_face_vert_share_loop(f, v_a), BM_face_vert_share_loop(f, v_b)}};
      BM_face_splits_check_legal(bm, f, loops, 1);
      if (loops[0][0] && (!best || f == face)) {
        best = f;
      }
    }
    if (best) {
      BMLoop *l_new = nullptr;
      if (BM_face_split(bm,
                        best,
                        BM_face_vert_share_loop(best, v_a),
                        BM_face_vert_share_loop(best, v_b),
                        &l_new,
                        nullptr,
                        false) &&
          l_new)
      {
        r_edges.append(l_new->e);
      }
      return;
    }
    /* The path crosses itself or an outside corner: Blender's "Connect Vertex Path". */
    BM_mesh_elem_hflag_disable_all(bm, BM_VERT, BM_ELEM_TAG, false);
    BM_elem_flag_enable(v_a, BM_ELEM_TAG);
    BM_elem_flag_enable(v_b, BM_ELEM_TAG);
    BMOperator bmop;
    BMO_op_initf(bm, &bmop, BMO_FLAG_DEFAULTS, "connect_vert_pair verts=%hv", BM_ELEM_TAG);
    BMO_op_exec(bm, &bmop);
    BMOIter oiter;
    BMEdge *e;
    BMO_ITER (e, &oiter, bmop.slots_out, "edges.out", BM_EDGE) {
      r_edges.append(e);
    }
    BMO_op_finish(bm, &bmop);
  }

 public:
  XrMeshToolKnife(const XrMeshToolTarget &target, const XrMeshToolInput &input)
      : obedit_(target.obedit),
        face_(reinterpret_cast<BMFace *>(target.elem)),
        location_(target.location),
        aim_(input.aim),
        start_(target.location)
  {
    const BMesh *bm = mesh_tool_bmesh(obedit_);
    bm_ = bm;
    totedge_ = bm->totedge;
    totface_ = bm->totface;
    Point point;
    if (this->snap(face_, location_, input, point)) {
      point.face = nullptr;
      points_.append(point);
    }
  }

  void track(bContext *C, const XrMeshToolInput &input) override
  {
    Object *ob = nullptr;
    float3 location;
    BMFace *face = wm_xr_direct_face_pick(C, input.aim, &ob, location);
    if (!face || ob != obedit_) {
      return;
    }
    if (!this->extend(face, location, input)) {
      /* The hand moved over several faces, find those between. */
      const math::Quaternion rot_a = math::to_quaternion(math::normalize(float3x3(aim_)));
      const math::Quaternion rot_b = math::to_quaternion(math::normalize(float3x3(input.aim)));
      for (const int i : IndexRange(1, knife_substeps)) {
        const float factor = float(i) / float(knife_substeps);
        const float4x4 aim = math::from_loc_rot<float4x4>(
            math::interpolate(aim_.location(), input.aim.location(), factor),
            math::interpolate(rot_a, rot_b, factor));
        float3 location_step;
        BMFace *face_step = wm_xr_direct_face_pick(C, aim, &ob, location_step);
        if (face_step && ob == obedit_) {
          this->extend(face_step, location_step, input);
        }
      }
      if (face_ != face) {
        /* Try again from here with the next event. */
        return;
      }
    }
    aim_ = input.aim;
  }

  void apply(bContext * /*C*/, const XrMeshToolInput & /*input*/) override {}

  bool finish(bContext *C, const XrMeshToolInput &input) override
  {
    BMesh *bm = mesh_tool_bmesh(obedit_);
    if (!bm || bm != bm_ || bm->totedge != totedge_ || bm->totface != totface_) {
      return false;
    }
    Point end;
    if (this->snap(face_, location_, input, end) &&
        (points_.is_empty() || !points_equal(points_.last(), end)))
    {
      points_.append(end);
    }
    if (points_.size() < 2) {
      return false;
    }

    BM_custom_loop_normals_to_vector_layer(bm);
    EDBM_mesh_deselect_all_multi(C);
    const Vector<BMVert *> verts = this->cut_edges(bm);
    Vector<BMEdge *> edges;
    for (const int i : verts.index_range().drop_front(1)) {
      cut_face(bm, verts[i - 1], verts[i], points_[i].face, edges);
    }
    for (BMEdge *e : edges) {
      BM_edge_select_set(bm, e, true);
    }
    BM_custom_loop_normals_from_vector_layer(bm, false);
    BM_select_history_clear(bm);
    EDBM_selectmode_flush(bm, CTX_data_scene(C)->toolsettings->selectmode);
    EDBM_uvselect_clear(bm);

    EDBMUpdate_Params params{};
    params.calc_looptris = true;
    params.calc_normals = true;
    params.is_destructive = true;
    EDBM_update(id_cast<Mesh *>(obedit_->data), &params);
    return true;
  }

  void draw(const XrMeshToolLineFn line_fn) const override
  {
    /* The parts within the first and last face only cut if they end at an edge. */
    float3 prev = points_.is_empty() ? start_ : points_.first().co;
    if (!points_.is_empty()) {
      line_fn(start_, prev, false);
    }
    for (const Point &point : points_) {
      line_fn(prev, point.co, true);
      prev = point.co;
    }
    line_fn(prev, location_, false);
  }
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Create
 * \{ */

bool wm_xr_mesh_tool_is_supported(const int tool)
{
  return tool >= XR_HAND_TOOL_MESH_SLIDE && tool <= XR_HAND_TOOL_KNIFE;
}

bool wm_xr_mesh_tool_needs_element(const int tool)
{
  return !ELEM(tool, XR_HAND_TOOL_BISECT, XR_HAND_TOOL_SPIN);
}

std::unique_ptr<XrMeshTool> wm_xr_mesh_tool_create(bContext *C,
                                                   const int tool,
                                                   XrLiveOperator &live,
                                                   const XrMeshToolTarget &target,
                                                   const XrMeshToolInput &input)
{
  switch (tool) {
    case XR_HAND_TOOL_MESH_SLIDE:
      return std::make_unique<XrMeshToolSlide>(C, live, target, input);
    case XR_HAND_TOOL_SHRINK_FATTEN:
      return std::make_unique<XrMeshToolShrinkFatten>(live, target);
    case XR_HAND_TOOL_BISECT:
      return std::make_unique<XrMeshToolBisect>(live);
    case XR_HAND_TOOL_SPIN:
      return std::make_unique<XrMeshToolSpin>(C, live, input);
    case XR_HAND_TOOL_RIP:
      return std::make_unique<XrMeshToolRip>(live, target);
    case XR_HAND_TOOL_KNIFE:
      return std::make_unique<XrMeshToolKnife>(target, input);
    default:
      break;
  }
  return nullptr;
}

/** \} */

}  // namespace blender
