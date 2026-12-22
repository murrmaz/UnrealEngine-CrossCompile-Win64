// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The make, break and blend material attributes expression classes the cooker of a game without Engine loads. Their legacy
// translation is in Engine, in overrides of FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionBlend.h"
#include "Materials/MaterialExpressionBlendMaterialAttributes.h"
#include "Materials/MaterialExpressionBreakMaterialAttributes.h"
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"

#if WITH_EDITOR
#include "MaterialCachedData.h"
#include "Materials/IMaterialCachedExpressionAnalysis.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialAttributeDefinitions.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/MaterialProperty.h"
#include "Materials/Translation/MaterialCompatibility.h"
#include "Materials/Translation/MaterialExpressionHelpers.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialSubstrateTranslation.h"
#include "MIR/MIRUtils.h"
#include "UObject/RenderingObjectVersion.h"

using MIR::FValueRef;

FExpressionInput* UMaterialExpressionMakeMaterialAttributes::GetExpressionInput(EMaterialProperty InProperty)
{
	switch (InProperty)
	{
	case MP_BaseColor: return &BaseColor;
	case MP_Specular: return &Specular;
	case MP_Normal: return &Normal;
	case MP_Tangent: return &Tangent;
	case MP_Metallic: return &Metallic;
	case MP_Roughness: return &Roughness;
	case MP_Anisotropy: return &Anisotropy;
	case MP_AmbientOcclusion: return &AmbientOcclusion;
	case MP_EmissiveColor: return &EmissiveColor;
	case MP_Opacity: return &Opacity;
	case MP_OpacityMask: return &OpacityMask;
	case MP_SubsurfaceColor: return &SubsurfaceColor;
	case MP_WorldPositionOffset: return &WorldPositionOffset;
	case MP_Displacement: return &Displacement;
	case MP_ShadingModel: return &ShadingModel;
	case MP_Refraction: return &Refraction;
	case MP_PixelDepthOffset: return &PixelDepthOffset;
	case MP_CustomizedUVs0: return &CustomizedUVs[0];
	case MP_CustomizedUVs1: return &CustomizedUVs[1];
	case MP_CustomizedUVs2: return &CustomizedUVs[2];
	case MP_CustomizedUVs3: return &CustomizedUVs[3];
	case MP_CustomizedUVs4: return &CustomizedUVs[4];
	case MP_CustomizedUVs5: return &CustomizedUVs[5];
	case MP_CustomizedUVs6: return &CustomizedUVs[6];
	case MP_CustomizedUVs7: return &CustomizedUVs[7];
	case MP_CustomData0: return &ClearCoat;
	case MP_CustomData1: return &ClearCoatRoughness;
	default: break; // We don't support this property.
	}

	return nullptr;
}

void UMaterialExpressionMakeMaterialAttributes::Serialize(FStructuredArchive::FRecord Record)
{
	Super::Serialize(Record);
	FArchive& UnderlyingArchive = Record.GetUnderlyingArchive();
	UnderlyingArchive.UsingCustomVersion(FRenderingObjectVersion::GUID);
	if (UnderlyingArchive.CustomVer(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::FixedLegacyMaterialAttributeNodeTypes)
	{
		// Update the legacy masks else fail on vec3 to vec2 conversion
		Refraction.SetMask(1, 1, 1, 0, 0);
	}
}

// Return a conservative list of connected inputs
uint64 UMaterialExpressionMakeMaterialAttributes::GetConnectedInputs() const
{
	uint64 Out = 0ull;
	if (BaseColor.Expression != nullptr) 				Out |= (1ull << uint64(MP_BaseColor));
	if (Metallic.Expression != nullptr) 				Out |= (1ull << uint64(MP_Metallic));
	if (Specular.Expression != nullptr) 				Out |= (1ull << uint64(MP_Specular));
	if (Roughness.Expression != nullptr) 				Out |= (1ull << uint64(MP_Roughness));
	if (Anisotropy.Expression != nullptr) 				Out |= (1ull << uint64(MP_Anisotropy));
	if (EmissiveColor.Expression != nullptr) 			Out |= (1ull << uint64(MP_EmissiveColor));
	if (Opacity.Expression != nullptr) 					Out |= (1ull << uint64(MP_Opacity));
	if (OpacityMask.Expression != nullptr) 				Out |= (1ull << uint64(MP_OpacityMask));
	if (Normal.Expression != nullptr) 					Out |= (1ull << uint64(MP_Normal));
	if (Tangent.Expression != nullptr) 					Out |= (1ull << uint64(MP_Tangent));
	if (WorldPositionOffset.Expression != nullptr) 		Out |= (1ull << uint64(MP_WorldPositionOffset));
	if (Displacement.Expression != nullptr) 			Out |= (1ull << uint64(MP_Displacement));
	if (SubsurfaceColor.Expression != nullptr) 			Out |= (1ull << uint64(MP_SubsurfaceColor));
	if (ClearCoat.Expression != nullptr) 				Out |= (1ull << uint64(MP_CustomData0));
	if (ClearCoatRoughness.Expression != nullptr) 		Out |= (1ull << uint64(MP_CustomData1));
	if (AmbientOcclusion.Expression != nullptr) 		Out |= (1ull << uint64(MP_AmbientOcclusion));
	if (Refraction.Expression != nullptr) 				Out |= (1ull << uint64(MP_Refraction));
	if (PixelDepthOffset.Expression != nullptr) 		Out |= (1ull << uint64(MP_PixelDepthOffset));
	if (ShadingModel.Expression != nullptr) 			Out |= (1ull << uint64(MP_ShadingModel));
	return Out;
}

void UMaterialExpressionMakeMaterialAttributes::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("MakeMaterialAttributes"));
}

