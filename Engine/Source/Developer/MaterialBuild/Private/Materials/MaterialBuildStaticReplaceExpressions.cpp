// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The static bool, static switch, static component mask and replace expression classes the cooker of a game without Engine loads.
// Their legacy translation is in Engine, in overrides of FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionGIReplace.h"
#include "Materials/MaterialExpressionLightmassReplace.h"
#include "Materials/MaterialExpressionMaterialProxyReplace.h"
#include "Materials/MaterialExpressionNaniteReplace.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureReplace.h"
#include "Materials/MaterialExpressionShadowReplace.h"
#include "Materials/MaterialExpressionStaticBool.h"
#include "Materials/MaterialExpressionStaticBoolParameter.h"
#include "Materials/MaterialExpressionStaticComponentMaskParameter.h"
#include "Materials/MaterialExpressionStaticSwitch.h"
#include "Materials/MaterialExpressionStaticSwitchParameter.h"

#if WITH_EDITOR
#include "DataDrivenShaderPlatformInfo.h"
#include "MaterialValueType.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialParameters.h"
#include "Materials/Translation/MaterialCompatibility.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialExpressionHelpers.h"
#include "RenderUtils.h"

// Compatibility mode matches legacy CompileStaticSwitchBranch.
// When a static switch yields MaterialAttributes but its active branch is a non-MaterialAttributes value, legacy compiles the
// attribute defaults for everything but BaseColor while a MaterialAttributes consumer compiles it per attribute.
// Broadcast instead, a 0 would mark Displacement as used while legacy and the cached expression data see it as unset.
// The value is passed through unchanged and only recorded, BroadcastPrimitiveToMaterialAttributes applies the rule.
static MIR::FValueRef CompileStaticSwitchActiveBranch(FMaterialEmitter& Em, UMaterialExpression* InSwitchExpression, MIR::FValueRef InActiveValue)
{
	if (!Em.IsCompatibilityMode() || !InActiveValue || !InActiveValue->Type.IsPrimitive() || !InSwitchExpression->IsResultMaterialAttributes(0, {}))
	{
		return InActiveValue;
	}

	MaterialTranslation::RecordStaticSwitchPrimitive(Em, InActiveValue);
	return InActiveValue;
}

// Like the legacy DynamicBranch, an arm with no value falls back to the other one.
static MIR::FValueRef EmitDynamicBranchCompat(FMaterialEmitter& Em, MIR::FValueRef Condition, MIR::FValueRef AValue, MIR::FValueRef BValue)
{
	if (!AValue)
	{
		return BValue;
	}
	if (!BValue)
	{
		return AValue;
	}
	return Em.Branch(Condition, AValue, BValue);
}

UMaterialExpressionStaticBool::UMaterialExpressionStaticBool(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bHidePreviewWindow = true;
}

void UMaterialExpressionStaticBool::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Static Bool ") + (Value ? TEXT("(True)") : TEXT("(False)")));
}

void UMaterialExpressionStaticBool::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.ConstantBool(Value));
}

UMaterialExpressionStaticBoolParameter::UMaterialExpressionStaticBoolParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bHidePreviewWindow = true;
}

void UMaterialExpressionStaticBoolParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString::Printf(TEXT("Static Bool Param (%s)"), (DefaultValue ? TEXT("True") : TEXT("False"))));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

bool UMaterialExpressionStaticBoolParameter::SetParameterValue(FName InParameterName, bool InValue, FGuid InExpressionGuid, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (InParameterName == ParameterName)
	{
		if (DefaultValue != InValue)
		{
			DefaultValue = InValue;
			if (!EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::NoUpdateExpressionGuid))
			{
				ExpressionGUID = InExpressionGuid;
			}
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
			{
				UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, DefaultValue));
			}
		}
		return true;
	}

	return false;
}

void UMaterialExpressionStaticBoolParameter::Build(FMaterialEmitter& Em)
{
	Em.Output(0, MaterialTranslation::BuildParameterValue(Em, this));
}

void UMaterialExpressionStaticComponentMaskParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	const FString Caption = FString("Mask ") + UMaterialExpressionComponentMask::GetMaskText(DefaultR, DefaultG, DefaultB, DefaultA);
	OutCaptions.Add(Caption);
}

void UMaterialExpressionStaticComponentMaskParameter::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	const FString MaskOutput = UMaterialExpressionComponentMask::GetMaskText(DefaultR, DefaultG, DefaultB, DefaultA);

	OutToolTip.Add(TEXT("Outputs the selected channels."));
	OutToolTip.Add(TEXT("Note: This DOES create new permutations."));
	OutToolTip.Add(FString::Printf(TEXT("Current output: %s "), *MaskOutput));
}

