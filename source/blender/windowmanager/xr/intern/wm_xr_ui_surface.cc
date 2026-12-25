/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR UI Surfaces (experimental)
 *
 * Small VR-only widgets: a set of buttons with text labels that is drawn with the regular 2D
 * drawing code (immediate mode and BLF) into an off-screen texture whenever it changes, and shown
 * as a textured quad in VR. Rendering the widget in pixel space (instead of drawing text in 3D)
 * keeps the text as sharp and readable as the mirrored windows.
 *
 * Users: the toolbar below each VR UI panel, the virtual keyboard and the diagnostics line (see
 * `wm_xr_ui_panel.cc`). Further VR tools (radial menus, wrist menus) can use the same surfaces and
 * #wm_xr_ui_draw_ring_sector().
 */

#include <cmath>
#include <cstring>

#include "BLI_math_base.hh"
#include "BLI_math_constants.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_rect.hh"
#include "BLI_string.hh"
#include "BLI_string_utf8.hh"

#include "BLF_api.hh"

#include "DNA_scene_types.h"
#include "DNA_screen_types.h"

#include "GPU_framebuffer.hh"
#include "GPU_immediate.hh"
#include "GPU_immediate_util.hh"
#include "GPU_matrix.hh"
#include "GPU_state.hh"
#include "GPU_texture.hh"
#include "GPU_viewport.hh"

#include "WM_types.hh"

#include "wm_xr_intern.hh"