void UMaterialExpressionMakeMaterialAttributes::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	FMaterialCachedExpressionData& Data = Analysis.GetData();
	auto SetMatAttributeConditionally = [&Data](EMaterialProperty InMaterialProperty, bool InIsConnected)
	{
		if (InIsConnected)
		{
			Data.SetPropertyConnected(InMaterialProperty);
		}
	};

	SetMatAttributeConditionally(EMaterialProperty::MP_BaseColor, BaseColor.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_Metallic, Metallic.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_Specular, Specular.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_Roughness, Roughness.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_Anisotropy, Anisotropy.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_EmissiveColor, EmissiveColor.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_Opacity, Opacity.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_OpacityMask, OpacityMask.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_Normal, Normal.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_Tangent, Tangent.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_WorldPositionOffset, WorldPositionOffset.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_SubsurfaceColor, SubsurfaceColor.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_CustomData0, ClearCoat.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_CustomData1, ClearCoatRoughness.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_AmbientOcclusion, AmbientOcclusion.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_Refraction, Refraction.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_CustomizedUVs0, CustomizedUVs[0].IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_CustomizedUVs1, CustomizedUVs[1].IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_CustomizedUVs2, CustomizedUVs[2].IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_CustomizedUVs3, CustomizedUVs[3].IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_CustomizedUVs4, CustomizedUVs[4].IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_CustomizedUVs5, CustomizedUVs[5].IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_CustomizedUVs6, CustomizedUVs[6].IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_CustomizedUVs7, CustomizedUVs[7].IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_PixelDepthOffset, PixelDepthOffset.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_ShadingModel, ShadingModel.IsConnected());
	SetMatAttributeConditionally(EMaterialProperty::MP_Displacement, Displacement.IsConnected());
}

EMaterialValueType UMaterialExpressionMakeMaterialAttributes::GetInputValueType(int32 InputIndex)
{
	if (GetInputName(InputIndex).IsEqual("ShadingModel"))
	{
		return MCT_ShadingModel;
	}
	else
	{
		return UMaterialExpression::GetInputValueType(InputIndex);
	}
}

