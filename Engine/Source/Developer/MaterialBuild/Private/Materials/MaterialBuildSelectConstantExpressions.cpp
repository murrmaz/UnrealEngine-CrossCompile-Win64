// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The selection (If, IfThenElse, Clip, InverseLinearInterpolate), constant (Constant2Vector, Constant4Vector,
// ConstantBiasScale, GenericConstant, ConstantDouble) and Loop expression classes the cooker of a game without Engine loads.
// Their legacy translation is in Engine, in overrides of FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionClip.h"
#include "Materials/MaterialExpressionConstant2Vector.h"
#include "Materials/MaterialExpressionConstant4Vector.h"
#include "Materials/MaterialExpressionConstantBiasScale.h"
#include "Materials/MaterialExpressionGenericConstant.h"
#include "Materials/MaterialExpressionIf.h"
#include "Materials/MaterialExpressionIfThenElse.h"
#include "Materials/MaterialExpressionInverseLinearInterpolate.h"
#include "Materials/MaterialExpressionLoop.h"

#if WITH_EDITOR
#include "Materials/Material.h"
#include "Materials/MaterialCookDeterminism.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/MaterialExpressionUtils.h"
#include "Materials/MaterialFunction.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialTranslationQueries.h"
#include "MaterialShared.h"
#include "MaterialValueType.h"
#include "MIR/MIRExtern.h"
#include "MIR/MIRValues.h"
#include "Shader/ShaderValueCodegen.h"
#include "UObject/Package.h"

#define LOCTEXT_NAMESPACE "MaterialExpression"

namespace MaterialExpressionLoop
{
	// Returns the loop with the given GUID among Expressions, or null.
	template <typename TExpressions>
	static UMaterialExpressionLoop* FindLoop(const FGuid& LoopGuid, const TExpressions& Expressions, const UMaterialExpressionLoop* Excluded = nullptr)
	{
		for (UMaterialExpression* Expression : Expressions)
		{
			UMaterialExpressionLoop* Loop = Cast<UMaterialExpressionLoop>(Expression);
			if (Loop && Loop != Excluded && Loop->LoopGuid == LoopGuid)
			{
				return Loop;
			}
		}
		return nullptr;
	}

	// Returns the loop with the given GUID in the material or function owning Expression, or null.
	static UMaterialExpressionLoop* FindLoopInOwner(const FGuid& LoopGuid, const UMaterialExpression* Expression, const UMaterialExpressionLoop* Excluded = nullptr)
	{
		if (Expression->Material)
		{
			return FindLoop(LoopGuid, Expression->Material->GetPartial<FMaterialBuildData>().GetExpressions(), Excluded);
		}
		if (Expression->Function)
		{
			return FindLoop(LoopGuid, Expression->Function->GetExpressions(), Excluded);
		}
		return nullptr;
	}
}

// If

void UMaterialExpressionIf::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("If"));
}

EMaterialValueType UMaterialExpressionIf::GetInputValueType(int32 InputIndex)
{
	// First two inputs are always float
	if (InputIndex == 0 || InputIndex == 1)
	{
		return static_cast<EMaterialValueType>(MCT_MaterialAttributes | MCT_Numeric | MCT_ShadingModel | MCT_StaticBool | MCT_Bool);
	}

	return MCT_Unknown;
}

bool UMaterialExpressionIf::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	if ((AGreaterThanB.GetTracedInput().Expression && AGreaterThanB.Expression->IsResultMaterialAttributes(AGreaterThanB.OutputIndex, RecursionGuard))
		&& (!AEqualsB.GetTracedInput().Expression || AEqualsB.Expression->IsResultMaterialAttributes(AEqualsB.OutputIndex, RecursionGuard))
		&& (ALessThanB.GetTracedInput().Expression && ALessThanB.Expression->IsResultMaterialAttributes(ALessThanB.OutputIndex, RecursionGuard))
		)
	{
		return true;
	}
	else
	{
		return false;
	}
}