namespace blender {

/** Long labels of radial menus are drawn smaller to stay in their sector, down to this height. */
static constexpr float ui_radial_text_size_min = 13.0f;

/** Radial menus: radii as factor of half the surface size. */
static constexpr float ui_radial_inner_factor = 0.34f;
static constexpr float ui_radial_outer_factor = 0.98f;
/** Radial menus: degrees the hovered item stays selected past its sector border. */
static constexpr float ui_radial_hysteresis = 6.0f;

/* -------------------------------------------------------------------- */
/** \name Buttons
 * \{ */

void wm_xr_ui_surface_reset(wmXrUiSurface &surface,
                            const int width,
                            const int height,
                            const float px_size)
{
  surface.size_px[0] = width;
  surface.size_px[1] = height;
  surface.px_size = px_size;
  surface.buttons_len = 0;
  surface.hover_button = -1;
  surface.press_button = -1;
  surface.is_dirty = true;
}

int wm_xr_ui_surface_button_add(
    wmXrUiSurface &surface, const int id, const rcti &rect, const char *label, const int flag)
{
  if (surface.buttons_len >= XR_UI_SURFACE_BUTTONS_MAX) {
    return -1;
  }
  wmXrUiButton &button = surface.buttons[surface.buttons_len];
  button.id = id;
  button.rect = rect;
  STRNCPY_UTF8(button.label, label ? label : "");
  button.flag = flag;
  surface.is_dirty = true;
  return surface.buttons_len++;
}

int wm_xr_ui_surface_button_find_id(const wmXrUiSurface &surface, const int id)
{
  for (int i = 0; i < surface.buttons_len; i++) {
    if (surface.buttons[i].id == id) {
      return i;
    }
  }
  return -1;
}

void wm_xr_ui_surface_button_flag_set(wmXrUiSurface &surface, const int index, const int flag)
{
  if (index < 0 || index >= surface.buttons_len) {
    return;
  }
  if (surface.buttons[index].flag != flag) {
    surface.buttons[index].flag = flag;
    surface.is_dirty = true;
  }
}

void wm_xr_ui_surface_hover_set(wmXrUiSurface &surface, const int index)
{
  if (surface.hover_button != index) {
    surface.hover_button = index;
    surface.is_dirty = true;
  }
}

void wm_xr_ui_surface_press_set(wmXrUiSurface &surface, const int index)
{
  if (surface.press_button != index) {
    surface.press_button = index;
    surface.is_dirty = true;
  }
}

void wm_xr_ui_surface_free(wmXrUiSurface &surface)
{
  if (surface.offscreen) {
    GPU_offscreen_free(surface.offscreen);
    surface.offscreen = nullptr;
  }
  surface.is_dirty = true;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Hit Testing
 * \{ */

bool wm_xr_ui_surface_ray_hit(const wmXrUiSurface &surface,
                              const float aim_mat_base[4][4],
                              float r_xy[2],
                              float r_hit_base[3],
                              float *r_dist)
{
  if (!surface.is_visible || surface.size_px[0] < 1 || surface.size_px[1] < 1) {
    return false;
  }

  float imat[4][4];
  if (!invert_m4_m4(imat, surface.mat_base)) {
    return false;
  }

  float origin[3], dir[3];
  mul_v3_m4v3(origin, imat, aim_mat_base[3]);
  /* The aim pose points along its negative Z axis. */
  negate_v3_v3(dir, aim_mat_base[2]);
  mul_mat3_m4_v3(imat, dir);

  if (fabsf(dir[2]) < 1e-6f) {
    return false;
  }
  const float t = -origin[2] / dir[2];
  if (t <= 0.0f) {
    return false;
  }

  float hit[3];
  madd_v3_v3v3fl(hit, origin, dir, t);

  const float x = hit[0] / surface.px_size + float(surface.size_px[0]) * 0.5f;
  const float y = hit[1] / surface.px_size + float(surface.size_px[1]) * 0.5f;
  if (x < 0.0f || y < 0.0f || x > float(surface.size_px[0]) || y > float(surface.size_px[1])) {
    return false;
  }

  r_xy[0] = x;
  r_xy[1] = y;
  mul_v3_m4v3(r_hit_base, surface.mat_base, hit);
  *r_dist = len_v3v3(aim_mat_base[3], r_hit_base);
  return true;
}

static void wm_xr_ui_surface_radial_geometry(const wmXrUiSurface &surface,
                                             float r_center[2],
                                             float *r_inner,
                                             float *r_outer)
{
  r_center[0] = float(surface.size_px[0]) * 0.5f;
  r_center[1] = float(surface.size_px[1]) * 0.5f;
  const float half = std::min(r_center[0], r_center[1]);
  *r_inner = half * ui_radial_inner_factor;
  *r_outer = half * ui_radial_outer_factor;
}

/** Angle (degrees) clockwise from the top of the center of radial item \a index. */
static float wm_xr_ui_surface_radial_item_angle(const wmXrUiSurface &surface, const int index)
{
  return 360.0f * float(index) / float(std::max(surface.buttons_len, 1));
}

void wm_xr_ui_surface_radial_layout(wmXrUiSurface &surface)
{
  float center[2], inner, outer;
  wm_xr_ui_surface_radial_geometry(surface, center, &inner, &outer);
  const float label_radius = (inner + outer) * 0.5f;
  const int half_w = int(outer - inner) / 2 + 10;
  const int half_h = int(wm_xr_ui_surface_text_size);
  for (int i = 0; i < surface.buttons_len; i++) {
    const float angle = DEG2RADF(wm_xr_ui_surface_radial_item_angle(surface, i));
    const int x = int(center[0] + sinf(angle) * label_radius);
    const int y = int(center[1] + cosf(angle) * label_radius);
    surface.buttons[i].rect = {x - half_w, x + half_w, y - half_h, y + half_h};
  }
  surface.is_dirty = true;
}

int wm_xr_ui_surface_button_at(const wmXrUiSurface &surface, const float xy[2])
{
  if (surface.is_radial) {
    if (surface.buttons_len == 0) {
      return -1;
    }
    float center[2], inner, outer;
    wm_xr_ui_surface_radial_geometry(surface, center, &inner, &outer);
    const float dx = xy[0] - center[0];
    const float dy = xy[1] - center[1];
    const float dist = sqrtf(dx * dx + dy * dy);
    /* The center is a dead zone (nothing selected), outside of the ring still selects so the
     * sectors are easy to hit with a shaky ray. */
    if (dist < inner) {
      return -1;
    }
    float angle = RAD2DEGF(atan2f(dx, dy)); /* Clockwise from the top. */
    const float sweep = 360.0f / float(surface.buttons_len);
    /* Hysteresis: stay on the hovered item a little past the sector border, so the selection
     * doesn't flicker between two items with a shaky hand. */
    if (surface.hover_button >= 0 && surface.hover_button < surface.buttons_len) {
      const float center_angle = wm_xr_ui_surface_radial_item_angle(surface, surface.hover_button);
      const float diff = fabsf(fmodf(angle - center_angle + 540.0f, 360.0f) - 180.0f);
      if (diff < sweep * 0.5f + ui_radial_hysteresis) {
        return surface.hover_button;
      }
    }
    angle = fmodf(angle + sweep * 0.5f + 360.0f, 360.0f);
    const int index = std::min(int(angle / sweep), surface.buttons_len - 1);
    if (surface.buttons[index].flag & XR_UI_BUTTON_LABEL) {
      return -1;
    }
    return index;
  }
  for (int i = 0; i < surface.buttons_len; i++) {
    const wmXrUiButton &button = surface.buttons[i];
    if (button.flag & XR_UI_BUTTON_LABEL) {
      continue;
    }
    if (BLI_rcti_isect_pt(&button.rect, int(xy[0]), int(xy[1]))) {
      return i;
    }
  }
  return -1;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Drawing
 * \{ */

void wm_xr_ui_draw_ring_sector(const float center_x,
                               const float center_y,
                               const float radius_inner,
                               const float radius_outer,
                               const float angle_start,
                               const float angle_sweep,
                               const float color[4])
{
  uint pos = GPU_vertformat_attr_add(immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
  immUniformColor4fv(color);
  const int segments = max_ii(4, int(fabsf(angle_sweep) / 5.0f));
  imm_draw_disk_partial_fill_2d(
      pos, center_x, center_y, radius_inner, radius_outer, segments, angle_start, angle_sweep);
  immUnbindProgram();
}

static void wm_xr_ui_surface_draw_radial(const wmXrUiSurface &surface)
{
  const float ring_color[4] = {0.15f, 0.15f, 0.15f, 0.92f};
  const float button_color[4] = {0.24f, 0.24f, 0.24f, 0.95f};
  const float center_color[4] = {0.11f, 0.11f, 0.11f, 0.95f};

  float center[2], inner, outer;
  wm_xr_ui_surface_radial_geometry(surface, center, &inner, &outer);

  wm_xr_ui_draw_ring_sector(center[0], center[1], inner, outer, 0.0f, 360.0f, ring_color);
  const float sweep = 360.0f / float(std::max(surface.buttons_len, 1));
  const float gap = 1.5f;
  for (int i = 0; i < surface.buttons_len; i++) {
    const wmXrUiButton &button = surface.buttons[i];
    if (button.flag & XR_UI_BUTTON_LABEL) {
      continue;
    }
    const bool is_on = (button.flag & (XR_UI_BUTTON_ACTIVE | XR_UI_BUTTON_LOCKED)) != 0;
    const float *color = button_color;
    if (i == surface.press_button || i == surface.hover_button) {
      color = wmXrUiPanelState::hover_color;
    }
    else if (is_on) {
      color = wmXrUiPanelState::accent_color;
    }
    const float start = wm_xr_ui_surface_radial_item_angle(surface, i) - sweep * 0.5f + gap;
    wm_xr_ui_draw_ring_sector(
        center[0], center[1], inner + 4.0f, outer, start, sweep - 2.0f * gap, color);
  }
  wm_xr_ui_draw_ring_sector(center[0], center[1], 0.0f, inner - 4.0f, 0.0f, 360.0f, center_color);

  /* Title in the center. */
  if (surface.title[0]) {
    BLFStyle style = BLF_default_style();
    style.size = wm_xr_ui_surface_text_size;
    const float width = BLF_width(style, surface.title);
    BLFDrawParams params;
    params.position = float3(
        center[0] - width * 0.5f, center[1] - wm_xr_ui_surface_text_size * 0.35f, 0.0f);
    params.color = float4(wmXrUiPanelState::hover_color);
    BLF_batch_draw_begin();
    BLF_draw(style, params, surface.title);
    BLF_batch_draw_end();
  }
}

/** Width (pixels) for the label of a radial item, inside of its sector. */
static float wm_xr_ui_surface_radial_label_width(const wmXrUiSurface &surface, const int index)
{
  float center[2], inner, outer;
  wm_xr_ui_surface_radial_geometry(surface, center, &inner, &outer);
  const float angle = DEG2RADF(wm_xr_ui_surface_radial_item_angle(surface, index));
  const float sector = 2.0f * float(M_PI) / float(std::max(surface.buttons_len, 3));
  /* At the sides text runs along the ring width, at the top and bottom along the arc. */
  const float width_side = outer - inner;
  const float width_top = 2.0f * (inner + outer) * 0.5f * tanf(min_ff(sector * 0.5f, 1.0f));
  const float fac = fabsf(sinf(angle));
  return (width_top * (1.0f - fac) + width_side * fac) * 0.94f;
}

static void wm_xr_ui_surface_draw_buttons(const wmXrUiSurface &surface)
{
  const float bg_color[4] = {0.11f, 0.11f, 0.11f, 1.0f};
  const float button_color[4] = {0.24f, 0.24f, 0.24f, 1.0f};
  const float button_hover_color[4] = {0.33f, 0.33f, 0.33f, 1.0f};
  const float text_color[4] = {0.9f, 0.9f, 0.9f, 1.0f};
  const float text_dark_color[4] = {0.05f, 0.05f, 0.05f, 1.0f};

  uint pos = GPU_vertformat_attr_add(immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);

  if (!surface.is_radial) {
    immUniformColor4fv(bg_color);
    immRectf(pos, 0.0f, 0.0f, float(surface.size_px[0]), float(surface.size_px[1]));
  }

  for (int i = 0; !surface.is_radial && i < surface.buttons_len; i++) {
    const wmXrUiButton &button = surface.buttons[i];
    if (button.flag & XR_UI_BUTTON_LABEL) {
      const float info_color[4] = {0.3f, 0.6f, 1.0f, 1.0f};
      const float warning_color[4] = {1.0f, 0.75f, 0.1f, 1.0f};
      const float error_color[4] = {0.95f, 0.2f, 0.15f, 1.0f};
      const float *mark_color = (button.flag & XR_UI_BUTTON_ERROR)   ? error_color :
                                (button.flag & XR_UI_BUTTON_WARNING) ? warning_color :
                                (button.flag & XR_UI_BUTTON_INFO)    ? info_color :
                                                                       nullptr;
      if (mark_color) {
        immUniformColor4fv(mark_color);
        immRectf(pos,
                 float(button.rect.xmin),
                 float(button.rect.ymin),
                 float(button.rect.xmin) + 6.0f,
                 float(button.rect.ymax));
      }
      continue;
    }
    const bool is_on = (button.flag & (XR_UI_BUTTON_ACTIVE | XR_UI_BUTTON_LOCKED)) != 0;
    const float *color = button_color;
    if (i == surface.press_button) {
      color = wmXrUiPanelState::accent_color;
    }
    else if (is_on) {
      color = (i == surface.hover_button) ? wmXrUiPanelState::hover_color :
                                            wmXrUiPanelState::accent_color;
    }
    else if (i == surface.hover_button) {
      color = button_hover_color;
    }
    /* Small gap between neighboring buttons. */
    immUniformColor4fv(color);
    immRectf(pos,
             float(button.rect.xmin) + 2.0f,
             float(button.rect.ymin) + 2.0f,
             float(button.rect.xmax) - 2.0f,
             float(button.rect.ymax) - 2.0f);

    if (button.flag & XR_UI_BUTTON_LOCKED) {
      /* Locked toggles get a bar at the bottom, like a caps-lock light. */
      immUniformColor4fv(text_dark_color);
      immRectf(pos,
               float(button.rect.xmin) + 8.0f,
               float(button.rect.ymin) + 6.0f,
               float(button.rect.xmax) - 8.0f,
               float(button.rect.ymin) + 9.0f);
    }
  }
  immUnbindProgram();

  /* Labels. */
  BLFStyle style = BLF_default_style();
  BLF_batch_draw_begin();
  for (int i = 0; i < surface.buttons_len; i++) {
    const wmXrUiButton &button = surface.buttons[i];
    if (button.label[0] == '\0') {
      continue;
    }
    const bool is_label = (button.flag & XR_UI_BUTTON_LABEL) != 0;
    bool is_on = (button.flag & (XR_UI_BUTTON_ACTIVE | XR_UI_BUTTON_LOCKED)) != 0 ||
                 (i == surface.press_button);
    if (surface.is_radial) {
      is_on = is_on || (i == surface.hover_button);
    }
    style.size = wm_xr_ui_surface_text_size;
    float width = BLF_width(style, button.label);
    if (surface.is_radial) {
      const float width_max = wm_xr_ui_surface_radial_label_width(surface, i);
      if (width > width_max) {
        style.size = max_ff(wm_xr_ui_surface_text_size * width_max / width, ui_radial_text_size_min);
        width = BLF_width(style, button.label);
      }
    }
    BLFDrawParams params;
    if (is_label) {
      /* Left aligned. */
      params.position = float3(float(button.rect.xmin) + 14.0f,
                               BLI_rcti_cent_y_fl(&button.rect) -
                                   wm_xr_ui_surface_text_size * 0.35f,
                               0.0f);
    }
    else {
      params.position = float3(BLI_rcti_cent_x_fl(&button.rect) - width * 0.5f,
                               BLI_rcti_cent_y_fl(&button.rect) -
                                   wm_xr_ui_surface_text_size * 0.35f,
                               0.0f);
    }
    params.color = float4(is_on ? text_dark_color : text_color);
    BLF_draw(style, params, button.label);
  }
  BLF_batch_draw_end();
}

void wm_xr_ui_surface_render(wmXrUiSurface &surface)
{
  if (!surface.is_visible || !surface.is_dirty || surface.size_px[0] < 1 || surface.size_px[1] < 1)
  {
    return;
  }

  if (surface.offscreen && (GPU_offscreen_width(surface.offscreen) != surface.size_px[0] ||
                            GPU_offscreen_height(surface.offscreen) != surface.size_px[1]))
  {
    GPU_offscreen_free(surface.offscreen);
    surface.offscreen = nullptr;
  }
  if (!surface.offscreen) {
    surface.offscreen = GPU_offscreen_create(surface.size_px[0],
                                             surface.size_px[1],
                                             false,
                                             gpu::TextureFormat::UNORM_8_8_8_8,
                                             GPU_TEXTURE_USAGE_SHADER_READ,
                                             true,
                                             nullptr);
    if (!surface.offscreen) {
      return;
    }
  }

  GPU_offscreen_bind(surface.offscreen, true);
  GPU_matrix_push_projection();
  GPU_matrix_push();
  GPU_matrix_ortho_2d_set(0.0f, float(surface.size_px[0]), 0.0f, float(surface.size_px[1]));
  GPU_matrix_identity_set();
  GPU_depth_test(GPU_DEPTH_NONE);
  GPU_blend(GPU_BLEND_ALPHA);

  if (surface.is_radial) {
    /* Round menu: transparent outside of the ring. */
    GPU_clear_color(0.0f, 0.0f, 0.0f, 0.0f);
    wm_xr_ui_surface_draw_radial(surface);
  }
  wm_xr_ui_surface_draw_buttons(surface);

  GPU_blend(GPU_BLEND_NONE);
  GPU_matrix_pop();
  GPU_matrix_pop_projection();
  GPU_offscreen_unbind(surface.offscreen, true);

  surface.is_dirty = false;
}

void wm_xr_ui_surface_draw(const wmXrUiSurface &surface, const float nav_mat[4][4])
{
  if (!surface.is_visible || !surface.offscreen) {
    return;
  }

  float mat[4][4];
  mul_m4_m4m4(mat, nav_mat, surface.mat_base);
  const float half_x = float(surface.size_px[0]) * surface.px_size * 0.5f;
  const float half_y = float(surface.size_px[1]) * surface.px_size * 0.5f;

  GPU_matrix_push();
  GPU_matrix_mul(mat);
  GPU_depth_test(GPU_DEPTH_LESS_EQUAL);
  /* The surface background is opaque, except for radial menus (premultiplied alpha). */
  GPU_blend(surface.is_radial ? GPU_BLEND_ALPHA_PREMULT : GPU_BLEND_NONE);

  GPUVertFormat *format = immVertexFormat();
  uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);
  uint texco = GPU_vertformat_attr_add(format, "texCoord", gpu::VertAttrType::SFLOAT_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_IMAGE_COLOR);
  immUniformColor4f(1.0f, 1.0f, 1.0f, 1.0f);

  gpu::Texture *texture = GPU_offscreen_color_texture(surface.offscreen);
  const GPUSamplerExtendMode extend = GPU_SAMPLER_EXTEND_MODE_CLAMP_TO_BORDER;
  immBindTextureSampler("image", texture, {GPU_SAMPLER_FILTERING_LINEAR, extend, extend});

  const rctf rect = {-half_x, half_x, -half_y, half_y};
  const rctf uv = {0.0f, 1.0f, 0.0f, 1.0f};
  immRectf_with_texco(pos, texco, rect, uv);
  immUnbindProgram();

  GPU_blend(GPU_BLEND_NONE);
  GPU_matrix_pop();
}

/** \} */

}  // namespace blender
