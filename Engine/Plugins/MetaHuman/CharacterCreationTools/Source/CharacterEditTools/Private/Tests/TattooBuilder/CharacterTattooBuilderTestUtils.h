// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_DEV_AUTOMATION_TESTS

#include "Algo/Sort.h"
#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Engine/Texture2D.h"
#include "ImageCore.h"
#include "ImageUtils.h"
#include "Math/Box2D.h"
#include "Math/Color.h"
#include "Math/Vector2D.h"
#include "Misc/Guid.h"
#include "TattooBuilder/CharacterTattooBuilderState.h"
#include "TextureResource.h"
#include "UObject/StrongObjectPtr.h"
#include "Tools/TattooBuilder/CharacterTattooBuilderConfig.h"
#include "Tools/TattooBuilder/CharacterTattooBuilderSurfaceData.h"
#include "UObject/Package.h"
#if WITH_EDITOR
#include "Tools/TattooBuilder/Core/CharacterTattooBuilderLiveGeometry.h"
#endif

#if WITH_EDITOR
#include "Animation/Skeleton.h"
#include "BoneWeights.h"
#include "Components/PoseableMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Engine/World.h"
#include "MeshDescription.h"
#include "ReferenceSkeleton.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshEngineData.h"
#include "SkinnedAssetCompiler.h"

#if WITH_EDITORONLY_DATA
#include "RenderCooker/TextureBuildData.h"
#endif
#endif

/**
 * Shared fixtures of the tattoo builder tests: configs, layers, surface data, stamps, a posed grid and test images. Header-only;
 * include from test .cpp files of this module.
 */
namespace UE::CharacterEditTools::Tattoo::Tests
{
	/** Surface names of MakeTestConfig, matching the config's keys. */
	inline const FName BodySurface = TEXT("Body");
	inline const FName FaceSurface = TEXT("Face");

	/**
	 * A transient config with the surface layout: "Body" (Transfer, mesh Body) and "Face" (Native, mesh Face), tags Tattoo and
	 * Scar, and one preset "TestPreset" (tag Tattoo) when InPresetTexture is set. No surface data.
	 */
	inline UCharacterTattooBuilderConfig* MakeTestConfig(UTexture2D* InPresetTexture = nullptr, UObject* InOuter = nullptr)
	{
		UCharacterTattooBuilderConfig* Config = NewObject<UCharacterTattooBuilderConfig>(InOuter ? InOuter : GetTransientPackage(), NAME_None, RF_Transient);

		FCharacterTattooBuilderSurfaceConfig& Body = Config->Surfaces.AddDefaulted_GetRef();
		Body.Name = BodySurface;
		Body.DisplayName = FText::FromString(TEXT("Body"));
		Body.MeshName = TEXT("Body");
		Body.UVMode = ECharacterTattooBuilderUVMode::Transfer;

		FCharacterTattooBuilderSurfaceConfig& Face = Config->Surfaces.AddDefaulted_GetRef();
		Face.Name = FaceSurface;
		Face.DisplayName = FText::FromString(TEXT("Face"));
		Face.MeshName = TEXT("Face");
		Face.UVMode = ECharacterTattooBuilderUVMode::Native;

		Config->Tags.Add({ TEXT("Tattoo"), FText::FromString(TEXT("Tattoo")) });
		Config->Tags.Add({ TEXT("Scar"), FText::FromString(TEXT("Scar")) });

		if (InPresetTexture)
		{
			FCharacterTattooBuilderPreset& Preset = Config->Presets.AddDefaulted_GetRef();
			Preset.Name = TEXT("TestPreset");
			Preset.DisplayName = FText::FromString(TEXT("Test Preset"));
			Preset.Tags = { TEXT("Tattoo") };
			Preset.Texture = InPresetTexture;
		}
		return Config;
	}

	/** The skin material's tattoo branch: colour on "Tattoos Base Color", coverage on "Tattoos Regions 1", Tat 1 = 1 active, 0 inactive. */
	inline FCharacterTattooBuilderMaterialBinding MakeTestBinding()
	{
		FCharacterTattooBuilderMaterialBinding Binding;
		Binding.ColorTextureParameter = TEXT("Tattoos Base Color");
		Binding.AlphaTextureParameter = TEXT("Tattoos Regions 1");
		Binding.ScalarsWhenActive.Add(TEXT("Tat 1"), 1.f);
		Binding.ScalarsWhenInactive.Add(TEXT("Tat 1"), 0.f);
		return Binding;
	}