void UMaterialExpressionIf::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef AValue = Em.CompileWithDefaultFloat(&A, 0.f);
	MIR::FValueRef BValue = Em.CompileWithDefaultFloat(&B, ConstB);
	MIR::FValueRef AGreaterThanBValue = Em.CompileWithDefaultFloat(&AGreaterThanB, 0.f);
	MIR::FValueRef AEqualsBValue = Em.TryInput(&AEqualsB);
	MIR::FValueRef ALessThanBValue = Em.CompileWithDefaultFloat(&ALessThanB, 0.f);

	// Compatibility mode: the legacy translator accepts bool A and B, which HLSL promotes to 0/1 in the comparisons below.
	if (Em.IsCompatibilityMode())
	{
		for (MIR::FValueRef* Operand : { &AValue, &BValue })
		{
			if (Operand->IsNotPoison() && (*Operand)->Type.IsBoolean())
			{
				*Operand = Operand->To(Em.CastToFloatKind(*Operand));
			}
		}
	}

	// The result width comes from the widest result arm input.
	// But legacy sizes the result from the greater and less arms only and casts the equals arm to that type.
	// So in compatibility mode the equals arm does not widen the result.
	const bool bEqualsArmSetsWidth = !Em.IsCompatibilityMode();
	int32 ResultNumComponents = 0;
	for (MIR::FValueRef const& Result : { AGreaterThanBValue, ALessThanBValue, bEqualsArmSetsWidth ? AEqualsBValue : MIR::FValueRef() })
	{
		if (Result.IsValid() && Result->Type.IsPrimitive())
		{
			ResultNumComponents = FMath::Max(ResultNumComponents, Result->Type.GetPrimitive().NumComponents());
		}
	}

	// This node is componentwise so that with vector A/B we pick an arm per component.
	auto EmitSelectOrBranch = [&Em, ResultNumComponents](MIR::FValueRef Condition, MIR::FValueRef True, MIR::FValueRef False)
	{
		// Narrow a wider condition to the result width.
		if (Condition.IsValid() && Condition->Type.IsVector() && ResultNumComponents > 0
			&& Condition->Type.GetPrimitive().NumComponents() > ResultNumComponents)
		{
			Condition = Em.CastToBool(Condition, ResultNumComponents);
		}

		// A vector condition selects per component, a scalar one (including a narrowed one) branches.
		const bool bComponentwise = Condition.IsValid() && True.IsValid() && False.IsValid()
			&& Condition->Type.AsVector().IsSet() && True->Type.IsPrimitive() && False->Type.IsPrimitive();

		return bComponentwise ? Em.Select(Condition, True, False) : Em.Branch(Condition, True, False);
	};

	// Greater/less split, matching the legacy translator: select(A >= B, AGreaterThanB, ALessThanB).
	// If the equals value isn't present (see below), AGreaterThanBValue also covers the equal case.
	MIR::FValueRef AGreaterOrEqualsBConditionValue = Em.GreaterThanOrEquals(AValue, BValue);
	MIR::FValueRef OutputValue = EmitSelectOrBranch(AGreaterOrEqualsBConditionValue, AGreaterThanBValue, ALessThanBValue);

	// Equals value is optional. When present, emit it as the OUTER test with AEqualsB on the false
	// branch, to match the legacy translator: select(abs(A - B) > Threshold, greater/less, AEqualsB).
	// Note that a NaN operand makes every comparison false, so it resolves to AEqualsB.
	if (AEqualsBValue.IsValid())
	{
		// The legacy path truncates a wider vector, replicates a scalar and pads a narrower vector with zeros.
		if (!bEqualsArmSetsWidth && OutputValue.IsValid() && OutputValue->Type.IsPrimitive() && AEqualsBValue->Type.IsPrimitive())
		{
			AEqualsBValue = Em.Cast(AEqualsBValue, OutputValue->Type);
		}

		MIR::FValueRef NotAlmostEqualsConditionValue = Em.GreaterThan(Em.Abs(Em.Subtract(AValue, BValue)), Em.ConstantFloat(EqualsThreshold));
		OutputValue = EmitSelectOrBranch(NotAlmostEqualsConditionValue, OutputValue, AEqualsBValue);
	}

	Em.Output(0, OutputValue);
}

// IfThenElse

