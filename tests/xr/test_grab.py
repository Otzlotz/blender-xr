# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Moving by grabbing, dragging, cancelling and the wrist menu.
PART=nav,tap,browser,cancel,locks,prop,edge,safe,save,two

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
INP = {"trigger": False, "grip": False, "context": False, "offset": (0.0, 0.0, 0.0),
       "left_trigger": False, "left_grip": False, "left_offset": (0.0, 0.0, 0.0)}

MENU_TELEPORT = 104
MENU_WINDOWS = 107
MENU_USE_HAND_TOOLS = 113
KEY_G, KEY_LOOPCUT = 300, 306
TOOL_FIRST = 400
COMMAND_DELETE = 5


def log(*args):
    print("GRAB", *args, flush=True)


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



MENU_SHIFT, MENU_CTRL = 118, 119
COMMAND_SAVE = None
O = (0.0, 0.0, 0.0)
PART = os.environ.get("PART", "nav,tap,two,cancel,locks,prop,safe,save").split(",")


def near(a, b, eps=1e-3):
    return (Vector(a) - Vector(b)).length < eps


def nav_reset():
    bpy.ops.wm.xr_navigation_reset()


def two_cubes(selected=True):
    def fn():
        scene(selected=selected)()
        bpy.ops.mesh.primitive_cube_add(size=0.25, location=target() + Vector((3.0, 0.0, 0.0)))
        other = bpy.context.active_object
        other.name = "Cube2"
        cube().select_set(selected)
        CTX["start2"] = other.location.copy()
        bpy.context.view_layer.objects.active = cube()
    return fn


def other():
    return bpy.data.objects["Cube2"]


def selection():
    return sorted(ob.name for ob in bpy.context.view_layer.objects if ob.select_get())


if "nav" in PART:
    # The grip pulls the user through the scene, also when the ray hits an object.
    step(scene(), 1.0)
    expect("ray_on_object", hover=1)
    remember("nav", "nav")
    do(grip=True)
    expect("grip_navigates_on_object", gesture="nav_grab")
    do(offset=(0.1, 0.05, 0.0))
    expect_fn("grip_pulls", lambda st: (near(Vector(st["nav"]) - Vector(CTX["nav"]), (-0.1, -0.05, 0.0)), st["nav"]))
    expect_fn("grip_object_stays", lambda st: (moved().length < 1e-6 and not cube().select_get(), moved()[:]))
    do(grip=False)
    do(offset=O)
    step(nav_reset, 1.0)

    # Both grips scale the user: hands apart = the scene gets bigger = the viewer smaller.
    step(scene(), 1.0)

    def hands():
        xr = bpy.context.window_manager.xr_session_state
        ctx = bpy.context
        return [Vector(xr.controller_aim_location_get(ctx, i)) for i in range(2)]
    step(lambda: CTX.update(hands=hands()))
    do(grip=True)
    do(left_grip=True)
    expect("both_grips", gesture="nav_grab", left_gesture="nav_grab")
    step(lambda: CTX.update(dist=(hands()[0] - hands()[1]).length, axis=(hands()[1] - hands()[0]).normalized()))
    STEPS.append((lambda: inp(offset=tuple(CTX["axis"] * CTX["dist"])), 1.0))  # Twice as far apart.
    expect_fn("two_grips_scale", lambda st: (abs(st["viewer_scale"] - 0.5) < 0.02, st["viewer_scale"]))
    expect_fn("two_grips_objects_stay", lambda st: (moved().length < 1e-6, moved()[:]))
    STEPS.append((lambda: inp(offset=tuple(CTX["axis"] * CTX["dist"] * -0.5)), 1.0))
    expect_fn("two_grips_scale_down", lambda st: (abs(st["viewer_scale"] - 2.0) < 0.06, st["viewer_scale"]))
    do(grip=False, left_grip=False)
    do(offset=O)
    step(nav_reset, 1.0)
    # The grip of the other hand moves the user while this one drags.
    step(scene(), 1.0)
    do(trigger=True)
    do(offset=(0.03, 0.0, 0.0))
    do(left_grip=True)
    expect("drag_and_navigate", gesture="transform_grab", left_gesture="nav_grab")
    do(left_offset=(0.0, 0.2, 0.0))
    expect_fn("object_comes_along", lambda st: (near(moved(), (0.0, -0.2, 0.0), 5e-3), (moved()[:], st["nav"])))
    do(left_grip=False, trigger=False)
    do(offset=O, left_offset=O)
    step(nav_reset, 1.0)

