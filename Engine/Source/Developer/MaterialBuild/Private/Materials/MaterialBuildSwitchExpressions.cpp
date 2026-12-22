// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The switch expression classes the cooker of a game without Engine loads. Their legacy translation is in Engine, in overrides
// of FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionBindlessSwitch.h"
#include "Materials/MaterialExpressionDataDrivenShaderPlatformInfoSwitch.h"
#include "Materials/MaterialExpressionFeatureLevelSwitch.h"
#include "Materials/MaterialExpressionPathTracingQualitySwitch.h"
#include "Materials/MaterialExpressionPathTracingRayTypeSwitch.h"
#include "Materials/MaterialExpressionPreviousFrameSwitch.h"
#include "Materials/MaterialExpressionQualitySwitch.h"
#include "Materials/MaterialExpressionRayTracingQualitySwitch.h"
#include "Materials/MaterialExpressionReflectionCapturePassSwitch.h"
#include "Materials/MaterialExpressionRequiredSamplersSwitch.h"
#include "Materials/MaterialExpressionShaderStageSwitch.h"
#include "Materials/MaterialExpressionShadingPathSwitch.h"
#include "Materials/MaterialExpressionSwitch.h"
#include "Materials/MaterialExpressionVirtualTextureFeatureSwitch.h"

#if WITH_EDITOR
#include "DataDrivenShaderPlatformInfo.h"
#include "MaterialCachedData.h"
#include "MaterialQualityLevel.h"
#include "MaterialShared.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/IMaterialCachedExpressionAnalysis.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/Translation/MaterialCompatibility.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialExpressionHelpers.h"
#include "RHIStrings.h"
#include "RenderUtils.h"
#include "ShaderPlatformConfig.h"
#include "UObject/NaniteResearchStreamObjectVersion.h"
#include "UObject/RenderingObjectVersion.h"
#include "UObject/UE5MainStreamObjectVersion.h"
#include "UObject/UnrealType.h"

#define LOCTEXT_NAMESPACE "MaterialExpression"

//
//	UMaterialExpressionPreviousFrameSwitch
//

bool UMaterialExpressionPreviousFrameSwitch::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	// If there is a loop anywhere in this expression's inputs then we can't risk checking them
	check(OutputIndex == 0);
	if ((CurrentFrame.Expression && CurrentFrame.Expression->IsResultMaterialAttributes(CurrentFrame.OutputIndex, RecursionGuard)) ||
		(PreviousFrame.Expression && PreviousFrame.Expression->IsResultMaterialAttributes(PreviousFrame.OutputIndex, RecursionGuard)))
	{
		return true;
	}
	else
	{
		return false;
	}
}

void UMaterialExpressionPreviousFrameSwitch::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("PreviousFrameSwitch"));
}

void UMaterialExpressionPreviousFrameSwitch::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Used to manually provide expressions for motion vector generation caused by changes in world position offset between frames."), 40, OutToolTip);
}

FName UMaterialExpressionPreviousFrameSwitch::GetInputName(int32 InputIndex) const
{
	if (InputIndex == 0)
	{
		return TEXT("Current Frame");
	}
	else
	{
		return TEXT("Previous Frame");
	}
}

EMaterialValueType UMaterialExpressionPreviousFrameSwitch::GetInputValueType(int32 InputIndex)
{
	return MCT_Unknown;
}

void UMaterialExpressionPreviousFrameSwitch::Build(FMaterialEmitter& Em)
{
	using MIR::FValueRef;

	FValueRef CurrentFrameValue;
	FValueRef PreviousFrameValue;
	if (Em.IsCompatibilityMode())
	{
		// Compatibility mode: legacy silently drops unconnected nodes instead of erroring.  Because this is passed through Em.Branch
		// below, we need to return zero instead of Poison, because the latter will eliminate connected nodes paired with unconnected, by
		// forcing the entire Branch result to Poison.  This won't necessarily produce identical results if fed through downstream math,
		// but works for the sample material where the error was produced, where it's connected directly to a material output.  To make
		// this work identically, we would need to separately translate entire material outputs for each previous frame state (where a
		// switch is present), as the legacy translator does, and adding that doesn't seem worthwhile to solve this rare error.
		CurrentFrameValue = Em.TryInput(&CurrentFrame);
		PreviousFrameValue = Em.TryInput(&PreviousFrame);
		CurrentFrameValue = CurrentFrameValue ? CurrentFrameValue : Em.ConstantZero(MIR::EScalarKind::Float);
		PreviousFrameValue = PreviousFrameValue ? PreviousFrameValue : Em.ConstantZero(MIR::EScalarKind::Float);
	}
	else
	{
		CurrentFrameValue = Em.Input(&CurrentFrame);
		PreviousFrameValue = Em.Input(&PreviousFrame);
	}
	UE_MIR_CHECK(Em, CurrentFrameValue, PreviousFrameValue);

	Em.Output(0, Em.Branch(Em.IsPreviousFrame(), PreviousFrameValue, CurrentFrameValue));
}

//
//	UMaterialExpressionVirtualTextureFeatureSwitch
//

bool UMaterialExpressionVirtualTextureFeatureSwitch::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	for (FExpressionInputIterator It{ this }; It; ++It)
	{
		if (It->GetTracedInput().Expression && It->Expression->IsResultMaterialAttributes(It->OutputIndex, RecursionGuard))
		{
			return true;
		}
	}
	return false;
}

