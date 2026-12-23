// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The distance field expression classes the cooker of a game without Engine loads. Their legacy translation is in Engine, in overrides of
// FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionDistanceFieldApproxAO.h"
#include "Materials/MaterialExpressionDistanceFieldGradient.h"
#include "Materials/MaterialExpressionDistanceToNearestSurface.h"

#if WITH_EDITOR
#include "DistanceFieldSupport.h"
#include "HAL/IConsoleManager.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/Translation/DistanceFieldTranslation.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialTranslationQueries.h"
#include "MIR/MIREmitter.h"
#include "RenderUtils.h"
#include "RHIShaderPlatform.h"

#define LOCTEXT_NAMESPACE "MaterialExpression"

using MIR::FValueRef;

//
//	UMaterialExpressionDistanceToNearestSurface
//
FName UMaterialExpressionDistanceToNearestSurface::GetInputName(int32 InputIndex) const
{
	if (GetInput(InputIndex) == &Position)
	{
		return MaterialTranslation::GetWorldPositionInputName(WorldPositionOriginType);
	}

	return Super::GetInputName(InputIndex);
}

void UMaterialExpressionDistanceToNearestSurface::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, WorldPositionOriginType))
	{
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionDistanceToNearestSurface::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("DistanceToNearestSurface"));
}

// Why the global distance field may not be built for a material that samples it, or empty if it should be.  A simplified mirror of the
// renderer's ShouldPrepareGlobalDistanceField taking into account CVars only, ignoring specifics of the platform and what's in the Scene
// (no Scene is available here).
static FText GetGlobalDistanceFieldConfigurationWarning()
{
	static const IConsoleVariable* CVarGlobalDistanceField = IConsoleManager::Get().FindConsoleVariable(TEXT("r.AOGlobalDistanceField"));
	static const IConsoleVariable* CVarNecessityCheck = IConsoleManager::Get().FindConsoleVariable(TEXT("r.AOGlobalDistanceField.NecessityCheck"));
	static const IConsoleVariable* CVarGIMethod = IConsoleManager::Get().FindConsoleVariable(TEXT("r.DynamicGlobalIlluminationMethod"));
	static const IConsoleVariable* CVarReflectionMethod = IConsoleManager::Get().FindConsoleVariable(TEXT("r.ReflectionMethod"));
	static const IConsoleVariable* CVarLumenHardwareRayTracing = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Lumen.HardwareRayTracing"));
	static const IConsoleVariable* CVarDistanceFieldAO = IConsoleManager::Get().FindConsoleVariable(TEXT("r.DistanceFieldAO"));
	static const IConsoleVariable* CVarAOQuality = IConsoleManager::Get().FindConsoleVariable(TEXT("r.AOQuality"));
	static const IConsoleVariable* CVarAOApplyToStaticIndirect = IConsoleManager::Get().FindConsoleVariable(TEXT("r.AOApplyToStaticIndirect"));

	auto GetInt = [](const IConsoleVariable* CVar) { return CVar ? CVar->GetInt() : 0; };

	if (!DoesProjectSupportDistanceFields())
	{
		return LOCTEXT("GlobalDistanceFieldNoProjectSupport", "Mesh distance fields are disabled for this project (r.GenerateMeshDistanceFields 0)");
	}

	if (GetInt(CVarGlobalDistanceField) == 0)
	{
		return LOCTEXT("GlobalDistanceFieldDisabled", "Global distance field is disabled (r.AOGlobalDistanceField 0)");
	}

	// Any nonzero necessity check builds it for materials that use it.
	if (GetInt(CVarNecessityCheck) != 0)
	{
		return FText::GetEmpty();
	}

	// Lumen builds it for software ray tracing.  Must match the conditions of Lumen::UseHardwareRayTracing(), as in FPrimitiveSceneProxy::UpdateVisibleInLumenScene.
	const bool bLumenGI = GetInt(CVarGIMethod) == 1;
	const bool bLumen = bLumenGI || GetInt(CVarReflectionMethod) == 1;
	bool bLumenUsesHardwareRayTracing = false;
#if RHI_RAYTRACING
	bLumenUsesHardwareRayTracing = IsRayTracingEnabled(GMaxRHIShaderPlatform)
		&& CanUseInlineRayTracing(GMaxRHIShaderPlatform)
		&& GetInt(CVarLumenHardwareRayTracing) != 0;
#endif
	if (bLumen && !bLumenUsesHardwareRayTracing)
	{
		return FText::GetEmpty();
	}

	// Distance field AO builds it, but doesn't run alongside Lumen GI.
	if (!bLumenGI && GetInt(CVarDistanceFieldAO) != 0 && GetInt(CVarAOQuality) >= 1)
	{
		if (GetInt(CVarAOApplyToStaticIndirect) != 0)
		{
			return FText::GetEmpty();
		}
		return LOCTEXT("GlobalDistanceFieldNeedsDFAO", "Only renders in Scenes with Distance Field AO and a Skylight\nConsider 'r.AOGlobalDistanceField.NecessityCheck 1' (or 2)");
	}

	return LOCTEXT("GlobalDistanceFieldNeedsSoftwareLumenOrDFAO", "Only renders in Scenes with software Lumen, or Distance Field AO and a Skylight\nConsider 'r.AOGlobalDistanceField.NecessityCheck 1' (or 2)");
}

