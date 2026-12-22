// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/MaterialUniforms.h"

#if WITH_EDITOR

#include "Engine/TextureCollection.h"
#include "MaterialShared.h"
#include "Materials/MaterialInterface.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "MIR/MIRExtern.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRValues.h"

FMaterialUniformTableData::FMaterialUniformTableData(FMaterialModuleData& InModuleData, FMaterialUniformTable& InUniformTable)
	: ModuleData(InModuleData)
	, UniformTable(InUniformTable)
{
}

FMaterialUniformTableData::FMaterialUniformTableData(FMaterialModuleData& InModuleData)
	: ModuleData(InModuleData)
	, OwnedUniformTable(MakeUnique<FMaterialUniformTable>())
	, UniformTable(*OwnedUniformTable)
{
}

FMaterialUniformTableData::~FMaterialUniformTableData() = default;

int32 FMaterialUniformTableData::FindTextureIndex(UObject* InTexture) const
{
	if (OwnedReferencedTextures)
	{
		return OwnedReferencedTextures->Textures.Find(InTexture);
	}
	return ModuleData.MaterialInterface->GetDefaultTextureIdx(InTexture);
}

int32 FMaterialUniformTableData::FindTextureCollectionIndex(UTextureCollection* InTextureCollection) const
{
	if (OwnedReferencedTextures)
	{
		return OwnedReferencedTextures->TextureCollections.Find(InTextureCollection);
	}
	return ModuleData.MaterialInterface->GetReferencedTextureCollections().Find(InTextureCollection);
}

int32 FMaterialUniformTableData::ResolveTextureIndex(UObject* InTexture)
{
	if (OwnedReferencedTextures)
	{
		return OwnedReferencedTextures->FindOrAddTexture(InTexture);
	}
	return FindTextureIndex(InTexture);
}

int32 FMaterialUniformTableData::ResolveTextureCollectionIndex(UTextureCollection* InTextureCollection)
{
	if (OwnedReferencedTextures)
	{
		return OwnedReferencedTextures->FindOrAddTextureCollection(InTextureCollection);
	}
	return FindTextureCollectionIndex(InTextureCollection);
}

void FMaterialUniformTableData::AppendPreshaderSlotHLSL(FString& OutHLSL, MIR::EStage InStage, EMaterialPreshaderRegion InRegion, uint32 InSlotIndex) const
{
	OutHLSL += MaterialTranslation::GetMaterialUBName(InStage);
	switch (InRegion)
	{
	case EMaterialPreshaderRegion::HalfHead:
		OutHLSL += TEXTVIEW(".PreshaderHalfHead[");
		break;
	case EMaterialPreshaderRegion::HalfTail:
		OutHLSL += TEXTVIEW(".PreshaderHalfTail[");
		break;
	default:
		OutHLSL += TEXTVIEW(".PreshaderBuffer[");
		break;
	}
	OutHLSL.AppendInt(static_cast<int32>(InSlotIndex));
	OutHLSL += TEXTVIEW("]");
}

void FMaterialUniformTableData::AppendTextureHLSL(FString& OutHLSL, MIR::EStage InStage, FStringView InTypeName, int32 InUniformIndex) const
{
	OutHLSL += MaterialTranslation::GetMaterialUBName(InStage);
	OutHLSL += TEXTVIEW(".");
	OutHLSL += InTypeName;
	OutHLSL += TEXTVIEW("_");
	OutHLSL.AppendInt(InUniformIndex);
}

void FMaterialUniformTableData::AppendTextureSamplerHLSL(FString& OutHLSL, MIR::EStage InStage, FStringView InTypeName, int32 InUniformIndex) const
{
	AppendTextureHLSL(OutHLSL, InStage, InTypeName, InUniformIndex);
	OutHLSL += TEXTVIEW("Sampler");
}

void FMaterialUniformTableData::AppendTextureCollectionHLSL(FString& OutHLSL, MIR::EStage InStage, int32 InUniformIndex) const
{
	OutHLSL += MaterialTranslation::GetMaterialUBName(InStage);
	OutHLSL += TEXTVIEW(".TextureCollection_");
	OutHLSL.AppendInt(InUniformIndex);
}