void UMaterialExpressionIfThenElse::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("If"));
}

EMaterialValueType UMaterialExpressionIfThenElse::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
		case 0: return MCT_Bool;
		case 1: return MCT_Unknown;
		case 2: return MCT_Unknown;
		default: checkNoEntry(); return {};
	}
}

EMaterialValueType UMaterialExpressionIfThenElse::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Unknown;
}

// Without this, legacy CallExpression drops the attribute from the cache key and reuses one attribute's result for all of them.
// Only the True arm decides, so shared IfThenElse subgraphs are walked along one path. Compile rejects a mismatched False arm.
bool UMaterialExpressionIfThenElse::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	return True.GetTracedInput().Expression && True.Expression->IsResultMaterialAttributes(True.OutputIndex, RecursionGuard);
}

void UMaterialExpressionIfThenElse::Build(FMaterialEmitter& Em)
{
	// Get the condition value checking it is a bool scalar
	MIR::FValueRef ConditionValue = Em.CastToBool(Em.InputDefaultBool(&Condition, false), 1);

	UE_MIR_CHECK(Em, ConditionValue); // Make sure the condition value is valid

	// Compatibility mode: a connected input with no value gives no value, like legacy INDEX_NONE.
	if (!ConditionValue)
	{
		return;
	}

	// If condition boolean is constant, select which input is active and simply
	// bypass its value to our output.
	if (MIR::FConstant* Constant = ConditionValue->As<MIR::FConstant>())
	{
		FExpressionInput* ActiveInput = Constant->Boolean ? &True : &False;
		Em.Output(0, Em.Input(ActiveInput));
		return;
	}

	// The condition isn't static; Get the true and false values.
	// If any is disconnected, the emitter will report an error.
	MIR::FValueRef ThenValue = Em.Input(&True);
	MIR::FValueRef ElseValue = Em.Input(&False);

	// Make sure both true and false inputs are defined
	UE_MIR_CHECK(Em, ThenValue, ElseValue);
	if (!ThenValue || !ElseValue)
	{
		return;
	}

	MIR::FType CommonType;
	UE_MIR_CHECK(Em, Em.GetCommonType(ThenValue->Type, ElseValue->Type, CommonType));

	// Cast the "then" and "else" values to the common type.
	ThenValue = Em.Cast(ThenValue, CommonType);
	ElseValue = Em.Cast(ElseValue, CommonType);

	// Emit the branch instruction
	MIR::FValueRef OutputValue = Em.Branch(ConditionValue, ThenValue, ElseValue);

	Em.Output(0, OutputValue);
}

// InverseLinearInterpolate

void UMaterialExpressionInverseLinearInterpolate::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("InvLerp"));
}

void UMaterialExpressionInverseLinearInterpolate::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef ValueA = Em.InputDefaultFloat(&A, ConstA);
	MIR::FValueRef ValueB = Em.InputDefaultFloat(&B, ConstB);
	MIR::FValueRef ValueC = Em.InputDefaultFloat(&Value, ConstValue);
	MIR::FValueRef Result = Em.Divide(Em.CastToFloatKind(Em.Subtract(ValueC, ValueA)), Em.CastToFloatKind(Em.Subtract(ValueB, ValueA)));
	if (bClampResult)
	{
		Result = Em.Saturate(Result);
	}
	Em.Output(0, Result);
}

// Clip

void UMaterialExpressionClip::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Clip"));
}

void UMaterialExpressionClip::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Discards the pixel when any component of Value is less than Threshold and passes Value through unchanged. Surface materials must use the Masked or a translucent blend mode. Only runs in pixel shaders: it has no effect on Nanite meshes (except translucent materials), in compute, or in ray tracing. Outside surface materials (light functions, post process) a discarded texel is simply left unwritten; output 0 instead. Separate from the material's Opacity Mask."), 40, OutToolTip);
}