	/**
	 * A transient InSize x InSize BGRA8 texture filled with InColor (sRGB). The platform data is uploaded for the GPU and,
	 * in the editor, the same pixels are set as the texture source so the default CPU artwork reader sees them too.
	 */
	inline UTexture2D* MakeSolidTexture(const FColor& InColor, int32 InSize = 4, bool bInSRGB = true)
	{
		UTexture2D* Texture = UTexture2D::CreateTransient(InSize, InSize, PF_B8G8R8A8, NAME_None);
		check(Texture);
		Texture->SRGB = bInSRGB;
		Texture->Filter = TF_Bilinear;
		Texture->AddressX = TA_Clamp;
		Texture->AddressY = TA_Clamp;

		TArray<FColor> Pixels;
		Pixels.Init(InColor, InSize * InSize);

		FTexture2DMipMap& Mip = Texture->GetPlatformData()->Mips[0];
		void* Data = Mip.BulkData.Lock(LOCK_READ_WRITE);
		FMemory::Memcpy(Data, Pixels.GetData(), Pixels.Num() * sizeof(FColor));
		Mip.BulkData.Unlock();

#if WITH_EDITORONLY_DATA
		Texture->GetPartial<FTextureBuildData>().Source.Init(InSize, InSize, /*NumSlices*/ 1, /*NumMips*/ 1, TSF_BGRA8, reinterpret_cast<const uint8*>(Pixels.GetData()));
#endif
		Texture->UpdateResource();
		return Texture;
	}

	/** A visible UV layer with a new Id on InSurface. */
	inline FCharacterTattooBuilderLayer MakeLayer(FName InSurface, const FVector2D& InCenter, const FVector2D& InSize, float InRotationDegrees = 0.f,
		UTexture2D* InArtwork = nullptr, float InOpacity = 1.f, bool bInVisible = true, const FString& InName = TEXT("Tattoo"))
	{
		FCharacterTattooBuilderLayer Layer;
		Layer.Id = FGuid::NewGuid();
		Layer.Name = InName;
		Layer.Kind = ECharacterTattooBuilderLayerKind::UV;
		Layer.Artwork = InArtwork;
		Layer.Opacity = InOpacity;
		Layer.bVisible = bInVisible;
		Layer.UV.Surface = InSurface;
		Layer.UV.Center = InCenter;
		Layer.UV.Size = InSize;
		Layer.UV.RotationDegrees = InRotationDegrees;
		return Layer;
	}

	/** Corners of an axis-aligned UV quad as two triangles (prototype transfer_validation.quad). */
	inline void AppendQuad(TArray<FVector2f>& OutCorners, float InX0, float InY0, float InX1, float InY1)
	{
		OutCorners.Append({ FVector2f(InX0, InY0), FVector2f(InX1, InY0), FVector2f(InX1, InY1), FVector2f(InX0, InY0), FVector2f(InX1, InY1), FVector2f(InX0, InY1) });
	}

	/**
	 * Transient transfer surface data of the prototype's synthetic transfer check (transfer_validation.run_gpu): source (TattooUV)
	 * quads (.1,.1)-(.5,.9) and (.5,.1)-(.9,.9) map to target (UV0) quads (.1,.1)-(.4,.4) and (.6,.6)-(.9,.9). The two source halves
	 * meet at u = .5 (the "cross_diffuse_seam" case). InAmbiguousRegions are stored as given (authoring UV). Revision, LayoutRevision
	 * and MappingRevision are InRevision; AuthoringTriangleUVs = the source quads.
	 */
	inline UCharacterTattooBuilderSurfaceData* MakeQuadSurfaceData(const TArray<FBox2f>& InAmbiguousRegions = {}, const FString& InRevision = TEXT("test-quads"),
		FName InBodyId = NAME_None, UObject* InOuter = nullptr)
	{
		UCharacterTattooBuilderSurfaceData* Data = NewObject<UCharacterTattooBuilderSurfaceData>(InOuter ? InOuter : GetTransientPackage(), NAME_None, RF_Transient);
		Data->LayoutId = TEXT("TestBody_TattooUV_DiffuseUV0");
		Data->Revision = InRevision;
		Data->LayoutRevision = InRevision;
		Data->MappingRevision = InRevision;
		Data->BodyId = InBodyId;
		AppendQuad(Data->TransferSourceUVs, 0.1f, 0.1f, 0.5f, 0.9f);
		AppendQuad(Data->TransferSourceUVs, 0.5f, 0.1f, 0.9f, 0.9f);
		AppendQuad(Data->TransferTargetUVs, 0.1f, 0.1f, 0.4f, 0.4f);
		AppendQuad(Data->TransferTargetUVs, 0.6f, 0.6f, 0.9f, 0.9f);
		Data->AuthoringTriangleUVs = Data->TransferSourceUVs;
		Data->AmbiguousTargetRegions = InAmbiguousRegions;
		return Data;
	}

