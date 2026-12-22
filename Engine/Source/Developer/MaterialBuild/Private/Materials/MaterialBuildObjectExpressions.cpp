// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The object and primitive expression classes the cooker of a game without Engine loads. Their legacy translation is in Engine, in
// overrides of FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionBounds.h"
#include "Materials/MaterialExpressionObjectBounds.h"
#include "Materials/MaterialExpressionObjectLocalBounds.h"
#include "Materials/MaterialExpressionObjectOrientation.h"
#include "Materials/MaterialExpressionObjectRadius.h"
#include "Materials/MaterialExpressionPerInstanceCustomData.h"
#include "Materials/MaterialExpressionPerInstanceFadeAmount.h"
#include "Materials/MaterialExpressionPerInstanceRandom.h"
#include "Materials/MaterialExpressionPreSkinnedLocalBounds.h"
#include "Materials/MaterialExpressionPreSkinnedNormal.h"
#include "Materials/MaterialExpressionPreSkinnedPosition.h"
#include "Materials/MaterialExpressionPrimitiveData.h"

#if WITH_EDITOR
#include "MaterialCachedData.h"
#include "Materials/IMaterialCachedExpressionAnalysis.h"
#include "Materials/Translation/MaterialBuiltins.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "MIR/MIREmitter.h"

#define LOCTEXT_NAMESPACE "MaterialExpression"

using MIR::FValueRef;

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPrimitiveData
///////////////////////////////////////////////////////////////////////////////

TArray<FString> UMaterialExpressionPrimitiveData::GetPrimitiveProperties() const
{
	TArray<FString> Options;
	Options.Reserve(ExternalCodeIdentifiers.Num());
	for (FName const& Identifier : ExternalCodeIdentifiers)
	{
		Options.Add(Identifier.ToString());
	}
	return Options;
}

void UMaterialExpressionPrimitiveData::PostInitProperties()
{
	Super::PostInitProperties();

	// Default to the first available identifier when none is set (e.g. freshly placed node).
	// For loaded assets SelectedPrimitiveProperty is deserialized after this, so this only applies to new instances.
	if (SelectedPrimitiveProperty.IsNone() && ExternalCodeIdentifiers.Num() > 0)
	{
		SelectedPrimitiveProperty = ExternalCodeIdentifiers[0];
	}
}

void UMaterialExpressionPrimitiveData::Build(FMaterialEmitter& Em)
{
	const int32 IdentifierIndex = ExternalCodeIdentifiers.IndexOfByKey(SelectedPrimitiveProperty);
	if (IdentifierIndex == INDEX_NONE)
	{
		UE_MIR_ERROR(Em, TEXT("PrimitiveData: identifier '%s' not found in BaseMaterialExpressions.ini"), *SelectedPrimitiveProperty.ToString());
	}
	Em.OutputsWithComponentMask(Em.Builtin(SelectedPrimitiveProperty));
}

void UMaterialExpressionPrimitiveData::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(SelectedPrimitiveProperty.IsNone() ? TEXT("Primitive Data") : SelectedPrimitiveProperty.ToString());
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionObjectRadius
///////////////////////////////////////////////////////////////////////////////

void UMaterialExpressionObjectRadius::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Object Radius"));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionObjectBounds
///////////////////////////////////////////////////////////////////////////////

void UMaterialExpressionObjectBounds::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Object Bounds"));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionObjectLocalBounds
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionObjectLocalBounds::UMaterialExpressionObjectLocalBounds(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Half Extents"), 1, 1, 1, 1, 0));
	OutputToolTips.Add("Half the extent (width, depth and height) of the object bounding box. In local space.");
	Outputs.Add(FExpressionOutput(TEXT("Extents"), 1, 1, 1, 1, 0));
	OutputToolTips.Add("Full extent (width, depth and height) of the object bounding box. Same as 2x Half Extents. In local space.");
	Outputs.Add(FExpressionOutput(TEXT("Min"), 1, 1, 1, 1, 0));
	OutputToolTips.Add("Minimum 3D point of the object bounding box. In local space.");
	Outputs.Add(FExpressionOutput(TEXT("Max"), 1, 1, 1, 1, 0));
	OutputToolTips.Add("Maximum 3D point of the object bounding box. In local space.");
}

void UMaterialExpressionObjectLocalBounds::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Object Local Bounds"));
}

void UMaterialExpressionObjectLocalBounds::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
#if WITH_EDITORONLY_DATA
	if (OutputIndex >= 0 && OutputIndex < OutputToolTips.Num())
	{
		ConvertToMultilineToolTip(OutputToolTips[OutputIndex], 40, OutToolTip);
	}
#endif // WITH_EDITORONLY_DATA
}