void UMaterialExpressionClip::Build(FMaterialEmitter& Em)
{
	// Not Inline: the discard must run once, where it is emitted, not at every use of Value.
	struct FClipExtern
	{
		int32 NumComponents;

		MIR::FExternInfo GetInfo() const
		{
			return {
				.Name  = TEXTVIEW("Clip"),
				.Type  = MIR::FType::MakeFloatVector(NumComponents),
				.Flags = MIR::EExternFlags::PassthroughDifferentials,
			};
		}

		void Analyze(MIR::FExternAnalysisContext& Context)
		{
			FMaterialModuleData& ModuleData = FMaterialModuleData::Get(*Context.Module);
			// Opaque surfaces render depth and shadows without the material's pixel shader, so the discard would not apply there.
			if (ModuleData.MaterialDomain == MD_Surface && IsOpaqueBlendMode(ModuleData.BlendMode))
			{
				Context.Error(TEXT("Clip cannot be used in Opaque surface materials; use the Masked or a translucent blend mode."));
			}

			ModuleData.CompilationOutput.bUsesCustomHLSLPixelDiscard = true;
		}

		void AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
		{
			// Matches FHLSLMaterialTranslator::Clip; MaterialClip is a pass-through outside PIXELSHADER.
			Context.CheckStage(Stage, MIR::EStageMask::PixelAndCompute, TEXT("MaterialExpressionClip"));
		}

		void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
		{
			Printer << TEXTVIEW("MaterialClip($0, $1)");
		}
	};

	MIR::FValueRef ValueValue = Em.CheckIsScalarOrVector(Em.CastToFloatKind(Em.Input(&Value)));
	UE_MIR_CHECK(Em, ValueValue);

	// Compatibility mode: a connected input with no value gives no value, like legacy INDEX_NONE.
	if (!ValueValue)
	{
		return;
	}

	const int32 NumComponents = ValueValue->Type.AsPrimitive()->NumComponents();
	MIR::FValueRef ThresholdValue = Em.CastToFloat(Em.InputDefaultFloat(&Threshold, ConstThreshold), NumComponents);
	UE_MIR_CHECK(Em, ThresholdValue);

	Em.Output(0, Em.Extern<FClipExtern>({ NumComponents }, ValueValue, ThresholdValue));
}

// Constants

UMaterialExpressionGenericConstant::UMaterialExpressionGenericConstant(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bCollapsed = true;
#endif
}

UMaterialExpressionConstantDouble::UMaterialExpressionConstantDouble(const FObjectInitializer& ObjectInitializer) {}

void UMaterialExpressionGenericConstant::GetCaption(TArray<FString>& OutCaptions) const
{
	TStringBuilder<1024> String;
	UE::Shader::ValueToString(GetConstantValue(), UE::Shader::EValueStringFormat::Description, String);
	OutCaptions.Add(FString(String.ToView()));
}

FString UMaterialExpressionGenericConstant::GetDescription() const
{
	FString Result = FString(*GetClass()->GetName()).Mid(FCString::Strlen(TEXT("MaterialExpression")));
	Result += TEXT(" (");
	Result += Super::GetDescription();
	Result += TEXT(")");
	return Result;
}

void UMaterialExpressionGenericConstant::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef Value = Em.ConstantFromShaderValue(GetConstantValue());
	Em.Output(0, Value);
}

UMaterialExpressionConstant2Vector::UMaterialExpressionConstant2Vector(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bCollapsed = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 1, 0, 0));
#endif
}

void UMaterialExpressionConstant2Vector::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString::Printf( TEXT("%.3g,%.3g"), R, G ));
}

FString UMaterialExpressionConstant2Vector::GetDescription() const
{
	FString Result = FString(*GetClass()->GetName()).Mid(FCString::Strlen(TEXT("MaterialExpression")));
	Result += TEXT(" (");
	Result += Super::GetDescription();
	Result += TEXT(")");
	return Result;
}

void UMaterialExpressionConstant2Vector::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef Value = Em.ConstantFloat2({ R, G });
	Em.Output(0, Value);
	for (int i = 0; i < 2; ++i)
	{
		Em.Output(i + 1, Em.Subscript(Value, i));
	}
}