void UMaterialExpressionMakeMaterialAttributes::Build(FMaterialEmitter& Em)
{
	MIR::TTemporaryArray<MIR::FAttributeAssignment> Assignments{ MP_MAX };
	int32 NumAssignments = 0;

	// Built for a single attribute, only that attribute's pin is read.
	const FMaterialAttributesSlice Slice = FMaterialAttributesSlice::FromVariant(Em.GetVariant());

	auto PushAttributeAssignment = [&](EMaterialProperty Property, FExpressionInput* Input)
	{
		if (!Slice.Includes(MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property)))
		{
			return;
		}

		// Attribute pins hold whole values, whatever attribute this expression is built for.
		if (FValueRef Value = Em.TryAttributePinInput(Input, MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property)))
		{
			Assignments[NumAssignments++] = { *FMaterialAttributeDefinitions::GetAttributeName(Property), Value };
		}
	};

	PushAttributeAssignment(MP_BaseColor, &BaseColor);
	PushAttributeAssignment(MP_Metallic, &Metallic);
	PushAttributeAssignment(MP_Specular, &Specular);
	PushAttributeAssignment(MP_Roughness, &Roughness);
	PushAttributeAssignment(MP_Anisotropy, &Anisotropy);
	PushAttributeAssignment(MP_EmissiveColor, &EmissiveColor);
	PushAttributeAssignment(MP_Opacity, &Opacity);
	PushAttributeAssignment(MP_OpacityMask, &OpacityMask);
	PushAttributeAssignment(MP_Normal, &Normal);
	PushAttributeAssignment(MP_Tangent, &Tangent);
	PushAttributeAssignment(MP_WorldPositionOffset, &WorldPositionOffset);
	PushAttributeAssignment(MP_SubsurfaceColor, &SubsurfaceColor);
	PushAttributeAssignment(MP_CustomData0, &ClearCoat);
	PushAttributeAssignment(MP_CustomData1, &ClearCoatRoughness);
	PushAttributeAssignment(MP_AmbientOcclusion, &AmbientOcclusion);
	PushAttributeAssignment(MP_Refraction, &Refraction);
	PushAttributeAssignment(MP_PixelDepthOffset, &PixelDepthOffset);
	PushAttributeAssignment(MP_ShadingModel, &ShadingModel);
	PushAttributeAssignment(MP_Displacement, &Displacement);

	for (int32 i = 0; i < 8; ++i)
	{
		PushAttributeAssignment(EMaterialProperty(MP_CustomizedUVs0 + i), &CustomizedUVs[i]);
	}
	UE_MIR_CHECK(Em);

	Em.Output(0, Em.Aggregate(Em.GetMaterialAttributesAggregate(), {}, Assignments.Left(NumAssignments)));
}

