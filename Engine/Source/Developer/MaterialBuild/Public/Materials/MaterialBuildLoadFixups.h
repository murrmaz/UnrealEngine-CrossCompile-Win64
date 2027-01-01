// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "CoreMinimal.h"
#include "Templates/Function.h"
#include "UObject/ObjectPtr.h"

#if WITH_EDITOR

class UMaterial;
class UMaterialEditorOnlyData;
class UMaterialExpression;
struct FExpressionInput;
struct FPackageFileVersion;

#define UE_API MATERIALBUILD_API

/**
 * Migrations of old material content that need only classes MaterialBuild has. The default build host runs them, and so does
 * the Engine host, so that a material loads the same way with and without Engine.
 */
namespace UE::MaterialBuild
{
	/**
	 * Remaps the output index stored in Input when it comes from a Break Material Attributes node, for the pin order of the
	 * versions the content was saved with. TODO - This can be removed whenever VER_UE4_MATERIAL_ATTRIBUTES_REORDERING is no longer relevant.
	 */
	UE_API void ReorderMaterialAttributeInput(FExpressionInput* Input, const FPackageFileVersion& UEVer, int32 RenderObjVer, int32 UE5MainVer);

	/** Applies ReorderMaterialAttributeInput to the legacy and current root inputs of Material, for the versions it was saved with. */
	UE_API void ReorderMaterialAttributeInputs(UMaterial& Material);

	/** The same for the given versions. */
	UE_API void ReorderMaterialAttributeInputs(UMaterial& Material, const FPackageFileVersion& UEVer, int32 RenderObjVer, int32 UE5MainVer);

	/** Connects the SM6 input of the feature level switches among InExpressions that only connect SM5. Returns whether any changed. */
	UE_API bool FixFeatureLevelNodesForSM6(TConstArrayView<TObjectPtr<UMaterialExpression>> InExpressions);

	/**
	 * Whether the refraction input of EditorOnly is connected: an expression, or a constant other than the default of 1. Or,
	 * when its material attributes input is connected, whether a Make Material Attributes node among the expressions that
	 * ForEachExpression visits connects refraction. The visit can be over conservative: it does not check that the node is connected.
	 */
	UE_API bool IsRefractionPinPluggedIn(const UMaterialEditorOnlyData& EditorOnly, TFunctionRef<void(TFunctionRef<bool(UMaterialExpression*)>)> ForEachExpression);
}

#undef UE_API

#endif // WITH_EDITOR
