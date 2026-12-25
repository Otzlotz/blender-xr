# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
How gizmos, windows and bars that are touched, the tools in the hands, brushes and B/Y work
together. Uses the helpers of `test_object_tools.py`.
PART=bar_gizmo,bar_tool,bar_brush,bar_modes,both_hands,motion_undo,menus

See README.md.
"""
import os
SOURCE = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "test_object_tools.py")).read()
HEAD, TAIL = SOURCE.split("\ndef main():\n")
exec(HEAD)
PARTS.clear()

TOOL_SHRINK_FATTEN, TOOL_SCRUB, TOOL_BREAKDOWN = 7, 101, 102
SOURCE_DIR = os.path.join(os.environ["BLENDER_SRC"], "source/blender/windowmanager/xr/intern/")


def items():
    """Ids of the entries of the menus."""
    with open(SOURCE_DIR + "wm_xr_ui_panel.cc") as f:
        text = re.search(r"enum eXrUiMenuItem \{(.*?)\n\};", f.read(), re.S).group(1)
    result, value = {}, -1
    for item in re.sub(r"/\*.*?\*/", "", text, flags=re.S).split(","):
        key, _, number = item.strip().partition("=")
        if key:
            value = int(number) if number else value + 1
            result[key.strip().replace("XR_UI_MENU_ITEM_", "")] = value
    return result


ITEMS = items()


def panels():
    bpy.ops.wm.xr_debug_panels()
    with open(os.path.join(os.environ["XR_STATE_DIR"], "xr_panels.json")) as f:
        return json.load(f)["panels"]


def bar(name):
    return next((p for p in panels() if p["bar"] == "VR_PT_bar_" + name), None)


def bar_open(index, name):
    inp(menu=enum("BAR_FIRST") + index)
    yield lambda: bar(name)
    yield 10  # The height follows the contents.
    check("bar_" + name + "_opens", bar(name) is not None)


def bar_point(p, x=0.5, y=0.5):
    """The session starts without navigation: base space is world space."""
    m = p["mat"]
    return (Vector(m[12:15]) + Vector(m[0:3]) * (x - 0.5) * p["size"][0] +
            Vector(m[4:7]) * (y - 0.5) * p["size"][1])


def bar_aim(p, x, y, hand=1):
    """Straight from the front, too far away for touching."""
    normal = Vector(p["mat"][8:11])
    aim(bar_point(p, x, y) + normal * 0.35, -normal, hand)


def hand_tool(tool, path="/user/hand/right"):
    bpy.ops.wm.xr_debug_action(idname="", user_path=path, hand_tool=tool)


def context_tap():
    inp(context=True)
    yield 3
    inp(context=False)
    yield 6


def bar_menu_open(name):
    """A menu, not only a tooltip: that is a popup too, but lower."""
    p = bar(name)
    return p["popup"] and p["popup_rect"][3] - p["popup_rect"][2] > 120


def bar_untouched(name, bar_name):
    p = bar(bar_name)
    check(name, not bar_menu_open(bar_name) and p["press"] == "", (p["popup_rect"], p["press"]))


# -----------------------------------------------------------------------------

@part
def bar_gizmo():
    """A hand that drags a gizmo passes a bar: B/Y cancels the gizmo, nothing opens in the bar."""
    fresh()
    light = add_light('AREA')
    light.shape = 'SQUARE'
    light.size = 0.3
    yield from scene_ready()
    yield from bar_open(1, "object")

    def size():
        return ob("Light").data.size
    aim_at(bar_point(bar("object")))
    yield 8
    check("no_gizmo_behind_the_bar", inp()["ui"] and not inp()["gizmo_hover"])
    for with_other in (False, True):
        name = "other_hand" if with_other else "same_hand"
        yield from gizmo_find("Size", cross(target()))
        if not CTX["found"]:
            check(name + "_gizmo_found", False)
            return
        inp(trigger=True)
        yield lambda: inp()["gizmo_drag"]
        for i in range(1, 5):
            aim_at(CTX["found"] + CTX["right"] * 0.025 * i)
            yield 3
        check(name + "_changes", abs(size() - 0.3) > 1e-3, size())
        aim_at(bar_point(bar("object")))
        yield 6
        st = inp()
        check(name + "_drag_continues_over_the_bar", st["ui"] and st["gizmo_drag"], (st["ui"], st["gizmo_drag"]))
        if with_other:
            # The hand is away from the bar again.
            aim_at(CTX["found"] + CTX["right"] * 0.05)
            aim_at(bar_point(bar("object")), hand=0)
            yield 6
            bpy.ops.wm.xr_debug_brush(hand=0, button=2)
            yield 3
            bpy.ops.wm.xr_debug_brush(hand=0, button=-2)
            yield 6
        else:
            yield from context_tap()
        check(name + "_cancels", abs(size() - 0.3) < 1e-4, size())
        bar_untouched(name + "_bar_untouched", "object")
        inp(trigger=False)
        yield lambda: not inp()["busy"]
        yield 5
        check(name + "_ends", not inp()["gizmo_drag"] and abs(size() - 0.3) < 1e-4, size())
        aim(CTX["loc"] + Vector((-0.4, 0, 0)), (0, 0, 1), hand=0)

    # Letting go over the bar keeps the value.
    yield from gizmo_find("Size", cross(target()))
    inp(trigger=True)
    yield lambda: inp()["gizmo_drag"]
    aim_at(CTX["found"] + CTX["right"] * 0.05)
    yield 4
    aim_at(bar_point(bar("object")))
    yield 4
    inp(trigger=False)
    yield lambda: not inp()["busy"]
    yield 5
    check("release_over_the_bar_keeps", abs(size() - 0.3) > 1e-3 and not inp()["gizmo_drag"], size())
    bar_untouched("release_bar_untouched", "object")
    inp(menu=enum("BAR_FIRST") + 1)
    yield 5


@part
def bar_tool():
    """The same with a tool in the hand, and the trigger at a bar is a click there."""
    fresh()
    add_cube("Cube", target(), 0.3)
    bpy.ops.object.mode_set(mode='EDIT')
    bpy.ops.mesh.select_all(action='SELECT')
    ts().mesh_select_mode = (False, False, True)
    yield from scene_ready()
    yield from bar_open(1, "object")
    hand_tool(TOOL_SHRINK_FATTEN)

    def width():
        ob("Cube").update_from_editmode()
        return max(v.co.x for v in ob("Cube").data.vertices)
    start = width()
    aim_at(target())
    yield 5
    inp(trigger=True)
    yield 4
    for i in range(1, 5):
        aim(CTX["loc"] - CTX["dir"] * 0.02 * i)
        yield 3
    check("tool_runs", inp()["gesture"] != "" and abs(width() - start) > 1e-3, (inp()["gesture"], start, width()))
    # Turned to the bar, the tool still runs.
    aim_at(bar_point(bar("object")))
    yield 4
    check("tool_continues_over_the_bar", inp()["ui"] and inp()["gesture"] != "", inp()["gesture"])
    yield from context_tap()
    check("tool_cancels", abs(width() - start) < 1e-5, (start, width()))
    bar_untouched("tool_bar_untouched", "object")
    inp(trigger=False)
    yield 6
    # "In Front" is the last button of the last row.
    p = bar("object")
    bar_aim(p, 0.8, 18.0 / p["win_size"][1])
    yield 8
    inp(trigger=True)
    yield 4
    check("click_in_the_bar_starts_no_tool", inp()["gesture"] == "" and bar("object")["press"] != "",
          (inp()["gesture"], bar("object")["press"]))
    inp(trigger=False)
    yield 8
    check("click_in_the_bar_works", ob("Cube").show_in_front or ob("Cube").show_wire)
    # B/Y with a hand that does nothing else opens the menu of the button.
    yield from context_tap()
    yield lambda: bar_menu_open("object")
    check("context_menu_in_the_bar", bar_menu_open("object"), bar("object")["popup_rect"])
    check("mesh_unchanged", abs(width() - start) < 1e-5, (start, width()))
    hand_tool(0)
    inp(menu=enum("BAR_FIRST") + 1)
    yield 5


@part
def bar_brush():
    """Drawing in space past a bar."""
    fresh()
    bpy.ops.object.grease_pencil_add(type='EMPTY', location=target())
    bpy.ops.object.mode_set(mode='PAINT_GREASE_PENCIL')
    yield from scene_ready()
    yield from bar_open(0, "tool")
    aim(CTX["loc"], CTX["dir"])
    yield lambda: inp()["win"] and inp()["active"]
    yield 15

    def strokes():
        frame = bpy.context.object.data.layers.active.current_frame()
        return [len(s.points) for s in frame.drawing.strokes]
    inp(trigger=True)
    yield lambda: inp()["busy"]
    for i in range(6):
        aim(CTX["loc"] + CTX["right"] * 0.02 * i, CTX["dir"])
        yield 2
    direction = (bar_point(bar("tool")) - CTX["loc"]).normalized()
    for i in range(6, 10):
        aim(CTX["loc"] + CTX["right"] * 0.02 * i, direction)
        yield 2
    check("stroke_continues_over_the_bar", inp()["busy"] and inp()["ui"], (inp()["busy"], inp()["ui"]))
    yield from context_tap()
    bar_untouched("stroke_bar_untouched", "tool")
    aim(CTX["loc"] + CTX["right"] * 0.22, CTX["dir"])
    yield 3
    inp(trigger=False)
    yield lambda: not inp()["busy"]
    yield 10
    check("one_stroke", len(strokes()) == 1 and strokes()[0] > 5, strokes())
    check("no_popup_after_the_stroke", not inp()["popup"])
    bpy.ops.object.mode_set(mode='OBJECT')
    inp(menu=enum("BAR_FIRST"))
    yield 5


def add_kinds():
    """An object of each kind that has modes of its own."""
    fresh()
    add_cube("Mesh", target(), select=True)
    bpy.ops.object.curves_empty_hair_add(location=target())
    bpy.context.object.name = "Hair"
    bpy.ops.object.select_all(action='DESELECT')
    bpy.ops.object.grease_pencil_add(type='STROKE', location=target())
    bpy.context.object.name = "Pencil"
    bpy.ops.object.armature_add(location=target())
    bpy.context.object.name = "Bones"
    bpy.ops.curve.primitive_bezier_curve_add(location=target())
    bpy.context.object.name = "Curve"


KINDS = (
    ("Mesh", ('OBJECT', 'EDIT', 'SCULPT', 'VERTEX_PAINT', 'WEIGHT_PAINT', 'TEXTURE_PAINT')),
    ("Hair", ('EDIT', 'SCULPT_CURVES')),
    ("Pencil", ('EDIT', 'SCULPT_GREASE_PENCIL', 'PAINT_GREASE_PENCIL', 'WEIGHT_GREASE_PENCIL', 'VERTEX_GREASE_PENCIL')),
    ("Bones", ('EDIT', 'POSE')),
    ("Curve", ('EDIT',)),
)


def each_mode():
    for name, modes in KINDS:
        for mode in modes:
            if bpy.context.object.mode != 'OBJECT':
                bpy.ops.object.mode_set(mode='OBJECT')
            bpy.ops.object.select_all(action='DESELECT')
            ob(name).select_set(True)
            bpy.context.view_layer.objects.active = ob(name)
            if mode != 'OBJECT':
                bpy.ops.object.mode_set(mode=mode)
            yield name + "_" + mode


@part
def bar_modes():
    """The bars can be drawn in every mode (an error in Python lets the test fail)."""
    add_kinds()
    yield from scene_ready()
    for i, name in enumerate(("tool", "object", "scene")):
        yield from bar_open(i, name)
    for name in each_mode():
        yield 14
        sizes = {n: bar(n)["win_size"][1] for n in ("tool", "object", "scene")}
        check("bars_in_" + name, min(sizes.values()) > 30, sizes)
        bar_untouched("no_popup_in_" + name, "tool")
    bpy.ops.object.mode_set(mode='OBJECT')
    for i in range(3):
        inp(menu=enum("BAR_FIRST") + i)
        yield 5


@part
def both_hands():
    """One hand grabs an object, the other one drags a value in a bar: B/Y belongs to its own hand."""
    fresh()
    add_cube("Cube", target(right=-0.3), 0.2)
    yield from scene_ready()
    yield from bar_open(1, "object")
    left = CTX["loc"] + CTX["right"] * -0.3
    aim(left, CTX["dir"], hand=0)
    p = bar("object")
    # The dimensions are in the second row, not a button that ends right away.
    y = 1.0 - 64.0 / p["win_size"][1]
    bar_aim(p, 0.2, y)
    yield 8
    inp(left_trigger=True)
    yield 4
    aim(left + Vector((0.03, 0, 0)), CTX["dir"], hand=0)
    yield 4
    aim(left + Vector((0.08, 0, 0.05)), CTX["dir"], hand=0)
    yield 4
    check("left_hand_grabs", inp()["left_gesture"] != "", inp()["left_gesture"])
    moved = ob("Cube").location.copy()
    inp(trigger=True)
    yield 4
    check("right_hand_presses_in_the_bar", bar("object")["press"] == "/user/hand/right", bar("object")["press"])
    for i in range(1, 7):
        bar_aim(p, 0.2 + 0.05 * i, y)
        yield 2
    yield 4
    changed = ob("Cube").dimensions.x
    check("the_value_changes", changed > 0.201, changed)
    yield from context_tap()
    check("grab_goes_on", inp()["left_gesture"] != "" and near(ob("Cube").location, moved),
          (inp()["left_gesture"], ob("Cube").location, moved))
    inp(trigger=False)
    yield 15
    check("tap_cancels_the_drag_of_the_value", near(ob("Cube").dimensions, (0.2, 0.2, 0.2)), ob("Cube").dimensions)
    # Without the window, either hand cancels the grab.
    aim(CTX["loc"] + CTX["right"] * 0.3, CTX["dir"])
    yield 4
    yield from context_tap()
    check("then_it_cancels_the_grab", near(ob("Cube").location, target(right=-0.3)), ob("Cube").location)
    inp(left_trigger=False)
    yield 5
    aim(CTX["loc"] + Vector((-0.4, 0, 0)), (0, 0, 1), hand=0)
    inp(menu=enum("BAR_FIRST") + 1)
    yield 5


@part
def motion_undo():
    """Undo with the other hand while a pose is mixed or the time is scrubbed."""
    fresh()
    bpy.ops.object.armature_add(location=target())
    rig = bpy.context.object
    rig.name = "Rig"
    bpy.ops.object.mode_set(mode='POSE')
    bone = rig.pose.bones[0]
    bone.rotation_mode = 'XYZ'
    for frame, angle in ((1, 0.0), (21, 1.5)):
        bone.rotation_euler.x = angle
        bone.keyframe_insert("rotation_euler", frame=frame)
    bpy.context.scene.frame_set(11)
    bpy.ops.pose.select_all(action='SELECT')
    yield from scene_ready()
    undo_push()
    for tool, name in ((TOOL_BREAKDOWN, "breakdown"), (TOOL_SCRUB, "scrub")):
        # The states before and after the undo are the same but have other data.
        undo_push()
        hand_tool(tool)
        aim(CTX["loc"], CTX["dir"])
        yield 6
        inp(trigger=True)
        yield 4
        for i in range(1, 7):
            aim(CTX["loc"] + CTX["right"] * 0.015 * i, CTX["dir"])
            yield 2
        check(name + "_runs", inp()["motion"] != "", inp()["motion"])
        # The button of the other hand waits until the hand is done, but Ctrl-Z in a window doesn't.
        menu("UNDO")
        yield 4
        check(name + "_blocks_the_button", inp()["motion"] != "", inp()["motion"])
        undo()
        yield 6
        for i in range(7, 10):
            aim(CTX["loc"] + CTX["right"] * 0.015 * i, CTX["dir"])
            yield 2
        check(name + "_ends_with_undo", inp()["motion"] == "", inp()["motion"])
        inp(trigger=False)
        yield 6
        check(name + "_hand_is_free", inp()["gesture"] == "", inp()["gesture"])
        frames = [k.co.x for k in ob("Rig").animation_data.action.layers[0].strips[0].channelbags[0].fcurves[0].keyframe_points]
        check(name + "_adds_no_key", frames == [1.0, 21.0], frames)
    hand_tool(0)
    bpy.ops.object.mode_set(mode='OBJECT')


def radial():
    inp()
    with open(ANIM) as f:
        data = json.load(f)
    return data["menu"], [label.lstrip("*") for label in data["labels"]]


@part
def menus():
    """Every submenu in every mode: it opens, has not too many entries, none twice, and a way back."""
    add_kinds()
    yield from scene_ready()
    names = ("ADD", "MODIFY", "TRANSFORM", "VIEW", "WINDOWS", "BARS", "SELECT", "ANIMATION", "CAMERA",
             "MOTION_PATH", "CONSTRAINT", "SNAP", "PIVOT", "AFFECT", "CURSOR", "PHYSICS", "UV", "KEYS",
             "MODES", "TOOLS", "HAND_TOOLS", "BRUSHES")
    parents = {"BARS": "WINDOWS", "CAMERA": "ANIMATION", "MOTION_PATH": "ANIMATION", "CONSTRAINT": "TRANSFORM",
               "SNAP": "TRANSFORM", "PIVOT": "TRANSFORM", "AFFECT": "TRANSFORM", "CURSOR": "TRANSFORM",
               "PHYSICS": "MODIFY", "UV": "MODIFY", "KEYS": "MODIFY"}
    for mode in each_mode():
        yield 10
        bad = []
        most = 0
        # Open it with the stick button, like the hand would.
        inp()
        bpy.ops.wm.xr_debug_input(**INP, radial_press=True)
        yield 3
        numbers = {}
        for name in names:
            inp(menu=ITEMS["SUBMENU_" + name])
            yield 2
            first = None
            for page in range(12):
                menu_id, labels = radial()
                numbers[name] = menu_id
                most = max(most, len(labels))
                if len(labels) > 13 or len(set(labels)) != len(labels) or not labels:
                    bad.append((name, page, labels))
                if labels == first or "More..." not in labels:
                    break
                first = first or labels
                inp(menu=ITEMS["MORE"])
                yield 2
            if name in parents:
                inp(menu=ITEMS["BACK"])
                yield 2
                if radial()[0] != numbers[parents[name]]:
                    bad.append((name, "back", radial()[0]))
        check("menus_in_" + mode, not bad, bad or most)
        bpy.ops.wm.xr_debug_input(**INP, radial_press=True)
        yield 3


exec("def main():\n" + TAIL)
