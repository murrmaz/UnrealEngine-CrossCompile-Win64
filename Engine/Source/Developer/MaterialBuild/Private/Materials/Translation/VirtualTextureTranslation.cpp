// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/VirtualTextureTranslation.h"

#if WITH_EDITOR

#include "Engine/ITextureBuildHost.h"
#include "Engine/Texture.h"
#include "Engine/TextureCollection.h"
#include "MaterialCache/MaterialCacheAttribute.h"
#include "MaterialCacheDefinitions.h"
#include "MaterialCache/MaterialCacheCodeGen.h"
#include "Materials/Material.h"
#include "Materials/MaterialBuildUtils.h"
#include "Materials/MaterialExpressionUtils.h"
#include "Materials/MaterialSharedInternal.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialUniforms.h"
#include "Materials/Translation/MaterialTextureKindTranslation.h"
#include "Materials/Translation/SparseVolumeTextureTranslation.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRUserData.h"
#include "MIR/MIRValues.h"
#include "MaterialShared.h"
#include "Misc/MemStack.h"
#include "RenderUtils.h"
#include "RHIStrings.h"
#include "ShaderCore.h"
#include "VT/RuntimeVirtualTexture.h"
#include "VT/VirtualTextureScalability.h"

namespace MaterialTranslation
{

// Named, not anonymous: the MIR type tokens of the types here hash their names (see MIR::GetTypeToken).
namespace VirtualTextureTranslationPrivate
{

enum class ESourceKind : uint8
{
	Texture,
	RuntimeTexture,
	AdaptiveRuntimeTexture,
	MeshPaint,
	IndirectCollection,
	MaterialCache,
};

// Descriptors for handles that have no HLSL type and are only valid through inlined externs.
struct FInlineOnlyUserType final : MIR::TUserType<FInlineOnlyUserType>
{
	explicit FInlineOnlyUserType(FStringView InSpelling)
		: Spelling(InSpelling)
	{
	}

	virtual FString GetSpelling() const override
	{
		return FString(Spelling);
	}

private:
	FStringView Spelling;
};

struct FVirtualTextureType final : MIR::TUserType<FVirtualTextureType>
{
	FVirtualTextureType(FStringView InSpelling, ESourceKind InKind)
		: Kind(InKind)
		, Spelling(InSpelling)
	{
	}

	virtual FString GetSpelling() const override
	{
		return FString(Spelling);
	}

	ESourceKind Kind;

private:
	FStringView Spelling;
};

struct FMaterialCacheABufferType final : MIR::TUserType<FMaterialCacheABufferType>
{
	explicit FMaterialCacheABufferType(int32 InStackIndex)
		: StackIndex(InStackIndex)
		, Spelling(FString::Printf(TEXT("FMaterialCacheABuffer_%d"), InStackIndex))
	{
	}

	virtual FString GetSpelling() const override
	{
		return Spelling;
	}

	virtual FStringView GetHLSLSpelling() const override
	{
		return Spelling;
	}

	int32 StackIndex;

private:
	// Built once so HLSL printing can return a view without allocating.
	FString Spelling;
};

struct FSourceAnalysis
{
	ESourceKind Kind = ESourceKind::Texture;
	// The uniform of the physical texture of a streaming or runtime virtual texture.
	const MIR::FValue* TextureUniform{};
	int32 TextureReferenceIndex = INDEX_NONE;
	int32 PreknownLayerIndex = INDEX_NONE;
	int32 PreknownPageTableIndex = INDEX_NONE;
	int32 PreallocatedStackTextureIndex = INDEX_NONE;
	// The uniform of the collection an indirect virtual texture is loaded from.
	const MIR::FValue* CollectionUniform{};
	int32 MaterialCacheStackIndex = INDEX_NONE;
	int32 MaterialCacheLayerIndex = INDEX_NONE;
	const MIR::FValue* MaterialCacheTagOffset{};
	const UObject* PreallocatedSourceKey{};
};

struct FVTStackEntry
{
	MIR::FValue* TexCoord{};
	MIR::FValue* MipValue{};
	// The gradients the material gives the samples of the stack, null for samples that get their mip another way.
	MIR::FValue* ExplicitDdx{};
	MIR::FValue* ExplicitDdy{};
	MIR::FValue* SourceKey{};
	MIR::FValue* CanonicalRead{};
	const MIR::FValue* MaterialCacheTagOffset{};
	const UObject* PreallocatedSourceKey{};
	TArray<const MIR::FValue*, TInlineAllocator<VIRTUALTEXTURE_SPACE_MAXLAYERS>> ReservedTextureSources;
	TextureAddress AddressU = TA_MAX;
	TextureAddress AddressV = TA_MAX;
	ETextureMipValueMode MipValueMode = TMVM_None;
	ESourceKind Kind = ESourceKind::Texture;
	float AspectRatio = 1.0f;
	int32 PreallocatedStackTextureIndex = INDEX_NONE;
	int32 MaterialCacheStackIndex = INDEX_NONE;
	// The uniform of the virtual texture of each layer, null for a layer no texture is set to.
	TArray<const MIR::FValue*, TInlineAllocator<VIRTUALTEXTURE_SPACE_MAXLAYERS>> Layers;
	// Whether a read of the stack with feedback is analyzed in the pixel stage and in the compute stage.
	bool bPixelFeedback = false;
	bool bComputeFeedback = false;
	bool bIsAdaptive = false;
	// The index of the table data of the externs reading the stack.
	// Its uniforms are declared on its table, a stack is never shared across tables.
	int32 UniformTableDataIndex = 0;
};

// Per-translation VT and MaterialCache state.
struct FTranslationData
{
	TMap<const MIR::FValue*, FSourceAnalysis> Sources;
	TArray<FVTStackEntry> VTStacks;
	TArray<FMaterialCacheTagLayout> MaterialCacheLayouts;
	TArray<MIR::FValue*> PendingMaterialCacheOutputs;
	TArray<MIR::FValue*> PendingMaterialCacheErrors;
	TArray<const FMaterialCacheABufferType*> MaterialCacheABufferTypes;
	TArray<FMaterialParameterInfo> MaterialCacheFieldParameters;
};

// Static so each user type keeps one stable descriptor address.
static const FVirtualTextureType GVirtualTextureType{ TEXTVIEW("VirtualTexture"), ESourceKind::Texture };
static const FVirtualTextureType GRuntimeVirtualTextureType{ TEXTVIEW("RuntimeVirtualTexture"), ESourceKind::RuntimeTexture };
static const FVirtualTextureType GAdaptiveRuntimeVirtualTextureType{ TEXTVIEW("AdaptiveRuntimeVirtualTexture"), ESourceKind::AdaptiveRuntimeTexture };
static const FVirtualTextureType GMeshPaintVirtualTextureType{ TEXTVIEW("MeshPaintVirtualTexture"), ESourceKind::MeshPaint };
static const FInlineOnlyUserType GVirtualTextureCollectionType{ TEXTVIEW("VirtualTextureCollection") };
static const FVirtualTextureType GIndirectVirtualTextureType{ TEXTVIEW("IndirectVirtualTexture"), ESourceKind::IndirectCollection };
static const FVirtualTextureType GMaterialCacheVirtualTextureType{ TEXTVIEW("MaterialCacheVirtualTexture"), ESourceKind::MaterialCache };
static const MIR::FNamedUserType GVTPageTableResultType{ TEXTVIEW("VTPageTableResult") };
static const MIR::FNamedUserType GMaterialCacheFieldType{ TEXTVIEW("FMaterialCacheField") };
static const FInlineOnlyUserType GVTPageTableTexturesType{ TEXTVIEW("VirtualTexturePageTableTextures") };
static const FInlineOnlyUserType GMaterialCacheTagTexturesType{ TEXTVIEW("MaterialCacheTagTextures") };

static constexpr int32 NumVirtualCollectionUniforms = UE::HLSL::IndirectVirtualTextureUniformDWord4Count;

// Whether the page table of the stacks of a kind of source is in the uniform buffer of the material.
static bool HasPageTableUniforms(ESourceKind Kind)
{
	return Kind == ESourceKind::Texture || Kind == ESourceKind::RuntimeTexture || Kind == ESourceKind::AdaptiveRuntimeTexture;
}

static ESourceKind GetSourceKind(MIR::FType Type)
{
	const FVirtualTextureType* VirtualTextureType = Type.AsUserType<FVirtualTextureType>();
	check(VirtualTextureType);
	return VirtualTextureType->Kind;
}

static FSourceAnalysis& RegisterSource(FMaterialEmitter& Em, MIR::FValueRef Source)
{
	FSourceAnalysis& Analysis = Em.ModuleUserData().GetOrSetNew<FTranslationData>().Sources.FindOrAdd(Source);
	Analysis.Kind = GetSourceKind(Source->Type);
	return Analysis;
}

static const FSourceAnalysis* FindSourceAnalysis(const MIR::FModule& Module, const MIR::FValue* Source)
{
	const FTranslationData* Data = Module.UserData().Get<FTranslationData>();
	return Data ? Data->Sources.Find(Source ? Source->GetUnderlyingValue() : nullptr) : nullptr;
}

static FSourceAnalysis& AddSourceAnalysis(MIR::FExternAnalysisContext& Context, ESourceKind Kind)
{
	FSourceAnalysis& Analysis = Context.Module->UserData().GetOrSetNew<FTranslationData>().Sources.FindOrAdd(Context.Extern_Internal);
	Analysis.Kind = Kind;
	return Analysis;
}

static FSourceAnalysis& AddSourceAnalysis(MIR::FExternAnalysisContext& Context)
{
	return AddSourceAnalysis(Context, GetSourceKind(Context.Extern_Internal->Type));
}

static const TCHAR* GetMaterialUniformBufferName(MIR::EStage Stage)
{
	return MaterialTranslation::GetMaterialUBName(Stage);
}

static EMaterialSamplerType PromoteSamplerType(EMaterialSamplerType SamplerType)
{
	switch (SamplerType)
	{
		case SAMPLERTYPE_Color: return SAMPLERTYPE_VirtualColor;
		case SAMPLERTYPE_Grayscale: return SAMPLERTYPE_VirtualGrayscale;
		case SAMPLERTYPE_Alpha: return SAMPLERTYPE_VirtualAlpha;
		case SAMPLERTYPE_Normal: return SAMPLERTYPE_VirtualNormal;
		case SAMPLERTYPE_Masks: return SAMPLERTYPE_VirtualMasks;
		case SAMPLERTYPE_LinearColor: return SAMPLERTYPE_VirtualLinearColor;
		case SAMPLERTYPE_LinearGrayscale: return SAMPLERTYPE_VirtualLinearGrayscale;
		default: return SamplerType;
	}
}

static void PrintIndirectCollectionUniformArgs(MIR::FExternPrinterHLSL& Printer, const MIR::FValue* CollectionUniform)
{
	for (int32 Index = 0; Index < NumVirtualCollectionUniforms; ++Index)
	{
		if (Index > 0)
		{
			Printer << TEXTVIEW(", ");
		}
		Printer << GetPackedUniform(Printer, EMaterialUniformSourceKind::VirtualTextureCollection, CollectionUniform, 0, Index);
	}
}

struct FVirtualTextureSourceExtern
{
	MIR::FType Type;
	int16 VTLayerIndex;
	uint16 VTPageTableIndex;

	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name = TEXTVIEW("VirtualTextureSource"),
			.Type = Type,
			.Flags = MIR::EExternFlags::ForceInline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
		};
	}

	void Analyze(MIR::FExternAnalysisContext& Context)
	{
		const MIR::FTextureUniformRef* Uniform = Context.GetArgument(0)->As<MIR::FTextureUniformRef>();
		check(Uniform);

		const int32 TextureReferenceIndex = MaterialTranslation::GetMaterialUniformTableData(Context).ResolveTextureIndex(Uniform->Texture);
		ReadPackedUniform(Context, EMaterialUniformSourceKind::VirtualTexture, Uniform);

		FSourceAnalysis& Analysis = AddSourceAnalysis(Context);
		Analysis.TextureUniform = Uniform;
		Analysis.TextureReferenceIndex = TextureReferenceIndex;
		Analysis.PreknownLayerIndex = VTLayerIndex;
		Analysis.PreknownPageTableIndex = VTPageTableIndex;
		Analysis.PreallocatedStackTextureIndex = VTLayerIndex == INDEX_NONE ? INDEX_NONE : TextureReferenceIndex;
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << MaterialTranslation::GetMaterialUniformTableData(Printer).Resource(EMaterialTableResource::VirtualTexturePhysical, GetTextureRow(*Printer.Module, Printer.Arg(0)));
	}

	void CopyTo(FVirtualTextureSourceExtern& Other) const
	{
		Other.Type = Type;
		Other.VTLayerIndex = VTLayerIndex;
		Other.VTPageTableIndex = VTPageTableIndex;
	}
};

struct FVirtualTextureCustomHLSLInputExtern
{
	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name = TEXTVIEW("VirtualTextureCustomHLSLInput"),
			.Type = MIR::FType::MakeTexture2D(),
			.Flags = MIR::EExternFlags::ForceInline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
		};
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << Printer.Arg(0);
	}
};

struct FMeshPaintTextureExtern
{
	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name = TEXTVIEW("MeshPaintVirtualTexture"),
			.Type = GetMeshPaintVirtualTextureType(),
			.Flags = MIR::EExternFlags::ForceInline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
		};
	}

	void Analyze(MIR::FExternAnalysisContext& Context)
	{
		AddSourceAnalysis(Context);
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << TEXTVIEW("Scene.MeshPaint.PhysicalTexture");
	}
};

struct FVirtualTextureCollectionExtern
{
	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name = TEXTVIEW("VirtualTextureCollection"),
			.Type = MIR::FType::MakeUserType(&GVirtualTextureCollectionType),
			.Flags = MIR::EExternFlags::ForceInline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
		};
	}

	void Analyze(MIR::FExternAnalysisContext& Context)
	{
		const MIR::FValue* Uniform = Context.GetArgument(0);
		for (int32 Index = 0; Index < NumVirtualCollectionUniforms; ++Index)
		{
			ReadPackedUniform(Context, EMaterialUniformSourceKind::VirtualTextureCollection, Uniform, 0, Index);
		}

		AddSourceAnalysis(Context, ESourceKind::IndirectCollection).CollectionUniform = Uniform;
		FMaterialModuleData::Get(*Context.Module).IntegerEnvironmentDefines.Add(FName("TEXTURE_COLLECTION_PACKED_UNIFORMS"), 1);
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << MaterialTranslation::GetMaterialUniformTableData(Printer).Resource(EMaterialTableResource::VirtualTextureCollection, GetTextureRow(*Printer.Module, Printer.Arg(0)));
	}
};

static const FVirtualTextureCollectionExtern* GetVirtualCollection(const MIR::FValue* Value)
{
	Value = Value ? Value->GetUnderlyingValue() : nullptr;
	return Value ? Value->AsExternDefinition<FVirtualTextureCollectionExtern>() : nullptr;
}

// A virtual texture selected at runtime from a collection.
struct FIndirectVirtualTextureExtern
{
	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name = TEXTVIEW("IndirectVirtualTexture"),
			.Type = MIR::FType::MakeUserType(&GIndirectVirtualTextureType),
			.Flags = MIR::EExternFlags::ForceInline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
		};
	}

	void Analyze(MIR::FExternAnalysisContext& Context)
	{
		// Null when the collection failed analysis, which already reported the error.
		const FSourceAnalysis* CollectionAnalysis = FindSourceAnalysis(*Context.Module, Context.GetArgument(0));
		if (!CollectionAnalysis)
		{
			return;
		}
		const MIR::FValue* CollectionUniform = CollectionAnalysis->CollectionUniform;
		AddSourceAnalysis(Context).CollectionUniform = CollectionUniform;
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << TEXTVIEW("LoadIndirectVirtualTexture(") << Printer.Arg(0) << TEXTVIEW(", GetIndirectVirtualTextureUniform(");
		PrintIndirectCollectionUniformArgs(Printer, FindSourceAnalysis(*Printer.Module, Printer.Arg(0))->CollectionUniform);
		Printer << TEXTVIEW("), ") << Printer.Arg(1) << TEXT(')');
	}
};

struct FVirtualTextureCollectionCountExtern
{
	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name = TEXTVIEW("VirtualTextureCollectionCount"),
			.Type = MIR::FType::MakeIntScalar(),
			.Flags = MIR::EExternFlags::ForceInline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
		};
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << TEXTVIEW("GetIndirectVirtualTextureCount(GetIndirectVirtualTextureUniform(");
		PrintIndirectCollectionUniformArgs(Printer, FindSourceAnalysis(*Printer.Module, Printer.Arg(0))->CollectionUniform);
		Printer << TEXTVIEW("))");
	}
};

struct FMaterialCacheTextureExtern
{
	int32 StackIndex;
	int32 LayerIndex;

	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name = TEXTVIEW("MaterialCacheVirtualTexture"),
			.Type = MIR::FType::MakeUserType(&GMaterialCacheVirtualTextureType),
			.Flags = MIR::EExternFlags::ForceInline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
			.GraphProperties = MIR::EGraphProperties::DisabledInLayers,
		};
	}

	void Analyze(MIR::FExternAnalysisContext& Context)
	{
		// The material cache members are read from the material buffer only.
		// The source is still recorded, the externs that read it expect one.
		if (!MaterialTranslation::GetMaterialUniformTableData(Context).IsRoot())
		{
			Context.Error(TEXT("Material cache textures are only supported in the root uniform table."));
		}
		ReadTextureUniform(Context, MIR::FType::MakeUserType(&GMaterialCacheTagTexturesType), EMaterialUniformSourceKind::MaterialCacheTag, StackIndex);

		FSourceAnalysis& Analysis = AddSourceAnalysis(Context);
		Analysis.MaterialCacheStackIndex = StackIndex;
		Analysis.MaterialCacheLayerIndex = LayerIndex;
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << GetMaterialUniformBufferName(Printer.Stage) << TEXTVIEW(".MaterialCacheTagPhysical_")
			<< StackIndex * static_cast<int32>(MaterialCacheMaxRuntimeLayers) + LayerIndex;
	}

	void CopyTo(FMaterialCacheTextureExtern& Other) const
	{
		Other.StackIndex = StackIndex;
		Other.LayerIndex = LayerIndex;
	}
};

// Binds a MaterialCache texture source to an optional tag descriptor offset.
struct FMaterialCacheBindingExtern
{
	int16 AnalysisStackIndex;
	int16 AnalysisLayerIndex;

	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name = TEXTVIEW("MaterialCacheBinding"),
			.Type = MIR::FType::MakeUserType(&GMaterialCacheVirtualTextureType),
			.Flags = MIR::EExternFlags::ForceInline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
			.GraphProperties = MIR::EGraphProperties::DisabledInLayers,
		};
	}

	void Analyze(MIR::FExternAnalysisContext& Context)
	{
		const FSourceAnalysis* TextureAnalysis = FindSourceAnalysis(*Context.Module, Context.GetArgument(0));
		check(TextureAnalysis);
		const int32 StackIndex = TextureAnalysis->MaterialCacheStackIndex;
		const int32 LayerIndex = TextureAnalysis->MaterialCacheLayerIndex;
		FSourceAnalysis& Analysis = AddSourceAnalysis(Context);
		Analysis.MaterialCacheStackIndex = StackIndex;
		Analysis.MaterialCacheLayerIndex = LayerIndex;
		Analysis.MaterialCacheTagOffset = Context.GetNumArguments() > 1 ? Context.GetArgument(1) : nullptr;
		AnalysisStackIndex = Analysis.MaterialCacheStackIndex;
		AnalysisLayerIndex = Analysis.MaterialCacheLayerIndex;
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << GetMaterialUniformBufferName(Printer.Stage) << TEXTVIEW(".MaterialCacheTagBuffer_") << AnalysisStackIndex << TEXT('[');
		if (Printer.Arguments.Num() > 1)
		{
			Printer << Printer.Arg(1);
		}
		else
		{
			Printer << TEXTVIEW("GetMaterialCacheTagOffset(GetPrimitiveData(Parameters.PrimitiveId))");
		}
		Printer << TEXT(']');
	}

	void CopyTo(FMaterialCacheBindingExtern& Other) const
	{
		Other.AnalysisStackIndex = AnalysisStackIndex;
		Other.AnalysisLayerIndex = AnalysisLayerIndex;
	}
};

