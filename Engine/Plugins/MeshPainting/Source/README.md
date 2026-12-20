# MeshPainting plugin layout

Four editor modules. Put new code in the lowest module that can hold it.

| Module | Holds | Must not depend on |
|---|---|---|
| MeshPaintingCore | Headless paint data and painting: component adapters, strokes and backends, vertex color, mesh paint texture and world channel data operations, Python scripting. No UI. | Toolset, EditorMode, Slate |
| MeshPaintingGpu | The GPU texture paint backend and its preview, registered with Core. | Toolset, EditorMode |
| MeshPaintingToolset | Interactive tools: stroke tools, tool properties, the selection the tools paint. | EditorMode |
| MeshPaintEditorMode | The editor mode, its toolkit and commands, dialogs and viewport settings. | |

## Headers

- New headers go in `Internal/` (visible to Engine modules only), or in `Private/` when only their module uses them.
- Existing `Public/` headers stay public for source compatibility. A public header includes only public headers.
- Never name a file `MeshPaintHelpers*` or `TMeshPaintOctree*`. Engine/Source/Editor/MeshPaint has headers with those names.

## Where things live

| Topic | File |
|---|---|
| Vertex colors of components and meshes | MeshPaintingCore/Internal/MeshPaintVertexColors.h |
| Copy, paste, propagation to the mesh asset, the clipboard | MeshPaintingCore/Internal/MeshPaintVertexColorTransfer.h |
| Vertex colors imported from a texture | MeshPaintingCore/Internal/MeshPaintVertexColorImport.h |
| Mesh paint textures of components | MeshPaintingCore/Internal/MeshPaintTextureData.h |
| LOD, UV and vertex queries | MeshPaintingCore/Internal/MeshPaintMeshQueries.h |
| Strokes, traces, samples | MeshPaintingCore/Internal/MeshPaintCore.h |
| Per component paint geometry | MeshPaintingCore/Public/IMeshPaintComponentAdapter.h and the adapters |
| The selection the tools paint, its adapters and forced LODs | MeshPaintingToolset/Internal/MeshPaintSelection.h (the mode owns it, tools find it in the context object store) |

## Compatibility subsystems

`UMeshPaintingSubsystem` (MeshPaintHelpers.h), `UMeshPaintModeSubsystem` (MeshPaintModeHelpers.h) and
`FMeshPaintComponentAdapterFactory` (MeshPaintAdapterFactory.h) are deprecated in 6.0 and kept for backwards
compatibility only. Each subsystem member forwards to the files above, the selection members to the open mode's
selection. Don't add to them and don't call them from the plugin. Adapter factories register through
MeshPaintingCore/Public/MeshPaintComponentAdapterFactory.h.

## Next: ISM per-instance painting

Per instance targets belong in the selection (MeshPaintSelection.h, a target becomes a component and an instance) and
in the adapters, which give each instance its paint geometry.
