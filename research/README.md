# SkyrimNanite 0.4.2 rendering experiments

These are offline tests against [138e566](https://github.com/theosw/SkyrimNanite/commit/138e566872c762fb2740118903ed395a3e9c7f2f). No plugin, assets, caches or game installation are included.

| Question | Evidence |
|---|---|
| Can CS and Nanite both accept a grass instance? | [Paired shader dispatches](overlap/) |
| Can an unused shader file change distant lighting? | [Compile test and candidate guard](lighting/) |
| Is the distant tower present in BSHeartland's placed objects? | [Native tiles and placement scan](bruma/) |
| What changes when leaf masks go through the atlas? | [BC3 bake and measurements](foliage/) |
| Can 16 bytes retain blade tilt? | [CPU encoder and shader decoder](slope/) |

## Running the probes

Use a Windows x64 MSVC developer prompt and a separate scratch directory. The measurements used MSVC 14.44, a Windows 11 SDK, Python 3, D3D11 WARP and the project's pinned sources under `third_party`. See [dependencies](../docs/THIRD_PARTY.md). Use a Release Ninja build with the DLL runtime and the native world and pipeline libraries. Set `SNAN_BUILD_STAGE1=OFF` and `SNAN_BUILD_PLUGIN=OFF`. Build the `SkyrimNaniteCore`, `SkyrimNaniteWorldTests` and `SkyrimNanitePipelineTests` targets. The dependency prefix should contain `include` and `lib` for DirectXTK, fmt and spdlog (x64-windows-static-md).

```text
python research/build.py NANITE_ROOT NINJA_BUILD DEPENDENCY_PREFIX NEW_SCRATCH_DIR --cs CS_SOURCE
```

The script compiles six executables, tests the slope decoder and optionally runs the paired cullers. Omit `--cs CS_SOURCE` to skip the latter. Run the other probes from the scratch directory with your own inputs. The lighting patch uses the project's own test fixture separately.

CS targets were [v2.2.3](https://github.com/community-shaders/skyrim-community-shaders/tree/28f7ff89e0feecca862a3cf0160d7ae59e219162) and [dev](https://github.com/community-shaders/skyrim-community-shaders/tree/a4979f38027ea65ab72fab9650a58b97bd9960f6). No performance numbers or in-game frames are implied.
