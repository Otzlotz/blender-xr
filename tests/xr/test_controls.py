# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
The control scheme without tool modes: which action a button starts.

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


# Hand: the trigger selects and drags, the grip moves the user. No Blender window needed.
step(scene(), 1.0)
expect("hand_default", uses=0, win=0, hover=1)
expect_fn("haptic_hover", lambda st: (st["haptic"][0] >= 1, st["haptic"]))
do(trigger=True)
expect("trigger_is_grab", gesture="transform_grab")
do(trigger=False)
expect_fn("trigger_selects", lambda st: (cube().select_get(), ""))
step(scene(), 1.0)  # Not selected: the ray would hit the Y handle otherwise.
remember("haptic", "haptic")
do(trigger=True)
expect("trigger_grabs", gesture="transform_grab")
do(offset=(0.03, 0.0, 0.0))  # More than a tap, starts here.
do(offset=(0.13, 0.0, 0.0))
do(trigger=False)
expect_fn("trigger_moved", lambda st: ((moved() - Vector((0.1, 0, 0))).length < 1e-3, moved()[:]))
expect_fn("haptic_grab", lambda st: (st["haptic"][1] == CTX["haptic"][1] + 1, st["haptic"]))
do(offset=(0.0, 0.0, 0.0))

# Snapping to increments vibrates.
step(scene(), 1.0)
do(snap=1, trigger=True)
do(offset=(0.0, 0.03, 0.0))
do(offset=(0.0, 0.0, 0.0))
remember("haptic", "haptic")
do(offset=(0.0, 0.0, 0.0))
expect_fn("haptic_snap_quiet", lambda st: (st["haptic"][2] == CTX["haptic"][2], st["haptic"]))
do(offset=(0.21, 0.0, 0.0))
expect_fn("haptic_snap", lambda st: (st["haptic"][2] > CTX["haptic"][2], st["haptic"]))
do(trigger=False)
do(snap=0, offset=(0.0, 0.0, 0.0))

# A shortcut with the hand: the operator runs right away, the trigger confirms it.
step(scene(selected=True), 1.0)
do(menu=KEY_G, wait=4.0)  # Opens the window.
expect("key_starts_operator", busy=1, uses=1, win=1, blender=0)
do(offset=(0.0, 0.0, 0.1), wait=1.0)
do(grip=True)
expect_fn("no_grab_while_operator", lambda st: (st["gesture"] != "transform_grab", st["gesture"]))
do(grip=False)
step(lambda: bpy.ops.wm.xr_debug_gesture(command=COMMAND_DELETE))
expect_fn("no_delete_while_operator", lambda st: (cube() is not None, ""))
do(trigger=True)
expect_fn("trigger_confirms", lambda st: (st["gesture"] != "hand_tool", st["gesture"]))
do(trigger=False, wait=1.5)
expect("hand_again_after_operator", busy=0, uses=0, blender=0)
expect_fn("operator_followed_hand", lambda st: (moved().z > 0.05, moved()[:]))
do(offset=(0.0, 0.0, 0.0))

# B cancels it.
step(scene(selected=True), 1.0)
do(menu=KEY_G, wait=1.5)
expect("key_again", busy=1)
do(offset=(0.0, 0.0, 0.1), wait=1.0)
do(context=True)
do(context=False, wait=1.5)
expect("b_cancels", busy=0, uses=0)
expect_fn("b_restores", lambda st: (moved().length < 1e-4, moved()[:]))
do(offset=(0.0, 0.0, 0.0))

part("menu")
step(scene(selected=True), 1.0)

# B opens the context menu with the hand, clicking next to it closes it without deselecting.
expect("no_panel_before_menu", panel=0)
do(context=True)
for _ in range(4):  # The driver shortens waits, a hold takes more than 0.5 s.
    do(wait=1.0)
do(context=False, wait=1.5)
expect("b_hold_no_menu", popup=0, panel=0)
step(lambda: (bpy.ops.wm.xr_debug_brush(button=2), bpy.ops.wm.xr_debug_brush(button=-2)), 1.5)
expect("b_context_menu", popup=1, panel=1, blender=0)
do(offset=(5.0, 0.0, 0.0))  # Next to the panel.
do(trigger=True)
expect_fn("click_outside_no_tool", lambda st: (st["gesture"] != "hand_tool", st["gesture"]))
do(trigger=False, wait=4.0)
do(wait=4.0)
do(wait=4.0)
expect("menu_closed_panel_hidden", popup=0, panel=0, uses=0)
expect_fn("still_selected", lambda st: (cube().select_get(), ""))
do(offset=(0.0, 0.0, 0.0))