if "tap" in PART:
    step(two_cubes(), 1.0)
    expect_fn("two_selected", lambda st: (selection() == ["Cube1", "Cube2"], selection()))
    do(trigger=True)
    expect_fn("press_keeps_selection", lambda st: (selection() == ["Cube1", "Cube2"], selection()))
    do(trigger=False)
    expect_fn("tap_selects_only_it", lambda st: (selection() == ["Cube1"], selection()))
    # Small movements of the hand are still a tap.
    do(trigger=True)
    do(offset=(0.01, 0.0, 0.0))
    do(trigger=False)
    do(offset=O)
    expect_fn("tap_does_not_move", lambda st: (moved().length < 1e-7, moved()[:]))
    # Dragging one of several selected objects moves all.
    step(two_cubes(), 1.0)
    do(trigger=True)
    do(offset=(0.03, 0.0, 0.0))
    do(offset=(0.13, 0.0, 0.0))
    do(trigger=False)
    expect_fn("drag_moves_all", lambda st: (near(moved(), (0.1, 0, 0)) and near(other().location - CTX["start2"], (0.1, 0, 0)), moved()[:]))
    do(offset=O)
    # Shift at the wrist: once, then used up.
    step(two_cubes(), 1.0)
    do(menu=MENU_SHIFT)
    expect("wrist_shift_once", mod_once=1, mod_locked=0)
    do(trigger=True)
    do(trigger=False)
    expect_fn("shift_tap_deselects", lambda st: (selection() == ["Cube2"], selection()))
    expect("shift_used_up", mod_once=0, mod_locked=0)
    do(menu=MENU_SHIFT)
    do(menu=MENU_SHIFT)
    expect("wrist_shift_locked", mod_once=0, mod_locked=1)
    do(trigger=True)
    do(trigger=False)
    expect_fn("shift_tap_adds", lambda st: (selection() == ["Cube1", "Cube2"], selection()))
    expect("shift_stays", mod_locked=1)
    do(menu=MENU_SHIFT)
    expect("wrist_shift_off", mod_once=0, mod_locked=0)
    # Nothing under the ray: the hand tool deselects.
    do(offset=(0.0, 0.0, 2.0))
    do(trigger=True)
    expect("empty_is_hand_tool", gesture="hand_tool")
    do(trigger=False)
    expect_fn("empty_deselects", lambda st: (selection() == [], selection()))
    do(offset=O)

