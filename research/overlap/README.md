# Grass beyond the attached grid

[Build](../) with `--cs`, or compile [pair.cpp](pair.cpp) as shown at the top of the file. Put the unmodified `GrassCullingCS.hlsl` next to a copy of CS's `Common` directory. The probe dispatches CS `CullGrassV3` and Nanite `CSGrassCull` separately on WARP and reads back the indirect instance counts.

With [NGIO extension](https://github.com/DwemerEngineer/No-Grass-In-Objects-NG/blob/1793552e957583671db284b5d45ee73b37317fe1/src/DistantGrass.cpp#L153), mode 0, distance 40000, fade 0 and uGrids 5, native placement can extend to radius 10. Only the inner 5×5 cells are attached. [Nanite's limit](https://github.com/theosw/SkyrimNanite/blob/138e566872c762fb2740118903ed395a3e9c7f2f/src/viewer/Shaders/NaniteGrass.hlsl#L221) depends on the cell mask. This probe controls that mask directly. It tests a synthetic root, a permissive frustum and no occlusion, cards or history.

| Synthetic condition | CS | Nanite |
|---|---|---|
| Outside the mask at 16384, 18432, 19968 or 24576. CS distance 40000, weight 1, Nanite High 47000 / 20000 | Accept | Accept, even with manual limit 40000 |
| Marked at 8192 or 10240, CS 40000 and strict automatic handoff | Accept | Reject |
| Marked at the same two distances, CS 6000, native start 999999, strict handoff | Reject | Reject |
| Marked there, CS 40000 and manual Nanite limit 4096 | Accept | Accept |

[Counts](counts.txt) match for both CS revisions. `CS1` and `CS2` mean weights 1 and 2. `control` is a frustum rejection. The later rows test both instrumented and uninstrumented cullers. The longer marked distances are synthetic controls outside normal attached-grid reach. The first block and the manual-limit rows use different constant-buffer paths.

To establish visible duplication, trace one cached root by world, cell, mesh and position through both draw lists in the same settled frame. Repeat with Nanite grass disabled and after a separate restart in NGIO mode 1. A useful integration signal would distinguish cells with ready native grass from empty or pending ones.
