# SkyrimNanite terrain experiments

Start with the unmodified code at [138e566](https://github.com/theosw/SkyrimNanite/tree/138e566872c762fb2740118903ed395a3e9c7f2f) and the probes folder from this branch. Both fixes are separate diffs. The default-material and heightmap code are experiments. The probes only write to local test directories. Use a disposable checkout and keep every output outside the game.

[expected.json](expected.json) gives revisions, acceptance criteria and profile-specific observations. [results.txt](results.txt) records the measurements and test limitations. The synthetic checks require no game or mod assets.

| Question | Start here | Expected observation |
|---|---|---|
| Can ground alpha change terrain RGB? | [Regression test in the patch](terrain-rgb.patch) | An equal red/green checker turns green before the patch. Both colors survive after it. |
| Can an input change without invalidating the cache? | [Noise fixture](probe.cpp) and [two source blocks](fixtures.py) | The ninth tile flips the bake decision. Only the patch invalidates on that edit. |
| Which base is used without BTXT? | [Synthetic test](default.cpp) and [profile control](scan.cpp) | Ordinary Dirt02 wins in the baseline. Explicitly assigning the PBR default changes only the missing base slots. |
| Can CS use full LAND heights? | [Writer](height.cpp), [shader test](validate.cpp) and [lattice comparison](compare.cpp) | Both DDS layouts pass. The writer refuses a sparse world. |

## Run without game assets

Windows x64, MSVC 14.44, CMake, Git, Python 3.10+ and the normal Nanite pipeline dependencies. Initialize the project's dependencies as for a normal build. Use a fresh checkout with this branch's probes folder and a new build directory. Run from the repository root in a Developer PowerShell. The configure command assumes the dependency search paths are set as for your Nanite build. Supply your usual toolchain or CMake prefix paths if needed.

```powershell
python probes/fixtures.py
Add-Content -LiteralPath CMakeLists.txt -Value "`nadd_subdirectory(probes)"
cmake -S . -B lab-build -G Ninja -DCMAKE_BUILD_TYPE=Release -DSNAN_BUILD_STAGE1=OFF -DSNAN_BUILD_PLUGIN=OFF
cmake --build lab-build --target terrain_lab SkyrimNanitePipelineTests snan_cook_world
python probes/replay.py lab-build/probes run-a
```

The first command reads the pinned commit from local Git history, extracts the original and patched noise blocks into a new scratch folder, and verifies the edit. The build uses the unchanged upstream libraries. Run the setup commands once. Use a new output directory for each replay. A nonzero exit indicates failure. On a multi-configuration generator use the directory containing the Release executables.

To include the height shader, supply a local copy of [ShadowUpdate.cs.hlsl](https://github.com/community-shaders/skyrim-community-shaders/blob/28f7ff89e0feecca862a3cf0160d7ae59e219162/features/Terrain%20Shadows/Shaders/TerrainShadows/ShadowUpdate.cs.hlsl). The script checks the Git blob after normalizing CRLF. CS 1.9.1, 2.2.3 and the dev revision in expected.json have the same shader. Without the file, the script explicitly skips those shader checks.

```powershell
python probes/replay.py lab-build/probes run-b --shader PATH_TO/ShadowUpdate.cs.hlsl
```

The binding test supplies a single LAND tile with two unassigned bases and two explicit PBR bases. Both textures are present in the same synthetic atlas. The test isolates Nanite's choice. It does not simulate CS loading a plugin. The cache fixture uses synthetic blocks, the production atlas baker, saved source manifests and freshness checks. It exercises tiles 2, 9 and 16, an absent diffuse appearing and an unrelated file. It does not test discovery of new tiles outside the sampled set.

The height test checks every vertex of an asymmetric 160 × 64 ramp, six invalid cases and refusal to overwrite either layout. With the shader, it also inserts a ridge at column 100 to cast across the 128-thread boundary. It uses WARP, DirectXTK and an independent metadata reader. CS itself uses DirectXTex. The horizontal reference uses quantized UAV values between dispatches. Game discovery, other light directions, temporal blending and visible seams remain untested.

## Check the RGB fix

In an unchanged checkout with the harness built, save any baseline profile outputs first. Run the following in order. The first test run should fail on the original code. The second should pass all 22 assertions. The regular atlas remains the cutout control.

```powershell
git apply --include=src/pipeline/PipelineTests.cpp probes/terrain-rgb.patch
cmake --build lab-build --target SkyrimNanitePipelineTests
./lab-build/SkyrimNanitePipelineTests.exe "[terrain-rgb]"
git apply --exclude=src/pipeline/PipelineTests.cpp probes/terrain-rgb.patch
cmake --build lab-build --target SkyrimNanitePipelineTests terrain_lab
./lab-build/SkyrimNanitePipelineTests.exe "[terrain-rgb]"
./lab-build/SkyrimNanitePipelineTests.exe "[synthetic]"
```

For the independent cache fix, apply ground-noise.patch to the original snan_cook_world.cpp and rebuild snan_cook_world. Existing source manifests need one new bake. The fixture compares both versions without modifying the checkout's cooker.

## Optional profile comparison

Run the following from the same scratch directory with the executables on PATH. Supply an offline MO2 root, profile name and separate clean Data. Check the skipped-input count. The first two runs use the original build and the third uses only the RGB fix. Keep raw outputs local. They contain plugin names and baked assets.

```text
lab_scan MO2_ROOT PROFILE CLEAN_DATA actual
lab_default MO2_ROOT PROFILE CLEAN_DATA defaulttest
lab_scan MO2_ROOT PROFILE CLEAN_DATA color
python PATH_TO_PROBES/measure.py defaulttest color
lab_height actual/world.svt Tamriel terrain output-terrain
lab_height actual/world.svt Tamriel custom output-custom
lab_compare actual TERRAIN_DDS_PATH CUSTOM_DDS_PATH
lab_validate TERRAIN_DDS_PATH SHADER_PATH
```

The profile test fixes the world to Tamriel and uses 128-pixel BC3 slices. lab_default assumes a verified ICFur DefaultPBRLand with PBR Landscape Dirt02 diffuse and normal. It assigns a temporary LTEX key only to layer-zero slots without a form. It does not detect CS, inspect that EDID or change a plugin. The shader may select this [CS default](https://github.com/community-shaders/skyrim-community-shaders/blob/28f7ff89e0feecca862a3cf0160d7ae59e219162/src/TruePBR.cpp#L2188-L2204) on the native side. Check Tamriel (0,0), quadrants 0 and 1, against the winning LAND and texture set before comparing. The profile totals in expected.json depend on mod order and stock data.

For a sparse test, use snan_cook_world with --virtual-terrain-only --world BSHeartland and the normal offline profile arguments. Supply that world.svt and the correct editor ID to lab_height. Automatic Virtual Terrain targets Tamriel. The export experiment requires dense coverage, checks for fractional codes and writes one file to a new directory. It does not add object heights, handle inherited land or resolve the winning editor ID. Keep both DDS layouts out of the game. A custom heightmap may override a generated one.
