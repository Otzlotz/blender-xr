/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Point Editing (experimental)
 *
 * The object types besides meshes that have points in edit mode, for the hands. The desktop
 * selects them by the cursor location in a region, here they are found in space. What has to be
 * updated after moving points is left to #ED_transverts_update_obedit() and the operators of the
 * object types.
 */

#include <array>
#include <cfloat>

#include "BLI_index_mask.hh"
#include "BLI_listbase.hh"
#include "BLI_map.hh"
#include "BLI_math_geom_c.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_rotation.hh"
#include "BLI_math_rotation_c.hh"
#include "BLI_math_vector.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_set.hh"

#include "ANIM_armature.hh"

#include "BKE_armature.hh"
#include "BKE_attribute.hh"
#include "BKE_context.hh"
#include "BKE_curve.hh"
#include "BKE_curves.hh"
#include "BKE_grease_pencil.hh"
#include "BKE_mball.hh"
#include "BKE_pointcloud.hh"

#include "DEG_depsgraph.hh"

#include "DNA_armature_types.h"
#include "DNA_curve_types.h"
#include "DNA_curves_types.h"
#include "DNA_grease_pencil_types.h"
#include "DNA_lattice_types.h"
#include "DNA_meta_types.h"
#include "DNA_object_types.h"
#include "DNA_pointcloud_types.h"
#include "DNA_scene_types.h"

#include "ED_armature.hh"
#include "ED_curve.hh"
#include "ED_curves.hh"
#include "ED_grease_pencil.hh"
#include "ED_pointcloud.hh"
#include "ED_transverts.hh"

#include "RNA_access.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "wm_xr_intern.hh"
#include "wm_xr_model.hh"
#include "wm_xr_points.hh"