void UMaterialExpressionObjectLocalBounds::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Returns various info about the object local bounding box."
		"Usable in vertex or pixel shader (no need to pipe this through vertex interpolators)."
		"Hover the output pins for more information."), 40, OutToolTip);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionBounds
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionBounds::UMaterialExpressionBounds(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;

	Outputs.Reset();
	check(BoundsHalfExtentOutputIndex == Outputs.Num());
	Outputs.Add(FExpressionOutput(TEXT("Half Extents"), 1, 1, 1, 1, 0));
	OutputToolTips.Add("Half the extent (width, depth and height) of the bounding box. In local space.");

	check(BoundsExtentOutputIndex == Outputs.Num());
	Outputs.Add(FExpressionOutput(TEXT("Extents"), 1, 1, 1, 1, 0));
	OutputToolTips.Add("Full extent (width, depth and height) of the bounding box. Same as 2x Half Extents. In local space.");

	check(BoundsMinOutputIndex == Outputs.Num());
	Outputs.Add(FExpressionOutput(TEXT("Min"), 1, 1, 1, 1, 0));
	OutputToolTips.Add("Minimum 3D point of the bounding box. In local space.");

	check(BoundsMaxOutputIndex == Outputs.Num());
	Outputs.Add(FExpressionOutput(TEXT("Max"), 1, 1, 1, 1, 0));
	OutputToolTips.Add("Maximum 3D point of the bounding box. In local space.");
}

void UMaterialExpressionBounds::Build(FMaterialEmitter& Em)
{
	// Select between 3 different sets of 4 outputs (half, full, min, max), depending on bounds type.  Check that enum matches order in BaseMaterialExpressions.ini.
	static_assert(MEILB_InstanceLocal == 0);
	static_assert(MEILB_ObjectLocal == 1);
	static_assert(MEILB_PreSkinnedLocal == 2);

	int32 OutputOffset = Type * 4;
	Em.Output(0, EmitExternalCode(Em, OutputOffset + 0));
	Em.Output(1, EmitExternalCode(Em, OutputOffset + 1));
	Em.Output(2, EmitExternalCode(Em, OutputOffset + 2));
	Em.Output(3, EmitExternalCode(Em, OutputOffset + 3));
}

void UMaterialExpressionBounds::GetCaption(TArray<FString>& OutCaptions) const
{
	FString Caption;
	switch (Type)
	{
	case MEILB_ObjectLocal: Caption = TEXT("Bounds (Object Local)"); break;
	case MEILB_InstanceLocal: Caption = TEXT("Bounds (Instance Local)"); break;
	case MEILB_PreSkinnedLocal: Caption = TEXT("Bounds (Pre-Skinned Local)"); break;
	default: checkNoEntry();
	}

	OutCaptions.Add(MoveTemp(Caption));
}

void UMaterialExpressionBounds::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
	if (OutputIndex >= 0 && OutputIndex < OutputToolTips.Num())
	{
		ConvertToMultilineToolTip(OutputToolTips[OutputIndex], 40, OutToolTip);
	}
}

void UMaterialExpressionBounds::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Returns bounding box info of the specified type."
		"Usable in vertex or pixel shader (no need to pipe this through vertex interpolators)."
		"Hover the output pins for more information."), 40, OutToolTip);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPreSkinnedLocalBounds
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionPreSkinnedLocalBounds::UMaterialExpressionPreSkinnedLocalBounds(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Half Extents"), 1, 1, 1, 1, 0));
	OutputToolTips.Add("Half the extent (width, depth and height) of the pre-skinned bounding box. In local space.");
	Outputs.Add(FExpressionOutput(TEXT("Extents"), 1, 1, 1, 1, 0));
	OutputToolTips.Add("Full extent (width, depth and height) of the pre-skinned bounding box. Same as 2x Half Extents. In local space.");
	Outputs.Add(FExpressionOutput(TEXT("Min"), 1, 1, 1, 1, 0));
	OutputToolTips.Add("Minimum 3D point of the pre-skinned bounding box. In local space.");
	Outputs.Add(FExpressionOutput(TEXT("Max"), 1, 1, 1, 1, 0));
	OutputToolTips.Add("Maximum 3D point of the pre-skinned bounding box. In local space.");
}

void UMaterialExpressionPreSkinnedLocalBounds::Build(FMaterialEmitter& Em)
{
	UE_MIR_CHECK(Em, Em.CheckMaterialDomainIsAnyOf( { MD_Surface, MD_Volume }));

	Em.Output(0, Em.Builtin(MaterialBuiltins::PreSkinnedLocalBoundsHalf)); // Half extents
	Em.Output(1, Em.Builtin(MaterialBuiltins::PreSkinnedLocalBoundsFull)); // Full extents
	Em.Output(2, Em.Builtin(MaterialBuiltins::PreSkinnedLocalBoundsMin));  // Min point
	Em.Output(3, Em.Builtin(MaterialBuiltins::PreSkinnedLocalBoundsMax));  // Max point
}

