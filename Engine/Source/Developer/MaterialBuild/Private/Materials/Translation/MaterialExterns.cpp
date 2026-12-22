// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/MaterialExterns.h"

#if WITH_EDITOR

#include "CustomPrimitiveData.h"
#include "MaterialDomain.h"
#include "Materials/MaterialExternalCodeRegistry.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialShaderMapKey.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialUniforms.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRValues.h"
#include "RHIStrings.h"
#include "UObject/Package.h"

/*------------------------------------------------------------------------------------------------------------------*/
/*                                      FMaterialEmitter::FExternFromInlineDecl                                     */
/*------------------------------------------------------------------------------------------------------------------*/

MIR::FExternInfo FMaterialEmitter::FExternFromInlineDecl::GetInfo() const
{
	check((Decl->CodeHLSLDDX && Decl->CodeHLSLDDY) || (!Decl->CodeHLSLDDX && !Decl->CodeHLSLDDY)); // Either both derivative snippets should be provided or neither

	// If no derivative was provided and this extern does not explicitly disallow derivatives, add the ZeroDerivatives flag
	MIR::EExternFlags Flags = Decl->Flags;
	if (!Decl->CodeHLSLDDX && (Flags & MIR::EExternFlags::NoDifferentials) == MIR::EExternFlags::None)
	{
		Flags |= MIR::EExternFlags::ZeroDifferentials;
	}

	return
	{
		.Name = TEXT("ExternFromInlineDecl"),
		.Type = Decl->Type,
		.DifferentialType = Decl->DifferentialType,
		.Flags = Flags,
		.EstimatedTextureSamples = Decl->EstimatedTextureSamples,
	};
}

void FMaterialEmitter::FExternFromInlineDecl::Analyze(MIR::FExternAnalysisContext& Context)
{
	FMaterialModuleData& ModuleData = FMaterialModuleData::Get(*Context.Module);
	// Validate this external code can be used for the current material domain. Empty list implies no restriction on material domains.
	const EMaterialDomain Domain = ModuleData.MaterialDomain;
	if ((Decl->MaterialDomainMask & (1 << (uint32)Domain)) == 0)
	{
		Context.Errorf(TEXT("Inline HLSL instruction does not support material domain '%s'."), *MaterialDomainString(Domain));
	}

	// Cast from material feature level enum to RHI feature level enum
	if (ModuleData.FeatureLevel < (ERHIFeatureLevel::Type)Decl->MinimumFeatureLevel)
	{
		FString FeatureLevelName;
		FString MinimumFeatureLevelName;
		GetFeatureLevelName(ModuleData.FeatureLevel, FeatureLevelName);
		GetFeatureLevelName((ERHIFeatureLevel::Type)Decl->MinimumFeatureLevel, MinimumFeatureLevelName);

		Context.Errorf(TEXT("Inline HLSL instruction requires feature level %s. Current feature level is %s."), *MinimumFeatureLevelName, *FeatureLevelName);
	}

	// Merge declared graph properties into every entry point: they are intrinsic to this inline HLSL instruction.
	Context.AddGraphProperties(Decl->GraphProperties);

	// Precision overrides
	if (Context.Extern_Internal)
	{
		Context.Extern_Internal->PrecisionFlags |= Decl->PrecisionFlags;
	}
}

void FMaterialEmitter::FExternFromInlineDecl::AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
{
	if (!MIR::IsStageInMask(Stage, Decl->AllowedStages))
	{
		Context.Errorf(TEXT("Inline HLSL instruction not valid in the %s stage."), MIR::LexToString(Stage));
	}
}

void FMaterialEmitter::FExternFromInlineDecl::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	switch (Printer.Differential)
	{
		case MIR::EExternDifferential::None:        Printer << Decl->CodeHLSL; break;
		case MIR::EExternDifferential::ScreenSpaceX: check(Decl->CodeHLSLDDX); Printer << Decl->CodeHLSLDDX; break;
		case MIR::EExternDifferential::ScreenSpaceY: check(Decl->CodeHLSLDDY); Printer << Decl->CodeHLSLDDY; break;
	}
}