void UMaterialExpressionVirtualTextureFeatureSwitch::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("VirtualTextureFeatureSwitch"));
}

void UMaterialExpressionVirtualTextureFeatureSwitch::Build(FMaterialEmitter& Em)
{
	// Make sure both input pins are always connected to some expression even if we don't build one.
	if (Em.IsCompatibilityMode())
	{
		UE_MIR_CHECK(Em, Em.CheckInputIsConnected(Yes, TEXT("Yes")), Em.CheckInputIsConnected(No, TEXT("No")));
	}

	Em.Output(0, Em.Input(UseVirtualTexturing(Em.GetShaderPlatform()) ? &Yes : &No));
}

//
//	UMaterialExpressionQualitySwitch
//

void UMaterialExpressionQualitySwitch::Build(FMaterialEmitter& Em)
{
	if (Em.IsCompatibilityMode())
	{
		// Make sure the default pin is always connected to some expression even if we don't build it.
		UE_MIR_CHECK(Em, Em.CheckInputIsConnected(Default, TEXT("Default")));
	}

	// Validation pass: build every connected quality input so its subgraph is type checked, then discard the results.
	if (Em.IsValidating())
	{
		for (int32 QualityIndex = 0; QualityIndex < (int32)UE_ARRAY_COUNT(Inputs); ++QualityIndex)
		{
			if (Inputs[QualityIndex].IsConnected())
			{
				(void)Em.TryInput(&Inputs[QualityIndex]);
			}
		}
	}

	EMaterialQualityLevel::Type QualityLevelToCompile = Em.GetQualityLevel();
	if (QualityLevelToCompile != EMaterialQualityLevel::Num)
	{
		check(QualityLevelToCompile < UE_ARRAY_COUNT(Inputs));

		FExpressionInput* QualityInput = &Inputs[QualityLevelToCompile];
		MIR::FValueRef Result = Em.TryInput(QualityInput);

		// Compatibility mode: like legacy, a connected input is selected even when it has no value.
		if (!Result && !Em.IsValueMissing(QualityInput, Result))
		{
			// Compatibility mode passes through invalid inputs, rather than erroring, with the exception of the error
			// at the top of this function, where nothing is connected to Default.
			Result = Em.IsCompatibilityMode() ? Em.TryInput(&Default) : Em.Input(&Default);
		}
		Em.Output(0, Result);
	}
	else
	{
		Em.Output(0, Em.IsCompatibilityMode() ? Em.TryInput(&Default) : Em.Input(&Default));
	}
}

void UMaterialExpressionQualitySwitch::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Quality Switch"));
}

void UMaterialExpressionQualitySwitch::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	FMaterialCachedExpressionData& Data = Analysis.GetData();
	const FExpressionInput DefaultInput = Default.GetTracedInput();

	for (int32 InputIndex = 0; InputIndex < EMaterialQualityLevel::Num; InputIndex++)
	{
		if (Inputs[InputIndex].IsConnected())
		{
			// We can ignore quality levels that are defined the same way as 'Default'
			// This avoids compiling a separate explicit quality level resource, that will end up exactly the same as the default resource
			const FExpressionInput Input = Inputs[InputIndex].GetTracedInput();
			if (Input.Expression != DefaultInput.Expression ||
				Input.OutputIndex != DefaultInput.OutputIndex)
			{
				Data.QualityLevelsUsed[InputIndex] = true;
			}
		}
	}
}

FName UMaterialExpressionQualitySwitch::GetInputName(int32 InputIndex) const
{
	if (InputIndex == 0)
	{
		return TEXT("Default");
	}

	return GetMaterialQualityLevelFName((EMaterialQualityLevel::Type)(InputIndex - 1));
}

bool UMaterialExpressionQualitySwitch::IsInputConnectionRequired(int32 InputIndex) const
{
	return InputIndex == 0;
}

bool UMaterialExpressionQualitySwitch::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	check(OutputIndex == 0);
	for (FExpressionInputIterator It{ this }; It; ++It)
	{
		// If there is a loop anywhere in this expression's inputs then we can't risk checking them
		if (It->Expression && It->Expression->IsResultMaterialAttributes(It->OutputIndex, RecursionGuard))
		{
			return true;
		}
	}

	return false;
}

bool UMaterialExpressionQualitySwitch::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	// Return Substrate only if all inputs are Substrate
	bool bResultSubstrateMaterial = Default.GetTracedInput().Expression && Default.GetTracedInput().Expression->IsResultSubstrateMaterial(Default.OutputIndex, RecursionGuard);
	for (int i = 0; i < EMaterialQualityLevel::Num; ++i)
	{
		bResultSubstrateMaterial = bResultSubstrateMaterial && Inputs[i].GetTracedInput().Expression && Inputs[i].GetTracedInput().Expression->IsResultSubstrateMaterial(Inputs[i].OutputIndex, RecursionGuard);
	}
	return bResultSubstrateMaterial;
}

//
//	UMaterialExpressionFeatureLevelSwitch
//

ERHIFeatureLevel::Type UMaterialExpressionFeatureLevelSwitch::GetFeatureLevelToCompile(EShaderPlatform ShaderPlatform, ERHIFeatureLevel::Type FeatureLevel)
{
	const ERHIFeatureLevel::Type FeatureLevelToCompile = MaterialTranslation::GetFeatureLevelToCompile(ShaderPlatform, FeatureLevel);
	check(FeatureLevelToCompile < UE_ARRAY_COUNT(Inputs));
	return FeatureLevelToCompile;
}

