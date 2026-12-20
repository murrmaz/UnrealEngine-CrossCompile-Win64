// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	UCurveLinearColorAtlas.cpp
=============================================================================*/

#include "Curves/CurveLinearColorAtlas.h"
#include "Curves/CurveLinearColor.h"
#include "UObject/ObjectEditorOptionalSupport.h"
#include "UObject/ObjectSaveContext.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(CurveLinearColorAtlas)


UCurveLinearColorAtlas::UCurveLinearColorAtlas(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Filter = TextureFilter::TF_Bilinear;
	SRGB = false;
	AddressX = TA_Clamp;
	AddressY = TA_Clamp;
	CompressionSettings = TC_HDR;
}

#if WITH_EDITORONLY_DATA
FGuid UCurveLinearColorAtlas::BuildLightingGuid()
{
	return BuildLightingGuidFromHash();
}

void UCurveLinearColorAtlas::PostInitProperties()
{
	Super::PostInitProperties();

	if (!HasAnyFlags(RF_ClassDefaultObject | RF_ArchetypeObject))
	{
		// A load reuses this object for the saved one of the same name
		EditorOnlyData = UE::EditorOptional::CreateEditorOptionalObject<UCurveLinearColorAtlasEditorOnlyData>(this);
	}
}

void UCurveLinearColorAtlas::DeclareConstructClasses(TArray<FTopLevelAssetPath>& OutConstructClasses, const UClass* SpecificSubclass)
{
	Super::DeclareConstructClasses(OutConstructClasses, SpecificSubclass);
	OutConstructClasses.Add(FTopLevelAssetPath(UCurveLinearColorAtlasEditorOnlyData::StaticClass()));
}

void UCurveLinearColorAtlas::Serialize(FArchive& Ar)
{
	Super::Serialize(Ar);

	if (Ar.IsLoading() && !GradientCurves_DEPRECATED.IsEmpty() && EditorOnlyData)
	{
		EditorOnlyData->GradientCurves = MoveTemp(GradientCurves_DEPRECATED);
		GradientCurves_DEPRECATED.Reset();
	}
}

TArray<TObjectPtr<UCurveLinearColor>>& UCurveLinearColorAtlas::GetGradientCurves()
{
	check(EditorOnlyData);
	return EditorOnlyData->GradientCurves;
}

const TArray<TObjectPtr<UCurveLinearColor>>& UCurveLinearColorAtlas::GetGradientCurves() const
{
	static const TArray<TObjectPtr<UCurveLinearColor>> NoCurves;
	return EditorOnlyData ? EditorOnlyData->GradientCurves : NoCurves;
}

bool UCurveLinearColorAtlas::GetEditorCurveIndex(const UCurveLinearColor* InCurve, int32& OutIndex) const
{
	OutIndex = GetGradientCurves().IndexOfByKey(InCurve);
	return OutIndex != INDEX_NONE;
}

bool UCurveLinearColorAtlas::GetEditorCurvePosition(const UCurveLinearColor* InCurve, float& OutPosition) const
{
	int32 Index = INDEX_NONE;
	const bool bFound = GetEditorCurveIndex(InCurve, Index);
	OutPosition = bFound ? (float)Index : 0.0f;
	return bFound;
}
#endif // WITH_EDITORONLY_DATA

void UCurveLinearColorAtlas::PreSave(FObjectPreSaveContext ObjectSaveContext)
{
	Super::PreSave(ObjectSaveContext);

#if WITH_EDITORONLY_DATA
	CurvePathNames.Reset(GetGradientCurves().Num());
	for (const UCurveLinearColor* Curve : GetGradientCurves())
	{
		CurvePathNames.Add(Curve ? FName(*Curve->GetPathName()) : NAME_None);
	}
#endif
}

bool UCurveLinearColorAtlas::GetCurveIndex(UCurveLinearColor* InCurve, int32& Index)
{
#if WITH_EDITORONLY_DATA
	if (!GetGradientCurves().IsEmpty())
	{
		return GetEditorCurveIndex(InCurve, Index);
	}
#endif

	// FNAME_Find gives None for a path no atlas saved, and None also marks empty rows
	const FName PathName = InCurve ? FName(*InCurve->GetPathName(), FNAME_Find) : NAME_None;
	Index = PathName.IsNone() ? INDEX_NONE : CurvePathNames.IndexOfByKey(PathName);
	return Index != INDEX_NONE;
}

bool UCurveLinearColorAtlas::GetCurvePosition(UCurveLinearColor* InCurve, float& Position)
{
	int32 Index = INDEX_NONE;
	const bool bFound = GetCurveIndex(InCurve, Index);
	Position = bFound ? (float)Index : 0.0f;
	return bFound;
}

void UCurveLinearColorAtlasEditorOnlyData::Serialize(FArchive& Ar)
{
	Super::Serialize(Ar);

#if WITH_EDITORONLY_DATA
	// Cooks for targets without editor-only data don't write the atlas's pointer to this object, and a load names it
	// after the saved object, so point the atlas here
	if (Ar.IsLoading() && !IsTemplate())
	{
		GetOuterUCurveLinearColorAtlas()->EditorOnlyData = this;
	}
#endif
}

#if WITH_EDITOR
void UCurveLinearColorAtlasEditorOnlyData::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	GetOuterUCurveLinearColorAtlas()->PostEditChangeProperty(PropertyChangedEvent);
}
#endif

