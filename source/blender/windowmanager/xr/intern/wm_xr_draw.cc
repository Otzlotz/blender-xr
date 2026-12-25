/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Drawing
 *
 * Implements Blender specific drawing functionality for use with the Ghost-XR API.
 */

#include <cstring>

#include "DNA_screen_types.h"
#include "DNA_userdef_types.h"
#include "DNA_view3d_types.h"

#include "BLI_listbase.hh"
#include "BLI_map.hh"
#include "BLI_math_geom_c.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_rotation_c.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_time.hh"

#include "BKE_context.hh"
#include "BKE_scene.hh"
#include "BKE_wm_runtime.hh"

#include "ED_view3d.hh"
#include "ED_view3d_offscreen.hh"

#include "GHOST_Xr-api.hh"

#include "GPU_batch_presets.hh"
#include "GPU_context.hh"
#include "GPU_immediate.hh"
#include "GPU_matrix.hh"
#include "GPU_state.hh"
#include "GPU_texture.hh"
#include "GPU_viewport.hh"

#include "MEM_guardedalloc.h"

#include "UI_resources.hh"

#include "WM_api.hh"

#include "wm_window.hh"
#include "wm_xr.hh"
#include "wm_xr_intern.hh"

namespace blender {

void wm_xr_pose_to_mat(const GHOST_XrPose *pose, float r_mat[4][4])
{
  quat_to_mat4(r_mat, pose->orientation_quat);
  copy_v3_v3(r_mat[3], pose->position);
}

void wm_xr_pose_scale_to_mat(const GHOST_XrPose *pose, float scale, float r_mat[4][4])
{
  wm_xr_pose_to_mat(pose, r_mat);

  BLI_assert(scale > 0.0f);
  mul_v3_fl(r_mat[0], scale);
  mul_v3_fl(r_mat[1], scale);
  mul_v3_fl(r_mat[2], scale);
}

void wm_xr_pose_to_imat(const GHOST_XrPose *pose, float r_imat[4][4])
{
  float iquat[4];
  invert_qt_qt_normalized(iquat, pose->orientation_quat);
  quat_to_mat4(r_imat, iquat);
  translate_m4(r_imat, -pose->position[0], -pose->position[1], -pose->position[2]);
}

void wm_xr_pose_scale_to_imat(const GHOST_XrPose *pose, float scale, float r_imat[4][4])
{
  float iquat[4];
  invert_qt_qt_normalized(iquat, pose->orientation_quat);
  quat_to_mat4(r_imat, iquat);

  BLI_assert(scale > 0.0f);
  scale = 1.0f / scale;
  mul_v3_fl(r_imat[0], scale);
  mul_v3_fl(r_imat[1], scale);
  mul_v3_fl(r_imat[2], scale);

  translate_m4(r_imat, -pose->position[0], -pose->position[1], -pose->position[2]);
}

static void wm_xr_draw_matrices_create(const wmXrDrawData *draw_data,
                                       const GHOST_XrDrawViewInfo *draw_view,
                                       const XrSessionSettings *session_settings,
                                       const wmXrSessionState *session_state,
                                       float r_viewmat[4][4],
                                       float r_projmat[4][4])
{
  GHOST_XrPose eye_pose;
  float eye_inv[4][4], base_inv[4][4], nav_inv[4][4], m[4][4];

  /* Calculate inverse eye matrix. */
  copy_qt_qt(eye_pose.orientation_quat, draw_view->eye_pose.orientation_quat);
  copy_v3_v3(eye_pose.position, draw_view->eye_pose.position);
  if ((session_settings->flag & XR_SESSION_USE_POSITION_TRACKING) == 0) {
    sub_v3_v3(eye_pose.position, draw_view->local_pose.position);
  }
  if ((session_settings->flag & XR_SESSION_USE_ABSOLUTE_TRACKING) == 0) {
    sub_v3_v3(eye_pose.position, draw_data->eye_position_ofs);
  }

  wm_xr_pose_to_imat(&eye_pose, eye_inv);

  /* Apply base pose and navigation. */
  wm_xr_pose_scale_to_imat(&draw_data->base_pose, draw_data->base_scale, base_inv);
  wm_xr_pose_scale_to_imat(&session_state->nav_pose_last_actions_sync,
                           session_state->viewer_scale_last_actions_sync,
                           nav_inv);
  mul_m4_m4m4(m, eye_inv, base_inv);
  mul_m4_m4m4(r_viewmat, m, nav_inv);

  perspective_m4_fov(r_projmat,
                     draw_view->fov.angle_left,
                     draw_view->fov.angle_right,
                     draw_view->fov.angle_up,
                     draw_view->fov.angle_down,
                     session_settings->clip_start,
                     session_settings->clip_end);
}

static void wm_xr_draw_viewport_buffers_to_active_framebuffer(
    const wmXrRuntimeData *runtime_data,
    const wmXrSurfaceData *surface_data,
    const GHOST_XrDrawViewInfo *draw_view)
{
  const wmXrViewportPair *vp = static_cast<const wmXrViewportPair *>(
      BLI_findlink(&surface_data->viewports, draw_view->view_idx));
  BLI_assert(vp && vp->viewport);

  const bool is_upside_down = GHOST_XrSessionNeedsUpsideDownDrawing(runtime_data->ghost_context);
  rcti rect{};
  rect.xmin = 0;
  rect.ymin = 0;
  rect.xmax = draw_view->width - 1;
  rect.ymax = draw_view->height - 1;

  wmViewport(&rect);

  /* For upside down contexts, draw with inverted y-values. */
  if (is_upside_down) {
    std::swap(rect.ymin, rect.ymax);
  }
  GPU_viewport_draw_to_screen_ex(vp->viewport, 0, &rect, draw_view->expects_srgb_buffer, true);
}

void wm_xr_draw_view(const GHOST_XrDrawViewInfo *draw_view, void *customdata)
{
  wmXrDrawData *draw_data = static_cast<wmXrDrawData *>(customdata);
  wmXrData *xr_data = draw_data->xr_data;
  wmXrSurfaceData *surface_data = draw_data->surface_data;
  wmXrSessionState *session_state = &xr_data->runtime->session_state;
  XrSessionSettings *settings = &xr_data->session_settings;

  int display_flags = V3D_OFSDRAW_OVERRIDE_SCENE_SETTINGS | settings->draw_flags;
  if (settings->flag & XR_SESSION_SHOW_UV_GRID) {
    display_flags |= V3D_OFSDRAW_XR_SHOW_UV_GRID;
  }

  float viewmat[4][4], winmat[4][4];

  BLI_assert(WM_xr_session_is_ready(xr_data));

  wm_xr_session_draw_data_update(session_state, settings, draw_view, draw_data);
  wm_xr_draw_matrices_create(draw_data, draw_view, settings, session_state, viewmat, winmat);
  wm_xr_session_state_update(settings, draw_data, draw_view, session_state);

  if (!wm_xr_session_surface_offscreen_ensure(surface_data, draw_view)) {
    return;
  }

  const wmXrViewportPair *vp = static_cast<const wmXrViewportPair *>(
      BLI_findlink(&surface_data->viewports, draw_view->view_idx));
  BLI_assert(vp && vp->offscreen && vp->viewport);

  /* In case a framebuffer is still bound from drawing the last eye. */
  GPU_framebuffer_restore();
  /* Some systems have drawing glitches without this. */
  GPU_clear_depth(1.0f);

  /* XR context is ensured before each draw in #wm_xr_session_surface_draw. */
  bContext *xr_context = WM_xr_session_context_get(xr_data);
  Scene *scene = CTX_data_scene(xr_context);

  /* The XR context depsgraph is separately evaluated outside of drawing within the XR surface
   * #do_depsgraph callback. Thus, obtain the depsgraph directly without evaluating it. */
  Depsgraph *depsgraph = CTX_data_depsgraph_pointer(xr_context);

  if (draw_view->view_idx == 0) {
    /* Only render location scouting viewfinder on first eye draw. */
    wm_xr_viewfinder_render_view(xr_data);
  }

  /* Draws the view into the surface_data->viewport's frame-buffers. */
  ED_view3d_draw_offscreen_simple(depsgraph,
                                  scene,
                                  &settings->shading,
                                  xr_context,
                                  eDrawType(settings->shading.type),
                                  settings->object_type_exclude_viewport,
                                  settings->object_type_exclude_select,
                                  draw_view->width,
                                  draw_view->height,
                                  display_flags,
                                  viewmat,
                                  winmat,
                                  settings->clip_start,
                                  settings->clip_end,
                                  session_state->vignette_aperture,
                                  true,
                                  false,
                                  true,
                                  nullptr,
                                  false,
                                  nullptr,
                                  vp->offscreen,
                                  vp->viewport);

  /* The draw-manager uses both GPUOffscreen and GPUViewport to manage frame and texture buffers. A
   * call to GPU_viewport_draw_to_screen() is still needed to get the final result from the
   * viewport buffers composited together and potentially color managed for display on screen.
   * It needs a bound frame-buffer to draw into, for which we simply reuse the GPUOffscreen one.
   *
   * In a next step, Ghost-XR will use the currently bound frame-buffer to retrieve the image
   * to be submitted to the OpenXR swap-chain. So do not un-bind the off-screen yet! */

  GPU_offscreen_bind(vp->offscreen, false);

  wm_xr_draw_viewport_buffers_to_active_framebuffer(xr_data->runtime, surface_data, draw_view);
}

bool wm_xr_passthrough_enabled(void *customdata)
{
  wmXrDrawData *draw_data = static_cast<wmXrDrawData *>(customdata);
  wmXrData *xr_data = draw_data->xr_data;
  XrSessionSettings *settings = &xr_data->session_settings;

  return (settings->draw_flags & V3D_OFSDRAW_XR_SHOW_PASSTHROUGH) != 0;
}

void wm_xr_disable_passthrough(void *customdata)
{
  wmXrDrawData *draw_data = static_cast<wmXrDrawData *>(customdata);
  wmXrData *xr_data = draw_data->xr_data;
  XrSessionSettings *settings = &xr_data->session_settings;

  settings->draw_flags &= ~V3D_OFSDRAW_XR_SHOW_PASSTHROUGH;
  WM_global_report(RPT_INFO, "Passthrough not available");
}

static gpu::Batch *wm_xr_controller_model_batch_create(GHOST_IXrContext *xr_context,
                                                       const char *subaction_path)
{
  GHOST_XrControllerModelData model_data;

  if (!GHOST_XrGetControllerModelData(xr_context, subaction_path, &model_data) ||
      model_data.count_vertices < 1)
  {
    return nullptr;
  }

  GPUVertFormat format = {0};
  GPU_vertformat_attr_add(&format, "pos", gpu::VertAttrType::SFLOAT_32_32_32);
  GPU_vertformat_attr_add(&format, "nor", gpu::VertAttrType::SFLOAT_32_32_32);

  gpu::VertBuf *vbo = GPU_vertbuf_create_with_format(format);
  GPU_vertbuf_data_alloc(*vbo, model_data.count_vertices);
  vbo->data<GHOST_XrControllerModelVertex>().copy_from(
      {model_data.vertices, model_data.count_vertices});

  gpu::IndexBuf *ibo = nullptr;
  if (model_data.count_indices > 0 && ((model_data.count_indices % 3) == 0)) {
    GPUIndexBufBuilder ibo_builder;
    const uint prim_len = model_data.count_indices / 3;
    GPU_indexbuf_init(&ibo_builder, GPU_PRIM_TRIS, prim_len, model_data.count_vertices);
    for (uint i = 0; i < prim_len; ++i) {
      const uint32_t *idx = &model_data.indices[i * 3];
      GPU_indexbuf_add_tri_verts(&ibo_builder, idx[0], idx[1], idx[2]);
    }
    ibo = GPU_indexbuf_build(&ibo_builder);
  }

  return GPU_batch_create_ex(GPU_PRIM_TRIS, vbo, ibo, GPU_BATCH_OWNS_VBO | GPU_BATCH_OWNS_INDEX);
}

static void wm_xr_controller_model_draw(const XrSessionSettings *settings,
                                        GHOST_IXrContext *xr_context,
                                        wmXrSessionState *state)
{
  GHOST_XrControllerModelData model_data;

  float color[4];
  switch (settings->controller_draw_style) {
    case XR_CONTROLLER_DRAW_DARK:
    case XR_CONTROLLER_DRAW_DARK_RAY:
      color[0] = color[1] = color[2] = 0.0f;
      color[3] = 0.4f;
      break;
    case XR_CONTROLLER_DRAW_LIGHT:
    case XR_CONTROLLER_DRAW_LIGHT_RAY:
      color[0] = 0.422f;
      color[1] = 0.438f;
      color[2] = 0.446f;
      color[3] = 0.4f;
      break;
  }

  GPU_depth_test(GPU_DEPTH_NONE);
  GPU_blend(GPU_BLEND_ALPHA);

  for (wmXrController &controller : state->controllers) {
    if (!controller.grip_active) {
      continue;
    }

    gpu::Batch *model = controller.model;
    if (!model) {
      model = controller.model = wm_xr_controller_model_batch_create(xr_context,
                                                                     controller.subaction_path);
    }

    if (model &&
        GHOST_XrGetControllerModelData(xr_context, controller.subaction_path, &model_data) &&
        model_data.count_components > 0)
    {
      GPU_batch_program_set_builtin(model, GPU_SHADER_3D_UNIFORM_COLOR);
      GPU_batch_uniform_4fv(model, "color", color);

      GPU_matrix_push();
      GPU_matrix_mul(controller.grip_mat);
      for (uint component_idx = 0; component_idx < model_data.count_components; ++component_idx) {
        const GHOST_XrControllerModelComponent *component = &model_data.components[component_idx];
        GPU_matrix_push();
        GPU_matrix_mul(component->transform);
        GPU_batch_draw_range(model,
                             model->elem ? component->index_offset : component->vertex_offset,
                             model->elem ? component->index_count : component->vertex_count);
        GPU_matrix_pop();
      }
      GPU_matrix_pop();
    }
    else {
      /* Fallback. */
      const float scale = 0.05f;
      gpu::Batch *sphere = GPU_batch_preset_sphere(2);
      GPU_batch_program_set_builtin(sphere, GPU_SHADER_3D_UNIFORM_COLOR);
      GPU_batch_uniform_4fv(sphere, "color", color);

      GPU_matrix_push();
      GPU_matrix_mul(controller.grip_mat);
      GPU_matrix_scale_1f(scale);
      GPU_batch_draw(sphere);
      GPU_matrix_pop();
    }
  }
}

static void wm_xr_controller_aim_draw(const XrSessionSettings *settings, wmXrSessionState *state)
{
  const bool draw_ray = ELEM(
      settings->controller_draw_style, XR_CONTROLLER_DRAW_DARK_RAY, XR_CONTROLLER_DRAW_LIGHT_RAY);

  GPUVertFormat *format = immVertexFormat();
  uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32_32);
  uint col = GPU_vertformat_attr_add(format, "color", gpu::VertAttrType::SFLOAT_32_32_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_POLYLINE_FLAT_COLOR);

