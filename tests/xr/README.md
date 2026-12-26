# VR tests

These tests run Blender with a real OpenXR session, but without a headset: [Monado](https://monado.freedesktop.org)
simulates it. The controllers are controlled by operators (`wm.xr_debug_*`) that only exist in builds
with the option `WITH_XR_TEST_INPUT` (see `wm_xr_test_input.hh`). Never enable it for a release.

## Setup (Linux)

    apt install monado-service libopenxr1-monado xvfb libgl1-mesa-dri mesa-vulkan-drivers
    cmake -DWITH_XR_TEST_INPUT=ON -DWITH_IK_SOLVER=ON -DWITH_BULLET=ON ../build && ninja -C ../build install

`n_ik` needs `WITH_IK_SOLVER` and the rigid bodies in `o_*` need `WITH_BULLET`, both are off in the lite
configuration.
The brush tests need the bundled assets (Git LFS, `assets/`).

## Running

    tests/xr/run_all.sh              # Everything in tests.txt.
    tests/xr/run_all.sh '^(e_|b_)'   # Only the lines that match.
    PART=load bash tests/xr/run.sh my_name test_interplay.py

- `BLENDER`: the executable, `../build/bin/blender` by default.
- `OUT`: folder for logs and other files of each run, `/tmp/xr-tests` by default.
- `JOBS`: tests at the same time, 3 by default. Drawing on the CPU is slow, with too many of them
  the tests run into their time limits.
- `GPU=vulkan`: Vulkan needs `sysctl -w vm.max_map_count=1000000` with the CPU driver.
- `test_touch.py` with `PART=rate TIME=200` measures frames per second with and without the floating
  bars. `SHOT=1` saves pictures of the windows, but can make a run hang.
- `test_robust.py` with `PART=fuzz SEED=n` does random things, the same ones for the same seed.
  `PART=fuzz_tools` also uses all hand tools, menu commands and types of objects.

`smoke_test.py` needs none of this. It checks that a build starts and that its VR add-on can be used
on a machine without an OpenXR runtime.

## Writing tests

- A test is a list of steps that run from a timer, with time in between for the session to react.
  The frame rate is low, leave at least half a second after an input. Better wait for a state than for a time (`wait_until()` in
  `test_interplay.py`).
- Operators called from timers add no undo steps: call `bpy.ops.ed.undo_push` for the set-up state.
- The splash screen swallows simulated keys: set `preferences.view.show_splash = False`.
- Read numbers of commands and menu items from the sources (`enum()` in `test_editors.py`), they
  change when commands are added.
- The origin of an empty is a target of vertex snapping. Instances need vertices somewhere else.
