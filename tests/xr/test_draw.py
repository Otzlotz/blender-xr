# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Add all object types and enter all of their modes from the radial menu, draw with grease pencil in
space and comb hair. PART=add,modes,draw,surface,sculpt,weight,vertex,hair,dense.
SHOT=1 saves screenshots.

See README.md.
"""
import os
parts = os.environ.get("PART", "add,modes,draw,surface,sculpt,weight,vertex,hair").split(",")
os.environ["PART"] = "none"
src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "test_workflow.py")).read()
exec(src.split('if "model" in P:')[0])  # Helpers and the start of the session.
P = parts
V = {}
FWD = Vector((0, 1, 0))
AWAY = dict(hand=0, loc=(-3, -3, 1), dir=(-1, 0, 0))
CEN = Vector((0, 0, 1))


def dbg(**kw):
    bpy.ops.wm.xr_debug_brush(**kw)


def hand(loc, dir=FWD, trigger=0.0, button=0, which=1, wait=0.35):
    step(lambda: dbg(hand=which, loc=loc, dir=dir, trigger=trigger, button=button), wait)


def stroke(points, dir=FWD, which=1, invert=False, pressure=None):
    """Move a hand along the points with the trigger pressed."""
    pressure = pressure or [0.8] * len(points)
    hand(points[0], dir, which=which, wait=0.6)
    if invert:
        hand(points[0], dir, button=2, which=which)
    hand(points[0], dir, pressure[0], 1, which=which, wait=0.6)
    for p, f in zip(points[1:], pressure[1:]):
        hand(p, dir, f, which=which, wait=0.15)
    hand(points[-1], dir, pressure[-1], which=which)
    hand(points[-1], dir, 0.0, -1, which=which, wait=0.8)
    if invert:
        hand(points[-1], dir, 0.0, -2, which=which)
    if which == 0:
        step(lambda: dbg(**AWAY))


def undo():
    step(lambda: bpy.ops.wm.xr_debug_gesture(command=ID["XR_UI_COMMAND_UNDO"]), 1.0)


def then(fn, wait=0.5):
    step(fn, wait)


def mode(name):
    def f():
        bpy.ops.object.mode_set(mode=name)
        bpy.ops.ed.undo_push(message="mode")
        dbg(**AWAY)
    step(f, 2.5)


def pick_brush(name):
    """Pick the brush in the pages of the "Brushes..." menu."""
    choose("Brushes...")

    def find(tries=[0]):
        names = [x.lstrip("*") for x in inp()["labels"]]
        if name in names or tries[0] > 5:
            tries[0] = 0
            push_label(name)
        else:
            tries[0] += 1
            push_label("More...")
            STEPS.insert(0, (lambda: bpy.ops.wm.xr_debug_gesture(stick_on=True, stick=(0, 0)), 0.7))
            STEPS.insert(1, (lambda: None, 1.0))
            STEPS.insert(2, (find, 0.7))
    step(find, 0.7)
    step(lambda: bpy.ops.wm.xr_debug_gesture(stick_on=True, stick=(0, 0)), 0.7)
    settle()
    close_menu()


def push_label(label):
    names = [x.lstrip("*") for x in inp()["labels"]]
    if label not in names:
        check("menu has " + label, False, names)
        return
    a = 2 * math.pi * names.index(label) / len(names)
    bpy.ops.wm.xr_debug_gesture(stick_on=True, stick=(math.sin(a), math.cos(a)))


def clear():
    if ob() and ob().mode != 'OBJECT':
        bpy.ops.object.mode_set(mode='OBJECT')
    for o in list(bpy.data.objects):
        bpy.data.objects.remove(o)
    bpy.ops.ed.undo_push(message="clear")


# -------------------------------------------------------------------- Add and modes.

# Group, entry, type of the object and what else to check.
ADD = [
    ("Mesh...", "Torus", 'MESH'),
    ("Curve...", "Bezier", 'CURVE'),
    ("Curve...", "Text", 'FONT'),
    ("Surface...", "Sphere", 'SURFACE'),
    ("Metaball...", "Ball", 'META'),
    ("Grease Pencil...", "Blank", 'GREASEPENCIL'),
    ("Light...", "Area Light", 'LIGHT'),
    ("Light...", "Sphere Probe", 'LIGHT_PROBE'),
    ("Empty...", "Cube", 'EMPTY'),
    ("Force Field...", "Wind", 'EMPTY'),
    ("More...", "Lattice", 'LATTICE'),
    ("More...", "Volume", 'VOLUME'),
    ("More...", "Point Cloud", 'POINTCLOUD'),
    ("More...", "Speaker", 'SPEAKER'),
    (None, "Camera", 'CAMERA'),
    (None, "Armature", 'ARMATURE'),
]

if "add" in P:
    step(clear, 1.0)
    choose("Add...")
    shot("draw_add")
    close_menu()
    for group, label, type_ in ADD:
        then(lambda: V.update(n=len(bpy.data.objects)), 0.1)
        choose("Add...", *([group] if group else []), label)
        name = "add_" + (group or "").strip(".") + "_" + label
        expect(name, lambda st, type_=type_: (
            len(bpy.data.objects) == V["n"] + 1 and ob() and ob().type == type_,
            (ob() and ob().type, ob() and tuple(round(x, 3) for x in ob().dimensions))))
        # Lights and cameras have no size.
        expect(name + "_size", lambda st: (max(ob().dimensions) < 0.6, ob().dimensions[:]))
        expect(name + "_at_hand", lambda st: (
            (ob().matrix_world.translation - Vector(
                bpy.context.window_manager.xr_session_state.controller_aim_location_get(
                    bpy.context, 1))).length < 1.0, ob().location[:]))

    # Every entry once, without the menu.
    def run_all():
        text = open(SRC + "wm_xr_add.cc").read()
        text = text[text.index("add_items[] = {"):]
        text = text[:text.index("\n};")]
        items = re.findall(r'\{\s*XR_ADD_GROUP_(\w+),\s*"([^"]+)",\s*(?:"(\w+)"|nullptr)', text)
        log("items", len(items))
        for i, (group, label, idname) in enumerate(items):
            if idname == "OBJECT_OT_collection_instance_add":
                continue  # Asks for the collection.
            STEPS.insert(0, (lambda i=i, n=group + " " + label: one(i, n), 0.15))

    def one(i, name):
        if name == "CURVE Hair" and not (ob() and ob().type == 'MESH'):
            bpy.ops.mesh.primitive_cube_add(size=0.2)
        before = len(bpy.data.objects)
        bpy.ops.wm.xr_debug_gesture(command=ID["XR_UI_COMMAND_ADD_FIRST"] + i)
        STEPS.insert(0, (lambda: check("item " + name, len(bpy.data.objects) == before + 1,
                                       (before, len(bpy.data.objects), ob() and ob().name)), 0.05))
    step(clear, 1.0)
    then(run_all)

    # Hair needs a mesh.
    step(clear, 1.0)
    choose("Add...", "Curve...", "Hair")
    expect("hair_needs_mesh", lambda st: (len(bpy.data.objects) == 0, len(bpy.data.objects)))
    choose("Add...", "Mesh...", "Sphere")
    choose("Add...", "Curve...", "Hair")
    expect("hair_on_mesh", lambda st: (
        ob().type == 'CURVES' and ob().data.surface and ob().data.surface.type == 'MESH',
        (ob().type, ob().type == 'CURVES' and ob().data.surface)))
    # Into the edited mesh, like on the desktop.
    step(clear, 1.0)
    choose("Add...", "Mesh...", "Cube")
    choose("Edit Mode")
    choose("Add...", "Mesh...", "Cube")
    expect("add_into_edited", lambda st: (
        len(bpy.data.objects) == 1 and ob().mode == 'EDIT' and counts()[0] == 16,
        (len(bpy.data.objects), ob().mode)))
    choose("Add...", "Light...", "Point Light")
    expect("add_leaves_edit_mode", lambda st: (
        len(bpy.data.objects) == 2 and ob().type == 'LIGHT', (len(bpy.data.objects), ob().type)))

MODES = {
    "Mesh": (("Mesh...", "Cube"),
             {"Object", "Edit", "Sculpt", "Vertex Paint", "Weight Paint", "Texture Paint"}),
    "Grease Pencil": (("Grease Pencil...", "Stroke"),
                      {"Object", "Edit", "Sculpt", "Draw", "Weight Paint", "Vertex Paint"}),
    "Armature": (("Armature",), {"Object", "Edit", "Pose"}),
    "Light": (("Light...", "Point Light"), {"Object"}),
}

if "modes" in P:
    for name, (path, modes) in MODES.items():
        step(clear, 1.0)
        choose("Add...", *path)

        def names(st, modes=modes):
            found = {x.lstrip("*") for x in st["labels"]} - {"Back", "More..."}
            return found == modes, sorted(found)
        choose("Hand Tools...", "Mode...")
        expect("modes_" + name, names)
        if name in {"Mesh", "Grease Pencil"}:
            shot("draw_modes_" + name.replace(" ", "_"))
        close_menu()
        for m in sorted(modes - {"Object"}):
            def set_mode(m=m, name=name):
                key = {"Vertex Paint": 'VERTEX_PAINT', "Weight Paint": 'WEIGHT_PAINT',
                       "Texture Paint": 'TEXTURE_PAINT'}.get(m, m.upper())
                if name == "Grease Pencil":
                    key = {"Vertex Paint": 'VERTEX_GREASE_PENCIL', "Sculpt": 'SCULPT_GREASE_PENCIL',
                           "Weight Paint": 'WEIGHT_GREASE_PENCIL',
                           "Draw": 'PAINT_GREASE_PENCIL'}.get(m, key)
                V["want"] = key
                items = [i.identifier for i in
                         bpy.types.Object.bl_rna.properties["mode"].enum_items]
                bpy.ops.wm.xr_debug_gesture(
                    command=ID["XR_UI_COMMAND_MODE_SET_FIRST"] + items.index(key))
            then(set_mode, 1.5)
            expect("mode_%s_%s" % (name, m), lambda st: (ob().mode == V["want"], ob().mode))
        then(lambda: bpy.ops.object.mode_set(mode='OBJECT'), 1.0)

# -------------------------------------------------------------------- Grease pencil.


def drawing():
    return ob().data.layers.active.current_frame().drawing


def strokes():
    m = ob().matrix_world
    return [[m @ p.position for p in s.points] for s in drawing().strokes]


def radii():
    return [[p.radius for p in s.points] for s in drawing().strokes]


def gp_setup():
    clear()
    bpy.ops.object.grease_pencil_add(type='EMPTY', location=CEN)
    ts = bpy.context.scene.tool_settings
    ts.gpencil_stroke_placement_view3d = 'ORIGIN'
    dbg(**AWAY)


def gp_line(count=1):
    """An object with lines along X at different depths, 40 cm apart."""
    gp_setup()
    d = drawing()
    d.add_strokes([31] * count)
    for i, s in enumerate(d.strokes):
        for j, p in enumerate(s.points):
            p.position = (-0.15 + 0.01 * j, 0.4 * i, 0.02 * (j % 2))
            p.radius = 0.004
            p.opacity = 1.0
    bpy.ops.ed.undo_push(message="lines")


def at(target, dir=FWD):
    """Where the hand is with its tip at the target."""
    return Vector(target) - dir * V["tip"]


V["tip"] = float(re.search(
    r"direct_tool_length = ([\d.]+)f", open(SRC + "wm_xr_direct.cc").read()).group(1))

SPIRAL = [CEN + Vector((0.1 * math.cos(a / 3), 0.012 * a - 0.15, 0.1 * math.sin(a / 3)))
          for a in range(25)]


def path_distance(points, path):
    """The largest distance of the points from the path."""
    def seg(p, a, b):
        t = max(0.0, min(1.0, (p - a).dot(b - a) / max((b - a).length_squared, 1e-12)))
        return (p - a.lerp(b, t)).length
    return max(min(seg(p, a, b) for a, b in zip(path, path[1:])) for p in points)


if "draw" in P:
    step(gp_setup, 1.0)
    mode('PAINT_GREASE_PENCIL')
    choose("Brushes...")
    shot("draw_brushes")
    close_menu()
    pick_brush("Ink Pen")
    stroke([at(p) for p in SPIRAL], pressure=[0.2 + 0.03 * i for i in range(len(SPIRAL))])

    def c_spiral():
        s = strokes()
        V["s"] = s
        check("draw_one_stroke", len(s) == 1, [len(x) for x in s])
        if not s:
            return
        d, e = path_distance(s[0], SPIRAL), path_distance(SPIRAL, s[0])
        check("draw_follows_hand", d < 0.012 and e < 0.02, "off path %.4f, missing %.4f" % (d, e))
        ys = [p.y for p in s[0]]
        check("draw_has_depth", max(ys) - min(ys) > 0.25, (min(ys), max(ys)))
        r = radii()[0]
        check("draw_pressure", r[-3] > r[3] * 1.3, (r[3], r[-3]))
    then(c_spiral)
    shot("draw_spiral")
    # From the side, the stroke is as exact.
    side = Vector((1, 0, 0))
    line = [CEN + Vector((0.02 * i, 0.015 * i, 0.2)) for i in range(12)]
    stroke([at(p, side) for p in line], side)

    def c_second():
        s = strokes()
        check("draw_second", len(s) == 2, len(s))
        if len(s) == 2:
            check("draw_second_follows", path_distance(s[1], line) < 0.012, path_distance(s[1], line))
    then(c_second)
    undo()
    then(lambda: check("undo_one_stroke", len(strokes()) == 1, len(strokes())))
    # The other hand smooths, and adds nothing.
    then(gp_line, 1.0)
    mode('PAINT_GREASE_PENCIL')
    then(lambda: V.update(a=strokes()))
    back = [CEN + Vector((0.02 * i, 0, 0.01)) for i in list(range(-7, 8)) + list(range(7, -8, -1))]
    stroke([at(p) for p in back], which=0)

    def rough(points):
        return sum((a - 2 * b + c).length for a, b, c in zip(points, points[1:], points[2:]))

    def c_smooth():
        a, b = V["a"], strokes()
        check("smooth_other_hand", len(b) == 1 and rough(b[0]) < 0.9 * rough(a[0]),
              (len(b), rough(a[0]), rough(b[0]) if b else 0))
    then(c_smooth)
    undo()
    then(lambda: check("smooth_undo", abs(rough(strokes()[0]) - rough(V["a"][0])) < 1e-5))
    # B/Y held: erase, only within reach of the hand.
    then(lambda: gp_line(2), 1.0)
    mode('PAINT_GREASE_PENCIL')
    stroke([at(CEN + Vector((x, 0, z))) for x, z in ((0, 0.06), (0, 0), (0, -0.06))], invert=True)

    def c_erase():
        s = strokes()
        front = [x for x in s if x and x[0].y < 0.2]
        behind = [x for x in s if x and x[0].y > 0.2]
        gap = not any(abs(p.x) < 0.003 for x in front for p in x)
        check("erase_front", len(front) == 2 or gap, [len(x) for x in s])
        check("erase_not_behind", len(behind) == 1 and len(behind[0]) == 31, [len(x) for x in behind])
    then(c_erase)
    undo()
    then(lambda: check("erase_undo", [len(x) for x in strokes()] == [31, 31],
                       [len(x) for x in strokes()]))
    # Stick: size.
    then(lambda: V.update(size=bpy.context.tool_settings.gpencil_paint.brush.unprojected_size))
    step(lambda: bpy.ops.wm.xr_debug_gesture(stick_on=True, stick=(0, 0.9)), 0.8)
    step(lambda: bpy.ops.wm.xr_debug_gesture(stick_on=True, stick=(0, 0)), 0.5)
    then(lambda: check(
        "stick_size", bpy.context.tool_settings.gpencil_paint.brush.unprojected_size > V["size"],
        (V["size"], bpy.context.tool_settings.gpencil_paint.brush.unprojected_size)))

if "surface" in P:
    step(gp_setup, 1.0)

    def add_sphere():
        g = ob()
        bpy.ops.mesh.primitive_uv_sphere_add(segments=64, ring_count=32, radius=0.2, location=CEN)
        bpy.context.view_layer.objects.active = g
        g.select_set(True)
    then(add_sphere, 1.0)
    mode('PAINT_GREASE_PENCIL')
    choose("Brushes...")
    choose("On Surface")
    expect("surface_toggle", lambda st: (
        bpy.context.scene.tool_settings.gpencil_stroke_placement_view3d == 'SURFACE' and
        st["radial"] and "*On Surface" in st["labels"], st["labels"]))
    close_menu()
    pick_brush("Pen")
    stroke([Vector((0.01 * i - 0.08, -0.8, 1.03)) for i in range(17)])

    def c_surface():
        s = strokes()
        d = [abs((p - CEN).length - 0.2) for x in s for p in x]
        check("draw_on_surface", len(s) == 1 and max(d) < 0.01, (len(s), max(d or [9])))
    then(c_surface)
    choose("Brushes...")
    choose("On Surface")
    expect("surface_toggle_back", lambda st: (
        bpy.context.scene.tool_settings.gpencil_stroke_placement_view3d == 'ORIGIN',
        bpy.context.scene.tool_settings.gpencil_stroke_placement_view3d))
    # Blender's layer menu, in the tool window.
    then(lambda: push_label("Layer..."))
    then(lambda: bpy.ops.wm.xr_debug_gesture(stick_on=True, stick=(0, 0)))
    settle()
    expect("layer_menu", lambda st: (True, st["title"]))
    shot("draw_layer")
    hand(CEN - FWD, button=2)
    hand(CEN - FWD, button=-2)

if "sculpt" in P:
    step(lambda: gp_line(2), 1.0)
    mode('SCULPT_GREASE_PENCIL')
    pick_brush("Grab")
    then(lambda: V.update(a=strokes()))
    # Pull the middle of the line towards the user and up.
    stroke([at(CEN + Vector((0, -0.01 * i, 0.005 * i))) for i in range(11)])

    def c_grab():
        a, b = V["a"], strokes()
        d = [q - p for p, q in zip(a[0], b[0])]
        m = max(d, key=lambda v: v.length)
        check("gp_grab_follows_hand", m.y < -0.04 and m.z > 0.02, m[:])
        check("gp_grab_local", d[0].length < 0.01, d[0].length)
        check("gp_grab_not_behind", max((q - p).length for p, q in zip(a[1], b[1])) < 1e-5)
    then(c_grab)
    undo()
    then(lambda: check("gp_grab_undo", max(
        (q - p).length for p, q in zip(V["a"][0], strokes()[0])) < 1e-5))
    pick_brush("Thickness")
    then(lambda: V.update(r=radii()))
    stroke([at(CEN + Vector((0.01 * i - 0.05, 0, 0))) for i in range(11)])

    def c_thick():
        a, b = V["r"], radii()
        check("gp_thickness", max(b[0]) > max(a[0]) * 1.05, (max(a[0]), max(b[0])))
        check("gp_thickness_not_behind", b[1] == a[1])
    then(c_thick)
    stroke([at(CEN + Vector((0.01 * i - 0.05, 0, 0))) for i in range(11)], invert=True)
    then(lambda: V.update(s=strokes()))
    stroke([at(CEN + Vector((0.01 * i - 0.05, 0, 0.01))) for i in range(11)], which=0)
    then(lambda: check("gp_sculpt_smooth_other_hand", max(
        (q - p).length for p, q in zip(V["s"][0], strokes()[0])) > 1e-3))

if "weight" in P:
    def weights():
        # Python can't read the weights, but a modifier can use them.
        ev = ob().evaluated_get(bpy.context.evaluated_depsgraph_get())
        d = ev.data.layers[0].frames[0].drawing
        return [p.radius / 0.004 - 1.0 for x in d.strokes for p in x.points]

    def add_group():
        gp_line(2)
        ob().vertex_groups.new(name="G")
        m = ob().modifiers.new("T", 'GREASE_PENCIL_THICKNESS')
        m.vertex_group_name = "G"
        m.thickness_factor = 2.0
        bpy.ops.object.mode_set(mode='EDIT')
        bpy.ops.object.mode_set(mode='OBJECT')
    step(add_group, 1.0)
    mode('WEIGHT_GREASE_PENCIL')
    pick_brush("Paint")
    stroke([at(CEN + Vector((0.01 * i - 0.05, 0, 0))) for i in range(11)])

    def c_weight():
        w = weights()
        V["w"] = w
        check("gp_weight", max(w[:31]) > 0.2, max(w[:31]))
        check("gp_weight_not_behind", max(w[31:]) < 1e-4, max(w[31:]))
    then(c_weight)
    stroke([at(CEN + Vector((0.01 * i - 0.05, 0, 0))) for i in range(11)], which=0)

    def c_weight_blur():
        a, b = V["w"], weights()
        r = [sum(abs(x - y) for x, y in zip(w[:30], w[1:31])) for w in (a, b)]
        check("gp_weight_other_hand", a != b and r[1] <= r[0] + 1e-3, r)
    then(c_weight_blur)

if "vertex" in P:
    def colors():
        a = drawing().attributes.get("vertex_color")
        return [tuple(x.color) for x in a.data] if a else [(0, 0, 0, 0)] * 62

    step(lambda: gp_line(2), 1.0)
    mode('VERTEX_GREASE_PENCIL')
    pick_brush("Paint")
    stroke([at(CEN + Vector((0.01 * i - 0.05, 0, 0))) for i in range(11)])

    def c_vertex():
        c = colors()
        V["c"] = c
        check("gp_vertex", max(x[3] for x in c[:31]) > 0.1, max(x[3] for x in c[:31]))
        check("gp_vertex_not_behind", max(x[3] for x in c[31:]) == 0.0)
    then(c_vertex)
    stroke([at(CEN + Vector((0.01 * i - 0.05, 0, 0))) for i in range(11)], which=0)
    then(lambda: check("gp_vertex_other_hand", colors() != V["c"]))

# -------------------------------------------------------------------- Hair.


def curves():
    d = ob().data
    m = ob().matrix_world
    return [[m @ p.position for p in c.points] for c in d.curves]


def lengths(cs):
    return [sum((a - b).length for a, b in zip(c, c[1:])) for c in cs]


def hair_setup(count=0, points=8):
    clear()
    bpy.ops.mesh.primitive_uv_sphere_add(segments=32, ring_count=16, radius=0.15, location=CEN)
    ob().data.name = "Head"
    bpy.ops.object.curves_empty_hair_add()
    if count:
        d = ob().data
        d.add_curves([points] * count)
        inv = ob().matrix_world.inverted()
        pos = []
        for i in range(count):
            z = 1 - 2 * (i + 0.5) / count
            a = i * 2.399963
            n = Vector((math.sqrt(1 - z * z) * math.cos(a), math.sqrt(1 - z * z) * math.sin(a), z))
            for j in range(points):
                pos.extend(inv @ (CEN + n * (0.15 + 0.08 * j / (points - 1))))
        d.attributes["position"].data.foreach_set("vector", pos)
        d.update_tag()
        with bpy.context.temp_override(object=ob(), active_object=ob()):
            log("snap", bpy.ops.curves.snap_curves_to_surface(attach_mode='NEAREST'))
    bpy.ops.ed.undo_push(message="hair")
    dbg(**AWAY)


FRONT = CEN + Vector((0, -0.7, 0))

if "hair" in P:
    step(hair_setup, 1.0)
    mode('SCULPT_CURVES')
    choose("Brushes...")
    shot("draw_hair_brushes")
    close_menu()
    pick_brush("Add")
    stroke([FRONT + Vector((0.01 * i - 0.05, 0, 0)) for i in range(11)])

    def c_add():
        c = curves()
        check("hair_add", len(c) > 5, len(c))
        check("hair_add_front", all(x[0].y < CEN.y + 0.02 for x in c),
              max([x[0].y for x in c] or [9]))
        check("hair_add_on_surface", all(abs((x[0] - CEN).length - 0.15) < 0.01 for x in c))
    then(c_add)
    undo()
    then(lambda: check("hair_add_undo", len(curves()) == 0, len(curves())))

    step(lambda: hair_setup(600), 1.0)
    mode('SCULPT_CURVES')
    pick_brush("Comb")
    then(lambda: V.update(h=curves()))
    # Along the ray to the side.
    stroke([FRONT + Vector((0.01 * i - 0.05, 0, 0)) for i in range(11)])

    def split(a, b):
        front = [(x, y) for x, y in zip(a, b) if x[0].y < CEN.y - 0.08]
        rear = [(x, y) for x, y in zip(a, b) if x[0].y > CEN.y + 0.03]
        return front, rear

    def c_comb():
        a, b = V["h"], curves()
        front, rear = split(a, b)
        d = max((y[-1] - x[-1] for x, y in front), key=lambda v: v.length)
        check("hair_comb", d.x > 0.02, d[:])
        check("hair_comb_not_behind", max((y[-1] - x[-1]).length for x, y in rear) < 1e-5,
              max((y[-1] - x[-1]).length for x, y in rear))
        check("hair_comb_roots", max((y[0] - x[0]).length for x, y in zip(a, b)) < 1e-5)
    then(c_comb)
    shot("draw_comb")
    undo()
    then(lambda: check("hair_comb_undo", max((y[-1] - x[-1]).length for x, y in zip(
        V["h"], curves())) < 1e-5))
    # In depth: the hand pushes the hair on top along the ray.
    stroke([FRONT + Vector((0, 0.01 * i, 0.125)) for i in range(11)])

    def c_depth():
        d = max((y[-1] - x[-1] for x, y in zip(V["h"], curves())), key=lambda v: v.length)
        check("hair_comb_depth", d.y > 0.01, d[:])
    then(c_depth)
    undo()
    pick_brush("Grow/Shrink")
    stroke([FRONT + Vector((0.01 * i - 0.05, 0, 0)) for i in range(11)])

    def c_grow(name, sign):
        def f():
            front, rear = split(V["h"], curves())
            d = [sign * (y - x) for x, y in zip(lengths([p[0] for p in front]),
                                                lengths([p[1] for p in front]))]
            check(name, max(d) > 0.005, (min(d), max(d)))
            check(name + "_not_behind", max(abs(y - x) for x, y in zip(
                lengths([p[0] for p in rear]), lengths([p[1] for p in rear]))) < 1e-5)
        return f
    then(c_grow("hair_grow", 1))
    undo()
    stroke([FRONT + Vector((0.01 * i - 0.05, 0, 0)) for i in range(11)], invert=True)
    then(c_grow("hair_shrink", -1))
    undo()
    # The other hand smooths combed hair.
    pick_brush("Comb")
    stroke([FRONT + Vector((0.01 * i - 0.05, 0, 0)) for i in range(11)])
    then(lambda: V.update(c=curves()))
    stroke([FRONT + Vector((0.01 * i - 0.05, 0, 0)) for i in range(11)], which=0)

    def c_other():
        front, rear = split(V["c"], curves())
        check("hair_smooth_other_hand", max((q - p).length for x, y in front
                                            for p, q in zip(x, y)) > 1e-4)
        check("hair_smooth_keeps_brush",
              bpy.context.tool_settings.curves_sculpt.brush.name == "Comb",
              bpy.context.tool_settings.curves_sculpt.brush.name)
    then(c_other)
    # Next to the head, on the hair only.
    pick_brush("Delete")
    then(lambda: V.update(n=len(curves())))
    stroke([FRONT + Vector((0.2, 0, 0.005 * i)) for i in range(5)])
    then(lambda: check("hair_beside_surface", 0 < len(curves()) < V["n"],
                       (V["n"], len(curves()))))

if "dense" in P:
    # Time per update with dense hair, while pointing and while combing.
    count = int(os.environ.get("COUNT", 50000))
    step(lambda: hair_setup(count), 3.0)
    mode('SCULPT_CURVES')

    def measure(name, seconds=5.0, trigger=0.0):
        def begin():
            V["t"], V["u"] = time.time(), inp()["updates"]
        step(begin, 0.05)
        for i in range(int(seconds / 0.05)):
            loc = FRONT + Vector((0.08 * math.sin(i * 0.2), 0, 0.03))
            step(lambda loc=loc: dbg(hand=1, loc=loc, dir=FWD, trigger=trigger), 0.05)

        def end():
            n = inp()["updates"] - V["u"]
            log("RATE", name, "%.1f ms per update, %d updates" % (
                1000 * (time.time() - V["t"]) / max(n, 1), n))
        step(end, 0.05)
    then(lambda: dbg(hand=1, loc=(3, 3, 1), dir=(1, 0, 0)), 1.0)

    def away_rate():
        V["t"], V["u"] = time.time(), inp()["updates"]
    step(away_rate, 0.05)
    for i in range(100):
        step(lambda: None, 0.05)
    step(lambda: log("RATE away %.1f ms per update" % (
        1000 * (time.time() - V["t"]) / max(inp()["updates"] - V["u"], 1))), 0.05)
    measure("hover")
    hand(FRONT, trigger=0.8, button=1)
    measure("comb", trigger=0.8)
    hand(FRONT, button=-1)
    then(lambda: check("dense_done", True))

exec("def done():" + tail)