UMaterialExpressionConstant4Vector::UMaterialExpressionConstant4Vector(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bCollapsed = false;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("RGBA"), 1, 1, 1, 1, 1));
	Outputs.Add(FExpressionOutput(TEXT("R"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("G"), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("B"), 1, 0, 0, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("A"), 1, 0, 0, 0, 1));
	Outputs.Add(FExpressionOutput(TEXT("RGB"), 1, 1, 1, 1, 0));
	bShowOutputNameOnPin = true;
}

void UMaterialExpressionConstant4Vector::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString::Printf( TEXT("%.2g,%.2g,%.2g,%.2g"), Constant.R, Constant.G, Constant.B, Constant.A ));
}

FString UMaterialExpressionConstant4Vector::GetDescription() const
{
	FString Result = FString(*GetClass()->GetName()).Mid(FCString::Strlen(TEXT("MaterialExpression")));
	Result += TEXT(" (");
	Result += Super::GetDescription();
	Result += TEXT(")");
	return Result;
}

void UMaterialExpressionConstant4Vector::Build(FMaterialEmitter& Em)
{
	MIR::FValueRef Value = Em.ConstantFloat4(Constant);
	Em.Output(0, Value);
	for (int i = 0; i < 4; ++i)
	{
		Em.Output(i + 1, Em.Subscript(Value, i));
	}
	Em.Output(5, Em.Swizzle(Value, MIR::FSwizzleMask::XYZ()));
}

void UMaterialExpressionConstantBiasScale::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("ConstantBiasScale"));
}

void UMaterialExpressionConstantBiasScale::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.Multiply(Em.Add(Em.ConstantFloat(Bias), Em.Input(&Input)), Em.ConstantFloat(Scale)));
}

// Loop

UMaterialExpressionLoop::UMaterialExpressionLoop(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(LOCTEXT("Utility", "Utility"));
#endif
}

void UMaterialExpressionLoop::PostInitProperties()
{
	Super::PostInitProperties();
	UpdateLoopGuid(false, false);
}

void UMaterialExpressionLoop::PostLoad()
{
	Super::PostLoad();
	UpdateLoopGuid(false, false);
}

void UMaterialExpressionLoop::PostDuplicate(bool bDuplicateForPIE)
{
	Super::PostDuplicate(bDuplicateForPIE);

	// Not forced, as the material editor duplicates the material it edits and its loop iterations must keep matching.
	UpdateLoopGuid(false, true);
}

void UMaterialExpressionLoop::UpdateLoopGuid(bool bForceGeneration, bool bAllowMarkingPackageDirty)
{
	if (!GIsEditor || IsRunningGame() || GetPackage()->HasAnyPackageFlags(PKG_PlayInEditor) || IsTemplate())
	{
		return;
	}
	if (!bForceGeneration && LoopGuid.IsValid())
	{
		return;
	}

	LoopGuid = CookDeterminism::NewGuid(GetPathName(), CookDeterminism::ESeed::Loop);
	if (bAllowMarkingPackageDirty)
	{
		MarkPackageDirty();
	}
}

void UMaterialExpressionLoop::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Loop"));
}

EMaterialValueType UMaterialExpressionLoop::GetInputValueType(int32 InputIndex)
{
	return MCT_Unknown;
}

EMaterialValueType UMaterialExpressionLoop::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Unknown;
}

bool UMaterialExpressionLoop::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	// The loop has the type of its initial value.
	return Init.Expression && Init.Expression->IsResultMaterialAttributes(Init.OutputIndex, RecursionGuard);
}

void UMaterialExpressionLoop::PostCopyNode(const TArray<UMaterialExpression*>& CopiedExpressions)
{
	Super::PostCopyNode(CopiedExpressions);

	if (!MaterialExpressionLoop::FindLoopInOwner(LoopGuid, this, this))
	{
		UpdateLoopGuid(false, true);
		return;
	}

	// A copy pasted next to its original needs its own identity, which the loop iterations copied along with it follow.
	const FGuid OldLoopGuid = LoopGuid;
	UpdateLoopGuid(true, true);
	for (UMaterialExpression* Expression : CopiedExpressions)
	{
		UMaterialExpressionLoopIteration* Iteration = Cast<UMaterialExpressionLoopIteration>(Expression);
		if (Iteration && Iteration->LoopGuid == OldLoopGuid)
		{
			Iteration->SetLoop(this);
		}
	}
}

