/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 */

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <utility>

#include "CLG_log.h"

#include "GHOST_IContext.hh"
#include "GHOST_IXrContext.hh"
#include "GHOST_Types.hh"

#include "BLI_bounds_types.hh"
#include "BLI_function_ref.hh"
#include "BLI_math_matrix_types.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"
#include "BLI_vector.hh"

#include "DNA_listBase.h"
#include "DNA_scene_types.h"
#include "DNA_vec_types.h"
#include "DNA_xr_types.h"

#include "wm_xr.hh"

namespace blender {

struct bContext;
struct ARegion;
class XrMeshTool;
struct Brush;
struct Camera;
struct GPUOffScreen;
struct Main;
struct Mesh;
struct Object;
struct ObjectTfmProtectedChannels;
struct Paint;
struct PointerRNA;
struct ReportList;
struct wmGizmoMap;
struct wmWindow;
struct wmWindowManager;
struct wmXrActionSet;
struct wmXrController;
struct wmXrAction;
struct wmXrData;
struct wmXrMotion;

namespace gpu {
class Texture;
}

namespace ed::object {
struct XFormObjectData_Container;
struct XFormObjectSkipChild_Container;
}  // namespace ed::object

struct wmXrViewfinderState {
  /** Internal Runtime values. */
  float capture_position[3];
  float capture_orientation_quat[4];

  GPUOffScreen *offscreen;
  GPUViewport *viewport;
  gpu::Texture *backside_logo_texture;

  Camera *render_cam_data_id;
  double smoothing_delta_t;

  /** Runtime values set by RNA methods called from Python. */
  double last_flash_trigger_time;
  double last_focus_hit_time;
  bool last_focus_hit_success;

  /** Capture settings. */
  bool capture_dof_enabled;
  float capture_lens_focal;
  float capture_dof_distance;
  float capture_dof_fstop;

  /** Playback settings. */
  bool playback_show_active_capture_in_space_enabled;

  /** Active modes, concept differs from the rest of the Blender UI. */
  eXrViewfinderMode active_mode;
  eXrViewfinderLiveAction active_action_live;
  eXrViewfinderPlaybackAction active_action_playback;
  eXrViewfinderConfirmAction active_action_confirm;

  /* Constants. */
  /**
   * Rendered view resolution. Using a low resolution helps with performances, and also increases
   * the displayed overlay line width.
   */
  static constexpr int view_resolution = 800;
  /** Transparent accent color used for UI outlines and the backside logo. */
  static constexpr float accent_color[4] = {0.26f, 0.26f, 0.26f, 0.2f};
  /** Factor used to size UI widgets in XR world space. Going from scene to UI units. */
  static constexpr float xr_ui_unit_fac = 0.05f;
};

/* -------------------------------------------------------------------- */
/** \name VR UI (experimental)
 *
 * Regular Blender windows shown as floating panels inside VR and operated with the controllers
 * (`wm_xr_ui_panel.cc`), plus small VR-only widgets drawn next to them, such as the panel
 * toolbar and the virtual keyboard (`wm_xr_ui_surface.cc`).
 * \{ */

/** Maximum number of buttons of a #wmXrUiSurface. */
#define XR_UI_SURFACE_BUTTONS_MAX 80
/** Maximum number of windows shown in VR at the same time. */
#define XR_UI_WINDOWS_MAX 8
/** Floating bars (see `wm_xr_ui_bars.cc`) at the same time. They don't count as windows. */
#define XR_UI_BARS_MAX 8
/** The windows come first, then the bars. */
#define XR_UI_PANELS_MAX (XR_UI_WINDOWS_MAX + XR_UI_BARS_MAX)
/** Maximum number of editors in the "Windows" menu, see `wm_xr_editors.cc`. */
#define XR_UI_EDITORS_MAX 24

enum eXrUiButtonFlag {
  /** Toggled on (e.g. a virtual modifier key that applies to the next click). */
  XR_UI_BUTTON_ACTIVE = (1 << 0),
  /** Toggled on permanently (e.g. a locked virtual modifier key). */
  XR_UI_BUTTON_LOCKED = (1 << 1),
  /** Text only, can't be pressed. */
  XR_UI_BUTTON_LABEL = (1 << 2),
  /** Text only: marked with the color of a report. */
  XR_UI_BUTTON_INFO = (1 << 3),
  XR_UI_BUTTON_WARNING = (1 << 4),
  XR_UI_BUTTON_ERROR = (1 << 5),
};

struct wmXrUiButton {
  /** Meaning is defined by the owner of the surface. */
  int id;
  /** Location in surface pixels, origin at the bottom left. */
  rcti rect;
  char label[128];
  /** #eXrUiButtonFlag. */
  int flag;
};

/**
 * A flat VR-only widget: buttons with text labels, drawn with the regular 2D drawing code into an
 * off-screen texture whenever they change, and shown as a quad in VR. Used for the panel toolbar,
 * the virtual keyboard and the diagnostics line; meant as the base for further VR tools (radial
 * menus, wrist menus).
 */
struct wmXrUiSurface {
  /** Size in pixels. */
  int size_px[2];
  /** Base space units per pixel. */
  float px_size;
  /** Transform in base space (without navigation), origin at the center. */
  float mat_base[4][4];
  bool is_visible;
  /**
   * Radial (pie) menu: the buttons are drawn as ring sectors around the center, in order and
   * clockwise starting at the top, their rectangles are ignored.
   */
  bool is_radial;
  /** Text in the center of a radial menu. */
  char title[32];
  /** The buttons changed, #offscreen needs to be redrawn. */
  bool is_dirty;

  wmXrUiButton buttons[XR_UI_SURFACE_BUTTONS_MAX];
  int buttons_len;
  /** Index into #buttons, -1 if none. */
  int hover_button;
  int press_button;

  GPUOffScreen *offscreen;
};

enum eXrUiPanelAnchor {
  /** The panel stays at its place in the room (tracking space), it moves along when navigating. */
  XR_UI_PANEL_ANCHOR_ROOM = 0,
  /** The panel stays at its place in the scene, navigation moves the viewer away from it. */
  XR_UI_PANEL_ANCHOR_WORLD = 1,
  /** The panel follows a controller (like a tablet held in the hand). */
  XR_UI_PANEL_ANCHOR_HAND = 2,
};

/** One window shown in VR. */
struct wmXrUiPanel {
  /** The mirrored window, null if this slot is unused. May be closed at any time. */
  wmWindow *win;
  /** Copy of the window contents, updated whenever the window is redrawn. */
  GPUOffScreen *offscreen;
  /** Size of #offscreen (window size in pixels) when it was last updated. */
  int win_size[2];
  /**
   * Menus and other pop-ups of the window, drawn slightly in front of it. They can extend past its
   * borders: #popup_rect is the covered part of the window coordinates, empty if there are none.
   */
  GPUOffScreen *popup_offscreen;
  rcti popup_rect;

  /** Whether #mat_base is set, the panel is placed lazily once the viewer pose is known. */
  bool is_placed;
  /**
   * Placement relative to the viewer for the lazy placement (from a VR layout template):
   * #placement_yaw (degrees, positive is to the left), height offset and distance. Without it,
   * panels are placed next to each other in front of the viewer.
   */
  bool has_placement;
  float placement_yaw;
  float placement_height;
  float placement_distance;
  /** Panel transform in base space (without navigation), origin at the panel center. */
  float mat_base[4][4];
  /** Physical size factor (changed with the resize handle). */
  float scale;
  /** Panel size in base space units. */
  float size[2];

  /** #eXrUiPanelAnchor. */
  int anchor;
  /** Controller (OpenXR user path) the panel follows with #XR_UI_PANEL_ANCHOR_HAND. */
  char anchor_path[64]; /* #XR_MAX_USER_PATH_LENGTH. */
  /** Panel transform relative to the grip pose of the anchor controller. */
  float anchor_offset[4][4];
  /** Panel transform in world space with #XR_UI_PANEL_ANCHOR_WORLD. */
  float anchor_mat_world[4][4];

  /** Controller that holds the panel to move it, empty if none. */
  char grab_path[64];
  /** Panel transform relative to the grabbing controller. */
  float grab_offset[4][4];

  /** Controller that drags the resize handle, empty if none. */
  char resize_path[64];
  float resize_start_dist;
  float resize_start_scale;

  /** Controller that is pressing a mouse button on the window, empty if none. */
  char press_path[64];
  /** #LEFTMOUSE, #RIGHTMOUSE or #MIDDLEMOUSE (B/Y held and moved: pan the view). */
  int press_type;
  /** B/Y is held but nothing was sent yet: a click if it is let go, panning if it moves. */
  bool press_is_pending;
  /** Virtual modifier keys at the time of the press, used until the release. */
  int press_modifier;
  /** When B/Y was pressed during the drag, a tap cancels it. */
  double press_shift_time;
  /** Time (seconds) of the last trigger press, to keep double clicks at the same location. */
  double press_time;
  /** Cursor position of the press, the cursor stays there until the ray moved far enough. */
  int press_xy[2];
  /** Ray hit (window pixels, not snapped to buttons) at the time of the press. */
  int press_raw_xy[2];
  /** The press turned into a drag (e.g. dragging a number field). */
  bool press_is_drag;

  /** Controller that last moved the cursor. */
  char pointer_path[64];
  /** Last cursor position sent to the window (window pixel coordinates). */
  int cursor_xy[2];
  bool has_cursor;
  /** Last cursor position inside the window, key presses of the virtual keyboard go there. */
  int last_inside_xy[2];

  /** Frame everything (Home key) once the window was drawn, for new node and image editors. */
  bool view_all_pending;

  /** Buttons below the panel (virtual modifier keys, keyboard, pin, close, ...). */
  wmXrUiSurface toolbar;

  /** A floating bar, see `wm_xr_ui_bars.cc`. */
  bool is_bar;
  /** Window height (pixels) for which it was placed, its upper edge stays when that changes. */
  int bar_height;
  double bar_resize_time;
  /** Last time it was pointed at, its buttons are only visible then. */
  double bar_used_time;
  /** Letting go of it now attaches it to the other hand. */
  bool bar_attach_ready;
  /** The button to pin the data-block was pressed. */
  bool bar_pin_request;
};

/** A panel that is pulled out of a Properties editor, see `wm_xr_ui_bars.cc`. */
struct wmXrUiDetach {
  /** Controller that holds the header, empty if none. */
  char path[64];
  /** It was pulled far enough, open a bar for it. */
  bool is_open_pending;
  char panel_idname[64];
  /** Name of the modifier, constraint, ... */
  char item[128];
  /** #SpaceProperties::mainb. */
  int tab;
  /** Only compared until it was looked up in the main database. */
  ID *pin_id;
  float scale;
  float ui_scale;
  /** Transform (base space) of the new bar, relative to the controller, and where it began. */
  float mat[4][4];
  float offset[4][4];
  float start[3];
};

/** Lists of operators in the radial menu, see `wm_xr_menu_commands.cc`. */
enum eXrMenuOperators {
  /** Change the selected part of a mesh. */
  XR_MENU_OPERATORS_MESH = 0,
  /** Change what is selected in a mesh. */
  XR_MENU_OPERATORS_SELECT,
  /** Selected objects. */
  XR_MENU_OPERATORS_OBJECT,
  /** Selected points of a curve object and of hair curves. */
  XR_MENU_OPERATORS_CURVE,
  XR_MENU_OPERATORS_CURVES,
  /** Selected bones in edit mode. */
  XR_MENU_OPERATORS_ARMATURE,
  /** Selected bones in pose mode. */
  XR_MENU_OPERATORS_POSE,
};

/** Submenus of the "Add" radial menu, see `wm_xr_add.cc`. */
enum eXrAddGroup {
  /** Items of the "Add" menu itself. */
  XR_ADD_GROUP_NONE = 0,
  XR_ADD_GROUP_MESH,
  XR_ADD_GROUP_CURVE,
  XR_ADD_GROUP_SURFACE,
  XR_ADD_GROUP_METABALL,
  XR_ADD_GROUP_GREASE_PENCIL,
  XR_ADD_GROUP_LIGHT,
  XR_ADD_GROUP_EMPTY,
  XR_ADD_GROUP_FORCE,
  XR_ADD_GROUP_OTHER,
};
#define XR_ADD_GROUP_COUNT 10

/**
 * Copies of settings that the radial menu shows, updated by #wm_xr_menu_state_update(). Only
 * integers, so that two states can be compared as memory.
 */
struct wmXrMenuState {
  /** Mode of the active object and all that it has besides object mode (#eObjectMode). */
  int object_mode;
  int object_modes;
  /** The active object has an edit mode. */
  int has_edit_mode;
  /** The active object is a mesh. */
  int is_mesh;
  /** The active object can have modifiers / materials. */
  int has_modifiers;
  int has_materials;
  /** #ToolSettings::selectmode. */
  int select_mode;
  /** Level of the first subdivision surface modifier, 0 if there is none or it is hidden. */
  int subdivision;
  /** There is such a modifier and it is shown. */
  int use_mirror;
  int use_bevel;
  int use_solidify;
  /** The mesh is shaded smooth. */
  int is_smooth;
  /** Proportional editing in the current mode. */
  int proportional;
  int proportional_connected;
  int mesh_mirror_x;
  /** Of the armature, in the current mode. */
  int armature_mirror_x;
  /** The curve object has a bevel. */
  int curve_thickness;
  /** Copy of #wmXrToolsState::transform_size. */
  int transform_size;
  /** Grease pencil strokes are drawn on surfaces and not in space. */
  int stroke_on_surface;
  /** #eDrawType of the VR view. */
  int shading;
  int xray;
  int object_extras;
  int floor;
  /** #ToolSettings::transform_pivot_point. */
  int pivot;
  /** "Affect Only" of the tool settings, only in object mode. */
  int affect_origins;
  int affect_locations;
  int affect_parents;
  /** The active object, see #wm_xr_object_menu_state_update(). Rigid body: 1 active, 2 passive. */
  int is_armature;
  int rigid_body;
  int rigid_body_animated;
  int use_cloth;
  int use_collision;
  int use_soft_body;
  int physics_baked;
  int physics_outdated;
  /** Marking seams unwraps the mesh, #ToolSettings::edge_mode_live_unwrap. */
  int uv_live_unwrap;
  /** The color grid is shown on the UV map. */
  int uv_grid;
  /** Copies of the options in #wmXrToolsState. */
  int bisect_fill;
  int bisect_clear;
};

/** State of all VR UI panels. */
/** How the tip of a controller touches a window, see `wm_xr_ui_touch.cc`. */
struct wmXrUiTouch {
  /** Panel the tip is close to, only valid if #fac is not zero. */
  int panel_index;
  /** How much the cursor follows the tip (1) instead of the ray (0). */
  float fac;
  /** The tip reached the window. */
  bool is_touching;
};

/** Zooming a view inside a window with both hands on it, see `wm_xr_ui_touch.cc`. */
struct wmXrUiPinch {
  bool is_active;
  int panel;
  /** Controllers, the first one is the #wmXrUiPanel::press_path of the panel. */
  char path[2][64];
  /** Location of the hands in the view (#View2D space) at the start. */
  float start_view[2][2];
  /** From the first to the second hand at the start (window pixels). */
  float start_delta[2];
  rctf start_cur;
  /** #SpaceImage::zoom. */
  float start_zoom;
};

struct wmXrUiPanelState {
  wmXrUiPanel panels[XR_UI_PANELS_MAX];