namespace MaterialTranslation
{

static EMaterialShaderFrequency MapToMaterialShaderFrequencyOrAny(MIR::EStage Stage)
{
	switch (Stage)
	{
		case MIR::Stage_Vertex:  return EMaterialShaderFrequency::Vertex;
		case MIR::Stage_Pixel:   return EMaterialShaderFrequency::Pixel;
		case MIR::Stage_Compute: return EMaterialShaderFrequency::Compute;
	}
	return EMaterialShaderFrequency::Any;
}

// Prints "<FunctionName>(Parameters, <Arg0>, <TextureReferenceIndex>)", the index being Arg(1)'s among the material's
// referenced textures. Prints nothing without one, as the streaming build couldn't attribute the sample.
// Prints only for root uniform tables where the index is fixed. This covers every emission site.
static void PrintStreamingMarkup(MIR::FExternPrinterHLSL& Printer, TCHAR const* FunctionName)
{
	if (!GetMaterialUniformTableData(Printer).IsRoot())
	{
		return;
	}

	MIR::FValue const* Texture = Printer.Arg(1);
	const int32 TextureReferenceIndex = GetTextureReferenceIndex(*Printer.Module, Texture);
	if (TextureReferenceIndex == INDEX_NONE)
	{
		return;
	}

	Printer << FunctionName << TEXT("(Parameters, ") << Printer.Arg(0) << TEXT(", ") << TextureReferenceIndex << TEXT(")");
}

namespace Private
{

/*---------------------------------------- FBuiltinExtern ------------------------------------------*/

FBuiltinExtern::FBuiltinExtern(FMaterialEmitter& InEm, FName InName)
	: Name{ InName }
	, Declaration{ MaterialExternalCodeRegistry::Get().FindExternalCode(InName) }
{
	if (Declaration)
	{
		ReturnType = InEm.TypeFromMaterialValue(Declaration->GetReturnTypeValue());
	}
}

MIR::FExternInfo FBuiltinExtern::GetInfo() const
{
	MIR::FExternInfo Info = { .Name = TEXTVIEW("Builtin") };
	if (Declaration)
	{
		Info.Type             = ReturnType;
		Info.DifferentialType = Info.Type;
		// Use ForceInline because the ReturnType does not describe these declarations precisely enough to assume that we can declare a local of the type.
		Info.Flags            = Declaration->bIsInlined ? MIR::EExternFlags::ForceInline : MIR::EExternFlags::None;
		Info.Flags           |= Declaration->bIsPure ? MIR::EExternFlags::Pure : MIR::EExternFlags::None;
		Info.EstimatedTextureSamples = Declaration->EstimatedTextureSamples;
		Info.GraphProperties  = Declaration->bDisabledInLayers ? MIR::EGraphProperties::DisabledInLayers : MIR::EGraphProperties::None;

		switch (Declaration->Derivative)
		{
			case EDerivativeStatus::NotAware:
			case EDerivativeStatus::NotValid:
				Info.Flags |= MIR::EExternFlags::NoDifferentials;
				break;
			case EDerivativeStatus::Zero:
				Info.Flags |= MIR::EExternFlags::ZeroDifferentials;
				break;
			case EDerivativeStatus::Valid:
				break;
		}
	}
	return Info;
}

void FBuiltinExtern::Analyze(MIR::FExternAnalysisContext& Context)
{
	FMaterialModuleData& ModuleData = FMaterialModuleData::Get(*Context.Module);
	if (!Declaration)
	{
		Context.Errorf(TEXT("Internal error: Could not find external code declaration '%s'."), *Name.ToString());
		return;
	}

	if (Context.Extern_Internal)
	{
		switch (Declaration->Precision)
		{
			case EMaterialAttributePrecision::Half:
				Context.Extern_Internal->PrecisionFlags |= MIR::EPrecisionFlags::HalfRequested;
				break;
			case EMaterialAttributePrecision::Full:
				Context.Extern_Internal->PrecisionFlags |= MIR::EPrecisionFlags::FullRequested;
				break;
			default:
				break;
		}
	}

	// Validate this external code can be used for the current material domain. Empty list implies no restriction on material domains.
	if (!Declaration->Domains.IsEmpty() && Declaration->Domains.Find(ModuleData.MaterialDomain) == INDEX_NONE)
	{
		FString ErrorMessage;
		ErrorMessage.Appendf(TEXT("External code '%s' (asset: %s) is only available in the following material domains: "), *Declaration->Name.ToString(), *ModuleData.MaterialInterface->GetOutermost()->GetFName().ToString());
		for (int32 i = 0; i < Declaration->Domains.Num(); ++i)
		{
			if (i > 0)
			{
				ErrorMessage.Append(TEXT(", "));
			}
			ErrorMessage.Append(MaterialDomainString(Declaration->Domains[i]));
		}
		Context.Error(ErrorMessage);
	}

	// Cast from material feature level enum to RHI feature level enum
	ERHIFeatureLevel::Type MinimumFeatureLevel = (ERHIFeatureLevel::Type)Declaration->MinimumFeatureLevel;
	if (ModuleData.FeatureLevel < MinimumFeatureLevel)
	{
		FString FeatureLevelName;
		FString MinimumFeatureLevelName;
		GetFeatureLevelName(ModuleData.FeatureLevel, FeatureLevelName);
		GetFeatureLevelName(MinimumFeatureLevel, MinimumFeatureLevelName);

		Context.Errorf(TEXT("Node %s requires feature level %s.  Current feature level is %s."), *Name.ToString(), *MinimumFeatureLevelName, *FeatureLevelName);
	}
}

void FBuiltinExtern::AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
{
	if (!Declaration)
	{
		return;
	}

	const EMaterialShaderFrequency ShaderFrequency = MapToMaterialShaderFrequencyOrAny(Stage);
	if ((Declaration->ShaderFrequency & ShaderFrequency) == EMaterialShaderFrequency::None)
	{
		Context.Errorf(TEXT("External code declaration '%s' is not valid in the %s stage."), *Name.ToString(), MIR::LexToString(Stage));
		return;
	}

	for (const FMaterialExternalCodeEnvironmentDefine& EnvironmentDefine : Declaration->EnvironmentDefines)
	{
		if ((int32)(EnvironmentDefine.ShaderFrequency & ShaderFrequency) != 0 && EnvironmentDefine.Name.IsValid())
		{
			FMaterialModuleData::Get(*Context.Module).EnvironmentDefines.Add(EnvironmentDefine.Name);
		}
	}
}

void FBuiltinExtern::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	check(Declaration); // This should have been caught by Analyze()
	switch (Printer.Differential)
	{
		case MIR::EExternDifferential::None:        Printer << *Declaration->Definition; break;
		case MIR::EExternDifferential::ScreenSpaceX: Printer << *Declaration->DefinitionDDX; break;
		case MIR::EExternDifferential::ScreenSpaceY: Printer << *Declaration->DefinitionDDY; break;
	}
}

void FBuiltinExtern::EmitDebugInfo(FString& Out) const
{
	Out.Appendf(TEXT("Name=\"%s\""), *Name.ToString());
}

void FBuiltinExtern::CopyTo(FBuiltinExtern& Other) const
{
	Other.Name = Name;
	Other.Declaration = Declaration;
	Other.ReturnType = ReturnType;
}

/*------------------------------- FDeferredSubsurfaceColorDefault ----------------------------------*/

MIR::FExternInfo FDeferredSubsurfaceColorDefault::GetInfo() const
{
	return
	{
		.Name  = TEXTVIEW("DeferredSubsurfaceColorDefault"),
		.Type  = MIR::FType::MakeFloatVector(3),
		.Flags = MIR::EExternFlags::ForceInline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
	};
}

void FDeferredSubsurfaceColorDefault::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	const bool bTwoSidedFoliage = FMaterialModuleData::Get(*Printer.Module).ShadingModelsFromCompilation.HasShadingModel(MSM_TwoSidedFoliage);
	Printer << (bTwoSidedFoliage ? TEXTVIEW("float3(0.0, 0.0, 0.0)") : TEXTVIEW("float3(1.0, 1.0, 1.0)"));
}

