# A stale file can switch off ambient light

[NativeLighting](https://github.com/theosw/SkyrimNanite/blob/138e566872c762fb2740118903ed395a3e9c7f2f/src/viewer/NativeLighting.cpp#L333) infers legacy SSGI from two files when explicit SSGI settings are absent. [The resolve](https://github.com/theosw/SkyrimNanite/blob/138e566872c762fb2740118903ed395a3e9c7f2f/src/viewer/Shaders/CommunityLighting.hlsl#L492) then zeros ambient light.

## Reproduction on a throwaway shader tree

1. Use the CS 2.2.3 Common and Grass Lighting headers. Keep `Features/ScreenSpaceGI.ini` present and ScreenSpaceGI enabled. Use runtime compilation with no precompiled override.
2. Compile `CommunityLighting.hlsl` through `CompileCommunityLighting`. Repeat after adding an empty `AmbientCompositeCS.hlsl` at the shader root.
3. Put a compile-time error under `#ifdef SNAN_LEGACY_SSGI` before the shader. Only the second configuration hits the error. Disabling ScreenSpaceGI at boot restores the clean result.
4. [ambient.patch](ambient.patch) includes a synthetic regression in the existing Open Shaders fixture. On 138e566 apply just the UnitTests.cpp hunk first with `git apply --include=src/skse/UnitTests.cpp research/lighting/ambient.patch`. Run the test beginning `Open Shaders keeps`. Then apply the NativeLighting.cpp hunk with the same command using `--include=src/viewer/NativeLighting.cpp` and rerun.

[Shader results](shaders.txt) show host, code variant, file state, normal SHA-256 prefix, macro-check outcome and disabled-feature SHA-256 prefix. `cs` is dev. `legacy` in the outcome column marks the deliberate compile error. The CS 1.0 fixture includes its actual legacy markers even in the baseline.

**Open question.** The proposed guard uses the modern tonemap owner field. It restores the clean shader on both tested CS2 trees and preserves the 1.0 fixture. A reliable feature or shader-version check might be more appropriate across forks. This tests compilation only.