MIR::FValueRef UMaterialExpressionLoop::GetIterationValue(FMaterialEmitter& Em)
{
	if (MIR::FValue* const* EmittedIterationValue = Em.FindExpressionState<MIR::FValue*>(this))
	{
		return *EmittedIterationValue;
	}

	// The loop has the type of the connected Init, otherwise it iterates over float4 values. Its type doesn't depend on the
	// variant of the expression asking for it, so the default variant is read.
	// A pending Init reads as FInvalid, which Check returns too, so the caller's UE_MIR_CHECK defers the build.
	const MIR::FValueRef InitValue = Em.TryInput(&Init, 0);
	if (MIR::FValueRef ErrorValue = Em.Check(InitValue))
	{
		return ErrorValue;
	}

	const MIR::FValueRef IterationValue = Em.LoopIterationValue(InitValue ? InitValue->Type : MIR::FType::MakeFloatVector(4));
	Em.GetExpressionState<MIR::FValue*>(this) = IterationValue;
	return IterationValue;
}

void UMaterialExpressionLoop::Build(FMaterialEmitter& Em)
{
	const MIR::FValueRef IterationValue = GetIterationValue(Em);
	MIR::FValueRef InitValue = Em.TryInput(&Init);
	MIR::FValueRef CountValue = Em.TryInput(&Count);
	MIR::FValueRef NextValue = Em.Input(&Next);
	MIR::FValueRef ConditionValue = Em.TryInput(&Condition);
	UE_MIR_CHECK(Em, IterationValue, InitValue, CountValue, NextValue, ConditionValue);

	if (!InitValue)
	{
		InitValue = Em.ConstantFloat(ConstInit);
	}
	if (!CountValue)
	{
		CountValue = Em.ConstantInt(ConstCount);
	}

	Em.Output(0, Em.Loop(IterationValue, InitValue, CountValue, NextValue, ConditionValue));
}

// LoopIteration

UMaterialExpressionLoopIteration::UMaterialExpressionLoopIteration(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(LOCTEXT("Utility", "Utility"));

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Index")));
	Outputs.Add(FExpressionOutput(TEXT("Value")));
	bShowOutputNameOnPin = true;
#endif
}

void UMaterialExpressionLoopIteration::SetLoop(UMaterialExpressionLoop* InLoop)
{
	Loop = InLoop;
	LoopGuid = InLoop ? InLoop->LoopGuid : FGuid();
}

void UMaterialExpressionLoopIteration::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Loop Iteration"));
}

EMaterialValueType UMaterialExpressionLoopIteration::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Unknown;
}

bool UMaterialExpressionLoopIteration::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	// The iteration value has the type of the loop, while the index is an integer.
	return OutputIndex == 1 && IsValid(Loop) && Loop->IsResultMaterialAttributes(0, RecursionGuard);
}

void UMaterialExpressionLoopIteration::PostCopyNode(const TArray<UMaterialExpression*>& CopiedExpressions)
{
	Super::PostCopyNode(CopiedExpressions);

	// Prefer a loop copied along with this, then one in the graph this was pasted into.
	UMaterialExpressionLoop* FoundLoop = MaterialExpressionLoop::FindLoop(LoopGuid, CopiedExpressions);
	if (!FoundLoop)
	{
		FoundLoop = MaterialExpressionLoop::FindLoopInOwner(LoopGuid, this);
	}
	SetLoop(FoundLoop);
	MarkPackageDirty();
}

void UMaterialExpressionLoopIteration::Build(FMaterialEmitter& Em)
{
	if (!IsValid(Loop))
	{
		UE_MIR_ERROR(Em, TEXT("Loop Iteration does not reference a loop."));
	}

	const MIR::FValueRef IterationValue = Loop->GetIterationValue(Em);
	UE_MIR_CHECK(Em, IterationValue);

	Em.Output(0, Em.LoopIterationIndex(IterationValue));
	Em.Output(1, IterationValue);
}

#undef LOCTEXT_NAMESPACE
#endif // WITH_EDITOR
