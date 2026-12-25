# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Things that only go wrong when several VR features are used together.

See README.md.
"""
import os
import bpy
import bmesh
import json
import os
import time
from mathutils import Vector, Quaternion

STEPS = []
T0 = time.time()
RES = {}
CTX = {}
INP = {"trigger": False, "grip": False, "context": False, "offset": (0.0, 0.0, 0.0)}

MENU_TELEPORT = 104
MENU_WINDOWS = 107
MENU_USE_HAND_TOOLS = 113
KEY_G, KEY_LOOPCUT = 300, 306
TOOL_FIRST = 400
COMMAND_DELETE = 5


def log(*args):
    print("CONTROLS", *args, flush=True)


def check(name, ok, info=""):
    RES[name] = bool(ok)
    log("CHECK", "%.0fs u%d" % (time.time() - T0, json.load(open(os.environ["XR_STATE_DIR"] + "/xr_state.json"))["updates"]), name, "OK" if ok else "FAIL", info, "" if ok else open(os.environ["XR_STATE_DIR"] + "/xr_state.json").read())


def inp(**kw):
    oneshot = {k: kw.pop(k) for k in ("menu", "snap") if k in kw}
    INP.update(kw)
    bpy.ops.wm.xr_debug_input(**INP, **oneshot)
    with open(os.environ["XR_STATE_DIR"] + "/xr_state.json") as f:
        return json.load(f)


def do(wait=0.7, **kw):
    STEPS.append((lambda: inp(**kw), wait))


def step(fn, wait=0.7):
    STEPS.append((fn, wait))


def expect(name, wait=0.05, **kw):
    """Compare the state with the expected values."""
    def fn():
        st = inp()
        check(name, all(st[k] == v for k, v in kw.items()), {k: st[k] for k in kw})
    STEPS.append((fn, wait))


def expect_fn(name, fn_check):
    def fn():
        st = inp()
        ok, info = fn_check(st)
        check(name, ok, info)
    STEPS.append((fn, 0.05))


def cube():
    return bpy.data.objects.get("Cube1")


def target():
    return CTX["loc"] + CTX["dir"] * 0.8


def scene(mode='OBJECT', selected=False, subdivide=0):
    def fn():
        if bpy.context.object and bpy.context.object.mode != 'OBJECT':
            bpy.ops.object.mode_set(mode='OBJECT')
        for ob in list(bpy.data.objects):
            bpy.data.objects.remove(ob)
        pose()
        bpy.ops.mesh.primitive_cube_add(size=0.25, location=target())
        ob = bpy.context.active_object
        ob.name = "Cube1"
        if subdivide:
            bpy.ops.object.mode_set(mode='EDIT')
            bpy.ops.mesh.subdivide(number_cuts=subdivide)
            bpy.ops.object.mode_set(mode='OBJECT')
        if mode != 'OBJECT':
            bpy.ops.object.mode_set(mode=mode)
        else:
            ob.select_set(selected)
        CTX["start"] = ob.location.copy()
        CTX["cos"] = [v.co.copy() for v in ob.data.vertices]
    return fn


def moved():
    return cube().location - CTX["start"]


def in_window(fn):
    def run():
        win = bpy.context.window_manager.windows[0]
        area = [a for a in win.screen.areas if a.type == 'VIEW_3D'][0]
        region = [r for r in area.regions if r.type == 'WINDOW'][0]
        with bpy.context.temp_override(window=win, area=area, region=region):
            fn()
    return run


def pose():
    xr = bpy.context.window_manager.xr_session_state
    CTX["loc"] = Vector(xr.controller_aim_location_get(bpy.context, 1))
    CTX["dir"] = Quaternion(xr.controller_aim_rotation_get(bpy.context, 1)) @ Vector((0, 0, -1))
    log("pose", CTX["loc"][:], CTX["dir"][:])


def remember(key, field):
    def fn():
        CTX[key] = inp()[field]
    STEPS.append((fn, 0.05))


# Without a scene camera, so the session starts at the origin. Only the start counts.
step(lambda: [bpy.data.objects.remove(ob) for ob in list(bpy.data.objects)], 1.0)
step(in_window(lambda: bpy.ops.wm.xr_session_toggle()), 6.0)
step(lambda: None, 0.05)
step(pose, 0.5)
do(menu=MENU_WINDOWS)  # Panels would be in the way of the ray.

SETUP = len(STEPS)


def part(name):
    """VR_PART=name starts with this part, to repeat only a failed one."""
    if os.environ.get("VR_PART") == name:
        del STEPS[SETUP:]



def left(**kw):
    bpy.ops.wm.xr_debug_brush(hand=0, **kw)


def left_at_panel():
    st = inp()
    z = Vector(st["panel_z"]).normalized()
    left(loc=Vector(st["panel_loc"]) + z * 0.5, dir=-z)


def right_from_side():
    """The panel is in front of the hand: work on the cube from a side where it isn't in the way."""
    st = inp()
    loc, z = Vector(st["panel_loc"]), Vector(st["panel_z"]).normalized()
    cen = cube().location
    best = None
    for d in ((1, 0, 0), (-1, 0, 0), (0, 1, 0), (0, -1, 0), (0, 0, 1), (0, 0, -1)):
        d = Vector(d)
        start = cen - d * 0.5
        t = (loc - start).dot(z) / d.dot(z) if abs(d.dot(z)) > 1e-3 else -1
        miss = 100.0 if t < 0 else (start + d * t - loc).length
        if best is None or miss > best[0]:
            best = (miss, start, d)
    log("side", best)
    bpy.ops.wm.xr_debug_brush(hand=1, loc=best[1], dir=best[2])