  /** Virtual modifier keys (#wmEventModifierFlag) that apply to the next click or key only. */
  int modifier_once;
  /** Virtual modifier keys (#wmEventModifierFlag) that stay active until turned off. */
  int modifier_locked;

  /**
   * Controller that holds B/Y while the trigger uses the tools in the hands, empty if none. It
   * counts as Shift for them. Without using a tool it was a tap, which opens the context menu.
   */
  char context_hold_path[64];
  double context_hold_time;
  bool context_hold_used;

  /** Virtual keyboard, shown below the panel that edits text (or where it was opened). */
  wmXrUiSurface keyboard;
  /** Index of the panel the keyboard belongs to, -1 if hidden. */
  int keyboard_panel;
  /** The keyboard was opened with the toolbar button (and is not only shown for text editing). */
  bool keyboard_forced;
  bool keyboard_shift;
  /** The keyboard was hidden while editing a text object, it stays hidden until that ends. */
  bool keyboard_text_hidden;

  /** All panels are hidden (toggled with the wrist menu), widgets of the hands stay. */
  bool panels_hidden;

  /**
   * Temporary windows (preferences, render result, file browser, ...) that were already checked
   * for showing in VR automatically. Only compared, never dereferenced (may be closed).
   */
  const wmWindow *auto_seen[16];
  int auto_seen_len;
  /** Show the next temporary window, also if its parent is not shown in VR. */
  bool show_next_window;

  /** Editors opened from the "Windows" menu, by #wm_xr_editor_count() index, null if closed. */
  wmWindow *editors[XR_UI_EDITORS_MAX];

  /** Controller that drags something (asset, material, file, ...), empty if none. */
  char drag_path[64];
  /** Panel that gets the events of the drag, -1 for the scene (VR Tool View). */
  int drag_panel;

  /**
   * Window in which an eyedropper runs, null if none. It gets all events of the controller
   * #eyedropper_path, also while that points at the scene or another window: then the location to
   * pick from is #eyedropper_xy in #eyedropper_target.
   */
  wmWindow *eyedropper_win;
  char eyedropper_path[64];
  wmWindow *eyedropper_target;
  int eyedropper_xy[2];
  /** The trigger is held to pick. */
  bool eyedropper_is_pressed;
  /** The view of the VR Tool View follows the controller for the eyedropper. */
  bool eyedropper_in_scene;

  /** Windows of the floating bars, null if unused. They are closed once they are not shown. */
  wmWindow *bar_windows[XR_UI_BARS_MAX];
  wmXrUiDetach detach;

  /** Zooming with both hands. */
  wmXrUiPinch pinch;

  /** Reports, hints and values of running operators, see `wm_xr_message.cc`. */
  wmXrUiSurface message;
  /** Controller that was used last, the message is shown at that hand. */
  char message_path[64];

  /** Radial menu (#eXrUiRadialMenu), opened at the controller #radial_path. */
  wmXrUiSurface radial;
  int radial_menu;
  int radial_page;
  /** Controller that opened the radial menu, its ray selects while the button is held. */
  char radial_path[64];
  /**
   * Tools chosen in the radial menu go to the hand that opened it, not to the other one: when the
   * main menu of the working hand leads to them.
   */
  bool radial_tools_own_hand;
  /** The menu was opened by holding the radial button: releasing it selects the hovered item. */
  bool radial_held;
  /** The radial button is down (modal actions repeat the press every update). */
  bool radial_button_down;
  /** Time (seconds) the radial menu was opened, a short tap keeps it open for trigger clicks. */
  double radial_open_time;
  /**
   * Item chosen with the thumbstick of the opening controller (-1 if none): pushing the stick
   * towards an item selects it, letting the stick go back to the center activates it.
   */
  int radial_stick_button;

  /** Wrist menu on the left hand (undo, redo, save, hide windows). */
  wmXrUiSurface wrist;

  /** What was shown in the radial menu, to update it when a setting changes. */
  wmXrMenuState radial_menu_state;

  /** What the buttons of the left and right controller do, shown while looking at it. */
  wmXrUiSurface hints[2];
  /** Time (seconds) since when the viewer looks at the controller, 0 if not. */
  double hints_look_time[2];
  /** Turned off in the "View" menu. */
  bool hints_disabled;

  /** Diagnostics (runtime and controller types), shown above the panel #info_panel. */
  wmXrUiSurface info;
  int info_panel;
  /** Time (seconds) of the next update of the diagnostics text. */
  double info_update_time;

  /* Constants. */
  /** Blender orange (#E87D0D), for the pressed cursor, the grab frame and the ray. */
  static constexpr float accent_color[4] = {0.91f, 0.49f, 0.05f, 1.0f};
  /** Light Blender orange (#FFA028), for the hover cursor and buttons under the ray. */
  static constexpr float hover_color[4] = {1.0f, 0.63f, 0.16f, 1.0f};
  /** Ray color while pointing at VR-only widgets (toolbar, keyboard). */
  static constexpr float widget_color[4] = {0.95f, 0.95f, 0.95f, 1.0f};
  /** Ray color while pointing at a handle (resize corner) or moving a panel. */
  static constexpr float handle_color[4] = {1.0f, 0.86f, 0.3f, 1.0f};
};

/** Entries of the UV menu, for meshes in edit mode. */
enum eXrUvAction {
  XR_UV_MARK_SEAM,
  XR_UV_CLEAR_SEAM,
  XR_UV_UNWRAP,
  XR_UV_SMART_PROJECT,
  XR_UV_PACK_ISLANDS,
  /** Marking and clearing seams unwraps right away. */
  XR_UV_LIVE_UNWRAP,
  /** Show a color grid on the UV map, without changing the materials. */
  XR_UV_GRID,
  /** Open the UV editor beside the user, the selection is the same there. */
  XR_UV_EDITOR,
};

/** Commands of VR-only buttons that are run with a context (see #WM_OT_xr_ui_command). */
enum eXrUiCommand {
  XR_UI_COMMAND_NONE = 0,
  XR_UI_COMMAND_UNDO,
  XR_UI_COMMAND_REDO,
  XR_UI_COMMAND_SAVE,
  /** Reset the navigation scale (was on A/X, now used for undo/redo). */
  XR_UI_COMMAND_NAV_RESET_SCALE,
  XR_UI_COMMAND_DELETE,
  XR_UI_COMMAND_DUPLICATE,
  /** Open the VR Tool View window (see `wm_xr_tool_window.cc`). */
  XR_UI_COMMAND_TOOL_WINDOW_OPEN,
  XR_UI_COMMAND_SELECT_MODE_VERT,
  XR_UI_COMMAND_SELECT_MODE_EDGE,
  XR_UI_COMMAND_SELECT_MODE_FACE,
  /** Leave VR: save the window layout and stop the session (`wm.xr_mode_switch`). */
  XR_UI_COMMAND_DESKTOP,
  /** Toggle "Align Rotation to Target" of the snap settings. */
  XR_UI_COMMAND_SNAP_ALIGN_ROTATION,
  /* Animation and camera, see `wm_xr_animation.cc`. */
  XR_UI_COMMAND_ANIM_PLAY,
  XR_UI_COMMAND_ANIM_START,
  XR_UI_COMMAND_ANIM_KEY_PREV,
  XR_UI_COMMAND_ANIM_KEY_NEXT,
  XR_UI_COMMAND_ANIM_KEY_INSERT,
  XR_UI_COMMAND_ANIM_KEY_DELETE,
  XR_UI_COMMAND_ANIM_AUTOKEY,
  /** Show or hide the timeline. */
  XR_UI_COMMAND_ANIM_TIMELINE,
  /** Show or hide the view through the scene camera. */
  XR_UI_COMMAND_CAMERA_VIEW,
  XR_UI_COMMAND_CAMERA_ADD_AT_VIEW,
  XR_UI_COMMAND_CAMERA_TO_VIEW,
  XR_UI_COMMAND_CAMERA_GO_TO,
  XR_UI_COMMAND_CAMERA_SET_ACTIVE,
  /** Open Blender's preferences. */
  XR_UI_COMMAND_PREFERENCES,
  /** Render an image and show it. */
  XR_UI_COMMAND_RENDER,
  /** Enter edit mode, or leave any other mode to object mode. */
  XR_UI_COMMAND_MODE_TOGGLE,
  /* Modifiers, material and view settings of the menus, see `wm_xr_menu_commands.cc`. */
  /** The next subdivision surface level: 1, 2, 3, off. */
  XR_UI_COMMAND_SUBDIVISION,
  /** Add the modifier, or show and hide it if there is one already. */
  XR_UI_COMMAND_MIRROR,
  XR_UI_COMMAND_BEVEL,
  XR_UI_COMMAND_SOLIDIFY,
  /** Switch between smooth and flat shading. */
  XR_UI_COMMAND_SHADE_SMOOTH,
  /** Open the Properties editor with the modifiers or the material of the active object. */
  XR_UI_COMMAND_MODIFIERS_EDIT,
  XR_UI_COMMAND_MATERIAL_EDIT,
  /** Proportional editing of the current mode. */
  XR_UI_COMMAND_PROPORTIONAL,
  XR_UI_COMMAND_PROPORTIONAL_CONNECTED,
  /** Mirror option of the edited mesh. */
  XR_UI_COMMAND_MESH_MIRROR_X,
  /** How the scene is drawn in VR. */
  XR_UI_COMMAND_VIEW_WIREFRAME,
  XR_UI_COMMAND_VIEW_SOLID,
  XR_UI_COMMAND_VIEW_MATERIAL,
  XR_UI_COMMAND_VIEW_RENDERED,
  XR_UI_COMMAND_VIEW_XRAY,
  XR_UI_COMMAND_VIEW_OBJECT_EXTRAS,
  XR_UI_COMMAND_VIEW_FLOOR,
  /** Activate a tool of the toolbar: the index into the VR tool list is added to this. */
  XR_UI_COMMAND_TOOL_SET_FIRST = 1000,
  /** Activate a brush: the index into the VR brush list is added to this. */
  XR_UI_COMMAND_BRUSH_SET_FIRST = 2000,
  /** Open or close an editor: the #wm_xr_editor_count() index is added to this. */
  XR_UI_COMMAND_EDITOR_FIRST = 3000,
  /** Run an operator of the menus: the #wm_xr_menu_operator_get() index is added to this. */
  XR_UI_COMMAND_OPERATOR_FIRST = 4000,

  /**
   * Commands from here on have fixed numbers that are also the IDs of their buttons in the menus
   * (see `wm_xr_ui_menu_item_exec`), unlike the ones above they are not limited by the IDs of the
   * menus. Every group of features has its own range, up to #XR_UI_COMMAND_SNAP_SET_FIRST.
   */
  XR_UI_COMMAND_DIRECT_FIRST = 5000,

  /* Objects, modes and grease pencil (5000 to 5499). */
  /** Add an object: the #wm_xr_add_item_get() index is added to this. */
  XR_UI_COMMAND_ADD_FIRST = 5000,
  /** Change the mode: the index into #rna_enum_object_mode_items is added to this. */
  XR_UI_COMMAND_MODE_SET_FIRST = 5300,
  /** Draw grease pencil strokes on surfaces, or in space. */
  XR_UI_COMMAND_STROKE_ON_SURFACE = 5400,
  /** Blender's menu to choose the active grease pencil layer, or to add one. */
  XR_UI_COMMAND_LAYER_MENU = 5401,

