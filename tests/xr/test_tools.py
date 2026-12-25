# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Direct editing tools: hover, selection, moving, extruding.

See README.md.
"""
import os
import bpy
import bmesh
from mathutils import Vector, Quaternion

STEPS = []
RES = {}
CTX = {}


def log(*args):
    print("TOOLS", *args, flush=True)


def check(name, ok, info=""):
    RES[name] = ok
    log("CHECK", name, "OK" if ok else "FAIL", info)


def act(idname, loc, release=False, tool=-1, stick=(0.0, 0.0), mode=-1):
    bpy.ops.wm.xr_debug_action(idname=idname, user_path="/user/hand/right", loc=loc,
                               rot=CTX["rot"], release=release, hand_tool=tool, stick=stick,
                               tool_mode=mode)


def step(fn, wait=0.3):
    STEPS.append((fn, wait))


def mesh_counts():
    ob = bpy.context.edit_object or bpy.context.active_object
    if ob.mode == 'EDIT':
        bm = bmesh.from_edit_mesh(ob.data)
        return len(bm.verts), len(bm.edges), len(bm.faces)
    me = ob.data
    return len(me.vertices), len(me.edges), len(me.polygons)


def new_cube(location, size=0.2):
    if bpy.context.object and bpy.context.object.mode != 'OBJECT':
        bpy.ops.object.mode_set(mode='OBJECT')
    for ob in list(bpy.data.objects):
        if ob.type == 'MESH':
            bpy.data.objects.remove(ob)
    bpy.ops.mesh.primitive_cube_add(size=size, location=location)
    ob = bpy.context.active_object
    ob.select_set(False)
    return ob



def handle_state():
    """State of the VR tools, written by the debug operator of tests-vr-snap-handles."""
    import json
    act("", CTX["loc"])
    with open(os.environ["XR_STATE_DIR"] + "/xr_handles.json") as f:
        return json.load(f)


def handle_place(key, index, name="cube"):
    """Move the object so that this handle element is on the ray (its distance depends on the
    distance to the viewer, so this is repeated)."""
    def fn():
        ob = bpy.data.objects[CTX[name]]
        s = handle_state()
        offset = Vector(s["center"]) - ob.location
        ob.location = target() - offset - Vector((0, 0, s[key][index]))
        CTX["start"] = CTX["center"] = ob.location.copy()
        bpy.context.view_layer.update()
    return fn


def handle_place_steps(*args):
    for _ in range(4):
        step(handle_place(*args), 0.6)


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
    log("pose", CTX["loc"][:], CTX["dir"][:])
    # Direct mode, right hand: hand tool.
    act("", CTX["loc"], tool=0, mode=0)


def target():
    return CTX["loc"] + CTX["dir"] * 0.6


# T1: hand tool tap selects the object on the ray.
def t1_setup():
    CTX["cube"] = new_cube(target()).name


def t1_press():
    act("WM_OT_xr_hand_tool", CTX["loc"], tool=0)


def t1_release():
    act("WM_OT_xr_hand_tool", CTX["loc"], release=True)


def t1_check():
    ob = bpy.data.objects[CTX["cube"]]
    check("hand_select", ob.select_get())
    # Nothing on the ray: tap deselects.
    ob.location = target() + Vector((0, 0, 2))


def t1b_check():
    ob = bpy.data.objects[CTX["cube"]]
    check("hand_deselect_nothing", not ob.select_get())


# T2: grip grabs (and selects) the unselected object on the ray and moves it.
def t2_setup():
    CTX["cube"] = new_cube(target()).name
    CTX["start"] = bpy.data.objects[CTX["cube"]].location.copy()


def t2_press():
    act("WM_OT_xr_transform_grab", CTX["loc"])


def t2_move():
    act("WM_OT_xr_transform_grab", CTX["loc"] + Vector((0.1, 0.0, 0.05)))


def t2_release():
    act("WM_OT_xr_transform_grab", CTX["loc"] + Vector((0.1, 0.0, 0.05)), release=True)


def t2_undo_check():
    ob = bpy.data.objects[CTX["cube"]]
    d = ob.location - CTX["start"]
    check("grab_undo", d.length < 1e-4, tuple(round(x, 4) for x in d))


def t2_check():
    ob = bpy.data.objects[CTX["cube"]]
    d = ob.location - CTX["start"]
    check("grab_selects", ob.select_get())
    check("grab_moves", (d - Vector((0.1, 0, 0.05))).length < 1e-3, tuple(round(x, 4) for x in d))


# T3: handle: the Z move arrow on the ray, the cube below it.
def t3_setup():
    ob = new_cube(target() - Vector((0, 0, 0.15)))
    ob.select_set(True)
    bpy.context.view_layer.objects.active = ob
    CTX["cube"] = ob.name
    CTX["start"] = ob.location.copy()


def t3_move():
    act("WM_OT_xr_transform_grab", CTX["loc"] + Vector((0.1, 0.0, 0.05)))


def t3_check():
    ob = bpy.data.objects[CTX["cube"]]
    d = ob.location - CTX["start"]
    check("handle_move_z", (d - Vector((0, 0, 0.05))).length < 1e-3, tuple(round(x, 4) for x in d))


def t3b_setup():
    ob = new_cube(target() - Vector((0, 0, 0.09)))
    ob.select_set(True)
    bpy.context.view_layer.objects.active = ob
    CTX["cube"] = ob.name


def t3b_move():
    act("WM_OT_xr_transform_grab", CTX["loc"] + Vector((0, 0, 0.045)))


def t3b_check():
    ob = bpy.data.objects[CTX["cube"]]
    # Ratio of the distances of the controller to the center along Z.
    p0 = CTX["loc"].z - CTX["center"].z
    expect = (p0 + 0.045) / p0
    check("handle_scale_z", abs(ob.scale.z - expect) < 1e-3 and abs(ob.scale.x - 1) < 1e-4,
          tuple(round(x, 4) for x in ob.scale))


def t3c_setup():
    ob = new_cube(target() - Vector((0, 0, 0.12)))
    ob.select_set(True)
    bpy.context.view_layer.objects.active = ob
    CTX["cube"] = ob.name
    CTX["center"] = ob.location.copy()


def t3c_move():
    act("WM_OT_xr_transform_grab", CTX["loc"] + Vector((0, 0, 0.1)))


def t3c_check():
    import math
    ob = bpy.data.objects[CTX["cube"]]
    c = CTX["center"]
    v0 = CTX["loc"] - c
    v1 = CTX["loc"] + Vector((0, 0, 0.1)) - c
    v0.x = 0
    v1.x = 0
    angle = math.atan2(v0.cross(v1).x, v0.dot(v1))
    rot = ob.rotation_euler
    check("handle_rotate_x", abs(rot.x - angle) < 1e-3 and abs(rot.y) < 1e-4 and abs(rot.z) < 1e-4,
          (round(rot.x, 4), round(rot.y, 4), round(rot.z, 4), "expected", round(angle, 4)))


# T4: modeling tools in edit mode (face select), the cube on the ray.
def edit_setup(select_mode='FACE'):
    def fn():
        ob = new_cube(target())
        ob.select_set(True)
        bpy.context.view_layer.objects.active = ob
        bpy.ops.object.mode_set(mode='EDIT')
        bpy.ops.mesh.select_mode(type=select_mode)
        bpy.ops.mesh.select_all(action='DESELECT')
        CTX["counts"] = mesh_counts()
    return fn


def tool_press(tool, offset=Vector(), stick=(0.0, 0.0)):
    def fn():
        act("WM_OT_xr_hand_tool", CTX["loc"] + offset, tool=tool, stick=stick)
    return fn


def tool_release(offset=Vector()):
    def fn():
        act("WM_OT_xr_hand_tool", CTX["loc"] + offset, release=True, stick=(0.0, 0.0))
    return fn


def counts_check(name, expect):
    def fn():
        c = mesh_counts()
        check(name, c == expect, f"{CTX['counts']} -> {c}")
    return fn


PULL = -CTX.get("dir", Vector((0, 0, 0)))


def build():
    step(s_start, 6.0)
    step(s_pose, 0.5)
    # T1
    step(t1_setup, 0.5); step(t1_press); step(t1_release); step(t1_check, 0.5)
    step(t1_press); step(t1_release); step(t1b_check)
    # T2
    step(t2_setup, 0.5); step(t2_press); step(t2_move); step(t2_release); step(t2_check)
    # T3
    step(t3_setup, 0.5); handle_place_steps("move", 2); step(t2_press); step(t3_move); step(t2_release); step(t3_check)
    # T3b scale handle (Z cube on the ray), T3c rotate ring around X.
    step(t3b_setup, 0.5); handle_place_steps("scale", 2); step(t2_press); step(t3b_move); step(t2_release); step(t3b_check)
    step(t3c_setup, 0.5); handle_place_steps("ring", 0); step(t2_press); step(t3c_move); step(t2_release); step(t3c_check)
    # T4 puller: pull towards the controller (the face it points at faces it).
    step(edit_setup(), 0.5)
    step(tool_press(3)); step(lambda: act("WM_OT_xr_hand_tool", CTX["loc"] - CTX["dir"] * 0.1))
    step(lambda: act("WM_OT_xr_hand_tool", CTX["loc"] - CTX["dir"] * 0.1, release=True))
    step(counts_check("puller_extrudes", (12, 20, 10)))
    # T5 chisel: one cut (the stick can't be simulated, the session overwrites it).
    step(edit_setup(), 0.5)
    step(tool_press(2)); step(tool_press(2))
    step(tool_release())
    step(counts_check("chisel_loopcut", (12, 20, 10)))
    # T6 plane: bevel the edge pointed at by 0.03.
    step(edit_setup('EDGE'), 0.5)
    step(tool_press(4)); step(tool_press(4, offset=Vector((0, 0, 0.03))))
    step(tool_release(Vector((0, 0, 0.03))))
    step(counts_check("plane_bevel", (10, 15, 7)))
    # T6b plane in face select mode (the edge selection must survive the flush).
    step(edit_setup('FACE'), 0.5)
    step(tool_press(4)); step(tool_press(4, offset=Vector((0, 0, 0.03))))
    step(tool_release(Vector((0, 0, 0.03))))
    step(counts_check("plane_bevel_face_mode", (10, 15, 7)))
    # T7 stamp: inset the face pointed at.
    step(edit_setup(), 0.5)
    step(tool_press(5)); step(tool_press(5, offset=Vector((0, 0, 0.02))))
    step(tool_release(Vector((0, 0, 0.02))))
    step(counts_check("stamp_inset", (12, 20, 10)))
    # T8 brush (vertex mode): put the tip on a corner vertex.
    step(edit_setup('VERT'), 0.5)
    step(t8_press); step(t8_press_again); step(t8_release); step(t8_check)
    # T9 object mode + chisel: selects the mesh and enters edit mode.
    step(t9_setup, 0.5); step(tool_press(2)); step(tool_release()); step(t9_check, 0.5)
    step(s_undo_check, 0.5)
    step(s_end, 0.5)


def corner():
    ob = bpy.context.edit_object
    return ob.matrix_world @ Vector((0.1, 0.1, 0.1))


def t8_loc():
    return corner() - CTX["dir"] * 0.08


def t8_press():
    act("WM_OT_xr_hand_tool", t8_loc(), tool=1)


def t8_press_again():
    act("WM_OT_xr_hand_tool", t8_loc())


def t8_release():
    act("WM_OT_xr_hand_tool", t8_loc(), release=True)


def t8_check():
    ob = bpy.context.edit_object
    bm = bmesh.from_edit_mesh(ob.data)
    sel = [v.co[:] for v in bm.verts if v.select]
    check("brush_selects_corner", len(sel) == 1 and Vector(sel[0]) == Vector((0.1, 0.1, 0.1)), sel)


def t9_setup():
    new_cube(target())
    act("", CTX["loc"], tool=2)


def t9_check():
    check("object_mode_tool_enters_edit", bpy.context.mode == 'EDIT_MESH', bpy.context.mode)


def s_undo_edit():
    win = bpy.context.window_manager.windows[0]
    with bpy.context.temp_override(window=win):
        log("undo_edit", bpy.ops.ed.undo())


def s_undo_check():
    win = bpy.context.window_manager.windows[0]
    with bpy.context.temp_override(window=win):
        log("undo", bpy.ops.ed.undo())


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
        log("EXCEPTION", fn.__name__ if hasattr(fn, "__name__") else fn, ex)
    return wait


bpy.ops.preferences.addon_enable(module="viewport_vr_preview")
build()
bpy.app.timers.register(driver, first_interval=2.0)