bool UMaterialExpressionStaticComponentMaskParameter::SetParameterValue(FName InParameterName, bool InR, bool InG, bool InB, bool InA, FGuid InExpressionGuid, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (InParameterName == ParameterName)
	{
		const bool bHasRChanged = (DefaultR != InR);
		const bool bHasGChanged = (DefaultG != InG);
		const bool bHasBChanged = (DefaultB != InB);
		const bool bHasAChanged = (DefaultA != InA);

		if (bHasRChanged || bHasGChanged || bHasBChanged || bHasAChanged)
		{
			DefaultR = InR;
			DefaultG = InG;
			DefaultB = InB;
			DefaultA = InA;
			if (!EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::NoUpdateExpressionGuid))
			{
				ExpressionGUID = InExpressionGuid;
			}
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
			{
				if (bHasRChanged)
				{
					UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, DefaultR));
				}
				if (bHasGChanged)
				{
					UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, DefaultG));
				}
				if (bHasBChanged)
				{
					UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, DefaultB));
				}
				if (bHasAChanged)
				{
					UE::Materials::SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, DefaultA));
				}
			}
		}
		return true;
	}

	return false;
}

void UMaterialExpressionStaticComponentMaskParameter::Build(FMaterialEmitter& Em)
{
	FMaterialParameterMetadata Metadata;
	UE_MIR_CHECK(Em, MaterialTranslation::GetMaterialExpressionParameterMetadata(Em, this, Metadata));

	check(Metadata.Value.Type == EMaterialParameterType::StaticComponentMask);

	MIR::FSwizzleMask Mask;
	if (Metadata.Value.Bool[0])
	{
		Mask.Append(MIR::EVectorComponent::X);
	}
	if (Metadata.Value.Bool[1])
	{
		Mask.Append(MIR::EVectorComponent::Y);
	}
	if (Metadata.Value.Bool[2])
	{
		Mask.Append(MIR::EVectorComponent::Z);
	}
	if (Metadata.Value.Bool[3])
	{
		Mask.Append(MIR::EVectorComponent::W);
	}

	MIR::FValueRef Value = Em.Input(&Input);

	// Treat scalar input with multi-component mask as a splat.
	if (Value.IsValid() && Value->Type.IsScalar())
	{
		for (int32 Index = 0; Index < Mask.NumComponents; ++Index)
		{
			Mask.Components[Index] = MIR::EVectorComponent::X;
		}
	}

	Em.Output(0, Em.Swizzle(Value, Mask));
}

bool UMaterialExpressionStaticSwitch::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	// If there is a loop anywhere in this expression's inputs then we can't risk checking them.
	// This one is a little tricky with respect to Reroute nodes. Since we are treating a dangling reroute as an empty expression, this
	// should early out, whereas IsResultMaterialAttributes on a reroute node will return false as the
	// reroute node's input is dangling and therefore its type is unknown.
	check(OutputIndex == 0);
	if ((A.GetTracedInput().Expression && A.Expression->IsResultMaterialAttributes(A.OutputIndex, RecursionGuard)) ||
		(B.GetTracedInput().Expression && B.Expression->IsResultMaterialAttributes(B.OutputIndex, RecursionGuard)))
	{
		return true;
	}
	else
	{
		return false;
	}
}

EMaterialValueType UMaterialExpressionStaticSwitch::GetOutputValueType(int32 OutputIndex)
{
	return GetCompositeOutput(OutputIndex);
}

void UMaterialExpressionStaticSwitch::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Switch"));
}

FName UMaterialExpressionStaticSwitch::GetInputName(int32 InputIndex) const
{
	if (InputIndex == 0)
	{
		return TEXT("True");
	}
	else if (InputIndex == 1)
	{
		return TEXT("False");
	}
	else
	{
		return TEXT("Value");
	}
}

EMaterialValueType UMaterialExpressionStaticSwitch::GetInputValueType(int32 InputIndex)
{
	if (InputIndex == 0 || InputIndex == 1)
	{
		if (InputIndex == 0)
		{
			if (B.IsConnected())
			{
				return UE::Materials::GetRealInputValueType(B);
			}
		}
		else if (InputIndex == 1)
		{
			if (A.IsConnected())
			{
				return UE::Materials::GetRealInputValueType(A);
			}
		}

		return MCT_Unknown;
	}
	else
	{
		return MCT_Bool;
	}
}

bool UMaterialExpressionStaticSwitch::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	if (A.GetTracedInput().Expression && B.GetTracedInput().Expression)
	{
		return A.GetTracedInput().Expression->IsResultSubstrateMaterial(A.OutputIndex, RecursionGuard) && B.GetTracedInput().Expression->IsResultSubstrateMaterial(B.OutputIndex, RecursionGuard);
	}
	return false;
}