	/**
	 * Transient transfer surface with 51,200 triangles across 16 separated islands. Its scale matches the large synthetic compositor
	 * benchmark fixture while keeping the UV mapping deterministic and independent of content assets.
	 */
	inline UCharacterTattooBuilderSurfaceData* MakeBodyLikeSurfaceData(FName InBodyId = NAME_None, UObject* InOuter = nullptr)
	{
		constexpr int32 IslandsPerSide = 4;
		constexpr int32 QuadsPerIsland = 40;
		constexpr float Gap = 0.01f;
		const int32 Slots[IslandsPerSide * IslandsPerSide] = { 5, 12, 0, 9, 14, 3, 7, 10, 1, 15, 6, 11, 2, 8, 13, 4 };
		const float Cell = 1.0f / IslandsPerSide;
		UCharacterTattooBuilderSurfaceData* Data = NewObject<UCharacterTattooBuilderSurfaceData>(InOuter ? InOuter : GetTransientPackage(), NAME_None, RF_Transient);
		Data->LayoutId = TEXT("TestBody_TattooUV_DiffuseUV0");
		Data->Revision = TEXT("test-body-like-transfer");
		Data->LayoutRevision = Data->Revision;
		Data->MappingRevision = Data->Revision;
		Data->BodyId = InBodyId;
		constexpr int32 NumCorners = IslandsPerSide * IslandsPerSide * QuadsPerIsland * QuadsPerIsland * 6;
		Data->TransferSourceUVs.Reserve(NumCorners);
		Data->TransferTargetUVs.Reserve(NumCorners);

		for (int32 Island = 0; Island < IslandsPerSide * IslandsPerSide; ++Island)
		{
			const FVector2f SourceMin(Cell * (Island % IslandsPerSide) + Gap, Cell * (Island / IslandsPerSide) + Gap);
			const FVector2f TargetMin(Cell * (Slots[Island] % IslandsPerSide) + Gap, Cell * (Slots[Island] / IslandsPerSide) + Gap);
			const float SourceSpan = Cell - 2.0f * Gap;
			const float TargetSpan = SourceSpan * 0.9f;
			auto SourceAt = [&](int32 InI, int32 InJ)
			{
				return SourceMin + FVector2f(InI, InJ) * (SourceSpan / QuadsPerIsland);
			};
			auto TargetAt = [&](int32 InI, int32 InJ)
			{
				const FVector2f T(static_cast<float>(InI) / QuadsPerIsland, static_cast<float>(InJ) / QuadsPerIsland);
				const FVector2f Warp(0.02f * FMath::Sin(6.2831853f * T.Y), 0.02f * FMath::Sin(6.2831853f * T.X));
				return TargetMin + (T * 0.96f + FVector2f(0.02f, 0.02f) + Warp * T * (FVector2f(1.0f, 1.0f) - T)) * TargetSpan;
			};
			for (int32 J = 0; J < QuadsPerIsland; ++J)
			{
				for (int32 I = 0; I < QuadsPerIsland; ++I)
				{
					const int32 Corners[6][2] = { { I, J }, { I + 1, J }, { I + 1, J + 1 }, { I, J }, { I + 1, J + 1 }, { I, J + 1 } };
					for (const int32* Corner : Corners)
					{
						Data->TransferSourceUVs.Add(SourceAt(Corner[0], Corner[1]));
						Data->TransferTargetUVs.Add(TargetAt(Corner[0], Corner[1]));
					}
				}
			}
		}
		Data->AuthoringTriangleUVs = Data->TransferSourceUVs;
		return Data;
	}

	/**
	 * MakeTestConfig with Body (Transfer) surface data per body id: SurfaceData = InBodySurfaceData
	 * (in map order). InFaceSurfaceData (optional) becomes the Face (Native) data for every body (key "").
	 */
	inline UCharacterTattooBuilderConfig* MakeTestConfigWithBodies(const TMap<FName, UCharacterTattooBuilderSurfaceData*>& InBodySurfaceData, UTexture2D* InPresetTexture = nullptr,
		UCharacterTattooBuilderSurfaceData* InFaceSurfaceData = nullptr, UObject* InOuter = nullptr)
	{
		UCharacterTattooBuilderConfig* Config = MakeTestConfig(InPresetTexture, InOuter);
		FCharacterTattooBuilderSurfaceConfig& Body = Config->Surfaces[0];
		for (const TPair<FName, UCharacterTattooBuilderSurfaceData*>& Pair : InBodySurfaceData)
		{
			Body.SurfaceData.Add(Pair.Key, Pair.Value);
		}
		if (InFaceSurfaceData)
		{
			Config->Surfaces[1].SurfaceData.Add(NAME_None, InFaceSurfaceData);
		}
		return Config;
	}