void UMaterialExpressionPreSkinnedLocalBounds::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Pre-Skinned Local Bounds"));
}

void UMaterialExpressionPreSkinnedLocalBounds::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
#if WITH_EDITORONLY_DATA
	if (OutputIndex >= 0 && OutputIndex < OutputToolTips.Num())
	{
		ConvertToMultilineToolTip(OutputToolTips[OutputIndex], 40, OutToolTip);
	}
#endif // WITH_EDITORONLY_DATA
}

void UMaterialExpressionPreSkinnedLocalBounds::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Returns various info about the pre-skinned local bounding box for skeletal meshes."
		"Will return the regular local space bounding box for static meshes."
		"Usable in vertex or pixel shader (no need to pipe this through vertex interpolators)."
		"Hover the output pins for more information."), 40, OutToolTip);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionObjectOrientation
///////////////////////////////////////////////////////////////////////////////

void UMaterialExpressionObjectOrientation::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("ObjectOrientation"));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPerInstanceRandom
///////////////////////////////////////////////////////////////////////////////

void UMaterialExpressionPerInstanceRandom::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("PerInstanceRandom"));
}

void UMaterialExpressionPerInstanceRandom::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	Super::AnalyzeCachedData(Analysis);
	Analysis.GetData().bHasPerInstanceRandom = true;
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPerInstanceFadeAmount
///////////////////////////////////////////////////////////////////////////////

void UMaterialExpressionPerInstanceFadeAmount::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("PerInstanceFadeAmount"));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPerInstanceCustomData
///////////////////////////////////////////////////////////////////////////////

void UMaterialExpressionPerInstanceCustomData::Build(FMaterialEmitter& Em)
{
	FValueRef DataIndexArgument = Em.ConstantInt(DataIndex);
	FValueRef DefaultArgument = Em.InputDefaultFloat(&DefaultValue, ConstDefaultValue);

	Em.Output(0, EmitExternalCode(Em, 0, { DataIndexArgument, DefaultArgument }));
}

void UMaterialExpressionPerInstanceCustomData::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString::Printf(TEXT("PerInstanceCustomData[%d]"), DataIndex));
}

void UMaterialExpressionPerInstanceCustomData::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	Super::AnalyzeCachedData(Analysis);
	Analysis.GetData().bHasPerInstanceCustomData = true;
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPerInstanceCustomData3Vector
///////////////////////////////////////////////////////////////////////////////

void UMaterialExpressionPerInstanceCustomData3Vector::Build(FMaterialEmitter& Em)
{
	FValueRef DataIndexArgument = Em.ConstantInt(DataIndex);
	FValueRef DefaultArgument = Em.InputDefaultFloat3(&DefaultValue, FVector3f(ConstDefaultValue.R, ConstDefaultValue.G, ConstDefaultValue.B));

	Em.Output(0, EmitExternalCode(Em, 0, { DataIndexArgument, DefaultArgument }));
}

void UMaterialExpressionPerInstanceCustomData3Vector::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString::Printf(TEXT("PerInstanceCustomData[%d, %d, %d]"), DataIndex, DataIndex + 1, DataIndex + 2));
}

void UMaterialExpressionPerInstanceCustomData3Vector::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	Super::AnalyzeCachedData(Analysis);
	Analysis.GetData().bHasPerInstanceCustomData = true;
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPreSkinnedPosition
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionPreSkinnedPosition::UMaterialExpressionPreSkinnedPosition(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 1, 1, 0));
}

void UMaterialExpressionPreSkinnedPosition::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Pre-Skinned Local Position (deprecated)"));
}

void UMaterialExpressionPreSkinnedPosition::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Deprecated, has been merged into 'Local Position'."
	                               "Returns pre-skinned local position for skeletal meshes, usable in vertex shader only."
	                               "Returns the local position for non-skeletal meshes. Incompatible with GPU skin cache feature."), 40, OutToolTip);
}

FText UMaterialExpressionPreSkinnedPosition::GetCreationDescription() const
{
	return LOCTEXT("PreSkinnedPositionCreationDesc", "Deprecated, has been merged into 'Local Position' node.");
}

FText UMaterialExpressionPreSkinnedPosition::GetCreationName() const
{
	return LOCTEXT("PreSkinnedPositionCreationName", "PreSkinnedPosition (Deprecated)");
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPreSkinnedNormal
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionPreSkinnedNormal::UMaterialExpressionPreSkinnedNormal(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 1, 1, 0));
}

void UMaterialExpressionPreSkinnedNormal::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Pre-Skinned Local Normal"));
}

void UMaterialExpressionPreSkinnedNormal::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Returns pre-skinned local normal for skeletal meshes, usable in vertex shader only."
		"Returns the local normal for non-skeletal meshes. Incompatible with GPU skin cache feature."), 40, OutToolTip);
}

#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
