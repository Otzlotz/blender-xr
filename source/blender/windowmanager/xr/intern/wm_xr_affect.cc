/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Window-Manager XR Grabbing: Affect Only and Physics (experimental)
 *
 * What the desktop transform does besides moving the objects, for objects grabbed by a hand (see
 * `wm_xr_tools.cc`):
 * - "Affect Only" of the tool settings: the origins move while the geometry stays in place, or the
 *   parents move while their children stay in place.
 * - Rigid bodies follow the hand while the simulation runs and continue from there when they are
 *   let go. Caches of physics that depend on the objects are reset.
 */

#include "BLI_listbase.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_matrix_c.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_set.hh"

#include "BKE_context.hh"
#include "BKE_global.hh"
#include "BKE_layer.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_object.hh"
#include "BKE_pointcache.h"
#include "BKE_rigidbody.h"
#include "BKE_scene.hh"

#include "BLT_translation.hh"

#include "DEG_depsgraph.hh"

#include "DNA_object_types.h"
#include "DNA_rigidbody_types.h"
#include "DNA_scene_types.h"

#include "ED_object.hh"

#include "GPU_viewport.hh"

#include "wm_xr_intern.hh"

namespace blender {

/* -------------------------------------------------------------------- */
/** \name Affect Only
 * \{ */

XrAffectOnly::~XrAffectOnly()
{
  if (origins_) {
    ed::object::data_xform_container_destroy(origins_);
  }
  if (skip_children_) {
    ed::object::object_xform_skip_child_container_destroy(skip_children_);
  }
}

bool XrAffectOnly::can_move_origin(const Main *bmain, const Object *ob)
{
  /* Like the desktop transform. The data can be in edit mode through another view layer. */
  return ob->data && BKE_id_is_editable(bmain, static_cast<const ID *>(ob->data)) &&
         !BKE_object_is_in_editmode(ob);
}

/** The closest parent of \a ob in \a objects, null if there is none. */
static Object *wm_xr_affect_parent_find(const Object *ob, const Set<Object *> &objects)
{
  for (Object *parent = ob->parent; parent; parent = parent->parent) {
    if (objects.contains(parent)) {
      return parent;
    }
  }
  return nullptr;
}

void XrAffectOnly::begin(bContext *C, const Span<Object *> objects)
{
  const Main *bmain = CTX_data_main(C);
  const Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  const int flag = scene->toolsettings->transform_flag;
  if ((flag & (SCE_XFORM_DATA_ORIGIN | SCE_XFORM_SKIP_CHILDREN)) == 0) {
    return;
  }
  CTX_data_ensure_evaluated_depsgraph(C);

  Set<Object *> moved;
  for (Object *ob : objects) {
    moved.add(ob);
  }
  BKE_view_layer_synced_ensure(*bmain, scene, view_layer);
  const ListBaseT<Base> &bases = *BKE_view_layer_object_bases_get(view_layer);

  if (flag & SCE_XFORM_DATA_ORIGIN) {
    origins_ = ed::object::data_xform_container_create();
    for (Object *ob : objects) {
      if (can_move_origin(bmain, ob)) {
        ed::object::data_xform_container_item_ensure(origins_, ob);
      }
    }
    /* Selected children move with their parent, their geometry stays as well. */
    for (const Base &base : bases) {
      if ((base.flag & BASE_SELECTED) && !moved.contains(base.object) &&
          can_move_origin(bmain, base.object) && wm_xr_affect_parent_find(base.object, moved))
      {
        ed::object::data_xform_container_item_ensure(origins_, base.object);
      }
    }
  }

  if (flag & SCE_XFORM_SKIP_CHILDREN) {
    skip_children_ = ed::object::xform_skip_child_container_create();
    auto item_add = [&](Object *ob, Object *root, const int mode) {
      parent_inverses_.append({ob, float4x4(ob->parentinv)});
      ed::object::object_xform_skip_child_container_item_ensure(skip_children_, ob, root, mode);
    };
    /* What moves because all parents up to one of #objects are selected as well. */
    Set<Object *> follows = moved;
    /* Selected, but below a child that stays in place: moves on its own. */
    Map<Object *, Object *> detached;
    /* Parents first. */
    Vector<Object *> sorted;
    Set<Object *> added;
    for (const Base &base : bases) {
      Vector<Object *> chain;
      for (Object *ob = base.object; ob && added.add(ob); ob = ob->parent) {
        chain.append(ob);
      }
      for (int i = chain.size() - 1; i >= 0; i--) {
        sorted.append(chain[i]);
      }
    }
    for (Object *ob : sorted) {
      if (!ob->parent || moved.contains(ob)) {
        continue;
      }
      const Base *base = BKE_view_layer_base_find(view_layer, ob);
      if (!base || !BKE_id_is_editable(bmain, &ob->id)) {
        continue;
      }
      const bool is_selected = (base->flag & BASE_SELECTED) != 0;
      if (follows.contains(ob->parent)) {
        if (is_selected) {
          follows.add(ob);
        }
        else {
          item_add(ob, nullptr, ed::object::XFORM_OB_SKIP_CHILD_PARENT_IS_XFORM);
        }
        continue;
      }
      if (Object *root = detached.lookup_default(ob->parent, nullptr)) {
        if (is_selected) {
          detached.add(ob, root);
        }
        else {
          item_add(ob, root, ed::object::XFORM_OB_SKIP_CHILD_PARENT_IS_XFORM_INDIRECT);
        }
        continue;
      }
      if (is_selected) {
        if (Object *root = wm_xr_affect_parent_find(ob, moved)) {
          detached.add(ob, root);
          item_add(ob, root, ed::object::XFORM_OB_SKIP_CHILD_PARENT_APPLY);
        }
      }
    }
  }
}

void XrAffectOnly::update(bContext *C)
{
  Main *bmain = CTX_data_main(C);
  if (skip_children_) {
    ed::object::object_xform_skip_child_container_update_all(
        skip_children_, bmain, CTX_data_depsgraph_pointer(C));
  }
  if (origins_) {
    ed::object::data_xform_container_update_all(origins_, bmain, CTX_data_depsgraph_pointer(C));
  }
}

void XrAffectOnly::restore()
{
  for (const auto &[ob, parentinv] : parent_inverses_) {
    copy_m4_m4(ob->parentinv, parentinv.ptr());
    DEG_id_tag_update(&ob->id, ID_RECALC_TRANSFORM);
  }
  if (origins_) {
    ed::object::data_xform_container_restore_all(origins_);
  }
}

std::string wm_xr_affect_only_text(const wmXrMenuState &menu)
{
  std::string text;
  auto add = [&](const int is_on, const char *label) {
    if (is_on) {
      text += (text.empty() ? "" : ", ") + std::string(IFACE_(label));
    }
  };
  add(menu.affect_origins, "Origins");
  add(menu.affect_locations, "Locations");
  add(menu.affect_parents, "Parents");
  return text.empty() ? text : std::string(IFACE_("Affect Only")) + ": " + text;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Physics
 * \{ */

void wm_xr_physics_grab_begin(const Scene *scene, const Span<Object *> objects)
{
  if (!scene->rigidbody_world) {
    return;
  }
  for (const Object *ob : objects) {
    if (ob->rigidbody_object) {
      /* Selected rigid bodies are moved by the user and not by the simulation while this is set,
       * see #BKE_rigidbody_sync_transforms(). No setting of the object changes. */
      G.moving |= G_TRANSFORM_OBJ;
      return;
    }
  }
}

void wm_xr_physics_grab_end()
{
  G.moving &= ~G_TRANSFORM_OBJ;
}

void wm_xr_physics_grab_cancel(const Scene *scene,
                               Object *ob,
                               const float4x4 &object_to_world,
                               ObjectTfmProtectedChannels channels)
{
  if (!ob->rigidbody_object ||
      !BKE_rigidbody_check_sim_running(scene->rigidbody_world, BKE_scene_ctime_get(scene)))
  {
    return;
  }
  /* The rigid body goes back to where it was grabbed, the object to where it starts. */
  BKE_object_apply_mat4(ob, object_to_world.ptr(), true, true);
  BKE_rigidbody_aftertrans_update(
      ob, channels.loc, channels.rot, channels.quat, channels.rotAxis, channels.rotAngle);
}

bool wm_xr_physics_caches_reset(Scene *scene, Object *ob)
{
  bool is_bake_outdated = false;
  ListBaseT<PTCacheID> pidlist;
  BKE_ptcache_ids_from_object(&pidlist, ob, scene, MAX_DUPLI_RECUR);
  for (PTCacheID &pid : pidlist) {
    if (pid.type != PTCACHE_TYPE_PARTICLES) {
      /* Particles don't need a reset when the object moves. */
      pid.cache->flag |= PTCACHE_OUTDATED;
      is_bake_outdated |= (pid.cache->flag & PTCACHE_BAKED) != 0;
    }
  }
  pidlist.free_no_destruct();
  if (BKE_ptcache_object_reset(scene, ob, PTCACHE_RESET_OUTDATED)) {
    DEG_id_tag_update(&ob->id, ID_RECALC_GEOMETRY);
  }
  DEG_id_tag_update(&ob->id, ID_RECALC_TRANSFORM);
  return is_bake_outdated;
}

/** \} */

}  // namespace blender