	/**
	 * Fills the derived geometry fields of InOutData from Positions/Indices, as the geometry builder defines them: welded positions
	 * (round(p * 1e4)), Adjacency + AdjacencyCorners (3 per triangle; bits 0-1 = neighbour corner welded to corner c, bits 2-3 = to
	 * corner c+1), TriangleFlags (degenerate welded edge or > 2 faces = Ambiguous), ComponentIds (union-find over Adjacency, numbered
	 * in triangle order) and BoundaryEdges (welded edges of one face, degenerate excluded). TriangleIds and
	 * RenderVertexIndices are set to the identity when empty. Test fixture only; the geometry builder is the production path.
	 */
	inline void FinalizeTestGeometry(TNotNull<UCharacterTattooBuilderSurfaceData*> InOutData)
	{
		const int32 NumTriangles = InOutData->Indices.Num() / 3;
		auto WeldKey = [&InOutData](int32 InVertex)
		{
			const FVector3f& P = InOutData->Positions[InVertex];
			return FIntVector(static_cast<int32>(FMath::RoundHalfToEven(double(P.X) * 1e4)), static_cast<int32>(FMath::RoundHalfToEven(double(P.Y) * 1e4)),
				static_cast<int32>(FMath::RoundHalfToEven(double(P.Z) * 1e4)));
		};
		TMap<FIntVector, int32> Welded;
		auto WeldId = [&](int32 InVertex)
		{
			const FIntVector Key = WeldKey(InVertex);
			if (const int32* Found = Welded.Find(Key))
			{
				return *Found;
			}
			return Welded.Add(Key, Welded.Num());
		};

		struct FEdgeUse
		{
			int32 Triangle;
			int32 Corner;
		};
		TMap<TPair<int32, int32>, TArray<FEdgeUse>> Edges;
		TArray<int32> CornerWeld;
		CornerWeld.SetNum(InOutData->Indices.Num());
		for (int32 Index = 0; Index < InOutData->Indices.Num(); ++Index)
		{
			CornerWeld[Index] = WeldId(InOutData->Indices[Index]);
		}

		InOutData->TriangleFlags.Init(0, NumTriangles);
		for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
		{
			for (int32 Corner = 0; Corner < 3; ++Corner)
			{
				const int32 A = CornerWeld[Triangle * 3 + Corner];
				const int32 B = CornerWeld[Triangle * 3 + (Corner + 1) % 3];
				if (A == B)
				{
					InOutData->TriangleFlags[Triangle] |= static_cast<uint8>(ECharacterTattooBuilderTriangleFlags::Ambiguous);
					continue;
				}
				Edges.FindOrAdd(TPair<int32, int32>(FMath::Min(A, B), FMath::Max(A, B))).Add({ Triangle, Corner });
			}
		}

		InOutData->Adjacency.Init(INDEX_NONE, NumTriangles * 3);
		InOutData->AdjacencyCorners.Init(0, NumTriangles * 3);
		InOutData->BoundaryEdges.Reset();
		for (const TPair<TPair<int32, int32>, TArray<FEdgeUse>>& Pair : Edges)
		{
			const TArray<FEdgeUse>& Uses = Pair.Value;
			if (Uses.Num() > 2)
			{
				for (const FEdgeUse& Use : Uses)
				{
					InOutData->TriangleFlags[Use.Triangle] |= static_cast<uint8>(ECharacterTattooBuilderTriangleFlags::Ambiguous);
				}
				continue;
			}
			if (Uses.Num() == 1)
			{
				FCharacterTattooBuilderBoundaryEdge& Edge = InOutData->BoundaryEdges.AddDefaulted_GetRef();
				Edge.Triangle = Uses[0].Triangle;
				Edge.Corner0 = static_cast<uint8>(Uses[0].Corner);
				Edge.Corner1 = static_cast<uint8>((Uses[0].Corner + 1) % 3);
				continue;
			}
			for (int32 Side = 0; Side < 2; ++Side)
			{
				const FEdgeUse& Self = Uses[Side];
				const FEdgeUse& Other = Uses[1 - Side];
				const int32 SelfA = CornerWeld[Self.Triangle * 3 + Self.Corner];
				const int32 OtherA = CornerWeld[Other.Triangle * 3 + Other.Corner];
				// The neighbour's edge runs Other.Corner -> Other.Corner+1; match its corners to this edge's c and c+1.
				const uint8 MatchC = static_cast<uint8>(OtherA == SelfA ? Other.Corner : (Other.Corner + 1) % 3);
				const uint8 MatchC1 = static_cast<uint8>(OtherA == SelfA ? (Other.Corner + 1) % 3 : Other.Corner);
				InOutData->Adjacency[Self.Triangle * 3 + Self.Corner] = Other.Triangle;
				InOutData->AdjacencyCorners[Self.Triangle * 3 + Self.Corner] = static_cast<uint8>(MatchC | (MatchC1 << 2));
			}
		}
		InOutData->BoundaryEdges.Sort([](const FCharacterTattooBuilderBoundaryEdge& InLeft, const FCharacterTattooBuilderBoundaryEdge& InRight)
		{
			return InLeft.Triangle != InRight.Triangle ? InLeft.Triangle < InRight.Triangle : InLeft.Corner0 < InRight.Corner0;
		});

		// Components: union-find over adjacency, renumbered in triangle order.
		TArray<int32> Parent;
		Parent.SetNum(NumTriangles);
		for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
		{
			Parent[Triangle] = Triangle;
		}
		auto FindRoot = [&Parent](int32 InTriangle)
		{
			while (Parent[InTriangle] != InTriangle)
			{
				Parent[InTriangle] = Parent[Parent[InTriangle]];
				InTriangle = Parent[InTriangle];
			}
			return InTriangle;
		};
		for (int32 Index = 0; Index < InOutData->Adjacency.Num(); ++Index)
		{
			if (InOutData->Adjacency[Index] != INDEX_NONE)
			{
				const int32 A = FindRoot(Index / 3);
				const int32 B = FindRoot(InOutData->Adjacency[Index]);
				Parent[FMath::Max(A, B)] = FMath::Min(A, B);
			}
		}
		TMap<int32, int32> ComponentOfRoot;
		InOutData->ComponentIds.SetNum(NumTriangles);
		for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
		{
			const int32 Root = FindRoot(Triangle);
			const int32* Found = ComponentOfRoot.Find(Root);
			InOutData->ComponentIds[Triangle] = Found ? *Found : ComponentOfRoot.Add(Root, ComponentOfRoot.Num());
		}

		if (InOutData->TriangleIds.IsEmpty())
		{
			for (int32 Triangle = 0; Triangle < NumTriangles; ++Triangle)
			{
				InOutData->TriangleIds.Add(Triangle);
			}
		}
		if (InOutData->RenderVertexIndices.IsEmpty())
		{
			for (int32 Vertex = 0; Vertex < InOutData->Positions.Num(); ++Vertex)
			{
				InOutData->RenderVertexIndices.Add(Vertex);
			}
		}
	}