# Toolbar tool: the trigger uses it, the grip still moves the user.
step(scene(), 1.0)
do(menu=TOOL_FIRST, wait=1.5)
expect("toolbar_tool", blender=1, uses=1, active=1, panel=1)
do(menu=MENU_WINDOWS)  # Hide the panel, it is in the way of the ray.
do(trigger=True)
expect_fn("trigger_is_blender_tool", lambda st: (st["gesture"] != "hand_tool", st["gesture"]))
do(trigger=False, wait=1.5)
expect_fn("blender_tool_selects", lambda st: (cube().select_get(), ""))
do(grip=True)
expect("grip_navigates_with_blender_tool", gesture="nav_grab")
remember("nav", "nav")
do(offset=(0.1, 0.0, 0.0))
do(grip=False)
expect_fn("grip_moved_with_blender_tool",
          lambda st: (moved().length < 1e-6 and abs(st["nav"][0] - CTX["nav"][0] + 0.1) < 1e-3,
                      (moved()[:], st["nav"])))
step(lambda: bpy.ops.wm.xr_navigation_reset())
do(offset=(0.0, 0.0, 0.0), menu=MENU_USE_HAND_TOOLS)
expect("back_to_hand", blender=0, uses=0)

# A tool chosen in a mirrored window is used as well, changing the mode goes back to the hand.
step(in_window(lambda: bpy.ops.wm.tool_set_by_id(name="builtin.rotate")), 1.0)
expect("tool_from_toolbar", blender=1, tool="builtin.rotate")
step(scene('EDIT'), 1.0)
expect("mode_change_resets", blender=0, uses=0, supported=1)

# Loop cut in edit mode with the hand: no grabbing of the same mesh meanwhile.
do(menu=KEY_LOOPCUT, wait=1.5)
expect("loopcut_runs", busy=1)
do(grip=True)
expect_fn("no_grab_while_loopcut", lambda st: (st["gesture"] != "transform_grab", st["gesture"]))
do(grip=False)
do(context=True)
do(context=False, wait=1.5)
expect("loopcut_cancelled", busy=0, uses=0)

# Sculpt mode: the trigger sculpts without switching anything, the grip navigates.
step(scene('SCULPT', subdivide=10), 2.0)
expect("sculpt_uses_blender", supported=0, uses=1, active=1, blender=0)
do(trigger=True)
do(offset=(0.02, 0.0, 0.02))
do(offset=(0.04, 0.0, 0.0))
do(trigger=False, wait=1.5)
step(lambda: bpy.ops.object.mode_set(mode='OBJECT'), 0.7)
expect_fn("sculpt_stroke", lambda st: (any((v.co - c).length > 1e-5 for v, c in
                                           zip(cube().data.vertices, CTX["cos"])), ""))
do(offset=(0.0, 0.0, 0.0))
expect("object_mode_hand_again", uses=0, supported=1)

part("teleport")


def floor():
    """Teleporting needs a surface to stand on, the cube would be in the way."""
    scene()()
    cube().location.x += 5.0
    bpy.ops.mesh.primitive_plane_add(size=40.0, location=(0.0, 0.0, -1.5))


# Teleport: once.
step(floor, 1.0)
do(menu=MENU_TELEPORT)
expect("teleport_armed", teleport=1)
do(context=True)
do(context=False)
expect("teleport_cancelled", teleport=0, popup=0)
remember("nav", "nav")
do(menu=MENU_TELEPORT)
do(trigger=True)
expect("trigger_teleports", gesture="teleport")
do(trigger=False, wait=1.0)
expect("teleport_once", teleport=0)
expect_fn("teleport_moved", lambda st: (st["nav"] != CTX["nav"], st["nav"]))
do(trigger=True)
expect_fn("trigger_is_hand_again", lambda st: (st["gesture"] in ("hand_tool", "transform_grab"), st["gesture"]))
do(trigger=False)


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
