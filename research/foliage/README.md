# Nature of the Wild Lands 3.14 leaf masks

I tested 97 diffuse sheets with 106 distinct sheet and alpha-cutoff combinations, drawn from 722 foliage material uses. This isolated bake uses [the production atlas builder](https://github.com/theosw/SkyrimNanite/blob/138e566872c762fb2740118903ed395a3e9c7f2f/src/pipeline/DistantTextureAtlas.cpp#L1909) on WARP with BC3. All 97 sheets resolved at both sizes, with alpha preservation on 97 and weighted source mips on 53. No competition for atlas slots was simulated.

| Sample | Passing area / original | Original passing positions retained | Intersection / union |
|---|---:|---:|---:|
| Balanced 256 | 1.304 | 95.3% | 0.686 |
| High 512 | 1.131 | 97.1% | 0.828 |
| Balanced at 64 | 1.709 | 84.0% | 0.449 |
| High at 64 | 1.700 | 82.8% | 0.449 |

[Per-pair measurements](masks.csv) use numeric sheet IDs. Each column reports the median over pairs. The probe thresholds the original top-level alpha and the decoded BC3 alpha at corresponding UV positions using point samples. For each pair, intersection / union is the fraction of all positions passing either test that pass both. No top-level sample lost net passing area. Small shapes can merge even as total area grows. This can be an intentional trade-off for distance.

[Build](../) and run [atlas.exe](atlas.cpp) in a scratch directory with `leaf-input.tsv`. Use one tab-separated row per material use, no header, with a DDS path starting at `textures`, cutoff byte and loose asset root. Use resolved winners in a single root to avoid conflicts. Output columns in `leaf-results.tsv` are path, cutoff, source width, height, preset, mip size, original passing fraction, baked passing fraction and intersection fraction. The CSV keeps just the highest and 64-pixel levels.

A separate Tamriel scan using placeholder masters matched all 14,736 eligible references to bases defined or overridden by the forest plugin, with positions and without deleted or initially disabled flags. That excludes much of a full load order. The mask data says nothing about submitted tree counts.

To separate texture and geometry effects, lock the camera and compare full geometry with the atlas against full geometry with source DDS. [Photo controls](https://github.com/theosw/SkyrimNanite/blob/138e566872c762fb2740118903ed395a3e9c7f2f/src/skse/PhotoControls.cpp#L241) require GeometryPoolMB=0 and DistantRenderScale=1 at load. Use only a disposable setup with enough memory. Wait for source loading and check for atlas fallbacks. Count landmarks separately.