struct FVTPageTableExtern
{
	TextureAddress AddressU;
	TextureAddress AddressV;
	ETextureMipValueMode MipValueMode;
	float AspectRatio;
	int16 AnalysisStackIndex;
	uint8 bEnableFeedback : 1;
	uint8 bHasDerivatives : 1;
	uint8 bHasMipValue : 1;
	uint8 bIsAdaptive : 1;
	// Whether the material gives the derivatives, rather than the emitter deriving them from the coordinates.
	uint8 bHasExplicitDerivatives : 1;

	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name = TEXTVIEW("VirtualTexturePageTable"),
			.Type = MIR::FType::MakeUserType(&GVTPageTableResultType),
			.Flags = MIR::EExternFlags::NoDifferentials | MIR::EExternFlags::Pure | (UsesScreenSpaceDerivatives() ? MIR::EExternFlags::UsesScreenSpaceDerivatives : MIR::EExternFlags::None),
			.TextureCoordinateArgumentMask = (1u << 1) | (1u << 2) | (1u << 3),
		};
	}

	// Whether the lookup picks its mip from screen-space derivatives, given neither a level nor derivatives.
	bool UsesScreenSpaceDerivatives() const
	{
		return MipValueMode != TMVM_MipLevel && MipValueMode != TMVM_Derivative && !bHasDerivatives;
	}

	void AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
	{
		FTranslationData& Data = Context.Module->UserData().GetOrSetNew<FTranslationData>();
		check(Data.VTStacks.IsValidIndex(AnalysisStackIndex));
		FVTStackEntry& Stack = Data.VTStacks[AnalysisStackIndex];
		const FSourceAnalysis* Source = FindSourceAnalysis(*Context.Module, Context.GetArgument(0));
		check(Source);
		Stack.PreallocatedStackTextureIndex = Source->PreallocatedStackTextureIndex;

		// The textures of the page table, and the two uniforms the renderer packs for it.
		if (HasPageTableUniforms(Stack.Kind))
		{
			ReadTextureUniform(Context, MIR::FType::MakeUserType(&GVTPageTableTexturesType), EMaterialUniformSourceKind::VirtualTexturePageTable, AnalysisStackIndex);
			ReadPackedUniform(Context, EMaterialUniformSourceKind::VirtualTexturePageTable, nullptr, AnalysisStackIndex, 0);
			ReadPackedUniform(Context, EMaterialUniformSourceKind::VirtualTexturePageTable, nullptr, AnalysisStackIndex, 1);
		}
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		using namespace MIR::PrintTokens;

		Printer << TEXTVIEW("TextureLoadVirtualPageTable");
		if (bIsAdaptive)
		{
			Printer << TEXTVIEW("Adaptive");
		}
		if (MipValueMode == TMVM_MipLevel)
		{
			Printer << TEXTVIEW("Level");
		}
		else if (MipValueMode == TMVM_Derivative || bHasDerivatives)
		{
			Printer << TEXTVIEW("Grad");
		}

		const FSourceAnalysis* Source = FindSourceAnalysis(*Printer.Module, Printer.Arg(0));
		check(Source);
		const FStringView UniformBuffer = GetMaterialUniformBufferName(Printer.Stage);
		FMaterialUniformTableData const& TableData = MaterialTranslation::GetMaterialUniformTableData(Printer);
		Printer << BeginArgs << ListSeparator;
		if (Source->Kind == ESourceKind::IndirectCollection)
		{
			Printer << TableData.Resource(EMaterialTableResource::VirtualTextureCollectionPageTable, GetTextureRow(*Printer.Module, Source->CollectionUniform))
				<< ListSeparator << TEXTVIEW("UnpackIndirectVirtualTexturePageTableUniform(") << Printer.Arg(0)
				<< TEXTVIEW(", GetIndirectVirtualTextureUniform(");
			PrintIndirectCollectionUniformArgs(Printer, Source->CollectionUniform);
			Printer << TEXTVIEW(").PackedPageTableUniform[0], GetIndirectVirtualTextureUniform(");
			PrintIndirectCollectionUniformArgs(Printer, Source->CollectionUniform);
			Printer << TEXTVIEW(").PackedPageTableUniform[1])");
		}
		else if (Source->Kind == ESourceKind::MaterialCache)
		{
			Printer << UniformBuffer << TEXTVIEW(".MaterialCacheTagPageTable0_") << Source->MaterialCacheStackIndex
				<< ListSeparator << TEXTVIEW("MaterialCacheUnpackPageTableUniform(") << Printer.Arg(0) << TEXTVIEW(".PackedUniform)");
		}
		else if (Source->Kind == ESourceKind::MeshPaint)
		{
			Printer << TEXTVIEW("Scene.MeshPaint.PageTableTexture")
				<< ListSeparator << TEXTVIEW("VTPageTableUniform_Unpack(GetMeshPaintTextureDescriptor(GetPrimitiveData(Parameters)))");
		}
		else
		{
			const FTranslationData* Data = Printer.Module->UserData().Get<FTranslationData>();
			const int32 StackRow = GetTextureRow(Printer, MIR::FType::MakeUserType(&GVTPageTableTexturesType), EMaterialUniformSourceKind::VirtualTexturePageTable, AnalysisStackIndex);
			Printer << TableData.Resource(EMaterialTableResource::VirtualTexturePageTable0, StackRow);
			if (Data->VTStacks[AnalysisStackIndex].Layers.Num() > 4)
			{
				Printer << TEXTVIEW(", ") << TableData.Resource(EMaterialTableResource::VirtualTexturePageTable1, StackRow);
			}
			if (bIsAdaptive)
			{
				Printer << TEXTVIEW(", ") << TableData.Resource(EMaterialTableResource::VirtualTexturePageTableIndirection, StackRow);
			}
			Printer << ListSeparator << TEXTVIEW("VTPageTableUniform_Unpack(")
				<< GetPackedUniform(Printer, EMaterialUniformSourceKind::VirtualTexturePageTable, nullptr, AnalysisStackIndex, 0) << TEXTVIEW(", ")
				<< GetPackedUniform(Printer, EMaterialUniformSourceKind::VirtualTexturePageTable, nullptr, AnalysisStackIndex, 1) << TEXTVIEW(")");
		}

		Printer << ListSeparator << Printer.Arg(1)
			<< ListSeparator << FStringView(MaterialTranslation::GetVTAddressMode(AddressU))
			<< ListSeparator << FStringView(MaterialTranslation::GetVTAddressMode(AddressV));

		switch (MipValueMode)
		{
			case TMVM_None:
			case TMVM_MipBias:
				if (bHasDerivatives)
				{
					Printer << ListSeparator << Printer.Arg(2) << ListSeparator << Printer.Arg(3);
				}
				else
				{
					Printer << ListSeparator;
					if (bHasMipValue)
					{
						Printer << Printer.Arg(4);
					}
					else
					{
						Printer << 0.0f;
					}
				}
				break;
			case TMVM_MipLevel:
				Printer << ListSeparator << Printer.Arg(4);
				break;
			case TMVM_Derivative:
				Printer << ListSeparator << Printer.Arg(2) << ListSeparator << Printer.Arg(3);
				break;
			default:
				checkNoEntry();
				break;
		}

		if (MipValueMode != TMVM_MipLevel)
		{
			Printer << ListSeparator << TEXTVIEW("Parameters.SvPosition.xy");
		}
		if (bEnableFeedback && (Printer.Stage == MIR::Stage_Pixel || Printer.Stage == MIR::Stage_Compute))
		{
			Printer << ListSeparator << TEXTVIEW("Parameters.VirtualTextureFeedback");
		}
		Printer << EndArgs;
	}

	void CopyTo(FVTPageTableExtern& Other) const
	{
		Other.AddressU = AddressU;
		Other.AddressV = AddressV;
		Other.MipValueMode = MipValueMode;
		Other.AspectRatio = AspectRatio;
		Other.AnalysisStackIndex = AnalysisStackIndex;
		Other.bEnableFeedback = bEnableFeedback;
		Other.bHasDerivatives = bHasDerivatives;
		Other.bHasMipValue = bHasMipValue;
		Other.bIsAdaptive = bIsAdaptive;
		Other.bHasExplicitDerivatives = bHasExplicitDerivatives;
	}
};

static int32 FindVTStack(const FTranslationData& Data, const int32 InUniformTableDataIndex, const FVTPageTableExtern& PageTable, TConstArrayView<MIR::FValue*> Arguments, const FSourceAnalysis& SourceAnalysis)
{
	// Use the source value as part of the key only for indirect collections.
	const MIR::FValue* Source = Arguments[0];
	const MIR::FValue* SourceKey = SourceAnalysis.Kind == ESourceKind::IndirectCollection ? Source : nullptr;
	for (int32 StackIndex = 0; StackIndex < Data.VTStacks.Num(); ++StackIndex)
	{
		const FVTStackEntry& Stack = Data.VTStacks[StackIndex];
		const bool bStackIsFull =
			Stack.ReservedTextureSources.Num() >= VIRTUALTEXTURE_SPACE_MAXLAYERS
			&& !Stack.ReservedTextureSources.Contains(Source);
		if (!bStackIsFull
			&& Stack.UniformTableDataIndex == InUniformTableDataIndex
			&& Stack.Kind == SourceAnalysis.Kind
			&& Stack.SourceKey == SourceKey
			&& Stack.TexCoord == Arguments[1]
			&& Stack.AddressU == PageTable.AddressU
			&& Stack.AddressV == PageTable.AddressV
			&& Stack.MipValue == (PageTable.bHasMipValue ? Arguments[4] : nullptr)
			&& Stack.MipValueMode == PageTable.MipValueMode
			&& Stack.ExplicitDdx == (PageTable.bHasExplicitDerivatives ? Arguments[2] : nullptr)
			&& Stack.ExplicitDdy == (PageTable.bHasExplicitDerivatives ? Arguments[3] : nullptr)
			&& Stack.bIsAdaptive == PageTable.bIsAdaptive
			&& Stack.AspectRatio == PageTable.AspectRatio
			&& Stack.PreallocatedSourceKey == SourceAnalysis.PreallocatedSourceKey
			&& Stack.MaterialCacheStackIndex == SourceAnalysis.MaterialCacheStackIndex
			&& Stack.MaterialCacheTagOffset == SourceAnalysis.MaterialCacheTagOffset)
		{
			return StackIndex;
		}
	}
	return INDEX_NONE;
}

static int32 ReserveVTStack(MIR::FExternPreAnalysisContext& Context, MIR::FExtern& PageTableExtern, FVTPageTableExtern& PageTable)
{
	FTranslationData& Data = Context.Module->UserData().GetOrSetNew<FTranslationData>();
	TConstArrayView<MIR::FValue*> Arguments = PageTableExtern.GetArguments();
	const FSourceAnalysis* SourceAnalysis = FindSourceAnalysis(*Context.Module, Arguments[0]);
	check(SourceAnalysis);

	const int32 UniformTableDataIndex = MaterialTranslation::GetMaterialUniformTableData(Context).GetIndex();
	const int32 ExistingStackIndex = FindVTStack(Data, UniformTableDataIndex, PageTable, Arguments, *SourceAnalysis);
	if (ExistingStackIndex != INDEX_NONE)
	{
		FVTStackEntry& Stack = Data.VTStacks[ExistingStackIndex];
		Stack.ReservedTextureSources.AddUnique(Arguments[0]);
		PageTable.AnalysisStackIndex = IntCastChecked<int16>(ExistingStackIndex);
		return ExistingStackIndex;
	}

	FVTStackEntry& Stack = Data.VTStacks.AddDefaulted_GetRef();
	Stack.TexCoord = Arguments[1];
	Stack.MipValue = PageTable.bHasMipValue ? Arguments[4] : nullptr;
	Stack.ExplicitDdx = PageTable.bHasExplicitDerivatives ? Arguments[2] : nullptr;
	Stack.ExplicitDdy = PageTable.bHasExplicitDerivatives ? Arguments[3] : nullptr;
	Stack.SourceKey = SourceAnalysis->Kind == ESourceKind::IndirectCollection ? Arguments[0] : nullptr;
	Stack.CanonicalRead = &PageTableExtern;
	Stack.MaterialCacheTagOffset = SourceAnalysis->MaterialCacheTagOffset;
	Stack.ReservedTextureSources.Add(Arguments[0]);
	Stack.AddressU = PageTable.AddressU;
	Stack.AddressV = PageTable.AddressV;
	Stack.MipValueMode = PageTable.MipValueMode;
	Stack.Kind = SourceAnalysis->Kind;
	Stack.AspectRatio = PageTable.AspectRatio;
	Stack.PreallocatedSourceKey = SourceAnalysis->PreallocatedSourceKey;
	Stack.PreallocatedStackTextureIndex = SourceAnalysis->PreallocatedStackTextureIndex;
	Stack.MaterialCacheStackIndex = SourceAnalysis->MaterialCacheStackIndex;
	Stack.bIsAdaptive = PageTable.bIsAdaptive;
	Stack.UniformTableDataIndex = UniformTableDataIndex;

	const int32 StackIndex = Data.VTStacks.Num() - 1;
	PageTable.AnalysisStackIndex = IntCastChecked<int16>(StackIndex);
	return StackIndex;
}

static void PrintSamplerProcessingPrefix(MIR::FExternPrinterHLSL& Printer, EMaterialSamplerType SamplerType, bool& bOutNeedsSuffix)
{
	bOutNeedsSuffix = true;
	switch (SamplerType)
	{
		case SAMPLERTYPE_External: Printer << TEXTVIEW("ProcessMaterialExternalTextureLookup("); break;
		case SAMPLERTYPE_Color: Printer << TEXTVIEW("ProcessMaterialColorTextureLookup("); break;
		case SAMPLERTYPE_VirtualColor: Printer << TEXTVIEW("ProcessMaterialVirtualColorTextureLookup("); break;
		case SAMPLERTYPE_LinearColor:
		case SAMPLERTYPE_VirtualLinearColor: Printer << TEXTVIEW("ProcessMaterialLinearColorTextureLookup("); break;
		case SAMPLERTYPE_Alpha:
		case SAMPLERTYPE_VirtualAlpha:
		case SAMPLERTYPE_DistanceFieldFont: Printer << TEXTVIEW("ProcessMaterialAlphaTextureLookup("); break;
		case SAMPLERTYPE_Grayscale:
		case SAMPLERTYPE_VirtualGrayscale: Printer << TEXTVIEW("ProcessMaterialGreyscaleTextureLookup("); break;
		case SAMPLERTYPE_LinearGrayscale:
		case SAMPLERTYPE_VirtualLinearGrayscale: Printer << TEXTVIEW("ProcessMaterialLinearGreyscaleTextureLookup("); break;
		case SAMPLERTYPE_Normal: Printer << TEXTVIEW("UnpackNormalMap("); break;
		case SAMPLERTYPE_VirtualNormal: Printer << TEXTVIEW("UnpackNormalMapVT("); break;
		case SAMPLERTYPE_Masks:
		case SAMPLERTYPE_VirtualMasks:
		case SAMPLERTYPE_Data: bOutNeedsSuffix = false; break;
		default: checkNoEntry(); break;
	}
}