/*------------------------------- FParameterCollectionVectorExtern ---------------------------------*/

MIR::FExternInfo FParameterCollectionVectorExtern::GetInfo() const
{
	return
	{
		.Name = TEXTVIEW("ParameterCollectionVector"),
		.Type = MIR::FType::MakeFloatVector(4),
		.Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
	};
}

void FParameterCollectionVectorExtern::Analyze(MIR::FExternAnalysisContext& Context)
{
	FMaterialModuleData& ModuleData = FMaterialModuleData::Get(*Context.Module);
	TArray<UMaterialParameterCollection*>& Collections = ModuleData.ParameterCollections;
	const int32 MaxNumParameterCollections = GetMaxNumParameterCollectionsPerMaterial(ModuleData.ShaderPlatform);
	AnalysisCollectionIndex = Collections.Find(Collection);
	if (AnalysisCollectionIndex == INDEX_NONE && Collections.Num() < MaxNumParameterCollections)
	{
		AnalysisCollectionIndex = Collections.Add(Collection);
	}

	if (AnalysisCollectionIndex == INDEX_NONE)
	{
		Context.Error(FString::Printf(TEXT("Material references too many MaterialParameterCollections!  A material may only reference %d different collections."), MaxNumParameterCollections));
	}
}

void FParameterCollectionVectorExtern::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	Printer << TEXTVIEW("MaterialCollection") << AnalysisCollectionIndex << TEXTVIEW(".Vectors[") << Printer.Arg(0) << TEXTVIEW("]");
}