  float viewport[4];
  GPU_viewport_size_get_f(viewport);
  immUniform2fv("viewportSize", &viewport[2]);

  immUniform1f("lineWidth", 3.0f * U.pixelsize);

  if (draw_ray) {
    /* Blender orange, the color shows what the ray points at (see #eXrUiRayTarget). */
    const float color[4] = {UNPACK3(wmXrUiPanelState::accent_color), 0.5f};
    auto ray_color = [&](const wmXrController &controller) -> const float * {
      switch (controller.ui_ray_target) {
        case XR_UI_RAY_TARGET_WINDOW:
          return wmXrUiPanelState::accent_color;
        case XR_UI_RAY_TARGET_WINDOW_BUTTON:
          return wmXrUiPanelState::hover_color;
        case XR_UI_RAY_TARGET_WIDGET:
          return wmXrUiPanelState::widget_color;
        case XR_UI_RAY_TARGET_HANDLE:
          return wmXrUiPanelState::handle_color;
        default:
          /* The next trigger press teleports. */
          return state->tools.teleport_next ? wmXrUiPanelState::handle_color : color;
      }
    };
    const float scale = settings->clip_end;
    float ray[3];

    GPU_depth_test(GPU_DEPTH_LESS_EQUAL);
    GPU_blend(GPU_BLEND_ALPHA);

    for (wmXrController &controller : state->controllers) {
      if (!controller.grip_active) {
        continue;
      }

      immBegin(GPU_PRIM_LINES, 2);

      const float (*mat)[4] = controller.aim_mat;
      if (controller.ui_panel_hit) {
        /* End the ray at the VR UI panel. */
        copy_v3_v3(ray, controller.ui_panel_hit_loc);
      }
      else {
        madd_v3_v3v3fl(ray, mat[3], mat[2], -scale);
      }

      immAttrSkip(col);
      immVertex3fv(pos, mat[3]);
      immAttr4fv(col, ray_color(controller));
      immVertex3fv(pos, ray);

      immEnd();
    }
  }
  else {
    const float r[4] = {255 / 255.0f, 51 / 255.0f, 82 / 255.0f, 255 / 255.0f};
    const float g[4] = {139 / 255.0f, 220 / 255.0f, 0 / 255.0f, 255 / 255.0f};
    const float b[4] = {40 / 255.0f, 144 / 255.0f, 255 / 255.0f, 255 / 255.0f};
    const float scale = 0.01f;
    float x_axis[3], y_axis[3], z_axis[3];

    GPU_depth_test(GPU_DEPTH_NONE);
    GPU_blend(GPU_BLEND_NONE);

    for (wmXrController &controller : state->controllers) {
      if (!controller.grip_active) {
        continue;
      }

      immBegin(GPU_PRIM_LINES, 6);

      const float (*mat)[4] = controller.aim_mat;
      madd_v3_v3v3fl(x_axis, mat[3], mat[0], scale);
      madd_v3_v3v3fl(y_axis, mat[3], mat[1], scale);
      madd_v3_v3v3fl(z_axis, mat[3], mat[2], scale);

      immAttrSkip(col);
      immVertex3fv(pos, mat[3]);
      immAttr4fv(col, r);
      immVertex3fv(pos, x_axis);

      immAttrSkip(col);
      immVertex3fv(pos, mat[3]);
      immAttr4fv(col, g);
      immVertex3fv(pos, y_axis);

      immAttrSkip(col);
      immVertex3fv(pos, mat[3]);
      immAttr4fv(col, b);
      immVertex3fv(pos, z_axis);

      immEnd();
    }
  }