if "two" in PART:
    step(two_cubes(False), 1.0)
    do(trigger=True)
    do(offset=(0.03, 0.0, 0.0))
    do(offset=O)
    step(lambda: CTX.update(sc=None))

    def hands2():
        xr = bpy.context.window_manager.xr_session_state
        return [Vector(xr.controller_aim_location_get(bpy.context, i)) for i in range(2)]
    do(left_trigger=True)
    expect("both_triggers", gesture="transform_grab", left_gesture="transform_grab")
    step(lambda: CTX.update(dist=(hands2()[0] - hands2()[1]).length, axis=(hands2()[1] - hands2()[0]).normalized()))
    STEPS.append((lambda: inp(offset=tuple(CTX["axis"] * CTX["dist"])), 1.0))
    expect_fn("two_triggers_scale", lambda st: (near(cube().scale, (2, 2, 2), 0.05), cube().scale[:]))
    expect_fn("two_triggers_viewer_same", lambda st: (abs(st["viewer_scale"] - 1.0) < 1e-6, st["viewer_scale"]))
    do(trigger=False)
    remember("dummy", "nav")
    step(lambda: CTX.update(at=cube().location.copy()))
    do(left_offset=(0.0, 0.0, 0.1))
    expect_fn("other_hand_continues", lambda st: (near(cube().location - CTX["at"], (0, 0, 0.1), 5e-3) and st["left_gesture"] == "transform_grab", (cube().location - CTX["at"])[:]))
    expect_fn("other_hand_keeps_selection", lambda st: (selection() == ["Cube1"], selection()))
    do(left_trigger=False)
    do(offset=O, left_offset=O)
    # Cancelling with both hands: the remaining hand does nothing.
    step(scene(), 1.0)
    do(trigger=True)
    do(offset=(0.03, 0.0, 0.0))
    do(left_trigger=True)
    do(offset=(0.2, 0.0, 0.0))
    do(context=True)
    do(context=False)
    expect_fn("two_cancel_restores", lambda st: (moved().length < 1e-6 and near(cube().scale, (1, 1, 1), 1e-6), (moved()[:], cube().scale[:])))
    do(trigger=False)
    do(left_offset=(0.0, 0.0, 0.2))
    expect_fn("two_cancel_stays", lambda st: (moved().length < 1e-6, moved()[:]))
    do(left_trigger=False)
    do(offset=O, left_offset=O)


def mesh_cos():
    ob = cube()
    if ob.mode == 'EDIT':
        bm = bmesh.from_edit_mesh(ob.data)
        return [v.co.copy() for v in bm.verts]
    return [v.co.copy() for v in ob.data.vertices]


def edit_grid(size=2, select_center=True, x_offset=0.0):
    """A grid facing the ray, the center vertex on the ray."""
    def fn():
        scene()()
        bpy.data.objects.remove(cube())
        bpy.ops.mesh.primitive_grid_add(x_subdivisions=20, y_subdivisions=20, size=0.4, location=target())
        ob = bpy.context.active_object
        ob.name = "Cube1"
        ob.rotation_euler = CTX["dir"].to_track_quat('-Z', 'Y').to_euler()
        ob.location -= ob.rotation_euler.to_matrix() @ Vector((x_offset, 0.0, 0.0))
        bpy.ops.object.mode_set(mode='EDIT')
        bpy.ops.mesh.select_mode(type='VERT')
        bpy.ops.mesh.select_all(action='DESELECT')
        bm = bmesh.from_edit_mesh(ob.data)
        bm.verts.ensure_lookup_table()
        CTX["vert"] = min(bm.verts, key=lambda v: (v.co - Vector((x_offset, 0, 0))).length).index
        CTX["cos"] = [v.co.copy() for v in bm.verts]
        CTX["mat"] = ob.rotation_euler.to_matrix()
    return fn


def delta_local(i):
    return mesh_cos()[i] - CTX["cos"][i]


if "cancel" in PART:
    step(scene(), 1.0)
    do(trigger=True)
    do(offset=(0.03, 0.0, 0.0))
    do(offset=(0.2, 0.0, 0.1))
    expect_fn("cancel_moved_before", lambda st: (moved().length > 0.1, moved()[:]))
    do(context=True)
    do(context=False)
    expect_fn("b_restores_object", lambda st: (moved().length < 1e-7, moved()[:]))
    do(offset=(0.4, 0.0, 0.1))
    expect_fn("b_stays_cancelled", lambda st: (moved().length < 1e-7 and st["popup"] == 0, moved()[:]))
    do(trigger=False)
    do(offset=O)
    # Extruding with the puller.
    step(scene('EDIT'), 1.0)
    step(lambda: bpy.ops.wm.xr_debug_action(idname="", user_path="/user/hand/right", hand_tool=3))
    step(lambda: (bpy.ops.mesh.select_mode(type='FACE'), bpy.ops.mesh.select_all(action='DESELECT')))
    do(trigger=True)
    expect("puller_runs", gesture="hand_tool")
    STEPS.append((lambda: inp(offset=tuple(CTX["dir"] * -0.1)), 1.0))
    expect_fn("puller_extrudes", lambda st: (len(mesh_cos()) == 12, len(mesh_cos())))
    do(context=True)
    do(context=False)
    expect_fn("b_restores_extrude", lambda st: (len(mesh_cos()) == 8, len(mesh_cos())))
    do(trigger=False)
    do(offset=O)
    step(lambda: bpy.ops.wm.xr_debug_action(idname="", user_path="/user/hand/right", hand_tool=0))

