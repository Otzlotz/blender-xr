/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * Mesh tools in the hand that are more than one operator with a distance: slide, shrink/fatten,
 * bisect, spin, rip and knife, implemented in `wm_xr_mesh_tools.cc`. They are used by
 * #WM_OT_xr_hand_tool (`wm_xr_direct.cc`), which finds the element, changes the selection and
 * restores the mesh when the tool is cancelled.
 */

#pragma once

#include <memory>
#include <string>

#include "BLI_function_ref.hh"
#include "BLI_math_matrix_types.hh"
#include "BLI_math_vector_types.hh"

namespace blender {

class XrLiveOperator;
struct BMElem;
struct BMFace;
struct Object;
struct bContext;

/** Input of a tool, updated with every event of the controller. All locations in world space. */
struct XrMeshToolInput {
  /** Aim pose of the controller (without scale). */
  float4x4 aim = float4x4::identity();
  float3 tip = float3(0.0f);
  /** Tip when the trigger was pressed. */
  float3 tip_start = float3(0.0f);
  /** World units per real meter. */
  float scale = 1.0f;
  /** Factor for movements, smaller than 1 with the Shift modifier. */
  float precision = 1.0f;
  /** Snap to steps. */
  bool snap = false;
  /** Set with the stick: steps of the spin. */
  int count = 1;

  float3 forward() const;
  float3 up() const;
  float3 right() const;
};

/** What was touched or pointed at when the trigger was pressed. */
struct XrMeshToolTarget {
  Object *obedit = nullptr;
  /** May be null for tools that don't need it, see #wm_xr_mesh_tool_needs_element(). */
  BMElem *elem = nullptr;
  /** Hit location (world space). */
  float3 location = float3(0.0f);
};

/** Draws a line of the preview in world space, \a is_accent for the important ones. */
using XrMeshToolLineFn = FunctionRef<void(const float3 &a, const float3 &b, bool is_accent)>;

/** A tool that is used, from pressing the trigger until it is released. */
class XrMeshTool {
 public:
  virtual ~XrMeshTool() = default;

  /** Follow the hand, runs for every event and doesn't change the mesh. */
  virtual void track(bContext * /*C*/, const XrMeshToolInput & /*input*/) {}
  /** Show the result on the mesh, not for every event if it takes long. */
  virtual void apply(bContext *C, const XrMeshToolInput &input) = 0;
  /** The trigger was released. \return False if the mesh is not changed. */
  virtual bool finish(bContext *C, const XrMeshToolInput &input) = 0;
  /** Lines in addition to the changed mesh. */
  virtual void draw(XrMeshToolLineFn /*line_fn*/) const {}
  /** Current values, shown at the hand. */
  virtual std::string text() const
  {
    return "";
  }
};

/** Is \a tool (#eXrHandTool) one of the tools in this file? */
bool wm_xr_mesh_tool_is_supported(int tool);
/** The tool only works when it touches or points at an element of the mesh. */
bool wm_xr_mesh_tool_needs_element(int tool);

/**
 * Start using \a tool on the selection. \a live has the start state, it has to stay valid as long
 * as the tool.
 */
std::unique_ptr<XrMeshTool> wm_xr_mesh_tool_create(bContext *C,
                                                   int tool,
                                                   XrLiveOperator &live,
                                                   const XrMeshToolTarget &target,
                                                   const XrMeshToolInput &input);

/**
 * Normal of the cutting plane of the bisect tool: the right side of the controller, aligned to
 * the axes of the world or of the active object if it is close to them (\a use_magnet).
 */
float3 wm_xr_mesh_tool_bisect_normal(const bContext *C, const float3 &right, bool use_magnet);

/**
 * The face of the meshes in edit mode that is touched or pointed at from the pose \a aim. Null if
 * there is none. Implemented in `wm_xr_direct.cc`.
 */
BMFace *wm_xr_direct_face_pick(bContext *C,
                               const float4x4 &aim,
                               Object **r_obedit,
                               float3 &r_location);

}  // namespace blender
