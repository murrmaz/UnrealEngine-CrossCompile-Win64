// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "TattooBuilder/SurfaceData/CharacterTattooBuilderSurfaceDataBuilder.h"

#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformTime.h"
#include "Math/IntPoint.h"
#include "Math/IntVector.h"
#include "MeshDescription.h"
#include "Misc/Paths.h"
#include "Misc/CString.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshEditorData.h"
#include "Templates/UniquePtr.h"
#include "TattooBuilder/SurfaceData/CharacterTattooBuilderSurfaceGeometryBuilder.h"
#include "TattooBuilder/SurfaceData/CharacterTattooBuilderUVCorrespondence.h"
#include "Tools/TattooBuilder/CharacterTattooBuilderUtils.h"
#include "Tools/TattooBuilder/CharacterTattooBuilderSurfaceData.h"

#define LOCTEXT_NAMESPACE "CharacterTattooBuilderSurfaceDataBuilder"

DEFINE_LOG_CATEGORY_STATIC(LogCharacterTattooBuilderSurfaceDataBuilder, Log, All);

namespace UE::CharacterEditToolsEditor::Tattoo
{
	const FName FCharacterTattooBuilderSurfaceDataBuilder::FortBodyLayoutId(TEXT("FortBody_TattooUV1_DiffuseUV0"));

	namespace Private
	{
		using FTriangle = FCharacterTattooBuilderSurfaceDataBuilder::FTriangle;
		using FUV = FVector2D;

		bool ReadMeshDescription(const FMeshDescription& InMesh, TArray<FTriangle>& OutTriangles)
		{
			const FStaticMeshConstAttributes Attributes(InMesh);
			const TVertexAttributesConstRef<FVector3f> Positions = Attributes.GetVertexPositions();
			const TVertexInstanceAttributesConstRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
			const int32 NumChannels = UVs.IsValid() ? UVs.GetNumChannels() : 0;

			OutTriangles.Reset(InMesh.Triangles().Num());
			for (const FTriangleID TriangleID : InMesh.Triangles().GetElementIDs())
			{
				const TArrayView<const FVertexInstanceID> Corners = InMesh.GetTriangleVertexInstances(TriangleID);
				if (Corners.Num() != 3)
				{
					return false;
				}
				FTriangle& Triangle = OutTriangles.AddDefaulted_GetRef();
				for (int32 Corner = 0; Corner < 3; ++Corner)
				{
					const FVertexInstanceID Instance = Corners[Corner];
					Triangle.Positions[Corner] = FVector3d(Positions[InMesh.GetVertexInstanceVertex(Instance)]);
					for (int32 Channel = 0; Channel < NumChannels; ++Channel)
					{
						Triangle.UVs[Corner].Add(UVs.Get(Instance, Channel));
					}
				}
			}
			return true;
		}

		/** Divide the summed coordinates by three before applying the centroid grid scale. */
		FIntVector CentroidKey(const FTriangle& InTriangle)
		{
			FIntVector Key;
			for (int32 Axis = 0; Axis < 3; ++Axis)
			{
				const double Sum = InTriangle.Positions[0][Axis] + InTriangle.Positions[1][Axis] + InTriangle.Positions[2][Axis];
				Key[Axis] = static_cast<int32>(FMath::FloorToDouble(Sum / 3.0 / FCharacterTattooBuilderSurfaceDataBuilder::CentroidGridCm));
			}
			return Key;
		}

		using FTriangleLookup = TMap<FIntVector, TArray<int32>>;

		FTriangleLookup IndexByCentroid(TConstArrayView<FTriangle> InTriangles)
		{
			FTriangleLookup Lookup;
			for (int32 Index = 0; Index < InTriangles.Num(); ++Index)
			{
				Lookup.FindOrAdd(CentroidKey(InTriangles[Index])).Add(Index);
			}
			return Lookup;
		}

		struct FMatch
		{
			int32 Triangle = INDEX_NONE;
			int32 Order[3] = { 0, 1, 2 };
		};

		constexpr int32 Permutations[6][3] = { { 0, 1, 2 }, { 0, 2, 1 }, { 1, 0, 2 }, { 1, 2, 0 }, { 2, 0, 1 }, { 2, 1, 0 } };

