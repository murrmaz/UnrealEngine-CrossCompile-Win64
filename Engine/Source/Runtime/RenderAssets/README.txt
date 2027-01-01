RenderAssets
============

What belongs here
-----------------
Runtime data of the assets that game code and render code share, and that a cooked game needs:
textures and their streaming, materials, material instances, material functions and parameter
collections, render proxies, uniform expressions and preshaders, static mesh vertex and index
buffers, reference skeletons, skeletal mesh bone maps, skeletal mesh index, skin weight, cloth,
duplicated vertex, half edge and vertex attribute buffers, skin weight profiles and the render
command pipe that skeletal mesh rendering uses, morph target deltas and their packed buffers,
SpeedTree wind data, Nanite resource data, sparse volume textures and distance field data, and the
RHI pages of the font cache, which the Slate renderer and renderers without Slate share.

Keep each runtime class small: only what a cooked game loads, renders or calls. If neither a type
nor the code that refers to it is used in a cooked game, it doesn't belong here.

What does not belong here
-------------------------
- Editor, cook and build code. Material graph translation goes in MaterialBuild (the expression
  classes are still in Engine for now), cook and DDC builds go in RenderCooker, and editor UI
  goes in an editor module.
- Anything that needs Engine: actors, components, worlds, physics, UI. It stays in Engine.
- New features. Code only moves here from Engine, or from a renderer module that Engine games run
  (such as SlateRHIRenderer), and that module then uses it from here.
  Something new starts in the project that needs it.

Don't add dependencies on Engine, editor or Developer modules. The DerivedDataCache dependency
(editor builds only) and the DerivedDataCache, TargetPlatform and TextureFormat include paths in
RenderAssets.Build.cs are existing exceptions, not a pattern to follow.

Splitting a class with UPARTIAL
-------------------------------
The UCLASS lives here with its runtime members. Members that need a higher module go in a
UPARTIAL(UOwnerClass) struct in that module:
- Engine-only behaviour goes in F<Class>EngineData in Engine
  (see Engine/Public/Materials/MaterialEngineData.h).
- Editor-only data and build code go in F<Class>BuildData under WITH_EDITORONLY_DATA, in the
  module that builds the data (FTextureBuildData in RenderCooker). FMaterialBuildData is in
  Engine only because the material build still needs Engine types.
- Cook-only state goes in F<Class>CookData in RenderCooker (FMaterialInterfaceCookData).
- Work the class itself must start, such as PostLoad steps that read Engine types, goes through
  a typed host interface instead (Internal/Materials/IMaterialBuildHost.h), which the higher
  module implements and registers (Engine, RenderCooker).

Rules:
- The owner must be declared UCLASS(..., Partial), or derive from a class that is.
- Code of the owner class can't include or call a partial that lives in a higher module. Code in
  the partial's module reaches the partial with Object->GetPartial<F...>().
- The runtime calls a partial's PostInitProperties, PostLoad, BeginDestroy and
  GetLifetimeReplicatedProps. Any other owner virtual has to forward to the partial itself, which
  the owner can't do across modules, so that work goes through the host interface.
- A partial that overrides a partial of a base class can't declare UPROPERTYs. Put them in a
  separate F<Class>...Properties partial (see FMaterialEngineProperties).
- A UPROPERTY whose type comes from a module a game target doesn't build fails UHT for that
  target, even inside WITH_EDITORONLY_DATA. Put that field in a partial in the module that owns
  the type.
- Keep references typed. Don't swap a typed pointer for UObject* plus casts to get code in
  here. Move the type down, or use a partial in a module that can see it.

Code rules
----------
- Export with UE_API (#define UE_API RENDERASSETS_API after the includes, #undef at the end of
  the header), on member functions, statics and free functions. Never export a whole class or
  struct, and export only what another module calls.
- Read CVars directly. No by-name lookups. Watch the cost on hot paths.
- Code here needs tests in Tests/, which build into RenderAssetsTests
  (RunUBT RenderAssets Win64 Development -Mode=Test -Implicit) and run without Engine.
  Prefer a few wide scenario tests over many small ones.
