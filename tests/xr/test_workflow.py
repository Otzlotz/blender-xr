# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Modeling a computer mouse in VR with the radial menus and hand tools only.
PART=model,modifiers,view,labels,hints,toggles,together. SHOT=1 saves screenshots.

See README.md.
"""
import os
P = os.environ.get("PART", "model,modifiers,view,hints").split(",")
os.environ["PART"] = "none"
src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "test_animation.py")).read()
head, tail = src.split("def done():")
exec(head)  # Helpers and the start of the session.
import bmesh


def settle():
    step(lambda: None, 1.0)


def choose(*labels):
    """Open the main menu if none is open and pick the entries one after the other."""
    def menu_open():
        if not inp()["radial"]:
            bpy.ops.wm.xr_debug_input(**INP, radial_press=True)
    step(menu_open, 0.7)
    for label in labels:
        def push(label=label):
            names = [x.lstrip("*") for x in inp()["labels"]]
            if label not in names:
                check("menu has " + label, False, names)
                return
            a = 2 * math.pi * names.index(label) / len(names)
            bpy.ops.wm.xr_debug_gesture(stick_on=True, stick=(math.sin(a), math.cos(a)))
        step(push, 0.7)
        step(lambda: bpy.ops.wm.xr_debug_gesture(stick_on=True, stick=(0, 0)), 0.7)
        settle()


def close_menu():
    step(lambda: inp()["radial"] and bpy.ops.wm.xr_debug_input(**INP, radial_press=True), 0.7)


def ob():
    return bpy.context.view_layer.objects.active


def bm():
    return bmesh.from_edit_mesh(ob().data)


def counts():
    b = bm()
    return len(b.verts), len(b.edges), len(b.faces)


def selected():
    return sum(f.select for f in bm().faces)


def face_centers():
    return [tuple(round(c, 3) for c in f.calc_center_median()) for f in bm().faces if f.select]


def mods():
    return [(m.type, m.show_viewport) for m in ob().modifiers]


def tap(offset=(0, 0, 0)):
    do(offset=offset)
    do(trigger=True)
    do(trigger=False)


def drag(offset, start=(0, 0, 0)):
    do(offset=start)
    do(trigger=True)
    for f in (0.3, 0.6, 1.0):
        do(offset=tuple(a + (b - a) * f for a, b in zip(start, offset)))
    do(trigger=False)
    do(offset=(0, 0, 0))


def empty():
    pose()
    if ob() and ob().mode != 'OBJECT':
        bpy.ops.object.mode_set(mode='OBJECT')
    for o in list(bpy.data.objects):
        bpy.data.objects.remove(o)
    bpy.ops.ed.undo_push(message="setup")


def to_ray():
    """In front of the right hand."""
    ob().location = CTX["loc"] + CTX["dir"] * 0.6
    ob().rotation_euler = (0, 0, 0)


if "model" in P:
    step(empty, 1.0)
    choose("Add...", "Mesh...", "Cube")
    expect("cube_added", lambda st: (ob() and ob().type == 'MESH' and abs(max(ob().dimensions) - 0.2) < 1e-3, ob() and ob().dimensions[:]))
    expect("add_closes_menu", lambda st: (not st["radial"], st["title"]))
    step(to_ray, 1.0)
    choose("Edit Mode")
    expect("edit_mode", lambda st: (ob().mode == 'EDIT', ob().mode))
    shot("work_edit")
    cmd("COMMAND_SELECT_MODE_FACE")
    choose("Select...", "None")
    choose("Select...", "Grow")
    expect("grow_keeps_menu", lambda st: (st["radial"] and st["title"] == "Select", st["title"]))
    shot("work_select")
    choose("All")
    expect("select_all", lambda st: (selected() == 6, selected()))
    choose("Select...", "None")
    # Loop cut.
    choose("Hand Tools...")
    expect("tools_for_this_hand", lambda st: (st["title"] == "Right Hand", st["title"]))
    shot("work_tools")
    choose("Loop Cut")
    close_menu()
    tap()
    expect("loop_cut", lambda st: (counts() == (12, 20, 10), counts()))
    # Selecting several with the empty hand. The loop cut leaves edges selected, like in Blender.
    cmd("COMMAND_SELECT_MODE_FACE")
    choose("Hand Tools...", "Select & Move")
    close_menu()
    A, B = (0, 0.05, 0.05), (0, -0.05, -0.05)
    tap(A)
    expect("tap_selects", lambda st: (selected() == 1, selected()))
    # On a handle (the test is too slow for a tap there): moves nothing. Quickly: selects the face.
    step(lambda: CTX.update(face=face_centers()), 0.1)
    tap(B)
    expect("handle_press_keeps", lambda st: (face_centers() == CTX["face"], face_centers()))
    do(context=True, wait=1.0)
    tap(B)
    do(context=False, wait=1.5)
    expect("hold_b_adds", lambda st: (selected() == 2, selected()))
    expect("hold_b_no_menu", lambda st: (st["popup"] == 0, st["popup"]))
    # Extrude, then bevel and inset: a tap only selects.
    choose("Hand Tools...", "Extrude")
    close_menu()
    step(lambda: CTX.update(co=counts()), 0.1)
    step(lambda: drag_out(), 0.1)

    def drag_out():
        CTX["out"] = tuple(CTX["dir"] * -0.06)
    do(offset=A)
    do(trigger=True)
    step(lambda: inp(offset=tuple(Vector(A) + Vector(CTX["out"]) * 0.5)))
    step(lambda: inp(offset=tuple(Vector(A) + Vector(CTX["out"]))))
    do(trigger=False)
    do(offset=(0, 0, 0))
    expect("extrude", lambda st: (counts()[0] > CTX["co"][0], (CTX["co"], counts())))
    for tool in ("Bevel", "Inset"):
        choose("Hand Tools...", tool)
        close_menu()
        step(lambda: CTX.update(co=counts()), 0.1)
        tap(A)
        expect(tool.lower() + "_tap_changes_nothing", lambda st: (counts() == CTX["co"], (CTX["co"], counts())))
        drag((0, A[1], A[2] + 0.02), A)
        expect(tool.lower() + "_drag", lambda st: (counts()[0] > CTX["co"][0], (CTX["co"], counts())))
        cmd("COMMAND_UNDO", 1.0)
        expect(tool.lower() + "_undo", lambda st: (counts() == CTX["co"], (CTX["co"], counts())))
    choose("Hand Tools...", "Select & Move")
    choose("Select...", "All")
    step(lambda: CTX.update(co=counts()), 0.1)
    choose("Modify...")
    shot("work_modify_mesh")
    choose("Subdivide")
    expect("subdivide", lambda st: (counts()[2] == CTX["co"][2] * 4, (CTX["co"], counts())))
    cmd("COMMAND_UNDO", 1.0)
    step(lambda: (bpy.ops.wm.xr_debug_brush(button=2), bpy.ops.wm.xr_debug_brush(button=-2)), 1.5)
    expect("tap_b_opens_menu", lambda st: (st["popup"] == 1, st["popup"]))
    do(offset=(5.0, 0.0, 0.0))
    do(trigger=True)
    for _ in range(3):
        do(trigger=False, wait=4.0)
    do(offset=(0, 0, 0))
    choose("Object Mode")
    expect("object_mode", lambda st: (ob().mode == 'OBJECT', ob().mode))

if "modifiers" in P:
    step(empty, 1.0)
    choose("Add...", "Mesh...", "Cube")
    step(to_ray, 1.0)
    choose("Modify...")
    shot("work_modify")
    choose("Subdivision")
    expect("subdivision_1", lambda st: ("*Subdivision 1" in st["labels"] and ob().modifiers[0].levels == 1, (st["labels"], mods())))
    choose("Subdivision 1", "Subdivision 2")
    expect("subdivision_3", lambda st: ("*Subdivision 3" in st["labels"] and ob().modifiers[0].levels == 3, (st["labels"], mods())))
    choose("Mirror X")
    expect("mirror_first", lambda st: (mods() == [('MIRROR', True), ('SUBSURF', True)] and ob().modifiers[0].use_bisect_axis[0], mods()))
    choose("Round Edges")
    expect("bevel", lambda st: (mods()[-1] == ('BEVEL', True) and abs(ob().modifiers[-1].width - 0.01) < 1e-4, (mods(), ob().modifiers[-1].name)))
    choose("Round Edges")
    expect("bevel_hidden", lambda st: (mods()[-1] == ('BEVEL', False) and "Round Edges" in st["labels"], (mods(), st["labels"])))
    choose("Smooth")
    expect("smooth", lambda st: ("*Smooth" in st["labels"] and ob().data.polygons[0].use_smooth, st["labels"]))
    shot("work_modify_on")
    choose("Subdivision 3")
    expect("subdivision_off", lambda st: ("Subdivision" in st["labels"] and ('SUBSURF', False) in mods(), (mods(), st["labels"])))
    choose("Subdivision")
    cmd("COMMAND_UNDO", 1.0)
    expect("undo_modifier", lambda st: (('SUBSURF', False) in mods(), mods()))
    close_menu()
    choose("Modify...", "Material...")
    settle()

    def material(st):
        w = win_of('PROPERTIES')
        s = w and w.screen.areas[0].spaces[0]
        return s and s.context == 'MATERIAL' and ob().active_material and ob().active_material.users == 1, (s and s.context, ob().active_material, ob().active_material and ob().active_material.users)
    expect("material", material)
    shot("work_material")
    choose("Modify...", "Modifiers...")
    settle()
    expect("modifiers_tab", lambda st: (win_of('PROPERTIES').screen.areas[0].spaces[0].context == 'MODIFIER', win_of('PROPERTIES').screen.areas[0].spaces[0].context))

if "view" in P:
    step(empty, 1.0)
    step(lambda: bpy.ops.mesh.primitive_monkey_add(size=0.3), 1.0)
    step(to_ray, 1.0)

    def xrs():
        return bpy.context.window_manager.xr_session_settings
    for name, value in (("Material", 'MATERIAL'), ("Rendered", 'RENDERED'), ("Wireframe", 'WIREFRAME'), ("Solid", 'SOLID')):
        choose("View...", name)
        expect("view_" + value, lambda st, value=value, name=name: (xrs().shading.type == value and "*" + name in st["labels"], (xrs().shading.type, st["labels"])))
        shot("work_view_" + value)
        close_menu()
    choose("View...", "X-Ray")
    expect("xray", lambda st: (xrs().shading.show_xray and "*X-Ray" in st["labels"], st["labels"]))
    choose("X-Ray", "Object Extras")
    expect("extras", lambda st: (xrs().show_object_extras and not xrs().shading.show_xray, st["labels"]))
    close_menu()
    choose("Transform...", "Proportional")
    expect("proportional", lambda st: (scene_().tool_settings.use_proportional_edit_objects and "*Proportional" in st["labels"], st["labels"]))
    shot("work_transform")
    choose("Proportional", "Snap...", "Back")
    expect("snap_back_to_transform", lambda st: (st["title"] == "Transform", st["title"]))
    choose("Back")
    expect("back_to_root", lambda st: (st["title"] == "VR Tools", st["title"]))
    close_menu()

if "labels" in P:
    # Close to the eyes, to read the texts (only useful with SHOT=1 SC=100).
    step(empty, 1.0)
    step(lambda: bpy.ops.mesh.primitive_cube_add(size=0.2, location=(0, 5, 0)))

    def close_hand():
        st = inp()
        q = Quaternion(st["viewer_quat"])
        bpy.ops.wm.xr_debug_brush(hand=1, grip=True, loc=Vector(st["viewer"]) + q @ Vector((0, -0.03, -0.12)), dir=q @ Vector((0, 0, -1)))
    step(close_hand, 1.0)
    choose()
    shot("label_root")
    for path in (("Modify...",), ("View...",), ("Transform...",), ("Hand Tools...",)):
        choose(*path)
        shot("label_" + path[0].strip(".").replace(" ", "_"))
        close_menu()
    choose("Edit Mode")
    choose("Modify...")
    shot("label_mesh")
    close_menu()
    choose("Select...")
    shot("label_select")
    close_menu()

if "hints" in P:
    step(empty, 1.0)
    step(lambda: bpy.ops.wm.xr_debug_gesture(stick_on=False))

    def raise_hand(up=True):
        st = inp()
        q = Quaternion(st["viewer_quat"])
        view = q @ Vector((0, 0, -1))
        loc = Vector(st["viewer"]) + view * (0.25 if os.environ.get("SHOT") else 0.45) + q @ Vector((0, -0.08, 0))
        bpy.ops.wm.xr_debug_brush(hand=1, grip=True, loc=loc, dir=(q @ Vector((0, 1, 0))) if up else view)
    expect("no_hints_at_start", lambda st: (st["hints"] == [0, 0], st["hints"]))
    step(lambda: raise_hand(False), 1.5)
    settle()
    expect("no_hints_while_pointing", lambda st: (st["hints"] == [0, 0], st["hints"]))
    step(raise_hand, 1.5)
    settle()
    settle()
    expect("hints_shown", lambda st: (st["hints"] == [0, 1], st["hints"]))
    shot("work_hints")
    cmd("MENU_ITEM_BUTTON_HINTS", 1.0)
    expect("hints_off", lambda st: (st["hints"] == [0, 0], st["hints"]))

if "toggles" in P:
    # Switches of curves and bones: the menu stays open and shows the new state.
    def add(kind):
        def run():
            empty()
            getattr(getattr(bpy.ops, kind[0]), kind[1])(location=CTX["loc"] + CTX["dir"] * 0.6)
            bpy.ops.object.mode_set(mode='EDIT')
            bpy.ops.ed.undo_push(message="toggles")
        step(run, 1.5)

    def toggle(name, label, menu):
        choose(menu, label)
        expect(name + "_keeps_menu", lambda st: (st["radial"], st["radial"]))
        expect(name + "_shows_state", lambda st: ("*" + label in st["labels"], st["labels"]))
        choose(label)
        expect(name + "_shows_off", lambda st: (st["radial"] and label in st["labels"], st["labels"]))
        close_menu()

    add(("curve", "primitive_bezier_curve_add"))
    toggle("thickness", "Thickness", "Curve...")
    toggle("scale_radius", "Scale Radius", "Transform...")
    add(("object", "armature_add"))
    toggle("bone_size", "Scale Bone Size", "Transform...")
    toggle("bone_mirror", "Mirror X", "Transform...")

if "together" in P:
    # What the menus, messages, text objects and the search trees of large meshes do together.
    def panels():
        bpy.ops.wm.xr_debug_panels()
        with open(D + "/xr_panels.json") as f:
            return json.load(f)

    def rect(surface):
        """Vertical extent, both face the viewer and are at the same hand."""
        z, half = surface["mat"][14], surface["size"][1] * surface["px"] / 2
        return z - half, z + half

    def raise_hand():
        st = inp()
        q = Quaternion(st["viewer_quat"])
        loc = Vector(st["viewer"]) + q @ Vector((0, -0.08, -0.45))
        bpy.ops.wm.xr_debug_brush(hand=1, grip=True, loc=loc, dir=q @ Vector((0, 1, 0)))

    # A text object is edited with the entry of the main menu.
    def text():
        empty()
        bpy.ops.object.text_add(location=CTX["loc"] + CTX["dir"] * 0.6)
        bpy.ops.ed.undo_push(message="text")
    step(text, 1.0)
    choose("Edit Mode")
    for _ in range(3):
        settle()
    expect("text_keyboard", lambda st: (ob().mode == 'EDIT' and panels()["text_edit"] and panels()["keyboard"], (ob().mode, panels()["text_edit"], panels()["keyboard"])))
    # The menu is still there, and nothing is typed by its buttons.
    choose("Object Mode")
    for _ in range(3):
        settle()
    expect("text_left", lambda st: (ob().mode == 'OBJECT' and ob().data.body == "Text" and not panels()["keyboard"], (ob().mode, ob().data.body, panels()["keyboard"])))

    # Large mesh: the trees are built in the background, a press has to find the current state.
    def grid():
        empty()
        d = CTX["dir"]
        bpy.ops.mesh.primitive_grid_add(x_subdivisions=160, y_subdivisions=160, size=0.8,
                                        location=CTX["loc"] + d * 0.6, rotation=d.to_track_quat('Z', 'Y').to_euler())
        bpy.ops.object.mode_set(mode='EDIT')
        bpy.ops.mesh.select_mode(type='FACE')
        bpy.ops.mesh.select_all(action='DESELECT')
        bpy.ops.ed.undo_push(message="grid")

    def hit(st):
        """The only selected face is the one on the ray."""
        faces = [f for f in bm().faces if f.select]
        if len(faces) != 1:
            return False, len(faces)
        center = ob().matrix_world @ faces[0].calc_center_median()
        off = center - CTX["loc"]
        off -= CTX["dir"] * off.dot(CTX["dir"])
        size = max(e.calc_length() for e in faces[0].edges)
        return off.length < size, (off.length, size, len(bm().faces))
    step(grid, 2.0)
    do(offset=(0, 0, 0))
    choose("Hand Tools...", "Select & Move")
    close_menu()
    tap()
    expect("large_tap", hit)
    choose("Select...", "Grow", "Grow", "Grow")
    close_menu()
    step(lambda: CTX.update(co=counts()), 0.1)
    choose("Modify...", "Subdivide")
    close_menu()
    expect("large_subdivide", lambda st: (counts()[2] > CTX["co"][2], (CTX["co"], counts())))
    choose("Select...", "None")
    tap()
    expect("large_tap_after_subdivide", hit)
    # Delete and undo.
    step(lambda: CTX.update(co=counts()), 0.1)
    choose("Delete")
    close_menu()
    expect("large_delete", lambda st: (counts()[2] < CTX["co"][2], (CTX["co"], counts())))
    # In the hole, with the trees of the old mesh still around.
    tap()
    step(lambda: check("large_tap_in_hole", counts()[2] < CTX["co"][2], counts()), 0.1)
    cmd("COMMAND_UNDO", 1.5)
    step(lambda: counts()[2] < CTX["co"][2] and inp(menu=ID["XR_UI_COMMAND_UNDO"]), 1.5)
    expect("large_undo", lambda st: (counts() == CTX["co"], (CTX["co"], counts())))
    choose("Select...", "None")
    close_menu()
    tap()
    expect("large_tap_after_undo", hit)

    # Last, it overrides the pose of the hand. A warning of a menu command is shown in VR, above the hints of the buttons.
    step(empty, 1.0)
    step(lambda: bpy.ops.wm.xr_debug_gesture(stick_on=False))
    step(raise_hand, 1.5)
    settle()
    settle()
    cmd("COMMAND_MODE_TOGGLE", 1.0)

    def message(st):
        d = panels()
        m, h = d["message"], d["hints_right"]
        return (m["visible"] and h["visible"] and "can be edited" in m["buttons"][0][0] and rect(m)[0] > rect(h)[1],
                (m["visible"], h["visible"], m["buttons"], rect(m), rect(h)))
    expect("message_above_hints", message)
    shot("together_message")

exec("def done():" + tail)
