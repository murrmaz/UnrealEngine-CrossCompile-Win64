// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Inputs/Components/WaterInputFlattenComponent.h"
#include "GlobalShader.h"

#include "ShaderCompilerCore.h"
#include "ShaderPermutation.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "WaterGeneration.h"

#include "WaterInputsSubsystem.h"
#include "DynamicData/WaterRenderData.h"
#include "DynamicData/WaterRenderTargetInputDispatch.h"
#include "DynamicData/WaterStageDisplacement.h"
#include "Engine/World.h"
#include "Inputs/WaterInputBounds.h"
#include "Inputs/WaterInputProxy.h"
#include "Sim/WaterFoamSimulation.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(WaterInputFlattenComponent)

class FWaterInputFlattenCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FWaterInputFlattenCS);
	SHADER_USE_PARAMETER_STRUCT(FWaterInputFlattenCS, FGlobalShader);

	class FPackedDisplacement : SHADER_PERMUTATION_BOOL("WATER_PACKED_DISPLACEMENT");
	using FPermutationDomain = TShaderPermutationDomain<FPackedDisplacement>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		RDG_BUFFER_ACCESS(GenerateArgsBuffer, ERHIAccess::IndirectArgs)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint32>, InPageIndicesPerInput)
		SHADER_PARAMETER(uint32, InPageListIndex)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FWaterInputUniformParameters, WaterInput)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FWaterInputBoundsParameters, WaterInputBounds)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<uint4>, InHashTablePayload)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint32>, InSlotToAtlasPage)
		SHADER_PARAMETER(float, InPageExtentLOD0)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D, OutDisplacements)
		SHADER_PARAMETER(uint32, InPageListStride)
		SHADER_PARAMETER(uint32, InPageResTotal)
	END_SHADER_PARAMETER_STRUCT()

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		// Shape and packed normals displacement both use typed UAV loads for compute blending.
		// R16G16B16A16_FLOAT typed UAV loads are an optional D3D11 feature (supported on all D3D12-capable hardware).
		OutEnvironment.CompilerFlags.Add(CFLAG_AllowTypedUAVLoads);
	}
};
IMPLEMENT_GLOBAL_SHADER(FWaterInputFlattenCS, "/Plugin/Water/Private/Inputs/WaterInputFlatten.usf", "MainCS", SF_Compute);

class FWaterInputFlattenFoamCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FWaterInputFlattenFoamCS);
	SHADER_USE_PARAMETER_STRUCT(FWaterInputFlattenFoamCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_STRUCT_INCLUDE(FWaterRenderTargetTileParameters, Tiles)
		SHADER_PARAMETER_RDG_UNIFORM_BUFFER(FWaterInputBoundsParameters, WaterInputBounds)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<float>, SourceTiles)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2DArray<float>, OutputFoam)
		SHADER_PARAMETER(FVector2f, CenterTranslated)
		SHADER_PARAMETER(float, WorldExtent)
		SHADER_PARAMETER(float, FoamValue)
	END_SHADER_PARAMETER_STRUCT()
};

IMPLEMENT_GLOBAL_SHADER(FWaterInputFlattenFoamCS, "/Plugin/Water/Private/Inputs/WaterInputFoam.usf", "MainCS", SF_Compute);

class FWaterInputFlattenProxy : public FWaterInputProxy
{
public:
	virtual TConstArrayView<FWaterStageTypeId> GetSupportedStages() const override { return GetWaterStageTypes<FWaterStageDisplacement, FWaterStageFoam>(); }
	virtual bool UsesBlend(FWaterStageTypeId StageType) const override { return true; }

	// Multiplicative input: runs unchanged in the normals phase so it attenuates both bands.
	virtual bool AffectsNormalsPages() const override { return true; }

	virtual const TCHAR* GetInputTypeName() const override { return TEXT("Flatten"); }

