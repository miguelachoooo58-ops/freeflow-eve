# Building Freeflow Combat

Produces one `FreeflowCombat.dll` for Skyrim SE 1.5.97 and Anniversary Edition 1.6/1.7.

## Requirements

- Visual Studio 2022 Build Tools with the C++ workload and the LLVM/clang-cl component (includes CMake, Ninja and vcpkg)
- Git (CMake uses it to fetch one of CommonLib's dependencies)
- A checkout of **CommonLibSSE-NG**: `https://github.com/alandtse/CommonLibSSE-NG`, commit
  `6ef06fb40fc475680f188469f83a162ac64b5039` (newer commits may need small changes), with its `openvr` submodule
  (`git submodule update --init`). By default the build looks for it next to this folder (`..\CommonLibSSE-NG`).

## Build

```bat
build.bat
```

(or `set COMMONLIB_DIR=C:\path\to\CommonLibSSE-NG` first.) This configures with vcpkg (dependencies in `vcpkg.json`, baseline in
`vcpkg-configuration.json`), builds CommonLibSSE-NG and the plugin into `build\`, and writes `build\FreeflowCombat.dll`. The
first build compiles all of CommonLib (1-2 GB of build files); later ones: `build.bat build`.

To install, replace `SKSE/Plugins/FreeflowCombat.dll` in the mod's folder.

## Notes

- `COMMONLIB_BUILD` can name a finished build folder with `CommonLibSSE/CommonLibSSE.lib` and `vcpkg_installed`. Then only the plugin
  is compiled.
- `TPC_BUILD_DIR` puts the build folder elsewhere.
- Build paths are stripped from the binary (`-ffile-prefix-map`), for the plugin and CommonLib. VR is not supported.
