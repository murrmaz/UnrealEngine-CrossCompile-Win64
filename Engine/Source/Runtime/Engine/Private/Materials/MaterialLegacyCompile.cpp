// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	MaterialLegacyCompile.cpp: The material bodies that run the HLSL material translator, which is Engine code. Translation
	and the rest of the material cache and compile path are in MaterialBuild (MaterialCompileHost.cpp).
=============================================================================*/

#include "Algo/Sort.h"
#include "HAL/IConsoleManager.h"
#include "MaterialShared.h"
#include "Materials/HLSLMaterialTranslator.h"
#include "Materials/Material.h"
#include "Materials/MaterialAttributeDefinitionMap.h"
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialInterfaceBuildData.h"
#include "RenderUtils.h"

#if WITH_EDITOR
#include "Materials/MaterialShaderMapKey.h"
#include "Materials/Translation/MaterialTranslator.h"
#include "Shader/Preshader2Build.h"
#include "Shader/PreshaderDebug.h"
#include "Shader/PreshaderEvaluate.h"
#endif

#if WITH_EDITOR

static TAutoConsoleVariable<bool> CVarMaterialEdPreshaderDumpToHLSL(
	TEXT("r.MaterialEditor.PreshaderDumpToHLSL"),
	true,
	TEXT("Controls whether to append preshader expressions and parameter reference counts to the HLSL source window (as comments at the end of the code)."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarMIRSamplerEstimateBias(
	TEXT("r.Material.Translator.MIRSamplerEstimateBias"),
	0,
	TEXT("Added to the estimated texture sample count before it is compared against the platform sampler limit."),
	ECVF_Default);

// Applied at comparison time only, never baked into the stored estimate.
static uint16 GetMIRSamplerEstimateBias()
{
	return (uint16)FMath::Clamp(CVarMIRSamplerEstimateBias.GetValueOnAnyThread(), 0, (int32)MAX_uint16);
}

#endif // WITH_EDITOR

#if WITH_EDITOR
void FMaterialInterfaceBuildData::AnalyzeMaterialCompilationInCallback(TFunctionRef<void(FMaterialCompiler*)> InCompilationCallback, FMaterialAnalysisResult& OutResult)
{
	UMaterialInterface& Material = GetOwner();

	// FHLSLMaterialTranslator collects all required information during translation, but these data are protected. Needs to
	// derive own class from it to get access to these data.
	class FMaterialAnalyzer : public FHLSLMaterialTranslator
	{
	public:
		FMaterialAnalyzer(FMaterial* InMaterial, FMaterialCompilationOutput& InMaterialCompilationOutput, const FStaticParameterSet& StaticParameters, EShaderPlatform InPlatform, EMaterialQualityLevel::Type InQualityLevel, ERHIFeatureLevel::Type InFeatureLevel)
			: FHLSLMaterialTranslator(InMaterial, InMaterialCompilationOutput, StaticParameters, InPlatform, InQualityLevel, InFeatureLevel)
		{}

		using FHLSLMaterialTranslator::AllocatedUserTexCoords;
		using FHLSLMaterialTranslator::ShadingModelsFromCompilation;
		using FHLSLMaterialTranslator::bUsesVertexColor;
		using FHLSLMaterialTranslator::bUsesTransformVector;
		using FHLSLMaterialTranslator::bNeedsWorldPositionExcludingShaderOffsets;
		using FHLSLMaterialTranslator::bUsesAOMaterialMask;
		using FHLSLMaterialTranslator::bUsesLightmapUVs;
		using FHLSLMaterialTranslator::bUsesVertexPosition;
	};

	FMaterialCompilationOutput TempOutput;
	FMaterialResource* MaterialResource = Material.GetMaterialResource(GMaxRHIShaderPlatform);
	if (MaterialResource == nullptr)
	{
		Material.ForceRecompileForRendering(); // Make sure material has a resource to avoid crash
		MaterialResource = Material.GetMaterialResource(GMaxRHIShaderPlatform);
	}

	FMaterialShaderMapId ShaderMapID;
	MaterialResource->BuildShaderMapId(ShaderMapID, nullptr);
	FStaticParameterSet StaticParamSet;
	MaterialResource->GetStaticParameterSet(StaticParamSet);
	FMaterialAnalyzer MaterialTranslator(MaterialResource, TempOutput, StaticParamSet, GMaxRHIShaderPlatform, MaterialResource->GetQualityLevel(), GMaxRHIFeatureLevel);

	InCompilationCallback(&MaterialTranslator);

	// Request data from translator
	OutResult.TextureCoordinates = MaterialTranslator.AllocatedUserTexCoords;
	OutResult.ShadingModels = MaterialTranslator.ShadingModelsFromCompilation;
	OutResult.bRequiresVertexData =
		MaterialTranslator.bUsesVertexColor ||
		MaterialTranslator.bUsesTransformVector ||
		MaterialTranslator.bNeedsWorldPositionExcludingShaderOffsets ||
		MaterialTranslator.bUsesAOMaterialMask ||
		MaterialTranslator.bUsesLightmapUVs ||
		MaterialTranslator.bUsesVertexPosition;
	OutResult.bRequiresWorldPosition =
		MaterialTranslator.bUsesVertexPosition ||
		MaterialTranslator.bNeedsWorldPositionExcludingShaderOffsets;
	OutResult.EstimatedNumTextureSamplesVS = TempOutput.EstimatedNumTextureSamplesVS;
	OutResult.EstimatedNumTextureSamplesPS = TempOutput.EstimatedNumTextureSamplesPS;
}
#endif // WITH_EDITOR

namespace UE::Materials::Private
{

#if WITH_EDITOR
// The FMaterial and FMaterialResource bodies that need Engine code. They read and write private members of FMaterial,
// FMaterialResource and FUniformExpressionSet, which befriend this struct.
struct FMaterialLegacyCompileAccess
{
	static bool GetMaterialExpressionSource(FMaterial& Material, FString& OutSource)
	{
		const ITargetPlatform* TargetPlatform = nullptr;

		FMaterialShaderMapId ShaderMapId;
		Material.BuildShaderMapId(ShaderMapId, TargetPlatform);
		FStaticParameterSet StaticParameterSet;
		Material.GetStaticParameterSet(StaticParameterSet);

		FMaterialCompilationOutput NewCompilationOutput;
		TRefCountPtr<FSharedShaderCompilerEnvironment> MaterialEnvironment;
		const bool bSuccess = MaterialTranslation::TranslateMaterial(Material, ShaderMapId, StaticParameterSet, TargetPlatform, NewCompilationOutput, MaterialEnvironment);

		if (bSuccess)
		{
			FString* Source = MaterialEnvironment->IncludeVirtualPathToContentsMap.Find(TEXT("/Engine/Generated/Material.ush"));
			if (Source)
			{
				OutSource = MoveTemp(*Source);

				// If we've succesfully translated using the new translator, let's compile w/ the old translator so we have source to compare against.
				if (ShaderMapId.bUsingNewHLSLGenerator)
				{
					ShaderMapId.bUsingNewHLSLGenerator = false;
					UE::MaterialBuild::RestoreForcedDynamicStaticSwitches(ShaderMapId, StaticParameterSet);

					// Translate_Legacy will fill out FMaterialInsights::Legacy_ShaderStringParameters
					FMaterialCompilationOutput LegacyNewCompilationOutput;
					TRefCountPtr<FSharedShaderCompilerEnvironment> LegacyMaterialEnvironment;
					FTranslateMaterialParams LegacyParams;
					LegacyParams.Material = &Material;
					LegacyParams.TargetPlatform = TargetPlatform;
					LegacyParams.FeatureLevel = ShaderMapId.FeatureLevel;
					LegacyParams.QualityLevel = Material.GetQualityLevel();
					LegacyParams.StaticParameters = &StaticParameterSet;
					LegacyParams.ShaderMapId = &ShaderMapId;
					LegacyParams.bAllowPixelDepthOffset = Material.AllowPixelDepthOffset();
					MaterialTranslation::TranslateMaterialToHLSL(LegacyParams, LegacyNewCompilationOutput, LegacyMaterialEnvironment);
				}

				if (CVarMaterialEdPreshaderDumpToHLSL.GetValueOnGameThread())
				{
					OutSource.AppendChar('\n');

					TMap<FString, uint32> ParameterReferences;
					FMaterialRenderContext MaterialContext(nullptr, Material, false);
					UE::Shader::FPreshaderDataContext PreshaderContextBase(NewCompilationOutput.UniformExpressionSet.UniformPreshaderData);
					for (int32 PreshaderIndex = 0; PreshaderIndex < NewCompilationOutput.UniformExpressionSet.UniformPreshaders.Num(); PreshaderIndex++)
					{
						const FMaterialUniformPreshaderHeader& PreshaderHeader = NewCompilationOutput.UniformExpressionSet.UniformPreshaders[PreshaderIndex];

						UE::Shader::FPreshaderDataContext PreshaderContext(PreshaderContextBase, PreshaderHeader.OpcodeOffset, PreshaderHeader.OpcodeSize);
						FString PreshaderDebug = PreshaderGenerateDebugString(NewCompilationOutput.UniformExpressionSet, MaterialContext, PreshaderContext, &ParameterReferences);

						// If this is a numeric field, add a swizzle for it
						const TCHAR* SwizzleSuffix = TEXT("");
						if (((uint8)PreshaderHeader.Type >= (uint8)UE::Shader::EValueType::Float1 && (uint8)PreshaderHeader.Type <= (uint8)UE::Shader::EValueType::Float4) ||
							((uint8)PreshaderHeader.Type >= (uint8)UE::Shader::EValueType::Int1 && (uint8)PreshaderHeader.Type <= (uint8)UE::Shader::EValueType::Int4) ||
							((uint8)PreshaderHeader.Type >= (uint8)UE::Shader::EValueType::Bool1 && (uint8)PreshaderHeader.Type <= (uint8)UE::Shader::EValueType::Bool4))
						{
							UE::Shader::FType ShaderType(PreshaderHeader.Type);

							// First axis is offset, second axis is number of components (minus one)
							static const TCHAR* SwizzleTable[4][4] =
							{
								{ TEXT(".x"), TEXT(".xy"), TEXT(".xyz"), TEXT(".xyzw") },
								{ TEXT(".y"), TEXT(".yz"), TEXT(".yzw"), TEXT(".yzw?") },
								{ TEXT(".z"), TEXT(".zw"), TEXT(".zw?"), TEXT(".zw??") },
								{ TEXT(".w"), TEXT(".w?"), TEXT(".w??"), TEXT(".w???") },
							};
							SwizzleSuffix = SwizzleTable[PreshaderHeader.BufferOffset % 4][ShaderType.GetNumComponents() - 1];
						}

						OutSource.Appendf(TEXT("// PreshaderBuffer[%d]%s = %s\n"), PreshaderHeader.BufferOffset / 4, SwizzleSuffix, *PreshaderDebug);
					}

					// Sort parameter references by frequency
					TArray<FSetElementId> ParameterReferencesSort;
					ParameterReferencesSort.Reserve(ParameterReferences.Num());
					for (auto ParameterReferenceIt = ParameterReferences.CreateConstIterator(); ParameterReferenceIt; ++ParameterReferenceIt)
					{
						ParameterReferencesSort.Add(ParameterReferenceIt.GetId());
					}
					Algo::Sort(ParameterReferencesSort, [&ParameterReferences](const FSetElementId& A, const FSetElementId& B)
						{
							const auto& ParameterReferenceA = ParameterReferences.Get(A);
							const auto& ParameterReferenceB = ParameterReferences.Get(B);
							if (ParameterReferenceA.Value != ParameterReferenceB.Value)
							{
								// Descending count
								return ParameterReferenceA.Value > ParameterReferenceB.Value;
							}
							return ParameterReferenceA.Key < ParameterReferenceB.Key;
						});

					// Print parameter references
					OutSource.Append("\n// Preshader parameter reference counts:\n");

					for (int32 ParameterReferenceIndex = 0; ParameterReferenceIndex < ParameterReferencesSort.Num(); ++ParameterReferenceIndex)
					{
						const auto& ParameterReference = ParameterReferences.Get(ParameterReferencesSort[ParameterReferenceIndex]);
						OutSource.Appendf(TEXT("// Param[\"%s\"] = %d\n"), *ParameterReference.Key, ParameterReference.Value);
					}
				}
				return true;
			}
		}
		return false;
	}

	static void GetPreshaderStats(const FMaterial& Material, FPreshaderStats& OutStats)
	{
		OutStats = FPreshaderStats();

		const FMaterialShaderMap* ShaderMap = Material.GetGameThreadShaderMap();
		if (ShaderMap)
		{
			const FMaterialCompilationOutput& CompilationOutput = ShaderMap->GetCompilationOutput();
			if (CompilationOutput.UsesUniformTable())
			{
				const FMaterialUniformTable& UniformTable = CompilationOutput.UniformTable;

				TArray<FString> PreshaderInstructions;
				UE::Preshader2::Print(UniformTable.PreshaderData, {}, PreshaderInstructions);

				OutStats.NumOutputs = CompilationOutput.NumPreshaderOutputs;
				OutStats.NumParameters = (uint32)UniformTable.NumericParameterSlots.Num();
				OutStats.NumOps = (uint32)(PreshaderInstructions.Num() + UniformTable.TextureValues.Num());
				OutStats.NumOpBytes = UniformTable.PreshaderData.Data.Num();
				return;
			}

			const FUniformExpressionSet& UniformExpressionSet = ShaderMap->GetUniformExpressionSet();

			// Original translator: one opcode block per output, walked by the stack machine's debug evaluator.
			FMaterialRenderContext MaterialContext(nullptr, Material, false);
			UE::Shader::FPreshaderDataContext PreshaderContextBase(UniformExpressionSet.UniformPreshaderData);
			for (const FMaterialUniformPreshaderHeader& PreshaderHeader : UniformExpressionSet.UniformPreshaders)
			{
				UE::Shader::FPreshaderDataContext PreshaderContext(PreshaderContextBase, PreshaderHeader.OpcodeOffset, PreshaderHeader.OpcodeSize);
				PreshaderComputeDebugStats(UniformExpressionSet, MaterialContext, PreshaderContext, OutStats.NumParameters, OutStats.NumOps);

				OutStats.NumOpBytes += PreshaderHeader.OpcodeSize;
			}
			OutStats.NumOutputs += (uint32)UniformExpressionSet.UniformPreshaders.Num();

			// New translator: a single Preshader2 bytecode stream, preceded by a batch of direct parameter evaluations which
			// load parameters into the buffer without any bytecode.
			//
			// Note this is keyed off the original translator's header array being empty rather than off FPreshaderData::bPreshader2,
			// which is only set when the first opcode is emitted, and so is still false for a material with only direct parameter copies.
			if (UniformExpressionSet.UniformPreshaders.IsEmpty())
			{
				const uint32 NumParameterEvaluations = (uint32)UniformExpressionSet.UniformParameterEvaluations.Num();

				TArray<FString> Preshader2Instructions;
				UE::Preshader2::Print(UniformExpressionSet.UniformPreshaderData, {}, Preshader2Instructions);

				OutStats.NumOutputs += ShaderMap->GetCompilationOutput().NumPreshaderOutputs;
				OutStats.NumParameters += NumParameterEvaluations;
				OutStats.NumOps += Preshader2Instructions.Num();
				OutStats.NumOpBytes += UniformExpressionSet.UniformPreshaderData.Data.Num();
			}
		}
	}

	static EMaterialTranslateValidationFlags Resource_GetMaterialTranslateValidationFlags(const FMaterialResource& Resource)
	{
		return Resource.Material->GetPartial<FMaterialBuildData>().GetMaterialTranslateValidationFlags();
	}

	static bool Resource_CheckInValidStateForCompilation(const FMaterialResource& Resource, FMaterialCompiler* Compiler)
	{
		return Resource.Material && Resource.Material->GetPartial<FMaterialBuildEngineData>().CheckInValidStateForCompilation(Compiler);
	}
};

bool FMaterial_GetMaterialExpressionSourceImpl(FMaterial& Material, FString& OutSource)
{
	return FMaterialLegacyCompileAccess::GetMaterialExpressionSource(Material, OutSource);
}

void FMaterial_GetPreshaderStatsImpl(const FMaterial& Material, FPreshaderStats& OutStats)
{
	FMaterialLegacyCompileAccess::GetPreshaderStats(Material, OutStats);
}

EMaterialTranslateValidationFlags FMaterialResource_GetMaterialTranslateValidationFlagsImpl(const FMaterialResource& Resource)
{
	return FMaterialLegacyCompileAccess::Resource_GetMaterialTranslateValidationFlags(Resource);
}

bool FMaterialResource_CheckInValidStateForCompilationImpl(const FMaterialResource& Resource, FMaterialCompiler* Compiler)
{
	return FMaterialLegacyCompileAccess::Resource_CheckInValidStateForCompilation(Resource, Compiler);
}

#endif // WITH_EDITOR

} // namespace UE::Materials::Private

#if WITH_EDITOR
int32 FMaterialInterfaceBuildData::CompileProperty(FMaterialCompiler* Compiler, EMaterialProperty Property, uint32 ForceCastFlags)
{
	UMaterialInterface& Material = GetOwner();
	int32 Result = INDEX_NONE;

	if (Material.IsPropertyActive(Property))
	{
		Result = CompilePropertyEx(Compiler, FMaterialAttributeDefinitionMap::GetID(Property));
	}
	else
	{
		Result = FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, Property);
	}

	if (Result == INDEX_NONE && Property == MP_FrontMaterial && Substrate::IsSubstrateEnabled())
	{
		Result = Compiler->SubstrateCreateAndRegisterNullMaterial();
	}

	if (Result != INDEX_NONE)
	{
		// Cast is always required to go between float and LWC
		const EMaterialValueType ResultType = Compiler->GetParameterType(Result);
		const EMaterialValueType PropertyType = FMaterialAttributeDefinitionMap::GetValueType(Property);
		if ((ForceCastFlags & MFCF_ForceCast) || IsLWCType(ResultType) != IsLWCType(PropertyType))
		{
			Result = Compiler->ForceCast(Result, PropertyType, ForceCastFlags);
		}
	}

	return Result;
}

void FMaterialInterfaceBuildData::AnalyzeMaterialTranslationOutput(
	FMaterialResource* MaterialResource,
	EShaderPlatform ShaderPlatform,
	bool ValidationMode,
	FMaterialAnalysisResult& OutResult)
{
	// The dispatch derives the platform from the resource, so a caller requesting a different one would silently analyze something else.
	// We could remove the ShaderPlatform parameter if we don't mind deprecating the API.
	if (!ensureMsgf(MaterialResource->GetShaderPlatform() == ShaderPlatform,
		TEXT("AnalyzeMaterialTranslationOutput called with a shader platform that does not match the resource.")))
	{
		// Leave an error string so consumers reading GetCompileErrors report the misuse rather than a bare translation failure.
		MaterialResource->SetCompileErrors({ TEXT("AnalyzeMaterialTranslationOutput called with a shader platform that does not match the resource.") });
		OutResult = {};
		return;
	}

	FStaticParameterSet StaticParamSet;
	MaterialResource->GetStaticParameterSet(StaticParamSet);

	FMaterialShaderMapId ShaderMapId;
	MaterialResource->BuildShaderMapId(ShaderMapId, nullptr);

	FMaterialCompilationOutput TempOutput;
	TRefCountPtr<FSharedShaderCompilerEnvironment> MaterialEnvironment;

	FTranslateMaterialParams Params;
	Params.Material = MaterialResource;
	Params.TargetPlatform = nullptr;
	Params.FeatureLevel = ShaderMapId.FeatureLevel;
	Params.QualityLevel = MaterialResource->GetQualityLevel();
	Params.StaticParameters = &StaticParamSet;
	Params.ShaderMapId = &ShaderMapId;
	Params.OutCompileErrors = &MaterialResource->GetCompileErrorsMutable();
	Params.OutErrorExpressions = &MaterialResource->GetErrorExpressionsMutable();
	Params.bValidationMode = ValidationMode;
	Params.bForceDisableTranslationDDC = true;
	Params.bForceLegacyCompatibilityValidation = true;

	OutResult.bTranslationSuccess = MaterialTranslation::TranslateMaterialToHLSL(Params, TempOutput, MaterialEnvironment) == MaterialTranslation::EMaterialTranslationResult::Succeeded;
	OutResult.EstimatedNumTextureSamplesVS = TempOutput.EstimatedNumTextureSamplesVS;
	OutResult.EstimatedNumTextureSamplesPS = TempOutput.EstimatedNumTextureSamplesPS;

	// This condition mirrors the dispatch inside TranslateMaterialToHLSL exactly, including the
	// restrictive mode override, so it agrees with the translator that actually ran.
	if (ShaderMapId.bUsingNewHLSLGenerator)
	{
		OutResult.SamplerEstimateBias = GetMIRSamplerEstimateBias();
	}
	else
	{
		OutResult.SamplerEstimateBias = 0;
	}
}

#endif // WITH_EDITOR