void FParameterCollectionVectorExtern::CopyTo(FParameterCollectionVectorExtern& Other) const
{
	Other.Collection = Collection;
	Other.AnalysisCollectionIndex = AnalysisCollectionIndex;
}

/*------------------------------------- FMaterialObjectExtern --------------------------------------*/

MIR::FExternInfo FMaterialObjectExtern::GetInfo() const
{
	return { .Name = TEXTVIEW("MaterialObject"), .Type = MaterialTranslation::GetObjectType(Object.Kind), .Flags = MIR::EExternFlags::Pure };
}

void FMaterialObjectExtern::Analyze(MIR::FExternAnalysisContext& Context)
{
	const FString Name = !Object.ParameterName.IsNone() ? Object.ParameterName.ToString() : GetNameSafe(Object.Asset);
	switch (Object.Kind)
	{
		case EMaterialObject::ParameterCollection:
			Context.Errorf(TEXT("Material parameter collection '%s' has no value; read one of its parameters."), *Name);
			break;
		case EMaterialObject::MaterialCacheTag:
			Context.Errorf(TEXT("Material cache tag '%s' has no value; sample it, e.g. '%s.Sample(UV)'."), *Name, *Name);
			break;
		case EMaterialObject::RuntimeVirtualTexture:
			Context.Errorf(TEXT("Runtime virtual texture '%s' has no value; sample it, e.g. '%s.Sample(UV)'."), *Name, *Name);
			break;
		case EMaterialObject::CurveAtlasRow:
			Context.Errorf(TEXT("Curve atlas row '%s' has no value; sample it, e.g. '%s.Sample(Time)'."), *Name, *Name);
			break;
	}
}

void FMaterialObjectExtern::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	checkNoEntry();
}

void FMaterialObjectExtern::CopyTo(FMaterialObjectExtern& Other) const
{
	Other.Object = Object;
}

/*----------------------------------- FPreviousFrameSwitchExtern -----------------------------------*/

MIR::FExternInfo FPreviousFrameSwitchExtern::GetInfo() const
{
	return
	{
		.Name  = TEXTVIEW("PreviousFrameExtern"),
		.Type  = MIR::FType::MakeBoolScalar(),
		.Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::Pure,
		.GraphProperties = MIR::EGraphProperties::DisabledInLayers,
	};
}

void FPreviousFrameSwitchExtern::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	Printer << (Printer.bIsPreviousFrame ? TEXTVIEW("true") : TEXTVIEW("false"));
}

/*----------------------------------- Texture streaming externs ------------------------------------*/

MIR::FExternInfo FStoreTexCoordScaleExtern::GetInfo() const
{
	return
	{
		.Name  = TEXT("StoreTexCoordScale"),
		.Type  = MIR::FType::MakeVoid(),
		.Flags = MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
	};
}

void FStoreTexCoordScaleExtern::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	PrintStreamingMarkup(Printer, TEXT("MaterialStoreTexCoordScale"));
}

MIR::FExternInfo FStoreTexSampleExtern::GetInfo() const
{
	return
	{
		.Name  = TEXT("StoreTexSample"),
		.Type  = MIR::FType::MakeVoid(),
		.Flags = MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
	};
}

