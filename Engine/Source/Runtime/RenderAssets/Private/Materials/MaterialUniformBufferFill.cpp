// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Engine/Texture.h"
#include "Engine/TextureCollection.h"
#include "GlobalRenderResources.h"
#include "HAL/IConsoleManager.h"
#include "IndirectVirtualTextureDefinitions.h"
#include "MaterialShared.h"
#include "Materials/IMaterialHost.h"
#include "Materials/MaterialLayerSlotTable.h"
#include "Materials/MaterialParameters.h"
#include "Materials/MaterialRenderProxy.h"
#include "Materials/MaterialUniformBuffer.h"
#include "Materials/SharedSamplerStates.h"
#include "Math/DoubleFloat.h"
#include "Math/Float16.h"
#include "Misc/Optional.h"
#include "RHIStaticStates.h"
#include "Shader/Preshader2.h"
#include "Shader/PreshaderEvaluate.h"
#include "Shader/ShaderTypes.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "Textures/TextureResource.h"
#include "VirtualTexturing.h"
#include "VT/RuntimeVirtualTexture.h"

namespace
{

// Writes what a material resolved for its uniforms to its uniform buffer. An offset is the one the uniform table of the
// material gives the uniform.
class FMaterialUniformBufferWriter
{
public:
	explicit FMaterialUniformBufferWriter(FMaterialUniformBuffer& InBuffer)
		: Buffer(InBuffer)
	{
	}

	/** Primitive values: the offset is in words, in bits for a bool. A value read from a missing object is zero. */
	void WriteValue(uint32 Offset, const UE::Shader::FValue& Value);
	void WriteTextureSize(uint32 Offset, int32 NumComponents, const UTexture* Texture, const USparseVolumeTexture* SparseVolumeTexture, bool bTexelSize);
	void WriteRuntimeVirtualTextureUniform(uint32 Offset, int32 NumComponents, bool bDouble, const URuntimeVirtualTexture* Texture, int32 VectorIndex);
	void WriteVirtualTextureUniform(uint32 Offset, const IAllocatedVirtualTexture* AllocatedVT, int32 LayerIndex);
	void WriteVirtualTextureFallbackUniform(uint32 Offset, uint32 InFallbackColor);
	void WriteVirtualTexturePageTableUniform(uint32 Offset, const IAllocatedVirtualTexture* AllocatedVT, int32 VectorIndex);
	void WriteSparseVolumeTextureUniform(uint32 Offset, const USparseVolumeTexture* Texture, int32 VectorIndex);
	void WriteVirtualTextureCollectionUniform(uint32 Offset, const UTextureCollection* Collection, int32 VectorIndex);

	/** Rounds words to what a 16 bit float holds. */
	void QuantizeToHalf(uint32 Offset, uint32 NumWords);