  immUnbindProgram();
}

void wm_xr_draw_controllers(const bContext *C, ARegion * /*region*/, void *customdata)
{
  wmXrData *xr = static_cast<wmXrData *>(customdata);
  const XrSessionSettings *settings = &xr->session_settings;
  GHOST_IXrContext *xr_context = xr->runtime->ghost_context;
  wmXrSessionState *state = &xr->runtime->session_state;

  wm_xr_tool_window_draw(C, state);
  wm_xr_ui_panel_draw(state);
  wm_xr_controller_model_draw(settings, xr_context, state);
  wm_xr_controller_aim_draw(settings, state);
  /* Direct editing: hover outlines, handles, previews and the tools in the hands. */
  wm_xr_direct_draw(C, state);
  wm_xr_viewfinder_draw(C, settings, state);
}

/* -------------------------------------------------------------------- */
/** \name Redraw of the Windows
 * \{ */

/** Redraws per second of windows that are not shown in VR. */
static constexpr double window_redraw_rate = 30.0;
/** Redraws per second of 3D views that are shown in VR or mirror it. */
static constexpr double view3d_redraw_rate_shown = 30.0;
/** Redraws per second of all other 3D views. */
static constexpr double view3d_redraw_rate_hidden = 15.0;

struct wmXrWindowRedraws {
  struct View {
    double draw_time = 0.0;
    /** The update it was last tested in. */
    uint64_t test_update = 0;
    /** It was due but had to wait. */
    bool is_waiting = false;
    bool is_allowed = true;
  };
  /** The pointers are only compared, windows and regions may be freed at any time. */
  Map<const wmWindow *, double> window_draw_times;
  Map<const ARegion *, View> views;
  uint64_t update = 0;
  bool is_any_drawn = false;
};

