"""Build the measurements in a fresh directory, without starting Skyrim."""
import argparse
from pathlib import Path
import shutil
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("source", type=Path, help="SkyrimNanite 138e566 including third_party")
parser.add_argument("build", type=Path, help="Ninja Release build of SkyrimNanite")
parser.add_argument("prefix", type=Path, help="x64-windows-static-md dependency prefix")
parser.add_argument("scratch", type=Path, help="new directory for generated files")
parser.add_argument("--cs", type=Path, help="optional Community Shaders source root")
args = parser.parse_args()
src, build, prefix, scratch = (p.resolve() for p in (args.source, args.build, args.prefix, args.scratch))
here = Path(__file__).resolve().parent
scratch.mkdir()

flags = [
    "/nologo", "/std:c++latest", "/O2", "/EHsc", "/utf-8", "/MD", "/Zc:__cplusplus",
    "/DNOMINMAX", "/DWIN32_LEAN_AND_MEAN", "/DSPDLOG_COMPILED_LIB", "/DSPDLOG_FMT_EXTERNAL",
]
for folder in (src / "src", src / "third_party/nifly/include", src / "third_party/nifly/external",
               prefix / "include", here / "overlap"):
    flags.extend(["/I", folder])

libs = [build / name for name in (
    "SkyrimNanitePipelineLib.lib", "SkyrimNaniteWorldLib.lib", "SkyrimNaniteWorldCodecs.lib",
    "SkyrimNaniteCore.lib", "SkyrimNaniteFormat.lib", "third_party/nifly/src/nifly.lib",
    "third_party/meshoptimizer/meshoptimizer.lib",
)]
libs.extend(prefix / "lib" / name for name in ("DirectXTK.lib", "spdlog.lib", "fmt.lib"))
libs.extend(["d3d11.lib", "dxgi.lib", "d3dcompiler.lib", "dxguid.lib", "shell32.lib", "ole32.lib"])

def run(*cmd):
    subprocess.run([str(s) for s in cmd], cwd=scratch, check=True)

for filename in ("bruma/tower.cpp", "bruma/coverage.cpp", "foliage/atlas.cpp", "overlap/pair.cpp",
                 "slope/packing.cpp", "slope/gpu.cpp"):
    run("cl.exe", *flags, here / filename, "/Fe:" + Path(filename).stem + ".exe", "/link", *libs)

shutil.copyfile(here / "slope/tilt.hlsl", scratch / "tilt.hlsl")
run(scratch / "gpu.exe")
if args.cs:
    cs = args.cs.resolve()
    shader = scratch / "GrassCullingCS.hlsl"
    shutil.copytree(cs / "package/Shaders/Common", scratch / "Common")
    shutil.copyfile(cs / "features/Grass Optimizations/Shaders/GrassOptimizations/GrassCullingCS.hlsl", shader)
    run(scratch / "pair.exe", src / "src/viewer/Shaders/NaniteGrass.hlsl", shader)
