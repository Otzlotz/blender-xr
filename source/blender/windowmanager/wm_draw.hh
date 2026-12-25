/* SPDX-FileCopyrightText: 2007 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 */

#pragma once

namespace blender {

struct ARegion;
struct GPUOffScreen;
namespace gpu {
class Texture;
}
struct GPUViewport;
struct ScrArea;
struct bContext;
struct wmWindow;

struct wmDrawBuffer {
  GPUOffScreen *offscreen;
  GPUViewport *viewport;
  bool stereo;
  int bound_view;
};

/* `wm_draw.cc` */

void wm_draw_update(bContext *C);
#ifdef WITH_XR_OPENXR
/**
 * Composite the region buffers of \a win into \a *offscreen_p, (re)creating it with the window
 * size when needed, without its pop-ups. Must be called with the window's GPU context active,
 * after it was drawn.
 */
void wm_draw_window_to_offscreen(bContext *C, wmWindow *win, GPUOffScreen **offscreen_p);
/**
 * Same for the menus and other pop-ups of \a win, which #wm_draw_window_to_offscreen leaves out:
 * they can extend past the borders of the window, see #WM_window_popup_bounds_get.
 * \param r_rect: The part of the window coordinates covered by the buffer, empty without pop-ups.
 */
void wm_draw_window_popups_to_offscreen(wmWindow *win, GPUOffScreen **offscreen_p, rcti *r_rect);
#endif
void wm_draw_region_clear(wmWindow *win, ARegion *region);
void wm_draw_region_blend(ARegion *region, int view, bool blend);
void wm_draw_region_test(bContext *C, ScrArea *area, ARegion *region);

gpu::Texture *wm_draw_region_texture(ARegion *region, int view);

}  // namespace blender