def left_away():
    left(loc=CTX["loc"] + Vector((-3, 0, 0)), dir=(-1, 0, 0))


def pick(fn):
    st = inp()
    CTX["keep"] = fn(st)


# --- Snapping on an edge must not vibrate all the time (PR 12 + 13).
def edge_target():
    scene()()
    CTX["right"] = CTX["dir"].cross(Vector((0, 0, 1))).normalized()
    me = bpy.data.meshes.new("Line")
    me.from_pydata([(-1, 0, 0), (1, 0, 0), (1, 0, -1), (-1, 0, -1)], [], [(0, 1, 2, 3)])
    ob = bpy.data.objects.new("Line", me)
    bpy.context.scene.collection.objects.link(ob)
    # The edge runs along the global X axis, just below the lower edge of the cube.
    ob.location = cube().location + Vector((0, -0.125, -0.145))
    CTX["start"] = cube().location.copy()
    ts = bpy.context.scene.tool_settings
    ts.use_snap = True
    ts.snap_elements = {'EDGE'}


SNAP_EDGE = 1 << 4

part("snap")
step(edge_target, 1.0)
do(offset=(0.0, 0.0, 0.03))
do(trigger=True, wait=1.0)
do(offset=(0.0, 0.0, 0.0))  # More than a tap, the grab starts here.
do(offset=(0.0, 0.0, -0.005), wait=1.0)
expect_fn("edge_snapped", lambda st: (st["snapped"] == 1 and st["snap_type"] == SNAP_EDGE, (st["snapped"], st["snap_type"])))
remember("haptic", "haptic")
for i in range(1, 9):
    do(offset=(0.004 * i, 0.0, -0.005))
expect_fn("edge_slide_quiet", lambda st: (st["snapped"] == 1 and st["haptic"][2] - CTX["haptic"][2] <= 1,
                                          (st["haptic"], CTX["haptic"], moved()[:])))
do(offset=(0.0, 0.0, 0.3), wait=1.0)
expect_fn("edge_released", lambda st: (st["snapped"] == 0, st["snapped"]))
do(offset=(0.0, 0.0, -0.005), wait=1.0)
expect_fn("edge_snap_again_vibrates", lambda st: (st["haptic"][2] > CTX["haptic"][2], st["haptic"]))
do(trigger=False)
do(offset=(0.0, 0.0, 0.0))
step(lambda: setattr(bpy.context.scene.tool_settings, "use_snap", False))

# --- Handles outside of the selection in edit mode, with the cached selection (PR 13 + 14).
def handles_state():
    bpy.ops.wm.xr_debug_action(idname="", user_path="/user/hand/right")
    return json.load(open(os.environ["XR_STATE_DIR"] + "/xr_handles.json"))


def edit_box(sx):
    def fn():
        ob = cube()
        me = bmesh.from_edit_mesh(ob.data)
        for v in me.verts:
            v.co.x = sx * (1 if v.co.x > 0 else -1)
            v.select = True
        me.select_flush(True)
        bmesh.update_edit_mesh(ob.data)
    return fn


def check_handles(name, half):
    def fn():
        s = handles_state()
        check(name, s["visible"] and s["scale"][0] > half - 1e-4 and
              (Vector(s["center"]) - cube().location).length < 1e-3, s)
    step(fn, 0.1)


