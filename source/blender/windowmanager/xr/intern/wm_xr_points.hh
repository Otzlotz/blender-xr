/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * Editing the points of objects that are not meshes with the hands: curves, surfaces, lattices,
 * metaballs, armatures (joints), hair curves, point clouds and Grease Pencil strokes. Implemented
 * in `wm_xr_points.cc`, used for selecting (`wm_xr_direct.cc`) and moving (`wm_xr_tools.cc`).
 */

#pragma once

#include "BLI_function_ref.hh"
#include "BLI_math_matrix_types.hh"
#include "BLI_math_quaternion_types.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"
#include "BLI_vector.hh"

#include "BKE_curves.hh"

namespace blender {

struct bContext;
struct CurveEditBackup;
struct Object;
struct Scene;
struct XrPointsBackup;

/** A visible point of an object in edit mode. */
struct XrEditPoint {
  /** Location in object space. */
  float3 co;
  bool select;
  /** Handle of a Bezier control point. */
  bool is_handle = false;
  /** Handle: its control point is selected, so it moves along. */
  bool is_follower = false;
  /** Handle: it is drawn, because something of its control point is selected. */
  bool is_handle_visible = false;
  /** Handle: index of its control point. Tail of a bone: index of the head. Otherwise -1. */
  int parent = -1;
  /** Curve the point is part of (consecutive points are connected), -1 if none. */
  int strand = -1;
  /** That curve is closed: its last point is connected with the first one. */
  bool is_cyclic = false;
};

/** Can the points of \a obedit (in edit mode) be edited with the hands? */
bool wm_xr_points_supported(const Object *obedit);

/** Call \a fn for all visible points, always in the same order. */
void wm_xr_points_foreach(const Scene &scene,
                          Object &obedit,
                          FunctionRef<void(int index, const XrEditPoint &point)> fn);

/** The circles of a metaball element, they choose what scaling the element changes. */
enum class XrElementCircle { None, Radius, Stiffness };

/** What a controller touches or points at. */
struct XrPointPick {
  int index = -1;
  /** A bone: \a index is its tail and this the head. */
  int index_head = -1;
  /** A circle of the metaball element was picked, not its center. */
  XrElementCircle circle = XrElementCircle::None;
  bool by_touch = false;
  bool is_selected = false;
  /** World space. */
  float3 location;
  /** The point (or the ends of the bone). */
  float3 co, co_head;
  /** Lower is better, for comparing several objects. Touching is always better than pointing. */
  float score;
};
/**
 * \param dir: Normalized.
 * \param radius_touch, radius_ray: World space, \a radius_ray also grows with the distance.
 */
bool wm_xr_points_pick(const Scene &scene,
                       Object &obedit,
                       const float3 &tip,
                       const float3 &origin,
                       const float3 &dir,
                       float radius_touch,
                       float radius_ray,
                       XrPointPick &r_pick);

/** Select or deselect the picked point (with its handles) or bone and make it active. */
void wm_xr_points_select(bContext *C, Object &obedit, const XrPointPick &pick, bool select);
/** Select or deselect all points (not handles) for which \a fn returns true (world space).
 * \return True if the selection changed. */
bool wm_xr_points_select_by(bContext *C,
                            Object &obedit,
                            bool select,
                            FunctionRef<bool(const float3 &co)> fn);

/** Does the armature show the size of this bone (envelopes and B-Bones)? */
bool wm_xr_points_bone_shows_size(const Object &obedit, int index_head);

/** Changes of the moved points besides their location. */
struct XrPointsShape {
  /** Factor for the radius of curves, for envelopes and the display size of B-Bones. */
  float size = 1.0f;
  /** Turning the hand about the curve changes the tilt. */
  bool use_tilt = false;
  /** Proportional editing: how much each of the indices changes (0..1), empty for all of it. */
  Span<float> factors;
};

/** Moves some points of an object, they follow the hand. */
class XrPointsDeform {
 private:
  Object *obedit_ = nullptr;
  const void *data_ = nullptr;
  int points_num_ = 0;
  Vector<int> indices_;
  /** State of the moved elements that is more than a location. */
  XrPointsBackup *backup_ = nullptr;

  void apply_shape(const Scene &scene,
                   const math::Quaternion &rotation,
                   const XrPointsShape &shape);

 public:
  /** Start locations of the points (object space). */
  Vector<float3> start;

  XrPointsDeform() = default;
  XrPointsDeform(const XrPointsDeform &) = delete;
  XrPointsDeform &operator=(const XrPointsDeform &) = delete;
  ~XrPointsDeform();

  /** \param indices: Points to move, ascending. */
  void init(const Scene &scene, Object &obedit, Span<int> indices);
  void clear();
  bool is_empty() const
  {
    return indices_.is_empty();
  }
  bool is_valid(const Scene &scene) const;
  /**
   * Move the points, \a co_fn returns the new location (object space) for each of the indices.
   * \param delta: The change of the selection (object space), selected metaball elements and bones
   * also rotate and scale by it.
   */
  void apply(bContext *C,
             const float4x4 &delta,
             FunctionRef<float3(int i)> co_fn,
             const XrPointsShape &shape = {});
  void restore(bContext *C);
};

/** The operators of the object type for what the VR menus and hand tools do with meshes. */
enum class XrPointsOperator { Extrude, Duplicate, Delete };
/** Runs it with its own undo step. \return True if the operator ran. */
bool wm_xr_points_operator_call(bContext *C, const Object &obedit, XrPointsOperator type);

/** Extrudes the selection of all objects in edit mode, and can take it back. */
class XrPointsExtrude {
 private:
  /** An object before it was extruded. */
  struct Item {
    Object *obedit;
    /** Hair curves and Grease Pencil drawings, shares the data. */
    Vector<bke::CurvesGeometry> curves;
    /** Legacy curves and surfaces. */
    CurveEditBackup *curve_backup = nullptr;
    /** Armatures: only the selection, the new bones are deleted. */
    struct Bone {
      EditBone *ebone;
      int flag;
    };
    Vector<Bone> bones;
    EditBone *bone_active = nullptr;
  };
  Vector<Item> items_;

 public:
  XrPointsExtrude() = default;
  XrPointsExtrude(const XrPointsExtrude &) = delete;
  XrPointsExtrude &operator=(const XrPointsExtrude &) = delete;
  ~XrPointsExtrude();

  void clear();
  /** Extrude without an undo step, the caller adds it when the points are moved. */
  bool run(bContext *C);
  /** Go back to the state before #run. Armatures: the new bones must not be moved anymore. */
  void cancel(bContext *C);
};

}  // namespace blender
