// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPaintVertexColorPropagation.h"

#include "ComponentReregisterContext.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "MeshPaintStrokeUtils.h"
#include "Rendering/ColorVertexBuffer.h"
#include "StaticMeshComponentLODInfo.h"
#include "StaticMeshDerivedData.h"
#include "StaticMeshResources.h"

namespace UE::MeshPaintingCore
{
	namespace VertexColorPropagationPrivate
	{
		static int32 AddressTexel(const int32 InIndex, const int32 InSize, const TextureAddress InAddress)
		{
			switch (InAddress)
			{
			case TA_Wrap:
				return ((InIndex % InSize) + InSize) % InSize;
			case TA_Mirror:
			{
				const int32 Period = 2 * InSize;
				const int32 InPeriod = ((InIndex % Period) + Period) % Period;
				return InPeriod < InSize ? InPeriod : Period - 1 - InPeriod;
			}
			case TA_Clamp:
			default:
				return FMath::Clamp(InIndex, 0, InSize - 1);
			}
		}
	}

	FLinearColor SampleImageBilinear(FImageView const& InImage, FVector2f const& InUV, const TextureAddress InAddressX, const TextureAddress InAddressY)
	{
		using namespace VertexColorPropagationPrivate;
		check(InImage.Format == ERawImageFormat::RGBA32F);
		if (InImage.SizeX <= 0 || InImage.SizeY <= 0)
		{
			return FLinearColor::Transparent;
		}

		const float X = InUV.X * (float)InImage.SizeX - 0.5f;
		const float Y = InUV.Y * (float)InImage.SizeY - 0.5f;
		const int32 X0 = FMath::FloorToInt32(X);
		const int32 Y0 = FMath::FloorToInt32(Y);
		const float FractionX = X - (float)X0;
		const float FractionY = Y - (float)Y0;

		TArrayView64<const FLinearColor> Pixels = InImage.AsRGBA32F();
		const auto Fetch = [&InImage, &Pixels, InAddressX, InAddressY](const int32 InX, const int32 InY)
		{
			const int64 TexelX = AddressTexel(InX, InImage.SizeX, InAddressX);
			const int64 TexelY = AddressTexel(InY, InImage.SizeY, InAddressY);
			return Pixels[TexelY * InImage.SizeX + TexelX];
		};
		const FLinearColor Top = FMath::Lerp(Fetch(X0, Y0), Fetch(X0 + 1, Y0), FractionX);
		const FLinearColor Bottom = FMath::Lerp(Fetch(X0, Y0 + 1), Fetch(X0 + 1, Y0 + 1), FractionX);
		return FMath::Lerp(Top, Bottom, FractionY);
	}

	bool PropagateMeshPaintTextureToVertexColors(UStaticMeshComponent& InOutComponent)
	{
		UStaticMesh* Mesh = InOutComponent.GetStaticMesh();
		if (Mesh == nullptr || Mesh->GetRenderData() == nullptr || Mesh->GetRenderData()->LODResources.IsEmpty())
		{
			return false;
		}
		UTexture2D* Texture = Cast<UTexture2D>(InOutComponent.GetMeshPaintTexture());
		FImage Source;
		ERawImageFormat::Type SourceFormat = ERawImageFormat::Invalid;
		EGammaSpace SourceGammaSpace = EGammaSpace::Linear;
		if (Texture == nullptr || !Private::DecodeTextureSource(Texture, Source, SourceFormat, SourceGammaSpace))
		{
			return false;
		}

		// One re-register for every LOD, the scene proxy is rebuilt once with all the new colors.
		FComponentReregisterContext ReregisterContext(&InOutComponent);
		// Modify records nothing for an object that isn't transactional, as the static mesh paint adapter does.
		InOutComponent.SetFlags(RF_Transactional);
		InOutComponent.Modify();

		FStaticMeshLODResourcesArray const& LODResources = Mesh->GetRenderData()->LODResources;
		const int32 UVIndex = InOutComponent.GetMeshPaintTextureCoordinateIndex();
		if (InOutComponent.LODData.Num() < LODResources.Num())
		{
			InOutComponent.SetLODDataCount(LODResources.Num(), InOutComponent.LODData.Num());
		}

		for (int32 LODIndex = 0; LODIndex < LODResources.Num(); ++LODIndex)
		{
			FStaticMeshLODResources const& LODModel = LODResources[LODIndex];
			const uint32 NumVertices = LODModel.GetNumVertices();
			const uint32 NumUVs = LODModel.VertexBuffers.StaticMeshVertexBuffer.GetNumTexCoords();
			// A LOD without vertices has nothing to color, one without UVs can't be sampled. It keeps what it had.
			if (NumVertices == 0 || NumUVs == 0)
			{
				continue;
			}
			FStaticMeshComponentLODInfo& LODInfo = InOutComponent.LODData[LODIndex];
			if (LODInfo.OverrideVertexColors != nullptr)
			{
				LODInfo.ReleaseOverrideVertexColorsAndBlock();
			}

			LODInfo.OverrideVertexColors = new FColorVertexBuffer;
			// Every vertex is overwritten below, white only stands for a mesh without colors, as in the legacy import.
			LODInfo.OverrideVertexColors->InitFromSingleColor(FColor::White, NumVertices);

			const uint32 LODUVIndex = FMath::Min((uint32)FMath::Max(UVIndex, 0), NumUVs - 1);
			for (uint32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
			{
				const FVector2f UV = LODModel.VertexBuffers.StaticMeshVertexBuffer.GetVertexUV(VertexIndex, LODUVIndex);
				// Vertex colors are read as linear, so they hold the value the material reads from the texture.
				LODInfo.OverrideVertexColors->VertexColor(VertexIndex) = SampleImageBilinear(Source, UV, Texture->AddressX, Texture->AddressY).ToFColor(false);
			}
			BeginInitResource(LODInfo.OverrideVertexColors);
		}

		InOutComponent.bCustomOverrideVertexColorPerLOD = LODResources.Num() > 1;
		for (FStaticMeshComponentLODInfo& LODInfo : InOutComponent.LODData)
		{
			LODInfo.PaintedVertices.Empty();
		}
		InOutComponent.CachePaintedDataIfNecessary();
#if WITH_EDITOR
		// A stale key makes PostLoad remap the colors by position, as in the other paint paths.
		InOutComponent.StaticMeshDerivedDataKey = Mesh->GetPartial<FStaticMeshDerivedData>().GetRenderDataDerivedDataKey();
#endif
		return true;
	}
}
