/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 */

#pragma once

namespace blender {

struct bContext;
struct wmEvent;
struct wmWindow;
struct wmWindowManager;
struct wmXrData;

using wmXrSessionExitFn = void (*)(const wmXrData *xr_data);

/* `wm_xr.cc` */

bool wm_xr_init(bContext *C);
void wm_xr_exit(wmWindowManager *wm);
void wm_xr_session_toggle(wmWindowManager *wm, wmXrSessionExitFn session_exit_fn);
bool wm_xr_events_handle(wmWindowManager *wm);

/* `wm_xr_draw.cc` */

/* While a session runs, the windows on the desktop are drawn less often. Every redraw delays the
 * next image for the headset, and mostly nobody looks at them. */

/** Before the windows are drawn. */
void wm_xr_window_redraws_begin(wmWindowManager *wm);
/** \return False if \a win has to wait, what is tagged for redraw stays tagged. */
bool wm_xr_window_redraw_test(const wmWindowManager *wm, const wmWindow *win);
/** Before \a win is drawn, its GPU context is active. Also after the session. */
void wm_xr_window_draw_begin(wmWindowManager *wm, wmWindow *win);
/**
 * Drawing a 3D view of a window costs about as much as drawing the scene for one eye. While a
 * session runs, only one is drawn per update, and each of them only some times a second.
 * \return False if \a region (tagged for redraw) has to wait. It stays tagged.
 */
bool wm_xr_view3d_redraw_test(wmWindowManager *wm,
                              const wmWindow *win,
                              const ScrArea *area,
                              const ARegion *region);
/** The last result of #wm_xr_view3d_redraw_test in this update. */
bool wm_xr_view3d_redraw_waits(const wmWindowManager *wm, const ARegion *region);

/* `wm_xr_operators.cc` */

void wm_xr_operatortypes_register();

/* `wm_xr_ui_panel.cc` */

/**
 * Called after a window was drawn (with its GPU context active), to update the copy of the window
 * that is shown inside VR if \a win is the window mirrored into the VR session.
 */
void wm_xr_ui_panel_window_draw_post(bContext *C, wmWindowManager *wm, wmWindow *win);
/**
 * Redraw the textures of VR-only widgets (panel toolbars, virtual keyboard) that changed. Called
 * after the windows are drawn, with a window's GPU context active.
 */
void wm_xr_ui_panel_surfaces_render(wmWindowManager *wm);
/**
 * While an eyedropper of \a win is used in VR, it can pick from the scene and from other windows.
 * \param event_xy: Cursor location of an event of the eyedropper.
 * \return The window the controller points at (the VR Tool View for the scene) and the location in
 * it, or null if the event didn't come from a controller that points somewhere else.
 */
wmWindow *wm_xr_ui_panel_eyedropper_window_find(const wmWindow *win,
                                                const int event_xy[2],
                                                int r_event_xy[2]);

/* `wm_xr_gizmos.cc` */

/**
 * Largest distance (pixels) at which gizmos of \a win are found while a hand in VR looks for them,
 * 0 if this is not the case.
 */
int wm_xr_gizmos_select_radius(const wmWindowManager *wm, const wmWindow *win);

/* `wm_xr_ui_panel.cc` */

/** Close all windows that were opened for the session (tool view, editors, ...) when it ends. */
void wm_xr_session_windows_close(bContext *C, wmWindowManager *wm);

/**
 * After a file was read: remove the windows that were opened for a VR session and saved with it.
 * They are of no use on the desktop, and a new session opens its own.
 */
void wm_xr_saved_windows_remove(bContext *C);

/* `wm_xr_editors.cc` */

/** Close the editors that were opened in VR, when the session ends. */
void wm_xr_editors_close(bContext *C, wmWindowManager *wm);
/**
 * Whether \a win is an editor, timeline or camera view opened in VR. Operators that reuse temporary windows (render,
 * preferences, ...) must not replace it.
 */
bool wm_xr_editor_window_is_used(const wmWindowManager *wm, const wmWindow *win);

/* `wm_xr_tool_window.cc` */

/** Close the VR Tool View window of the session, if open. */
void wm_xr_tool_window_close(bContext *C, wmWindowManager *wm);
/**
 * A Blender tool (transform, stroke, ...) runs in the VR Tool View and \a event is a click or key
 * for another window: undo, deleting or a mode change there would free the data the tool uses.
 */
bool wm_xr_tool_window_blocks_event(const wmWindowManager *wm,
                                    const wmWindow *win,
                                    const wmEvent *event);

/* `wm_xr_animation.cc` */

/** Close the timeline and camera windows opened from the VR menus. */
void wm_xr_animation_windows_close(bContext *C, wmWindowManager *wm);

/* `wm_xr_location_scouting.cc` */

/* NOTE: Keep in sync with the Python VR Scene Inspection add-on VRCapture class.
 *       See comment in #wm_xr_location_scouting_get_active_capture. */
struct XrLocationScoutingCapture {
  float3 position;
  float4 orientation_quat;

  float lens_focal;

  bool dof_enabled;
  float dof_distance;
  float dof_fstop;
};

bool wm_xr_location_scouting_is_captures_empty(Scene *scene);
std::optional<XrLocationScoutingCapture> wm_xr_location_scouting_get_active_capture(Scene *scene);

}  // namespace blender
