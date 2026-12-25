# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Seams and unwrapping at the object, with the hand and the radial menu only.
PART=cube,cup,grid. SHOT=1 saves screenshots.

See README.md.
"""
import os
PARTS = os.environ.get("PART", "cube,cup,grid").split(",")
os.environ["PART"] = "none"
src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "test_workflow.py")).read()
exec(src.split('\nif "model" in P:')[0])  # Helpers and the start of the session.
P = PARTS


def new_mesh(kind):
    def fn():
        empty()
        at = CTX["loc"] + CTX["dir"] * 0.6
        if kind == "cube":
            bpy.ops.mesh.primitive_cube_add(size=0.2, location=at)
        else:
            bpy.ops.mesh.primitive_cylinder_add(vertices=16, radius=0.1, depth=0.2, location=at)
        if kind == "cup":
            # Open at the top.
            b = bmesh.new()
            b.from_mesh(ob().data)
            bmesh.ops.delete(b, geom=[f for f in b.faces if f.normal.z > 0.9], context='FACES_ONLY')
            b.to_mesh(ob().data)
            b.free()
            # An edge of the side at the ray.
            ob().rotation_euler.z = math.pi / 2
        # The UV map of the primitive would hide that nothing was unwrapped.
        for uv in ob().data.uv_layers[0].uv:
            uv.vector = (0, 0)
        bpy.ops.object.mode_set(mode='EDIT')
        bpy.ops.mesh.select_mode(type='EDGE')
        bpy.ops.mesh.select_all(action='DESELECT')
        bpy.ops.ed.undo_push(message="setup")
    step(in_window(fn), 1.5)


def uvs():
    b = bm()
    layer = b.loops.layers.uv.active
    return [[l[layer].uv.copy() for l in f.loops] for f in b.faces] if layer else []


def area(face):
    return 0.5 * abs(sum(a.x * b.y - b.x * a.y for a, b in zip(face, face[1:] + face[:1])))


def islands():
    """Faces that are connected in the UV map. Packed islands can touch at a seam."""
    b = bm()
    layer = b.loops.layers.uv.active
    b.faces.ensure_lookup_table()
    group = list(range(len(b.faces)))
    for e in b.edges:
        if len(e.link_loops) == 2 and not e.seam:
            a, c = e.link_loops
            if ((a[layer].uv - c.link_loop_next[layer].uv).length < 1e-4 and
                    (a.link_loop_next[layer].uv - c[layer].uv).length < 1e-4):
                old, new = group[c.face.index], group[a.face.index]
                group = [new if g == old else g for g in group]
    return len(set(group))


def seams():
    return sum(e.seam for e in bm().edges)


def selection():
    return [e.index for e in bm().edges if e.select], [f.index for f in bm().faces if f.select]


def like_operator(name, fn):
    """The same UV map as with Blender's operator on the whole mesh, in one undo step."""
    step(lambda: CTX.update(got=uvs()), 0.1)
    cmd("COMMAND_UNDO", 1.0)
    step(lambda: check(name + "_undo", uvs() != CTX["got"], ""), 0.1)

    def run():
        bpy.ops.ed.undo_push(message="before the operator")
        bpy.ops.mesh.select_all(action='SELECT')
        fn()
        bpy.ops.ed.undo_push(message="operator")
        err = max((a - b).length for f, g in zip(CTX["got"], uvs()) for a, b in zip(f, g))
        check(name + "_like_blender", err < 1e-4, err)
        bpy.ops.ed.undo()
    step(in_window(run), 0.7)


def uv_menu(*labels):
    close_menu()
    choose("Modify...", "UV...", *labels)


def pick_edges(fn):
    """Several edges like with the brush (tested in test_live.py)."""
    def run():
        for e in bm().edges:
            e.select = bool(fn(e))
        bm().select_flush_mode()
        bmesh.update_edit_mesh(ob().data)
        bpy.ops.ed.undo_push(message="select")
        CTX["sel"] = selection()
    step(in_window(run), 0.7)


