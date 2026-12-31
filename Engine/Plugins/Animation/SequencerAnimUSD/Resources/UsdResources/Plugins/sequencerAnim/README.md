# sequencerAnim USD schemas

- `resources/sequencerAnim/schema.usda` is the source of the codeless API schemas.
- `resources/generatedSchema.usda` and the `Types` in `resources/plugInfo.json` are generated from it by usdGenSchema. Don't edit them by hand: change `schema.usda` and regenerate.
- `../plugInfo.json` includes `*/resources/`, so the module registers the whole `Resources/UsdResources/Plugins` folder.

## Conventions

- Schema identifiers start with `SequencerAnim`. Each class sets `customData.className` without the prefix, so the generated type names equal the identifiers (no `alias` entries).
- Properties are in the `sequencerAnim:` namespace.
- `SequencerAnimTargetAPI` is multiple-apply, with the instance names `child` and `parent`; its properties become `sequencerAnim:child:*` and `sequencerAnim:parent:*`.
- Attributes whose type depends on the data (control channels, baked control values) aren't declared here; the validators check them.

## Regenerating

The engine's bundled USD can't run in a standalone Python, so use pip's `usd-core` at the engine's USD version (26.03 today) plus `jinja2`, in a throwaway venv:

```
py -3.9 -m venv %TEMP%\sequencer_anim_usd\venv
%TEMP%\sequencer_anim_usd\venv\Scripts\python -m pip install usd-core==26.3 jinja2
```

`usd-core` doesn't ship the base `usd/schema.usda` that `schema.usda` sublayers, so copy the engine's:

```
mkdir %TEMP%\sequencer_anim_usd\venv\Lib\site-packages\pxr\pluginfo\usd\resources\usd
copy Engine\Plugins\Runtime\USDCore\Resources\UsdResources\Win64\X64\plugins\usd\resources\usd\schema.usda %TEMP%\sequencer_anim_usd\venv\Lib\site-packages\pxr\pluginfo\usd\resources\usd\
```

Then, from the workspace root:

```
set R=Engine\Plugins\Animation\SequencerAnimUSD\Resources\UsdResources\Plugins\sequencerAnim\resources
set T=Engine\Plugins\Runtime\USDCore\Resources\UsdResources\Win64\X64\plugins\usd\resources\codegenTemplates
%TEMP%\sequencer_anim_usd\venv\Scripts\python %TEMP%\sequencer_anim_usd\venv\Lib\site-packages\pxr\Usd\usdGenSchema.py %R%\sequencerAnim\schema.usda %R% -t %T%
```

- It rewrites `generatedSchema.usda` and the `Types` of `plugInfo.json`; the plugin entry (`Name`, `Type`, paths) is kept.
- Warnings about a missing `__init__.py`, `CMakeLists.txt` and `module.cpp` are expected for codeless schemas.
- Check out `generatedSchema.usda` and `plugInfo.json` before regenerating.
- Delete the `#` comment lines usdGenSchema writes at the top of `plugInfo.json`: SubmitTool's JSON Validator requires strict JSON.

## Registration timing

USD builds its schema registry once, on first use, and doesn't pick up schema plugins registered after that (checked with USD 26.03). The editor module registers this folder in `StartupModule`, before any stage opens.

On Windows, USD exports no member of `TfSingleton<UsdSchemaRegistry>`, so a module can't ask whether the registry exists without creating it. Don't call `UsdSchemaRegistry::GetInstance()` at startup: building the registry early hides the schemas of every plugin that registers later.