void UMaterialExpressionStaticSwitch::Build(FMaterialEmitter& Em)
{
	const MIR::FValueRef ConditionValue = Em.CheckIsBoolean(Em.CompileWithDefaultBool(&Value, DefaultValue));
	UE_MIR_CHECK(Em, ConditionValue);

	// Common static permutation case takes a StaticBool or a StaticBoolParameter with Dynamic=false.
	if (ConditionValue->IsA(MIR::VK_Constant))
	{
		bool bCondition;
		UE_MIR_CHECK(Em, Em.ToConstantBool(ConditionValue, bCondition));
		FExpressionInput* ActiveInput = bCondition ? &A : &B;

		const MIR::FValueRef ActiveValue = Em.IsCompatibilityMode() ? Em.TryWholeInput(ActiveInput) : Em.Input(ActiveInput);
		if (!ActiveValue)
		{
			return;
		}

		Em.Output(0, CompileStaticSwitchActiveBranch(Em, this, ActiveValue));
		return;
	}

	// Also support branching for StaticBoolParameter with Dynamic=true.
	const bool bCompatibility = Em.IsCompatibilityMode();
	const MIR::FValueRef AValue = bCompatibility ? Em.TryInput(&A) : Em.Input(&A);
	const MIR::FValueRef BValue = bCompatibility ? Em.TryInput(&B) : Em.Input(&B);

	// Strict mode will error if either case is disconnected.
	UE_MIR_CHECK(Em, AValue, BValue);

	// In compatibilty mode DynamicBranch falls back to the connected side when only one input is wired.
	// When both cases are disconnected the below evaluates to default values.
	if (!AValue)
	{
		Em.Output(0, BValue);
		return;
	}
	if (!BValue)
	{
		Em.Output(0, AValue);
		return;
	}

	Em.Output(0, Em.Branch(ConditionValue, AValue, BValue));
}

bool UMaterialExpressionStaticSwitchParameter::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	check(OutputIndex == 0);

	const bool bAIsMaterialAttributes = (A.GetTracedInput().Expression && A.Expression->IsResultMaterialAttributes(A.OutputIndex, RecursionGuard));
	const bool bBIsMaterialAttributes = (B.GetTracedInput().Expression && B.Expression->IsResultMaterialAttributes(B.OutputIndex, RecursionGuard));

	return bAIsMaterialAttributes || bBIsMaterialAttributes;
}

EMaterialValueType UMaterialExpressionStaticSwitchParameter::GetInputValueType(int32 InputIndex)
{
	if (InputIndex == 0)
	{
		if (B.IsConnected())
		{
			return UE::Materials::GetRealInputValueType(B);
		}
	}
	else if (InputIndex == 1)
	{
		if (A.IsConnected())
		{
			return UE::Materials::GetRealInputValueType(A);
		}
	}

	return MCT_Unknown;
}

EMaterialValueType UMaterialExpressionStaticSwitchParameter::GetOutputValueType(int32 OutputIndex)
{
	return GetCompositeOutput(OutputIndex);
}

void UMaterialExpressionStaticSwitchParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString::Printf(TEXT("Switch Param (%s)"), (DefaultValue ? TEXT("True") : TEXT("False"))));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

FName UMaterialExpressionStaticSwitchParameter::GetInputName(int32 InputIndex) const
{
	if (InputIndex == 0)
	{
		return TEXT("True");
	}
	else
	{
		return TEXT("False");
	}
}

bool UMaterialExpressionStaticSwitchParameter::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	if (A.GetTracedInput().Expression && B.GetTracedInput().Expression)
	{
		return A.GetTracedInput().Expression->IsResultSubstrateMaterial(A.OutputIndex, RecursionGuard) && B.GetTracedInput().Expression->IsResultSubstrateMaterial(B.OutputIndex, RecursionGuard);
	}
	return false;
}

void UMaterialExpressionStaticSwitchParameter::Build(FMaterialEmitter& Em)
{
	if (Em.IsCompatibilityMode())
	{
		UE_MIR_CHECK(Em, Em.CheckInputIsConnected(A, TEXT("A")), Em.CheckInputIsConnected(B, TEXT("B")));
	}

	MIR::FValueRef Condition = MaterialTranslation::BuildParameterValue(Em, this);
	UE_MIR_CHECK(Em, Condition);

	MIR::FValueRef Result;
	if (Condition->IsConstant())
	{
		bool bCondition;
		UE_MIR_CHECK(Em, Em.ToConstantBool(Condition, bCondition));
		const FExpressionInput* ActiveInput = bCondition ? &A : &B;
		Result = CompileStaticSwitchActiveBranch(Em, this, Em.IsCompatibilityMode() ? Em.TryWholeInput(ActiveInput) : Em.Input(ActiveInput));
	}
	else if (Em.IsCompatibilityMode())
	{
		Result = EmitDynamicBranchCompat(Em, Condition, Em.TryInput(&A), Em.TryInput(&B));
	}
	else
	{
		Result = Em.Branch(Condition, Em.Input(&A), Em.Input(&B));
	}

	Em.Output(0, Result);
}

