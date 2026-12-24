# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Runtime test of the editors in VR: windows menu, panning, scrolling, drag and drop between
windows and into the scene, double clicks, toolbar, file menu, layouts, loading files.

PART=open|pan|drag|cross|text|menu|layout|load|end (several with comma), see README.md.
"""
import json
import os
import re
import time
import bpy
from mathutils import Matrix, Vector

STATE = os.environ["XR_STATE_DIR"]
PARTS = os.environ.get("PART", "open").split(",")
STEPS = []
RES = {}
CTX = {}
T0 = time.time()
SRC = os.environ["BLENDER_SRC"] + "/source/blender/windowmanager/xr/intern/"
def enum(file, name):
    s = open(SRC + file).read()
    s = s[s.index("enum %s {" % name):]
    s = re.sub(r"/\*.*?\*/", "", s[s.index("{") + 1:s.index("};")], flags=re.S)
    ids, v = {}, -1
    for item in s.split(","):
        m = re.match(r"\s*(\w+)\s*(?:=\s*(\d+))?\s*$", item)
        if m:
            v = int(m.group(2)) if m.group(2) else v + 1
            ids[m.group(1)] = v
    return ids


ID = {**enum("wm_xr_intern.hh", "eXrUiCommand"), **enum("wm_xr_ui_panel.cc", "eXrUiMenuItem")}



MENU_EDITOR = ID["XR_UI_MENU_ITEM_EDITOR"]
P, O, S, G, UV, A, IMG = range(7)


def log(*args):
    print("EDITORS", *args, flush=True)


def check(name, ok, info=""):
    RES[name] = bool(ok)
    log("CHECK", "%.0fs" % (time.time() - T0), name, "OK" if ok else "FAIL", info)


def state():
    bpy.ops.wm.xr_debug_panels()
    with open(STATE + "/xr_panels.json") as f:
        return json.load(f)


def panel(editor, st=None):
    st = st or state()
    return next((p for p in st["panels"] if p["editor"] == editor), None)


def window(p):
    return next(w for w in bpy.context.window_manager.windows
                if w.as_pointer() and w.screen and p and winid(w) == p["winid"])


def winid(w):
    # The order of the windows is the order of their ids.
    return CTX["ids"].get(w.as_pointer(), -1)


def mat(values):
    return Matrix([values[0:4], values[4:8], values[8:12], values[12:16]]).transposed()


def aim_at(point, normal, button=0, dist=0.35):
    loc = point + normal * dist
    bpy.ops.wm.xr_debug_brush(hand=1, loc=loc, dir=-normal, trigger=1.0 if button == 1 else 0.0,
                              button=button)


def aim(p, x, y, button=0):
    """Point at pixel x, y of the window."""
    m = mat(p["mat"])
    co = Vector(((x / p["win_size"][0] - 0.5) * p["size"][0],
                 (y / p["win_size"][1] - 0.5) * p["size"][1], 0.0))
    aim_at(m @ co, m.to_3x3().col[2].normalized(), button)


def aim_button(p, label, button=0):
    m = mat(p["tb_mat"])
    x, y = p["buttons"][label]
    co = Vector(((x - p["tb_size"][0] / 2) * p["tb_px"], (y - p["tb_size"][1] / 2) * p["tb_px"], 0))
    aim_at(m @ co, m.to_3x3().col[2].normalized(), button)


def button(b):
    bpy.ops.wm.xr_debug_brush(hand=1, trigger=1.0 if b == 1 else 0.0, button=b)


def step(fn, wait=0.6):
    STEPS.append((fn, wait))


def menu(item, wait=2.0):
    step(lambda: bpy.ops.wm.xr_debug_input(menu=item), wait)


def area_of(editor):
    """Area of an editor window: windows are matched by the type of their only area."""
    ident = {P: 'PROPERTIES', O: 'OUTLINER', S: 'ShaderNodeTree', G: 'GeometryNodeTree', UV: 'UV',
             A: 'ASSETS', IMG: 'IMAGE_EDITOR'}[editor]
    for w in bpy.context.window_manager.windows[1:]:
        if len(w.screen.areas) == 1 and w.screen.areas[0].ui_type == ident:
            return w, w.screen.areas[0]
    return None, None


def region_of(area, kind='WINDOW'):
    return next(r for r in area.regions if r.type == kind)


def view(editor):
    r = region_of(area_of(editor)[1])
    a = Vector(r.view2d.region_to_view(0, 0))
    b = Vector(r.view2d.region_to_view(r.width, r.height))
    return a, b


def in_window(fn):
    def run():
        win = bpy.context.window_manager.windows[0]
        area = [a for a in win.screen.areas if a.type == 'VIEW_3D'][0]
        with bpy.context.temp_override(window=win, area=area, region=region_of(area)):
            fn()
    return run


def scene():
    for ob in list(bpy.data.objects):
        if ob.name != "Cube":
            bpy.data.objects.remove(ob)
    cube = bpy.data.objects["Cube"]
    cube.dimensions = (0.4, 0.4, 0.4)
    cube.location = (0, 0, 0)
    bpy.context.view_layer.objects.active = cube
    cube.select_set(True)


step(in_window(lambda: bpy.ops.wm.xr_session_toggle()), 5.0)
step(scene, 0.8)

if "open" in PARTS:
    for e in (P, O, S, G, UV, A):
        menu(MENU_EDITOR + e, 1.8)

    def f():
        st = state()
        for e in (P, O, S, G, UV, A):
            w, a = area_of(e)
            check("open %d" % e, a is not None and panel(e, st) is not None,
                  (a.ui_type if a else None, st["windows"], len(st["panels"])))
        locs = [mat(p["mat"]).translation for p in st["panels"]]
        dist = min((a - b).length for i, a in enumerate(locs) for b in locs[:i])
        check("panels don't overlap", dist > 0.4, dist)
        bpy.ops.screen.screenshot  # Keep the operator loaded.
    step(f)
    menu(MENU_EDITOR + G)
    step(lambda: check("close from menu", area_of(G)[1] is None and panel(G) is None))

if "pan" in PARTS:
    menu(MENU_EDITOR + S, 2.5)

    def f():
        CTX["view"] = view(S)
        p = panel(S)
        aim(p, p["win_size"][0] * 0.5, p["win_size"][1] * 0.25)
    step(f, 1.0)
    step(lambda: button(2))
    step(lambda: aim(panel(S), panel(S)["win_size"][0] * 0.5 + 150, panel(S)["win_size"][1] * 0.25), 1.0)
    step(lambda: aim(panel(S), panel(S)["win_size"][0] * 0.5 + 200, panel(S)["win_size"][1] * 0.25), 1.0)
    step(lambda: button(-2), 1.0)

    def f():
        d = view(S)[0] - CTX["view"][0]
        check("B/Y drag pans", d.x < -30 and not panel(S)["popup"], (d[:], panel(S)["press"]))
        CTX["view"] = view(S)
        # Not above the sidebar.
        aim(panel(S), panel(S)["win_size"][0] * 0.3, panel(S)["win_size"][1] * 0.25)
    step(f, 0.8)
    step(lambda: bpy.ops.wm.xr_debug_gesture(stick_on=True, stick=(1.0, 0.0)), 1.5)

    def f():
        bpy.ops.wm.xr_debug_gesture(stick_on=True, stick=(0.0, 0.0))
        d = view(S)[0] - CTX["view"][0]
        check("stick scrolls sideways", d.x > 10, d[:])
        aim_button(panel(S), "View All")
    step(f, 1.0)
    step(lambda: button(1))
    step(lambda: button(-1), 1.5)

    def f():
        a, b = view(S)
        nodes = [n.location for n in bpy.data.materials["Material"].node_tree.nodes]
        check("view all", all(a.x < n.x < b.x for n in nodes), (a[:], b[:]))
        aim(panel(S), panel(S)["win_size"][0] * 0.5, panel(S)["win_size"][1] * 0.15)
    step(f, 1.0)
    step(lambda: button(2))
    step(lambda: button(-2), 1.0)
    step(lambda: check("B/Y click opens the context menu", panel(S)["popup"], panel(S)["press_type"]))

if "text" in PARTS:
    # The simulated frame rate is too low for the default of 350 ms.
    step(lambda: setattr(bpy.context.preferences.inputs, "mouse_double_click_time", 1000), 0.1)
    menu(MENU_EDITOR + O, 2.0)

    def f():
        CTX["ui"] = panel(O)["ui_scale"]
        aim_button(panel(O), "A+")
    step(f, 0.8)
    step(lambda: button(1))
    step(lambda: button(-1), 1.0)
    step(lambda: check("text size", panel(O)["ui_scale"] > CTX["ui"], (CTX["ui"], panel(O)["ui_scale"])))

    def row():
        """Pixel of the name of the cube: third row (scene collection, collection, cube)."""
        r = region_of(area_of(O)[1])
        unit = 20 * panel(O)["ui_scale"]
        return r.x + unit * 4.5, r.y + r.height - unit * 2.5
    step(lambda: aim(panel(O), *row()), 1.0)
    # Two clicks with a shaky hand. In one step, so the time between them is short.

    def f():
        x, y = row()
        button(1)
        button(-1)
        CTX["cursor"] = panel(O)["cursor"]
    step(f, 0.12)

    def f():
        x, y = row()
        aim(panel(O), x + 14, y + 6)
    step(f, 0.1)
    step(lambda: (button(1), button(-1)), 1.5)
    step(lambda: check("double click renames", state()["keyboard"] == 1, (CTX["cursor"], panel(O)["cursor"])))

if "drag" in PARTS or "cross" in PARTS:
    def f():
        m = bpy.data.materials.new("VRMat")
        m.diffuse_color = (1, 0, 0, 1)
        m.asset_mark()
        if "cross" in PARTS:
            m.asset_clear()
            # (Images are hidden in the Asset Browser without an experimental option.)
            group = bpy.data.node_groups.new("VRGroup", 'ShaderNodeTree')
            group.asset_mark()
    step(f)
    if "cross" in PARTS:
        menu(MENU_EDITOR + S, 2.0)
    menu(MENU_EDITOR + A, 3.0)

    def f():
        w, a = area_of(A)
        a.spaces.active.params.asset_library_reference = 'LOCAL'
        a.tag_redraw()
    step(f, 3.0)

    def tile():
        r = region_of(area_of(A)[1])
        return r.x + 70, r.y + r.height - 70
    step(lambda: aim(panel(A), *tile()), 1.0)
    step(lambda: button(1), 0.8)
    step(lambda: aim(panel(A), tile()[0] + 50, tile()[1] - 40), 0.8)
    step(lambda: aim(panel(A), tile()[0] + 90, tile()[1] - 70), 1.0)
    step(lambda: check("drag starts", state()["drag"] == 1, state()["drag_path"]))

if "drag" in PARTS:
    # Past the window, at the cube.
    step(lambda: aim_at(Vector((0, 0, 0.2)), Vector((0, 0, 1)), dist=1.0), 4.0)

    def f():
        st = state()
        check("drag over the scene", st["tw_ready"] == 1 and st["drag_panel"] == -1,
              {k: st[k] for k in ("drop", "drag_path", "tw_drag", "tw_ready", "overlay")})
        check("drop target found", st["drop"] == "OBJECT_OT_drop_named_material", st["drop"])
    step(f)
    step(lambda: button(-1), 2.0)

    def f():
        st = state()
        cube = bpy.data.objects["Cube"]
        check("material dropped on the object",
              cube.active_material and cube.active_material.name == "VRMat" and not st["drag"],
              (cube.active_material, st["drag"], st["drag_path"], st["tw_busy"]))
    step(f)
    # Again, cancelled with B/Y.
    step(lambda: aim(panel(A), *tile()), 1.0)
    step(lambda: button(1), 0.8)
    step(lambda: aim(panel(A), tile()[0] + 90, tile()[1] - 70), 1.2)
    step(lambda: aim_at(Vector((0, 0, 0.2)), Vector((0, 0, 1)), dist=1.0), 1.5)
    step(lambda: check("second drag", state()["drag"] == 1 and state()["drag_panel"] == -1))
    step(lambda: button(2), 1.0)
    step(lambda: check("B/Y cancels the drag", state()["drag"] == 0, state()["drag_path"]))
    step(lambda: (button(-2), button(-1)), 1.0)
    step(lambda: check("idle after cancel", not state()["drag_path"] and not state()["tw_busy"]))
    # An object asset is placed where the ray points.

    def f():
        bpy.data.materials["VRMat"].asset_clear()
        me = bpy.data.meshes.new("VRObj")
        s = 0.05
        me.from_pydata([(-s, -s, 0), (s, -s, 0), (s, s, 0), (-s, s, 0), (0, 0, s)], [],
                       [(0, 3, 2, 1), (0, 1, 4), (1, 2, 4), (2, 3, 4), (3, 0, 4)])
        ob = bpy.data.objects.new("VRObj", me)
        bpy.context.scene.collection.objects.link(ob)
        ob.location = (5, 5, 5)
        ob.asset_mark()
        CTX["num"] = len(bpy.data.objects)
    step(f, 3.0)
    step(lambda: aim(panel(A), *tile()), 1.0)
    step(lambda: button(1), 0.8)
    step(lambda: aim(panel(A), tile()[0] + 90, tile()[1] - 70), 1.2)
    step(lambda: aim_at(Vector((0.1, 0.05, 0.2)), Vector((0, 0, 1)), dist=1.0), 3.0)
    step(lambda: button(-1), 2.0)

    def f():
        new = [o for o in bpy.data.objects if o.name.startswith("VRObj")]
        locs = [o.matrix_world.translation[:] for o in new]
        ok = any((Vector(l) - Vector((0.1, 0.05, 0.2))).length < 0.03 for l in locs)
        check("object dropped where the ray points", ok, locs)
    step(f)

if "cross" in PARTS:
    step(lambda: aim(panel(S), panel(S)["win_size"][0] * 0.5, panel(S)["win_size"][1] * 0.4), 1.0)
    step(lambda: aim(panel(S), panel(S)["win_size"][0] * 0.5 + 20, panel(S)["win_size"][1] * 0.4), 1.5)

    def f():
        st = state()
        check("drag moved to the other window", st["drag_panel"] == panel(S, st)["index"], (st["drag_panel"], st["drop"]))
    step(f)
    step(lambda: button(-1), 1.5)

    def f():
        types = [n.type for n in bpy.data.materials["Material"].node_tree.nodes]
        st = state()
        check("node group dropped into the node editor", 'GROUP' in types and not st["drag"], types)
        check("no button is stuck", all(not p["press"] for p in st["panels"]))
    step(f)

if "menu" in PARTS:
    menu(ID["XR_UI_MENU_ITEM_FILE_MENU"], 4.0)

    def f():
        st = state()
        tool = [p for p in st["panels"] if p["tool"]]
        check("file menu", st["tw_popup"] == 1 and bool(tool), st["tw_popup"])
    step(f)
    step(lambda: bpy.ops.wm.xr_debug_gesture(key=0), 0.2)
    step(lambda: (aim_at(Vector((0, 0, 0.2)), Vector((0, 0, 1)), 1, dist=1.0), button(-1)), 2.0)
    step(lambda: check("click beside closes it", state()["tw_popup"] == 0))
    step(lambda: menu_command("PREFERENCES"), 3.0)
    step(lambda: check("preferences", any(w.screen.areas[0].type == 'PREFERENCES'
                                          for w in bpy.context.window_manager.windows)
                       and len(state()["panels"]) >= 1, len(state()["panels"])))
    menu(MENU_EDITOR + IMG, 2.0)
    step(lambda: (setattr(bpy.context.scene.render, "engine", 'BLENDER_WORKBENCH'),
                  setattr(bpy.context.scene.render, "resolution_percentage", 10),
                  add_camera()), 0.5)
    step(lambda: menu_command("RENDER"), 6.0)

    def f():
        images = [w for w in bpy.context.window_manager.windows[1:]
                  if w.screen.areas[0].type == 'IMAGE_EDITOR']
        check("render opens its own window", len(images) == 2, len(images))
        check("render window is shown in VR", len(state()["panels"]) >= 3, len(state()["panels"]))
    step(f)

if "layout" in PARTS or "load" in PARTS or "end" in PARTS:
    menu(MENU_EDITOR + O, 2.0)
    menu(MENU_EDITOR + S, 2.0)

if "layout" in PARTS:
    step(in_window(lambda: bpy.ops.wm.xr_ui_layout_save(name="T")), 0.5)
    menu(MENU_EDITOR + O, 1.0)
    menu(MENU_EDITOR + S, 1.0)
    step(lambda: check("closed", len(state()["panels"]) == 0))
    step(in_window(lambda: bpy.ops.wm.xr_ui_layout_load(name="T")), 2.5)
    step(lambda: check("layout restores the editors", area_of(O)[1] is not None
                       and area_of(S)[1] is not None and len(state()["panels"]) == 2))

if "load" in PARTS:
    step(lambda: bpy.ops.wm.save_as_mainfile(filepath=STATE + "/t.blend"), 1.0)
    step(lambda: check("editors stay open after saving", len(state()["panels"]) == 2))
    step(lambda: in_window(lambda: bpy.ops.wm.open_mainfile(filepath=STATE + "/t.blend"))(), 9.0)

    def f():
        run = bpy.types.XrSessionState.is_running(bpy.context)
        st = state()
        check("VR continues after opening a file", run and st, run)
        check("windows are back", st and len(st["panels"]) == 2, st and (len(st["panels"]), st["windows"]))
        check("file has no left-over windows", st and st["windows"] == 3, st and st["windows"])
    step(f)

if "end" in PARTS:
    step(in_window(lambda: bpy.ops.wm.xr_session_toggle()), 3.0)
    step(lambda: check("editors close with the session", len(bpy.context.window_manager.windows) == 1,
                       len(bpy.context.window_manager.windows)))


def menu_command(name):
    bpy.ops.wm.xr_debug_input(menu=ID["XR_UI_COMMAND_" + name])


def add_camera():
    cam = bpy.data.objects.new("Cam", bpy.data.cameras.new("Cam"))
    bpy.context.scene.collection.objects.link(cam)
    cam.location = (0, 0, 3)
    bpy.context.scene.camera = cam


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


bpy.ops.preferences.addon_enable(module="viewport_vr_preview")
bpy.app.timers.register(run, first_interval=2.0, persistent=True)