void wm_xr_window_redraws_free(wmXrSessionState *state)
{
  MEM_SAFE_DELETE(state->window_redraws);
}

void wm_xr_window_redraws_begin(wmWindowManager *wm)
{
  if (!WM_xr_session_is_ready(&wm->xr)) {
    return;
  }
  wmXrSessionState &state = wm->xr.runtime->session_state;
  if (!state.window_redraws) {
    state.window_redraws = MEM_new<wmXrWindowRedraws>(__func__);
  }
  wmXrWindowRedraws &redraws = *state.window_redraws;
  redraws.update++;
  redraws.is_any_drawn = false;
  /* Windows and regions that were freed or didn't need a redraw for some time. */
  const double now = BLI_time_now_seconds();
  redraws.views.remove_if([&](const auto item) {
    return item.value.test_update + 1 < redraws.update && now - item.value.draw_time > 10.0;
  });
  redraws.window_draw_times.remove_if([&](const auto item) { return now - item.value > 10.0; });
}

/** Whether \a win can be seen in VR now. */
static bool wm_xr_window_is_visible(const wmXrSessionState &state, const wmWindow *win)
{
  return wm_xr_ui_panel_window_is_shown(&state, win) && !state.ui_panel.panels_hidden;
}

bool wm_xr_window_redraw_test(const wmWindowManager *wm, const wmWindow *win)
{
  if (!WM_xr_session_is_ready(&wm->xr) || !wm->xr.runtime->session_state.window_redraws) {
    return true;
  }
  const wmXrSessionState &state = wm->xr.runtime->session_state;
  const double *draw_time = state.window_redraws->window_draw_times.lookup_ptr(win);
  return !draw_time || BLI_time_now_seconds() - *draw_time >= 1.0 / window_redraw_rate ||
         wm_xr_window_is_visible(state, win);
}

