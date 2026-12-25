# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Runtime test of the editors in VR: windows menu, panning, scrolling, drag and drop between
windows and into the scene, double clicks, toolbar, file menu, layouts, loading files.

PART=open|pan|drag|cross|pose|text|popup|report|textedit|eyedrop|menu|layout|load|end (several with comma), see README.md.
"""
import json
import os
import re
import time
import bpy
from mathutils import Matrix, Quaternion, Vector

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


def shot(name):
    """The mirrored view of the headset, to look at."""
    if os.environ.get("SHOT"):
        # In the background: the compositor needs new frames.
        os.system("(w=$(xdotool search --name Monado | head -1); xdotool windowsize $w 1280 720; xdotool windowraise $w; sleep 1.5; "
                  "import -window root %s/%s.png; xdotool windowlower $w) &" % (STATE, name))


def aim_view():
    """Hand in front of the eyes, pointing forward."""
    xr = bpy.context.window_manager.xr_session_state
    rot = Quaternion(xr.viewer_pose_rotation)
    fwd = rot @ Vector((0, 0, -1))
    loc = Vector(xr.viewer_pose_location) + fwd * 0.5
    bpy.ops.wm.xr_debug_brush(hand=1, loc=loc, dir=fwd)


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

if "pose" in PARTS:
    # Dragging a pose in the Asset Browser blends it on the selected bones.
    def f():
        bpy.ops.preferences.addon_enable(module="pose_library")
        bpy.ops.object.armature_add(location=(0.5, 0, 0))
        ob = bpy.context.object
        ob.name = "PoseRig"
        bpy.ops.object.mode_set(mode='POSE')
        pb = ob.pose.bones[0]
        pb.rotation_mode = 'XYZ'
        pb.rotation_euler.x = 1.0
        pb.keyframe_insert("rotation_euler", frame=1)
        action = ob.animation_data.action
        action.name = "VRPose"
        action.asset_mark()
        ob.animation_data_clear()
        pb.rotation_euler.x = 0.0
        pb.select = True
        bpy.ops.ed.undo_push(message="setup")
    step(f, 1.0)
    menu(MENU_EDITOR + A, 3.0)

    def f():
        w, a = area_of(A)
        a.spaces.active.params.asset_library_reference = 'LOCAL'
        a.tag_redraw()
    step(f, 3.0)

    def pose_tile():
        r = region_of(area_of(A)[1])
        return r.x + 70, r.y + r.height - 70

    def pose_angle():
        return bpy.data.objects["PoseRig"].pose.bones[0].rotation_euler.x

    for cancelled in (False, True):
        step(lambda: aim(panel(A), *pose_tile()), 1.0)
        step(lambda: button(1), 0.8)
        for dx in (20, 60, 120):
            step(lambda dx=dx: aim(panel(A), pose_tile()[0] + dx, pose_tile()[1]), 0.8)
        step(lambda c=cancelled: check("pose blends while dragging %d" % c, pose_angle() > 0.05 and state()["drag"] == 0, (pose_angle(), state()["drag"])))
        if cancelled:
            # Only a tap, holding B/Y is Shift.
            step(lambda: button(2), 0.2)
            step(lambda: button(-2), 1.0)
            step(lambda: button(-1), 1.0)
            step(lambda: check("pose blend cancelled", abs(pose_angle() - CTX["angle"]) < 1e-4, (pose_angle(), CTX["angle"])))
        else:
            step(lambda: button(-1), 1.0)
            step(lambda: check("pose blended", pose_angle() > 0.05, pose_angle()))
            step(lambda: CTX.update(angle=pose_angle()))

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
    if os.environ.get("SHOT"):
        step(lambda: shot("drag"), 3.0)

    def f():
        st = state()
        lines = [b[0] for b in st["message"]["buttons"]]
        check("bounding box while dragging", st["box"] == 1 and
              (Vector(st["box_loc"]) - Vector((0.1, 0.05, 0.2))).length < 0.03, (st["box_dim"], st["box_loc"]))
        check("message names the dragged object", st["message"]["visible"] and "VRObj" in lines, lines)
    step(f)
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

if "popup" in PARTS:
    menu(MENU_EDITOR + S, 2.5)
    # Context menu near the bottom left corner: it extends below the window.
    step(lambda: aim(panel(S), 330, 60), 1.0)
    step(lambda: button(2))
    step(lambda: button(-2), 1.5)

    def f():
        p = panel(S)
        x0, x1, y0, y1 = p["popup_rect"]
        check("menu extends past the border", p["popup"] and y0 < -20, (p["popup_rect"], p["win_size"], p["margin"]))
        CTX["popup"] = p["popup_rect"]
        aim(p, x0 + 120, y0 + 45 * p["ui_scale"])
        log("aim", x0 + 120, y0 + 45 * p["ui_scale"])
        shot("popup")
    step(f, 1.5)


    def f():
        p = panel(S)
        check("ray hits the menu below the window", p["cursor"][1] < 0 and p["popup"], p["cursor"])
        shot("popup")
    step(f, 0.5)
    step(lambda: aim(panel(S), panel(S)["win_size"][0] * 0.6, panel(S)["win_size"][1] * 0.8), 1.5)
    step(lambda: button(1))
    step(lambda: button(-1), 1.5)
    step(lambda: check("click beside closes the menu", not panel(S)["popup"], panel(S)["popup_rect"]))

if "report" in PARTS:
    class VR_OT_report(bpy.types.Operator):
        bl_idname = "wm.vr_test_report"
        bl_label = "Report"

        def execute(self, context):
            self.report({'ERROR_INVALID_INPUT' if CTX.get("err") else 'WARNING'}, "Something went wrong with the \"Cube\"")
            return {'CANCELLED'}

    def f():
        bpy.utils.register_class(VR_OT_report)
        km = bpy.context.window_manager.keyconfigs.addon.keymaps.new(name="3D View", space_type='VIEW_3D')
        km.keymap_items.new("wm.vr_test_report", 'F18', 'PRESS')
        aim_view()
    step(f, 1.0)
    step(lambda: bpy.ops.wm.xr_debug_gesture(key=317), 2.0)

    def f():
        m = state()["message"]
        check("report is shown in VR", m["visible"] and m["buttons"] and "went wrong" in m["buttons"][0][0], m["buttons"])
        shot("report")
    step(f, 8.0)
    step(lambda: check("report disappears", not state()["message"]["visible"], state()["message"]["buttons"]))
    # Values of a running tool: G.
    step(lambda: bpy.ops.wm.xr_debug_gesture(key=ord("g")), 2.0)

    def f():
        m = state()["message"]
        check("values and keys of a running tool", m["visible"] and any("D" in b[0] for b in m["buttons"]), m["buttons"])
        shot("transform")
        bpy.ops.wm.xr_debug_gesture(key=218)
    step(f, 1.5)
    step(lambda: check("message ends with the tool", not state()["message"]["visible"] and not state()["tw_busy"]))

if "textedit" in PARTS:
    def f():
        bpy.data.objects["Cube"].hide_set(True)
        cu = bpy.data.curves.new("Text", 'FONT')
        cu.body = ""
        ob = bpy.data.objects.new("Text", cu)
        bpy.context.scene.collection.objects.link(ob)
        bpy.context.view_layer.objects.active = ob
        ob.select_set(True)
        in_window(lambda: bpy.ops.object.mode_set(mode='EDIT'))()
        aim_at(Vector((0, 0, 0)), Vector((0, 0, 1)), dist=1.0)
    step(f, 5.0)

    def f():
        st = state()
        tool = [p for p in st["panels"] if p["tool"]]
        check("keyboard for the text object", st["text_edit"] and st["keyboard"] and bool(tool), (st["text_edit"], st["keyboard"], len(tool)))
        shot("text")
    step(f)

    def key(label):
        def f():
            k = state()["keys"]
            m = mat(k["mat"])
            b = next(b for b in k["buttons"] if b[0] == label)
            co = Vector(((b[2] - k["size"][0] / 2) * k["px"], (b[3] - k["size"][1] / 2) * k["px"], 0))
            aim_at(m @ co, m.to_3x3().col[2].normalized())
        step(f, 0.8)
        step(lambda: button(1))
        step(lambda: button(-1), 0.6)
    for k in ("h", "i", "Space", "v", "r"):
        key(k)

    def f():
        in_window(lambda: bpy.ops.object.mode_set(mode='OBJECT'))()
        body = bpy.data.objects["Text"].data.body
        check("typed into the text object", body == "hi vr", repr(body))
        shot("text2")
    step(f, 4.0)

    def f():
        st = state()
        check("keyboard and window leave with the edit mode", not st["keyboard"] and not [p for p in st["panels"] if p["tool"]],
              (st["keyboard"], len(st["panels"])))
    step(f)

if "eyedrop" in PARTS:
    class VR_PT_target(bpy.types.Panel):
        bl_space_type = 'PROPERTIES'
        bl_region_type = 'WINDOW'
        bl_context = "scene"
        bl_label = "Target"
        bl_options = {'HIDE_HEADER'}

        def draw(self, context):
            col = self.layout.column()
            col.scale_y = 6
            col.prop(context.scene, "vr_target", text="")
            col.prop(context.scene, "vr_color", text="")

    def f():
        for c in list(bpy.types.Panel.__subclasses__()):
            if getattr(c, "bl_space_type", "") == 'PROPERTIES' and getattr(c, "bl_context", "") == "scene":
                try:
                    bpy.utils.unregister_class(c)
                except RuntimeError:
                    pass
        bpy.types.Scene.vr_target = bpy.props.PointerProperty(type=bpy.types.Object)
        bpy.types.Scene.vr_color = bpy.props.FloatVectorProperty(subtype='COLOR', size=3)
        bpy.utils.register_class(VR_PT_target)
        ob = bpy.data.objects.new("Other", bpy.data.meshes["Cube"])
        bpy.context.scene.collection.objects.link(ob)
        ob.dimensions = (0.3, 0.3, 0.3)
        ob.location = (0.8, 0, 0)
    step(f)
    menu(MENU_EDITOR + P, 2.0)

    def f():
        area_of(P)[1].spaces.active.context = 'SCENE'
        area_of(P)[1].tag_redraw()
    step(f, 2.0)

    def icon():
        r = region_of(area_of(P)[1])
        u = 20 * panel(P)["ui_scale"]
        return r.x + r.width - u * float(os.environ.get("EYE_X", 1.6)), r.y + r.height - u * 3.5

    def start():
        step(lambda: aim(panel(P), *icon()), 1.5)
        step(lambda: (shot("eye"), button(1)))
        step(lambda: button(-1), 1.0)
        step(lambda: check("eyedropper runs", state()["eyedropper"] == 1, icon()))
    start()
    step(lambda: aim_at(Vector((0.8, 0, 0.15)), Vector((0, 0, 1)), dist=1.0), 4.0)

    def f():
        st = state()
        lines = [b[0] for b in st["message"]["buttons"]]
        check("eyedropper points into the scene", st["eyedropper_target"] != -1 and st["tw_ready"], (st["eyedropper_target"], st["tw_drag"]))
        check("eyedropper says what it would pick", st["message"]["visible"] and any("Other" in l for l in lines), lines)
        shot("eye_scene")
    step(f)
    step(lambda: button(1))
    step(lambda: button(-1), 1.5)

    def f():
        st = state()
        check("eyedropper picks the object", bpy.context.scene.vr_target == bpy.data.objects["Other"], bpy.context.scene.vr_target)
        check("idle after the eyedropper", not st["eyedropper"] and not st["tw_drag"] and not st["tw_busy"] and not st["message"]["visible"],
              (st["eyedropper"], st["tw_drag"], st["tw_busy"]))
        bpy.context.scene.vr_target = None
    step(f, 1.0)
    start()
    step(lambda: aim_at(Vector((0.8, 0, 0.15)), Vector((0, 0, 1)), dist=1.0), 3.0)
    step(lambda: button(2))
    step(lambda: button(-2), 1.5)

    def f():
        st = state()
        check("B/Y cancels the eyedropper", bpy.context.scene.vr_target is None and not st["eyedropper"] and not st["tw_busy"],
              (bpy.context.scene.vr_target, st["eyedropper"]))
    step(f)
    # From the outliner.
    menu(MENU_EDITOR + O, 2.0)
    start()

    def f():
        r = region_of(area_of(O)[1])
        unit = 20 * panel(O)["ui_scale"]
        aim(panel(O), r.x + unit * 4.5, r.y + r.height - unit * 2.5)
    step(f, 2.0)
    step(lambda: button(1))
    step(lambda: button(-1), 1.5)
    step(lambda: check("eyedropper picks in another window", bpy.context.scene.vr_target == bpy.data.objects["Cube"], bpy.context.scene.vr_target))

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
