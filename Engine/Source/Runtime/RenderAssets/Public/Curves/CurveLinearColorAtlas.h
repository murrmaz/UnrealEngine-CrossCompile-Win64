// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Engine/Texture2D.h"
#include "CurveLinearColorAtlas.generated.h"

#define UE_API RENDERASSETS_API

class UCurveLinearColor;
class UCurveLinearColorAtlasEditorOnlyData;

/** A texture with one row per gradient curve, baked from the curves in the editor. Materials sample a row by its curve's position. */
UCLASS(MinimalAPI, ScriptPackage=Engine)
class UCurveLinearColorAtlas : public UTexture2D
{
	GENERATED_UCLASS_BODY()

#if WITH_EDITORONLY_DATA
	// The editor data partial lives in another module, so it gets no generated access; it bakes the texture and tells materials about it
	friend struct FCurveAtlasEditorData;

	virtual FGuid BuildLightingGuid() override;
	virtual void PostInitProperties() override;
	static void DeclareConstructClasses(TArray<FTopLevelAssetPath>& OutConstructClasses, const UClass* SpecificSubclass);
	virtual void Serialize(FArchive& Ar) override;

	UE_API bool GetEditorCurveIndex(const UCurveLinearColor* InCurve, int32& OutIndex) const;

	UFUNCTION(BlueprintCallable, Category = "Math|Curves")
	UE_API bool GetEditorCurvePosition(const UCurveLinearColor* InCurve, float& OutPosition) const;

	/** The curves baked into the atlas, one row each. They live in EditorOnlyData, so only editors load them; class defaults and archetypes have none. */
	UE_API TArray<TObjectPtr<UCurveLinearColor>>& GetGradientCurves();
	UE_API const TArray<TObjectPtr<UCurveLinearColor>>& GetGradientCurves() const;

	UPROPERTY(VisibleAnywhere, Instanced, Category = "Curves", meta = (ShowOnlyInnerProperties))
	TObjectPtr<UCurveLinearColorAtlasEditorOnlyData> EditorOnlyData;

private:
	// Loads the curves of atlases saved before they moved into EditorOnlyData; Serialize moves them there
	UPROPERTY()
	TArray<TObjectPtr<UCurveLinearColor>> GradientCurves_DEPRECATED;

public:
#endif

	//~ Begin UObject Interface.
	virtual void PreSave(FObjectPreSaveContext ObjectSaveContext) override;
	//~ End UObject Interface.

	/** Finds the curve's row: from the curves where they are loaded, otherwise by the curve's path name. */
	UE_API bool GetCurveIndex(UCurveLinearColor* InCurve, int32& Index);

	UFUNCTION(BlueprintCallable, Category = "Math|Curves")
	UE_API bool GetCurvePosition(UCurveLinearColor* InCurve, float& Position);

private:
	/** The path name of each row's curve, saved so cooked games find a curve's row without the atlas referencing the curves. */
	UPROPERTY()
	TArray<FName> CurvePathNames;
};

/**
 * The gradient curves of an atlas. Optional, so cooks with -editoroptional write it to the package's optional segment, which
 * cooked editors such as UEFN load and cooked games never do, so a game doesn't load the curves.
 */
UCLASS(Optional, Within=CurveLinearColorAtlas, MinimalAPI, ScriptPackage=Engine)
class UCurveLinearColorAtlasEditorOnlyData : public UObject
{
	GENERATED_BODY()

public:
	UPROPERTY(EditAnywhere, Category = "Curves")
	TArray<TObjectPtr<UCurveLinearColor>> GradientCurves;

	//~ Begin UObject Interface.
	virtual void Serialize(FArchive& Ar) override;
#if WITH_EDITOR
	/** Forwards to the atlas, which rebakes its texture when the curves change. */
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
#endif
	//~ End UObject Interface.
};

#undef UE_API