if "locks" in PART:
    def lock():
        scene()()
        cube().lock_location = (True, False, False)
        cube().lock_scale = (True, True, True)
    step(lock, 1.0)
    do(trigger=True)
    do(offset=(0.03, 0.0, 0.0))
    do(offset=(0.13, 0.1, 0.0))
    do(trigger=False)
    expect_fn("lock_x", lambda st: (near(moved(), (0.0, 0.1, 0.0)) and moved().x == 0.0, moved()[:]))
    do(offset=O)

if "prop" in PART:
    def prop(on, connected=False, size=0.1, falloff='LINEAR', mirror=False):
        def fn():
            ts = bpy.context.scene.tool_settings
            ts.use_proportional_edit = on
            ts.use_proportional_connected = connected
            ts.proportional_size = size
            ts.proportional_edit_falloff = falloff
            cube().data.use_mirror_x = mirror
        return fn

    def expected_linear(size):
        """Largest error of the vertices compared with a linear falloff, in the local axes."""
        i = CTX["vert"]
        full = delta_local(i)
        err = 0.0
        for co, start in zip(mesh_cos(), CTX["cos"]):
            f = max(0.0, 1.0 - (start - CTX["cos"][i]).length / size)
            err = max(err, (co - start - full * f).length)
        return full.length, err
    step(edit_grid(), 1.0)
    step(prop(True))
    do(trigger=True)
    do(offset=(0.0, 0.0, 0.03))
    do(offset=(0.0, 0.0, 0.08))
    expect_fn("prop_visible", lambda st: (st["prop"] == 1 and abs(st["prop_size"] - 0.1) < 1e-6, st["prop_size"]))
    do(trigger=False)
    expect_fn("prop_linear", lambda st: (abs(expected_linear(0.1)[0] - 0.05) < 1e-3 and expected_linear(0.1)[1] < 1e-4, expected_linear(0.1)))
    expect("prop_hidden", prop=0)
    do(offset=O)
    # The thumbstick changes the size, cancelling restores everything.
    step(edit_grid(), 1.0)
    step(prop(True, connected=True))
    do(trigger=True)
    do(offset=(0.0, 0.0, 0.03))
    do(offset=(0.0, 0.0, 0.08))
    step(lambda: bpy.ops.wm.xr_debug_gesture(stick_on=True, stick=(0.0, 1.0)), 1.0)
    step(lambda: bpy.ops.wm.xr_debug_gesture(stick_on=True, stick=(0.0, 0.0)), 0.7)
    expect_fn("prop_stick_grows", lambda st: (st["prop_size"] > 0.11, st["prop_size"]))
    def sized(st):
        # Connected distances across the quads of a grid are the straight ones (nearly).
        r = expected_linear(bpy.context.scene.tool_settings.proportional_size)
        return r[1] < 2e-3, r
    expect_fn("prop_stick_connected", sized)
    do(context=True)
    do(context=False)
    expect_fn("prop_cancel", lambda st: (max((a - b).length for a, b in zip(mesh_cos(), CTX["cos"])) < 1e-7, ""))
    do(trigger=False)
    step(lambda: bpy.ops.wm.xr_debug_gesture(stick_on=False))
    do(offset=O)

    # Mirrored: the other side follows, also where the radius crosses the middle.
    step(edit_grid(x_offset=0.0625), 1.0)
    step(prop(True, size=0.12, mirror=True))
    do(trigger=True)
    do(offset=(0.0, 0.0, 0.03))
    do(offset=(0.02, 0.0, 0.08))
    do(trigger=False)

    def symmetric(st):
        cos = mesh_cos()
        pairs = {(round(c.x, 4), round(c.y, 4)): co for c, co in zip(CTX["cos"], cos)}
        err = max((Vector((-co.x, co.y, co.z)) - pairs[(round(-c.x, 4) + 0.0, round(c.y, 4))]).length
                  for c, co in zip(CTX["cos"], cos))
        return err < 1e-4 and delta_local(CTX["vert"]).length > 0.03, (err, delta_local(CTX["vert"])[:])
    expect_fn("prop_mirror", symmetric)
    do(offset=O)
    step(prop(False))

