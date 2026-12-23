/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Animation and Camera (experimental)
 *
 * The "Animation" and "Camera" radial menus. They only connect what Blender has already:
 *
 * - Playback, jumping between keyframes, inserting and deleting them are the regular operators.
 * - The timeline and the view through the scene camera are windows with the regular editors, shown
 *   as panels in VR (scrub by dragging in the timeline).
 * - The scene camera is placed by looking: it is moved to the head of the viewer, or the viewer
 *   goes to the camera.
 */

#include "BLI_listbase.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_rotation_c.hh"
#include "BLI_math_vector_c.hh"

#include "ANIM_keyframing.hh"
#include "ANIM_rna.hh"

#include "BKE_context.hh"
#include "BKE_idprop.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_object.hh"
#include "BKE_object_types.hh"
#include "BKE_report.hh"
#include "BKE_screen.hh"
#include "BKE_workspace.hh"

#include "DEG_depsgraph.hh"

#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_screen_types.h"
#include "DNA_space_types.h"
#include "DNA_view3d_types.h"

#include "ED_screen.hh"
#include "ED_undo.hh"

#include "RNA_access.hh"
#include "RNA_path.hh"
#include "RNA_prototypes.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "wm_window.hh"
#include "wm_xr.hh"
#include "wm_xr_intern.hh"