	/**
	 * Transient Native surface data with geometry: an InCellsX x InCellsY grid of InCellCm squares in the XY plane centred on the
	 * origin (normals +Z), two triangles per cell in the prototype plane order. UV0: u = .9 x / InCellsX, v = .9 y / InCellsY; with
	 * bInUVSeam the right half (x >= InCellsX / 2) is shifted by +.05 in u, so the seam column's vertices are split (welded positions,
	 * different UVs: prototype plane(seam=True)). Revisions are derived from InRevision; derived fields from FinalizeTestGeometry.
	 */
	inline UCharacterTattooBuilderSurfaceData* MakeGridSurfaceData(int32 InCellsX = 4, int32 InCellsY = 4, float InCellCm = 5.f, bool bInUVSeam = true,
		const FString& InRevision = TEXT("test-grid"), UObject* InOuter = nullptr)
	{
		UCharacterTattooBuilderSurfaceData* Data = NewObject<UCharacterTattooBuilderSurfaceData>(InOuter ? InOuter : GetTransientPackage(), NAME_None, RF_Transient);
		const int32 SeamX = bInUVSeam ? InCellsX / 2 : INDEX_NONE;
		TMap<FIntVector, int32> Vertices;
		auto Vertex = [&](int32 InX, int32 InY, bool bInRightSide)
		{
			const int32 Side = (InX == SeamX && bInRightSide) ? 1 : 0;
			const FIntVector Key(InX, InY, Side);
			if (const int32* Found = Vertices.Find(Key))
			{
				return *Found;
			}
			const int32 Id = Data->Positions.Num();
			Data->Positions.Add(FVector3f((InX - InCellsX * 0.5f) * InCellCm, (InY - InCellsY * 0.5f) * InCellCm, 0.f));
			Data->Normals.Add(FVector3f(0.f, 0.f, 1.f));
			const bool bShifted = SeamX != INDEX_NONE && (InX > SeamX || (InX == SeamX && bInRightSide));
			Data->UV0s.Add(FVector2f(0.9f * InX / InCellsX + (bShifted ? 0.05f : 0.f), 0.9f * InY / InCellsY));
			return Vertices.Add(Key, Id);
		};
		for (int32 Y = 0; Y < InCellsY; ++Y)
		{
			for (int32 X = 0; X < InCellsX; ++X)
			{
				const bool bRight = SeamX != INDEX_NONE && X >= SeamX;
				const int32 V00 = Vertex(X, Y, bRight);
				const int32 V10 = Vertex(X + 1, Y, bRight);
				const int32 V11 = Vertex(X + 1, Y + 1, bRight);
				const int32 V01 = Vertex(X, Y + 1, bRight);
				Data->Indices.Append({ V00, V10, V11, V00, V11, V01 });
			}
		}
		Data->Revision = InRevision;
		Data->TopologyRevision = FString::Printf(TEXT("%s-topology-%dx%d-%d"), *InRevision, InCellsX, InCellsY, bInUVSeam ? 1 : 0);
		Data->GeometryRevision = FString::Printf(TEXT("%s-geometry-%g"), *Data->TopologyRevision, InCellCm);
		Data->PrototypeRevision = FString::Printf(TEXT("%s-prototype"), *Data->GeometryRevision);
		FinalizeTestGeometry(Data);
		return Data;
	}

