# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Overlays of the VR Tool View: the brush keeps its size in world units.

See README.md.
"""
import bpy
import bmesh
from mathutils import Vector, Quaternion

STATE = {"i": 0}
CTX = {}
RES = {}


def log(*args):
    print("OVL", *args, flush=True)


def check(name, ok, info=""):
    RES[name] = ok
    log("CHECK", name, "OK" if ok else "FAIL", info)


def tool_window():
    wm = bpy.context.window_manager
    for win in wm.windows:
        if win != wm.windows[0] and len(win.screen.areas) == 1 and win.screen.areas[0].type == 'VIEW_3D':
            return win
    return None


def brush_size():
    paint = bpy.context.scene.tool_settings.sculpt
    if paint.brush.use_unified_size:
        return paint.unified_paint_settings.size
    return paint.brush.size


def set_brush_size(value):
    paint = bpy.context.scene.tool_settings.sculpt
    if paint.brush.use_unified_size:
        paint.unified_paint_settings.size = value
    else:
        paint.brush.size = value


def place_wall(distance):
    ob = bpy.data.objects["Wall"]
    ob.location = CTX["loc"] + CTX["dir"] * distance
    ob.rotation_euler = CTX["dir"].to_track_quat('Z', 'Y').to_euler()


def s_start():
    win = bpy.context.window_manager.windows[0]
    area = [a for a in win.screen.areas if a.type == 'VIEW_3D'][0]
    region = [r for r in area.regions if r.type == 'WINDOW'][0]
    with bpy.context.temp_override(window=win, area=area, region=region):
        log("session", bpy.ops.wm.xr_session_toggle())
    return 6.0


def s_mode_blender():
    bpy.ops.wm.xr_debug_action(idname="", user_path="/user/hand/right", tool_mode=1)
    return 4.0


def s_hide_panel():
    # The panel of the tool window is placed in front of the viewer and would catch the ray.
    tw = tool_window()
    log("tool_window", tw is not None)
    with bpy.context.temp_override(window=tw):
        log("panel_toggle", bpy.ops.wm.xr_ui_panel_toggle())
    return 2.0


def s_scene():
    xr = bpy.context.window_manager.xr_session_state
    loc = Vector(xr.controller_aim_location_get(bpy.context, 1))
    rot = Quaternion(xr.controller_aim_rotation_get(bpy.context, 1))
    CTX["loc"] = loc
    CTX["dir"] = (rot @ Vector((0, 0, -1))).normalized()
    log("aim", loc[:], CTX["dir"][:], "tool_window", tool_window() is not None)
    for ob in list(bpy.data.objects):
        if ob.type == 'MESH':
            bpy.data.objects.remove(ob)
    me = bpy.data.meshes.new("Wall")
    bm = bmesh.new()
    bmesh.ops.create_grid(bm, x_segments=40, y_segments=40, size=1.5)
    bm.to_mesh(me)
    bm.free()
    ob = bpy.data.objects.new("Wall", me)
    bpy.context.scene.collection.objects.link(ob)
    bpy.context.view_layer.objects.active = ob
    ob.select_set(True)
    place_wall(1.0)
    return 2.0


def s_sculpt():
    bpy.ops.object.mode_set(mode='SCULPT')
    tw = tool_window()
    with bpy.context.temp_override(window=tw, area=tw.screen.areas[0]):
        bpy.ops.wm.tool_set_by_id(name="builtin_brush.Draw")
        if bpy.context.scene.tool_settings.sculpt.brush is None:
            log("brush_activate", bpy.ops.brush.asset_activate(
                asset_library_type='ESSENTIALS',
                relative_asset_identifier="brushes/essentials_brushes-mesh_sculpt.blend/Brush/Draw"))
    log("brush", bpy.context.scene.tool_settings.sculpt.brush)
    set_brush_size(80)
    return 3.0


def s_size_near():
    CTX["size_near"] = brush_size()
    log("size at 1 m", CTX["size_near"])
    log("SCREENSHOT brush")
    place_wall(2.0)
    return 3.0


def s_size_far():
    size_far = brush_size()
    log("size at 2 m", size_far)
    ratio = CTX["size_near"] / max(size_far, 1)
    check("brush_world_size", 1.7 < ratio < 2.3, "ratio %.2f" % ratio)
    set_brush_size(30)
    return 3.0


def s_user_size():
    log("size after user change at 2 m", brush_size())
    check("user_size_kept", brush_size() == 30, str(brush_size()))
    place_wall(1.0)
    return 3.0


def s_user_size_near():
    size = brush_size()
    check("user_size_world", 50 <= size <= 70, str(size))
    bpy.ops.object.mode_set(mode='OBJECT')
    bpy.data.objects["Wall"].select_set(False)
    tw = tool_window()
    with bpy.context.temp_override(window=tw, area=tw.screen.areas[0]):
        bpy.ops.wm.tool_set_by_id(name="builtin.select_box")
    return 2.0


def s_brush_restored():
    # Object mode: the brush is no longer used in VR, the size set by the user (30) is back.
    check("brush_size_restored", brush_size() == 30, str(brush_size()))
    return 1.0


def s_box_start():
    # B starts box select waiting for a press, then press and drag as the trigger would.
    tw = tool_window()
    region = [r for r in tw.screen.areas[0].regions if r.type == 'WINDOW'][0]
    x = region.x + region.width // 2
    y = region.y + region.height // 2
    tw.event_simulate('MOUSEMOVE', 'NOTHING', x=x, y=y)
    tw.event_simulate('B', 'PRESS', x=x, y=y)
    tw.event_simulate('B', 'RELEASE', x=x, y=y)
    CTX["box_xy"] = (x, y)
    return 1.0


def s_box_press():
    tw = tool_window()
    x, y = CTX["box_xy"]
    tw.event_simulate('LEFTMOUSE', 'PRESS', x=x, y=y)
    return 1.0


def s_box_drag():
    tw = tool_window()
    x, y = CTX["box_xy"]
    for i in range(1, 11):
        tw.event_simulate('MOUSEMOVE', 'NOTHING', x=x + 15 * i, y=y + 10 * i)
    CTX["box_end"] = (x + 150, y + 100)
    return 3.0


def s_box_shot():
    log("modal", [op.bl_idname for op in tool_window().modal_operators])
    log("SCREENSHOT box")
    return 4.0


def s_box_end():
    tw = tool_window()
    x, y = CTX["box_end"]
    tw.event_simulate('LEFTMOUSE', 'RELEASE', x=x, y=y)
    return 2.0


def s_done():
    log("RESULT", RES)
    bpy.ops.wm.quit_blender()
    return None


STEPS = [s_start, s_mode_blender, s_hide_panel, s_scene, s_sculpt, s_size_near, s_size_far, s_user_size,
         s_user_size_near, s_brush_restored, s_box_start, s_box_press, s_box_drag, s_box_shot, s_box_end, s_done]


def driver():
    fn = STEPS[STATE["i"]]
    STATE["i"] += 1
    log("step", fn.__name__)
    try:
        return fn()
    except Exception as ex:
        import traceback
        traceback.print_exc()
        log("ERROR", fn.__name__, ex)
        bpy.ops.wm.quit_blender()
        return None


bpy.ops.preferences.addon_enable(module="viewport_vr_preview")
bpy.app.timers.register(driver, first_interval=3.0)
