# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Slide, shrink/fatten, bisect, spin, rip and knife in the hand, compared with Blender's operators.
PART=slide,fatten,bisect,spin,rip,knife,menu. SHOT=1 saves screenshots.

See README.md.
"""
import os
PARTS = os.environ.get("PART", "slide,fatten,bisect,spin,rip,knife,menu").split(",")
os.environ["PART"] = "none"
src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "test_workflow.py")).read()
exec(src.split('\nif "model" in P:')[0])  # Helpers and the start of the session.
P = PARTS

SLIDE, FATTEN, BISECT, SPIN, RIP, KNIFE = range(6, 12)
O = (0, 0, 0)
# Length of the tools in the hand.
TIP = 0.08


def tool(value):
    step(lambda: bpy.ops.wm.xr_debug_action(
        idname="", user_path="/user/hand/right", loc=CTX["loc"], rot=(1, 0, 0, 0),
        hand_tool=value), 0.7)


def gesture(**kw):
    step(lambda: bpy.ops.wm.xr_debug_gesture(**kw), 0.7)


def cubes(offset=O, mode='FACE', cuts=0, select=False, mirror=False, second=None, turned=False):
    """Cube of 0.2 m, the ray hits the center of its front (+X) at a distance of 0.5. Its axes are
    the axes of the world. A second one, that is in edit mode too, is at the offset \\a second.
    \\a turned: the X axis is 5 degrees off the right side of the hand."""
    def fn():
        empty()
        rot = bpy.context.window_manager.xr_session_state.controller_aim_rotation_get(bpy.context, 1)
        CTX["right"] = Quaternion(rot) @ Vector((1, 0, 0))
        CTX["at"] = CTX["loc"] + CTX["dir"] * 0.5 - Vector((0.1, 0, 0)) + Vector(offset)
        for i, off in enumerate([second, O] if second else [O]):
            bpy.ops.mesh.primitive_cube_add(size=0.2, location=CTX["at"] + Vector(off))
            bpy.context.active_object.name = "Second" if second and i == 0 else "First"
        for o in bpy.data.objects:
            o.select_set(True)
            o.data.use_mirror_x = mirror
            if turned:
                o.rotation_euler.z = math.atan2(CTX["right"].y, CTX["right"].x) + math.radians(5)
        bpy.ops.object.mode_set(mode='EDIT')
        bpy.ops.mesh.select_mode(type=mode)
        if cuts:
            bpy.ops.mesh.select_all(action='SELECT')
            bpy.ops.mesh.subdivide(number_cuts=cuts)
        bpy.ops.mesh.select_all(action='SELECT' if select else 'DESELECT')
        bpy.context.view_layer.update()
        bpy.ops.ed.undo_push(message="setup")
        CTX["start"] = mesh()
    step(in_window(fn), 1.5)


def pick(fn, kind="faces"):
    """Select the elements for which \\a fn of the center is true."""
    def run():
        for o in bpy.context.objects_in_mode:
            b = bmesh.from_edit_mesh(o.data)
            for e in getattr(b, kind):
                if fn(sum((v.co for v in e.verts), Vector()) / len(e.verts)):
                    e.select = True
            b.select_flush_mode()
            bmesh.update_edit_mesh(o.data)
        bpy.ops.ed.undo_push(message="setup selection")
        CTX["start"] = mesh()
    step(in_window(run), 0.7)


def mesh():
    """Everything that matters for comparing: locations, edges and faces by their center."""
    result = {}
    for o in bpy.context.objects_in_mode:
        b = bmesh.from_edit_mesh(o.data)
        result[o.name] = [
            [v.co.copy() for v in b.verts],
            [(e.verts[0].co + e.verts[1].co) / 2 for e in b.edges],
            [sum((v.co for v in f.verts), Vector()) / len(f.verts) for f in b.faces]]
    return result


def same(a, b, eps=5e-4):
    """The same elements in any order."""
    if a.keys() != b.keys():
        return False
    for name in a:
        for x, y in zip(a[name], b[name]):
            if len(x) != len(y):
                return False
            rest = list(y)
            for co in x:
                best = min(range(len(rest)), key=lambda i: (rest[i] - co).length)
                if (rest.pop(best) - co).length > eps:
                    return False
    return True


def info(m):
    return {k: [len(x) for x in v] for k, v in m.items()}


def press(offset=O):
    do(offset=offset)
    do(trigger=True)


def move(offset, start=O):
    for f in (0.4, 0.7, 1.0):
        do(offset=tuple(a + (b - a) * f for a, b in zip(start, offset)))


def release():
    do(trigger=False, wait=1.0)
    do(offset=O)


def cancelled(name):
    """B while the trigger is held."""
    step(lambda: check(name + "_live", not same(mesh(), CTX["start"]), info(mesh())), 0.1)
    do(context=True)
    do(context=False)
    release()
    step(lambda: check(name + "_cancel", same(mesh(), CTX["start"], 1e-6), info(mesh())), 0.1)


def compare(name, *fns):
    """The result is the one of Blender's operators, and one undo step."""
    def result():
        CTX["got"] = mesh()
        check(name + "_changes", not same(CTX["got"], CTX["start"]), info(CTX["got"]))
    step(result, 0.1)
    cmd("COMMAND_UNDO", 1.0)
    step(lambda: check(name + "_undo", same(mesh(), CTX["start"], 1e-6), info(mesh())), 0.1)

    def run():
        ok = False
        for i, fn in enumerate(fns):
            if i:
                bpy.ops.ed.undo()
            bpy.ops.ed.undo_push(message="before the operator")
            fn()
            bpy.ops.ed.undo_push(message="operator")
            ok = ok or same(CTX["got"], mesh())
        check(name + "_like_blender", ok, "" if ok else (info(CTX["got"]), info(mesh()), diff(CTX["got"], mesh())))
    step(in_window(run), 0.7)