	/** Resources: the offset is in bytes. An object that is missing or cannot be bound binds the fallback of its kind. */
	void WriteTexture(uint32 Offset, EMaterialTextureParameterType Type, const UTexture* Texture, ESamplerSourceMode SamplerSource);
	void WriteVirtualTexture(uint32 Offset, const IAllocatedVirtualTexture* AllocatedVT, int32 LayerIndex, const UTexture* Texture);
	void WriteVirtualTexture(uint32 Offset, const IAllocatedVirtualTexture* AllocatedVT, int32 LayerIndex, const URuntimeVirtualTexture* Texture);
	void WriteVirtualTexturePageTable(uint32 Offset, const IAllocatedVirtualTexture* AllocatedVT, bool bTwoPageTables);
	void WriteSparseVolumeTexture(uint32 Offset, const USparseVolumeTexture* Texture);
	void WriteTextureCollection(uint32 Offset, const UTextureCollection* Collection, bool bVirtual);
	void WriteMaterialCacheTag(uint32 Offset, const UE::Materials::FMaterialCacheTagBindingView& Binding);

private:
	FMaterialUniformBuffer& Buffer;
};

void FMaterialUniformBufferWriter::WriteValue(uint32 Offset, const UE::Shader::FValue& Value)
{
	using namespace UE::Shader;

	const int32 NumComponents = Value.GetNumComponents();
	check(NumComponents <= 4);

	switch (GetValueTypeDescription(Value.GetType()).ComponentType)
	{
		case EValueComponentType::Float:
		{
			const FFloatValue FloatValue = Value.AsFloat();
			float Words[4];
			for (int32 Index = 0; Index < NumComponents; ++Index)
			{
				Words[Index] = FloatValue[Index];
			}
			Buffer.WriteWords(Offset, Words, NumComponents);
			break;
		}

		case EValueComponentType::Int:
		{
			const FIntValue IntValue = Value.AsInt();
			int32 Words[4];
			for (int32 Index = 0; Index < NumComponents; ++Index)
			{
				Words[Index] = IntValue[Index];
			}
			Buffer.WriteWords(Offset, Words, NumComponents);
			break;
		}

		case EValueComponentType::Bool:
		{
			const FBoolValue BoolValue = Value.AsBool();
			uint32 Bits = 0;
			for (int32 Index = 0; Index < NumComponents; ++Index)
			{
				Bits |= BoolValue[Index] ? (1u << Index) : 0u;
			}
			Buffer.WriteBits(Offset, Bits, NumComponents);
			break;
		}

		case EValueComponentType::Double:
		{
			// Shaders read a double as the high parts of its components followed by the low ones.
			const FDoubleValue DoubleValue = Value.AsDouble();
			float Words[8];
			for (int32 Index = 0; Index < NumComponents; ++Index)
			{
				const FDFScalar ScalarValue(DoubleValue[Index]);
				Words[Index] = ScalarValue.High;
				Words[NumComponents + Index] = ScalarValue.Low;
			}
			Buffer.WriteWords(Offset, Words, NumComponents * 2);
			break;
		}

		default:
			ensure(false);
			break;
	}
}

void FMaterialUniformBufferWriter::WriteTextureSize(uint32 Offset, int32 NumComponents, const UTexture* Texture, const USparseVolumeTexture* SparseVolumeTexture, bool bTexelSize)
{
	float Words[3] = {};
	check(NumComponents <= UE_ARRAY_COUNT(Words));

	uint32 Sizes[3] = {};
	const bool bHasSize = (Texture && Texture->GetResource()) || SparseVolumeTexture;
	if (Texture && Texture->GetResource())
	{
		Sizes[0] = Texture->GetResource()->GetSizeX();
		Sizes[1] = Texture->GetResource()->GetSizeY();
		Sizes[2] = Texture->GetResource()->GetSizeZ();
	}
	else if (SparseVolumeTexture)
	{
		Sizes[0] = SparseVolumeTexture->GetSizeX();
		Sizes[1] = SparseVolumeTexture->GetSizeY();
		Sizes[2] = SparseVolumeTexture->GetSizeZ();
	}

	for (int32 Index = 0; bHasSize && Index < NumComponents; ++Index)
	{
		Words[Index] = bTexelSize ? 1.0f / (float)Sizes[Index] : (float)Sizes[Index];
	}
	Buffer.WriteWords(Offset, Words, NumComponents);
}

void FMaterialUniformBufferWriter::WriteRuntimeVirtualTextureUniform(uint32 Offset, int32 NumComponents, bool bDouble, const URuntimeVirtualTexture* Texture, int32 VectorIndex)
{
	float Words[8] = {};
	check(NumComponents <= 4);
	if (Texture)
	{
		const FVector4 Value = Texture->GetUniformParameter(VectorIndex);
		for (int32 Index = 0; Index < NumComponents; ++Index)
		{
			if (bDouble)
			{
				const FDFScalar Component(Value[Index]);
				Words[Index] = Component.High;
				Words[NumComponents + Index] = Component.Low;
			}
			else
			{
				Words[Index] = (float)Value[Index];
			}
		}
	}
	Buffer.WriteWords(Offset, Words, NumComponents * (bDouble ? 2 : 1));
}

void FMaterialUniformBufferWriter::WriteVirtualTextureUniform(uint32 Offset, const IAllocatedVirtualTexture* AllocatedVT, int32 LayerIndex)
{
	FUintVector4 Uniform(ForceInitToZero);
	if (AllocatedVT)
	{
		AllocatedVT->GetPackedUniform(&Uniform, LayerIndex);
	}
	Buffer.WriteWords(Offset, &Uniform, 4);
}

void FMaterialUniformBufferWriter::WriteVirtualTextureFallbackUniform(uint32 Offset, uint32 InFallbackColor)
{
	// The page table uniform stays zero, which makes the shader return this color.
	FUintVector4 Uniform(ForceInitToZero);
	Uniform.X = InFallbackColor;
	Buffer.WriteWords(Offset, &Uniform, 4);
}

void FMaterialUniformBufferWriter::WriteVirtualTexturePageTableUniform(uint32 Offset, const IAllocatedVirtualTexture* AllocatedVT, int32 VectorIndex)
{
	FUintVector4 Uniforms[2] = { FUintVector4(ForceInitToZero), FUintVector4(ForceInitToZero) };
	if (AllocatedVT)
	{
		AllocatedVT->GetPackedPageTableUniform(Uniforms);
	}
	Buffer.WriteWords(Offset, &Uniforms[VectorIndex], 4);
}

void FMaterialUniformBufferWriter::WriteSparseVolumeTextureUniform(uint32 Offset, const USparseVolumeTexture* Texture, int32 VectorIndex)
{
	FUintVector4 Uniforms[2] = { FUintVector4(ForceInitToZero), FUintVector4(ForceInitToZero) };
	if (const UE::SVT::FTextureRenderResources* RenderResources = Texture ? Texture->GetTextureRenderResources() : nullptr)
	{
		RenderResources->GetPackedUniforms(Uniforms[0], Uniforms[1]);
	}
	Buffer.WriteWords(Offset, &Uniforms[VectorIndex], 4);
}

void FMaterialUniformBufferWriter::WriteVirtualTextureCollectionUniform(uint32 Offset, const UTextureCollection* Collection, int32 VectorIndex)
{
	FUintVector4 Uniforms[UE::HLSL::IndirectVirtualTextureUniformDWord4Count] = {};
	UE::HLSL::FIndirectVirtualTextureUniform Uniform{};
	const FTextureCollectionResource* Resource = Collection ? Collection->GetResource() : nullptr;
	if (Resource && Resource->GetVirtualPackedUniform(Uniform))
	{
		static_assert(sizeof(Uniform) == sizeof(Uniforms));
		FMemory::Memcpy(Uniforms, &Uniform, sizeof(Uniform));
	}
	Buffer.WriteWords(Offset, &Uniforms[VectorIndex], 4);
}

void FMaterialUniformBufferWriter::QuantizeToHalf(uint32 Offset, uint32 NumWords)
{
	const TArrayView<float> Words = Buffer.GetPrimitiveWords().Slice(Offset, NumWords);
	for (float& Word : Words)
	{
		Word = FFloat16(Word).GetFloat();
	}
}

void FMaterialUniformBufferWriter::WriteTexture(uint32 Offset, EMaterialTextureParameterType Type, const UTexture* Texture, ESamplerSourceMode SamplerSource)
{
	uint32 ValidMaterialTypes = 0;
	const FTexture* FallbackTexture = nullptr;
	switch (Type)
	{
		// A virtual texture is demoted to a regular one on platforms without virtual texturing.
		case EMaterialTextureParameterType::Standard2D: ValidMaterialTypes = MCT_Texture2D | MCT_TextureVirtual | MCT_TextureExternal; FallbackTexture = GWhiteTexture; break;
		case EMaterialTextureParameterType::Cube: ValidMaterialTypes = MCT_TextureCube; FallbackTexture = GWhiteTextureCube; break;
		case EMaterialTextureParameterType::Array2D: ValidMaterialTypes = MCT_Texture2DArray; FallbackTexture = GBlackArrayTexture; break;
		case EMaterialTextureParameterType::ArrayCube: ValidMaterialTypes = MCT_TextureCubeArray; FallbackTexture = GBlackCubeArrayTexture; break;
		case EMaterialTextureParameterType::Volume: ValidMaterialTypes = MCT_VolumeTexture; FallbackTexture = GBlackVolumeTexture; break;
		default: checkNoEntry(); return;
	}

	FRHIResource* TextureRHI = FallbackTexture->TextureRHI;
	FRHIResource* SamplerRHI = FallbackTexture->SamplerStateRHI;

	// The texture reference is cleared by a render command UTexture::BeginDestroy issues, which can run before the material is cleaned up.
	if (Texture && Texture->GetResource() && Texture->TextureReference.TextureReferenceRHI && (Texture->GetMaterialType() & ValidMaterialTypes) != 0u)
	{
		FRHISamplerState* Sampler = Texture->GetResource()->SamplerStateRHI;
		if (SamplerSource == SSM_Wrap_WorldGroupSettings || SamplerSource == SSM_Clamp_WorldGroupSettings)
		{
			FRHISamplerState* WrapSampler = nullptr;
			FRHISamplerState* ClampSampler = nullptr;
			::GetWorldGroupSamplerStates(WrapSampler, ClampSampler);
			Sampler = (SamplerSource == SSM_Wrap_WorldGroupSettings) ? WrapSampler : ClampSampler;
		}

		if (ensureMsgf(Sampler, TEXT("Texture %s of class %s has no sampler for sampler source mode %d. Resource initialized: %d"),
			*Texture->GetName(), *Texture->GetClass()->GetName(), (int32)SamplerSource, Texture->GetResource()->IsInitialized()))
		{
			TextureRHI = Texture->TextureReference.TextureReferenceRHI;
			SamplerRHI = Sampler;
		}
	}

	Buffer.WriteResource(Offset, TextureRHI);
	Buffer.WriteResource(Offset + SHADER_PARAMETER_POINTER_ALIGNMENT, SamplerRHI);
}

void FMaterialUniformBufferWriter::WriteVirtualTexture(uint32 Offset, const IAllocatedVirtualTexture* AllocatedVT, int32 LayerIndex, const UTexture* Texture)
{
	FRHIResource* PhysicalRHI = GBlackTextureWithSRV->ShaderResourceViewRHI;
	FRHIResource* SamplerRHI = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp, 0, 8>::GetRHI();

	// The placeholder resource of a texture still compiling is not a virtual one.
	const FVirtualTexture2DResource* Resource = Texture && Texture->GetResource() ? Texture->GetResource()->GetVirtualTexture2DResource() : nullptr;
	if (AllocatedVT && Resource)
	{
		FVirtualTextureProducerHandle Producer;
		uint32 TileSize = 0;
		uint32 BorderSize = 0;
		bool bSRGB = false;
		FRHISamplerState* ResourceSampler = nullptr;
		UE::Materials::GetMaterialHost().GetVirtualTexture2DLayout(*Resource, Producer, TileSize, BorderSize, bSRGB, ResourceSampler);
		if (FRHIShaderResourceView* PhysicalView = AllocatedVT->GetPhysicalTextureSRV(LayerIndex, bSRGB))
		{
			PhysicalRHI = PhysicalView;
			SamplerRHI = ResourceSampler;
		}
	}

	Buffer.WriteResource(Offset, PhysicalRHI);
	Buffer.WriteResource(Offset + SHADER_PARAMETER_POINTER_ALIGNMENT, SamplerRHI);
}

void FMaterialUniformBufferWriter::WriteVirtualTexture(uint32 Offset, const IAllocatedVirtualTexture* AllocatedVT, int32 LayerIndex, const URuntimeVirtualTexture* Texture)
{
	FRHIResource* PhysicalRHI = GBlackTextureWithSRV->ShaderResourceViewRHI;
	FRHIResource* SamplerRHI = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp, 0, 8>::GetRHI();

	if (FRHIShaderResourceView* PhysicalView = AllocatedVT && Texture ? AllocatedVT->GetPhysicalTextureSRV(LayerIndex, Texture->IsLayerSRGB(LayerIndex)) : nullptr)
	{
		static const auto CVarVTAnisotropic = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.VT.AnisotropicFiltering"));
		static const auto CVarVTMaxAnisotropic = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.VT.MaxAnisotropy"));
		const bool bAnisotropic = CVarVTAnisotropic && CVarVTAnisotropic->GetValueOnAnyThread() != 0;
		const int32 MaxAnisotropy = (bAnisotropic && CVarVTMaxAnisotropic) ? CVarVTMaxAnisotropic->GetValueOnAnyThread() : 1;

		PhysicalRHI = PhysicalView;
		if (MaxAnisotropy >= 8)
		{
			SamplerRHI = TStaticSamplerState<SF_AnisotropicPoint, AM_Clamp, AM_Clamp, AM_Clamp, 0, 8>::GetRHI();
		}
		else if (MaxAnisotropy >= 4)
		{
			SamplerRHI = TStaticSamplerState<SF_AnisotropicPoint, AM_Clamp, AM_Clamp, AM_Clamp, 0, 4>::GetRHI();
		}
		else if (MaxAnisotropy >= 2)
		{
			SamplerRHI = TStaticSamplerState<SF_AnisotropicPoint, AM_Clamp, AM_Clamp, AM_Clamp, 0, 2>::GetRHI();
		}
		else
		{
			SamplerRHI = TStaticSamplerState<SF_AnisotropicPoint, AM_Clamp, AM_Clamp, AM_Clamp, 0, 1>::GetRHI();
		}
	}

	Buffer.WriteResource(Offset, PhysicalRHI);
	Buffer.WriteResource(Offset + SHADER_PARAMETER_POINTER_ALIGNMENT, SamplerRHI);
}

void FMaterialUniformBufferWriter::WriteVirtualTexturePageTable(uint32 Offset, const IAllocatedVirtualTexture* AllocatedVT, bool bTwoPageTables)
{
	// A stack with nothing allocated still binds textures.
	FRHIResource* PageTable0RHI = GBlackUintTexture->TextureRHI;
	FRHIResource* PageTable1RHI = GBlackUintTexture->TextureRHI;
	FRHIResource* IndirectionRHI = GBlackUintTexture->TextureRHI;
	if (AllocatedVT)
	{
		PageTable0RHI = AllocatedVT->GetPageTableTexture(0u);
		if (bTwoPageTables)
		{
			PageTable1RHI = AllocatedVT->GetPageTableTexture(1u);
		}
		IndirectionRHI = AllocatedVT->GetPageTableIndirectionTexture();
		ensure(PageTable0RHI && PageTable1RHI && IndirectionRHI);
	}

	Buffer.WriteResource(Offset, PageTable0RHI);
	Offset += SHADER_PARAMETER_POINTER_ALIGNMENT;
	if (bTwoPageTables)
	{
		Buffer.WriteResource(Offset, PageTable1RHI);
		Offset += SHADER_PARAMETER_POINTER_ALIGNMENT;
	}
	Buffer.WriteResource(Offset, IndirectionRHI);
}

void FMaterialUniformBufferWriter::WriteSparseVolumeTexture(uint32 Offset, const USparseVolumeTexture* Texture)
{
	FRHIResource* PageTableRHI = GBlackUintVolumeTexture->TextureRHI;
	FRHIResource* PhysicalARHI = GBlackVolumeTexture->TextureRHI;
	FRHIResource* PhysicalBRHI = GBlackVolumeTexture->TextureRHI;
	FRHIResource* SamplerRHI = GBlackVolumeTexture->SamplerStateRHI;

	if (const UE::SVT::FTextureRenderResources* RenderResources = Texture ? Texture->GetTextureRenderResources() : nullptr)
	{
		FRHITexture* PageTable = RenderResources->GetPageTableTexture();
		FRHITexture* PhysicalA = RenderResources->GetPhysicalTileDataATexture();
		FRHITexture* PhysicalB = RenderResources->GetPhysicalTileDataBTexture();
		// The render resources can be there before their textures are.
		if (PageTable)
		{
			PageTableRHI = PageTable;
		}
		if (PhysicalA)
		{
			PhysicalARHI = PhysicalA;
		}
		if (PhysicalB)
		{
			PhysicalBRHI = PhysicalB;
		}
		SamplerRHI = TStaticSamplerState<SF_Bilinear, AM_Clamp, AM_Clamp, AM_Clamp>::GetRHI();
	}

	Buffer.WriteResource(Offset, PageTableRHI);
	Buffer.WriteResource(Offset + 1 * SHADER_PARAMETER_POINTER_ALIGNMENT, PhysicalARHI);
	Buffer.WriteResource(Offset + 2 * SHADER_PARAMETER_POINTER_ALIGNMENT, PhysicalBRHI);
	Buffer.WriteResource(Offset + 3 * SHADER_PARAMETER_POINTER_ALIGNMENT, SamplerRHI);
}

void FMaterialUniformBufferWriter::WriteTextureCollection(uint32 Offset, const UTextureCollection* Collection, bool bVirtual)
{
	if (!bVirtual)
	{
		FRHIResource* ResourceCollection = GEmptyResourceCollection.ResourceCollection;
		if (const FBindlessTextureCollectionResource* BindlessResource = Collection ? static_cast<const FBindlessTextureCollectionResource*>(Collection->GetResource()) : nullptr)
		{
			if (FRHIResourceCollection* BindlessRHI = BindlessResource->GetResourceCollectionRHI())
			{
				ResourceCollection = BindlessRHI;
			}
		}
		Buffer.WriteResource(Offset, ResourceCollection);
		return;
	}

	FRHIShaderResourceView* CollectionSRV = nullptr;
	FRHITexture* PageTableTex = nullptr;
	FRHIShaderResourceView* PhysicalSRV = nullptr;
	if (const FTextureCollectionResource* Resource = Collection ? Collection->GetResource() : nullptr)
	{
		Resource->GetVirtualResources(CollectionSRV, PageTableTex, PhysicalSRV);
	}
	FRHIResource* CollectionRHI = CollectionSRV;
	FRHIResource* PageTableRHI = PageTableTex;
	FRHIResource* PhysicalRHI = PhysicalSRV;
	if (!CollectionRHI || !PageTableRHI || !PhysicalRHI)
	{
		CollectionRHI = GEmptyVertexBufferUInt4WithUAV->ShaderResourceViewRHI;
		PageTableRHI = GBlackUintTexture->TextureRHI;
		PhysicalRHI = GBlackTexture->TextureRHI;
	}

	Buffer.WriteResource(Offset, CollectionRHI);
	Buffer.WriteResource(Offset + 1 * SHADER_PARAMETER_POINTER_ALIGNMENT, PageTableRHI);
	Buffer.WriteResource(Offset + 2 * SHADER_PARAMETER_POINTER_ALIGNMENT, PhysicalRHI);
	Buffer.WriteResource(Offset + 3 * SHADER_PARAMETER_POINTER_ALIGNMENT, TStaticSamplerState<SF_AnisotropicPoint, AM_Clamp, AM_Clamp, AM_Clamp, 0, 8>::GetRHI());
}

void FMaterialUniformBufferWriter::WriteMaterialCacheTag(uint32 Offset, const UE::Materials::FMaterialCacheTagBindingView& Binding)
{
	check(Binding.TagBufferSRV && Binding.PageTableSRV);

	Buffer.WriteResource(Offset, Binding.TagBufferSRV);
	Buffer.WriteResource(Offset + SHADER_PARAMETER_POINTER_ALIGNMENT, Binding.PageTableSRV);
	for (uint32 LayerIndex = 0; LayerIndex < VIRTUALTEXTURE_SPACE_MAXLAYERS; ++LayerIndex)
	{
		FRHIShaderResourceView* PhysicalView = Binding.PhysicalTextureSRVs.IsValidIndex(LayerIndex) ? Binding.PhysicalTextureSRVs[LayerIndex] : static_cast<FRHIShaderResourceView*>(GBlackTextureWithSRV->ShaderResourceViewRHI);
		Buffer.WriteResource(Offset + (2 + LayerIndex) * SHADER_PARAMETER_POINTER_ALIGNMENT, PhysicalView);
	}
}

const UTexture* ResolveTexture(const FMaterialRenderContext& Context, EMaterialTextureParameterType Type, const FMaterialTextureParameterInfo& Parameter)
{
#if WITH_EDITOR
	if (const UTexture* OverrideTexture = Context.Material.TransientOverrides.GetTextureOverride_RenderThread(Type, Parameter))
	{
		return OverrideTexture;
	}
#endif // WITH_EDITOR

	const UTexture* Texture = nullptr;
	Context.GetTextureParameterValue(Parameter.ParameterInfo, Parameter.TextureIndex, Texture);
	return Texture;
}

struct FVirtualTextureBinding
{
	const IAllocatedVirtualTexture* AllocatedVT = nullptr;
	int32 StackIndex = INDEX_NONE;
	int32 LayerIndex = 0;

