# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Window layout templates and the VR / Desktop switch.

See README.md.
"""
import bpy
import os

STATE = {"phase": 0}
SHOT = os.environ.get("SHOT_CMD", "")


def log(*args):
    print("WSTEST", *args, flush=True)


def shot(name):
    if SHOT:
        os.system(SHOT.format(name=name))
        log("screenshot", name)


def win0_override():
    win = bpy.context.window_manager.windows[0]
    return bpy.context.temp_override(window=win, screen=win.screen)


def state_log(label):
    wm = bpy.context.window_manager
    log(label,
        "running", bpy.types.XrSessionState.is_running(bpy.context),
        "windows", [w.workspace.name for w in wm.windows],
        "workspaces", sorted(ws.name for ws in bpy.data.workspaces))


def layout_file(name):
    return os.path.join(bpy.utils.user_resource('CONFIG', path="vr_layouts"), name + ".txt")


def driver():
    phase = STATE["phase"]
    STATE["phase"] += 1
    if phase == 0:
        # Rename a workspace, the Sculpting template has to append it again.
        bpy.data.workspaces["Sculpting"].name = "Sculpting Old"
        with win0_override():
            log("switch_to_vr", bpy.ops.wm.xr_mode_switch())
        return 10.0
    if phase == 1:
        state_log("after_start (this window expected in VR)")
        shot("1_start_this_window")
        with win0_override():
            log("template_shading", bpy.ops.wm.xr_ui_layout_template(template='SHADING'))
        return 4.0
    if phase == 2:
        state_log("after_shading")
        shot("2_template_shading")
        with win0_override():
            log("template_sculpting", bpy.ops.wm.xr_ui_layout_template(template='SCULPTING'))
        return 4.0
    if phase == 3:
        state_log("after_sculpting (Sculpting appended)")
        shot("3_template_sculpting")
        with win0_override():
            log("template_animation", bpy.ops.wm.xr_ui_layout_template(template='ANIMATION'))
        return 4.0
    if phase == 4:
        state_log("after_animation")
        shot("4_template_animation")
        with win0_override():
            log("switch_to_desktop", bpy.ops.wm.xr_mode_switch())
        return 4.0
    if phase == 5:
        state_log("after_desktop")
        path = layout_file("Last Session")
        log("last_session_file", os.path.exists(path))
        if os.path.exists(path):
            with open(path) as fh:
                lines = [line.split("\t")[:2] for line in fh.read().splitlines()]
            log("last_session_lines", lines)
            names = [l[1] for l in lines if l[0] == "panel"]
            log("CHECK no_tool_view_in_layout", "OK" if names and len(names) == len(set(names)) else "FAIL", names)
        STATE["windows"] = len(bpy.context.window_manager.windows)
        shot("5_desktop")
        return 6.0  # VR ends.
    if phase == 6:
        with win0_override():
            log("switch_to_vr_again", bpy.ops.wm.xr_mode_switch())
        return 10.0
    if phase == 7:
        state_log("after_restart (Animation + Layout expected from Last Session)")
        shot("6_restart_last_session")
        with win0_override():
            log("switch_to_desktop", bpy.ops.wm.xr_mode_switch())
        return 4.0
    state_log("done")
    n = len(bpy.context.window_manager.windows)
    log("CHECK no_extra_windows", "OK" if n == STATE["windows"] else "FAIL", (STATE["windows"], n))
    bpy.ops.wm.quit_blender()
    return None


bpy.ops.preferences.addon_enable(module="viewport_vr_preview")
bpy.app.timers.register(driver, first_interval=2.0)