struct FVirtualTextureSampleExtern
{
	EMaterialSamplerType SamplerType;
	ESamplerSourceMode SamplerSourceMode;
	int16 VTLayerIndex;
	MIR::EExternOutputPrecision OutputPrecision;
	uint8 bUseAnisoSampler : 1;
	uint8 bPointSample : 1;

	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name = TEXTVIEW("VirtualTextureSample"),
			.Type = MIR::FType::MakeFloatVector(4),
			.Flags = MIR::EExternFlags::NoDifferentials | MIR::EExternFlags::Pure,
			.EstimatedTextureSamples = 1,
			.OutputPrecision = OutputPrecision,
		};
	}

	// Reserves a VT stack and canonicalizes equivalent page-table arguments.
	void PreAnalyze(MIR::FExternPreAnalysisContext& Context)
	{
		MIR::FValue* PageTableValue = Context.GetArgument(5);
		MIR::FExtern* PageTableExtern = PageTableValue->As<MIR::FExtern>();
		FVTPageTableExtern* PageTable = PageTableValue->AsExternDefinition<FVTPageTableExtern>();
		check(PageTableExtern && PageTable);

		FTranslationData& Data = Context.Module->UserData().GetOrSetNew<FTranslationData>();
		const int32 StackIndex = ReserveVTStack(Context, *PageTableExtern, *PageTable);
		FVTStackEntry& Stack = Data.VTStacks[StackIndex];
		if (Stack.CanonicalRead == PageTableValue)
		{
			return;
		}
		if ((PageTableValue->Flags & MIR::EValueFlags::AnalyzedInAllStagesMask) != MIR::EValueFlags::None)
		{
			return;
		}

		// Require matching analytical derivatives before sharing the page-table read.
		const MIR::FExtern* CanonicalExtern = Stack.CanonicalRead->As<MIR::FExtern>();
		check(CanonicalExtern);
		TConstArrayView<MIR::FValue*> CanonicalArguments = CanonicalExtern->GetArguments();
		TConstArrayView<MIR::FValue*> PageArguments = PageTableValue->As<MIR::FExtern>()->GetArguments();
		if (CanonicalArguments[2] != PageArguments[2] || CanonicalArguments[3] != PageArguments[3])
		{
			return;
		}

		FVTPageTableExtern* CanonicalPageTable = Stack.CanonicalRead->AsExternDefinition<FVTPageTableExtern>();
		check(CanonicalPageTable);
		CanonicalPageTable->bEnableFeedback |= PageTable->bEnableFeedback;
		Context.SetArgument(5, Stack.CanonicalRead);
	}

	void Analyze(MIR::FExternAnalysisContext& Context)
	{
		// Shared sources can accumulate precision requests until graph construction finishes.
		const MIR::EPrecisionFlags TexturePrecision = Context.GetArgument(0)->GetUnderlyingValue()->PrecisionFlags;
		if (EnumHasAnyFlags(TexturePrecision, MIR::EPrecisionFlags::FullRequested))
		{
			OutputPrecision = MIR::EExternOutputPrecision::Full;
		}
		else if (EnumHasAnyFlags(TexturePrecision, MIR::EPrecisionFlags::HalfRequested))
		{
			OutputPrecision = MIR::EExternOutputPrecision::Half;
		}
	}

	void AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
	{
		const FSourceAnalysis* Source = FindSourceAnalysis(*Context.Module, Context.GetArgument(0));
		check(Source);
		const FVTPageTableExtern* PageTable = Context.GetArgument(5)->AsExternDefinition<FVTPageTableExtern>();
		check(PageTable);
		FTranslationData& Data = Context.Module->UserData().GetOrSetNew<FTranslationData>();
		check(Data.VTStacks.IsValidIndex(PageTable->AnalysisStackIndex));
		FVTStackEntry& Stack = Data.VTStacks[PageTable->AnalysisStackIndex];
		Stack.bPixelFeedback |= PageTable->bEnableFeedback && Stage == MIR::Stage_Pixel;
		Stack.bComputeFeedback |= PageTable->bEnableFeedback && Stage == MIR::Stage_Compute;

		if (Source->Kind == ESourceKind::MaterialCache)
		{
			ReadPackedUniform(Context, EMaterialUniformSourceKind::MaterialCacheTag, nullptr, Source->MaterialCacheStackIndex);
		}

		// Reuse a preallocated layer, allocate a regular layer, or use layer zero for external sources.
		if (!Source->TextureUniform)
		{
			VTLayerIndex = 0;
		}
		else if (Source->PreknownLayerIndex != INDEX_NONE)
		{
			VTLayerIndex = IntCastChecked<int16>(Source->PreknownPageTableIndex);
			if (Stack.Layers.Num() <= Source->PreknownLayerIndex)
			{
				Stack.Layers.SetNumZeroed(Source->PreknownLayerIndex + 1);
			}
			Stack.Layers[Source->PreknownLayerIndex] = Source->TextureUniform;
		}
		else
		{
			VTLayerIndex = IntCastChecked<int16>(Stack.Layers.AddUnique(Source->TextureUniform));
		}
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		using namespace MIR::PrintTokens;

		bool bNeedsProcessSuffix = false;
		PrintSamplerProcessingPrefix(Printer, SamplerType, bNeedsProcessSuffix);

		const FSourceAnalysis* Source = FindSourceAnalysis(*Printer.Module, Printer.Arg(0));
		check(Source);
		const FStringView UniformBuffer = GetMaterialUniformBufferName(Printer.Stage);
		FMaterialUniformTableData const& TableData = MaterialTranslation::GetMaterialUniformTableData(Printer);
		Printer << TEXTVIEW("TextureVirtualSample") << BeginArgs << ListSeparator;
		if (Source->Kind == ESourceKind::IndirectCollection)
		{
			const FStringView SharedSampler = bUseAnisoSampler
				? TEXTVIEW("View.SharedBilinearAnisoClampedSampler")
				: TEXTVIEW("View.SharedBilinearClampedSampler");
			const int32 CollectionRow = GetTextureRow(*Printer.Module, Source->CollectionUniform);
			Printer << TableData.Resource(EMaterialTableResource::VirtualTextureCollectionPhysical, CollectionRow)
				<< TEXTVIEW(", GetMaterialSharedSampler(") << TableData.Resource(EMaterialTableResource::VirtualTextureCollectionSampler, CollectionRow)
				<< TEXTVIEW(", ") << SharedSampler << TEXTVIEW(")")
				<< ListSeparator << Printer.Arg(5) << ListSeparator << 0 << ListSeparator
				<< TEXTVIEW("VTUniform_Unpack(GetIndirectVirtualTextureUniform(");
			PrintIndirectCollectionUniformArgs(Printer, Source->CollectionUniform);
			Printer << TEXTVIEW(").PackedUniform)");
		}
		else if (Source->Kind == ESourceKind::MeshPaint)
		{
			Printer << TEXTVIEW("Scene.MeshPaint.PhysicalTexture, View.SharedBilinearClampedSampler")
				<< ListSeparator << Printer.Arg(5) << ListSeparator << static_cast<int32>(VTLayerIndex)
				<< ListSeparator << TEXTVIEW("VTUniform_Unpack(Scene.MeshPaint.PackedUniform)");
		}
		else if (Source->Kind == ESourceKind::MaterialCache)
		{
			Printer << UniformBuffer << TEXTVIEW(".MaterialCacheTagPhysical_")
				<< Source->MaterialCacheStackIndex * static_cast<int32>(MaterialCacheMaxRuntimeLayers) + Source->MaterialCacheLayerIndex
				<< TEXTVIEW(", ") << (bPointSample ? TEXTVIEW("View.SharedPointClampedSampler") : TEXTVIEW("View.SharedBilinearClampedSampler"))
				<< ListSeparator << Printer.Arg(5) << ListSeparator << 0 << ListSeparator
				<< TEXTVIEW("VTUniform_Unpack(") << GetPackedUniform(Printer, EMaterialUniformSourceKind::MaterialCacheTag, nullptr, Source->MaterialCacheStackIndex) << TEXTVIEW(")");
		}
		else
		{
			const int32 TextureRow = GetTextureRow(*Printer.Module, Source->TextureUniform);
			Printer << TableData.Resource(EMaterialTableResource::VirtualTexturePhysical, TextureRow) << TEXTVIEW(", ");
			if (SamplerSourceMode == SSM_FromTextureAsset)
			{
				Printer << TableData.Resource(EMaterialTableResource::VirtualTexturePhysicalSampler, TextureRow);
			}
			else
			{
				const FStringView SharedSampler = bUseAnisoSampler
					? TEXTVIEW("View.SharedBilinearAnisoClampedSampler")
					: TEXTVIEW("View.SharedBilinearClampedSampler");
				Printer << TEXTVIEW("GetMaterialSharedSampler(") << TableData.Resource(EMaterialTableResource::VirtualTexturePhysicalSampler, TextureRow)
					<< TEXTVIEW(", ") << SharedSampler << TEXTVIEW(")");
			}
			Printer << ListSeparator << Printer.Arg(5) << ListSeparator << static_cast<int32>(VTLayerIndex)
				<< ListSeparator << TEXTVIEW("VTUniform_Unpack(") << GetPackedUniform(Printer, EMaterialUniformSourceKind::VirtualTexture, Source->TextureUniform) << TEXTVIEW(")");
		}
		Printer << EndArgs;
		if (bNeedsProcessSuffix)
		{
			Printer << TEXT(')');
		}
	}

	void CopyTo(FVirtualTextureSampleExtern& Other) const
	{
		Other.SamplerType = SamplerType;
		Other.SamplerSourceMode = SamplerSourceMode;
		Other.VTLayerIndex = VTLayerIndex;
		Other.OutputPrecision = OutputPrecision;
		Other.bUseAnisoSampler = bUseAnisoSampler;
		Other.bPointSample = bPointSample;
	}
};

} // namespace VirtualTextureTranslationPrivate

using namespace VirtualTextureTranslationPrivate;

MIR::FType GetVirtualTextureType()
{
	return MIR::FType::MakeUserType(&GVirtualTextureType);
}

MIR::FType GetRuntimeVirtualTextureType(bool bAdaptive)
{
	return MIR::FType::MakeUserType(bAdaptive ? &GAdaptiveRuntimeVirtualTextureType : &GRuntimeVirtualTextureType);
}

MIR::FType GetMeshPaintVirtualTextureType()
{
	return MIR::FType::MakeUserType(&GMeshPaintVirtualTextureType);
}

bool IsVirtualTextureType(MIR::FType Type)
{
	return Type.AsUserType<FVirtualTextureType>() != nullptr;
}

bool IsVirtualTextureCollectionType(MIR::FType Type)
{
	return Type.AsUserType() == &GVirtualTextureCollectionType;
}

bool IsTextureFromVirtualCollection(MIR::FValueRef Value)
{
	return Value && Value->Type.AsUserType() == &GIndirectVirtualTextureType;
}

bool IsMeshPaintVirtualTextureType(MIR::FType Type)
{
	const FVirtualTextureType* VirtualTextureType = Type.AsUserType<FVirtualTextureType>();
	return VirtualTextureType && VirtualTextureType->Kind == ESourceKind::MeshPaint;
}

EMaterialValueType GetVirtualTextureMaterialValueType(MIR::FType Type)
{
	if (IsVirtualTextureCollectionType(Type))
	{
		return MCT_TextureCollection;
	}
	if (IsMaterialCacheFieldType(Type))
	{
		return MCT_MaterialCacheField;
	}
	return IsMeshPaintVirtualTextureType(Type) ? MCT_TextureMeshPaint : IsVirtualTextureType(Type) ? MCT_TextureVirtual : MCT_Unknown;
}

EMaterialValueType GetVirtualTextureMaterialValueType(const UObject* TextureObject)
{
	if (const UTexture* Texture = Cast<UTexture>(TextureObject))
	{
		return Texture->GetMaterialType();
	}
	return TextureObject && TextureObject->IsA<URuntimeVirtualTexture>() ? MCT_TextureVirtual : MCT_Unknown;
}

MIR::FValueRef GetVirtualTextureUniformValue(MIR::FValueRef Value)
{
	Value = Value ? Value->GetUnderlyingValue() : nullptr;
	if (Value && Value->AsExternDefinition<FVirtualTextureSourceExtern>())
	{
		return Value->As<MIR::FExtern>()->GetArguments()[0];
	}
	return Value;
}

MIR::FValueRef GetVirtualTextureUniformValue(FMaterialEmitter& Em, MIR::FValueRef Value)
{
	if (const MIR::FSideEffect* SideEffect = Value ? Value->As<MIR::FSideEffect>() : nullptr)
	{
		return Em.SideEffect(GetVirtualTextureUniformValue(Em, SideEffect->PassthroughValue), SideEffect->SideEffectValue);
	}
	return GetVirtualTextureUniformValue(Value);
}

MIR::FValueRef EmitVirtualTextureCustomHLSLInput(FMaterialEmitter& Em, MIR::FValueRef Value)
{
	if (!Value || !IsVirtualTextureType(Value->Type))
	{
		return Value;
	}
	if (!Value->GetUnderlyingValue()->AsExternDefinition<FVirtualTextureSourceExtern>())
	{
		return Em.Error(TEXT("Custom HLSL inputs only support virtual textures sampled directly from a texture asset or parameter."));
	}
	return Em.Extern<FVirtualTextureCustomHLSLInputExtern>({}, Value);
}

int32 GetVirtualTextureReferenceIndex(const MIR::FModule& Module, const MIR::FValue* Value)
{
	if (const FSourceAnalysis* Analysis = FindSourceAnalysis(Module, Value))
	{
		return Analysis->TextureReferenceIndex;
	}
	UObject* TextureObject = Value ? Value->GetTextureObject() : nullptr;
	return TextureObject ? FMaterialModuleData::Get(Module).GetRootUniformTableData().FindTextureIndex(TextureObject) : INDEX_NONE;
}

static MIR::FValueRef EmitVirtualTextureSource(FMaterialEmitter& Em, FName Name, UObject* TextureObject, EMaterialSamplerType SamplerType, MIR::FType Type, int32 VTLayerIndex, int32 VTPageTableIndex)
{
	check(VTLayerIndex >= INT16_MIN && VTLayerIndex <= INT16_MAX);
	check(VTPageTableIndex >= 0 && VTPageTableIndex <= UINT16_MAX);

	// The physical texture of each layer of a runtime virtual texture is its own uniform.
	MIR::FValueRef Uniform = TextureObject->IsA<UTexture>()
		? Em.TextureUniform(Name, CastChecked<UTexture>(TextureObject), Type, SamplerType)
		: Em.UserTypeTextureUniform(Name, TextureObject, Type, SamplerType, VTLayerIndex);
	MIR::FValueRef Source = Em.Extern<FVirtualTextureSourceExtern>({ Type, static_cast<int16>(VTLayerIndex), static_cast<uint16>(VTPageTableIndex) }, Uniform);
	if (Source.IsNullOrPoison())
	{
		return Source;
	}
	FSourceAnalysis& Analysis = RegisterSource(Em, Source);
	Analysis.PreknownLayerIndex = VTLayerIndex;
	Analysis.PreknownPageTableIndex = VTPageTableIndex;
	Analysis.PreallocatedSourceKey = VTLayerIndex == INDEX_NONE ? nullptr : TextureObject;
	return Source;
}

MIR::FValueRef EmitVirtualTextureUniform(FMaterialEmitter& Em, FName Name, UTexture* Texture, EMaterialSamplerType SamplerType)
{
	check(Texture);
	if (!UseVirtualTexturing(Em.GetShaderPlatform()))
	{
		return Em.TextureUniform(Name, Texture, MIR::FType::MakeTexture2D(), SamplerType);
	}
	return EmitVirtualTextureSource(Em, Name, Texture, SamplerType, GetVirtualTextureType(), INDEX_NONE, 0);
}

MIR::FValueRef EmitRuntimeVirtualTextureUniform(FMaterialEmitter& Em, FName Name, URuntimeVirtualTexture* VirtualTexture, EMaterialSamplerType SamplerType, int32 VTLayerIndex, int32 VTPageTableIndex)
{
	check(VirtualTexture);
	check(VTLayerIndex == INDEX_NONE || (VTLayerIndex >= 0 && VTLayerIndex <= UINT8_MAX));
	const bool bAdaptive = VirtualTexture->GetAdaptivePageTable();
	return EmitVirtualTextureSource(Em, Name, VirtualTexture, SamplerType, GetRuntimeVirtualTextureType(bAdaptive), VTLayerIndex, VTPageTableIndex);
}

MIR::FValueRef EmitMeshPaintVirtualTexture(FMaterialEmitter& Em)
{
	MIR::FValueRef Source = Em.Extern<FMeshPaintTextureExtern>({});
	RegisterSource(Em, Source);
	return Source;
}

} // namespace MaterialTranslation

