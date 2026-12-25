# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
One-button switch between VR and the desktop.

Desktop -> VR: start the VR session and show the windows of the last VR session (or a layout
template, see the add-on preferences) once the session runs.
VR -> desktop: save the windows shown in VR as the layout "Last Session" and stop the session.

Opening another file ends the session (it belongs to the closed file), it is started again with the
same windows.
"""

import bpy
from bpy.app.handlers import persistent
from bpy.app.translations import pgettext_iface as iface_
from bpy.props import EnumProperty
from bpy.types import (
    AddonPreferences,
    Operator,
)

# Name of the VR window layout that is saved when leaving VR and loaded on the next start.
LAST_SESSION_LAYOUT = "Last Session"

# Seconds to wait for the headset after starting the session before giving up on the layout.
START_TIMEOUT = 30.0
START_POLL_INTERVAL = 0.25

# Same identifiers as the "template" enum of `wm.xr_ui_layout_template`.
LAYOUT_TEMPLATES = (
    ('MODELING', "Modeling", "Modeling workspace to the right, the scene in front stays free"),
    ('SCULPTING', "Sculpting", "Sculpting workspace to the right, out of the way"),
    ('SHADING', "Shading", "Large Shading workspace to the right, Layout to the left"),
    ('ANIMATION', "Animation", "Animation workspace low in front, Layout to the left"),
    ('UV', "UV Editing", "UV Editing workspace to the right"),
)


def addon_prefs(context):
    addon = context.preferences.addons.get(__package__)
    return addon.preferences if addon else None


def layout_exists(name):
    from .gui import vr_ui_layout_names
    return name in vr_ui_layout_names()


def find_view3d(context):
    """A window with a 3D Viewport (preferring the context), needed to start or stop the session."""
    windows = [context.window] if context.window else []
    windows += [win for win in context.window_manager.windows if win != context.window]
    for win in windows:
        areas = list(win.screen.areas)
        # Prefer the area of the context, but only if it is part of this window: when run from a
        # VR menu, the context area can belong to another screen.
        if win == context.window and context.area in areas:
            areas.insert(0, context.area)
        for area in areas:
            if area.type != 'VIEW_3D':
                continue
            for region in area.regions:
                if region.type == 'WINDOW':
                    return win, area, region
    return None


def session_toggle(context):
    found = find_view3d(context)
    if not found:
        return False
    win, area, region = found
    with context.temp_override(window=win, area=area, region=region):
        return 'FINISHED' in bpy.ops.wm.xr_session_toggle()


def save_session_layout(context):
    # Saving needs a window, which the context lacks when this runs from a VR menu.
    found = find_view3d(context)
    win = context.window or (found[0] if found else None)
    if win is None:
        return
    try:
        with context.temp_override(window=win, screen=win.screen):
            bpy.ops.wm.xr_ui_layout_save(name=LAST_SESSION_LAYOUT)
    except RuntimeError:
        pass  # Session not ready (e.g. headset off), nothing to save.


def stop_session_deferred():
    # Not from the operator itself: it may run from a VR menu while the session processes events.
    context = bpy.context
    if bpy.types.XrSessionState.is_running(context):
        session_toggle(context)
    return None


class StartLayoutTimer:
    """Show the windows of the start layout once the session is ready (the headset may take a while)."""

    def __init__(self, window, start_windows):
        self.window = window
        self.start_windows = start_windows
        self.time_left = START_TIMEOUT

    def __call__(self):
        context = bpy.context
        if not bpy.types.XrSessionState.is_running(context):
            return None  # Stopped or failed to start.
        wm = context.window_manager
        win = self.window if self.window in wm.windows[:] else (wm.windows[0] if wm.windows else None)
        if win is None:
            return None
        try:
            with context.temp_override(window=win, screen=win.screen):
                self.show_windows()
        except RuntimeError:
            # Session not ready yet ("Start a VR session first").
            self.time_left -= START_POLL_INTERVAL
            return START_POLL_INTERVAL if self.time_left > 0.0 else None
        return None

    def show_windows(self):
        choice = self.start_windows
        if choice == 'NONE':
            return
        if choice in {'LAST', 'LAST_ONLY'} and layout_exists(LAST_SESSION_LAYOUT):
            bpy.ops.wm.xr_ui_layout_load(name=LAST_SESSION_LAYOUT)
        elif choice == 'LAST_ONLY':
            return
        elif choice in {item[0] for item in LAYOUT_TEMPLATES}:
            bpy.ops.wm.xr_ui_layout_template(template=choice)
        else:
            # 'WINDOW', or 'LAST' without a saved layout: the window the switch was used in.
            bpy.ops.wm.xr_ui_panel_toggle()
            if choice == 'LAST':
                # The first start: one bar, so there is something to discover. After that it is up to
                # the user, the bars are part of the layout.
                bpy.ops.wm.xr_ui_bar(type='TOOL', toggle=False)


# The session ran when loading of another file started.
restart_after_load = False


@persistent
def load_pre_handler(*_args):
    global restart_after_load
    context = bpy.context
    restart_after_load = bpy.types.XrSessionState.is_running(context)
    if restart_after_load:
        save_session_layout(context)


def restart_session_deferred():
    context = bpy.context
    # The session still exists when the file was loaded without its interface ("Load UI" off).
    if context.window_manager.xr_session_state is not None:
        return None
    if session_toggle(context):
        bpy.app.timers.register(
            StartLayoutTimer(None, 'LAST_ONLY'),
            first_interval=START_POLL_INTERVAL,
        )
    return None


@persistent
def load_post_handler(*_args):
    global restart_after_load
    if restart_after_load:
        restart_after_load = False
        # Not from the handler itself, the interface of the new file is not set up yet.
        bpy.app.timers.register(restart_session_deferred, first_interval=0.1)


class WM_OT_xr_mode_switch(Operator):
    bl_idname = "wm.xr_mode_switch"
    bl_label = "Switch VR / Desktop"
    bl_description = (
        "Start VR and show the windows of the last VR session (or a layout template), "
        "or save the windows shown in VR and go back to the desktop"
    )

    def execute(self, context):
        if bpy.types.XrSessionState.is_running(context):
            # Leaving VR: remember the windows for the next start.
            save_session_layout(context)
            bpy.app.timers.register(stop_session_deferred, first_interval=0.0)
            return {'FINISHED'}

        if context.window_manager.xr_session_state is not None:
            # Stopped, but OpenXR hasn't confirmed the end yet: a new session can't start before.
            self.report({'WARNING'}, "VR is still shutting down, try again in a moment")
            return {'CANCELLED'}

        if not session_toggle(context):
            self.report({'ERROR'}, "Could not start VR (needs a 3D Viewport and an OpenXR runtime)")
            return {'CANCELLED'}

        prefs = addon_prefs(context)
        start_windows = prefs.start_windows if prefs else 'LAST'
        if start_windows != 'NONE':
            bpy.app.timers.register(
                StartLayoutTimer(context.window, start_windows),
                first_interval=START_POLL_INTERVAL,
            )
        return {'FINISHED'}


class VRAddonPreferences(AddonPreferences):
    bl_idname = __package__

    start_windows: EnumProperty(
        name="Windows on VR Start",
        description="Windows shown in VR when switching to VR with the VR / Desktop button",
        items=(
            ('LAST', "Last Session", "The windows that were shown when leaving VR the last time "
             "(the window of the button on the first start)"),
            ('WINDOW', "This Window", "The window in which the button was pressed"),
            ('NONE', "None", "No windows, only the scene"),
            None,
            *LAYOUT_TEMPLATES,
        ),
        default='LAST',
    )

    def draw(self, _context):
        layout = self.layout
        layout.use_property_split = True
        layout.prop(self, "start_windows")


def draw_topbar_switch(self, context):
    # Only in the right part of the top bar, before the scene selector.
    if context.region.alignment != 'RIGHT':
        return
    is_running = bpy.types.XrSessionState.is_running(context)
    self.layout.operator(
        "wm.xr_mode_switch",
        text=iface_("Desktop") if is_running else iface_("VR"),
        translate=False,
        icon='WINDOW' if is_running else 'VIEW_CAMERA',
        depress=is_running,
    )


classes = (
    WM_OT_xr_mode_switch,
    VRAddonPreferences,
)


def register():
    for cls in classes:
        bpy.utils.register_class(cls)
    bpy.types.TOPBAR_HT_upper_bar.prepend(draw_topbar_switch)
    bpy.app.handlers.load_pre.append(load_pre_handler)
    bpy.app.handlers.load_post.append(load_post_handler)


def unregister():
    bpy.app.handlers.load_post.remove(load_post_handler)
    bpy.app.handlers.load_pre.remove(load_pre_handler)
    bpy.types.TOPBAR_HT_upper_bar.remove(draw_topbar_switch)
    for cls in reversed(classes):
        bpy.utils.unregister_class(cls)
