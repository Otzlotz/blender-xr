# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
How the VR features work together: windows, loading and saving files, the end of the session,
blocked windows, undo while a tool runs. Uses the helpers of `test_editors.py`.
PART=windows|layout|load|load_no_ui|headset_end|drag_end|drag_remove|undo_key|file_open|
save_image|save_image_new|autosave (one per run).

See README.md.
"""
import os
SOURCE = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "test_editors.py")).read()
HEAD = SOURCE[:SOURCE.index("step(in_window(lambda: bpy.ops.wm.xr_session_toggle()), 5.0)")]
TAIL = SOURCE[SOURCE.index("def add_camera():"):]
PART = os.environ["PART"]
exec(HEAD)
E_DOPE = next(i for i in range(24) if i == 8)  # xr_editors[]: Dope Sheet.


def cmd(name, wait=2.0):
    menu(ID["XR_UI_" + name], wait)


def wins():
    return bpy.context.window_manager.windows


def single(ui_type):
    return [w for w in wins() if len(w.screen.areas) == 1 and w.screen.areas[0].ui_type == ui_type]


def running():
    return bpy.types.XrSessionState.is_running(bpy.context)


def camera():
    cam = bpy.data.objects.new("Cam", bpy.data.cameras.new("Cam"))
    bpy.context.scene.collection.objects.link(cam)
    cam.location = (0, -3, 0.5)
    cam.rotation_euler = (1.4, 0, 0)
    bpy.context.scene.camera = cam


def open_all():
    step(camera, 0.8)
    cmd("COMMAND_ANIM_TIMELINE")
    cmd("COMMAND_CAMERA_VIEW")
    menu(MENU_EDITOR + E_DOPE)
    menu(MENU_EDITOR + O)


def check_all(name, num=5):
    def f():
        st = state()
        kinds = {k: len(single(k)) for k in ('TIMELINE', 'DOPESHEET', 'OUTLINER', 'VIEW_3D')}
        persp = single('VIEW_3D') and \
            single('VIEW_3D')[0].screen.areas[0].spaces[0].region_3d.view_perspective
        check(name, all(v == 1 for v in kinds.values()) and len(st["panels"]) == 4 and
              len(wins()) == num and persp == 'CAMERA', (kinds, len(st["panels"]), len(wins()), persp))
    step(f, 0.2)


def restart():
    """A new session works after the last one ended."""
    step(in_window(lambda: bpy.ops.wm.xr_session_toggle()), 5.0)
    step(lambda: check("restarted", running() and state()["drag"] == 0 and not state()["tw_busy"]), 0.2)


def wait_until(name, fn, timeout=8.0):
    """Check that `fn` gets true, the time depends on the frame rate."""
    start = []

    def poll():
        start.append(time.time())
        waited = start[-1] - start[0]
        if fn() or waited > timeout:
            check(name, waited <= timeout, "after %.1f s, %d checks" % (waited, len(start)))
        else:
            STEPS.insert(0, (poll, 0.1))
    step(poll, 0.1)


bpy.context.preferences.view.show_splash = False  # It swallows keys.
step(in_window(lambda: bpy.ops.wm.xr_session_toggle()), 5.0)
step(scene, 0.8)

if PART in {"windows", "layout", "load", "load_no_ui", "headset_end"}:
    open_all()
    check_all("all windows are separate")

if PART == "windows":
    # In the other order, and closing one leaves the others.
    menu(MENU_EDITOR + E_DOPE)
    step(lambda: check("only the dope sheet closed", len(single('TIMELINE')) == 1 and not single('DOPESHEET')), 0.2)
    cmd("COMMAND_ANIM_TIMELINE")
    menu(MENU_EDITOR + E_DOPE)
    cmd("COMMAND_ANIM_TIMELINE")
    check_all("again in the other order")
    cmd("MENU_ITEM_TOOL_WINDOW", 3.0)
    step(lambda: check("tool window next to the preview", len(single('VIEW_3D')) == 2), 0.2)
    step(in_window(lambda: bpy.ops.wm.xr_session_toggle()), 4.0)
    step(lambda: check("all closed at the end", len(wins()) == 1, len(wins())), 0.2)
elif PART == "layout":
    def places():
        return sorted((p["win_size"], [round(v, 2) for v in p["mat"][12:15]]) for p in state()["panels"])
    step(lambda: CTX.update(places=places()), 0.1)
    step(in_window(lambda: bpy.ops.wm.xr_ui_layout_save(name="T")), 0.5)
    menu(MENU_EDITOR + E_DOPE)
    menu(MENU_EDITOR + O)
    cmd("COMMAND_ANIM_TIMELINE")
    cmd("COMMAND_CAMERA_VIEW")
    step(lambda: check("closed", len(state()["panels"]) == 0, len(state()["panels"])), 0.2)
    step(in_window(lambda: bpy.ops.wm.xr_ui_layout_load(name="T")), 3.0)
    check_all("layout restores all windows")
    step(lambda: check("same places", places() == CTX["places"], (places(), CTX["places"])), 0.2)
elif PART in {"load", "load_no_ui"}:
    step(lambda: bpy.ops.wm.save_as_mainfile(filepath=STATE + "/t.blend"), 1.0)
    for i in range(2):
        step(lambda: in_window(lambda: bpy.ops.wm.open_mainfile(
            filepath=STATE + "/t.blend", load_ui=PART == "load"))(), 12.0)
        step(lambda: check("runs after loading", running()), 0.2)
        check_all("all windows after loading %d" % i)
elif PART == "headset_end":
    cmd("MENU_ITEM_TOOL_WINDOW", 3.0)
    step(lambda: bpy.ops.wm.xr_debug_end(), 5.0)
    step(lambda: check("ended, all windows closed", not running() and len(wins()) == 1, len(wins())), 0.2)
    restart()
elif PART in {"drag_end", "drag_remove"}:
    def asset():
        m = bpy.data.materials.new("VRMat")
        m.asset_mark()
    step(asset)
    menu(MENU_EDITOR + A, 3.0)

    def local():
        a = area_of(A)[1]
        a.spaces.active.params.asset_library_reference = 'LOCAL'
        a.tag_redraw()
    step(local, 3.0)

    def tile():
        r = region_of(area_of(A)[1])
        return r.x + 70, r.y + r.height - 70
    step(lambda: aim(panel(A), *tile()), 1.0)
    step(lambda: button(1), 0.8)
    step(lambda: aim(panel(A), tile()[0] + 50, tile()[1] - 40), 0.8)
    step(lambda: aim(panel(A), tile()[0] + 90, tile()[1] - 70), 1.0)
    step(lambda: check("drag starts", state()["drag"] == 1, state()["drag_path"]), 0.2)
    if PART == "drag_end":
        step(lambda: aim_at(Vector((0, 0, 0.2)), Vector((0, 0, 1)), dist=1.0), 4.0)
        step(lambda: check("over the scene", state()["tw_ready"] == 1), 0.2)
        step(lambda: bpy.ops.wm.xr_debug_end(), 5.0)
        step(lambda: check("drag ended with the session", state() is None or not state()["drag"]), 0.2)
        step(lambda: button(-1), 0.5)
        restart()
    else:
        menu(MENU_EDITOR + A, 2.0)
        step(lambda: check("drag ended with its window", state()["drag"] == 0 and not state()["drag_path"], state()["drag_path"]), 0.2)
        step(lambda: button(-1), 1.0)
        step(lambda: check("idle", not state()["tw_busy"] and state()["drag"] == 0), 0.2)
elif PART == "undo_key":
    def key(t, **mod):
        w = wins()[0]
        a = [a for a in w.screen.areas if a.type == 'VIEW_3D'][0]
        w.event_simulate(type='MOUSEMOVE', value='NOTHING', x=a.x + a.width // 2, y=a.y + a.height // 2)
        for v in ('PRESS', 'RELEASE'):
            w.event_simulate(type=t, value=v, x=a.x + a.width // 2, y=a.y + a.height // 2, **mod)
    step(lambda: aim_at(Vector((0, 0, 0.2)), Vector((0, 0, 1)), dist=1.0), 0.8)
    # The keys work without a tool.
    step(lambda: key('TAB'), 1.0)
    step(lambda: check("key works", wins()[0].view_layer.objects.active.mode == 'EDIT'), 0.2)
    step(lambda: key('TAB'), 1.0)
    step(in_window(lambda: (bpy.data.objects["Cube"].data.materials.clear(), bpy.ops.ed.undo_push(message="base"))), 0.5)
    step(in_window(lambda: (bpy.ops.object.duplicate(), bpy.ops.ed.undo_push(message="dup"))), 1.0)
    for i, (t, mod) in enumerate((('Z', {"ctrl": True}), ('TAB', {}), ('X', {}))[int(os.environ.get('SKIP', 0)):]):
        menu(300, 3.0)  # Move (G) in the VR Tool View.
        step(lambda: check("tool runs", state()["tw_busy"] == 1), 0.2)
        step(lambda t=t, mod=mod: key(t, **mod), 1.5)
        step(lambda: check("key does nothing meanwhile", len(bpy.data.objects) == 2 and
                           wins()[0].view_layer.objects.active.mode == 'OBJECT' and state()["tw_busy"] == 1,
                           (len(bpy.data.objects), bpy.context.mode, state()["tw_busy"])), 0.2)
        step(lambda: button(2), 1.5)
        step(lambda: button(-2), 0.1)
        # The window keeps its view for a few frames, which takes long on a busy machine.
        wait_until("tool ended", lambda: state()["tw_busy"] == 0)
    for i in range(3):
        step(lambda: log("undo", len(bpy.data.objects), wins()[0].screen.name, [o.bl_idname for o in bpy.context.window_manager.operators][-4:], state()["tw_busy"]), 0.1)
        step(lambda: key('Z', ctrl=True), 2.0)
    step(lambda: check("undo works again", len(bpy.data.objects) == 1, len(bpy.data.objects)), 0.2)
elif PART == "file_open":
    cmd("MENU_ITEM_TOOL_WINDOW", 3.0)

    def browse():
        w = single('VIEW_3D')[0]
        with bpy.context.temp_override(window=w, area=w.screen.areas[0]):
            bpy.ops.wm.open_mainfile('INVOKE_DEFAULT')
    step(browse, 3.0)

    def fb(st):
        return next((p for p in st["panels"] if not p["tool"]), None)
    step(lambda: check("file browser in VR", single('FILES') and fb(state()) is not None, len(state()["panels"])), 0.2)
    step(lambda: check("tool window is not busy", state()["tw_busy"] == 0), 0.2)
    step(lambda: aim(fb(state()), fb(state())["win_size"][0] * 0.6, fb(state())["win_size"][1] * 0.4), 1.0)
    step(lambda: button(1), 0.8)
    step(lambda: check("click reaches the file browser", fb(state())["press"] != "", fb(state())["press"]), 0.2)
    step(lambda: button(-1), 0.8)

elif PART in {"save_image", "save_image_new"}:
    # Painted images are not part of the file: "Save" in VR asks like on the desktop.
    import time as _time

    def paint():
        if PART == "save_image":
            bpy.ops.wm.save_as_mainfile(filepath=STATE + "/t.blend")
        img = bpy.data.images.new("Paint", 8, 8)
        img.filepath_raw = STATE + "/paint.png"
        img.file_format = 'PNG'
        img.save()
        img.pixels[0] = 0.5
        img.update()
        CTX["mtime"] = os.path.getmtime(STATE + "/paint.png")
        check("image is changed", img.is_dirty)
        _time.sleep(1.1)
        CTX["blend"] = os.path.exists(STATE + "/t.blend") and os.path.getmtime(STATE + "/t.blend")
    step(paint, 1.0)
    cmd("COMMAND_SAVE", 3.0)
    step(lambda: check("dialog is shown in VR", any(p["popup"] for p in state()["panels"]), [(p["index"], p["popup"]) for p in state()["panels"]]), 0.2)
    if PART == "save_image":
        step(lambda: check("not saved before the answer", os.path.getmtime(STATE + "/t.blend") == CTX["blend"]), 0.1)

    def confirm():
        w = wins()[0]
        for v in ('PRESS', 'RELEASE'):
            w.event_simulate(type='RET', value=v, x=w.width // 2, y=w.height // 2)
    step(confirm, 3.0)
    step(lambda: check("image saved", not bpy.data.images["Paint"].is_dirty and os.path.getmtime(STATE + "/paint.png") > CTX["mtime"], bpy.data.images["Paint"].is_dirty), 0.2)
    if PART == "save_image":
        step(lambda: check("file saved", os.path.getmtime(STATE + "/t.blend") > CTX["blend"]), 0.2)
        # Nothing to ask: saves right away.
        step(lambda: CTX.update(blend=os.path.getmtime(STATE + "/t.blend")), 1.2)
        cmd("COMMAND_SAVE", 2.0)
        step(lambda: check("saves without a question", os.path.getmtime(STATE + "/t.blend") > CTX["blend"] and not any(p["popup"] for p in state()["panels"])), 0.2)
    else:
        step(lambda: check("file browser in VR", single('FILES') and any(not p["tool"] and p["win_size"][0] > 300 for p in state()["panels"]), (len(single('FILES')), len(state()["panels"]))), 0.2)
elif PART == "autosave":
    import glob
    bpy.context.preferences.filepaths.use_auto_save_temporary_files = True
    bpy.context.preferences.filepaths.auto_save_time = 1

    def files():
        return glob.glob(os.environ["TMPDIR"] + "/*autosave.blend")
    step(in_window(lambda: (bpy.ops.object.duplicate(), bpy.ops.ed.undo_push(message="dup"))), 66.0)
    step(lambda: check("autosave while VR runs", len(files()) > 0, files()), 0.2)


def add_camera():
    pass


exec(TAIL)