	/** A visible stamp layer with a new Id at InAnchor (Scope Skin unless given). */
	inline FCharacterTattooBuilderLayer MakeStampLayer(const FCharacterTattooBuilderSurfaceAnchor& InAnchor, const FVector2D& InSizeCm = FVector2D(12.0, 12.0),
		UTexture2D* InArtwork = nullptr, float InRotationDegrees = 0.f, float InDepthCm = 3.6f, float InOpacity = 1.f,
		ECharacterTattooBuilderStampScope InScope = ECharacterTattooBuilderStampScope::Skin, float InMinFacing = 0.25f, const FString& InName = TEXT("Stamp"))
	{
		FCharacterTattooBuilderLayer Layer;
		Layer.Id = FGuid::NewGuid();
		Layer.Name = InName;
		Layer.Kind = ECharacterTattooBuilderLayerKind::Stamp;
		Layer.Artwork = InArtwork;
		Layer.Opacity = InOpacity;
		Layer.Stamp.Anchor = InAnchor;
		Layer.Stamp.SizeCm = InSizeCm;
		Layer.Stamp.RotationDegrees = InRotationDegrees;
		Layer.Stamp.DepthCm = InDepthCm;
		Layer.Stamp.MinFacing = InMinFacing;
		Layer.Stamp.Scope = InScope;
		return Layer;
	}

	/**
	 * Writes an InWidth x InHeight test image to InPath; the format follows the extension (png, jpg, jpeg, tga, bmp, ...; FImageUtils).
	 * Colour: a red/green gradient over x/y with blue 128. bInAlpha: alpha falls from 255 (left) to 0 (right); otherwise 255 everywhere
	 * (formats with an alpha channel still store it). False when the file can't be written.
	 */
	inline bool MakeTestPng(const FString& InPath, int32 InWidth, int32 InHeight, bool bInAlpha)
	{
		if (InWidth <= 0 || InHeight <= 0)
		{
			return false;
		}
		FImage Image(InWidth, InHeight, ERawImageFormat::BGRA8, EGammaSpace::sRGB);
		TArrayView64<FColor> Pixels = Image.AsBGRA8();
		for (int32 Y = 0; Y < InHeight; ++Y)
		{
			for (int32 X = 0; X < InWidth; ++X)
			{
				const uint8 U = static_cast<uint8>(FMath::RoundToInt32(255.0 * X / FMath::Max(1, InWidth - 1)));
				const uint8 V = static_cast<uint8>(FMath::RoundToInt32(255.0 * Y / FMath::Max(1, InHeight - 1)));
				Pixels[int64(Y) * InWidth + X] = FColor(U, V, 128, bInAlpha ? static_cast<uint8>(255 - U) : 255);
			}
		}
		return FImageUtils::SaveImageByExtension(*InPath, Image);
	}

#if WITH_EDITOR
	/** A posed grid made by MakePosedGridComponent. */
	struct FPosedGrid
	{
		/** MakeGridSurfaceData whose RenderVertexIndices / TriangleIds index the mesh's LOD0 render vertices / triangles. */
		UCharacterTattooBuilderSurfaceData* SurfaceData = nullptr;
		TStrongObjectPtr<UCharacterTattooBuilderSurfaceData> SurfaceDataKeepAlive;
		USkeletalMesh* Mesh = nullptr;
		TStrongObjectPtr<USkeletalMesh> MeshKeepAlive;
		/** Registered in the world given to MakePosedGridComponent; pose it with SetPosedGridBend. */
		UPoseableMeshComponent* Component = nullptr;
		TStrongObjectPtr<UPoseableMeshComponent> ComponentKeepAlive;
	};