void FMaterialUniformTableData::AppendResourceHLSL(FString& OutHLSL, MIR::EStage InStage, EMaterialTableResource InResource, int32 InIndex) const
{
	OutHLSL += MaterialTranslation::GetMaterialUBName(InStage);
	switch (InResource)
	{
	case EMaterialTableResource::VirtualTexturePhysical:
		OutHLSL += TEXTVIEW(".VirtualTexturePhysical_");
		OutHLSL.AppendInt(InIndex);
		break;
	case EMaterialTableResource::VirtualTexturePhysicalSampler:
		OutHLSL += TEXTVIEW(".VirtualTexturePhysical_");
		OutHLSL.AppendInt(InIndex);
		OutHLSL += TEXTVIEW("Sampler");
		break;
	case EMaterialTableResource::VirtualTexturePageTable0:
		OutHLSL += TEXTVIEW(".VirtualTexturePageTable0_");
		OutHLSL.AppendInt(InIndex);
		break;
	case EMaterialTableResource::VirtualTexturePageTable1:
		OutHLSL += TEXTVIEW(".VirtualTexturePageTable1_");
		OutHLSL.AppendInt(InIndex);
		break;
	case EMaterialTableResource::VirtualTexturePageTableIndirection:
		OutHLSL += TEXTVIEW(".VirtualTexturePageTableIndirection_");
		OutHLSL.AppendInt(InIndex);
		break;
	case EMaterialTableResource::VirtualTextureCollection:
		OutHLSL += TEXTVIEW(".TextureCollection_");
		OutHLSL.AppendInt(InIndex);
		break;
	case EMaterialTableResource::VirtualTextureCollectionPageTable:
		OutHLSL += TEXTVIEW(".TextureCollectionPageTable_");
		OutHLSL.AppendInt(InIndex);
		break;
	case EMaterialTableResource::VirtualTextureCollectionPhysical:
		OutHLSL += TEXTVIEW(".TextureCollectionPhysical_");
		OutHLSL.AppendInt(InIndex);
		break;
	case EMaterialTableResource::VirtualTextureCollectionSampler:
		OutHLSL += TEXTVIEW(".TextureCollectionSampler_");
		OutHLSL.AppendInt(InIndex);
		break;
	case EMaterialTableResource::SparseVolumeTexturePageTable:
		OutHLSL += TEXTVIEW(".SparseVolumeTexturePageTable_");
		OutHLSL.AppendInt(InIndex);
		break;
	case EMaterialTableResource::SparseVolumeTexturePhysicalA:
		OutHLSL += TEXTVIEW(".SparseVolumeTexturePhysicalA_");
		OutHLSL.AppendInt(InIndex);
		break;
	case EMaterialTableResource::SparseVolumeTexturePhysicalB:
		OutHLSL += TEXTVIEW(".SparseVolumeTexturePhysicalB_");
		OutHLSL.AppendInt(InIndex);
		break;
	case EMaterialTableResource::SparseVolumeTexturePhysicalSampler:
		OutHLSL += TEXTVIEW(".SparseVolumeTexturePhysical_");
		OutHLSL.AppendInt(InIndex);
		OutHLSL += TEXTVIEW("Sampler");
		break;
	default:
		checkNoEntry();
		break;
	}
}

FMaterialTableResourceRead FMaterialUniformTableData::Resource(const EMaterialTableResource InResource, const int32 InIndex) const
{
	return { *this, InResource, InIndex };
}

MIR::FExternPrinterHLSL& operator<<(MIR::FExternPrinterHLSL& Printer, FMaterialTableResourceRead const& InRead)
{
	InRead.TableData.AppendResourceHLSL(Printer.Buffer, Printer.Stage, InRead.Resource, InRead.Index);
	return Printer;
}

namespace MaterialTranslation
{

FMaterialUniformTableData& GetMaterialUniformTableData(MIR::FExternAnalysisContext& InContext)
{
	return FMaterialModuleData::Get(*InContext.Module).GetUniformTableData(InContext.GetUniformTable());
}

FMaterialUniformTableData const& GetMaterialUniformTableData(MIR::FExternPrinterHLSL const& InPrinter)
{
	return FMaterialModuleData::Get(*InPrinter.Module).GetUniformTableData(InPrinter.UniformTable);
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