/**
 * Swapping the buffers of a window waits for the monitor by default (OpenGL). While a session runs
 * that would hold up the headset, for every window that is redrawn.
 */
static void wm_xr_window_swap_interval_update(const wmWindowManager *wm, wmWindow *win)
{
  std::optional<int> &interval_prev = win->runtime->xr_swap_interval_prev;
  const bool is_running = WM_xr_session_is_ready(&wm->xr);
  if (is_running == interval_prev.has_value() || GPU_backend_vsync_is_overridden()) {
    return;
  }
  if (is_running) {
    int interval;
    /* Not supported with Vulkan, there the buffers are swapped without waiting if possible. */
    if (wm_window_get_swap_interval(win, &interval)) {
      interval_prev = interval;
      wm_window_set_swap_interval(win, 0);
    }
  }
  else {
    wm_window_set_swap_interval(win, *interval_prev);
    interval_prev.reset();
  }
}

void wm_xr_window_draw_begin(wmWindowManager *wm, wmWindow *win)
{
  wm_xr_window_swap_interval_update(wm, win);
  if (WM_xr_session_is_ready(&wm->xr) && wm->xr.runtime->session_state.window_redraws) {
    wm->xr.runtime->session_state.window_redraws->window_draw_times.add_overwrite(
        win, BLI_time_now_seconds());
  }
}