void FStoreTexSampleExtern::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	PrintStreamingMarkup(Printer, TEXT("MaterialStoreTexSample"));
}

/*------------------------------------------- FTexCoord --------------------------------------------*/

MIR::FExternInfo FTexCoord::GetInfo() const
{
	return
	{
		.Name  = TEXTVIEW("TexCoord"),
		.Type  = MIR::FType::MakeFloatVector(2),
		.Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::Pure,
	};
}

void FTexCoord::AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
{
	FMaterialModuleData& ModuleData = FMaterialModuleData::Get(*Context.Module);

	// A texcoord used only in the vertex stage does not need to cross the VS->PS boundary, so it
	// must not claim a pixel interpolant slot. Track vertex-stage usage separately so it only sizes
	// the vertex MaterialVertexParameters fetch, not the interpolated set.
	if (Stage == MIR::EStage::Stage_Vertex)
	{
		ModuleData.NumVertexTexCoords = FMath::Max(ModuleData.NumVertexTexCoords, Index + 1);
		return;
	}

	// Pixel/Compute stages: these texcoords are interpolated across the VS->PS boundary, in the vertex interpolator
	// page of the same index, and the vertex stage computes them when the material customizes them.
	ModuleData.InterpolatedTexCoordsMask |= 1u << Index;
	Context.ReserveVertexInterpolatorPage(Index);
	if (MIR::FRootOutput* CustomizedUVOutput = ModuleData.CustomizedUVOutputs[Index])
	{
		Context.MarkLive(CustomizedUVOutput);
	}
}

void FTexCoord::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	// Parameters.TexCoords<_DD?>[<Index>]
	Printer << TEXTVIEW("Parameters.TexCoords")
	        << MIR::FExternTag_IfDifferential(TEXTVIEW("_"))
	        << MIR::ExternTag_DD
	        << TEXT('[') << Index << TEXT(']');
}

/*------------------------------ FPotentiallyManipulatedTexCoordMarker -----------------------------*/

MIR::FExternInfo FPotentiallyManipulatedTexCoordMarker::GetInfo() const
{
	return
	{
		.Name  = TEXTVIEW("PotentiallyManipulatedTexCoord"),
		.Type  = SourceType,
		.Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::PassthroughDifferentials | MIR::EExternFlags::Pure,
	};
}

void FPotentiallyManipulatedTexCoordMarker::Analyze(MIR::FExternAnalysisContext& Context)
{
	FMaterialModuleData::Get(*Context.Module).bPotentiallyManipulateTexCoords = true;
}

void FPotentiallyManipulatedTexCoordMarker::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	Printer << TEXTVIEW("($0)");
}

void FPotentiallyManipulatedTexCoordMarker::CopyTo(FPotentiallyManipulatedTexCoordMarker& Other) const
{
	Other.SourceType = SourceType;
}

/*----------------------------------------- FLocalPosition -----------------------------------------*/

MIR::FExternInfo FLocalPosition::GetInfo() const
{
	return
	{
		.Name = TEXTVIEW("LocalPosition"),
		.Type = MIR::FType::MakeFloatVector(3),
		.Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::Pure,
	};
}

void FLocalPosition::AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
{
	FMaterialModuleData& ModuleData = FMaterialModuleData::Get(*Context.Module);
	if (bLocalOriginIsInstance && Stage == MIR::Stage_Pixel)
	{
		ModuleData.IntegerEnvironmentDefines.Add(TEXT("NEEDS_INSTANCE_WORLD_TO_LOCAL_PS"), 1);
	}

	if (Stage != MIR::Stage_Vertex && !bIncludeOffsets)
	{
		ModuleData.EnvironmentDefines.Add(TEXT("NEEDS_WORLD_POSITION_EXCLUDING_SHADER_OFFSETS"));
	}
}