void UMaterialExpressionFeatureLevelSwitch::Build(FMaterialEmitter& Em)
{
	using MIR::FValueRef;

	FExpressionInput* FeatureInput = &Inputs[Em.GetFeatureLevelToCompile()];
	FValueRef Result = Em.TryInput(FeatureInput);
	UE_MIR_CHECK(Em, Result);

	// Compatibility mode: like legacy, a connected input is selected even when it has no value.
	if (!Result && !Em.IsValueMissing(FeatureInput, Result))
	{
		Result = Em.Input(&Default);
	}
	else if (Em.IsCompatibilityMode())
	{
		// Make sure the default pin is always connected to some expression even if we don't build it.
		UE_MIR_CHECK(Em, Em.CheckInputIsConnected(Default, TEXT("Default")));
	}

	Em.Output(0, Result);
}

void UMaterialExpressionFeatureLevelSwitch::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Feature Level Switch"));
}

FName UMaterialExpressionFeatureLevelSwitch::GetInputName(int32 InputIndex) const
{
	if (InputIndex == 0)
	{
		return TEXT("Default");
	}

	FName FeatureLevelName;
	GetFeatureLevelName((ERHIFeatureLevel::Type)(InputIndex - 1), FeatureLevelName);
	return FeatureLevelName;
}

bool UMaterialExpressionFeatureLevelSwitch::IsInputConnectionRequired(int32 InputIndex) const
{
	return InputIndex == 0;
}

bool UMaterialExpressionFeatureLevelSwitch::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	check(OutputIndex == 0);
	for (FExpressionInputIterator It{ this }; It; ++It)
	{
		// If there is a loop anywhere in this expression's inputs then we can't risk checking them
		if (It->GetTracedInput().Expression && It->Expression->IsResultMaterialAttributes(It->OutputIndex, RecursionGuard))
		{
			return true;
		}
	}

	return false;
}

void UMaterialExpressionFeatureLevelSwitch::Serialize(FStructuredArchive::FRecord Record)
{
	Super::Serialize(Record);
	FArchive& UnderlyingArchive = Record.GetUnderlyingArchive();
	UnderlyingArchive.UsingCustomVersion(FRenderingObjectVersion::GUID);

	if (UnderlyingArchive.IsLoading() && UnderlyingArchive.UEVer() < VER_UE4_RENAME_SM3_TO_ES3_1)
	{
		// Copy the ES2 input to SM3 (since SM3 will now become ES3_1 and we don't want broken content)
		Inputs[ERHIFeatureLevel::ES3_1] = Inputs[ERHIFeatureLevel::ES2_REMOVED];
	}

	if (UnderlyingArchive.CustomVer(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::RemovedSM4)
	{
		Inputs[ERHIFeatureLevel::SM4_REMOVED] = UMaterialExpressionFeatureLevelSwitch::Default;
	}
}

//
//	UMaterialExpressionDataDrivenShaderPlatformInfoSwitch
//

UMaterialExpressionDataDrivenShaderPlatformInfoSwitch::UMaterialExpressionDataDrivenShaderPlatformInfoSwitch(const FObjectInitializer& ObjectInitializer)
: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	FText NAME_Utility(LOCTEXT("Utility", "Utility"));
	MenuCategories.Add(NAME_Utility);
	bCollapsed = false;
	bContainsInvalidProperty = false;
#endif // WITH_EDITORONLY_DATA
}

TArray<FString> UMaterialExpressionDataDrivenShaderPlatformInfoSwitch::GetNameOptions() const
{
	TArray<FString> Output;
	for (const auto& DDSPINames : FGenericDataDrivenShaderPlatformInfo::PropertyToShaderPlatformFunctionMap)
	{
		Output.Add(DDSPINames.Key);
	}
	return Output;
}

static bool IsDataDrivenShaderPlatformInfoSwitchValid(TArray<FDataDrivenShaderPlatformInfoInput>& DDSPIPropertyNames)
{
	for (const FDataDrivenShaderPlatformInfoInput& DDSPIInput : DDSPIPropertyNames)
	{
		if (DDSPIInput.InputName == NAME_None)
		{
			continue;
		}

		bool PropertyExists = FGenericDataDrivenShaderPlatformInfo::PropertyToShaderPlatformFunctionMap.Find(DDSPIInput.InputName.ToString()) != nullptr;
		if (!PropertyExists)
		{
			return true;
		}
	}

	return false;
}

void UMaterialExpressionDataDrivenShaderPlatformInfoSwitch::PostLoad()
{
	Super::PostLoad();
	bContainsInvalidProperty = IsDataDrivenShaderPlatformInfoSwitchValid(DDSPIPropertyNames);
}