namespace MaterialTranslation
{

MIR::FValueRef EmitVirtualTextureCollection(FMaterialEmitter& Em, FName Name, UTextureCollection* TextureCollection)
{
	if (!TextureCollection || !TextureCollection->IsVirtualCollection())
	{
		return Em.TextureCollectionUniform(Name, TextureCollection);
	}

	MIR::FValueRef Uniform = Em.UserTypeTextureCollectionUniform(Name, TextureCollection, MIR::FType::MakeUserType(&GVirtualTextureCollectionType));
	return Em.Extern<FVirtualTextureCollectionExtern>({}, Uniform);
}

MIR::FValueRef EmitTextureFromVirtualCollection(FMaterialEmitter& Em, MIR::FValueRef Collection, MIR::FValueRef Index, MIR::FType MemberType)
{
	if (!Collection || !Index)
	{
		return {};
	}
	if (MIR::FValueRef ErrorValue = Em.Check(Collection, Index))
	{
		return ErrorValue;
	}
	if (!GetVirtualCollection(Collection))
	{
		return static_cast<MIR::FEmitter&>(Em).TextureFromCollection(Collection, Index, MemberType);
	}
	if (MIR::FValueRef ErrorValue = Em.CheckFeatureLevelIsAtLeast(ERHIFeatureLevel::SM6))
	{
		return ErrorValue;
	}
	if (MemberType != MIR::FType::MakeTexture2D())
	{
		return Em.Error(TEXT("Virtual texture collection sampling only supports Texture2D members."));
	}
	MIR::FValueRef Source = Em.Extern<FIndirectVirtualTextureExtern>({}, Collection, Em.CastToInt(Index, 1));
	if (Source.IsNullOrPoison())
	{
		return Source;
	}
	RegisterSource(Em, Source);
	return Source;
}

MIR::FValueRef EmitVirtualTextureCollectionCount(FMaterialEmitter& Em, MIR::FValueRef Collection)
{
	if (GetVirtualCollection(Collection))
	{
		return Em.Extern<FVirtualTextureCollectionCountExtern>({}, Collection);
	}
	return static_cast<MIR::FEmitter&>(Em).TextureCollectionCount(Collection);
}

MIR::FType GetMaterialCacheFieldType()
{
	return MIR::FType::MakeUserType(&GMaterialCacheFieldType);
}

bool IsMaterialCacheFieldType(MIR::FType Type)
{
	return Type.AsUserType() == &GMaterialCacheFieldType;
}

int32 RegisterMaterialCacheFieldStack(FMaterialEmitter& Em, FName ParameterName)
{
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	const FMaterialParameterInfo ParameterInfo = Em.MakeParameterInfo(ParameterName);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

	// Reuse the stack of an identical parameter, the uniform expression set dedups the same way in PostBuild
	FTranslationData& Data = Em.ModuleUserData().GetOrSetNew<FTranslationData>();
	const int32 StackIndex = Data.MaterialCacheFieldParameters.IndexOfByKey(ParameterInfo);
	if (StackIndex != INDEX_NONE)
	{
		return StackIndex;
	}

	return Data.MaterialCacheFieldParameters.Add(ParameterInfo);
}

int32 RegisterMaterialCacheTagStack(FMaterialEmitter& Em, const FMaterialCacheTagLayout& Layout)
{
	FTranslationData& Data = Em.ModuleUserData().GetOrSetNew<FTranslationData>();
	for (int32 StackIndex = 0; StackIndex < Data.MaterialCacheLayouts.Num(); ++StackIndex)
	{
		if (Data.MaterialCacheLayouts[StackIndex].Guid == Layout.Guid)
		{
			return StackIndex;
		}
	}
	return Data.MaterialCacheLayouts.Add(Layout);
}

MIR::FType GetMaterialCacheABufferType(FMaterialEmitter& Em, int32 StackIndex)
{
	FTranslationData& Data = Em.ModuleUserData().GetOrSetNew<FTranslationData>();
	if (Data.MaterialCacheABufferTypes.Num() <= StackIndex)
	{
		Data.MaterialCacheABufferTypes.SetNumZeroed(StackIndex + 1);
	}
	// Allocated once so the type address stays stable for the whole translation.
	if (!Data.MaterialCacheABufferTypes[StackIndex])
	{
		FMaterialCacheABufferType* Type = Em.ModuleUserData().New<FMaterialCacheABufferType>(StackIndex);
		Data.MaterialCacheABufferTypes[StackIndex] = Type;
	}
	return MIR::FType::MakeUserType(Data.MaterialCacheABufferTypes[StackIndex]);
}

MIR::FValueRef EmitMaterialCacheTexture(FMaterialEmitter& Em, int32 StackIndex, int32 LayerIndex)
{
	MIR::FValueRef Source = Em.Extern<FMaterialCacheTextureExtern>({ StackIndex, LayerIndex });
	FSourceAnalysis& Analysis = RegisterSource(Em, Source);
	Analysis.MaterialCacheStackIndex = StackIndex;
	Analysis.MaterialCacheLayerIndex = LayerIndex;
	return Source;
}

MIR::FValueRef EmitMaterialCacheBinding(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TagOffset)
{
	if (!Texture)
	{
		return {};
	}
	if (MIR::FValueRef ErrorValue = Em.Check(Texture, TagOffset))
	{
		return ErrorValue;
	}
	MIR::FValueRef Source = TagOffset
		? Em.Extern<FMaterialCacheBindingExtern>({ INDEX_NONE, INDEX_NONE }, Texture, TagOffset)
		: Em.Extern<FMaterialCacheBindingExtern>({ INDEX_NONE, INDEX_NONE }, Texture);
	if (Source.IsNullOrPoison())
	{
		return Source;
	}
	const FSourceAnalysis* TextureAnalysis = Em.ModuleUserData().GetOrSetNew<FTranslationData>().Sources.Find(Texture->GetUnderlyingValue());
	check(TextureAnalysis);
	const int32 StackIndex = TextureAnalysis->MaterialCacheStackIndex;
	const int32 LayerIndex = TextureAnalysis->MaterialCacheLayerIndex;
	FSourceAnalysis& Analysis = RegisterSource(Em, Source);
	Analysis.MaterialCacheStackIndex = StackIndex;
	Analysis.MaterialCacheLayerIndex = LayerIndex;
	Analysis.MaterialCacheTagOffset = TagOffset;
	return Source;
}

MIR::FValueRef RetainMaterialCacheError(FMaterialEmitter& Em, MIR::FValueRef Value)
{
	if (Em.IsCompatibilityMode() && Value.IsValid() && Value.IsPoison())
	{
		FTranslationData& Data = Em.ModuleUserData().GetOrSetNew<FTranslationData>();
		Data.PendingMaterialCacheErrors.AddUnique(Value.Value);
	}
	return Value;
}

MIR::FValueRef RecordMaterialCacheOutput(FMaterialEmitter& Em, int32 StackIndex, MIR::FValueRef Value, const TCHAR* TagName)
{
	if (Value.IsNullOrPoison())
	{
		return RetainMaterialCacheError(Em, Value);
	}
	const FMaterialCacheABufferType* Type = Value->Type.AsUserType<FMaterialCacheABufferType>();
	check(Type && Type->StackIndex == StackIndex);

	FTranslationData& Data = Em.ModuleUserData().GetOrSetNew<FTranslationData>();
	if (Data.PendingMaterialCacheOutputs.Num() <= StackIndex)
	{
		Data.PendingMaterialCacheOutputs.SetNumZeroed(StackIndex + 1);
	}
	if (Data.PendingMaterialCacheOutputs[StackIndex])
	{
		return RetainMaterialCacheError(Em, Em.Errorf(TEXT("Multiple Material Cache write nodes target tag '%s'. Only one write node per tag is supported."), TagName));
	}
	Data.PendingMaterialCacheOutputs[StackIndex] = Value;
	return {};
}

void PostBuildVirtualTextures(FMaterialEmitter& Em, MIR::FModule& Module)
{
	FMemMark MemMark { FMemStack::Get() };
	const FTranslationData* Data = Module.UserData().Get<FTranslationData>();
	if (!Data)
	{
		return;
	}

	if (!Data->PendingMaterialCacheErrors.IsEmpty())
	{
		TArray<MIR::FValueRef, TInlineAllocator<8>> Errors;
		Errors.Reserve(Data->PendingMaterialCacheErrors.Num());
		for (MIR::FValue* Error : Data->PendingMaterialCacheErrors)
		{
			Errors.Add(Error);
		}
		Em.SetCustomOutputs(TEXTVIEW("MaterialCacheErrors"), Errors, EMaterialOutputFrequency::PerPixel);
	}

	if (Data->PendingMaterialCacheOutputs.IsEmpty())
	{
		return;
	}

	// Keep output indices aligned with tag stack indices, including tags that have no writer.
	TArray<MIR::FValueRef, TInlineAllocator<8>> Outputs;
	Outputs.Reserve(Data->MaterialCacheLayouts.Num());
	for (int32 StackIndex = 0; StackIndex < Data->MaterialCacheLayouts.Num(); ++StackIndex)
	{
		Outputs.Add(Data->PendingMaterialCacheOutputs.IsValidIndex(StackIndex) ? Data->PendingMaterialCacheOutputs[StackIndex] : nullptr);
	}
	Em.SetCustomOutputs(TEXTVIEW("MaterialCache"), Outputs, EMaterialOutputFrequency::PerPixel);
}

bool UsesMaterialCache(const MIR::FModule& Module)
{
	const FTranslationData* Data = Module.UserData().Get<FTranslationData>();
	if (!Data)
	{
		return false;
	}

	// Every Material Cache read and write registers its tag or field stack first.
	return !Data->MaterialCacheLayouts.IsEmpty()
		|| !Data->MaterialCacheFieldParameters.IsEmpty()
		|| !Data->PendingMaterialCacheOutputs.IsEmpty()
		|| !Data->PendingMaterialCacheErrors.IsEmpty();
}

void PostAnalyzeVirtualTextures(MIR::FModule& Module)
{
	const FTranslationData* Data = Module.UserData().Get<FTranslationData>();
	if (!Data)
	{
		return;
	}

	// Each table data counts the requests of its own stacks, the material buffer holds the count of the root.
	// NUM_VIRTUALTEXTURE_FEEDBACK_REQUESTS must equal the feedback samples one shader makes, and a pixel or compute
	// shader only reads the stacks of its own stage. A compute stack usually mirrors a pixel one (the same sample with
	// analytic derivatives), so the count is the larger of the two stage counts, not their sum.
	FMaterialModuleData& ModuleData = FMaterialModuleData::Get(Module);
	const int32 NumTables = ModuleData.GetAllUniformTableData().Num();
	TArray<int32, TInlineAllocator<4>> NumPixelRequests;
	TArray<int32, TInlineAllocator<4>> NumComputeRequests;
	NumPixelRequests.SetNumZeroed(NumTables);
	NumComputeRequests.SetNumZeroed(NumTables);
	int32 NumRootStacks = 0;
	for (const FVTStackEntry& Stack : Data->VTStacks)
	{
		const int32 TableDataIndex = Stack.UniformTableDataIndex;
		NumPixelRequests[TableDataIndex] += Stack.bPixelFeedback ? 1 : 0;
		NumComputeRequests[TableDataIndex] += Stack.bComputeFeedback ? 1 : 0;
		NumRootStacks += TableDataIndex == 0 ? 1 : 0;
	}
	for (FMaterialUniformTableData& TableData : ModuleData.GetAllUniformTableData())
	{
		TableData.NumVirtualTextureFeedbackRequests = FMath::Max(NumPixelRequests[TableData.GetIndex()], NumComputeRequests[TableData.GetIndex()]);
	}
	ModuleData.CompilationOutput.NumVirtualTextureFeedbackRequests = ModuleData.GetRootUniformTableData().NumVirtualTextureFeedbackRequests;
	ModuleData.CompilationOutput.EstimatedNumVirtualTextureLookups = NumRootStacks;
}

void GetVirtualTextureStackLayout(const MIR::FModule& Module, int32 StackIndex, TArray<const MIR::FValue*, TInlineAllocator<VIRTUALTEXTURE_SPACE_MAXLAYERS>>& OutLayers, int32& OutPreallocatedStackTextureIndex)
{
	const FVTStackEntry& Stack = Module.UserData().Get<FTranslationData>()->VTStacks[StackIndex];
	OutLayers = Stack.Layers;
	OutPreallocatedStackTextureIndex = Stack.PreallocatedStackTextureIndex;
}

void GetMaterialCacheStacks(const MIR::FModule& Module, TArray<FGuid>& OutTags, TArray<FMaterialParameterInfo>& OutFieldParameters)
{
	if (const FTranslationData* Data = Module.UserData().Get<FTranslationData>())
	{
		for (const FMaterialCacheTagLayout& Layout : Data->MaterialCacheLayouts)
		{
			OutTags.Add(Layout.Guid);
		}
		OutFieldParameters = Data->MaterialCacheFieldParameters;
	}
}

void ModifyVirtualTextureCompilationEnvironment(const FMaterial* Material, const MIR::FModule* Module, FShaderCompilerEnvironment& OutEnvironment)
{
	const FMaterialCompilationOutput& CompilationOutput = FMaterialModuleData::Get(*Module).CompilationOutput;
	const FTranslationData* Data = Module->UserData().Get<FTranslationData>();
	OutEnvironment.SetDefine(TEXT("NUM_VIRTUALTEXTURE_SAMPLES"), Data ? Data->VTStacks.Num() : 0);
	OutEnvironment.SetDefine(TEXT("NUM_VIRTUALTEXTURE_FEEDBACK_REQUESTS"), CompilationOutput.NumVirtualTextureFeedbackRequests);
	OutEnvironment.SetDefine(TEXT("MATERIAL_VIRTUALTEXTURE_FEEDBACK"), CompilationOutput.NumVirtualTextureFeedbackRequests > 0);
	OutEnvironment.SetDefine(TEXT("VIRTUAL_TEXTURE_OUTPUT"), CompilationOutput.bHasRuntimeVirtualTextureOutputNode != 0);
	OutEnvironment.SetDefine(TEXT("MATERIAL_SAMPLES_CACHE"), Material->SamplesMaterialCache() || Material->IsDefaultMaterial());
}

static EMaterialSamplerType GetVirtualSamplerType(const FMaterialEmitter& Em, MIR::FValueRef Texture, EMaterialSamplerType SamplerType)
{
	// Infer an unspecified sampler type from the one the backing texture uniform was declared with.
	if (SamplerType == SAMPLERTYPE_MAX)
	{
		SamplerType = Em.GetTextureSamplerType(Texture);
	}
	if (SamplerType == SAMPLERTYPE_MAX)
	{
		SamplerType = SAMPLERTYPE_Color;
	}
	return PromoteSamplerType(SamplerType);
}

static void ConvertVirtualTextureCoordinates(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef& TexCoord, ESamplerSourceMode SamplerSourceMode)
{
	if (!TexCoord->Type.GetPrimitive().IsDouble())
	{
		TexCoord = Em.CastToFloat(TexCoord, 2);
		return;
	}

	TextureAddress AddressX = TA_Wrap;
	TextureAddress AddressY = TA_Wrap;
	TextureAddress AddressZ = TA_Wrap;
	UE::MaterialBuild::GetTextureAddressForSamplerSource(Cast<UTexture>(GetTextureObject(Texture)), SamplerSourceMode, AddressX, AddressY, AddressZ);
	TexCoord = Em.Cast(TexCoord, MIR::FType::MakeDoubleVector(2));
	if (TexCoord.IsNotPoison())
	{
		TexCoord = Em.ApplyTextureAddressMode(TexCoord, AddressX, AddressY, AddressZ);
	}
}

static MIR::FValueRef EmitPageTable(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::FValueRef TexCoordDdx, MIR::FValueRef TexCoordDdy, MIR::FValueRef MipValue, ETextureMipValueMode MipValueMode, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback, bool bHasExplicitDerivatives)
{
	TextureAddress AddressX = TA_Wrap;
	TextureAddress AddressY = TA_Wrap;
	TextureAddress AddressZ = TA_Wrap;
	UTexture* TextureObject = Cast<UTexture>(GetTextureObject(Texture));
	UE::MaterialBuild::GetTextureAddressForSamplerSource(TextureObject, Attributes.SamplerSourceMode, AddressX, AddressY, AddressZ);

	float AspectRatio = 1.0f;
	if (TextureObject)
	{
		const FIntPoint SourceSize = UTexture::GetBuildHost()->GetSourceSize(*TextureObject);
		if (SourceSize.X > 0 && SourceSize.Y > 0)
		{
			AspectRatio = static_cast<float>(SourceSize.X) / static_cast<float>(SourceSize.Y);
		}
	}

	// Replace absent optional inputs with typed zero values for the extern ABI.
	const bool bHasDerivatives = TexCoordDdx && TexCoordDdy;
	const bool bHasMipValue = MipValue.IsValid();
	if (!TexCoordDdx)
	{
		TexCoordDdx = Em.ConstantZero(MIR::FType::MakeFloatVector(2));
		TexCoordDdy = TexCoordDdx;
	}
	if (!MipValue)
	{
		MipValue = Em.ConstantZero(MIR::EScalarKind::Float);
	}

	const FVirtualTextureType* VirtualTextureType = Texture->Type.AsUserType<FVirtualTextureType>();
	check(VirtualTextureType);
	const bool bAdaptive = VirtualTextureType->Kind == ESourceKind::AdaptiveRuntimeTexture;
	return Em.Extern<FVTPageTableExtern>({ AddressX, AddressY, MipValueMode, AspectRatio, INDEX_NONE, bEnableFeedback, bHasDerivatives, bHasMipValue, bAdaptive, bHasExplicitDerivatives, }, Texture, TexCoord, TexCoordDdx, TexCoordDdy, MipValue);
}

// A VT read is a page-table lookup followed by a physical texture sample. bHasExplicitDerivatives tells that the material gives the
// derivatives: samples with different ones need their own stacks, so that each requests its pages.
static MIR::FValueRef EmitVirtualRead(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::FValueRef TexCoordDdx, MIR::FValueRef TexCoordDdy, MIR::FValueRef MipValue, ETextureMipValueMode MipValueMode, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback, bool bHasExplicitDerivatives = false)
{
	// Emit the page-table lookup before normalizing the sample operands.
	MIR::FValueRef PageTable = EmitPageTable(Em, Texture, TexCoord, TexCoordDdx, TexCoordDdy, MipValue, MipValueMode, Attributes, bEnableFeedback, bHasExplicitDerivatives);

	// Fill absent derivatives and mip values for the fixed sample extern ABI.
	if (!TexCoordDdx)
	{
		TexCoordDdx = Em.ConstantZero(MIR::FType::MakeFloatVector(2));
		TexCoordDdy = TexCoordDdx;
	}
	if (!MipValue)
	{
		MipValue = Em.ConstantZero(MIR::EScalarKind::Float);
	}

	const EMaterialSamplerType SamplerType = GetVirtualSamplerType(Em, Texture, Attributes.SamplerType);
	const MIR::EExternOutputPrecision OutputPrecision = IsLDRSamplerType(SamplerType) && !IsHDRTexture(Cast<UTexture>(GetTextureObject(Texture)))
		? MIR::EExternOutputPrecision::Half
		: MIR::EExternOutputPrecision::Full;
	MIR::FValueRef Result = Em.Extern<FVirtualTextureSampleExtern>({ SamplerType, Attributes.SamplerSourceMode, INDEX_NONE, OutputPrecision, VirtualTextureScalability::IsAnisotropicFilteringEnabled() && MipValueMode != TMVM_MipLevel, Attributes.bPointSample, }, Texture, TexCoord, MipValue, TexCoordDdx, TexCoordDdy, PageTable);
	if (Result.IsNotPoison())
	{
		Result->PrecisionFlags |= Attributes.Precision;
	}
	return Result;
}

static MIR::FValueRef ValidateTextureSampleSource(FMaterialEmitter& Em, MIR::FValueRef Texture, ESamplerSourceMode SamplerSource)
{
	const MIR::FValue* Source = Texture->GetUnderlyingValue();
	if (SamplerSource == SSM_FromTextureAsset && (Source->AsExternDefinition<FMeshPaintTextureExtern>() || Source->AsExternDefinition<FIndirectVirtualTextureExtern>()))
	{
		return Em.Error(TEXT("Texture samples sourced from an extern or collection-derived value have no per-asset sampler companion. Use a shared sampler source (Wrap_WorldGroupSettings / Clamp_WorldGroupSettings / TerrainWeightmapGroupSettings) instead."));
	}
	return {};
}

// VT has no gather, falls back to an implicit-mip sample.
MIR::FValueRef EmitVirtualTextureGather(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::ETextureReadMode GatherMode, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback)
{
	if (!Texture || !TexCoord)
	{
		return {};
	}
	if (MIR::FValueRef ErrorValue = Em.Check(Texture, TexCoord))
	{
		return ErrorValue;
	}
	if (MIR::FValueRef ErrorValue = ValidateTextureSampleSource(Em, Texture, Attributes.SamplerSourceMode))
	{
		return ErrorValue;
	}
	check(IsVirtualTextureType(Texture->Type));
	ConvertVirtualTextureCoordinates(Em, Texture, TexCoord, Attributes.SamplerSourceMode);
	if (TexCoord.IsNullOrPoison())
	{
		return TexCoord;
	}
	return EmitVirtualRead(Em, Texture, TexCoord, {}, {}, {}, TMVM_None, Attributes, bEnableFeedback);
}

MIR::FValueRef EmitVirtualTextureSample(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback)
{
	if (!Texture || !TexCoord)
	{
		return {};
	}
	if (MIR::FValueRef ErrorValue = Em.Check(Texture, TexCoord))
	{
		return ErrorValue;
	}
	if (MIR::FValueRef ErrorValue = ValidateTextureSampleSource(Em, Texture, Attributes.SamplerSourceMode))
	{
		return ErrorValue;
	}
	check(IsVirtualTextureType(Texture->Type));
	ConvertVirtualTextureCoordinates(Em, Texture, TexCoord, Attributes.SamplerSourceMode);
	if (TexCoord.IsNullOrPoison())
	{
		return TexCoord;
	}

	MIR::FValueRef Ddx = Em.CastToFloatKind(Em.TryAnalyticalPartialDerivative(TexCoord, MIR::EDerivativeAxis::X));
	MIR::FValueRef Ddy = Ddx.IsValid() ? Em.CastToFloatKind(Em.TryAnalyticalPartialDerivative(TexCoord, MIR::EDerivativeAxis::Y)) : MIR::FValueRef{};
	const bool bHasAnalyticDerivatives = Ddy.IsValid();
	MIR::FValueRef MipBias = bAutomaticViewMipBias ? Em.ViewMipBias().Bias : MIR::FValueRef{};
	if (bHasAnalyticDerivatives && MipBias)
	{
		const MIR::FValueRef BiasScale = Em.Exponential2(MipBias);
		Ddx = Em.Multiply(Ddx, BiasScale);
		Ddy = Em.Multiply(Ddy, BiasScale);
	}

	MIR::FValueRef Vertex = EmitVirtualRead(Em, Texture, TexCoord, {}, {}, Em.ConstantZero(MIR::EScalarKind::Float), TMVM_MipLevel, Attributes, bEnableFeedback);
	MIR::FValueRef Pixel = EmitVirtualRead(Em, Texture, TexCoord, {}, {}, MipBias, bAutomaticViewMipBias ? TMVM_MipBias : TMVM_None, Attributes, bEnableFeedback);
	MIR::FValueRef Compute = EmitVirtualRead(Em, Texture, TexCoord, bHasAnalyticDerivatives ? Ddx : MIR::FValueRef{}, bHasAnalyticDerivatives ? Ddy : MIR::FValueRef{}, bHasAnalyticDerivatives ? MIR::FValueRef{} : MipBias, bHasAnalyticDerivatives ? TMVM_Derivative : bAutomaticViewMipBias ? TMVM_MipBias : TMVM_None, Attributes, bEnableFeedback);
	return Em.StageSwitch(MIR::FType::MakeFloatVector(4), Vertex, Pixel, Compute);
}

MIR::FValueRef EmitVirtualTextureSampleLevel(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::FValueRef MipLevel, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback)
{
	if (!Texture || !TexCoord || !MipLevel)
	{
		return {};
	}

	MipLevel = Em.CastToFloatKind(MipLevel);

	if (MIR::FValueRef ErrorValue = Em.Check(Texture, TexCoord, MipLevel))
	{
		return ErrorValue;
	}
	check(IsVirtualTextureType(Texture->Type));
	ConvertVirtualTextureCoordinates(Em, Texture, TexCoord, Attributes.SamplerSourceMode);
	if (TexCoord.IsNullOrPoison())
	{
		return TexCoord;
	}

	// Add view bias only to stages where it is valid.
	MIR::FValueRef PixelMipLevel = bAutomaticViewMipBias
		? Em.Add(MipLevel, Em.ViewMipBias().Bias)
		: MipLevel;
	MIR::FValueRef Pixel = EmitVirtualRead(Em, Texture, TexCoord, {}, {}, PixelMipLevel, TMVM_MipLevel, Attributes, bEnableFeedback);
	if (!bAutomaticViewMipBias)
	{
		return Pixel;
	}
	MIR::FValueRef Vertex = EmitVirtualRead(Em, Texture, TexCoord, {}, {}, MipLevel, TMVM_MipLevel, Attributes, bEnableFeedback);
	return Em.StageSwitch(MIR::FType::MakeFloatVector(4), Vertex, Pixel, Pixel);
}

MIR::FValueRef EmitVirtualTextureSampleBias(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::FValueRef MipBias, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback)
{
	if (!Texture || !TexCoord || !MipBias)
	{
		return {};
	}

	MipBias = Em.CastToFloatKind(MipBias);

	if (MIR::FValueRef ErrorValue = Em.Check(Texture, TexCoord, MipBias))
	{
		return ErrorValue;
	}
	check(IsVirtualTextureType(Texture->Type));
	ConvertVirtualTextureCoordinates(Em, Texture, TexCoord, Attributes.SamplerSourceMode);
	if (TexCoord.IsNullOrPoison())
	{
		return TexCoord;
	}
	if (bAutomaticViewMipBias)
	{
		MipBias = Em.Add(MipBias, Em.ViewMipBias().Bias);
	}

	MIR::FValueRef Ddx = Em.CastToFloatKind(Em.TryAnalyticalPartialDerivative(TexCoord, MIR::EDerivativeAxis::X));
	MIR::FValueRef Ddy = Ddx.IsValid() ? Em.CastToFloatKind(Em.TryAnalyticalPartialDerivative(TexCoord, MIR::EDerivativeAxis::Y)) : MIR::FValueRef{};
	const bool bHasAnalyticDerivatives = Ddy.IsValid();
	if (bHasAnalyticDerivatives)
	{
		const MIR::FValueRef BiasScale = Em.Exponential2(MipBias);
		Ddx = Em.Multiply(Ddx, BiasScale);
		Ddy = Em.Multiply(Ddy, BiasScale);
	}

	MIR::FValueRef Pixel = EmitVirtualRead(Em, Texture, TexCoord, {}, {}, MipBias, TMVM_MipBias, Attributes, bEnableFeedback);
	MIR::FValueRef Compute = EmitVirtualRead(Em, Texture, TexCoord, bHasAnalyticDerivatives ? Ddx : MIR::FValueRef{}, bHasAnalyticDerivatives ? Ddy : MIR::FValueRef{}, bHasAnalyticDerivatives ? MIR::FValueRef{} : MipBias, bHasAnalyticDerivatives ? TMVM_Derivative : TMVM_MipBias, Attributes, bEnableFeedback);
	MIR::FValueRef Vertex = Em.AnalysisError(MIR::FType::MakeFloatVector(4), TEXTVIEW("TextureSampleMipBias is only supported in the pixel shader"));
	return Em.StageSwitch(MIR::FType::MakeFloatVector(4), Vertex, Pixel, Compute);
}

MIR::FValueRef EmitVirtualTextureSampleGrad(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::FValueRef TexCoordDdx, MIR::FValueRef TexCoordDdy, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback)
{
	if (!Texture || !TexCoord || !TexCoordDdx || !TexCoordDdy)
	{
		return {};
	}
	if (MIR::FValueRef ErrorValue = Em.Check(Texture, TexCoord, TexCoordDdx, TexCoordDdy))
	{
		return ErrorValue;
	}
	check(IsVirtualTextureType(Texture->Type));
	ConvertVirtualTextureCoordinates(Em, Texture, TexCoord, Attributes.SamplerSourceMode);
	if (TexCoord.IsNullOrPoison())
	{
		return TexCoord;
	}
	if (bAutomaticViewMipBias)
	{
		const MIR::FValueRef Scale = Em.ViewMipBias().DerivativeScale;
		TexCoordDdx = Em.Multiply(TexCoordDdx, Scale);
		TexCoordDdy = Em.Multiply(TexCoordDdy, Scale);
	}

	MIR::FValueRef Sample = EmitVirtualRead(Em, Texture, TexCoord, TexCoordDdx, TexCoordDdy, {}, TMVM_Derivative, Attributes, bEnableFeedback, /* bHasExplicitDerivatives */ true);
	MIR::FValueRef Vertex = EmitVirtualRead(Em, Texture, TexCoord, {}, {}, Em.ConstantZero(MIR::EScalarKind::Float), TMVM_MipLevel, Attributes, bEnableFeedback);
	return Em.StageSwitch(MIR::FType::MakeFloatVector(4), Vertex, Sample, Sample);
}

static FString GetMaterialCacheAttributeSwizzleString(const FMaterialCacheLayer& Layer, int32 AttributeIndex, bool bIsStore)
{
	uint8 Offset         = GetMaterialCacheLayerAttributeSwizzleOffset(Layer, AttributeIndex, bIsStore);
	uint8 ComponentCount = GetMaterialCacheLayerAttributeComponentCount(Layer, AttributeIndex, bIsStore);

	FString Swizzle;
	for (uint8 i = 0; i < ComponentCount; i++)
	{
		switch (Offset++)
		{
		default:
			checkf(false, TEXT("Invalid offset"));
			return Swizzle;
		case 0:
			Swizzle += TEXT("x");
			break;
		case 1:
			Swizzle += TEXT("y");
			break;
		case 2:
			Swizzle += TEXT("z");
			break;
		case 3:
			Swizzle += TEXT("w");
			break;
		}
	}

	return Swizzle;
}

static EMaterialCacheAttributeDecode GetNormalDecodeOp(FMaterialCacheLayer const& Layer)
{
	return Layer.bWorldSpaceNormals ? EMaterialCacheAttributeDecode::WorldSpaceNormal : EMaterialCacheAttributeDecode::TangentSpaceNormal;
}

static FMaterialCacheAttributeDecode MakeAttributeSlice(const int32 LayerIndex, const int32 Offset, const int32 Count, EMaterialCacheAttributeDecode Op = EMaterialCacheAttributeDecode::None)
{
	FMaterialCacheAttributeDecode Decode;
	Decode.LayerIndex = LayerIndex;
	Decode.SwizzleOffset = Offset;
	Decode.StoredComponentCount = Count;
	Decode.Op = Op;
	return Decode;
}

FMaterialCacheAttributeDecode GetMaterialCacheAttributeDecode(const FMaterialCacheTagLayout& Layout, int32 PackedAttributeIndex)
{
	if (PackedAttributeIndex < 0)
	{
		return {};
	}

	// Walk the packed index down through the layers until it lands inside one
	int32 AttributeIndex = PackedAttributeIndex;

	for (int32 LayerIndex = 0; LayerIndex < Layout.Layers.Num(); ++LayerIndex)
	{
		FMaterialCacheLayer const& Layer = Layout.Layers[LayerIndex];
		if (AttributeIndex >= Layer.Attributes.Num())
		{
			AttributeIndex -= Layer.Attributes.Num();
			continue;
		}

		const EMaterialCacheAttribute Attribute = Layer.Attributes[AttributeIndex].Attribute;

		if (Layer.bYCoCg)
		{
			check(Layer.Attributes.Num() == 1);
			return MakeAttributeSlice(LayerIndex, 0, 0, EMaterialCacheAttributeDecode::BaseColorYCoCg);
		}

		if (Layer.Identity == EMaterialCacheAttributeIdentity::None)
		{
			const int32 Offset = GetMaterialCacheLayerAttributeSwizzleOffset(Layer, AttributeIndex, /* bIsStore */ true);
			const int32 Count  = GetMaterialCacheLayerAttributeComponentCount(Layer, AttributeIndex, /* bIsStore */ true);
			return MakeAttributeSlice(LayerIndex, Offset, Count, Attribute == EMaterialCacheAttribute::Normal ? GetNormalDecodeOp(Layer) : EMaterialCacheAttributeDecode::None);
		}

		switch (Layer.Identity)
		{
			default:
			{
				checkNoEntry();
				break;
			}
			case EMaterialCacheAttributeIdentity::BaseColorRoughness:
			{
				if (Attribute == EMaterialCacheAttribute::BaseColor)
				{
					return MakeAttributeSlice(LayerIndex, 0, 3);
				}
				if (Attribute == EMaterialCacheAttribute::Roughness)
				{
					return MakeAttributeSlice(LayerIndex, 3, 1);
				}
				break;
			}
			case EMaterialCacheAttributeIdentity::NormalSpecularOpacity:
			{
				if (Attribute == EMaterialCacheAttribute::Normal)
				{
					return MakeAttributeSlice(LayerIndex, 0, 2, GetNormalDecodeOp(Layer));
				}
				if (Attribute == EMaterialCacheAttribute::Specular)
				{
					return MakeAttributeSlice(LayerIndex, 2, 1);
				}
				if (Attribute == EMaterialCacheAttribute::Opacity)
				{
					return MakeAttributeSlice(LayerIndex, 3, 1);
				}
				break;
			}
			case EMaterialCacheAttributeIdentity::SpecularRoughnessMetallicOpacity:
			{
				if (Attribute == EMaterialCacheAttribute::Specular)
				{
					return MakeAttributeSlice(LayerIndex, 0, 1);
				}
				if (Attribute == EMaterialCacheAttribute::Roughness)
				{
					return MakeAttributeSlice(LayerIndex, 1, 1);
				}
				if (Attribute == EMaterialCacheAttribute::Metallic)
				{
					return MakeAttributeSlice(LayerIndex, 2, 1);
				}
				if (Attribute == EMaterialCacheAttribute::Opacity)
				{
					return MakeAttributeSlice(LayerIndex, 3, 1);
				}
				break;
			}
			case EMaterialCacheAttributeIdentity::MetallicWorldPositionOffset:
			{
				if (Attribute == EMaterialCacheAttribute::Metallic)
				{
					return MakeAttributeSlice(LayerIndex, 0, 1);
				}
				if (Attribute == EMaterialCacheAttribute::WorldPosition)
				{
					return MakeAttributeSlice(LayerIndex, 1, 3);
				}
				break;
			}
			case EMaterialCacheAttributeIdentity::RoughnessMetallic:
			{
				if (Attribute == EMaterialCacheAttribute::Roughness)
				{
					return MakeAttributeSlice(LayerIndex, 0, 1);
				}
				if (Attribute == EMaterialCacheAttribute::Metallic)
				{
					return MakeAttributeSlice(LayerIndex, 1, 1);
				}
				break;
			}
			case EMaterialCacheAttributeIdentity::Displacement:
			{
				if (Attribute == EMaterialCacheAttribute::Displacement)
				{
					return MakeAttributeSlice(LayerIndex, 0, 1);
				}
				break;
			}
		}

		// Reject identity mappings that disagree with the packed layer contents.
		checkNoEntry();
		return {};
	}

	return {};
}

void GenerateVirtualTextureHLSL(const FMaterial* Material, const MIR::FModule* Module, TMap<FString, FString>& OutParameters)
{
	FString GeneratedTypes;
	FString GeneratedCommon;
	FString GeneratedPass;

	if (!Material->SamplesMaterialCache() && !Material->IsDefaultMaterial())
	{
		OutParameters.Add(TEXT("material_cache_types"),  GeneratedTypes);
		OutParameters.Add(TEXT("material_cache_common"), GeneratedCommon);
		OutParameters.Add(TEXT("material_cache_pass"),   GeneratedPass);
		return;
	}

	const FTranslationData* Data = Module->UserData().Get<FTranslationData>();

	TArray<FMaterialCacheTagLayout> DefaultStorage;
	TConstArrayView<FMaterialCacheTagLayout> Layouts;
	if (Data && Data->MaterialCacheLayouts.Num() > 0)
	{
		Layouts = Data->MaterialCacheLayouts;
	}
	else
	{
		FMaterialCacheTagLayout& DefaultLayout = DefaultStorage.AddDefaulted_GetRef();
		PackMaterialCacheAttributeLayers(DefaultMaterialCacheAttributes, DefaultLayout.Layers);
		Layouts = DefaultStorage;
	}

	for (int32 StackIndex = 0; StackIndex < Layouts.Num(); ++StackIndex)
	{
		const FMaterialCacheTagLayout& Tag = Layouts[StackIndex];

		FString Postfix = FString::Printf(TEXT("%d"), StackIndex);

		// Emit the ABuffer structure that stores flattened material attributes.
		{
			GeneratedTypes += FString::Printf(TEXT("struct FMaterialCacheABuffer_%s\n"), *Postfix);
			GeneratedTypes += TEXT("{\n");

			GeneratedTypes += TEXT("\tfloat Weight;\n");
			GeneratedTypes += TEXT("\tbool Clipped;\n");
			GeneratedTypes += TEXT("\tfloat3 GeometricNormal;\n");

			uint32 LocalCounter = 0;

			for (int32 i = 0; i < Tag.Layers.Num(); i++)
			{
				const FMaterialCacheLayer& Layer = Tag.Layers[i];

				for (const FMaterialCacheAttributeDecl& Declaration : Layer.Attributes)
				{
					const EMaterialCacheAttribute Attribute = Declaration.Attribute;

					GeneratedTypes += FString::Printf(TEXT("\tfloat%u %s;\n"), GetMaterialCacheAttributeComponentCount(Attribute, false), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(Attribute), LocalCounter++));
				}
			}

			GeneratedTypes += TEXT("};\n\n");
		}

		// Emit a helper that constructs the default ABuffer value.
		{
			GeneratedCommon += FString::Printf(TEXT("FMaterialCacheABuffer_%s DefaultMaterialCacheABuffer_%s()\n"), *Postfix, *Postfix);
			GeneratedCommon += TEXT("{\n");
			GeneratedCommon += FString::Printf(TEXT("\tFMaterialCacheABuffer_%s ABuffer = (FMaterialCacheABuffer_%s)0;\n"), *Postfix, *Postfix);
			GeneratedCommon += TEXT("\tABuffer.Weight = 1.0f;\n");
			GeneratedCommon += TEXT("\tABuffer.GeometricNormal = float3(0.0f, 0.0f, 1.0f);\n");

			// Follow the same flattened field order as the structure.
			uint32 LocalCounter = 0;

			for (int32 i = 0; i < Tag.Layers.Num(); i++)
			{
				const FMaterialCacheLayer& Layer = Tag.Layers[i];

				for (const FMaterialCacheAttributeDecl& Declaration : Layer.Attributes)
				{
					const EMaterialCacheAttribute Attribute = Declaration.Attribute;

					FString DefaultValue;

					if (Attribute == EMaterialCacheAttribute::Normal)
					{
						DefaultValue = TEXT("float3(0, 0, 1)");
					}

					if (DefaultValue.IsEmpty())
					{
						LocalCounter++;
						continue;
					}

					GeneratedCommon += FString::Printf(TEXT("\tABuffer.%s = %s;\n"), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(Attribute), LocalCounter++), *DefaultValue);
				}
			}

			GeneratedCommon += TEXT("\treturn ABuffer;\n");
			GeneratedCommon += TEXT("}\n\n");
		}

