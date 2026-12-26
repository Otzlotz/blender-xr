# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
What can go wrong around a VR session: ending it in the middle of an action (from Blender or by
the headset), loading files, undo and mode changes while something is held, closing windows, and
random input. One case per run: PART=<case>, or PART=fuzz SEED=n [STEPS_N=n]
(fuzz_tools: with all hand tools, menu commands and types of objects).

See README.md.
"""
import json
import os
import random
import tempfile
import time

import bpy
from bpy.app.handlers import persistent
from mathutils import Quaternion, Vector

PART = os.environ.get("PART", "stop_grab")
STATE = os.environ["XR_STATE_DIR"] + "/xr_state.json"
INP = {}
CTX = {}
STEPS = []


def log(*args):
    print("ROBUST", *args, flush=True)


def check(name, ok, info=""):
    log("CHECK", name, "OK" if ok else "FAIL", info)


def inp(**kw):
    once = {k: kw.pop(k) for k in ("menu", "snap") if k in kw}
    INP.update(kw)
    bpy.ops.wm.xr_debug_input(**INP, **once)
    try:
        with open(STATE) as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def main_view():
    win = bpy.context.window_manager.windows[0]
    area = next(a for a in win.screen.areas if a.type == 'VIEW_3D')
    region = next(r for r in area.regions if r.type == 'WINDOW')
    return bpy.context.temp_override(window=win, screen=win.screen, area=area, region=region)


def tool_window():
    for win in bpy.context.window_manager.windows:
        if win.parent and len(win.screen.areas) == 1 and win.screen.areas[0].type == 'VIEW_3D':
            return win
    return None


def modal():
    return [op.bl_idname for win in bpy.context.window_manager.windows for op in win.modal_operators]


def running():
    return bpy.types.XrSessionState.is_running(bpy.context)


def toggle():
    with main_view():
        return bpy.ops.wm.xr_session_toggle()


def step(fn, wait=0.7):
    STEPS.append((fn, wait))


def do(wait=0.7, **kw):
    step(lambda: inp(**kw), wait)


def cube():
    return bpy.data.objects.get("Cube1")


def scene(mode='OBJECT'):
    ob = bpy.context.view_layer.objects.active
    if ob and ob.mode != 'OBJECT':
        bpy.ops.object.mode_set(mode='OBJECT')
    for ob in list(bpy.data.objects):
        bpy.data.objects.remove(ob)
    xr = bpy.context.window_manager.xr_session_state
    if xr:
        CTX["loc"] = Vector(xr.controller_aim_location_get(bpy.context, 1))
        CTX["dir"] = Quaternion(xr.controller_aim_rotation_get(bpy.context, 1)) @ Vector((0, 0, -1))
    loc, d = CTX["loc"], CTX["dir"]
    with main_view():
        bpy.ops.mesh.primitive_cube_add(size=0.25, location=loc + d * 0.8)
        ob = bpy.context.view_layer.objects.active
        ob.name = "Cube1"
        ob.select_set(False)  # No handles in the way of the ray.
        if mode != 'OBJECT':
            bpy.ops.object.mode_set(mode=mode)
        if mode == 'EDIT':
            bpy.ops.mesh.select_mode(type='FACE')
            bpy.ops.mesh.select_all(action='DESELECT')
        bpy.ops.ed.undo_push(message="Test scene")
    CTX["start"] = ob.location.copy()


def moved():
    return (cube().location - CTX["start"]).length


def grab():
    do(trigger=True)
    do(offset=(0.03, 0.0, 0.0))
    do(offset=(0.2, 0.0, 0.0))
    step(lambda: check("grab_runs", moved() > 0.05 and "WM_OT_xr_transform_grab" in modal(), (moved(), modal())), 0.1)


def clear():
    """Removes the scene camera too, which is the base pose of the session."""
    for ob in list(bpy.data.objects):
        bpy.data.objects.remove(ob)


def start():
    if os.environ.get("NOVR"):
        # Same steps without a session, to see what is not caused by VR.
        CTX.update(loc=Vector((0.2, 0.5, -0.3)), dir=Vector((0.0, 1.0, 0.0)))
        step(clear, 1.0)
        step(lambda: scene(), 1.0)
        return
    step(lambda: log("start", toggle()), 6.0)
    step(clear, 1.0)
    do(menu=107)  # Hide the panels, they would be in the way of the ray.
    step(lambda: inp(), 0.3)
    step(lambda: scene(), 1.0)


def after_stop(name):
    step(lambda: check(name + "_stopped", not running() and bpy.context.window_manager.xr_session_state is None), 0.1)
    step(lambda: check(name + "_no_modal", not modal(), modal()), 0.1)
    step(lambda: check(name + "_no_tool_window", tool_window() is None), 0.1)


def restart(name):
    do(trigger=False, context=False, offset=(0.0, 0.0, 0.0))
    step(lambda: log("restart", toggle()), 6.0)
    do(trigger=False, context=False, offset=(0.0, 0.0, 0.0), wait=0.3)
    step(lambda: clear() if bpy.context.mode == 'OBJECT' else None, 1.0)
    step(lambda: (inp(), scene()), 1.0)
    step(lambda: check(name + "_restarted", running()), 0.1)
    grab()
    do(trigger=False)
    step(lambda: check(name + "_grab_after_restart", moved() > 0.05 and not modal(), (moved(), modal())), 0.1)
    do(offset=(0.0, 0.0, 0.0))


def hand_tool(i):
    bpy.ops.wm.xr_debug_action(idname="", user_path="/user/hand/right", hand_tool=i)


def verts():
    cube().update_from_editmode()
    return len(cube().data.vertices)


def end_by_headset():
    bpy.ops.wm.xr_debug_end()


def save_test_file():
    path = os.path.join(tempfile.mkdtemp(), "test.blend")
    bpy.ops.wm.save_as_mainfile(filepath=path, copy=True)
    CTX["path"] = path


start()
if PART in {"stop_grab", "headset_grab"}:
    grab()
    step(toggle if PART == "stop_grab" else end_by_headset, 4.0)
    after_stop(PART)
    step(lambda: check("object_back", moved() < 1e-5, moved()), 0.1)
    restart(PART)
elif PART in {"stop_pull", "headset_pull"}:
    step(lambda: scene('EDIT'), 1.0)
    step(lambda: hand_tool(3))
    do(trigger=True)
    step(lambda: inp(offset=tuple(CTX["dir"] * -0.1)), 1.0)
    step(lambda: check("pull_runs", verts() == 12, verts()), 0.1)
    step(toggle if PART == "stop_pull" else end_by_headset, 4.0)
    after_stop(PART)
    step(lambda: check("mesh_back", verts() == 8, verts()), 0.1)
    restart(PART)
elif PART == "stop_in_tool_window":
    # The operator runs in the window that it closes.
    def add_key():
        km = bpy.context.window_manager.keyconfigs.addon.keymaps.new(name="3D View", space_type='VIEW_3D')
        km.keymap_items.new("wm.xr_session_toggle", 'F5', 'PRESS')
        inp(menu=109)
    step(add_key, 3.0)

    def stop():
        win = tool_window()
        for value in ('PRESS', 'RELEASE'):
            win.event_simulate(type='F5', value=value, x=win.width // 2, y=win.height // 2)
    step(stop, 4.0)
    after_stop(PART)
    restart(PART)
elif PART in {"stop_stroke", "headset_stroke", "close_stroke"}:
    # A brush stroke in the VR Tool View.
    def sculpt():
        bpy.ops.object.mode_set(mode='EDIT')
        bpy.ops.mesh.subdivide(number_cuts=30)
        bpy.ops.object.mode_set(mode='SCULPT')
        bpy.ops.ed.undo_push(message="Sculpt")

    def close():
        with bpy.context.temp_override(window=tool_window()):
            bpy.ops.wm.window_close()
    step(sculpt, 4.0)
    do(trigger=True, wait=1.0)
    do(offset=(0.02, 0.0, 0.0), wait=1.0)
    do(offset=(0.04, 0.02, 0.0), wait=1.0)
    step(lambda: check("stroke_runs", inp()["busy"] == 1 and any("brush_stroke" in m for m in modal()), modal()), 0.1)
    step({"stop_stroke": toggle, "headset_stroke": end_by_headset, "close_stroke": close}[PART], 4.0)
    if PART == "close_stroke":
        do(trigger=False, wait=2.0)
        step(toggle, 4.0)
    after_stop(PART)
    step(lambda: bpy.ops.object.mode_set(mode='OBJECT'), 1.0)
    restart(PART)
elif PART == "sculpt_restart":
    # Strokes before and after the VR Tool View is closed and opened again.
    def sculpt2():
        bpy.ops.object.mode_set(mode='EDIT')
        bpy.ops.mesh.subdivide(number_cuts=30)
        bpy.ops.object.mode_set(mode='SCULPT')
        bpy.ops.ed.undo_push(message="Sculpt")
    step(sculpt2, 4.0)
    for i in range(4):
        do(trigger=True, wait=1.0)
        do(offset=(0.03, 0.02, 0.0), wait=1.0)
        step(lambda: check("stroke_runs", inp()["busy"] == 1), 0.1)
        do(trigger=False, wait=1.0)
        do(offset=(0.0, 0.0, 0.0), wait=1.0)
        step(toggle, 4.0)
        step(toggle, 6.0)
        do(trigger=False, wait=2.0)
elif PART == "stroke_race":
    # The mode changes between the press and the start of the stroke.
    def sculpt4():
        bpy.ops.object.mode_set(mode='OBJECT')
        scene()
        bpy.ops.object.mode_set(mode='SCULPT')
        bpy.ops.ed.undo_push(message="Sculpt")
    def arm():
        s = inp()
        log("race busy", s["busy"], "pending", s["pending"])
        if s["busy"]:
            return
        with main_view():
            bpy.ops.object.mode_set(mode='OBJECT')
            bpy.ops.object.armature_add(radius=0.3)
            bpy.ops.object.mode_set(mode='POSE')
    for i in range(10):
        step(sculpt4, 1.5)
        do(trigger=True, wait=0.02 + 0.04 * i)
        step(arm, 1.0)
        do(offset=(0.03, 0.02, 0.0), wait=0.3)
        do(trigger=False, offset=(0.0, 0.0, 0.0), wait=0.7)
    step(lambda: check("stroke_race_alive", True), 0.1)
elif PART == "stroke_mode":
    # The mode or the object changes in the middle of a stroke.
    def paint_scene(mode):
        scene()
        ob = cube()
        bpy.context.view_layer.objects.active = ob
        ob.vertex_groups.new(name="Group")
        bpy.ops.object.mode_set(mode='EDIT')
        bpy.ops.mesh.subdivide(number_cuts=30)
        bpy.ops.object.mode_set(mode=mode)
        bpy.ops.ed.undo_push(message="Paint")

    def change(what):
        CTX["n_strokes"] = CTX.get("n_strokes", 0) + any("stroke" in m or "paint" in m for m in modal())
        log("change", what, modal())
        ob = cube()
        with main_view():
            if what == "remove":
                bpy.data.objects.remove(ob)
            elif what == "active":
                other = bpy.data.objects.new("Other", bpy.data.meshes.new("Other"))
                bpy.context.collection.objects.link(other)
                bpy.context.view_layer.objects.active = other
            else:
                mode = ob.mode
                bpy.ops.object.mode_set(mode='OBJECT')
                if what == "again":
                    bpy.ops.object.mode_set(mode=mode)
                elif what == "other":
                    bpy.ops.object.mode_set(mode='VERTEX_PAINT' if mode == 'SCULPT' else 'SCULPT')

    def reset():
        # The object that is still in a paint mode is only reachable as the active one.
        if cube():
            bpy.context.view_layer.objects.active = cube()
            bpy.ops.object.mode_set(mode='OBJECT')
    WHAT = os.environ.get("WHAT", "object again other remove active").split()
    for what in WHAT:
        step(lambda: paint_scene(os.environ.get("MODE", "SCULPT")), 3.0)
        do(trigger=True, wait=1.0)
        do(offset=(0.02, 0.0, 0.0), wait=1.0)
        step(lambda w=what: change(w), 0.5)
        do(offset=(0.04, 0.02, 0.0), wait=0.7)
        do(trigger=False, offset=(0.0, 0.0, 0.0), wait=1.0)
        step(lambda w=what: check("stroke_ended_" + w, not modal(), modal()), 0.1)
        step(reset, 0.5)
    step(lambda: check("strokes_ran", CTX["n_strokes"] == len(WHAT), CTX["n_strokes"]), 0.1)
    # Undo still works.
    step(lambda: scene(), 1.0)
    grab()
    do(trigger=False)
    step(lambda: bpy.ops.wm.xr_debug_gesture(command=1), 1.5)
    step(lambda: check("undo_works", moved() < 1e-5, moved()), 0.1)
elif PART == "layout_stroke":
    # A script loads a layout while a stroke runs, and right when it ends (seen in random tests).
    def sculpt3():
        bpy.ops.object.mode_set(mode='EDIT')
        bpy.ops.mesh.subdivide(number_cuts=30)
        bpy.ops.object.mode_set(mode='SCULPT')
        bpy.ops.ed.undo_push(message="Sculpt")

    def template(name):
        try:
            with main_view():
                log("layout", bpy.ops.wm.xr_ui_layout_template(template=name))
        except RuntimeError as ex:
            log("(op)", str(ex).strip()[:100])
    step(sculpt3, 4.0)
    for i, name in enumerate(('MODELING', 'SHADING', 'UV', 'ANIMATION', 'SCULPTING') * 2):
        step(lambda: bpy.ops.object.mode_set(mode='SCULPT') if cube().mode != 'SCULPT' else None, 0.5)
        do(menu=107, wait=0.5)
        do(trigger=True, wait=1.0)
        do(offset=(0.03, 0.02, 0.0), wait=0.6)
        step(lambda: log("stroke", inp()["busy"], cube().mode), 0.1)
        if i < 5:
            step(lambda n=name: (inp(trigger=False), template(n)), 1.0)
        else:
            step(lambda n=name: template(n), 0.5)
            do(trigger=False, wait=1.0)
        do(offset=(0.0, 0.0, 0.0), wait=0.5)
    step(lambda: check("layout_stroke_alive", True), 0.1)
elif PART in {"stop_transform", "headset_transform"}:
    # A Blender transform in the VR Tool View.
    step(lambda: (cube().select_set(True), inp(menu=300)), 3.0)
    step(lambda: check("transform_runs", any("translate" in m.lower() for m in modal()), modal()), 0.1)
    step(toggle if PART == "stop_transform" else end_by_headset, 4.0)
    after_stop(PART)
    restart(PART)
elif PART == "runtime_lost":
    # The OpenXR runtime dies (link to the headset lost).
    grab()
    step(lambda: os.system("kill -9 " + open(os.environ["XDG_RUNTIME_DIR"] + "/monado_pid").read()), 5.0)
    after_stop(PART)
    step(lambda: check("object_back", moved() < 1e-5, moved()), 0.1)
elif PART in {"load_ui", "load_no_ui", "load_new"}:
    step(save_test_file)
    grab()

    def load():
        with main_view():
            if PART == "load_new":
                bpy.ops.wm.read_homefile()
            else:
                bpy.ops.wm.open_mainfile(filepath=CTX["path"], load_ui=PART == "load_ui")
    step(load, 8.0)
    do(trigger=False, offset=(0.0, 0.0, 0.0), wait=1.0)
    step(lambda: log("after load", "running", running(), "modal", modal(), [o.name for o in bpy.data.objects]), 0.1)
    step(lambda: None if PART == "load_new" else check("load_not_moved", moved() < 1e-5, moved()), 0.1)
    step(lambda: check("load_session_runs", running()), 6.0)
    do(trigger=False, offset=(0.0, 0.0, 0.0))
    step(lambda: None if running() else log(toggle()), 6.0)
    do(trigger=False, context=False, offset=(0.0, 0.0, 0.0), wait=0.3)
    step(clear, 1.0)
    step(lambda: (inp(), scene()), 1.0)
    grab()
    do(trigger=False)
    step(lambda: check("grab_after_load", moved() > 0.05 and not modal(), (moved(), modal())), 0.1)
elif PART == "quit":
    grab()
elif PART == "close_windows":
    # Commands of the VR menus still work after windows were closed or commands were queued.
    def close_command():
        with main_view():
            bpy.ops.wm.window_new_main()
        CTX["wins"] = len(bpy.context.window_manager.windows)
    step(close_command, 2.0)

    def close_root():
        bpy.ops.wm.xr_debug_gesture(command=6)  # Duplicate.
        # The event with the command is in the queue of the first window.
        CTX["num"] = len(bpy.data.objects)
        win = bpy.context.window_manager.windows[0]
        with bpy.context.temp_override(window=win, screen=win.screen):
            bpy.ops.wm.window_close()
    for i in range(3):
        step(close_command, 2.0)
        step(close_root, 1.5)
    step(lambda: (scene(), cube().select_set(True)), 1.0)
    step(lambda: bpy.ops.wm.xr_debug_gesture(command=6), 2.0)
    step(lambda: check("command_runs", len(bpy.data.objects) == 2, len(bpy.data.objects)), 0.1)
elif PART in {"fuzz", "fuzz_tools"}:
    seed = int(os.environ.get("SEED", "1"))
    rnd = random.Random(seed)

    def ops(fn, push=True):
        # Like an operator on the desktop: not while a Blender operator runs, with an undo step.
        # Not checked with Window.modal_operators, that makes debug builds assert in transform.
        if inp().get("busy"):
            return
        try:
            with main_view():
                fn()
                if push:
                    bpy.ops.ed.undo_push(message="Fuzz")
        except (RuntimeError, StopIteration, AttributeError, KeyError, TypeError) as ex:
            log("(op)", str(ex).strip()[:100])

    def key(key_type, **modifiers):
        # A real key event in the 3D viewport of the first window.
        win = bpy.context.window_manager.windows[0]
        area = next((a for a in win.screen.areas if a.type == 'VIEW_3D'), None)
        if area and not inp().get("busy"):
            for value in ('PRESS', 'RELEASE'):
                win.event_simulate(type=key_type, value=value, x=area.x + area.width // 2,
                                   y=area.y + area.height // 2, **modifiers)

    def add():
        d = CTX["dir"]
        fn = rnd.choice([bpy.ops.mesh.primitive_cube_add, bpy.ops.mesh.primitive_uv_sphere_add])
        fn(location=CTX["loc"] + d * rnd.uniform(0.3, 1.0), scale=(0.1,) * 3)

    def armature():
        bpy.ops.object.mode_set(mode='OBJECT')
        bpy.ops.ed.undo_push(message="Fuzz")
        bpy.ops.object.armature_add(radius=0.3, location=CTX["loc"] + CTX["dir"] * 0.6)
        bpy.ops.object.mode_set(mode='POSE')

    def delete():
        # Like deleting in the outliner. An object that is in use would need its mode ended first.
        obs = [ob for ob in bpy.data.objects if ob.mode == 'OBJECT']
        if obs:
            bpy.data.objects.remove(rnd.choice(obs))

    def delete_active():
        if bpy.context.object and bpy.context.object.mode == 'EDIT':
            bpy.ops.mesh.delete(type='FACE')
        else:
            bpy.ops.object.delete()

    actions = [
        ("trigger", 8, lambda: inp(trigger=not INP.get("trigger", False))),
        ("left_trigger", 3, lambda: inp(left_trigger=not INP.get("left_trigger", False))),
        ("grip", 2, lambda: inp(grip=not INP.get("grip", False))),
        ("left_grip", 2, lambda: inp(left_grip=not INP.get("left_grip", False))),
        ("context", 3, lambda: (inp(context=True), inp())),
        ("context_off", 4, lambda: inp(context=False)),
        ("move", 14, lambda: inp(offset=tuple(rnd.uniform(-0.15, 0.15) for _ in range(3)))),
        ("center", 4, lambda: inp(offset=(0.0, 0.0, 0.0))),
        ("left_move", 3, lambda: inp(left_offset=tuple(rnd.uniform(-0.2, 0.2) for _ in range(3)))),
        ("hand_tool", 4, lambda: hand_tool(rnd.randrange(6))),
        ("blender_tool", 1, lambda: bpy.ops.wm.xr_debug_action(idname="", user_path="/user/hand/right", tool_mode=rnd.randrange(2))),
        ("snap", 1, lambda: inp(snap=rnd.randrange(3))),
        ("prop", 1, lambda: setattr(bpy.context.scene.tool_settings, "use_proportional_edit", rnd.random() < 0.5)),
        ("mode", 6, lambda: ops(lambda: bpy.ops.object.mode_set(mode=rnd.choice(['OBJECT', 'EDIT', 'EDIT', 'SCULPT', 'VERTEX_PAINT', 'POSE'])))),
        ("select_mode", 1, lambda: ops(lambda: bpy.ops.mesh.select_mode(type=rnd.choice(['VERT', 'EDGE', 'FACE'])))),
        ("undo", 5, lambda: key('Z', ctrl=True)),
        ("redo", 3, lambda: key('Z', ctrl=True, shift=True)),
        ("vr_undo", 3, lambda: bpy.ops.wm.xr_debug_gesture(undo=1)),
        ("vr_undo_off", 3, lambda: bpy.ops.wm.xr_debug_gesture(undo=0)),
        ("vr_command", 5, lambda: bpy.ops.wm.xr_debug_gesture(command=rnd.choice([1, 2, 5, 6, 7, 8, 13, 14, 18, 20, 21, 22]))),
        ("key", 3, lambda: inp(menu=rnd.choice([300, 301, 302, 303, 304, 305, 306, 307]))),
        ("add", 3, lambda: ops(add)),
        ("armature", 1, lambda: ops(armature)),
        ("remove", 2, lambda: ops(delete)),
        ("delete", 2, lambda: ops(delete_active)),
        ("subdivide", 1, lambda: ops(bpy.ops.mesh.subdivide)),
        ("wrist", 1, lambda: inp(wrist=not INP.get("wrist", False))),
        ("panel", 1, lambda: ops(bpy.ops.wm.xr_ui_panel_toggle, False)),
        ("layout", 1, lambda: ops(lambda: bpy.ops.wm.xr_ui_layout_template(template=rnd.choice(['MODELING', 'SHADING', 'UV'])), False)),
        ("close_tool_window", 1, lambda: close_window(tool_window())),
        ("close_window", 1, lambda: close_window(bpy.context.window_manager.windows[-1]) if len(bpy.context.window_manager.windows) > 1 else None),
        ("push", 3, lambda: ops(lambda: None)),
        ("tab", 3, lambda: key('TAB')),
        ("frame", 1, lambda: ops(lambda: bpy.context.scene.frame_set(rnd.randrange(20)), False)),
    ]

    if PART == "fuzz_tools":
        # The tools in the hand and the menu commands for all types of objects.
        def add_any():
            kind = rnd.choice([
                bpy.ops.mesh.primitive_cube_add, bpy.ops.mesh.primitive_grid_add,
                bpy.ops.curve.primitive_bezier_curve_add, bpy.ops.curve.primitive_nurbs_path_add,
                bpy.ops.surface.primitive_nurbs_surface_sphere_add, bpy.ops.object.metaball_add,
                bpy.ops.object.armature_add, bpy.ops.object.text_add, bpy.ops.object.camera_add,
                bpy.ops.object.light_add, bpy.ops.object.empty_add, bpy.ops.object.grease_pencil_add,
                bpy.ops.object.curves_random_add, bpy.ops.object.pointcloud_random_add])
            if bpy.context.object and bpy.context.object.mode != 'OBJECT':
                bpy.ops.object.mode_set(mode='OBJECT')
                bpy.ops.ed.undo_push(message="Fuzz")
            kind(location=CTX["loc"] + CTX["dir"] * rnd.uniform(0.3, 0.8), **(
                {"scale": (0.1,) * 3} if kind.idname_py().startswith(("mesh", "curve", "surface")) else {}))
            if kind.idname_py() in {"object.armature_add", "object.grease_pencil_add", "object.metaball_add"}:
                bpy.context.object.scale = (0.2,) * 3

        def key_pose():
            ob = bpy.context.object
            if ob.type == 'ARMATURE':
                bpy.ops.object.mode_set(mode='POSE')
            for b in ob.pose.bones:
                b.rotation_mode = 'XYZ'
                for frame in (1, 10, 20):
                    b.rotation_euler.x = rnd.uniform(-1, 1)
                    b.keyframe_insert("rotation_euler", frame=frame)

        def key_object():
            for frame in (1, 10, 20):
                bpy.context.object.location.x += rnd.uniform(-0.1, 0.1)
                bpy.context.object.keyframe_insert("location", frame=frame)

        def select():
            for ob in bpy.context.view_layer.objects:
                if ob.mode == 'OBJECT':
                    ob.select_set(rnd.random() < 0.5)

        def select_all():
            ob = bpy.context.object
            idname = {'MESH': "mesh", 'CURVE': "curve", 'SURFACE': "curve", 'ARMATURE': "armature", 'META': "mball",
                      'CURVES': "curves", 'POINTCLOUD': "pointcloud", 'GREASEPENCIL': "grease_pencil"}[ob.type]
            getattr(bpy.ops, "pose" if ob.mode == 'POSE' else idname).select_all(action=rnd.choice(['SELECT', 'DESELECT', 'INVERT']))

        # Not: saving, windows of the desktop and rendering.
        commands = ([5, 6, 8, 9, 10, 12, 13, 14, 15, 16, 17, 18, 19, 21, 22, 23, 24, 25, 28] + list(range(29, 46)) +
                    list(range(4000, 4050)) + list(range(5000, 5075)) + list(range(5300, 5316)) + [5400] +
                    list(range(5500, 5525)) * 2 + list(range(6000, 6007)) * 2 + [6020, 6021] + list(range(7000, 7007)) * 3)
        bpy.context.scene.frame_end = 20
        actions = [a for a in actions if a[0] not in {"hand_tool", "layout", "add", "key", "vr_command"}] + [
            ("hand_tool", 14, lambda: hand_tool(rnd.choice(list(range(12)) + list(range(100, 106))))),
            ("add_any", 5, lambda: ops(add_any)),
            ("key_pose", 3, lambda: ops(key_pose)),
            ("key_object", 2, lambda: ops(key_object)),
            ("select", 3, lambda: ops(select)),
            ("select_all", 5, lambda: ops(select_all)),
            ("edit", 6, lambda: ops(lambda: bpy.ops.object.mode_set(mode=rnd.choice(['EDIT', 'EDIT', 'POSE'])))),
            ("command", 20, lambda: command(rnd.choice(commands))),
        ]

    def command(number):
        log("command", number)
        bpy.ops.wm.xr_debug_gesture(command=number)

    def close_window(win):
        if win:
            with bpy.context.temp_override(window=win):
                bpy.ops.wm.window_close()

    def fuzz():
        name, _, fn = rnd.choices(actions, weights=[a[1] for a in actions])[0]
        log("fuzz", CTX.setdefault("n", 0), name)
        CTX["n"] += 1
        fn()
    for i in range(int(os.environ.get("STEPS_N", "250"))):
        STEPS.append((fuzz, rnd.choice([0.05, 0.1, 0.1, 0.3])))
    do(trigger=False, left_trigger=False, grip=False, left_grip=False, context=False, wait=2.0)
    step(lambda: check("fuzz_alive", True), 0.1)
    step(toggle, 4.0)
    after_stop("fuzz")


@persistent
def drive():
    if not STEPS:
        log("SUMMARY done")
        bpy.ops.wm.quit_blender()
        return None
    fn, wait = STEPS.pop(0)
    try:
        fn()
    except Exception as ex:
        import traceback
        traceback.print_exc()
        log("EXCEPTION", repr(ex)[:200])
    return wait


bpy.context.preferences.view.show_splash = False  # It swallows key events.
bpy.ops.preferences.addon_enable(module="viewport_vr_preview")
bpy.app.timers.register(drive, first_interval=2.0, persistent=True)