void FLocalPosition::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	switch (Printer.Differential)
	{
		case MIR::EExternDifferential::None:
			// Format: Get[Prev]Position[Instance|Primitive]Space[_NoMaterialOffsets](Parameters)
			Printer << TEXTVIEW("Get") << MIR::ExternTag_Prev << TEXTVIEW("Position");
			Printer << (bLocalOriginIsInstance ? TEXTVIEW("Instance") : TEXTVIEW("Primitive"));
			Printer << TEXTVIEW("Space");
			if (Printer.Stage != MIR::Stage_Vertex && !bIncludeOffsets)
			{
				Printer << TEXTVIEW("_NoMaterialOffsets");
			}
			Printer << TEXTVIEW("(Parameters)");
			break;

		default:
			Printer << TEXTVIEW("mul(Parameters.WorldPosition_") << MIR::ExternTag_DD;
			if (bLocalOriginIsInstance)
			{
				Printer << TEXTVIEW(", DFToFloat3x3(GetWorldToInstanceDF(Parameters)))");
			}
			else
			{
				Printer << (Printer.bIsPreviousFrame ? TEXTVIEW(", DFToFloat3x3(GetPrevWorldToLocalDF(Parameters)))") : TEXTVIEW(", DFToFloat3x3(GetWorldToLocalDF(Parameters)))"));
			}
			break;
	}
}

/*----------------------------------------- FWorldPosition -----------------------------------------*/

MIR::FExternInfo FWorldPosition::GetInfo() const
{
	return
	{
		.Name = TEXTVIEW("WorldPosition"),
		.Type = (WorldPositionShaderOffset == WPT_Default || WorldPositionShaderOffset == WPT_ExcludeAllShaderOffsets)
		            ? MIR::FType::MakeDoubleVector(3)
		            : MIR::FType::MakeFloatVector(3),
		.Flags = MIR::EExternFlags::Pure,
	};
}

void FWorldPosition::Analyze(MIR::FExternAnalysisContext& Context)
{
	FMaterialModuleData& ModuleData = FMaterialModuleData::Get(*Context.Module);
	ModuleData.bUsesVertexPosition = true;

	// PostProcess materials reconstruct WorldPosition from SceneDepth.
	// So a WorldPosition read in a PostProcess domain implies a SceneDepth read too.
	if (ModuleData.MaterialDomain == MD_PostProcess)
	{
		ModuleData.bUsesSceneDepth = true;
	}

	ModuleData.CompilationOutput.SetIsSceneTextureUsed(PPI_SceneDepth);
}

void FWorldPosition::AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
{
	if (Stage != MIR::Stage_Vertex && (WorldPositionShaderOffset == WPT_ExcludeAllShaderOffsets || WorldPositionShaderOffset == WPT_CameraRelativeNoOffsets))
	{
		FMaterialModuleData::Get(*Context.Module).EnvironmentDefines.Add(TEXT("NEEDS_WORLD_POSITION_EXCLUDING_SHADER_OFFSETS"));
	}
}

void FWorldPosition::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	switch (Printer.Differential)
	{
		case MIR::EExternDifferential::None:
			// Format: Get[Prev][Translated]WorldPosition[_NoMaterialOffsets](Parameters)
			Printer << TEXTVIEW("Get") << MIR::ExternTag_Prev;
			if (WorldPositionShaderOffset == WPT_CameraRelative || WorldPositionShaderOffset == WPT_CameraRelativeNoOffsets)
			{
				Printer << TEXTVIEW("Translated");
			}
			Printer << TEXTVIEW("WorldPosition");
			if (Printer.Stage != MIR::Stage_Vertex && (WorldPositionShaderOffset == WPT_ExcludeAllShaderOffsets || WorldPositionShaderOffset == WPT_CameraRelativeNoOffsets))
			{
				Printer << TEXTVIEW("_NoMaterialOffsets");
			}
			Printer << TEXTVIEW("(Parameters)");
			break;

		default:
			// Camera-relative variants use float vectors others require promotion to LWC.
			if (WorldPositionShaderOffset == WPT_Default || WorldPositionShaderOffset == WPT_ExcludeAllShaderOffsets)
			{
				Printer << TEXTVIEW("WSPromote(Parameters.WorldPosition_") << MIR::ExternTag_DD << TEXT(')');
			}
			else
			{
				Printer << TEXTVIEW("Parameters.WorldPosition_") << MIR::ExternTag_DD;
			}
			break;
	}
}

/*--------------------------------- FActorAndObjectPositionExtern ----------------------------------*/

