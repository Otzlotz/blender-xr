/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 *
 * \name Simulated VR Input for Tests
 *
 * The tests in `tests/xr` run with a simulated headset, whose controllers can't be controlled from
 * the outside. With the build option `WITH_XR_TEST_INPUT` operators (`wm.xr_debug_*`) set the pose
 * and buttons of the controllers before the session interprets them. Without the option nothing of
 * this is compiled.
 */

#pragma once

namespace blender {

struct wmXrAction;
struct wmXrController;
struct wmXrSessionState;

#ifdef WITH_XR_TEST_INPUT
void wm_xr_test_operatortypes_register();
/** Replace the pose of a controller. */
void wm_xr_test_controller_apply(wmXrController &controller);
/** Replace the thumbsticks. */
void wm_xr_test_stick_apply(wmXrSessionState *state);
/** Replace trigger, grip and buttons. */
void wm_xr_test_action_states_apply(wmXrAction *action);
/** Count vibrations. */
void wm_xr_test_haptic(int type);
/** Like clicking the item in the radial menu of the hand. */
bool wm_xr_test_menu_item_exec(wmXrSessionState *state, int id, const char *subaction_path);
#else
inline void wm_xr_test_operatortypes_register() {}
inline void wm_xr_test_controller_apply(wmXrController & /*controller*/) {}
inline void wm_xr_test_stick_apply(wmXrSessionState * /*state*/) {}
inline void wm_xr_test_action_states_apply(wmXrAction * /*action*/) {}
inline void wm_xr_test_haptic(int /*type*/) {}
#endif

}  // namespace blender
