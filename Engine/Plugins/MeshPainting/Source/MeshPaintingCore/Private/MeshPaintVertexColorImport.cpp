// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPaintVertexColorImport.h"

#include "ComponentRecreateRenderStateContext.h"
#include "ComponentReregisterContext.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "Factories/FbxSkeletalMeshImportData.h"
#include "InterchangeAssetImportData.h"
#include "InterchangeGenericAssetsPipeline.h"
#include "InterchangeGenericAssetsPipelineSharedSettings.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkeletalMeshEngineData.h"
#include "SkinnedMeshComponentScopes.h"
#include "StaticMeshComponentLODInfo.h"
#include "StaticMeshResources.h"

#if WITH_EDITORONLY_DATA
#include "RenderCooker/TextureBuildData.h"
#endif

namespace UE::MeshPaintingCore
{
	void ImportVertexColorsToStaticMesh(UStaticMesh& InOutMesh, FMeshPaintVertexColorImportParams const& InParams, UTexture2D& InTexture)
	{
		// Extract color data from texture
		// todo: better to use GetMipImage rather than GetMipData
		TArray64<uint8> SrcMipData;
		verify( InTexture.GetPartial<FTextureBuildData>().Source.GetMipData(SrcMipData, 0) );
		const uint8* MipData = SrcMipData.GetData();

		FStaticMeshComponentRecreateRenderStateContext RecreateRenderStateContext(&InOutMesh);
		const int32 ImportLOD = InParams.LODIndex;
		FStaticMeshLODResources& LODModel = InOutMesh.GetRenderData()->LODResources[ImportLOD];

		// Dirty the mesh
		InOutMesh.Modify();

		// Release the static mesh's resources.
		InOutMesh.ReleaseResources();

		// Flush the resource release commands to the rendering thread to ensure that the build doesn't occur while a resource is still
		// allocated, and potentially accessing the UStaticMesh.
		InOutMesh.ReleaseResourcesFence.Wait();

		if (LODModel.VertexBuffers.ColorVertexBuffer.GetNumVertices() == 0)
		{
			// Mesh doesn't have a color vertex buffer yet!  We'll create one now.
			LODModel.VertexBuffers.ColorVertexBuffer.InitFromSingleColor(FColor::White, LODModel.GetNumVertices());

			// @todo MeshPaint: Make sure this is the best place to do this
			BeginInitResource(&LODModel.VertexBuffers.ColorVertexBuffer);
		}

		const int32 UVIndex = InParams.UVIndex;
		const FColor ColorMask = InParams.CreateColorMask();
		for (uint32 VertexIndex = 0; VertexIndex < LODModel.VertexBuffers.StaticMeshVertexBuffer.GetNumVertices(); ++VertexIndex)
		{
			const FVector2D UV = FVector2D(LODModel.VertexBuffers.StaticMeshVertexBuffer.GetVertexUV(VertexIndex, UVIndex));
			LODModel.VertexBuffers.ColorVertexBuffer.VertexColor(VertexIndex) = PickVertexColorFromTextureData(MipData, UV, InTexture, ColorMask);
		}

		InOutMesh.InitResources();
	}