	// The texture is a streaming one or a runtime one.
	const UTexture* Texture = nullptr;
	const URuntimeVirtualTexture* RuntimeTexture = nullptr;
};

FVirtualTextureBinding ResolveVirtualTexture(const FMaterialRenderContext& Context, const FMaterialUniformTable& UniformTable, TConstArrayView<IAllocatedVirtualTexture*> AllocatedVTs, int32 TextureIndex)
{
	const FMaterialTextureParameterInfo& Parameter = UniformTable.TextureParameters[(uint32)EMaterialTextureParameterType::Virtual][TextureIndex];

	FVirtualTextureBinding Binding;
	Binding.Texture = ResolveTexture(Context, EMaterialTextureParameterType::Virtual, Parameter);
	if (Binding.Texture)
	{
		// A streaming texture is a layer of the stack allocated for it.
		for (int32 StackIndex = 0; StackIndex < UniformTable.VTStacks.Num(); ++StackIndex)
		{
			const int32 LayerIndex = UniformTable.VTStacks[StackIndex].FindLayer(TextureIndex);
			if (LayerIndex != INDEX_NONE)
			{
				Binding.AllocatedVT = AllocatedVTs.IsValidIndex(StackIndex) ? AllocatedVTs[StackIndex] : nullptr;
				Binding.StackIndex = StackIndex;
				Binding.LayerIndex = LayerIndex;
				break;
			}
		}
		return Binding;
	}

	Context.GetTextureParameterValue(Parameter.ParameterInfo, Parameter.TextureIndex, Binding.RuntimeTexture);
	if (Binding.RuntimeTexture)
	{
		Binding.AllocatedVT = Binding.RuntimeTexture->GetAllocatedVirtualTexture();
		Binding.LayerIndex = Parameter.VirtualTextureLayerIndex;
	}
	return Binding;
}

} // namespace