FExpressionInput* UMaterialExpressionDataDrivenShaderPlatformInfoSwitch::GetEffectiveInput(EShaderPlatform ShaderPlatform, FString& OutError)
{
	if (bContainsInvalidProperty || DDSPIPropertyNames.IsEmpty())
	{
		OutError = FString::Printf(TEXT("%s is using a DataDrivenShaderPlatformInfoSwitch whose condition is invalid. Default material will be used until this is fixed"), Material ? *(Material.GetName()) : TEXT("Unknown"));
		return nullptr;
	}

	check(FDataDrivenShaderPlatformInfo::IsValid(ShaderPlatform));

	bool bAllNamesAreNone = true;
	bool bCheck = true;
	for (const FDataDrivenShaderPlatformInfoInput& DDSPIInput : DDSPIPropertyNames)
	{
		if (DDSPIInput.InputName == NAME_None)
		{
			continue;
		}

		bAllNamesAreNone = false;
		bool bCheckProperty = FGenericDataDrivenShaderPlatformInfo::PropertyToShaderPlatformFunctionMap[DDSPIInput.InputName.ToString()](ShaderPlatform);
		if (DDSPIInput.PropertyCondition == EDataDrivenShaderPlatformInfoCondition::COND_True)
		{
			bCheck &= bCheckProperty;
		}
		else
		{
			bCheck &= !bCheckProperty;
		}
	}

	if (bAllNamesAreNone)
	{
		OutError = FString::Printf(TEXT("%s is using a DataDrivenShaderPlatformInfoSwitch whose condition is empty. Default material will be used until this is fixed"), Material ? *(Material.GetName()) : TEXT("Unknown"));
		return nullptr;
	}
	else if (bCheck)
	{
		return &InputTrue;
	}
	else
	{
		return &InputFalse;
	}
}

void UMaterialExpressionDataDrivenShaderPlatformInfoSwitch::Build(FMaterialEmitter& Em)
{
	FString Error;
	FExpressionInput* EffectiveInput = GetEffectiveInput(Em.GetShaderPlatform(), Error);
	if (!EffectiveInput)
	{
		UE_MIR_ERROR(Em, TEXT("%s"), *Error);
	}

	// Compatibility mode: legacy compiles the effective input without checking it is connected.
	Em.Output(0, Em.IsCompatibilityMode() ? Em.TryInput(EffectiveInput) : Em.Input(EffectiveInput));
}

void UMaterialExpressionDataDrivenShaderPlatformInfoSwitch::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("ShaderPlatformInfo Switch"));
}

bool UMaterialExpressionDataDrivenShaderPlatformInfoSwitch::IsInputConnectionRequired(int32 InputIndex) const
{
	return true;
}

FName UMaterialExpressionDataDrivenShaderPlatformInfoSwitch::GetInputName(int32 InputIndex) const
{
	TStringBuilder<128> Condition;
	bool bIsFirst = true;
	for (const FDataDrivenShaderPlatformInfoInput& DDSPIInput : DDSPIPropertyNames)
	{
		if (DDSPIInput.InputName == NAME_None)
		{
			continue;
		}

		if (!bIsFirst)
		{
			Condition.Append(TEXT(" && "));
		}

		if (DDSPIInput.PropertyCondition == EDataDrivenShaderPlatformInfoCondition::COND_False)
		{
			Condition.Append(TEXT("!"));
		}

		Condition.Append(DDSPIInput.InputName.ToString());
		bIsFirst = false;
	}

	const FString ConditionString = Condition.ToString();
	FString NegateConditionString = TEXT("!(") + ConditionString + TEXT(")");

	if (InputIndex == 0)
	{
		return *ConditionString;
	}
	else if (InputIndex == 1)
	{
		return *NegateConditionString;
	}
	return NAME_None;
}

bool UMaterialExpressionDataDrivenShaderPlatformInfoSwitch::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	check(OutputIndex == 0);
	for (FExpressionInputIterator It{ this }; It; ++It)
	{
		// If there is a loop anywhere in this expression's inputs then we can't risk checking them
		TObjectPtr<class UMaterialExpression> Expression = It->Expression;
		if (Expression && It->Expression->IsResultMaterialAttributes(It->OutputIndex, RecursionGuard))
		{
			return true;
		}
	}

	return false;
}

void UMaterialExpressionDataDrivenShaderPlatformInfoSwitch::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, DDSPIPropertyNames))
	{
		bContainsInvalidProperty = IsDataDrivenShaderPlatformInfoSwitchValid(DDSPIPropertyNames);
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

//
//	UMaterialExpressionShadingPathSwitch
//

ERHIShadingPath::Type UMaterialExpressionShadingPathSwitch::GetShadingPathToCompile(EShaderPlatform ShaderPlatform, ERHIFeatureLevel::Type FeatureLevel, EMaterialQualityLevel::Type MaterialQualityLevel)
{
	const ERHIShadingPath::Type ShadingPathToCompile = MaterialTranslation::GetShadingPathToCompile(ShaderPlatform, FeatureLevel);
	check(ShadingPathToCompile < UE_ARRAY_COUNT(Inputs));
	return ShadingPathToCompile;
}

void UMaterialExpressionShadingPathSwitch::Build(FMaterialEmitter& Em)
{
	using MIR::FValueRef;

	FExpressionInput* ShadingPathInput = &Inputs[Em.GetShadingPathToCompile()];
	FValueRef Result = Em.TryInput(ShadingPathInput);

	// Compatibility mode: like legacy, a connected input is selected even when it has no value.
	if (!Result && !Em.IsValueMissing(ShadingPathInput, Result))
	{
		Result = Em.Input(&Default);
	}
	else if (Em.IsCompatibilityMode())
	{
		// Make sure the default pin is always connected to some expression even if we don't build it.
		UE_MIR_CHECK(Em, Em.CheckInputIsConnected(Default, TEXT("Default")));
	}
	Em.Output(0, Result);
}

void UMaterialExpressionShadingPathSwitch::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Shading Path Switch"));
}