		// Emit a helper that unpacks physical float4 layers into an ABuffer.
		{
			FString ParameterStack;

			// List layer parameters individually so the translator can retrieve each parameter code.
			for (int32 i = 0; i < Tag.Layers.Num(); i++)
			{
				if (i != 0)
				{
					ParameterStack += TEXT(", ");
				}

				ParameterStack += FString::Printf(TEXT("float4 Layer%i"), i);
			}

			GeneratedCommon += FString::Printf(TEXT("FMaterialCacheABuffer_%s UnpackMaterialCacheABuffer_%s(%s)\n"), *Postfix, *Postfix, *ParameterStack);
			GeneratedCommon += TEXT("{\n");
			GeneratedCommon += FString::Printf(TEXT("\tFMaterialCacheABuffer_%s ABuffer = (FMaterialCacheABuffer_%s)0;\n"), *Postfix, *Postfix);

			// Follow the same flattened field order as the structure.
			uint32 LocalCounter = 0;

			for (int32 i = 0; i < Tag.Layers.Num(); i++)
			{
				const FMaterialCacheLayer& Layer = Tag.Layers[i];

				if (Layer.bYCoCg)
				{
					GeneratedCommon += FString::Printf(TEXT("\tABuffer.%s = VirtualTextureUnpackBaseColorYCoCg(Layer%i.xyzw);\n"), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(Layer.Attributes[0].Attribute), LocalCounter++), i);

					check(Layer.Attributes.Num() == 1);
					continue;
				}

				if (Layer.Identity == EMaterialCacheAttributeIdentity::None)
				{
					for (int32 AttributeIndex = 0; AttributeIndex < Layer.Attributes.Num(); AttributeIndex++)
					{
						const EMaterialCacheAttribute Attribute = Layer.Attributes[AttributeIndex].Attribute;

						FString Value = FString::Printf(TEXT("Layer%i.%s"), i, *GetMaterialCacheAttributeSwizzleString(Layer, AttributeIndex, true));

						switch (Attribute)
						{
							default:
								break;
							case EMaterialCacheAttribute::Normal:
							{
								if (Layer.bWorldSpaceNormals)
								{
									GeneratedCommon += FString::Printf(TEXT("\tABuffer.GeometricNormal = UnpackMaterialCacheWSGeometricNormal(%s);\n"), *Value);
									Value = FString::Printf(TEXT("normalize(UnpackMaterialCacheWSShadingNormal(%s))"), *Value);
								}
								else
								{
									Value = FString::Printf(TEXT("UnpackMaterialCacheTSNormal(%s)"), *Value);
								}
								break;
							}
						}

						GeneratedCommon += FString::Printf(TEXT("\tABuffer.%s = %s;\n"), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(Attribute), LocalCounter++), *Value);
					}
				}
				else
				{
					switch (Layer.Identity)
					{
						default:
						{
							checkNoEntry();
							break;
						}
						case EMaterialCacheAttributeIdentity::BaseColorRoughness:
						{
							GeneratedCommon += FString::Printf(TEXT("\tABuffer.%s = Layer%i.xyz;\n"), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::BaseColor), LocalCounter++), i);

							GeneratedCommon += FString::Printf(TEXT("\tABuffer.%s = Layer%i.w;\n"), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Roughness), LocalCounter++), i);
							break;
						}
						case EMaterialCacheAttributeIdentity::NormalSpecularOpacity:
						{
							const TCHAR* NormalDecodeFormat = TEXT("\tABuffer.{0} = UnpackMaterialCacheTSNormal(Layer{1}.xy);\n");

							GeneratedCommon += FString::Format(NormalDecodeFormat, { *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Normal), LocalCounter++), i });

							GeneratedCommon += FString::Printf(TEXT("\tABuffer.%s = Layer%i.z;\n"), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Specular), LocalCounter++), i);

							GeneratedCommon += FString::Printf(TEXT("\tABuffer.%s = Layer%i.w;\n"), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Opacity), LocalCounter++), i);
							break;
						}
						case EMaterialCacheAttributeIdentity::SpecularRoughnessMetallicOpacity:
						{
							GeneratedCommon += FString::Printf(TEXT("\tABuffer.%s = Layer%i.x;\n"), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Specular), LocalCounter++), i);

							GeneratedCommon += FString::Printf(TEXT("\tABuffer.%s = Layer%i.y;\n"), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Roughness), LocalCounter++), i);

							GeneratedCommon += FString::Printf(TEXT("\tABuffer.%s = Layer%i.z;\n"), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Metallic), LocalCounter++), i);

							GeneratedCommon += FString::Printf(TEXT("\tABuffer.%s = Layer%i.w;\n"), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Opacity), LocalCounter++), i);
							break;
						}
						case EMaterialCacheAttributeIdentity::MetallicWorldPositionOffset:
						{
							GeneratedCommon += FString::Printf(TEXT("\tABuffer.%s = Layer%i.x;\n"), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Metallic), LocalCounter++), i);

							GeneratedCommon += FString::Printf(TEXT("\tABuffer.%s = Layer%i.yzw;\n"), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::WorldPosition), LocalCounter++), i);
							break;
						}
						case EMaterialCacheAttributeIdentity::RoughnessMetallic:
						{
							GeneratedCommon += FString::Printf(TEXT("\tABuffer.%s = Layer%i.x;\n"), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Roughness), LocalCounter++), i);

							GeneratedCommon += FString::Printf(TEXT("\tABuffer.%s = Layer%i.y;\n"), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Metallic), LocalCounter++), i);
							break;
						}
						case EMaterialCacheAttributeIdentity::Displacement:
						{
							GeneratedCommon += FString::Printf(TEXT("\tABuffer.%s = Layer%i.x;\n"), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Displacement), LocalCounter++), i);
							break;
						}
					}
				}
			}

			GeneratedCommon += TEXT("\treturn ABuffer;\n");
			GeneratedCommon += TEXT("}\n\n");
		}

		// Emit the write-path constructor that assigns flattened inputs to ABuffer fields.
		{
			FString ParameterStack;
			FString Assignments;

			uint32 LocalCounter = 0;
			for (int32 i = 0; i < Tag.Layers.Num(); i++)
			{
				const FMaterialCacheLayer& Layer = Tag.Layers[i];

				for (const FMaterialCacheAttributeDecl& Declaration : Layer.Attributes)
				{
					const EMaterialCacheAttribute Attribute = Declaration.Attribute;

					FString FieldName = FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(Attribute), LocalCounter++);

					if (!ParameterStack.IsEmpty())
					{
						ParameterStack += TEXT(", ");
					}

					ParameterStack += FString::Printf(TEXT("float%u %s"), GetMaterialCacheAttributeComponentCount(Attribute, false), *FieldName);
					Assignments    += FString::Printf(TEXT("\tABuffer.%s = %s;\n"), *FieldName, *FieldName);
				}
			}

			GeneratedCommon += FString::Printf(TEXT("FMaterialCacheABuffer_%s MakeMaterialCacheABuffer_%s(%s)\n"), *Postfix, *Postfix, *ParameterStack);
			GeneratedCommon += TEXT("{\n");
			GeneratedCommon += FString::Printf(TEXT("\tFMaterialCacheABuffer_%s ABuffer = (FMaterialCacheABuffer_%s)0;\n"), *Postfix, *Postfix);
			GeneratedCommon += TEXT("\tABuffer.Weight = 1.0f;\n");
			GeneratedCommon += TEXT("\tABuffer.GeometricNormal = float3(0.0f, 0.0f, 1.0f);\n");
			GeneratedCommon += Assignments;
			GeneratedCommon += TEXT("\treturn ABuffer;\n");
			GeneratedCommon += TEXT("}\n\n");
		}

		// Emit a helper that builds an ABuffer from standard pixel material inputs.
		{
			GeneratedPass += FString::Printf(TEXT("FMaterialCacheABuffer_%s GetABufferFromMaterialInputs_%s(in FPixelMaterialInputs PixelMaterialInputs)\n"), *Postfix, *Postfix);
			GeneratedPass += TEXT("{\n");

			GeneratedPass += FString::Printf(TEXT("\tFMaterialCacheABuffer_%s ABuffer = (FMaterialCacheABuffer_%s)0;\n"), *Postfix, *Postfix);
			GeneratedPass += TEXT("\tABuffer.Weight = 1.0f;\n");

			// Follow the same flattened field order as the structure.
			uint32 LocalCounter = 0;

			for (int32 i = 0; i < Tag.Layers.Num(); i++)
			{
				const FMaterialCacheLayer& Layer = Tag.Layers[i];

				for (const FMaterialCacheAttributeDecl& Declaration : Layer.Attributes)
				{
					const EMaterialCacheAttribute Attribute = Declaration.Attribute;

					FString Value;
					switch (Attribute)
					{
						case EMaterialCacheAttribute::BaseColor:
							Value = TEXT("saturate(PixelMaterialInputs.BaseColor)");
							break;
						case EMaterialCacheAttribute::Normal:
							Value = TEXT("normalize(PixelMaterialInputs.Normal)");
							break;
						case EMaterialCacheAttribute::Roughness:
							Value = TEXT("saturate(PixelMaterialInputs.Roughness)");
							break;
						case EMaterialCacheAttribute::Specular:
							Value = TEXT("saturate(PixelMaterialInputs.Specular)");
							break;
						case EMaterialCacheAttribute::Metallic:
							Value = TEXT("saturate(PixelMaterialInputs.Metallic)");
							break;
						case EMaterialCacheAttribute::Displacement:
							Value = TEXT("saturate(PixelMaterialInputs.Displacement)");
							break;
						case EMaterialCacheAttribute::Opacity:
						case EMaterialCacheAttribute::WorldPosition:
						case EMaterialCacheAttribute::WorldHeight:
						case EMaterialCacheAttribute::SurfaceDistance:
						case EMaterialCacheAttribute::Mask:
						case EMaterialCacheAttribute::Float:
							LocalCounter++;
							continue;
					}

					GeneratedPass += FString::Printf(TEXT("\tABuffer.%s = %s;\n"), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(Attribute), LocalCounter++), *Value);
				}
			}

			GeneratedPass += TEXT("\treturn ABuffer;\n");
			GeneratedPass += TEXT("}\n\n");
		}

		// Attributes the cache render derives from the sample rather than the graph
		GeneratedPass += GenerateMaterialCacheDerivedAttributeResolveHLSL(Tag.Layers, Postfix);

		// Emit the cache-pass helper that loads and unpacks all layers at one physical pixel.
		{
			GeneratedPass += FString::Printf(TEXT("FMaterialCacheABuffer_%s LoadMaterialCacheABufferPixel_%s(uint3 PhysicalLocation, uint2 PagePixel)\n"), *Postfix, *Postfix);
			GeneratedPass += TEXT("{\n");
			GeneratedPass += TEXT("\tPhysicalLocation.xy += PagePixel;\n");

			FString ArgumentStack;

			for (int32 i = 0; i < Tag.Layers.Num(); i++)
			{
				if (i != 0)
				{
					ArgumentStack += TEXT(", ");
				}

				ArgumentStack += FString::Printf(TEXT("MaterialCachePass.RWABuffer_%i[PhysicalLocation]"), i);
			}

			GeneratedPass += FString::Printf(TEXT("\treturn UnpackMaterialCacheABuffer_%s(%s);\n"), *Postfix, *ArgumentStack);
			GeneratedPass += TEXT("}\n\n");
		}

		// Emit the cache-pass helper that packs and stores an ABuffer at one physical pixel.
		{
			GeneratedPass += FString::Printf(TEXT("void StoreMaterialCacheABufferPixel_%s(in FMaterialCacheABuffer_%s ABuffer, uint3 PhysicalLocation, uint2 PagePixel)\n"), *Postfix, *Postfix);
			GeneratedPass += TEXT("{\n");

			GeneratedPass += TEXT("\tPhysicalLocation.xy += PagePixel;\n");

			// Follow the same flattened field order as the structure.
			uint32 LocalCounter = 0;

			for (int32 i = 0; i < Tag.Layers.Num(); i++)
			{
				const FMaterialCacheLayer& Layer = Tag.Layers[i];

				GeneratedPass += FString::Printf(TEXT("\tfloat4 Layer%i = 0;\n"), i);

				if (Layer.Identity == EMaterialCacheAttributeIdentity::None)
				{
					for (int32 AttributeIndex = 0; AttributeIndex < Layer.Attributes.Num(); AttributeIndex++)
					{
						const EMaterialCacheAttribute Attribute = Layer.Attributes[AttributeIndex].Attribute;

						FString Value = FString::Printf(TEXT("ABuffer.%s%u"), *GetMaterialCacheAttributeDecoration(Attribute), LocalCounter++);

						switch (Attribute)
						{
							default:
								break;
							case EMaterialCacheAttribute::Normal:
							{
								if (Layer.bWorldSpaceNormals)
								{
									Value = FString::Printf(TEXT("PackMaterialCacheWSNormals(ABuffer.GeometricNormal, %s)"), *Value);
								}
								else
								{
									Value = FString::Printf(TEXT("PackMaterialCacheTSNormal(%s)"), *Value);
								}
								break;
							}
						}

						GeneratedPass += FString::Printf(TEXT("\tLayer%u.%s = %s;\n"), i, *GetMaterialCacheAttributeSwizzleString(Layer, AttributeIndex, true), *Value);
					}
				}
				else
				{
					switch (Layer.Identity)
					{
						default:
						{
							checkNoEntry();
							break;
						}
						case EMaterialCacheAttributeIdentity::BaseColorRoughness:
						{
							int32 BaseColorIndex = LocalCounter++;
							int32 RoughnessIndex = LocalCounter++;

							GeneratedPass += FString::Printf(TEXT("\tLayer%u = float4(ABuffer.%s, ABuffer.%s);\n"), i, *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::BaseColor), BaseColorIndex), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Roughness), RoughnessIndex));
							break;
						}
						case EMaterialCacheAttributeIdentity::NormalSpecularOpacity:
						{
							int32 NormalIndex = LocalCounter++;
							int32 SpecularIndex = LocalCounter++;
							int32 OpacityIndex = LocalCounter++;

							const TCHAR* NormalEncodeFormat = TEXT("\tLayer{0} = float4(PackMaterialCacheTSNormal(ABuffer.{1}), ABuffer.{2}, ABuffer.{3});\n");

							GeneratedPass += FString::Format(NormalEncodeFormat, { i, *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Normal), NormalIndex), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Specular), SpecularIndex), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Opacity), OpacityIndex) });
							break;
						}
						case EMaterialCacheAttributeIdentity::SpecularRoughnessMetallicOpacity:
						{
							int32 SpecularIndex = LocalCounter++;
							int32 RoughnessIndex = LocalCounter++;
							int32 MetallicIndex = LocalCounter++;
							int32 OpacityIndex = LocalCounter++;

							GeneratedPass += FString::Printf(TEXT("\tLayer%u = float4(ABuffer.%s, ABuffer.%s, ABuffer.%s, ABuffer.%s);\n"), i, *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Specular), SpecularIndex), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Roughness), RoughnessIndex), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Metallic), MetallicIndex), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Opacity), OpacityIndex));
							break;
						}
						case EMaterialCacheAttributeIdentity::MetallicWorldPositionOffset:
						{
							int32 MetallicIndex = LocalCounter++;
							int32 PositionIndex = LocalCounter++;

							GeneratedPass += FString::Printf(TEXT("\tLayer%u = float4(ABuffer.%s, ABuffer.%s);\n"), i, *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Metallic), MetallicIndex), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::WorldPosition), PositionIndex));
							break;
						}
						case EMaterialCacheAttributeIdentity::RoughnessMetallic:
						{
							int32 RoughnessIndex = LocalCounter++;
							int32 MetallicIndex = LocalCounter++;

							GeneratedPass += FString::Printf(TEXT("\tLayer%u = float4(ABuffer.%s, ABuffer.%s, 0, 0);\n"), i, *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Roughness), RoughnessIndex), *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Metallic), MetallicIndex));
							break;
						}
						case EMaterialCacheAttributeIdentity::Displacement:
						{
							int32 DisplacementIndex = LocalCounter++;

							GeneratedPass += FString::Printf(TEXT("\tLayer%u = float4(ABuffer.%s, 0, 0, 0);\n"), i, *FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(EMaterialCacheAttribute::Displacement), DisplacementIndex));
							break;
						}
					}
				}

				GeneratedPass += FString::Printf(TEXT("\tMaterialCachePass.RWABuffer_%i[PhysicalLocation] = Layer%u;\n"), i, i);
			}

			GeneratedPass += TEXT("}\n\n");
		}

		// Emit the fixed-function helper that interpolates every ABuffer attribute.
		{
			GeneratedPass += FString::Printf(TEXT("FMaterialCacheABuffer_%s BlendMaterialCacheFixedFunctionLerp_%s(in FMaterialCacheABuffer_%s Bottom, in FMaterialCacheABuffer_%s Top, float Weight)\n"), *Postfix, *Postfix, *Postfix, *Postfix);
			GeneratedPass += TEXT("{\n");
			GeneratedPass += FString::Printf(TEXT("\tFMaterialCacheABuffer_%s Out = (FMaterialCacheABuffer_%s)0;\n"), *Postfix, *Postfix);

			// Follow the same flattened field order as the structure.
			uint32 LocalCounter = 0;

			for (int32 i = 0; i < Tag.Layers.Num(); i++)
			{
				const FMaterialCacheLayer& Layer = Tag.Layers[i];

				for (const FMaterialCacheAttributeDecl& Declaration : Layer.Attributes)
				{
					const EMaterialCacheAttribute Attribute = Declaration.Attribute;

					FString Name = FString::Printf(TEXT("%s%u"), *GetMaterialCacheAttributeDecoration(Attribute), LocalCounter++);

					GeneratedPass += FString::Printf(TEXT("\tOut.%s = lerp(Bottom.%s, Top.%s, Weight);\n"), *Name, *Name, *Name);
				}
			}

			GeneratedPass += TEXT("\tOut.GeometricNormal = normalize(lerp(Bottom.GeometricNormal, Top.GeometricNormal, Weight));\n");
			GeneratedPass += TEXT("\treturn Out;\n");
			GeneratedPass += TEXT("}\n\n");
		}
	}

	// Alias analytic cache outputs to the per-pixel functions emitted by MIR.
	if (Data)
	{
		for (int32 StackIndex = 0; StackIndex < Data->PendingMaterialCacheOutputs.Num(); ++StackIndex)
		{
			if (Data->PendingMaterialCacheOutputs[StackIndex])
			{
				GeneratedCommon += FString::Printf(TEXT("#define GetMaterialCache%d_Analytic GetMaterialCache%d\n"), StackIndex, StackIndex);
			}
		}
	}

	OutParameters.Add(TEXT("material_cache_types"),  GeneratedTypes);
	OutParameters.Add(TEXT("material_cache_common"), GeneratedCommon);
	OutParameters.Add(TEXT("material_cache_pass"),   GeneratedPass);
}