part("handles")
step(scene('EDIT'), 1.0)
step(edit_box(0.15), 1.0)
check_handles("handles_edit_outside", 0.15)
step(edit_box(0.2), 1.0)
check_handles("handles_edit_follow_change", 0.2)
step(lambda: (cube().rotation_euler.__setitem__(2, 1.5707963)), 1.0)
step(lambda: check("handles_edit_rotated", handles_state()["scale"][1] > 0.2 - 1e-4, handles_state()), 0.1)

# --- The other hand resting on the panel must not stop the tool of the working hand.
part("panel")
step(scene(), 1.0)
do(menu=TOOL_FIRST, wait=3.0)
do(wait=3.0)
expect("tool_panel_shown", blender=1, panel=1)
step(right_from_side, 1.0)
step(left_at_panel, 1.0)
expect_fn("left_points_at_panel", lambda st: (st["left_ui"] != 0, st["left_ui"]))
expect_fn("right_free", lambda st: (st["ui"] == 0, st["ui"]))
do(trigger=True, wait=1.0)
expect_fn("press_reaches_scene", lambda st: (st["press"].endswith("right"), st["press"]))
do(trigger=False, wait=1.5)
expect_fn("tool_selects_with_other_hand_at_panel", lambda st: (cube().select_get(), ""))
do(menu=KEY_G, wait=2.0)
expect("move_runs", busy=1)
do(offset=(0.0, 0.0, 0.1), wait=1.0)
do(trigger=True)
do(trigger=False, wait=1.5)
expect_fn("move_follows_hand", lambda st: (0.05 < moved().z < 0.2 and abs(moved().x) < 0.05, moved()[:]))
step(left_away)
do(offset=(0.0, 0.0, 0.0), menu=MENU_USE_HAND_TOOLS)
do(menu=109)  # Close the panel.

# --- Sculpting: no panel by itself, B/Y opens the menu and the panel goes away with it (PR 11 + 12).
part("sculpt")
step(left_away)
step(scene('SCULPT', subdivide=10), 3.0)
do(wait=3.0)
expect("sculpt_active", uses=1, active=1, win=1)
expect("sculpt_no_panel", panel=0)
# A tap, in one step because the frame rate is low.
step(lambda: (bpy.ops.wm.xr_debug_brush(hand=1, button=2), bpy.ops.wm.xr_debug_brush(hand=1, button=-2)), 3.0)
expect("sculpt_menu", popup=1, panel=1)
do(offset=(5.0, 0.0, 0.0))
do(trigger=True)
do(trigger=False, wait=4.0)
do(wait=4.0)
do(wait=4.0)
expect("sculpt_menu_closed", popup=0, panel=0)
do(offset=(0.0, 0.0, 0.0), wait=1.5)
# Teleporting once also works from sculpt mode, and the trigger is the brush again afterwards.
do(menu=MENU_TELEPORT)
expect("sculpt_teleport_armed", teleport=1)
do(trigger=True)
expect_fn("sculpt_teleport_trigger", lambda st: (st["gesture"] == "teleport" and st["press"] == "", (st["gesture"], st["press"])))
do(trigger=False, wait=1.5)
expect("sculpt_teleport_done", teleport=0, uses=1)
step(lambda: bpy.ops.object.mode_set(mode='OBJECT'), 1.0)

def done():
    failed = [k for k, v in RES.items() if not v]
    log("SUMMARY", len(RES) - len(failed), "passed,", len(failed), "failed:", failed)
    bpy.ops.wm.quit_blender()


step(done)


# Updates of the XR session after each step that changes something. The frame rate in the container
# is low and varies, so count them instead of only waiting.
UPDATES = 5
WAIT = {"until": 0, "time": 0.0}


def driver():
    if WAIT["until"]:
        if inp()["updates"] < WAIT["until"] and time.time() < WAIT["time"] + 10.0:
            return 0.05
        WAIT["until"] = 0
    if not STEPS:
        return None
    fn, wait = STEPS.pop(0)
    try:
        fn()
        if wait > 0.1 and bpy.context.window_manager.xr_session_state:
            WAIT["until"] = inp()["updates"] + UPDATES * (3 if wait >= 1.0 else 1)
            WAIT["time"] = time.time()
            wait = min(wait, 0.3)
    except Exception as ex:
        import traceback
        traceback.print_exc()
        log("EXCEPTION", ex)
    return wait


bpy.ops.preferences.addon_enable(module="viewport_vr_preview")
bpy.app.timers.register(driver, first_interval=2.0)