def diff(a, b):
    """The first vertices without a counterpart, for finding errors."""
    r = []
    for name in a:
        for x, y in ((a, b), (b, a)):
            r.append([tuple(round(c, 4) for c in co) for co in x[name][0]
                      if min((co - o).length for o in y[name][0]) > 5e-4][:4])
    return r


def unchanged(name):
    step(lambda: check(name, same(mesh(), CTX["start"], 1e-6), info(mesh())), 0.1)


if "slide" in P:
    # The ray hits the middle of an edge of the loop around the cube.
    for mirror in (False, True):
        cubes((0, 0.05, 0), 'EDGE', cuts=1, mirror=mirror)
        pick(lambda c: abs(c.z) < 1e-4 and max(abs(c.x), abs(c.y)) > 0.09, "edges")
        tool(SLIDE)
        press()
        move((0, 0, 0.04))
        if mirror:
            release()
            compare("slide_mirror", lambda: bpy.ops.transform.edge_slide(value=0.4, mirror=True),
                    lambda: bpy.ops.transform.edge_slide(value=-0.4, mirror=True))
            continue
        cancelled("slide")
        press()
        move((0, 0, 0.04))
        shot("mesh_slide")
        release()
        step(lambda: check("slide_follows_hand", sum(abs(v.z - 0.04) < 1e-3 for v in mesh()["First"][0]) == 8,
                           [round(v.z, 4) for v in mesh()["First"][0]]), 0.1)
        compare("slide", lambda: bpy.ops.transform.edge_slide(value=0.4),
                lambda: bpy.ops.transform.edge_slide(value=-0.4))
        press()
        release()
    # A single vertex.
    cubes(mode='VERT', cuts=1)
    tool(SLIDE)
    press()
    move((0, 0.01, 0.05))
    release()
    compare("slide_vertex", lambda: (
        pick_now(lambda c: near(c, (0.1, 0, 0))),
        bpy.ops.transform.vert_slide(value=0.5, direction=(0, 0.01, 0.05))))
    # Two objects.
    cubes((0, 0.05, 0), 'EDGE', cuts=1, second=(0, 0.4, 0))
    pick(lambda c: abs(c.z) < 1e-4 and max(abs(c.x), abs(c.y)) > 0.09, "edges")
    press()
    move((0, 0, 0.04))
    release()
    compare("slide_two_objects", lambda: bpy.ops.transform.edge_slide(value=0.4),
            lambda: bpy.ops.transform.edge_slide(value=-0.4))


def tip_at(co):
    """Offset of the hand so that the tip of its tool is there, from the center of the cube."""
    return tuple(CTX["at"] + Vector(co) - CTX["dir"] * TIP - CTX["loc"])


def pick_now(fn):
    for o in bpy.context.objects_in_mode:
        b = bmesh.from_edit_mesh(o.data)
        # In edge mode only edges can be selected.
        by_edge = bpy.context.scene.tool_settings.mesh_select_mode[1]
        for e in b.edges if by_edge else b.verts:
            if all(fn(v.co) for v in (e.verts if by_edge else [e])):
                e.select = True
        b.select_flush_mode()
        bmesh.update_edit_mesh(o.data)