namespace VirtualTextureTranslationPrivate
{

// Builds the contiguous component slice [Offset .. Offset + Count) as a swizzle mask, e.g. (1, 2) -> .yz.
static MIR::FSwizzleMask MakeMaterialCacheSwizzleMask(const int32 Offset, const int32 Count)
{
	static constexpr MIR::EVectorComponent Components[] = { MIR::EVectorComponent::X, MIR::EVectorComponent::Y, MIR::EVectorComponent::Z, MIR::EVectorComponent::W };
	check(Offset >= 0 && Count > 0 && Offset + Count <= (int32)UE_ARRAY_COUNT(Components));

	MIR::FSwizzleMask Mask;
	for (int32 i = 0; i < Count; ++i)
	{
		Mask.Append(Components[Offset + i]);
	}
	return Mask;
}

static void CheckMaterialCacheFieldStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
{
	Context.CheckStage(Stage, MIR::EStageMask::PixelAndCompute, TEXT("Material cache field sampling"));
}

static void PrintMaterialCacheFieldPosition(MIR::FExternPrinterHLSL& Printer, int32 ArgIndex)
{
	const MIR::FValue* Position = Printer.Arg(ArgIndex);

	// MIR world positions are FWSVector3, the field functions take FDFVector3 or float3
	if (Position->Type.IsDouble())
	{
		Printer << TEXTVIEW("WSToDF(") << Position << TEXT(')');
	}
	else
	{
		Printer << Position;
	}
}

struct FMaterialCacheFieldParameterExtern
{
	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name  = TEXTVIEW("MaterialCacheFieldParameter"),
			.Type  = GetMaterialCacheFieldType(),
			.Flags = MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
			.GraphProperties = MIR::EGraphProperties::DisabledInLayers,
		};
	}

	void Analyze(MIR::FExternAnalysisContext& Context)
	{
		for (int32 i = 0; i < MATERIAL_CACHE_FIELD_ENTRY_UINT4S; ++i)
		{
			ReadPackedUniform(Context, EMaterialUniformSourceKind::MaterialCacheField, nullptr, StackIndex, i);
		}
	}

	void AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
	{
		CheckMaterialCacheFieldStage(Context, Stage);
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		using namespace MIR::PrintTokens;
		Printer << TEXTVIEW("UnpackMaterialCacheField") << BeginArgs;
		for (int32 i = 0; i < MATERIAL_CACHE_FIELD_ENTRY_UINT4S; ++i)
		{
			Printer << ListSeparator << GetPackedUniform(Printer, EMaterialUniformSourceKind::MaterialCacheField, nullptr, StackIndex, i);
		}
		Printer << EndArgs;
	}

	void EmitDebugInfo(FString& Out) const
	{
		Out.Appendf(TEXT("StackIndex=%d"), StackIndex);
	}

	/** Field stack index */
	int32 StackIndex;
};

struct FLoadMaterialCacheFieldExtern
{
	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name  = TEXTVIEW("LoadMaterialCacheField"),
			.Type  = GetMaterialCacheFieldType(),
			.Flags = MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
			.GraphProperties = MIR::EGraphProperties::DisabledInLayers,
		};
	}

	void AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
	{
		CheckMaterialCacheFieldStage(Context, Stage);
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << TEXTVIEW("LoadMaterialCacheField(");
		if (Printer.Arguments.Num() > 0)
		{
			Printer << Printer.Arg(0);
		}
		else
		{
			Printer << TEXTVIEW("GetMaterialCacheTagOffset(GetPrimitiveData(Parameters.PrimitiveId))");
		}
		Printer << TEXT(')');
	}
};

struct FLoadMaterialCacheFieldAtExtern
{
	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name  = TEXTVIEW("LoadMaterialCacheFieldAt"),
			.Type  = GetMaterialCacheFieldType(),
			.Flags = MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
			.GraphProperties = MIR::EGraphProperties::DisabledInLayers,
		};
	}

	void AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
	{
		CheckMaterialCacheFieldStage(Context, Stage);
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << TEXTVIEW("LoadMaterialCacheFieldAt(");
		PrintMaterialCacheFieldPosition(Printer, 0);
		Printer << TEXTVIEW(", GetMaterialCacheTagOffset(GetPrimitiveData(Parameters.PrimitiveId)))");
	}
};

struct FMaterialCacheFieldTagOffsetExtern
{
	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name  = TEXTVIEW("MaterialCacheFieldTagOffset"),
			.Type  = MIR::FType::MakeIntScalar(),
			.Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
			.GraphProperties = MIR::EGraphProperties::DisabledInLayers,
		};
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << TEXT('(') << Printer.Arg(0) << TEXTVIEW(").TagOffset");
	}
};

struct FMaterialCachePrimitiveTagOffsetExtern
{
	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name  = TEXTVIEW("MaterialCachePrimitiveTagOffset"),
			.Type  = MIR::FType::MakeIntScalar(),
			.Flags = MIR::EExternFlags::Inline | MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
			.GraphProperties = MIR::EGraphProperties::DisabledInLayers,
		};
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << TEXTVIEW("GetMaterialCacheTagOffset(GetPrimitiveData(") << Printer.Arg(0) << TEXTVIEW("))");
	}
};

struct FSampleMaterialCacheFieldUVExtern
{
	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name  = TEXTVIEW("SampleMaterialCacheFieldUV"),
			.Type  = MIR::FType::MakeFloatVector(2),
			.Flags = MIR::EExternFlags::NoDifferentials | MIR::EExternFlags::Pure,
			.GraphProperties = MIR::EGraphProperties::DisabledInLayers,
		};
	}

	void AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
	{
		CheckMaterialCacheFieldStage(Context, Stage);
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << (bAnalytic ? TEXTVIEW("SampleMaterialCacheFieldUVWSAnalytic(") : TEXTVIEW("SampleMaterialCacheFieldUVWS(")) << Printer.Arg(0) << TEXTVIEW(", ");
		PrintMaterialCacheFieldPosition(Printer, 1);
		Printer << TEXT(')');
	}

	void EmitDebugInfo(FString& Out) const
	{
		Out.Appendf(TEXT("bAnalytic=%d"), bAnalytic ? 1 : 0);
	}

	/** Analytic rather than trilinear field sample */
	bool bAnalytic;
};

struct FDitherMaterialCacheSampleUVExtern
{
	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name  = TEXTVIEW("DitherMaterialCacheSampleUV"),
			.Type  = MIR::FType::MakeFloatVector(2),
			.Flags = MIR::EExternFlags::NoDifferentials | MIR::EExternFlags::Pure,
			.GraphProperties = MIR::EGraphProperties::DisabledInLayers,
		};
	}

	void AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
	{
		CheckMaterialCacheFieldStage(Context, Stage);
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << TEXTVIEW("DitherMaterialCacheSampleUV(") << Printer.Arg(0) << TEXTVIEW(", Parameters.SvPosition.xy)");
	}
};

struct FMaterialCacheSurfaceDistanceExtern
{
	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name  = TEXTVIEW("MaterialCacheSurfaceDistance"),
			.Type  = MIR::FType::MakeFloatScalar(),
			.Flags = MIR::EExternFlags::NoDifferentials | MIR::EExternFlags::Pure,
			.GraphProperties = MIR::EGraphProperties::DisabledInLayers,
		};
	}

	void AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
	{
		CheckMaterialCacheFieldStage(Context, Stage);
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << TEXTVIEW("GetMaterialCacheSurfaceDistance(") << Printer.Arg(0) << TEXTVIEW(", ");
		PrintMaterialCacheFieldPosition(Printer, 1);
		Printer << TEXTVIEW(", ") << Printer.Arg(2) << TEXTVIEW(", ") << Printer.Arg(3) << TEXTVIEW(", ") << Printer.Arg(4) << TEXTVIEW(", ") << Printer.Arg(5) << TEXT(')');
	}
};

static MIR::FValueRef EmitMaterialCacheFieldPosition(FMaterialEmitter& Em, MIR::FValueRef Position)
{
	if (!Position)
	{
		return Em.WorldPosition(WPT_Default);
	}

	// Legacy coerces a connected position to float3; only the strict mode keeps LWC
	const bool bKeepDouble = Position->Type.IsDouble() && !Em.IsCompatibilityMode();
	return Em.Cast(Position, MIR::FType::MakeVector(bKeepDouble ? MIR::EScalarKind::Double : MIR::EScalarKind::Float, 3));
}

static MIR::FValueRef EmitMaterialCacheTagOffset(FMaterialEmitter& Em, MIR::FValueRef Source, MIR::FValueRef Primitive)
{
	if (Source && IsMaterialCacheFieldType(Source->Type))
	{
		return Em.Extern<FMaterialCacheFieldTagOffsetExtern>({}, Source);
	}

	if (Source)
	{
		return Em.CastToInt(Source, 1);
	}

	if (Primitive)
	{
		return Em.Extern<FMaterialCachePrimitiveTagOffsetExtern>({}, Primitive);
	}

	return {};
}

