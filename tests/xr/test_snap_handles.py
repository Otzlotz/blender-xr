# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Snapping to edges and faces, sizes of the handles.

See README.md.
"""
import os
import json
import bpy
import bmesh
from mathutils import Vector, Quaternion

STEPS = []
RES = {}
CTX = {}
GRAB = "WM_OT_xr_transform_grab"
TOOL = "WM_OT_xr_hand_tool"


def log(*args):
    print("SNAPHANDLES", *args, flush=True)


def check(name, ok, info=""):
    RES[name] = ok
    log("CHECK", name, "OK" if ok else "FAIL", info)


def act(idname, loc, release=False, tool=-1, mode=-1, snap=-1):
    bpy.ops.wm.xr_debug_action(idname=idname, user_path="/user/hand/right", loc=loc,
                               rot=CTX["rot"], release=release, hand_tool=tool,
                               tool_mode=mode, snap=snap)


def step(fn, wait=0.3):
    STEPS.append((fn, wait))


def vround(v):
    return tuple(round(x, 4) for x in v)


def target():
    return CTX["loc"] + CTX["dir"] * 0.6


def clear_scene():
    if bpy.context.object and bpy.context.object.mode != 'OBJECT':
        bpy.ops.object.mode_set(mode='OBJECT')
    for ob in list(bpy.data.objects):
        if ob.type in {'MESH', 'ARMATURE'}:
            bpy.data.objects.remove(ob)
    bpy.context.scene.tool_settings.use_keyframe_insert_auto = False


def add_cube(location, size=0.2):
    bpy.ops.mesh.primitive_cube_add(size=size, location=location)
    ob = bpy.context.active_object
    ob.select_set(False)
    return ob


def add_armature(bones):
    """Bones: list of (name, head, tail, parent, connected), world space (armature at origin)."""
    bpy.ops.object.armature_add(enter_editmode=True, location=(0, 0, 0))
    ob = bpy.context.active_object
    arm = ob.data
    for eb in list(arm.edit_bones):
        arm.edit_bones.remove(eb)
    for name, head, tail, parent, connected in bones:
        eb = arm.edit_bones.new(name)
        eb.head = head
        eb.tail = tail
        if parent:
            eb.parent = arm.edit_bones[parent]
            eb.use_connect = connected
    bpy.ops.object.mode_set(mode='POSE')
    bpy.ops.pose.select_all(action='DESELECT')
    return ob


def bone_world(ob, name):
    pb = ob.pose.bones[name]
    return ob.matrix_world @ pb.head, ob.matrix_world @ pb.tail


def undo():
    win = bpy.context.window_manager.windows[0]
    with bpy.context.temp_override(window=win):
        log("undo", bpy.ops.ed.undo())


def undo_push():
    """Operators run from timers add no undo steps: mark the set-up state."""
    win = bpy.context.window_manager.windows[0]
    with bpy.context.temp_override(window=win):
        bpy.ops.ed.undo_push(message="Test Setup")


# --- Steps -------------------------------------------------------------------------------------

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
    log("pose", vround(CTX["loc"]), vround(CTX["dir"]))
    # Direct mode, right hand: hand tool, snapping off.
    act("", CTX["loc"], tool=0, mode=0, snap=0)


MOVE = Vector((0.1, 0.0, 0.05))


def grab(offset=Vector(), release=False):
    def fn():
        act(GRAB, CTX["loc"] + offset, release=release)
    return fn


def tap(tool=0):
    def fn():
        act(TOOL, CTX["loc"], tool=tool)
        act(TOOL, CTX["loc"], release=True)
    return fn



def command(value):
    bpy.ops.wm.xr_debug_gesture(command=value)


def snap(*elements, use=True):
    ts = bpy.context.scene.tool_settings
    ts.use_snap = use
    if elements:
        ts.snap_elements = set(elements)
    ts.snap_target = 'CLOSEST'


def state():
    act("", CTX["loc"])
    with open(os.environ["XR_STATE_DIR"] + "/xr_handles.json") as f:
        return json.load(f)


def near(a, b, eps=1e-4):
    return (Vector(a) - Vector(b)).length < eps


def drag(offset):
    step(grab()); step(grab(offset))


# E1: a corner of the grabbed cube slides on the edge of a long bar (no vertex near).
def e1_setup():
    clear_scene()
    t = target()
    CTX["g"] = add_cube(t).name
    # The edge x = +0.12, z = -0.1 runs along Y from -2 to 2.
    bar = add_cube(t + Vector((0.22, 0.0, -0.2)))
    bar.scale = (1, 20, 1)
    CTX["start"] = t.copy()
    snap('EDGE')


E1 = Vector((0.005, 0.033, 0.007))


def e1_held():
    s = state()
    check("edge_type", s["snapped"] == 1 and s["snap_type"] == 1 << 4, s["snap_type"])


def e1_check():
    d = bpy.data.objects[CTX["g"]].location - CTX["start"]
    # Corner (0.1, ., -0.1) onto the edge at x = 0.12, z = -0.1: Y follows the hand.
    check("edge_object", near(d, (0.02, 0.033, 0.0)), vround(d))


# F1: a cube put down on a big plane, X and Y follow the hand.
def f1_setup():
    clear_scene()
    t = target()
    CTX["g"] = add_cube(t).name
    bpy.ops.mesh.primitive_plane_add(size=10, location=t - Vector((0, 0, 0.13)))
    bpy.context.active_object.select_set(False)
    CTX["start"] = t.copy()
    snap('FACE')


F1 = Vector((0.041, 0.027, -0.015))


def f1_held():
    s = state()
    check("face_type", s["snapped"] == 1 and s["snap_type"] == 1 << 5, s["snap_type"])


def f1_check():
    d = bpy.data.objects[CTX["g"]].location - CTX["start"]
    check("face_object", near(d, (0.041, 0.027, -0.03)), vround(d))


# F2: out of reach: nothing snaps.
def f2_check():
    d = bpy.data.objects[CTX["g"]].location - CTX["start"]
    check("face_out_of_reach", near(d, (0.041, 0.027, 0.08)), vround(d))


# F3: vertex and face enabled: the vertex is preferred.
def f3_setup():
    clear_scene()
    t = target()
    CTX["g"] = add_cube(t).name
    CTX["t"] = add_cube(t + Vector((0.22, 0.0, 0.0))).name
    CTX["start"] = t.copy()
    snap('VERTEX', 'FACE')


def f3_check():
    d = bpy.data.objects[CTX["g"]].location - CTX["start"]
    check("vertex_preferred_over_face", near(d, (0.02, 0.0, 0.0)), vround(d))


# C1: centers of faces: bottom corner of the cube onto the center of a tilted-away plane.
def c1_setup():
    clear_scene()
    t = target()
    CTX["g"] = add_cube(t).name
    CTX["center"] = t + Vector((0.11, 0.105, -0.11))
    bpy.ops.mesh.primitive_plane_add(size=3, location=CTX["center"])
    bpy.context.active_object.select_set(False)
    CTX["start"] = t.copy()
    snap('FACE_MIDPOINT')


def c1_check():
    d = bpy.data.objects[CTX["g"]].location - CTX["start"]
    check("face_center", near(d, (0.01, 0.005, -0.01)), vround(d))


# I1: increments as fallback when no geometry is near.
def i1_setup():
    clear_scene()
    t = target()
    CTX["g"] = add_cube(t).name
    CTX["start"] = t.copy()
    snap('INCREMENT', 'VERTEX')


def i1_check():
    d = bpy.data.objects[CTX["g"]].location - CTX["start"]
    check("increment_fallback", near(d, (0.1, 0.0, 0.1)), vround(d))


# M1: edit mode: one face of the own mesh snaps to another (not selected) part of the mesh.
def m1_setup():
    clear_scene()
    t = target()
    ob = add_cube(t)
    CTX["g"] = ob.name
    ob.select_set(True)
    bpy.context.view_layer.objects.active = ob
    bpy.ops.object.mode_set(mode='EDIT')
    bpy.ops.mesh.select_mode(type='FACE')
    bm = bmesh.from_edit_mesh(ob.data)
    # A big wall behind the +X side, part of the same mesh.
    vs = [bm.verts.new((0.13, y, z)) for y, z in ((0.05, -2), (2, -2), (2, 2), (0.05, 2))]
    wall = bm.faces.new(vs)
    bm.normal_update()
    for f in bm.faces:
        f.select_set(f is not wall)
    bm.select_flush_mode()
    bmesh.update_edit_mesh(ob.data)
    CTX["n"] = len(bm.verts)
    snap('FACE')


def m1_check():
    ob = bpy.data.objects[CTX["g"]]
    bm = bmesh.from_edit_mesh(ob.data)
    xs = [v.co.x for v in bm.verts]
    bm.verts.ensure_lookup_table()
    ys = [v.co.y for v in bm.verts][:8]
    check("face_edit_own_mesh", abs(max(xs[:8]) - 0.13) < 1e-4 and abs(max(ys) - 0.12) < 1e-4 and
          max(xs[8:]) - min(xs[8:]) < 1e-6, (round(max(xs[:8]), 4), round(max(ys), 4)))


# T1: a modified, rotated and scaled target (the evaluated mesh counts).
def t1_setup():
    clear_scene()
    t = target()
    CTX["g"] = add_cube(t).name
    bpy.ops.mesh.primitive_plane_add(size=1, location=t - Vector((0, 0, 0.6)))
    p = bpy.context.active_object
    p.scale = (5, 5, 5)
    p.rotation_euler = (0, 0, 0.7)
    mod = p.modifiers.new("Solidify", 'SOLIDIFY')
    mod.thickness = 0.1
    mod.offset = 1.0
    p.modifiers.new("Array", 'ARRAY')
    p.select_set(False)
    # The top is at -0.6 + 0.1 * 5 = -0.1 below the target, exactly at the bottom of the cube.
    CTX["start"] = t.copy()
    snap('FACE')


def t1_check():
    d = bpy.data.objects[CTX["g"]].location - CTX["start"]
    check("face_modifier_scaled", near(d, (0.041, 0.027, 0.0)), vround(d))


# U1: menu commands change the settings of the scene.
def u1_cmd(value):
    return lambda: command(value)


def u1_check(name, use, elements):
    def fn():
        ts = bpy.context.scene.tool_settings
        ok = ts.use_snap == use and (not use or ts.snap_elements == elements)
        check(name, ok, (ts.use_snap, sorted(ts.snap_elements)))
    return fn


# B1: snap base "Center": the origin of the cube, not its corner.
def b1_setup():
    clear_scene()
    t = target()
    CTX["g"] = add_cube(t).name
    bpy.ops.object.empty_add(location=t + Vector((0.02, 0.0, 0.0)))
    bpy.context.active_object.select_set(False)
    CTX["start"] = t.copy()
    snap('VERTEX')
    bpy.context.scene.tool_settings.snap_target = 'CENTER'


def b1_check():
    d = bpy.data.objects[CTX["g"]].location - CTX["start"]
    check("snap_base_center", near(d, (0.02, 0.0, 0.0)), vround(d))
    for ob in [o for o in bpy.data.objects if o.type == 'EMPTY']:
        bpy.data.objects.remove(ob)
    snap(use=False)


# H: handles.
def h_setup(size, distance):
    def fn():
        clear_scene()
        ob = add_cube(CTX["loc"] + CTX["dir"] * distance + Vector((3, 0, 0)), size)
        ob.select_set(True)
        bpy.context.view_layer.objects.active = ob
        CTX["size"] = size
    return fn


def h_check(name):
    def fn():
        s = state()
        dist = (Vector(s["viewer"]) - Vector(s["center"])).length
        size = 0.15 * max(1.0, dist / 0.6)
        half = CTX["size"] / 2
        ok = s["visible"] == 1 and abs(s["size"] - size) < 1e-3
        info = {k: s[k] for k in ("size", "move", "scale", "ring")}
        if half < 3 * size:
            # Everything outside of the object.
            ok = ok and min(s["scale"] + s["move"] + s["ring"]) > half
        else:
            ok = ok and max(s["move"]) < 4 * size
        check(name, ok, (round(dist, 3), info))
    return fn


def h_pick_setup(size):
    def fn():
        """The Z arrow of a selected cube on the ray, the cube below it."""
        clear_scene()
        snap(use=False)
        ob = add_cube(target() - Vector((0, 0, 0.3)), size)
        ob.select_set(True)
        bpy.context.view_layer.objects.active = ob
        CTX["g"] = ob.name
    return fn


def h_pick_place():
    s = state()
    ob = bpy.data.objects[CTX["g"]]
    CTX["place"] = CTX.get("place", 0) + 1
    ob.location = target() - Vector((0, 0, s["move"][2]))
    CTX["start"] = ob.location.copy()


def h_pick_hover():
    s = state()
    check("handle_hover_arrow_z", s["hover_type"] == 5 and s["hover_handle"] == 2,
          (s["hover_type"], s["hover_handle"]))


def h_pick_check():
    d = bpy.data.objects[CTX["g"]].location - CTX["start"]
    check("handle_move_z_big_object", near(d, (0, 0, 0.05), 1e-3), vround(d))


def build():
    step(s_start, 6.0)
    step(s_pose, 0.5)
    step(e1_setup, 0.5); drag(E1); step(e1_held); step(grab(E1, True)); step(e1_check)
    step(f1_setup, 0.5); drag(F1); step(f1_held); step(grab(F1, True)); step(f1_check)
    F2 = Vector((0.041, 0.027, 0.08))
    step(f1_setup, 0.5); drag(F2); step(grab(F2, True)); step(f2_check)
    step(f3_setup, 0.5); S = Vector((0.005, 0.003, 0.004)); drag(S); step(grab(S, True)); step(f3_check)
    step(c1_setup, 0.5); drag(S); step(grab(S, True)); step(c1_check)
    I = Vector((0.12, 0.0, 0.07))
    step(i1_setup, 0.5); drag(I); step(grab(I, True)); step(i1_check)
    M = Vector((0.01, 0.02, 0.0))
    step(m1_setup, 0.5); drag(M); step(grab(M, True)); step(m1_check)
    step(t1_setup, 0.5); drag(F1); step(grab(F1, True)); step(t1_check)
    B = Vector((0.004, 0.003, 0.002))
    step(b1_setup, 0.5); drag(B); step(grab(B, True)); step(b1_check)
    step(u1_cmd(10000 + 32), 1.0); step(u1_check("menu_face", True, {'FACE'}))
    step(u1_cmd(20000 + 16), 1.0); step(u1_check("menu_extend_edge", True, {'FACE', 'EDGE'}))
    step(u1_cmd(20000 + 32), 1.0); step(u1_check("menu_extend_remove", True, {'EDGE'}))
    step(u1_cmd(10000 + 5), 1.0); step(u1_check("menu_vertex", True, {'VERTEX'}))
    step(u1_cmd(10000), 1.0); step(u1_check("menu_off", False, None))
    for name, size, dist in (("tiny", 0.02, 0.6), ("medium", 0.6, 0.6), ("far", 0.6, 5.0),
                             ("huge", 20.0, 5.0)):
        step(h_setup(size, dist), 0.8); step(h_check("handles_" + name))
    step(h_pick_setup(0.6), 0.8)
    for _ in range(4):
        step(h_pick_place, 0.8)
    step(h_pick_hover); H = Vector((0.1, 0.0, 0.05)); drag(H); step(grab(H, True)); step(h_pick_check)
    step(s_end, 0.5)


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
        log("EXCEPTION", getattr(fn, "__name__", fn), ex)
    return wait


bpy.ops.preferences.addon_enable(module="viewport_vr_preview")
build()
bpy.app.timers.register(driver, first_interval=2.0)
