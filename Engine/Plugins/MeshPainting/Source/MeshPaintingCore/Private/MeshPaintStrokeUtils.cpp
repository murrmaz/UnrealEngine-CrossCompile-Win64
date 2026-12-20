// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPaintStrokeUtils.h"

#include "Components/MeshComponent.h"
#include "Editor.h"
#include "Engine/Texture.h"
#include "IMeshPaintComponentAdapter.h"
#include "MeshPaintComponentAdapterFactory.h"

#if WITH_EDITORONLY_DATA
#include "RenderCooker/TextureBuildData.h"
#endif

DEFINE_LOG_CATEGORY(LogMeshPaintCore);

namespace UE::MeshPaintingCore::Private
{
	FNestableTransaction::FNestableTransaction(FText const& InDescription)
		: bOutermost(GEditor == nullptr || !GEditor->IsTransactionActive())
		, Transaction(InDescription)
	{
	}

	void FNestableTransaction::Cancel()
	{
		if (bOutermost)
		{
			Transaction.Cancel();
		}
	}

	TSharedPtr<IMeshPaintComponentAdapter> FAdapterCache::FindOrCreate(UMeshComponent* InComponent, const int32 InLODIndex)
	{
		const TPair<TObjectKey<UMeshComponent>, int32> Key(InComponent, InLODIndex);
		if (TSharedPtr<IMeshPaintComponentAdapter> const* Found = Adapters.Find(Key))
		{
			return *Found;
		}

		TSharedPtr<IMeshPaintComponentAdapter> Adapter = UE::MeshPaintingCore::CreateAdapterForMesh(InComponent, InLODIndex);
		if (Adapter.IsValid() && !Adapter->IsValid())
		{
			Adapter.Reset();
		}

		// Failures are cached too, so unpaintable components are only tested once.
		Adapters.Add(Key, Adapter);
		return Adapter;
	}

	void FAdapterCache::Reset()
	{
		Adapters.Reset();
	}

	bool IsMirrored(FMatrix const& InComponentToWorld)
	{
		return InComponentToWorld.Determinant() < 0.0;
	}

	FVector GetFrontFaceNormal(FVector const& InV0, FVector const& InV1, FVector const& InV2, const bool bInMirrored)
	{
		// The paint adapters treat a triangle as front facing when the viewer is on the side of (V2 - V0) x (V1 - V0).
		// A mirrored component to world transform flips the winding of the transformed vertices.
		const FVector Normal = FVector::CrossProduct(InV2 - InV0, InV1 - InV0);
		return bInMirrored ? -Normal : Normal;
	}

	bool DoesComponentOverlapSphere(UMeshComponent const* InComponent, FVector const& InCenter, const double InRadius)
	{
		return InComponent->Bounds.GetBox().ComputeSquaredDistanceToPoint(InCenter) <= FMath::Square(InRadius);
	}

	TArray<uint32> FindTrianglesInSphere(IMeshPaintComponentAdapter const& InAdapter, FMatrix const& InComponentToWorld, FVector const& InCenter, const double InRadius)
	{
		const FVector ComponentSpaceCenter = InComponentToWorld.InverseTransformPosition(InCenter);
		// Converted so the component space sphere covers at least the world space one under non uniform scale.
		const double ComponentSpaceRadius = InRadius / FMath::Max(InComponentToWorld.GetMinimumAxisScale(), UE_DOUBLE_KINDA_SMALL_NUMBER);
		TArray<uint32> Triangles;
		InAdapter.FindTrianglesInSphere(ComponentSpaceCenter, ComponentSpaceRadius, Triangles);
		return Triangles;
	}

	bool DecodeTextureSource(UTexture* InTexture, FImage& OutImage, ERawImageFormat::Type& OutSourceFormat, EGammaSpace& OutSourceGammaSpace)
	{
		if (InTexture == nullptr || !InTexture->GetPartial<FTextureBuildData>().Source.IsValid())
		{
			return false;
		}
		if (InTexture->GetPartial<FTextureBuildData>().Source.GetNumBlocks() != 1 || InTexture->GetPartial<FTextureBuildData>().Source.GetNumLayers() != 1 || InTexture->GetPartial<FTextureBuildData>().Source.GetNumSlices() != 1)
		{
			return false;
		}

		FImage SourceImage;
		if (!InTexture->GetPartial<FTextureBuildData>().Source.GetMipImage(SourceImage, 0))
		{
			return false;
		}

		OutSourceFormat = SourceImage.Format;
		OutSourceGammaSpace = SourceImage.GammaSpace;
		SourceImage.CopyTo(OutImage, ERawImageFormat::RGBA32F, EGammaSpace::Linear);
		return true;
	}

	FClosestSurfacePoint FindClosestSurfacePoint(TConstArrayView<FSurface> InSurfaces, FVector const& InLocation, const double InMaxDistance)
	{
		FClosestSurfacePoint Closest;
		double BestSquaredDistance = FMath::Square(InMaxDistance);
		FVector BestWorld[3];

		for (int32 SurfaceIndex = 0; SurfaceIndex < InSurfaces.Num(); ++SurfaceIndex)
		{
			FSurface const& Surface = InSurfaces[SurfaceIndex];
			if (Surface.Component == nullptr || Surface.Adapter == nullptr || !DoesComponentOverlapSphere(Surface.Component, InLocation, InMaxDistance))
			{
				continue;
			}

			const FMatrix ComponentToWorld = Surface.Adapter->GetComponentToWorldMatrix();
			TArray<FVector> const& Vertices = Surface.Adapter->GetMeshVertices();
			TArray<uint32> const& Indices = Surface.Adapter->GetMeshIndices();
			for (const uint32 TriangleIndex : FindTrianglesInSphere(*Surface.Adapter, ComponentToWorld, InLocation, InMaxDistance))
			{
				const int32 VertexIndices[3] = { (int32)Indices[TriangleIndex * 3 + 0], (int32)Indices[TriangleIndex * 3 + 1], (int32)Indices[TriangleIndex * 3 + 2] };
				const FVector World[3] =
				{
					ComponentToWorld.TransformPosition(Vertices[VertexIndices[0]]),
					ComponentToWorld.TransformPosition(Vertices[VertexIndices[1]]),
					ComponentToWorld.TransformPosition(Vertices[VertexIndices[2]]),
				};

				const FVector ClosestPoint = FMath::ClosestPointOnTriangleToPoint(InLocation, World[0], World[1], World[2]);
				const double SquaredDistance = FVector::DistSquared(InLocation, ClosestPoint);
				if (SquaredDistance > BestSquaredDistance || (Closest.IsValid() && SquaredDistance == BestSquaredDistance))
				{
					continue;
				}

				BestSquaredDistance = SquaredDistance;
				Closest.SurfaceIndex = SurfaceIndex;
				Closest.TriangleIndex = (int32)TriangleIndex;
				Closest.Location = ClosestPoint;
				for (int32 Corner = 0; Corner < 3; ++Corner)
				{
					Closest.VertexIndices[Corner] = VertexIndices[Corner];
					BestWorld[Corner] = World[Corner];
				}
			}
		}

		if (Closest.IsValid())
		{
			Closest.Barycentrics = FMath::ComputeBaryCentric2D(Closest.Location, BestWorld[0], BestWorld[1], BestWorld[2]);
		}
		return Closest;
	}
}
