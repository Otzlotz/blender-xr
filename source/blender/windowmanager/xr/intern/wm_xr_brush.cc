/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Brushes (experimental)
 *
 * Blender's own brushes in the hand, in sculpt, vertex, weight and texture paint mode, for grease
 * pencil and for hair. The strokes are regular strokes in the VR Tool View
 * (`wm_xr_tool_window.cc`), this file decides what the controllers do with the brush:
 *
 * - One hand (the right one by default) holds the active brush. It works at a distance along the
 *   ray, and by touching the surface with the controller. The trigger is the pressure.
 * - The trigger of the other hand smooths (blurs in paint modes) where that hand points.
 * - Holding B/Y (either hand) while starting a stroke inverts the brush, a tap opens the brush
 *   settings (context menu).
 * - The thumbstick of the brush hand changes size (up/down) and strength (left/right) while it
 *   points at the surface, else it flies as usual.
 * - A stroke follows the hand around the object: the view of a stroke is frozen, so when the hand
 *   leaves it, the stroke is continued from a new view. Brushes that move the surface (Grab,
 *   Snake Hook, ...) follow the hand in depth instead, see #WM_xr_brush_point_get.
 * - Grease pencil works in space: the tip of the controller is the pen, also in the air. Only when
 *   the stroke placement of Blender is a surface or other strokes, drawing works along the ray.
 * - Hair brushes work on the surface that the hair grows on, or next to it on the hair itself.
 */

#include "BLI_listbase.hh"
#include "BLI_math_base_c.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_rotation_c.hh"
#include "BLI_math_vector.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_rect.hh"
#include "BLI_string.hh"
#include "BLI_task.hh"
#include "BLI_time.hh"

#include "BKE_brush.hh"
#include "BKE_bvh.hh"
#include "BKE_context.hh"
#include "BKE_crazyspace.hh"
#include "BKE_global.hh"
#include "BKE_grease_pencil.hh"
#include "BKE_main.hh"
#include "BKE_object.hh"
#include "BKE_screen.hh"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_query.hh"

#include "DNA_brush_types.h"
#include "DNA_curves_types.h"
#include "DNA_material_types.h"
#include "DNA_mesh_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_screen_types.h"

#include "ED_sculpt.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "wm_xr_intern.hh"