if "cube" in P:
    new_mesh("cube")
    # Without a selection there is only a message.
    uv_menu("Mark Seam")
    expect("mark_nothing", lambda st: (seams() == 0, seams()))
    close_menu()
    # One edge with the hand: the right one of the front.
    cmd("COMMAND_SELECT_MODE_EDGE")
    tap((0, 0.095, 0))
    expect("edge_selected", lambda st: (len(selection()[0]) == 1, selection()))
    uv_menu("Mark Seam")
    expect("mark_one", lambda st: (seams() == 1, seams()))
    choose("Modify...", "UV...")
    shot("uv_menu")
    choose("Clear Seam")
    expect("clear_one", lambda st: (seams() == 0, seams()))
    cmd("COMMAND_UNDO", 1.0)
    expect("clear_undo", lambda st: (seams() == 1, seams()))
    close_menu()
    # A cross: 7 of 12 edges are seams.
    pick_edges(lambda e: abs(sum(v.co.z for v in e.verts)) < 1e-4 or (
        all(v.co.z > 0 for v in e.verts) and any(v.co.x < 0 for v in e.verts)))
    uv_menu("Mark Seam")
    expect("mark_cross", lambda st: (seams() == 7, seams()))
    close_menu()
    cmd("COMMAND_SELECT_MODE_FACE")
    step(in_window(lambda: bpy.ops.mesh.select_all(action='DESELECT')), 0.7)
    shot("uv_seams")
    step(in_window(bpy.ops.ed.undo), 0.7)
    cmd("COMMAND_SELECT_MODE_EDGE")
    uv_menu("Unwrap")
    expect("unwrap", lambda st: (islands() == 1 and all(area(f) > 0.01 for f in uvs()) and
                                 max(area(f) for f in uvs()) < 1.01 * min(area(f) for f in uvs()),
                                 (islands(), [round(area(f), 4) for f in uvs()])))
    expect("unwrap_keeps_selection", lambda st: (selection() == CTX["sel"], (selection(), CTX["sel"])))
    like_operator("unwrap", lambda: bpy.ops.uv.unwrap())
    uv_menu("Smart UV")
    expect("smart", lambda st: (islands() == 6, islands()))
    like_operator("smart", lambda: bpy.ops.uv.smart_project())
    # Pack after shrinking everything into a corner.
    uv_menu("Smart UV")

    def small():
        layer = bm().loops.layers.uv.active
        for f in bm().faces:
            for l in f.loops:
                l[layer].uv *= 0.1
        bmesh.update_edit_mesh(ob().data)
        bpy.ops.ed.undo_push(message="small")
    step(in_window(small), 0.7)
    uv_menu("Pack Islands")
    expect("pack", lambda st: (max(max(c) for f in uvs() for c in f) > 0.9, ""))
    # The UV map follows new seams.
    uv_menu("Live Unwrap")
    expect("live_on", lambda st: (scene_().tool_settings.use_edge_path_live_unwrap and "*Live Unwrap" in st["labels"], st["labels"]))
    uv_menu("Unwrap")
    step(lambda: CTX.update(n=islands(), uvs=uvs()), 0.1)
    close_menu()
    pick_edges(lambda e: all(v.co.z < 0 for v in e.verts))
    uv_menu("Mark Seam")
    expect("live_unwrap", lambda st: (CTX["n"] == 1 and islands() == 5 and uvs() != CTX["uvs"], (CTX["n"], islands())))
    uv_menu("Live Unwrap")
    expect("live_off", lambda st: (not scene_().tool_settings.use_edge_path_live_unwrap, ""))
    uv_menu("UV Editor")
    settle()
    expect("editor_opens", lambda st: (win_of('IMAGE_EDITOR') is not None and win_of('IMAGE_EDITOR').screen.areas[0].ui_type == 'UV', ""))
    expect("editor_shows_selection", lambda st: (scene_().tool_settings.use_uv_select_sync, ""))
    shot("uv_editor")

if "cup" in P:
    new_mesh("cup")
    cmd("COMMAND_SELECT_MODE_EDGE")
    # The edge from the top to the bottom at the ray, then the ring of the bottom.
    tap()
    expect("cup_edge", lambda st: (len(selection()[0]) == 1, selection()))
    uv_menu("Mark Seam")
    close_menu()
    pick_edges(lambda e: all(v.co.z < 0 for v in e.verts))
    uv_menu("Mark Seam")
    expect("cup_seams", lambda st: (seams() == 17, seams()))
    uv_menu("Unwrap")
    expect("cup_unwrap", lambda st: (islands() == 2 and all(area(f) > 0.001 for f in uvs()), islands()))
    like_operator("cup_unwrap", lambda: bpy.ops.uv.unwrap())
    uv_menu("Unwrap")
    expect("cup_unwrap_again", lambda st: (islands() == 2 and all(area(f) > 0.001 for f in uvs()), islands()))
    uv_menu("UV Grid")
    close_menu()
    settle()
    shot("uv_cup_grid")

if "grid" in P:
    def state():
        return ([i.name for i in bpy.data.images], [m.name for m in bpy.data.materials],
                [m.name for m in ob().data.materials])
    new_mesh("cube")
    step(lambda: CTX.update(state=state()), 0.1)
    settings = lambda: bpy.context.window_manager.xr_session_settings
    step(lambda: CTX.update(shading=settings().shading.type), 0.1)
    uv_menu("Smart UV")
    uv_menu("UV Grid")
    expect("grid_on", lambda st: (settings().show_uv_grid and "*UV Grid" in st["labels"] and settings().shading.type == 'SOLID', st["labels"]))
    close_menu()
    settle()
    shot("uv_grid")
    expect("grid_no_new_data", lambda st: (state() == CTX["state"], state()))
    # It can be turned off in object mode.
    step(in_window(lambda: bpy.ops.object.mode_set(mode='OBJECT')), 1.0)
    shot("uv_grid_object")
    choose("View...")
    expect("grid_in_view_menu", lambda st: ("*UV Grid" in st["labels"], st["labels"]))
    choose("UV Grid")
    expect("grid_off", lambda st: (not settings().show_uv_grid and settings().shading.type == CTX["shading"], settings().shading.type))
    close_menu()
    settle()
    shot("uv_grid_off")

exec("def done():" + tail)
