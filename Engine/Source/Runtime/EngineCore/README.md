# EngineCore

Low-level engine features that both rendering and other code need. EngineCore sits above Core and
CoreUObject, so UCLASS and USTRUCT are allowed, and below RenderAssets, RenderScene, Renderer and
Engine.

## What belongs here
- Scalability settings, device profiles and their matching. A device profile holds only its own
  settings (cvars, matching rules). Other systems that keep settings in a profile's
  `[<Name> DeviceProfile]` section own objects that read that section, and follow
  `UDeviceProfile::OnConfigLoaded`: texture LOD groups are RenderAssets' `UTextureLODSettings`.
- Per-quality-level properties (`PerQualityLevelProperties.h`), which keep their /Script/Engine
  paths the same way.
- Cached config reads for cooks (`Misc/CachedConfigReads.h`).
- World size defines.
- The graph pin direction (`EdGraph/EdGraphPinDirection.h`), which Engine's graph pins and MaterialBuild's
  saved composite expressions share. The rest of the graph types stay in Engine.

## What does not belong here
- Anything that needs RenderAssets, Engine, editor or Developer modules, including texture types:
  texture LOD settings and texture enums stay in RenderAssets.
- Rendering code: shaders, passes and proxies go in RenderCore, RenderScene or Renderer.
- Asset types: they go in RenderAssets.
- The runtime loop and the wiring that updates game, render and IO each frame, and code that reads
  the RHI or the renderer: they go in EngineRuntime (see its README.md), which passes what
  EngineCore needs down to it. The global shader cache loader is there, and so is the synthetic
  benchmark run (`Scalability::BenchmarkQualityLevels`); EngineCore keeps the mapping from perf
  indices to quality levels (`ComputeQualityLevelsFromPerfIndex`).
- Editor UI.

Dependencies: Core and CoreUObject (public). EngineCore sits below RHI and RenderCore: it links
neither, and RHI is a public include path only for the `EShaderPlatform` type (`RHIShaderPlatform.h`).
Anything that needs more goes into EngineRuntime and is passed in. RenderAssets depends on
EngineCore, never the other way round. The TargetPlatform include path is an existing exception, not
a pattern to follow.

## Where does my code go?
| Code | Module |
|---|---|
| A low-level feature that rendering and other code both use | EngineCore |
| Runtime data of an asset that a cooked game needs | RenderAssets |
| A render pass or a shader | RenderCore or Renderer |
| Loop and update wiring for game, render and IO | EngineRuntime |
| A loop scheduler with no engine knowledge | MainLoop |
| Cook, build or DDC code | RenderCooker or MaterialBuild |
| Actors, worlds, physics, UI | Engine |

## Code rules
- Export with UE_API (`#define UE_API ENGINECORE_API` after the includes, `#undef` at the end of
  the header), on member functions, statics and free functions. Never export a whole class or
  struct, and export only what another module calls.
- Code here needs tests in Tests/, which build into EngineCoreTests
  (`RunUBT EngineCore Win64 Development -Mode=Test`) and run without Engine: Tests/EngineCoreTestSetup.cpp
  starts Core and CoreUObject through MainLoop. That target builds
  without WITH_EDITOR, so editor-only code such as the cached config reads keeps automation tests.
- A reflected type moved here from another module keeps its old /Script path with ScriptPackage,
  so saved assets and config sections still find it.
