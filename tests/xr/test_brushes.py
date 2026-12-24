# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
Brushes in the hand (`wm_xr_brush.cc`). PART=sculpt|paint|size

See README.md.
"""
import bpy, math, bmesh, os
from mathutils import Vector

STEPS, RES, V = [], {}, {}
# Two halves, to run in parallel: PART=sculpt, size, names or paint.
PART = os.environ.get("PART", "")
R = 0.3
CEN = Vector((0.0, 0.0, 1.0))


def log(*a):
    print("BRUSH", *a, flush=True)


def check(name, ok, info=""):
    RES[name] = bool(ok)
    log("CHECK", name, "OK" if ok else "FAIL", info)


def step(fn, wait=0.5):
    STEPS.append((fn, wait))


def dbg(**kw):
    bpy.ops.wm.xr_debug_brush(**kw)


def ob():
    return bpy.data.objects["B"]


def coords():
    # Sculpt mode edits the mesh in place.
    me = ob().data
    n = len(me.vertices)
    a = [0.0] * (n * 3)
    me.vertices.foreach_get("co", a)
    return [Vector(a[i * 3:i * 3 + 3]) for i in range(n)]


def moved(a, b, eps=1e-5):
    return [i for i in range(len(a)) if (a[i] - b[i]).length > eps]


def tool_window():
    wm = bpy.context.window_manager
    for win in list(wm.windows)[1:]:
        if len(win.screen.areas) == 1 and win.screen.areas[0].type == 'VIEW_3D':
            return win


def start():
    for o in list(bpy.data.objects):
        bpy.data.objects.remove(o)
    me = bpy.data.meshes.new("B")
    bm = bmesh.new()
    bmesh.ops.create_icosphere(bm, subdivisions=6, radius=R)
    bm.to_mesh(me)
    bm.free()
    for p in me.polygons:
        p.use_smooth = True
    me.uv_layers.new()
    o = bpy.data.objects.new("B", me)
    bpy.context.scene.collection.objects.link(o)
    o.location = CEN
    bpy.context.view_layer.objects.active = o
    o.select_set(True)
    win = bpy.context.window_manager.windows[0]
    area = [a for a in win.screen.areas if a.type == 'VIEW_3D'][0]
    region = [r for r in area.regions if r.type == 'WINDOW'][0]
    with bpy.context.temp_override(window=win, area=area, region=region):
        log("session", bpy.ops.wm.xr_session_toggle())


FAR = CEN + Vector((0, -1.2, 0))
FWD = Vector((0, 1, 0))
LEFT_AWAY = dict(hand=0, loc=(-3, -3, 1), dir=(-1, 0, 0))


def mode(m):
    def f():
        bpy.ops.object.mode_set(mode=m)
        bpy.ops.ed.undo_push(message="mode " + m)
        dbg(**LEFT_AWAY)
        dbg(hand=1, loc=FAR, dir=FWD)
    f.__name__ = "mode_" + m
    return f


def brush(i):
    def f():
        bpy.ops.wm.xr_debug_gesture(command=2000 + i)
    f.__name__ = "brush_%d" % i
    return f


def snap(key):
    def f():
        V[key] = coords()
    f.__name__ = "snap_" + key
    return f


def pose(hand=1, loc=FAR, dir=FWD, trigger=0.0, button=0):
    def f():
        dbg(hand=hand, loc=loc, dir=dir, trigger=trigger, button=button)
    f.__name__ = "pose_h%d_b%d" % (hand, button)
    return f


def stroke(hand=1, frm=FAR, to=None, dir=FWD, dir_to=None, n=6, wait=0.35, invert=False):
    to = to or frm
    dir_to = dir_to or dir
    step(pose(hand, frm, dir), 0.6)
    if invert:
        step(pose(hand, frm, dir, 0.0, 2), 0.3)
    step(pose(hand, frm, dir, 0.8, 1), 0.6)
    for i in range(1, n + 1):
        t = i / n
        step(pose(hand, frm.lerp(to, t), dir.lerp(dir_to, t), 0.8), wait)
    step(pose(hand, to, dir_to, 0.0, -1), 0.6)
    if invert:
        step(pose(hand, to, dir_to, 0.0, -2), 0.4)


def radial(key_a, key_b):
    a, b = V[key_a], V[key_b]
    m = moved(a, b)
    d = [b[i].length - a[i].length for i in m]
    c = sum((a[i] for i in m), Vector()) / max(len(m), 1)
    return len(m), (sum(d) / max(len(d), 1)), c


SIDE = Vector((0.06, 0, 0))


def c_enter():
    tw = tool_window()
    check("window_opens", tw is not None)
    dbg()
    b = bpy.context.tool_settings.sculpt.brush
    log("brush", b and b.name, "locked", b and b.use_locked_size)


def c_draw():
    V["b"] = coords()
    n, d, c = radial("a", "b")
    check("draw_far", n > 20 and d > 1e-4 and c.y < -0.2, "n=%d d=%.5f c=%s" % (n, d, c[:]))


def c_invert():
    V["c"] = coords()
    n, d, c = radial("b", "c")
    check("invert_by", n > 20 and d < -1e-4, "n=%d d=%.5f" % (n, d))


def c_touch():
    V["e"] = coords()
    n, d, c = radial("d", "e")
    # Hand 2 cm inside the front at z + 0.15: must hit the front (y < 0), not the back.
    check("touch_inside", n > 5 and c.y < -0.15, "n=%d d=%.5f c=%s" % (n, d, c[:]))


def rough(co, idx):
    r = [co[i].length for i in idx]
    m = sum(r) / len(r)
    return sum((x - m) ** 2 for x in r)


def c_smooth():
    V["f"] = coords()
    idx = moved(V["a"], V["e"])
    r0, r1 = rough(V["e"], idx), rough(V["f"], idx)
    n = len(moved(V["e"], V["f"]))
    check("other_hand_smooths", n > 5 and r1 < r0 * 0.999, "n=%d rough %.3e -> %.3e" % (n, r0, r1))
    check("brush_kept", bpy.context.tool_settings.sculpt.brush.name == "Draw",
          bpy.context.tool_settings.sculpt.brush.name)


def c_undo():
    n = len(moved(V["e"], coords(), 1e-6))
    check("undo_stroke", n == 0, "differs=%d" % n)


def c_grab():
    a, b = V["g"], coords()
    m = moved(a, b)
    i = max(m, key=lambda i: (b[i] - a[i]).length) if m else 0
    d = b[i] - a[i]
    # The hand moved 0.1 back (-Y), along the ray.
    V["grab"] = d
    check("grab_depth", m and d.y < -0.02 and abs(d.x) < 0.1 * abs(d.y) and abs(d.z) < 0.1 * abs(d.y), "d=%s n=%d" % (d[:], len(m)))


def c_grab_side():
    # Reference: sideways, as on the desktop. The strength of the brush is the same.
    a, b = V["g2"], coords()
    m = moved(a, b)
    i = max(m, key=lambda i: (b[i] - a[i]).length) if m else 0
    d = b[i] - a[i]
    check("grab_side_same", m and abs(d.length - V["grab"].length) < 0.15 * d.length, "d=%s n=%d" % (d[:], len(m)))


def size_state(key):
    def f():
        s = bpy.context.tool_settings.sculpt
        b = s.brush
        ups = s.unified_paint_settings if hasattr(s, "unified_paint_settings") else bpy.context.tool_settings.unified_paint_settings
        V[key] = (ups.size if b.use_unified_size else b.size,
                  ups.strength if getattr(b, "use_unified_strength", False) else b.strength)
        log("size/strength", key, V[key])
        dbg()
    return f


def c_size():
    a, b, c = V["s0"], V["s1"], V["s2"]
    check("stick_size", b[0] > a[0] * 1.2 and abs(b[1] - a[1]) < 1e-4, "%s %s" % (a, b))
    check("stick_strength", c[1] < b[1] - 0.05 and c[0] == b[0], "%s %s" % (b, c))


def stick(x, y, on=True):
    def f():
        bpy.ops.wm.xr_debug_gesture(stick_on=on, stick=(x, y))
    f.__name__ = "stick"
    return f


def c_around():
    a, b = V["h"], coords()
    m = moved(a, b)
    front = [i for i in m if a[i].y < -0.25]
    side = [i for i in m if a[i].x > 0.28]
    check("stroke_around", len(front) > 5 and len(side) > 5, "n=%d front=%d side=%d" % (len(m), len(front), len(side)))


step(start, 6.0)
def steps_sculpt():
    step(mode('SCULPT'), 4.0)
    step(c_enter)
    step(brush(0), 1.5)
    step(snap("a"))
    stroke(frm=FAR - SIDE, to=FAR + SIDE)
    step(c_draw)
    stroke(frm=FAR - SIDE, to=FAR + SIDE, invert=True)
    step(c_invert)
    UP = Vector((0, 0, 0.15))
    TOUCH = CEN + UP + Vector((0, -math.sqrt(R * R - 0.15 * 0.15) + 0.02, 0))
    step(snap("d"))
    stroke(frm=TOUCH - SIDE, to=TOUCH + SIDE)
    step(c_touch)
    stroke(hand=0, frm=TOUCH - SIDE - FWD * 0.5, to=TOUCH + SIDE - FWD * 0.5, n=10)
    step(c_smooth)
    step(lambda: None, 2.5)  # The stroke may still be running at a low frame rate, undo is ignored then.
    step(lambda: bpy.ops.wm.xr_debug_gesture(command=1), 3.0)
    step(c_undo)
    # Grab in depth.
    step(brush(2), 1.5)
    step(snap("g"))
    stroke(frm=FAR, to=FAR - FWD * 0.1)
    step(c_grab)
    step(lambda: bpy.ops.wm.xr_debug_gesture(command=1), 1.0)
    step(snap("g2"))
    stroke(frm=FAR, to=FAR + Vector((0.1, 0, 0)))
    step(c_grab_side)


def steps_size():
    global N
    # Size and strength.
    step(brush(0), 1.0)
    step(pose(1, FAR, FWD), 0.8)
    step(size_state("s0"))
    step(stick(0, 1), 2.5)
    step(stick(0, 0), 0.8)
    step(size_state("s1"))
    step(stick(-1, 0), 2.5)
    step(stick(0, 0), 0.8)
    step(size_state("s2"))
    step(stick(0, 0, False), 0.3)
    step(c_size)
    # The stick test may end at strength 0, depending on the frame rate.
    step(lambda: setattr(bpy.context.tool_settings.sculpt.brush, "strength", 0.5), 0.3)
    # Around the object, pointing at its center.
    step(snap("h"))
    N = 14
    step(pose(1, FAR, FWD), 0.6)
    step(pose(1, FAR, FWD, 0.9, 1), 0.6)
    for i in range(1, N + 1):
        an = math.radians(100) * i / N
        d = Vector((-math.sin(an), math.cos(an), 0))
        step(pose(1, CEN - d * 1.2, d, 0.9), 0.4)
    step(pose(1, CEN - d * 1.2, d, 0.0, -1), 0.8)
    step(c_around)




def c_popup():
    tw = tool_window()
    # Menus are regions of the screen, not visible from Python: look at the panel state instead.
    dbg()


# Paint modes ---------------------------------------------------------------------------------

def attr_colors():
    at = ob().data.color_attributes.active_color
    return [tuple(d.color) for d in at.data]


def vp_setup():
    ob().data.color_attributes.new("C", 'BYTE_COLOR', 'CORNER')


def vp_snap(k):
    def f():
        V[k] = attr_colors()
    return f


def c_vp(a, b, name):
    def f():
        n = sum(1 for x, y in zip(V[a], attr_colors()) if x != y)
        V[b] = attr_colors()
        check(name, n > 20, "corners=%d brush=%s" % (n, bpy.context.tool_settings.vertex_paint.brush.name))
    return f


def weights():
    r = []
    for v in ob().data.vertices:
        r.append(v.groups[0].weight if v.groups else 0.0)
    return r


def c_wp():
    w = weights()
    b = bpy.context.tool_settings.weight_paint.brush
    check("weight_paint", sum(1 for x in w if x > 0.01) > 20, "verts=%d brush=%s" % (sum(1 for x in w if x > 0.01), b and b.name))


def tp_setup():
    bpy.ops.object.mode_set(mode='OBJECT')
    o = ob()
    bpy.ops.object.mode_set(mode='EDIT')
    bpy.ops.mesh.select_all(action='SELECT')
    bpy.ops.uv.sphere_project() if False else bpy.ops.uv.smart_project()
    bpy.ops.object.mode_set(mode='OBJECT')
    img = bpy.data.images.new("T", 256, 256)
    mat = bpy.data.materials.new("M")
    mat.use_nodes = True
    nt = mat.node_tree
    t = nt.nodes.new('ShaderNodeTexImage')
    t.image = img
    nt.links.new(t.outputs[0], nt.nodes["Principled BSDF"].inputs[0])
    nt.nodes.active = t
    o.data.materials.append(mat)


def c_tp():
    px = list(bpy.data.images["T"].pixels[:])
    n = sum(1 for i in range(0, len(px), 4) if px[i] + px[i + 1] + px[i + 2] > 0.01)
    check("texture_paint", n > 20, "pixels=%d brush=%s" % (n, bpy.context.tool_settings.image_paint.brush.name))


BR = []


def brush_names(first, count, settings):
    for i in range(first, first + count):
        step(brush(i), 0.7)
        step(lambda i=i: BR.append((i, settings, getattr(bpy.context.tool_settings, settings).brush.name)), 0.1)


def steps_paint():
    step(vp_setup)
    step(mode('VERTEX_PAINT'), 2.0)
    brush_names(18, 6, "vertex_paint")
    step(brush(18), 1.0)
    step(lambda: setattr(bpy.context.tool_settings.vertex_paint.brush, "color", (1, 0, 0)))
    step(vp_snap("va"))
    stroke(frm=FAR - SIDE, to=FAR + SIDE)
    step(c_vp("va", "vb", "vertex_paint"))
    stroke(hand=0, frm=FAR - SIDE, to=FAR + SIDE)
    step(c_vp("vb", "vc", "vertex_blur_other_hand"))
    step(mode('WEIGHT_PAINT'), 2.0)
    brush_names(24, 5, "weight_paint")
    step(brush(24), 1.0)
    stroke(frm=FAR - SIDE, to=FAR + SIDE)
    step(c_wp)
    step(tp_setup, 1.0)
    step(mode('TEXTURE_PAINT'), 2.0)
    brush_names(29, 8, "image_paint")
    step(brush(29), 1.0)
    step(lambda: setattr(bpy.context.tool_settings.image_paint.brush, "color", (1, 0, 0)))
    step(lambda: setattr(getattr(bpy.context.tool_settings.image_paint, "unified_paint_settings", None) or bpy.context.tool_settings.unified_paint_settings, "color", (1, 0, 0)))
    stroke(frm=FAR - SIDE, to=FAR + SIDE)
    step(c_tp)
    step(lambda: log("BRUSHES", BR))


if PART in ('', 'sculpt'):
    steps_sculpt()
if PART in ('', 'size'):
    step(mode('SCULPT'), 4.0)
    steps_size()
if PART in ('', 'names'):
    step(mode('SCULPT'), 4.0)
    brush_names(0, 18, "sculpt")
    # Back to object mode: the hand tools work again, without switching the VR mode.
    step(mode('OBJECT'), 1.5)
    step(lambda: bpy.ops.wm.xr_debug_gesture(), 0.3)
    step(lambda: log("BRUSHES", BR))
    # B/Y tap: settings.
    step(mode('SCULPT'), 2.0)
    step(lambda: (dbg(button=2), dbg(button=-2)), 2.0)
    step(lambda: dbg(), 0.5)
if PART in ('', 'paint'):
    steps_paint()
if PART == 'shot':
    # For a picture of the VR view: strength circle, seen from the headset.
    def turn():
        xr = bpy.context.window_manager.xr_session_state
        loc, rot = Vector(xr.viewer_pose_location), xr.viewer_pose_rotation
        fwd = rot @ Vector((0, 0, -1))
        ob().location = loc + fwd * 1.1
        V["p"] = (loc + rot @ Vector((0.25, 0, 0)), fwd)
    step(turn, 1.0)
    step(mode('SCULPT'), 4.0)
    step(lambda: dbg(hand=1, loc=V["p"][0], dir=ob().location - V["p"][0]), 1.0)
    for i in range(30):
        step(stick(0.02 if i % 2 else 0, 0), 0.05)
    step(stick(-0.5, 0), 0.5)
    step(lambda: log("SHOT"), 20)
step(lambda: log("RESULT", sum(RES.values()), "/", len(RES), [k for k in RES if not RES[k]]), 0.2)
step(lambda: bpy.ops.wm.quit_blender(), 1.0)


def driver():
    if not STEPS:
        return None
    fn, wait = STEPS.pop(0)
    try:
        fn()
    except Exception as ex:
        import traceback
        traceback.print_exc()
        log("ERROR", fn.__name__, ex)
    return wait


bpy.ops.preferences.addon_enable(module="viewport_vr_preview")
bpy.app.timers.register(driver, first_interval=3.0)