static MIR::FValueRef EmitMaterialCacheField(FMaterialEmitter& Em, MIR::FValueRef Source, MIR::FValueRef TagOffset)
{
	if (Source && IsMaterialCacheFieldType(Source->Type))
	{
		return Source;
	}

	if (TagOffset)
	{
		return Em.Extern<FLoadMaterialCacheFieldExtern>({}, TagOffset);
	}

	return Em.Extern<FLoadMaterialCacheFieldExtern>({});
}

static MIR::FValueRef DecodeMaterialCacheAttribute(FMaterialEmitter& Em, MIR::FValueRef Sample, const FMaterialCacheAttributeDecode& Decode)
{
	switch (Decode.Op)
	{
		case EMaterialCacheAttributeDecode::BaseColorYCoCg:
		{
			return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("VirtualTextureUnpackBaseColorYCoCg($0)") }, Sample);
		}
		case EMaterialCacheAttributeDecode::WorldSpaceNormal:
		{
			const MIR::FValueRef Packed = Em.Swizzle(Sample, MakeMaterialCacheSwizzleMask(Decode.SwizzleOffset, Decode.StoredComponentCount));
			return Em.Normalize(Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("UnpackMaterialCacheWSShadingNormal($0)") }, Packed));
		}
		case EMaterialCacheAttributeDecode::WorldSpaceGeometricNormal:
		{
			const MIR::FValueRef Packed = Em.Swizzle(Sample, MakeMaterialCacheSwizzleMask(Decode.SwizzleOffset, Decode.StoredComponentCount));
			return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("UnpackMaterialCacheWSGeometricNormal($0)") }, Packed);
		}
		case EMaterialCacheAttributeDecode::TangentSpaceNormal:
		{
			// Unlike the octahedral case, UnpackMaterialCacheTSNormal applies its own * 2 - 1, so it takes the raw
			// stored components. Reconstructs Z from the stored XY.
			const MIR::FValueRef Packed = Em.Swizzle(Sample, MakeMaterialCacheSwizzleMask(Decode.SwizzleOffset, Decode.StoredComponentCount));
			return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("UnpackMaterialCacheTSNormal($0)") }, Packed);
		}
		case EMaterialCacheAttributeDecode::None:
		{
			return Em.Swizzle(Sample, MakeMaterialCacheSwizzleMask(Decode.SwizzleOffset, Decode.StoredComponentCount));
		}
		default: UE_MIR_UNREACHABLE();
	}
}

} // namespace VirtualTextureTranslationPrivate

MIR::FValueRef EmitMaterialCacheFieldParameter(FMaterialEmitter& Em, FName ParameterName)
{
	return Em.Extern<FMaterialCacheFieldParameterExtern>({ RegisterMaterialCacheFieldStack(Em, ParameterName) });
}

FString GetMaterialCacheTagLayoutError(const FMaterialCacheTagLayout& Layout)
{
	if (Layout.Layers.IsEmpty())
	{
		return TEXT("Invalid Tag Definition");
	}
	return GetMaterialCacheSurfaceDistanceError(Layout.Layers);
}

static TArray<MIR::FValueRef> EmitMaterialCacheSampleValues(FMaterialEmitter& Em, const MaterialTranslation::FMaterialCacheSampleParams& Params)
{
	check(Params.TagLayout);
	const FMaterialCacheTagLayout& TagLayout = *Params.TagLayout;

	TArray<MIR::FValueRef> Values;
	const int32 NumValues = Params.Attributes.Num() + (Params.bGeometricNormal ? 1 : 0);
	auto Fail = [&Values, NumValues](MIR::FValueRef Error)
	{
		Values.Init(Error, NumValues);
		return Values;
	};
	if (const FString LayoutError = GetMaterialCacheTagLayoutError(TagLayout); !LayoutError.IsEmpty())
	{
		return Fail(Em.Error(LayoutError));
	}

	// Idempotent across a tag's write and per-layer sample uniforms.
	const int32 StackIndex = RegisterMaterialCacheTagStack(Em, TagLayout);

	// The attributes run in declaration order, the layers in packed layer-major order. An attribute is found in the
	// layers by name, its identity within a tag: a tag may declare the same type more than once.
	TArray<FMaterialCacheAttributeDecl, TInlineAllocator<16>> PackedAttributes;
	for (const FMaterialCacheLayer& Layer : TagLayout.Layers)
	{
		PackedAttributes.Append(Layer.Attributes);
	}
	auto FindPackedIndex = [&PackedAttributes](FName Name)
	{
		return PackedAttributes.IndexOfByPredicate([Name](const FMaterialCacheAttributeDecl& Declaration)
		{
			return Declaration.Name == Name;
		});
	};

	// A position sample resolves its field, from the source or the global field grid, and maps the position to a UV.
	MIR::FValueRef Source = Params.Source;
	MIR::FValueRef FieldPosition;
	if (Params.bPosition)
	{
		FieldPosition = EmitMaterialCacheFieldPosition(Em, Params.Coordinates);
		if (const MIR::FValueRef Checked = Em.Check(FieldPosition); Checked.IsPoison())
		{
			return Fail(Checked);
		}
		if (Params.bGlobalField)
		{
			Source = Em.Extern<FLoadMaterialCacheFieldAtExtern>({}, FieldPosition);
		}
	}

	// Descriptor offset for that source, and the field header itself when sampling by position
	const MIR::FValueRef TagOffsetValue = EmitMaterialCacheTagOffset(Em, Source, Params.Primitive);
	if (const MIR::FValueRef Checked = Em.Check(TagOffsetValue); Checked.IsPoison())
	{
		return Fail(Checked);
	}

	MIR::FValueRef FieldValue;
	MIR::FValueRef UVValue;
	if (Params.bPosition)
	{
		FieldValue = EmitMaterialCacheField(Em, Source, TagOffsetValue);
		UVValue = Em.Extern<FSampleMaterialCacheFieldUVExtern>({ Params.bAnalyticField }, FieldValue, FieldPosition);
	}
	else
	{
		UVValue = Params.Coordinates ? Params.Coordinates : Em.TexCoord(0);
	}

	// Match the column count of the derivatives to the UV, then demote any LWC to float.
	MIR::FValueRef UVDdx;
	MIR::FValueRef UVDdy;
	if (Params.Mip.Mode == TMVM_Derivative)
	{
		UVDdx = Em.CastToFloatKind(Em.Cast(Params.Mip.Ddx, UVValue->Type));
		UVDdy = Em.CastToFloatKind(Em.Cast(Params.Mip.Ddy, UVValue->Type));
	}
	if (const MIR::FValueRef Checked = Em.Check(FieldValue, UVValue, UVDdx, UVDdy, Params.Mip.Value); Checked.IsPoison())
	{
		return Fail(Checked);
	}

	// Each attribute chain references only its own layer, so layers that no read value reads are eliminated as dead code
	// along with their virtual texture samples.
	MIR::FTextureSampleAttributes SampleAttributes;
	SampleAttributes.SamplerType = SAMPLERTYPE_LinearColor;

	// One virtual texture sample per layer, all sharing the tag's descriptor binding.
	TArray<MIR::FValueRef> LayerBindings;
	TArray<MIR::FValueRef> LayerSamples;
	LayerBindings.Reserve(TagLayout.Layers.Num());
	LayerSamples.Reserve(TagLayout.Layers.Num());
	for (int32 Layer = 0; Layer < TagLayout.Layers.Num(); ++Layer)
	{
		const MIR::FValueRef Uniform = EmitMaterialCacheTexture(Em, StackIndex, Layer);
		const MIR::FValueRef Binding = EmitMaterialCacheBinding(Em, Uniform, TagOffsetValue);
		LayerBindings.Add(Binding);

		MIR::FValueRef LayerSample;
		switch (Params.Mip.Mode)
		{
			case TMVM_MipBias:
			{
				LayerSample = EmitVirtualTextureSampleBias(Em, Binding, UVValue, Params.Mip.Value, /* bAutomaticViewMipBias */ false, SampleAttributes);
				break;
			}
			case TMVM_MipLevel:
			{
				LayerSample = EmitVirtualTextureSampleLevel(Em, Binding, UVValue, Params.Mip.Value, /* bAutomaticViewMipBias */ false, SampleAttributes);
				break;
			}
			case TMVM_Derivative:
			{
				LayerSample = EmitVirtualTextureSampleGrad(Em, Binding, UVValue, UVDdx, UVDdy, /* bAutomaticViewMipBias */ false, SampleAttributes);
				break;
			}
			default:
			{
				LayerSample = EmitVirtualTextureSample(Em, Binding, UVValue, /* bAutomaticViewMipBias */ false, SampleAttributes);
				break;
			}
		}

		LayerSamples.Add(LayerSample);
	}

	Values.Reserve(NumValues);
	for (const FMaterialCacheAttributeDecl& Declaration : Params.Attributes)
	{
		const FMaterialCacheAttributeDecode Decode = GetMaterialCacheAttributeDecode(TagLayout, FindPackedIndex(Declaration.Name));
		if (!LayerSamples.IsValidIndex(Decode.LayerIndex))
		{
			return Fail(Em.Errorf(TEXT("Material cache attribute '%s' is not part of the tag layout."), *GetMaterialCacheAttributeDisplayName(Declaration)));
		}

		// Reconstructed from the stored plane, not read; only the users of the value see the error
		if (Declaration.Attribute == EMaterialCacheAttribute::SurfaceDistance)
		{
			if (!Params.bPosition)
			{
				Values.Add(Em.AnalysisError(MIR::FType::MakeFloatScalar(), TEXTVIEW("Surface Distance is measured from the sampled position, so it is only valid when the sample mode is Position")));
				continue;
			}

			FMaterialCacheAttributeDecode NormalDecode = GetMaterialCacheAttributeDecode(TagLayout, FindMaterialCacheLayersPackedAttribute(TagLayout.Layers, EMaterialCacheAttribute::Normal));
			if (!LayerBindings.IsValidIndex(NormalDecode.LayerIndex))
			{
				return Fail(Em.Error(TEXT("Surface Distance reconstructs a plane from the cached normal, so the tag must also declare a Normal attribute.")));
			}

			if (NormalDecode.Op == EMaterialCacheAttributeDecode::WorldSpaceNormal)
			{
				NormalDecode.Op = EMaterialCacheAttributeDecode::WorldSpaceGeometricNormal;
			}

			// Dithered mip-0 normal and plane, point sampled so both come from the texel the plane was derived on
			MIR::FTextureSampleAttributes PointAttributes = SampleAttributes;
			PointAttributes.bPointSample = true;

			const MIR::FValueRef UVDithered = Em.Extern<FDitherMaterialCacheSampleUVExtern>({}, UVValue);
			const MIR::FValueRef Normal = DecodeMaterialCacheAttribute(Em, EmitVirtualTextureSampleLevel(Em, LayerBindings[NormalDecode.LayerIndex], UVDithered, Em.ConstantFloat(0.f), /* bAutomaticViewMipBias */ false, PointAttributes), NormalDecode);
			const MIR::FValueRef Plane  = DecodeMaterialCacheAttribute(Em, EmitVirtualTextureSampleLevel(Em, LayerBindings[Decode.LayerIndex], UVDithered, Em.ConstantFloat(0.f), /* bAutomaticViewMipBias */ false, PointAttributes), Decode);

			Values.Add(Em.Extern<FMaterialCacheSurfaceDistanceExtern>({}, FieldValue, FieldPosition, UVValue, Normal, Plane, Em.ConstantFloat(Params.SurfaceDistanceFallback)));
			continue;
		}

		Values.Add(DecodeMaterialCacheAttribute(Em, LayerSamples[Decode.LayerIndex], Decode));
	}

	// The plane axis packed next to a world space normal
	if (Params.bGeometricNormal)
	{
		FMaterialCacheAttributeDecode GeometricDecode = GetMaterialCacheAttributeDecode(TagLayout, FindMaterialCacheLayersPackedAttribute(TagLayout.Layers, EMaterialCacheAttribute::Normal));
		GeometricDecode.Op = EMaterialCacheAttributeDecode::WorldSpaceGeometricNormal;
		Values.Add(DecodeMaterialCacheAttribute(Em, LayerSamples[GeometricDecode.LayerIndex], GeometricDecode));
	}
	return Values;
}

namespace
{

// The virtual texture and material cache translation of this file, and the sparse volume texture one.
class FTextureKindTranslator final : public ITextureKindTranslator
{
public:
	virtual MIR::FType GetType(EMaterialValueType Type) const override
	{
		switch (Type)
		{
			case MCT_TextureVirtual: return GetVirtualTextureType();
			case MCT_TextureMeshPaint: return GetMeshPaintVirtualTextureType();
			case MCT_MaterialCacheField: return GetMaterialCacheFieldType();
			default: checkNoEntry(); return MIR::FType::MakePoison();
		}
	}
	virtual EMaterialValueType GetMaterialValueType(MIR::FType Type) const override { return GetVirtualTextureMaterialValueType(Type); }
	virtual EMaterialValueType GetMaterialValueType(const UObject* TextureObject) const override { return GetVirtualTextureMaterialValueType(TextureObject); }
	virtual bool IsTexture(MIR::FType Type) const override { return IsVirtualTextureType(Type); }
	virtual bool IsCollection(MIR::FType Type) const override { return IsVirtualTextureCollectionType(Type); }
	virtual bool IsTextureFromCollection(MIR::FValueRef Value) const override { return IsTextureFromVirtualCollection(Value); }
	virtual MIR::FValueRef GetUniformValue(MIR::FValueRef Value) const override { return GetVirtualTextureUniformValue(Value); }
	virtual MIR::FValueRef EmitUniformValue(FMaterialEmitter& Em, MIR::FValueRef Value) const override { return GetVirtualTextureUniformValue(Em, Value); }
	virtual int32 GetReferenceIndex(const MIR::FModule& Module, const MIR::FValue* Value) const override { return GetVirtualTextureReferenceIndex(Module, Value); }
	virtual MIR::FValueRef EmitTextureUniform(FMaterialEmitter& Em, FName Name, UTexture* Texture, EMaterialSamplerType SamplerType) const override
	{
		return EmitVirtualTextureUniform(Em, Name, Texture, SamplerType);
	}
	virtual MIR::FValueRef EmitCollectionUniform(FMaterialEmitter& Em, FName Name, UTextureCollection* TextureCollection) const override
	{
		return EmitVirtualTextureCollection(Em, Name, TextureCollection);
	}
	virtual MIR::FValueRef EmitMeshPaintTexture(FMaterialEmitter& Em) const override { return EmitMeshPaintVirtualTexture(Em); }
	virtual MIR::FValueRef EmitRuntimeVirtualTextureSample(FMaterialEmitter& Em, const FRuntimeVirtualTextureSampleParams& Params) const override { return MaterialTranslation::EmitRuntimeVirtualTextureSample(Em, Params); }
	virtual MIR::FValueRef EmitSparseVolumeTextureSample(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef UVW, const FMaterialEmitter::FTextureSampleMip& Mip, int32 AttributeSet, ESamplerSourceMode SamplerSourceMode) const override
	{
		return MaterialTranslation::EmitSparseVolumeTextureSample(Em, Texture, UVW, Mip, AttributeSet, SamplerSourceMode);
	}
	virtual MIR::FValueRef EmitMaterialCacheFieldParameter(FMaterialEmitter& Em, FName ParameterName) const override
	{
		return MaterialTranslation::EmitMaterialCacheFieldParameter(Em, ParameterName);
	}
	virtual MIR::FValueRef EmitGather(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::ETextureReadMode GatherMode, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback) const override
	{
		return EmitVirtualTextureGather(Em, Texture, TexCoord, GatherMode, Attributes, bEnableFeedback);
	}
	virtual MIR::FValueRef EmitSample(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback) const override
	{
		return EmitVirtualTextureSample(Em, Texture, TexCoord, bAutomaticViewMipBias, Attributes, bEnableFeedback);
	}
	virtual MIR::FValueRef EmitSampleLevel(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::FValueRef MipLevel, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback) const override
	{
		return EmitVirtualTextureSampleLevel(Em, Texture, TexCoord, MipLevel, bAutomaticViewMipBias, Attributes, bEnableFeedback);
	}
	virtual MIR::FValueRef EmitSampleBias(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::FValueRef MipBias, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback) const override
	{
		return EmitVirtualTextureSampleBias(Em, Texture, TexCoord, MipBias, bAutomaticViewMipBias, Attributes, bEnableFeedback);
	}
	virtual MIR::FValueRef EmitSampleGrad(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef TexCoord, MIR::FValueRef TexCoordDdx, MIR::FValueRef TexCoordDdy, bool bAutomaticViewMipBias, const MIR::FTextureSampleAttributes& Attributes, bool bEnableFeedback) const override
	{
		return EmitVirtualTextureSampleGrad(Em, Texture, TexCoord, TexCoordDdx, TexCoordDdy, bAutomaticViewMipBias, Attributes, bEnableFeedback);
	}
	virtual MIR::FValueRef EmitCustomHLSLInput(FMaterialEmitter& Em, MIR::FValueRef Value) const override { return EmitVirtualTextureCustomHLSLInput(Em, Value); }
	virtual MIR::FValueRef EmitTextureFromCollection(FMaterialEmitter& Em, MIR::FValueRef Collection, MIR::FValueRef Index, MIR::FType MemberType) const override
	{
		return EmitTextureFromVirtualCollection(Em, Collection, Index, MemberType);
	}
	virtual MIR::FValueRef EmitCollectionCount(FMaterialEmitter& Em, MIR::FValueRef Collection) const override { return EmitVirtualTextureCollectionCount(Em, Collection); }
	virtual bool UsesMaterialCache(const MIR::FModule& Module) const override { return MaterialTranslation::UsesMaterialCache(Module); }
	virtual void PostBuild(FMaterialEmitter& Em, MIR::FModule& Module) const override { PostBuildVirtualTextures(Em, Module); }
	virtual void PostAnalyze(MIR::FModule& Module) const override { PostAnalyzeVirtualTextures(Module); }
	virtual void GetStackLayout(const MIR::FModule& Module, int32 StackIndex, TArray<const MIR::FValue*, TInlineAllocator<VIRTUALTEXTURE_SPACE_MAXLAYERS>>& OutLayers, int32& OutPreallocatedStackTextureIndex) const override
	{
		GetVirtualTextureStackLayout(Module, StackIndex, OutLayers, OutPreallocatedStackTextureIndex);
	}
	virtual void GetMaterialCacheStacks(const MIR::FModule& Module, TArray<FGuid>& OutTags, TArray<FMaterialParameterInfo>& OutFieldParameters) const override
	{
		MaterialTranslation::GetMaterialCacheStacks(Module, OutTags, OutFieldParameters);
	}
	virtual void GenerateHLSL(const FMaterial* Material, const MIR::FModule* Module, TMap<FString, FString>& OutParameters) const override
	{
		GenerateVirtualTextureHLSL(Material, Module, OutParameters);
	}
	virtual void ModifyCompilationEnvironment(const FMaterial* Material, const MIR::FModule* Module, FShaderCompilerEnvironment& OutEnvironment) const override
	{
		ModifyVirtualTextureCompilationEnvironment(Material, Module, OutEnvironment);
	}
};

} // namespace

const ITextureKindTranslator& GetTextureKindTranslator()
{
	static const FTextureKindTranslator Translator;
	return Translator;
}

} // namespace MaterialTranslation

static MIR::FValueRef EmitFloatArrayToConstant(FMaterialEmitter& Em, TConstArrayView<float> InConstants)
{
	check(InConstants.Num() >= 1 && InConstants.Num() <= 4);
	FVector4f Components(0.0f, 0.0f, 0.0f, 0.0f);
	for (int32 Index = 0; Index < InConstants.Num(); ++Index)
	{
		Components[Index] = InConstants[Index];
	}
	return Em.ConstantPrimitive(MIR::FType::MakeFloatVector(InConstants.Num()), Components);
}

