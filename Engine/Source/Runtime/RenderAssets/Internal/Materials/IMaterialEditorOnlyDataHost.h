// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Templates/SharedPointer.h"
#include "UObject/ObjectPtr.h"
#include "UObject/TopLevelAssetPath.h"

#define UE_API RENDERASSETS_API

#if WITH_EDITORONLY_DATA

class UClass;
class UMaterial;
class UMaterialEditorOnlyData;
class UMaterialExpression;
class UMaterialExpressionCustomOutput;
class UMaterialFunction;
class UMaterialFunctionEditorOnlyData;
class UMaterialFunctionInterface;
class UMaterialFunctionInterfaceEditorOnlyData;
class UMaterialInstance;
class UMaterialInstanceEditorOnlyData;
class UMaterialInterface;
class UMaterialInterfaceEditorOnlyData;
class UObject;
struct FMaterialCachedExpressionEditorOnlyData;
struct FStaticParameterSetEditorOnlyData;

namespace UE::Materials
{

/**
 * The editor-only data objects of materials, instances and functions. Their classes, and the owner pointers to them, live in
 * MaterialBuild partials, which create the objects in PostInitProperties. This host gives RenderAssets what its UObject overrides
 * that have no partial counterpart (Rename, Modify, Serialize, PostLoad, DeclareConstructClasses) and its runtime functions need.
 * MaterialBuild registers this host when it loads, in targets with WITH_EDITOR, where those classes exist. Without it, materials
 * and functions have no editor-only data: the getters return null and functions have no expressions.
 */
class IMaterialEditorOnlyDataHost
{
public:
	// The class of the editor-only data object an owner creates, for the owner classes' static DeclareConstructClasses.
	virtual const UClass* GetEditorOnlyDataClass(const UMaterialInterface& Owner) = 0;
	virtual const UClass* GetEditorOnlyDataClass(const UMaterialFunctionInterface& Owner) = 0;

	// The editor-only data object of an owner, for the object operations (rename, modify, find) that RenderAssets does on it.
	virtual UObject* GetEditorOnlyDataObject(const UMaterialInterface& Owner) = 0;
	virtual UObject* GetEditorOnlyDataObject(const UMaterialFunctionInterface& Owner) = 0;
	// Points a function at the right object when PostLoad finds one saved under a wrong name.
	virtual void SetEditorOnlyDataObject(UMaterialFunctionInterface& Owner, UObject* EditorOnlyData) = 0;

	// The same objects, typed for the owners' GetEditorOnlyData().
	virtual UMaterialInterfaceEditorOnlyData* GetMaterialInterfaceEditorOnlyData(const UMaterialInterface& Owner) = 0;
	virtual UMaterialInstanceEditorOnlyData* GetMaterialInstanceEditorOnlyData(const UMaterialInstance& Owner) = 0;
	virtual UMaterialEditorOnlyData* GetMaterialEditorOnlyData(const UMaterial& Owner) = 0;
	virtual UMaterialFunctionInterfaceEditorOnlyData* GetMaterialFunctionInterfaceEditorOnlyData(const UMaterialFunctionInterface& Owner) = 0;
	virtual UMaterialFunctionEditorOnlyData* GetMaterialFunctionEditorOnlyData(const UMaterialFunction& Owner) = 0;

	// Members of the editor-only data that RenderAssets reads and writes.
	virtual FStaticParameterSetEditorOnlyData* GetMaterialInstanceStaticParameters(const UMaterialInstance& Owner) = 0;
	virtual void SetCachedExpressionData(UMaterialInterface& Owner, const TSharedPtr<FMaterialCachedExpressionEditorOnlyData>& CachedExpressionData) = 0;
	virtual TConstArrayView<TObjectPtr<UMaterialExpression>> GetMaterialFunctionExpressions(const UMaterialFunctionEditorOnlyData& EditorOnlyData) = 0;
	// Adds the custom output expressions of the material's own graph. They are not connected to it, so translation must be given them.
	virtual void GatherCustomOutputExpressions(const UMaterial& Owner, TArray<UMaterialExpressionCustomOutput*>& OutCustomOutputs) = 0;

protected:
	~IMaterialEditorOnlyDataHost() = default;
};

UE_API void SetMaterialEditorOnlyDataHost(IMaterialEditorOnlyDataHost* Host);
UE_API IMaterialEditorOnlyDataHost& GetMaterialEditorOnlyDataHost();

// The name of the editor-only data object of the material, instance or function named OwnerName. Saved packages refer to the
// object by this name.
UE_API FString GetEditorOnlyDataName(const TCHAR* OwnerName);

} // namespace UE::Materials

#endif // WITH_EDITORONLY_DATA

#undef UE_API