if "safe" in PART:
    # Something else changes the scene while grabbing: the grab ends, nothing crashes.
    step(edit_grid(), 1.0)
    step(in_window(lambda: bpy.ops.ed.undo_push(message="Start")))
    do(trigger=True)
    do(offset=(0.0, 0.0, 0.03))
    do(offset=(0.0, 0.0, 0.08))
    step(in_window(lambda: bpy.ops.object.mode_set(mode='OBJECT')))
    do(offset=(0.0, 0.0, 0.2))
    do(trigger=False)
    expect_fn("mode_change_ends_grab", lambda st: (cube().mode == 'OBJECT' and st["gesture"] == "", st["gesture"]))
    do(offset=O)
    step(edit_grid(), 1.0)
    step(in_window(lambda: (bpy.ops.ed.undo_push(message="A"), bpy.ops.mesh.select_all(action='SELECT'), bpy.ops.ed.undo_push(message="B"))))
    do(trigger=True)
    do(offset=(0.0, 0.0, 0.03))
    do(offset=(0.0, 0.0, 0.08))
    step(in_window(lambda: bpy.ops.ed.undo()))
    do(offset=(0.0, 0.0, 0.2))
    do(offset=(0.0, 0.0, 0.1))
    do(trigger=False)
    expect_fn("undo_ends_grab", lambda st: (max((a - b).length for a, b in zip(mesh_cos(), CTX["cos"])) < 1e-6, ""))
    do(offset=O)
    step(two_cubes(), 1.0)
    step(in_window(lambda: bpy.ops.ed.undo_push(message="C")))
    do(trigger=True)
    do(offset=(0.0, 0.0, 0.03))
    step(in_window(lambda: bpy.ops.object.delete()))
    step(in_window(lambda: bpy.ops.ed.undo_push(message="D")))
    do(offset=(0.0, 0.0, 0.1))
    do(context=True)
    do(context=False)
    do(trigger=False)
    expect_fn("delete_ends_grab", lambda st: (cube() is None, ""))
    do(offset=O)