if "fatten" in P:
    for name, second, mirror in (("fatten", None, False), ("fatten_two_objects", (0, 0.5, 0), False),
                                 ("fatten_mirror", None, True)):
        cubes((0, 0.05, 0.05), cuts=1, select=not mirror, second=second, mirror=mirror)
        tool(FATTEN)
        if mirror:
            pick(lambda c: c.x > 0.09)
        if name == "fatten":
            # A tap changes nothing.
            press()
            release()
            unchanged("fatten_tap")
            press()
            move((-0.03, 0, 0))
            cancelled("fatten")
        press()
        move((0.03, 0, 0))
        release()
        compare(name, lambda m=mirror: bpy.ops.transform.shrink_fatten(value=0.03, **({"mirror": True} if m else {})))


def bisect(at, no, **kw):
    if not any(f.select for o in bpy.context.objects_in_mode for f in bmesh.from_edit_mesh(o.data).faces):
        bpy.ops.mesh.select_all(action='SELECT')
    bpy.ops.mesh.bisect(plane_co=CTX["at"] + Vector(at), plane_no=no, **kw)


if "bisect" in P:
    # The tip is in the cube, 0.03 beside its center.
    def inside():
        CTX["in"] = tip_at((0, 0.03, 0))
        inp(offset=CTX["in"])
    for name, second, fill, clear in (("bisect", None, 0, 0), ("bisect_two_objects", (0.3, 0, 0), 0, 0),
                                      ("bisect_fill_clear", None, 1, 1)):
        cubes(second=second)
        tool(BISECT)
        if fill:
            choose("Hand Tools...", "More...", "Bisect: Fill")
            shot("mesh_tools_page_2")
            choose("Bisect: Clear")
            close_menu()
        step(inside)
        do(trigger=True, wait=1.0)
        shot("mesh_" + name)
        cancelled(name)
        step(inside)
        do(trigger=True)
        release()
        compare(name, lambda f=fill, c=clear: bisect((0, 0.03, 0), CTX["right"], use_fill=bool(f), clear_outer=bool(c)))
    choose("Hand Tools...", "More...", "Bisect: Fill")
    choose("Bisect: Clear")
    close_menu()
    # Close to an axis of the object the plane jumps to it.
    cubes(turned=True)
    step(inside)
    do(trigger=True)
    release()
    compare("bisect_magnet", lambda: bisect((0, 0.03, 0), ob().matrix_world.col[0].xyz))
    # Beside the mesh nothing changes, also not the selection.
    cubes()
    step(lambda: inp(offset=tuple(Vector(CTX["in"]) + Vector((0, 0.5, 0)))))
    do(trigger=True)
    release()
    unchanged("bisect_beside")
    step(lambda: check("bisect_beside_selection", selected() == 0, selected()), 0.1)
    # Without a selected face it cuts everything. Selected vertices are still selected if it doesn't.
    def corners():
        return [v.co.z > 0 and v.co.y > 0 for v in bm().verts], sum(v.select for v in bm().verts)
    for name in ("bisect_cancel_selection", "bisect_beside_vertices"):
        cubes(mode='VERT')
        step(in_window(lambda: (pick_now(lambda c: c.y > 0.09 and c.z > 0.09),
                                bpy.ops.ed.undo_push(message="setup selection"), CTX.update(start=mesh()))), 0.7)
        step(lambda: check("bisect_setup", corners()[1] == 2 and selected() == 0, corners()), 0.1)
        if name == "bisect_cancel_selection":
            step(inside)
            do(trigger=True, wait=1.0)
            cancelled("bisect_vertices")
        else:
            step(lambda: inp(offset=tuple(Vector(CTX["in"]) + Vector((0, 0.5, 0)))))
            do(trigger=True)
            release()
        step(lambda n=name: check(n, [v.select for v in bm().verts] == corners()[0], corners()), 0.1)