namespace blender {

/** Pointing: points this far beside the ray are found (factor of the distance), like the desktop
 * finds what is a few pixels away from the cursor. */
static constexpr float points_ray_slope = 0.02f;

/* -------------------------------------------------------------------- */
/** \name Visiting Points
 * \{ */

enum class XrPointsWrite { None, Location, Select };

/** The callback changes the location or selection of the point, depending on #XrPointsWrite. */
using XrPointsVisitFn = FunctionRef<void(int index, XrEditPoint &point)>;

bool wm_xr_points_supported(const Object *obedit)
{
  if (!obedit || !obedit->data) {
    return false;
  }
  switch (obedit->type) {
    case OB_CURVES_LEGACY:
    case OB_SURF:
      return id_cast<const Curve *>(obedit->data)->editnurb != nullptr;
    case OB_LATTICE:
      return id_cast<const Lattice *>(obedit->data)->editlatt != nullptr;
    case OB_MBALL:
      return id_cast<const MetaBall *>(obedit->data)->editelems != nullptr;
    case OB_ARMATURE:
      return id_cast<const bArmature *>(obedit->data)->edbo != nullptr;
    case OB_CURVES:
    case OB_POINTCLOUD:
    case OB_GREASE_PENCIL:
      return (obedit->mode & OB_MODE_EDIT) != 0;
    default:
      return false;
  }
}

/** Visit one point that is stored as plain location and selection flag. */
template<typename Flag>
static void wm_xr_points_visit_flag(const int index,
                                    float *co,
                                    Flag &flag,
                                    const Flag flag_select,
                                    XrEditPoint &point,
                                    const XrPointsWrite write,
                                    const XrPointsVisitFn fn)
{
  point.co = float3(co);
  fn(index, point);
  if (write == XrPointsWrite::Location) {
    copy_v3_v3(co, point.co);
  }
  else if (write == XrPointsWrite::Select) {
    flag = point.select ? Flag(flag | flag_select) : Flag(flag & ~flag_select);
  }
}

static void wm_xr_points_visit_bpoint(
    const int index,
    BPoint &bp,
    const int strand,
    const bool is_cyclic,
    const XrPointsWrite write,
    XrPointsVisitFn fn)
{
  XrEditPoint point;
  point.select = (bp.f1 & SELECT) != 0;
  point.strand = strand;
  point.is_cyclic = is_cyclic;
  wm_xr_points_visit_flag(index, bp.vec, bp.f1, decltype(bp.f1)(SELECT), point, write, fn);
}

static void wm_xr_points_visit_nurbs(ListBaseT<Nurb> &nurbs,
                                     const XrPointsWrite write,
                                     const XrPointsVisitFn fn)
{
  int index = 0;
  int strand = 0;
  for (Nurb &nu : nurbs) {
    const bool is_cyclic = (nu.flagu & CU_NURB_CYCLIC) != 0;
    if (nu.type == CU_BEZIER) {
      for (BezTriple &bezt : MutableSpan(nu.bezt, nu.pntsu)) {
        const int knot = index;
        index += 3;
        if (bezt.hide) {
          continue;
        }
        const bool knot_select = (bezt.f2 & SELECT) != 0;
        const bool any_select = ((bezt.f1 | bezt.f2 | bezt.f3) & SELECT) != 0;
        XrEditPoint point;
        point.strand = strand;
        point.is_cyclic = is_cyclic;
        point.select = knot_select;
        wm_xr_points_visit_flag(
            knot, bezt.vec[1], bezt.f2, decltype(bezt.f2)(SELECT), point, write, fn);
        for (const bool right : {false, true}) {
          auto &flag = right ? bezt.f3 : bezt.f1;
          XrEditPoint handle;
          handle.strand = strand;
          handle.is_handle = true;
          handle.is_handle_visible = any_select;
          handle.is_follower = knot_select;
          handle.parent = knot;
          handle.select = knot_select || (flag & SELECT);
          wm_xr_points_visit_flag(knot + (right ? 2 : 1),
                                  bezt.vec[right ? 2 : 0],
                                  flag,
                                  std::decay_t<decltype(flag)>(SELECT),
                                  handle,
                                  write,
                                  fn);
        }
      }
    }
    else {
      /* Surfaces have no order in which all points are connected. */
      const int nu_strand = (nu.pntsv > 1) ? -1 : strand;
      for (BPoint &bp : MutableSpan(nu.bp, nu.pntsu * nu.pntsv)) {
        if (!bp.hide) {
          wm_xr_points_visit_bpoint(index, bp, nu_strand, is_cyclic, write, fn);
        }
        index++;
      }
    }
    strand++;
  }
}

/** The joints: head and tail of each bone. */
static void wm_xr_points_visit_armature(bArmature &arm,
                                        const XrPointsWrite write,
                                        const XrPointsVisitFn fn)
{
  int index = 0;
  for (EditBone &ebone : *arm.edbo) {
    const int head = index;
    index += 2;
    if (!animrig::bone_is_visible(&arm, &ebone) || (ebone.flag & BONE_UNSELECTABLE)) {
      continue;
    }
    XrEditPoint point;
    point.select = (ebone.flag & BONE_ROOTSEL) != 0;
    if ((ebone.flag & BONE_CONNECTED) && ebone.parent && write == XrPointsWrite::Select) {
      /* The joint belongs to the parent. */
      const bool select_prev = point.select;
      point.co = float3(ebone.head);
      fn(head, point);
      if (point.select != select_prev) {
        SET_FLAG_FROM_TEST(ebone.flag, point.select, BONE_ROOTSEL);
        SET_FLAG_FROM_TEST(ebone.parent->flag, point.select, BONE_TIPSEL);
      }
    }
    else {
      wm_xr_points_visit_flag(head, ebone.head, ebone.flag, BONE_ROOTSEL, point, write, fn);
    }
    XrEditPoint tail;
    tail.select = (ebone.flag & BONE_TIPSEL) != 0;
    tail.parent = head;
    wm_xr_points_visit_flag(head + 1, ebone.tail, ebone.flag, BONE_TIPSEL, tail, write, fn);
  }
}

/**
 * Points of hair curves or a Grease Pencil drawing: the control points, then the left and right
 * handles of Bezier curves.
 * \param mask: Points that can be edited, null for all.
 */
static void wm_xr_points_visit_curves(bke::CurvesGeometry &curves,
                                      const bke::AttrDomain selection_domain,
                                      const IndexMask *mask,
                                      const float4x4 *to_object,
                                      const XrPointsWrite write,
                                      int &index_start,
                                      int &strand_start,
                                      const XrPointsVisitFn fn)
{
  const int points_num = curves.points_num();
  const int first = index_start;
  const int first_strand = strand_start;
  index_start += points_num * 3;
  strand_start += curves.curves_num();
  if (points_num == 0) {
    return;
  }

  Array<int> point_to_curve(points_num);
  const OffsetIndices<int> points_by_curve = curves.points_by_curve();
  for (const int curve : curves.curves_range()) {
    point_to_curve.as_mutable_span().slice(points_by_curve[curve]).fill(curve);
  }
  Array<bool> editable(points_num, mask == nullptr);
  if (mask) {
    mask->to_bools(editable);
  }
  const bool has_handles = curves.has_curve_with_type(CURVE_TYPE_BEZIER);
  const VArray<int8_t> curve_types = curves.curve_types();
  const VArray<bool> cyclic = curves.cyclic();
  const std::array<StringRef, 3> selection_names = {
      ".selection", ".selection_handle_left", ".selection_handle_right"};
  const float4x4 from_object = to_object ? math::invert(*to_object) : float4x4::identity();

  std::array<Array<bool>, 3> selection;
  for (const int kind : IndexRange(has_handles ? 3 : 1)) {
    selection[kind].reinitialize(points_num);
    const VArray<bool> values = *curves.attributes().lookup_or_default<bool>(
        selection_names[kind], bke::AttrDomain::Point, true);
    values.materialize(selection[kind]);
  }

  for (const int kind : IndexRange(has_handles ? 3 : 1)) {
    MutableSpan<float3> positions_write;
    if (write == XrPointsWrite::Location) {
      positions_write = (kind == 0) ? curves.positions_for_write() :
                        (kind == 1) ? curves.handle_positions_left_for_write() :
                                      curves.handle_positions_right_for_write();
    }
    const Span<float3> positions = (write == XrPointsWrite::Location) ?
                                       Span<float3>(positions_write) :
                                   (kind == 0) ? curves.positions() :
                                   (kind == 1) ? *curves.handle_positions_left() :
                                                 *curves.handle_positions_right();
    Vector<std::pair<int, bool>> select_changes;
    for (const int i : IndexRange(points_num)) {
      if (!editable[i] || (kind > 0 && curve_types[point_to_curve[i]] != CURVE_TYPE_BEZIER)) {
        continue;
      }
      XrEditPoint point;
      point.co = to_object ? math::transform_point(*to_object, positions[i]) : positions[i];
      point.select = selection[kind][i];
      point.strand = first_strand + point_to_curve[i];
      point.is_cyclic = cyclic[point_to_curve[i]];
      if (kind > 0) {
        point.is_handle = true;
        point.is_follower = selection[0][i];
        point.is_handle_visible = selection[0][i] || selection[1][i] || selection[2][i];
        point.select |= selection[0][i];
        point.parent = first + i;
      }
      const bool select_prev = point.select;
      fn(first + points_num * kind + i, point);
      if (write == XrPointsWrite::Location) {
        positions_write[i] = to_object ? math::transform_point(from_object, point.co) : point.co;
      }
      else if (write == XrPointsWrite::Select &&
               (point.select != select_prev || point.select != selection[kind][i]))
      {
        select_changes.append({i, point.select});
      }
    }
    if (!select_changes.is_empty()) {
      bke::GSpanAttributeWriter writer = ed::curves::ensure_selection_attribute(
          curves, selection_domain, bke::AttrType::Bool, selection_names[kind]);
      for (const auto &[i, select] : select_changes) {
        ed::curves::apply_selection_operation_at_index(
            writer.span,
            (selection_domain == bke::AttrDomain::Curve) ? point_to_curve[i] : i,
            select ? SEL_OP_ADD : SEL_OP_SUB);
      }
      writer.finish();
    }
  }
}

/** Call \a fn with the curves of each drawing that can be edited. */
static void wm_xr_points_foreach_drawing(
    const Scene &scene,
    Object &obedit,
    FunctionRef<void(ed::greasepencil::MutableDrawingInfo &info, const float4x4 &to_object)> fn)
{
  GreasePencil &grease_pencil = *id_cast<GreasePencil *>(obedit.data);
  for (ed::greasepencil::MutableDrawingInfo &info :
       ed::greasepencil::retrieve_editable_drawings(scene, grease_pencil))
  {
    fn(info, grease_pencil.layer(info.layer_index).to_object_space(obedit));
  }
}

static void wm_xr_points_visit(const Scene &scene,
                               Object &obedit,
                               const XrPointsWrite write,
                               const XrPointsVisitFn fn)
{
  int index = 0;
  int strand = 0;
  switch (obedit.type) {
    case OB_CURVES_LEGACY:
    case OB_SURF:
      wm_xr_points_visit_nurbs(*BKE_curve_editNurbs_get(id_cast<Curve *>(obedit.data)), write, fn);
      break;
    case OB_LATTICE: {
      Lattice &lt = *id_cast<Lattice *>(obedit.data)->editlatt->latt;
      for (BPoint &bp : MutableSpan(lt.def, lt.pntsu * lt.pntsv * lt.pntsw)) {
        if (!bp.hide) {
          wm_xr_points_visit_bpoint(index, bp, -1, false, write, fn);
        }
        index++;
      }
      break;
    }
    case OB_MBALL:
      for (MetaElem &ml : *id_cast<MetaBall *>(obedit.data)->editelems) {
        if (!(ml.flag & MB_HIDE)) {
          XrEditPoint point;
          point.select = (ml.flag & SELECT) != 0;
          wm_xr_points_visit_flag(
              index, &ml.x, ml.flag, decltype(ml.flag)(SELECT), point, write, fn);
        }
        index++;
      }
      break;
    case OB_ARMATURE:
      wm_xr_points_visit_armature(*id_cast<bArmature *>(obedit.data), write, fn);
      break;
    case OB_CURVES: {
      Curves &curves_id = *id_cast<Curves *>(obedit.data);
      wm_xr_points_visit_curves(curves_id.geometry.wrap(),
                                bke::AttrDomain(curves_id.selection_domain),
                                nullptr,
                                nullptr,
                                write,
                                index,
                                strand,
                                fn);
      break;
    }
    case OB_GREASE_PENCIL: {
      const bke::AttrDomain domain = ED_grease_pencil_edit_selection_domain_get(
          scene.toolsettings);
      wm_xr_points_foreach_drawing(
          scene,
          obedit,
          [&](ed::greasepencil::MutableDrawingInfo &info, const float4x4 &to_object) {
            IndexMaskMemory memory;
            const IndexMask mask = ed::greasepencil::retrieve_editable_points(
                obedit, info.drawing, info.layer_index, memory);
            wm_xr_points_visit_curves(info.drawing.strokes_for_write(),
                                      domain,
                                      &mask,
                                      &to_object,
                                      write,
                                      index,
                                      strand,
                                      fn);
          });
      break;
    }
    case OB_POINTCLOUD: {
      PointCloud &pointcloud = *id_cast<PointCloud *>(obedit.data);
      const VArraySpan<bool> selection = *pointcloud.attributes().lookup_or_default<bool>(
          ".selection", bke::AttrDomain::Point, true);
      MutableSpan<float3> positions_write;
      if (write == XrPointsWrite::Location) {
        positions_write = pointcloud.positions_for_write();
      }
      const Span<float3> positions = pointcloud.positions();
      Vector<std::pair<int, bool>> select_changes;
      for (const int i : positions.index_range()) {
        XrEditPoint point;
        point.co = positions[i];
        point.select = selection[i];
        fn(i, point);
        if (write == XrPointsWrite::Location) {
          positions_write[i] = point.co;
        }
        else if (write == XrPointsWrite::Select && point.select != selection[i]) {
          select_changes.append({i, point.select});
        }
      }
      if (!select_changes.is_empty()) {
        bke::GSpanAttributeWriter writer = ed::pointcloud::ensure_selection_attribute(
            pointcloud, bke::AttrType::Bool);
        for (const auto &[i, select] : select_changes) {
          ed::curves::apply_selection_operation_at_index(
              writer.span, i, select ? SEL_OP_ADD : SEL_OP_SUB);
        }
        writer.finish();
      }
      break;
    }
    default:
      break;
  }
}

void wm_xr_points_foreach(const Scene &scene,
                          Object &obedit,
                          const FunctionRef<void(int index, const XrEditPoint &point)> fn)
{
  wm_xr_points_visit(scene, obedit, XrPointsWrite::None, [&](const int index, XrEditPoint &point) {
    fn(index, point);
  });
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Picking and Selection
 * \{ */

/** The radius and stiffness circles of metaball elements, they are easier to hit than the center.
 */
static void wm_xr_points_pick_circles(const Object &obedit,
                                      const float3 &tip,
                                      const float3 &origin,
                                      const float3 &dir,
                                      const float radius_touch,
                                      const float radius_ray,
                                      XrPointPick &r_pick)
{
  /* The center wins where both are in reach. */
  constexpr float circle_penalty = 0.3f;
  const float4x4 &obmat = obedit.object_to_world();
  const float scale = mat4_to_scale(obmat.ptr());
  int index = -1;
  for (const MetaElem &ml : *id_cast<const MetaBall *>(obedit.data)->editelems) {
    index++;
    if (ml.flag & MB_HIDE) {
      continue;
    }
    const float3 center = math::transform_point(obmat, float3(&ml.x));
    const float2 radii = BKE_mball_element_display_radius_calc_with_stiffness(&ml) * scale;
    for (const XrElementCircle circle : {XrElementCircle::Radius, XrElementCircle::Stiffness}) {
      const float radius = (circle == XrElementCircle::Radius) ? radii[0] : radii[1];
      float3 location;
      bool by_touch = false;
      float score = FLT_MAX;
      const float dist_touch = math::distance(tip, center);
      if (fabsf(dist_touch - radius) < radius_touch && dist_touch > 1e-6f) {
        by_touch = true;
        location = center + (tip - center) * (radius / dist_touch);
        /* Below 1 like all that is touched. */
        score = (circle_penalty + fabsf(dist_touch - radius) / radius_touch) /
                (1.0f + circle_penalty);
      }
      else {
        /* The circle faces the viewer: seen from the hand it is as far from the ray as the ray
         * passes the center. */
        const float lambda = math::dot(center - origin, dir);
        location = origin + dir * lambda;
        const float dist = fabsf(math::distance(location, center) - radius);
        const float reach = max_ff(radius_ray, lambda * points_ray_slope);
        if (lambda > 0.0f && dist < reach) {
          score = 1.0f + circle_penalty + dist / reach +
                  0.1f * lambda / (lambda + radius_ray * 10.0f);
        }
      }
      if (score < r_pick.score) {
        r_pick.index = index;
        r_pick.index_head = -1;
        r_pick.circle = circle;
        r_pick.by_touch = by_touch;
        r_pick.is_selected = (ml.flag & SELECT) != 0;
        r_pick.location = location;
        r_pick.co = location;
        r_pick.score = score;
      }
    }
  }
}

bool wm_xr_points_pick(const Scene &scene,
                       Object &obedit,
                       const float3 &tip,
                       const float3 &origin,
                       const float3 &dir,
                       const float radius_touch,
                       const float radius_ray,
                       XrPointPick &r_pick)
{
  const float4x4 &obmat = obedit.object_to_world();
  float best = FLT_MAX;
  float best_bone = FLT_MAX;
  XrPointPick bone;

  /* Touching scores below 1, pointing above. */
  auto test = [&](const float3 &a, const float3 &b, float3 &r_location, bool &r_touch) -> float {
    closest_to_line_segment_v3(r_location, tip, a, b);
    const float dist_touch = math::distance(r_location, tip);
    if (dist_touch < radius_touch) {
      r_touch = true;
      return dist_touch / radius_touch;
    }
    r_touch = false;
    float lambda;
    const float dist = wm_xr_ray_segment_dist(origin, dir, a, b, &lambda);
    const float reach = max_ff(radius_ray, lambda * points_ray_slope);
    if (lambda <= 0.0f || dist > reach) {
      return FLT_MAX;
    }
    r_location = origin + dir * lambda;
    /* Of points behind each other the first one. */
    return 1.0f + dist / reach + 0.1f * lambda / (lambda + radius_ray * 10.0f);
  };

  float3 head_co;
  int head_index = -1;
  wm_xr_points_foreach(scene, obedit, [&](const int index, const XrEditPoint &point) {
    if (point.is_handle && !point.is_handle_visible) {
      return;
    }
    const float3 co = math::transform_point(obmat, point.co);
    float3 location;
    bool by_touch;
    const float score = test(co, co, location, by_touch);
    if (score < best) {
      best = score;
      r_pick.index = index;
      r_pick.index_head = -1;
      r_pick.by_touch = by_touch;
      r_pick.is_selected = point.select;
      r_pick.location = by_touch ? co : location;
      r_pick.co = co;
      r_pick.score = score;
    }
    if (obedit.type != OB_ARMATURE) {
      return;
    }
    if (point.parent != -1 && point.parent == head_index) {
      const float score_bone = test(head_co, co, location, by_touch);
      if (score_bone < best_bone) {
        best_bone = score_bone;
        bone.index = index;
        bone.index_head = head_index;
        bone.by_touch = by_touch;
        bone.is_selected = bone.is_selected && point.select;
        bone.location = location;
        bone.co = co;
        bone.co_head = head_co;
        bone.score = score_bone;
      }
    }
    head_index = index;
    head_co = co;
  });
  if (obedit.type == OB_MBALL) {
    r_pick.score = best;
    wm_xr_points_pick_circles(obedit, tip, origin, dir, radius_touch, radius_ray, r_pick);
  }
  if (bone.index != -1 && (r_pick.index == -1 || (bone.by_touch && !r_pick.by_touch))) {
    /* The bone itself, not one of its joints. */
    bool is_selected = true;
    wm_xr_points_foreach(scene, obedit, [&](const int index, const XrEditPoint &point) {
      if (ELEM(index, bone.index, bone.index_head)) {
        is_selected &= point.select;
      }
    });
    r_pick = bone;
    r_pick.is_selected = is_selected;
  }
  return r_pick.index != -1;
}

static void wm_xr_points_select_update(bContext *C, Object &obedit)
{
  if (obedit.type == OB_ARMATURE) {
    ED_armature_edit_sync_selection(id_cast<bArmature *>(obedit.data)->edbo);
  }
  /* The selection of these is an attribute. */
  const bool is_geometry = ELEM(obedit.type, OB_CURVES, OB_GREASE_PENCIL, OB_POINTCLOUD);
  DEG_id_tag_update(static_cast<ID *>(obedit.data),
                    is_geometry ? ID_RECALC_GEOMETRY : ID_RECALC_SELECT);
  WM_event_add_notifier(C, NC_GEOM | ND_SELECT, obedit.data);
}

bool wm_xr_points_select_by(bContext *C,
                            Object &obedit,
                            const bool select,
                            const FunctionRef<bool(const float3 &co)> fn)
{
  const Scene &scene = *CTX_data_scene(C);
  const float4x4 obmat = obedit.object_to_world();
  Set<int> changed;
  wm_xr_points_foreach(scene, obedit, [&](const int index, const XrEditPoint &point) {
    if (!point.is_handle && point.select != select && fn(math::transform_point(obmat, point.co))) {
      changed.add(index);
    }
  });
  if (!select) {
    /* Handles that are selected without their control point. */
    wm_xr_points_foreach(scene, obedit, [&](const int index, const XrEditPoint &point) {
      if (point.is_handle && point.select && !point.is_follower &&
          fn(math::transform_point(obmat, point.co)))
      {
        changed.add(index);
      }
    });
  }
  if (changed.is_empty()) {
    return false;
  }
  wm_xr_points_visit(
      scene, obedit, XrPointsWrite::Select, [&](const int index, XrEditPoint &point) {
        if (changed.contains(index) || (point.is_handle && changed.contains(point.parent))) {
          point.select = select;
        }
      });
  wm_xr_points_select_update(C, obedit);
  return true;
}

/** Make the picked element the active one. */
static void wm_xr_points_active_set(Object &obedit, const int index)
{
  switch (obedit.type) {
    case OB_CURVES_LEGACY:
    case OB_SURF: {
      Curve *cu = id_cast<Curve *>(obedit.data);
      int first = 0;
      for (const Nurb &nu : *BKE_curve_editNurbs_get(cu)) {
        const bool is_bezier = nu.type == CU_BEZIER;
        const int num = is_bezier ? nu.pntsu * 3 : nu.pntsu * nu.pntsv;
        if (index < first + num) {
          const void *vert = is_bezier ? static_cast<const void *>(&nu.bezt[(index - first) / 3]) :
                                         static_cast<const void *>(&nu.bp[index - first]);
          BKE_curve_nurb_vert_active_set(cu, &nu, vert);
          break;
        }
        first += num;
      }
      break;
    }
    case OB_LATTICE:
      id_cast<Lattice *>(obedit.data)->editlatt->latt->actbp = index;
      break;
    case OB_MBALL: {
      MetaBall *mb = id_cast<MetaBall *>(obedit.data);
      mb->lastelem = static_cast<MetaElem *>(BLI_findlink(mb->editelems, index));
      break;
    }
    case OB_ARMATURE: {
      bArmature *arm = id_cast<bArmature *>(obedit.data);
      arm->act_edbone = static_cast<EditBone *>(BLI_findlink(arm->edbo, index / 2));
      break;
    }
    default:
      break;
  }
}

void wm_xr_points_select(bContext *C, Object &obedit, const XrPointPick &pick, const bool select)
{
  wm_xr_points_visit(
      *CTX_data_scene(C), obedit, XrPointsWrite::Select, [&](const int index, XrEditPoint &point) {
        if (ELEM(index, pick.index, pick.index_head) ||
            (point.is_handle && point.parent == pick.index))
        {
          point.select = select;
        }
      });
  if (select) {
    wm_xr_points_active_set(obedit, pick.index);
  }
  if (select && pick.circle != XrElementCircle::None) {
    MetaElem *ml = id_cast<MetaBall *>(obedit.data)->lastelem;
    SET_FLAG_FROM_TEST(ml->flag, pick.circle == XrElementCircle::Radius, MB_SCALE_RAD);
  }
  wm_xr_points_select_update(C, obedit);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Moving Points
 * \{ */

struct XrPointsBackup {
  /** Hair curves and Grease Pencil drawings (in the order they are visited), shares the data. */
  Vector<bke::CurvesGeometry> curves;

  struct HandleTypes {
    BezTriple *bezt;
    decltype(BezTriple::h1) h1;
    decltype(BezTriple::h2) h2;
  };
  Vector<HandleTypes> handle_types;

  struct Element {
    MetaElem *ml;
    float4 quat;
    float rad;
    float stiffness;
    /** Dimensions, used by some types (cube, ellipsoid, ...). */
    float3 size;
  };
  Vector<Element> elements;

  struct Roll {
    EditBone *ebone;
    float roll;
    /** Z axis (object space). */
    float3 z_axis;
  };
  Vector<Roll> rolls;

  /** A control point of a curve. */
  struct Knot {
    /** Legacy curves, one of them is set. */
    BezTriple *bezt = nullptr;
    BPoint *bp = nullptr;
    /** Otherwise: index in #curves and of the point. */
    int curves = -1;
    int point = -1;
    /** Position in #XrPointsDeform::indices_. */
    int i;
    float radius;
    float tilt = 0.0f;
    /** Direction of the curve (object space, normalized), zero if it has none. */
    float3 tangent = float3(0.0f);
    /** How far the hand turned about the curve, continues over half a turn. */
    float twist = 0.0f;
  };
  Vector<Knot> knots;

  struct BoneSize {
    EditBone *ebone;
    /** The joint with a connected parent shares its radius. */
    EditBone *parent;
    bool is_envelope;
    int i_head, i_tail;
    float rad_head, rad_tail, rad_parent, dist, xwidth, zwidth;
  };
  Vector<BoneSize> bone_sizes;
  /** Anything of #knots or #bone_sizes was changed. */
  bool is_shape_changed = false;

  /** With X-axis mirror also bones that are not selected change. */
  struct Bone {
    EditBone *ebone;
    /** Only what #ED_armature_edit_transform_mirror_update changes is used. */
    EditBone values;
  };
  Vector<Bone> mirror_bones;
};

/** Curves of the object that are stored as #bke::CurvesGeometry. */
static void wm_xr_points_foreach_curves(const Scene &scene,
                                        Object &obedit,
                                        const FunctionRef<void(bke::CurvesGeometry &curves)> fn)
{
  if (obedit.type == OB_CURVES) {
    fn(id_cast<Curves *>(obedit.data)->geometry.wrap());
  }
  else if (obedit.type == OB_GREASE_PENCIL) {
    wm_xr_points_foreach_drawing(
        scene,
        obedit,
        [&](ed::greasepencil::MutableDrawingInfo &info, const float4x4 & /*to_object*/) {
          fn(info.drawing.strokes_for_write());
          info.drawing.tag_topology_changed();
        });
  }
}

static float3 wm_xr_points_direction(const float3 &from, const float3 &to)
{
  float length;
  const float3 direction = math::normalize_and_get_length(to - from, length);
  return length > 1e-6f ? direction : float3(0.0f);
}

/** Direction of a curve at a point without handles: from the previous to the next one. */
static float3 wm_xr_points_tangent(const int i,
                                   const IndexRange points,
                                   const bool is_cyclic,
                                   const FunctionRef<float3(int i)> co_fn)
{
  int prev = i - 1;
  int next = i + 1;
  if (prev < points.first()) {
    prev = is_cyclic ? points.last() : i;
  }
  if (next > points.last()) {
    next = is_cyclic ? points.first() : i;
  }
  return wm_xr_points_direction(co_fn(prev), co_fn(next));
}

/** \param indices: Maps the index of each moved point to its position in the list of them. */
static void wm_xr_points_knots_backup_legacy(ListBaseT<Nurb> &nurbs,
                                             const Map<int, int> &indices,
                                             Vector<XrPointsBackup::Knot> &r_knots)
{
  int index = 0;
  for (Nurb &nu : nurbs) {
    const bool is_bezier = nu.type == CU_BEZIER;
    const IndexRange points(is_bezier ? nu.pntsu : nu.pntsu * nu.pntsv);
    for (const int i : points) {
      const int *position = indices.lookup_ptr(index);
      index += is_bezier ? 3 : 1;
      if (!position) {
        continue;
      }
      XrPointsBackup::Knot knot;
      knot.i = *position;
      if (is_bezier) {
        knot.bezt = &nu.bezt[i];
        knot.radius = knot.bezt->radius;
        knot.tilt = knot.bezt->tilt;
        knot.tangent = wm_xr_points_direction(float3(knot.bezt->vec[0]),
                                              float3(knot.bezt->vec[2]));
      }
      else {
        knot.bp = &nu.bp[i];
        knot.radius = knot.bp->radius;
        knot.tilt = knot.bp->tilt;
        knot.tangent = wm_xr_points_tangent(
            i, points, (nu.flagu & CU_NURB_CYCLIC) != 0, [&](const int other) {
              return float3(nu.bp[other].vec);
            });
      }
      r_knots.append(knot);
    }
  }
}

/** \param first: Index of the first point (see #wm_xr_points_visit_curves). */
static void wm_xr_points_knots_backup(const bke::CurvesGeometry &curves,
                                      const int curves_index,
                                      const int first,
                                      const Map<int, int> &indices,
                                      Vector<XrPointsBackup::Knot> &r_knots)
{
  const VArray<float> radius = curves.radius();
  const VArray<float> tilt = curves.tilt();
  const VArray<bool> cyclic = curves.cyclic();
  const VArray<int8_t> types = curves.curve_types();
  const Span<float3> positions = curves.positions();
  const std::optional<Span<float3>> handles_left = curves.handle_positions_left();
  const std::optional<Span<float3>> handles_right = curves.handle_positions_right();
  const OffsetIndices<int> points_by_curve = curves.points_by_curve();
  for (const int curve : curves.curves_range()) {
    const IndexRange points = points_by_curve[curve];
    for (const int point : points) {
      const int *position = indices.lookup_ptr(first + point);
      if (!position) {
        continue;
      }
      XrPointsBackup::Knot knot;
      knot.i = *position;
      knot.curves = curves_index;
      knot.point = point;
      knot.radius = radius[point];
      knot.tilt = tilt[point];
      if (types[curve] == CURVE_TYPE_BEZIER && handles_left && handles_right) {
        knot.tangent = wm_xr_points_direction((*handles_left)[point], (*handles_right)[point]);
      }
      else {
        knot.tangent = wm_xr_points_tangent(
            point, points, cyclic[curve], [&](const int other) { return positions[other]; });
      }
      r_knots.append(knot);
    }
  }
}

static eArmature_Drawtype wm_xr_points_bone_drawtype(const bArmature &arm, const EditBone &ebone)
{
  return (ebone.drawtype == ARM_DRAW_TYPE_ARMATURE_DEFINED) ? arm.drawtype :
                                                              eArmature_Drawtype(ebone.drawtype);
}

bool wm_xr_points_bone_shows_size(const Object &obedit, const int index_head)
{
  if (obedit.type != OB_ARMATURE) {
    return false;
  }
  const bArmature &arm = *id_cast<const bArmature *>(obedit.data);
  const EditBone *ebone = static_cast<const EditBone *>(BLI_findlink(arm.edbo, index_head / 2));
  return ebone && ELEM(wm_xr_points_bone_drawtype(arm, *ebone),
                       ARM_DRAW_TYPE_ENVELOPE,
                       ARM_DRAW_TYPE_B_BONE);
}

static XrPointsBackup *wm_xr_points_backup_create(const Scene &scene,
                                                  Object &obedit,
                                                  const Map<int, int> &indices)
{
  XrPointsBackup *backup = MEM_new<XrPointsBackup>(__func__);
  switch (obedit.type) {
    case OB_CURVES:
      backup->curves.append(id_cast<Curves *>(obedit.data)->geometry.wrap());
      break;
    case OB_GREASE_PENCIL:
      wm_xr_points_foreach_drawing(
          scene,
          obedit,
          [&](ed::greasepencil::MutableDrawingInfo &info, const float4x4 & /*to_object*/) {
            backup->curves.append(info.drawing.strokes());
          });
      break;
    case OB_CURVES_LEGACY:
      wm_xr_points_knots_backup_legacy(
          *BKE_curve_editNurbs_get(id_cast<Curve *>(obedit.data)), indices, backup->knots);
      for (Nurb &nu : *BKE_curve_editNurbs_get(id_cast<Curve *>(obedit.data))) {
        if (nu.type == CU_BEZIER) {
          for (BezTriple &bezt : MutableSpan(nu.bezt, nu.pntsu)) {
            backup->handle_types.append({&bezt, bezt.h1, bezt.h2});
          }
        }
      }
      break;
    case OB_MBALL:
      for (MetaElem &ml : *id_cast<MetaBall *>(obedit.data)->editelems) {
        if ((ml.flag & SELECT) && !(ml.flag & MB_HIDE)) {
          backup->elements.append({&ml, float4(ml.quat), ml.rad, ml.s, float3(&ml.expx)});
        }
      }
      break;
    case OB_ARMATURE: {
      int index = 0;
      for (EditBone &ebone : *id_cast<bArmature *>(obedit.data)->edbo) {
        if (indices.contains(index) && indices.contains(index + 1)) {
          float mat[3][3];
          ED_armature_ebone_to_mat3(&ebone, mat);
          backup->rolls.append({&ebone, ebone.roll, float3(mat[2])});
          const bArmature &arm = *id_cast<bArmature *>(obedit.data);
          const eArmature_Drawtype drawtype = wm_xr_points_bone_drawtype(arm, ebone);
          if (ELEM(drawtype, ARM_DRAW_TYPE_ENVELOPE, ARM_DRAW_TYPE_B_BONE)) {
            EditBone *parent = (ebone.flag & BONE_CONNECTED) ? ebone.parent : nullptr;
            backup->bone_sizes.append({&ebone,
                                       parent,
                                       drawtype == ARM_DRAW_TYPE_ENVELOPE,
                                       indices.lookup(index),
                                       indices.lookup(index + 1),
                                       ebone.rad_head,
                                       ebone.rad_tail,
                                       parent ? parent->rad_tail : 0.0f,
                                       ebone.dist,
                                       ebone.xwidth,
                                       ebone.zwidth});
          }
        }
        index += 2;
      }
      if (id_cast<bArmature *>(obedit.data)->flag & ARM_MIRROR_EDIT) {
        for (EditBone &ebone : *id_cast<bArmature *>(obedit.data)->edbo) {
          backup->mirror_bones.append({&ebone, ebone});
        }
      }
      break;
    }
    default:
      break;
  }
  int first = 0;
  for (const int i : backup->curves.index_range()) {
    wm_xr_points_knots_backup(backup->curves[i], i, first, indices, backup->knots);
    first += backup->curves[i].points_num() * 3;
  }
  return backup;
}

XrPointsDeform::~XrPointsDeform()
{
  this->clear();
}

void XrPointsDeform::clear()
{
  MEM_delete(backup_);
  backup_ = nullptr;
  indices_.clear();
  this->start.clear();
  obedit_ = nullptr;
  data_ = nullptr;
}

/** Something that changes when the points are replaced, e.g. by undo. */
static const void *wm_xr_points_data_get(const Object &obedit)
{
  switch (obedit.type) {
    case OB_CURVES_LEGACY:
    case OB_SURF:
      return id_cast<const Curve *>(obedit.data)->editnurb->nurbs.first();
    case OB_LATTICE:
      return id_cast<const Lattice *>(obedit.data)->editlatt->latt->def;
    case OB_MBALL:
      return id_cast<const MetaBall *>(obedit.data)->editelems->first();
    case OB_ARMATURE:
      return id_cast<const bArmature *>(obedit.data)->edbo->first();
    default:
      return obedit.data;
  }
}

/** Number of points, including the hidden ones. */
static int wm_xr_points_num(const Scene &scene, Object &obedit)
{
  int num = 0;
  wm_xr_points_foreach(
      scene, obedit, [&](const int index, const XrEditPoint & /*point*/) { num = index + 1; });
  return num;
}

void XrPointsDeform::init(const Scene &scene, Object &obedit, const Span<int> indices)
{
  this->clear();
  if (indices.is_empty() || !wm_xr_points_supported(&obedit)) {
    return;
  }
  obedit_ = &obedit;
  data_ = wm_xr_points_data_get(obedit);
  points_num_ = wm_xr_points_num(scene, obedit);
  Map<int, float3> locations;
  Map<int, int> wanted;
  for (const int i : indices.index_range()) {
    wanted.add(indices[i], i);
  }
  wm_xr_points_foreach(scene, obedit, [&](const int index, const XrEditPoint &point) {
    if (wanted.contains(index)) {
      locations.add(index, point.co);
    }
  });
  for (const int index : indices) {
    indices_.append(index);
    this->start.append(locations.lookup_default(index, float3(0.0f)));
  }
  backup_ = wm_xr_points_backup_create(scene, obedit, wanted);
}

bool XrPointsDeform::is_valid(const Scene &scene) const
{
  return wm_xr_points_supported(obedit_) && wm_xr_points_data_get(*obedit_) == data_ &&
         wm_xr_points_num(scene, *obedit_) == points_num_;
}

/** Handles that are moved without their control point can't stay automatic, like the desktop. */
static void wm_xr_points_curves_handles_update(bke::CurvesGeometry &curves,
                                               const Set<int> &moved,
                                               const int first)
{
  if (!curves.has_curve_with_type(CURVE_TYPE_BEZIER)) {
    return;
  }
  const int points_num = curves.points_num();
  Vector<int> align_left, align_right;
  bool any_handle = false;
  auto is_moved = [&](const int kind, const int i) {
    return moved.contains(first + points_num * kind + i);
  };
  for (const int i : IndexRange(points_num)) {
    any_handle |= !is_moved(0, i) && (is_moved(1, i) || is_moved(2, i));
  }
  if (any_handle) {
    MutableSpan<int8_t> types_left = curves.handle_types_left_for_write();
    MutableSpan<int8_t> types_right = curves.handle_types_right_for_write();
    for (const int i : IndexRange(points_num)) {
      const bool left = is_moved(1, i);
      const bool right = is_moved(2, i);
      if (is_moved(0, i) || left == right) {
        continue;
      }
      if (types_left[i] == BEZIER_HANDLE_AUTO && types_right[i] == BEZIER_HANDLE_AUTO) {
        types_left[i] = types_right[i] = BEZIER_HANDLE_ALIGN;
      }
      int8_t &type = left ? types_left[i] : types_right[i];
      type = (type == BEZIER_HANDLE_AUTO)   ? int8_t(BEZIER_HANDLE_ALIGN) :
             (type == BEZIER_HANDLE_VECTOR) ? int8_t(BEZIER_HANDLE_FREE) :
                                              type;
      if (left && types_right[i] == BEZIER_HANDLE_ALIGN) {
        align_right.append(i);
      }
      else if (right && types_left[i] == BEZIER_HANDLE_ALIGN) {
        align_left.append(i);
      }
    }
    IndexMaskMemory memory;
    const Span<float3> positions = curves.positions();
    MutableSpan<float3> handles_left = curves.handle_positions_left_for_write();
    MutableSpan<float3> handles_right = curves.handle_positions_right_for_write();
    bke::curves::bezier::calculate_single_aligned_handles(
        IndexMask::from_indices(align_left.as_span(), memory),
        positions,
        handles_right,
        handles_left);
    bke::curves::bezier::calculate_single_aligned_handles(
        IndexMask::from_indices(align_right.as_span(), memory),
        positions,
        handles_left,
        handles_right);
  }
  curves.calculate_bezier_auto_handles();
}

static void wm_xr_points_moved_update(bContext *C, Object &obedit, const Set<int> &moved)
{
  const Scene &scene = *CTX_data_scene(C);
  if (ELEM(obedit.type, OB_CURVES, OB_GREASE_PENCIL)) {
    int first = 0;
    wm_xr_points_foreach_curves(scene, obedit, [&](bke::CurvesGeometry &curves) {
      wm_xr_points_curves_handles_update(curves, moved, first);
      curves.tag_positions_changed();
      first += curves.points_num() * 3;
    });
    DEG_id_tag_update(static_cast<ID *>(obedit.data), ID_RECALC_GEOMETRY);
  }
  else {
    /* Without transform elements only what depends on the points is updated: handles, connected
     * and mirrored bones, points inside of the lattice. */
    TransVertStore tvs{};
    ED_transverts_update_obedit(&tvs, &obedit);
  }
  WM_event_add_notifier(C, NC_GEOM | ND_DATA, obedit.data);
}

/** Turning the hand about a curve by less than this does nothing, moving it always turns it a bit.
 */
static constexpr float points_tilt_threshold = DEG2RADF(15.0f);

/** The change of the tilt, for a hand that turned by \a rotation since the start. */
static float wm_xr_points_knot_tilt(XrPointsBackup::Knot &knot, const math::Quaternion &rotation)
{
  if (math::is_zero(knot.tangent)) {
    return 0.0f;
  }
  /* Only the part of the rotation about the curve. */
  const float twist = 2.0f *
                      atan2f(math::dot(rotation.imaginary_part(), knot.tangent), rotation.w);
  knot.twist += angle_wrap_rad(twist - knot.twist);
  return copysignf(max_ff(fabsf(knot.twist) - points_tilt_threshold, 0.0f), knot.twist);
}

void XrPointsDeform::apply_shape(const Scene &scene,
                                 const math::Quaternion &rotation,
                                 const XrPointsShape &shape)
{
  auto factor_get = [&](const int i) {
    return shape.factors.is_empty() ? 1.0f : shape.factors[i];
  };
  auto size_get = [&](const float factor) { return 1.0f + (shape.size - 1.0f) * factor; };

  if (!backup_->knots.is_empty()) {
    Vector<MutableSpan<float>> radii, tilts;
    wm_xr_points_foreach_curves(scene, *obedit_, [&](bke::CurvesGeometry &curves) {
      radii.append(curves.radius_for_write());
      if (shape.use_tilt && obedit_->type == OB_CURVES) {
        tilts.append(curves.tilt_for_write());
        curves.tag_normals_changed();
      }
      curves.tag_radii_changed();
    });
    for (XrPointsBackup::Knot &knot : backup_->knots) {
      const float factor = factor_get(knot.i);
      const float radius = knot.radius * size_get(factor);
      const float tilt = knot.tilt +
                         (shape.use_tilt ? wm_xr_points_knot_tilt(knot, rotation) * factor : 0.0f);
      if (knot.bezt) {
        knot.bezt->radius = radius;
        knot.bezt->tilt = tilt;
      }
      else if (knot.bp) {
        knot.bp->radius = radius;
        knot.bp->tilt = tilt;
      }
      else if (radii.index_range().contains(knot.curves)) {
        radii[knot.curves][knot.point] = radius;
        if (!tilts.is_empty()) {
          tilts[knot.curves][knot.point] = tilt;
        }
      }
    }
  }

  for (const XrPointsBackup::BoneSize &bone : backup_->bone_sizes) {
    const float size = size_get(min_ff(factor_get(bone.i_head), factor_get(bone.i_tail)));
    if (bone.is_envelope) {
      bone.ebone->rad_head = bone.rad_head * size;
      bone.ebone->rad_tail = bone.rad_tail * size;
      bone.ebone->dist = bone.dist * size;
      if (bone.parent) {
        /* The start of a connected bone is drawn with the radius of its parent. */
        bone.parent->rad_tail = bone.rad_parent * size;
      }
    }
    else {
      bone.ebone->xwidth = bone.xwidth * size;
      bone.ebone->zwidth = bone.zwidth * size;
    }
  }
}

void XrPointsDeform::apply(bContext *C,
                           const float4x4 &delta,
                           const FunctionRef<float3(int i)> co_fn,
                           const XrPointsShape &shape)
{
  const Scene &scene = *CTX_data_scene(C);
  if (this->is_empty() || !this->is_valid(scene)) {
    return;
  }
  Map<int, float3> locations;
  Set<int> moved;
  for (const int i : indices_.index_range()) {
    locations.add(indices_[i], co_fn(i));
    moved.add(indices_[i]);
  }
  wm_xr_points_visit(
      scene, *obedit_, XrPointsWrite::Location, [&](const int index, XrEditPoint &point) {
        if (const float3 *co = locations.lookup_ptr(index)) {
          point.co = *co;
        }
      });

  float3 location, scale;
  math::Quaternion rotation;
  math::to_loc_rot_scale_safe<true>(delta, location, rotation, scale);
  const float scale_factor = math::reduce_add(math::abs(scale)) / 3.0f;
  const bool is_uniform = math::reduce_max(math::abs(math::abs(scale) - scale_factor)) <
                          1e-3f * scale_factor;
  for (const XrPointsBackup::Element &element : backup_->elements) {
    mul_qt_qtqt(element.ml->quat, &rotation.w, element.quat);
    normalize_qt(element.ml->quat);
    /* Like the transform: scaling along an axis changes the dimensions, otherwise the radius or
     * stiffness. */
    float mat[3][3];
    quat_to_mat3(mat, element.quat);
    for (int axis = 0; axis < 3; axis++) {
      const float factor = is_uniform ?
                               1.0f :
                               math::length(math::transform_direction(delta, float3(mat[axis])));
      (&element.ml->expx)[axis] = element.size[axis] * factor;
    }
    const bool scale_radius = (element.ml->flag & MB_SCALE_RAD) != 0;
    element.ml->rad = element.rad * (is_uniform && scale_radius ? scale_factor : 1.0f);
    element.ml->s = element.stiffness * (is_uniform && !scale_radius ? scale_factor : 1.0f);
  }
  if (shape.use_tilt || shape.size != 1.0f || backup_->is_shape_changed) {
    this->apply_shape(scene, rotation, shape);
    backup_->is_shape_changed = true;
  }
  wm_xr_points_moved_update(C, *obedit_, moved);
  for (const XrPointsBackup::Roll &roll : backup_->rolls) {
    /* The roll is relative to the direction of the bone. */
    const float3 z_axis = math::normalize(math::transform_point(rotation, roll.z_axis));
    roll.ebone->roll = ED_armature_ebone_roll_to_vector(roll.ebone, z_axis, false);
  }
  if (!backup_->mirror_bones.is_empty() && !backup_->rolls.is_empty()) {
    /* Again, now with the roll. */
    ED_armature_edit_transform_mirror_update(obedit_);
  }
}

void XrPointsDeform::restore(bContext *C)
{
  const Scene &scene = *CTX_data_scene(C);
  if (this->is_empty() || !this->is_valid(scene)) {
    return;
  }
  if (!backup_->curves.is_empty()) {
    int i = 0;
    wm_xr_points_foreach_curves(scene, *obedit_, [&](bke::CurvesGeometry &curves) {
      if (i < backup_->curves.size()) {
        curves = backup_->curves[i++];
        curves.tag_topology_changed();
      }
    });
    DEG_id_tag_update(static_cast<ID *>(obedit_->data), ID_RECALC_GEOMETRY);
    WM_event_add_notifier(C, NC_GEOM | ND_DATA, obedit_->data);
    return;
  }
  for (const XrPointsBackup::HandleTypes &types : backup_->handle_types) {
    types.bezt->h1 = types.h1;
    types.bezt->h2 = types.h2;
  }
  this->apply(C, float4x4::identity(), [&](const int i) { return this->start[i]; });
  for (const XrPointsBackup::HandleTypes &types : backup_->handle_types) {
    /* A single moved handle changed them again. */
    types.bezt->h1 = types.h1;
    types.bezt->h2 = types.h2;
  }
  for (const XrPointsBackup::Roll &roll : backup_->rolls) {
    roll.ebone->roll = roll.roll;
  }
  for (const XrPointsBackup::Element &element : backup_->elements) {
    copy_qt_qt(element.ml->quat, element.quat);
    element.ml->rad = element.rad;
    element.ml->s = element.stiffness;
    copy_v3_v3(&element.ml->expx, element.size);
  }
  for (const XrPointsBackup::Bone &bone : backup_->mirror_bones) {
    EditBone &ebone = *bone.ebone;
    const EditBone &values = bone.values;
    copy_v3_v3(ebone.head, values.head);
    copy_v3_v3(ebone.tail, values.tail);
    ebone.roll = values.roll;
    ebone.rad_head = values.rad_head;
    ebone.rad_tail = values.rad_tail;
    ebone.dist = values.dist;
    ebone.weight = values.weight;
    ebone.segments = values.segments;
    ebone.xwidth = values.xwidth;
    ebone.zwidth = values.zwidth;
    ebone.roll1 = values.roll1;
    ebone.roll2 = values.roll2;
    ebone.curve_in_x = values.curve_in_x;
    ebone.curve_in_z = values.curve_in_z;
    ebone.curve_out_x = values.curve_out_x;
    ebone.curve_out_z = values.curve_out_z;
    ebone.ease1 = values.ease1;
    ebone.ease2 = values.ease2;
    copy_v3_v3(ebone.scale_in, values.scale_in);
    copy_v3_v3(ebone.scale_out, values.scale_out);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Operators
 * \{ */

bool wm_xr_points_operator_call(bContext *C, const Object &obedit, const XrPointsOperator type)
{
  struct Idnames {
    const char *extrude;
    const char *duplicate;
    const char *remove;
  };
  Idnames idnames = {};
  switch (obedit.type) {
    case OB_CURVES_LEGACY:
    case OB_SURF:
      idnames = {"CURVE_OT_extrude", "CURVE_OT_duplicate", "CURVE_OT_delete"};
      break;
    case OB_MBALL:
      idnames = {nullptr, "MBALL_OT_duplicate_metaelems", "MBALL_OT_delete_metaelems"};
      break;
    case OB_ARMATURE:
      idnames = {"ARMATURE_OT_extrude", "ARMATURE_OT_duplicate", "ARMATURE_OT_delete"};
      break;
    case OB_CURVES:
      idnames = {"CURVES_OT_extrude", "CURVES_OT_duplicate", "CURVES_OT_delete"};
      break;
    case OB_GREASE_PENCIL:
      idnames = {
          "GREASE_PENCIL_OT_extrude", "GREASE_PENCIL_OT_duplicate", "GREASE_PENCIL_OT_delete"};
      break;
    case OB_POINTCLOUD:
      idnames = {nullptr, "POINTCLOUD_OT_duplicate", "POINTCLOUD_OT_delete"};
      break;
    default:
      break;
  }
  const char *idname = (type == XrPointsOperator::Extrude)   ? idnames.extrude :
                       (type == XrPointsOperator::Duplicate) ? idnames.duplicate :
                                                               idnames.remove;
  return idname && wm_xr_model_operator_call(C, idname, nullptr);
}

/** Part of a running operator that adds the undo step. */
static bool wm_xr_points_operator_call_nested(bContext *C,
                                              const Object &obedit,
                                              const XrPointsOperator type)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  wm->op_undo_depth++;
  const bool finished = wm_xr_points_operator_call(C, obedit, type);
  wm->op_undo_depth--;
  return finished;
}

XrPointsExtrude::~XrPointsExtrude()
{
  this->clear();
}

void XrPointsExtrude::clear()
{
  for (Item &item : items_) {
    if (item.curve_backup) {
      ED_curve_edit_backup_free(item.curve_backup);
    }
  }
  items_.clear();
}

static constexpr int bone_select_flags = BONE_SELECTED | BONE_ROOTSEL | BONE_TIPSEL;

bool XrPointsExtrude::run(bContext *C)
{
  this->clear();
  const Object *obact = CTX_data_edit_object(C);
  if (!obact) {
    return false;
  }
  const Scene &scene = *CTX_data_scene(C);
  for (Object *ob : wm_xr_direct_edit_objects(C)) {
    Item item{ob};
    if (ELEM(ob->type, OB_CURVES_LEGACY, OB_SURF)) {
      item.curve_backup = ED_curve_edit_backup_create(ob);
    }
    else if (ob->type == OB_CURVES) {
      item.curves.append(id_cast<Curves *>(ob->data)->geometry.wrap());
    }
    else if (ob->type == OB_GREASE_PENCIL) {
      wm_xr_points_foreach_drawing(
          scene,
          *ob,
          [&](ed::greasepencil::MutableDrawingInfo &info, const float4x4 & /*to_object*/) {
            item.curves.append(info.drawing.strokes());
          });
    }
    else if (ob->type == OB_ARMATURE) {
      const bArmature &arm = *id_cast<bArmature *>(ob->data);
      for (EditBone &ebone : *arm.edbo) {
        item.bones.append({&ebone, ebone.flag & bone_select_flags});
      }
      item.bone_active = arm.act_edbone;
    }
    items_.append(std::move(item));
  }
  if (!wm_xr_points_operator_call_nested(C, *obact, XrPointsOperator::Extrude)) {
    this->clear();
    return false;
  }
  return true;
}

void XrPointsExtrude::cancel(bContext *C)
{
  const Object *obact = CTX_data_edit_object(C);
  if (!obact) {
    return;
  }
  if (obact->type != OB_ARMATURE) {
    /* Not by deleting the selection: when neighboring points are extruded together, the selected
     * ones are the original points and the new ones stay in their place. */
    const Scene &scene = *CTX_data_scene(C);
    const Vector<Object *> objects = wm_xr_direct_edit_objects(C);
    for (Item &item : items_) {
      Object *ob = item.obedit;
      if (!objects.contains(ob)) {
        continue;
      }
      if (item.curve_backup) {
        ED_curve_edit_backup_restore(CTX_data_main(C), ob, item.curve_backup);
      }
      else {
        int i = 0;
        wm_xr_points_foreach_curves(scene, *ob, [&](bke::CurvesGeometry &curves) {
          if (i < item.curves.size()) {
            curves = item.curves[i++];
            curves.tag_topology_changed();
          }
        });
        DEG_id_tag_update(static_cast<ID *>(ob->data), ID_RECALC_GEOMETRY);
      }
      WM_event_add_notifier(C, NC_GEOM | ND_DATA, ob->data);
    }
    this->clear();
    return;
  }

  /* Only the tips of the new bones are selected. */
  for (Object *ob : wm_xr_direct_edit_objects(C)) {
    for (EditBone &ebone : *id_cast<bArmature *>(ob->data)->edbo) {
      if ((ebone.flag & BONE_TIPSEL) &&
          math::distance_squared(float3(ebone.head), float3(ebone.tail)) < 1e-10f)
      {
        ED_armature_ebone_select_set(&ebone, true);
      }
    }
  }
  wm_xr_points_operator_call_nested(C, *obact, XrPointsOperator::Delete);

  /* Back to the selection from before. */
  for (const Item &item : items_) {
    if (!wm_xr_direct_edit_objects(C).contains(item.obedit)) {
      continue;
    }
    bArmature &arm = *id_cast<bArmature *>(item.obedit->data);
    for (const Item::Bone &bone : item.bones) {
      if (BLI_findindex(arm.edbo, bone.ebone) != -1) {
        bone.ebone->flag = eBone_Flag((bone.ebone->flag & ~bone_select_flags) | bone.flag);
      }
    }
    if (item.bone_active && BLI_findindex(arm.edbo, item.bone_active) != -1) {
      arm.act_edbone = item.bone_active;
    }
    wm_xr_points_select_update(C, *item.obedit);
  }
  this->clear();
}

/** \} */

}  // namespace blender
