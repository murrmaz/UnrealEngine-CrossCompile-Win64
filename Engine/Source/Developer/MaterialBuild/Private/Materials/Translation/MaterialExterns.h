// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR

#include "Materials/Translation/MaterialEmitter.h"
#include "MIR/MIRExtern.h"

class UMaterialParameterCollection;
struct FMaterialExposedViewPropertyMeta;
struct FMaterialExternalCodeDeclaration;

namespace MaterialTranslation::Private
{

// Shared HLSL condition snippets emitted by FMaterialEmitter and recognized by MaterialModuleIntrospection.
inline constexpr TCHAR GIReplaceStateHLSL[] = TEXT("GetGIReplaceState()");
inline constexpr TCHAR RayTracingQualitySwitchHLSL[] = TEXT("GetRayTracingQualitySwitch()");

// Extern definition that uses an FMaterialExternalCodeDeclaration from BaseMaterialBuiltins.ini.
struct FBuiltinExtern
{
	FName Name;
	const FMaterialExternalCodeDeclaration* Declaration;
	MIR::FType ReturnType{};

	FBuiltinExtern(FMaterialEmitter& InEm, FName InName);

	MIR::FExternInfo GetInfo() const;
	void Analyze(MIR::FExternAnalysisContext& Context);
	void AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage);
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
	void EmitDebugInfo(FString& Out) const;
	void CopyTo(FBuiltinExtern& Other) const;
};

// Resolved when lowering to HLSL, once the compiled shading models are known.
struct FDeferredSubsurfaceColorDefault
{
	MIR::FExternInfo GetInfo() const;
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
};

// Reads the vector of a material parameter collection at the index given by its argument.
struct FParameterCollectionVectorExtern
{
	UMaterialParameterCollection* Collection;

	// Index of the collection among the ones the material reads. Set during analysis.
	int32 AnalysisCollectionIndex;

	MIR::FExternInfo GetInfo() const;
	void Analyze(MIR::FExternAnalysisContext& Context);
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
	void CopyTo(FParameterCollectionVectorExtern& Other) const;
};

// A frontend object. Only its members are read: reaching the generated code is an error.
struct FMaterialObjectExtern
{
	FMaterialObject Object;

	MIR::FExternInfo GetInfo() const;
	void Analyze(MIR::FExternAnalysisContext& Context);
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
	void CopyTo(FMaterialObjectExtern& Other) const;
};

// True in the code computing the previous frame, false otherwise.
struct FPreviousFrameSwitchExtern
{
	MIR::FExternInfo GetInfo() const;
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
};

// Emits MaterialStoreTexCoordScale() before a texture sample when TEX_COORD_SCALE_ANALYSIS is enabled.
struct FStoreTexCoordScaleExtern
{
	MIR::FExternInfo GetInfo() const;
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
};

// Emits MaterialStoreTexSample() after a texture sample when TEX_COORD_SCALE_ANALYSIS is enabled.
struct FStoreTexSampleExtern
{
	MIR::FExternInfo GetInfo() const;
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
};

struct FTexCoord
{
	int32 Index;

	MIR::FExternInfo GetInfo() const;
	void AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage);
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
};

// Pass-through marker extern whose Analyze callback flags the module as potentially manipulating texture coordinates.
struct FPotentiallyManipulatedTexCoordMarker
{
	MIR::FType SourceType;

	MIR::FExternInfo GetInfo() const;
	void Analyze(MIR::FExternAnalysisContext& Context);
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
	void CopyTo(FPotentiallyManipulatedTexCoordMarker& Other) const;
};

struct FLocalPosition
{
	bool bLocalOriginIsInstance;
	bool bIncludeOffsets;

	MIR::FExternInfo GetInfo() const;
	void AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage);
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
};

struct FWorldPosition
{
	EWorldPositionIncludedOffsets WorldPositionShaderOffset;

	MIR::FExternInfo GetInfo() const;
	void Analyze(MIR::FExternAnalysisContext& Context);
	void AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage);
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
};

struct FActorAndObjectPositionExtern
{
	FMaterialEmitter::EActorOrObjectPosition Mode;
	bool bIsAbsolute;

	FActorAndObjectPositionExtern(FMaterialEmitter::EActorOrObjectPosition InMode, bool bInIsAbsolute)
		: Mode{ InMode }
		, bIsAbsolute{ bInIsAbsolute }
	{}

	MIR::FExternInfo GetInfo() const;
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
	void EmitDebugInfo(FString& Out) const;
	void CopyTo(FActorAndObjectPositionExtern& Other) const;
};

struct FViewPropertyExtern
{
	const FMaterialExposedViewPropertyMeta* PropertyMeta;
	bool bInvProperty;
	MIR::FType Type;

	MIR::FExternInfo GetInfo() const;
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
	void CopyTo(FViewPropertyExtern& Other) const;
};

// The fade of the primitive culled by distance, which makes the material read it.
struct FDistanceCullFadeExtern
{
	MIR::FExternInfo GetInfo() const;
	void Analyze(MIR::FExternAnalysisContext& Context);
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
};

struct FSpeedTreeExtern
{
	bool bAccurateWindVelocities;

	MIR::FExternInfo GetInfo() const;
	void Analyze(MIR::FExternAnalysisContext& Context);
	void AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage);
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
};

struct FShadingModelExtern
{
	EMaterialShadingModel Id;

	MIR::FExternInfo GetInfo() const;
	void Analyze(MIR::FExternAnalysisContext& Context);
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
};

struct FDynamicParameterExtern
{
	FVector4f Default;
	uint32 ParameterIndex;

	MIR::FExternInfo GetInfo() const;
	void Analyze(MIR::FExternAnalysisContext& Context);
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
	void EmitDebugInfo(FString& Out) const;
	void CopyTo(FDynamicParameterExtern& Other) const;
};

struct FCustomPrimitiveExtern
{
	int32 Index;

	MIR::FExternInfo GetInfo() const;
	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const;
	void EmitDebugInfo(FString& Out) const;
};

} // namespace MaterialTranslation::Private

#endif // WITH_EDITOR