	/** Bone names of the posed grid: "Root" holds x <= 0, "Bend" (child of Root, at the origin) holds x > 0. */
	inline const FName PosedGridRootBone = TEXT("Root");
	inline const FName PosedGridBendBone = TEXT("Bend");

	/**
	 * A transient 2-bone skeletal mesh over MakeGridSurfaceData(InCellsX, InCellsY, InCellCm, bInUVSeam) and a UPoseableMeshComponent
	 * showing it, registered in InWorld (a test world). Vertices with x > 1e-3 cm are skinned to "Bend", the rest to "Root"; both bones
	 * sit at the origin with identity rotation, so the reference pose equals the surface data positions. The surface data's
	 * RenderVertexIndices and TriangleIds are set to the built mesh's LOD0 render order (single section) by ResolveRenderBinding.
	 * Editor only (mesh build).
	 * False with OutError when the build fails.
	 */
	inline bool MakePosedGridComponent(UWorld* InWorld, FPosedGrid& OutGrid, FString& OutError, int32 InCellsX = 4, int32 InCellsY = 4, float InCellCm = 5.f,
		bool bInUVSeam = true)
	{
		OutGrid = FPosedGrid();
		if (!InWorld)
		{
			OutError = TEXT("MakePosedGridComponent needs a world");
			return false;
		}
		UCharacterTattooBuilderSurfaceData* Data = MakeGridSurfaceData(InCellsX, InCellsY, InCellCm, bInUVSeam, TEXT("test-posed-grid"));

		USkeleton* Skeleton = NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient);
		FReferenceSkeleton RefSkeleton;
		{
			FReferenceSkeletonModifier SkeletonModifier(Skeleton);
			SkeletonModifier.Add(FMeshBoneInfo(PosedGridRootBone, PosedGridRootBone.ToString(), INDEX_NONE), FTransform::Identity);
			SkeletonModifier.Add(FMeshBoneInfo(PosedGridBendBone, PosedGridBendBone.ToString(), 0), FTransform::Identity);
			FReferenceSkeletonModifier MeshModifier(RefSkeleton, Skeleton);
			MeshModifier.Add(FMeshBoneInfo(PosedGridRootBone, PosedGridRootBone.ToString(), INDEX_NONE), FTransform::Identity);
			MeshModifier.Add(FMeshBoneInfo(PosedGridBendBone, PosedGridBendBone.ToString(), 0), FTransform::Identity);
		}

		FMeshDescription MeshDescription;
		FSkeletalMeshAttributes Attributes(MeshDescription);
		Attributes.Register();
		for (const FName BoneName : { PosedGridRootBone, PosedGridBendBone })
		{
			const FBoneID BoneID = Attributes.CreateBone();
			Attributes.GetBoneNames().Set(BoneID, BoneName);
			Attributes.GetBoneParentIndices().Set(BoneID, BoneName == PosedGridRootBone ? INDEX_NONE : 0);
			Attributes.GetBonePoses().Set(BoneID, FTransform::Identity);
		}
		TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
		TVertexInstanceAttributesRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
		TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
		TVertexInstanceAttributesRef<FVector3f> Tangents = Attributes.GetVertexInstanceTangents();
		TVertexInstanceAttributesRef<float> BinormalSigns = Attributes.GetVertexInstanceBinormalSigns();
		FSkinWeightsVertexAttributesRef SkinWeights = Attributes.GetVertexSkinWeights();
		const FPolygonGroupID PolygonGroup = MeshDescription.CreatePolygonGroup();
		Attributes.GetPolygonGroupMaterialSlotNames().Set(PolygonGroup, TEXT("Skin"));

