# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Posing and vertex snapping.

See README.md.
"""
import os
import bpy
import bmesh
from mathutils import Vector, Quaternion

STEPS = []
RES = {}
CTX = {}
GRAB = "WM_OT_xr_transform_grab"
TOOL = "WM_OT_xr_hand_tool"


def log(*args):
    print("POSESNAP", *args, flush=True)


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


# P1: the hand tool selects the bone on the ray (vertical bone through the target).
def p1_setup():
    clear_scene()
    t = target()
    CTX["arm"] = add_armature([("Root", t - Vector((0, 0, 0.1)), t + Vector((0, 0, 0.1)), None,
                                False)]).name


def p1_check():
    ob = bpy.data.objects[CTX["arm"]]
    pb = ob.pose.bones["Root"]
    check("pose_tap_selects_bone", pb.select, bpy.context.mode)


def p1b_setup():
    ob = bpy.data.objects[CTX["arm"]]
    ob.pose.bones["Root"].location = (0, 0, 2.0)  # Bone off the ray (along its Y axis).
    bpy.context.view_layer.update()


def p1b_check():
    ob = bpy.data.objects[CTX["arm"]]
    check("pose_tap_nothing_deselects", not ob.pose.bones["Root"].select)


# P2: grip grabs (and selects) the unselected root bone on the ray and moves it rigidly.
def p2_setup():
    p1_setup()
    ob = bpy.data.objects[CTX["arm"]]
    CTX["head"] = bone_world(ob, "Root")[0]


def p2_check():
    ob = bpy.data.objects[CTX["arm"]]
    head, tail = bone_world(ob, "Root")
    d = head - CTX["head"]
    check("pose_grab_selects", ob.pose.bones["Root"].select)
    check("pose_grab_moves_root", (d - MOVE).length < 1e-3, vround(d))


def p2_undo_check():
    ob = bpy.data.objects[CTX["arm"]]
    d = bone_world(ob, "Root")[0] - CTX["head"]
    check("pose_grab_undo", d.length < 1e-4, vround(d))


# P3: connected bone: the head stays, the bone turns towards the hand.
def p3_setup():
    clear_scene()
    t = target()
    CTX["arm"] = add_armature([
        ("Upper", t - Vector((0, 0, 0.3)), t - Vector((0, 0, 0.1)), None, False),
        ("Lower", t - Vector((0, 0, 0.1)), t + Vector((0, 0, 0.1)), "Upper", True),
    ]).name
    ob = bpy.data.objects[CTX["arm"]]
    CTX["head"], CTX["tail"] = bone_world(ob, "Lower")


def p3_check():
    ob = bpy.data.objects[CTX["arm"]]
    head, tail = bone_world(ob, "Lower")
    pb = ob.pose.bones["Lower"]
    v0 = CTX["loc"] - CTX["head"]
    v1 = CTX["loc"] + MOVE - CTX["head"]
    expect = v0.rotation_difference(v1) @ (CTX["tail"] - CTX["head"]).normalized()
    got = (tail - head).normalized()
    check("pose_connected_head_stays", (head - CTX["head"]).length < 1e-4 and
          Vector(pb.location).length < 1e-6, vround(head - CTX["head"]))
    check("pose_connected_turns", (got - expect).length < 1e-3, (vround(got), vround(expect)))
    check("pose_upper_unchanged", ob.pose.bones["Upper"].matrix_basis.is_identity)


# P4: selection brush in pose mode: the tip on the middle of the bone.
def p4_setup():
    p1_setup()


def p4_brush():
    t = target()
    loc = t - CTX["dir"] * 0.08
    act(TOOL, loc, tool=1)
    act(TOOL, loc)
    act(TOOL, loc, release=True)


def p4_check():
    ob = bpy.data.objects[CTX["arm"]]
    check("pose_brush_selects", ob.pose.bones["Root"].select)
    act("", CTX["loc"], tool=0)


# P5: move handle Z of a selected bone (the arrow tip on the ray).
def p5_setup():
    clear_scene()
    t = target() - Vector((0, 0, 0.15))
    ob = add_armature([("Root", t, t + Vector((0, 0, 0.2)), None, False)])
    ob.pose.bones["Root"].select = True
    ob.data.bones.active = ob.data.bones["Root"]
    CTX["arm"] = ob.name
    CTX["head"] = bone_world(ob, "Root")[0]


def p5_ready():
    CTX["head"] = bone_world(bpy.data.objects[CTX["arm"]], "Root")[0]


def p5_check():
    ob = bpy.data.objects[CTX["arm"]]
    d = bone_world(ob, "Root")[0] - CTX["head"]
    check("pose_handle_move_z", (d - Vector((0, 0, 0.05))).length < 1e-3, vround(d))


# P6: auto-keying keys the moved bone. Blender's default "Only Insert Available" keys only
# channels that have keys already, so the bone gets a first key at frame 1, the grab is at 10.
def p6_setup():
    p1_setup()
    ob = bpy.data.objects[CTX["arm"]]
    pb = ob.pose.bones["Root"]
    pb.keyframe_insert("location", frame=1)
    pb.keyframe_insert(pb.rotation_mode == 'QUATERNION' and "rotation_quaternion" or
                       "rotation_euler", frame=1)
    bpy.context.scene.frame_set(10)
    bpy.context.scene.tool_settings.use_keyframe_insert_auto = True


def p6_check():
    ob = bpy.data.objects[CTX["arm"]]
    fcurves = [fc for fc in ob.animation_data.action.layers[0].strips[0].channelbags[0].fcurves
               if fc.data_path.endswith(".location")]
    frames = sorted({kp.co.x for fc in fcurves for kp in fc.keyframe_points})
    value = [fc.evaluate(10) for fc in sorted(fcurves, key=lambda fc: fc.array_index)]
    check("pose_autokey", frames == [1.0, 10.0] and
          (Vector(value) - Vector(ob.pose.bones["Root"].location)).length < 1e-4,
          (frames, vround(value)))
    bpy.context.scene.tool_settings.use_keyframe_insert_auto = False
    bpy.context.scene.frame_set(1)


# S1: object mode vertex snap: the grabbed cube's corner jumps onto the corner of another cube.
SMALL = Vector((0.005, 0.003, 0.004))


def s1_setup():
    clear_scene()
    t = target()
    CTX["g"] = add_cube(t).name
    CTX["t"] = add_cube(t + Vector((0.22, 0.0, 0.0))).name
    CTX["start"] = t.copy()
    act("", CTX["loc"], snap=2)


def s1_check():
    g = bpy.data.objects[CTX["g"]]
    expect = CTX["start"] + Vector((0.02, 0.0, 0.0))
    check("snap_vertex_object", (g.location - expect).length < 1e-4,
          vround(g.location - CTX["start"]))


# S1b: grid snapping is still the other choice.
def s1b_setup():
    clear_scene()
    CTX["g"] = add_cube(target()).name
    CTX["start"] = target().copy()
    act("", CTX["loc"], snap=1)


def s1b_check():
    g = bpy.data.objects[CTX["g"]]
    d = g.location - CTX["start"]
    check("snap_grid_still_works", (d - Vector((0.1, 0.0, 0.1))).length < 1e-4, vround(d))


# S2: edit mode: all vertices selected, a corner jumps onto the corner of another cube.
def s2_setup():
    clear_scene()
    t = target()
    CTX["t"] = add_cube(t + Vector((0.22, 0.0, 0.0))).name
    g = add_cube(t)
    CTX["g"] = g.name
    g.select_set(True)
    bpy.context.view_layer.objects.active = g
    bpy.ops.object.mode_set(mode='EDIT')
    bpy.ops.mesh.select_mode(type='FACE')
    bpy.ops.mesh.select_all(action='SELECT')
    CTX["v0"] = g.matrix_world @ g.data.vertices[0].co
    act("", CTX["loc"], snap=2)


def s2_check():
    g = bpy.data.objects[CTX["g"]]
    bm = bmesh.from_edit_mesh(g.data)
    bm.verts.ensure_lookup_table()
    d = g.matrix_world @ bm.verts[0].co - CTX["v0"]
    check("snap_vertex_edit_mode", (d - Vector((0.02, 0, 0))).length < 1e-4, vround(d))


# S3: pose mode: the head of the grabbed bone jumps onto a cube corner.
def s3_setup():
    clear_scene()
    t = target()
    head = t - Vector((0, 0, 0.1))
    CTX["arm"] = add_armature([("Root", head, t + Vector((0, 0, 0.1)), None, False)]).name
    bpy.ops.object.mode_set(mode='OBJECT')
    corner = head + Vector((0.015, 0.01, 0.0))
    CTX["corner"] = corner
    add_cube(corner + Vector((0.1, 0.1, 0.1)))
    arm = bpy.data.objects[CTX["arm"]]
    arm.select_set(True)
    bpy.context.view_layer.objects.active = arm
    bpy.ops.object.mode_set(mode='POSE')
    bpy.ops.pose.select_all(action='DESELECT')
    act("", CTX["loc"], snap=2)


def s3_check():
    ob = bpy.data.objects[CTX["arm"]]
    head = bone_world(ob, "Root")[0]
    check("snap_vertex_bone_head", (head - CTX["corner"]).length < 1e-4,
          vround(head - CTX["corner"]))
    act("", CTX["loc"], snap=0)


def build():
    step(s_start, 6.0)
    step(s_pose, 0.5)
    # P1 tap selects, tap on nothing deselects.
    step(p1_setup, 0.5); step(tap()); step(p1_check, 0.3)
    step(p1b_setup, 0.5); step(tap()); step(p1b_check)
    # P2 grab moves the root bone, undo restores it.
    step(p2_setup, 0.5); step(undo_push); step(grab()); step(grab(MOVE)); step(grab(MOVE, True)); step(p2_check)
    step(undo, 0.5); step(p2_undo_check)
    # P3 connected bone turns.
    step(p3_setup, 0.5); step(grab()); step(grab(MOVE)); step(grab(MOVE, True)); step(p3_check)
    # P4 brush.
    step(p4_setup, 0.5); step(p4_brush); step(p4_check)
    # P5 handle.
    step(p5_setup, 0.5); handle_place_steps("move", 2, "arm"); step(p5_ready); step(grab()); step(grab(MOVE)); step(grab(MOVE, True)); step(p5_check)
    # P6 auto-keying.
    step(p6_setup, 0.5); step(grab()); step(grab(MOVE)); step(grab(MOVE, True)); step(p6_check)
    # S1 vertex snap (object), S1b grid snap, S2 edit mode, S3 bone head.
    step(s1_setup, 0.5); step(grab()); step(grab(SMALL)); step(grab(SMALL, True)); step(s1_check)
    step(s1b_setup, 0.5); step(grab()); step(grab(Vector((0.12, 0.0, 0.07))))
    step(grab(Vector((0.12, 0.0, 0.07)), True)); step(s1b_check)
    step(s2_setup, 0.5); step(grab()); step(grab(SMALL)); step(grab(SMALL, True)); step(s2_check)
    step(s3_setup, 0.5); step(grab()); step(grab(Vector((0.002, 0, 0.001))))
    step(grab(Vector((0.002, 0, 0.001)), True)); step(s3_check)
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