  /* Curves, bones, poses and motion paths (7000-7499), see `wm_xr_motion.cc`. */
  /** Turn the bevel of the curve object on or off. */
  XR_UI_COMMAND_CURVE_THICKNESS = 7000,
  /** Toggle #wmXrToolsState::transform_size. */
  XR_UI_COMMAND_TRANSFORM_SIZE,
  /** Toggle the X-axis mirror of the armature, in edit and pose mode. */
  XR_UI_COMMAND_ARMATURE_MIRROR_X,
  XR_UI_COMMAND_POSE_PASTE_FLIPPED,
  XR_UI_COMMAND_MOTION_PATH_CALCULATE,
  XR_UI_COMMAND_MOTION_PATH_UPDATE,
  XR_UI_COMMAND_MOTION_PATH_CLEAR,

  /* Pivot, "Affect Only", 3D cursor, parenting and physics (5500 to 5999), see
   * `wm_xr_object_commands.cc`. */
  XR_UI_COMMAND_AFFECT_ORIGINS = 5500,
  XR_UI_COMMAND_AFFECT_LOCATIONS,
  XR_UI_COMMAND_AFFECT_PARENTS,
  XR_UI_COMMAND_PIVOT_BOUNDS,
  XR_UI_COMMAND_PIVOT_CURSOR,
  XR_UI_COMMAND_PIVOT_INDIVIDUAL,
  XR_UI_COMMAND_PIVOT_MEDIAN,
  XR_UI_COMMAND_PIVOT_ACTIVE,
  /** Show or hide the 3D cursor in VR. */
  XR_UI_COMMAND_CURSOR_SHOW,
  XR_UI_COMMAND_CURSOR_TO_HAND,
  XR_UI_COMMAND_CURSOR_TO_SELECTION,
  XR_UI_COMMAND_SELECTION_TO_CURSOR,
  /** The active object becomes the parent of the other selected ones. */
  XR_UI_COMMAND_PARENT_SET,
  XR_UI_COMMAND_PARENT_SET_WEIGHTS,
  XR_UI_COMMAND_PARENT_CLEAR,
  /** Add, change or remove (if it is on already). */
  XR_UI_COMMAND_RIGID_BODY_ACTIVE,
  XR_UI_COMMAND_RIGID_BODY_PASSIVE,
  XR_UI_COMMAND_RIGID_BODY_ANIMATED,
  XR_UI_COMMAND_PHYSICS_CLOTH,
  XR_UI_COMMAND_PHYSICS_COLLISION,
  XR_UI_COMMAND_PHYSICS_SOFT_BODY,
  /** The selected vertices hold the cloth. */
  XR_UI_COMMAND_PHYSICS_PIN,
  XR_UI_COMMAND_PHYSICS_BAKE,
  XR_UI_COMMAND_PHYSICS_BAKE_DELETE,
  /** The objects stay where the simulation moved them. */
  XR_UI_COMMAND_PHYSICS_APPLY,

  /** Floating bars: open, close and pin what #wm_xr_ui_bars_update() asked for. */
  XR_UI_COMMAND_BARS_UPDATE = 6500,
  /** Show or hide a ready-made bar: its #wm_xr_ui_bar_count() index is added to this. */
  XR_UI_COMMAND_BAR_FIRST = 6501,

  /* UV menu: 6000 and the #eXrUvAction. */
  XR_UI_COMMAND_UV_FIRST = 6000,
  XR_UI_COMMAND_UV_MARK_SEAM = 6000 + XR_UV_MARK_SEAM,
  XR_UI_COMMAND_UV_CLEAR_SEAM = 6000 + XR_UV_CLEAR_SEAM,
  XR_UI_COMMAND_UV_UNWRAP = 6000 + XR_UV_UNWRAP,
  XR_UI_COMMAND_UV_SMART_PROJECT = 6000 + XR_UV_SMART_PROJECT,
  XR_UI_COMMAND_UV_PACK_ISLANDS = 6000 + XR_UV_PACK_ISLANDS,
  XR_UI_COMMAND_UV_LIVE_UNWRAP = 6000 + XR_UV_LIVE_UNWRAP,
  XR_UI_COMMAND_UV_GRID = 6000 + XR_UV_GRID,
  XR_UI_COMMAND_UV_EDITOR = 6000 + XR_UV_EDITOR,
  XR_UI_COMMAND_UV_LAST = XR_UI_COMMAND_UV_EDITOR,
  /* Options of the bisect tool, see #wmXrToolsState::bisect_fill. */
  XR_UI_COMMAND_BISECT_FILL = 6020,
  XR_UI_COMMAND_BISECT_CLEAR = 6021,

  /**
   * Change the snap settings of the scene: the snap element (#eSnapMode) is added to this,
   * #SCE_SNAP_TO_NONE turns snapping off.
   */
  XR_UI_COMMAND_SNAP_SET_FIRST = 10000,
  /** Same, but add or remove the element (Shift-click on the desktop). */
  XR_UI_COMMAND_SNAP_EXTEND_FIRST = 20000,
};

/** Maximum number of queued commands of the VR UI, see #wmXrToolsState. */
#define XR_UI_COMMANDS_MAX 16

/**
 * Tool held in a hand, used with the trigger. Not used while the trigger is the mouse button of
 * the active Blender tool, see #wm_xr_tools_trigger_uses_blender().
 */
enum eXrHandTool {
  /** Select by pointing or touching (tap), move by dragging. */
  XR_HAND_TOOL_HAND = 0,
  /** Select everything inside a sphere at the tip while the trigger is held. */
  XR_HAND_TOOL_BRUSH,
  /** Chisel: loop cut at the edge it touches, the stick sets the number of cuts. */
  XR_HAND_TOOL_CHISEL,
  /** Puller: extrude the face it touches by pulling it out. */
  XR_HAND_TOOL_PULL,
  /** Plane: bevel the edge it touches, the distance moved sets the width. */
  XR_HAND_TOOL_PLANE,
  /** Stamp: inset the face it touches, the distance moved sets the thickness. */
  XR_HAND_TOOL_STAMP,
  /* Tools of `wm_xr_mesh_tools.cc`. */
  /** Slide the edges or the vertex it touches along the neighboring edges. */
  XR_HAND_TOOL_MESH_SLIDE = 6,
  /** Move the selection along its normals. */
  XR_HAND_TOOL_SHRINK_FATTEN = 7,
  /** The hand holds a plane that cuts the mesh. */
  XR_HAND_TOOL_BISECT = 8,
  /** Turning the wrist extrudes the selection in a circle around the tip. */
  XR_HAND_TOOL_SPIN = 9,
  /** Tear the mesh open at the vertex or edge it touches. */
  XR_HAND_TOOL_RIP = 10,
  /** Cut faces along a drawn path. */
  XR_HAND_TOOL_KNIFE = 11,
};
#define XR_HAND_TOOL_COUNT 12

/**
 * More tools for the hands, stored like #eXrHandTool: the trigger is held while the hand moves
 * through the air. A tap selects like the empty hand. See `wm_xr_motion.cc`.
 */
enum eXrMotionTool {
  /** Draw a new curve along the hand. */
  XR_MOTION_TOOL_DRAW = 100,
  /** Pulling sideways moves the time. */
  XR_MOTION_TOOL_SCRUB,
  /** Pulling sideways changes the pose between two keyframes. */
  XR_MOTION_TOOL_BREAKDOWN,
  XR_MOTION_TOOL_PUSH,
  XR_MOTION_TOOL_RELAX,
  XR_MOTION_TOOL_BLEND_NEIGHBOR,
};
#define XR_MOTION_TOOL_FIRST XR_MOTION_TOOL_DRAW
#define XR_MOTION_TOOL_LAST XR_MOTION_TOOL_BLEND_NEIGHBOR

/** What a controller points at or touches, the trigger selects or drags it. */
enum eXrHoverType {
  XR_HOVER_NONE = 0,
  XR_HOVER_OBJECT,
  XR_HOVER_VERT,
  XR_HOVER_EDGE,
  XR_HOVER_FACE,
  /** A transform handle of the selection, see #wmXrDirectHandles. */
  XR_HOVER_HANDLE,
  /** A bone in pose mode. */
  XR_HOVER_BONE,
  /** A point (or bone) of an object that is not a mesh in edit mode, see `wm_xr_points.hh`. */
  XR_HOVER_POINT,
  /** The 3D cursor, if it is shown in VR (#wmXrToolsState::show_cursor). */
  XR_HOVER_CURSOR,
};

/** Handles at the selection: for each axis an arrow (move), a ring (rotate) and a cube (scale). */
enum eXrHandleType {
  XR_HANDLE_MOVE = 0,
  XR_HANDLE_ROTATE = 1,
  XR_HANDLE_SCALE = 2,
};

#define XR_HOVER_POINTS_MAX 32

/** Hover state of a controller, recomputed on every update (only locations, no pointers). */
struct wmXrHover {
  /** #eXrHoverType. */
  int type;
  /** Found by touching with the tip of the controller (otherwise with the ray). */
  bool by_touch;
  /** Element is selected already. */
  bool is_selected;
  /** Handle: `type * 3 + axis` (#eXrHandleType). */
  int handle;
  /** Hit location (world space). */
  float location[3];
  /** Handle found with the ray: distance of the ray from it (world space). */
  float ray_miss;
  /** Outline for drawing (world space): a loop for faces and objects, a segment for edges. */
  float points[XR_HOVER_POINTS_MAX][3];
  int points_len;
  /** Draw the outline as separate segments (pairs of points) instead of a loop. */
  bool points_are_segments;
};

/** Transform handles at the selection. */
struct wmXrDirectHandles {
  bool visible;
  float center[3];
  /** Unit axes (global or local, see #wmXrToolsState::constraint_local). */
  float axes[3][3];
  /** Size in world units, grows with the distance to the viewer. */
  float size;
  /** Distances of the elements to #center, for each axis (`wm_xr_direct_handles_place()`). */
  float dist_move[3];
  float dist_scale[3];
  float radius_rotate[3];
};

/** Vibration of a controller as feedback, see #wm_xr_tools_haptic(). */
enum eXrHaptic {
  /** The controller points at or touches something else than before. */
  XR_HAPTIC_HOVER = 0,
  /** Something was grabbed. */
  XR_HAPTIC_GRAB,
  /** The grabbed geometry snapped. */
  XR_HAPTIC_SNAP,
};

/** State of the animation and camera menus, see `wm_xr_animation.cc`. */
struct wmXrAnimationState {
  /** Copies for the menus, updated by #wm_xr_animation_update(). */
  int frame;
  bool is_playing;
  bool use_autokey;
  /** The scene has a camera. */
  bool has_camera;
  /** The active object is a camera, but not the one of the scene. */
  bool can_set_camera;
  /** Windows opened from the menus, null if not open. May be closed at any time. */
  wmWindow *timeline_win;
  wmWindow *camera_win;
};

/** Settings of the VR tools (selection, transform), changed with the radial menu. */
struct wmXrToolsState {
  /**
   * The trigger uses the active tool of Blender's toolbar instead of the tools in the hands.
   * Turned on by choosing a toolbar tool, off by choosing a hand tool or changing the mode.
   */
  bool use_blender_tool;
  /**
   * The hand tools work in the current mode (objects, mesh editing, posing). In all other modes
   * (sculpting, painting, ...) the trigger always uses the active Blender tool.
   */
  bool hand_tools_supported;
  /** The next trigger press teleports, then the trigger uses the tool again. */
  bool teleport_next;
  /** The teleport of #teleport_next is running (trigger held). */
  bool teleport_running;
  /** Active toolbar tool in the mode #ctx_mode, to notice when another one is chosen. */
  char active_tool[64]; /* #MAX_NAME. */
  /** Workspace that #active_tool belongs to. Only compared, never dereferenced. */
  const void *active_tool_workspace;
  /** Axes the transform tool is constrained to (bit 0: X, bit 1: Y, bit 2: Z), 0 for none. */
  int constraint_axes;
  /** Constraint axes are the object's local axes instead of global ones. */
  bool constraint_local;
  /**
   * Edit mode: scaling and turning the selection also changes the radius and tilt of curves and
   * the size of bones. A single point or bone always does that.
   */
  bool transform_size;
  /**
   * Copies of the snap settings of the scene for the menu (#ToolSettings::snap_flag and
   * #ToolSettings::snap_mode), updated by #wm_xr_tools_update().
   */
  bool snap;
  bool snap_align_rotation;
  eSnapMode snap_mode;
  /** Geometry snapping of a running grab: the snapped source and target (world space). */
  bool snap_point_visible;
  /** What it snapped to: #SCE_SNAP_TO_POINT, #SCE_SNAP_TO_EDGE or #SCE_SNAP_TO_FACE. */
  eSnapMode snap_point_type;
  float snap_point_source[3];
  float snap_point_target[3];
  /** Proportional editing of a running grab: center and radius (world space). */
  bool proportional_visible;
  float proportional_center[3];
  float proportional_size;
  /**
   * Show the 3D cursor in VR, it can be grabbed then. Also set by the commands that use it. It is
   * always shown while it is the pivot, see #wm_xr_direct_cursor_is_shown().
   */
  bool show_cursor;
  /** B/Y was pressed while a grab or hand tool runs: it goes back to the start state. */
  bool gesture_cancel;
  /**
   * Grabbing with both hands and one let go: the hand (user path) that still holds continues
   * without selecting anything, or does nothing if the grab was cancelled. Empty if none.
   */
  char grab_continue_path[64];
  bool grab_continue_cancelled;
  /** It holds the 3D cursor. */
  bool grab_continue_cursor;
  /** Object mode of the context (#eContextObjectMode) at the last update, for the tool menu. */
  int ctx_mode;