	virtual void Generate_RenderThread(FRDGBuilder& InGraphBuilder, const FWaterInputDispatchData& Dispatch) const override
	{
		if (Dispatch.GetStageType() == GetWaterStageTypeId<FWaterStageDisplacement>())
		{
			GenerateDisplacement(InGraphBuilder, Dispatch.Get<FWaterDisplacementInputDispatchData>());
		}
		else if (Dispatch.GetStageType() == GetWaterStageTypeId<FWaterStageFoam>())
		{
			GenerateFoam(InGraphBuilder, Dispatch.Get<FWaterFoamInputDispatchData>());
		}
		else
		{
			checkNoEntry();
		}
	}

private:
	void GenerateDisplacement(FRDGBuilder& InGraphBuilder, const FWaterDisplacementInputDispatchData& InDisplacementDispatch) const
	{
		const FWaterInputGenerateData& GenerateData = InDisplacementDispatch.GenerateData;

		FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(GMaxRHIShaderPlatform);

		FWaterInputFlattenCS::FParameters* Parameters = InGraphBuilder.AllocParameters<FWaterInputFlattenCS::FParameters>();

		Parameters->GenerateArgsBuffer = GenerateData.GenerateArgsBuffer;

		Parameters->InPageIndicesPerInput = GenerateData.PageIndicesPerInputSRV;
		Parameters->InPageListIndex = GenerateData.PageListIndex;
		Parameters->InPageListStride = GenerateData.PageListStride;
		Parameters->InPageResTotal = GenerateData.GetAtlasData().PageResTotal;
		Parameters->WaterInput = CreateWaterInputUniformBuffer(InGraphBuilder, GenerateData);
		Parameters->WaterInputBounds = CreateWaterInputBoundsUniformBuffer(InGraphBuilder, GenerateData.GetAtlasData().PreViewTranslation, GenerateData.InputWeight);
		Parameters->InHashTablePayload = InGraphBuilder.CreateSRV(FRDGBufferSRVDesc(GenerateData.GetAtlasData().HashTablePayloadBuffer));
		Parameters->InSlotToAtlasPage = GenerateData.GetAtlasData().SlotToAtlasPageSRV;

		Parameters->InPageExtentLOD0 = GenerateData.GetAtlasData().Ladder.AnchorPageExtent;

		Parameters->OutDisplacements = GenerateData.OutDisplacementsUAV;

		FWaterInputFlattenCS::FPermutationDomain PermutationDomain;
		PermutationDomain.Set<FWaterInputFlattenCS::FPackedDisplacement>(GenerateData.IsNormalsPhase());
		TShaderMapRef<FWaterInputFlattenCS> Shader(ShaderMap, PermutationDomain);

		FComputeShaderUtils::AddPass(
			InGraphBuilder,
			RDG_EVENT_NAME("WaterInputFlatten (PageList %u)", GenerateData.PageListIndex),
			Shader,
			Parameters,
			GenerateData.GenerateArgsBuffer,
			GenerateData.PageListIndex * 4 * 4
		);
	}

	void GenerateFoam(FRDGBuilder& InGraphBuilder, const FWaterFoamInputDispatchData& InFoamDispatch) const
	{
		const FWaterRenderTargetInputDispatchData& Dispatch = InFoamDispatch.RenderTarget;

		FRDGBufferSRVRef SourceTiles = AddWaterRenderTargetCopyToScratchPass(InGraphBuilder, Dispatch);

		FWaterInputFlattenFoamCS::FParameters* Parameters = InGraphBuilder.AllocParameters<FWaterInputFlattenFoamCS::FParameters>();
		Parameters->Tiles = MakeWaterRenderTargetTileParameters(InGraphBuilder, Dispatch);
		Parameters->WaterInputBounds = CreateWaterInputBoundsUniformBuffer(InGraphBuilder, Dispatch.PreViewTranslation, Dispatch.InputWeight);
		Parameters->SourceTiles = SourceTiles;
		Parameters->OutputFoam = Dispatch.OutputUAV;
		Parameters->CenterTranslated = Dispatch.CenterTranslated;
		Parameters->WorldExtent = Dispatch.WorldExtent;
		Parameters->FoamValue = 0.0f;

		TShaderMapRef<FWaterInputFlattenFoamCS> Shader(GetGlobalShaderMap(GMaxRHIShaderPlatform));
		FComputeShaderUtils::AddPass(InGraphBuilder, RDG_EVENT_NAME("WaterInputFlattenFoam"), Shader, Parameters, Dispatch.GenerateArgs, 0);
	}
};

bool UWaterInputFlattenComponent::IsReady() const
{
	return Super::IsReady();
}

FWaterInputProxy* UWaterInputFlattenComponent::CreateWaterInputProxy() const
{
	const float ComponentWeight = bActive ? Weight : 0.0f;

	if (ComponentWeight <= UE_KINDA_SMALL_NUMBER)
	{
		return nullptr;
	}

	FWaterInputFlattenProxy* Proxy = new FWaterInputFlattenProxy();

	Proxy->ScaleWeight(ComponentWeight);
	Proxy->SetFeather(Feather);
	Proxy->SetMaxDistance(bUseMaxDistance ? MaxDistance : -1.0f);
	Proxy->SetMaxDistanceFeather(MaxDistanceFeather);

	FillProxyBoundsData(*Proxy);

	Proxy->SetPriority(Priority);

	return Proxy;
}

#if WITH_EDITOR
void UWaterInputFlattenComponent::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	// TODO narrow this to relevant properties
	if (UWaterInputsSubsystem* WaterInputsSubsystem = GetWorld() ? GetWorld()->GetSubsystem<UWaterInputsSubsystem>() : nullptr)
	{
		WaterInputsSubsystem->DirtyRenderState(this);
	}
}
#endif