FName UMaterialExpressionShadingPathSwitch::GetInputName(int32 InputIndex) const
{
	if (InputIndex == 0)
	{
		return TEXT("Default");
	}

	FName ShadingPathName;
	GetShadingPathName((ERHIShadingPath::Type)(InputIndex - 1), ShadingPathName);
	return ShadingPathName;
}

bool UMaterialExpressionShadingPathSwitch::IsInputConnectionRequired(int32 InputIndex) const
{
	return InputIndex == 0;
}

bool UMaterialExpressionShadingPathSwitch::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	check(OutputIndex == 0);
	for (FExpressionInputIterator It{ this }; It; ++It)
	{
		// If there is a loop anywhere in this expression's inputs then we can't risk checking them
		if (It->Expression && It->Expression->IsResultMaterialAttributes(It->OutputIndex, RecursionGuard))
		{
			return true;
		}
	}

	return false;
}

bool UMaterialExpressionShadingPathSwitch::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	// Return Substrate only if all inputs are Substrate
	bool bResultSubstrateMaterial = Default.GetTracedInput().Expression && Default.GetTracedInput().Expression->IsResultSubstrateMaterial(Default.OutputIndex, RecursionGuard);
	for (int i = 0; i < ERHIShadingPath::Num; ++i)
	{
		bResultSubstrateMaterial = bResultSubstrateMaterial && Inputs[i].GetTracedInput().Expression && Inputs[i].GetTracedInput().Expression->IsResultSubstrateMaterial(Inputs[i].OutputIndex, RecursionGuard);
	}
	return bResultSubstrateMaterial;
}

//
//	UMaterialExpressionRequiredSamplersSwitch
//

void UMaterialExpressionRequiredSamplersSwitch::Build(FMaterialEmitter& Em)
{
	const EShaderPlatform ShaderPlatform = Em.GetShaderPlatform();
	const bool bCheck = RequiredSamplers <= FDataDrivenShaderPlatformInfo::GetMaxSamplers(ShaderPlatform);

	// Compatibility mode: legacy compiles the selected input without checking it is connected.
	FExpressionInput* SelectedInput = bCheck ? &InputTrue : &InputFalse;
	Em.Output(0, Em.IsCompatibilityMode() ? Em.TryInput(SelectedInput) : Em.Input(SelectedInput));
}

void UMaterialExpressionRequiredSamplersSwitch::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Required Samplers Switch"));
}

bool UMaterialExpressionRequiredSamplersSwitch::IsInputConnectionRequired(int32 InputIndex) const
{
	return true;
}

FName UMaterialExpressionRequiredSamplersSwitch::GetInputName(int32 InputIndex) const
{
	if (InputIndex == 0)
	{
		return TEXT("Within platform limit");
	}
	else if (InputIndex == 1)
	{
		return TEXT("Over platform limit");
	}
	return NAME_None;
}

bool UMaterialExpressionRequiredSamplersSwitch::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	check(OutputIndex == 0);
	for (FExpressionInputIterator It{ this }; It; ++It)
	{
		// If there is a loop anywhere in this expression's inputs then we can't risk checking them
		if (It->Expression && It->Expression->IsResultMaterialAttributes(It->OutputIndex, RecursionGuard))
		{
			return true;
		}
	}

	return false;
}

//
//	UMaterialExpressionBindlessSwitch
//

void UMaterialExpressionBindlessSwitch::Build(FMaterialEmitter& Em)
{
	using MIR::FValueRef;

	// Compatibility mode: legacy compiles the selected input unchecked, so a missing value just propagates.
	const bool bCompatibility = Em.IsCompatibilityMode();
	FValueRef OutputValue;
	switch (FShaderPlatformConfig::GetBindlessConfiguration(Em.GetShaderPlatform()))
	{
		// With RayTracing only ray tracing shaders are bindless, and the material is translated once for all shaders, so
		// take Default, like legacy, which never translates at a ray tracing frequency.
		case ERHIBindlessConfiguration::Disabled:
		case ERHIBindlessConfiguration::RayTracing:
			OutputValue = bCompatibility ? Em.TryInput(&Default) : Em.Input(&Default);
			break;
		case ERHIBindlessConfiguration::Minimal:
		case ERHIBindlessConfiguration::All:
			OutputValue = bCompatibility ? Em.TryInput(&Bindless) : Em.Input(&Bindless);
			break;
	}
	Em.Output(0, OutputValue);
}

void UMaterialExpressionBindlessSwitch::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Bindless Switch"));
}

bool UMaterialExpressionBindlessSwitch::IsInputConnectionRequired(int32 InputIndex) const
{
	return true;
}

bool UMaterialExpressionBindlessSwitch::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	check(OutputIndex == 0);
	for (FExpressionInputIterator It{ this }; It; ++It)
	{
		// If there is a loop anywhere in this expression's inputs then we can't risk checking them
		if (It->Expression && It->Expression->IsResultMaterialAttributes(It->OutputIndex, RecursionGuard))
		{
			return true;
		}
	}

	return false;
}

void UMaterialExpressionBindlessSwitch::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Allows material to define specialized behavior when being rendered with bindless enabled."), 40, OutToolTip);
}

//
//	UMaterialExpressionShaderStageSwitch
//

