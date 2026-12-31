# The southern BSHeartland skyline

Bruma 2.0.1 ships three [object tiles](tiles.csv) with matching tall geometry in cell (24,28). The highest point is near (99536.1, 115951, 1994.55). Each tile has 1,161 vertices above Z −9000 **in that cell**. The structure lines up with the reported missing capital. The mesh itself does not identify it by name.

- [tower.cpp](tower.cpp) reads the three tiles through BsaReader and nifly. After [building](../), run `tower.exe PATH_TO_BSHEARTLAND_BSA`.
- [coverage.cpp](coverage.cpp) calls ScanWorldspace. Run `coverage.exe WORLD_ID_HEX PLUGIN_1 PLUGIN_2 ...` in load order. Use the resolved ID for local form 0A764B. The test used 060A764B with five stock master slots represented by header-only stubs, BSAssets.esm, BSHeartland.esm and a Nature of the Wild Lands tree replacement plugin.
- The targeted scan returned 17,583 placements, southernmost row 34, zero inside each entire tile footprint. Separately, the 58,101 positioned BSHeartland references read from the world in the master also stopped at row 34. Other load orders can add placements.

[Native object suppression](https://github.com/theosw/SkyrimNanite/blob/138e566872c762fb2740118903ed395a3e9c7f2f/src/skse/SkyrimHookLayer.cpp#L4053) can remove geometry with no equivalent in the scanned set. [DynDOLOD documents missing source data](https://dyndolod.info/Mods/Beyond-Skyrim-Bruma). The non-season 2.0.0 main file of [143795](https://www.nexusmods.com/skyrimspecialedition/mods/143795) matched 89 original BSA members byte for byte. It does not include these three tiles. Check the original native view first.

The existing `[Cache] ExcludeWorlds=BSHeartland` workaround keeps the world native on the automatic build path. Check for prebuilt caches separately. If a finer fallback is practical, these three footprints provide a test across levels 4, 8 and 16. Zero placements alone cannot establish that drawing another tile is safe at transitions. Mixed tiles and duplicate silhouettes need separate checks.