  wmXrMenuState menu;

  /** Tool held by the left and right hand (#eXrHandTool or #eXrMotionTool). */
  int hand_tool[2];
  /** Running gestures of the tools of #eXrMotionTool, owned by the operator. */
  const wmXrMotion *motions[2];
  /**
   * Sculpt and paint modes: the left hand holds the brush and the right hand smooths (default: the
   * other way around).
   */
  bool brush_left_hand;
  /** Radius of the selection brush in real meters. */
  float brush_radius;
  /** Options of the bisect tool: close the cut, remove the right side of the plane. */
  bool bisect_fill;
  bool bisect_clear;
  /**
   * The mesh tools (`wm_xr_mesh_tools.hh`) that are in use by the left and right hand, for
   * drawing. Owned by #WM_OT_xr_hand_tool, null if none.
   */
  const XrMeshTool *mesh_tool[2];
  /** #eDrawType of the VR view before the UV grid was turned on, it needs solid shading. */
  int uv_grid_shading_prev;
  /** Values of the hand tool in use, shown at the hand. Empty if none. */
  char hand_tool_text[64];
  wmXrDirectHandles handles;
  /**
   * Commands from VR-only buttons (radial and wrist menu) that need a context, e.g. undo or adding
   * objects. They are queued while handling XR actions and run by #WM_OT_xr_ui_command.
   */
  int commands[XR_UI_COMMANDS_MAX];
  /** World space location for each command (e.g. where to add an object). */
  float command_locations[XR_UI_COMMANDS_MAX][3];
  int commands_len;
};

/**
 * The VR Tool View: a window with a 3D viewport whose view follows the controller ray, it receives
 * the mouse and key events for Blender's own tools (see `wm_xr_tool_window.cc`).
 */
/** What the thumbstick of the brush hand does, chosen when it is pushed (`wm_xr_brush.cc`). */
enum eXrBrushStick {
  XR_BRUSH_STICK_CENTER = 0,
  /** Pushed while pointing at the surface: size (up/down) or strength (left/right). */
  XR_BRUSH_STICK_SIZE,
  XR_BRUSH_STICK_STRENGTH,
  /** Pushed while pointing elsewhere: flies as usual. */
  XR_BRUSH_STICK_FLY,
};

/** Brushes in sculpt and paint modes, see `wm_xr_brush.cc`. */
struct wmXrBrushState {
  /** The active tool is a brush (updated by the tool window), and its name. */
  bool tool_is_brush;
  char name[64];
  /**
   * Strokes with the brush can be continued from another view, see
   * #wm_xr_brush_stroke_leaves_view.
   */
  bool can_continue_stroke;
  /**
   * The brush works in the air at the tip of the controller (grease pencil), not where the ray
   * hits something. Doesn't change during a stroke.
   */
  bool is_in_space;
  /** The brush draws strokes in space: show a dot of this color at the tip. */
  bool has_dot;
  float dot_color[4];

  /**
   * Trigger press that starts a stroke on the next update, after the view was moved to the
   * controller \a press_path (empty if none).
   */
  char press_path[64];
  int press_modifier;
  float press_pressure;
  double press_time;
  /** The trigger was let go already: only a single dab. */
  bool press_released;

  /** Controller that holds B/Y to invert the brush, empty if none. A tap opens the settings. */
  char invert_path[64];
  double invert_time;
  bool invert_used;

  /** #eXrBrushStick. */
  int stick;
  double stick_time;
  /** Show the strength in the brush circle until this time (seconds). */
  double strength_draw_until;
  float strength;

  /** Aim direction (world space) of the hand when the view was set, and where the view is. */
  float view_dir[3];
  float view_location[3];
  /** Where the hand holds the running stroke (world space). */
  bool has_point;
  float point[3];
};

/** Blender's gizmos of the active object, used with the empty hand (see `wm_xr_gizmos.cc`). */
struct wmXrGizmosState {
  /** The active object has gizmos: the view of the tool window follows a hand to find them. */
  bool is_active;
  /** Controller that the view follows. */
  char path[64];
  /** Updates since the view follows #path, without a break. */
  int updates;
  /** The ray of #path points at a gizmo, the trigger is for this gizmo. */
  bool is_hovered;
  /** The gizmo, only compared (for the vibration), never dereferenced. */
  const void *hover_target;
  /** Distance along the ray to the gizmo (world space). */
  float distance;
  /** The trigger was pressed on a gizmo and is still held, or the drag is just ending. */
  bool is_dragging;
  /** What the gizmo changes and the current value, empty if there is nothing to show. */
  char text[128];
};

struct wmXrToolWindowState {
  /** The window, null if not open. May be closed at any time. */
  wmWindow *win;
  /** An #XR_UI_COMMAND_TOOL_WINDOW_OPEN command is queued. */
  bool open_requested;
  /** Show the window as VR panel on the next update. */
  bool panel_requested;
  /** The panel was shown once for using the toolbar tools (it may be closed since). */
  bool panel_offered;
  /** A text object is in edit mode. */
  bool is_text_edit;
  /** The panel is only shown for typing into a text object. */
  bool panel_for_text;
  /** The panel is only shown for a menu that is open in the window. */
  bool panel_for_popup;
  /** Updates since the menu closed, the next one may open right away (sub-menus, dialogs). */
  int popup_closed_updates;

  /**
   * The view and cursor follow the controller: the trigger uses the Blender tools or #is_busy.
   * Otherwise the window is idle.
   */
  bool is_active;
  /** An operator runs in the window (or is about to), the hand tools have to wait. */
  bool is_busy;
  /** A menu is open in the window. */
  bool has_popup;
  /** The view was placed for using the idle window through its panel. */
  bool panel_view_synced;

  /**
   * Key or #RIGHTMOUSE to send as soon as the window is open and its view is at the controller
   * #pending_path, 0 if none. So shortcuts and the context menu work with every tool in the hand.
   */
  int pending_type;
  int pending_modifier;
  char pending_path[64];

  /** Controller that moves the cursor. */
  char pointer_path[64];
  /** Controller that drags something from a window over the scene, empty if none. */
  char drag_path[64];
  /** The view and cursor followed the drag, so it can be dropped. */
  bool drag_is_ready;
  /** Bounding box of a dragged object where it would be dropped (world space). */
  bool drag_has_box;
  float drag_box_mat[4][4];
  float drag_box_dimensions[3];
  /** Controller that holds a mouse button, empty if none. */
  char press_path[64];
  /** #LEFTMOUSE or #RIGHTMOUSE. */
  int press_type;
  /** Virtual modifier keys at the time of the press, used until the release. */
  int press_modifier;

  /** The view doesn't follow the controller (button held or modal operator running). */
  bool is_frozen;
  /** Updates to keep the view frozen after a click or key, until the started operator runs. */
  int hold_updates;
  /** Distance along the ray (world space) to what the ray pointed at when the view was set. */
  float depth;
  /** Aim pose (world space) of the current view. */
  float view_mat[4][4];
  /** Aim pose for which the last mouse move was sent. */
  float view_mat_sent[4][4];

  /** Last cursor position sent to the window (window pixel coordinates). */
  int cursor_xy[2];
  bool has_cursor;

  /** Where the tool acts in the scene (world space), for the overlays drawn in VR. */
  float overlay_location[3];
  /** Surface normal at #overlay_location, valid if #overlay_hit. */
  float overlay_normal[3];
  /** #overlay_location is on a surface (not just a point on the ray). */
  bool overlay_hit;

  /** The active tool is a brush of a paint mode: its circle is drawn in VR. */
  bool has_brush;
  /** Brush radius in world units, kept while the distance to the surface changes. */
  float brush_radius_world;
  /** Radius (world units) the brush acts with at #overlay_location, for its circle in VR. */
  float brush_radius_draw;
  /**
   * Brush that #brush_radius_world belongs to and the paint settings it was used with. Only
   * accessed after checking that they still exist (see #wm_xr_tool_window_brush_restore).
   */
  const void *brush_key;
  const void *brush_paint;
  /** Pixel diameter last set for the brush, a different size was set by the user. */
  int brush_size_sent;
  /**
   * Pixel diameter of the brush before VR adjusted it (the user's size), restored when the brush
   * is no longer used in VR. 0 if the size was not changed.
   */
  int brush_size_orig;

  wmXrBrushState brush;
  wmXrGizmosState gizmos;

  /** The view moved since the window was last redrawn. */
  bool redraw_pending;
};

/**
 * Controller gestures for running tools (see `wm_xr_gestures.cc`): undo/redo on A/X, axis
 * switching with the thumbstick, rotating with the wrist and scaling with both hands while a
 * transform runs in the VR Tool View.
 */
struct wmXrGesturesState {
  /** Controller that holds the undo/redo button, empty if none. */
  char undo_path[64];
  /** Time (seconds) the undo/redo button was pressed. */
  double undo_press_time;
  /** Time (seconds) of the next redo step while the button is held. */
  double redo_next_time;
  /** Redo was done while holding, so the release doesn't undo. */
  bool redo_done;

  /** A transform operator runs in the VR Tool View (updated every actions update). */
  bool transform_running;
  /** Any modal operator runs in the VR Tool View. */
  bool modal_running;
  /** Axis constraint chosen with the thumbstick (0..2: X..Z), -1 if none. */
  int axis_index;
  /** The thumbstick was pushed sideways (-1 or 1) and not let go yet, 0 if centered. */
  int axis_stick_dir;

  /** Rotating with the wrist: controller and its orientation when the rotation started. */
  bool wrist_active;
  char wrist_path[64];
  float wrist_quat_start[4];
  /** Angle and distance (region pixels) of the cursor around the rotation center at the start. */
  float wrist_cursor_angle;
  float wrist_cursor_radius;

  /** Scaling with both grips: S was sent, waiting for the transform to switch to resize. */
  bool scale_pending;
  /** The transform was switched to resize by the gesture (so its scale starts at 1). */
  bool scale_switched;
  int scale_pending_updates;
  /** Both grips are held while a transform runs. */
  bool scale_hands;
  /**
   * The hands scale the transform. Stays set after the grips are let go: the cursor stays where
   * the hands left it until the transform ends (or switches to another mode).
   */
  bool scale_active;
  /** Distance between the hands and scale value when the two-handed scaling started. */
  float scale_hands_dist;
  float scale_value_start;
  /** Direction (normalized) of the cursor from the center, in region pixels. */
  float scale_dir[2];
  /** Cursor (region pixels) set by the gesture, kept after the grips were let go. */
  float scale_cursor[2];
};

/** What a controller's aim ray points at, for the ray color and input handling. */
enum eXrUiRayTarget {
  XR_UI_RAY_TARGET_NONE = 0,
  /** Empty part of a mirrored window. */
  XR_UI_RAY_TARGET_WINDOW,
  /** Interactive button of a mirrored window (or the cursor snapped to one). */
  XR_UI_RAY_TARGET_WINDOW_BUTTON,
  /** VR-only widget (toolbar, keyboard). */
  XR_UI_RAY_TARGET_WIDGET,
  /** Resize handle of a panel. */
  XR_UI_RAY_TARGET_HANDLE,
};

/** \} */

struct wmXrSessionState {
  bool is_started;

  wmXrToolsState tools;
  wmXrToolWindowState tool_window;
  wmXrGesturesState gestures;
  /** Created when needed, see `wm_xr_ray_cast.cc`. */
  struct wmXrSceneCache *scene_cache;
  /** Created when needed, see `wm_xr_draw.cc`. */
  struct wmXrWindowRedraws *window_redraws;

  /** Last known viewer pose (centroid of eyes, in world space) stored for queries. */
  GHOST_XrPose viewer_pose;
  /** The last known view matrix, calculated from the above viewer pose. */
  float viewer_viewmat[4][4];
  /** The last known viewer matrix, without navigation applied. */
  float viewer_mat_base[4][4];
  float focal_len;

  wmXrViewfinderState viewfinder;
  wmXrUiPanelState ui_panel;
  wmXrAnimationState animation;

  /**
   * Copy of XrSessionSettings.base_pose_ data to detect changes that need
   * resetting to base pose.
   */
  char prev_base_pose_type; /* #eXRSessionBasePoseType. */
  Object *prev_base_pose_object;
  /** Copy of XrSessionSettings.flag created on the last draw call, stored to detect changes. */
  int prev_settings_flag;
  /** Copy of XrSessionSettings.view_scale, stored to detect changes. */
  float prev_view_scale_setting;
  /** Copy of wmXrDrawData.base_pose. */
  GHOST_XrPose prev_base_pose;
  /** Copy of wmXrDrawData.base_scale. */
  float prev_base_scale;
  /** Copy of GHOST_XrDrawViewInfo.local_pose. */
  GHOST_XrPose prev_local_pose;
  /** Copy of wmXrDrawData.eye_position_ofs. */
  float prev_eye_position_ofs[3];

  bool force_reset_to_base_pose;
  bool is_view_data_set;
  bool swap_hands;

  /** Current navigation transforms. */
  GHOST_XrPose nav_pose;
  float nav_scale;
  float viewer_scale;