void UMaterialExpressionShaderStageSwitch::Build(FMaterialEmitter& Em)
{
	using MIR::FValueRef;

	FValueRef PixelValue = Em.Input(&PixelShader);
	FValueRef VertexValue = Em.Input(&VertexShader);
	UE_MIR_CHECK(Em, PixelValue, VertexValue);

	// Compatibility mode: legacy compiles only the current stage's input, so a stage with no value only affects
	// that stage. StageSwitch turns a null stage into an error reported only if that stage uses it.
	const FValueRef Value = Em.StageSwitch(VertexValue, PixelValue);
	UE_MIR_CHECK(Em, Value);
	if (Value)
	{
		Em.Output(0, Value);
	}
}

void UMaterialExpressionShaderStageSwitch::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Shader Stage Switch"));
}

void UMaterialExpressionShaderStageSwitch::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Allows material to define specialized behavior for certain shader stages."), 40, OutToolTip);
}

//
//	UMaterialExpressionReflectionCapturePassSwitch
//

void UMaterialExpressionReflectionCapturePassSwitch::Build(FMaterialEmitter& Em)
{
	MaterialTranslation::EmitExternalCodeConditionalReplace(Em, FName("ReflectionCapturePassSwitch"), Default, Reflection);
}

void UMaterialExpressionReflectionCapturePassSwitch::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Reflection Capture Pass Switch"));
}

void UMaterialExpressionReflectionCapturePassSwitch::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Allows material to define specialized behavior when being rendered into reflection capture views."), 40, OutToolTip);
}

//
//	UMaterialExpressionRayTracingQualitySwitch, UMaterialExpressionPathTracingQualitySwitch
//

static void EmitRayOrPathTracingQualitySwitch(FMaterialEmitter& Em, MIR::FValueRef IsTraced, MIR::FValueRef NormalValue, MIR::FValueRef TracedValue)
{
	if (!NormalValue && !TracedValue)
	{
		// Compatibility mode: like legacy, inputs with no value give no value.
		if (Em.IsCompatibilityMode())
		{
			return;
		}
		UE_MIR_ERROR(Em, TEXT("Neither Normal nor PathTraced inputs are provided."));
	}

	MIR::FValueRef OutputValue;
	if (!NormalValue)
	{
		OutputValue = TracedValue;
	}
	else if (!TracedValue)
	{
		OutputValue = NormalValue;
	}
	else
	{
		OutputValue = Em.Branch(IsTraced, TracedValue, NormalValue);
	}

	Em.Output(0, OutputValue);
}

void UMaterialExpressionRayTracingQualitySwitch::Build(FMaterialEmitter& Em)
{
	using MIR::FValueRef;

	FValueRef NormalValue = Em.TryInput(&Normal);
	FValueRef RayTracedValue = FDataDrivenShaderPlatformInfo::GetSupportsRayTracing(Em.GetShaderPlatform()) ? Em.TryInput(&RayTraced) : FValueRef{};
	EmitRayOrPathTracingQualitySwitch(Em, Em.IsRayTracingQuality(), NormalValue, RayTracedValue);
}

bool UMaterialExpressionRayTracingQualitySwitch::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	if (Normal.Expression)
	{
		return Normal.Expression->IsResultMaterialAttributes(OutputIndex, RecursionGuard);
	}
	return false;
}

void UMaterialExpressionRayTracingQualitySwitch::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("RayTracingQualitySwitchReplace"));
}

EMaterialValueType UMaterialExpressionRayTracingQualitySwitch::GetInputValueType(int32 InputIndex)
{
	return MCT_Unknown;
}

void UMaterialExpressionPathTracingQualitySwitch::Build(FMaterialEmitter& Em)
{
	using MIR::FValueRef;

	FValueRef NormalValue = Em.TryInput(&Normal);
	FValueRef PathTracedValue = Em.TryInput(&PathTraced);
	EmitRayOrPathTracingQualitySwitch(Em, Em.IsPathTracingQuality(), NormalValue, PathTracedValue);
}

bool UMaterialExpressionPathTracingQualitySwitch::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	if (Normal.Expression)
	{
		return Normal.Expression->IsResultMaterialAttributes(OutputIndex, RecursionGuard);
	}
	return false;
}

void UMaterialExpressionPathTracingQualitySwitch::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("PathTracingQualitySwitchReplace"));
}

EMaterialValueType UMaterialExpressionPathTracingQualitySwitch::GetInputValueType(int32 InputIndex)
{
	return MCT_Unknown;
}

//
//	UMaterialExpressionPathTracingRayTypeSwitch
//

void UMaterialExpressionPathTracingRayTypeSwitch::Build(FMaterialEmitter& Em)
{
	using MIR::FValueRef;

	FValueRef MainValue = Em.Input(&Main);
	UE_MIR_CHECK(Em, MainValue);

	// compile all arguments (its ok if some of these are not connected, the will default to using Main)
	FValueRef ShadowValue = Em.TryInput(&Shadow);
	FValueRef DiffuseValue = Em.TryInput(&IndirectDiffuse);
	FValueRef SpecularValue = Em.TryInput(&IndirectSpecular);
	FValueRef VolumeValue = Em.TryInput(&IndirectVolume);

	// The later ray types take precedence, like the legacy translator.
	using EPathTracingRayType = FMaterialEmitter::EPathTracingRayType;
	FValueRef OutputValue;
	OutputValue = Em.Branch(Em.IsPathTracingRayType(EPathTracingRayType::Shadow), ShadowValue ? ShadowValue : MainValue, MainValue);
	OutputValue = Em.Branch(Em.IsPathTracingRayType(EPathTracingRayType::IndirectDiffuse), DiffuseValue ? DiffuseValue : MainValue, OutputValue);
	OutputValue = Em.Branch(Em.IsPathTracingRayType(EPathTracingRayType::IndirectSpecular), SpecularValue ? SpecularValue : MainValue, OutputValue);
	OutputValue = Em.Branch(Em.IsPathTracingRayType(EPathTracingRayType::IndirectVolume), VolumeValue ? VolumeValue : MainValue, OutputValue);

	Em.Output(0, OutputValue);
}

