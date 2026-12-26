// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "UObject/UObjectAnnotation.h"

class ITargetPlatform;
class UStaticMesh;

namespace UE::StaticMesh::Private
{

#if WITH_EDITORONLY_DATA
/**
 * The static meshes loaded from a package that predates the removal of zero triangle sections. UStaticMesh::Serialize
 * marks them; the post load reads the mark to fix up their materials.
 */
extern RENDERASSETS_API FUObjectAnnotationSparseBool GStaticMeshesThatNeedMaterialFixup;
#endif

#if WITH_EDITOR
/** Returns whether the cooked data of this mesh for this platform omits the Nanite fallback mesh. */
RENDERASSETS_API bool ShouldStripNaniteFallbackMesh(const ITargetPlatform* TargetPlatform, const UStaticMesh* StaticMesh);
#endif

} // namespace UE::StaticMesh::Private