  /**
   * Navigation transforms and viewer scale from the last action sync, used to calculate the
   * viewer/controller poses.
   */
  GHOST_XrPose nav_pose_last_actions_sync;
  float viewer_scale_last_actions_sync;
  bool is_navigation_dirty;

  /** Last known controller data. */
  ListBaseT<wmXrController> controllers;

  /**
   * The currently active action set that will be updated on calls to
   * #wm_xr_session_actions_update(). If NULL, all action sets will be treated as active and
   * updated.
   */
  struct wmXrActionSet *active_action_set;
  /** Name of the action set (if any) to activate before the next actions sync. */
  char active_action_set_next[64]; /* #MAX_NAME. */

  /** The current view vignette aperture, appears on movement. */
  float vignette_aperture;
  /** Timestamp of last vignette update, used for delta time calculation. */
  double vignette_last_update_time;
};

struct wmXrRuntimeData {
  /** An error happened in the running session, end it as soon as nothing uses this data. */
  bool is_failed;

  /** GHOST XR context. */
  GHOST_IXrContext *ghost_context;

  /** XR-specific Blender context. */
  bContext *b_context;

  /** Owning pointer to the XR offscreen area. Must be freed on XR session exit. */
  ScrArea *offscreen_area;

  /** Although this struct is internal, RNA gets a handle to this for state information queries. */
  wmXrSessionState session_state;
  wmXrSessionExitFn exit_fn;

  ListBaseT<XrActionMap> actionmaps;
  short actactionmap;
  short selactionmap;
};

struct wmXrViewportPair {
  struct wmXrViewportPair *next, *prev;
  struct GPUOffScreen *offscreen;
  struct GPUViewport *viewport;
};

struct wmXrSurfaceData {
  /** Off-screen buffers/viewports for each view. */
  ListBaseT<wmXrViewportPair> viewports;

  /** Dummy region type for controller draw callback. */
  struct ARegionType *controller_art;
  /** Controller draw callback handle. */
  void *controller_draw_handle;
};

struct wmXrDrawData {
  wmXrData *xr_data;
  wmXrSurfaceData *surface_data;

  /**
   * The pose (location + rotation) to which eye deltas will be applied to when drawing (world
   * space). With positional tracking enabled, it should be the same as the base pose, when
   * disabled it also contains a location delta from the moment the option was toggled.
   */
  GHOST_XrPose base_pose;
  /** Base scale (uniform, world space). */
  float base_scale;
  /**
   * Offset to _subtract_ from the OpenXR eye and viewer pose to get the wanted effective pose
   * (e.g. a pose exactly at the landmark position).
   */
  float eye_position_ofs[3]; /* Local/view space. */
};

struct wmXrController {
  struct wmXrController *next, *prev;
  /** OpenXR user path identifier. */
  char subaction_path[64]; /* #XR_MAX_USER_PATH_LENGTH. */

  /** Pose (in world space) that represents the user's hand when holding the controller. */
  bool grip_active;
  GHOST_XrPose grip_pose;
  float grip_mat[4][4];
  float grip_mat_base[4][4];
  /** Pose (in world space) that represents the controller's aiming source. */
  bool aim_active;
  GHOST_XrPose aim_pose;
  float aim_mat[4][4];
  float aim_mat_base[4][4];

  /** Controller model. */
  gpu::Batch *model;

  /** Whether the aim ray points at (or is used by) the VR UI, see #ui_ray_target. */
  bool ui_panel_hit;
  /** #eXrUiRayTarget. */
  int ui_ray_target;
  /** Index of the panel the ray points at (window, toolbar or resize handle), -1 if none. */
  int ui_panel_index;
  /** VR-only widget the ray points at, null if none. */
  wmXrUiSurface *ui_surface;
  /** Button of #ui_surface under the ray, -1 if none. */
  int ui_surface_button;
  /** VR-only widget on which this controller pressed a button, null if none. */
  wmXrUiSurface *ui_press_surface;
  /** Hit location on the window of #ui_panel_index (0..1 from the bottom left), smoothed. */
  float ui_panel_uv[2];
  /** Panel for which #ui_panel_uv holds the value of the previous update (for smoothing). */
  int ui_panel_uv_index;
  /** Scrolling direction while the scroll action is held (1: up, -1: down, 0: none). */
  int ui_panel_scroll_dir;
  /** Time (seconds) of the next repeated scroll step. */
  double ui_panel_scroll_next_time;
  /** Hit location in world space. */
  float ui_panel_hit_loc[3];

  /** Touching a window with the tip. */
  wmXrUiTouch ui_touch;
  /** The vibration for the touch was given. */
  bool ui_touch_felt;
  /** Center of the touched button (window pixels), to notice changes. */
  bool ui_touch_has_button;
  int ui_touch_button[2];
  double ui_touch_haptic_time;

  /**
   * Modal XR action that is running for this controller (e.g. navigation grab). While a gesture
   * runs, no other action of this controller starts, see #wm_xr_session_events_dispatch().
   */
  const wmXrAction *gesture_action;

  /** What the controller points at or touches. */
  wmXrHover hover;
  /** Identifies what #hover is, to notice changes. Only compared, never dereferenced. */
  const void *hover_target;
  /** Time (seconds) of the last vibration for a changed #hover_target. */
  double hover_haptic_time;
  /** Last aim pose (world space) that pointed into the scene and not at the VR UI. */
  float aim_mat_scene[4][4];
  bool has_aim_mat_scene;
  /** Tip of the controller (or of the tool it holds), world space. */
  float tip[3];
  /** Last value of the trigger (VR UI click action), 0 if unknown. */
  float trigger_value;
  /** Thumbstick (or trackpad) position, -1..1 (VR UI radial stick action). */
  float stick[2];
  /** The grip (VR UI grab action) is held. */
  bool grip_held;
};

struct wmXrAction {
  char *name;
  eXrActionType type;
  unsigned int count_subaction_paths;
  char **subaction_paths;
  /** States for each subaction path. */
  void *states;
  /** Previous states, stored to determine XR events. */
  void *states_prev;

  /** Input thresholds/regions for each subaction path. */
  float *float_thresholds;
  eXrAxisFlag *axis_flags;

  /** The currently active subaction path (if any) for modal actions. */
  const char *active_modal_path;

  /** Operator to be called on XR events. */
  struct wmOperatorType *ot;
  IDProperty *op_properties;

  /** Haptics. */
  char *haptic_name;
  int64_t haptic_duration;
  float haptic_frequency;
  float haptic_amplitude;

  /** Flags. */
  eXrOpFlag op_flag;
  eXrActionFlag action_flag;
  eXrHapticFlag haptic_flag;
};

struct wmXrHapticAction {
  struct wmXrHapticAction *next, *prev;
  wmXrAction *action;
  const char *subaction_path;
  int64_t time_start;
};

struct wmXrActionSet {
  char *name;

  /** XR pose actions that determine the controller grip/aim transforms. */
  wmXrAction *controller_grip_action;
  wmXrAction *controller_aim_action;

  /** Currently active modal actions. */
  ListBaseT<LinkData> active_modal_actions;
  /** Currently active haptic actions. */
  ListBaseT<wmXrHapticAction> active_haptic_actions;
};

/* `wm_xr.cc` */

wmXrRuntimeData *wm_xr_runtime_data_create();
void wm_xr_runtime_data_free(wmXrRuntimeData **runtime);

/* `wm_xr_session.cc` */

void wm_xr_session_data_free(wmXrSessionState *state);
wmWindow *wm_xr_session_root_window_or_fallback_get(const wmWindowManager *wm,
                                                    const wmXrRuntimeData *runtime_data);
void wm_xr_session_draw_data_update(wmXrSessionState *state,
                                    const XrSessionSettings *settings,
                                    const GHOST_XrDrawViewInfo *draw_view,
                                    wmXrDrawData *draw_data);
/**
 * Update information that is only stored for external state queries. E.g. for Python API to
 * request the current (as in, last known) viewer pose.
 * Controller data and action sets will be updated separately via wm_xr_session_actions_update().
 */
void wm_xr_session_state_update(const XrSessionSettings *settings,
                                const wmXrDrawData *draw_data,
                                const GHOST_XrDrawViewInfo *draw_view,
                                wmXrSessionState *state);
bool wm_xr_session_surface_offscreen_ensure(wmXrSurfaceData *surface_data,
                                            const GHOST_XrDrawViewInfo *draw_view);
GHOST_IContext *wm_xr_session_gpu_binding_context_create();
void wm_xr_session_gpu_binding_context_destroy(GHOST_IContext *context);

void wm_xr_session_actions_init(wmXrData *xr);
void wm_xr_session_actions_update(wmWindowManager *wm);
void wm_xr_session_controller_data_populate(const wmXrAction *grip_action,
                                            const wmXrAction *aim_action,
                                            wmXrData *xr);
void wm_xr_session_controller_data_clear(wmXrSessionState *state);

/* `wm_xr_draw.cc` */

void wm_xr_pose_to_mat(const GHOST_XrPose *pose, float r_mat[4][4]);
void wm_xr_pose_scale_to_mat(const GHOST_XrPose *pose, float scale, float r_mat[4][4]);
void wm_xr_pose_to_imat(const GHOST_XrPose *pose, float r_imat[4][4]);
void wm_xr_pose_scale_to_imat(const GHOST_XrPose *pose, float scale, float r_imat[4][4]);
/**
 * \brief Draw a viewport for a single eye.
 *
 * This is the main viewport drawing function for VR sessions. It's assigned to Ghost-XR as a
 * callback (see GHOST_XrDrawViewFunc()) and executed for each view (read: eye).
 */
void wm_xr_draw_view(const GHOST_XrDrawViewInfo *draw_view, void *customdata);
void wm_xr_draw_controllers(const bContext *C, ARegion *region, void *customdata);

/**
 * \brief Check if XR passthrough is enabled.
 *
 * Needed to add or not the passthrough composition layer.
 * It's assigned to Ghost-XR as a callback (see GHOST_XrPassthroughEnabledFunc()).
 */
bool wm_xr_passthrough_enabled(void *customdata);
/**
 * \brief Disable XR passthrough if not supported.
 *
 * In case passthrough is not supported by the XR runtime, force un-check the toggle in the GUI.
 * It's assigned to Ghost-XR as a callback (see GHOST_XrDisablePassthroughFunc()).
 */
void wm_xr_disable_passthrough(void *customdata);

/* `wm_xr_ui_surface.cc` */

/** Remove all buttons and set the size (pixels) and scale (base space units per pixel). */
/** Text height of button labels, in surface pixels. */
static constexpr float wm_xr_ui_surface_text_size = 20.0f;

void wm_xr_ui_surface_reset(wmXrUiSurface &surface, int width, int height, float px_size);
/** \return Index of the new button, -1 if the surface is full. */
int wm_xr_ui_surface_button_add(
    wmXrUiSurface &surface, int id, const rcti &rect, const char *label, int flag = 0);
/** Index of the button with \a id, -1 if none. */
int wm_xr_ui_surface_button_find_id(const wmXrUiSurface &surface, int id);
/** Change the flags of a button, tags the surface for redraw if they changed. */
void wm_xr_ui_surface_button_flag_set(wmXrUiSurface &surface, int index, int flag);
void wm_xr_ui_surface_hover_set(wmXrUiSurface &surface, int index);
void wm_xr_ui_surface_press_set(wmXrUiSurface &surface, int index);
/** Free GPU data, needs an active GPU context. */
void wm_xr_ui_surface_free(wmXrUiSurface &surface);
/**
 * Intersect a controller aim ray (base space) with the surface.
 * \param r_xy: Hit location in surface pixels.
 * \param r_dist: Distance along the ray.
 */
bool wm_xr_ui_surface_ray_hit(const wmXrUiSurface &surface,
                              const float aim_mat_base[4][4],
                              float r_xy[2],
                              float r_hit_base[3],
                              float *r_dist);
/** Place the labels of a radial surface (call after adding all buttons). */
void wm_xr_ui_surface_radial_layout(wmXrUiSurface &surface);
/** Index of the pressable button at \a xy (surface pixels), -1 if none. */
int wm_xr_ui_surface_button_at(const wmXrUiSurface &surface, const float xy[2]);
/** Redraw the off-screen texture if needed. Needs an active GPU context (not the XR one). */
void wm_xr_ui_surface_render(wmXrUiSurface &surface);
/** Draw the surface as quad in VR (inside the XR view drawing). */
void wm_xr_ui_surface_draw(const wmXrUiSurface &surface, const float nav_mat[4][4]);
/**
 * Drawing helper for custom surfaces such as radial menus: a filled ring sector in pixel space,
 * angles in degrees (counter-clockwise, 0 is the positive X axis).
 */
void wm_xr_ui_draw_ring_sector(float center_x,
                               float center_y,
                               float radius_inner,
                               float radius_outer,
                               float angle_start,
                               float angle_sweep,
                               const float color[4]);

/* `wm_xr_tools.cc` */

void wm_xr_tools_operatortypes_register();
/** Per update, before dispatching actions: mode and active tool, which decide what the trigger
 * does. */
void wm_xr_tools_update(bContext *C, wmXrSessionState *state);
/**
 * Whether the trigger is the mouse button of the active Blender tool in the VR Tool View: when a
 * toolbar tool was chosen, in modes without hand tools and while a Blender operator runs.
 */
bool wm_xr_tools_trigger_uses_blender(const wmXrSessionState *state);
/** Whether a controller grabs or uses a hand tool, the scene must not change otherwise then. */
bool wm_xr_tools_gesture_running(const wmXrSessionState *state);
/** Identifies the active undo step, only for comparing. */
const void *wm_xr_tools_undo_step_get(const bContext *C);
/** Short vibration of a controller. */
void wm_xr_tools_haptic(wmXrData *xr,
                        const wmXrSessionState *state,
                        const char *subaction_path,
                        eXrHaptic type);

/* `wm_xr_direct.cc` */

/** Tip of the controller: the end of the tool in the hand, a bit in front of the aim pose. */
void wm_xr_direct_tip_get(const wmXrController &controller, float scale, float r_tip[3]);
void wm_xr_direct_update(bContext *C, wmXrSessionState *state);
/** World units per real meter (the VR world can be scaled with two-handed navigation). */
float wm_xr_direct_scale(const wmWindowManager *wm, const wmXrSessionState *state);
void wm_xr_direct_draw(const bContext *C, wmXrSessionState *state);
void wm_xr_direct_free(wmXrSessionState *state);
/** Distance of the tip to the aim pose in meters. */
float wm_xr_direct_tool_length_get();
/**
 * The hand tools work in object mode, in the edit modes with points (all but text) and in pose
 * mode.
 */
bool wm_xr_direct_mode_supported(const bContext *C);
/** The objects in edit mode (all of the type of the active one), empty in other modes. */
Vector<Object *> wm_xr_direct_edit_objects(const bContext *C);
/** The puller extrudes in the current mode when the selection is dragged: curves and bones. */
bool wm_xr_direct_drag_extrudes(const bContext *C,
                                const wmXrSessionState *state,
                                const char *subaction_path);
/**
 * Closest points of the ray (\a origin, normalized \a dir) and the segment \a a, \a b.
 * \return Their distance, \a r_lambda is the distance along the ray.
 */
float wm_xr_ray_segment_dist(const float origin[3],
                             const float dir[3],
                             const float a[3],
                             const float b[3],
                             float *r_lambda);
/** Index of the hand (0: left, 1: right) of a controller sub-action path. */
int wm_xr_direct_hand_index(const char *subaction_path);
const char *wm_xr_direct_hand_tool_label(int tool);
/**
 * Whether the hand selects and drags instead of using a tool. On bones the modeling tools work
 * like the hand.
 */
/** Whether the 3D cursor is shown in VR and can be grabbed. */
bool wm_xr_direct_cursor_is_shown(const wmXrToolsState &tools);
bool wm_xr_direct_hand_is_empty(const wmXrSessionState *state, const char *subaction_path);
/**
 * Select what the controller points at or touches, before grabbing it. A selected element keeps
 * the selection, so that everything selected is grabbed together.
 * \param r_was_selected: It was selected already, the selection didn't change.
 * \return The hover type that was found.
 */
int wm_xr_direct_grab_select(bContext *C,
                             wmXrSessionState *state,
                             const char *subaction_path,
                             bool toggle,
                             bool *r_was_selected);
/**
 * The grab ended without moving: select only what the controller points at or touches, or with
 * \a toggle deselect it. \return True if the selection changed.
 */
bool wm_xr_direct_tap_select(bContext *C,
                             wmXrSessionState *state,
                             const char *subaction_path,
                             bool toggle);
void wm_xr_direct_operatortypes_register();

/* `wm_xr_object_commands.cc` */

/** Add what the menus show of the active object. */
void wm_xr_object_menu_state_update(const bContext *C, wmXrMenuState &menu);
/**
 * \param location: World space location of the menu, for "To Hand".
 * \return True if \a command was one of these commands.
 */
bool wm_xr_object_command_exec(
    bContext *C, wmOperator *op, wmXrSessionState *state, int command, const float location[3]);
bool wm_xr_object_command_keeps_menu(int command);

/* `wm_xr_affect.cc` */

/**
 * "Affect Only" of the tool settings for objects that are moved: "Origins" (the geometry stays in
 * place) and "Parents" (the children stay in place). "Locations" only concerns the new matrices.
 */
class XrAffectOnly {
  ed::object::XFormObjectData_Container *origins_ = nullptr;
  ed::object::XFormObjectSkipChild_Container *skip_children_ = nullptr;
  /** To go back exactly. */
  Vector<std::pair<Object *, float4x4>> parent_inverses_;