void UMaterialExpressionGIReplace::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("GIReplace"));
}

void UMaterialExpressionGIReplace::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef DefaultValue = Em.Input(&Default);
	UE_MIR_CHECK(Em, DefaultValue);

	// Lightmass computes static indirect lighting. Otherwise StaticIndirect is unused, but still built like the legacy
	// translator does, so errors in it fail the material.
	MIR::FValueRef StaticIndirectValue = Em.InputDefault(&StaticIndirect, DefaultValue);
	if (Em.IsLightmassExport())
	{
		Em.Output(0, StaticIndirectValue);
		return;
	}

	MIR::FValueRef LocalDynamicIndirectValue = Em.InputDefault(&DynamicIndirect, DefaultValue);
	MIR::FValueRef GIReplaceStateValue = Em.GIReplaceState();

	Em.Output(0, Em.Branch(GIReplaceStateValue, LocalDynamicIndirectValue, DefaultValue));
}

void UMaterialExpressionLightmassReplace::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("LightmassReplace"));
}

void UMaterialExpressionLightmassReplace::Build(FMaterialEmitter& Em)
{
	if (Em.IsLightmassExport())
	{
		// Like the legacy translator, the Lightmass input flows out as is and the realtime one is not built, but must be connected.
		UE_MIR_CHECK(Em, Em.CheckInputIsConnected(Realtime, TEXT("Realtime")));
		Em.Output(0, Em.Input(&Lightmass));
	}
	else
	{
		MaterialTranslation::EmitExternalCodeConditionalReplace(Em, FName("LightmassReplace"), Realtime, Lightmass, MaterialTranslation::EConditionalReplaceNullInput::UseOther);
	}
}

bool UMaterialExpressionMaterialProxyReplace::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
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

void UMaterialExpressionMaterialProxyReplace::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("MaterialProxyReplace"));
}

void UMaterialExpressionMaterialProxyReplace::Build(FMaterialEmitter& Em)
{
	// Material bakes render the input meant for flattened material proxies, such as HLODs.
	Em.Output(0, Em.Input(Em.IsMaterialExport() ? &MaterialProxy : &Realtime));
}

void UMaterialExpressionNaniteReplace::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Nanite Pass Switch"));
}

void UMaterialExpressionNaniteReplace::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Allows material to define specialized behavior when being rendered with Nanite."), 40, OutToolTip);
}

void UMaterialExpressionNaniteReplace::Build(FMaterialEmitter& Em)
{
	// Legacy ignores the Nanite input on platforms without Nanite support.
	const bool bSupportsNanite = FDataDrivenShaderPlatformInfo::GetSupportsNanite(Em.GetShaderPlatform());
	MaterialTranslation::EmitExternalCodeConditionalReplace(Em, FName("NaniteReplace"), Default, Nanite,
		bSupportsNanite ? MaterialTranslation::EConditionalReplaceNullInput::NoValue : MaterialTranslation::EConditionalReplaceNullInput::UseDefault);
}

void UMaterialExpressionShadowReplace::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Shadow Pass Switch"));
}

void UMaterialExpressionShadowReplace::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Allows material to define specialized behavior when being rendered into ShadowMap."), 40, OutToolTip);
}

void UMaterialExpressionShadowReplace::Build(FMaterialEmitter& Em)
{
	MaterialTranslation::EmitExternalCodeConditionalReplace(Em, FName("ShadowReplace"), Default, Shadow);
}

bool UMaterialExpressionRuntimeVirtualTextureReplace::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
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

void UMaterialExpressionRuntimeVirtualTextureReplace::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("RuntimeVirtualTextureReplace"));
}

void UMaterialExpressionRuntimeVirtualTextureReplace::Build(FMaterialEmitter& Em)
{
	if (UseVirtualTexturing(Em.GetShaderPlatform()))
	{
		// Legacy compiles only one of the inputs depending on the pass; Default is the one outside runtime virtual texture output.
		MaterialTranslation::EmitExternalCodeConditionalReplace(Em, FName("RuntimeVirtualTextureReplace"), Default, VirtualTextureOutput, MaterialTranslation::EConditionalReplaceNullInput::UseDefault);
	}
	else
	{
		// On platforms with no virtual texture support whatsoever, we can compile out the conditional, knowing it will always be false.
		MaterialTranslation::EmitFalseConditionalReplace(Em, Default, VirtualTextureOutput);
	}
}

#endif // WITH_EDITOR
