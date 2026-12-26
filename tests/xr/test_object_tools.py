# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Gizmos for the empty hand, "Affect Only", pivot, 3D cursor, parenting and physics.
PART=gizmo_light,gizmo_camera,gizmo_nodes,gizmo_misc,gizmo_near,origin,parents,pivot,cursor,
     menu_cursor,parent,grab_sim,rigid_undo,stack,cloth

See README.md. Each part is a generator: it yields the number of updates of the XR session to wait
for, or a function to wait for until it returns something.
"""
import json
import math
import os
import re
import time

import bpy
from mathutils import Matrix, Quaternion, Vector

T0 = time.time()
PARTS = {}
FAILED = []
PASSED = []
STATE = os.path.join(os.environ["XR_STATE_DIR"], "xr_state.json")
ANIM = os.path.join(os.environ["XR_STATE_DIR"], "xr_anim.json")
WAIT_MAX = 15.0
MENU_WINDOWS = 107
HOVER_NONE, HOVER_OBJECT, HOVER_CURSOR = 0, 1, 8
PULL = Vector((0.1, 0.0, 0.05))

INP = {"trigger": False, "context": False, "left_trigger": False}
CTX = {}


def log(*args):
    print("OBJ", "%.0fs" % (time.time() - T0), *args, flush=True)


def check(name, ok, info=""):
    (PASSED if ok else FAILED).append(name)
    log("CHECK", name, "OK" if ok else "FAIL", info, "" if ok else open(STATE).read())


def part(fn):
    PARTS[fn.__name__] = fn
    return fn


def enum(name):
    """Values of the commands in the sources, they can change."""
    path = os.path.join(os.environ["BLENDER_SRC"], "source/blender/windowmanager/xr/intern/wm_xr_intern.hh")
    with open(path) as f:
        text = re.search(r"enum eXrUiCommand \{(.*?)\n\};", f.read(), re.S).group(1)
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    value = -1
    for item in text.split(","):
        item = item.strip()
        if not item:
            continue
        key, _, number = item.partition("=")
        value = int(number) if number else value + 1
        if key.strip() == "XR_UI_COMMAND_" + name:
            return value
    raise KeyError(name)


# -----------------------------------------------------------------------------
# Input.

def inp(**kw):
    once = {k: kw.pop(k) for k in ("menu",) if k in kw}
    INP.update(kw)
    bpy.ops.wm.xr_debug_input(**INP, **once)
    with open(STATE) as f:
        return json.load(f)


def menu(name):
    inp(menu=enum(name))


def aim(loc, direction=None, hand=1):
    direction = CTX["dir"] if direction is None else direction
    CTX[hand] = Vector(loc)
    bpy.ops.wm.xr_debug_brush(hand=hand, loc=loc, dir=direction)


def aim_at(co, hand=1):
    aim(CTX["loc"], (Vector(co) - CTX["loc"]).normalized(), hand)


def pull(by, steps=4):
    """Move the right hand, it keeps its direction. The grab starts after a little nudge."""
    aim(CTX[1] + Vector((0.03, 0, 0)), CTX["dir"])
    yield 4
    start = CTX[1].copy()
    for i in range(1, steps + 1):
        aim(start + Vector(by) * (i / steps), CTX["dir"])
        yield 2
    yield 3


def tap():
    inp(trigger=True)
    yield 3
    inp(trigger=False)
    yield 5


def window_override():
    win = bpy.context.window_manager.windows[0]
    area = [a for a in win.screen.areas if a.type == 'VIEW_3D'][0]
    region = [r for r in area.regions if r.type == 'WINDOW'][0]
    return bpy.context.temp_override(window=win, area=area, region=region)


def undo_push():
    with window_override():
        bpy.ops.ed.undo_push(message="Test Setup")


def undo():
    with window_override():
        bpy.ops.ed.undo()


# -----------------------------------------------------------------------------
# Scene.

def ts():
    return bpy.context.scene.tool_settings


def fresh():
    if bpy.context.object and bpy.context.object.mode != 'OBJECT':
        bpy.ops.object.mode_set(mode='OBJECT')
    for ob in list(bpy.data.objects):
        bpy.data.objects.remove(ob)
    t = ts()
    t.use_snap = False
    t.use_transform_data_origin = False
    t.use_transform_pivot_point_align = False
    t.use_transform_skip_children = False
    t.use_proportional_edit_objects = False
    t.transform_pivot_point = 'MEDIAN_POINT'
    scene = bpy.context.scene
    scene.cursor.location = (0, 0, 0)
    scene.frame_set(1)
    aim(CTX["loc"])
    aim(CTX["loc"] + Vector((-0.4, 0, 0)), (0, 0, 1), hand=0)
    inp(trigger=False, context=False, left_trigger=False)


def target(right=0.0, up=0.0, distance=0.8):
    return CTX["loc"] + CTX["dir"] * distance + CTX["right"] * right + CTX["up"] * up


def facing():
    """Rotation with +Z towards the hand and Y up."""
    return Matrix((CTX["right"], CTX["up"], -CTX["dir"])).transposed().to_quaternion()


def add_cube(name, loc, size=0.2, select=True):
    me = bpy.data.meshes.new(name)
    s = size / 2
    verts = [(x, y, z) for x in (-s, s) for y in (-s, s) for z in (-s, s)]
    faces = [(0, 1, 3, 2), (4, 6, 7, 5), (0, 4, 5, 1), (2, 3, 7, 6), (0, 2, 6, 4), (1, 5, 7, 3)]
    me.from_pydata(verts, [], faces)
    return link(bpy.data.objects.new(name, me), loc, select)


def link(ob, loc, select=True):
    bpy.context.scene.collection.objects.link(ob)
    ob.location = loc
    ob.select_set(select)
    if select:
        bpy.context.view_layer.objects.active = ob
    return ob


def ob(name):
    return bpy.data.objects[name]


def world(name):
    bpy.context.view_layer.update()
    return [ob(name).matrix_world @ v.co for v in ob(name).data.vertices]


def near(a, b, eps=2e-3):
    return (Vector(a) - Vector(b)).length < eps


def all_near(a, b, eps=2e-3):
    return len(a) == len(b) and all(near(x, y, eps) for x, y in zip(a, b))


def scene_ready():
    bpy.context.view_layer.update()
    undo_push()
    yield 6


# -----------------------------------------------------------------------------
# Gizmos.

def gizmo_find(label, points):
    """Aim at the points until a gizmo that changes this is under the ray."""
    seen = set()
    for co in points:
        aim_at(co)
        yield 4
        st = inp()
        if st["gizmo_hover"]:
            seen.add(st["gizmo_text"])
            if label in st["gizmo_text"]:
                CTX["found"] = Vector(co)
                return
    CTX["found"] = None
    log("gizmos seen:", seen)


def cross(center, reach=0.3, step=0.025):
    points = []
    for i in range(int(reach / step) + 1):
        for axis in (CTX["right"], CTX["up"], -CTX["right"], -CTX["up"]):
            points.append(center + axis * i * step)
    return points


def gizmo_drag(name, label, points, get, by, cancel=True):
    """Drag a gizmo with the trigger, then once more and cancel with B/Y."""
    yield from gizmo_find(label, points)
    if not CTX["found"]:
        check(name + "_found", False)
        return
    check(name + "_found", True, inp()["gizmo_text"])
    before = get()
    start = CTX["found"]
    inp(trigger=True)
    yield lambda: inp()["gizmo_drag"]
    for i in range(1, 5):
        aim_at(start + by * i / 4)
        yield 3
    yield 3
    st = inp()
    during = get()
    check(name + "_changes", abs(during - before) > 1e-3, (before, during, st["gizmo_text"]))
    check(name + "_text", label in st["gizmo_text"] or "Change" in st["gizmo_text"], st["gizmo_text"])
    inp(trigger=False)
    yield lambda: not inp()["gizmo_drag"] and not inp()["busy"]
    yield 4
    after = get()
    check(name + "_stays", abs(after - during) < 1e-3, (during, after))
    undo()
    yield 8
    check(name + "_one_undo_step", abs(get() - before) < 1e-4, (before, get()))
    if not cancel:
        return
    yield from gizmo_find(label, [start] + points)
    if not CTX["found"]:
        check(name + "_found_again", False)
        return
    start = CTX["found"]
    inp(trigger=True)
    yield lambda: inp()["gizmo_drag"]
    for i in range(1, 5):
        aim_at(start + by * i / 4)
        yield 3
    changed = abs(get() - before) > 1e-3
    inp(context=True)
    yield 6
    inp(context=False, trigger=False)
    yield lambda: not inp()["gizmo_drag"] and not inp()["busy"]
    yield 4
    check(name + "_cancel", changed and abs(get() - before) < 1e-4, (changed, before, get()))


def add_light(kind):
    light = bpy.data.lights.new("Light", kind)
    light.energy = 1.0
    o = link(bpy.data.objects.new("Light", light), target())
    o.rotation_euler = facing().to_euler()
    return light


@part
def gizmo_light():
    fresh()
    light = add_light('AREA')
    light.shape = 'SQUARE'
    light.size = 0.3
    yield from scene_ready()
    check("light_active", inp()["gizmo"] == 1)
    yield from gizmo_drag("area_size", "Size", cross(target()), lambda: ob("Light").data.size, CTX["right"] * 0.1)

    fresh()
    light = add_light('SPOT')
    light.shadow_soft_size = 0.05
    light.spot_size = math.radians(50)
    # The cone upwards, the arrow for the angle is on its axis.
    ob("Light").rotation_euler = Matrix(
        (CTX["right"], CTX["dir"], -CTX["up"])).transposed().to_euler()
    ob("Light").location = target(up=-0.15)
    yield from scene_ready()
    points = [target(up=-0.15 + i * 0.02) for i in range(40)]
    yield from gizmo_drag("spot_angle", "Angle", points, lambda: ob("Light").data.spot_size, CTX["up"] * 0.1)

    fresh()
    light = add_light('POINT')
    light.shadow_soft_size = 0.15
    yield from scene_ready()
    yield from gizmo_drag(
        "point_radius", "Soft Size", cross(target()), lambda: ob("Light").data.shadow_soft_size, CTX["right"] * 0.1)


@part
def gizmo_camera():
    fresh()
    cam = bpy.data.cameras.new("Camera")
    cam.display_size = 0.3
    o = link(bpy.data.objects.new("Camera", cam), target(distance=0.9))
    o.rotation_euler = facing().to_euler()
    o.rotation_euler = (facing() @ Quaternion((0, 1, 0), math.radians(110))).to_euler()
    yield from scene_ready()
    points = [target(right=r * 0.03, up=u * 0.03) for u in range(-7, 8) for r in range(-10, 11)]
    yield from gizmo_drag("focal_length", "Focal Length", points, lambda: ob("Camera").data.lens, CTX["right"] * 0.1)


@part
def gizmo_nodes():
    fresh()
    o = add_cube("Nodes", target(up=-0.2), 0.05)
    tree = bpy.data.node_groups.new("Gizmo", 'GeometryNodeTree')
    tree.interface.new_socket("Geometry", in_out='INPUT', socket_type='NodeSocketGeometry')
    value = tree.interface.new_socket("Height", in_out='INPUT', socket_type='NodeSocketFloat')
    tree.interface.new_socket("Geometry", in_out='OUTPUT', socket_type='NodeSocketGeometry')
    nodes, links = tree.nodes, tree.links
    n_in, n_out = nodes.new("NodeGroupInput"), nodes.new("NodeGroupOutput")
    gizmo, join = nodes.new("GeometryNodeGizmoLinear"), nodes.new("GeometryNodeJoinGeometry")
    links.new(n_in.outputs["Height"], gizmo.inputs["Value"])
    links.new(n_in.outputs["Geometry"], join.inputs[0])
    links.new(gizmo.outputs[0], join.inputs[0])
    links.new(join.outputs[0], n_out.inputs[0])
    gizmo.inputs["Direction"].default_value = CTX["up"]
    # The gizmo is at the value like in the usual setups.
    combine = nodes.new("ShaderNodeVectorMath")
    combine.operation = 'SCALE'
    combine.inputs[0].default_value = CTX["up"]
    links.new(n_in.outputs["Height"], combine.inputs["Scale"])
    links.new(combine.outputs[0], gizmo.inputs["Position"])
    md = o.modifiers.new("Nodes", 'NODES')
    md.node_group = tree
    key = value.identifier
    getattr(md.properties.inputs, key).value = 0.1
    gizmo.inputs["Value"].hide_value = False
    for socket in gizmo.inputs:
        if hasattr(socket, "pin_gizmo") and socket.name == "Value":
            socket.pin_gizmo = True
    yield from scene_ready()
    points = [target(up=-0.2 + i * 0.015) for i in range(4, 30)]
    yield from gizmo_drag("nodes_value", "", points, lambda: getattr(ob("Nodes").modifiers[0].properties.inputs, key).value, CTX["up"] * 0.08)


@part
def gizmo_misc():
    fresh()
    empty = link(bpy.data.objects.new("Field", None), target(up=-0.15))
    empty.empty_display_size = 0.1
    with bpy.context.temp_override(object=empty, active_object=empty):
        bpy.ops.object.forcefield_toggle()
    empty.field.type = 'WIND'
    empty.field.strength = 1.0
    empty.rotation_euler = Matrix((CTX["right"], CTX["dir"], CTX["up"])).transposed().to_euler()
    yield from scene_ready()
    points = [target(up=-0.15 + i * 0.02, right=r * 0.02) for i in range(0, 20) for r in (0, 1, -1)]
    yield from gizmo_drag("field_strength", "Strength", points, lambda: ob("Field").field.strength, CTX["up"] * 0.1)

    fresh()
    empty = link(bpy.data.objects.new("Image", None), target())
    empty.empty_display_type = 'IMAGE'
    empty.data = bpy.data.images.new("Image", 16, 16)
    empty.empty_display_size = 0.3
    empty.rotation_euler = facing().to_euler()
    yield from scene_ready()
    diagonal = (CTX["right"] + CTX["up"])
    points = [target() + diagonal * (0.1 + i * 0.01) for i in range(12)] + cross(target())
    yield from gizmo_drag("image_size", "", points, lambda: ob("Image").empty_display_size, diagonal * 0.08)


@part
def gizmo_near():
    """Tapping and moving objects next to the gizmos."""
    fresh()
    light = add_light('AREA')
    light.shape = 'SQUARE'
    light.size = 0.6
    # In front of a corner of the light, outside of the handles around its center.
    add_cube("Near", target(right=0.17, up=0.17, distance=0.5), 0.08, select=False)
    yield from scene_ready()
    # Not at the center, the handles of the selected object are there.
    at = target(right=0.19, up=0.19, distance=0.46)
    aim_at(at)
    yield 6
    check("near_object_in_front_wins", inp()["hover"] == HOVER_OBJECT and not inp()["gizmo_hover"], inp()["hover"])
    yield from tap()
    check("near_tap_selects", ob("Near").select_get() and not ob("Light").select_get(),
          [o.name for o in bpy.context.selected_objects])
    size = ob("Light").data.size
    start = ob("Near").location.copy()
    direction = (at - CTX["loc"]).normalized()
    inp(trigger=True)
    yield 4
    for i in range(0, 5):
        aim(CTX["loc"] + Vector((0.03, 0, 0)) + PULL * i / 4, direction)
        yield 3
    inp(trigger=False)
    yield 6
    check("near_moves", near(ob("Near").location, start + PULL), (ob("Near").location - start)[:])
    check("near_keeps_light", ob("Light").data.size == size)


# -----------------------------------------------------------------------------
# Affect only.

@part
def origin():
    fresh()
    add_cube("Cube", target())
    ts().use_transform_data_origin = True
    yield from scene_ready()
    before = world("Cube")
    loc = ob("Cube").location.copy()
    inp(trigger=True)
    yield 4
    yield from pull(PULL)
    inp(trigger=False)
    yield 6
    check("origin_moves", near(ob("Cube").location, loc + PULL), (ob("Cube").location - loc)[:])
    check("origin_geometry_stays", all_near(world("Cube"), before))
    undo()
    yield 8
    check("origin_undo", near(ob("Cube").location, loc) and all_near(world("Cube"), before))

    aim(CTX["loc"])
    yield 4
    inp(trigger=True)
    yield 4
    yield from pull(PULL)
    changed = not near(ob("Cube").location, loc)
    inp(context=True)
    yield 5
    inp(context=False, trigger=False)
    yield 6
    check("origin_cancel", changed and near(ob("Cube").location, loc, 1e-5) and
          all_near(world("Cube"), before, 1e-5), (changed, ob("Cube").location[:]))

    # The origin snaps to a corner of its own geometry.
    t = ts()
    t.use_snap = True
    t.snap_elements_base = {'VERTEX'}
    corner = max(before, key=lambda co: (co - loc).dot(CTX["right"] + CTX["up"] - CTX["dir"]))
    aim(CTX["loc"])
    yield 6
    inp(trigger=True)
    yield 4
    yield from pull(corner - loc + Vector((0.006, 0.004, 0.0)))
    inp(trigger=False)
    yield 6
    check("origin_snaps_to_corner", near(ob("Cube").location, corner, 1e-4), (ob("Cube").location - corner)[:])
    check("origin_snap_geometry_stays", all_near(world("Cube"), before))
    t.use_snap = False

    # Two objects.
    fresh()
    add_cube("A", target(right=-0.2))
    add_cube("B", target())
    ob("B").rotation_euler = (0.3, 0.2, 0.5)
    ob("B").scale = (1.0, 1.5, 0.5)
    ts().use_transform_data_origin = True
    yield from scene_ready()
    before = world("A") + world("B")
    locs = [ob(n).location.copy() for n in "AB"]
    inp(trigger=True)
    yield 4
    yield from pull(PULL)
    inp(trigger=False)
    yield 6
    check("origins_move", all(near(ob(n).location, l + PULL) for n, l in zip("AB", locs)))
    check("origins_geometry_stays", all_near(world("A") + world("B"), before))


@part
def parents():
    fresh()
    child = add_cube("Child", target(right=0.25), 0.1, select=False)
    parent_ob = add_cube("Parent", target())
    bpy.context.view_layer.update()
    child.parent = parent_ob
    child.matrix_parent_inverse = parent_ob.matrix_world.inverted()
    ts().use_transform_skip_children = True
    yield from scene_ready()
    before, loc = world("Child"), ob("Parent").location.copy()
    inp(trigger=True)
    yield 4
    yield from pull(PULL)
    inp(trigger=False)
    yield 6
    check("skip_children_parent_moves", near(ob("Parent").location, loc + PULL))
    check("skip_children_child_stays", all_near(world("Child"), before))
    undo()
    yield 8
    check("skip_children_undo", near(ob("Parent").location, loc) and all_near(world("Child"), before))

    # Locations: turning the hand does not turn the object.
    ts().use_transform_skip_children = False
    turned = (CTX["dir"] + CTX["right"] * 0.15).normalized()
    results = []
    for only in (False, True):
        ts().use_transform_pivot_point_align = only
        aim(CTX["loc"])
        yield 6
        loc = ob("Parent").location.copy()
        inp(trigger=True)
        yield 4
        for i in range(0, 4):
            aim(CTX["loc"] + Vector((0.03, 0, 0)), CTX["dir"].lerp(turned, i / 3).normalized())
            yield 3
        inp(trigger=False)
        yield 6
        bpy.context.view_layer.update()
        angle = ob("Parent").matrix_world.to_quaternion().angle
        results.append((angle, (ob("Parent").location - loc).length))
        undo()
        yield 8
    check("only_locations", results[0][0] > 0.1 and results[1][0] < 1e-4 and results[1][1] > 0.05, results)


# -----------------------------------------------------------------------------
# Pivot and 3D cursor.

@part
def pivot():
    fresh()
    add_cube("C", target(right=0.1, up=0.1), 0.05)
    add_cube("A", target(right=-0.2), 0.05)
    add_cube("B", target(), 0.1)
    bpy.context.scene.cursor.location = target(up=-0.2)
    yield from scene_ready()
    locs = {n: ob(n).location.copy() for n in "ABC"}
    median = sum(locs.values(), Vector()) / 3
    low = Vector(min(l[i] for l in locs.values()) for i in range(3))
    high = Vector(max(l[i] for l in locs.values()) for i in range(3))
    for kind, expected in (('MEDIAN_POINT', median), ('BOUNDING_BOX_CENTER', (low + high) / 2),
                           ('CURSOR', target(up=-0.2)), ('ACTIVE_ELEMENT', locs["B"]),
                           ('INDIVIDUAL_ORIGINS', median)):
        ts().transform_pivot_point = kind
        yield 5
        st = inp()
        check("handles_" + kind.lower(), near(st["center"], expected), (st["center"], expected[:]))

    # Both hands apart: scale around the pivot, without moving along.
    for kind in ('CURSOR', 'ACTIVE_ELEMENT', 'INDIVIDUAL_ORIGINS'):
        ts().transform_pivot_point = kind
        aim(CTX["loc"])
        aim(CTX["loc"] - CTX["right"] * 0.2, (locs["B"] - CTX["loc"] + CTX["right"] * 0.2).normalized(), hand=0)
        yield 6
        inp(trigger=True)
        yield 4
        inp(left_trigger=True)
        yield 5
        for i in range(1, 5):
            aim(CTX["loc"] + CTX["right"] * 0.05 * i)
            yield 3
        yield 4
        size = ob("B").scale.x
        now = {n: ob(n).location.copy() for n in "ABC"}
        inp(trigger=False, left_trigger=False)
        yield 8
        if kind == 'INDIVIDUAL_ORIGINS':
            ok = all(near(now[n], locs[n]) for n in "ABC")
        else:
            center = target(up=-0.2) if kind == 'CURSOR' else locs["B"]
            ok = all(near(now[n], center + (locs[n] - center) * size, 5e-3) for n in "ABC")
        check("two_hands_" + kind.lower(), size > 1.3 and ok, (size, [(n, v[:]) for n, v in now.items()]))
        undo()
        yield 8
        if not near(ob("B").scale, (1, 1, 1)):
            undo()
            yield 8


@part
def cursor():
    fresh()
    add_cube("Behind", target(distance=1.2), 0.2)
    scene = bpy.context.scene
    scene.cursor.location = target()
    yield from scene_ready()
    check("cursor_hidden_is_no_target", inp()["hover"] != HOVER_CURSOR, inp()["hover"])
    ts().transform_pivot_point = 'CURSOR'
    # The handles are at the pivot, only the cursor is of interest here.
    ob("Behind").select_set(False)
    yield 6
    check("cursor_hover", inp()["hover"] == HOVER_CURSOR, inp()["hover"])
    behind = ob("Behind").location.copy()
    inp(trigger=True)
    yield 4
    yield from pull(PULL)
    inp(trigger=False)
    yield 6
    check("cursor_moves", near(scene.cursor.location, target() + PULL), (scene.cursor.location - target())[:])
    check("cursor_only", near(ob("Behind").location, behind))
    # Undo never changes the 3D cursor, so there must be no empty undo step.
    scene.cursor.location = target()
    aim(CTX["loc"])
    yield 5
    inp(trigger=True)
    yield 4
    yield from pull(PULL)
    changed = not near(scene.cursor.location, target())
    inp(context=True)
    yield 5
    inp(context=False, trigger=False)
    yield 6
    check("cursor_cancel", changed and near(scene.cursor.location, target(), 1e-5), changed)
    aim(CTX["loc"])
    yield 5
    yield from tap()
    check("cursor_tap_selects_behind", ob("Behind").select_get() and near(scene.cursor.location, target(), 1e-5))


# -----------------------------------------------------------------------------
# Commands.

@part
def menu_cursor():
    fresh()
    add_cube("A", target(right=-0.2), 0.1, select=False)
    add_cube("B", target(), 0.1)
    yield from scene_ready()
    scene = bpy.context.scene
    menu("CURSOR_TO_SELECTION")
    yield lambda: near(scene.cursor.location, target())
    check("cursor_to_selection", near(scene.cursor.location, target()) and inp()["cursor"], scene.cursor.location[:])
    ob("A").select_set(True)
    ob("B").select_set(False)
    yield 3
    menu("SELECTION_TO_CURSOR")
    yield lambda: near(ob("A").location, target())
    check("selection_to_cursor", near(ob("A").location, target()), ob("A").location[:])
    menu("CURSOR_SHOW")
    yield lambda: not inp()["cursor"]
    check("cursor_hide", not inp()["cursor"])
    for command, attr in (("AFFECT_ORIGINS", "use_transform_data_origin"),
                          ("AFFECT_LOCATIONS", "use_transform_pivot_point_align"),
                          ("AFFECT_PARENTS", "use_transform_skip_children")):
        menu(command)
        yield lambda: getattr(ts(), attr)
        on = getattr(ts(), attr)
        menu(command)
        yield lambda: not getattr(ts(), attr)
        check(command.lower(), on and not getattr(ts(), attr))
    for command, kind in (("PIVOT_BOUNDS", 'BOUNDING_BOX_CENTER'), ("PIVOT_CURSOR", 'CURSOR'),
                          ("PIVOT_INDIVIDUAL", 'INDIVIDUAL_ORIGINS'), ("PIVOT_ACTIVE", 'ACTIVE_ELEMENT'),
                          ("PIVOT_MEDIAN", 'MEDIAN_POINT')):
        menu(command)
        yield lambda: ts().transform_pivot_point == kind
        check(command.lower(), ts().transform_pivot_point == kind, ts().transform_pivot_point)


@part
def parent():
    fresh()
    add_cube("Child1", target(right=0.25), 0.1)
    add_cube("Child2", target(right=-0.25), 0.1)
    parent_ob = add_cube("Parent", target())
    parent_ob.rotation_euler = (0.2, 0.0, 0.7)
    yield from scene_ready()
    before = world("Child1") + world("Child2")
    menu("PARENT_SET")
    yield lambda: ob("Child1").parent
    check("parent_set", all(ob(n).parent == ob("Parent") for n in ("Child1", "Child2")))
    check("parent_keeps_place", all_near(world("Child1") + world("Child2"), before))
    for name in ("Child1", "Child2"):
        ob(name).select_set(False)
    yield 5
    inp(trigger=True)
    yield 4
    yield from pull(PULL)
    inp(trigger=False)
    yield 6
    check("children_follow", all_near(world("Child1") + world("Child2"), [co + PULL for co in before]))
    moved = world("Child1") + world("Child2")
    ob("Child1").select_set(True)
    ob("Child2").select_set(True)
    yield 3
    menu("PARENT_CLEAR")
    yield lambda: ob("Child1").parent is None
    check("parent_clear", ob("Child1").parent is None and ob("Child2").parent is None and
          all_near(world("Child1") + world("Child2"), moved))

    # Select the children, then tap the parent with Shift (B/Y held) and use the menu.
    fresh()
    add_cube("Child", target(right=0.25), 0.1)
    add_cube("Rig", target(), 0.1, select=False)
    yield from scene_ready()
    inp(context=True)
    yield 4
    yield from tap()
    inp(context=False)
    yield 5
    selected = {o.name for o in bpy.context.selected_objects}
    active = bpy.context.view_layer.objects.active.name
    check("shift_tap_parent", selected == {"Child", "Rig"} and active == "Rig", (selected, active))

    fresh()
    body = add_cube("Body", target(), 0.2)
    arm = bpy.data.armatures.new("Rig")
    rig = link(bpy.data.objects.new("Rig", arm), target())
    bpy.ops.object.mode_set(mode='EDIT')
    bone = arm.edit_bones.new("Bone")
    bone.head, bone.tail = (0, 0, -0.1), (0, 0, 0.1)
    bpy.ops.object.mode_set(mode='OBJECT')
    body.select_set(True)
    yield from scene_ready()
    menu("PARENT_SET_WEIGHTS")
    yield lambda: ob("Body").parent
    check("parent_weights", ob("Body").parent == ob("Rig") and "Bone" in ob("Body").vertex_groups and
          any(m.type == 'ARMATURE' for m in ob("Body").modifiers))


# -----------------------------------------------------------------------------
# Physics.

def rigid(name, kind='ACTIVE', kinematic=False):
    o = ob(name)
    with bpy.context.temp_override(object=o, active_object=o, selected_objects=[o]):
        bpy.ops.rigidbody.object_add(type=kind)
    o.rigid_body.kinematic = kinematic
    return o


def settings(name):
    rb = ob(name).rigid_body
    return {p.identifier: str(getattr(rb, p.identifier)) for p in rb.bl_rna.properties if p.type in {'BOOLEAN', 'FLOAT', 'ENUM'}}


def playing():
    return bpy.context.screen.is_animation_playing if bpy.context.screen else any(
        w.screen.is_animation_playing for w in bpy.context.window_manager.windows)


def pos(name):
    dg = bpy.context.evaluated_depsgraph_get()
    return ob(name).evaluated_get(dg).matrix_world.translation.copy()


def play(on=True):
    if playing() != on:
        menu("ANIM_PLAY")
        yield lambda: playing() == on
        yield 3


@part
def grab_sim():
    """Grab active rigid bodies while the simulation runs."""
    fresh()
    bpy.context.scene.frame_end = 5000
    add_cube("Floor", target(up=-0.15), 0.1, select=False)
    ob("Floor").scale = (20, 20, 1)
    add_cube("Cube", target())
    rigid("Floor", 'PASSIVE')
    rigid("Cube")
    yield from scene_ready()
    before = settings("Cube")
    scene = bpy.context.scene
    yield from play()
    yield lambda: scene.frame_current > 5
    rest = pos("Cube")
    check("sim_rests", near(rest, target(), 5e-3), (rest - target())[:])
    aim(CTX["loc"])
    yield 3
    inp(trigger=True)
    yield 4
    yield from pull((0, 0, 0.2))
    held = pos("Cube")
    check("sim_grabbed_follows", near(held, rest + Vector((0, 0, 0.2)), 0.01), (held - rest)[:])
    frame = scene.frame_current
    yield lambda: scene.frame_current > frame + 8
    check("sim_grabbed_stays_in_hand", playing() and near(pos("Cube"), held, 1e-3), (pos("Cube") - held)[:])
    inp(trigger=False)
    yield lambda: pos("Cube").z < held.z - 0.1
    check("sim_released_falls", pos("Cube").z < held.z - 0.1, (held.z, pos("Cube").z))
    yield lambda: abs(pos("Cube").z - rest.z) < 5e-3
    check("sim_lands", abs(pos("Cube").z - rest.z) < 5e-3, (pos("Cube").z, rest.z))
    check("sim_settings_stay", settings("Cube") == before)

    # Cancel: the object goes back to its start, the simulation goes on from where it was grabbed.
    start = ob("Cube").location.copy()
    at = pos("Cube")
    aim_at(at)
    CTX["dir_grab"] = (at - CTX["loc"]).normalized()
    yield 4
    inp(trigger=True)
    yield 4
    for i in range(0, 5):
        aim(CTX["loc"] + Vector((0.03, 0, 0.04 * i)), CTX["dir_grab"])
        yield 2
    lifted = pos("Cube")
    inp(context=True)
    yield 4
    inp(context=False, trigger=False)
    yield 6
    check("sim_cancel", lifted.z > at.z + 0.1 and near(ob("Cube").location, start, 1e-4) and
          near(pos("Cube"), at, 0.01), (lifted[:], at[:], pos("Cube")[:], start[:], ob("Cube").location[:]))
    check("sim_cancel_settings_stay", settings("Cube") == before)
    yield from play(False)
    check("sim_paused", not playing())


@part
def rigid_undo():
    """Choosing the other type of rigid body in the menu is one undo step, whatever is selected."""
    def types():
        return {n: ob(n).rigid_body.type if ob(n).rigid_body else None for n in "AB"}

    for name, second in (("rigid_type", 'ACTIVE'), ("rigid_type_and_add", None)):
        fresh()
        for i, (n, kind) in enumerate((("B", second), ("A", 'ACTIVE'))):
            add_cube(n, target(right=0.3 * i))
            if kind:
                rigid(n, kind)
        yield from scene_ready()
        for n in "BA":
            ob(n).select_set(True)
            bpy.context.view_layer.objects.active = ob(n)
        undo_push()
        before = types()
        menu("RIGID_BODY_PASSIVE")
        yield lambda: set(types().values()) == {'PASSIVE'}
        yield 4
        check(name + "_changes", set(types().values()) == {'PASSIVE'}, types())
        undo()
        yield 6
        check(name + "_one_undo_step", types() == before, (before, types()))


@part
def stack():
    fresh()
    scene = bpy.context.scene
    scene.frame_end = 5000
    add_cube("Floor", target(up=-0.4), 0.1, select=False)
    ob("Floor").scale = (40, 40, 1)
    names = ["S0", "S1", "S2"]
    base = ob("Floor").location + Vector((0, 0, 0.05))
    for i, name in enumerate(names):
        add_cube(name, base + Vector((0, 0, 0.05 + i * 0.1)), 0.1, select=False)
        ob(name).select_set(False)
    # The hand in front of the stack, pushing sideways with a cube.
    push_from = base + Vector((0, 0, 0.2)) - CTX["right"] * 0.25
    add_cube("Pusher", push_from, 0.1)
    yield from scene_ready()
    for name in names:
        ob(name).select_set(True)
    ob("Pusher").select_set(False)
    bpy.context.view_layer.objects.active = ob("S0")
    yield 3
    menu("RIGID_BODY_ACTIVE")
    yield lambda: ob("S2").rigid_body
    check("menu_active", all(ob(n).rigid_body and ob(n).rigid_body.type == 'ACTIVE' for n in names))
    for name in names:
        ob(name).select_set(False)
    for name in ("Pusher", "Floor"):
        ob(name).select_set(True)
        bpy.context.view_layer.objects.active = ob(name)
    yield 3
    menu("RIGID_BODY_PASSIVE")
    yield lambda: ob("Pusher").rigid_body
    check("menu_passive", all(ob(n).rigid_body and ob(n).rigid_body.type == 'PASSIVE' for n in ("Pusher", "Floor")))
    ob("Floor").select_set(False)
    bpy.context.view_layer.objects.active = ob("Pusher")
    yield 3
    menu("RIGID_BODY_ANIMATED")
    yield lambda: ob("Pusher").rigid_body.kinematic
    check("menu_animated", ob("Pusher").rigid_body.kinematic and not ob("Floor").rigid_body.kinematic)
    before = {n: settings(n) for n in names + ["Pusher", "Floor"]}
    undo_push()

    menu("ANIM_START")
    yield 4
    yield from play()
    yield lambda: scene.frame_current > 8
    rest = {n: pos(n) for n in names}
    check("stack_stands", all((rest[n] - ob(n).location).length < 0.02 for n in names))
    direction = (push_from - CTX["loc"]).normalized()
    aim(CTX["loc"], direction)
    yield 4
    inp(trigger=True)
    yield 4
    for i in range(1, 28):
        aim(CTX["loc"] + CTX["right"] * 0.02 * i, direction)
        yield 2
    inp(trigger=False)
    yield 10
    end = {n: pos(n) for n in names}
    check("stack_falls", (end["S2"] - rest["S2"]).length > 0.05, {n: (end[n] - rest[n])[:] for n in names})
    yield from play(False)
    end = {n: pos(n) for n in names}
    for name in names:
        ob(name).select_set(True)
    ob("Pusher").select_set(False)
    bpy.context.view_layer.objects.active = ob("S0")
    yield 3
    menu("PHYSICS_APPLY")
    yield lambda: near(ob("S2").location, end["S2"])
    check("apply_end_pose", all(near(ob(n).location, end[n]) for n in names))
    menu("ANIM_START")
    yield lambda: scene.frame_current == 1
    yield 4
    check("apply_starts_there", all(near(pos(n), end[n], 5e-3) for n in names),
          {n: (pos(n) - end[n])[:] for n in names})
    check("stack_settings_stay", before == {n: settings(n) for n in before})

    # Baking, and the hint when it does not fit anymore.
    scene.frame_end = 30
    scene.rigidbody_world.point_cache.frame_end = 30
    menu("PHYSICS_BAKE")
    yield lambda: scene.rigidbody_world.point_cache.is_baked
    check("bake", scene.rigidbody_world.point_cache.is_baked)
    menu("PHYSICS_BAKE_DELETE")
    yield lambda: not scene.rigidbody_world.point_cache.is_baked
    check("bake_delete", not scene.rigidbody_world.point_cache.is_baked)
    menu("RIGID_BODY_ACTIVE")
    yield lambda: not ob("S0").rigid_body
    check("menu_remove", not any(ob(n).rigid_body for n in names))


@part
def cloth():
    fresh()
    with window_override():
        bpy.ops.mesh.primitive_grid_add(x_subdivisions=6, y_subdivisions=6, size=0.4, location=target())
    bpy.context.object.name = "Cloth"
    yield from scene_ready()
    menu("PHYSICS_CLOTH")
    yield lambda: "CLOTH" in {m.type for m in ob("Cloth").modifiers}
    check("cloth_add", "CLOTH" in {m.type for m in ob("Cloth").modifiers})
    for v in ob("Cloth").data.vertices:
        v.select = v.co.y > 0.19
    for e in ob("Cloth").data.edges:
        e.select = False
    for p in ob("Cloth").data.polygons:
        p.select = False
    ts().mesh_select_mode = (True, False, False)
    bpy.ops.object.mode_set(mode='EDIT')
    yield 6
    menu("PHYSICS_PIN")
    yield lambda: ob("Cloth").modifiers[0].settings.vertex_group_mass
    check("cloth_pin", ob("Cloth").modifiers[0].settings.vertex_group_mass == "Pin", ob("Cloth").vertex_groups.keys())
    bpy.ops.object.mode_set(mode='OBJECT')
    group = ob("Cloth").vertex_groups["Pin"].index
    pinned = {v.index for v in ob("Cloth").data.vertices if any(g.group == group for g in v.groups)}
    check("cloth_pin_selection", pinned == {v.index for v in ob("Cloth").data.vertices if v.co.y > 0.19}, pinned)
    yield 5

    def heights():
        dg = bpy.context.evaluated_depsgraph_get()
        o = ob("Cloth").evaluated_get(dg)
        return [(o.matrix_world @ v.co).z for v in o.data.vertices]
    start = heights()
    yield from play()
    yield lambda: bpy.context.scene.frame_current > 12
    now = heights()
    check("cloth_falls", min(now) < min(start) - 0.02, (min(start), min(now)))
    check("cloth_is_held", all(abs(now[i] - start[i]) < 1e-3 for i in pinned))
    yield from play(False)
    for command, kind in (("PHYSICS_CLOTH", 'CLOTH'), ("PHYSICS_COLLISION", 'COLLISION'),
                          ("PHYSICS_SOFT_BODY", 'SOFT_BODY')):
        had = kind in {m.type for m in ob("Cloth").modifiers}
        menu(command)
        yield lambda: (kind in {m.type for m in ob("Cloth").modifiers}) != had
        has = kind in {m.type for m in ob("Cloth").modifiers}
        check(command.lower() + "_toggle", has != had, (had, has))


# -----------------------------------------------------------------------------

def main():
    bpy.context.preferences.view.show_splash = False
    for o in list(bpy.data.objects):
        bpy.data.objects.remove(o)
    yield 0
    with window_override():
        bpy.ops.wm.xr_session_toggle()
    yield lambda: bpy.context.window_manager.xr_session_state and inp()["updates"] > 30
    xr = bpy.context.window_manager.xr_session_state
    CTX["loc"] = Vector(xr.controller_aim_location_get(bpy.context, 1))
    CTX["dir"] = Quaternion(xr.controller_aim_rotation_get(bpy.context, 1)) @ Vector((0, 0, -1))
    # Level, so that directions are easy to follow.
    CTX["dir"].z = 0.0
    CTX["dir"].normalize()
    CTX["right"] = CTX["dir"].cross(Vector((0, 0, 1))).normalized()
    CTX["up"] = CTX["right"].cross(CTX["dir"])
    inp(menu=MENU_WINDOWS)  # Panels would be in the way of the ray.
    bpy.ops.wm.xr_debug_action(idname="", user_path="/user/hand/right", hand_tool=0)
    yield 5
    for name in os.environ.get("PART", ",".join(PARTS)).split(","):
        log("PART", name)
        yield from PARTS[name]()


RUN = {"gen": main(), "wait": None, "time": 0.0}


def driver():
    wait = RUN["wait"]
    try:
        if callable(wait):
            if not wait() and time.time() < RUN["time"] + WAIT_MAX:
                return 0.05
        elif wait and inp()["updates"] < wait and time.time() < RUN["time"] + WAIT_MAX:
            return 0.02
        result = next(RUN["gen"])
        RUN["time"] = time.time()
        if callable(result) or not result:
            RUN["wait"] = result
        else:
            RUN["wait"] = inp()["updates"] + result
        return 0.02
    except StopIteration:
        pass
    except Exception as ex:
        import traceback
        traceback.print_exc()
        log("EXCEPTION", ex)
        FAILED.append("exception")
    log("SUMMARY", len(PASSED), "passed,", len(FAILED), "failed:", FAILED)
    bpy.ops.wm.quit_blender()
    return None


bpy.ops.preferences.addon_enable(module="viewport_vr_preview")
bpy.app.timers.register(driver, first_interval=2.0)
