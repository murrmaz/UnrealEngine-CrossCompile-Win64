// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/DistanceFieldTranslation.h"

#if WITH_EDITOR

#include "DataDrivenShaderPlatformInfo.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "MIR/MIRExtern.h"
#include "RenderUtils.h"

bool MaterialTranslation::IsDistanceFieldsEnabled(EShaderPlatform ShaderPlatform)
{
	return IsMobilePlatform(ShaderPlatform) ? IsMobileDistanceFieldEnabled(ShaderPlatform) : IsUsingDistanceFields(ShaderPlatform);
}

// Reports the distance field expressions on platforms without distance field support, records the use of the global
// distance field otherwise.
static void AnalyzeGlobalDistanceFieldUse(MIR::FExternAnalysisContext& Context)
{
	FMaterialModuleData& ModuleData = FMaterialModuleData::Get(*Context.Module);
	if (!FDataDrivenShaderPlatformInfo::GetSupportsDistanceFields(ModuleData.ShaderPlatform))
	{
		Context.Errorf(TEXT("Node not supported in shader platform %s. The node requires DistanceField support."), *FDataDrivenShaderPlatformInfo::GetName(ModuleData.ShaderPlatform).ToString());
		return;
	}
	ModuleData.CompilationOutput.bUsesGlobalDistanceField = true;
}

// A function of the global distance field at a world position, e.g. GetDistanceToNearestSurfaceGlobal.
struct FDistanceFieldFunctionExtern
{
	MIR::FType Type;
	const TCHAR* FunctionName;

	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name = TEXTVIEW("DistanceFieldHelper"),
			.Type = Type,
			.Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::Pure,
		};
	}

	void Analyze(MIR::FExternAnalysisContext& Context)
	{
		AnalyzeGlobalDistanceFieldUse(Context);
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << FunctionName << TEXT('(') << Printer.Arg(0) << TEXT(')');
	}

	void CopyTo(FDistanceFieldFunctionExtern& Other) const
	{
		Other.Type = Type;
		Other.FunctionName = FunctionName;
	}
};

MIR::FValueRef MaterialTranslation::EmitDistanceToNearestSurface(FMaterialEmitter& Em, MIR::FValueRef WorldPosition)
{
	return Em.Extern<FDistanceFieldFunctionExtern>({ MIR::FType::MakeFloatScalar(), TEXT("GetDistanceToNearestSurfaceGlobal") }, WorldPosition);
}

MIR::FValueRef MaterialTranslation::EmitDistanceFieldGradient(FMaterialEmitter& Em, MIR::FValueRef WorldPosition)
{
	return Em.Extern<FDistanceFieldFunctionExtern>({ MIR::FType::MakeFloatVector(3), TEXT("GetDistanceFieldGradientGlobal") }, WorldPosition);
}

struct FDistanceFieldApproxAOExtern
{
	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name  = TEXTVIEW("GlobalDistanceField"),
			.Type  = MIR::FType::MakeFloatScalar(),
			.Flags = MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
		};
	}

	void Analyze(MIR::FExternAnalysisContext& Context)
	{
		AnalyzeGlobalDistanceFieldUse(Context);
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << TEXT("CalculateDistanceFieldApproxAO($0, $1, $2, $3, $4, $5, $6)");
	}
};

MIR::FValueRef MaterialTranslation::EmitDistanceFieldApproxAO(FMaterialEmitter& Em, MIR::FValueRef WorldPosition, MIR::FValueRef Normal, MIR::FValueRef BaseDistance, MIR::FValueRef Radius, uint32 NumSteps, float StepScale)
{
	const uint32 NumStepsClamped = FMath::Clamp(NumSteps, 1u, 4u);
	const MIR::FValueRef StepScaleValue = Em.ConstantFloat(FMath::Max(StepScale, 1.0f));

	// A single step is at the base distance. The clamped number of steps is tested, so that none divides by zero.
	MIR::FValueRef StepDistance = Em.ConstantFloat(0.0f);
	MIR::FValueRef DistanceBias = BaseDistance;
	MIR::FValueRef MaxDistance = BaseDistance;
	if (NumStepsClamped > 1)
	{
		StepDistance = Em.Divide(Em.Subtract(Radius, BaseDistance), Em.Subtract(Em.Pow(StepScaleValue, Em.ConstantInt(NumStepsClamped - 1)), Em.ConstantFloat(1.0f)));
		DistanceBias = Em.Subtract(BaseDistance, StepDistance);
		MaxDistance = Radius;
	}

	return Em.Extern<FDistanceFieldApproxAOExtern>({},
		WorldPosition,
		Em.Cast(Normal ? Normal : Em.Builtin(MaterialBuiltins::VertexNormal), MIR::FType::MakeFloatVector(3)),
		Em.ConstantInt(NumStepsClamped),
		Em.Cast(StepDistance, MIR::FType::MakeFloatScalar()),
		StepScaleValue,
		Em.Cast(DistanceBias, MIR::FType::MakeFloatScalar()),
		Em.Cast(MaxDistance, MIR::FType::MakeFloatScalar()));
}

#endif // WITH_EDITOR