		/** reference.validate_pair match(): exactly one (candidate, corner order) within the tolerances, then removed. */
		bool MatchTriangle(const FTriangle& InReference, int32 InReferenceIndex, TConstArrayView<FTriangle> InCandidates, FTriangleLookup& InOutLookup,
			double InUVTolerance, FMatch& OutMatch, FText& OutError)
		{
			const FIntVector Center = CentroidKey(InReference);
			TArray<FMatch, TInlineAllocator<2>> Matches;
			for (int32 X = -1; X <= 1; ++X)
			{
				for (int32 Y = -1; Y <= 1; ++Y)
				{
					for (int32 Z = -1; Z <= 1; ++Z)
					{
						const TArray<int32>* Cell = InOutLookup.Find(Center + FIntVector(X, Y, Z));
						if (!Cell)
						{
							continue;
						}
						for (const int32 CandidateIndex : *Cell)
						{
							const FTriangle& Candidate = InCandidates[CandidateIndex];
							for (const int32 (&Order)[3] : Permutations)
							{
								double Distance = 0.0;
								double UVDistance = 0.0;
								for (int32 Corner = 0; Corner < 3; ++Corner)
								{
									Distance = FMath::Max(Distance, FVector3d::Distance(InReference.Positions[Corner], Candidate.Positions[Order[Corner]]));
									const FVector2f& A = InReference.UVs[Corner][0];
									const FVector2f& B = Candidate.UVs[Order[Corner]][0];
									UVDistance = FMath::Max(UVDistance, FMath::Max(FMath::Abs(double(A.X) - double(B.X)), FMath::Abs(double(A.Y) - double(B.Y))));
								}
								if (Distance <= FCharacterTattooBuilderSurfaceDataBuilder::PositionToleranceCm && UVDistance <= InUVTolerance)
								{
									FMatch& Match = Matches.AddDefaulted_GetRef();
									Match.Triangle = CandidateIndex;
									Match.Order[0] = Order[0];
									Match.Order[1] = Order[1];
									Match.Order[2] = Order[2];
								}
							}
						}
					}
				}
			}
			if (Matches.Num() != 1)
			{
				OutError = FText::Format(LOCTEXT("NotUnique", "Expected a unique triangle correspondence; found {0} for reference triangle {1} at cell ({2}, {3}, {4})."),
					Matches.Num(), InReferenceIndex, Center.X, Center.Y, Center.Z);
				return false;
			}
			OutMatch = Matches[0];
			if (TArray<int32>* Cell = InOutLookup.Find(CentroidKey(InCandidates[OutMatch.Triangle])))
			{
				Cell->RemoveSingle(OutMatch.Triangle);
			}
			return true;
		}

		bool IsUnitUV(double InValue)
		{
			return FMath::IsFinite(InValue) && InValue >= -1e-6 && InValue <= 1.000001;
		}

		/** The float UVs widened to double (exact), so the float entry points share the double implementations. */
		TArray<FVector2d> ToDouble(TConstArrayView<FVector2f> InUVs)
		{
			TArray<FVector2d> Result;
			Result.Reserve(InUVs.Num());
			for (const FVector2f& UV : InUVs)
			{
				Result.Add(FVector2d(UV));
			}
			return Result;
		}

		void AppendPythonFloatList(FAnsiStringBuilderBase& InOut, TConstArrayView<FVector2d> InUVs)
		{
			InOut << '[';
			for (int32 Index = 0; Index < InUVs.Num(); ++Index)
			{
				if (Index > 0)
				{
					InOut << ',';
				}
				InOut << '[' << TCHAR_TO_ANSI(*FCharacterTattooBuilderSurfaceDataBuilder::FormatPythonFloat(InUVs[Index].X)) << ','
					<< TCHAR_TO_ANSI(*FCharacterTattooBuilderSurfaceDataBuilder::FormatPythonFloat(InUVs[Index].Y)) << ']';
			}
			InOut << ']';
		}

		/** sha256 of json.dumps([source, target], separators=(',', ':')) of the corners (the float ComputeRevision widens and calls this). */
		FString ComputeRevisionDouble(TConstArrayView<FVector2d> InSourceUVs, TConstArrayView<FVector2d> InTargetUVs)
		{
			TAnsiStringBuilder<1024> Json;
			Json << '[';
			AppendPythonFloatList(Json, InSourceUVs);
			Json << ',';
			AppendPythonFloatList(Json, InTargetUVs);
			Json << ']';

			FSHA256Signature Signature;
			FPlatformMisc::GetSHA256Signature(Json.GetData(), static_cast<uint32>(Json.Len()), Signature);
			return Signature.ToString().ToLower();
		}

		/**
		 * uv_audit.overlaps of the target UVs; overlaps whose source UVs disagree by more than AmbiguousSourceDisagreement are the
		 * ambiguous regions (source-UV bounds). The one loop of both transfer paths (the float FindAmbiguousRegions widens and calls it).
		 */
		void FindAmbiguousRegionsDouble(TConstArrayView<FVector2d> InSourceUVs, TConstArrayView<FVector2d> InTargetUVs, TArray<FBox2f>& OutRegions,
			int32& OutOverlapCount)
		{
			namespace UVUtils = UE::CharacterEditTools::Tattoo::UVUtils;

			TArray<UVUtils::FUVOverlap> Overlaps;
			UVUtils::FindUVOverlaps(InSourceUVs, InTargetUVs, Overlaps);
			OutOverlapCount = Overlaps.Num();
			OutRegions.Reset();
			for (const UVUtils::FUVOverlap& Overlap : Overlaps)
			{
				if (Overlap.MaxSourceDisagreement > FCharacterTattooBuilderSurfaceDataBuilder::AmbiguousSourceDisagreement)
				{
					OutRegions.Add(FBox2f(FVector2f(Overlap.SourceBounds.Min), FVector2f(Overlap.SourceBounds.Max)));
				}
			}
		}

		/** One UV channel of every triangle corner as doubles (3 per triangle). False when a corner lacks the channel. */
		bool GetChannel(TConstArrayView<FTriangle> InTriangles, int32 InChannel, TArray<FVector2d>& OutCorners)
		{
			OutCorners.Reset(InTriangles.Num() * 3);
			for (const FTriangle& Triangle : InTriangles)
			{
				for (int32 Corner = 0; Corner < 3; ++Corner)
				{
					if (!Triangle.UVs[Corner].IsValidIndex(InChannel))
					{
						return false;
					}
					OutCorners.Add(FVector2d(Triangle.UVs[Corner][InChannel]));
				}
			}
			return true;
		}