		TArray<FVertexInstanceID> Instances;
		for (int32 Vertex = 0; Vertex < Data->Positions.Num(); ++Vertex)
		{
			const FVertexID VertexID = MeshDescription.CreateVertex();
			Positions[VertexID] = Data->Positions[Vertex];
			const UE::AnimationCore::FBoneWeight Weight(Data->Positions[Vertex].X > 1e-3f ? 1 : 0, 1.0f);
			SkinWeights.Set(VertexID, MakeArrayView(&Weight, 1));
			const FVertexInstanceID InstanceID = MeshDescription.CreateVertexInstance(VertexID);
			UVs.Set(InstanceID, 0, Data->UV0s[Vertex]);
			Normals[InstanceID] = Data->Normals[Vertex];
			Tangents[InstanceID] = FVector3f(1.f, 0.f, 0.f);
			BinormalSigns[InstanceID] = 1.f;
			Instances.Add(InstanceID);
		}
		for (int32 Index = 0; Index + 2 < Data->Indices.Num(); Index += 3)
		{
			MeshDescription.CreateTriangle(PolygonGroup, { Instances[Data->Indices[Index]], Instances[Data->Indices[Index + 1]], Instances[Data->Indices[Index + 2]] });
		}

		USkeletalMesh* Mesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		Mesh->PreEditChange(nullptr);
		Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton);
		Mesh->SetRefSkeleton(RefSkeleton);
		Mesh->CalculateInvRefMatrices();
		Mesh->GetMaterials().Emplace(nullptr, FName(TEXT("Skin")), FName(TEXT("Skin")));
		FSkeletalMeshLODInfo& LODInfo = Mesh->AddLODInfo();
		LODInfo.BuildSettings.bRecomputeNormals = false;
		LODInfo.BuildSettings.bRecomputeTangents = false;
		LODInfo.BuildSettings.bRemoveDegenerates = false;
		// No inline reduction (the default settings keep 50 % of the triangles).
		LODInfo.ReductionSettings.NumOfTrianglesPercentage = 1.f;
		LODInfo.ReductionSettings.NumOfVertPercentage = 1.f;
		LODInfo.ReductionSettings.MaxDeviationPercentage = 0.f;
		Mesh->GetImportedModel()->LODModels.Add(new FSkeletalMeshLODModel());
		Mesh->CreateMeshDescription(0, MoveTemp(MeshDescription));
		Mesh->CommitMeshDescription(0);
		Mesh->PostEditChange();
		FSkinnedAssetCompilingManager::Get().FinishCompilation({ Mesh });

		// Render order of the built mesh through the runtime render binding: UV0 + topology, as the tool binds live meshes.
		if (!Mesh->GetResourceForRendering())
		{
			OutError = TEXT("The posed grid mesh did not build");
			return false;
		}
		FCharacterTattooBuilderRenderBinding Binding;
		FText BindingError;
		if (!UE::CharacterEditTools::Tattoo::ResolveRenderBinding(Mesh, Data, Binding, BindingError))
		{
			OutError = FString::Printf(TEXT("The posed grid's render order does not bind to its surface data: %s"), *BindingError.ToString());
			return false;
		}
		Data->RenderVertexIndices = MoveTemp(Binding.RenderVertexOfVertex);
		Data->TriangleIds = MoveTemp(Binding.RenderTriangleOfTriangle);

		UPoseableMeshComponent* Component = NewObject<UPoseableMeshComponent>(InWorld, NAME_None, RF_Transient);
		Component->SetSkinnedAssetAndUpdate(Mesh);
		Component->RegisterComponentWithWorld(InWorld);
		Component->RefreshBoneTransforms();

		OutGrid.SurfaceData = Data;
		OutGrid.SurfaceDataKeepAlive.Reset(Data);
		OutGrid.Mesh = Mesh;
		OutGrid.MeshKeepAlive.Reset(Mesh);
		OutGrid.Component = Component;
		OutGrid.ComponentKeepAlive.Reset(Component);
		return true;
	}

	/** Rotates the posed grid's "Bend" bone (component space) and refreshes the pose; the grid's right half (x > 0) follows. */
	inline void SetPosedGridBend(const FPosedGrid& InGrid, const FRotator& InRotation)
	{
		if (InGrid.Component)
		{
			InGrid.Component->SetBoneRotationByName(PosedGridBendBone, InRotation, EBoneSpaces::ComponentSpace);
			InGrid.Component->RefreshBoneTransforms();
			InGrid.Component->MarkRenderDynamicDataDirty();
		}
	}
#endif // WITH_EDITOR
}

#endif // WITH_DEV_AUTOMATION_TESTS