if "spin" in P:
    def spin(steps, angle):
        bpy.ops.mesh.spin(steps=steps, angle=angle, center=CTX["at"] + Vector((0, 0.2, 0.1)),
                          axis=CTX["dir"])

    def center():
        CTX["spin"] = tip_at((0, 0.2, 0.1))
        inp(offset=CTX["spin"])
    for name, second in (("spin", None), ("spin_two_objects", (0.4, 0, 0))):
        cubes(second=second)
        pick(lambda c: c.y > 0.09)
        tool(SPIN)
        step(center)
        do(trigger=True)
        for roll in (10, 20, 30):
            gesture(roll=roll)
        shot("mesh_" + name)
        if not second:
            # The selection turns with the hand, clockwise as seen from there.
            def turned():
                b = bmesh.from_edit_mesh(bpy.data.objects["First"].data)
                c = [f.calc_center_median() for f in b.faces if f.select]
                at = Vector((0, 0.2, 0.1))
                to = at + Matrix.Rotation(math.pi / 2, 3, CTX["dir"]) @ (Vector((0, 0.1, 0)) - at)
                check("spin_follows_hand", len(c) == 1 and near(c[0], to), ([x[:] for x in c], to[:]))
            step(turned, 0.1)
            cancelled("spin")
            gesture(roll=0)
            step(center)
            do(trigger=True)
            for roll in (10, 20, 30):
                gesture(roll=roll)
            # Another step.
            step(lambda: bpy.ops.wm.xr_debug_gesture(roll=30, stick_on=True, stick=(0, 1)), 0.05)
            gesture(roll=30, stick_on=True, stick=(0, 0))
            step(lambda: CTX.update(steps=(len(mesh()["First"][0]) - 8) // 4), 0.1)
            step(lambda: check("spin_stick", CTX["steps"] > 12, CTX["steps"]), 0.1)
        else:
            step(lambda: CTX.update(steps=12), 0.1)
        do(trigger=False, wait=1.0)
        gesture(roll=0)
        do(offset=O)
        compare(name, lambda: spin(CTX["steps"], math.pi / 2), lambda: spin(CTX["steps"], -math.pi / 2))
    gesture(stick_on=False)

if "rip" in P:
    def rip(select, move_by, beside):
        pick_now(select)
        at = CTX["at"] + Vector((0.1, 0, 0)) + Vector(beside)
        bpy.ops.mesh.rip(ray_start=at + Vector((0.05, 0, 0)), ray_dir=(-1, 0, 0))
        bpy.ops.transform.translate(value=move_by)
    cubes(mode='VERT', cuts=1)
    tool(RIP)
    press()
    move((0, 0.03, 0.01))
    cancelled("rip")
    press()
    move((0, 0.03, 0.01))
    shot("mesh_rip")
    release()
    compare("rip", lambda: rip(lambda c: near(c, (0.1, 0, 0)), (0, 0.03, 0.01), (0, 0.024, 0.008)))
    # An edge.
    cubes((0, 0.05, 0), mode='EDGE', cuts=1)
    press()
    move((0, 0, 0.03))
    release()
    compare("rip_edge", lambda: rip(lambda c: near(c, (0.1, 0, 0)) or near(c, (0.1, -0.1, 0)),
                                    (0, 0, 0.03), (0, -0.05, 0.02)))

if "knife" in P:
    def cut(faces, at, no):
        pick_now(lambda c: False)
        for f in bm().faces:
            if faces(f.calc_center_median()):
                f.select = True
        bmesh.update_edit_mesh(ob().data)
        bisect(at, no)
    # Close to the left edge of the front, to the right one.
    cubes((0, 0.095, 0))
    tool(KNIFE)
    press()
    move((0, 0.19, 0))
    shot("mesh_knife")
    do(context=True)
    do(context=False)
    release()
    unchanged("knife_cancel")
    press()
    move((0, 0.19, 0))
    release()
    step(lambda: check("knife_counts", counts() == (10, 15, 7), counts()), 0.1)
    step(lambda: check("knife_selects_cut", sum(e.select for e in bm().edges) == 1, ""), 0.1)
    compare("knife", lambda: cut(lambda c: c.x > 0.09, (0, 0, 0), (0, 0, 1)))
    # In one fast movement over several faces.
    cubes((0, 0.095, 0.03), cuts=3)
    press()
    do(offset=(0, 0.19, 0))
    release()
    step(lambda: check("knife_fast", counts()[2] == 96 + 4, counts()), 0.1)
    compare("knife_fast", lambda: cut(lambda c: c.x > 0.09 and -0.05 < c.z < 0, (0, 0, -0.03), (0, 0, 1)))
    # It starts and ends within a face: nothing to cut.
    cubes()
    press()
    move((0, 0.03, 0))
    release()
    unchanged("knife_within_face")

if "menu" in P:
    cubes(cuts=1)
    choose("Hand Tools...")
    expect("menu_first_page", lambda st: ([x.lstrip("*") for x in st["labels"]][:6] == ["Select & Move", "Select Brush", "Loop Cut", "Extrude", "Bevel", "Inset"], st["labels"]))
    choose("More...")
    expect("menu_second_page", lambda st: ([x.lstrip("*") for x in st["labels"]][:6] == ["Slide", "Shrink/Fatten", "Bisect", "Spin", "Rip", "Knife"], st["labels"]))
    shot("mesh_tools_menu")
    choose("Shrink/Fatten")
    close_menu()
    press()
    move((0.03, 0, 0))
    shot("mesh_fatten")
    release()
    step(lambda: check("menu_tool_works", not same(mesh(), CTX["start"]), info(mesh())), 0.1)

exec("def done():" + tail)