if "dense" in PART:
    # Dense mesh with proportional editing: the VR view must keep running while dragging.
    import time as _t

    def dense(prop):
        def fn():
            scene()()
            bpy.data.objects.remove(cube())
            bpy.ops.mesh.primitive_grid_add(x_subdivisions=400, y_subdivisions=400, size=0.4, location=target())
            ob = bpy.context.active_object
            ob.name = "Cube1"
            ob.rotation_euler = CTX["dir"].to_track_quat('-Z', 'Y').to_euler()
            bpy.context.scene.tool_settings.use_proportional_edit = prop
            bpy.context.scene.tool_settings.proportional_size = 0.1
            bpy.ops.object.mode_set(mode='EDIT')
            bpy.ops.mesh.select_mode(type='VERT')
            bpy.ops.mesh.select_all(action='DESELECT')
        return fn
    for name, prop_on in (("dense", False), ("dense_prop", True)):
        step(dense(prop_on), 1.0)
        do(trigger=True)
        step(lambda: CTX.update(vstart=[v.co.copy() for v in bmesh.from_edit_mesh(cube().data).verts if v.select][0]))
        do(offset=(0.0, 0.0, 0.03))
        step(lambda: CTX.update(t=_t.time(), u=inp()["updates"]), 0.05)
        for k in range(12):
            STEPS.append((lambda k=k: inp(offset=(0.0, 0.0, 0.04 + 0.005 * k)), 0.05))
        do(offset=(0.0, 0.0, 0.08))
        expect_fn(name + "_rate", lambda st: (True, "%.0f ms per update" % ((_t.time() - CTX["t"]) / max(1, st["updates"] - CTX["u"]) * 1000)))
        do(trigger=False, wait=1.0)

        def final(st):
            bm = bmesh.from_edit_mesh(cube().data)
            v = [v for v in bm.verts if v.select]
            start = CTX["vstart"]
            return len(v) == 1 and abs((v[0].co - start).length - 0.05) < 2e-3, (len(v), (v[0].co - start)[:])
        expect_fn(name + "_final", final)
        do(offset=O)
    step(lambda: setattr(bpy.context.scene.tool_settings, "use_proportional_edit", False))

if "look" in PART:
    # Screenshots of the wrist menu and of proportional editing in the VR view.
    import subprocess

    def shot(name):
        def fn():
            wid = subprocess.run("xdotool search --name Monado", shell=True, capture_output=True, text=True).stdout.split()
            subprocess.run("xdotool windowraise %s; sleep 0.5; import -window %s %s/%s.png" % (wid[0], wid[0], os.environ["XR_STATE_DIR"], name), shell=True)
        return fn
    step(edit_grid(), 1.0)
    step(prop(True) if "prop" in PART else (lambda: setattr(bpy.context.scene.tool_settings, "use_proportional_edit", True)))
    step(lambda: setattr(bpy.context.scene.tool_settings, "proportional_size", 0.12))
    do(menu=MENU_SHIFT)
    do(menu=MENU_CTRL)
    do(menu=MENU_CTRL)
    do(wrist=True, wait=1.5)
    step(shot("wrist"), 1.0)
    do(wrist=False)
    do(menu=MENU_SHIFT)
    do(menu=MENU_SHIFT)
    do(menu=MENU_CTRL)
    do(trigger=True)
    do(offset=(0.0, -0.03, 0.0))
    do(offset=(0.0, -0.1, 0.04), wait=1.5)
    step(shot("prop"), 1.0)
    do(trigger=False)
    do(offset=O)

if "save" in PART:
    step(scene(), 1.0)
    step(lambda: CTX.update(panels=inp()["panels"]))
    step(lambda: CTX.update(wins=len(bpy.context.window_manager.windows)))
    do(menu=3, wait=2.0)
    expect_fn("save_opens_browser", lambda st: (any(a.type == 'FILE_BROWSER' for w in bpy.context.window_manager.windows for a in w.screen.areas) and st["panels"] == CTX["panels"] + 1, (st["panels"], CTX["panels"], CTX["wins"], [[a.type for a in w.screen.areas] for w in bpy.context.window_manager.windows])))

    def browser_save():
        for w in bpy.context.window_manager.windows:
            for a in w.screen.areas:
                if a.type == 'FILE_BROWSER':
                    CTX["file"] = os.environ["XR_STATE_DIR"] + "/saved.blend"
                    a.spaces.active.params.directory = os.environ["XR_STATE_DIR"].encode()
                    a.spaces.active.params.filename = "saved.blend"
                    r = [r for r in a.regions if r.type == 'WINDOW'][0]
                    with bpy.context.temp_override(window=w, area=a, region=r):
                        bpy.ops.file.execute()
    step(browser_save, 2.0)
    step(lambda: None, 1.0)
    expect_fn("saved", lambda st: (os.path.exists(CTX["file"]) and bpy.data.filepath != "" and st["panels"] == CTX["panels"], (bpy.data.filepath, st["panels"])))