namespace blender {

static constexpr const char *path_left = "/user/hand/left";
static constexpr const char *path_right = "/user/hand/right";

/** The hand may be this far (real meters) inside the surface and still touches it. */
static constexpr float brush_touch_depth = 0.06f;
/** Smallest distance (real meters) of the view from the surface, so that brushes fit into it. */
static constexpr float brush_view_distance = 0.3f;

/** Distance (real meters) of the view from the tip of the controller for brushes in space. */
static constexpr float brush_space_view_distance = 0.4f;
/** Hair this far (real meters) from the ray is found when the ray misses the surface. */
static constexpr float brush_hair_distance = 0.03f;

/** Thumbstick values to start and end changing the brush. */
static constexpr float brush_stick_on = 0.35f;
static constexpr float brush_stick_off = 0.2f;
/** Change of the size (exponent) and the strength per second with the stick fully pushed. */
static constexpr float brush_stick_size_rate = 1.2f;
static constexpr float brush_stick_strength_rate = 0.6f;
/** Time (seconds) the strength stays visible after changing it. */
static constexpr double brush_strength_draw_time = 1.0;

/** B/Y held shorter than this (without a stroke) opens the brush settings. */
static constexpr double brush_tap_time = 0.35;
/** A press that couldn't start its stroke for this long after the release is dropped. */
static constexpr double brush_press_timeout = 0.5;

/** A stroke continues from a new view when the hand turned by this angle... */
static constexpr float brush_continue_angle = DEG2RADF(40.0f);
/** ...or the cursor is this close to the border of the view (factor of its size). */
static constexpr float brush_continue_margin = 0.1f;

/* -------------------------------------------------------------------- */
/** \name Brush List
 * \{ */

/**
 * Brushes of the essentials asset library for the radial menu, the most used ones first. All
 * others are in the asset shelf of the tool window.
 */
static const struct {
  int ctx_mode;
  const char *name;
} xr_brushes[] = {
    {CTX_MODE_SCULPT, "Draw"},
    {CTX_MODE_SCULPT, "Clay Strips"},
    {CTX_MODE_SCULPT, "Grab"},
    {CTX_MODE_SCULPT, "Smooth"},
    {CTX_MODE_SCULPT, "Inflate/Deflate"},
    {CTX_MODE_SCULPT, "Crease Polish"},
    {CTX_MODE_SCULPT, "Snake Hook"},
    {CTX_MODE_SCULPT, "Flatten/Contrast"},
    {CTX_MODE_SCULPT, "Scrape/Fill"},
    {CTX_MODE_SCULPT, "Draw Sharp"},
    {CTX_MODE_SCULPT, "Pinch/Magnify"},
    {CTX_MODE_SCULPT, "Mask"},
    {CTX_MODE_SCULPT, "Clay"},
    {CTX_MODE_SCULPT, "Elastic Grab"},
    {CTX_MODE_SCULPT, "Pose"},
    {CTX_MODE_SCULPT, "Blob"},
    {CTX_MODE_SCULPT, "Paint Soft"},
    {CTX_MODE_SCULPT, "Face Set Paint"},

    {CTX_MODE_PAINT_VERTEX, "Paint Soft"},
    {CTX_MODE_PAINT_VERTEX, "Paint Hard"},
    {CTX_MODE_PAINT_VERTEX, "Airbrush"},
    {CTX_MODE_PAINT_VERTEX, "Blur"},
    {CTX_MODE_PAINT_VERTEX, "Average"},
    {CTX_MODE_PAINT_VERTEX, "Smear"},

    {CTX_MODE_PAINT_WEIGHT, "Add Weight"},
    {CTX_MODE_PAINT_WEIGHT, "Set Weight"},
    {CTX_MODE_PAINT_WEIGHT, "Blur"},
    {CTX_MODE_PAINT_WEIGHT, "Average"},
    {CTX_MODE_PAINT_WEIGHT, "Smear"},

    {CTX_MODE_PAINT_TEXTURE, "Paint Soft"},
    {CTX_MODE_PAINT_TEXTURE, "Paint Hard"},
    {CTX_MODE_PAINT_TEXTURE, "Airbrush"},
    {CTX_MODE_PAINT_TEXTURE, "Blur"},
    {CTX_MODE_PAINT_TEXTURE, "Smear"},
    {CTX_MODE_PAINT_TEXTURE, "Erase Soft"},
    {CTX_MODE_PAINT_TEXTURE, "Erase Hard"},
    {CTX_MODE_PAINT_TEXTURE, "Fill"},

    /* Without the fill brush: it fills areas that are closed in the view, not in space. */
    {CTX_MODE_PAINT_GREASE_PENCIL, "Pencil"},
    {CTX_MODE_PAINT_GREASE_PENCIL, "Pencil Soft"},
    {CTX_MODE_PAINT_GREASE_PENCIL, "Pen"},
    {CTX_MODE_PAINT_GREASE_PENCIL, "Ink Pen"},
    {CTX_MODE_PAINT_GREASE_PENCIL, "Marker Bold"},
    {CTX_MODE_PAINT_GREASE_PENCIL, "Eraser Soft"},
    {CTX_MODE_PAINT_GREASE_PENCIL, "Eraser Hard"},
    {CTX_MODE_PAINT_GREASE_PENCIL, "Eraser Stroke"},
    {CTX_MODE_PAINT_GREASE_PENCIL, "Airbrush"},
    {CTX_MODE_PAINT_GREASE_PENCIL, "Marker Chisel"},
    {CTX_MODE_PAINT_GREASE_PENCIL, "Ink Pen Rough"},
    {CTX_MODE_PAINT_GREASE_PENCIL, "Tint"},

    {CTX_MODE_SCULPT_GREASE_PENCIL, "Grab"},
    {CTX_MODE_SCULPT_GREASE_PENCIL, "Smooth"},
    {CTX_MODE_SCULPT_GREASE_PENCIL, "Thickness"},
    {CTX_MODE_SCULPT_GREASE_PENCIL, "Strength"},
    {CTX_MODE_SCULPT_GREASE_PENCIL, "Pull"},
    {CTX_MODE_SCULPT_GREASE_PENCIL, "Pinch"},
    {CTX_MODE_SCULPT_GREASE_PENCIL, "Twist"},
    {CTX_MODE_SCULPT_GREASE_PENCIL, "Randomize"},
    {CTX_MODE_SCULPT_GREASE_PENCIL, "Clone"},

    {CTX_MODE_WEIGHT_GREASE_PENCIL, "Paint"},
    {CTX_MODE_WEIGHT_GREASE_PENCIL, "Blur"},
    {CTX_MODE_WEIGHT_GREASE_PENCIL, "Average"},
    {CTX_MODE_WEIGHT_GREASE_PENCIL, "Smear"},

    {CTX_MODE_VERTEX_GREASE_PENCIL, "Paint"},
    {CTX_MODE_VERTEX_GREASE_PENCIL, "Blur"},
    {CTX_MODE_VERTEX_GREASE_PENCIL, "Average"},
    {CTX_MODE_VERTEX_GREASE_PENCIL, "Smear"},
    {CTX_MODE_VERTEX_GREASE_PENCIL, "Replace"},

    {CTX_MODE_SCULPT_CURVES, "Comb"},
    {CTX_MODE_SCULPT_CURVES, "Add"},
    {CTX_MODE_SCULPT_CURVES, "Delete"},
    {CTX_MODE_SCULPT_CURVES, "Density"},
    {CTX_MODE_SCULPT_CURVES, "Grow/Shrink"},
    {CTX_MODE_SCULPT_CURVES, "Cut"},
    {CTX_MODE_SCULPT_CURVES, "Smooth"},
    {CTX_MODE_SCULPT_CURVES, "Puff"},
    {CTX_MODE_SCULPT_CURVES, "Pinch"},
    {CTX_MODE_SCULPT_CURVES, "Pull Tips"},
    {CTX_MODE_SCULPT_CURVES, "Slide"},
    {CTX_MODE_SCULPT_CURVES, "Select"},
};

int wm_xr_brush_list_count(const int ctx_mode)
{
  int count = 0;
  for (const auto &item : xr_brushes) {
    if (item.ctx_mode == ctx_mode) {
      count++;
    }
  }
  return count;
}

int wm_xr_brush_list_get(const int ctx_mode, const int index, const char **r_name)
{
  int count = 0;
  for (int i = 0; i < int(ARRAY_SIZE(xr_brushes)); i++) {
    if (xr_brushes[i].ctx_mode != ctx_mode) {
      continue;
    }
    if (count == index) {
      *r_name = xr_brushes[i].name;
      return i;
    }
    count++;
  }
  return -1;
}

bool wm_xr_brush_list_identifier(const int brush,
                                 char *r_identifier,
                                 const size_t identifier_maxncpy)
{
  if (brush < 0 || brush >= int(ARRAY_SIZE(xr_brushes))) {
    return false;
  }
  const char *file = nullptr;
  switch (xr_brushes[brush].ctx_mode) {
    case CTX_MODE_SCULPT:
      file = "mesh_sculpt";
      break;
    case CTX_MODE_PAINT_VERTEX:
      file = "mesh_vertex";
      break;
    case CTX_MODE_PAINT_WEIGHT:
      file = "mesh_weight";
      break;
    case CTX_MODE_PAINT_GREASE_PENCIL:
      file = "gp_draw";
      break;
    case CTX_MODE_SCULPT_GREASE_PENCIL:
      file = "gp_sculpt";
      break;
    case CTX_MODE_WEIGHT_GREASE_PENCIL:
      file = "gp_weight";
      break;
    case CTX_MODE_VERTEX_GREASE_PENCIL:
      file = "gp_vertex";
      break;
    case CTX_MODE_SCULPT_CURVES:
      file = "curve_sculpt";
      break;
    default:
      file = "mesh_texture";
      break;
  }
  BLI_snprintf(r_identifier,
               identifier_maxncpy,
               "brushes/essentials_brushes-%s.blend/Brush/%s",
               file,
               xr_brushes[brush].name);
  return true;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Hands
 * \{ */

bool wm_xr_brush_mode_is_grease_pencil(const int ctx_mode)
{
  return ELEM(ctx_mode,
              CTX_MODE_PAINT_GREASE_PENCIL,
              CTX_MODE_SCULPT_GREASE_PENCIL,
              CTX_MODE_WEIGHT_GREASE_PENCIL,
              CTX_MODE_VERTEX_GREASE_PENCIL);
}

bool wm_xr_brush_mode(const wmXrSessionState *state)
{
  const int ctx_mode = state->tools.ctx_mode;
  return !state->tools.teleport_next && (ELEM(ctx_mode,
                                              CTX_MODE_SCULPT,
                                              CTX_MODE_PAINT_VERTEX,
                                              CTX_MODE_PAINT_WEIGHT,
                                              CTX_MODE_PAINT_TEXTURE,
                                              CTX_MODE_SCULPT_CURVES) ||
                                         wm_xr_brush_mode_is_grease_pencil(ctx_mode));
}

static bool wm_xr_brush_is_active(const wmXrSessionState *state)
{
  return state->tool_window.brush.tool_is_brush && wm_xr_brush_mode(state);
}

static const char *wm_xr_brush_hand_path(const wmXrSessionState *state)
{
  return state->tools.brush_left_hand ? path_left : path_right;
}

const char *wm_xr_brush_pointer_path(const wmXrSessionState *state)
{
  if (!wm_xr_brush_is_active(state)) {
    return nullptr;
  }
  const wmXrBrushState &brush = state->tool_window.brush;
  return (brush.press_path[0] != '\0') ? brush.press_path : wm_xr_brush_hand_path(state);
}

bool wm_xr_brush_mouse_button(wmXrSessionState *state,
                              const wmXrController &controller,
                              const int type,
                              const short val)
{
  wmXrToolWindowState &tw = state->tool_window;
  wmXrBrushState &brush = tw.brush;
  const double now = BLI_time_now_seconds();

  if (val == KM_RELEASE) {
    /* Also when the brush was changed since the press. */
    if (type == LEFTMOUSE && STREQ(brush.press_path, controller.subaction_path)) {
      brush.press_released = true;
      brush.press_time = now;
      return true;
    }
    if (type == RIGHTMOUSE && STREQ(brush.invert_path, controller.subaction_path)) {
      const bool is_tap = !brush.invert_used && now - brush.invert_time < brush_tap_time;
      brush.invert_path[0] = '\0';
      if (is_tap && wm_xr_brush_is_active(state) && tw.press_path[0] == '\0') {
        /* This hand uses the menu. */
        STRNCPY(tw.pointer_path, controller.subaction_path);
        wm_xr_tool_window_key_send(state, RIGHTMOUSE, 0);
      }
      return true;
    }
    return false;
  }

  /* Other running operators (e.g. changing the size with F) get the buttons as usual. */
  if (val != KM_PRESS || !tw.win || !wm_xr_brush_is_active(state) || !controller.aim_active ||
      state->gestures.modal_running || tw.press_path[0] != '\0')
  {
    return false;
  }

  if (type == RIGHTMOUSE) {
    if (brush.invert_path[0] == '\0') {
      STRNCPY(brush.invert_path, controller.subaction_path);
      brush.invert_time = now;
      brush.invert_used = false;
    }
    return true;
  }
  if (brush.press_path[0] != '\0') {
    /* The other hand starts a stroke already. */
    return true;
  }

  STRNCPY(brush.press_path, controller.subaction_path);
  brush.press_modifier = state->ui_panel.modifier_once | state->ui_panel.modifier_locked;
  if (!STREQ(controller.subaction_path, wm_xr_brush_hand_path(state))) {
    brush.press_modifier |= KM_SHIFT;
  }
  else if (brush.invert_path[0] != '\0') {
    /* With a locked virtual Ctrl key this returns to the normal direction. */
    brush.press_modifier ^= KM_CTRL;
    brush.invert_used = true;
  }
  brush.press_pressure = controller.trigger_value;
  brush.press_time = now;
  brush.press_released = false;
  return true;
}

bool wm_xr_brush_press_take(wmXrSessionState *state,
                            const wmXrController &controller,
                            bool *r_released)
{
  wmXrBrushState &brush = state->tool_window.brush;
  if (brush.press_path[0] == '\0' || !STREQ(brush.press_path, controller.subaction_path)) {
    return false;
  }
  brush.press_path[0] = '\0';
  *r_released = brush.press_released;
  return !(brush.press_released &&
           BLI_time_now_seconds() - brush.press_time > brush_press_timeout);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name In Space
 * \{ */

/** The grease pencil brush draws new strokes. */
static bool wm_xr_brush_draws_strokes(const Brush &brush, const int ctx_mode)
{
  return ctx_mode == CTX_MODE_PAINT_GREASE_PENCIL &&
         ELEM(brush.gpencil_brush_type, GPAINT_BRUSH_TYPE_DRAW, GPAINT_BRUSH_TYPE_FILL);
}

/** Color that the brush draws strokes with. */
static void wm_xr_brush_stroke_color_get(const bContext *C, const Brush &brush, float r_color[4])
{
  const Scene *scene = CTX_data_scene(C);
  Object *ob = CTX_data_active_object(C);
  copy_v4_fl(r_color, 1.0f);
  if (!scene->toolsettings->gp_paint || !brush.gpencil_settings) {
    return;
  }
  const GpPaint &gp_paint = *scene->toolsettings->gp_paint;
  const int draw_mode = brush.gpencil_settings->brush_draw_mode;
  const bool use_vertex_color = (draw_mode == GP_BRUSH_MODE_ACTIVE) ?
                                    gp_paint.mode == GPPAINT_FLAG_USE_VERTEXCOLOR :
                                    draw_mode == GP_BRUSH_MODE_VERTEXCOLOR;
  const Material *material = BKE_grease_pencil_object_material_from_brush_get(
      ob, const_cast<Brush *>(&brush));
  if (material && material->gp_style) {
    copy_v3_v3(r_color, material->gp_style->stroke_rgba);
  }
  if (use_vertex_color) {
    copy_v3_v3(r_color, BKE_brush_color_get(&gp_paint.paint, &brush));
  }
}

void wm_xr_brush_type_update(const bContext *C, wmXrSessionState *state, const Brush *brush)
{
  wmXrToolWindowState &tw = state->tool_window;
  wmXrBrushState &brush_state = tw.brush;
  const int ctx_mode = state->tools.ctx_mode;
  brush_state.tool_is_brush = brush != nullptr;
  brush_state.has_dot = false;
  if (!brush) {
    brush_state.press_path[0] = '\0';
    brush_state.is_in_space = false;
    return;
  }
  STRNCPY(brush_state.name, brush->id.name + 2);
  if (tw.press_path[0] == '\0' && !tw.is_frozen) {
    const ToolSettings &ts = *CTX_data_scene(C)->toolsettings;
    /* Drawing on surfaces or on other strokes needs the ray. */
    brush_state.is_in_space = wm_xr_brush_mode_is_grease_pencil(ctx_mode) &&
                              !(ctx_mode == CTX_MODE_PAINT_GREASE_PENCIL &&
                                (ts.gpencil_v3d_align &
                                 (GP_PROJECT_DEPTH_VIEW | GP_PROJECT_DEPTH_STROKE)));
  }
  brush_state.can_continue_stroke = wm_xr_brush_can_continue_stroke(*brush, ctx_mode);
  if (brush_state.is_in_space && wm_xr_brush_draws_strokes(*brush, ctx_mode)) {
    brush_state.has_dot = true;
    wm_xr_brush_stroke_color_get(C, *brush, brush_state.dot_color);
  }
}

void wm_xr_brush_space_target(wmXrSessionState *state,
                              const wmXrController &controller,
                              float *r_depth,
                              float r_location[3],
                              float r_normal[3],
                              float r_view_mat[4][4])
{
  const float scale = max_ff(state->viewer_scale, 1e-4f);
  wm_xr_direct_tip_get(controller, scale, r_location);
  *r_depth = len_v3v3(controller.aim_mat[3], r_location);
  /* The circle of the brush faces the hand. */
  normalize_v3_v3(r_normal, controller.aim_mat[2]);
  copy_m4_m4(r_view_mat, controller.aim_mat);
  madd_v3_v3v3fl(r_view_mat[3], r_location, r_normal, brush_space_view_distance * scale);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Surface
 * \{ */

/** Ray cast on the surface that the hair of a curves object grows on. */
static bool wm_xr_brush_hair_surface_ray_cast(const Depsgraph &depsgraph,
                                              const Curves &curves_id,
                                              const float3 &start,
                                              const float3 &dir,
                                              float &r_dist,
                                              float3 &r_normal)
{
  if (!curves_id.surface || curves_id.surface->type != OB_MESH) {
    return false;
  }
  const Object *surface_ob = DEG_get_evaluated(&depsgraph, curves_id.surface);
  const Mesh *mesh = BKE_object_get_evaluated_mesh(surface_ob);
  if (!mesh || mesh->faces_num == 0) {
    return false;
  }
  const float4x4 &object_to_world = surface_ob->object_to_world();
  const float4x4 &world_to_object = surface_ob->world_to_object();
  const float3 start_local = math::transform_point(world_to_object, start);
  const float3 dir_local = math::normalize(math::transform_direction(world_to_object, dir));

  const bke::bvh::Ray ray(start_local, dir_local);
  const std::optional<bke::bvh::RayHit> hit = mesh->bvh_tris().ray_intersect(ray);
  if (!hit) {
    return false;
  }
  r_dist = math::distance(start, math::transform_point(object_to_world, hit->position(ray)));
  r_normal = math::normalize(
      math::transform_direction(math::transpose(world_to_object), hit->normal));
  return true;
}

/** Hair next to the ray, for hair that stands out over the border of the surface. */
static bool wm_xr_brush_hair_find_nearest(const Depsgraph &depsgraph,
                                          Object &ob,
                                          const float3 &start,
                                          const float3 &dir,
                                          const float radius,
                                          float &r_dist)
{
  const bke::crazyspace::GeometryDeformation deformation =
      bke::crazyspace::get_evaluated_curves_deformation(depsgraph, ob);
  const float4x4 &object_to_world = ob.object_to_world();
  struct Nearest {
    float dist_sq;
    float depth;
  };
  const Nearest nearest = threading::parallel_reduce(
      deformation.positions.index_range(),
      8192,
      Nearest{radius * radius, 0.0f},
      [&](const IndexRange range, Nearest result) {
        for (const float3 &position : deformation.positions.slice(range)) {
          const float3 offset = math::transform_point(object_to_world, position) - start;
          const float depth = math::dot(offset, dir);
          const float dist_sq = math::length_squared(offset) - depth * depth;
          if (depth > 0.0f && dist_sq < result.dist_sq) {
            result = {dist_sq, depth};
          }
        }
        return result;
      },
      [](const Nearest &a, const Nearest &b) { return (a.dist_sq < b.dist_sq) ? a : b; });
  r_dist = nearest.depth;
  return nearest.depth > 0.0f;
}

/** #ed::sculpt_paint::brush_surface_ray_cast, or the same for hair. */
static std::optional<bool> wm_xr_brush_target_ray_cast(const Depsgraph &depsgraph,
                                                       const wmXrSessionState *state,
                                                       Object &ob,
                                                       const float3 &start,
                                                       const float3 &dir,
                                                       float &r_dist,
                                                       float3 &r_normal)
{
  if (state->tools.ctx_mode != CTX_MODE_SCULPT_CURVES || ob.type != OB_CURVES) {
    return ed::sculpt_paint::brush_surface_ray_cast(depsgraph, ob, start, dir, r_dist, r_normal);
  }
  if (wm_xr_brush_hair_surface_ray_cast(
          depsgraph, *id_cast<const Curves *>(ob.data), start, dir, r_dist, r_normal))
  {
    return true;
  }
  r_normal = -dir;
  return wm_xr_brush_hair_find_nearest(
      depsgraph, ob, start, dir, brush_hair_distance * max_ff(state->viewer_scale, 1e-4f), r_dist);
}

std::optional<bool> wm_xr_brush_ray_cast(bContext *C,
                                         const wmXrSessionState *state,
                                         const float aim_mat[4][4],
                                         float *r_depth,
                                         float r_location[3],
                                         float r_normal[3],
                                         float r_view_mat[4][4],
                                         float *r_clip_start)
{
  Object *ob = CTX_data_active_object(C);
  const Depsgraph *depsgraph = CTX_data_depsgraph_pointer(C);
  if (!ob || !depsgraph) {
    return std::nullopt;
  }
  const float scale = max_ff(state->viewer_scale, 1e-4f);
  const float3 hand(aim_mat[3]);
  const float3 dir = math::normalize(-float3(aim_mat[2]));

  /* Start behind the hand: it may be inside the surface it touches. */
  const float touch_depth = brush_touch_depth * scale;
  const float3 start = hand - dir * touch_depth;
  float dist;
  float3 normal;
  const std::optional<bool> hit = wm_xr_brush_target_ray_cast(
      *depsgraph, state, *ob, start, dir, dist, normal);
  if (!hit || !*hit) {
    return hit;
  }

  *r_depth = dist - touch_depth;
  const float3 location = start + dir * dist;
  copy_v3_v3(r_location, location);
  copy_v3_v3(r_normal, normal);

  copy_m4_m4(r_view_mat, aim_mat);
  const float view_dist = max_ff(dist, brush_view_distance * scale);
  copy_v3_v3(r_view_mat[3], location - dir * view_dist);
  /* The view is moved back behind the hand: only clip when there is something in between. */
  *r_clip_start = 0.0f;
  if (view_dist > dist) {
    float view_hit_dist;
    const std::optional<bool> view_hit = wm_xr_brush_target_ray_cast(
        *depsgraph, state, *ob, float3(r_view_mat[3]), dir, view_hit_dist, normal);
    if (view_hit.value_or(false) && view_hit_dist < view_dist - touch_depth * 0.01f) {
      *r_clip_start = view_dist - dist;
    }
  }
  return true;
}

bool WM_xr_brush_point_get(const ARegion *region, float r_point[3])
{
  const wmWindowManager *wm = G_MAIN ? G_MAIN->wm.first() : nullptr;
  if (!wm || !wm->xr.runtime) {
    return false;
  }
  const wmXrToolWindowState &tw = wm->xr.runtime->session_state.tool_window;
  if (!tw.win || !tw.brush.has_point || BLI_findindex(&wm->windows, tw.win) == -1) {
    return false;
  }
  const bScreen *screen = WM_window_get_active_screen(tw.win);
  const ScrArea *area = screen ? screen->areabase.first() : nullptr;
  if (!area || BLI_findindex(&area->regionbase, region) == -1) {
    return false;
  }
  copy_v3_v3(r_point, tw.brush.point);
  return true;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Continuing Strokes
 * \{ */

bool wm_xr_brush_can_continue_stroke(const Brush &brush, const int ctx_mode)
{
  if (!ELEM(brush.stroke_method, BRUSH_STROKE_SPACE, BRUSH_STROKE_AIRBRUSH, BRUSH_STROKE_DOTS)) {
    return false;
  }
  if (ctx_mode == CTX_MODE_SCULPT) {
    /* Brushes that move the surface with the hand, or depend on where the stroke started. */
    return !ELEM(brush.sculpt_brush_type,
                 SCULPT_BRUSH_TYPE_GRAB,
                 SCULPT_BRUSH_TYPE_ELASTIC_DEFORM,
                 SCULPT_BRUSH_TYPE_SNAKE_HOOK,
                 SCULPT_BRUSH_TYPE_THUMB,
                 SCULPT_BRUSH_TYPE_ROTATE,
                 SCULPT_BRUSH_TYPE_POSE,
                 SCULPT_BRUSH_TYPE_BOUNDARY,
                 SCULPT_BRUSH_TYPE_CLOTH,
                 SCULPT_BRUSH_TYPE_LAYER,
                 SCULPT_BRUSH_TYPE_DRAW_FACE_SETS);
  }
  if (ctx_mode == CTX_MODE_PAINT_TEXTURE) {
    return !ELEM(
        brush.image_brush_type, IMAGE_PAINT_BRUSH_TYPE_FILL, IMAGE_PAINT_BRUSH_TYPE_CLONE);
  }
  if (ctx_mode == CTX_MODE_PAINT_GREASE_PENCIL) {
    return !wm_xr_brush_draws_strokes(brush, ctx_mode);
  }
  if (ctx_mode == CTX_MODE_SCULPT_GREASE_PENCIL) {
    return !ELEM(
        brush.gpencil_sculpt_brush_type, GPSCULPT_BRUSH_TYPE_GRAB, GPSCULPT_BRUSH_TYPE_CLONE);
  }
  if (ctx_mode == CTX_MODE_SCULPT_CURVES) {
    return !ELEM(brush.curves_sculpt_brush_type,
                 CURVES_SCULPT_BRUSH_TYPE_SNAKE_HOOK,
                 CURVES_SCULPT_BRUSH_TYPE_SLIDE);
  }
  return true;
}

bool wm_xr_brush_stroke_leaves_view(const wmXrSessionState *state,
                                    const wmXrController &controller,
                                    const ARegion *region,
                                    const int xy[2])
{
  const wmXrToolWindowState &tw = state->tool_window;
  if (!wm_xr_brush_is_active(state) || tw.press_type != LEFTMOUSE) {
    return false;
  }
  if (tw.brush.is_in_space) {
    /* Erasing and smoothing with a brush that draws. */
    const bool is_temporary_brush = state->tools.ctx_mode == CTX_MODE_PAINT_GREASE_PENCIL &&
                                    (tw.press_modifier & (KM_CTRL | KM_SHIFT));
    if (!tw.brush.can_continue_stroke && !is_temporary_brush) {
      return false;
    }
    /* The pose of the hand doesn't matter, only where the tip is in the view. */
    const float distance = brush_space_view_distance * max_ff(state->viewer_scale, 1e-4f);
    float3 tip;
    wm_xr_direct_tip_get(controller, max_ff(state->viewer_scale, 1e-4f), tip);
    const float3 offset = tip - float3(tw.brush.view_location);
    const float depth = math::dot(offset, float3(tw.brush.view_dir));
    return depth < distance * 0.5f || depth > distance * 2.0f ||
           depth < math::length(offset) * cosf(brush_continue_angle);
  }
  if (!tw.brush.can_continue_stroke) {
    return false;
  }
  const float3 dir = math::normalize(-float3(controller.aim_mat[2]));
  if (angle_normalized_v3v3(dir, tw.brush.view_dir) > brush_continue_angle) {
    return true;
  }
  const int margin_x = int(region->winx * brush_continue_margin);
  const int margin_y = int(region->winy * brush_continue_margin);
  return xy[0] < region->winrct.xmin + margin_x || xy[0] > region->winrct.xmax - margin_x ||
         xy[1] < region->winrct.ymin + margin_y || xy[1] > region->winrct.ymax - margin_y;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Size and Strength
 * \{ */

float wm_xr_brush_stick_update(wmXrSessionState *state,
                               const wmXrController &controller,
                               Paint *paint,
                               Brush *brush_active)
{
  wmXrToolWindowState &tw = state->tool_window;
  wmXrBrushState &brush = tw.brush;
  if (!STREQ(controller.subaction_path, wm_xr_brush_hand_path(state))) {
    return 1.0f;
  }

  const double now = BLI_time_now_seconds();
  const float dt = clamp_f(float(now - brush.stick_time), 0.0f, 0.1f);
  brush.stick_time = now;
  brush.strength = BKE_brush_alpha_get(paint, brush_active);

  const float *stick = controller.stick;
  const float value = max_ff(fabsf(stick[0]), fabsf(stick[1]));
  if (state->ui_panel.radial.is_visible) {
    /* The thumbstick chooses in the radial menu. It has to be let go before it does anything. */
    brush.stick = XR_BRUSH_STICK_FLY;
    return 1.0f;
  }
  if (value < brush_stick_off) {
    brush.stick = XR_BRUSH_STICK_CENTER;
  }
  else if (brush.stick == XR_BRUSH_STICK_CENTER && value > brush_stick_on) {
    brush.stick = !tw.overlay_hit                     ? XR_BRUSH_STICK_FLY :
                  (fabsf(stick[1]) > fabsf(stick[0])) ? XR_BRUSH_STICK_SIZE :
                                                        XR_BRUSH_STICK_STRENGTH;
  }

  switch (eXrBrushStick(brush.stick)) {
    case XR_BRUSH_STICK_SIZE:
      return expf(stick[1] * brush_stick_size_rate * dt);
    case XR_BRUSH_STICK_STRENGTH: {
      const float strength = clamp_f(brush.strength + stick[0] * brush_stick_strength_rate * dt,
                                     0.0f,
                                     max_ff(brush.strength, 1.0f));
      if (strength != brush.strength) {
        BKE_brush_alpha_set(paint, brush_active, strength);
        brush.strength = strength;
        WM_main_add_notifier(NC_BRUSH | NA_EDITED, brush_active);
      }
      brush.strength_draw_until = now + brush_strength_draw_time;
      break;
    }
    case XR_BRUSH_STICK_CENTER:
    case XR_BRUSH_STICK_FLY:
      break;
  }
  return 1.0f;
}

bool wm_xr_brush_action_is_blocked(const wmXrSessionState *state,
                                   const wmXrAction *action,
                                   const wmXrController *controller)
{
  if (!action->ot || !wm_xr_brush_is_active(state) ||
      !STREQ(action->ot->idname, "WM_OT_xr_navigation_fly") ||
      !STREQ(controller->subaction_path, wm_xr_brush_hand_path(state)))
  {
    return false;
  }
  const wmXrToolWindowState &tw = state->tool_window;
  switch (eXrBrushStick(tw.brush.stick)) {
    case XR_BRUSH_STICK_CENTER:
      /* The action may start before the stick is evaluated for the brush. */
      return tw.has_brush && tw.overlay_hit;
    case XR_BRUSH_STICK_SIZE:
    case XR_BRUSH_STICK_STRENGTH:
      return true;
    case XR_BRUSH_STICK_FLY:
      break;
  }
  return false;
}

/** \} */

}  // namespace blender
