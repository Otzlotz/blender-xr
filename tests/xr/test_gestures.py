# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Gestures of the controllers (`wm_xr_gestures.cc`): stick axis, undo, wrist, two hands.
Needs the CPU for itself.

See README.md.
"""
import bpy
import math
import bmesh
from mathutils import Vector, Quaternion

STEPS = []
RES = {}
CTX = {}


def log(*args):
    print("GESTURES", *args, flush=True)


def check(name, ok, info=""):
    RES[name] = ok
    log("CHECK", name, "OK" if ok else "FAIL", info)


PERSIST = {"roll": 0.0, "left_offset": (0.0, 0.0, 0.0), "stick_on": False, "stick": (0.0, 0.0)}


def dbg(**kw):
    """Overrides roll, left_offset, stick_on, stick stay until changed; the rest is one-shot."""
    for k in PERSIST:
        if k in kw:
            PERSIST[k] = kw.pop(k)
    bpy.ops.wm.xr_debug_gesture(**PERSIST, **kw)


def step(fn, wait=0.4):
    STEPS.append((fn, wait))


def tool_window():
    wm = bpy.context.window_manager
    for win in wm.windows:
        if win != wm.windows[0] and len(win.screen.areas) == 1 and win.screen.areas[0].type == 'VIEW_3D':
            return win
    return None


def region_center():
    tw = tool_window()
    region = [r for r in tw.screen.areas[0].regions if r.type == 'WINDOW'][0]
    return tw, region.x + region.width // 2, region.y + region.height // 2


KEYS = {'G': 0x67, 'R': 0x72, 'E': 0x65, 'ESC': 0xda, 'RET': 0xdc}


def key(type_):
    """Key at the tool window's cursor (event_simulate would move the mouse to its location)."""
    dbg(key=KEYS[type_])


def cube():
    return bpy.data.objects.get("GestureCube")


# --- Steps -------------------------------------------------------------------------------------

def s_start():
    win = bpy.context.window_manager.windows[0]
    area = [a for a in win.screen.areas if a.type == 'VIEW_3D'][0]
    region = [r for r in area.regions if r.type == 'WINDOW'][0]
    with bpy.context.temp_override(window=win, area=area, region=region):
        log("session_toggle", bpy.ops.wm.xr_session_toggle())


def s_mode():
    dbg(tool_mode=1)


def s_panel():
    tw = tool_window()
    check("tool_window_open", tw is not None)
    with bpy.context.temp_override(window=tw):
        bpy.ops.wm.xr_ui_panel_toggle()


def s_cube():
    ctx = bpy.context
    xr = ctx.window_manager.xr_session_state
    loc = Vector(xr.controller_aim_location_get(ctx, 1))
    rot = Quaternion(xr.controller_aim_rotation_get(ctx, 1))
    direction = rot @ Vector((0, 0, -1))
    for ob in list(bpy.data.objects):
        if ob.type == 'MESH':
            bpy.data.objects.remove(ob)
    me = bpy.data.meshes.new("GestureCube")
    bm = bmesh.new()
    bmesh.ops.create_cube(bm, size=0.3)
    bm.to_mesh(me)
    bm.free()
    ob = bpy.data.objects.new("GestureCube", me)
    ctx.scene.collection.objects.link(ob)
    ob.location = loc + direction * 1.0
    for o in ctx.scene.objects:
        o.select_set(o == ob)
    ctx.view_layer.objects.active = ob
    CTX["grip"] = [Vector(xr.controller_grip_location_get(ctx, i)) for i in range(2)]
    log("grips", [g[:] for g in CTX["grip"]])


# Undo / redo -----------------------------------------------------------------------------------

def s_undo_setup():
    cube().location.x = 0.0
    bpy.ops.ed.undo_push(message="Gesture A")
    cube().location.x = 1.0
    bpy.ops.ed.undo_push(message="Gesture B")


def s_undo_tap():
    # Press and release in one go: the XR frame rate in the container is too low for a timed tap.
    dbg(undo=1)
    dbg(undo=0)


def s_undo_control():
    """Control: undo via the command queue of the radial menu (XR_UI_COMMAND_UNDO = 1)."""
    dbg(command=1)


def s_undo_control_check():
    ob = cube()
    log("undo_control x=", ob.location.x if ob else None)
    # Redo it again to get back to "Gesture B".
    dbg(command=2)


def s_undo_check():
    x = cube().location.x
    check("undo_tap", abs(x - 0.0) < 1e-4, "x=%.3f" % x)


def s_redo_hold_press():
    dbg(undo=1)


def s_redo_hold_release():
    dbg(undo=0)


def s_redo_check():
    x = cube().location.x
    check("redo_hold", abs(x - 1.0) < 1e-4, "x=%.3f" % x)
    # Back to the ray for the transform tests.
    CTX["start_loc"] = cube().location.copy()


def s_reset_cube():
    s_cube()


# Axis switching --------------------------------------------------------------------------------

def s_grab():
    key('G')


def s_axis_state():
    dbg()


def s_stick_right():
    dbg(stick_on=True, stick=(1.0, 0.0))


def s_stick_left():
    dbg(stick_on=True, stick=(-1.0, 0.0))


def s_stick_center():
    dbg(stick_on=True, stick=(0.0, 0.0))


def s_cancel():
    key('ESC')


# Rotation with the wrist ----------------------------------------------------------------------

