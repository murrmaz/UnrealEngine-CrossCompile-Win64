# Unreal Build Accelerator

Unreal Build Accelerator (UBA). In the engine this folder is `Engine/Source/Programs/UnrealBuildAccelerator`. The same folder is also a foreign Unreal Engine project, `Uba.uproject`, that builds against an engine source checkout. UnrealBuildTool (UBT) builds the targets in `Source/`.

## Requirements

- An Unreal Engine source checkout. Outside an engine, set `UBA_ENGINE_ROOT` to the directory that contains `Engine/`.
- The toolchain UBT needs for the target platform: Visual Studio 2022 or later on Windows, Xcode on Mac, the Unreal Linux toolchain for Linux.

## Building

The scripts find the engine that contains this folder. Inside an engine they use that engine, binaries go to `Engine/Binaries/<Platform>/UnrealBuildAccelerator/`, and the Deploy scripts reconcile them in Perforce. Outside an engine they use `UBA_ENGINE_ROOT` and `-Project=Uba.uproject`, and binaries go to `Binaries/<Platform>/UnrealBuildAccelerator/` in this folder. On Windows the binaries are in an `x64` or `arm64` subfolder.

Windows, all shipped targets for x64 and arm64. The `set` line is necessary only outside an engine:

```bat
set UBA_ENGINE_ROOT=D:\devel\fn
Deploy-Windows.bat [Shipping|Development|Debug]
```

Linux, from Linux with `Deploy-Linux.sh` or cross-compiled from Windows with `Deploy-Linux.bat`. Both take the same configuration argument.

A single target on any platform, inside an engine from the engine checkout root:

```sh
Engine/Build/BatchFiles/RunUBT.sh UbaCli Mac Development
```

Outside an engine, from this folder:

```sh
"$UBA_ENGINE_ROOT/Engine/Build/BatchFiles/RunUBT.sh" -Project="$PWD/Uba.uproject" UbaCli Mac Development -NoVFS
```

Inside an engine, UBT builds the targets against `Uba.uproject` with or without `-Project`. The target rules then write the binaries to `Engine/Binaries`. Intermediate files and receipts go to `Intermediate/` and `Binaries/` in this folder.

Outside an engine on Mac, pass `-NoVFS`. With the virtual file system the UBA local executor cannot find the response files UBT writes for the project.

Targets: UbaAgent, UbaCli, UbaDetours, UbaHost, UbaCacheService, UbaVisualizer, UbaObjTool, UbaNinja, UbaTest, UbaTestApp, UbaCommon, UbaCore, UbaCoordinatorHorde.

`Build-StaticAnalysis.bat` runs the Clang static analyzer with EpicClang over the Windows targets. `Build-StaticAnalysis2.bat` runs the MSVC analyzer without PCHs or unity files. `Build-StaticAnalysis.sh` runs the Clang static analyzer over the targets of the Mac or Linux host.

## Tests

`UbaTest` in the binaries folder runs all tests. A filter can be passed as the first argument.

## Components not built by UBT

- `Source/Wine`: `UbaWine.dll.so` and `UbaWineServerAffinity.so` for running under Wine. Build with `Source/Wine/Build.sh` and `Source/Wine/BuildWineServerAffinity.sh`, see `Source/Wine/Readme.txt`.
- `DetoursStatic`: `UbaStaticStub.bin`, injected into statically linked Linux binaries. The UBA binary build runs `DetoursStatic/Build.sh` and delivers it with the other UBA Linux binaries. Run the script yourself to test a change locally, see `DetoursStatic/Readme.txt`.