MIR::FExternInfo FActorAndObjectPositionExtern::GetInfo() const
{
	return
	{
		.Name = TEXTVIEW("ActorAndObjectPosition"),
		.Type = bIsAbsolute ? MIR::FType::MakeDoubleVector(3) : MIR::FType::MakeFloatVector(3),
		.Flags = MIR::EExternFlags::Pure,
	};
}

void FActorAndObjectPositionExtern::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	if (Printer.Differential != MIR::EExternDifferential::None)
	{
		Printer << (bIsAbsolute ? TEXTVIEW("WSPromote((MaterialFloat3)0)") : TEXTVIEW("(MaterialFloat3)0"));
		return;
	}

	// Get<Previous><Actor|Object><Translated>WorldPosition(Parameters)
	Printer << TEXTVIEW("Get");
	if (Mode == FMaterialEmitter::EActorOrObjectPosition::Actor && Printer.bIsPreviousFrame)
	{
		// Object doesn't have previous
		Printer << TEXTVIEW("Previous");
	}
	Printer << (Mode == FMaterialEmitter::EActorOrObjectPosition::Actor ? TEXTVIEW("Actor") : TEXTVIEW("Object"));
	if (!bIsAbsolute)
	{
		Printer << TEXTVIEW("Translated");
	}
	Printer << TEXTVIEW("WorldPosition(Parameters)");
}

void FActorAndObjectPositionExtern::EmitDebugInfo(FString& Out) const
{
	Out.Appendf(TEXT("IsActorPosition=%d, bIsAbsolute=%d"), Mode == FMaterialEmitter::EActorOrObjectPosition::Actor, bIsAbsolute);
}

void FActorAndObjectPositionExtern::CopyTo(FActorAndObjectPositionExtern& Other) const
{
	Other.Mode = Mode;
	Other.bIsAbsolute = bIsAbsolute;
}

/*--------------------------------------- FViewPropertyExtern --------------------------------------*/

MIR::FExternInfo FViewPropertyExtern::GetInfo() const
{
	return
	{
		.Name = TEXT("ViewProperty"),
		.Type = Type,
		.Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
	};
}

void FViewPropertyExtern::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	Printer << (bInvProperty ? PropertyMeta->InvPropertyCode : PropertyMeta->PropertyCode);
}

void FViewPropertyExtern::CopyTo(FViewPropertyExtern& Other) const
{
	Other.PropertyMeta = PropertyMeta;
	Other.bInvProperty = bInvProperty;
	Other.Type = Type;
}

/*------------------------------------- FDistanceCullFadeExtern ------------------------------------*/

MIR::FExternInfo FDistanceCullFadeExtern::GetInfo() const
{
	return
	{
		.Name = TEXTVIEW("DistanceCullFade"),
		.Type = MIR::FType::MakeFloatScalar(),
		.Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::Pure,
	};
}

void FDistanceCullFadeExtern::Analyze(MIR::FExternAnalysisContext& Context)
{
	FMaterialModuleData::Get(*Context.Module).CompilationOutput.bUsesDistanceCullFade = true;
}

void FDistanceCullFadeExtern::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	Printer << TEXTVIEW("GetDistanceCullFade()");
}

/*---------------------------------------- FSpeedTreeExtern ----------------------------------------*/

MIR::FExternInfo FSpeedTreeExtern::GetInfo() const
{
	return
	{
		.Name = TEXT("SpeedTree"),
		.Type = MIR::FType::MakeFloatVector(3),
		.Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
	};
}

void FSpeedTreeExtern::Analyze(MIR::FExternAnalysisContext& Context)
{
	FMaterialModuleData::Get(*Context.Module).EnvironmentDefines.Add(TEXT("USES_SPEEDTREE"));
}

void FSpeedTreeExtern::AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
{
	Context.CheckStage(Stage, MIR::EStageMask::Vertex, TEXT("MaterialExpressionSpeedTree"));
	int32& NumVertexTexCoords = FMaterialModuleData::Get(*Context.Module).NumVertexTexCoords;
	NumVertexTexCoords = FMath::Max(NumVertexTexCoords, 8);
}

void FSpeedTreeExtern::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	// Only generate previous frame's computations if required and opted-in
	Printer << (bAccurateWindVelocities
		? TEXTVIEW("GetSpeedTreeVertexOffset(Parameters, $0, $1, $2, $3, $4, $5)")
		: TEXTVIEW("Get<PREV>SpeedTreeVertexOffset(Parameters, $0, $1, $2, $3, $4, $5)"));
}