bool UMaterialExpressionPathTracingRayTypeSwitch::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	// Only check the Main expression since it must be connected. If the other plugs have something else connected that is not compatible,
	// we would get an error during translation therefore it is sufficient to check the main plug only.
	if (Main.Expression)
	{
		return Main.Expression->IsResultMaterialAttributes(OutputIndex, RecursionGuard);
	}
	return false;
}

void UMaterialExpressionPathTracingRayTypeSwitch::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("PathTracingRayTypeSwitch"));
}

//
//	UMaterialExpressionSwitch
//

UMaterialExpressionSwitch::UMaterialExpressionSwitch(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Inputs.Add(FSwitchCustomInput());
	Inputs[0].InputName = TEXT("");

	bCollapsed = false;
}

void UMaterialExpressionSwitch::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(Description);
}

TArrayView<FExpressionInput*> UMaterialExpressionSwitch::GetInputsView()
{
	CachedInputs.Empty();
	CachedInputs.Reserve(2 + Inputs.Num());
	CachedInputs.Add(&SwitchValue);
	CachedInputs.Add(&Default);
	for (int32 i = 0; i < Inputs.Num(); i++)
	{
		CachedInputs.Add(&Inputs[i].Input);
	}
	return CachedInputs;
}

FExpressionInput* UMaterialExpressionSwitch::GetInput(int32 InputIndex)
{
	if (InputIndex < 0 || InputIndex > Inputs.Num() + 1)
	{
		return nullptr;
	}
	switch (InputIndex)
	{
	case 0:
		return &SwitchValue;
	case 1:
		return &Default;
	default:
		return &Inputs[InputIndex - 2].Input;
	}
}

FName UMaterialExpressionSwitch::GetInputName(int32 InputIndex) const
{
	if (InputIndex < 0 || InputIndex > Inputs.Num() + 1)
	{
		return NAME_None;
	}
	switch (InputIndex)
	{
	case 0:
		return GET_MEMBER_NAME_STRING_CHECKED(ThisClass, SwitchValue);
	case 1:
		return GET_MEMBER_NAME_STRING_CHECKED(ThisClass, Default);
	default:
		return Inputs[InputIndex - 2].InputName;
	}
}