/** A new or resized view has no matching image yet and is always drawn. */
static bool wm_xr_view3d_has_image(const ARegion *region)
{
  GPUViewport *viewport = WM_draw_region_get_viewport(const_cast<ARegion *>(region));
  const gpu::Texture *image = viewport ? GPU_viewport_color_texture(viewport, 0) : nullptr;
  return image && GPU_texture_width(image) == region->winx &&
         GPU_texture_height(image) == region->winy;
}

bool wm_xr_view3d_redraw_test(wmWindowManager *wm,
                              const wmWindow *win,
                              const ScrArea *area,
                              const ARegion *region)
{
  if (area->spacetype != SPACE_VIEW3D || region->regiontype != RGN_TYPE_WINDOW ||
      !WM_xr_session_is_ready(&wm->xr) || !wm->xr.runtime->session_state.window_redraws)
  {
    return true;
  }
  const wmXrSessionState &state = wm->xr.runtime->session_state;
  wmXrWindowRedraws &redraws = *state.window_redraws;
  const double now = BLI_time_now_seconds();
  wmXrWindowRedraws::View &view = redraws.views.lookup_or_add_default(region);
  view.test_update = redraws.update;

  if (wm_xr_view3d_has_image(region)) {
    const bool is_shown = wm_xr_window_is_visible(state, win) ||
                          ED_view3d_is_region_xr_mirror_active(
                              wm, area->spacedata.first_as<const View3D>(), region);
    const double rate = is_shown ? view3d_redraw_rate_shown : view3d_redraw_rate_hidden;
    const bool is_due = now - view.draw_time >= 1.0 / rate;
    bool is_first = !redraws.is_any_drawn;
    if (is_due && is_first) {
      /* The one that waits the longest goes first, so all get their turn. */
      for (const auto item : redraws.views.items()) {
        if (item.value.is_waiting && item.value.test_update + 1 >= redraws.update &&
            item.value.draw_time < view.draw_time)
        {
          is_first = false;
          break;
        }
      }
    }
    if (!is_due || !is_first) {
      view.is_waiting = is_due;
      view.is_allowed = false;
      return false;
    }
  }
  view.draw_time = now;
  view.is_waiting = false;
  view.is_allowed = true;
  redraws.is_any_drawn = true;
  return true;
}

bool wm_xr_view3d_redraw_waits(const wmWindowManager *wm, const ARegion *region)
{
  if (!WM_xr_session_is_ready(&wm->xr) || !wm->xr.runtime->session_state.window_redraws) {
    return false;
  }
  const wmXrWindowRedraws &redraws = *wm->xr.runtime->session_state.window_redraws;
  const wmXrWindowRedraws::View *view = redraws.views.lookup_ptr(region);
  /* The window may have been refreshed since the test, with another size of the region. */
  return view && view->test_update == redraws.update && !view->is_allowed &&
         wm_xr_view3d_has_image(region);
}

/** \} */

}  // namespace blender