	void ImportVertexColorsToStaticMeshComponent(UStaticMeshComponent& InOutComponent, FMeshPaintVertexColorImportParams const& InParams, UTexture2D& InTexture)
	{
		const UStaticMesh* Mesh = InOutComponent.GetStaticMesh();
		if (Mesh == nullptr)
		{
			return;
		}

		// Extract color data from texture
		// todo: better to use GetMipImage rather than GetMipData
		TArray64<uint8> SrcMipData;
		verify( InTexture.GetPartial<FTextureBuildData>().Source.GetMipData(SrcMipData, 0) );
		const uint8* MipData = SrcMipData.GetData();

		FComponentReregisterContext ComponentReregisterContext(&InOutComponent);
		InOutComponent.Modify();

		const int32 ImportLOD = InParams.LODIndex;
		const FStaticMeshLODResources& LODModel = Mesh->GetRenderData()->LODResources[ImportLOD];

		if (!InOutComponent.LODData.IsValidIndex(ImportLOD))
		{
			InOutComponent.SetLODDataCount(ImportLOD + 1, InOutComponent.LODData.Num());
		}

		FStaticMeshComponentLODInfo& InstanceMeshLODInfo = InOutComponent.LODData[ImportLOD];

		if (InstanceMeshLODInfo.OverrideVertexColors)
		{
			InstanceMeshLODInfo.ReleaseOverrideVertexColorsAndBlock();
		}

		// Setup the instance vertex color array
		InstanceMeshLODInfo.OverrideVertexColors = new FColorVertexBuffer;

		if ((int32)LODModel.VertexBuffers.ColorVertexBuffer.GetNumVertices() == LODModel.GetNumVertices())
		{
			// copy mesh vertex colors to the instance ones
			InstanceMeshLODInfo.OverrideVertexColors->InitFromColorArray(&LODModel.VertexBuffers.ColorVertexBuffer.VertexColor(0), LODModel.GetNumVertices());
		}
		else
		{
			// Original mesh didn't have any colors, so just use a default color
			InstanceMeshLODInfo.OverrideVertexColors->InitFromSingleColor(FColor::White, LODModel.GetNumVertices());
		}

		if (ImportLOD > 0)
		{
			InOutComponent.bCustomOverrideVertexColorPerLOD = true;
		}

		const int32 UVIndex = InParams.UVIndex;
		const FColor ColorMask = InParams.CreateColorMask();
		for (uint32 VertexIndex = 0; VertexIndex < LODModel.VertexBuffers.StaticMeshVertexBuffer.GetNumVertices(); ++VertexIndex)
		{
			const FVector2D UV = FVector2D(LODModel.VertexBuffers.StaticMeshVertexBuffer.GetVertexUV(VertexIndex, UVIndex));
			InstanceMeshLODInfo.OverrideVertexColors->VertexColor(VertexIndex) = PickVertexColorFromTextureData(MipData, UV, InTexture, ColorMask);
		}

		//Update the cache painted vertices
		InstanceMeshLODInfo.PaintedVertices.Empty();
		InOutComponent.CachePaintedDataIfNecessary();

		BeginInitResource(InstanceMeshLODInfo.OverrideVertexColors);
	}

