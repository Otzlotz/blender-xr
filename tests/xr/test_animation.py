# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Animation and camera in VR. PART=base,anim,record,timeline,camera,radial,scrub,slide,path,exit

See README.md.
"""
import bpy, json, math, os, re, subprocess, time
from mathutils import Vector, Quaternion, Matrix

SRC = os.environ["BLENDER_SRC"] + "/source/blender/windowmanager/xr/intern/"
D = os.environ["XR_STATE_DIR"]
PART = os.environ.get("PART", "base,anim,record,timeline,camera,radial,scrub,slide,path,exit").split(",")
STEPS, RES, CTX = [], {}, {}
INP = {"trigger": False, "grip": False, "context": False, "offset": (0.0, 0.0, 0.0)}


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


def log(*a):
    print("ANIM", *a, flush=True)


def check(name, ok, info=""):
    RES[name] = bool(ok)
    log("CHECK", name, "OK" if ok else "FAIL", info)


def inp(**kw):
    one = {k: kw.pop(k) for k in ("menu", "radial_press") if k in kw}
    INP.update(kw)
    bpy.ops.wm.xr_debug_input(**INP, **one)
    st = json.load(open(D + "/xr_state.json"))
    st.update(json.load(open(D + "/xr_anim.json")))
    return st


def step(fn, wait=0.7):
    STEPS.append((fn, wait))


def do(wait=0.7, **kw):
    step(lambda: inp(**kw), wait)


def cmd(name, wait=0.7):
    step(lambda: inp(menu=ID["XR_UI_" + name]), wait)


def expect(name, fn):
    def run():
        ok, info = fn(inp())
        check(name, ok, info)
    step(run, 0.05)


def cube():
    return bpy.data.objects.get("Cube1")


def scene_():
    return bpy.context.scene


def keys(ob=None, path="location"):
    ob = ob or cube()
    ad = ob.animation_data
    if not ad or not ad.action:
        return []
    bag = ad.action.layers[0].strips[0].channelbags[0] if ad.action.layers else None
    fc = [f for f in (bag.fcurves if bag else []) if f.data_path == path]
    return [k.co[0] for k in fc[0].keyframe_points] if fc else []


def pose():
    xr = bpy.context.window_manager.xr_session_state
    CTX["loc"] = Vector(xr.controller_aim_location_get(bpy.context, 1))
    CTX["dir"] = Quaternion(xr.controller_aim_rotation_get(bpy.context, 1)) @ Vector((0, 0, -1))


def new_cube():
    pose()
    for ob in list(bpy.data.objects):
        bpy.data.objects.remove(ob)
    bpy.ops.mesh.primitive_cube_add(size=0.25, location=CTX["loc"] + CTX["dir"] * 0.8)
    bpy.context.active_object.name = "Cube1"
    scene_().frame_set(1)
    bpy.ops.ed.undo_push(message="setup")


def in_window(fn):
    def run():
        win = bpy.context.window_manager.windows[0]
        area = [a for a in win.screen.areas if a.type == 'VIEW_3D'][0]
        region = [r for r in area.regions if r.type == 'WINDOW'][0]
        with bpy.context.temp_override(window=win, area=area, region=region):
            fn()
    return run


def near(a, b, eps=2e-3):
    return (Vector(a) - Vector(b)).length < eps


def shot(name):
    def run():
        subprocess.run("xdotool search --name Monado windowraise; sleep 0.5; import -window $(xdotool search --name Monado | tail -1) %s/%s.png" % (D, name), shell=True)
    if os.environ.get("SHOT"):
        step(lambda: None, 1.0)
        step(run, 0.1)


def win_of(type_, single=True):
    for w in bpy.context.window_manager.windows:
        if len(w.screen.areas) == 1 and w.screen.areas[0].type == type_:
            return w


def aim_panel(name, px):
    """Right hand at the pixel \a px (from the bottom left) of a panel."""
    p = inp()["panels"][name]
    u, v = px[0] / p["px"][0] - 0.5, px[1] / p["px"][1] - 0.5
    x, y, z = (Vector(p[k]).normalized() for k in "xyz")
    loc = Vector(p["loc"]) + x * (u * p["size"][0]) + y * (v * p["size"][1])
    bpy.ops.wm.xr_debug_brush(hand=1, loc=loc + z * 0.3, dir=-z)


def heading(q):
    f = q @ Vector((0, 0, -1))
    return math.atan2(f.y, f.x)


step(in_window(lambda: bpy.ops.wm.xr_session_toggle()), 6.0)
step(lambda: None, 1.0)

if "base" in PART:
    step(lambda: CTX.update(viewer=inp()["viewer"]))

    def move_cam():
        scene_().camera.location.x += 2.0
        scene_().camera.rotation_euler.z += 1.0
    step(move_cam, 1.0)
    expect("scene_camera_moves_without_viewer", lambda st: (near(st["viewer"], CTX["viewer"]), (st["viewer"], CTX["viewer"])))
    step(lambda: bpy.data.objects.remove(scene_().camera), 1.0)
    expect("scene_camera_deleted_viewer_stays", lambda st: (near(st["viewer"], CTX["viewer"]), st["viewer"]))

if "anim" in PART:
    step(new_cube, 1.0)
    cmd("COMMAND_ANIM_KEY_INSERT")
    expect("insert_key", lambda st: (keys() == [1.0], keys()))
    cmd("COMMAND_ANIM_AUTOKEY")
    expect("autokey_on", lambda st: (st["autokey"] and scene_().tool_settings.use_keyframe_insert_auto, st["autokey"]))
    step(lambda: scene_().frame_set(20), 1.0)
    do(trigger=True)
    do(offset=(0.03, 0.0, 0.0))
    do(offset=(0.13, 0.0, 0.0))
    do(trigger=False)
    do(offset=(0.0, 0.0, 0.0))
    expect("grab_autokeys", lambda st: (keys() == [1.0, 20.0], keys()))
    cmd("COMMAND_ANIM_KEY_PREV")
    expect("prev_key", lambda st: (st["frame"] == 1, st["frame"]))
    cmd("COMMAND_ANIM_KEY_NEXT")
    expect("next_key", lambda st: (st["frame"] == 20, st["frame"]))
    cmd("COMMAND_ANIM_KEY_DELETE")
    expect("delete_key", lambda st: (keys() == [1.0], keys()))
    cmd("COMMAND_UNDO", 1.0)
    expect("undo_delete_key", lambda st: (keys() == [1.0, 20.0], keys()))
    cmd("COMMAND_ANIM_START")
    expect("to_start", lambda st: (st["frame"] == 1, st["frame"]))
    cmd("COMMAND_ANIM_PLAY", 1.0)
    step(lambda: CTX.update(f=inp()["frame"]), 1.0)
    expect("plays", lambda st: (st["playing"] and st["frame"] != CTX["f"], (CTX["f"], st["frame"])))
    cmd("COMMAND_ANIM_PLAY", 1.0)
    step(lambda: CTX.update(f=inp()["frame"]), 1.0)
    expect("pauses", lambda st: (not st["playing"] and st["frame"] == CTX["f"], (CTX["f"], st["frame"])))
    step(lambda: setattr(scene_().tool_settings, "use_keyframe_insert_auto", False))

if "record" in PART:
    step(new_cube, 1.0)
    cmd("COMMAND_ANIM_KEY_INSERT")
    step(lambda: setattr(scene_().tool_settings, "use_keyframe_insert_auto", True))
    step(lambda: setattr(scene_(), "frame_end", 1000))
    do(trigger=True)
    cmd("COMMAND_ANIM_PLAY")  # Refused while something is grabbed.
    expect("play_refused_while_grabbing", lambda st: (not st["playing"], ""))
    do(trigger=False)
    cmd("COMMAND_ANIM_PLAY")
    do(trigger=True, wait=0.2)
    for i in range(12):
        do(offset=(0.03 + i * 0.02, 0.0, 0.0), wait=0.2)
    do(trigger=False)
    do(offset=(0.0, 0.0, 0.0))
    cmd("COMMAND_ANIM_PLAY")

    def recorded(st):
        bag = cube().animation_data.action.layers[0].strips[0].channelbags[0]
        vals = [[round(k.co[1], 3) for k in f.keyframe_points] for f in bag.fcurves if f.data_path == "location"]
        moving = [v for v in vals if len(set(v)) >= 6]
        return len(keys()) >= 6 and len(moving) >= 1, (keys(), vals[0])
    expect("records_hand_movement", recorded)
    # Like on the desktop: stopping the playback is an undo step of its own ("Frame Change").
    cmd("COMMAND_UNDO", 1.0)
    cmd("COMMAND_UNDO", 1.0)
    expect("undo_recording", lambda st: (keys() == [1.0], keys()))
    # Cancelled: the recorded keys are taken back, with and without an action before.
    def all_keys():
        ad = cube().animation_data
        if not ad or not ad.action:
            return None
        return sorted((f.data_path, f.array_index, tuple(tuple(round(c, 4) for c in k.co) for k in f.keyframe_points))
                      for f in ad.action.layers[0].strips[0].channelbags[0].fcurves)
    for name in ("keyed", "unkeyed"):
        step(new_cube, 1.0)
        if name == "keyed":
            cmd("COMMAND_ANIM_KEY_INSERT")
        else:
            step(lambda: setattr(bpy.context.preferences.edit, "use_keyframe_insert_available", False))
        step(lambda: CTX.update(all_keys=all_keys()), 0.1)
        cmd("COMMAND_ANIM_PLAY")
        do(trigger=True, wait=0.2)
        for i in range(8):
            do(offset=(0.03 + i * 0.02, 0.0, 0.0), wait=0.2)
        expect("record_%s_has_keys" % name, lambda st: (all_keys() != CTX["all_keys"], len(keys())))
        do(context=True)
        do(context=False)
        do(trigger=False)
        do(offset=(0.0, 0.0, 0.0))
        cmd("COMMAND_ANIM_PLAY")
        expect("record_%s_cancelled" % name, lambda st: (all_keys() == CTX["all_keys"], (CTX["all_keys"], all_keys())))
    step(lambda: setattr(scene_().tool_settings, "use_keyframe_insert_auto", False))
    step(lambda: setattr(scene_(), "frame_end", 250))

if "timeline" in PART:
    step(new_cube, 1.0)
    step(in_window(lambda: bpy.ops.wm.xr_ui_panel_toggle()), 1.0)  # The main window is the parent.
    cmd("COMMAND_ANIM_KEY_INSERT")
    cmd("COMMAND_ANIM_TIMELINE", 2.0)
    expect("timeline_shown", lambda st: ("timeline" in st["panels"], list(st["panels"])))
    expect("timeline_editor", lambda st: (win_of('DOPESHEET_EDITOR').screen.areas[0].ui_type == 'TIMELINE', win_of('DOPESHEET_EDITOR').screen.areas[0].ui_type))

    def aim_frame(frame):
        def run():
            w = win_of('DOPESHEET_EDITOR')
            r = [r for r in w.screen.areas[0].regions if r.type == 'WINDOW'][0]
            x, _ = r.view2d.view_to_region(frame, 0, clip=False)
            log("region", r.x, r.y, r.width, r.height, "x", x)
            aim_panel("timeline", (r.x + x, r.y + r.height - 15))
        return run
    step(aim_frame(50), 1.0)
    shot("timeline")
    do(trigger=True, wait=1.0)
    step(lambda: log("STATE", {k: v for k, v in inp().items() if k in ("ui", "hover", "press", "panels", "busy")}), 0.05)
    expect("scrub_press", lambda st: (abs(st["frame"] - 50) <= 2, st["frame"]))
    step(aim_frame(120), 1.0)
    expect("scrub_drag", lambda st: (abs(st["frame"] - 120) <= 2, st["frame"]))
    do(trigger=False, wait=1.0)
    step(aim_frame(30), 1.0)
    expect("scrub_released", lambda st: (abs(st["frame"] - 120) <= 2, st["frame"]))
    cmd("COMMAND_ANIM_TIMELINE", 1.0)
    step(lambda: None, 1.0)
    expect("timeline_hidden_stays_hidden", lambda st: ("timeline" not in st["panels"] and len(st["panels"]) == 1, list(st["panels"])))
    cmd("COMMAND_ANIM_TIMELINE", 1.0)
    expect("timeline_reused", lambda st: ("timeline" in st["panels"] and len(bpy.context.window_manager.windows) == 2, len(bpy.context.window_manager.windows)))
    cmd("COMMAND_ANIM_TIMELINE", 1.0)
    step(in_window(lambda: bpy.ops.wm.xr_ui_panel_toggle()), 1.0)

if "camera" in PART:
    step(new_cube, 1.0)
    cmd("COMMAND_CAMERA_ADD_AT_VIEW", 1.0)

    def cam_at_view(st):
        c = scene_().camera
        return c and near(c.matrix_world.translation, st["viewer"], 0.02) and abs(math.sin(heading(c.matrix_world.to_quaternion()) - heading(Quaternion(st["viewer_quat"])))) < 0.02, (c and c.location[:], st["viewer"])
    expect("new_camera_at_view", cam_at_view)
    step(lambda: CTX.update(cam1=scene_().camera.name), 0.05)
    cmd("COMMAND_CAMERA_VIEW", 2.0)
    expect("preview_shown", lambda st: ("camera" in st["panels"], list(st["panels"])))

    def persp(st):
        # The tool window is open as well, for the gizmos of the selected camera.
        views = [w.screen.areas[0].spaces[0] for w in bpy.context.window_manager.windows[1:]
                 if w.screen.areas[0].type == 'VIEW_3D']
        return any(s.region_3d.view_perspective == 'CAMERA' and s.camera == scene_().camera for s in views), [s.region_3d.view_perspective for s in views]
    expect("preview_through_camera", persp)
    cmd("MENU_ITEM_TOOL_WINDOW", 2.0)
    expect("tool_window_separate", lambda st: ("camera" in st["panels"] and "tool" in st["panels"], list(st["panels"])))
    expect("preview_still_camera", persp)
    cmd("MENU_ITEM_TOOL_WINDOW", 1.0)

    def second():
        bpy.ops.object.camera_add(location=(5, 5, 2), rotation=(1.2, 0, 2.0))
        CTX["cam2"] = bpy.context.active_object.name
        scene_().camera = bpy.data.objects[CTX["cam1"]]
    step(second, 1.0)
    expect("can_use_selected", lambda st: (st["can_set"], ""))
    cmd("COMMAND_CAMERA_SET_ACTIVE", 1.0)
    expect("use_selected", lambda st: (scene_().camera.name == CTX["cam2"], scene_().camera.name))
    expect("preview_follows_scene_camera", persp)
    cmd("COMMAND_CAMERA_GO_TO", 1.5)

    def at_cam(st):
        c = scene_().camera
        return near(c.matrix_world.translation, st["viewer"], 0.02) and abs(heading(c.matrix_world.to_quaternion()) - heading(Quaternion(st["viewer_quat"]))) < 0.02, (c.location[:], st["viewer"])
    expect("go_to_camera", at_cam)

    def lock():
        c = scene_().camera
        c.location = (1, 1, 1)
        c.rotation_euler = (0, 0, 0)
        c.scale = (2, 2, 2)
        c.lock_location[2] = True
    step(lock, 1.0)
    cmd("COMMAND_CAMERA_TO_VIEW", 1.0)
    expect("camera_to_view", lambda st: (near(scene_().camera.location, (st["viewer"][0], st["viewer"][1], 1.0), 0.02) and near(scene_().camera.scale, (2, 2, 2)), scene_().camera.location[:]))
    cmd("COMMAND_UNDO", 1.0)
    expect("undo_camera", lambda st: (scene_().camera is not None, scene_().camera and scene_().camera.location[:]))
    # The old scene camera deleted while its preview is open.
    step(lambda: [bpy.data.objects.remove(o) for o in list(bpy.data.objects) if o.type == 'CAMERA'], 1.5)
    expect("camera_deleted", lambda st: (not st["has_camera"], ""))
    cmd("COMMAND_CAMERA_ADD_AT_VIEW", 1.0)
    cmd("COMMAND_CAMERA_VIEW", 1.0)
    cmd("COMMAND_CAMERA_VIEW", 1.5)
    expect("preview_again", persp)
    step(lambda: bpy.ops.mesh.primitive_monkey_add(size=0.6, location=scene_().camera.matrix_world @ Vector((0, 0, -2))), 1.0)
    shot("camera")
    cmd("COMMAND_CAMERA_VIEW", 1.0)
    step(lambda: bpy.ops.wm.xr_navigation_reset(), 1.0)

if "radial" in PART:
    step(new_cube, 1.0)

    def choose(label):
        def push():
            labels = [x.lstrip("*") for x in inp()["labels"]]
            a = 2 * math.pi * labels.index(label) / len(labels)
            bpy.ops.wm.xr_debug_gesture(stick_on=True, stick=(math.sin(a), math.cos(a)))
        step(push, 0.7)
        step(lambda: bpy.ops.wm.xr_debug_gesture(stick_on=True, stick=(0, 0)), 0.7)
        step(lambda: None, 1.0)  # Commands run later.
    do(radial_press=True)
    expect("radial_open", lambda st: (st["radial"] and "Animation..." in st["labels"], st["labels"]))
    shot("radial_root")
    choose("Animation...")
    expect("radial_animation", lambda st: (st["title"] == "Frame 1" and "Insert Key" in st["labels"], (st["title"], st["labels"])))
    choose("Auto Key")
    expect("radial_autokey", lambda st: ("*Auto Key" in st["labels"] and st["radial"], st["labels"]))
    choose("Auto Key")
    choose("Play")
    shot("radial_anim")
    expect("radial_play", lambda st: ("*Pause" in st["labels"] and st["title"] != "Frame 1", (st["title"], st["labels"])))
    choose("Pause")
    expect("radial_pause", lambda st: ("Play" in st["labels"], (st["title"], st["labels"])))
    choose("Camera...")
    expect("radial_camera", lambda st: (st["labels"] == ["New Camera", "Back"], (st["title"], st["labels"])))
    choose("Back")
    expect("radial_back_to_animation", lambda st: ("Insert Key" in st["labels"], st["title"]))
    choose("Insert Key")
    expect("radial_insert_closes", lambda st: (not st["radial"] and len(keys()) == 1, keys()))
    step(lambda: bpy.ops.wm.xr_debug_gesture(stick_on=False))

# --- Time and poses with the movement of the hand -------------------------------------------------

TOOL_SCRUB, TOOL_BREAKDOWN, TOOL_PUSH, TOOL_RELAX, TOOL_BLEND = 101, 102, 103, 104, 105
FRAME, RANGE = 0.005, 0.3  # Meters for one frame, and for 0 to 100 %.
THRESHOLD = 0.016


def hand_tool(tool):
    bpy.ops.wm.xr_debug_action(idname="", user_path="/user/hand/right", hand_tool=tool)


def pull(*meters, wait=0.7):
    """Press and pull to the right as seen by the viewer, the first centimeters only start it."""
    def move(m):
        return lambda: inp(offset=tuple(CTX["right"] * m))
    step(lambda: CTX.update(right=Quaternion(inp()["viewer_quat"]) @ Vector((1, 0, 0))), 0.05)
    do(trigger=True)
    for m in (THRESHOLD, *(THRESHOLD + m for m in meters)):
        step(move(m), wait)


def let_go():
    do(trigger=False)
    do(offset=(0.0, 0.0, 0.0))


def cancel():
    do(context=True)
    do(context=False)


def undo():
    with bpy.context.temp_override(window=bpy.context.window_manager.windows[0]):
        bpy.ops.ed.undo()


def new_rig():
    """A bone that turns from 0 to 90 degrees between the frames 1 and 21."""
    pose()
    if bpy.context.object and bpy.context.object.mode != 'OBJECT':
        bpy.ops.object.mode_set(mode='OBJECT')
    for ob in list(bpy.data.objects):
        bpy.data.objects.remove(ob)
    bpy.ops.object.armature_add(location=CTX["loc"] + CTX["dir"] * 0.8 - Vector((0, 0, 0.15)))
    ob = bpy.context.object
    ob.name = "Rig"
    ob.scale = (0.3, 0.3, 0.3)
    bpy.ops.object.mode_set(mode='POSE')
    bone().rotation_mode = 'XYZ'
    bone().select = True
    for frame, angle in ((1, 0.0), (21, 90.0)):
        bone().rotation_euler.x = math.radians(angle)
        bone().keyframe_insert("rotation_euler", frame=frame)
    for f in rig_curves():
        for k in f.keyframe_points:
            k.interpolation = 'LINEAR'
    scene_().frame_start, scene_().frame_end = 1, 40
    scene_().frame_set(11)
    hand_tool(0)
    bpy.ops.ed.undo_push(message="setup")


def bone():
    return bpy.data.objects["Rig"].pose.bones[0]


def angle():
    return math.degrees(bone().rotation_euler.x)


def rig_curves():
    return [f for f in bpy.data.objects["Rig"].animation_data.action.layers[0].strips[0].channelbags[0].fcurves]


def rig_keys():
    return [(k.co[0], round(math.degrees(k.co[1]), 1)) for k in [f for f in rig_curves() if f.data_path.endswith("rotation_euler")][0].keyframe_points]


if "scrub" in PART:
    step(new_rig, 1.0)
    step(lambda: hand_tool(TOOL_SCRUB))
    pull(FRAME * 5)
    expect("air_scrub", lambda st: (st["frame"] == 16 and abs(angle() - 67.5) < 0.1 and st["motion"] == "Frame 16", (st["frame"], angle(), st["motion"])))
    step(lambda: inp(offset=tuple(CTX["right"] * 1.0)))
    expect("air_scrub_stops_at_end", lambda st: (st["frame"] == 40, st["frame"]))
    step(lambda: inp(offset=tuple(CTX["right"] * -1.0)))
    expect("air_scrub_stops_at_start", lambda st: (st["frame"] == 1, st["frame"]))
    cancel()
    expect("air_scrub_cancel", lambda st: (st["frame"] == 11 and abs(angle() - 45.0) < 0.1 and st["motion"] == "", (st["frame"], angle(), st["motion"])))
    let_go()
    pull(FRAME * 3)
    let_go()
    expect("air_scrub_stays", lambda st: (st["frame"] == 14, st["frame"]))
    step(undo, 1.0)
    expect("air_scrub_undo", lambda st: (st["frame"] == 11, st["frame"]))
    # Passing the keyframe at 21 is felt.
    pull(FRAME * 8)
    step(lambda: CTX.update(haptic=sum(inp()["haptic"])), 0.05)
    step(lambda: inp(offset=tuple(CTX["right"] * (THRESHOLD + FRAME * 12))))
    expect("air_scrub_keyframe_felt", lambda st: (sum(st["haptic"]) > CTX["haptic"] and st["frame"] == 23, (st["frame"], st["haptic"], CTX["haptic"])))
    let_go()
    # B/Y held is Shift: only the keyframes.
    step(new_rig, 1.0)
    step(lambda: hand_tool(TOOL_SCRUB))
    do(context=True, wait=1.0)
    pull(FRAME * 7)
    expect("air_scrub_shift_keyframes", lambda st: (st["frame"] == 21, (st["frame"], st["motion"])))
    let_go()
    do(context=False)
    # The playback stops.
    step(new_rig, 1.0)
    step(lambda: hand_tool(TOOL_SCRUB))
    cmd("COMMAND_ANIM_PLAY", 1.0)
    pull(FRAME * 3)
    expect("air_scrub_stops_playback", lambda st: (not st["playing"], st["frame"]))
    let_go()
    # A tap still selects.
    step(new_rig, 1.0)

    def deselect():
        scene_().frame_set(1)  # The ray hits the bone.
        bone().select = False
    step(deselect, 1.0)
    step(lambda: hand_tool(TOOL_SCRUB))
    do(trigger=True)
    do(trigger=False)
    expect("air_scrub_tap_selects", lambda st: (bone().select and st["frame"] == 1, (bone().select, st["frame"])))

if "slide" in PART:
    # (tool, distance, angle, label). At 11 the pose is 45 degrees, between 0 and 90.
    for name, tool, dist, want in (
            ("breakdown_next", TOOL_BREAKDOWN, RANGE * 0.25, 67.5),
            ("breakdown_previous", TOOL_BREAKDOWN, -RANGE * 0.25, 22.5),
            ("breakdown_end", TOOL_BREAKDOWN, RANGE * 0.7, 90.0),
            ("blend_next", TOOL_BLEND, RANGE * 0.25, 67.5),
            ("blend_previous", TOOL_BLEND, -RANGE * 0.25, 22.5)):
        step(new_rig, 1.0)
        step(lambda tool=tool: hand_tool(tool))
        if dist > 0:
            pull(dist)
        else:
            # The threshold is passed to the left.
            step(lambda: CTX.update(right=Quaternion(inp()["viewer_quat"]) @ Vector((1, 0, 0))), 0.05)
            do(trigger=True)
            step(lambda: inp(offset=tuple(CTX["right"] * -THRESHOLD)))
            step(lambda d=dist: inp(offset=tuple(CTX["right"] * (d - THRESHOLD))))
        expect("%s_pose" % name, lambda st, want=want: (abs(angle() - want) < 1.0 and "%" in st["motion"] and len(rig_keys()) == 2, (angle(), st["motion"], rig_keys())))
        let_go()
        expect("%s_key" % name, lambda st, want=want: (len(rig_keys()) == 3 and rig_keys()[1][0] == 11.0 and abs(rig_keys()[1][1] - want) < 1.0 and not scene_().tool_settings.use_keyframe_insert_auto, rig_keys()))
        step(undo, 1.0)
        expect("%s_undo" % name, lambda st: (len(rig_keys()) == 2 and abs(angle() - 45.0) < 0.1, (rig_keys(), angle())))
    step(lambda: hand_tool(TOOL_BREAKDOWN))
    pull(RANGE * 0.25)
    cancel()
    expect("breakdown_cancel", lambda st: (len(rig_keys()) == 2 and abs(angle() - 45.0) < 0.1 and st["motion"] == "", (rig_keys(), angle(), st["motion"])))
    let_go()
    expect("breakdown_cancel_no_key", lambda st: (len(rig_keys()) == 2, rig_keys()))

    # Push away from the breakdown, relax towards it: the pose of 11 is changed to 60.
    for name, tool, test in (("push", TOOL_PUSH, lambda a: a > 62.0), ("relax", TOOL_RELAX, lambda a: 45.0 <= a < 58.0)):
        def off(tool=tool):
            new_rig()
            bone().rotation_euler.x = math.radians(60.0)
            bone().keyframe_insert("rotation_euler", frame=11)
            scene_().frame_set(11)
            hand_tool(tool)
            bpy.ops.ed.undo_push(message="setup")
        step(off, 1.0)
        pull(RANGE * 0.5)
        expect("%s_pose" % name, lambda st, test=test: (test(angle()), (angle(), st["motion"])))
        let_go()
        expect("%s_key" % name, lambda st, test=test: (test(rig_keys()[1][1]), rig_keys()))

    # Without keyframes there is nothing to mix.
    def no_keys():
        new_rig()
        bpy.data.objects["Rig"].animation_data_clear()
        hand_tool(TOOL_BREAKDOWN)
    step(no_keys, 1.0)
    pull(RANGE * 0.25)
    expect("breakdown_without_keys", lambda st: (st["motion"] == "", st["motion"]))
    let_go()
    # The tool goes away with the mode.
    step(new_rig, 1.0)
    cmd("MENU_ITEM_MOTION_BREAKDOWN")
    expect("menu_breakdown", lambda st: (st["hand_tool"] == TOOL_BREAKDOWN, st["hand_tool"]))
    cmd("MENU_ITEM_MOTION_BREAKDOWN")
    expect("menu_breakdown_again_puts_away", lambda st: (st["hand_tool"] == 0, st["hand_tool"]))

if "path" in PART:
    step(new_rig, 1.0)
    cmd("COMMAND_MOTION_PATH_CALCULATE", 1.5)
    expect("path_calculated", lambda st: (bone().motion_path is not None and len(bone().motion_path.points) >= 20, bone().motion_path and len(bone().motion_path.points)))
    shot("motion_path")
    step(lambda: scene_().frame_set(5), 1.0)
    cmd("COMMAND_MOTION_PATH_UPDATE", 1.5)
    expect("path_updated", lambda st: (bone().motion_path is not None, ""))
    cmd("COMMAND_MOTION_PATH_CLEAR", 1.5)
    expect("path_cleared", lambda st: (bone().motion_path is None, ""))
    # Mirror X and pasting the flipped pose.
    cmd("COMMAND_ARMATURE_MIRROR_X")
    expect("mirror_x_on", lambda st: (bpy.data.objects["Rig"].pose.use_mirror_x, ""))
    cmd("COMMAND_ARMATURE_MIRROR_X")
    expect("mirror_x_off", lambda st: (not bpy.data.objects["Rig"].pose.use_mirror_x, ""))


if "exit" in PART:
    step(new_cube, 1.0)
    cmd("COMMAND_CAMERA_ADD_AT_VIEW", 1.0)
    cmd("COMMAND_ANIM_TIMELINE", 1.5)
    cmd("COMMAND_CAMERA_VIEW", 1.5)
    cmd("COMMAND_ANIM_PLAY", 1.0)
    # Also the tool window, for the gizmos of the selected camera.
    step(lambda: check("four_windows", len(bpy.context.window_manager.windows) == 4))
    step(in_window(lambda: bpy.ops.wm.xr_session_toggle()), 3.0)
    step(lambda: None, 3.0)
    step(lambda: check("windows_closed", len(bpy.context.window_manager.windows) == 1, len(bpy.context.window_manager.windows)))


def done():
    failed = [k for k, v in RES.items() if not v]
    log("SUMMARY", len(RES) - len(failed), "passed,", len(failed), "failed:", failed)
    bpy.ops.wm.quit_blender()


step(done)
WAIT = {"until": 0, "time": 0.0}


def driver():
    if WAIT["until"]:
        if inp()["updates"] < WAIT["until"] and time.time() < WAIT["time"] + 10.0:
            return 0.05
        WAIT["until"] = 0
    if not STEPS:
        return None
    fn, wait = STEPS.pop(0)
    try:
        fn()
        if wait > 0.1 and wait < 2.5 and bpy.context.window_manager.xr_session_state:
            WAIT["until"] = inp()["updates"] + (15 if wait >= 1.0 else 5)
            WAIT["time"] = time.time()
            wait = min(wait, 0.3)
    except Exception as ex:
        import traceback
        traceback.print_exc()
        log("EXCEPTION", ex)
    return wait


bpy.ops.preferences.addon_enable(module="viewport_vr_preview")
bpy.app.timers.register(driver, first_interval=2.0)