void UMaterialExpressionSwitch::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	// strip any spaces from input name
	FProperty* PropertyThatChanged = PropertyChangedEvent.Property;
	if (PropertyThatChanged && PropertyThatChanged->GetFName() == GET_MEMBER_NAME_CHECKED(FSwitchCustomInput, InputName))
	{
		for (FSwitchCustomInput& Input : Inputs)
		{
			FString InputName = Input.InputName.ToString();
			if (InputName.ReplaceInline(TEXT(" "), TEXT("")) > 0)
			{
				Input.InputName = *InputName;
			}
		}
	}

	RebuildOutputs();

	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, Inputs))
	{
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionSwitch::RebuildOutputs()
{
	Outputs.Reset(1);
	bShowOutputNameOnPin = false;
	Outputs.Add(FExpressionOutput(TEXT("")));
}

void UMaterialExpressionSwitch::Serialize(FStructuredArchive::FRecord Record)
{
	Super::Serialize(Record);
	FArchive& UnderlyingArchive = Record.GetUnderlyingArchive();

	UnderlyingArchive.UsingCustomVersion(FRenderingObjectVersion::GUID);
	UnderlyingArchive.UsingCustomVersion(FUE5MainStreamObjectVersion::GUID);
	UnderlyingArchive.UsingCustomVersion(FNaniteResearchStreamObjectVersion::GUID);
}

MIR::FValueRef MaterialTranslation::BroadcastPrimitiveToMaterialAttributes(FMaterialEmitter& Em, MIR::FValueRef Value)
{
	using MIR::FValueRef;

	const MIR::FAggregate* MaterialAttributes = Em.GetMaterialAttributesAggregate();

	// A primitive passed through by a static switch yielding MaterialAttributes only sets BaseColor, see MaterialTranslation::RecordStaticSwitchPrimitive.
	if (const FValueRef StaticSwitchValue = MaterialTranslation::MakeStaticSwitchPrimitiveMaterialAttributes(Em, Value))
	{
		return StaticSwitchValue;
	}

	MIR::TTemporaryArray<FValueRef> SlotValues{ MaterialAttributes->Attributes.Num() };
	for (int32 i = 0; i < MaterialAttributes->Attributes.Num(); ++i)
	{
		const bool bIsCustomOutputSlot = MaterialAttributesAggregate::AttributeIndexToMaterialProperty(i) == MP_CustomOutput;
		SlotValues[i] = (MaterialAttributes->Attributes[i].Type.IsFloat() && !bIsCustomOutputSlot) ? Value : FValueRef{};
	}
	return Em.Aggregate(MaterialAttributes, {}, SlotValues);
}

static MIR::FValueRef BroadcastPrimitiveForSwitch(FMaterialEmitter& Em, MIR::FValueRef Value)
{
	return MaterialTranslation::BroadcastPrimitiveToMaterialAttributes(Em, Value);
}

void UMaterialExpressionSwitch::Build(FMaterialEmitter& Em)
{
	using MIR::FValueRef;

	FValueRef CompiledDefault = Em.InputDefaultFloat(&Default, ConstDefault);
	UE_MIR_CHECK(Em, CompiledDefault);

	// If no other inputs, just return the default
	if (Inputs.Num() == 0)
	{
		Em.Output(0, CompiledDefault);
		return;
	}

	// Only the "x" component of the switch value is used.
	FValueRef CompiledSwitchValue = Em.InputDefaultFloat(&SwitchValue, ConstSwitchValue);
	UE_MIR_CHECK(Em, CompiledSwitchValue);

	// Compatibility mode: like legacy, a connected input with no value gives the switch no value.
	if (!CompiledDefault || !CompiledSwitchValue)
	{
		return;
	}

	if (CompiledSwitchValue->Type.IsVector())
	{
		CompiledSwitchValue = Em.Subscript(CompiledSwitchValue, 0);
	}

	// Compile the inputs.
	TArray<FValueRef> CompiledInputs;
	CompiledInputs.SetNumUninitialized(Inputs.Num());

	for (int32 i = 0; i < Inputs.Num(); i++)
	{
		CompiledInputs[i] = Em.Input(&Inputs[i].Input);
		UE_MIR_CHECK(Em, CompiledInputs[i]);	// Make sure inputs are connected.
		if (!CompiledInputs[i])
		{
			return;
		}
	}

	// Compatibility mode: the legacy translator compiles the switch once per material attribute, so when mixed with
	// MaterialAttributes inputs a primitive input stands in for every attribute.
	if (Em.IsCompatibilityMode())
	{
		bool bHasMaterialAttributesInput = Em.IsMaterialAttributes(CompiledDefault->Type);
		for (const FValueRef& CompiledInput : CompiledInputs)
		{
			bHasMaterialAttributesInput |= Em.IsMaterialAttributes(CompiledInput->Type);
		}

		if (bHasMaterialAttributesInput)
		{
			if (CompiledDefault->Type.IsPrimitive())
			{
				CompiledDefault = BroadcastPrimitiveForSwitch(Em, CompiledDefault);
			}
			for (FValueRef& CompiledInput : CompiledInputs)
			{
				if (CompiledInput->Type.IsPrimitive())
				{
					CompiledInput = BroadcastPrimitiveForSwitch(Em, CompiledInput);
				}
			}
		}
	}

	// Get common type of inputs.  Done as a separate loop, to avoid spurious errors for unconnected inputs, which otherwise also produce "No common type" errors.
	MIR::FType CommonType = CompiledDefault->Type;
	for (int32 i = 0; i < Inputs.Num(); i++)
	{
		UE_MIR_CHECK(Em, Em.GetCommonType(CommonType, CompiledInputs[i]->Type, CommonType));	// Make sure inputs have a valid common type.
	}

	// If the switch value is a constant, we can directly pass the corresponding input as the result.
	const MIR::FConstant* CompiledSwitchValueConstant = CompiledSwitchValue->As<MIR::FConstant>();
	if (CompiledSwitchValueConstant)
	{
		int32 InputIndex = 0;
		switch (CompiledSwitchValue->Type.AsPrimitive()->ScalarKind)
		{
		case MIR::EScalarKind::Boolean:	InputIndex = CompiledSwitchValueConstant->Boolean ? 1 : 0;  break;
		case MIR::EScalarKind::Integer:		InputIndex = CompiledSwitchValueConstant->Integer;  break;
		case MIR::EScalarKind::Float:	InputIndex = FMath::FloorToInt(CompiledSwitchValueConstant->Float);  break;
		case MIR::EScalarKind::Double:	InputIndex = (int32)FMath::FloorToInt(CompiledSwitchValueConstant->Double);  break;
		default:  UE_MIR_UNREACHABLE();
		}

		if (Inputs.IsValidIndex(InputIndex))
		{
			Em.Output(0, Em.Cast(CompiledInputs[InputIndex], CommonType));
		}
		else
		{
			Em.Output(0, Em.Cast(CompiledDefault, CommonType));
		}
		return;
	}

	// Floor the switch value if it's a float, to prepare for comparisons.
	if (CompiledSwitchValue->Type.IsAnyFloat())
	{
		CompiledSwitchValue = Em.Floor(CompiledSwitchValue);
	}

	// Generate a switch statement as a chain of if..else branches.  We scan backwards, so the comparisons end up in order,
	// factoring in that each Branch is a parent of the previous Branch, and so the last Branch added is the first that gets
	// executed.  The first previous Branch (final else case) starts out as the default.
	FValueRef PreviousBranch = Em.Cast(CompiledDefault, CommonType);

	for (int32 i = Inputs.Num() - 1; i >= 0; i--)
	{
		PreviousBranch = Em.Branch(Em.Equals(CompiledSwitchValue, Em.ConstantInt(i)), Em.Cast(CompiledInputs[i], CommonType), PreviousBranch);
	}

	Em.Output(0, PreviousBranch);
}


#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