def s_rotate():
    CTX["rot_before"] = cube().rotation_euler.copy()
    key('R')


def s_roll():
    dbg(roll=30.0)


def s_confirm():
    key('RET')


def s_rotate_check():
    dbg(roll=0.0)
    e = cube().rotation_euler
    q = e.to_quaternion()
    angle = math.degrees(q.angle)
    check("wrist_rotate", abs(angle - 30.0) < 3.0, "angle=%.2f euler=%s" % (angle, tuple(round(math.degrees(a), 2) for a in e)))


# Two-handed scaling ---------------------------------------------------------------------------

def s_scale_grab():
    CTX["scale_before"] = cube().scale.copy()
    key('G')


def s_grips_on():
    dbg(grips=1)


def s_hands_apart():
    left, right = CTX["grip"]
    offset = left - right  # Doubles the distance of the hands.
    dbg(grips=1, left_offset=offset[:])


def s_grips_off():
    left, right = CTX["grip"]
    offset = left - right
    dbg(grips=0, left_offset=offset[:])


def s_hands_back():
    dbg(grips=0, left_offset=(0.0, 0.0, 0.0))


def s_scale_check():
    s = cube().scale
    check("two_hand_scale", abs(s.x - 2.0) < 0.1 and abs(s.y - 2.0) < 0.1,
          "scale=%s" % (tuple(round(v, 3) for v in s),))


# Edit mode: extrude (a macro) and scale with both hands --------------------------------------

def s_edit_setup():
    s_cube()
    ob = cube()
    bpy.ops.object.mode_set(mode='EDIT')
    bm = bmesh.from_edit_mesh(ob.data)
    for f in bm.faces:
        f.select_set(False)
    # Face facing the viewer (most against the ray direction).
    xr = bpy.context.window_manager.xr_session_state
    rot = Quaternion(xr.controller_aim_rotation_get(bpy.context, 1))
    direction = rot @ Vector((0, 0, -1))
    face = min(bm.faces, key=lambda f: f.normal.dot(direction))
    face.select_set(True)
    bm.select_flush_mode()
    bmesh.update_edit_mesh(ob.data)
    CTX["face_area"] = face.calc_area()
    CTX["verts"] = len(bm.verts)


def s_extrude():
    key('E')


def s_extrude_check():
    ob = cube()
    bm = bmesh.from_edit_mesh(ob.data)
    sel = [f for f in bm.faces if f.select]
    area = sel[0].calc_area() if sel else 0.0
    ratio = area / CTX["face_area"]
    check("extrude_two_hand_scale", len(bm.verts) == CTX["verts"] + 4 and abs(ratio - 4.0) < 0.3,
          "verts=%d area_ratio=%.2f" % (len(bm.verts), ratio))
    bpy.ops.object.mode_set(mode='OBJECT')


def s_done():
    log("RESULT", RES)
    bpy.ops.wm.quit_blender()


step(s_start, 6.0)
step(s_mode, 3.0)
step(s_panel, 2.0)
step(s_cube, 1.0)
step(s_undo_setup, 0.5)
step(s_undo_control, 1.0)
step(s_undo_control_check, 1.0)
step(lambda: log("after control redo x=", cube().location.x), 0.3)
step(s_undo_tap, 1.5)
step(s_undo_check, 0.3)
step(s_redo_hold_press, 1.2)
step(s_redo_hold_release, 1.0)
step(s_redo_check, 0.3)
step(s_reset_cube, 1.5)
step(s_grab, 1.5)
step(s_axis_state, 0.6)
step(s_stick_right, 0.9)   # X
step(s_stick_center, 0.9)
step(s_stick_right, 0.9)   # Y
step(s_stick_center, 0.9)
step(s_stick_left, 0.9)    # X
step(s_stick_center, 0.9)
step(s_stick_left, 0.9)    # Z
step(s_stick_center, 0.9)
step(lambda: dbg(stick_on=False), 0.6)
step(s_cancel, 1.5)
step(s_axis_state, 0.6)
step(s_rotate, 1.5)
step(s_axis_state, 0.6)
step(s_roll, 1.8)
step(s_axis_state, 0.6)
step(s_confirm, 1.5)
step(s_rotate_check, 1.5)
step(s_scale_grab, 1.5)
step(s_grips_on, 1.8)
step(s_axis_state, 0.6)
step(s_hands_apart, 1.8)
step(s_grips_off, 1.2)
step(s_hands_back, 1.8)
step(s_axis_state, 0.6)
step(s_confirm, 1.5)
step(s_scale_check, 0.9)
step(s_edit_setup, 1.5)
step(s_extrude, 1.5)
step(s_grips_on, 1.8)
step(s_axis_state, 0.6)
step(s_hands_apart, 1.8)
step(s_grips_off, 1.2)
step(s_hands_back, 1.8)
step(s_axis_state, 0.6)
step(s_confirm, 1.5)
step(s_extrude_check, 0.9)
step(s_done, 1.0)


def driver():
    if not STEPS:
        return None
    fn, wait = STEPS.pop(0)
    log("step", fn.__name__)
    try:
        fn()
    except Exception as ex:
        import traceback
        traceback.print_exc()
        log("ERROR", fn.__name__, ex)
    return wait


bpy.ops.preferences.addon_enable(module="viewport_vr_preview")
bpy.app.timers.register(driver, first_interval=3.0)
