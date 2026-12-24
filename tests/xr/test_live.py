# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Live modeling with the VR hand tools. Finding the element uses the pose of the simulated
controller, movement injected poses. Checks marked "live" run while the trigger is still held.
The names of the tests to run can be passed after `--`.

See README.md.
"""
import bpy
import bmesh
from mathutils import Vector, Quaternion

HAND, BRUSH, CHISEL, PULL, PLANE, STAMP = range(6)
STEPS, RES, CTX = [], {}, {}


def log(*args):
    print("LIVE", *args, flush=True)


def check(name, ok, info=""):
    RES[name] = bool(ok)
    log("CHECK", name, "OK" if ok else "FAIL", info)


def act(idname, loc, release=False, tool=-1, rot=None):
    bpy.ops.wm.xr_debug_action(idname=idname, user_path="/user/hand/right", loc=loc,
                               rot=rot or CTX["rot"], release=release, hand_tool=tool)


def step(fn, wait=0.4):
    STEPS.append((fn, wait))


def hand(offset=(0, 0, 0), release=False, tool=-1, rot=None):
    off = Vector(offset)
    step(lambda: act("WM_OT_xr_hand_tool", CTX["loc"] + off, release, tool, rot))


def stick(x, y):
    step(lambda: bpy.ops.wm.xr_debug_gesture(stick_on=True, stick=(x, y)), 0.1)


def stick_tap(x, y, offset=(0, 0, 0)):
    """Push the stick for one repeated press event, then let it go."""
    stick(x, y)
    step(lambda: None, 0.8)
    hand(offset)
    stick(0, 0)
    step(lambda: None, 0.8)
    hand(offset)


def target():
    return CTX["loc"] + CTX["dir"] * 0.6


def coords():
    ob = bpy.context.edit_object
    return [v.co.copy() for v in bmesh.from_edit_mesh(ob.data).verts]


def selected():
    bm = bmesh.from_edit_mesh(bpy.context.edit_object.data)
    return [v.co.copy() for v in bm.verts if v.select]


def counts():
    bm = bmesh.from_edit_mesh(bpy.context.edit_object.data)
    return len(bm.verts), len(bm.edges), len(bm.faces)


def close(a, b, eps=2e-4):
    return (Vector(a) - Vector(b)).length < eps


def clear():
    if bpy.context.object and bpy.context.object.mode != 'OBJECT':
        bpy.ops.object.mode_set(mode='OBJECT')
    for ob in list(bpy.data.objects):
        if ob.type == 'MESH':
            bpy.data.objects.remove(ob)


def undo():
    with bpy.context.temp_override(window=bpy.context.window_manager.windows[0]):
        bpy.ops.ed.undo()


def undo_push():
    with bpy.context.temp_override(window=bpy.context.window_manager.windows[0]):
        bpy.ops.ed.undo_push(message="test setup")


def cube(offset=(0, 0, 0), mode='FACE', cuts=0, mirror=False, select=False):
    """Cube of 0.2 m on the ray, in edit mode. Its front face is at a distance of 0.5."""
    def fn():
        clear()
        bpy.ops.mesh.primitive_cube_add(size=0.2, location=target() + Vector(offset))
        ob = bpy.context.active_object
        ob.data.use_mirror_x = mirror
        bpy.ops.object.mode_set(mode='EDIT')
        bpy.ops.mesh.select_mode(type=mode)
        if cuts:
            bpy.ops.mesh.select_all(action='SELECT')
            bpy.ops.mesh.subdivide(number_cuts=cuts)
        bpy.ops.mesh.select_all(action='SELECT' if select else 'DESELECT')
        bpy.context.view_layer.update()
        undo_push()
        CTX["co"] = coords()
        CTX["obmat"] = ob.matrix_world.copy()
    step(fn, 1.0)


def expect_counts(name, expect):
    def fn():
        c = counts()
        check(name, c == expect, c)
    step(fn)


def s_start():
    win = bpy.context.window_manager.windows[0]
    area = [a for a in win.screen.areas if a.type == 'VIEW_3D'][0]
    region = [r for r in area.regions if r.type == 'WINDOW'][0]
    with bpy.context.temp_override(window=win, area=area, region=region):
        bpy.ops.wm.xr_session_toggle()


def s_pose():
    xr = bpy.context.window_manager.xr_session_state
    CTX["loc"] = Vector(xr.controller_aim_location_get(bpy.context, 1))
    q = Quaternion(xr.controller_aim_rotation_get(bpy.context, 1))
    CTX["rot"] = q[:]
    CTX["dir"] = q @ Vector((0, 0, -1))
    CTX["right"] = q @ Vector((1, 0, 0))
    log("pose", CTX["loc"][:], CTX["dir"][:], CTX["right"][:])
    act("", CTX["loc"], tool=0)
    bpy.ops.wm.xr_debug_gesture(tool_mode=0, stick_on=True, stick=(0, 0))


# ---- Plane ----
def t_plane():
    cube(mode='EDGE')
    hand(tool=PLANE)
    expect_counts("plane_live_nothing_yet", (8, 12, 6))
    hand((0, 0, 0.008))
    expect_counts("plane_threshold", (8, 12, 6))
    hand((0, 0, 0.04))
    expect_counts("plane_live_bevel", (10, 15, 7))
    stick_tap(0, 1, (0, 0, 0.04))
    expect_counts("plane_live_segments", (12, 18, 8))
    hand((0, 0, 0))
    expect_counts("plane_live_back", (8, 12, 6))
    hand((0, 0, 5.0))
    step(lambda: check("plane_clamped", max(abs(c) for v in coords() for c in v) < 0.1001))
    hand((0, 0, 0.04))
    hand((0, 0, 0.04), release=True)
    expect_counts("plane_result", (12, 18, 8))
    step(undo, 0.6)
    expect_counts("plane_undo", (8, 12, 6))


# ---- Stamp ----
def t_stamp():
    cube()
    hand(tool=STAMP)
    hand((0, 0, 0.04))

    def flat():
        inner = selected()
        check("stamp_live_inset", counts() == (12, 20, 10) and
              all(abs(abs(v.z) - 0.07) < 2e-4 for v in inner) and all(abs(v.x - 0.1) < 2e-4 for v in inner),
              [tuple(round(c, 4) for c in v) for v in inner])
    step(flat)
    hand((0, 0, 1.0))
    step(lambda: check("stamp_limited", all(abs(v.z) < 0.01 for v in selected())))
    hand((0, 0, 0.04), release=True)
    expect_counts("stamp_result", (12, 20, 10))


# ---- Chisel ----
def cut_z():
    return [round(v.z, 4) for v in coords()[8:]]


def t_chisel():
    # The ray hits the front face 0.02 next to a vertical edge, in half height.
    cube()
    step(lambda: setattr(bpy.context.edit_object, "location",
                         target() + CTX["right"] * 0.08), 1.0)
    step(undo_push)
    hand(tool=CHISEL)
    step(lambda: check("chisel_live_cut", counts() == (12, 20, 10) and
                       all(abs(z) < 2e-4 for z in cut_z()), (counts(), cut_z())))
    hand((0, 0, 0.05))
    step(lambda: check("chisel_live_slide", counts() == (12, 20, 10) and
                       all(abs(z - 0.05) < 2e-4 for z in cut_z()), (counts(), cut_z())))
    hand((0, 0, -0.03))
    step(lambda: check("chisel_live_slide_down", all(abs(z + 0.03) < 2e-4 for z in cut_z()),
                       cut_z()))
    stick_tap(0, 1, (0, 0, -0.03))
    expect_counts("chisel_live_two_cuts", (16, 28, 14))
    stick_tap(0, -1, (0, 0, -0.03))
    hand((0, 0, -0.03), release=True)
    step(lambda: check("chisel_result", counts() == (12, 20, 10) and
                       all(abs(z + 0.03) < 2e-4 for z in cut_z()), (counts(), cut_z())))
    step(undo, 0.6)
    expect_counts("chisel_undo", (8, 12, 6))


# ---- Puller ----
def t_pull():
    cube()
    hand(tool=PULL)
    step(lambda: act("WM_OT_xr_hand_tool", CTX["loc"] - CTX["dir"] * 0.1))
    expect_counts("pull_live", (12, 20, 10))
    step(lambda: act("WM_OT_xr_hand_tool", CTX["loc"], release=True))
    cube()
    hand(tool=PULL)
    hand(release=True)
    expect_counts("pull_tap_keeps_mesh", (8, 12, 6))


def symmetric(co, eps=1e-4):
    left = [v for v in co]
    for v in co:
        m = Vector((-v.x, v.y, v.z))
        if min((m - o).length for o in left) > eps:
            return False
    return True


def t_mirror():
    # Grip grab of one vertex.
    cube(cuts=9, mirror=True, offset=(0.05, 0, 0), mode='VERT')
    step(lambda: act("WM_OT_xr_transform_grab", CTX["loc"], tool=HAND))
    step(lambda: act("WM_OT_xr_transform_grab", CTX["loc"] + Vector((0.01, 0, 0.03))))

    def grab():
        now = coords()
        n = sum(not close(a, b) for a, b in zip(now, CTX["co"]))
        check("grab_mirror", n == 2 and symmetric(now), n)
    step(grab)
    step(lambda: act("WM_OT_xr_transform_grab", CTX["loc"] + Vector((0.01, 0, 0.03)), release=True))


def s_end():
    failed = [k for k, v in RES.items() if not v]
    log("SUMMARY", len(RES) - len(failed), "passed,", len(failed), "failed:", failed)
    bpy.ops.wm.quit_blender()


def driver():
    if not STEPS:
        return None
    fn, wait = STEPS.pop(0)
    try:
        fn()
    except Exception as ex:
        import traceback
        traceback.print_exc()
        check("exception_" + getattr(fn, "__name__", "step"), False, ex)
    return wait


import sys
TESTS = {"plane": t_plane, "stamp": t_stamp, "chisel": t_chisel, "pull": t_pull, "mirror": t_mirror}
names = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else list(TESTS)
bpy.ops.preferences.addon_enable(module="viewport_vr_preview")
step(s_start, 6.0)
step(s_pose, 0.5)
for name in names:
    TESTS[name]()
step(s_end, 0.5)
bpy.app.timers.register(driver, first_interval=2.0)