static MIR::FValueRef EmitVirtualTextureUnpack(FMaterialEmitter& Em, MIR::FValueRef SampleCode0, MIR::FValueRef SampleCode1, MIR::FValueRef SampleCode2, MIR::FValueRef P0, EVirtualTextureUnpackType UnpackType)
{
	switch (UnpackType)
	{
		case EVirtualTextureUnpackType::BaseColorYCoCg:		return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("VirtualTextureUnpackBaseColorYCoCg($0)") }, SampleCode0);
		case EVirtualTextureUnpackType::NormalBC3:			return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("VirtualTextureUnpackNormalBC3($0)") }, SampleCode1);
		case EVirtualTextureUnpackType::NormalBC5:			return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("VirtualTextureUnpackNormalBC5($0)") }, SampleCode1);
		case EVirtualTextureUnpackType::NormalBC3BC3:		return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("VirtualTextureUnpackNormalBC3BC3($0, $1)") }, SampleCode0, SampleCode1);
		case EVirtualTextureUnpackType::NormalBC5BC1:		return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("VirtualTextureUnpackNormalBC5BC1($0, $1)") }, SampleCode1, SampleCode2);
		case EVirtualTextureUnpackType::HeightR16:			return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float1, TEXT("VirtualTextureUnpackHeight($0, $1)") }, SampleCode0, P0);
		case EVirtualTextureUnpackType::DisplacementR16:	return Em.Swizzle(SampleCode0, MIR::EVectorComponent::X);
		case EVirtualTextureUnpackType::NormalBGR565:		return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("VirtualTextureUnpackNormalBGR565($0)") }, SampleCode1);
		case EVirtualTextureUnpackType::BaseColorSRGB:		return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("VirtualTextureUnpackBaseColorSRGB($0)") }, SampleCode0);
		default:											UE_MIR_UNREACHABLE();
	}
}

// Shared by every module, as its attributes never change. A value with nothing behind it stays null rather than taking
// a default, as on the expression's outputs.
const MIR::FAggregate* MaterialTranslation::GetRuntimeVirtualTextureSampleAggregate()
{
	constexpr MIR::EAggregateAttributeFlags Optional = MIR::EAggregateAttributeFlags::Optional;
	static MIR::FAggregateAttribute Attributes[MaterialTranslation::NumRuntimeVirtualTextureSampleValues] =
	{
		{ .Name = TEXT("BaseColor"), .Type = MIR::FType::MakeFloatVector(3), .Flags = Optional },
		{ .Name = TEXT("Specular"), .Type = MIR::FType::MakeFloatScalar(), .Flags = Optional },
		{ .Name = TEXT("Roughness"), .Type = MIR::FType::MakeFloatScalar(), .Flags = Optional },
		{ .Name = TEXT("Normal"), .Type = MIR::FType::MakeFloatVector(3), .Flags = Optional },
		{ .Name = TEXT("WorldHeight"), .Type = MIR::FType::MakeFloatScalar(), .Flags = Optional },
		{ .Name = TEXT("Mask"), .Type = MIR::FType::MakeFloatScalar(), .Flags = Optional },
		{ .Name = TEXT("Displacement"), .Type = MIR::FType::MakeFloatScalar(), .Flags = Optional },
		{ .Name = TEXT("Mask4"), .Type = MIR::FType::MakeFloatVector(4), .Flags = Optional },
	};
	static const MIR::FAggregate Aggregate = MIR::FAggregate::Declare(TEXT("FRuntimeVirtualTextureSample"), Attributes);
	return &Aggregate;
}

MIR::FValueRef MaterialTranslation::EmitRuntimeVirtualTextureSample(FMaterialEmitter& Em, const MaterialTranslation::FRuntimeVirtualTextureSampleParams& Params)
{
	TStaticArray<MIR::FValueRef, MaterialTranslation::NumRuntimeVirtualTextureSampleValues> Values;

	// Without virtual texturing, only the compatibility mode reads the default values, like legacy.
	if (!UseVirtualTexturing(Em.GetShaderPlatform()) && !Em.IsCompatibilityMode())
	{
		return Em.Errorf(TEXT("Virtual texturing not supported on platform '%s'."), *ShaderPlatformToPlatformName(Em.GetShaderPlatform()).ToString());
	}

	const bool bSampled = Params.Texture && UseVirtualTexturing(Em.GetShaderPlatform());
	if (!bSampled)
	{
		for (int32 ValueIndex = 0; ValueIndex < MaterialTranslation::NumRuntimeVirtualTextureSampleValues; ++ValueIndex)
		{
			FRuntimeVirtualTextureUnpackProperties UnpackProperties;
			verify(MaterialExpressionUtils::GetRuntimeVirtualTextureUnpackProperties(Params.MaterialType, ValueIndex, false, UnpackProperties));
			Values[ValueIndex] = EmitFloatArrayToConstant(Em, UnpackProperties.ConstantVector);
		}
		return Em.Aggregate(MaterialTranslation::GetRuntimeVirtualTextureSampleAggregate(), {}, Values);
	}

	const int32 TextureLayerCount = URuntimeVirtualTexture::GetLayerCount(Params.MaterialType);
	check(TextureLayerCount <= RuntimeVirtualTexture::MaxTextureLayers);

	MIR::FValueRef TextureObjects[RuntimeVirtualTexture::MaxTextureLayers];
	for (int32 TextureLayerIndex = 0; TextureLayerIndex < TextureLayerCount; TextureLayerIndex++)
	{
		const int32 PageTableLayerIndex = Params.bSinglePhysicalSpace ? 0 : TextureLayerIndex;
		TextureObjects[TextureLayerIndex] = MaterialTranslation::EmitRuntimeVirtualTextureUniform(Em, Params.Name, Params.Texture, SAMPLERTYPE_VirtualMasks, TextureLayerIndex, PageTableLayerIndex);

		const MIR::FValueRef Checked = Em.Check(TextureObjects[TextureLayerIndex]);
		if (Checked.IsPoison())
		{
			return Checked;
		}
	}

	MIR::FValueRef Uniforms[ERuntimeVirtualTextureShaderUniform_Count];
	for (int32 UniformIndex = 0; UniformIndex < ERuntimeVirtualTextureShaderUniform_Count; ++UniformIndex)
	{
		const UE::Shader::EValueType UniformType = MaterialExpressionUtils::GetRuntimeVirtualTextureUniformType(UniformIndex);
		Uniforms[UniformIndex] = Em.TextureValueUniform(MIR::FType::FromShaderType(UniformType), EMaterialUniformSourceKind::RuntimeVirtualTextureUniform, MaterialTranslation::GetTextureUniformValue(TextureObjects[0]), UniformIndex);
	}

	const MIR::FValueRef WorldToU = Uniforms[ERuntimeVirtualTextureShaderUniform_WorldToUVTransform1];
	const MIR::FValueRef WorldToV = Uniforms[ERuntimeVirtualTextureShaderUniform_WorldToUVTransform2];

	MIR::FValueRef CoordinateValue = Params.Coordinates;
	if (Params.bWorldPosition && CoordinateValue)
	{
		const MIR::FValueRef P = Em.Subtract(CoordinateValue, Uniforms[ERuntimeVirtualTextureShaderUniform_WorldToUVTransform0]);
		CoordinateValue = Em.Vector2(Em.Dot(P, WorldToU), Em.Dot(P, WorldToV));
	}

	MIR::FValueRef MipValue0Value = Params.Mip.Value;
	MIR::FValueRef MipValue1Value;
	if (Params.Mip.Mode == TMVM_Derivative)
	{
		if (Params.bWorldDerivatives)
		{
			MipValue0Value = Em.CastToFloatKind(Em.Vector2(Em.Dot(Params.Mip.Ddx, WorldToU), Em.Dot(Params.Mip.Ddx, WorldToV)));
			MipValue1Value = Em.CastToFloatKind(Em.Vector2(Em.Dot(Params.Mip.Ddy, WorldToU), Em.Dot(Params.Mip.Ddy, WorldToV)));
		}
		else
		{
			MipValue0Value = Em.CastToFloatKind(Params.Mip.Ddx);
			MipValue1Value = Em.CastToFloatKind(Params.Mip.Ddy);
		}
	}

	// Compatibility mode: without coordinates or derivatives, the values the texture holds have none, or carry their error;
	// the others are still their constants.
	const bool bSampleMissing = !CoordinateValue || (Params.Mip.Mode == TMVM_Derivative && (!Params.Mip.Ddx || !Params.Mip.Ddy));
	const MIR::FValueRef SampleError = bSampleMissing ? MIR::FValueRef{} : Em.Check(CoordinateValue, MipValue0Value, MipValue1Value);
	const bool bSampleUnavailable = bSampleMissing || SampleError.IsPoison();

	// Feedback can only be disabled for an explicit mip level.
	const bool bSampleFeedback = Params.bEnableFeedback || Params.Mip.Mode != TMVM_MipLevel;
	constexpr bool bAutomaticMipViewBias = true;
	const MIR::FTextureSampleAttributes SampleAttributes
	{
		.SamplerSourceMode = Params.SamplerSourceMode,
		.SamplerType = SAMPLERTYPE_VirtualMasks,
	};

	MIR::FValueRef SampleCodeValues[RuntimeVirtualTexture::MaxTextureLayers];
	for (int32 TextureLayerIndex = 0; !bSampleUnavailable && TextureLayerIndex < TextureLayerCount; TextureLayerIndex++)
	{
		const MIR::FValueRef TextureObject = TextureObjects[TextureLayerIndex];
		switch (Params.Mip.Mode)
		{
			case TMVM_None:
				SampleCodeValues[TextureLayerIndex] = MaterialTranslation::EmitVirtualTextureSample(Em, TextureObject, CoordinateValue, bAutomaticMipViewBias, SampleAttributes, bSampleFeedback);
				break;

			case TMVM_MipBias:
				SampleCodeValues[TextureLayerIndex] = MaterialTranslation::EmitVirtualTextureSampleBias(Em, TextureObject, CoordinateValue, MipValue0Value, bAutomaticMipViewBias, SampleAttributes, bSampleFeedback);
				break;

			case TMVM_MipLevel:
				SampleCodeValues[TextureLayerIndex] = MaterialTranslation::EmitVirtualTextureSampleLevel(Em, TextureObject, CoordinateValue, MipValue0Value, bAutomaticMipViewBias, SampleAttributes, bSampleFeedback);
				break;

			case TMVM_Derivative:
				SampleCodeValues[TextureLayerIndex] = MaterialTranslation::EmitVirtualTextureSampleGrad(Em, TextureObject, CoordinateValue, MipValue0Value, MipValue1Value, bAutomaticMipViewBias, SampleAttributes, bSampleFeedback);
				break;

			default:
				UE_MIR_UNREACHABLE();
		}
	}

	for (int32 ValueIndex = 0; ValueIndex < MaterialTranslation::NumRuntimeVirtualTextureSampleValues; ++ValueIndex)
	{
		FRuntimeVirtualTextureUnpackProperties UnpackProperties;
		verify(MaterialExpressionUtils::GetRuntimeVirtualTextureUnpackProperties(Params.MaterialType, ValueIndex, true, UnpackProperties));

		if (!UnpackProperties.ConstantVector.IsEmpty())
		{
			// The texture doesn't hold this value.
			Values[ValueIndex] = EmitFloatArrayToConstant(Em, UnpackProperties.ConstantVector);
		}
		else if (bSampleUnavailable)
		{
			Values[ValueIndex] = SampleError.IsPoison() ? SampleError : MIR::FValueRef{};
		}
		else if (UnpackProperties.UnpackType != EVirtualTextureUnpackType::None)
		{
			const MIR::FValueRef P0 = Uniforms[ERuntimeVirtualTextureShaderUniform_WorldHeightUnpack];
			Values[ValueIndex] = EmitVirtualTextureUnpack(Em, SampleCodeValues[0], SampleCodeValues[1], SampleCodeValues[2], P0, UnpackProperties.UnpackType);
		}
		else
		{
			Values[ValueIndex] = Em.Swizzle(SampleCodeValues[UnpackProperties.UnpackTarget], MIR::FSwizzleMask(
				(UnpackProperties.UnpackMask     ) & 1,
				(UnpackProperties.UnpackMask >> 1) & 1,
				(UnpackProperties.UnpackMask >> 2) & 1,
				(UnpackProperties.UnpackMask >> 3) & 1));
		}
	}
	return Em.Aggregate(MaterialTranslation::GetRuntimeVirtualTextureSampleAggregate(), {}, Values);
}

const MIR::FAggregate* MaterialTranslation::GetMaterialCacheSourceAggregate()
{
	static MIR::FAggregateAttribute Attributes[] =
	{
		{ .Name = TEXT("Kind"), .Type = MIR::FType::MakeIntScalar() },
		{ .Name = TEXT("Value"), .Type = MIR::FType::MakeIntScalar() },
	};
	static const MIR::FAggregate Aggregate = MIR::FAggregate::Declare(TEXT("FMaterialCacheSource"), Attributes);
	return &Aggregate;
}

// Constructs the options of a material cache sample left unassigned with the defaults of FMaterialCacheSampleParams.
static MIR::FValueRef ConstructMaterialCacheOption(MIR::FEmitter& Em, const MIR::FAggregate& Aggregate, int32 AttributeIndex)
{
	const MaterialTranslation::FMaterialCacheSampleParams Defaults;
	return AttributeIndex == 0 ? Em.ConstantBool(Defaults.bAnalyticField) : Em.ConstantFloat(Defaults.SurfaceDistanceFallback);
}

const MIR::FAggregate* MaterialTranslation::GetMaterialCacheOptionsAggregate()
{
	static MIR::FAggregateAttribute Attributes[] =
	{
		{ .Name = TEXT("AnalyticField"), .Type = MIR::FType::MakeBoolScalar() },
		{ .Name = TEXT("SurfaceDistanceFallback"), .Type = MIR::FType::MakeFloatScalar() },
	};
	static const MIR::FAggregate Aggregate = MIR::FAggregate::Declare(TEXT("FMaterialCacheOptions"), Attributes, ConstructMaterialCacheOption);
	return &Aggregate;
}

MIR::FValueRef MaterialTranslation::EmitMaterialCacheSource(FMaterialEmitter& Em, MaterialTranslation::EMaterialCacheSource Kind, MIR::FValueRef Value)
{
	const MIR::FValueRef Attributes[] = { Em.ConstantInt(static_cast<int32>(Kind)), Value ? Em.Cast(Value, MIR::FType::MakeIntScalar()) : Em.ConstantInt(0) };
	return Em.Aggregate(MaterialTranslation::GetMaterialCacheSourceAggregate(), {}, Attributes);
}

MIR::FValueRef MaterialTranslation::SetMaterialCacheSampleSource(FMaterialEmitter& Em, MaterialTranslation::FMaterialCacheSampleParams& Params, MIR::FValueRef Source, MIR::FValueRef Options)
{
	if (Source.IsPoison() || Options.IsPoison())
	{
		return Source.IsPoison() ? Source : Options;
	}

	if (Options)
	{
		const bool bIsOptions = Options->Type.AsAggregate() == MaterialTranslation::GetMaterialCacheOptionsAggregate();
		const TOptional<bool> bAnalyticField = bIsOptions ? Em.Subscript(Options, 0)->TryGetConstantBool() : TOptional<bool>{};
		const TOptional<MIR::TFloat> SurfaceDistanceFallback = bIsOptions ? Em.Subscript(Options, 1)->TryGetConstantFloat() : TOptional<MIR::TFloat>{};
		if (!bAnalyticField || !SurfaceDistanceFallback)
		{
			return Em.Error(TEXT("The options of a material cache sample are a constant FMaterialCacheOptions."));
		}
		Params.bAnalyticField = *bAnalyticField;
		Params.SurfaceDistanceFallback = *SurfaceDistanceFallback;
	}

	// The shaded primitive, or a field.
	if (!Source || MaterialTranslation::IsMaterialCacheFieldType(Source->Type))
	{
		Params.Source = Source;
		return {};
	}

	const TOptional<MIR::TInteger> Kind = Source->Type.AsAggregate() == MaterialTranslation::GetMaterialCacheSourceAggregate() ? Em.Subscript(Source, 0)->TryGetConstantInteger() : TOptional<MIR::TInteger>{};
	if (!Kind)
	{
		return Em.Error(TEXT("The source of a material cache sample must be a field or a constant FMaterialCacheSource."));
	}
	switch (static_cast<MaterialTranslation::EMaterialCacheSource>(*Kind))
	{
		case MaterialTranslation::EMaterialCacheSource::Primitive:
			Params.Primitive = Em.Subscript(Source, 1);
			return {};

		case MaterialTranslation::EMaterialCacheSource::TagOffset:
			Params.Source = Em.Subscript(Source, 1);
			return {};

		case MaterialTranslation::EMaterialCacheSource::GlobalField:
			if (!Params.bPosition)
			{
				return Em.Error(TEXT("The global field grid resolves a field from a position: the material cache sample needs a position."));
			}
			Params.bGlobalField = true;
			return {};
	}
	return Em.Error(TEXT("Unknown material cache source."));
}

// The struct of the values a material cache sample reads, one attribute per value, named like the tag's attribute.
// Declared once per distinct attribute list, as samples of the same tag may read different attributes.
static const MIR::FAggregate* GetMaterialCacheSampleAggregate(FMaterialEmitter& Em, const MaterialTranslation::FMaterialCacheSampleParams& Params, TConstArrayView<MIR::FValueRef> Values)
{
	auto GetAttributeName = [&Params](int32 Index)
	{
		return Params.Attributes.IsValidIndex(Index) ? Params.Attributes[Index].Name : FName(TEXT("GeometricNormal"));
	};

	struct FSampleAggregates
	{
		TArray<const MIR::FAggregate*> Declared;
	};
	TArray<const MIR::FAggregate*>& Declared = Em.ModuleUserData().GetOrSetNew<FSampleAggregates>().Declared;
	for (const MIR::FAggregate* Aggregate : Declared)
	{
		if (Aggregate->Attributes.Num() != Values.Num())
		{
			continue;
		}
		bool bSame = true;
		for (int32 Index = 0; bSame && Index < Values.Num(); ++Index)
		{
			bSame = Aggregate->Attributes[Index].Name == GetAttributeName(Index) && Aggregate->Attributes[Index].Type == Values[Index]->Type;
		}
		if (bSame)
		{
			return Aggregate;
		}
	}

	TArrayView<MIR::FAggregateAttribute> Attributes = Em.ModuleUserData().NewArray<MIR::FAggregateAttribute>(Values.Num());
	for (int32 Index = 0; Index < Values.Num(); ++Index)
	{
		Attributes[Index] = { .Name = GetAttributeName(Index), .Type = Values[Index]->Type, .Flags = MIR::EAggregateAttributeFlags::Optional };
	}
	const FName AggregateName(*FString::Printf(TEXT("FMaterialCacheSample_%d"), Declared.Num()));
	return Declared.Add_GetRef(Em.ModuleUserData().New<MIR::FAggregate>(MIR::FAggregate::Declare(AggregateName, Attributes)));
}

MIR::FValueRef MaterialTranslation::EmitMaterialCacheSample(FMaterialEmitter& Em, const MaterialTranslation::FMaterialCacheSampleParams& Params)
{
	// A value is only null when an input of the sample has none (e.g. a missing derivative): the sample has none either.
	const TArray<MIR::FValueRef> Values = EmitMaterialCacheSampleValues(Em, Params);
	for (const MIR::FValueRef& Value : Values)
	{
		if (Value.IsNullOrPoison())
		{
			return Value;
		}
	}

	// The geometric normal follows the attributes under its own name, which reads by name must tell apart.
	if (Values.Num() > Params.Attributes.Num() && Params.Attributes.ContainsByPredicate([](const FMaterialCacheAttributeDecl& Attribute) { return Attribute.Name == TEXT("GeometricNormal"); }))
	{
		return Em.Error(TEXT("A material cache tag attribute named 'GeometricNormal' conflicts with the geometric normal of the sample."));
	}
	return Em.Aggregate(GetMaterialCacheSampleAggregate(Em, Params, Values), {}, Values);
}


#endif // WITH_EDITOR