UMaterialExpressionBreakMaterialAttributes::UMaterialExpressionBreakMaterialAttributes(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;
	bShowMaskColorsOnPin = false;

 	static_assert(MP_MAX == 35,
		"New material properties should be added to the end of the outputs for this expression. \
		The order of properties here should match the material results pins, the make material attributes node inputs and the mapping of IO indices to properties in GetMaterialPropertyFromInputOutputIndex().\
		Insertions into the middle of the properties or a change in the order of properties will also require that existing data is fixed up in DoMaterialAttributesReorder().\
		");

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("BaseColor"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("Metallic"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Specular"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Roughness"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Anisotropy"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("EmissiveColor"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("Opacity"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("OpacityMask"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Normal"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("Tangent"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("WorldPositionOffset"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("SubsurfaceColor"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("ClearCoat"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("ClearCoatRoughness"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("AmbientOcclusion"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Refraction"), 1, 1, 1, 0, 0));

	for (int32 UVIndex = 0; UVIndex <= MP_CustomizedUVs7 - MP_CustomizedUVs0; UVIndex++)
	{
		Outputs.Add(FExpressionOutput(*FString::Printf(TEXT("CustomizedUV%u"), UVIndex), 1, 1, 1, 0, 0));
	}

	Outputs.Add(FExpressionOutput(TEXT("PixelDepthOffset"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("ShadingModel"), 0, 0, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Displacement"), 1, 1, 0, 0, 0));
}

void UMaterialExpressionBreakMaterialAttributes::Serialize(FStructuredArchive::FRecord Record)
{
	Super::Serialize(Record);
	FArchive& UnderlyingArchive = Record.GetUnderlyingArchive();

	UnderlyingArchive.UsingCustomVersion(FRenderingObjectVersion::GUID);

	if (UnderlyingArchive.CustomVer(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::FixedLegacyMaterialAttributeNodeTypes)
	{
		// Update the masks for legacy content
		int32 OutputIndex = 0;

		Outputs[OutputIndex].SetMask(1, 1, 1, 1, 0); ++OutputIndex; // BaseColor
		Outputs[OutputIndex].SetMask(1, 1, 0, 0, 0); ++OutputIndex; // Metallic
		Outputs[OutputIndex].SetMask(1, 1, 0, 0, 0); ++OutputIndex; // Specular
		Outputs[OutputIndex].SetMask(1, 1, 0, 0, 0); ++OutputIndex; // Roughness
		Outputs[OutputIndex].SetMask(1, 1, 0, 0, 0); ++OutputIndex; // Anisotropy
		Outputs[OutputIndex].SetMask(1, 1, 1, 1, 0); ++OutputIndex; // EmissiveColor
		Outputs[OutputIndex].SetMask(1, 1, 0, 0, 0); ++OutputIndex; // Opacity
		Outputs[OutputIndex].SetMask(1, 1, 0, 0, 0); ++OutputIndex; // OpacityMask
		Outputs[OutputIndex].SetMask(1, 1, 1, 1, 0); ++OutputIndex; // Normal
		Outputs[OutputIndex].SetMask(1, 1, 1, 1, 0); ++OutputIndex; // Tangent
		Outputs[OutputIndex].SetMask(1, 1, 1, 1, 0); ++OutputIndex; // WorldPositionOffset
		Outputs[OutputIndex].SetMask(1, 1, 1, 1, 0); ++OutputIndex; // SubsurfaceColor
		Outputs[OutputIndex].SetMask(1, 1, 0, 0, 0); ++OutputIndex; // ClearCoat
		Outputs[OutputIndex].SetMask(1, 1, 0, 0, 0); ++OutputIndex; // ClearCoatRoughness
		Outputs[OutputIndex].SetMask(1, 1, 0, 0, 0); ++OutputIndex; // AmbientOcclusion
		Outputs[OutputIndex].SetMask(1, 1, 1, 0, 0); ++OutputIndex; // Refraction

		for (int32 i = 0; i <= MP_CustomizedUVs7 - MP_CustomizedUVs0; ++i, ++OutputIndex)
		{
			Outputs[OutputIndex].SetMask(1, 1, 1, 0, 0);
		}

		Outputs[OutputIndex].SetMask(1, 1, 0, 0, 0); ++OutputIndex;// PixelDepthOffset
		Outputs[OutputIndex].SetMask(0, 0, 0, 0, 0); // ShadingModelFromMaterialExpression
	}
}

TMap<EMaterialProperty, int32> UMaterialExpressionBreakMaterialAttributes::PropertyToIOIndexMap;

void UMaterialExpressionBreakMaterialAttributes::BuildPropertyToIOIndexMap()
{
	if (PropertyToIOIndexMap.Num() == 0)
	{
		PropertyToIOIndexMap.Add(MP_BaseColor,				0);
		PropertyToIOIndexMap.Add(MP_Metallic,				1);
		PropertyToIOIndexMap.Add(MP_Specular,				2);
		PropertyToIOIndexMap.Add(MP_Roughness,				3);
		PropertyToIOIndexMap.Add(MP_Anisotropy,				4);
		PropertyToIOIndexMap.Add(MP_EmissiveColor,			5);
		PropertyToIOIndexMap.Add(MP_Opacity,				6);
		PropertyToIOIndexMap.Add(MP_OpacityMask,			7);
		PropertyToIOIndexMap.Add(MP_Normal,					8);
		PropertyToIOIndexMap.Add(MP_Tangent,				9);
		PropertyToIOIndexMap.Add(MP_WorldPositionOffset,	10);
		PropertyToIOIndexMap.Add(MP_SubsurfaceColor,		11);
		PropertyToIOIndexMap.Add(MP_CustomData0,			12);
		PropertyToIOIndexMap.Add(MP_CustomData1,			13);
		PropertyToIOIndexMap.Add(MP_AmbientOcclusion,		14);
		PropertyToIOIndexMap.Add(MP_Refraction,				15);
		PropertyToIOIndexMap.Add(MP_CustomizedUVs0,			16);
		PropertyToIOIndexMap.Add(MP_CustomizedUVs1,			17);
		PropertyToIOIndexMap.Add(MP_CustomizedUVs2,			18);
		PropertyToIOIndexMap.Add(MP_CustomizedUVs3,			19);
		PropertyToIOIndexMap.Add(MP_CustomizedUVs4,			20);
		PropertyToIOIndexMap.Add(MP_CustomizedUVs5,			21);
		PropertyToIOIndexMap.Add(MP_CustomizedUVs6,			22);
		PropertyToIOIndexMap.Add(MP_CustomizedUVs7,			23);
		PropertyToIOIndexMap.Add(MP_PixelDepthOffset,		24);
		PropertyToIOIndexMap.Add(MP_ShadingModel,			25);
		PropertyToIOIndexMap.Add(MP_Displacement,			26);
	}
}

void UMaterialExpressionBreakMaterialAttributes::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("BreakMaterialAttributes"));
}

FName UMaterialExpressionBreakMaterialAttributes::GetInputName(int32 InputIndex) const
{
	if( 0 == InputIndex )
	{
		return *NSLOCTEXT("BreakMaterialAttributes", "InputName", "Attr").ToString();
	}
	return NAME_None;
}

bool UMaterialExpressionBreakMaterialAttributes::IsInputConnectionRequired(int32 InputIndex) const
{
	return true;
}

EMaterialValueType UMaterialExpressionBreakMaterialAttributes::GetOutputValueType(int32 OutputIndex)
{
	BuildPropertyToIOIndexMap();

	const EMaterialProperty* Property = PropertyToIOIndexMap.FindKey(OutputIndex);

	if (Property && *Property == EMaterialProperty::MP_ShadingModel)
	{
		return MCT_ShadingModel;
	}
	else
	{
		return UMaterialExpression::GetOutputValueType(OutputIndex);
	}
}

void UMaterialExpressionBreakMaterialAttributes::Build(FMaterialEmitter& Em)
{
	// Order must match UMaterialExpressionBreakMaterialAttributes constructor output pins.
	static const EMaterialProperty Properties[] = {
		MP_BaseColor,
		MP_Metallic,
		MP_Specular,
		MP_Roughness,
		MP_Anisotropy,
		MP_EmissiveColor,
		MP_Opacity,
		MP_OpacityMask,
		MP_Normal,
		MP_Tangent,
		MP_WorldPositionOffset,
		MP_SubsurfaceColor,
		MP_CustomData0, // ClearCoat
		MP_CustomData1, // ClearCoatRoughness
		MP_AmbientOcclusion,
		MP_Refraction,
		MP_CustomizedUVs0,
		MP_CustomizedUVs1,
		MP_CustomizedUVs2,
		MP_CustomizedUVs3,
		MP_CustomizedUVs4,
		MP_CustomizedUVs5,
		MP_CustomizedUVs6,
		MP_CustomizedUVs7,
		MP_PixelDepthOffset,
		MP_ShadingModel,
		MP_Displacement
	};
	check(UE_ARRAY_COUNT(Properties) == Outputs.Num());

	// Built for a single output, only that output's attribute is read from the input.
	const int32 RequestedOutput = Em.GetRequestedOutput();
	const FMaterialAttributesSlice InputSlice = RequestedOutput != INDEX_NONE
		? FMaterialAttributesSlice::Single(MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Properties[RequestedOutput]))
		: FMaterialAttributesSlice::Whole();

	FValueRef Input = Em.IsCompatibilityMode() ? Em.TryInput(&MaterialAttributes, InputSlice.ToVariant()) : Em.Input(&MaterialAttributes, InputSlice.ToVariant());
	UE_MIR_CHECK(Em, Input);
	if (!Input)
	{
		Input = Input.To(Em.Aggregate(Em.GetMaterialAttributesAggregate()));
	}

	MaterialTranslation::ApplyStaticSwitchPrimitive(Em, Input);

	// Legacy translator can silently pass a non MaterialAttributes value through a FunctionInput and it broadcasts to all properties.
	// Allow on compatibility mode, though this is likely never an intentional setup. Error on strict mode.
	const bool bBroadcastNonAggregate = Em.IsCompatibilityMode() && Input.IsValid() && !Em.IsMaterialAttributes(Input->Type);

	FValueRef Prototype;
	if (!bBroadcastNonAggregate)
	{
		Prototype = Em.CheckIsAggregate(Input, Em.GetMaterialAttributesAggregate());
		UE_MIR_CHECK(Em, Prototype);
	}

	for (int32 Index = 0; Index < UE_ARRAY_COUNT(Properties); ++Index)
	{
		if (RequestedOutput != INDEX_NONE && Index != RequestedOutput)
		{
			continue;
		}

		FValueRef OutputValue = bBroadcastNonAggregate ? Input : MaterialTranslation::ReadMaterialAttributePin(Em, Prototype, MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Properties[Index]));
		Em.Output(Index, OutputValue);
	}
}

void UMaterialExpressionBlend::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Blend"));
}

EMaterialValueType UMaterialExpressionBlend::GetInputValueType(int32 InputIndex)
{
	return InputIndex == 2 ? MCT_Float1 : MCT_Unknown;
}

EMaterialValueType UMaterialExpressionBlend::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Unknown;
}

// Blends MaterialAttributes values through, like the switches.
// MIR_TODO: shared with the switch, If and reroute overrides:
//  - Results are not memoized, so a chain of nodes each reading the previous one on both inputs takes exponential time.
//  - A static switch with a MaterialAttributes branch and a primitive branch reports MaterialAttributes whichever
//    branch is selected, so a Blend of it too, which breaks the node preview of the primitive case.
bool UMaterialExpressionBlend::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	return (A.GetTracedInput().Expression && A.Expression->IsResultMaterialAttributes(A.OutputIndex, RecursionGuard))
		|| (B.GetTracedInput().Expression && B.Expression->IsResultMaterialAttributes(B.OutputIndex, RecursionGuard));
}

UMaterialExpressionBlendMaterialAttributes::UMaterialExpressionBlendMaterialAttributes(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 0, 0, 0, 0, 0));
#endif
}

FExpressionInput* UMaterialExpressionBlendMaterialAttributes::GetInput(int32 InputIndex)
{
	switch (InputIndex)
	{
		case 0: return &A;
		case 1: return &B;
		case 2: return &Alpha;
		default: return nullptr;
	}
}

void UMaterialExpressionBlendMaterialAttributes::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("BlendMaterialAttributes"));
}

FName UMaterialExpressionBlendMaterialAttributes::GetInputName(int32 InputIndex) const
{
	FName Name;

	switch (InputIndex)
	{
	case 0: Name = TEXT("A"); break;
	case 1: Name = TEXT("B"); break;
	case 2: Name = TEXT("Alpha"); break;
	};

	return Name;
}

UMaterialExpressionLegacyBlendMaterialAttributes::UMaterialExpressionLegacyBlendMaterialAttributes(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	bShowInputs = false;
	bShowOutputs = false;
	bCollapsed = true;
}

// Utility to input a MaterialAttributes value, or return the default instance (with each attribute set to zero).
static FValueRef InputDefaultMaterialAttributes(FMaterialEmitter& Em, FExpressionInput* Input)
{
	const MIR::FAggregate* MaterialAttributes = Em.GetMaterialAttributesAggregate();
	FValueRef Value = Em.TryInput(Input);

	// Compatibility mode: legacy content can pass a non-MaterialAttributes value through a MaterialAttributes function input.
	if (Em.IsCompatibilityMode() && Value.IsValid() && Value->Type.IsPrimitive())
	{
		return MaterialTranslation::BroadcastPrimitiveToMaterialAttributes(Em, Value);
	}

	Value = Em.CheckIsAggregate(Value, MaterialAttributes);
	return Value ? Value : Em.Aggregate(MaterialAttributes);
}

// Converts old EMaterialAttributeBlend::Type to EMaterialExpressionBlendMode.
static EMaterialExpressionBlendMode ConvertMaterialAttributeBlend(EMaterialAttributeBlend::Type InBlend)
{
	switch (InBlend)
	{
		case EMaterialAttributeBlend::Blend: return EMaterialExpressionBlendMode::Blend;
		case EMaterialAttributeBlend::UseA: return EMaterialExpressionBlendMode::UseA;
		case EMaterialAttributeBlend::UseB: return EMaterialExpressionBlendMode::UseB;
		default: UE_MIR_UNREACHABLE();
	}
}

// Forward declaration.
static FValueRef Blend(FMaterialEmitter& Em, EMaterialExpressionBlendMode PixelAttributeBlendMode, EMaterialExpressionBlendMode VertexAttributeBlendMode, FValueRef A, FValueRef B, FValueRef Alpha);

// Resolves the shader frequency of a single MaterialAttributes slot, including custom-output slots
// (which all map to the synthetic MP_CustomOutput property and must be resolved by attribute name).
static EShaderFrequency GetSlotShaderFrequency(const MIR::FAggregate* Aggregate, int32 SlotIndex)
{
	const EMaterialProperty Property = MaterialAttributesAggregate::AttributeIndexToMaterialProperty(SlotIndex);
	if (Property != MP_CustomOutput)
	{
		return FMaterialAttributeDefinitions::GetShaderFrequency(Property);
	}

	const FGuid AttributeID = FMaterialAttributeDefinitions::GetCustomAttributeID(Aggregate->Attributes[SlotIndex].Name.ToString());
	return FMaterialAttributeDefinitions::GetShaderFrequency(AttributeID);
}

// Blends two argument aggregate values based on [0-1] alpha value. See Blend() below for more info.
static FValueRef BlendAggregate(FMaterialEmitter& Em, EMaterialExpressionBlendMode PixelAttributesBlendMode, EMaterialExpressionBlendMode VertexAttributesBlendMode, FValueRef A, FValueRef B, FValueRef Alpha)
{
	const MIR::FAggregate* MaterialAggregate = A->Type.AsAggregate();
	MIR::TTemporaryArray<MIR::FValueRef> AttributeValues{ MaterialAggregate->Attributes.Num() };

	for (int32 i = 0; i < MaterialAggregate->Attributes.Num(); ++i)
	{
		EMaterialExpressionBlendMode BlendMode = PixelAttributesBlendMode;
		if (Em.IsMaterialAttributes(A->Type))
		{
			BlendMode = (GetSlotShaderFrequency(MaterialAggregate, i) == SF_Vertex) ? VertexAttributesBlendMode : PixelAttributesBlendMode;
		}

		if (BlendMode == EMaterialExpressionBlendMode::UseA)
		{
			AttributeValues[i] = Em.Subscript(A, i);
		}
		if (BlendMode == EMaterialExpressionBlendMode::UseB)
		{
			AttributeValues[i] = Em.Subscript(B, i);
		}
		else if (BlendMode == EMaterialExpressionBlendMode::Blend)
		{
			FValueRef AVal = Em.Subscript(A, i);
			FValueRef BVal = Em.Subscript(B, i);
			if (!AVal && !BVal)
			{
				// Neither side assigned this slot. Custom output slots should be left null by when unassigned.
				AttributeValues[i] = FValueRef{};
			}
			else
			{
				// For custom output slots, exactly one side may be null. Set a default for the unassigned side so that Blend produces a true lerp against the default.
				if (!AVal)
				{
					AVal = MaterialTranslation::EmitMaterialAttributeTypeDefault(Em, i);
				}
				if (!BVal)
				{
					BVal = MaterialTranslation::EmitMaterialAttributeTypeDefault(Em, i);
				}
				AttributeValues[i] = Blend(Em, PixelAttributesBlendMode, VertexAttributesBlendMode, AVal, BVal, Alpha);
			}
		}
	}

	return Em.Aggregate(MaterialAggregate, {}, AttributeValues);
}

// Blends two argument values based on [0-1] alpha value.
// If argument values are or contain MaterialAttributes aggregates, PixelAttributeBlendMode and VertexAttributeBlendMode instruct on how to blend the attributes depending on whether they're evaluated in pixel or vertex shaders.
// Note: VertexAttributeBlendMode are only used when blending MaterialAttributes. Otherwise, PixelAttributeBlendMode is used.
static FValueRef Blend(FMaterialEmitter& Em, EMaterialExpressionBlendMode PixelAttributeBlendMode, EMaterialExpressionBlendMode VertexAttributeBlendMode, FValueRef A, FValueRef B, FValueRef Alpha)
{
	if (FValueRef ErrorValue = Em.Check(A, B, Alpha))
	{
		return ErrorValue;
	}

	// Find the common type between arguments
	MIR::FType CommonType;
	if (FValueRef ErrorValue = Em.GetCommonType(A->Type, B->Type, CommonType))
	{
		return ErrorValue;
	}

	// And cast both arguments to the common type
	A = Em.Cast(A, CommonType);
	B = Em.Cast(B, CommonType);

	if (FValueRef ErrorValue = Em.Check(A, B, Alpha))
	{
		return ErrorValue;
	}

	if (A->Type.IsAnyFloat())
	{
		// Blend floating point values using linear interpolation
		return Em.Lerp(A, B, Alpha);
	}
	else if (A->Type.IsInteger())
	{
		// "Blend" integer values by selecting A or B based on whether alpha is less than 0.5.
		return Em.Select(Em.LessThan(Alpha, Em.ConstantFloat(0.5f)), A, B);
	}
	else if (A->Type.AsAggregate())
	{
		// Arguments are aggregates, so recursively blend each attribute pair.
		return BlendAggregate(Em, PixelAttributeBlendMode, VertexAttributeBlendMode, A, B, Alpha);
	}
	else if (MaterialTranslation::IsSubstrateData(A->Type))
	{
		// Ignore this attribute for now. FrontMaterial should be removed from MaterialAttributes. @massimo.tristano, @charles.derousiers, @sebastien.hillaire
		return MaterialTranslation::GetSubstrateTranslator().EmitDefaultSlab(Em);
	}
	else
	{
		return Em.Errorf(TEXT("Cannot blend values of type '%s'."), *A->Type.GetSpelling());
	}
}

void UMaterialExpressionBlendMaterialAttributes::Build(FMaterialEmitter& Em)
{
	const MIR::FAggregate* MaterialAttributes = Em.GetMaterialAttributesAggregate();

	// Built for a single attribute, only the sides its blend mode keeps are read.
	bool bReadA = true;
	bool bReadB = true;
	const FMaterialAttributesSlice Slice = FMaterialAttributesSlice::FromVariant(Em.GetVariant());
	if (!Slice.IsWhole())
	{
		const EMaterialAttributeBlend::Type BlendType = GetSlotShaderFrequency(MaterialAttributes, Slice.GetAttributeIndex()) == SF_Vertex ? VertexAttributeBlendType : PixelAttributeBlendType;
		bReadA = BlendType != EMaterialAttributeBlend::UseB;
		bReadB = BlendType != EMaterialAttributeBlend::UseA;
	}

	FValueRef AValue = bReadA ? InputDefaultMaterialAttributes(Em, &A) : Em.Aggregate(MaterialAttributes);
	FValueRef BValue = bReadB ? InputDefaultMaterialAttributes(Em, &B) : Em.Aggregate(MaterialAttributes);
	FValueRef AlphaValue = bReadA && bReadB ? Em.CastToFloat(Em.InputDefaultFloat(&Alpha, 0.0f), 1) : Em.ConstantFloat(0.0f);

	UE_MIR_CHECK(Em, AValue, BValue, AlphaValue);

	FValueRef Result = BlendAggregate(
		Em,
		ConvertMaterialAttributeBlend(PixelAttributeBlendType),
		ConvertMaterialAttributeBlend(VertexAttributeBlendType),
		AValue,
		BValue,
		AlphaValue);

	Em.Output(0, Result);
}

void UMaterialExpressionBlend::Build(FMaterialEmitter& Em)
{
	// Try reading the input values (could be null).
	FValueRef AValue = Em.TryInput(&A);
	FValueRef BValue = Em.TryInput(&B);

	if (!AValue && !BValue)
	{
		UE_MIR_ERROR(Em, TEXT("No input value provided."));
	}

	// Create a default value from the other input's type if any input is missing.
	if (!AValue)
	{
		AValue = Em.ConstantDefault(BValue->Type);
	}
	else if (!BValue)
	{
		BValue = Em.ConstantDefault(AValue->Type);
	}

	// Read the alpha value (defaulting it to 0.0f)
	FValueRef AlphaValue = Em.CastToFloat(Em.CompileWithDefaultFloat(&Alpha, 0.0f), 1);

	// Make sure all previous operations went well.
	UE_MIR_CHECK(Em, AValue, BValue, AlphaValue);

	// Blend the input values.
	FValueRef Result = Blend(Em, PixelAttributesBlendMode, VertexAttributesBlendMode, AValue, BValue, AlphaValue);

	Em.Output(0, Result);
}

namespace MaterialTranslation
{

FValueRef ReadMaterialAttributePin(FMaterialEmitter& Em, FValueRef MaterialAttributes, int32 AttributeIndex)
{
	const FValueRef Value = Em.Subscript(MaterialAttributes, AttributeIndex);
	if (Value && AttributeIndex == MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(MP_SubsurfaceColor))
	{
		return Em.Swizzle(Value, MIR::FSwizzleMask::XYZ());
	}
	return Value;
}

FValueRef EmitMaterialAttributeTypeDefault(FMaterialEmitter& Em, int32 AttributeIndex)
{
	const MIR::FAggregateAttribute& Attribute = Em.GetMaterialAttributesAggregate()->Attributes[AttributeIndex];
	if (MaterialTranslation::IsSubstrateData(Attribute.Type))
	{
		return MaterialTranslation::GetSubstrateTranslator().EmitDefaultSlab(Em);
	}
	if (const MIR::FAggregate* NestedAggregate = Attribute.Type.AsAggregate())
	{
		return Em.Aggregate(NestedAggregate);
	}

	return Em.ConstantPrimitive(Attribute.Type, MaterialAttributesAggregate::Get()->Attributes[AttributeIndex].DefaultValue);
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