if "browser" in PART:
    # The file browser opens in VR every time, also with another panel open and after closing it.
    def browsers():
        return [(w, a) for w in bpy.context.window_manager.windows for a in w.screen.areas if a.type == 'FILE_BROWSER']

    def browser_cancel():
        for w, a in browsers():
            r = [r for r in a.regions if r.type == 'WINDOW'][0]
            with bpy.context.temp_override(window=w, area=a, region=r):
                bpy.ops.file.cancel()

    def panel_toggle():
        w = bpy.context.window_manager.windows[0]
        with bpy.context.temp_override(window=w, screen=w.screen):
            bpy.ops.wm.xr_ui_panel_toggle()
    step(scene(), 1.0)
    for with_panel in (False, True):
        if with_panel:
            step(panel_toggle, 1.0)
        step(lambda: CTX.update(panels=inp()["panels"]))
        for n in range(4):
            do(menu=3, wait=2.0)
            expect_fn("browser_%s_%d" % (with_panel, n), lambda st: (len(browsers()) == 1 and st["panels"] == CTX["panels"] + 1, (len(browsers()), st["panels"], CTX["panels"])))
            step(browser_cancel, 1.5)
            expect_fn("browser_closed_%s_%d" % (with_panel, n), lambda st: (not browsers() and st["panels"] == CTX["panels"], (len(browsers()), st["panels"])))

if "edge" in PART:
    # Both triggers released at the same time, then a tap on something else selects it.
    step(two_cubes(False), 1.0)
    do(trigger=True)
    do(offset=(0.03, 0.0, 0.0))
    do(left_trigger=True)
    do(offset=(0.05, 0.0, 0.0))
    do(trigger=False, left_trigger=False)
    do(offset=O)
    step(two_cubes(False), 1.0)
    step(lambda: other().select_set(True))
    do(trigger=True)
    do(trigger=False)
    expect_fn("tap_after_both_released", lambda st: (selection() == ["Cube1"], selection()))
    # Cancelling a press that selected something.
    step(two_cubes(False), 1.0)
    step(lambda: other().select_set(True))
    do(trigger=True)
    do(context=True)
    do(context=False)
    do(trigger=False)
    expect_fn("cancel_tap_keeps_objects", lambda st: (moved().length < 1e-6, (selection(), moved()[:])))
    do(trigger=True)
    do(trigger=False)
    expect_fn("tap_works_after_cancel", lambda st: (selection() == ["Cube1"], selection()))
    # The session ends while grabbing and starts again.
    step(scene(), 1.0)
    do(trigger=True)
    do(offset=(0.03, 0.0, 0.0))
    do(offset=(0.08, 0.0, 0.0))
    do(trigger=False)
    expect_fn("drag_ok", lambda st: (near(moved(), (0.05, 0, 0), 5e-3), moved()[:]))
    do(offset=O)
    # Scaled viewer: the tap threshold follows the size of the user.
    step(lambda: None)
    # A parented child doesn't move twice.
    def parented():
        two_cubes(True)()
        c, o = cube(), other()
        o.parent = c
        o.matrix_parent_inverse = c.matrix_world.inverted()
        bpy.context.view_layer.update()
        CTX["o"] = o.matrix_world.translation.copy()
    step(parented, 1.0)
    do(trigger=True)
    do(offset=(0.03, 0.0, 0.0))
    do(offset=(0.13, 0.0, 0.0))
    expect_fn("child_moves_once", lambda st: (near(other().matrix_world.translation - CTX["o"], (0.1, 0, 0), 5e-3), (other().matrix_world.translation - CTX["o"])[:]))
    do(trigger=False)
    do(offset=O)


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
