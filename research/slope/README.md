# Retaining slope in a 16-byte grass instance

[NGIO](https://github.com/DwemerEngineer/No-Grass-In-Objects-NG/blob/1793552e957583671db284b5d45ee73b37317fe1/src/GrassPatchCreation.cpp#L1048) can encode a full rotation. Nanite's [sample path](https://github.com/theosw/SkyrimNanite/blob/138e566872c762fb2740118903ed395a3e9c7f2f/src/world/CgidGrassLoader.cpp#L114) and [cooker](https://github.com/theosw/SkyrimNanite/blob/138e566872c762fb2740118903ed395a3e9c7f2f/src/pipeline/GrassCacheBuilder.cpp#L212) retain planar heading. The [vertex transform](https://github.com/theosw/SkyrimNanite/blob/138e566872c762fb2740118903ed395a3e9c7f2f/src/viewer/Shaders/NaniteGrass.hlsl#L555) then rotates around vertical. The earlier yaw correction is still appropriate for planar input.

| Mean angular error vs decoded CGID | Yaw only | Prototype |
|---|---:|---:|
| Local up | 17.329° | 0.244° |
| Local X | 10.754° | 0.411° |
| Local Y | 11.643° | 0.413° |

[CPU results](packing.txt) cover 15,487,300 instances in 5,559 Tamriel CGIDs from one existing cache. No records were skipped. 10,944,557 up vectors tilted more than 10°. Results are per instance, before any thinning, visibility, wind or animation.

[packing.cpp](packing.cpp) stores X and Y in signed 24-bit fixed point at 1/16 unit. The freed bytes hold the upper-hemisphere octahedral normal. The yaw byte stores twist about local up. The decoder reconstructs the shortest rotation from +Z to the normal, then applies the twist locally. The Z float and other metadata keep their space. The maximum measured XY displacement was 0.0442 units.

[Build](../) to run [gpu.cpp](gpu.cpp) and [tilt.hlsl](tilt.hlsl) on 65,536 synthetic orientations including endpoint and horizon cases. [WARP results](gpu.txt) use a separate reference rotation. Run `packing.exe CGID_DIRECTORY` to measure your own Tamriel cache.

**Prototype only.** The bytes are incompatible with existing SGRS files. Real use would need versioning, a fallback for invalid bases, inverted normals and out-of-range coordinates, and conservative mesh and cell bounds. The measured position range is constrained by signed 24-bit packing. Cards, clump normals, culling, shader cost and visible transitions still need testing.