/*--------------------------------------- FShadingModelExtern --------------------------------------*/

MIR::FExternInfo FShadingModelExtern::GetInfo() const
{
	return
	{
		.Name  = TEXTVIEW("ShadingModel"),
		.Type  = MIR::FType::MakeIntScalar(),
		.Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::Pure,
	};
}

void FShadingModelExtern::Analyze(MIR::FExternAnalysisContext& Context)
{
	check(Id < MSM_NUM);
	FMaterialModuleData::Get(*Context.Module).AddShadingModel(Id);
}

void FShadingModelExtern::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	// Analysis may have collapsed the set to a single model. Emit that one rather than this one, so the value written
	// to the GBuffer matches the compiled permutation.
	const FMaterialShadingModelField CompiledShadingModels = FMaterialModuleData::Get(*Printer.Module).ShadingModelsFromCompilation;
	const EMaterialShadingModel EmittedId = CompiledShadingModels.CountShadingModels() == 1
		? CompiledShadingModels.GetFirstShadingModel()
		: Id;
	Printer << (uint32)EmittedId;
}

/*------------------------------------- FDynamicParameterExtern ------------------------------------*/

MIR::FExternInfo FDynamicParameterExtern::GetInfo() const
{
	return
	{
		.Name = TEXTVIEW("DynamicParameter"),
		.Type = MIR::FType::MakeFloatVector(4),
		.Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::Pure,
	};
}

void FDynamicParameterExtern::Analyze(MIR::FExternAnalysisContext& Context)
{
	TMap<FName, int32>& IntegerEnvironmentDefines = FMaterialModuleData::Get(*Context.Module).IntegerEnvironmentDefines;
	IntegerEnvironmentDefines.Add(TEXT("USE_DYNAMIC_PARAMETERS"), 1);
	IntegerEnvironmentDefines.FindOrAdd(TEXT("DYNAMIC_PARAMETERS_MASK")) |= 1 << ParameterIndex;
}

void FDynamicParameterExtern::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	if (Printer.Differential != MIR::EExternDifferential::None)
	{
		Printer << TEXT("0");
		return;
	}
	Printer << TEXTVIEW("GetDynamicParameter(Parameters.Particle, MaterialFloat4(")
	        << Default.X << TEXTVIEW(", ") << Default.Y << TEXTVIEW(", ") << Default.Z << TEXTVIEW(", ") << Default.W << TEXTVIEW("), ")
	        << ParameterIndex << TEXTVIEW(")");
}

void FDynamicParameterExtern::EmitDebugInfo(FString& Out) const
{
	Out.Appendf(TEXT("Default=(%f, %f, %f, %f) ParameterIndex=%d"), Default.X, Default.Y, Default.Z, Default.W, ParameterIndex);
}

void FDynamicParameterExtern::CopyTo(FDynamicParameterExtern& Other) const
{
	Other.Default = Default;
	Other.ParameterIndex = ParameterIndex;
}

/*------------------------------------- FCustomPrimitiveExtern -------------------------------------*/

MIR::FExternInfo FCustomPrimitiveExtern::GetInfo() const
{
	return
	{
		.Name = TEXT("CustomPrimitive"),
		.Type = MIR::FType::MakeFloatScalar(),
		.Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
	};
}

void FCustomPrimitiveExtern::ToHLSL(MIR::FExternPrinterHLSL& Printer) const
{
	if (Index >= FCustomPrimitiveDataLimits::NumCustomPrimitiveDataFloats)
	{
		Printer << TEXT("0.0f");
		return;
	}

	const int32 CustomDataIndex = Index / 4;
	const int32 ElementIndex    = Index % 4; // Index x, y, z or w

	Printer.Appendf(TEXT("GetPrimitiveData(Parameters).CustomPrimitiveData[%d][%d]"), CustomDataIndex, ElementIndex);
}

void FCustomPrimitiveExtern::EmitDebugInfo(FString& Out) const
{
	Out.Appendf(TEXT("Index=%d"), Index);
}

} // namespace Private

} // namespace MaterialTranslation

#endif // WITH_EDITOR