		/** read_mesh's list of {'positions': [[x, y, z] x 3], 'uvs': [[[u, v] x 3] per channel]} with Python float reprs. */
		void AppendDumpTriangles(FAnsiStringBuilderBase& InOut, TConstArrayView<FTriangle> InTriangles)
		{
			auto Float = [&InOut](double InValue) -> FAnsiStringBuilderBase&
			{
				return InOut << TCHAR_TO_ANSI(*FCharacterTattooBuilderSurfaceDataBuilder::FormatPythonFloat(InValue));
			};
			InOut << '[';
			for (int32 Index = 0; Index < InTriangles.Num(); ++Index)
			{
				const FTriangle& Triangle = InTriangles[Index];
				InOut << (Index > 0 ? ",{\"positions\":[" : "{\"positions\":[");
				for (int32 Corner = 0; Corner < 3; ++Corner)
				{
					const FVector3d& P = Triangle.Positions[Corner];
					InOut << (Corner > 0 ? ",[" : "[");
					Float(P.X) << ',';
					Float(P.Y) << ',';
					Float(P.Z) << ']';
				}
				InOut << "],\"uvs\":[";
				const int32 NumChannels = FMath::Min3(Triangle.UVs[0].Num(), Triangle.UVs[1].Num(), Triangle.UVs[2].Num());
				for (int32 Channel = 0; Channel < NumChannels; ++Channel)
				{
					InOut << (Channel > 0 ? ",[" : "[");
					for (int32 Corner = 0; Corner < 3; ++Corner)
					{
						const FVector2f& UV = Triangle.UVs[Corner][Channel];
						InOut << (Corner > 0 ? ",[" : "[");
						Float(UV.X) << ',';
						Float(UV.Y) << ']';
					}
					InOut << ']';
				}
				InOut << "]}";
			}
			InOut << ']';
		}

		/** Write the transfer inputs as reference, body, source, production, and rendered mesh arrays. */
		bool WriteTransferDump(const FString& InFilePath, TNotNull<const UStaticMesh*> InReference, TNotNull<const USkeletalMesh*> InBody, TConstArrayView<FTriangle> InSource,
			TConstArrayView<FTriangle> InProduction, TConstArrayView<FTriangle> InRendered, FText& OutError)
		{
			TAnsiStringBuilder<4096> Json;
			Json << "{\"reference\":\"" << StringCast<ANSICHAR>(*InReference->GetPathName()).Get() << "\",\"body\":\"" << StringCast<ANSICHAR>(*InBody->GetPathName()).Get() << "\",\"source\":";
			AppendDumpTriangles(Json, InSource);
			Json << ",\"production\":";
			AppendDumpTriangles(Json, InProduction);
			Json << ",\"rendered\":";
			AppendDumpTriangles(Json, InRendered);
			Json << '}';

			const TUniquePtr<FArchive> Writer(IFileManager::Get().CreateFileWriter(*InFilePath));
			if (!Writer)
			{
				OutError = FText::Format(LOCTEXT("DumpOpen", "Could not open '{0}' for writing."), FText::FromString(InFilePath));
				return false;
			}
			Writer->Serialize(const_cast<ANSICHAR*>(Json.GetData()), Json.Len());
			if (!Writer->Close())
			{
				OutError = FText::Format(LOCTEXT("DumpWrite", "Could not write '{0}'."), FText::FromString(InFilePath));
				return false;
			}
			UE_LOGF(LogCharacterTattooBuilderSurfaceDataBuilder, Display, "Wrote the transfer inputs of '%ls' to '%ls' (%d bytes)", *InBody->GetPathName(), *InFilePath, Json.Len());
			return true;
		}
	}

	FString FCharacterTattooBuilderSurfaceDataBuildReport::ToString() const
	{
		FString Result = FString::Printf(TEXT("layout %s, %d triangles (%d rendered), max position error %.6f cm, max UV0 error %.3g, max render UV0 packing difference %.3g, ")
			TEXT("%d guide boundary edges, %d islands, %d target overlaps (%d ambiguous), revision %s"),
			*LayoutId.ToString(), Triangles, RenderTriangles, MaxPositionErrorCm, MaxUV0Error, MaxRenderUV0PackingDifference,
			GuideBoundaryEdges, GuideIslands, TargetOverlaps, AmbiguousRegions, *Revision);
		if (!MappingRevision.IsEmpty())
		{
			Result += FString::Printf(TEXT("; body '%s' (%s), %d transfer triangles, coverage error %.3g, layout revision %s, mapping revision %s, %.2f s"),
				*BodyId.ToString(), bCanonical ? TEXT("canonical") : TEXT("overlay"), TransferTriangles, MaxCoverageAreaError, *LayoutRevision, *MappingRevision, TransferSeconds);
		}
		if (bGeometry)
		{
			Result += FString::Printf(TEXT("; geometry LOD %d section %d: %d vertices, %d triangles (%d ambiguous), %d components, %d boundary edges, ")
				TEXT("topology %s, geometry %s, offline %s, %.2f s"),
				GeometryLOD, GeometrySection, GeometryVertices, GeometryTriangles, AmbiguousTriangles, Components, BoundaryEdges,
				*TopologyRevision, *GeometryRevision, *PrototypeRevision, GeometrySeconds);
		}
		return Result;
	}