	void ImportVertexColorsToSkeletalMesh(USkeletalMesh& InOutMesh, FMeshPaintVertexColorImportParams const& InParams, UTexture2D& InTexture)
	{
		USkeletalMesh* SkeletalMesh = &InOutMesh;

		// Extract color data from texture
		// todo: better to use GetMipImage rather than GetMipData
		TArray64<uint8> SrcMipData;
		verify( InTexture.GetPartial<FTextureBuildData>().Source.GetMipData(SrcMipData, 0) );
		const uint8* MipData = SrcMipData.GetData();

		TUniquePtr< FSkinnedMeshComponentRecreateRenderStateContext > RecreateRenderStateContext;
		FSkeletalMeshRenderData* Resource = SkeletalMesh->GetResourceForRendering();
		const int32 ImportLOD = InParams.LODIndex;
		const int32 UVIndex = InParams.UVIndex;
		const FColor ColorMask = InParams.CreateColorMask();
		if (Resource && Resource->LODRenderData.IsValidIndex(ImportLOD))
		{
			RecreateRenderStateContext = MakeUnique<FSkinnedMeshComponentRecreateRenderStateContext>(SkeletalMesh);
			SkeletalMesh->Modify();
			SkeletalMesh->ReleaseResources();
			SkeletalMesh->ReleaseResourcesFence.Wait();

			FSkeletalMeshLODRenderData& LODData = Resource->LODRenderData[ImportLOD];

			if (LODData.StaticVertexBuffers.ColorVertexBuffer.GetNumVertices() == 0)
			{
				LODData.StaticVertexBuffers.ColorVertexBuffer.InitFromSingleColor(FColor::White, LODData.GetNumVertices());
				BeginInitResource(&LODData.StaticVertexBuffers.ColorVertexBuffer);
			}

			for (uint32 VertexIndex = 0; VertexIndex < LODData.GetNumVertices(); ++VertexIndex)
			{
				const FVector2D UV = FVector2D(LODData.StaticVertexBuffers.StaticMeshVertexBuffer.GetVertexUV(VertexIndex, UVIndex));
				LODData.StaticVertexBuffers.ColorVertexBuffer.VertexColor(VertexIndex) = PickVertexColorFromTextureData(MipData, UV, InTexture, ColorMask);
			}

			SkeletalMesh->InitResources();
		}

		checkf(SkeletalMesh->GetImportedModel()->LODModels.IsValidIndex(ImportLOD), TEXT("Invalid Imported Model index for vertex painting"));
		FSkeletalMeshLODModel& LODModel = SkeletalMesh->GetImportedModel()->LODModels[ImportLOD];
		const uint32 NumVertices = LODModel.NumVertices;
		for (uint32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
		{
			int32 SectionIndex = INDEX_NONE;
			int32 SectionVertexIndex = INDEX_NONE;
			LODModel.GetSectionFromVertexIndex(VertexIndex, SectionIndex, SectionVertexIndex);

			const FVector2D UV = FVector2D(LODModel.Sections[SectionIndex].SoftVertices[SectionVertexIndex].UVs[UVIndex]);
			LODModel.Sections[SectionIndex].SoftVertices[SectionVertexIndex].Color = PickVertexColorFromTextureData(MipData, UV, InTexture, ColorMask);
		}

		//Make sure we change the import data so the re-import do not replace the new data
		FSkeletalMeshEngineData& MeshEngineData = SkeletalMesh->GetPartial<FSkeletalMeshEngineData>();
		if (MeshEngineData.GetAssetImportData() == nullptr)
		{
			return;
		}

		UFbxSkeletalMeshImportData* ImportData = Cast<UFbxSkeletalMeshImportData>(MeshEngineData.GetAssetImportData());
		if (ImportData && ImportData->VertexColorImportOption != EVertexColorImportOption::Ignore)
		{
			ImportData->SetFlags(RF_Transactional);
			ImportData->Modify();
			ImportData->VertexColorImportOption = EVertexColorImportOption::Ignore;
		}

		UInterchangeAssetImportData* InterchangeAssetImportData = Cast<UInterchangeAssetImportData>(MeshEngineData.GetAssetImportData());
		if (InterchangeAssetImportData == nullptr)
		{
			return;
		}

		TArray<UObject*> Pipelines = InterchangeAssetImportData->GetPipelines();
		for (UObject* PipelineBase : Pipelines)
		{
			UInterchangeGenericAssetsPipeline* GenericAssetPipeline = Cast<UInterchangeGenericAssetsPipeline>(PipelineBase);
			if (GenericAssetPipeline && GenericAssetPipeline->CommonMeshesProperties && GenericAssetPipeline->CommonMeshesProperties->VertexColorImportOption != EInterchangeVertexColorImportOption::IVCIO_Ignore)
			{
				GenericAssetPipeline->SetFlags(RF_Transactional);
				GenericAssetPipeline->Modify();
				GenericAssetPipeline->CommonMeshesProperties->VertexColorImportOption = EInterchangeVertexColorImportOption::IVCIO_Ignore;
			}
		}
	}

	void ImportVertexColorsFromMeshPaintTexture(UMeshComponent& InOutComponent)
	{
		UTexture2D* Texture = Cast<UTexture2D>(InOutComponent.GetMeshPaintTexture());
		UStaticMeshComponent* StaticMeshComponent = Cast<UStaticMeshComponent>(&InOutComponent);
		if (Texture == nullptr || StaticMeshComponent == nullptr)
		{
			return;
		}

#if WITH_EDITOR
		// We may need to wait for the texture to compile before importing.
		// This is most likely to happen when we are immediately propagating texture color painting to vertex colors.
		Texture->BlockOnAnyAsyncBuild();
#endif

		FMeshPaintVertexColorImportParams Params;
		Params.UVIndex = InOutComponent.GetMeshPaintTextureCoordinateIndex();
		ImportVertexColorsToStaticMeshComponent(*StaticMeshComponent, Params, *Texture);
	}

	FColor PickVertexColorFromTextureData(uint8 const* InMipData, FVector2D const& InUV, UTexture2D const& InTexture, const FColor InColorMask)
	{
		checkf(InMipData, TEXT("Invalid texture MIP data"));
		FColor VertexColor = FColor::Black;

		if ((InUV.X >= 0.0f) && (InUV.X < 1.0f) && (InUV.Y >= 0.0f) && (InUV.Y < 1.0f))
		{
			const int32 X = InTexture.GetSizeX() * InUV.X;
			const int32 Y = InTexture.GetSizeY() * InUV.Y;

			const int32 Index = ((Y * InTexture.GetSizeX()) + X) * 4;
			VertexColor.B = InMipData[Index + 0];
			VertexColor.G = InMipData[Index + 1];
			VertexColor.R = InMipData[Index + 2];
			VertexColor.A = InMipData[Index + 3];

			VertexColor.DWColor() &= InColorMask.DWColor();
		}

		// Vertex color is linear
		if (InTexture.SRGB)
		{
			VertexColor = FLinearColor(VertexColor).ToFColor(false);
		}

		return VertexColor;
	}
}
