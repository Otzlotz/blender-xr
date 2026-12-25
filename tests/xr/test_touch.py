# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Runtime test of touching windows with the hands and of the floating bars.

PART=touch|nodes|keys|pinch|bars|detach|attach|layout|first|rate (several with comma), see README.md.
"""
import json
import os
import re
import time
import bpy
from mathutils import Matrix, Vector

STATE = os.environ["XR_STATE_DIR"]
PARTS = os.environ.get("PART", "touch").split(",")
STEPS = []
RES = {}
CTX = {}
T0 = time.time()
TOOL_LENGTH = 0.08
BAR = 6501  # XR_UI_COMMAND_BAR_FIRST
P, O, S, G, UV, A, IMG, COMP, D, F = range(10)


def menu_editor():
    """The menu id of the first editor."""
    s = open(os.environ["BLENDER_SRC"] + "/source/blender/windowmanager/xr/intern/wm_xr_ui_panel.cc").read()
    s = s[s.index("enum eXrUiMenuItem {"):]
    s = re.sub(r"/\*.*?\*/", "", s[s.index("{") + 1:s.index("};")], flags=re.S)
    v = -1
    for item in s.split(","):
        m = re.match(r"\s*(\w+)\s*(?:=\s*(\d+))?\s*$", item)
        if m:
            v = int(m.group(2)) if m.group(2) else v + 1
            if m.group(1) == "XR_UI_MENU_ITEM_EDITOR":
                return v
    raise KeyError


EDITOR = menu_editor()


def log(*args):
    print("TOUCH", *args, flush=True)


def check(name, ok, info=""):
    RES[name] = bool(ok)
    log("CHECK", "%.0fs" % (time.time() - T0), name, "OK" if ok else "FAIL", info)


def state():
    bpy.ops.wm.xr_debug_panels()
    with open(STATE + "/xr_panels.json") as f:
        return json.load(f)


def panel(editor, st=None):
    """By the index of the editor, or the identifier of the panel of a bar."""
    key = "bar" if isinstance(editor, str) else "editor"
    return next((p for p in (st or state())["panels"] if p[key] == editor), None)


def mat(values):
    return Matrix([values[0:4], values[4:8], values[8:12], values[12:16]]).transposed()


def point(p, x, y):
    """Base space location of a pixel of the window."""
    return mat(p["mat"]) @ Vector(((x / p["win_size"][0] - 0.5) * p["size"][0],
                                   (y / p["win_size"][1] - 0.5) * p["size"][1], 0.0))


def hand(p, x, y, depth=0.004, side=1, tilt=(0.3, 0.2), **kw):
    """Hold the tip `depth` in front of a pixel of the window, not straight."""
    rot = mat(p["mat"]).to_3x3().normalized()
    direction = (rot @ Vector((tilt[0], tilt[1], -1.0))).normalized()
    tip = point(p, x, y) + rot.col[2] * depth
    bpy.ops.wm.xr_debug_brush(hand=side, loc=tip - direction * TOOL_LENGTH, dir=direction, grip=True, **kw)


def ray(p, x, y, **kw):
    hand(p, x, y, depth=0.35, tilt=(0.0, 0.0), **kw)


def button(b, side=1):
    bpy.ops.wm.xr_debug_brush(hand=side, button=b, grip=True)


def grab(g, side=1):
    bpy.ops.wm.xr_debug_brush(hand=side, grab=g, grip=True)


def away(side):
    bpy.ops.wm.xr_debug_brush(hand=side, loc=(0, 0, 50), dir=(0, 0, 1), grip=True)


def step(fn, wait=0.6):
    STEPS.append((fn, wait))


def wait_until(name, fn, limit=12.0, info=lambda: ""):
    """A check that waits: the frame rate is low."""
    end = [None]

    def poll():
        if end[0] is None:
            end[0] = time.time() + limit
        ok = fn()
        if ok or time.time() > end[0]:
            check(name, ok, info())
        else:
            STEPS.insert(0, (poll, 0.3))
    step(poll, 0.1)


def menu(item, wait=2.0):
    step(lambda: bpy.ops.wm.xr_debug_input(menu=item), wait)


def area_of(ui_type):
    for w in bpy.context.window_manager.windows[1:]:
        if len(w.screen.areas) == 1 and w.screen.areas[0].ui_type == ui_type:
            return w.screen.areas[0]


def region_of(area, kind='WINDOW'):
    return next(r for r in area.regions if r.type == kind)


def view_px(ui_type, co):
    """Window pixel of a location in the view of an editor."""
    r = region_of(area_of(ui_type))
    x, y = r.view2d.view_to_region(*co, clip=False)
    return Vector((x + r.x, y + r.y))


def view_co(ui_type, px):
    r = region_of(area_of(ui_type))
    return Vector(r.view2d.region_to_view(px[0] - r.x, px[1] - r.y))


def in_window(fn):
    def run_fn():
        win = bpy.context.window_manager.windows[0]
        area = next(a for a in win.screen.areas if a.type == 'VIEW_3D')
        with bpy.context.temp_override(window=win, area=area, region=region_of(area)):
            fn()
    return run_fn


def cursor(p):
    return Vector(p["cursor"])


def cube():
    return bpy.data.objects["Cube"]


def scene():
    bpy.context.view_layer.objects.active = cube()
    cube().select_set(True)


if "first" in PARTS:
    step(in_window(lambda: bpy.ops.wm.xr_mode_switch()), 5.0)
    wait_until("the first start shows the tool bar and the window",
               lambda: len(state()["panels"]) == 2 and panel("VR_PT_bar_tool"), 20.0,
               lambda: [p["bar"] for p in state()["panels"]])
else:
    step(in_window(lambda: bpy.ops.wm.xr_session_toggle()), 5.0)
step(scene, 0.8)

if "touch" in PARTS:
    menu(EDITOR + P, 2.5)
    # From far away nothing changes: the cursor is where the ray hits.
    step(lambda: hand(panel(P), 400, 300, depth=0.3), 1.0)

    def f():
        p = panel(P)
        rot = Vector((0.3, 0.2)) * 0.3 / (p["size"][0] / p["win_size"][0])
        check("the ray still points", not state()["touch"][1] and (cursor(p) - Vector((400, 300)) - rot).length < 30,
              p["cursor"])
        CTX["haptic"] = state()["haptic"]
        CTX["depths"] = [0.06, 0.05, 0.045, 0.04, 0.035, 0.03, 0.025, 0.02, 0.015, 0.01, 0.0, -0.01, -0.02]
        CTX["path"] = []
    step(f)
    for i in range(13):
        step(lambda i=i: hand(panel(P), 250, 620, depth=CTX["depths"][i]), 0.6)
        step(lambda: CTX["path"].append(cursor(panel(P))), 0.0)

    def f():
        st = state()
        path = CTX["path"]
        jump = max((a - b).length for a, b in zip(path, path[1:]))
        check("no jump between ray and touch", jump < 45, (jump, [tuple(c) for c in path]))
        check("the cursor is at the tip", (path[-1] - Vector((250, 620))).length < 25 and st["touch"][1], path[-1])
        check("vibration at the window", st["haptic"] > CTX["haptic"], st["haptic"])
        check("touching doesn't click", panel(P, st)["press"] == "", panel(P, st)["press"])
    step(f)
    step(lambda: hand(panel(P), 250, 620, depth=0.1), 1.0)
    step(lambda: check("touch ends", not state()["touch"][1]))

if "nodes" in PARTS:
    def f():
        mat_ = cube().active_material or bpy.data.materials["Material"]
        tree = mat_.node_tree
        tree.nodes.clear()
        a = tree.nodes.new('ShaderNodeGamma')
        b = tree.nodes.new('ShaderNodeBsdfDiffuse')
        a.location = (-200, 100)
        b.location = (150, 100)
        CTX["tree"] = mat_.name
    step(f)
    menu(EDITOR + S, 3.0)

    def tree():
        return bpy.data.materials[CTX["tree"]].node_tree

    def socket_px(node, off_y):
        """Edge of the node, in pixels of the window."""
        ui = bpy.context.preferences.system.ui_scale
        x = node.location.x + (node.width if off_y[1] else 0)
        return view_px('ShaderNodeTree', (x * ui, (node.location.y - off_y[0]) * ui))

    def f():
        CTX["out"] = socket_px(tree().nodes[0], (31, True))
        CTX["in"] = socket_px(tree().nodes[1], (51, False))
        hand(panel(S), *(CTX["out"] + Vector((14, 0))))
    step(f, 1.2)

    def f():
        c = cursor(panel(S))
        check("the cursor snaps to the socket", (c - CTX["out"]).length < 12 and
              abs(c.x - CTX["out"].x) < 5, (tuple(c), tuple(CTX["out"])))
    step(f)
    step(lambda: shot("nodes"), 0.1)
    step(lambda: button(1), 0.8)
    for fac in (0.3, 0.6, 1.0, 1.0):
        # The hand is not steady while dragging.
        step(lambda fac=fac: hand(panel(S), *CTX["out"].lerp(CTX["in"], fac), depth=0.01 - 0.015 * fac), 0.7)
    step(lambda: button(-1), 1.0)
    wait_until("touching connects two nodes", lambda: len(tree().links) == 1, 6.0,
               lambda: (len(tree().links), panel(S)["cursor"], tuple(CTX["in"])))

    # Holding B/Y while dragging a node by its header makes the steps finer.
    def f():
        ui = bpy.context.preferences.system.ui_scale
        n = tree().nodes[0]
        CTX["head"] = view_px('ShaderNodeTree', ((n.location.x + 70) * ui, (n.location.y - 12) * ui))
        hand(panel(S), *CTX["head"])
    step(f, 1.0)
    step(lambda: button(1), 0.8)

    def drag(name, y):
        for i in range(2):
            step(lambda: hand(panel(S), CTX["head"].x, CTX["head"].y + y), 0.7)
        step(lambda: CTX.update({name: tree().nodes[0].location.y}), 0.1)
    drag("n0", -40)
    drag("n1", -100)
    step(lambda: button(2), 0.7)
    drag("n2", -160)
    step(lambda: button(-2), 0.5)
    step(lambda: button(-1), 1.0)

    def f():
        normal, fine = CTX["n0"] - CTX["n1"], CTX["n1"] - CTX["n2"]
        check("holding B makes the steps finer", normal > 5 and 0 < fine < normal * 0.3, (normal, fine))
        check("letting B go doesn't cancel", abs(tree().nodes[0].location.y - CTX["n2"]) < normal, tree().nodes[0].location.y)
    step(f)

if "keys" in PARTS:
    def curve():
        return cube().animation_data.action.layers[0].strips[0].channelbags[0].fcurves[0]

    def f():
        cube().location.x = 0
        cube().keyframe_insert("location", index=0, frame=10)
        cube().keyframe_insert("location", index=0, frame=30)
        for k in curve().keyframe_points:
            k.select_control_point = k.select_left_handle = k.select_right_handle = False
    step(f)
    menu(EDITOR + D, 3.0)

    def f():
        # The row of the channel: below the summary, the object, the action and the group.
        a = area_of('DOPESHEET')
        a.spaces[0].dopesheet.show_summary = True
        r = region_of(a)
        CTX["a"] = Vector((view_px('DOPESHEET', (10, 0)).x, r.y + r.height - 28 * 1.5 - 14 * 1.5))
        CTX["b"] = Vector((view_px('DOPESHEET', (18, 0)).x, CTX["a"].y))
        hand(panel(D), *CTX["a"])
    step(f, 1.0)
    step(lambda: shot("keys"), 0.1)
    step(lambda: button(1), 0.8)
    for fac in (0.3, 0.7, 1.0, 1.0):
        step(lambda fac=fac: hand(panel(D), *CTX["a"].lerp(CTX["b"], fac)), 0.7)
    step(lambda: button(-1), 1.0)

    def frames():
        return [k.co.x for k in curve().keyframe_points]
    wait_until("touching moves a keyframe", lambda: abs(frames()[0] - 18) < 4 and abs(frames()[1] - 30) < 0.1,
               6.0, lambda: (frames(), panel(D)["cursor"]))

    # A tap on B/Y while dragging cancels.
    def f():
        CTX["was"] = frames()
        CTX["a"] = Vector((view_px('DOPESHEET', (frames()[0], 0)).x, CTX["a"].y))
        hand(panel(D), *CTX["a"])
    step(f, 1.0)
    step(lambda: button(1), 0.8)
    for x in (30, 90, 150):
        step(lambda x=x: hand(panel(D), CTX["a"].x + x, CTX["a"].y), 0.7)
    step(lambda: check("the keyframe moves again", frames()[0] > CTX["was"][0] + 1, frames()))
    step(lambda: button(2), 0.2)
    step(lambda: button(-2), 1.0)
    step(lambda: button(-1), 1.0)
    step(lambda: check("tapping B cancels", frames() == CTX["was"], (CTX["was"], frames())))


def pinch(name, editor, ui_type, start, end, info):
    """Both hands press and move apart. `info` gets the view before and after."""
    # The hands arrive one after the other, like real ones.
    step(lambda: hand(panel(editor), *start[0], side=0), 0.5)
    step(lambda: hand(panel(editor), *start[1], side=1), 1.0)

    def f():
        check(name + ": both hands touch", state()["touch"] == [1, 1], state()["touch"])
        shot(name)
        mid = (Vector(start[0]) + Vector(start[1])) / 2
        CTX["mid"] = view_co(ui_type, mid)
        r = region_of(area_of(ui_type))
        a, b = Vector(r.view2d.region_to_view(0, 0)), Vector(r.view2d.region_to_view(r.width, r.height))
        CTX["size"] = b - a
        button(1, side=0)
    step(f, 0.5)
    step(lambda: button(1, side=1), 0.5)
    step(lambda: check(name + ": both triggers zoom", state()["pinch"] == 1))
    for fac in (0.5, 1.0, 1.0):
        def f(fac=fac):
            p = panel(editor)
            hand(p, *Vector(start[0]).lerp(Vector(end[0]), fac), side=0)
            hand(p, *Vector(start[1]).lerp(Vector(end[1]), fac), side=1)
        step(f, 0.8)

    def f():
        mid = (Vector(end[0]) + Vector(end[1])) / 2
        r = region_of(area_of(ui_type))
        a, b = Vector(r.view2d.region_to_view(0, 0)), Vector(r.view2d.region_to_view(r.width, r.height))
        px = (b - a)[0] / r.width
        d = view_co(ui_type, mid) - CTX["mid"]
        size = b - a
        info(Vector((size.x / CTX["size"].x, size.y / CTX["size"].y)), d / px)
        button(-1, side=0)
        button(-1, side=1)
    step(f, 0.5)

    def f():
        st = state()
        check(name + ": ends without a click", not st["pinch"] and panel(editor, st)["press"] == "" and
              not panel(editor, st)["popup"])
        away(0)
        away(1)
    step(f, 0.8)


if "pinch" in PARTS:
    def f():
        nodes = bpy.data.materials["Material"].node_tree.nodes
        nodes.clear()
        nodes.new('ShaderNodeGamma').location = (-200, 100)
        nodes.new('ShaderNodeBsdfDiffuse').location = (150, 100)
    step(f)
    menu(EDITOR + S, 3.0)
    step(lambda: CTX.update(loc=[tuple(n.location) for n in bpy.data.materials["Material"].node_tree.nodes]))

    def info(size, d):
        check("nodes: zoomed evenly", abs(size.x - 2.0) < 0.1 and abs(size.y - 2.0) < 0.1, size[:])
        check("nodes: the point between the hands stays", d.length < 12, d[:])
    pinch("nodes", S, 'ShaderNodeTree', ((350, 160), (750, 160)), ((400, 120), (600, 120)), info)
    step(lambda: check("nodes don't move", CTX["loc"] ==
                       [tuple(n.location) for n in bpy.data.materials["Material"].node_tree.nodes]))
    menu(EDITOR + S, 1.5)

    def f():
        cube().keyframe_insert("location", frame=10)
    step(f)
    menu(EDITOR + F, 3.0)

    def info(size, d):
        check("graph: zoomed in time only", abs(size.x - 0.5) < 0.06 and abs(size.y - 1.0) < 0.02, size[:])
        check("graph: the point between the hands stays", abs(d.x) < 12, d[:])
    pinch("graph", F, 'FCURVES', ((500, 200), (700, 210)), ((400, 200), (800, 210)), info)
    menu(EDITOR + F, 1.5)

    menu(EDITOR + IMG, 3.0)

    def info(size, d):
        check("image: zoomed evenly", abs(size.x - 0.5) < 0.06 and abs(size.y - 0.5) < 0.06, size[:])
        check("image: the point between the hands stays", d.length < 14, d[:])
    pinch("image", IMG, 'IMAGE_EDITOR', ((400, 300), (550, 300)), ((350, 350), (650, 350)), info)

if "bars" in PARTS:
    for i, name in enumerate(("tool", "object", "scene", "favorites")):
        menu(BAR + i, 2.5)
        wait_until("bar opens: " + name, lambda name=name: panel("VR_PT_bar_" + name) is not None)
    step(lambda: None, 2.0)

    def f():
        shot("bars")
        st = state()
        for p in st["panels"]:
            check("%s is a strip" % p["bar"], 40 <= p["win_size"][1] < 330 and p["win_size"][0] < 500, p["win_size"])
            check("%s hides its buttons" % p["bar"], not p["tb_visible"])
        CTX["top"] = point(panel("VR_PT_bar_object", st), 0, panel("VR_PT_bar_object", st)["win_size"][1])
        CTX["height"] = panel("VR_PT_bar_object", st)["win_size"][1]
        p = panel("VR_PT_bar_object", st)
        ray(p, p["win_size"][0] / 2, p["win_size"][1] - 8)
        # The color of the material, in the middle of the second row from the bottom.
        hand(p, p["win_size"][0] * 0.7, 56)
    step(f, 1.0)
    step(lambda: button(1), 0.6)
    step(lambda: button(-1), 1.5)

    def f():
        p = panel("VR_PT_bar_object")
        check("the color of the material opens its picker", p["popup"], p["win_size"])
        shot("color")
        if os.environ.get("SHOT"):
            os.system("(sleep 4; w=$(xdotool search --name Monado | head -1); xdotool windowsize $w 1280 720; "
                      "xdotool windowraise $w; sleep 2; import -window root %s/headset.png; xdotool windowlower $w) &" % STATE)
        CTX["picker"] = p["popup_rect"]
    step(f, 0.5)

    if os.environ.get("SHOT"):
        step(lambda: None, 8.0)

    def f():
        # The wheel is in the upper part of the picker.
        CTX["color"] = [n for n in cube().active_material.node_tree.nodes if n.type == 'BSDF_PRINCIPLED'][0].inputs[0]
        CTX["was"] = CTX["color"].default_value[:]
        x0, x1, y0, y1 = CTX["picker"]
        hand(panel("VR_PT_bar_object"), x0 + (x1 - x0) * 0.25, y0 + (y1 - y0) * 0.7)
    step(f, 1.0)
    step(lambda: button(1), 0.8)
    step(lambda: button(-1), 0.8)
    wait_until("the color of the material changes in the bar", lambda: CTX["color"].default_value[:] != CTX["was"], 5.0,
               lambda: (CTX["picker"], CTX["color"].default_value[:]))

    def f():
        # Without a material there is a row less.
        cube().data.materials.clear()
        p = panel("VR_PT_bar_object")
        ray(p, p["win_size"][0] / 2, p["win_size"][1] - 8)
    step(f, 3.0)

    def f():
        p = panel("VR_PT_bar_object")
        check("pointing shows the buttons", p["tb_visible"] and set(p["buttons"]) == {"Pin: Room", "Close"}, p["buttons"])
        check("the height follows the contents", p["win_size"][1] < CTX["height"] - 10, (p["win_size"], CTX["height"]))
        d = (point(p, 0, p["win_size"][1]) - CTX["top"]).length
        check("the upper edge stays", d < 0.004, d)
        # Drag the "In Front" toggle: the last button of the last row.
        hand(p, p["win_size"][0] * 0.8, 18)
    step(f, 1.0)
    step(lambda: button(1), 0.6)
    step(lambda: button(-1), 1.0)
    wait_until("a button of a bar works", lambda: cube().show_in_front or cube().show_wire, 5.0)
    for i in range(6):
        menu(EDITOR + (P, O, S, G, UV, D)[i], 1.6)
    step(lambda: check("bars don't count as windows", len(state()["panels"]) == 10, len(state()["panels"])))
    menu(BAR, 1.5)
    wait_until("closing a bar closes its window",
               lambda: panel("VR_PT_bar_tool") is None and state()["windows"] == 10, 6.0, lambda: state()["windows"])

if "detach" in PARTS:
    def f():
        mod = cube().modifiers.new("Array", 'ARRAY')
        mod = cube().modifiers.new("My Bevel", 'BEVEL')
        cube().modifiers.new("Bevel 2", 'BEVEL')
    step(f)
    menu(EDITOR + P, 2.5)
    step(lambda: setattr(area_of('PROPERTIES').spaces[0], "context", 'MODIFIER'), 2.5)

    def header(p, fac):
        return Vector((p["win_size"][0] * 0.75, p["win_size"][1] * fac))

    def f():
        # Look for the header of "My Bevel": the second one from the top.
        CTX["start"] = panel(P)["mat"]
        CTX["y"] = None
        shot("detach")
        CTX["tries"] = [y for y in range(panel(P)["win_size"][1] - 60, 60, -12)]
    step(f)

    def search():
        p = panel(P)
        if CTX.get("grabbed"):
            m = mat(p["mat"]).to_3x3().normalized()
            grab(-1)
            CTX["grabbed"] = False
        bars = [q for q in state()["panels"] if q["bar"]]
        if bars or not CTX["tries"]:
            return
        y = CTX["tries"].pop(0)
        ray(p, p["win_size"][0] * 0.5, y)
        STEPS.insert(0, (lambda: pull(p, y), 0.5))

    def pull(p, y):
        grab(1)
        CTX["grabbed"] = True
        q = dict(p)
        m = mat(p["mat"]).copy()
        m.translation += m.to_3x3().col[0] * -0.15
        q["mat"] = [v for col in m.transposed() for v in col]
        STEPS.insert(0, (lambda: ray(q, p["win_size"][0] * 0.5, y), 1.5))
        STEPS.insert(1, (check_pull, 0.3))

    def check_pull():
        st = state()
        bars = [q for q in st["panels"] if q["bar"]]
        if bars:
            CTX["bar"] = bars[0]
            return
        # The window was moved instead: put it back.
        STEPS.insert(0, (lambda: ray(panel(P), 300, 300), 0.1))
        grab(-1)
        CTX["grabbed"] = False
        STEPS.insert(1, (search, 0.1))
    step(search, 0.5)

    def f():
        st = state()
        bar = next((q for q in st["panels"] if q["bar"]), None)
        check("pulling a header opens a bar", bar is not None and bar["bar"] == "MOD_PT_Array", bar and bar["bar"])
        check("the bar is in the hand", bar and bar["grab"] == "/user/hand/right", bar and bar["grab"])
        grab(-1)
    step(f, 2.5)

    def f():
        st = state()
        bar = next(q for q in st["panels"] if q["bar"])
        check("the bar is let go", bar["grab"] == "" and bar["anchor"] == 0, (bar["grab"], bar["anchor"]))
        shot("bar")
        check("the bar shows the modifier", 100 < bar["win_size"][1] < 700, bar["win_size"])
        CTX["x"] = bar
    step(f)
    # Without the big window: drag the first field (the count).
    menu(EDITOR + P, 1.5)

    def values():
        md = cube().modifiers["Array"]
        return {k: (getattr(md, k)[:] if hasattr(getattr(md, k), "__len__") and not isinstance(getattr(md, k), str)
                    else getattr(md, k))
                for k in md.bl_rna.properties.keys()
                if md.bl_rna.properties[k].type in {'INT', 'FLOAT'}}

    def rows():
        CTX["values"] = values()
        p = panel("MOD_PT_Array")
        CTX["rows"] = list(range(p["win_size"][1] - 70, 30, -18))
    step(rows)

    def drag():
        if values() != CTX["values"] or not CTX["rows"]:
            check("a value of the modifier changes in the bar", values() != CTX["values"], values())
            return
        y = CTX["rows"].pop(0)
        p = panel("MOD_PT_Array")
        x = p["win_size"][0] * 0.65
        hand(p, x, y)
        STEPS.insert(0, (lambda: None, 0.4))
        STEPS.insert(1, (lambda: button(1), 0.3))
        STEPS.insert(2, (lambda: hand(p, x + 40, y), 0.4))
        STEPS.insert(3, (lambda: hand(p, x + 90, y), 0.4))
        STEPS.insert(4, (lambda: button(-1), 0.5))
        STEPS.insert(5, (drag, 0.1))
    step(drag, 0.5)

if "attach" in PARTS:
    menu(BAR, 2.5)

    def f():
        p = panel("VR_PT_bar_tool")
        m = mat(p["mat"])
        # The left hand waits next to where the bar will go.
        CTX["to"] = m.translation + m.to_3x3().col[2] * 0.1
        bpy.ops.wm.xr_debug_brush(hand=0, loc=CTX["to"] + Vector((0, 0, -0.05)), dir=(0, 1, 0), grip=True)
        CTX["p"] = p
        ray(p, p["win_size"][0] / 2, p["win_size"][1] / 2)
    step(f, 1.0)
    step(lambda: grab(1), 0.6)

    def move(offset):
        p = dict(CTX["p"])
        m = mat(p["mat"]).copy()
        m.translation += m.to_3x3().col[2] * offset
        p["mat"] = [v for col in m.transposed() for v in col]
        ray(p, p["win_size"][0] / 2, p["win_size"][1] / 2)
    step(lambda: move(0.1), 1.0)
    step(lambda: grab(-1), 1.0)

    def f():
        p = panel("VR_PT_bar_tool")
        check("letting go at the other hand attaches the bar", p["anchor"] == 2, p["anchor"])
        CTX["loc"] = mat(p["mat"]).translation
        bpy.ops.wm.xr_debug_brush(hand=0, loc=CTX["to"] + Vector((0, 0, 0.15)), dir=(0, 1, 0), grip=True)
    step(f, 1.2)

    def f():
        p = panel("VR_PT_bar_tool")
        d = mat(p["mat"]).translation - CTX["loc"]
        check("the bar follows the hand", abs(d.z - 0.2) < 0.01, d[:])
        CTX["p"] = p
        ray(p, p["win_size"][0] / 2, p["win_size"][1] / 2)
    step(f, 1.0)
    step(lambda: grab(1), 0.6)
    step(lambda: move(0.35), 1.0)
    step(lambda: grab(-1), 1.0)
    step(lambda: check("taking the bar off", panel("VR_PT_bar_tool")["anchor"] == 0, panel("VR_PT_bar_tool")["anchor"]))
    step(lambda: bpy.ops.wm.xr_debug_input(menu=BAR), 1.5)

if "layout" in PARTS:
    menu(BAR + 1, 3.0)
    menu(BAR + 2, 3.0)

    def f():
        st = state()
        CTX["before"] = {p["bar"]: (mat(p["mat"]), p["win_size"]) for p in st["panels"]}
        bpy.ops.wm.xr_ui_layout_save(name="Bars")
    step(in_window(f), 0.5)
    step(in_window(lambda: bpy.ops.wm.xr_session_toggle()), 3.0)
    step(lambda: check("bars close with the session", len(bpy.context.window_manager.windows) == 1,
                       len(bpy.context.window_manager.windows)))
    step(in_window(lambda: bpy.ops.wm.xr_session_toggle()), 5.0)
    step(in_window(lambda: bpy.ops.wm.xr_ui_layout_load(name="Bars")), 4.0)

    def f():
        st = state()
        after = {p["bar"]: (mat(p["mat"]), p["win_size"]) for p in st["panels"]}
        check("the same bars come back", set(after) == set(CTX["before"]) and len(after) == 2, list(after))
        for key, (m, size) in CTX["before"].items():
            d = (after[key][0].translation - m.translation).length if key in after else 99
            check("%s is at the same place" % key, d < 0.003, (d, size, after.get(key, (0, 0))[1]))
    step(f)


if "rate" in PARTS:
    # Only a measurement: frames per second without and with the bars, idle and while the object moves.
    def updates():
        bpy.ops.wm.xr_debug_input()
        with open(STATE + "/xr_state.json") as f:
            return json.load(f)["updates"], time.time()

    def measure(name):
        def begin():
            CTX["from"] = updates()

        def end():
            n, t = updates()
            CTX[name] = (n - CTX["from"][0]) / (t - CTX["from"][1])
            log("RATE", name, "%.1f" % CTX[name])
        step(begin, 0.1)
        for i in range(40):
            step(lambda i=i: "move" in name and setattr(cube().location, "x", i * 0.01), 0.2)
        step(end, 0.1)
    for name in ("before", "before move"):
        measure(name)
    for i in range(3):
        menu(BAR + i, 2.0)
    step(lambda: None, 2.0)
    for name in ("bars", "bars move"):
        measure(name)
    for i in range(3):
        menu(BAR + i, 2.0)
    for name in ("after", "after move"):
        measure(name)
    step(lambda: check("measured", True, {k: round(v, 1) for k, v in CTX.items() if k != "from"}))


def shot(name):
    """The windows, to look at."""
    if os.environ.get("SHOT"):
        # In the background, Blender has to redraw what was covered.
        os.system("(for w in $(xdotool search --onlyvisible --name '^(Shader|Prop|Dope|Tool|Obj|Scene|Quick|Array)'); do xdotool windowraise $w; sleep 0.7; "
                  "import -window $w %s/%s_$w.png; done) &" % (STATE, name))
        st = state()
        log("SHOT", name, st["touch"], [(p["editor"], p["bar"], p["win_size"], p["cursor"], p["press"]) for p in st["panels"]])


def run():
    if not STEPS:
        fails = [k for k, v in RES.items() if not v]
        log("SUMMARY", len(RES) - len(fails), "ok,", len(fails), "failed", fails)
        os._exit(0)
    fn, wait = STEPS.pop(0)
    try:
        fn()
    except Exception as ex:
        import traceback
        traceback.print_exc()
        log("EXCEPTION", repr(ex))
        RES["exception %d" % len(STEPS)] = False
    return wait


bpy.context.preferences.view.show_splash = False
bpy.ops.preferences.addon_enable(module="viewport_vr_preview")
bpy.app.timers.register(run, first_interval=2.0, persistent=True)
