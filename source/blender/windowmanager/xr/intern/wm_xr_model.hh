/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * Live modeling in VR: building blocks for the hand tools (see `wm_xr_direct.cc`) that change the
 * real mesh while the trigger is held, implemented in `wm_xr_model.cc`.
 */

#pragma once

#include "BLI_function_ref.hh"
#include "BLI_math_matrix_types.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"
#include "BLI_vector.hh"

#include "ED_mesh.hh"

namespace blender {

struct BMPartialUpdate;
struct BMVert;
struct BMesh;
struct bContext;
struct EditMesh;
struct Mesh;
struct Object;
struct PointerRNA;

/* -------------------------------------------------------------------- */
/** \name Update Rate
 * \{ */

/**
 * Limits how often a live tool updates the mesh: at most half of the time is spent on updates, so
 * the VR view stays responsive with dense meshes. Skipped updates are caught up by the next ones,
 * the final one (on release) is never skipped.
 */
struct XrLiveRate {
  double time_start = 0.0;
  double time_next = 0.0;

  bool is_due() const;
  void begin();
  void end();
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Moving Vertices
 * \{ */

/**
 * Vertices of an edit-mesh that follow the hand. Only valid as long as the topology of the mesh
 * doesn't change, see #is_valid.
 */
class XrMeshDeform {
 private:
  Object *obedit_ = nullptr;
  /** For checking validity only, the edit-mesh may be freed (undo, leaving edit mode). */
  const EditMesh *em_ = nullptr;
  /** Undo keeps the edit-mesh but replaces its #BMesh. */
  const BMesh *bm_ = nullptr;
  int totvert_ = 0;
  int totface_ = 0;
  Vector<BMVert *> verts_;
  BMPartialUpdate *partial_ = nullptr;

 public:
  /** Start locations of the vertices (object space). */
  Vector<float3> start;

  XrMeshDeform() = default;
  XrMeshDeform(const XrMeshDeform &) = delete;
  XrMeshDeform &operator=(const XrMeshDeform &) = delete;
  ~XrMeshDeform();

  void init(Object *obedit, Span<BMVert *> verts);
  void clear();
  bool is_empty() const
  {
    return verts_.is_empty();
  }
  bool is_valid() const;
  /** Move the vertices back to their start locations. */
  void restore(bContext *C);
  /** Move the vertices, \a co_fn returns the new location (object space) for each index. */
  void apply(bContext *C, FunctionRef<float3(int index)> co_fn);
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Operators on the Live Mesh
 * \{ */

/**
 * Runs a mesh operator again and again on the same start state while its settings change, so the
 * result is seen on the real mesh.
 */
class XrLiveOperator {
 private:
  struct Item {
    Object *obedit;
    const EditMesh *em;
    BMBackup backup;
  };
  Vector<Item> items_;

  void clear();

 public:
  XrLiveOperator() = default;
  XrLiveOperator(const XrLiveOperator &) = delete;
  XrLiveOperator &operator=(const XrLiveOperator &) = delete;
  ~XrLiveOperator();

  /**
   * Remember the current mesh as start state. Mesh operators change the selected elements of all
   * objects in edit mode (\a objects), so those are remembered too.
   */
  void init(Object *obedit, Span<Object *> objects);
  bool is_valid() const;
  /** Restore the start state and run the operator on it. \return False if it did nothing. */
  bool run(bContext *C, const char *idname, FunctionRef<void(PointerRNA &ptr)> set_props);
  /** Go back to the start state. */
  void restore(bContext *C);
};

/** Run an operator with its exec callback. \return True if it finished. */
bool wm_xr_model_operator_call(bContext *C,
                               const char *idname,
                               FunctionRef<void(PointerRNA &ptr)> set_props);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Mirror
 * \{ */

/** A vertex that follows another one mirrored. */
struct XrMirrorVert {
  BMVert *vert;
  /** Index of the vertex it follows. */
  int source;
  /** Bit for each flipped axis. */
  int flip;
};

/** Is mirrored editing (X, Y or Z in the mesh options) enabled for the edited object? */
bool wm_xr_model_mirror_enabled(const Object *obedit);

/**
 * Find the mirrored vertices of \a verts for the axes enabled in the mesh options.
 * \param r_on_plane: For each of \a verts, bits of the axes on whose mirror plane it is (it has
 * to stay there).
 * \param r_mirror: The vertices that are not in \a verts themselves.
 * \return False if some vertices of \a verts mirror each other, then \a r_mirror is empty.
 */
bool wm_xr_model_mirror_find(Object *obedit,
                             Span<BMVert *> verts,
                             Vector<int> &r_on_plane,
                             Vector<XrMirrorVert> &r_mirror);

/** Flip the axes in \a flip and flatten the axes in \a on_plane. */
float3 wm_xr_model_mirror_co(float3 co, int flip, int on_plane);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Loop Slide
 * \{ */

/** Slides a new single loop cut along the edges it crosses. */
class XrLoopSlide {
 private:
  XrMeshDeform deform_;
  /** The ends of the crossed edge of each vertex (object space). */
  Vector<float3> side_a_;
  Vector<float3> side_b_;

 public:
  /**
   * The cut has to be selected. \a co_a and \a co_b are the ends (object space) of the edge that
   * was touched, the slide factor counts from \a co_a.
   */
  void init(Object *obedit, const float3 &co_a, const float3 &co_b);
  void clear();
  bool is_valid() const
  {
    return deform_.is_valid();
  }
  void apply(bContext *C, float factor);
};

/** \} */

}  // namespace blender