RENDERASSETS_API void FillMaterialUniformBuffer(const FMaterialRenderContext& Context, const FMaterialUniformTable& UniformTable, TConstArrayView<IAllocatedVirtualTexture*> AllocatedVTs, TConstArrayView<FVTAllocationFallback> InVTAllocationFallbacks, FMaterialUniformBuffer& Buffer)
{
	check(IsInParallelRenderingThread());
	check(AllocatedVTs.Num() == UniformTable.VTStacks.Num());

	const FMaterialRenderProxy* Proxy = Context.MaterialRenderProxy;
	FMaterialUniformBufferWriter Writer(Buffer);

	for (const FMaterialUniformParameterEvaluation& Slot : UniformTable.NumericParameterSlots)
	{
		const FMaterialNumericParameterInfo& Parameter = UniformTable.NumericParameters[Slot.ParameterIndex];

		UE::Shader::FValue Value;
		bool bFound = Proxy && Proxy->GetParameterShaderValue(Parameter.ParameterType, Parameter.ParameterInfo, Value, Context);
#if WITH_EDITOR
		bFound = bFound || Context.Material.TransientOverrides.GetNumericOverride(Parameter.ParameterType, Parameter.ParameterInfo, Value);
#endif // WITH_EDITOR
		if (!bFound)
		{
			Value = UniformTable.GetDefaultParameterValue(Parameter.ParameterType, Parameter.DefaultValueOffset);
		}

		// Only the leading components the material reads have a place in the buffer.
		Value.Type.ValueType = UE::Shader::MakeValueType(Value.Type.ValueType, Slot.ComponentCount);
		Value.Component.SetNum(Slot.ComponentCount);
		Writer.WriteValue(Slot.BufferOffset, Value);
	}

	for (const FMaterialTextureValueInfo& TextureValue : UniformTable.TextureValues)
	{
		switch (TextureValue.Value)
		{
			case EMaterialTextureValue::Size:
			case EMaterialTextureValue::TexelSize:
			{
				const UTexture* Texture = nullptr;
				const USparseVolumeTexture* SparseVolumeTexture = nullptr;
				Context.GetTextureParameterValue(TextureValue.ParameterInfo, TextureValue.TextureIndex, Texture);
				if (!Texture)
				{
					Context.GetTextureParameterValue(TextureValue.ParameterInfo, TextureValue.TextureIndex, SparseVolumeTexture);
				}
				Writer.WriteTextureSize(TextureValue.BufferOffset, TextureValue.ComponentCount, Texture, SparseVolumeTexture, TextureValue.Value == EMaterialTextureValue::TexelSize);
				break;
			}

			case EMaterialTextureValue::RuntimeVirtualTextureUniform:
			{
				const URuntimeVirtualTexture* Texture = nullptr;
				Context.GetTextureParameterValue(TextureValue.ParameterInfo, TextureValue.TextureIndex, Texture);
				Writer.WriteRuntimeVirtualTextureUniform(TextureValue.BufferOffset, TextureValue.ComponentCount, TextureValue.bDouble, Texture, TextureValue.Element);
				break;
			}

			// TODO
			case EMaterialTextureValue::ExternalTextureCoordinateScaleRotation:
			case EMaterialTextureValue::ExternalTextureCoordinateOffset:
			case EMaterialTextureValue::SparseVolumeTextureUniform:
				checkNoEntry();
				break;
		}
	}

	// The packed vectors of a material cache field are all read from one state of the field.
	struct FMaterialCacheFieldPackedUniform
	{
		FUintVector4 PackedEntry[8] = {};
	};
	TArray<TOptional<FMaterialCacheFieldPackedUniform>, TInlineAllocator<4>> MaterialCacheFields;
	MaterialCacheFields.SetNum(UniformTable.MaterialCacheFieldStacks.Num());

	for (const FMaterialUniformValueInfo& UniformValue : UniformTable.UniformValues)
	{
		const uint32 Offset = UniformValue.BufferOffset;
		const int32 SourceIndex = UniformValue.SourceIndex;
		switch (UniformValue.Value)
		{
			case EMaterialUniformValue::VirtualTexture:
			{
				const FVirtualTextureBinding Binding = ResolveVirtualTexture(Context, UniformTable, AllocatedVTs, SourceIndex);
				if (Binding.AllocatedVT == nullptr && InVTAllocationFallbacks.IsValidIndex(Binding.StackIndex))
				{
					// The stack is waiting to be allocated, it has a fallback color for each of its layers.
					Writer.WriteVirtualTextureFallbackUniform(Offset, InVTAllocationFallbacks[Binding.StackIndex].PackedLayerColor[Binding.LayerIndex]);
				}
				else
				{
					Writer.WriteVirtualTextureUniform(Offset, Binding.AllocatedVT, Binding.LayerIndex);
				}
				break;
			}

			case EMaterialUniformValue::VirtualTexturePageTable:
				Writer.WriteVirtualTexturePageTableUniform(Offset, AllocatedVTs[SourceIndex], UniformValue.Element);
				break;

			case EMaterialUniformValue::SparseVolumeTexture:
			{
				const FMaterialTextureParameterInfo& Parameter = UniformTable.TextureParameters[(uint32)EMaterialTextureParameterType::SparseVolume][SourceIndex];
				const USparseVolumeTexture* Texture = nullptr;
				Context.GetTextureParameterValue(Parameter.ParameterInfo, Parameter.TextureIndex, Texture);
				Writer.WriteSparseVolumeTextureUniform(Offset, Texture, UniformValue.Element);
				break;
			}

			case EMaterialUniformValue::VirtualTextureCollection:
			{
				const UTextureCollection* Collection = nullptr;
				UniformTable.TextureCollectionParameters[SourceIndex].GetTextureCollection(Context, Collection);
				Writer.WriteVirtualTextureCollectionUniform(Offset, Collection, UniformValue.Element);
				break;
			}

			case EMaterialUniformValue::MaterialCacheTag:
			{
				const FUintVector4 PackedTableUniform = UE::Materials::GetMaterialHost().GetMaterialCacheTagUniformData(UniformTable.MaterialCacheTagStacks[SourceIndex].TagGuid);
				Buffer.WriteWords(Offset, &PackedTableUniform, 4);
				break;
			}

			case EMaterialUniformValue::MaterialLayerSlotTable:
			{
				const FUintVector4 EmptyVector(UE::MaterialLayers::EmptySlotWord, UE::MaterialLayers::EmptySlotWord, UE::MaterialLayers::EmptySlotWord, UE::MaterialLayers::EmptySlotWord);
				Buffer.WriteWords(Offset, &EmptyVector, 4);
				break;
			}

			case EMaterialUniformValue::MaterialCacheField:
			{
				TOptional<FMaterialCacheFieldPackedUniform>& Data = MaterialCacheFields[SourceIndex];
				if (!Data.IsSet())
				{
					const UMaterialCacheField* Field = nullptr;
					FMaterialParameterValue Value;
					if (Proxy && Proxy->GetParameterValue(EMaterialParameterType::MaterialCacheField, UniformTable.MaterialCacheFieldStacks[SourceIndex].ParameterInfo, Value, Context))
					{
						Field = Value.MaterialCacheField;
					}
					FMaterialCacheFieldPackedUniform Packed;
					UE::Materials::GetMaterialHost().GetMaterialCacheFieldUniformData(Field, Packed.PackedEntry);
					Data = Packed;
				}
				Buffer.WriteWords(Offset, &Data->PackedEntry[UniformValue.Element], 4);
				break;
			}
		}
	}

	if (UniformTable.PreshaderData.bPreshader2)
	{
		UE::Shader::FPreshaderDataContext PreshaderContext(UniformTable.PreshaderData, Buffer.GetPrimitiveWords());
		UE::Preshader2::Evaluate(PreshaderContext);
	}

	// Mobile preview on a platform whose uniform buffers stay full precision: the half precision values are quantized.
	if (UniformTable.PreshaderData.bQuantizePreshaderToHalf)
	{
		const uint32 NumWords = UniformTable.NumPrimitiveFloat4s * 4;
		const uint32 NumHalfTailWords = UniformTable.NumHalfTailFloat4s * 4;
		Writer.QuantizeToHalf(0, UniformTable.NumHalfHeadFloat4s * 4);
		Writer.QuantizeToHalf(NumWords - NumHalfTailWords, NumHalfTailWords);
	}

	for (uint32 TypeIndex = 0; TypeIndex < NumMaterialTextureParameterTypes; ++TypeIndex)
	{
		const EMaterialTextureParameterType Type = (EMaterialTextureParameterType)TypeIndex;
		const TConstArrayView<FMaterialTextureParameterInfo> Parameters = UniformTable.TextureParameters[TypeIndex];
		for (int32 Index = 0; Index < Parameters.Num(); ++Index)
		{
			const FMaterialTextureParameterInfo& Parameter = Parameters[Index];
			if (Type == EMaterialTextureParameterType::Virtual)
			{
				const FVirtualTextureBinding Binding = ResolveVirtualTexture(Context, UniformTable, AllocatedVTs, Index);
				if (Binding.RuntimeTexture)
				{
					Writer.WriteVirtualTexture(Parameter.ResourceOffset, Binding.AllocatedVT, Binding.LayerIndex, Binding.RuntimeTexture);
				}
				else
				{
					Writer.WriteVirtualTexture(Parameter.ResourceOffset, Binding.AllocatedVT, Binding.LayerIndex, Binding.Texture);
				}
			}
			else if (Type == EMaterialTextureParameterType::SparseVolume)
			{
				const USparseVolumeTexture* Texture = nullptr;
				Context.GetTextureParameterValue(Parameter.ParameterInfo, Parameter.TextureIndex, Texture);
				Writer.WriteSparseVolumeTexture(Parameter.ResourceOffset, Texture);
			}
			else
			{
				const UTexture* Texture = ResolveTexture(Context, Type, Parameter);
				if (Type == EMaterialTextureParameterType::Standard2D && Texture && Texture->GetMaterialType() == MCT_TextureExternal)
				{
					UE_LOGF(LogMaterial, Warning, "External texture '%ls' is applied to the non-external Texture2D sampler of parameter '%ls' in material '%ls'. This may work by chance on some platforms but is not portable: change the sampler type to 'External'.",
						*Texture->GetName(), *Parameter.GetParameterName().ToString(), *Context.Material.GetFriendlyName());
				}
				Writer.WriteTexture(Parameter.ResourceOffset, Type, Texture, Parameter.SamplerSource);
			}
		}
	}

	for (const FMaterialExternalTextureParameterInfo& Parameter : UniformTable.ExternalTextureParameters)
	{
		FTextureRHIRef TextureRHI;
		FSamplerStateRHIRef SamplerStateRHI;
		if (!Parameter.GetExternalTexture(Context, TextureRHI, SamplerStateRHI))
		{
			TextureRHI = GWhiteTexture->TextureRHI;
			SamplerStateRHI = GWhiteTexture->SamplerStateRHI;
		}
		Buffer.WriteResource(Parameter.ResourceOffset, TextureRHI);
		Buffer.WriteResource(Parameter.ResourceOffset + SHADER_PARAMETER_POINTER_ALIGNMENT, SamplerStateRHI);
	}

	for (const FMaterialTextureCollectionParameterInfo& Parameter : UniformTable.TextureCollectionParameters)
	{
		const UTextureCollection* Collection = nullptr;
		Parameter.GetTextureCollection(Context, Collection);
		Writer.WriteTextureCollection(Parameter.ResourceOffset, Collection, Parameter.bIsVirtualCollection);
	}

	for (int32 StackIndex = 0; StackIndex < UniformTable.VTStacks.Num(); ++StackIndex)
	{
		const FMaterialVirtualTextureStack& Stack = UniformTable.VTStacks[StackIndex];
		Writer.WriteVirtualTexturePageTable(Stack.ResourceOffset, AllocatedVTs[StackIndex], Stack.GetNumLayers() > 4u);
	}

	for (const FMaterialCacheTagStack& Stack : UniformTable.MaterialCacheTagStacks)
	{
		if (Stack.bHasResources)
		{
			Writer.WriteMaterialCacheTag(Stack.ResourceOffset, UE::Materials::GetMaterialHost().GetMaterialCacheTagBindingData(Stack.TagGuid));
		}
	}

	FRHISamplerState* WrapSampler = nullptr;
	FRHISamplerState* ClampSampler = nullptr;
	::GetWorldGroupSamplerStates(WrapSampler, ClampSampler);
	Buffer.WriteResource(UniformTable.SharedSamplersOffset, WrapSampler);
	Buffer.WriteResource(UniformTable.SharedSamplersOffset + SHADER_PARAMETER_POINTER_ALIGNMENT, ClampSampler);
}