namespace blender {

/** Sizes of the windows (desktop pixels, before the VR UI scale). */
static constexpr int animation_timeline_size[2] = {1100, 330};
static constexpr int animation_camera_width = 800;
/** Space for the header above the camera image. */
static constexpr int animation_camera_header = 40;
/** UI scale of the windows while shown in VR. */
static constexpr float animation_window_ui_scale = 1.5f;
/** Custom property of the screens of all windows opened by #wm_xr_window_open. */
static constexpr const char *window_screen_property = "xr_session_window";

/* -------------------------------------------------------------------- */
/** \name Utilities
 * \{ */

static wmXrSessionState *wm_xr_animation_state_get(const bContext *C)
{
  return WM_xr_session_state_handle_get(&CTX_wm_manager(C)->xr);
}

/** Call an operator without its own undo step if \a use_undo is false. */
static wmOperatorStatus wm_xr_animation_operator_call(bContext *C,
                                                      const char *idname,
                                                      FunctionRef<void(PointerRNA &ptr)> set_props,
                                                      const bool use_undo = true)
{
  wmOperatorType *ot = WM_operatortype_find(idname, false);
  if (!ot) {
    return OPERATOR_CANCELLED;
  }
  PointerRNA ptr = WM_operator_properties_create_ptr(ot);
  if (set_props) {
    set_props(ptr);
  }
  wmWindowManager *wm = CTX_wm_manager(C);
  wm->op_undo_depth += use_undo ? 0 : 1;
  const wmOperatorStatus status = WM_operator_name_call_ptr(
      C, ot, wm::OpCallContext::ExecDefault, &ptr, nullptr);
  wm->op_undo_depth -= use_undo ? 0 : 1;
  WM_operator_properties_free(&ptr);
  return status;
}

/** Active object if it is a camera. */
static Object *wm_xr_animation_active_camera_object(const bContext *C)
{
  Object *ob = CTX_data_active_object(C);
  return (ob && ob->type == OB_CAMERA) ? ob : nullptr;
}

void wm_xr_animation_update(const bContext *C, wmXrSessionState *state)
{
  wmXrAnimationState &animation = state->animation;
  const Scene *scene = CTX_data_scene(C);
  if (!scene) {
    return;
  }
  const Object *camera_active = wm_xr_animation_active_camera_object(C);
  animation.frame = scene->r.cfra;
  animation.is_playing = ED_screen_animation_no_scrub(CTX_wm_manager(C)) != nullptr;
  animation.use_autokey = animrig::is_autokey_on(scene);
  animation.has_camera = scene->camera != nullptr;
  animation.can_set_camera = camera_active && camera_active != scene->camera;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Windows
 * \{ */

struct XrWindowSetup {
  bContext *C;
  int space_type;
  int space_subtype;
};

static void wm_xr_window_area_setup(bScreen * /*screen*/, ScrArea *area, void *user_data)
{
  const XrWindowSetup *setup = static_cast<const XrWindowSetup *>(user_data);
  CTX_wm_area_set(setup->C, area);
  area->butspacetype_subtype = setup->space_subtype;
  ED_area_newspace(setup->C, area, setup->space_type, false);
}

wmWindow *wm_xr_window_open(bContext *C,
                            const char *title,
                            const int size[2],
                            const int space_type,
                            const int space_subtype)
{
  wmWindow *win_prev = CTX_wm_window(C);
  ScrArea *area_prev = CTX_wm_area(C);
  ARegion *region_prev = CTX_wm_region(C);
  if (!win_prev) {
    return nullptr;
  }

  /* With a setup function #WM_window_open always opens a new window. Otherwise it would reuse any
   * temporary window with the same type of editor. */
  XrWindowSetup setup = {C, space_type, space_subtype};
  const rcti rect = {0, size[0], 0, size[1]};
  wmWindow *win = WM_window_open(C,
                                 title,
                                 &rect,
                                 SPACE_EMPTY,
                                 false,
                                 false,
                                 true,
                                 WIN_ALIGN_PARENT_CENTER,
                                 wm_xr_window_area_setup,
                                 &setup);

  bScreen *screen = win ? WM_window_get_active_screen(win) : nullptr;
  if (screen) {
    /* Recognize the window if it is saved in a file, see #wm_xr_saved_windows_remove. */
    IDP_ReplaceInGroup(IDP_EnsureProperties(&screen->id), IDP_NewInt(1, window_screen_property));
  }

  /* #WM_window_open makes the new window active in the context. */
  CTX_wm_window_set(C, win_prev);
  CTX_wm_area_set(C, area_prev);
  CTX_wm_region_set(C, region_prev);
  return win;
}

void wm_xr_saved_windows_remove(bContext *C)
{
  Main *bmain = CTX_data_main(C);
  wmWindowManager *wm = bmain->wm.first();
  /* The windows of a session that goes on (file loaded without its user interface) are in use. */
  if (!wm || wm->xr.runtime) {
    return;
  }
  for (wmWindow &win : wm->windows.items_mutable()) {
    bScreen *screen = WM_window_get_active_screen(&win);
    if (!screen || !screen->temp || !screen->id.properties ||
        !IDP_GetPropertyFromGroup(screen->id.properties, window_screen_property))
    {
      continue;
    }
    for (wmWindow &child : wm->windows) {
      if (child.parent == &win) {
        child.parent = win.parent;
      }
    }
    /* Not #wm_window_close, the areas are not initialized yet. */
    WorkSpace *workspace = WM_window_get_active_workspace(&win);
    WorkSpaceLayout *layout = BKE_workspace_active_layout_get(win.workspace_hook);
    BLI_remlink(&wm->windows, &win);
    wm_window_free(C, wm, &win);
    BKE_workspace_layout_remove(bmain, workspace, layout);
  }
}

/** The area of a window opened from the menu, null if the window or its editor was closed. */
static ScrArea *wm_xr_animation_window_area_get(const wmWindowManager *wm,
                                                const wmWindow *win,
                                                const int space_type)
{
  if (!win || BLI_findindex(&wm->windows, win) == -1) {
    return nullptr;
  }
  const bScreen *screen = WM_window_get_active_screen(win);
  ScrArea *area = screen ? screen->areabase.first() : nullptr;
  return (area && area->spacetype == space_type) ? area : nullptr;
}

/** Look through the scene camera, with its image as large as possible. */
static void wm_xr_animation_camera_view_set(bContext *C, wmWindow *win, ScrArea *area)
{
  View3D *v3d = area->spacedata.first_as<View3D>();
  ARegion *region = BKE_area_find_region_type(area, RGN_TYPE_WINDOW);
  if (!v3d || !region || !region->regiondata) {
    return;
  }
  v3d->camera = CTX_data_scene(C)->camera;
  static_cast<RegionView3D *>(region->regiondata)->persp = RV3D_CAMOB;

  wmWindow *win_prev = CTX_wm_window(C);
  ScrArea *area_prev = CTX_wm_area(C);
  ARegion *region_prev = CTX_wm_region(C);
  CTX_wm_window_set(C, win);
  CTX_wm_area_set(C, area);
  CTX_wm_region_set(C, region);
  wm_xr_animation_operator_call(C, "VIEW3D_OT_view_center_camera", nullptr);
  CTX_wm_window_set(C, win_prev);
  CTX_wm_area_set(C, area_prev);
  CTX_wm_region_set(C, region_prev);
  ED_area_tag_redraw(area);
}

/** Identifiers in VR window layouts, by the type of the window. */
static constexpr const char *animation_timeline_identifier = "VR_TIMELINE";
static constexpr const char *animation_camera_identifier = "VR_CAMERA";

const char *wm_xr_animation_window_identifier(const wmXrSessionState *state, const wmWindow *win)
{
  if (!win) {
    return nullptr;
  }
  return (win == state->animation.timeline_win) ? animation_timeline_identifier :
         (win == state->animation.camera_win)   ? animation_camera_identifier :
                                                  nullptr;
}

/** Open the window if needed (without showing it in VR). \return Null if it failed. */
static wmWindow *wm_xr_animation_window_ensure(bContext *C,
                                               wmXrSessionState *state,
                                               const bool is_camera)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  wmWindow *&win = is_camera ? state->animation.camera_win : state->animation.timeline_win;
  const int space_type = is_camera ? SPACE_VIEW3D : SPACE_ACTION;

  ScrArea *area = wm_xr_animation_window_area_get(wm, win, space_type);
  if (!area) {
    if (is_camera) {
      /* The window has the shape of the rendered image. */
      const RenderData &r = CTX_data_scene(C)->r;
      const float aspect = (float(r.ysch) * r.yasp) / max_ff(float(r.xsch) * r.xasp, 1.0f);
      const int size[2] = {animation_camera_width,
                           int(animation_camera_width * clamp_f(aspect, 0.4f, 1.5f)) +
                               animation_camera_header};
      win = wm_xr_window_open(C, "VR Camera View", size, space_type, 0);
    }
    else {
      win = wm_xr_window_open(
          C, "VR Timeline", animation_timeline_size, space_type, SACTCONT_TIMELINE);
    }
    area = wm_xr_animation_window_area_get(wm, win, space_type);
    if (!area) {
      return nullptr;
    }
    if (is_camera) {
      /* Only what is rendered. */
      View3D *v3d = area->spacedata.first_as<View3D>();
      v3d->flag2 |= V3D_HIDE_OVERLAYS;
      v3d->gizmo_flag |= V3D_GIZMO_HIDE;
    }
  }
  if (is_camera) {
    wm_xr_animation_camera_view_set(C, win, area);
  }
  return win;
}

wmWindow *wm_xr_animation_window_from_identifier(bContext *C,
                                                 wmXrSessionState *state,
                                                 const char *identifier)
{
  const bool is_camera = STREQ(identifier, animation_camera_identifier);
  if (!is_camera && !STREQ(identifier, animation_timeline_identifier)) {
    return nullptr;
  }
  if (is_camera && !CTX_data_scene(C)->camera) {
    return nullptr;
  }
  return wm_xr_animation_window_ensure(C, state, is_camera);
}

/** Show or hide the panel of a window, open the window if needed. */
static void wm_xr_animation_window_toggle(bContext *C,
                                          wmXrSessionState *state,
                                          const bool is_camera)
{
  wmWindowManager *wm = CTX_wm_manager(C);
  wmWindow *win = is_camera ? state->animation.camera_win : state->animation.timeline_win;
  if (wm_xr_ui_panel_window_is_shown(state, win) &&
      wm_xr_animation_window_area_get(wm, win, is_camera ? SPACE_VIEW3D : SPACE_ACTION))
  {
    wm_xr_ui_panel_window_hide(wm, state, win);
    return;
  }
  win = wm_xr_animation_window_ensure(C, state, is_camera);
  if (!win) {
    return;
  }

  const int index = wm_xr_ui_panel_window_show(state, win, animation_window_ui_scale);
  if (index != -1) {
    /* Low in front or to the right, the scene stays in view. The timeline is below and closer than
     * a window in the default position, so its scrubbing area is not covered. */
    wmXrUiPanel &panel = state->ui_panel.panels[index];
    panel.has_placement = true;
    panel.placement_yaw = is_camera ? -35.0f : 0.0f;
    panel.placement_height = is_camera ? -0.1f : -0.52f;
    panel.placement_distance = is_camera ? 0.75f : 0.6f;
  }
}

void wm_xr_animation_windows_close(bContext *C, wmWindowManager *wm)
{
  if (!wm->xr.runtime) {
    return;
  }
  wmXrAnimationState &animation = wm->xr.runtime->session_state.animation;
  wmWindow *timeline_win = animation.timeline_win;
  wmWindow *camera_win = animation.camera_win;
  animation.timeline_win = animation.camera_win = nullptr;
  /* The window the session is stopped from is still in use by the calling operator. */
  const wmWindow *win_ctx = CTX_wm_window(C);
  if (timeline_win != win_ctx && wm_xr_animation_window_area_get(wm, timeline_win, SPACE_ACTION)) {
    wm_window_close(C, wm, timeline_win);
  }
  if (camera_win != win_ctx && wm_xr_animation_window_area_get(wm, camera_win, SPACE_VIEW3D)) {
    wm_window_close(C, wm, camera_win);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Camera
 * \{ */

/** Rotation of a camera that looks along \a forward with a level horizon. */
static void wm_xr_animation_camera_level_rotation(const float forward[3],
                                                  const float fallback[3][3],
                                                  float r_rot[3][3])
{
  const float up[3] = {0.0f, 0.0f, 1.0f};
  float z_axis[3], x_axis[3];
  negate_v3_v3(z_axis, forward);
  normalize_v3(z_axis);
  cross_v3_v3v3(x_axis, up, z_axis);
  if (normalize_v3(x_axis) < 0.05f) {
    /* Looking straight up or down: there is no horizon. */
    copy_m3_m3(r_rot, fallback);
    return;
  }
  copy_v3_v3(r_rot[0], x_axis);
  cross_v3_v3v3(r_rot[1], z_axis, x_axis);
  copy_v3_v3(r_rot[2], z_axis);
}

/** Rotation of the viewer without tilting the head to the side. */
static void wm_xr_animation_viewer_rotation(const wmXrSessionState *state, float r_rot[3][3])
{
  float viewer_rot[3][3], forward[3];
  quat_to_mat3(viewer_rot, state->viewer_pose.orientation_quat);
  negate_v3_v3(forward, viewer_rot[2]);
  wm_xr_animation_camera_level_rotation(forward, viewer_rot, r_rot);
}

static void wm_xr_animation_scene_camera_set(bContext *C, Object *ob)
{
  Scene *scene = CTX_data_scene(C);
  PointerRNA scene_ptr = RNA_id_pointer_create(&scene->id);
  PropertyRNA *prop = RNA_struct_find_property(&scene_ptr, "camera");
  RNA_property_pointer_set(&scene_ptr, prop, RNA_id_pointer_create(&ob->id), nullptr);
  RNA_property_update(C, &scene_ptr, prop);
}

void wm_xr_animation_camera_add(bContext *C, wmOperator *op, const float location[3])
{
  wmXrSessionState *state = wm_xr_animation_state_get(C);
  if (CTX_data_mode_enum(C) != CTX_MODE_OBJECT) {
    BKE_report(op->reports, RPT_WARNING, "Cameras can only be added in object mode");
    return;
  }
  float rot[3][3], eul[3];
  wm_xr_animation_viewer_rotation(state, rot);
  mat3_to_eul(eul, rot);
  const wmOperatorStatus status = wm_xr_animation_operator_call(
      C,
      "OBJECT_OT_camera_add",
      [&](PointerRNA &ptr) {
        RNA_float_set_array(&ptr, "location", location ? location : state->viewer_pose.position);
        RNA_float_set_array(&ptr, "rotation", eul);
      },
      false);
  /* The operator keeps the camera in the 3D view, which is not in any screen here: nothing would
   * clear the pointer when the camera is deleted. */
  if (View3D *v3d = CTX_wm_view3d(C)) {
    v3d->camera = nullptr;
  }
  Object *ob = wm_xr_animation_active_camera_object(C);
  if (!(status & OPERATOR_FINISHED) || !ob) {
    return;
  }
  wm_xr_animation_scene_camera_set(C, ob);
  ED_undo_push(C, "XR Add Camera");
}

/** Move the scene camera to the head of the viewer, looking in the same direction. */
static void wm_xr_animation_camera_to_viewer(bContext *C,
                                             wmOperator *op,
                                             const wmXrSessionState *state)
{
  Scene *scene = CTX_data_scene(C);
  Object *ob = scene->camera;
  if (!ob || !BKE_id_is_editable(CTX_data_main(C), &ob->id)) {
    BKE_report(op->reports, RPT_WARNING, "No editable scene camera");
    return;
  }
  float rot[3][3], mat[4][4], size[3];
  wm_xr_animation_viewer_rotation(state, rot);
  mat4_to_size(size, ob->object_to_world().ptr());
  copy_m4_m3(mat, rot);
  rescale_m4(mat, size);
  copy_v3_v3(mat[3], state->viewer_pose.position);

  ObjectTfmProtectedChannels channels;
  BKE_object_tfm_protected_backup(ob, &channels);
  BKE_object_apply_mat4(ob, mat, true, true);
  int protectflag = ob->protectflag;
  if ((protectflag & OB_LOCK_ROT) == OB_LOCK_ROT) {
    /* All of the rotation, also as quaternion and axis angle. */
    protectflag |= OB_LOCK_ROTW | OB_LOCK_ROT4D;
  }
  BKE_object_tfm_protected_restore(ob, &channels, short(protectflag));
  DEG_id_tag_update(&ob->id, ID_RECALC_TRANSFORM);
  WM_event_add_notifier(C, NC_OBJECT | ND_TRANSFORM, ob);

  if (animrig::is_autokey_on(scene)) {
    Vector<RNAPath> paths;
    paths.append({"location"});
    paths.append({animrig::get_rotation_mode_path(eRotationModes(ob->rotmode))});
    animrig::autokeyframe_object(C, scene, ob, paths);
    WM_event_add_notifier(C, NC_ANIMATION | ND_KEYFRAME | NA_EDITED, nullptr);
  }
  ED_undo_push(C, "XR Camera to View");
}

/** Bring the viewer to the scene camera, turned like it but standing upright. */
static void wm_xr_animation_viewer_to_camera(bContext *C, wmOperator *op, wmXrSessionState *state)
{
  const Object *ob = CTX_data_scene(C)->camera;
  if (!ob) {
    BKE_report(op->reports, RPT_WARNING, "No scene camera");
    return;
  }
  /* Angle around Z of the direction something looks in. */
  auto heading_get = [](const float rot[3][3]) {
    const float up[3] = {0.0f, 0.0f, 1.0f};
    float forward[3];
    negate_v3_v3(forward, rot[2]);
    if (fabsf(dot_v3v3(forward, up)) > 0.99f) {
      /* Looking straight down or up: where the top of the image points to. */
      mul_v3_v3fl(forward, rot[1], forward[2] < 0.0f ? 1.0f : -1.0f);
    }
    return atan2f(forward[1], forward[0]);
  };
  float camera_mat[4][4], camera_rot[3][3], viewer_rot[3][3];
  normalize_m4_m4(camera_mat, ob->object_to_world().ptr());
  copy_m3_m4(camera_rot, camera_mat);
  quat_to_mat3(viewer_rot, state->viewer_pose.orientation_quat);

  float turn[4], nav_rot[4], offset[3];
  axis_angle_to_quat_single(turn, 'Z', heading_get(camera_rot) - heading_get(viewer_rot));
  mul_qt_qtqt(nav_rot, turn, state->nav_pose.orientation_quat);
  normalize_qt(nav_rot);
  sub_v3_v3v3(offset, state->nav_pose.position, state->viewer_pose.position);
  mul_qt_v3(turn, offset);
  add_v3_v3(offset, camera_mat[3]);

  wmXrData *xr = &CTX_wm_manager(C)->xr;
  WM_xr_session_state_nav_rotation_set(xr, nav_rot);
  WM_xr_session_state_nav_location_set(xr, offset);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Commands
 * \{ */

bool wm_xr_animation_command_keeps_menu(const int command)
{
  return ELEM(command,
              XR_UI_COMMAND_ANIM_PLAY,
              XR_UI_COMMAND_ANIM_START,
              XR_UI_COMMAND_ANIM_KEY_PREV,
              XR_UI_COMMAND_ANIM_KEY_NEXT,
              XR_UI_COMMAND_ANIM_AUTOKEY);
}

bool wm_xr_animation_command_exec(bContext *C, wmOperator *op, const int command)
{
  wmXrSessionState *state = wm_xr_animation_state_get(C);
  switch (command) {
    case XR_UI_COMMAND_ANIM_PLAY:
      wm_xr_animation_operator_call(C, "SCREEN_OT_animation_play", nullptr);
      return true;
    case XR_UI_COMMAND_ANIM_START:
      wm_xr_animation_operator_call(C, "SCREEN_OT_frame_jump", nullptr);
      return true;
    case XR_UI_COMMAND_ANIM_KEY_PREV:
    case XR_UI_COMMAND_ANIM_KEY_NEXT:
      wm_xr_animation_operator_call(C, "SCREEN_OT_keyframe_jump", [&](PointerRNA &ptr) {
        RNA_boolean_set(&ptr, "next", command == XR_UI_COMMAND_ANIM_KEY_NEXT);
      });
      return true;
    case XR_UI_COMMAND_ANIM_KEY_INSERT:
      wm_xr_animation_operator_call(C, "ANIM_OT_keyframe_insert", nullptr);
      return true;
    case XR_UI_COMMAND_ANIM_KEY_DELETE:
      wm_xr_animation_operator_call(C, "ANIM_OT_keyframe_delete_v3d", nullptr);
      return true;
    case XR_UI_COMMAND_ANIM_AUTOKEY: {
      ToolSettings *ts = CTX_data_scene(C)->toolsettings;
      ts->autokey_mode = eAutokey_Mode(ts->autokey_mode ^ AUTOKEY_ON);
      WM_event_add_notifier(C, NC_ANIMATION | ND_KEYFRAME_AUTO, nullptr);
      return true;
    }
    case XR_UI_COMMAND_ANIM_TIMELINE:
      wm_xr_animation_window_toggle(C, state, false);
      return true;
    case XR_UI_COMMAND_CAMERA_VIEW:
      wm_xr_animation_window_toggle(C, state, true);
      return true;
    case XR_UI_COMMAND_CAMERA_ADD_AT_VIEW:
      wm_xr_animation_camera_add(C, op, nullptr);
      return true;
    case XR_UI_COMMAND_CAMERA_TO_VIEW:
      wm_xr_animation_camera_to_viewer(C, op, state);
      return true;
    case XR_UI_COMMAND_CAMERA_GO_TO:
      wm_xr_animation_viewer_to_camera(C, op, state);
      return true;
    case XR_UI_COMMAND_CAMERA_SET_ACTIVE:
      if (Object *ob = wm_xr_animation_active_camera_object(C)) {
        wm_xr_animation_scene_camera_set(C, ob);
        ED_undo_push(C, "XR Set Scene Camera");
      }
      return true;
  }
  return false;
}

/** \} */

}  // namespace blender