FText UMaterialExpressionDistanceToNearestSurface::GetConfigurationWarning() const
{
	return GetGlobalDistanceFieldConfigurationWarning();
}

//
//	UMaterialExpressionDistanceFieldGradient
//
FName UMaterialExpressionDistanceFieldGradient::GetInputName(int32 InputIndex) const
{
	if (GetInput(InputIndex) == &Position)
	{
		return MaterialTranslation::GetWorldPositionInputName(WorldPositionOriginType);
	}

	return Super::GetInputName(InputIndex);
}

void UMaterialExpressionDistanceFieldGradient::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, WorldPositionOriginType))
	{
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionDistanceFieldGradient::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("DistanceFieldGradient"));
}

//
//	UMaterialExpressionDistanceFieldApproxAO
//
FName UMaterialExpressionDistanceFieldApproxAO::GetInputName(int32 InputIndex) const
{
	if (GetInput(InputIndex) == &Position)
	{
		return MaterialTranslation::GetWorldPositionInputName(WorldPositionOriginType);
	}

	return Super::GetInputName(InputIndex);
}

void UMaterialExpressionDistanceFieldApproxAO::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, WorldPositionOriginType))
	{
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionDistanceFieldApproxAO::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("DistanceFieldApproxAO"));
}

void UMaterialExpressionDistanceFieldApproxAO::Build(FMaterialEmitter& Em)
{
	FValueRef PositionInputValue = Em.TryInput(&Position);

	// Compatibility mode: a connected position with no value gives no value, like legacy INDEX_NONE.
	if (Em.IsValueMissing(&Position, PositionInputValue))
	{
		return;
	}

	const FValueRef PositionValue = Em.WorldPositionOrDefault(PositionInputValue, WorldPositionOriginType);
	const FValueRef NormalValue = Em.TryInput(&Normal);
	if (Em.IsValueMissing(&Normal, NormalValue))
	{
		return;
	}
	const FValueRef BaseDistanceValue = Em.InputDefaultFloat(&BaseDistance, BaseDistanceDefault);
	// A single step doesn't reach the radius.
	const FValueRef RadiusValue = FMath::Clamp(NumSteps, 1u, 4u) > 1 ? Em.InputDefaultFloat(&Radius, RadiusDefault) : FValueRef{};
	Em.Output(0, MaterialTranslation::EmitDistanceFieldApproxAO(Em, PositionValue, NormalValue, BaseDistanceValue, RadiusValue, NumSteps, StepScaleDefault));
}

// Position defaults to the pixel's.
static void EmitDistanceFieldExpression(FMaterialEmitter& Em, FExpressionInput& Position, EPositionOrigin WorldPositionOriginType, FValueRef (*Function)(FMaterialEmitter&, FValueRef))
{
	FValueRef PositionInputValue = Em.TryInput(&Position);

	// Compatibility mode: a connected position with no value gives no value, like legacy INDEX_NONE.
	if (Em.IsValueMissing(&Position, PositionInputValue))
	{
		return;
	}
	Em.Output(0, Function(Em, Em.WorldPositionOrDefault(PositionInputValue, WorldPositionOriginType)));
}

void UMaterialExpressionDistanceFieldGradient::Build(FMaterialEmitter& Em)
{
	EmitDistanceFieldExpression(Em, Position, WorldPositionOriginType, &MaterialTranslation::EmitDistanceFieldGradient);
}

void UMaterialExpressionDistanceToNearestSurface::Build(FMaterialEmitter& Em)
{
	EmitDistanceFieldExpression(Em, Position, WorldPositionOriginType, &MaterialTranslation::EmitDistanceToNearestSurface);
}

#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