	bool FCharacterTattooBuilderSurfaceDataBuilder::ReadStaticMeshSource(TNotNull<const UStaticMesh*> InMesh, TArray<FTriangle>& OutTriangles, FText& OutError)
	{
		const FMeshDescription* MeshDescription = InMesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0);
		if (!MeshDescription || !Private::ReadMeshDescription(*MeshDescription, OutTriangles))
		{
			OutError = FText::Format(LOCTEXT("NoStaticSource", "Could not read the LOD0 source mesh of '{0}'."), FText::FromString(InMesh->GetPathName()));
			return false;
		}
		return true;
	}

	bool FCharacterTattooBuilderSurfaceDataBuilder::ReadSkeletalMeshSource(TNotNull<const USkeletalMesh*> InMesh, TArray<FTriangle>& OutTriangles, FText& OutError)
	{
		const FMeshDescription* MeshDescription = InMesh->HasMeshDescription(0) ? InMesh->GetMeshDescription(0) : nullptr;
		if (!MeshDescription || !Private::ReadMeshDescription(*MeshDescription, OutTriangles))
		{
			OutError = FText::Format(LOCTEXT("NoSkeletalSource", "Could not read the LOD0 source mesh of '{0}'."), FText::FromString(InMesh->GetPathName()));
			return false;
		}
		return true;
	}

	bool FCharacterTattooBuilderSurfaceDataBuilder::ReadSkeletalMeshRenderData(TNotNull<const USkeletalMesh*> InMesh, TArray<FTriangle>& OutTriangles, FText& OutError)
	{
		const FSkeletalMeshRenderData* RenderData = InMesh->GetResourceForRendering();
		if (!RenderData || RenderData->LODRenderData.IsEmpty())
		{
			OutError = FText::Format(LOCTEXT("NoRenderData", "'{0}' has no render data."), FText::FromString(InMesh->GetPathName()));
			return false;
		}
		const FSkeletalMeshLODRenderData& LOD = RenderData->LODRenderData[0];
		const FStaticMeshVertexBuffer& VertexBuffer = LOD.StaticVertexBuffers.StaticMeshVertexBuffer;
		const FPositionVertexBuffer& PositionBuffer = LOD.StaticVertexBuffers.PositionVertexBuffer;
		if (!VertexBuffer.GetAllowCPUAccess() || !PositionBuffer.GetAllowCPUAccess() || VertexBuffer.GetNumVertices() == 0)
		{
			OutError = FText::Format(LOCTEXT("NoCPURenderData", "The LOD0 render data of '{0}' is not CPU-accessible."), FText::FromString(InMesh->GetPathName()));
			return false;
		}

		TArray<uint32> Indices;
		LOD.MultiSizeIndexContainer.GetIndexBuffer(Indices);
		const uint32 NumTexCoords = VertexBuffer.GetNumTexCoords();
		OutTriangles.Reset(Indices.Num() / 3);
		for (int32 Index = 0; Index + 2 < Indices.Num(); Index += 3)
		{
			FTriangle& Triangle = OutTriangles.AddDefaulted_GetRef();
			for (int32 Corner = 0; Corner < 3; ++Corner)
			{
				const uint32 Vertex = Indices[Index + Corner];
				Triangle.Positions[Corner] = FVector3d(PositionBuffer.VertexPosition(Vertex));
				for (uint32 Channel = 0; Channel < NumTexCoords; ++Channel)
				{
					Triangle.UVs[Corner].Add(VertexBuffer.GetVertexUV(Vertex, Channel));
				}
			}
		}
		return true;
	}

	bool FCharacterTattooBuilderSurfaceDataBuilder::ValidatePair(TConstArrayView<FTriangle> InReference, TConstArrayView<FTriangle> InProduction,
		TConstArrayView<FTriangle> InRendered, TArray<FVector2f>& OutSourceUVs, TArray<FVector2f>& OutTargetUVs,
		FCharacterTattooBuilderSurfaceDataBuildReport& OutReport, FText& OutError)
	{
		using namespace Private;

		if (InReference.Num() != InProduction.Num())
		{
			OutError = FText::Format(LOCTEXT("CountDiffers", "Reference/body triangle count differs ({0} vs {1})."), InReference.Num(), InProduction.Num());
			return false;
		}

		auto HasChannel = [](TConstArrayView<FTriangle> InTriangles, int32 InChannel)
		{
			for (const FTriangle& Triangle : InTriangles)
			{
				for (int32 Corner = 0; Corner < 3; ++Corner)
				{
					if (!Triangle.UVs[Corner].IsValidIndex(InChannel))
					{
						return false;
					}
				}
			}
			return true;
		};
		if (!HasChannel(InReference, 0) || !HasChannel(InProduction, 0) || !HasChannel(InRendered, 0))
		{
			OutError = LOCTEXT("NoUV0", "The reference, body source, and body render data must each have UV0 on every triangle.");
			return false;
		}
		if (InRendered.Num() != InReference.Num())
		{
			OutError = FText::Format(LOCTEXT("RenderTriangleCountMismatch", "Reference/rendered triangle count differs ({0} vs {1})."), InReference.Num(), InRendered.Num());
			return false;
		}

		FTriangleLookup ByPosition = IndexByCentroid(InProduction);
		FTriangleLookup RenderByPosition = IndexByCentroid(InRendered);

		double MaxPosition = 0.0;
		double MaxUV = 0.0;
		double MaxRenderUV = 0.0;
		OutSourceUVs.Reset(InReference.Num() * 3);
		OutTargetUVs.Reset(InReference.Num() * 3);
		for (int32 ReferenceIndex = 0; ReferenceIndex < InReference.Num(); ++ReferenceIndex)
		{
			const FTriangle& Reference = InReference[ReferenceIndex];
			if (Reference.UVs[0].Num() < 2 || Reference.UVs[1].Num() < 2 || Reference.UVs[2].Num() < 2)
			{
				OutError = LOCTEXT("NoTattooUV", "The reference is missing TattooUV channel 1.");
				return false;
			}

			FMatch Match;
			FMatch RenderMatch;
			if (!MatchTriangle(Reference, ReferenceIndex, InProduction, ByPosition, SourceUVTolerance, Match, OutError)
				|| !MatchTriangle(Reference, ReferenceIndex, InRendered, RenderByPosition, RenderUVTolerance, RenderMatch, OutError))
			{
				return false;
			}

			const FTriangle& Candidate = InProduction[Match.Triangle];
			const FTriangle& RenderCandidate = InRendered[RenderMatch.Triangle];
			for (int32 Corner = 0; Corner < 3; ++Corner)
			{
				const int32 Other = Match.Order[Corner];
				const int32 RenderCorner = RenderMatch.Order[Corner];
				MaxPosition = FMath::Max(MaxPosition, FVector3d::Distance(Reference.Positions[Corner], Candidate.Positions[Other]));
				MaxPosition = FMath::Max(MaxPosition, FVector3d::Distance(Reference.Positions[Corner], RenderCandidate.Positions[RenderCorner]));

				const FVector2f& UV0 = Candidate.UVs[Other][0];
				const FVector2f& ReferenceUV0 = Reference.UVs[Corner][0];
				MaxUV = FMath::Max(MaxUV, FMath::Max(FMath::Abs(double(UV0.X) - double(ReferenceUV0.X)), FMath::Abs(double(UV0.Y) - double(ReferenceUV0.Y))));

				const FVector2f& TattooUV = Reference.UVs[Corner][1];
				if (!IsUnitUV(UV0.X) || !IsUnitUV(UV0.Y) || !IsUnitUV(TattooUV.X) || !IsUnitUV(TattooUV.Y))
				{
					OutError = FText::Format(LOCTEXT("OutsideAtlas", "UV coordinates of reference triangle {0} are outside the supported unit atlas."), ReferenceIndex);
					return false;
				}
				OutSourceUVs.Add(TattooUV);

				// The actual packed render buffer, never precision inferred from build settings.
				const FVector2f& RenderedUV0 = RenderCandidate.UVs[RenderCorner][0];
				MaxRenderUV = FMath::Max(MaxRenderUV, FMath::Max(FMath::Abs(double(UV0.X) - double(RenderedUV0.X)), FMath::Abs(double(UV0.Y) - double(RenderedUV0.Y))));
				OutTargetUVs.Add(RenderedUV0);
			}
		}

		OutReport.Triangles = InReference.Num();
		OutReport.RenderTriangles = InRendered.Num();
		OutReport.MaxPositionErrorCm = MaxPosition;
		OutReport.MaxUV0Error = MaxUV;
		OutReport.MaxRenderUV0PackingDifference = MaxRenderUV;
		if (MaxPosition > PositionToleranceCm || MaxUV > SourceUVTolerance)
		{
			OutError = FText::Format(LOCTEXT("Tolerance", "Reference/body correspondence exceeds tolerance (position {0} cm, UV0 {1})."),
				FText::AsNumber(MaxPosition), FText::AsNumber(MaxUV));
			return false;
		}
		return true;
	}

	void FCharacterTattooBuilderSurfaceDataBuilder::FindAmbiguousRegions(TConstArrayView<FVector2f> InSourceUVs, TConstArrayView<FVector2f> InTargetUVs,
		TArray<FBox2f>& OutRegions, int32& OutOverlapCount)
	{
		Private::FindAmbiguousRegionsDouble(Private::ToDouble(InSourceUVs), Private::ToDouble(InTargetUVs), OutRegions, OutOverlapCount);
	}

	bool FCharacterTattooBuilderSurfaceDataBuilder::BuildGuideEdges(TConstArrayView<FVector2f> InTriangleUVs, TArray<FVector2f>& OutBoundaryEdges,
		int32& OutIslands, FText& OutError)
	{
		using FKey = TPair<int64, int64>;
		auto MakeKey = [](const FVector2f& InUV)
		{
			return FKey(static_cast<int64>(FMath::RoundHalfToEven(double(InUV.X) * 1000000.0)), static_cast<int64>(FMath::RoundHalfToEven(double(InUV.Y) * 1000000.0)));
		};
		struct FEdge
		{
			int32 Count = 0;
			FVector2f A;
			FVector2f B;
		};

		OutBoundaryEdges.Reset();
		OutIslands = 0;
		if (InTriangleUVs.Num() % 3 != 0)
		{
			OutError = LOCTEXT("GuideCorners", "A guide triangle must have three corners.");
			return false;
		}

		// Keep edge indices in first-seen order for deterministic output.
		TMap<TPair<FKey, FKey>, int32> EdgeIndex;
		TArray<FEdge> Edges;
		TMap<FKey, TSet<FKey>> Adjacency;
		for (int32 Start = 0; Start < InTriangleUVs.Num(); Start += 3)
		{
			FKey Keys[3];
			for (int32 Corner = 0; Corner < 3; ++Corner)
			{
				const FVector2f& UV = InTriangleUVs[Start + Corner];
				if (!Private::IsUnitUV(UV.X) || !Private::IsUnitUV(UV.Y))
				{
					OutError = LOCTEXT("GuideRange", "Guide coordinates must be finite, unit-atlas UVs.");
					return false;
				}
				Keys[Corner] = MakeKey(UV);
			}
			for (int32 Corner = 0; Corner < 3; ++Corner)
			{
				Adjacency.FindOrAdd(Keys[Corner]).Append({ Keys[0], Keys[1], Keys[2] });

				const int32 Next = (Corner + 1) % 3;
				const FKey& KA = Keys[Corner];
				const FKey& KB = Keys[Next];
				if (KA == KB)
				{
					continue;
				}
				const bool bOrdered = KA.Key != KB.Key ? KA.Key < KB.Key : KA.Value < KB.Value;
				const TPair<FKey, FKey> EdgeKey = bOrdered ? TPair<FKey, FKey>(KA, KB) : TPair<FKey, FKey>(KB, KA);
				int32* Found = EdgeIndex.Find(EdgeKey);
				if (!Found)
				{
					Found = &EdgeIndex.Add(EdgeKey, Edges.Num());
					Edges.Add(FEdge{ 0, InTriangleUVs[Start + Corner], InTriangleUVs[Start + Next] });
				}
				++Edges[*Found].Count;
			}
		}

		for (const FEdge& Edge : Edges)
		{
			if (Edge.Count == 1)
			{
				OutBoundaryEdges.Add(Edge.A);
				OutBoundaryEdges.Add(Edge.B);
			}
		}

		// Islands (guides.validate_preparation): connected components of rounded UV vertices.
		TSet<FKey> Remaining;
		for (const TPair<FKey, TSet<FKey>>& Pair : Adjacency)
		{
			Remaining.Add(Pair.Key);
		}
		while (!Remaining.IsEmpty())
		{
			++OutIslands;
			TArray<FKey> Pending;
			{
				const FKey First = *Remaining.CreateConstIterator();
				Remaining.Remove(First);
				Pending.Add(First);
			}
			while (!Pending.IsEmpty())
			{
				const FKey Vertex = Pending.Pop(EAllowShrinking::No);
				for (const FKey& Neighbour : Adjacency.FindChecked(Vertex))
				{
					if (Remaining.Remove(Neighbour) > 0)
					{
						Pending.Add(Neighbour);
					}
				}
			}
		}
		return true;
	}

	FString FCharacterTattooBuilderSurfaceDataBuilder::FormatPythonFloat(const double InValue)
	{
		if (!FMath::IsFinite(InValue))
		{
			return FMath::IsNaN(InValue) ? TEXT("NaN") : (InValue > 0.0 ? TEXT("Infinity") : TEXT("-Infinity"));
		}
		if (InValue == 0.0)
		{
			return (1.0 / InValue) < 0.0 ? TEXT("-0.0") : TEXT("0.0");
		}

		// The shortest correctly rounded scientific form that reads back as the same double (Python's repr digits).
		ANSICHAR Buffer[64];
		for (int32 Precision = 0; Precision <= 17; ++Precision)
		{
			FCStringAnsi::Snprintf(Buffer, UE_ARRAY_COUNT(Buffer), "%.*e", Precision, InValue);
			if (FCStringAnsi::Atod(Buffer) == InValue)
			{
				break;
			}
		}

		const FString Scientific(Buffer);
		const bool bNegative = Scientific.StartsWith(TEXT("-"));
		int32 ExponentAt = INDEX_NONE;
		Scientific.FindChar(TEXT('e'), ExponentAt);
		const FString Mantissa = Scientific.Mid(bNegative ? 1 : 0, ExponentAt - (bNegative ? 1 : 0));
		const int32 Exponent = FCString::Atoi(*Scientific.Mid(ExponentAt + 1));
		FString Digits = Mantissa.Replace(TEXT("."), TEXT(""));
		while (Digits.Len() > 1 && Digits.EndsWith(TEXT("0")))
		{
			Digits.LeftChopInline(1);
		}

		// float_repr_style 'short' with 'r': positional when -4 < decpt <= 16, otherwise exponent notation.
		const int32 DecimalPoint = Exponent + 1;
		FString Result = bNegative ? TEXT("-") : TEXT("");
		if (DecimalPoint > -4 && DecimalPoint <= 16)
		{
			if (DecimalPoint <= 0)
			{
				Result += TEXT("0.") + FString::ChrN(-DecimalPoint, TEXT('0')) + Digits;
			}
			else if (DecimalPoint >= Digits.Len())
			{
				Result += Digits + FString::ChrN(DecimalPoint - Digits.Len(), TEXT('0')) + TEXT(".0");
			}
			else
			{
				Result += Digits.Left(DecimalPoint) + TEXT(".") + Digits.Mid(DecimalPoint);
			}
		}
		else
		{
			Result += Digits.Left(1);
			if (Digits.Len() > 1)
			{
				Result += TEXT(".") + Digits.Mid(1);
			}
			Result += FString::Printf(TEXT("e%c%02d"), Exponent < 0 ? TEXT('-') : TEXT('+'), FMath::Abs(Exponent));
		}
		return Result;
	}

	FString FCharacterTattooBuilderSurfaceDataBuilder::ComputeRevision(TConstArrayView<FVector2f> InSourceUVs, TConstArrayView<FVector2f> InTargetUVs)
	{
		// float -> double is exact, so the digest is the one of the float values (FormatPythonFloat formats doubles).
		return Private::ComputeRevisionDouble(Private::ToDouble(InSourceUVs), Private::ToDouble(InTargetUVs));
	}

	bool FCharacterTattooBuilderSurfaceDataBuilder::Build(TNotNull<const UStaticMesh*> InReference, TNotNull<const USkeletalMesh*> InBody, TNotNull<UCharacterTattooBuilderSurfaceData*> OutData,
		FCharacterTattooBuilderSurfaceDataBuildReport& OutReport, FText& OutError)
	{
		FCharacterTattooBuilderSurfaceDataBuildOptions Options;
		Options.Reference = InReference;
		Options.Body = InBody;
		Options.bTransfer = true;
		Options.bGeometry = false;
		return Build(Options, OutData, OutReport, OutError);
	}

	bool FCharacterTattooBuilderSurfaceDataBuilder::Build(const FCharacterTattooBuilderSurfaceDataBuildOptions& InOptions, TNotNull<UCharacterTattooBuilderSurfaceData*> OutData,
		FCharacterTattooBuilderSurfaceDataBuildReport& OutReport, FText& OutError)
	{
		if (!InOptions.Body)
		{
			OutError = LOCTEXT("NoBody", "The surface data build needs a body (or face) skeletal mesh.");
			return false;
		}
		if (!InOptions.bTransfer && !InOptions.bGeometry)
		{
			OutError = LOCTEXT("NothingToBuild", "The surface data build has nothing to do: enable the transfer part, the geometry part or both.");
			return false;
		}
		if (InOptions.bTransfer && !InOptions.Reference)
		{
			OutError = LOCTEXT("NoReference", "The UV transfer part needs the dual-UV reference static mesh.");
			return false;
		}

		OutReport.BodyId = InOptions.BodyId;
		if (InOptions.bTransfer)
		{
			const double Start = FPlatformTime::Seconds();
			if (!BuildTransfer(InOptions, OutData, OutReport, OutError))
			{
				return false;
			}
			OutReport.TransferSeconds = FPlatformTime::Seconds() - Start;
		}
		if (InOptions.bGeometry)
		{
			const double Start = FPlatformTime::Seconds();
			if (!FCharacterTattooBuilderSurfaceGeometryBuilder::Build(InOptions.Body, InOptions.LOD, InOptions.Section, OutData, OutReport, OutError))
			{
				return false;
			}
			OutReport.GeometrySeconds = FPlatformTime::Seconds() - Start;

			if (!InOptions.DumpJsonPath.IsEmpty())
			{
				// The transfer dump owns DumpJsonPath when both parts run; the geometry dump then goes next to it.
				const FString GeometryDumpPath = InOptions.bTransfer ? FPaths::GetBaseFilename(InOptions.DumpJsonPath, /*bRemovePath*/ false) + TEXT("_geometry.json") : InOptions.DumpJsonPath;
				FText DumpError;
				if (!FCharacterTattooBuilderSurfaceGeometryBuilder::WriteDumpJson(OutData, InOptions.Body->GetPathName(), GeometryDumpPath, DumpError))
				{
					UE_LOGF(LogCharacterTattooBuilderSurfaceDataBuilder, Warning, "Geometry dump '%ls' not written: %ls", *GeometryDumpPath, *DumpError.ToString());
				}
			}
		}
		if (!InOptions.BodyId.IsNone())
		{
			OutData->BodyId = InOptions.BodyId;
		}
		return true;
	}

	bool FCharacterTattooBuilderSurfaceDataBuilder::BuildTransfer(const FCharacterTattooBuilderSurfaceDataBuildOptions& InOptions, TNotNull<UCharacterTattooBuilderSurfaceData*> OutData,
		FCharacterTattooBuilderSurfaceDataBuildReport& OutReport, FText& OutError)
	{
		if (!InOptions.Reference || !InOptions.Body)
		{
			OutError = LOCTEXT("TransferInputs", "The UV transfer part needs the reference static mesh and the body skeletal mesh.");
			return false;
		}
		const bool bCanonical = !InOptions.Canonical || InOptions.Canonical == InOptions.Body;
		OutReport.bCanonical = bCanonical;

		TArray<FTriangle> Reference;
		TArray<FTriangle> Production;
		TArray<FTriangle> Rendered;
		if (!ReadStaticMeshSource(InOptions.Reference, Reference, OutError)
			|| !ReadSkeletalMeshSource(InOptions.Body, Production, OutError)
			|| !ReadSkeletalMeshRenderData(InOptions.Body, Rendered, OutError))
		{
			return false;
		}
		if (!InOptions.DumpJsonPath.IsEmpty())
		{
			// Optional transfer-input dump for offline inspection; a write failure does not fail the build.
			FText DumpError;
			if (!Private::WriteTransferDump(InOptions.DumpJsonPath, InOptions.Reference, InOptions.Body, Reference, Production, Rendered, DumpError))
			{
				UE_LOGF(LogCharacterTattooBuilderSurfaceDataBuilder, Warning, "Transfer dump '%ls' not written: %ls", *InOptions.DumpJsonPath, *DumpError.ToString());
			}
		}

		TArray<FVector2f> SourceUVs;
		TArray<FVector2f> TargetUVs;
		TArray<FBox2f> AmbiguousRegions;
		if (bCanonical)
		{
			// Canonical pair (reference.validate_pair, body == BODY): one transfer triangle per reference triangle.
			if (!ValidatePair(Reference, Production, Rendered, SourceUVs, TargetUVs, OutReport, OutError))
			{
				return false;
			}
			FindAmbiguousRegions(SourceUVs, TargetUVs, AmbiguousRegions, OutReport.TargetOverlaps);
			OutReport.Revision = ComputeRevision(SourceUVs, TargetUVs);

			// The layout and mapping revisions are the canonical corner digest.
			OutReport.LayoutRevision = OutReport.Revision;
			OutReport.MappingRevision = OutReport.Revision;
			OutReport.TransferTriangles = SourceUVs.Num() / 3;
		}
		else
		{
			// reference.validate_pair, body != BODY: the canonical pair gives the shared authoring revision...
			{
				TArray<FTriangle> CanonicalProduction;
				TArray<FTriangle> CanonicalRendered;
				if (!ReadSkeletalMeshSource(InOptions.Canonical, CanonicalProduction, OutError)
					|| !ReadSkeletalMeshRenderData(InOptions.Canonical, CanonicalRendered, OutError))
				{
					return false;
				}
				TArray<FVector2f> CanonicalSource;
				TArray<FVector2f> CanonicalTarget;
				FCharacterTattooBuilderSurfaceDataBuildReport CanonicalReport;
				if (!ValidatePair(Reference, CanonicalProduction, CanonicalRendered, CanonicalSource, CanonicalTarget, CanonicalReport, OutError))
				{
					OutError = FText::Format(LOCTEXT("CanonicalPairFailed", "The canonical body '{0}' does not match the reference: {1}"),
						FText::FromString(InOptions.Canonical->GetPathName()), OutError);
					return false;
				}
				OutReport.LayoutRevision = ComputeRevision(CanonicalSource, CanonicalTarget);
			}

			// ...then the body's own triangulation is overlaid on the reference's (uv_correspondence).
			TArray<FVector2d> Diffuse;
			TArray<FVector2d> Tattoo;
			TArray<FVector2d> BodyDiffuse;
			if (!Private::GetChannel(Reference, 0, Diffuse) || !Private::GetChannel(Reference, 1, Tattoo))
			{
				OutError = LOCTEXT("NoTattooUV", "The reference is missing TattooUV channel 1.");
				return false;
			}
			if (!Private::GetChannel(Production, 0, BodyDiffuse))
			{
				OutError = FText::Format(LOCTEXT("NoBodyUV0", "The body '{0}' has a triangle without UV0."), FText::FromString(InOptions.Body->GetPathName()));
				return false;
			}

			FTransferLayoutReport Layout;
			TArray<FVector2d> Packed;
			TArray<FVector2d> Source;
			TArray<FVector2d> Target;
			if (!RenderedCorners(Production, Rendered, Packed, Layout, OutError)
				|| !TransferLayout(Diffuse, Tattoo, BodyDiffuse, Packed, Source, Target, Layout, OutError))
			{
				return false;
			}

			// Compute the digest from double-precision values before narrowing them to the stored floats.
			OutReport.Revision = Private::ComputeRevisionDouble(Source, Target);
			OutReport.MappingRevision = OutReport.Revision;
			OutReport.Triangles = Reference.Num();
			OutReport.RenderTriangles = Rendered.Num();
			OutReport.MaxPositionErrorCm = Layout.MaxRenderPositionError;
			OutReport.MaxRenderUV0PackingDifference = Layout.MaxRenderUVError;
			OutReport.MaxRenderPositionError = Layout.MaxRenderPositionError;
			OutReport.MaxRenderUVError = Layout.MaxRenderUVError;
			OutReport.TransferTriangles = Layout.TransferTriangles;
			OutReport.MaxCoverageAreaError = Layout.MaxCoverageAreaError;
			OutReport.ReferenceSourceOverlapCount = Layout.ReferenceSourceOverlapCount;
			OutReport.BodySourceOverlapCount = Layout.BodySourceOverlapCount;

			// Ambiguous regions on the doubles (reference report 'target_overlaps'), kept in TattooUV like the canonical path.
			Private::FindAmbiguousRegionsDouble(Source, Target, AmbiguousRegions, OutReport.TargetOverlaps);

			SourceUVs.Reserve(Source.Num());
			TargetUVs.Reserve(Target.Num());
			for (int32 Index = 0; Index < Source.Num(); ++Index)
			{
				SourceUVs.Add(FVector2f(Source[Index]));
				TargetUVs.Add(FVector2f(Target[Index]));
			}
		}
		OutReport.AmbiguousRegions = AmbiguousRegions.Num();
		OutReport.LayoutId = FortBodyLayoutId;

		// The canvas guide and the authoring triangles are the canonical reference's TattooUV (guides.prepare), the same for every body.
		TArray<FVector2f> GuideTriangles;
		GuideTriangles.Reserve(Reference.Num() * 3);
		for (const FTriangle& Triangle : Reference)
		{
			for (int32 Corner = 0; Corner < 3; ++Corner)
			{
				if (Triangle.UVs[Corner].Num() < 2)
				{
					OutError = LOCTEXT("NoTattooUV", "The reference is missing TattooUV channel 1.");
					return false;
				}
				GuideTriangles.Add(Triangle.UVs[Corner][1]);
			}
		}
		TArray<FVector2f> GuideEdges;
		if (!BuildGuideEdges(GuideTriangles, GuideEdges, OutReport.GuideIslands, OutError))
		{
			return false;
		}
		OutReport.GuideBoundaryEdges = GuideEdges.Num() / 2;

		OutData->Revision = OutReport.Revision;
		OutData->LayoutId = OutReport.LayoutId;
		OutData->LayoutRevision = OutReport.LayoutRevision;
		OutData->MappingRevision = OutReport.MappingRevision;
		OutData->TransferSourceUVs = MoveTemp(SourceUVs);
		OutData->TransferTargetUVs = MoveTemp(TargetUVs);
		OutData->AmbiguousTargetRegions = MoveTemp(AmbiguousRegions);
		OutData->GuideEdges = MoveTemp(GuideEdges);
		OutData->AuthoringTriangleUVs = MoveTemp(GuideTriangles);
		return true;
	}
}

#undef LOCTEXT_NAMESPACE
