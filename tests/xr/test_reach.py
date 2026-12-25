# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Grabbing what is not a mesh, multi-object editing, proportional objects, snapping.
PART=pick,points,pull,multi,prop,align,grid,inst,pullall,surface,pointcloud,instcenter,
shape,draw
KIND=<object types for "points">

See README.md.
"""
import os
import bpy
import bmesh
import json
import re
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
COMMAND_CURVE_THICKNESS, COMMAND_TRANSFORM_SIZE = 7000, 7001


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




import math
import numpy as np
O = (0.0, 0.0, 0.0)
PART = os.environ.get("PART", "pick,points,pull,multi,prop,align,grid,inst,cmd").split(",")
TOOL_HAND, TOOL_BRUSH, TOOL_PULL = 0, 1, 3
HOVER_POINT = 7
D = (0.1, 0.0, 0.0)


def near(a, b, eps=1e-3):
    return (Vector(a) - Vector(b)).length < eps


def ts():
    return bpy.context.scene.tool_settings


def fresh():
    if bpy.context.object and bpy.context.object.mode != 'OBJECT':
        bpy.ops.object.mode_set(mode='OBJECT')
    for ob in list(bpy.data.objects):
        bpy.data.objects.remove(ob)
    for coll in list(bpy.data.collections):
        bpy.data.collections.remove(coll)
    bpy.context.scene.camera = None
    t = ts()
    t.use_snap = False
    t.use_snap_align_rotation = False
    t.snap_elements = {'INCREMENT'}
    t.snap_target = 'CLOSEST'
    t.use_proportional_edit = False
    t.use_proportional_connected = False
    t.use_proportional_edit_objects = False
    t.proportional_edit_falloff = 'LINEAR'
    t.proportional_size = 1.0
    hand_tool(TOOL_HAND)


def hand_tool(tool):
    bpy.ops.wm.xr_debug_action(idname="", user_path="/user/hand/right", hand_tool=tool)


def undo_push():
    """Operators run from timers add no undo steps: mark the set-up state."""
    with bpy.context.temp_override(window=bpy.context.window_manager.windows[0]):
        bpy.ops.ed.undo_push(message="Test Setup")


def undo():
    with bpy.context.temp_override(window=bpy.context.window_manager.windows[0]):
        bpy.ops.ed.undo()


def setup(fn, edit=False):
    def run():
        fresh()
        fn()
        ob = bpy.context.view_layer.objects.active
        if edit:
            bpy.ops.object.mode_set(mode='EDIT')
            deselect()
        CTX["name"] = ob.name
        bpy.context.scene.camera = None
        bpy.context.view_layer.update()
        undo_push()
        CTX["before"] = snapshot()
    step(run, 1.0)


def deselect():
    ob = bpy.context.object
    if ob.type == 'MESH':
        bpy.ops.mesh.select_all(action='DESELECT')
    elif ob.type in {'CURVE', 'SURFACE'}:
        bpy.ops.curve.select_all(action='DESELECT')
    elif ob.type == 'LATTICE':
        bpy.ops.lattice.select_all(action='DESELECT')
    elif ob.type == 'META':
        bpy.ops.mball.select_all(action='DESELECT')
    elif ob.type == 'ARMATURE':
        bpy.ops.armature.select_all(action='DESELECT')
    elif ob.type == 'CURVES':
        bpy.ops.curves.select_all(action='DESELECT')
    elif ob.type == 'POINTCLOUD':
        bpy.ops.pointcloud.select_all(action='DESELECT')
    elif ob.type == 'GREASEPENCIL':
        bpy.ops.grease_pencil.select_all(action='DESELECT')


def points_of(ob):
    """Locations (world space) as in the edit mode, bones as head and tail."""
    m = ob.matrix_world
    if ob.type == 'MESH':
        if ob.mode == 'EDIT':
            return [m @ v.co for v in bmesh.from_edit_mesh(ob.data).verts]
        return [m @ v.co for v in ob.data.vertices]
    if ob.type in {'CURVE', 'SURFACE'}:
        cos = []
        for sp in ob.data.splines:
            cos += [m @ p.co.xyz for p in sp.points]
            for p in sp.bezier_points:
                cos += [m @ p.co, m @ p.handle_left, m @ p.handle_right]
        return cos
    if ob.type == 'LATTICE':
        ob.update_from_editmode()
        return [m @ p.co_deform for p in ob.data.points]
    if ob.type == 'META':
        return [m @ e.co for e in ob.data.elements]
    if ob.type == 'ARMATURE':
        bones = ob.data.edit_bones if ob.mode == 'EDIT' else ob.data.bones
        return [m @ co for b in bones for co in (b.head.copy(), b.tail.copy())]
    if ob.type == 'CURVES':
        return [m @ p.position for p in ob.data.points]
    if ob.type == 'POINTCLOUD':
        return [m @ p.co for p in ob.data.points]
    if ob.type == 'GREASEPENCIL':
        d = ob.data.layers[0].frames[0].drawing
        return [m @ p.position for s in d.strokes for p in s.points]
    return []


def snapshot():
    """Mesh data of an object in edit mode is read from the edit mesh, so no mode change."""
    return {ob.name: ([v.copy() for v in points_of(ob)], ob.matrix_world.copy()) for ob in bpy.data.objects}


def deltas(name=None):
    name = name or CTX["name"]
    now, old = points_of(bpy.data.objects[name]), CTX["before"][name][0]
    if len(now) != len(old):
        return [("count", len(old), len(now))]
    return [b - a for a, b in zip(old, now)]


def moved_points(name=None, eps=1e-4):
    ds = deltas(name)
    if ds and isinstance(ds[0], tuple):
        return ds
    return {i: tuple(round(x, 4) for x in d) for i, d in enumerate(ds) if d.length > eps}


def ob_moved(name=None):
    name = name or CTX["name"]
    bpy.context.view_layer.update()
    return bpy.data.objects[name].matrix_world.translation - CTX["before"][name][1].translation


def press():
    do(trigger=True)
    do(offset=(0.03, 0.0, 0.0))


def drag(d=D):
    press()
    do(offset=(0.03 + d[0], d[1], d[2]))


def release():
    do(trigger=False)
    do(offset=O)


def cancel():
    do(context=True)
    do(context=False)


def mesh_ob(name, verts, edges=(), faces=(), loc=None):
    me = bpy.data.meshes.new(name)
    me.from_pydata(verts, edges, faces)
    ob = bpy.data.objects.new(name, me)
    link(ob)
    ob.location = target() if loc is None else loc
    return ob


def link(ob, active=True):
    bpy.context.scene.collection.objects.link(ob)
    if active:
        bpy.context.view_layer.objects.active = ob


def side():
    """Horizontal, across the ray."""
    return CTX["dir"].cross(Vector((0, 0, 1))).normalized()


# --- Picking objects without a surface ----------------------------------------------------------

def add_light():
    ob = bpy.data.objects.new("Light", bpy.data.lights.new("Light", 'POINT'))
    link(ob)
    ob.location = target()


def add_empty():
    ob = bpy.data.objects.new("Empty", None)
    link(ob)
    ob.empty_display_size = 0.1
    ob.location = target()


def add_camera():
    ob = bpy.data.objects.new("Camera", bpy.data.cameras.new("Camera"))
    link(ob)
    ob.data.display_size = 0.2
    ob.location = target()


def make_armature(name="Armature"):
    bpy.ops.object.armature_add(enter_editmode=True, location=(0, 0, 0))
    ob = bpy.context.active_object
    ob.name = name
    arm = ob.data
    for eb in list(arm.edit_bones):
        arm.edit_bones.remove(eb)
    a = arm.edit_bones.new("A")
    a.head = target() - side() * 0.3
    a.tail = target()
    b = arm.edit_bones.new("B")
    b.head = a.tail
    b.tail = target() + side() * 0.3
    b.parent = a
    b.use_connect = True
    bpy.ops.object.mode_set(mode='OBJECT')
    ob.select_set(False)
    return ob


def make_curve(kind='POLY', name="Curve", loc=None, n=5):
    cu = bpy.data.curves.new(name, 'CURVE')
    cu.dimensions = '3D'
    sp = cu.splines.new(kind)
    pts = sp.bezier_points if kind == 'BEZIER' else sp.points
    pts.add(n - 1)
    for i, p in enumerate(pts):
        co = side() * 0.2 * (i - n // 2)
        if kind == 'BEZIER':
            p.co = co
            p.handle_left_type = p.handle_right_type = 'FREE'
            p.handle_left = co - side() * 0.05 + Vector((0, 0, 0.05))
            p.handle_right = co + side() * 0.05 - Vector((0, 0, 0.05))
        else:
            p.co = (*co, 1.0)
    ob = bpy.data.objects.new(name, cu)
    link(ob)
    ob.location = target() if loc is None else loc
    return ob


if "pick" in PART:
    for name, fn in (("light", add_light), ("empty", add_empty), ("camera", add_camera),
                     ("armature", make_armature), ("curve", make_curve)):
        setup(fn)
        expect(name + "_hover", hover=1)
        do(trigger=True)
        do(trigger=False)
        expect_fn(name + "_tap_selects", lambda st: (bpy.data.objects[CTX["name"]].select_get(), ""))
        drag()
        release()
        expect_fn(name + "_moves", lambda st: (near(ob_moved(), D), ob_moved()[:]))
    # A wall in front hides it.
    def hidden():
        add_light()
        bpy.ops.mesh.primitive_cube_add(size=0.2, location=CTX["loc"] + CTX["dir"] * 0.4)
        bpy.context.object.select_set(False)
    setup(hidden)
    do(trigger=True)
    do(trigger=False)
    expect_fn("wall_hides_light", lambda st: (not bpy.data.objects["Light"].select_get() and bpy.data.objects["Cube"].select_get(), ""))

# --- Points in edit mode ------------------------------------------------------------------------

def make_lattice():
    lt = bpy.data.lattices.new("Lattice")
    lt.points_u, lt.points_v, lt.points_w = 3, 1, 1
    ob = bpy.data.objects.new("Lattice", lt)
    link(ob)
    ob.location = target()
    ob.scale = (0.4, 0.4, 0.4)


def make_mball():
    mb = bpy.data.metaballs.new("Meta")
    for i in range(2):
        e = mb.elements.new()
        e.radius = 0.15
        e.co = side() * 0.5 * i
    ob = bpy.data.objects.new("Meta", mb)
    link(ob)
    ob.location = target()


def make_hair():
    cu = bpy.data.hair_curves.new("Hair")
    cu.add_curves([5])
    for i, p in enumerate(cu.points):
        p.position = side() * 0.2 * (i - 2)
    ob = bpy.data.objects.new("Hair", cu)
    link(ob)
    ob.location = target()


def make_gp():
    gp = bpy.data.grease_pencils.new("GP")
    d = gp.layers.new("L").frames.new(1).drawing
    d.add_strokes([5])
    for i, p in enumerate(d.strokes[0].points):
        p.position = side() * 0.2 * (i - 2)
        p.radius = 0.01
    ob = bpy.data.objects.new("GP", gp)
    link(ob)
    ob.location = target()


def make_surface(center=5):
    """4 x 4 control points across the ray, the one with the index `center` is hit."""
    bpy.ops.surface.primitive_nurbs_surface_surface_add(location=target())
    ob = bpy.context.active_object
    ob.name = "Surface"
    up = Vector((0, 0, 1))
    for i, p in enumerate(ob.data.splines[0].points):
        co = side() * 0.2 * (i % 4 - center % 4) + up * 0.2 * (i // 4 - center // 4)
        p.co = (*co, 1.0)
    return ob


def make_pointcloud():
    pc = bpy.data.pointclouds.new("Points")
    pc.resize(5)
    for i, p in enumerate(pc.points):
        p.co = side() * 0.2 * (i - 2)
        p.radius = 0.01
    ob = bpy.data.objects.new("Points", pc)
    link(ob)
    ob.location = target()


KINDS = {
    "surface": (make_surface, {5}),
    "pointcloud": (make_pointcloud, {2}),
    "poly": (make_curve, {2}),
    "bezier": (lambda: make_curve('BEZIER'), {6, 7, 8}),
    "lattice": (make_lattice, {1}),
    "mball": (make_mball, {0}),
    # The joint of both bones.
    "bones": (make_armature, {1, 2}),
    "hair": (make_hair, {2}),
    "gp": (make_gp, {2}),
}
KIND = [k for k in os.environ.get("KIND", ",".join(KINDS)).split(",")]


def exp_moved(d, idx):
    def fn(st):
        m = moved_points()
        ok = isinstance(m, dict) and set(m) == idx and all(near(v, d, 2e-3) for v in m.values())
        return ok, m
    return fn


if "points" in PART:
    for name in [k for k in KIND if k in KINDS]:
        fn, idx = KINDS[name]
        setup(fn, edit=True)
        expect(name + "_edit_hover", hover=HOVER_POINT, supported=1)
        drag()
        release()
        expect_fn(name + "_edit_moves", exp_moved(D, idx))
        step(undo, 1.0)
        expect_fn(name + "_edit_undo", lambda st: (moved_points() == {}, moved_points()))
        # Again, and cancel.
        drag((0.0, 0.0, 0.2))
        expect_fn(name + "_edit_again", exp_moved((0.0, 0.0, 0.2), idx))
        cancel()
        expect_fn(name + "_edit_cancel", lambda st: (moved_points(eps=1e-6) == {}, moved_points()))
        release()
    # Proportional along a curve: linear falloff over 0.4 = half for the neighbors at 0.2.
    def prop_curve():
        make_curve()
    setup(prop_curve, edit=True)
    def on():
        ts().use_proportional_edit = True
        ts().use_proportional_connected = True
        ts().proportional_size = 0.4
    step(on)
    drag()
    expect("curve_prop_visible", prop=1)
    release()
    expect_fn("curve_prop", lambda st: ((lambda m: set(m) == {1, 2, 3} and near(m[2], D, 2e-3) and near(m[1], (0.05, 0, 0), 2e-3) and near(m[3], (0.05, 0, 0), 2e-3))(moved_points()), moved_points()))
    # The brush selects what is in the sphere at the tip.
    def near_curve():
        make_curve(loc=CTX["loc"] + CTX["dir"] * 0.08)
    setup(near_curve, edit=True)
    step(lambda: hand_tool(TOOL_BRUSH), 1.0)
    do(trigger=True)
    do(trigger=False)
    expect_fn("curve_brush", lambda st: ([p.select for p in bpy.context.object.data.splines[0].points] == [False, False, True, False, False], [p.select for p in bpy.context.object.data.splines[0].points]))

# --- Puller on curves and bones -----------------------------------------------------------------

if "pull" in PART:
    def curve_end():
        make_curve(loc=target() - side() * 0.4)
    for name, fn, n0, n1 in (("curve", curve_end, 5, 6), ("bones", lambda: make_armature().location.__iadd__(-side() * 0.3), 4, 6)):
        setup(fn, edit=True)
        step(lambda: hand_tool(TOOL_PULL), 1.0)
        drag((0.0, 0.0, 0.1))
        cancel()
        release()
        expect_fn(name + "_pull_cancel", lambda st, n0=n0: (len(points_of(bpy.context.object)) == n0 and moved_points() == {}, moved_points()))
        drag((0.0, 0.0, 0.1))
        release()
        expect_fn(name + "_pull", lambda st, n1=n1: (len(points_of(bpy.context.object)) == n1 and near(points_of(bpy.context.object)[-1], target() + Vector((0, 0, 0.1)), 0.012), [v[:] for v in points_of(bpy.context.object)]))
        step(undo, 1.0)
        expect_fn(name + "_pull_undo", lambda st, n0=n0: (len(points_of(bpy.context.object)) == n0, len(points_of(bpy.context.object))))

# --- Several meshes in edit mode ----------------------------------------------------------------

def edit_two(select_all):
    def fn():
        bpy.ops.mesh.primitive_cube_add(size=0.25, location=target() + side() * 0.6)
        bpy.context.object.name = "B"
        bpy.ops.mesh.primitive_cube_add(size=0.25, location=target())
        bpy.context.object.name = "A"
        bpy.context.view_layer.objects.active = bpy.data.objects["B"]
        for n in "AB":
            bpy.data.objects[n].select_set(True)
        bpy.ops.object.mode_set(mode='EDIT')
        bpy.ops.mesh.select_mode(type='FACE')
        bpy.ops.mesh.select_all(action='SELECT' if select_all else 'DESELECT')
    return fn


def sel_faces(name):
    return sum(f.select for f in bmesh.from_edit_mesh(bpy.data.objects[name].data).faces)


if "multi" in PART:
    setup(edit_two(True))
    drag()
    release()
    expect_fn("multi_moves_both", lambda st: (all(len(moved_points(n)) == 8 and near(moved_points(n)[0], D) for n in "AB"), (moved_points("A"), moved_points("B"))))
    drag((0, 0, 0.2))
    cancel()
    release()
    expect_fn("multi_cancel", lambda st: (all(near(moved_points(n)[0], D) for n in "AB"), (moved_points("A"), moved_points("B"))))
    step(undo, 1.0)
    expect_fn("multi_undo", lambda st: (moved_points("A") == {} and moved_points("B") == {}, moved_points("A")))
    # Tapping a face of the object that is not active.
    setup(edit_two(False))
    expect("multi_hover", hover=4)
    do(trigger=True)
    do(trigger=False)
    expect_fn("multi_tap", lambda st: ((sel_faces("A"), sel_faces("B")) == (1, 0), (sel_faces("A"), sel_faces("B"))))
    drag()
    release()
    expect_fn("multi_moves_one", lambda st: (len(moved_points("A")) == 4 and moved_points("B") == {}, (moved_points("A"), moved_points("B"))))
    # Live tool on the object that is not active, cancel restores both.
    setup(edit_two(False))
    step(lambda: hand_tool(5), 1.0)
    drag()
    expect_fn("multi_stamp", lambda st: (len(bmesh.from_edit_mesh(bpy.data.objects["A"].data).verts) == 12, len(bmesh.from_edit_mesh(bpy.data.objects["A"].data).verts)))
    cancel()
    release()
    expect_fn("multi_stamp_cancel", lambda st: (moved_points("A") == {} and moved_points("B") == {}, (moved_points("A"), moved_points("B"))))
    # Proportional editing reaches the other mesh.
    setup(edit_two(False))
    def on2():
        ts().use_proportional_edit = True
        ts().proportional_size = 10.0
        ts().proportional_edit_falloff = 'CONSTANT'
    step(on2)
    drag()
    release()
    expect_fn("multi_prop", lambda st: (len(moved_points("A")) == 8 and len(moved_points("B")) == 8, (moved_points("A"), moved_points("B"))))

# --- Proportional editing in object mode --------------------------------------------------------

def row():
    for i, (n, d) in enumerate((("C0", 0.0), ("C1", 0.5), ("C2", 1.5))):
        bpy.ops.mesh.primitive_cube_add(size=0.2, location=target() + side() * d)
        bpy.context.object.name = n
        bpy.context.object.select_set(False)
    child = bpy.data.objects.new("Child", None)
    link(child, False)
    child.parent = bpy.data.objects["C1"]
    child.location = (0, 0, 0.3)
    bpy.context.view_layer.objects.active = bpy.data.objects["C0"]
    ts().use_proportional_edit_objects = True
    ts().proportional_size = 1.0


def row_moved():
    return {n: tuple(round(x, 4) for x in ob_moved(n)) for n in ("C0", "C1", "C2", "Child")}


def row_is(a, b, c, child=None):
    child = b if child is None else child
    def fn(st):
        m = row_moved()
        return all(near(m[k], v, 3e-3) for k, v in (("C0", a), ("C1", b), ("C2", c), ("Child", child))), m
    return fn


if "prop" in PART:
    setup(row)
    drag()
    expect("prop_visible", prop=1)
    expect_fn("prop_objects", row_is(D, (0.05, 0, 0), O))
    release()
    expect("prop_hidden_after", prop=0)
    step(undo, 1.0)
    expect_fn("prop_undo", row_is(O, O, O))
    setup(row)
    drag()
    # The stick makes it bigger until the last cube follows too.
    step(lambda: bpy.ops.wm.xr_debug_gesture(stick_on=True, stick=(0, 1)), 1.0)
    step(lambda: None, 1.5)
    step(lambda: None, 1.5)
    step(lambda: None, 1.5)
    step(lambda: bpy.ops.wm.xr_debug_gesture(stick_on=True, stick=(0, 0)), 1.0)
    def bigger(st):
        s, m = ts().proportional_size, row_moved()
        f = lambda d: max(0.0, 1 - d / s) * 0.1
        return s > 1.05 and near(m["C1"], (f(0.5), 0, 0), 3e-3) and near(m["C2"], (f(1.5), 0, 0), 3e-3), (s, m)
    expect_fn("prop_stick", bigger)
    cancel()
    expect_fn("prop_cancel", row_is(O, O, O))
    release()
    step(lambda: bpy.ops.wm.xr_debug_gesture(stick_on=False), 0.5)

# --- Snapping -----------------------------------------------------------------------------------

def wall():
    """A big face in the direction of the movement (+X), turned by 30 degrees."""
    bpy.ops.mesh.primitive_plane_add(size=1.0, location=target() + Vector((0.3, 0, 0)), rotation=(0, math.radians(-60), 0))
    bpy.context.object.name = "Wall"
    bpy.context.object.select_set(False)
    bpy.ops.mesh.primitive_cube_add(size=0.1, location=target())
    bpy.context.object.name = "C"
    bpy.context.object.select_set(False)
    ts().use_snap = True
    ts().snap_elements = {'FACE'}
    ts().use_snap_align_rotation = True


def z_axis(name):
    bpy.context.view_layer.update()
    return bpy.data.objects[name].matrix_world.to_3x3() @ Vector((0, 0, 1))


if "align" in PART:
    setup(wall)
    drag((0.24, 0, 0))
    expect("align_snapped", snapped=1)
    expect_fn("align_z_is_normal", lambda st: (abs(abs(z_axis("C").normalized().dot(z_axis("Wall").normalized())) - 1) < 1e-4, (z_axis("C")[:], z_axis("Wall")[:])))
    def on_wall(st):
        w = bpy.data.objects["Wall"]
        ds = [(p - w.matrix_world.translation).dot(z_axis("Wall")) for p in points_of(bpy.data.objects["C"])]
        return min(abs(d) for d in ds) < 1e-4, ds
    expect_fn("align_touches", on_wall)
    do(offset=(0.05, 0, 0))
    expect_fn("align_back", lambda st: (near(z_axis("C"), (0, 0, 1)), z_axis("C")[:]))
    release()
    setup(lambda: (wall(), setattr(ts(), "use_snap_align_rotation", False)))
    drag((0.24, 0, 0))
    expect_fn("align_off", lambda st: (st["snapped"] == 1 and near(z_axis("C"), (0, 0, 1)), (st["snapped"], z_axis("C")[:])))
    release()

if "grid" in PART:
    def grid():
        bpy.ops.mesh.primitive_cube_add(size=0.25, location=target() + Vector((0.013, 0.017, 0.021)))
        bpy.context.object.name = "C"
        bpy.context.object.select_set(False)
        ts().use_snap = True
        ts().snap_elements = {'GRID'}
    def on_grid(st):
        bpy.context.view_layer.update()
        co = bpy.data.objects["C"].matrix_world.translation
        return all(abs(x * 10 - round(x * 10)) < 1e-3 for x in co) and (co - target()).length < 0.4, co[:]
    setup(grid)
    drag((0.23, 0.0, 0.11))
    expect_fn("grid_absolute", on_grid)
    release()
    expect_fn("grid_stays", on_grid)
    # Increments are relative.
    setup(lambda: (grid(), setattr(ts(), "snap_elements", {'INCREMENT'})))
    drag((0.23, 0.0, 0.11))
    expect_fn("increment_relative", lambda st: (near(ob_moved("C"), (0.2, 0, 0.1)), ob_moved("C")[:]))
    release()

if "inst" in PART:
    def inst():
        coll = bpy.data.collections.new("Src")
        me = bpy.data.meshes.new("Src")
        # Flat, and no vertex at the origin of the empty: that is a target of its own.
        me.from_pydata([(0, 0, 0), (0, 0, 0.2), (0.2, 0, 0)], [], [(0, 1, 2)])
        coll.objects.link(bpy.data.objects.new("SrcOb", me))
        e = bpy.data.objects.new("Inst", None)
        e.instance_type = 'COLLECTION'
        e.instance_collection = coll
        link(e)
        e.location = target() + Vector((0.4, 0, -0.2))
        bpy.ops.mesh.primitive_cube_add(size=0.1, location=target())
        bpy.context.object.name = "C"
        bpy.context.object.select_set(False)
        ts().use_snap = True
        ts().snap_elements = {'VERTEX'}
    setup(inst)
    drag((0.33, 0.04, 0.04))
    expect("inst_snapped", snapped=1)
    expect_fn("inst_vertex", lambda st: (min((p - (target() + Vector((0.4, 0, 0)))).length for p in points_of(bpy.data.objects["C"])) < 1e-4, ob_moved("C")[:]))
    release()
    # The instance itself can be tapped and moved.
    def inst2():
        inst()
        bpy.data.objects.remove(bpy.data.objects["C"])
        ts().use_snap = False
        bpy.data.objects["Inst"].location = target() - Vector((0.05, 0, 0.05))
        me = bpy.data.meshes["Src"]
        bpy.context.view_layer.objects.active = bpy.data.objects["Inst"]
    setup(inst2)
    expect("inst_hover", hover=1)
    drag()
    release()
    expect_fn("inst_moves", lambda st: (near(ob_moved("Inst"), D), ob_moved("Inst")[:]))

# --- Pulling several neighboring points, cancelled: everything as before ---------------------------

def select_all_points():
    ob = bpy.context.object
    {'CURVE': bpy.ops.curve, 'SURFACE': bpy.ops.curve, 'CURVES': bpy.ops.curves,
     'GREASEPENCIL': bpy.ops.grease_pencil, 'ARMATURE': bpy.ops.armature}[ob.type].select_all(action='SELECT')


def strands():
    ob = bpy.context.object
    if ob.type in {'CURVE', 'SURFACE'}:
        return [len(sp.bezier_points) or len(sp.points) for sp in ob.data.splines]
    if ob.type == 'CURVES':
        return [c.points_length for c in ob.data.curves]
    if ob.type == 'GREASEPENCIL':
        return [len(st.points) for st in ob.data.layers[0].frames[0].drawing.strokes]
    return [len(ob.data.edit_bones)]


def make_curve_keys():
    ob = make_curve('BEZIER')
    ob.shape_key_add(name="Basis")
    ob.shape_key_add(name="Key")


if "pullall" in PART:
    for name, fn in (("poly", make_curve), ("bezier", lambda: make_curve('BEZIER')), ("keys", make_curve_keys),
                     ("hair", make_hair), ("gp", make_gp), ("bones", make_armature)):
        setup(fn, edit=True)
        step(select_all_points)
        step(lambda: CTX.update(strands=strands()), 0.05)
        step(lambda: hand_tool(TOOL_PULL), 1.0)
        drag()
        # Bones: also with all of them selected new ones are added.
        expect_fn(name + "_pullall_extruded", lambda st: (strands() != CTX["strands"], (CTX["strands"], strands())))
        cancel()
        release()
        expect_fn(name + "_pullall_cancelled", lambda st: (strands() == CTX["strands"] and moved_points() == {}, (CTX["strands"], strands(), moved_points())))
        # The edit mesh is intact: works again and can be left.
        drag()
        release()
        expect_fn(name + "_pullall_again", lambda st: (strands() != CTX["strands"], strands()))
        step(lambda: bpy.ops.object.mode_set(mode='OBJECT'), 1.0)

# --- Surfaces: a row of control points is pulled, the points and duplicates of a point cloud -------

if "surface" in PART:
    def surface_row():
        ob = bpy.context.object
        for i, p in enumerate(ob.data.splines[0].points):
            p.select = i >= 12

    def size_uv():
        sp = bpy.context.object.data.splines[0]
        return sp.point_count_u, sp.point_count_v

    setup(lambda: make_surface(13), edit=True)
    step(surface_row)
    step(undo_push)
    step(lambda: hand_tool(TOOL_PULL), 1.0)
    drag((0.0, 0.0, 0.1))
    expect_fn("surface_pull_extruded", lambda st: (size_uv() == (4, 5), size_uv()))
    cancel()
    release()
    expect_fn("surface_pull_cancelled", lambda st: (size_uv() == (4, 4) and moved_points() == {}, (size_uv(), moved_points())))
    drag((0.0, 0.0, 0.1))
    release()
    expect_fn("surface_pull", lambda st: (size_uv() == (4, 5), size_uv()))
    step(undo, 1.0)
    expect_fn("surface_pull_undo", lambda st: (size_uv() == (4, 4), size_uv()))
    # What can't be extruded is not changed.
    step(lambda: bpy.ops.curve.select_all(action='SELECT'))
    drag((0.0, 0.0, 0.1))
    cancel()
    release()
    expect_fn("surface_pull_all_cancelled", lambda st: (size_uv() == (4, 4) and moved_points() == {}, (size_uv(), moved_points())))
    step(lambda: bpy.ops.object.mode_set(mode='OBJECT'), 1.0)
    expect_fn("surface_object_mode", lambda st: (len(points_of(bpy.context.object)) == 16, len(points_of(bpy.context.object))))

if "pointcloud" in PART:
    COMMAND_DUPLICATE = 6
    setup(make_pointcloud, edit=True)
    do(trigger=True)
    do(trigger=False)
    step(lambda: bpy.ops.wm.xr_debug_gesture(command=COMMAND_DUPLICATE), 1.0)
    expect_fn("pointcloud_duplicate", lambda st: (len(points_of(bpy.context.object)) == 6, len(points_of(bpy.context.object))))
    drag()
    release()
    step(lambda: bpy.ops.wm.xr_debug_gesture(command=COMMAND_DELETE), 1.0)
    expect_fn("pointcloud_delete", lambda st: (len(points_of(bpy.context.object)) == 5, len(points_of(bpy.context.object))))
    step(undo, 1.0)
    step(undo, 1.0)
    step(undo, 1.0)
    expect_fn("pointcloud_undo", lambda st: (moved_points() == {}, moved_points()))
    # Tap and move the object itself.
    setup(make_pointcloud)
    drag()
    release()
    expect_fn("pointcloud_object", lambda st: (near(ob_moved(), D), ob_moved()[:]))

    def make_surface_middle():
        # The surface itself only covers the area between the four control points in the middle.
        make_surface().location += (side() + Vector((0, 0, 1))) * -0.1

    setup(make_surface_middle)
    drag()
    release()
    expect_fn("surface_object", lambda st: (near(ob_moved(), D), ob_moved()[:]))

# --- Instances whose mesh changes while something snaps to its centers ----------------------------

if "instcenter" in PART:
    def src_shape(n):
        """n triangles in a row along X, only the first one is in reach."""
        me = bpy.data.meshes["Src"]
        me.clear_geometry()
        verts, faces = [], []
        for i in range(n):
            x = i * 1.0 + 0.03 * (n % 3)
            faces.append((len(verts), len(verts) + 1, len(verts) + 2))
            verts += [(x, 0.01, 0), (x, -0.01, 0.12), (x + 0.12, 0, 0)]
        me.from_pydata(verts, [], faces)
        me.update()

    def inst_center():
        coll = bpy.data.collections.new("Src")
        for me in list(bpy.data.meshes):
            if me.name == "Src":
                bpy.data.meshes.remove(me)
        me = bpy.data.meshes.new("Src")
        coll.objects.link(bpy.data.objects.new("SrcOb", me))
        src_shape(1)
        e = bpy.data.objects.new("Inst", None)
        e.instance_type = 'COLLECTION'
        e.instance_collection = coll
        link(e)
        e.location = target() + Vector((0.4, 0, 0))
        bpy.ops.mesh.primitive_cube_add(size=0.1, location=target())
        bpy.context.object.name = "P"
        ts().snap_elements = {'FACE_MIDPOINT'}
        ts().snap_target = 'CENTER'
        ts().use_snap = True
    setup(inst_center)
    press()
    for k, n in enumerate((1, 7, 2, 40, 1, 9, 300, 4, 1, 20, 2, 5)):
        step(lambda n=n: src_shape(n), 0.7)
        do(offset=(0.03 + 0.4 + 0.04 + 0.03 * (n % 3) + 0.01 + 0.001 * (k % 2), 0.0, 0.05))
        def snapped_right(st, n=n):
            bpy.context.view_layer.update()
            want = target() + Vector((0.4 + 0.03 * (n % 3) + 0.04, 0, 0.04))
            got = bpy.data.objects["P"].matrix_world.translation
            return (got - want).length < 2e-3 and st["snapped"] == 1, ((got - want)[:], st["snapped"])
        expect_fn("center_%d_%d" % (k, n), snapped_right)
    release()

# --- Ended from outside: the cancel callbacks -----------------------------------------------------

if "ext" in PART:
    def external():
        bpy.ops.wm.xr_debug_cancel()
    setup(row)
    drag()
    step(external)
    release()
    expect_fn("ext_objects", row_is(O, O, O))
    setup(make_curve, edit=True)
    drag()
    step(external)
    release()
    expect_fn("ext_points", lambda st: (moved_points() == {}, moved_points()))
    setup(lambda: make_curve(loc=target() - side() * 0.4), edit=True)
    step(lambda: hand_tool(TOOL_PULL), 1.0)
    drag((0.0, 0.0, 0.1))
    step(external)
    release()
    expect_fn("ext_extrude", lambda st: (moved_points() == {}, moved_points()))
    setup(edit_two(False))
    step(lambda: hand_tool(5), 1.0)
    drag()
    step(external)
    release()
    expect_fn("ext_stamp", lambda st: (moved_points("A") == {} and moved_points("B") == {}, (moved_points("A"), moved_points("B"))))
    setup(row)
    drag()
    release()
    expect_fn("ext_works_again", row_is(D, (0.05, 0, 0), O))

# --- Many objects ---------------------------------------------------------------------------------

if "many" in PART:
    def many():
        row()
        ts().use_proportional_edit_objects = os.environ.get("MANY_PROP") == "1"
        coll = bpy.data.collections.new("Src")
        coll.objects.link(bpy.data.objects["C2"])
        for i in range(1000):
            e = bpy.data.objects.new("E%d" % i, None)
            link(e, False)
            e.empty_display_size = 0.05
            e.location = target() + Vector((i % 50 - 25, 3 + i // 50, 0)) * 0.3
            if i % 2:
                e.instance_type = 'COLLECTION'
                e.instance_collection = coll
        for i in range(100):
            ob = bpy.data.objects.new("L%d" % i, bpy.data.lights.new("L", 'POINT'))
            link(ob, False)
            ob.location = target() + Vector((i % 10, 12, i // 10)) * 0.3
    setup(many)
    press()
    step(lambda: CTX.update(t=time.time(), u=inp()["updates"]), 0.05)
    for k in range(20):
        STEPS.append((lambda k=k: inp(offset=(0.03 + 0.005 * k, 0.0, 0.0)), 0.05))
    do(offset=(0.13, 0.0, 0.0))
    expect_fn("many_rate", lambda st: (True, "%.0f ms per update" % ((time.time() - CTX["t"]) / max(1, st["updates"] - CTX["u"]) * 1000)))
    release()
    expect_fn("many_moves", lambda st: (near(ob_moved("C0"), D), ob_moved("C0")[:]))

# --- Pictures -------------------------------------------------------------------------------------

if "look" in PART:
    import subprocess

    def shot(name):
        def fn():
            wid = subprocess.run("xdotool search --name Monado", shell=True, capture_output=True, text=True).stdout.split()
            subprocess.run("xdotool windowraise %s; sleep 0.5; import -window %s %s/%s.png" % (wid[0], wid[0], os.environ["XR_STATE_DIR"], name), shell=True)
        step(fn, 1.0)
    setup(add_camera)
    shot("camera")
    setup(lambda: make_curve('BEZIER'), edit=True)
    do(trigger=True)
    do(trigger=False)
    shot("curve")
    setup(row)
    drag((0.0, 0.0, 0.1))
    shot("prop_objects")
    release()
    do(menu=105)
    shot("snap_menu")

if "cmd" in PART:
    def command(n):
        step(lambda: bpy.ops.wm.xr_debug_gesture(command=n), 1.0)
    setup(make_curve, edit=True)
    do(trigger=True)
    do(trigger=False)
    command(6)
    expect_fn("cmd_duplicate", lambda st: (len(points_of(bpy.context.object)) == 6, len(points_of(bpy.context.object))))
    command(5)
    expect_fn("cmd_delete", lambda st: (len(points_of(bpy.context.object)) == 5, len(points_of(bpy.context.object))))
    # Read the number from the sources, it changes with the list of commands.
    names = open(os.environ["BLENDER_SRC"] +
                 "/source/blender/windowmanager/xr/intern/wm_xr_intern.hh").read()
    names = re.sub(r"/\*.*?\*/", "", names[names.index("XR_UI_COMMAND_NONE = 0"):], flags=re.S)
    names = [n.strip() for n in names.split(",")]
    command(names.index("XR_UI_COMMAND_SNAP_ALIGN_ROTATION"))
    expect_fn("cmd_align", lambda st: (ts().use_snap_align_rotation, ""))


# --- X-axis mirror of bones, circles of metaball elements ----------------------------------------

if "mirror" in PART:
    def mirrored_bones():
        bpy.ops.object.armature_add(enter_editmode=True, location=(0, 0, 0))
        ob = bpy.context.active_object
        ob.name = "Armature"
        for eb in list(ob.data.edit_bones):
            ob.data.edit_bones.remove(eb)
        for name, x in (("Arm.L", 0.4), ("Arm.R", -0.4)):
            eb = ob.data.edit_bones.new(name)
            eb.head = (x, 0, 0)
            eb.tail = (x, 0, 0.2)
        bpy.ops.object.mode_set(mode='OBJECT')
        ob.location = target() - Vector((0.4, 0, 0))
        ob.data.use_mirror_x = True
        return ob
    setup(mirrored_bones, edit=True)
    drag()
    expect_fn("bones_mirror", lambda st: ((lambda m: set(m) == {0, 2} and near(m[0], D) and near(m[2], (-0.1, 0, 0)))(moved_points()), moved_points()))
    cancel()
    expect_fn("bones_mirror_cancel", lambda st: (moved_points(eps=1e-6) == {}, moved_points()))
    release()
    for relative in (False, True):
        def posed(relative=relative):
            ob = mirrored_bones()
            bpy.ops.object.mode_set(mode='POSE')
            ob.pose.use_mirror_x = True
            ob.pose.use_mirror_relative = relative
            for pb in ob.pose.bones:
                pb.rotation_mode = 'XYZ'
            if relative:
                ob.pose.bones["Arm.R"].location = (0, 0.05, 0)
            bpy.ops.pose.select_all(action='DESELECT')
        def heads():
            bpy.context.view_layer.update()
            ob = bpy.context.object
            return [ob.pose.bones[n].head.copy() for n in ("Arm.L", "Arm.R")]
        n = "pose_mirror%s" % ("_relative" if relative else "")
        setup(posed)
        step(lambda: CTX.__setitem__("heads", heads()))
        drag()
        def moves(st):
            l, r = [a - b for a, b in zip(heads(), CTX["heads"])]
            return near(l, D, 5e-3) and near(r, (-l.x, l.y, l.z)), (l[:], r[:])
        expect_fn(n, moves)
        cancel()
        expect_fn(n + "_cancel", lambda st: (all(near(a, b, 1e-6) for a, b in zip(heads(), CTX["heads"])), heads()))
        release()

if "circle" in PART:
    for name, dist, attr in (("radius", 0.15, 0), ("stiffness", 0.15 * math.atan(2.0) * 2 / math.pi, 1)):
        def ball(dist=dist):
            make_mball()
            e = bpy.data.objects["Meta"].data.elements[0]
            e.stiffness = 2.0
            bpy.data.objects["Meta"].location = target() + side() * dist
        setup(ball, edit=True)
        expect(name + "_hover", hover=HOVER_POINT)
        # Pull with both hands to twice the distance.
        press()
        do(offset=O)
        do(left_trigger=True)

        def hands():
            xr = bpy.context.window_manager.xr_session_state
            a, b = [Vector(xr.controller_aim_location_get(bpy.context, i)) for i in range(2)]
            inp(offset=tuple(b - a))
        step(hands, 1.0)

        def scaled(st, attr=attr):
            e = bpy.data.objects["Meta"].data.elements[0]
            got = (e.radius / 0.15, e.stiffness / 2.0)
            return near((*got, 0), (2.0, 1.0, 0) if attr == 0 else (1.0, 2.0, 0), 0.06), got
        expect_fn(name + "_circle_chosen", scaled)
        cancel()

        def restored(st):
            e = bpy.data.objects["Meta"].data.elements[0]
            return near((e.radius, e.stiffness, 0), (0.15, 2.0, 0), 1e-5), (e.radius, e.stiffness)
        expect_fn(name + "_circle_cancel", restored)
        do(trigger=False, left_trigger=False)
        do(offset=O)


if "merge" in PART:
    for split in (False, True):
        def verts(split=split):
            # A vertex in the middle of four triangles, and a loose one where it goes.
            mesh_ob("Mesh", [(0, 0, 0), D, (-0.06, 0, -0.06), (0.06, 0, -0.06), (0.06, 0, 0.06), (-0.06, 0, 0.06)], [],
                    [(0, 2, 3), (0, 3, 4), (0, 4, 5), (0, 5, 2)])
            ts().use_mesh_automerge = True
            ts().use_mesh_automerge_and_split = split
        setup(verts, edit=True)
        drag()
        release()
        def merged(st):
            bm = bmesh.from_edit_mesh(bpy.context.object.data)
            ts().use_mesh_automerge = False
            return sum(near(v.co, D) for v in bm.verts) == 1 and len(bm.faces) >= 4, (len(bm.verts), len(bm.faces), [v.co[:] for v in bm.verts], ts().double_threshold)
        expect_fn("auto_merge%s" % ("_split" if split else ""), merged)
        step(undo, 1.0)
        expect_fn("auto_merge_undo", lambda st: (moved_points() == {}, moved_points()))

if "autoik" in PART:
    PULL = (0.05, 0.0, -0.1)

    def chain():
        bpy.ops.object.armature_add(enter_editmode=True, location=(0, 0, 0))
        ob = bpy.context.active_object
        ob.name = "Armature"
        eds = ob.data.edit_bones
        for eb in list(eds):
            eds.remove(eb)
        pts = [Vector(p) for p in ((0, 0, -0.65), (0.05, 0, -0.4), (0, 0, -0.15), (0, 0, 0.15))]
        for n, a, b in zip("ABC", pts, pts[1:]):
            eb = eds.new(n)
            eb.head, eb.tail = a, b
            if n != "A":
                eb.parent = eds[chr(ord(n) - 1)]
                eb.use_connect = True
        bpy.ops.object.mode_set(mode='POSE')
        ob.location = target()
        ob.pose.use_auto_ik = True
        bpy.ops.pose.select_all(action='DESELECT')

    def joints():
        bpy.context.view_layer.update()
        ob = bpy.context.object
        return [ob.pose.bones[n].tail.copy() for n in "ABC"]

    def pulled(st):
        now = [a - b for a, b in zip(joints(), CTX["joints"])]
        ob = bpy.context.object
        cons = sum(len(pb.constraints) for pb in ob.pose.bones)
        ok = near(now[2], PULL, 0.01) and now[0].length > 0.005 and cons == (0 if CTX["released"] else 1)
        return ok, ([v[:] for v in now], cons)
    setup(chain)
    step(lambda: CTX.update(joints=joints(), released=False))
    drag(PULL)
    expect_fn("auto_ik_pulls_the_chain", pulled)
    release()
    step(lambda: CTX.update(released=True))
    expect_fn("auto_ik_keeps_the_pose", pulled)
    expect_fn("auto_ik_turned_all_bones", lambda st: (all(not pb.matrix_basis.is_identity for pb in bpy.context.object.pose.bones), None))
    step(undo, 1.0)
    unmoved = lambda st: (all(near(a, b, 1e-5) for a, b in zip(joints(), CTX["joints"])) and not any(pb.constraints for pb in bpy.context.object.pose.bones), joints())
    expect_fn("auto_ik_undo", unmoved)
    drag(PULL)
    cancel()
    expect_fn("auto_ik_cancel", unmoved)
    release()

# --- Shape of curves and bones --------------------------------------------------------------------

def roll(angle):
    """Turn the right hand around the ray."""
    step(lambda: bpy.ops.wm.xr_debug_gesture(roll=angle), 1.0)


def two_hands(factor=2.0):
    """Pull with both hands to `factor` times the distance."""
    press()
    do(offset=O)
    do(left_trigger=True)

    def hands():
        xr = bpy.context.window_manager.xr_session_state
        a, b = [Vector(xr.controller_aim_location_get(bpy.context, i)) for i in range(2)]
        inp(offset=tuple((b - a) * (factor - 1.0)))
    step(hands, 1.0)


def two_hands_release():
    do(trigger=False, left_trigger=False)
    do(offset=O)


def knots(attr):
    """Radius or tilt of all control points."""
    ob = bpy.context.object
    if ob.type == 'GREASEPENCIL':
        return [getattr(p, attr) for s in ob.data.layers[0].frames[0].drawing.strokes for p in s.points]
    if ob.type == 'CURVES':
        layer = ob.data.attributes.get(attr)
        return [v.value for v in layer.data] if layer else [0.0] * len(ob.data.points)
    return [getattr(p, attr) for sp in ob.data.splines for p in (sp.bezier_points or sp.points)]


def exp_knots(name, attr, expected, eps=0.03):
    def fn(st):
        got = knots(attr)
        want = expected() if callable(expected) else expected
        return len(got) == len(want) and all(abs(a - b) <= eps * max(1e-3, abs(b), abs(max(want))) for a, b in zip(got, want)), [round(v, 4) for v in got]
    expect_fn(name, fn)


def make_forward_curve(kind='POLY'):
    """Along the ray, so that turning the wrist turns around the curve."""
    ob = make_curve(kind, n=3)
    sp = ob.data.splines[0]
    for i, p in enumerate(sp.bezier_points or sp.points):
        co = CTX["dir"] * 0.15 * i
        if kind == 'BEZIER':
            p.co = co
            p.handle_left = co - CTX["dir"] * 0.05
            p.handle_right = co + CTX["dir"] * 0.05
        else:
            p.co = (*co, 1.0)
    return ob


def make_forward_hair():
    make_hair()
    for i, p in enumerate(bpy.data.objects["Hair"].data.points):
        p.position = CTX["dir"] * 0.15 * i


if "shape" in PART:
    def hair_radius():
        make_hair()
        attr = bpy.data.objects["Hair"].data.attributes.new("radius", 'FLOAT', 'POINT')
        attr.data.foreach_set("value", [0.01] * 5)
    for name, fn, base, num in (("poly", make_curve, 1.0, 5), ("bezier", lambda: make_curve('BEZIER'), 1.0, 5),
                                ("hair", hair_radius, 0.01, 5), ("gp", make_gp, 0.01, 5)):
        # GP and hair radius: 0.01, no matter which point is hit only one is changed.
        setup(fn, edit=True)
        two_hands()
        want = [base * (2.0 if i == num // 2 else 1.0) for i in range(num)]
        exp_knots("radius_%s" % name, "radius", want, 0.06)
        cancel()
        exp_knots("radius_%s_cancel" % name, "radius", [base] * num)
        two_hands_release()
        if name == "bezier":
            two_hands()
            two_hands_release()
            exp_knots("radius_kept", "radius", want, 0.06)
            step(undo, 1.0)
            exp_knots("radius_undo", "radius", [base] * num)

    # Several points: their distances scale, the radius only if chosen in the menu.
    for on in (False, True):
        def both():
            make_curve('POLY')
        setup(both, edit=True)
        step(lambda: bpy.ops.curve.select_all(action='SELECT'))
        if on:
            do(menu=COMMAND_TRANSFORM_SIZE)
        two_hands()
        exp_knots("radius_all_%s" % ("menu" if on else "off"), "radius", [2.0 if on else 1.0] * 5, 0.06)

        def spread(st):
            cos = points_of(bpy.context.object)
            return abs((cos[4] - cos[0]).length - 1.6) < 0.1, (cos[4] - cos[0]).length
        expect_fn("scale_all_%s" % on, spread)
        cancel()
        two_hands_release()
        if on:
            do(menu=COMMAND_TRANSFORM_SIZE)

    # The wrist turns the tilt.
    for name, fn, num in (("poly", make_forward_curve, 3), ("bezier", lambda: make_forward_curve('BEZIER'), 3),
                          ("hair", make_forward_hair, 5)):
        setup(fn, edit=True)
        drag()
        roll(10.0)
        exp_knots("tilt_%s_threshold" % name, "tilt", [0.0] * num, 0.01)
        roll(60.0)

        def tilted(st):
            t = knots("tilt")
            turned = [v for v in t if abs(v) > 1e-3]
            return len(turned) == 1 and abs(turned[0] - math.radians(45.0)) < 0.05, [round(math.degrees(v), 1) for v in t]
        expect_fn("tilt_%s" % name, tilted)
        # It goes on beyond half a turn: 200 degrees.
        roll(-160.0)
        expect_fn("tilt_%s_beyond_half" % name, lambda st: (abs(sum(knots("tilt")) - math.radians(185.0)) < 0.05, [round(math.degrees(v), 1) for v in knots("tilt")]))
        roll(60.0)
        if name == "hair":
            cancel()
            exp_knots("tilt_cancel", "tilt", [0.0] * num, 0.01)
            release()
        else:
            release()
            expect_fn("tilt_%s_kept" % name, tilted)
        roll(0.0)

    # The surface really turns with the hand.
    def ribbon():
        ob = make_forward_curve()
        ob.data.extrude = 0.05
        ob.data.twist_mode = 'MINIMUM'

    def edge():
        dg = bpy.context.evaluated_depsgraph_get()
        me = bpy.context.object.evaluated_get(dg).to_mesh()
        vs = sorted((v.co.copy() for v in me.vertices), key=lambda v: v.length)[:2]
        return (vs[1] - vs[0]).normalized()
    setup(ribbon, edit=True)
    step(lambda: CTX.update(edge=edge()))
    drag((0.0, 0.0, 0.0))  # The direction of the curve stays.
    roll(60.0)

    def turned(st):
        a, b = CTX["edge"], edge()
        angle = math.degrees(math.atan2(a.cross(b).dot(CTX["dir"]), a.dot(b)))
        # Either end of the edge can come first.
        return min(abs(angle - 45.0), abs(angle + 135.0)) < 3.0, angle
    expect_fn("tilt_turns_with_hand", turned)
    release()
    roll(0.0)

    # Proportional: the neighbors get a part of the radius.
    def prop_curve():
        make_curve('POLY')
        ts().use_proportional_edit = True
        ts().proportional_size = 0.4
    setup(prop_curve, edit=True)
    two_hands()

    def partial(st):
        r = knots("radius")
        return abs(r[2] - 2.0) < 0.12 and 1.1 < r[1] < 1.9 and abs(r[1] - r[3]) < 0.02 and abs(r[0] - 1.0) < 0.02, [round(v, 3) for v in r]
    expect_fn("radius_proportional", partial)
    cancel()
    exp_knots("radius_proportional_cancel", "radius", [1.0] * 5)
    two_hands_release()

    # Roll of a bone, mirrored to the other side.
    def pair():
        ob = make_armature()
        ob.location = target() - Vector((0.3, 0, 0))
        bpy.ops.object.mode_set(mode='EDIT')
        eds = ob.data.edit_bones
        for eb in list(eds):
            eds.remove(eb)
        for name, x in (("Arm.L", 0.3), ("Arm.R", -0.3)):
            eb = eds.new(name)
            eb.head = Vector((x, 0, 0))
            eb.tail = eb.head + Vector((0, 0.3, 0))
            eb.roll = 0.0
        ob.data.use_mirror_x = True

    def select_arm():
        for eb in bpy.context.object.data.edit_bones:
            eb.select = eb.select_head = eb.select_tail = eb.name == "Arm.L"
        bpy.context.object.data.edit_bones.active = bpy.context.object.data.edit_bones["Arm.L"]

    def rolls():
        return [math.degrees(bpy.context.object.data.edit_bones[n].roll) for n in ("Arm.L", "Arm.R")]
    setup(pair, edit=True)
    step(select_arm)
    drag((0.0, 0.0, 0.0))
    roll(40.0)
    expect_fn("bone_roll_mirrored", lambda st: (abs(abs(rolls()[0]) - 40.0) < 4.0 and abs(rolls()[0] + rolls()[1]) < 0.5, rolls()))
    cancel()
    expect_fn("bone_roll_cancel", lambda st: (max(abs(r) for r in rolls()) < 0.01, rolls()))
    release()
    roll(0.0)

    # Size of a bone in the displays that show it.
    for display, attrs in (('ENVELOPE', ("head_radius", "tail_radius", "envelope_distance")), ('BBONE', ("bbone_x", "bbone_z")), ('OCTAHEDRAL', ())):
        def sized(display=display):
            pair()
            bpy.context.object.data.display_type = display

        def sizes(name):
            eb = bpy.context.object.data.edit_bones[name]
            return [getattr(eb, a) for a in ("head_radius", "tail_radius", "envelope_distance", "bbone_x", "bbone_z")] + [eb.length]
        setup(sized, edit=True)
        step(select_arm)
        step(lambda: CTX.update(sizes=sizes("Arm.L")))
        two_hands()

        def grown(st, attrs=attrs):
            names = ("head_radius", "tail_radius", "envelope_distance", "bbone_x", "bbone_z", "length")
            f = {n: a / b for n, a, b in zip(names, sizes("Arm.L"), CTX["sizes"])}
            other = {n: a / b for n, a, b in zip(names, sizes("Arm.R"), CTX["sizes"])}
            want = {n: 2.0 if (n in attrs or (n == "length" and not attrs)) else 1.0 for n in names}
            return all(abs(f[n] - want[n]) < 0.12 and abs(other[n] - want[n]) < 0.12 for n in names), (f, other)
        expect_fn("bone_size_%s" % display, grown)
        cancel()
        expect_fn("bone_size_%s_cancel" % display, lambda st: (near(sizes("Arm.L")[:3], CTX["sizes"][:3], 1e-4) and near(sizes("Arm.L")[3:], CTX["sizes"][3:], 1e-4), sizes("Arm.L")))
        two_hands_release()

if "draw" in PART:
    TOOL_DRAW = 100
    # In the direction of the movement of the hand: a quarter circle, then a full one.
    def stroke(angles, radius=0.15):
        for i, a in enumerate(angles):
            do(offset=(radius * math.sin(a), 0.0, radius * (1.0 - math.cos(a))), wait=0.2, **({"trigger": True} if i == 0 else {}))

    def length(cos, cyclic=False):
        return sum((b - a).length for a, b in zip(cos, cos[1:] + (cos[:1] if cyclic else [])))

    def spline():
        ob = bpy.context.object
        if ob.type == 'CURVES':
            c = ob.data.curves[len(ob.data.curves) - 1]
            return [ob.matrix_world @ p.position for p in c.points], None
        sp = ob.data.splines[-1]
        return [ob.matrix_world @ p.co.xyz for p in (sp.bezier_points or sp.points)], sp.use_cyclic_u

    def count():
        ob = bpy.context.object
        return len(ob.data.curves) if ob.type == 'CURVES' else len(ob.data.splines)

    for name, fn in (("curve", make_curve), ("hair", make_hair)):
        def moved_ob(fn=fn):
            fn()
            ob = bpy.context.view_layer.objects.active
            ob.scale = (2.0, 2.0, 2.0)  # The drawn curve has to be where the hand was.
        setup(moved_ob, edit=True)
        step(lambda: hand_tool(TOOL_DRAW))
        stroke([math.pi / 2 * i / 8 for i in range(9)])
        do(trigger=False)

        def drawn(st):
            cos, cyclic = spline()
            size = (cos[-1] - cos[0]).length
            return count() == 2 and not cyclic and abs(size - 0.15 * math.sqrt(2)) < 0.02, (count(), cyclic, len(cos), size)
        expect_fn("draw_%s" % name, drawn)
        do(offset=O)
        # Where the hand is.
        expect_fn("draw_%s_location" % name, lambda st: (
            (spline()[0][0] - CTX["loc"]).length < 0.25, [(p - CTX["loc"])[:] for p in (spline()[0][0], spline()[0][-1])]))
        step(undo, 1.0)
        expect_fn("draw_%s_undo" % name, lambda st: (count() == 1, count()))
        step(lambda: hand_tool(TOOL_DRAW))
        stroke([math.pi / 2 * i / 4 for i in range(5)])
        cancel()
        do(trigger=False)
        do(offset=O)
        expect_fn("draw_%s_cancel" % name, lambda st: (count() == 1, count()))

    setup(make_curve, edit=True)
    step(lambda: hand_tool(TOOL_DRAW))
    stroke([math.pi * 2 * i / 24 for i in range(25)])
    do(trigger=False)
    expect_fn("draw_closed", lambda st: (count() == 2 and spline()[1], (count(), spline()[1])))
    do(offset=O)

    # A tap selects as without a tool.
    setup(make_curve, edit=True)
    step(lambda: hand_tool(TOOL_DRAW))
    do(trigger=True)
    do(trigger=False)
    expect_fn("draw_tap_selects", lambda st: ([p.select for p in bpy.context.object.data.splines[0].points] == [False, False, True, False, False] and count() == 1,
                                              [p.select for p in bpy.context.object.data.splines[0].points]))

    # Thickness on and off from the menu.
    setup(make_curve)
    do(menu=COMMAND_CURVE_THICKNESS)
    expect_fn("thickness_on", lambda st: (abs(bpy.context.object.data.bevel_depth - 0.01) < 1e-4 and bpy.context.object.data.fill_mode == 'FULL', (bpy.context.object.data.bevel_depth, bpy.context.object.data.fill_mode)))
    do(menu=COMMAND_CURVE_THICKNESS)
    expect_fn("thickness_off", lambda st: (bpy.context.object.data.bevel_depth == 0.0, bpy.context.object.data.bevel_depth))
    step(lambda: hand_tool(TOOL_HAND))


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