 public:
  XrAffectOnly() = default;
  XrAffectOnly(const XrAffectOnly &) = delete;
  XrAffectOnly &operator=(const XrAffectOnly &) = delete;
  ~XrAffectOnly();

  /** Whether the origin of \a ob can move on its own. */
  static bool can_move_origin(const Main *bmain, const Object *ob);

  /** Before \a objects are moved. Does nothing if the settings are off. */
  void begin(bContext *C, Span<Object *> objects);
  /** After the objects got new transforms. */
  void update(bContext *C);
  /** After the objects got their transforms from before #begin back. */
  void restore();
  bool is_used() const
  {
    return origins_ || skip_children_;
  }
  bool moves_origins() const
  {
    return origins_ != nullptr;
  }
};

/** What of "Affect Only" is on, e.g. "Affect Only: Origins", empty if nothing. */
std::string wm_xr_affect_only_text(const wmXrMenuState &menu);

/** While selected objects are grabbed: rigid bodies follow the hand during the simulation. */
void wm_xr_physics_grab_begin(const Scene *scene, Span<Object *> objects);
/** The simulation moves the rigid bodies again, from where they are. */
void wm_xr_physics_grab_end();
/**
 * A grab during the simulation was cancelled: the rigid body goes back to \a object_to_world, the
 * object gets its start transform \a channels back. Does nothing for other objects.
 */
void wm_xr_physics_grab_cancel(const Scene *scene,
                               Object *ob,
                               const float4x4 &object_to_world,
                               ObjectTfmProtectedChannels channels);
/**
 * The physics that depend on \a ob are simulated again.
 * \return True if there is a bake, which stays as it is and does not fit anymore.
 */
bool wm_xr_physics_caches_reset(Scene *scene, Object *ob);

/* `wm_xr_snap.cc` */

/** Objects to snap to, collected once at the start of a grab. */
struct wmXrSnapTargets;
/** Does \a mode have elements that #wm_xr_snap_targets_find() can find? */
bool wm_xr_snap_mode_is_geometry(eSnapMode mode);
/**
 * Collect the visible objects to snap to, following the target options of the snap settings. Left
 * out: \a exclude (moved objects, their children and instances move along) and the elements with
 * selected vertices of the meshes in edit mode (they move).
 * \param frozen: Objects whose origin moves while the geometry stays: they are targets as they are
 * now. Their children are left out.
 */
wmXrSnapTargets *wm_xr_snap_targets_create(bContext *C,
                                           wmXrSessionState *state,
                                           Span<const Object *> exclude,
                                           Span<const Object *> frozen = {});
void wm_xr_snap_targets_free(wmXrSnapTargets *targets);
/**
 * The pair of a moved point (\a sources, world space) and a point on the elements in \a mode that
 * are closest to each other within \a radius. Points (vertices, centers) are preferred over edges
 * and edges over faces.
 * \param r_normal: Normal (world space) of the target, zero if it has none.
 * \return What was found: #SCE_SNAP_TO_POINT, #SCE_SNAP_TO_EDGE, #SCE_SNAP_TO_FACE or
 * #SCE_SNAP_TO_NONE.
 */
eSnapMode wm_xr_snap_targets_find(bContext *C,
                                  wmXrSessionState *state,
                                  wmXrSnapTargets *targets,
                                  eSnapMode mode,
                                  Span<float3> sources,
                                  float radius,
                                  int *r_source,
                                  float r_target[3],
                                  float r_normal[3]);
/** Snap distance in world units (a few centimeters in real space). */
float wm_xr_snap_radius(const wmWindowManager *wm, const wmXrSessionState *state);

/**
 * Whether an action may start for this controller: the trigger drags what the hand points at,
 * uses the tool in the hand, the Blender tool or teleports. The grip always moves the user.
 */
bool wm_xr_tools_action_is_allowed(const wmXrSessionState *state,
                                   const wmXrAction *action,
                                   const wmXrController *controller);
/**
 * Choose the snap element \a mode like in the snap settings of the desktop: only it, or with
 * \a extend add or remove it. #SCE_SNAP_TO_NONE turns snapping off.
 */
void wm_xr_tools_snap_settings_change(eSnapMode mode,
                                      bool extend,
                                      bool &r_snap,
                                      eSnapMode &r_snap_mode);
/** Call \a fn with the 3D viewport of the VR Tool View as context (if it is open). */
void wm_xr_tools_tool_window_call(bContext *C, FunctionRef<void()> fn);
/** Queue a command of a VR-only button, \a location is in world space (may be null). */
void wm_xr_tools_command_add(wmXrSessionState *state, int command, const float location[3]);
/** Add an event to \a win that runs the queued commands (with a context), if needed. */
void wm_xr_tools_command_event_ensure(const wmWindowManager *wm,
                                      wmXrSessionState *state,
                                      wmWindow *win);

/* `wm_xr_draw.cc` */

/** When the windows and their 3D views were drawn. */
struct wmXrWindowRedraws;
void wm_xr_window_redraws_free(wmXrSessionState *state);

/* `wm_xr_ray_cast.cc` */

struct BMElem;
struct BMFace;
/** Lookup data of the scene for rays and touching, kept until the scene changes. */
struct wmXrSceneCache;
void wm_xr_scene_cache_free(wmXrSessionState *state);

/** What to do if the lookup data of a large mesh has to be built first, that takes a while. */
enum eXrLookup {
  /** Wait for it: something is picked. */
  XR_LOOKUP_EXACT,
  /** Build it in the background, until then the result may be out of date or nothing is found. */
  XR_LOOKUP_HOVER,
  /** Like #XR_LOOKUP_HOVER, but large meshes and scenes that changed are not looked up: they
   * change on every update, by a gesture of the other hand or an animation. */
  XR_LOOKUP_LIVE,
};

/** The trees that are cached on a mesh in object mode. */
enum eXrMeshTree {
  /** #Mesh::bvh_corner_tris(). */
  XR_MESH_TREE_RAY,
  /** #Mesh::bvh_verts(). */
  XR_MESH_TREE_VERTS,
  /** #Mesh::bvh_edges(). */
  XR_MESH_TREE_EDGES,
  /** #Mesh::bvh_tris(). */
  XR_MESH_TREE_TRIS,
};
/**
 * Whether a tree of an evaluated mesh can be used without a noticeable delay. If not, it is built
 * in the background and available a few updates later.
 */
bool wm_xr_scene_mesh_tree_ready(bContext *C,
                                 wmXrSessionState *state,
                                 const Mesh &mesh,
                                 eXrMeshTree type);
/** False if the scene has many objects and changed, it takes a while to look them up then. */
bool wm_xr_scene_objects_ready(bContext *C, wmXrSessionState *state);
/** Run \a fn in the background, after what was added before. It must own all data it uses. */
void wm_xr_scene_background_run(bContext *C, wmXrSessionState *state, std::function<void()> fn);

/**
 * Cast a ray (\a dir is normalized) on the visible objects and instances of the scene, including
 * the meshes in edit mode as they are drawn.
 * \param r_is_pending: It is not known yet what is hit (never for #XR_LOOKUP_EXACT).
 * \param r_dist, r_location, r_normal: The surface hit (world space), only valid if something was
 * hit.
 * \return The original object that was hit or null. For instances the object that creates them.
 */
const Object *wm_xr_scene_ray_cast(bContext *C,
                                   wmXrSessionState *state,
                                   const float origin[3],
                                   const float dir[3],
                                   bool only_selectable,
                                   eXrLookup lookup_type,
                                   bool *r_is_pending,
                                   float *r_dist,
                                   float r_location[3],
                                   float r_normal[3]);
/**
 * The vertex, edge or face (\a elem_type) of a mesh in edit mode closest to \a co, within
 * \a radius (world space). \return Null if there is none.
 */
BMElem *wm_xr_scene_edit_mesh_nearest(bContext *C,
                                      wmXrSessionState *state,
                                      Object *obedit,
                                      char elem_type,
                                      const float co[3],
                                      float radius,
                                      eXrLookup lookup_type,
                                      float r_location[3]);
/** The first face of a mesh in edit mode along a ray (\a dir is normalized), null if none. */
BMFace *wm_xr_scene_edit_mesh_ray_cast(bContext *C,
                                       wmXrSessionState *state,
                                       Object *obedit,
                                       const float origin[3],
                                       const float dir[3],
                                       eXrLookup lookup_type,
                                       float r_location[3]);
/**
 * Median of the selected vertices of a mesh in edit mode (world space) and their extent along
 * \a axes, only set if there are any.
 * \return The number of selected vertices.
 */
int wm_xr_scene_edit_mesh_selection_center(bContext *C,
                                           wmXrSessionState *state,
                                           Object *obedit,
                                           const float axes[3][3],
                                           float r_center[3],
                                           float r_extent_min[3],
                                           float r_extent_max[3]);
/** Visible objects whose world space bounding box is within \a radius of \a co. */
void wm_xr_scene_objects_near(bContext *C,
                              wmXrSessionState *state,
                              const float co[3],
                              float radius,
                              FunctionRef<void(Object *ob)> fn);

/**
 * An object without a surface (camera, light, empty, armature, curve, ...) that is pointed at: its
 * lines are close to the ray.
 * \param radius: World space, it also grows with the distance.
 * \param dist_max: Distance of the surface the ray hits, #FLT_MAX if none. Objects behind it are
 * not found, unless they are drawn in front.
 */
Object *wm_xr_scene_helper_ray_cast(bContext *C,
                                    wmXrSessionState *state,
                                    const float origin[3],
                                    const float dir[3],
                                    float radius,
                                    float dist_max,
                                    float r_location[3]);
/** The closest object without a surface within \a radius of \a co, null if none. */
Object *wm_xr_scene_helper_nearest(bContext *C,
                                   wmXrSessionState *state,
                                   const float co[3],
                                   float radius);
/** The lines (world space) of an object without surface. */
void wm_xr_scene_helper_lines_foreach(bContext *C,
                                      wmXrSessionState *state,
                                      const Object *ob,
                                      FunctionRef<void(const float3 &a, const float3 &b)> fn);
/**
 * All instances with a surface that overlap \a bounds (world space).
 * \param fn: The meshes are only valid until the scene is evaluated again. \a ob is the instanced
 * object, or the instancer itself for instanced geometry.
 */
void wm_xr_scene_instances_foreach(bContext *C,
                                   wmXrSessionState *state,
                                   const Bounds<float3> &bounds,
                                   FunctionRef<void(const Object *instancer,
                                                    const Object *ob,
                                                    const Mesh &mesh,
                                                    const float4x4 &object_to_world)> fn);

/* `wm_xr_ui_panel.cc` */

void wm_xr_ui_panel_operatortypes_register();
void wm_xr_ui_panel_free(wmXrSessionState *state);
/** Update which controllers point at the panel and move the window's cursor accordingly. */
void wm_xr_ui_panel_actions_update(wmWindowManager *wm, wmXrSessionState *state);
/**
 * Handle an event of the panel's own XR actions (click, grab, scroll), which are processed
 * directly instead of running their operators. Returns false if \a action is not one of them.
 * \param is_repeat: \a val is #KM_PRESS because the button is still held (modal actions report
 * a press on every update), not because it was just pressed.
 */
bool wm_xr_ui_panel_action_handle(const wmWindowManager *wm,
                                  wmXrSessionState *state,
                                  const wmXrAction *action,
                                  const char *subaction_path,
                                  short val,
                                  bool is_repeat);
/**
 * Whether the controller is currently used for the panel. Other actions of this controller are
 * not started then, so e.g. the trigger does not teleport while clicking a button.
 */
bool wm_xr_ui_panel_controller_is_captured(const wmXrSessionState *state,
                                           const char *subaction_path);
void wm_xr_ui_panel_draw(const wmXrSessionState *state);
/** One-shot modifier keys are used up, e.g. by a click, key press or grab. */
void wm_xr_ui_panel_modifier_once_clear(wmXrUiPanelState &ui);
/**
 * Modifier keys (#wmEventModifierFlag) for the tools in the hands: the virtual ones, and Shift
 * while B/Y is held.
 */
int wm_xr_ui_panel_modifier_for_hands(const wmXrUiPanelState &ui);
/** A modal operator (moving nodes, box select, ...) runs in the window. */
bool wm_xr_ui_panel_window_modal_running(const wmWindow *win);
/** Size of a pixel of the VR-only widgets of a panel, in base space units. */
float wm_xr_ui_panel_px_size_get(const wmXrUiPanel &panel);
/** Stop showing a window as VR panel. */
void wm_xr_ui_panel_window_hide(const wmWindowManager *wm, wmXrSessionState *state, wmWindow *win);
/** Show the temporary window that opens next, e.g. the file browser of an operator. */
void wm_xr_ui_panel_next_window_show(const wmWindowManager *wm, wmXrSessionState *state);
/** Show a window as VR panel if not shown already. \return The panel index, -1 if all are used. */
int wm_xr_ui_panel_window_show(wmXrSessionState *state, wmWindow *win, float ui_scale);
/** Orientation that faces \a target from \a location (Z towards the target, Y up). */
void wm_xr_ui_mat_facing(const float location[3],
                         const float target[3],
                         const float fallback_z[3],
                         float r_mat[4][4]);
/** Whether \a win (may be null) is shown as a panel. */
bool wm_xr_ui_panel_window_is_shown(const wmXrSessionState *state, const wmWindow *win);

/**
 * Tools of the toolbar offered in the VR "Tools" radial menu for an object mode
 * (#eContextObjectMode). \return The number of tools.
 */
int wm_xr_tools_toolbar_count(int ctx_mode);
/**
 * Tool \a index of the mode's list. \return Index into the list of all tools (used for the
 * #XR_UI_COMMAND_TOOL_SET_FIRST command), -1 if out of range.
 */
int wm_xr_tools_toolbar_get(int ctx_mode, int index, const char **r_idname, const char **r_label);

/* `wm_xr_ui_bars.cc` */

/** The ready-made bars. */
int wm_xr_ui_bar_count();
const char *wm_xr_ui_bar_label(int index);
bool wm_xr_ui_bar_is_shown(const wmWindowManager *wm, const wmXrUiPanelState &ui, int index);

bool wm_xr_ui_bar_window_is_bar(const wmWindow *win);
/** A panel pulled out of the Properties editor, not a ready-made bar. */
bool wm_xr_ui_bar_is_detached(const wmXrUiPanel &panel);
/** Shows always the same data-block, not the active one. */
bool wm_xr_ui_bar_is_pinned(const wmXrUiPanel &panel);
bool wm_xr_ui_bar_toolbar_is_visible(const wmXrUiPanel &panel);

/** Before the panels are placed. */
void wm_xr_ui_bars_update(wmWindowManager *wm, wmXrSessionState *state);
/** \return True if it was a command for the bars. */
bool wm_xr_ui_bars_command_exec(bContext *C,
                                wmOperator *op,
                                wmXrSessionState *state,
                                int command);
/** Close the windows of the bars that are not shown anymore. */
void wm_xr_ui_bars_close_hidden(bContext *C, wmXrSessionState *state);
void wm_xr_ui_bars_close(bContext *C, wmWindowManager *wm);

/**
 * Grabbed a window at \a hit_base (base space): if that is the header of a panel of the Properties
 * editor, the panel is pulled out instead of moving the window.
 */
bool wm_xr_ui_bar_detach_begin(wmXrUiPanelState &ui,
                               const wmXrController &controller,
                               const float hit_base[3]);
bool wm_xr_ui_bar_detach_uses(const wmXrUiPanelState &ui, const char *subaction_path);
void wm_xr_ui_bar_detach_end(wmXrUiPanelState &ui, const char *subaction_path);
/** Attach the bar to the other hand if that is close, or take it off. */
void wm_xr_ui_bar_released(wmXrSessionState *state,
                           wmXrUiPanel &panel,
                           const wmXrController &controller);

/** What the bar shows, for VR window layouts. */
std::string wm_xr_ui_bar_identifier_get(const wmXrUiPanel &panel);
/** Open the bar again. \return The index of its panel, -1 if that failed. */
int wm_xr_ui_bar_from_identifier(bContext *C,
                                 wmXrSessionState *state,
                                 ReportList *reports,
                                 const char *identifier,
                                 float ui_scale);
/**
 * Layouts store the place of the upper edge of a bar (like a new bar has it, before its height is
 * known): change the origin from the center to that or back.
 */
void wm_xr_ui_bar_origin_top(wmXrUiPanel &panel, bool use_top);

void WM_OT_xr_ui_bar(wmOperatorType *ot);

/* `wm_xr_ui_touch.cc` */

/**
 * Let the tip of the controller take over from the ray if it is close to the window.
 *
 * \param is_forced: The controller holds a button on this panel.
 * \param has_ray: The ray hits the plane of the panel at \a local.
 * \param local: Location on the panel in meters from its center.
 * \return True if there is a location at all.
 */
bool wm_xr_ui_touch_hit(const wmXrController &controller,
                        const wmXrUiPanel &panel,
                        int panel_index,
                        bool is_forced,
                        bool has_ray,
                        float local[3],
                        wmXrUiTouch *r_touch);
/** Vibrate when the tip reaches the window or another button. */
void wm_xr_ui_touch_feedback(wmWindowManager *wm,
                             const wmXrSessionState *state,
                             wmXrController &controller,
                             const wmXrUiPanel &panel,
                             const int xy[2]);
/** Move the location of a new menu in front of the window the controller is at. */
void wm_xr_ui_touch_menu_location(const wmXrUiPanelState &ui,
                                  const wmXrController &controller,
                                  float location[3]);
/** Node socket close to the cursor. \return The distance in pixels, #FLT_MAX if there is none. */
float wm_xr_ui_touch_socket_snap(const wmWindow *win, const int xy[2], int r_xy[2]);
/** Whether a press at \a xy can turn into zooming, because the other hand touches it too. */
bool wm_xr_ui_touch_pinch_is_possible(const wmXrSessionState *state,
                                      const wmXrController &controller,
                                      int panel_index,
                                      const int xy[2]);
/** The second hand pressed its trigger. \return True if both hands zoom from now on. */
bool wm_xr_ui_touch_pinch_begin(wmXrSessionState *state,
                                wmXrController &controller,
                                int panel_index);
bool wm_xr_ui_touch_pinch_uses(const wmXrUiPanelState &ui, const char *subaction_path);
void wm_xr_ui_touch_pinch_update(wmWindowManager *wm, wmXrSessionState *state);
void wm_xr_ui_touch_pinch_end(wmXrUiPanelState &ui);

/* `wm_xr_uv.cc` */

void wm_xr_uv_action(bContext *C, wmOperator *op, wmXrSessionState *state, eXrUvAction action);

/* `wm_xr_message.cc` */

/** Update the message: reports, and the hints and values of running operators. */
void wm_xr_message_update(const wmWindowManager *wm, wmXrSessionState *state);

/* `wm_xr_editors.cc` */

/** Number of editors in the "Windows" menu. */
int wm_xr_editor_count();
/** Name for the menu. */
const char *wm_xr_editor_label(int index);
/** Identifier of the editor type (#rna_Area_ui_type), to save it in VR window layouts. */
const char *wm_xr_editor_identifier(int index);
/** \return The index of the editor with this identifier, -1 if there is none. */
int wm_xr_editor_from_identifier(const char *identifier);
/** \return The index of the editor shown in the window \a win, -1 if it was not opened in VR. */
int wm_xr_editor_from_window(const wmXrUiPanelState &ui, const wmWindow *win);
/** The editor is shown in VR. */
bool wm_xr_editor_is_shown(const wmXrUiPanelState &ui, int index);
/** Forget editors whose window was closed. */
void wm_xr_editors_validate(const wmWindowManager *wm, wmXrUiPanelState &ui);
/** Open an editor in its own window (without showing it in VR). \return Null if it failed. */
wmWindow *wm_xr_editor_window_ensure(bContext *C, wmXrSessionState *state, int index);
/** Show the editor in VR, or close it if it is shown already. */
void wm_xr_editor_toggle(bContext *C, wmXrSessionState *state, int index);
/** Show the editor in VR if it isn't already. \return Its window, null if it failed. */
wmWindow *wm_xr_editor_show(bContext *C, wmXrSessionState *state, int index);
/** A window that shows a node, image or animation editor should frame its content once. */
bool wm_xr_editor_use_view_all(int index);
/** Physical size factor of the panel. */
float wm_xr_editor_panel_scale(int index);

/* `wm_xr_menu_commands.cc` */

/** Update #wmXrToolsState::menu. */
void wm_xr_menu_state_update(const bContext *C, wmXrSessionState *state);
/** Change the shading of the VR view, \a fn gets a pointer to #View3DShading (once or twice). */
void wm_xr_menu_shading_change(bContext *C, FunctionRef<void(PointerRNA &ptr)> fn);
/**
 * Operator \a index of the list \a type for the radial menu.
 * \return Index into the list of all operators (for #XR_UI_COMMAND_OPERATOR_FIRST), -1 if out of
 * range.
 */
int wm_xr_menu_operator_get(eXrMenuOperators type, int index, const char **r_label);
/** Run a command (#eXrUiCommand) of these menus. \return False if it is not one of them. */
bool wm_xr_menu_command_exec(bContext *C, wmOperator *op, wmXrSessionState *state, int command);
/** The radial menu stays open for the next change after this command. */
bool wm_xr_menu_command_keeps_menu(int command);

/* `wm_xr_add.cc` */

const char *wm_xr_add_group_label(eXrAddGroup group);
/** Pages of the submenu. */
int wm_xr_add_pages(eXrAddGroup group);
/**
 * Item \a index on a page of the submenu.
 * \return Index into the list of all items (for #XR_UI_COMMAND_ADD_FIRST), -1 if out of range.
 */
int wm_xr_add_item_get(eXrAddGroup group, int page, int index, const char **r_label);
/** Modes (#eObjectMode flags) that the object has besides object mode. */
int wm_xr_modes_get(const Object *ob);
/**
 * Item \a index of the menu for these modes, object mode is the first one.
 * \return Index for #XR_UI_COMMAND_MODE_SET_FIRST, -1 if out of range.
 */
int wm_xr_mode_item_get(int modes, int index, int *r_mode, const char **r_label);
/**
 * Run a command (#eXrUiCommand) of these menus. New objects are \a size large.
 * \return False if it is not one of them.
 */
bool wm_xr_add_command_exec(
    bContext *C, wmOperator *op, int command, const float location[3], float size);

/* `wm_xr_hints.cc` */

/** Labels, visibility and location of the button hints at the controllers. */
void wm_xr_hints_update(const wmWindowManager *wm, wmXrSessionState *state);

/* `wm_xr_motion.cc` */

/** Is \a tool (#wmXrToolsState::hand_tool) one of #eXrMotionTool? */
bool wm_xr_motion_tool_is(int tool);
/** The tool works in the current mode, otherwise the hand is empty. */
bool wm_xr_motion_tool_supported(const wmXrSessionState *state, int tool);
const char *wm_xr_motion_tool_label(int tool);
/** What the trigger does, for the button hints. */
const char *wm_xr_motion_tool_hint(int tool);

/** \param tip: Location of the tip of the controller. */
wmXrMotion *wm_xr_motion_begin(const bContext *C,
                               wmXrSessionState *state,
                               int tool,
                               const char *user_path,
                               const float3 &tip);
/** The hand moved. */
void wm_xr_motion_update(bContext *C,
                         wmXrSessionState *state,
                         wmXrMotion *motion,
                         const float3 &tip,
                         ReportList *reports);
/** The hand did not move far enough yet. */
bool wm_xr_motion_is_tap(const wmXrMotion *motion);
/**
 * The trigger was released after moving the hand.
 * \return True if the operator should add an undo step.
 */
bool wm_xr_motion_finish(bContext *C, wmXrMotion *motion);
/** Go back to the state before. */
void wm_xr_motion_cancel(bContext *C, wmXrMotion *motion);
/** \param state: May be null. */
void wm_xr_motion_free(bContext *C, wmXrSessionState *state, wmXrMotion *motion);

/** Value to show above the hand, null if there is none. */
const char *wm_xr_motion_label(const wmXrSessionState *state, int hand);
/** Run a command (#eXrUiCommand) for these tools. \return False if it is not one of them. */
bool wm_xr_motion_command_exec(bContext *C, wmOperator *op, wmXrSessionState *state, int command);
/** The radial menu stays open for the next change after this command. */
bool wm_xr_motion_command_keeps_menu(int command);

/** The line drawn so far (world space). */
Span<float3> wm_xr_motion_stroke(const wmXrSessionState *state, int hand);

/* `wm_xr_gizmos.cc` */

/** Whether the empty hand can use gizmos of the active object now. */
bool wm_xr_gizmos_poll(const bContext *C, const wmXrSessionState *state);
/** The empty hand that points closest to a gizmo, null if no hand can use them. */
wmXrController *wm_xr_gizmos_controller_find(wmXrSessionState *state, const wmGizmoMap *gzmap);
/**
 * Update whether the hand points at the gizmo that is highlighted in the tool window. If so, it
 * doesn't point at anything else (#wmXrController.hover).
 */
void wm_xr_gizmos_hover_update(bContext *C,
                               wmXrSessionState *state,
                               const ARegion *region,
                               wmGizmoMap *gzmap);
/** While a gizmo is dragged. */
void wm_xr_gizmos_drag_update(bContext *C, wmXrSessionState *state, wmGizmoMap *gzmap);
/** Gizmos appear some updates after the view follows the hand, until then the highlight has to be
 * updated even if the hand doesn't move. */
bool wm_xr_gizmos_needs_cursor_move(const wmXrSessionState *state);
/** The trigger of \a controller is for a gizmo, not for the hand tools. */
bool wm_xr_gizmos_blocks_hand(const wmXrSessionState *state, const wmXrController *controller);
/** Whether a press of the trigger drags a gizmo. */
bool wm_xr_gizmos_press_test(const wmXrSessionState *state,
                             const wmXrController &controller,
                             wmGizmoMap *gzmap);

/* `wm_xr_tool_window.cc` */

wmWindow *wm_xr_tool_window_get(const wmWindowManager *wm, wmXrSessionState *state);
/** A Blender tool that changes data (transform, stroke, ...) runs in the VR Tool View. */
bool wm_xr_tool_window_operator_running(const wmWindowManager *wm);
/**
 * Something dragged from a window in VR (asset, material, ...) is over the scene: the view follows
 * the controller \a subaction_path like for a Blender tool. An empty path ends it.
 */
void wm_xr_tool_window_drag_set(wmXrSessionState *state, const char *subaction_path);
/** Drop it where the ray points. \return False if the window was not ready yet. */
bool wm_xr_tool_window_drag_drop(wmXrSessionState *state);
/** Location in the window of what is dragged, false if its view doesn't follow the drag yet. */
bool wm_xr_tool_window_drag_cursor_get(const wmXrSessionState *state, int r_xy[2]);
void wm_xr_tool_window_open(bContext *C, wmXrSessionState *state);
/** Per actions update: view and cursor of the tool window follow the pointing controller. */
void wm_xr_tool_window_update(bContext *C, wmXrSessionState *state);
/**
 * The controller holds a button for the scene in the tool window (drags a gizmo, paints, uses a
 * tool of Blender). While a gizmo is dragged this is also true for the other one, both can cancel
 * it.
 */
bool wm_xr_tool_window_is_pressed_by(const wmXrSessionState *state,
                                     const wmXrController &controller);
/**
 * Mouse button of a controller whose ray points into the scene (not at the VR UI).
 * \return True if the tool window handled it.
 */
bool wm_xr_tool_window_mouse_button(wmXrSessionState *state,
                                    wmXrController &controller,
                                    int type,
                                    short val);
/**
 * Send a key press and release (shortcut) to the tool window at the cursor. If the window is idle
 * or not open yet, the key is sent once its view is at the right hand.
 */
bool wm_xr_tool_window_key_send(wmXrSessionState *state,
                                int type,
                                int modifier);
/** Mouse wheel step for the operator running in the tool window. \return True if sent. */
bool wm_xr_tool_window_wheel(wmXrSessionState *state, int direction);
/**
 * Whether a tool running in the scene moves the cursor of \a win. Pointing at its panel with the
 * other hand must not move it then.
 */
bool wm_xr_tool_window_cursor_is_locked(const wmXrSessionState *state,
                                        const wmWindow *win,
                                        const char *subaction_path);
/** Cursor of the tool window if \a win is the tool window, for keys of the virtual keyboard. */
bool wm_xr_tool_window_cursor_get(const wmXrSessionState *state,
                                  const wmWindow *win,
                                  int r_xy[2]);
/** Draw 3D overlays (gizmos, operator drawing) of the tool window in VR. */
void wm_xr_tool_window_draw(const bContext *C, const wmXrSessionState *state);

/* `wm_xr_animation.cc` */

/** Update the state shown in the animation and camera menus. */
void wm_xr_animation_update(const bContext *C, wmXrSessionState *state);
/** Run a command of the animation and camera menus. \return False if it is another command. */
bool wm_xr_animation_command_exec(bContext *C, wmOperator *op, int command);
/** Commands that are often repeated leave the radial menu open. */
bool wm_xr_animation_command_keeps_menu(int command);
/**
 * Add a camera that looks in the direction of the viewer and make it the scene camera.
 * \param location: World space, null for the head of the viewer.
 */
void wm_xr_animation_camera_add(bContext *C, wmOperator *op, const float location[3]);
/**
 * Open a new temporary window with a single editor. The context is not changed.
 * \param space_subtype: Mode of the editor if it has several (e.g. #SACTCONT_TIMELINE), or 0.
 */
wmWindow *wm_xr_window_open(
    bContext *C, const char *title, const int size[2], int space_type, int space_subtype);
/**
 * Name of the timeline or camera window \a win (may be null) in saved VR window layouts, null if
 * it is another window.
 */
const char *wm_xr_animation_window_identifier(const wmXrSessionState *state, const wmWindow *win);
/** Open the window with this name (without showing it in VR). \return Null if there is none. */
wmWindow *wm_xr_animation_window_from_identifier(bContext *C,
                                                 wmXrSessionState *state,
                                                 const char *identifier);

/* `wm_xr_brush.cc` */

/** The object is in sculpt, vertex, weight or texture paint mode: the hands hold brushes. */
bool wm_xr_brush_mode(const wmXrSessionState *state);
/** The mode is one of the grease pencil modes with brushes. */
bool wm_xr_brush_mode_is_grease_pencil(int ctx_mode);
/** Update which kind of brush is in the hand (\a brush of the active tool may be null). */
void wm_xr_brush_type_update(const bContext *C, wmXrSessionState *state, const Brush *brush);
/**
 * Place a brush that works in space at the tip of the controller, seen by the tool view from
 * behind the hand.
 * \param r_depth: Distance of the tip from the aim pose.
 */
void wm_xr_brush_space_target(wmXrSessionState *state,
                              const wmXrController &controller,
                              float *r_depth,
                              float r_location[3],
                              float r_normal[3],
                              float r_view_mat[4][4]);
/** Controller whose ray moves the cursor, null if the active tool is not a brush. */
const char *wm_xr_brush_pointer_path(const wmXrSessionState *state);
/**
 * Trigger and B/Y while pointing into the scene in brush modes.
 * \return True if the button was handled (a stroke starts with the next update of the window).
 */
bool wm_xr_brush_mouse_button(wmXrSessionState *state,
                              const wmXrController &controller,
                              int type,
                              short val);
/**
 * Take the press of \a controller waiting for the view. \return True if a stroke starts now.
 * \param r_released: The trigger was let go already, set if a press was waiting.
 */
bool wm_xr_brush_press_take(wmXrSessionState *state,
                            const wmXrController &controller,
                            bool *r_released);
/**
 * Find the surface the brush of \a controller acts on, by pointing or touching. When the hand
 * touches (or is slightly inside) the surface, \a r_depth is zero or negative.
 *
 * \param r_view_mat: Where to place the view of the tool window: on the ray, but never so close to
 * the surface that the brush doesn't fit into the view.
 * \param r_clip_start: Nothing in front of the hand may block the brush.
 * \return nullopt if the surface can't be determined, otherwise if it was hit.
 */
std::optional<bool> wm_xr_brush_ray_cast(bContext *C,
                                         const wmXrSessionState *state,
                                         const float aim_mat[4][4],
                                         float *r_depth,
                                         float r_location[3],
                                         float r_normal[3],
                                         float r_view_mat[4][4],
                                         float *r_clip_start);
/** Size and strength with the thumbstick. \return Factor to change the size by. */
float wm_xr_brush_stick_update(wmXrSessionState *state,
                               const wmXrController &controller,
                               Paint *paint,
                               Brush *brush);
/** Whether a stroke with the brush can be split into several ones without a visible difference. */
bool wm_xr_brush_can_continue_stroke(const Brush &brush, int ctx_mode);
/** While a stroke runs: whether the hand left the (frozen) view, so the stroke has to continue
 * from a new view. */
bool wm_xr_brush_stroke_leaves_view(const wmXrSessionState *state,
                                    const wmXrController &controller,
                                    const ARegion *region,
                                    const int xy[2]);
/** The thumbstick changes the brush instead of flying. */
bool wm_xr_brush_action_is_blocked(const wmXrSessionState *state,
                                   const wmXrAction *action,
                                   const wmXrController *controller);

/** Brushes offered in the radial menu for an object mode. \return The number of brushes. */
int wm_xr_brush_list_count(int ctx_mode);
/** \return Index into the list of all brushes (for #XR_UI_COMMAND_BRUSH_SET_FIRST), or -1. */
int wm_xr_brush_list_get(int ctx_mode, int index, const char **r_name);
/** Asset identifier in the essentials library. \return False if \a brush is out of range. */
bool wm_xr_brush_list_identifier(int brush, char *r_identifier, size_t identifier_maxncpy);

/* `wm_xr_gestures.cc` */

void wm_xr_gestures_operatortypes_register();
/**
 * Handle an event of the gesture XR actions (undo/redo), processed directly like the VR UI
 * actions. Also tracks the grip of each controller. Returns false if \a action was not consumed.
 */
bool wm_xr_gestures_action_handle(wmXrSessionState *state,
                                  const wmXrAction *action,
                                  const char *subaction_path,
                                  short val,
                                  bool is_repeat);
/** Actions that are not started while a gesture uses their input (fly, navigation grab). */
bool wm_xr_gestures_action_is_blocked(const wmXrSessionState *state, const wmXrAction *action);
/** Per actions update, before the tool window update: undo/redo repeat, axis switching. */
void wm_xr_gestures_update(const wmWindowManager *wm, wmXrSessionState *state);
/**
 * Cursor of the tool window set by a gesture (wrist rotation, two-handed scaling) instead of the
 * ray, while the view is frozen. \return True if \a r_xy (window pixels) was set.
 */
bool wm_xr_gestures_tool_window_cursor(wmXrSessionState *state,
                                       wmWindow *win,
                                       const ARegion *region,
                                       const wmXrController &pointer,
                                       int r_xy[2]);

/* `wm_xr_session.cc` */

/**
 * Interaction profile (controller type) currently used for \a subaction_path, empty if unknown.
 */
void wm_xr_session_interaction_profile_get(const wmXrData *xr,
                                           const char *subaction_path,
                                           char *r_profile,
                                           size_t r_profile_maxncpy);

/* `wm_xr_location_scouting.cc` */

bool wm_xr_viewfinder_operator_event_match_hand(bContext *C, const wmEvent *event);
void wm_xr_viewfinder_render_view(wmXrData *xr_data);
void wm_xr_viewfinder_draw(const bContext *C,
                           const XrSessionSettings *settings,
                           wmXrSessionState *state);

}  // namespace blender
