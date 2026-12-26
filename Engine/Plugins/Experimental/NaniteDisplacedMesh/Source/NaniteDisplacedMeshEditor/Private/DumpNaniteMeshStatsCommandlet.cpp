// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "DumpNaniteMeshStatsCommandlet.h"

#include "Dom/JsonObject.h"
#include "Engine/Level.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetAsyncCompileUtils.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSourceData.h"
#include "Engine/Texture2D.h"
#include "MeshDescription.h"
#include "StaticMeshAttributes.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "LandscapeNaniteComponent.h"
#include "LandscapeProxy.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Nanite/NaniteMeshDataStats.h"
#include "NaniteDisplacedMesh.h"
#include "ProfilingDebugging/ResourceSize.h"
#include "RHIShaderPlatform.h"
#include "Rendering/NaniteResources.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkinnedAssetCompiler.h"
#include "StaticMeshBuild/StaticMeshBuildEvents.h"
#include "StaticMeshDerivedData.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineRenderData.h"
#include "StaticMeshNaniteBuildData.h"
#include "StaticMeshNaniteData.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "StaticMeshResources.h"
#include "UObject/Package.h"
#include "UObject/UObjectHash.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(DumpNaniteMeshStatsCommandlet)

DEFINE_LOG_CATEGORY_STATIC(LogDumpNaniteMeshStats, Log, All);

namespace UE::NaniteDisplacedMesh::Private::DumpMeshStats
{
	//---------------------------------------------------------------------------------------------
	// Args
	//---------------------------------------------------------------------------------------------

	struct FCommandletArgs
	{
		TArray<FString> Packages;
		FString OutDir;
		FString PlatformName; // Empty => running platform.

		// Merge mode (no asset is built): re-emit one combined report from existing per-run CSVs.
		TArray<FString> MergeInputs; // explicit nanite_mesh_stats.csv paths (-MergeInput=, repeatable)
		FString MergeDir;            // directory scanned for */nanite_mesh_stats.csv (-MergeDir=)
		bool bResolveNames = false;  // -ResolveNames: during merge, load each displaced mesh (no build)
		                             // to fill base_mesh/displacement_maps missing from older CSVs.
	};

	static bool ParseArgs(const FString& FullCommandLine, FCommandletArgs& OutArgs)
	{
		TArray<FString> Tokens;
		TArray<FString> Switches;
		UCommandlet::ParseCommandLine(*FullCommandLine, Tokens, Switches);

		FString SinglePackage;
		FString PackageListPath;
		FString MergeInput;
		for (const FString& Switch : Switches)
		{
			if (FParse::Value(*Switch, TEXT("Package="), SinglePackage))
			{
				OutArgs.Packages.Add(SinglePackage);
			}
			else if (FParse::Value(*Switch, TEXT("PackageList="), PackageListPath))
			{
				// One package path per line. Blank lines and lines beginning with '#' are skipped.
				FString ListContent;
				if (!FFileHelper::LoadFileToString(ListContent, *PackageListPath))
				{
					UE_LOGF(LogDumpNaniteMeshStats, Error, "Could not read -PackageList file: %ls", *PackageListPath);
					return false;
				}
				TArray<FString> Lines;
				ListContent.ParseIntoArrayLines(Lines, /*bCullEmpty=*/ true);
				for (FString& Line : Lines)
				{
					Line.TrimStartAndEndInline();
					if (Line.IsEmpty() || Line.StartsWith(TEXT("#")))
					{
						continue;
					}
					OutArgs.Packages.Add(MoveTemp(Line));
				}
			}
			else if (FParse::Value(*Switch, TEXT("MergeInput="), MergeInput))
			{
				OutArgs.MergeInputs.Add(MergeInput);
			}
			else if (FParse::Value(*Switch, TEXT("MergeDir="), OutArgs.MergeDir))
			{
			}
			else if (Switch.Equals(TEXT("ResolveNames"), ESearchCase::IgnoreCase))
			{
				OutArgs.bResolveNames = true;
			}
			else if (FParse::Value(*Switch, TEXT("OutDir="), OutArgs.OutDir))
			{
			}
			else if (FParse::Value(*Switch, TEXT("Platform="), OutArgs.PlatformName))
			{
			}
		}

		const bool bMergeMode = !OutArgs.MergeInputs.IsEmpty() || !OutArgs.MergeDir.IsEmpty();
		if (!bMergeMode && OutArgs.Packages.IsEmpty())
		{
			UE_LOGF(LogDumpNaniteMeshStats, Error,
				"No packages specified. Pass -Package=/Game/... or -PackageList=foo.txt "
				"(or use merge mode: -MergeDir=<dir> / -MergeInput=<csv>).");
			return false;
		}
		if (OutArgs.OutDir.IsEmpty())
		{
			UE_LOGF(LogDumpNaniteMeshStats, Error, "-OutDir= is required (writes nanite_mesh_stats.{csv,json,html})");
			return false;
		}
		return true;
	}

	// Warn when the run won't force fresh static and displaced builds (-DDC=Cold): those read the byte
	// breakdown from the cache, where pre-feature entries report stats_populated=false with zero byte
	// columns. Skeletal meshes are always rebuilt; runtime/fallback/LOD stats populate regardless.
	static void WarnIfNoForcedRebuild()
	{
		const TCHAR* CmdLine = FCommandLine::Get();
		const bool bColdDDC = FCString::Stristr(CmdLine, TEXT("-DDC=Cold")) != nullptr
			|| FCString::Stristr(CmdLine, TEXT("-DDC=\"Cold\"")) != nullptr;
		if (!bColdDDC)
		{
			UE_LOGF(LogDumpNaniteMeshStats, Warning,
				"-DDC=Cold is NOT set. The per-category byte breakdown reflects whatever is already in "
				"the DDC: meshes built before this feature shipped report stats_populated=false with "
				"all-zero byte columns. Re-invoke with -DDC=Cold to force a genuine rebuild of every mesh "
				"and populate the byte stats (static and displaced; skeletal meshes are always rebuilt). "
				"Runtime stats, fallback type and LOD info are populated regardless. Note: -DDC-Verify forces displaced-mesh rebuilds only, "
				"not static, so it does NOT reliably populate static byte stats.");
		}
	}

	// Base-mesh geometry facts used by the displaced-mesh content review.
	struct FBaseMeshInfo
	{
		int32 MaskRegions = -1; // highest referenced displacement region index + 1; -1 = unavailable
		int32 Triangles = -1;   // base mesh source triangle count (pre-displacement input geometry)
	};

	// Reads the base mesh's source mesh description once (hi-res if present, else LOD0) for its triangle
	// count and displacement-region count. The algorithm picks a map per triangle via
	// floor(UV[MaskUVChannel].X) (NaniteDisplacedMeshAlgo.cpp), so MaskRegions = highest referenced index
	// + 1; comparing it to the map count reveals dead maps (more maps) or flat regions (fewer). -1 = N/A.
#if WITH_EDITOR
	static FBaseMeshInfo ComputeBaseMeshInfo(UStaticMesh* Base, int32 MaskUVChannel)
	{
		FBaseMeshInfo Info;
		if (!Base || !Base->GetPartial<FStaticMeshEditorData>().IsMeshDescriptionValid(0))
		{
			return Info;
		}
		FStaticMeshSourceModel& SourceModel = Base->GetPartial<FStaticMeshEditorData>().IsHiResMeshDescriptionValid()
			? Base->GetPartial<FStaticMeshEditorData>().GetHiResSourceModel() : Base->GetPartial<FStaticMeshEditorData>().GetSourceModel(0);

		FMeshDescription MeshDescription;
		if (!SourceModel.CloneMeshDescription(MeshDescription))
		{
			return Info;
		}

		Info.Triangles = MeshDescription.Triangles().Num();

		FStaticMeshConstAttributes Attributes(MeshDescription);
		TVertexInstanceAttributesConstRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
		const int32 NumChannels = UVs.IsValid() ? UVs.GetNumChannels() : 0;

		int32 MaxIndex = 0;
		bool bAny = false;
		for (const FVertexInstanceID VertexInstanceID : MeshDescription.VertexInstances().GetElementIDs())
		{
			const float X = (MaskUVChannel >= 0 && MaskUVChannel < NumChannels)
				? UVs.Get(VertexInstanceID, MaskUVChannel).X : 0.0f;
			int32 Index = FMath::FloorToInt(X);
			if (Index < 0)
			{
				Index = 0;
			}
			MaxIndex = FMath::Max(MaxIndex, Index);
			bAny = true;
		}
		Info.MaskRegions = bAny ? (MaxIndex + 1) : 1;
		return Info;
	}
#else
	static FBaseMeshInfo ComputeBaseMeshInfo(UStaticMesh*, int32) { return FBaseMeshInfo(); }
#endif

	//---------------------------------------------------------------------------------------------
	// Stat model
	//---------------------------------------------------------------------------------------------

	enum class EFallbackType : uint8
	{
		DisplacedMesh,     // UNaniteDisplacedMesh: LOD0 is the source, no fallback concept.
		Landscape,         // Landscape Nanite component.
		HiResSource,       // Static mesh whose Nanite came from a separate hi-res source model.
		FullFallback,      // Fallback is ~100% triangles (no reduced geometry).
		ReducedFallback,   // Fallback is a distinct simplified mesh (extra geometry).
		NoFallback,        // Nanite static mesh with no renderable non-Nanite LOD0.
		StaticNonNanite,   // UStaticMesh without built Nanite data (classic LOD chain; LOD0 is the render path).
		SkeletalNanite,    // USkeletalMesh with built Nanite data (LOD0-only Nanite).
		SkeletalNonNanite, // USkeletalMesh without built Nanite data (classic GPU-skinned LODs).
		Unknown,
	};

	static const TCHAR* LexFallbackType(EFallbackType P)
	{
		switch (P)
		{
		case EFallbackType::DisplacedMesh:     return TEXT("DisplacedMesh");
		case EFallbackType::Landscape:         return TEXT("Landscape");
		case EFallbackType::HiResSource:       return TEXT("HiResSource");
		case EFallbackType::FullFallback:      return TEXT("FullFallback");
		case EFallbackType::ReducedFallback:   return TEXT("ReducedFallback");
		case EFallbackType::NoFallback:        return TEXT("NoFallback");
		case EFallbackType::StaticNonNanite:   return TEXT("StaticNonNanite");
		case EFallbackType::SkeletalNanite:    return TEXT("SkeletalNanite");
		case EFallbackType::SkeletalNonNanite: return TEXT("SkeletalNonNanite");
		default:                                     return TEXT("Unknown");
		}
	}

	//---------------------------------------------------------------------------------------------
	// Mesh kind (top-level asset classification, orthogonal to the Nanite-vs-non-Nanite split)
	//---------------------------------------------------------------------------------------------

	enum class EMeshKind : uint8
	{
		StaticMesh,
		NaniteDisplacedMesh,
		SkeletalMesh,
		Unknown,
	};

	static const TCHAR* LexMeshKind(EMeshKind K)
	{
		switch (K)
		{
		case EMeshKind::StaticMesh:          return TEXT("StaticMesh");
		case EMeshKind::NaniteDisplacedMesh: return TEXT("NaniteDisplacedMesh");
		case EMeshKind::SkeletalMesh:        return TEXT("SkeletalMesh");
		default:                             return TEXT("Unknown");
		}
	}

	static const TCHAR* LexFallbackTarget(ENaniteFallbackTarget T)
	{
		switch (T)
		{
		case ENaniteFallbackTarget::Auto:             return TEXT("Auto");
		case ENaniteFallbackTarget::PercentTriangles: return TEXT("PercentTriangles");
		case ENaniteFallbackTarget::RelativeError:    return TEXT("RelativeError");
		default:                                      return TEXT("Unknown");
		}
	}

	static const TCHAR* LexGenerateFallback(ENaniteGenerateFallback G)
	{
		switch (G)
		{
		case ENaniteGenerateFallback::PlatformDefault: return TEXT("PlatformDefault");
		case ENaniteGenerateFallback::Enabled:         return TEXT("Enabled");
		default:                                       return TEXT("Unknown");
		}
	}

	// Non-Nanite per-LOD buffer stats (static meshes only).
	struct FLodBufferStats
	{
		int32  LODIndex = 0;
		uint64 ResourceSizeBytes = 0;   // FStaticMeshLODResources::GetResourceSizeEx
		uint64 BuffersSizeBytes = 0;    // FStaticMeshLODResources::BuffersSize
		uint32 NumPositionVertices = 0;
		uint64 PositionBytes = 0;
		uint32 NumTexCoords = 0;
		bool   bFullPrecisionUVs = false;
		uint64 VertexBufferBytes = 0;   // tangents + UVs (FStaticMeshVertexBuffer::GetResourceSize)
		uint32 NumColorVertices = 0;    // 0 => no vertex colors
		uint64 ColorBytes = 0;
		int32  NumIndices = 0;
		uint64 IndexBytes = 0;
		uint64 SkinWeightBytes = 0;     // skeletal meshes only (FSkinWeightVertexBuffer::GetVertexDataSize)
	};

	struct FMeshStats
	{
		// Identity.
		FString AssetPath;
		FString AssetType;      // StaticMesh / NaniteDisplacedMesh / SkeletalMesh
		FString PlatformName;
		FString Descriptor;     // e.g. landscape component descriptor, else empty
		bool    bIsLandscape = false;
		EMeshKind MeshKind = EMeshKind::Unknown;

		// Explicit Nanite-vs-non-Nanite split (populated for every mesh kind).
		bool    bIsNanite = false;         // true if built Nanite data is present (HasValidNaniteData / non-empty resources)
		uint64  NaniteGpuBytes = 0;        // total built Nanite GPU bytes (see NaniteBytesSource for how it was derived)
		FString NaniteBytesSource;         // "byte_breakdown" (populated stats) | "container_estimate" | "none"
		uint64  NonNaniteBytes = 0;        // total non-Nanite render-buffer bytes (static/skeletal LOD buffers; 0 for displaced)

		// Builder byte breakdown (may be empty if served from a pre-feature DDC record).
		bool                          bStatsPopulated = false;
		Nanite::FNaniteMeshDataStats  ByteStats;

		// Runtime FResources.
		bool   bHasNaniteResources = false;
		uint32 NumClusters = 0;
		uint32 NumInputTriangles = 0;
		uint32 NumInputVertices = 0;
		uint32 NumInputCurves = 0;
		uint32 NumRootPages = 0;
		int32  PositionPrecision = 0;
		int32  NormalPrecision = 0;
		int32  TangentPrecision = 0;
		uint32 ResourceFlags = 0;
		uint32 PersistentHash = 0;
		uint64 ContainerBytes = 0;     // manual sum (FResources::GetResourceSizeEx is not exported)
		int64  RootDataBytes = 0;      // RootData.Num()
		uint64 RootDiskBytes = 0;      // sum PageSize over root pages
		uint64 StreamingDiskBytes = 0; // sum PageSize over streaming pages
		int32  RootPageCount = 0;
		int32  StreamingPageCount = 0;

		// LOD provenance (static only).
		int32 NumSourceModels = 0;
		int32 NumLODs = 0;
		int32 NumPreAuthoredLODs = 0;
		int32 NumAutoGenLODs = 0;
		bool  bHiResSourceValid = false;

		// Fallback-type classification.
		EFallbackType FallbackType = EFallbackType::Unknown;
		bool                bHasNaniteFallbackMesh = false; // per GMaxRHIShaderPlatform (editor-emulated)
		uint64              FallbackGeometryBytes = 0;      // LOD0 vertex+index buffers

		// Nanite settings.
		bool  bNaniteEnabled = false;
		int32 SettingsPositionPrecision = 0;
		int32 SettingsNormalPrecision = 0;
		int32 SettingsTangentPrecision = 0;
		float KeepPercentTriangles = 1.0f;
		float TrimRelativeError = 0.0f;
		ENaniteGenerateFallback GenerateFallback = ENaniteGenerateFallback::PlatformDefault;
		ENaniteFallbackTarget   FallbackTarget = ENaniteFallbackTarget::Auto;
		float FallbackPercentTriangles = 1.0f;
		float FallbackRelativeError = 1.0f;
		bool  bFallbackPotentiallyReduced = false;

		// Non-Nanite data (static only).
		TArray<FLodBufferStats> Lods;
		bool bDistanceFieldPresent = false;
		bool bRayTracingProxyPresent = false;

		// Source parameters (populated only for UNaniteDisplacedMesh).
		FString BaseMeshPath;         // the UStaticMesh the displaced mesh is built from
		FString DisplacementMapsDesc; // "TexturePath@Magnitude" entries joined by ';'
		float   DisplacedRelativeError = -1.0f; // tessellation precision (lower = denser); -1 = not a displaced mesh
		int32   NumDisplacementMaps = -1;       // number of displacement map slots supplied (-1 = N/A)
		int32   BaseMeshMaskRegions = -1;       // regions the base mesh's mask-UV references; maps beyond this are dead
		int32   BaseMeshTriangles = -1;         // base mesh source triangle count (displacement input geometry)
	};

	//---------------------------------------------------------------------------------------------
	// Byte-category helpers (used by CSV/JSON flattening and by the charts)
	//---------------------------------------------------------------------------------------------

	// Ordered (label, value) list for a single page class, matching the field order of
	// Nanite::FNaniteMeshDataStatsPageClass. Used to flatten to root_/streaming_ columns.
	static TArray<TPair<const TCHAR*, uint64>> PageClassFields(const Nanite::FNaniteMeshDataStatsPageClass& P)
	{
		return {
			{ TEXT("cluster_headers"),   P.ClusterHeaders   },
			{ TEXT("material_table"),    P.MaterialTable    },
			{ TEXT("bone_influence"),    P.BoneInfluence    },
			{ TEXT("brick_data"),        P.BrickData        },
			{ TEXT("extended_data"),     P.ExtendedData     },
			{ TEXT("decode_info"),       P.DecodeInfo       },
			{ TEXT("index"),             P.Index            },
			{ TEXT("position"),          P.Position         },
			{ TEXT("attribute"),         P.Attribute        },
			{ TEXT("uvs"),               P.UVs              },
			{ TEXT("colors"),            P.Colors           },
			{ TEXT("normals"),           P.Normals          },
			{ TEXT("tangents"),          P.Tangents         },
			{ TEXT("curve_radius"),      P.CurveRadius      },
			{ TEXT("attribute_padding"), P.AttributePadding },
			{ TEXT("page_headers"),      P.PageHeaders      },
			{ TEXT("disk_bytes"),        P.DiskBytes        },
			{ TEXT("num_pages"),         (uint64)P.NumPages },
			{ TEXT("num_clusters"),      (uint64)P.NumClusters },
		};
	}

	// A proportional byte-category view of a whole mesh (root + streaming summed), used for the
	// pie / stacked-bar charts. The sub-split (UVs/Colors/Normals/Tangents/CurveRadius sums to
	// Attribute) is used INSTEAD of the aggregate Attribute value so nothing is double-counted.
	struct FCategoryValues
	{
		// Order here is the canonical chart order.
		uint64 Position = 0;
		uint64 UVs = 0;
		uint64 Colors = 0;
		uint64 Normals = 0;
		uint64 Tangents = 0;
		uint64 Index = 0;
		uint64 ClusterHeaders = 0;
		uint64 PageHeaders = 0;
		uint64 Hierarchy = 0;
		uint64 BoneInfluence = 0; // skinning bone influences (skeletal Nanite); 0 for static/displaced
		uint64 Other = 0; // MaterialTable + BrickData + ExtendedData + DecodeInfo + CurveRadius + AttributePadding

		void Accumulate(const FCategoryValues& O)
		{
			Position += O.Position;
			UVs += O.UVs;
			Colors += O.Colors;
			Normals += O.Normals;
			Tangents += O.Tangents;
			Index += O.Index;
			ClusterHeaders += O.ClusterHeaders;
			PageHeaders += O.PageHeaders;
			Hierarchy += O.Hierarchy;
			BoneInfluence += O.BoneInfluence;
			Other += O.Other;
		}

		uint64 Total() const
		{
			return Position + UVs + Colors + Normals + Tangents + Index + ClusterHeaders + PageHeaders + Hierarchy + BoneInfluence + Other;
		}

		// (label, value, cssColor) in canonical order.
		TArray<TTuple<const TCHAR*, uint64, const TCHAR*>> Ordered() const
		{
			return {
				{ TEXT("Positions"),       Position,       TEXT("#4e79a7") },
				{ TEXT("UVs"),             UVs,            TEXT("#59a14f") },
				{ TEXT("Colors"),          Colors,         TEXT("#e15759") },
				{ TEXT("Normals"),         Normals,        TEXT("#f28e2b") },
				{ TEXT("Tangents"),        Tangents,       TEXT("#edc948") },
				{ TEXT("Indices"),         Index,          TEXT("#76b7b2") },
				{ TEXT("Cluster headers"), ClusterHeaders, TEXT("#b07aa1") },
				{ TEXT("Page headers"),    PageHeaders,    TEXT("#ff9da7") },
				{ TEXT("Hierarchy"),       Hierarchy,      TEXT("#9c755f") },
				{ TEXT("Bone influence"),  BoneInfluence,  TEXT("#8cd17d") },
				{ TEXT("Other"),           Other,          TEXT("#bab0ac") },
			};
		}
	};

	static FCategoryValues CategoriesFor(const Nanite::FNaniteMeshDataStats& S)
	{
		FCategoryValues C;
		const Nanite::FNaniteMeshDataStatsPageClass& R = S.Root;
		const Nanite::FNaniteMeshDataStatsPageClass& T = S.Streaming;
		C.Position       = R.Position + T.Position;
		C.UVs            = R.UVs + T.UVs;
		C.Colors         = R.Colors + T.Colors;
		C.Normals        = R.Normals + T.Normals;
		C.Tangents       = R.Tangents + T.Tangents;
		C.Index          = R.Index + T.Index;
		C.ClusterHeaders = R.ClusterHeaders + T.ClusterHeaders;
		C.PageHeaders    = R.PageHeaders + T.PageHeaders;
		C.Hierarchy      = S.HierarchyBytes;
		C.BoneInfluence  = R.BoneInfluence + T.BoneInfluence;
		C.Other =
			(R.MaterialTable + T.MaterialTable) +
			(R.BrickData + T.BrickData) +
			(R.ExtendedData + T.ExtendedData) +
			(R.DecodeInfo + T.DecodeInfo) +
			(R.CurveRadius + T.CurveRadius) +
			(R.AttributePadding + T.AttributePadding);
		return C;
	}

	// Sum of a mesh's built Nanite GPU bytes as reported by the per-category byte breakdown
	// (root + streaming + hierarchy + all attribute sub-classes). Zero when stats are not populated.
	static uint64 NaniteBreakdownTotalBytes(const Nanite::FNaniteMeshDataStats& S)
	{
		return CategoriesFor(S).Total();
	}

	// Fills Out.bIsNanite / Out.NaniteGpuBytes / Out.NaniteBytesSource / Out.NonNaniteBytes from the
	// already-collected runtime + byte-breakdown + per-LOD buffer data. Shared by all mesh kinds so the
	// Nanite-vs-non-Nanite split is defined identically everywhere.
	static void FinalizeNaniteSplit(FMeshStats& Out)
	{
		// Built Nanite data present iff the runtime resources carry page-streaming state.
		Out.bIsNanite = Out.bHasNaniteResources;

		if (Out.bStatsPopulated)
		{
			// Preferred: the instrumented builder's exact GPU byte breakdown.
			Out.NaniteGpuBytes    = NaniteBreakdownTotalBytes(Out.ByteStats);
			Out.NaniteBytesSource = TEXT("byte_breakdown");
		}
		else if (Out.bIsNanite)
		{
			// Fallback: the summed runtime container allocations (see CollectResourceScalars).
			Out.NaniteGpuBytes    = Out.ContainerBytes;
			Out.NaniteBytesSource = TEXT("container_estimate");
		}
		else
		{
			Out.NaniteGpuBytes    = 0;
			Out.NaniteBytesSource = TEXT("none");
		}

		// Non-Nanite render buffers: sum every collected per-LOD buffer (displaced meshes have no LODs
		// and therefore report 0, being pure Nanite). SkinWeightBytes is 0 for non-skeletal LODs.
		Out.NonNaniteBytes = 0;
		for (const FLodBufferStats& L : Out.Lods)
		{
			Out.NonNaniteBytes += L.PositionBytes + L.VertexBufferBytes + L.ColorBytes + L.IndexBytes + L.SkinWeightBytes;
		}
	}

	//---------------------------------------------------------------------------------------------
	// Asset resolution (mirrors DumpNaniteFingerprint)
	//---------------------------------------------------------------------------------------------

	struct FResolvedAsset
	{
		UObject* Object = nullptr;
		FString  SourcePackagePath;
		FString  Descriptor; // empty for direct assets; "ls_<proxy>_nc<idx>" for landscape components
	};

	static void AppendLandscapeAssets(ALandscapeProxy* Proxy, const FString& PathArg, TArray<FResolvedAsset>& OutAssets)
	{
		if (!Proxy || !Proxy->IsNaniteEnabled())
		{
			return;
		}
		for (int32 i = 0; i < Proxy->NaniteComponents.Num(); ++i)
		{
			ULandscapeNaniteComponent* Comp = Proxy->NaniteComponents[i];
			if (!Comp)
			{
				continue;
			}
			UStaticMesh* Mesh = Comp->GetStaticMesh();
			if (!Mesh)
			{
				continue;
			}
			FResolvedAsset Asset;
			Asset.Object            = Mesh;
			Asset.SourcePackagePath = PathArg;
			Asset.Descriptor        = FString::Printf(TEXT("ls_%ls_nc%d"), *Proxy->GetName(), i);
			OutAssets.Add(MoveTemp(Asset));
		}
	}

	static TArray<FResolvedAsset> ResolveAssets(const FString& PathArg)
	{
		TArray<FResolvedAsset> Assets;

		FString ObjectPath = PathArg;
		if (!ObjectPath.Contains(TEXT(".")))
		{
			const FString Leaf = FPaths::GetBaseFilename(ObjectPath);
			ObjectPath = ObjectPath + TEXT(".") + Leaf;
		}

		if (UNaniteDisplacedMesh* DisplacedMesh = LoadObject<UNaniteDisplacedMesh>(nullptr, *ObjectPath))
		{
			Assets.Add({ DisplacedMesh, PathArg, FString() });
			return Assets;
		}
		if (UStaticMesh* StaticMesh = LoadObject<UStaticMesh>(nullptr, *ObjectPath))
		{
			Assets.Add({ StaticMesh, PathArg, FString() });
			return Assets;
		}
		if (USkeletalMesh* SkeletalMesh = LoadObject<USkeletalMesh>(nullptr, *ObjectPath))
		{
			Assets.Add({ SkeletalMesh, PathArg, FString() });
			return Assets;
		}

		UPackage* Package = LoadPackage(nullptr, *PathArg, LOAD_None);
		if (!Package)
		{
			return Assets;
		}

		if (UWorld* World = UWorld::FindWorldInPackage(Package))
		{
			for (ULevel* Level : World->GetLevels())
			{
				if (!Level)
				{
					continue;
				}
				for (AActor* Actor : Level->Actors)
				{
					AppendLandscapeAssets(Cast<ALandscapeProxy>(Actor), PathArg, Assets);
				}
			}
			if (!Assets.IsEmpty())
			{
				return Assets;
			}
		}

		ForEachObjectWithPackage(Package, [&Assets, &PathArg](UObject* Obj)
		{
			if (Obj->IsA<UNaniteDisplacedMesh>() || Obj->IsA<UStaticMesh>() || Obj->IsA<USkeletalMesh>())
			{
				Assets.Add({ Obj, PathArg, FString() });
				return false;
			}
			return true;
		}, EGetObjectsFlags::None);
		return Assets;
	}

	//---------------------------------------------------------------------------------------------
	// FResources scalar collection
	//---------------------------------------------------------------------------------------------

	static void CollectResourceScalars(Nanite::FResources& Res, FMeshStats& Out)
	{
		// True only when actual built Nanite data is present. GetNaniteResources() returns a
		// non-null (but empty) object for non-Nanite static meshes, so key off built page content.
		Out.bHasNaniteResources = Res.PageStreamingStates.Num() > 0;
		Out.NumClusters        = Res.NumClusters;
		Out.NumInputTriangles  = Res.NumInputTriangles;
		Out.NumInputVertices   = Res.NumInputVertices;
		Out.NumInputCurves     = Res.NumInputCurves;
		Out.NumRootPages       = Res.NumRootPages;
		Out.PositionPrecision  = Res.PositionPrecision;
		Out.NormalPrecision    = Res.NormalPrecision;
		Out.TangentPrecision   = Res.TangentPrecision;
		Out.ResourceFlags      = Res.ResourceFlags;
		Out.PersistentHash     = Res.PersistentHash;
		Out.RootDataBytes      = Res.RootData.Num();

		// Manual container-bytes estimate. FResources::GetResourceSizeEx is declared but is NOT
		// ENGINE_API-exported, so it cannot be called from this module without a link error; sum the
		// major container allocations directly instead.
		Out.ContainerBytes =
			(uint64)Res.RootData.GetAllocatedSize() +
			(uint64)Res.StreamablePages.GetBulkDataSize() +
			(uint64)Res.HierarchyNodes.GetAllocatedSize() +
			(uint64)Res.HierarchyRootOffsets.GetAllocatedSize() +
			(uint64)Res.PageStreamingStates.GetAllocatedSize() +
			(uint64)Res.PageDependencies.GetAllocatedSize() +
			(uint64)Res.PageRangeLookup.GetAllocatedSize() +
			(uint64)Res.AssemblyTransforms.GetAllocatedSize() +
			(uint64)Res.AssemblyBoneAttachmentData.GetAllocatedSize() +
			(uint64)Res.BoneIndices.GetAllocatedSize();

		for (int32 PageIndex = 0; PageIndex < Res.PageStreamingStates.Num(); ++PageIndex)
		{
			const Nanite::FPageStreamingState& State = Res.PageStreamingStates[PageIndex];
			if (Res.IsRootPage((uint32)PageIndex))
			{
				Out.RootDiskBytes += State.PageSize;
				++Out.RootPageCount;
			}
			else
			{
				Out.StreamingDiskBytes += State.PageSize;
				++Out.StreamingPageCount;
			}
		}
	}

	//---------------------------------------------------------------------------------------------
	// Per-asset build + collection
	//---------------------------------------------------------------------------------------------

	static void CollectStaticMeshLodFallbackTypeAndSettings(UStaticMesh& StaticMesh, FStaticMeshRenderData& RenderData, FMeshStats& Out)
	{
#if WITH_EDITOR
		Out.NumSourceModels = StaticMesh.GetPartial<FStaticMeshEditorData>().GetNumSourceModels();
		Out.NumLODs         = StaticMesh.GetNumLODs();
		// LOD pre-authored-vs-auto-generated provenance is only meaningful for Nanite meshes (it
		// describes their fallback LOD chain); for non-Nanite meshes the counts stay 0 (N/A).
		if (RenderData.HasValidNaniteData())
		{
			for (int32 i = 0; i < Out.NumSourceModels; ++i)
			{
				// Pre-authored LOD: a valid source model with mesh description that was not produced by
				// the reduction/simplification pipeline. Everything else counts as auto-generated.
				const bool bPreAuthored = StaticMesh.GetPartial<FStaticMeshEditorData>().IsSourceModelValid(i)
					&& StaticMesh.GetPartial<FStaticMeshEditorData>().IsMeshDescriptionValid(i)
					&& !StaticMesh.GetPartial<FStaticMeshEditorData>().IsReductionActive(i);
				if (bPreAuthored)
				{
					++Out.NumPreAuthoredLODs;
				}
				else
				{
					++Out.NumAutoGenLODs;
				}
			}
		}
		Out.bHiResSourceValid = StaticMesh.GetPartial<FStaticMeshEditorData>().GetHiResSourceModel().IsMeshDescriptionValid();
#endif // WITH_EDITOR

		// Nanite settings.
		const FMeshNaniteSettings& NS = StaticMesh.GetNaniteSettings();
		Out.bNaniteEnabled              = NS.bEnabled != 0;
		Out.SettingsPositionPrecision   = NS.PositionPrecision;
		Out.SettingsNormalPrecision     = NS.NormalPrecision;
		Out.SettingsTangentPrecision    = NS.TangentPrecision;
		Out.KeepPercentTriangles        = NS.KeepPercentTriangles;
		Out.TrimRelativeError           = NS.TrimRelativeError;
		Out.GenerateFallback            = NS.GenerateFallback;
		Out.FallbackTarget              = NS.FallbackTarget;
		Out.FallbackPercentTriangles    = NS.FallbackPercentTriangles;
		Out.FallbackRelativeError       = NS.FallbackRelativeError;
		Out.bFallbackPotentiallyReduced = NS.IsFallbackPotentiallyReduced();

		// Fallback presence is emulated per shader platform in editor.
		if (RenderData.HasValidNaniteData())
		{
			Out.bHasNaniteFallbackMesh = UE::StaticMesh::FRenderDataEngine::HasNaniteFallbackMesh(RenderData, GMaxRHIShaderPlatform, StaticMesh.GetPartial<FStaticMeshDerivedData>().FindBuildData(RenderData));
		}

		// Non-Nanite LOD buffer stats + fallback byte cost (LOD0 vertex+index buffers).
		for (int32 LODIndex = 0; LODIndex < RenderData.LODResources.Num(); ++LODIndex)
		{
			const FStaticMeshLODResources& LOD = RenderData.LODResources[LODIndex];

			FLodBufferStats L;
			L.LODIndex = LODIndex;

			FResourceSizeEx ResSize(EResourceSizeMode::EstimatedTotal);
			LOD.GetResourceSizeEx(ResSize);
			L.ResourceSizeBytes = (uint64)ResSize.GetTotalMemoryBytes();
			L.BuffersSizeBytes  = (uint64)LOD.BuffersSize;

			L.NumPositionVertices = LOD.VertexBuffers.PositionVertexBuffer.GetNumVertices();
			L.PositionBytes       = (uint64)LOD.VertexBuffers.PositionVertexBuffer.GetAllocatedSize();
			L.NumTexCoords        = LOD.VertexBuffers.StaticMeshVertexBuffer.GetNumTexCoords();
			L.bFullPrecisionUVs   = LOD.VertexBuffers.StaticMeshVertexBuffer.GetUseFullPrecisionUVs();
			L.VertexBufferBytes   = (uint64)LOD.VertexBuffers.StaticMeshVertexBuffer.GetResourceSize();
			L.NumColorVertices    = LOD.VertexBuffers.ColorVertexBuffer.GetNumVertices();
			L.ColorBytes          = (uint64)LOD.VertexBuffers.ColorVertexBuffer.GetAllocatedSize();
			L.NumIndices          = LOD.IndexBuffer.GetNumIndices();
			L.IndexBytes          = (uint64)LOD.IndexBuffer.GetAllocatedSize();

			if (LODIndex == 0)
			{
				Out.FallbackGeometryBytes = L.PositionBytes + L.VertexBufferBytes + L.ColorBytes + L.IndexBytes;
				Out.bDistanceFieldPresent = LOD.DistanceFieldData != nullptr;
			}

			Out.Lods.Add(MoveTemp(L));
		}
		Out.bRayTracingProxyPresent = RenderData.RayTracingProxy != nullptr;

		// Classify fallback type. The HiResSource / NoFallback / Reduced / Full states below all describe
		// a Nanite mesh's fallback LOD, so they only apply when the mesh actually has built Nanite data.
		if (Out.bIsLandscape)
		{
			Out.FallbackType = EFallbackType::Landscape;
		}
		else if (!RenderData.HasValidNaniteData())
		{
			// Non-Nanite static mesh: its LOD0 is the real render path, not a Nanite fallback. Parallel to
			// the SkeletalNonNanite bucket, so these rows don't masquerade as HiResSource / NoFallback.
			Out.FallbackType = EFallbackType::StaticNonNanite;
		}
		else if (Out.bHiResSourceValid)
		{
			Out.FallbackType = EFallbackType::HiResSource;
		}
		else if (!Out.bHasNaniteFallbackMesh)
		{
			Out.FallbackType = EFallbackType::NoFallback;
		}
		else if (Out.bFallbackPotentiallyReduced)
		{
			Out.FallbackType = EFallbackType::ReducedFallback;
		}
		else
		{
			Out.FallbackType = EFallbackType::FullFallback;
		}
	}

	// Collect per-LOD non-Nanite render-buffer sizes, LOD/reduction provenance and Nanite settings for a
	// skeletal mesh. Mirrors CollectStaticMeshLodFallbackTypeAndSettings but over FSkeletalMeshLODRenderData
	// (position / tangents+UVs / colors / skin weights / index container) instead of static LODResources.
	static void CollectSkeletalMeshLodFallbackTypeAndSettings(USkeletalMesh& SkeletalMesh, FSkeletalMeshRenderData& RenderData, FMeshStats& Out)
	{
#if WITH_EDITOR
		Out.NumSourceModels = SkeletalMesh.GetLODNum();
#endif
		Out.NumLODs = RenderData.LODRenderData.Num();

		for (int32 LODIndex = 0; LODIndex < RenderData.LODRenderData.Num(); ++LODIndex)
		{
			const FSkeletalMeshLODRenderData& LOD = RenderData.LODRenderData[LODIndex];

			FLodBufferStats L;
			L.LODIndex = LODIndex;

			FResourceSizeEx ResSize(EResourceSizeMode::EstimatedTotal);
			LOD.GetResourceSizeEx(ResSize);
			L.ResourceSizeBytes = (uint64)ResSize.GetTotalMemoryBytes();
			L.BuffersSizeBytes  = (uint64)LOD.BuffersSize;

			L.NumPositionVertices = LOD.StaticVertexBuffers.PositionVertexBuffer.GetNumVertices();
			L.PositionBytes       = (uint64)LOD.StaticVertexBuffers.PositionVertexBuffer.GetAllocatedSize();
			L.NumTexCoords        = LOD.StaticVertexBuffers.StaticMeshVertexBuffer.GetNumTexCoords();
			L.bFullPrecisionUVs   = LOD.StaticVertexBuffers.StaticMeshVertexBuffer.GetUseFullPrecisionUVs();
			L.VertexBufferBytes   = (uint64)LOD.StaticVertexBuffers.StaticMeshVertexBuffer.GetResourceSize();
			L.NumColorVertices    = LOD.StaticVertexBuffers.ColorVertexBuffer.GetNumVertices();
			L.ColorBytes          = (uint64)LOD.StaticVertexBuffers.ColorVertexBuffer.GetAllocatedSize();
			L.SkinWeightBytes     = (uint64)LOD.SkinWeightVertexBuffer.GetVertexDataSize();

			// Index bytes via the abstract 16/32-bit interface. GetIndexBuffer() asserts when the
			// container is empty (e.g. a cooked-out / streamed LOD), so gate on IsIndexBufferValid().
			if (LOD.MultiSizeIndexContainer.IsIndexBufferValid())
			{
				const FRawStaticIndexBuffer16or32Interface* IndexBuffer = LOD.MultiSizeIndexContainer.GetIndexBuffer();
				L.NumIndices = IndexBuffer->Num();
				L.IndexBytes = (uint64)IndexBuffer->GetResourceDataSize();
			}

			Out.Lods.Add(MoveTemp(L));
		}

#if WITH_EDITOR
		// LOD pre-authored-vs-auto-generated provenance is only meaningful for Nanite meshes; for
		// non-Nanite skeletal meshes the counts stay 0 (N/A). Nanite (when present) is LOD0-only.
		if (RenderData.HasValidNaniteData())
		{
			for (int32 i = 0; i < Out.NumLODs; ++i)
			{
				if (SkeletalMesh.IsReductionActive(i))
				{
					++Out.NumAutoGenLODs;
				}
				else
				{
					++Out.NumPreAuthoredLODs;
				}
			}
		}
#endif // WITH_EDITOR

		// Nanite settings.
		const FMeshNaniteSettings& NS = SkeletalMesh.GetNaniteSettings();
		Out.bNaniteEnabled              = NS.bEnabled != 0;
		Out.SettingsPositionPrecision   = NS.PositionPrecision;
		Out.SettingsNormalPrecision     = NS.NormalPrecision;
		Out.SettingsTangentPrecision    = NS.TangentPrecision;
		Out.KeepPercentTriangles        = NS.KeepPercentTriangles;
		Out.TrimRelativeError           = NS.TrimRelativeError;
		Out.GenerateFallback            = NS.GenerateFallback;
		Out.FallbackTarget              = NS.FallbackTarget;
		Out.FallbackPercentTriangles    = NS.FallbackPercentTriangles;
		Out.FallbackRelativeError       = NS.FallbackRelativeError;
		Out.bFallbackPotentiallyReduced = NS.IsFallbackPotentiallyReduced();

		// A skeletal mesh has no separate non-Nanite "fallback" concept: the classic GPU-skinned LODs ARE
		// the non-Nanite path. Classify purely by whether built Nanite data is present.
		Out.FallbackType = RenderData.HasValidNaniteData()
			? EFallbackType::SkeletalNanite
			: EFallbackType::SkeletalNonNanite;
	}

	// Build (subject to DDC) and populate a full FMeshStats. Returns false on hard failure.
	static bool BuildAndCollect(const FResolvedAsset& Resolved, ITargetPlatform& TargetPlatform, FMeshStats& Out)
	{
		UObject* Asset = Resolved.Object;
		check(Asset);

		Out.AssetPath     = Asset->GetPathName();
		Out.PlatformName  = TargetPlatform.PlatformName();
		Out.Descriptor    = Resolved.Descriptor;
		Out.bIsLandscape  = Resolved.Descriptor.StartsWith(TEXT("ls_"));

		if (UNaniteDisplacedMesh* DisplacedMesh = Cast<UNaniteDisplacedMesh>(Asset))
		{
			Out.AssetType  = TEXT("NaniteDisplacedMesh");
			Out.MeshKind   = EMeshKind::NaniteDisplacedMesh;
			Out.FallbackType = EFallbackType::DisplacedMesh;

			// Resolve source parameters (available directly from the serialized asset, no build needed):
			// the base static mesh and the displacement texture(s)/magnitude(s) it was built from.
			if (const UStaticMesh* Base = DisplacedMesh->Parameters.BaseMesh)
			{
				Out.BaseMeshPath = Base->GetPathName();
			}
			Out.DisplacedRelativeError = DisplacedMesh->Parameters.RelativeError;
			Out.NumDisplacementMaps = DisplacedMesh->Parameters.DisplacementMaps.Num();
			{
				const int32 MaskCh = DisplacedMesh->Parameters.DisplacementMaps.IsValidIndex(0)
					? DisplacedMesh->Parameters.DisplacementMaps[0].MaskUVChannel : 1;
				const FBaseMeshInfo Bi = ComputeBaseMeshInfo(DisplacedMesh->Parameters.BaseMesh, MaskCh);
				Out.BaseMeshMaskRegions = Bi.MaskRegions;
				Out.BaseMeshTriangles = Bi.Triangles;
			}
			TArray<FString> DisplacementParts;
			for (const FNaniteDisplacedMeshDisplacementMap& Map : DisplacedMesh->Parameters.DisplacementMaps)
			{
				if (Map.Texture)
				{
					DisplacementParts.Add(FString::Printf(TEXT("%ls@%.4g|uv=%d|mask=%d|c=%.4g"), *Map.Texture->GetPathName(), Map.Magnitude, Map.UVChannel, Map.MaskUVChannel, Map.Center));
				}
			}
			Out.DisplacementMapsDesc = FString::Join(DisplacementParts, TEXT(";"));

			DisplacedMesh->FinishAsyncTasks();
			DisplacedMesh->ClearAllCachedCookedPlatformData();
			DisplacedMesh->BeginCacheForCookedPlatformData(&TargetPlatform);
			while (!DisplacedMesh->IsCachedCookedPlatformDataLoaded(&TargetPlatform))
			{
				FPlatformProcess::Sleep(0.01f);
			}

			FNaniteData* PlatformData = DisplacedMesh->GetNaniteDataForPlatform(&TargetPlatform);
			if (!PlatformData)
			{
				UE_LOGF(LogDumpNaniteMeshStats, Error, "Failed to retrieve Nanite data for platform %ls on %ls",
					*TargetPlatform.PlatformName(), *DisplacedMesh->GetPathName());
				return false;
			}

			if (Nanite::FResources* Res = PlatformData->ResourcesPtr.Get())
			{
				CollectResourceScalars(*Res, Out);
			}

#if WITH_EDITORONLY_DATA
			if (const Nanite::FNaniteMeshDataStats* Stats = PlatformData->MeshDataStats.Get())
			{
				Out.ByteStats       = *Stats;
				Out.bStatsPopulated = !Stats->IsEmpty();
			}
#endif
			FinalizeNaniteSplit(Out);
			return Out.bHasNaniteResources;
		}

		if (UStaticMesh* StaticMesh = Cast<UStaticMesh>(Asset))
		{
			Out.AssetType = TEXT("StaticMesh");
			Out.MeshKind  = EMeshKind::StaticMesh;

			ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
			const bool bRunningPlatform = (&TargetPlatform == RunningPlatform);

			FStaticMeshRenderData* RenderData = nullptr;
			if (bRunningPlatform)
			{
				StaticMesh->GetPartial<FStaticMeshBuildEvents>().CacheDerivedData();
				RenderData = StaticMesh->GetRenderData();
			}
			else
			{
				if (!StaticMesh->GetRenderData())
				{
					StaticMesh->GetPartial<FStaticMeshBuildEvents>().CacheDerivedData();
				}
				StaticMesh->ClearAllCachedCookedPlatformData();
				RenderData = &UStaticMesh::GetPlatformStaticMeshRenderData(StaticMesh, &TargetPlatform);
			}

			if (!RenderData || RenderData->LODResources.Num() == 0)
			{
				UE_LOGF(LogDumpNaniteMeshStats, Warning, "Static mesh '%ls' has no render data for platform %ls",
					*StaticMesh->GetPathName(), *TargetPlatform.PlatformName());
				return false;
			}

			if (Nanite::FResources* Res = RenderData->GetNaniteResources())
			{
				CollectResourceScalars(*Res, Out);
			}

#if WITH_EDITOR
			const FStaticMeshRenderDataBuildData* BuildData = StaticMesh->GetPartial<FStaticMeshDerivedData>().FindBuildData(*RenderData);
			if (BuildData && RenderData->HasValidNaniteData())
			{
				Out.ByteStats       = BuildData->NaniteBuildData->NaniteMeshDataStats;
				Out.bStatsPopulated = !BuildData->NaniteBuildData->NaniteMeshDataStats.IsEmpty();
			}
#endif

			CollectStaticMeshLodFallbackTypeAndSettings(*StaticMesh, *RenderData, Out);
			FinalizeNaniteSplit(Out);
			return true;
		}

		if (USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(Asset))
		{
			Out.AssetType = TEXT("SkeletalMesh");
			Out.MeshKind  = EMeshKind::SkeletalMesh;

			auto CollectSkeletal = [SkeletalMesh, &TargetPlatform, &Out](FSkeletalMeshRenderData* RenderData) -> bool
			{
				if (!RenderData || RenderData->LODRenderData.Num() == 0)
				{
					UE_LOGF(LogDumpNaniteMeshStats, Warning, "Skeletal mesh '%ls' has no render data for platform %ls",
						*SkeletalMesh->GetPathName(), *TargetPlatform.PlatformName());
					return false;
				}

				if (Nanite::FResources* Res = RenderData->NaniteResourcesPtr.Get())
				{
					CollectResourceScalars(*Res, Out);
				}

#if WITH_EDITORONLY_DATA
				if (const Nanite::FNaniteMeshDataStats* Stats = RenderData->NaniteMeshDataStats.Get())
				{
					Out.ByteStats       = *Stats;
					Out.bStatsPopulated = !Stats->IsEmpty();
				}
#endif

				CollectSkeletalMeshLodFallbackTypeAndSettings(*SkeletalMesh, *RenderData, Out);
				FinalizeNaniteSplit(Out);
				return true;
			};

#if WITH_EDITOR
			bool bCollected = false;
			UDumpNaniteMeshStatsCommandlet::RebuildSkeletalMeshRenderData(*SkeletalMesh, TargetPlatform,
				[&CollectSkeletal, &bCollected](FSkeletalMeshRenderData* RenderData) { bCollected = CollectSkeletal(RenderData); });
			return bCollected;
#else
			return CollectSkeletal(SkeletalMesh->GetResourceForRendering());
#endif // WITH_EDITOR
		}

		return false;
	}

	//---------------------------------------------------------------------------------------------
	// Aggregate
	//---------------------------------------------------------------------------------------------

	struct FAggregate
	{
		int32 NumMeshes = 0;
		int32 NumStatsPopulated = 0;
		FCategoryValues Categories;                 // summed byte categories
		Nanite::FNaniteMeshDataStats ByteStatsSum;  // summed raw breakdown (byte fields only; see below for counts)
		int32 FallbackTypeCounts[(int32)EFallbackType::Unknown + 1] = {};

		// The per-mesh count fields on FNaniteMeshDataStats are uint32 (correct for a single mesh, but they
		// overflow when summed across a full-census run). Accumulate them here at 64-bit width instead of
		// reading them back off ByteStatsSum, whose uint32 count fields wrap during accumulation.
		uint64 TotalInputTriangles = 0;
		uint64 TotalInputVertices = 0;
		uint64 TotalRootPages = 0;
		uint64 TotalRootClusters = 0;
		uint64 TotalStreamingPages = 0;
		uint64 TotalStreamingClusters = 0;
		int32 TotalPreAuthoredLODs = 0;
		int32 TotalAutoGenLODs = 0;
		uint64 TotalFallbackGeometryBytes = 0;

		// Headline Nanite-vs-non-Nanite split.
		uint64 TotalNaniteGpuBytes = 0;
		uint64 TotalNonNaniteBytes = 0;
		int32  NumNanite = 0;
		int32  NumNonNanite = 0;
		int32  MeshKindCounts[(int32)EMeshKind::Unknown + 1] = {};

		void Accumulate(const FMeshStats& M)
		{
			++NumMeshes;
			if (M.bStatsPopulated)
			{
				++NumStatsPopulated;
			}
			Categories.Accumulate(CategoriesFor(M.ByteStats));
			ByteStatsSum.Root += M.ByteStats.Root;
			ByteStatsSum.Streaming += M.ByteStats.Streaming;
			ByteStatsSum.HierarchyBytes += M.ByteStats.HierarchyBytes;
			ByteStatsSum.RootDataBytes += M.ByteStats.RootDataBytes;
			ByteStatsSum.SerializedDiskBytes += M.ByteStats.SerializedDiskBytes;
			ByteStatsSum.OodleCompressedBytes += M.ByteStats.OodleCompressedBytes;

			// 64-bit count accumulation (ByteStatsSum's uint32 count fields would overflow across a census).
			TotalInputTriangles += M.ByteStats.NumInputTriangles;
			TotalInputVertices += M.ByteStats.NumInputVertices;
			TotalRootPages += M.ByteStats.Root.NumPages;
			TotalRootClusters += M.ByteStats.Root.NumClusters;
			TotalStreamingPages += M.ByteStats.Streaming.NumPages;
			TotalStreamingClusters += M.ByteStats.Streaming.NumClusters;
			FallbackTypeCounts[(int32)M.FallbackType]++;
			TotalPreAuthoredLODs += M.NumPreAuthoredLODs;
			TotalAutoGenLODs += M.NumAutoGenLODs;
			TotalFallbackGeometryBytes += M.FallbackGeometryBytes;

			TotalNaniteGpuBytes += M.NaniteGpuBytes;
			TotalNonNaniteBytes += M.NonNaniteBytes;
			M.bIsNanite ? ++NumNanite : ++NumNonNanite;
			MeshKindCounts[(int32)M.MeshKind]++;
		}
	};

	//---------------------------------------------------------------------------------------------
	// Formatting helpers
	//---------------------------------------------------------------------------------------------

	static FString U64(uint64 V) { return FString::Printf(TEXT("%llu"), (unsigned long long)V); }
	static FString I64(int64 V)  { return FString::Printf(TEXT("%lld"), (long long)V); }
	static FString F4(float V)   { return FString::Printf(TEXT("%.4f"), V); }

	static FString CsvEscape(const FString& In)
	{
		if (In.Contains(TEXT(",")) || In.Contains(TEXT("\"")) || In.Contains(TEXT("\n")))
		{
			FString Copy = In;
			Copy.ReplaceInline(TEXT("\""), TEXT("\"\""));
			return FString::Printf(TEXT("\"%ls\""), *Copy);
		}
		return In;
	}

	static FString HtmlEscape(const FString& In)
	{
		FString Out = In;
		Out.ReplaceInline(TEXT("&"), TEXT("&amp;"));
		Out.ReplaceInline(TEXT("<"), TEXT("&lt;"));
		Out.ReplaceInline(TEXT(">"), TEXT("&gt;"));
		Out.ReplaceInline(TEXT("\""), TEXT("&quot;"));
		return Out;
	}

	//---------------------------------------------------------------------------------------------
	// CSV
	//---------------------------------------------------------------------------------------------

	// Fixed column order. Scalar columns first, then flattened root_/streaming_ byte columns.
	static void AppendCsvHeader(FStringBuilderBase& Out)
	{
		TArray<FString> Cols;
		Cols.Append({
			TEXT("asset_path"), TEXT("asset_type"), TEXT("platform"), TEXT("descriptor"),
			TEXT("stats_populated"), TEXT("fallback_type"),
			TEXT("mesh_kind"), TEXT("is_nanite"), TEXT("nanite_gpu_bytes"),
			TEXT("nanite_bytes_source"), TEXT("non_nanite_bytes"),
			TEXT("has_nanite_resources"), TEXT("num_clusters"), TEXT("num_input_triangles"),
			TEXT("num_input_vertices"), TEXT("num_input_curves"), TEXT("num_root_pages"),
			TEXT("position_precision"), TEXT("normal_precision"), TEXT("tangent_precision"),
			TEXT("resource_flags"), TEXT("persistent_hash"), TEXT("container_bytes"),
			TEXT("root_data_bytes"), TEXT("root_disk_bytes"), TEXT("streaming_disk_bytes"),
			TEXT("root_page_count"), TEXT("streaming_page_count"),
			TEXT("stats_hierarchy_bytes"), TEXT("stats_root_data_bytes"),
			TEXT("stats_num_input_triangles"), TEXT("stats_num_input_vertices"),
			TEXT("stats_serialized_disk_bytes"), TEXT("stats_oodle_compressed_bytes"),
			TEXT("num_source_models"), TEXT("num_lods"), TEXT("num_preauthored_lods"),
			TEXT("num_autogen_lods"), TEXT("hires_source_valid"),
			TEXT("has_nanite_fallback_mesh"), TEXT("fallback_geometry_bytes"),
			TEXT("nanite_enabled"), TEXT("settings_position_precision"),
			TEXT("settings_normal_precision"), TEXT("settings_tangent_precision"),
			TEXT("keep_percent_triangles"), TEXT("trim_relative_error"),
			TEXT("generate_fallback"), TEXT("fallback_target"),
			TEXT("fallback_percent_triangles"), TEXT("fallback_relative_error"),
			TEXT("fallback_potentially_reduced"),
			TEXT("distance_field_present"), TEXT("ray_tracing_proxy_present"),
		});

		// Flattened byte-breakdown columns.
		const Nanite::FNaniteMeshDataStatsPageClass Empty;
		for (const TPair<const TCHAR*, uint64>& F : PageClassFields(Empty))
		{
			Cols.Add(FString::Printf(TEXT("root_%ls"), F.Key));
		}
		for (const TPair<const TCHAR*, uint64>& F : PageClassFields(Empty))
		{
			Cols.Add(FString::Printf(TEXT("streaming_%ls"), F.Key));
		}

		// Displaced-mesh source columns (appended last; blank for other mesh kinds).
		Cols.Add(TEXT("base_mesh"));
		Cols.Add(TEXT("displacement_maps"));
		Cols.Add(TEXT("displaced_relative_error"));
		Cols.Add(TEXT("num_displacement_maps"));
		Cols.Add(TEXT("base_mesh_mask_regions"));
		Cols.Add(TEXT("base_mesh_triangles"));

		Out.Append(FString::Join(Cols, TEXT(",")));
		Out.Append(TEXT("\n"));
	}

	static void AppendCsvRow(FStringBuilderBase& Out, const FMeshStats& M)
	{
		TArray<FString> C;
		C.Add(CsvEscape(M.AssetPath));
		C.Add(CsvEscape(M.AssetType));
		C.Add(CsvEscape(M.PlatformName));
		C.Add(CsvEscape(M.Descriptor));
		C.Add(M.bStatsPopulated ? TEXT("1") : TEXT("0"));
		C.Add(LexFallbackType(M.FallbackType));
		C.Add(LexMeshKind(M.MeshKind));
		C.Add(M.bIsNanite ? TEXT("1") : TEXT("0"));
		C.Add(U64(M.NaniteGpuBytes));
		C.Add(CsvEscape(M.NaniteBytesSource));
		C.Add(U64(M.NonNaniteBytes));
		C.Add(M.bHasNaniteResources ? TEXT("1") : TEXT("0"));
		C.Add(U64(M.NumClusters));
		C.Add(U64(M.NumInputTriangles));
		C.Add(U64(M.NumInputVertices));
		C.Add(U64(M.NumInputCurves));
		C.Add(U64(M.NumRootPages));
		C.Add(I64(M.PositionPrecision));
		C.Add(I64(M.NormalPrecision));
		C.Add(I64(M.TangentPrecision));
		C.Add(FString::Printf(TEXT("0x%08x"), M.ResourceFlags));
		C.Add(FString::Printf(TEXT("0x%08x"), M.PersistentHash));
		C.Add(U64(M.ContainerBytes));
		C.Add(I64(M.RootDataBytes));
		C.Add(U64(M.RootDiskBytes));
		C.Add(U64(M.StreamingDiskBytes));
		C.Add(I64(M.RootPageCount));
		C.Add(I64(M.StreamingPageCount));
		C.Add(U64(M.ByteStats.HierarchyBytes));
		C.Add(U64(M.ByteStats.RootDataBytes));
		C.Add(U64(M.ByteStats.NumInputTriangles));
		C.Add(U64(M.ByteStats.NumInputVertices));
		C.Add(U64(M.ByteStats.SerializedDiskBytes));
		C.Add(U64(M.ByteStats.OodleCompressedBytes));
		C.Add(I64(M.NumSourceModels));
		C.Add(I64(M.NumLODs));
		C.Add(I64(M.NumPreAuthoredLODs));
		C.Add(I64(M.NumAutoGenLODs));
		C.Add(M.bHiResSourceValid ? TEXT("1") : TEXT("0"));
		C.Add(M.bHasNaniteFallbackMesh ? TEXT("1") : TEXT("0"));
		C.Add(U64(M.FallbackGeometryBytes));
		C.Add(M.bNaniteEnabled ? TEXT("1") : TEXT("0"));
		C.Add(I64(M.SettingsPositionPrecision));
		C.Add(I64(M.SettingsNormalPrecision));
		C.Add(I64(M.SettingsTangentPrecision));
		C.Add(F4(M.KeepPercentTriangles));
		C.Add(F4(M.TrimRelativeError));
		C.Add(LexGenerateFallback(M.GenerateFallback));
		C.Add(LexFallbackTarget(M.FallbackTarget));
		C.Add(F4(M.FallbackPercentTriangles));
		C.Add(F4(M.FallbackRelativeError));
		C.Add(M.bFallbackPotentiallyReduced ? TEXT("1") : TEXT("0"));
		C.Add(M.bDistanceFieldPresent ? TEXT("1") : TEXT("0"));
		C.Add(M.bRayTracingProxyPresent ? TEXT("1") : TEXT("0"));

		for (const TPair<const TCHAR*, uint64>& F : PageClassFields(M.ByteStats.Root))
		{
			C.Add(U64(F.Value));
		}
		for (const TPair<const TCHAR*, uint64>& F : PageClassFields(M.ByteStats.Streaming))
		{
			C.Add(U64(F.Value));
		}

		C.Add(CsvEscape(M.BaseMeshPath));
		C.Add(CsvEscape(M.DisplacementMapsDesc));
		C.Add(M.DisplacedRelativeError >= 0.0f ? FString::Printf(TEXT("%.4g"), M.DisplacedRelativeError) : FString());
		C.Add(M.NumDisplacementMaps >= 0 ? I64(M.NumDisplacementMaps) : FString());
		C.Add(M.BaseMeshMaskRegions >= 0 ? I64(M.BaseMeshMaskRegions) : FString());
		C.Add(M.BaseMeshTriangles >= 0 ? I64(M.BaseMeshTriangles) : FString());

		Out.Append(FString::Join(C, TEXT(",")));
		Out.Append(TEXT("\n"));
	}

	static void AppendCsvTotalsRow(FStringBuilderBase& Out, const FAggregate& Agg)
	{
		// A totals row aligned to the same column layout. Non-summable scalar columns are left blank.
		TArray<FString> C;
		C.Add(TEXT("__TOTALS__"));
		C.Add(FString::Printf(TEXT("meshes=%d;stats_populated=%d"), Agg.NumMeshes, Agg.NumStatsPopulated));
		C.Add(TEXT("")); // platform
		C.Add(FString::Printf(TEXT("DisplacedMesh=%d;Landscape=%d;HiResSource=%d;FullFallback=%d;ReducedFallback=%d;NoFallback=%d;StaticNonNanite=%d;SkeletalNanite=%d;SkeletalNonNanite=%d;Unknown=%d"),
			Agg.FallbackTypeCounts[(int32)EFallbackType::DisplacedMesh],
			Agg.FallbackTypeCounts[(int32)EFallbackType::Landscape],
			Agg.FallbackTypeCounts[(int32)EFallbackType::HiResSource],
			Agg.FallbackTypeCounts[(int32)EFallbackType::FullFallback],
			Agg.FallbackTypeCounts[(int32)EFallbackType::ReducedFallback],
			Agg.FallbackTypeCounts[(int32)EFallbackType::NoFallback],
			Agg.FallbackTypeCounts[(int32)EFallbackType::StaticNonNanite],
			Agg.FallbackTypeCounts[(int32)EFallbackType::SkeletalNanite],
			Agg.FallbackTypeCounts[(int32)EFallbackType::SkeletalNonNanite],
			Agg.FallbackTypeCounts[(int32)EFallbackType::Unknown]));
		C.Add(I64(Agg.NumStatsPopulated));  // stats_populated
		C.Add(TEXT(""));                    // fallback_type (see descriptor col)
		C.Add(FString::Printf(TEXT("static=%d;displaced=%d;skeletal=%d"), // mesh_kind
			Agg.MeshKindCounts[(int32)EMeshKind::StaticMesh],
			Agg.MeshKindCounts[(int32)EMeshKind::NaniteDisplacedMesh],
			Agg.MeshKindCounts[(int32)EMeshKind::SkeletalMesh]));
		C.Add(FString::Printf(TEXT("nanite=%d;non_nanite=%d"), Agg.NumNanite, Agg.NumNonNanite)); // is_nanite
		C.Add(U64(Agg.TotalNaniteGpuBytes));  // nanite_gpu_bytes
		C.Add(TEXT(""));                      // nanite_bytes_source
		C.Add(U64(Agg.TotalNonNaniteBytes));  // non_nanite_bytes
		C.Add(TEXT(""));                    // has_nanite_resources
		C.Add(TEXT("")); C.Add(TEXT("")); C.Add(TEXT("")); C.Add(TEXT("")); C.Add(TEXT("")); // clusters/tri/vert/curve/rootpages
		C.Add(TEXT("")); C.Add(TEXT("")); C.Add(TEXT(""));  // precisions
		C.Add(TEXT("")); C.Add(TEXT(""));                   // flags/hash
		C.Add(TEXT(""));                                    // container_bytes
		C.Add(TEXT("")); C.Add(TEXT("")); C.Add(TEXT(""));  // root_data/root_disk/streaming_disk
		C.Add(TEXT("")); C.Add(TEXT(""));                   // page counts
		C.Add(U64(Agg.ByteStatsSum.HierarchyBytes));
		C.Add(U64(Agg.ByteStatsSum.RootDataBytes));
		C.Add(U64(Agg.TotalInputTriangles));
		C.Add(U64(Agg.TotalInputVertices));
		C.Add(U64(Agg.ByteStatsSum.SerializedDiskBytes));
		C.Add(U64(Agg.ByteStatsSum.OodleCompressedBytes));
		C.Add(TEXT("")); C.Add(TEXT(""));                   // num_source_models / num_lods
		C.Add(I64(Agg.TotalPreAuthoredLODs));
		C.Add(I64(Agg.TotalAutoGenLODs));
		C.Add(TEXT(""));                                    // hires_source_valid
		C.Add(TEXT(""));                                    // has_nanite_fallback_mesh
		C.Add(U64(Agg.TotalFallbackGeometryBytes));
		// Remaining settings + presence columns blank.
		C.Add(TEXT("")); C.Add(TEXT("")); C.Add(TEXT("")); C.Add(TEXT(""));
		C.Add(TEXT("")); C.Add(TEXT("")); C.Add(TEXT("")); C.Add(TEXT(""));
		C.Add(TEXT("")); C.Add(TEXT("")); C.Add(TEXT(""));
		C.Add(TEXT("")); C.Add(TEXT(""));

		// num_pages / num_clusters are uint32 on the page-class struct and wrap when summed, so emit the
		// 64-bit census accumulators for those two columns; all other (uint64 byte) fields sum correctly.
		auto AppendPageClassTotals = [&C](const Nanite::FNaniteMeshDataStatsPageClass& Summed, uint64 WidePages, uint64 WideClusters)
		{
			for (const TPair<const TCHAR*, uint64>& F : PageClassFields(Summed))
			{
				if (FCString::Strcmp(F.Key, TEXT("num_pages")) == 0)         { C.Add(U64(WidePages)); }
				else if (FCString::Strcmp(F.Key, TEXT("num_clusters")) == 0) { C.Add(U64(WideClusters)); }
				else                                                         { C.Add(U64(F.Value)); }
			}
		};
		AppendPageClassTotals(Agg.ByteStatsSum.Root, Agg.TotalRootPages, Agg.TotalRootClusters);
		AppendPageClassTotals(Agg.ByteStatsSum.Streaming, Agg.TotalStreamingPages, Agg.TotalStreamingClusters);

		C.Add(TEXT("")); C.Add(TEXT("")); C.Add(TEXT("")); // base_mesh / displacement_maps / displaced_relative_error
		C.Add(TEXT("")); C.Add(TEXT("")); C.Add(TEXT("")); // num_displacement_maps / base_mesh_mask_regions / base_mesh_triangles (not summable)

		Out.Append(FString::Join(C, TEXT(",")));
		Out.Append(TEXT("\n"));
	}

	//---------------------------------------------------------------------------------------------
	// JSON
	//---------------------------------------------------------------------------------------------

	static void PageClassToJson(const TSharedRef<FJsonObject>& Obj, const Nanite::FNaniteMeshDataStatsPageClass& P)
	{
		for (const TPair<const TCHAR*, uint64>& F : PageClassFields(P))
		{
			Obj->SetNumberField(F.Key, (double)F.Value);
		}
	}

	static TSharedRef<FJsonObject> MeshToJson(const FMeshStats& M)
	{
		TSharedRef<FJsonObject> J = MakeShared<FJsonObject>();
		J->SetStringField(TEXT("asset_path"), M.AssetPath);
		J->SetStringField(TEXT("asset_type"), M.AssetType);
		J->SetStringField(TEXT("platform"), M.PlatformName);
		J->SetStringField(TEXT("descriptor"), M.Descriptor);
		J->SetBoolField(TEXT("stats_populated"), M.bStatsPopulated);
		J->SetStringField(TEXT("fallback_type"), LexFallbackType(M.FallbackType));
		J->SetStringField(TEXT("mesh_kind"), LexMeshKind(M.MeshKind));
		J->SetStringField(TEXT("base_mesh"), M.BaseMeshPath);
		J->SetStringField(TEXT("displacement_maps"), M.DisplacementMapsDesc);
		if (M.DisplacedRelativeError >= 0.0f)
		{
			J->SetNumberField(TEXT("displaced_relative_error"), M.DisplacedRelativeError);
		}
		if (M.NumDisplacementMaps >= 0)
		{
			J->SetNumberField(TEXT("num_displacement_maps"), M.NumDisplacementMaps);
		}
		if (M.BaseMeshMaskRegions >= 0)
		{
			J->SetNumberField(TEXT("base_mesh_mask_regions"), M.BaseMeshMaskRegions);
		}
		if (M.BaseMeshTriangles >= 0)
		{
			J->SetNumberField(TEXT("base_mesh_triangles"), M.BaseMeshTriangles);
		}

		// Explicit Nanite-vs-non-Nanite split.
		TSharedRef<FJsonObject> Split = MakeShared<FJsonObject>();
		Split->SetBoolField(TEXT("is_nanite"), M.bIsNanite);
		Split->SetNumberField(TEXT("nanite_gpu_bytes"), (double)M.NaniteGpuBytes);
		Split->SetStringField(TEXT("nanite_bytes_source"), M.NaniteBytesSource);
		Split->SetNumberField(TEXT("non_nanite_bytes"), (double)M.NonNaniteBytes);
		J->SetObjectField(TEXT("nanite_split"), Split);

		TSharedRef<FJsonObject> Runtime = MakeShared<FJsonObject>();
		Runtime->SetBoolField(TEXT("has_nanite_resources"), M.bHasNaniteResources);
		Runtime->SetNumberField(TEXT("num_clusters"), (double)M.NumClusters);
		Runtime->SetNumberField(TEXT("num_input_triangles"), (double)M.NumInputTriangles);
		Runtime->SetNumberField(TEXT("num_input_vertices"), (double)M.NumInputVertices);
		Runtime->SetNumberField(TEXT("num_input_curves"), (double)M.NumInputCurves);
		Runtime->SetNumberField(TEXT("num_root_pages"), (double)M.NumRootPages);
		Runtime->SetNumberField(TEXT("position_precision"), M.PositionPrecision);
		Runtime->SetNumberField(TEXT("normal_precision"), M.NormalPrecision);
		Runtime->SetNumberField(TEXT("tangent_precision"), M.TangentPrecision);
		Runtime->SetStringField(TEXT("resource_flags"), FString::Printf(TEXT("0x%08x"), M.ResourceFlags));
		Runtime->SetStringField(TEXT("persistent_hash"), FString::Printf(TEXT("0x%08x"), M.PersistentHash));
		Runtime->SetNumberField(TEXT("container_bytes"), (double)M.ContainerBytes);
		Runtime->SetNumberField(TEXT("root_data_bytes"), (double)M.RootDataBytes);
		Runtime->SetNumberField(TEXT("root_disk_bytes"), (double)M.RootDiskBytes);
		Runtime->SetNumberField(TEXT("streaming_disk_bytes"), (double)M.StreamingDiskBytes);
		Runtime->SetNumberField(TEXT("root_page_count"), M.RootPageCount);
		Runtime->SetNumberField(TEXT("streaming_page_count"), M.StreamingPageCount);
		J->SetObjectField(TEXT("runtime"), Runtime);

		TSharedRef<FJsonObject> Bytes = MakeShared<FJsonObject>();
		Bytes->SetNumberField(TEXT("hierarchy_bytes"), (double)M.ByteStats.HierarchyBytes);
		Bytes->SetNumberField(TEXT("root_data_bytes"), (double)M.ByteStats.RootDataBytes);
		Bytes->SetNumberField(TEXT("num_input_triangles"), (double)M.ByteStats.NumInputTriangles);
		Bytes->SetNumberField(TEXT("num_input_vertices"), (double)M.ByteStats.NumInputVertices);
		Bytes->SetNumberField(TEXT("serialized_disk_bytes"), (double)M.ByteStats.SerializedDiskBytes);
		Bytes->SetNumberField(TEXT("oodle_compressed_bytes"), (double)M.ByteStats.OodleCompressedBytes);
		TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
		PageClassToJson(Root, M.ByteStats.Root);
		Bytes->SetObjectField(TEXT("root"), Root);
		TSharedRef<FJsonObject> Streaming = MakeShared<FJsonObject>();
		PageClassToJson(Streaming, M.ByteStats.Streaming);
		Bytes->SetObjectField(TEXT("streaming"), Streaming);
		J->SetObjectField(TEXT("byte_breakdown"), Bytes);

		TSharedRef<FJsonObject> Prov = MakeShared<FJsonObject>();
		Prov->SetNumberField(TEXT("num_source_models"), M.NumSourceModels);
		Prov->SetNumberField(TEXT("num_lods"), M.NumLODs);
		Prov->SetNumberField(TEXT("num_preauthored_lods"), M.NumPreAuthoredLODs);
		Prov->SetNumberField(TEXT("num_autogen_lods"), M.NumAutoGenLODs);
		Prov->SetBoolField(TEXT("hires_source_valid"), M.bHiResSourceValid);
		Prov->SetBoolField(TEXT("has_nanite_fallback_mesh"), M.bHasNaniteFallbackMesh);
		Prov->SetNumberField(TEXT("fallback_geometry_bytes"), (double)M.FallbackGeometryBytes);
		J->SetObjectField(TEXT("lod_and_fallback"), Prov);

		TSharedRef<FJsonObject> Settings = MakeShared<FJsonObject>();
		Settings->SetBoolField(TEXT("nanite_enabled"), M.bNaniteEnabled);
		Settings->SetNumberField(TEXT("position_precision"), M.SettingsPositionPrecision);
		Settings->SetNumberField(TEXT("normal_precision"), M.SettingsNormalPrecision);
		Settings->SetNumberField(TEXT("tangent_precision"), M.SettingsTangentPrecision);
		Settings->SetNumberField(TEXT("keep_percent_triangles"), M.KeepPercentTriangles);
		Settings->SetNumberField(TEXT("trim_relative_error"), M.TrimRelativeError);
		Settings->SetStringField(TEXT("generate_fallback"), LexGenerateFallback(M.GenerateFallback));
		Settings->SetStringField(TEXT("fallback_target"), LexFallbackTarget(M.FallbackTarget));
		Settings->SetNumberField(TEXT("fallback_percent_triangles"), M.FallbackPercentTriangles);
		Settings->SetNumberField(TEXT("fallback_relative_error"), M.FallbackRelativeError);
		Settings->SetBoolField(TEXT("fallback_potentially_reduced"), M.bFallbackPotentiallyReduced);
		J->SetObjectField(TEXT("nanite_settings"), Settings);

		TArray<TSharedPtr<FJsonValue>> LodArray;
		for (const FLodBufferStats& L : M.Lods)
		{
			TSharedRef<FJsonObject> LJ = MakeShared<FJsonObject>();
			LJ->SetNumberField(TEXT("lod_index"), L.LODIndex);
			LJ->SetNumberField(TEXT("resource_size_bytes"), (double)L.ResourceSizeBytes);
			LJ->SetNumberField(TEXT("buffers_size_bytes"), (double)L.BuffersSizeBytes);
			LJ->SetNumberField(TEXT("num_position_vertices"), (double)L.NumPositionVertices);
			LJ->SetNumberField(TEXT("position_bytes"), (double)L.PositionBytes);
			LJ->SetNumberField(TEXT("num_tex_coords"), (double)L.NumTexCoords);
			LJ->SetBoolField(TEXT("full_precision_uvs"), L.bFullPrecisionUVs);
			LJ->SetNumberField(TEXT("vertex_buffer_bytes"), (double)L.VertexBufferBytes);
			LJ->SetNumberField(TEXT("num_color_vertices"), (double)L.NumColorVertices);
			LJ->SetNumberField(TEXT("color_bytes"), (double)L.ColorBytes);
			LJ->SetNumberField(TEXT("num_indices"), (double)L.NumIndices);
			LJ->SetNumberField(TEXT("index_bytes"), (double)L.IndexBytes);
			LJ->SetNumberField(TEXT("skin_weight_bytes"), (double)L.SkinWeightBytes);
			LodArray.Add(MakeShared<FJsonValueObject>(LJ));
		}
		J->SetArrayField(TEXT("non_nanite_lods"), LodArray);
		J->SetBoolField(TEXT("distance_field_present"), M.bDistanceFieldPresent);
		J->SetBoolField(TEXT("ray_tracing_proxy_present"), M.bRayTracingProxyPresent);

		return J;
	}

	static TSharedRef<FJsonObject> AggregateToJson(const FAggregate& Agg)
	{
		TSharedRef<FJsonObject> J = MakeShared<FJsonObject>();
		J->SetNumberField(TEXT("num_meshes"), Agg.NumMeshes);
		J->SetNumberField(TEXT("num_stats_populated"), Agg.NumStatsPopulated);
		J->SetNumberField(TEXT("total_preauthored_lods"), Agg.TotalPreAuthoredLODs);
		J->SetNumberField(TEXT("total_autogen_lods"), Agg.TotalAutoGenLODs);
		J->SetNumberField(TEXT("total_fallback_geometry_bytes"), (double)Agg.TotalFallbackGeometryBytes);
		J->SetNumberField(TEXT("total_serialized_disk_bytes"), (double)Agg.ByteStatsSum.SerializedDiskBytes);
		J->SetNumberField(TEXT("total_oodle_compressed_bytes"), (double)Agg.ByteStatsSum.OodleCompressedBytes);

		// Headline Nanite-vs-non-Nanite split: how much of the build is Nanite vs non-Nanite.
		TSharedRef<FJsonObject> Split = MakeShared<FJsonObject>();
		Split->SetNumberField(TEXT("total_nanite_gpu_bytes"), (double)Agg.TotalNaniteGpuBytes);
		Split->SetNumberField(TEXT("total_non_nanite_bytes"), (double)Agg.TotalNonNaniteBytes);
		Split->SetNumberField(TEXT("num_nanite"), Agg.NumNanite);
		Split->SetNumberField(TEXT("num_non_nanite"), Agg.NumNonNanite);
		J->SetObjectField(TEXT("nanite_split"), Split);

		TSharedRef<FJsonObject> Kinds = MakeShared<FJsonObject>();
		for (int32 i = 0; i <= (int32)EMeshKind::Unknown; ++i)
		{
			Kinds->SetNumberField(LexMeshKind((EMeshKind)i), Agg.MeshKindCounts[i]);
		}
		J->SetObjectField(TEXT("mesh_kind_counts"), Kinds);

		TSharedRef<FJsonObject> Cats = MakeShared<FJsonObject>();
		for (const TTuple<const TCHAR*, uint64, const TCHAR*>& C : Agg.Categories.Ordered())
		{
			Cats->SetNumberField(C.Get<0>(), (double)C.Get<1>());
		}
		J->SetObjectField(TEXT("byte_categories"), Cats);

		TSharedRef<FJsonObject> Prov = MakeShared<FJsonObject>();
		for (int32 i = 0; i <= (int32)EFallbackType::Unknown; ++i)
		{
			Prov->SetNumberField(LexFallbackType((EFallbackType)i), Agg.FallbackTypeCounts[i]);
		}
		J->SetObjectField(TEXT("fallback_type_counts"), Prov);
		return J;
	}

	static FString BuildJson(const TArray<FMeshStats>& Meshes, const FAggregate& Agg)
	{
		TSharedRef<FJsonObject> RootObj = MakeShared<FJsonObject>();
		RootObj->SetObjectField(TEXT("aggregate"), AggregateToJson(Agg));

		TArray<TSharedPtr<FJsonValue>> MeshArray;
		for (const FMeshStats& M : Meshes)
		{
			MeshArray.Add(MakeShared<FJsonValueObject>(MeshToJson(M)));
		}
		RootObj->SetArrayField(TEXT("meshes"), MeshArray);

		FString JsonStr;
		TSharedRef<TJsonWriter<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>> Writer =
			TJsonWriterFactory<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>::Create(&JsonStr);
		FJsonSerializer::Serialize(RootObj, Writer);
		return JsonStr;
	}

	//---------------------------------------------------------------------------------------------
	// Inline SVG (hand-generated, no external dependencies)
	//---------------------------------------------------------------------------------------------

	static FString FmtBytes(uint64 Bytes)
	{
		const double B = (double)Bytes;
		if (B >= 1024.0 * 1024.0) { return FString::Printf(TEXT("%.2f MB"), B / (1024.0 * 1024.0)); }
		if (B >= 1024.0)          { return FString::Printf(TEXT("%.2f KB"), B / 1024.0); }
		return FString::Printf(TEXT("%llu B"), (unsigned long long)Bytes);
	}

	// Pie chart of the aggregate byte categories. Slices with zero value are skipped.
	static FString MakePieSvg(const FCategoryValues& Cats)
	{
		const TArray<TTuple<const TCHAR*, uint64, const TCHAR*>> Ordered = Cats.Ordered();
		const uint64 Total = Cats.Total();

		const float CX = 160.0f, CY = 160.0f, R = 150.0f;
		FString Svg = TEXT("<svg width=\"340\" height=\"320\" viewBox=\"0 0 340 320\" role=\"img\" aria-label=\"Aggregate byte category breakdown\">");

		if (Total == 0)
		{
			Svg += TEXT("<text x=\"160\" y=\"160\" text-anchor=\"middle\" fill=\"#888\">no data</text></svg>");
			return Svg;
		}

		double StartAngle = -UE_HALF_PI; // start at top (12 o'clock)
		for (const TTuple<const TCHAR*, uint64, const TCHAR*>& C : Ordered)
		{
			const uint64 Value = C.Get<1>();
			if (Value == 0)
			{
				continue;
			}
			const double Frac = (double)Value / (double)Total;
			const double EndAngle = StartAngle + Frac * UE_TWO_PI;

			const double X1 = CX + R * FMath::Cos(StartAngle);
			const double Y1 = CY + R * FMath::Sin(StartAngle);
			const double X2 = CX + R * FMath::Cos(EndAngle);
			const double Y2 = CY + R * FMath::Sin(EndAngle);
			const int32 LargeArc = (Frac > 0.5) ? 1 : 0;

			// Full-circle guard: a single 100% slice degenerates to a zero-length arc; draw a circle.
			if (Frac >= 0.999999)
			{
				Svg += FString::Printf(TEXT("<circle cx=\"%.2f\" cy=\"%.2f\" r=\"%.2f\" fill=\"%ls\" stroke=\"#fff\" stroke-width=\"1\"/>"),
					CX, CY, R, C.Get<2>());
			}
			else
			{
				Svg += FString::Printf(
					TEXT("<path d=\"M%.2f %.2f L%.2f %.2f A%.2f %.2f 0 %d 1 %.2f %.2f Z\" fill=\"%ls\" stroke=\"#fff\" stroke-width=\"1\"><title>%ls: %ls (%.1f%%)</title></path>"),
					CX, CY, X1, Y1, R, R, LargeArc, X2, Y2, C.Get<2>(),
					C.Get<0>(), *FmtBytes(Value), Frac * 100.0);
			}
			StartAngle = EndAngle;
		}
		Svg += TEXT("</svg>");
		return Svg;
	}

	// Legend for the byte categories (color swatch + label + value + percent).
	static FString MakeLegendHtml(const FCategoryValues& Cats)
	{
		const uint64 Total = Cats.Total();
		FString Html = TEXT("<ul class=\"legend\">");
		for (const TTuple<const TCHAR*, uint64, const TCHAR*>& C : Cats.Ordered())
		{
			const double Pct = Total > 0 ? (100.0 * (double)C.Get<1>() / (double)Total) : 0.0;
			Html += FString::Printf(
				TEXT("<li><span class=\"sw\" style=\"background:%ls\"></span>%ls &mdash; %ls (%.1f%%)</li>"),
				C.Get<2>(), C.Get<0>(), *FmtBytes(C.Get<1>()), Pct);
		}
		Html += TEXT("</ul>");
		return Html;
	}

	// A single horizontal stacked bar (normalized to the mesh's own total) for one mesh.
	static FString MakeStackedBarSvg(const FMeshStats& M)
	{
		const FCategoryValues Cats = CategoriesFor(M.ByteStats);
		const uint64 Total = Cats.Total();

		const float W = 620.0f, H = 22.0f;
		FString Svg = FString::Printf(TEXT("<svg class=\"bar\" width=\"%.0f\" height=\"%.0f\" viewBox=\"0 0 %.0f %.0f\">"), W, H, W, H);
		if (Total == 0)
		{
			Svg += FString::Printf(TEXT("<rect x=\"0\" y=\"0\" width=\"%.0f\" height=\"%.0f\" fill=\"#eee\"/><text x=\"6\" y=\"15\" fill=\"#999\" font-size=\"11\">no byte stats</text></svg>"), W, H);
			return Svg;
		}
		double X = 0.0;
		for (const TTuple<const TCHAR*, uint64, const TCHAR*>& C : Cats.Ordered())
		{
			if (C.Get<1>() == 0)
			{
				continue;
			}
			const double Width = W * ((double)C.Get<1>() / (double)Total);
			Svg += FString::Printf(
				TEXT("<rect x=\"%.2f\" y=\"0\" width=\"%.2f\" height=\"%.0f\" fill=\"%ls\"><title>%ls: %ls</title></rect>"),
				X, Width, H, C.Get<2>(), C.Get<0>(), *FmtBytes(C.Get<1>()));
			X += Width;
		}
		Svg += TEXT("</svg>");
		return Svg;
	}

	// Simple count bars (horizontal) scaled to the max count.
	static FString MakeCountBarsSvg(const TArray<TPair<FString, int32>>& Items, const FString& AriaLabel)
	{
		int32 MaxCount = 1;
		for (const TPair<FString, int32>& It : Items)
		{
			MaxCount = FMath::Max(MaxCount, It.Value);
		}
		const float RowH = 26.0f, BarMaxW = 360.0f, LabelW = 150.0f;
		const float Height = RowH * Items.Num() + 8.0f;
		FString Svg = FString::Printf(
			TEXT("<svg width=\"560\" height=\"%.0f\" viewBox=\"0 0 560 %.0f\" role=\"img\" aria-label=\"%ls\">"),
			Height, Height, *HtmlEscape(AriaLabel));
		float Y = 4.0f;
		for (const TPair<FString, int32>& It : Items)
		{
			const float BarW = BarMaxW * ((float)It.Value / (float)MaxCount);
			Svg += FString::Printf(TEXT("<text x=\"0\" y=\"%.0f\" font-size=\"12\" fill=\"#333\">%ls</text>"),
				Y + 15.0f, *HtmlEscape(It.Key));
			Svg += FString::Printf(TEXT("<rect x=\"%.0f\" y=\"%.0f\" width=\"%.2f\" height=\"16\" fill=\"#4e79a7\"/>"),
				LabelW, Y + 3.0f, BarW);
			Svg += FString::Printf(TEXT("<text x=\"%.2f\" y=\"%.0f\" font-size=\"12\" fill=\"#333\">%d</text>"),
				LabelW + BarW + 6.0f, Y + 15.0f, It.Value);
			Y += RowH;
		}
		Svg += TEXT("</svg>");
		return Svg;
	}

	// Single proportional horizontal bar splitting total Nanite GPU bytes vs total non-Nanite bytes.
	// Zero-value segments are skipped; each segment carries a hover title with the exact byte figure.
	static FString MakeNaniteSplitSvg(uint64 NaniteBytes, uint64 NonNaniteBytes)
	{
		const uint64 Total = NaniteBytes + NonNaniteBytes;
		const float W = 620.0f, H = 34.0f;
		FString Svg = FString::Printf(TEXT("<svg width=\"%.0f\" height=\"%.0f\" viewBox=\"0 0 %.0f %.0f\" role=\"img\" aria-label=\"Nanite vs non-Nanite bytes\">"), W, H, W, H);
		if (Total == 0)
		{
			Svg += FString::Printf(TEXT("<rect x=\"0\" y=\"0\" width=\"%.0f\" height=\"%.0f\" fill=\"#eee\"/><text x=\"6\" y=\"21\" fill=\"#999\" font-size=\"12\">no data</text></svg>"), W, H);
			return Svg;
		}

		const TArray<TTuple<const TCHAR*, uint64, const TCHAR*>> Segments = {
			{ TEXT("Nanite"),     NaniteBytes,    TEXT("#4e79a7") },
			{ TEXT("Non-Nanite"), NonNaniteBytes, TEXT("#e15759") },
		};
		double X = 0.0;
		for (const TTuple<const TCHAR*, uint64, const TCHAR*>& S : Segments)
		{
			if (S.Get<1>() == 0)
			{
				continue;
			}
			const double Width = W * ((double)S.Get<1>() / (double)Total);
			const double Pct = 100.0 * (double)S.Get<1>() / (double)Total;
			Svg += FString::Printf(
				TEXT("<rect x=\"%.2f\" y=\"0\" width=\"%.2f\" height=\"%.0f\" fill=\"%ls\"><title>%ls: %ls (%.1f%%)</title></rect>"),
				X, Width, H, S.Get<2>(), S.Get<0>(), *FmtBytes(S.Get<1>()), Pct);
			// Inline label when the segment is wide enough to hold text.
			if (Width > 70.0)
			{
				Svg += FString::Printf(
					TEXT("<text x=\"%.2f\" y=\"21\" fill=\"#fff\" font-size=\"12\">%ls %.0f%%</text>"),
					X + 6.0, S.Get<0>(), Pct);
			}
			X += Width;
		}
		Svg += TEXT("</svg>");
		return Svg;
	}

	static FString BuildHtml(const TArray<FMeshStats>& Meshes, const FAggregate& Agg, const FString& PlatformName)
	{
		FString H;
		H += TEXT("<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">");
		H += TEXT("<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">");
		H += TEXT("<title>Nanite Mesh Stats</title><style>");
		H += TEXT("body{font-family:-apple-system,Segoe UI,Roboto,Helvetica,Arial,sans-serif;margin:24px;color:#1c1c1c;background:#fafafa;}");
		H += TEXT("h1{font-size:22px;} h2{font-size:17px;margin-top:32px;border-bottom:1px solid #ddd;padding-bottom:4px;}");
		H += TEXT(".row{display:flex;flex-wrap:wrap;gap:32px;align-items:flex-start;}");
		H += TEXT(".legend{list-style:none;padding:0;margin:0;font-size:13px;} .legend li{margin:3px 0;}");
		H += TEXT(".sw{display:inline-block;width:12px;height:12px;margin-right:8px;border-radius:2px;vertical-align:middle;}");
		H += TEXT("table{border-collapse:collapse;font-size:12px;width:100%;background:#fff;} th,td{border:1px solid #e0e0e0;padding:4px 7px;text-align:right;white-space:nowrap;}");
		H += TEXT("th{background:#f0f0f0;position:sticky;top:0;} td.l,th.l{text-align:left;}");
		H += TEXT(".bar{display:block;} .meshrow{margin:6px 0;} .meshrow .name{font-size:12px;margin-bottom:2px;} .note{color:#666;font-size:12px;}");
		H += TEXT("</style></head><body>");

		H += TEXT("<h1>Nanite Mesh Stats</h1>");
		H += FString::Printf(TEXT("<p class=\"note\">Platform: <b>%ls</b> &middot; Meshes: <b>%d</b> &middot; With populated byte stats: <b>%d</b>. "),
			*HtmlEscape(PlatformName), Agg.NumMeshes, Agg.NumStatsPopulated);
		H += TEXT("In-editor Nanite fallback presence is emulated per shader platform (GMaxRHIShaderPlatform); byte categories are GPU/transcoded sizes.</p>");

		// Headline: Nanite vs non-Nanite.
		H += TEXT("<h2>Nanite vs non-Nanite</h2>");
		{
			const uint64 SplitTotal = Agg.TotalNaniteGpuBytes + Agg.TotalNonNaniteBytes;
			const double NanitePct = SplitTotal > 0 ? (100.0 * (double)Agg.TotalNaniteGpuBytes / (double)SplitTotal) : 0.0;
			H += FString::Printf(TEXT("<p class=\"note\">Nanite GPU bytes: <b>%ls</b> &middot; Non-Nanite render bytes: <b>%ls</b> &middot; Nanite share: <b>%.1f%%</b>. "),
				*FmtBytes(Agg.TotalNaniteGpuBytes), *FmtBytes(Agg.TotalNonNaniteBytes), NanitePct);
			H += TEXT("Nanite bytes use the per-category byte breakdown where populated, otherwise a runtime container-size estimate.</p>");
			H += MakeNaniteSplitSvg(Agg.TotalNaniteGpuBytes, Agg.TotalNonNaniteBytes);

			// Estimated shipped size: Oodle-compressed serialized Nanite data (populated meshes only).
			if (Agg.ByteStatsSum.OodleCompressedBytes > 0)
			{
				const uint64 Serialized = Agg.ByteStatsSum.SerializedDiskBytes;
				const uint64 Compressed = Agg.ByteStatsSum.OodleCompressedBytes;
				const double Ratio = Compressed > 0 ? (double)Serialized / (double)Compressed : 0.0;
				H += FString::Printf(TEXT("<p class=\"note\">Estimated shipped Nanite size (Oodle Mermaid/Optimal2 of the serialized data): <b>%ls</b>, compressed from <b>%ls</b> on-disk (%.2fx). The pre-Oodle category sizes above overstate the shipped cost.</p>"),
					*FmtBytes(Compressed), *FmtBytes(Serialized), Ratio);
			}

			H += TEXT("<div class=\"row\" style=\"margin-top:12px;\">");
			TArray<TPair<FString, int32>> Kinds;
			Kinds.Add({ TEXT("Static meshes"),   Agg.MeshKindCounts[(int32)EMeshKind::StaticMesh] });
			Kinds.Add({ TEXT("Displaced meshes"), Agg.MeshKindCounts[(int32)EMeshKind::NaniteDisplacedMesh] });
			Kinds.Add({ TEXT("Skeletal meshes"), Agg.MeshKindCounts[(int32)EMeshKind::SkeletalMesh] });
			H += MakeCountBarsSvg(Kinds, TEXT("Mesh-kind counts"));

			TArray<TPair<FString, int32>> NaniteCounts;
			NaniteCounts.Add({ TEXT("Nanite"),     Agg.NumNanite });
			NaniteCounts.Add({ TEXT("Non-Nanite"), Agg.NumNonNanite });
			H += MakeCountBarsSvg(NaniteCounts, TEXT("Nanite vs non-Nanite mesh counts"));
			H += TEXT("</div>");
		}

		// Aggregate pie + legend.
		H += TEXT("<h2>Aggregate byte-category breakdown</h2><div class=\"row\">");
		H += MakePieSvg(Agg.Categories);
		H += TEXT("<div>");
		H += MakeLegendHtml(Agg.Categories);
		H += FString::Printf(TEXT("<p class=\"note\">Total categorized: %ls</p>"), *FmtBytes(Agg.Categories.Total()));
		H += TEXT("</div></div>");

		// Count bars.
		H += TEXT("<h2>Fallback type &amp; LOD breakdown</h2><div class=\"row\">");
		{
			TArray<TPair<FString, int32>> Prov;
			for (int32 i = 0; i <= (int32)EFallbackType::Unknown; ++i)
			{
				Prov.Add({ FString(LexFallbackType((EFallbackType)i)), Agg.FallbackTypeCounts[i] });
			}
			H += MakeCountBarsSvg(Prov, TEXT("Fallback type counts"));

			TArray<TPair<FString, int32>> Lod;
			Lod.Add({ TEXT("Pre-authored LODs"), Agg.TotalPreAuthoredLODs });
			Lod.Add({ TEXT("Auto-generated LODs"), Agg.TotalAutoGenLODs });
			H += MakeCountBarsSvg(Lod, TEXT("LOD origin counts"));
		}
		H += TEXT("</div>");

		// Per-mesh stacked bars.
		H += TEXT("<h2>Per-mesh byte composition</h2>");
		for (const FMeshStats& M : Meshes)
		{
			const uint64 Total = CategoriesFor(M.ByteStats).Total();
			H += TEXT("<div class=\"meshrow\">");
			H += FString::Printf(TEXT("<div class=\"name\">%ls <span class=\"note\">(%ls, %ls, total %ls)</span></div>"),
				*HtmlEscape(M.AssetPath), *HtmlEscape(M.AssetType), LexFallbackType(M.FallbackType), *FmtBytes(Total));
			H += MakeStackedBarSvg(M);
			H += TEXT("</div>");
		}

		// Per-mesh table.
		H += TEXT("<h2>Per-mesh table</h2><div style=\"overflow:auto;max-height:600px;\"><table><thead><tr>");
		H += TEXT("<th class=\"l\">Asset</th><th class=\"l\">Kind</th><th class=\"l\">Fallback type</th><th class=\"l\">Base mesh</th><th>Nanite?</th><th>Stats</th>");
		H += TEXT("<th>Nanite bytes</th><th>Non-Nanite bytes</th>");
		H += TEXT("<th>Clusters</th><th>Input tris</th><th>Root pages</th><th>Root disk</th><th>Stream disk</th>");
		H += TEXT("<th>Categorized</th><th>Fallback geom</th><th>Pre/Auto LODs</th><th>Nanite FB</th></tr></thead><tbody>");
		for (const FMeshStats& M : Meshes)
		{
			const uint64 Total = CategoriesFor(M.ByteStats).Total();
			H += TEXT("<tr>");
			H += FString::Printf(TEXT("<td class=\"l\">%ls</td>"), *HtmlEscape(M.AssetPath));
			H += FString::Printf(TEXT("<td class=\"l\">%ls</td>"), LexMeshKind(M.MeshKind));
			H += FString::Printf(TEXT("<td class=\"l\">%ls</td>"), LexFallbackType(M.FallbackType));
			{
				int32 Dot = INDEX_NONE;
				const FString BaseLeaf = (!M.BaseMeshPath.IsEmpty() && M.BaseMeshPath.FindLastChar(TEXT('.'), Dot))
					? M.BaseMeshPath.RightChop(Dot + 1) : M.BaseMeshPath;
				H += FString::Printf(TEXT("<td class=\"l\" title=\"%ls\">%ls</td>"), *HtmlEscape(M.BaseMeshPath), *HtmlEscape(BaseLeaf));
			}
			H += FString::Printf(TEXT("<td>%ls</td>"), M.bIsNanite ? TEXT("yes") : TEXT("no"));
			H += FString::Printf(TEXT("<td>%ls</td>"), M.bStatsPopulated ? TEXT("yes") : TEXT("no"));
			H += FString::Printf(TEXT("<td>%ls</td>"), *FmtBytes(M.NaniteGpuBytes));
			H += FString::Printf(TEXT("<td>%ls</td>"), *FmtBytes(M.NonNaniteBytes));
			H += FString::Printf(TEXT("<td>%u</td>"), M.NumClusters);
			H += FString::Printf(TEXT("<td>%u</td>"), M.NumInputTriangles);
			H += FString::Printf(TEXT("<td>%u</td>"), M.NumRootPages);
			H += FString::Printf(TEXT("<td>%ls</td>"), *FmtBytes(M.RootDiskBytes));
			H += FString::Printf(TEXT("<td>%ls</td>"), *FmtBytes(M.StreamingDiskBytes));
			H += FString::Printf(TEXT("<td>%ls</td>"), *FmtBytes(Total));
			H += FString::Printf(TEXT("<td>%ls</td>"), *FmtBytes(M.FallbackGeometryBytes));
			H += FString::Printf(TEXT("<td>%d / %d</td>"), M.NumPreAuthoredLODs, M.NumAutoGenLODs);
			H += FString::Printf(TEXT("<td>%ls</td>"), M.bHasNaniteFallbackMesh ? TEXT("yes") : TEXT("no"));
			H += TEXT("</tr>");
		}
		H += TEXT("</tbody></table></div>");

		H += TEXT("</body></html>");
		return H;
	}

	//---------------------------------------------------------------------------------------------
	// Output
	//---------------------------------------------------------------------------------------------

	// Distinct non-empty platform names across the mesh set, in first-seen order. Normally a single
	// entry (one run targets one platform); a merge of reports from different platforms yields several.
	static TArray<FString> CollectDistinctPlatforms(const TArray<FMeshStats>& Meshes)
	{
		TArray<FString> Platforms;
		for (const FMeshStats& M : Meshes)
		{
			if (!M.PlatformName.IsEmpty())
			{
				Platforms.AddUnique(M.PlatformName);
			}
		}
		return Platforms;
	}

	static bool WriteOutputs(const FCommandletArgs& Args, const TArray<FMeshStats>& Meshes, const FAggregate& Agg)
	{
		// CSV
		{
			TStringBuilder<1 << 16> Csv;
			AppendCsvHeader(Csv);
			for (const FMeshStats& M : Meshes)
			{
				AppendCsvRow(Csv, M);
			}
			AppendCsvTotalsRow(Csv, Agg);
			const FString Path = FPaths::Combine(Args.OutDir, TEXT("nanite_mesh_stats.csv"));
			if (!FFileHelper::SaveStringToFile(FStringView(Csv), *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
			{
				UE_LOGF(LogDumpNaniteMeshStats, Error, "Could not write CSV to %ls", *Path);
				return false;
			}
			UE_LOGF(LogDumpNaniteMeshStats, Display, "Wrote %ls", *Path);
		}

		// JSON
		{
			const FString Json = BuildJson(Meshes, Agg);
			const FString Path = FPaths::Combine(Args.OutDir, TEXT("nanite_mesh_stats.json"));
			if (!FFileHelper::SaveStringToFile(Json, *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
			{
				UE_LOGF(LogDumpNaniteMeshStats, Error, "Could not write JSON to %ls", *Path);
				return false;
			}
			UE_LOGF(LogDumpNaniteMeshStats, Display, "Wrote %ls", *Path);
		}

		// HTML
		{
			// Label with the single target platform, or "mixed(...)" when a merge spans several — the
			// aggregate byte totals are only meaningful per-platform (encodings differ), so never
			// silently present a cross-platform sum under just the first platform's name.
			const TArray<FString> Platforms = CollectDistinctPlatforms(Meshes);
			FString PlatformName;
			if (Platforms.Num() > 1)
			{
				PlatformName = FString::Printf(TEXT("mixed(%ls)"), *FString::Join(Platforms, TEXT(", ")));
			}
			else if (Platforms.Num() == 1)
			{
				PlatformName = Platforms[0];
			}
			else
			{
				PlatformName = Args.PlatformName;
			}
			const FString Html = BuildHtml(Meshes, Agg, PlatformName);
			const FString Path = FPaths::Combine(Args.OutDir, TEXT("nanite_mesh_stats.html"));
			if (!FFileHelper::SaveStringToFile(Html, *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
			{
				UE_LOGF(LogDumpNaniteMeshStats, Error, "Could not write HTML to %ls", *Path);
				return false;
			}
			UE_LOGF(LogDumpNaniteMeshStats, Display, "Wrote %ls", *Path);
		}

		return true;
	}

	//---------------------------------------------------------------------------------------------
	// Merge mode: reconstruct FMeshStats from previously-written CSVs and re-emit one combined report
	// through the same emitters (no asset loaded/built). Per-LOD arrays aren't in the CSV, so the merged
	// JSON omits non_nanite_lods. The column reader tolerates the pre-rename "fallback_provenance" header.
	//---------------------------------------------------------------------------------------------

	// Split one CSV line into fields, honoring double-quote wrapping and "" escaped quotes.
	static void ParseCsvLine(const FString& Line, TArray<FString>& Out)
	{
		Out.Reset();
		FString Cur;
		bool bInQuotes = false;
		for (const TCHAR* P = *Line; *P; ++P)
		{
			const TCHAR C = *P;
			if (bInQuotes)
			{
				if (C == TEXT('"'))
				{
					if (*(P + 1) == TEXT('"')) { Cur.AppendChar(TEXT('"')); ++P; }
					else { bInQuotes = false; }
				}
				else { Cur.AppendChar(C); }
			}
			else if (C == TEXT('"')) { bInQuotes = true; }
			else if (C == TEXT(',')) { Out.Add(Cur); Cur.Reset(); }
			else { Cur.AppendChar(C); }
		}
		Out.Add(Cur);
	}

	// Inverse of PageClassFields: assign one flattened byte-breakdown field by its (prefix-stripped) key.
	// Unknown keys (e.g. the runtime-scalar "data_bytes"/"page_count" columns that share the root_/
	// streaming_ prefix) are ignored.
	static void AssignPageClassField(Nanite::FNaniteMeshDataStatsPageClass& P, const FString& Key, uint64 V)
	{
		if      (Key == TEXT("cluster_headers"))   { P.ClusterHeaders = V; }
		else if (Key == TEXT("material_table"))    { P.MaterialTable = V; }
		else if (Key == TEXT("bone_influence"))    { P.BoneInfluence = V; }
		else if (Key == TEXT("brick_data"))        { P.BrickData = V; }
		else if (Key == TEXT("extended_data"))     { P.ExtendedData = V; }
		else if (Key == TEXT("decode_info"))       { P.DecodeInfo = V; }
		else if (Key == TEXT("index"))             { P.Index = V; }
		else if (Key == TEXT("position"))          { P.Position = V; }
		else if (Key == TEXT("attribute"))         { P.Attribute = V; }
		else if (Key == TEXT("uvs"))               { P.UVs = V; }
		else if (Key == TEXT("colors"))            { P.Colors = V; }
		else if (Key == TEXT("normals"))           { P.Normals = V; }
		else if (Key == TEXT("tangents"))          { P.Tangents = V; }
		else if (Key == TEXT("curve_radius"))      { P.CurveRadius = V; }
		else if (Key == TEXT("attribute_padding")) { P.AttributePadding = V; }
		else if (Key == TEXT("page_headers"))      { P.PageHeaders = V; }
		else if (Key == TEXT("disk_bytes"))        { P.DiskBytes = V; }
		else if (Key == TEXT("num_pages"))         { P.NumPages = (uint32)V; }
		else if (Key == TEXT("num_clusters"))      { P.NumClusters = (uint32)V; }
	}

	// Inverse of the Lex* helpers (string label -> enum). Unknown labels fall back to the neutral value.
	static EMeshKind MeshKindFromString(const FString& S)
	{
		if (S == TEXT("StaticMesh"))          { return EMeshKind::StaticMesh; }
		if (S == TEXT("NaniteDisplacedMesh")) { return EMeshKind::NaniteDisplacedMesh; }
		if (S == TEXT("SkeletalMesh"))        { return EMeshKind::SkeletalMesh; }
		return EMeshKind::Unknown;
	}

	static EFallbackType FallbackTypeFromString(const FString& S)
	{
		if (S == TEXT("DisplacedMesh"))     { return EFallbackType::DisplacedMesh; }
		if (S == TEXT("Landscape"))         { return EFallbackType::Landscape; }
		if (S == TEXT("HiResSource"))       { return EFallbackType::HiResSource; }
		if (S == TEXT("FullFallback"))      { return EFallbackType::FullFallback; }
		if (S == TEXT("ReducedFallback"))   { return EFallbackType::ReducedFallback; }
		if (S == TEXT("NoFallback"))        { return EFallbackType::NoFallback; }
		if (S == TEXT("StaticNonNanite"))   { return EFallbackType::StaticNonNanite; }
		if (S == TEXT("SkeletalNanite"))    { return EFallbackType::SkeletalNanite; }
		if (S == TEXT("SkeletalNonNanite")) { return EFallbackType::SkeletalNonNanite; }
		return EFallbackType::Unknown;
	}

	static ENaniteGenerateFallback GenerateFallbackFromString(const FString& S)
	{
		return S == TEXT("Enabled") ? ENaniteGenerateFallback::Enabled : ENaniteGenerateFallback::PlatformDefault;
	}

	static ENaniteFallbackTarget FallbackTargetFromString(const FString& S)
	{
		if (S == TEXT("PercentTriangles")) { return ENaniteFallbackTarget::PercentTriangles; }
		if (S == TEXT("RelativeError"))    { return ENaniteFallbackTarget::RelativeError; }
		return ENaniteFallbackTarget::Auto;
	}

	// Parse one previously-written CSV, appending reconstructed meshes to OutMeshes and folding each
	// into Agg. Returns false only on a hard read error (a header-only file is a no-op success).
	static bool ParseMergedCsvFile(const FString& Path, TArray<FMeshStats>& OutMeshes, FAggregate& Agg, int32& OutRows)
	{
		OutRows = 0;

		FString Content;
		if (!FFileHelper::LoadFileToString(Content, *Path))
		{
			UE_LOGF(LogDumpNaniteMeshStats, Error, "Could not read merge input CSV: %ls", *Path);
			return false;
		}

		TArray<FString> Lines;
		Content.ParseIntoArrayLines(Lines, /*bCullEmpty=*/ true);
		if (Lines.Num() < 2)
		{
			UE_LOGF(LogDumpNaniteMeshStats, Warning, "Merge input has no data rows: %ls", *Path);
			return true;
		}

		// Header -> first-seen column index. The stats CSV intentionally repeats a couple of names
		// (root_disk_bytes / streaming_disk_bytes appear as both a runtime scalar and a flattened
		// byte-breakdown field, with identical values); keeping the first occurrence keeps the scalar
		// readers pointed at the scalar column.
		TArray<FString> Header;
		ParseCsvLine(Lines[0], Header);
		TMap<FString, int32> ColIndex;
		for (int32 i = 0; i < Header.Num(); ++i)
		{
			if (!ColIndex.Contains(Header[i]))
			{
				ColIndex.Add(Header[i], i);
			}
		}
		// Tolerate the pre-rename column name.
		if (!ColIndex.Contains(TEXT("fallback_type")))
		{
			if (const int32* Old = ColIndex.Find(TEXT("fallback_provenance")))
			{
				ColIndex.Add(TEXT("fallback_type"), *Old);
			}
		}

		TArray<FString> Fields;
		auto Col = [&ColIndex, &Fields](const TCHAR* Name) -> const FString*
		{
			const int32* Idx = ColIndex.Find(Name);
			return (Idx && *Idx >= 0 && *Idx < Fields.Num()) ? &Fields[*Idx] : nullptr;
		};
		auto GetStr  = [&Col](const TCHAR* Name) -> FString { const FString* P = Col(Name); return P ? *P : FString(); };
		auto GetU64  = [&Col](const TCHAR* Name) -> uint64  { const FString* P = Col(Name); return P ? (uint64)FCString::Strtoui64(**P, nullptr, 10) : 0; };
		auto GetI64  = [&Col](const TCHAR* Name) -> int64   { const FString* P = Col(Name); return P ? FCString::Atoi64(**P) : 0; };
		auto GetI32  = [&Col](const TCHAR* Name) -> int32   { const FString* P = Col(Name); return P ? FCString::Atoi(**P) : 0; };
		auto GetF    = [&Col](const TCHAR* Name) -> float   { const FString* P = Col(Name); return P ? (float)FCString::Atof(**P) : 0.0f; };
		auto GetBool = [&Col](const TCHAR* Name) -> bool    { const FString* P = Col(Name); return P && (P->Equals(TEXT("1")) || P->Equals(TEXT("true"), ESearchCase::IgnoreCase)); };
		auto GetHex  = [&Col](const TCHAR* Name) -> uint32  { const FString* P = Col(Name); return P ? (uint32)FCString::Strtoui64(**P, nullptr, 16) : 0u; };

		for (int32 LineIdx = 1; LineIdx < Lines.Num(); ++LineIdx)
		{
			Fields.Reset();
			ParseCsvLine(Lines[LineIdx], Fields);
			const FString AssetPath = GetStr(TEXT("asset_path"));
			if (AssetPath.IsEmpty() || AssetPath == TEXT("__TOTALS__"))
			{
				continue; // skip the trailing aggregate/totals row and any blank lines
			}

			FMeshStats M;
			M.AssetPath          = AssetPath;
			M.AssetType          = GetStr(TEXT("asset_type"));
			M.PlatformName       = GetStr(TEXT("platform"));
			M.Descriptor         = GetStr(TEXT("descriptor"));
			M.bIsLandscape       = M.Descriptor.StartsWith(TEXT("ls_"));
			M.bStatsPopulated    = GetBool(TEXT("stats_populated"));
			M.FallbackType       = FallbackTypeFromString(GetStr(TEXT("fallback_type")));
			M.MeshKind           = MeshKindFromString(GetStr(TEXT("mesh_kind")));

			M.bIsNanite          = GetBool(TEXT("is_nanite"));
			M.NaniteGpuBytes     = GetU64(TEXT("nanite_gpu_bytes"));
			M.NaniteBytesSource  = GetStr(TEXT("nanite_bytes_source"));
			M.NonNaniteBytes     = GetU64(TEXT("non_nanite_bytes"));

			M.bHasNaniteResources = GetBool(TEXT("has_nanite_resources"));
			M.NumClusters        = (uint32)GetU64(TEXT("num_clusters"));
			M.NumInputTriangles  = (uint32)GetU64(TEXT("num_input_triangles"));
			M.NumInputVertices   = (uint32)GetU64(TEXT("num_input_vertices"));
			M.NumInputCurves     = (uint32)GetU64(TEXT("num_input_curves"));
			M.NumRootPages       = (uint32)GetU64(TEXT("num_root_pages"));
			M.PositionPrecision  = GetI32(TEXT("position_precision"));
			M.NormalPrecision    = GetI32(TEXT("normal_precision"));
			M.TangentPrecision   = GetI32(TEXT("tangent_precision"));
			M.ResourceFlags      = GetHex(TEXT("resource_flags"));
			M.PersistentHash     = GetHex(TEXT("persistent_hash"));
			M.ContainerBytes     = GetU64(TEXT("container_bytes"));
			M.RootDataBytes      = GetI64(TEXT("root_data_bytes"));
			M.RootDiskBytes      = GetU64(TEXT("root_disk_bytes"));
			M.StreamingDiskBytes = GetU64(TEXT("streaming_disk_bytes"));
			M.RootPageCount      = GetI32(TEXT("root_page_count"));
			M.StreamingPageCount = GetI32(TEXT("streaming_page_count"));

			M.ByteStats.HierarchyBytes    = GetU64(TEXT("stats_hierarchy_bytes"));
			M.ByteStats.RootDataBytes     = GetU64(TEXT("stats_root_data_bytes"));
			M.ByteStats.NumInputTriangles = GetU64(TEXT("stats_num_input_triangles"));
			M.ByteStats.NumInputVertices  = GetU64(TEXT("stats_num_input_vertices"));
			M.ByteStats.SerializedDiskBytes  = GetU64(TEXT("stats_serialized_disk_bytes"));
			M.ByteStats.OodleCompressedBytes = GetU64(TEXT("stats_oodle_compressed_bytes"));

			M.NumSourceModels        = GetI32(TEXT("num_source_models"));
			M.NumLODs                = GetI32(TEXT("num_lods"));
			M.NumPreAuthoredLODs     = GetI32(TEXT("num_preauthored_lods"));
			M.NumAutoGenLODs         = GetI32(TEXT("num_autogen_lods"));
			M.bHiResSourceValid      = GetBool(TEXT("hires_source_valid"));
			M.bHasNaniteFallbackMesh = GetBool(TEXT("has_nanite_fallback_mesh"));
			M.FallbackGeometryBytes  = GetU64(TEXT("fallback_geometry_bytes"));

			M.bNaniteEnabled              = GetBool(TEXT("nanite_enabled"));
			M.SettingsPositionPrecision   = GetI32(TEXT("settings_position_precision"));
			M.SettingsNormalPrecision     = GetI32(TEXT("settings_normal_precision"));
			M.SettingsTangentPrecision    = GetI32(TEXT("settings_tangent_precision"));
			M.KeepPercentTriangles        = GetF(TEXT("keep_percent_triangles"));
			M.TrimRelativeError           = GetF(TEXT("trim_relative_error"));
			M.GenerateFallback            = GenerateFallbackFromString(GetStr(TEXT("generate_fallback")));
			M.FallbackTarget              = FallbackTargetFromString(GetStr(TEXT("fallback_target")));
			M.FallbackPercentTriangles    = GetF(TEXT("fallback_percent_triangles"));
			M.FallbackRelativeError       = GetF(TEXT("fallback_relative_error"));
			M.bFallbackPotentiallyReduced = GetBool(TEXT("fallback_potentially_reduced"));
			M.bDistanceFieldPresent       = GetBool(TEXT("distance_field_present"));
			M.bRayTracingProxyPresent     = GetBool(TEXT("ray_tracing_proxy_present"));
			M.BaseMeshPath                = GetStr(TEXT("base_mesh"));
			M.DisplacementMapsDesc        = GetStr(TEXT("displacement_maps"));
			if (const FString* Rel = Col(TEXT("displaced_relative_error")); Rel && !Rel->IsEmpty())
			{
				M.DisplacedRelativeError = (float)FCString::Atof(**Rel);
			}
			if (const FString* Nm = Col(TEXT("num_displacement_maps")); Nm && !Nm->IsEmpty())
			{
				M.NumDisplacementMaps = FCString::Atoi(**Nm);
			}
			if (const FString* Rg = Col(TEXT("base_mesh_mask_regions")); Rg && !Rg->IsEmpty())
			{
				M.BaseMeshMaskRegions = FCString::Atoi(**Rg);
			}
			if (const FString* Bt = Col(TEXT("base_mesh_triangles")); Bt && !Bt->IsEmpty())
			{
				M.BaseMeshTriangles = FCString::Atoi(**Bt);
			}

			// Flattened byte-breakdown columns -> Root / Streaming page classes.
			for (const TPair<FString, int32>& Kv : ColIndex)
			{
				if (Kv.Key.StartsWith(TEXT("root_")))
				{
					AssignPageClassField(M.ByteStats.Root, Kv.Key.RightChop(5), GetU64(*Kv.Key));
				}
				else if (Kv.Key.StartsWith(TEXT("streaming_")))
				{
					AssignPageClassField(M.ByteStats.Streaming, Kv.Key.RightChop(10), GetU64(*Kv.Key));
				}
			}

			Agg.Accumulate(M);
			OutMeshes.Add(MoveTemp(M));
			++OutRows;
		}

		return true;
	}

	// Resolve the CSV inputs (explicit -MergeInput= paths plus a scan of -MergeDir= for
	// */nanite_mesh_stats.csv), merge them, and write the combined report to -OutDir.
	static int32 RunMerge(const FCommandletArgs& Args)
	{
		IFileManager& FM = IFileManager::Get();

		TArray<FString> CsvPaths = Args.MergeInputs;
		if (!Args.MergeDir.IsEmpty())
		{
			// Recursively find every nanite_mesh_stats.csv under MergeDir (covers the directory itself
			// and any chunk subdirectories), but never re-ingest a report we are about to (over)write.
			TArray<FString> Found;
			FM.FindFilesRecursive(Found, *Args.MergeDir, TEXT("nanite_mesh_stats.csv"), /*Files=*/ true, /*Directories=*/ false);
			for (const FString& Candidate : Found)
			{
				if (!Args.OutDir.IsEmpty() && FPaths::IsUnderDirectory(Candidate, Args.OutDir))
				{
					continue; // skip a prior merged output living under -OutDir
				}
				CsvPaths.AddUnique(Candidate);
			}
		}

		if (CsvPaths.IsEmpty())
		{
			UE_LOGF(LogDumpNaniteMeshStats, Error,
				"Merge mode: no input CSVs. Pass -MergeInput=<nanite_mesh_stats.csv> (repeatable) "
				"and/or -MergeDir=<dir> (scanned for */nanite_mesh_stats.csv).");
			return 1;
		}

		CsvPaths.Sort(); // deterministic merge order

		TArray<FMeshStats> Meshes;
		FAggregate Agg;
		for (const FString& Path : CsvPaths)
		{
			int32 Rows = 0;
			if (!ParseMergedCsvFile(Path, Meshes, Agg, Rows))
			{
				continue; // hard read error already logged; skip this file
			}
			UE_LOGF(LogDumpNaniteMeshStats, Display, "Merged %d row(s) from %ls", Rows, *Path);
		}

		if (Meshes.IsEmpty())
		{
			UE_LOGF(LogDumpNaniteMeshStats, Error, "Merge mode: no mesh rows parsed from %d input file(s)", CsvPaths.Num());
			return 1;
		}

		UE_LOGF(LogDumpNaniteMeshStats, Warning,
			"Merge mode reconstructs from CSV, which does not carry per-mesh non_nanite_lods arrays; "
			"the merged JSON omits them (see each source run's own JSON for per-LOD detail).");

		// Byte stats are per-platform (encodings differ per target), so summing across platforms is
		// almost always a mistake. Merge anyway (the caller may want a combined census), but warn loudly
		// and label the report "mixed(...)" so the totals are never silently attributed to one platform.
		const TArray<FString> MergedPlatforms = CollectDistinctPlatforms(Meshes);
		if (MergedPlatforms.Num() > 1)
		{
			UE_LOGF(LogDumpNaniteMeshStats, Warning,
				"Merge mode combined reports from %d different platforms (%ls); aggregate byte totals mix "
				"incompatible per-platform encodings. The report is labeled 'mixed(...)'. Merge per-platform "
				"runs separately if you need comparable size numbers.",
				MergedPlatforms.Num(), *FString::Join(MergedPlatforms, TEXT(", ")));
		}

		// Optionally backfill base_mesh/displacement for displaced rows missing it (older CSVs): loads
		// each asset (no build) to read its serialized Parameters, GC'd periodically to bound memory.
		if (Args.bResolveNames)
		{
			int32 Attempted = 0;
			int32 Resolved = 0;
			TMap<FString, FBaseMeshInfo> RegionCache; // base-mesh facts are shared across many displaced meshes
			for (FMeshStats& M : Meshes)
			{
				if (M.MeshKind != EMeshKind::NaniteDisplacedMesh || !M.BaseMeshPath.IsEmpty())
				{
					continue;
				}
				++Attempted;
				if (UNaniteDisplacedMesh* DM = LoadObject<UNaniteDisplacedMesh>(nullptr, *M.AssetPath))
				{
					if (const UStaticMesh* Base = DM->Parameters.BaseMesh)
					{
						M.BaseMeshPath = Base->GetPathName();
					}
					M.DisplacedRelativeError = DM->Parameters.RelativeError;
					M.NumDisplacementMaps = DM->Parameters.DisplacementMaps.Num();
					{
						const int32 MaskCh = DM->Parameters.DisplacementMaps.IsValidIndex(0)
							? DM->Parameters.DisplacementMaps[0].MaskUVChannel : 1;
						const FString CacheKey = M.BaseMeshPath + TEXT("|") + FString::FromInt(MaskCh);
						FBaseMeshInfo Bi;
						if (const FBaseMeshInfo* Cached = RegionCache.Find(CacheKey))
						{
							Bi = *Cached;
						}
						else
						{
							Bi = ComputeBaseMeshInfo(DM->Parameters.BaseMesh, MaskCh);
							RegionCache.Add(CacheKey, Bi);
						}
						M.BaseMeshMaskRegions = Bi.MaskRegions;
						M.BaseMeshTriangles = Bi.Triangles;
					}
					TArray<FString> Parts;
					for (const FNaniteDisplacedMeshDisplacementMap& Map : DM->Parameters.DisplacementMaps)
					{
						if (Map.Texture)
						{
							Parts.Add(FString::Printf(TEXT("%ls@%.4g|uv=%d|mask=%d|c=%.4g"), *Map.Texture->GetPathName(), Map.Magnitude, Map.UVChannel, Map.MaskUVChannel, Map.Center));
						}
					}
					M.DisplacementMapsDesc = FString::Join(Parts, TEXT(";"));
					if (!M.BaseMeshPath.IsEmpty())
					{
						++Resolved;
					}
				}
				if ((Attempted % 500) == 0)
				{
					UE_LOGF(LogDumpNaniteMeshStats, Display, "  ...resolved %d/%d displaced-mesh names", Resolved, Attempted);
					CollectGarbage(RF_NoFlags);
				}
			}
			UE_LOGF(LogDumpNaniteMeshStats, Display, "Resolved base mesh + displacement for %d of %d displaced mesh(es)", Resolved, Attempted);
		}

		if (!WriteOutputs(Args, Meshes, Agg))
		{
			return 1;
		}

		UE_LOGF(LogDumpNaniteMeshStats, Display, "Merged %d file(s) into %d mesh row(s); wrote combined report to %ls",
			CsvPaths.Num(), Meshes.Num(), *Args.OutDir);
		return 0;
	}
}

UDumpNaniteMeshStatsCommandlet::UDumpNaniteMeshStatsCommandlet(const FObjectInitializer& Init)
	: Super(Init)
{
}

#if WITH_EDITOR
void UDumpNaniteMeshStatsCommandlet::RebuildSkeletalMeshRenderData(USkeletalMesh& SkeletalMesh, const ITargetPlatform& TargetPlatform,
	TFunctionRef<void(FSkeletalMeshRenderData*)> UseRenderData)
{
	// Loading the mesh already built and cached its render data, so a plain rebuild would read that back. A new
	// derived data GUID makes the build miss the cache. The commandlet never saves, so the GUID change stays in memory.
	SkeletalMesh.InvalidateDeriveDataCacheGUID();

	if (&TargetPlatform == GetTargetPlatformManagerRef().GetRunningTargetPlatform())
	{
		// CacheDerivedData() is private on USkeletalMesh, so build through the public Build() and wait for it.
		SkeletalMesh.Build();
		if (SkeletalMesh.IsCompiling())
		{
			USkinnedAsset* PendingAssets[] = { &SkeletalMesh };
			FSkinnedAssetCompilingManager::Get().FinishCompilation(PendingAssets);
		}
		UseRenderData(SkeletalMesh.GetResourceForRendering());
		return;
	}

	// The (deprecated in 5.4) scoped API is the only public way to get another platform's skeletal render data. It
	// lives only for this scope, so the caller uses it here.
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	FScopedSkeletalMeshRenderData Scoped(&SkeletalMesh);
	{
		// The scope locks the mesh's properties for this thread's build. Without the build scope, reading them here
		// (the platform build and the caller's collection both do) waits on that same lock and never returns.
		FSkinnedAssetAsyncBuildScope AsyncBuildScope(&SkeletalMesh);
		USkeletalMesh::GetPlatformSkeletalMeshRenderData(&TargetPlatform, Scoped);
		UseRenderData(const_cast<FSkeletalMeshRenderData*>(Scoped.GetData()));
	}
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}
#endif

int32 UDumpNaniteMeshStatsCommandlet::Main(const FString& FullCommandLine)
{
	using namespace UE::NaniteDisplacedMesh::Private::DumpMeshStats;

	UE_LOGF(LogDumpNaniteMeshStats, Display, "--------------------------------------------------------------");
	UE_LOGF(LogDumpNaniteMeshStats, Display, "DumpNaniteMeshStats");
	ON_SCOPE_EXIT
	{
		UE_LOGF(LogDumpNaniteMeshStats, Display, "DumpNaniteMeshStats complete");
		UE_LOGF(LogDumpNaniteMeshStats, Display, "--------------------------------------------------------------");
	};

	FCommandletArgs Args;
	if (!ParseArgs(FullCommandLine, Args))
	{
		return 1;
	}

	// Merge mode: no asset is loaded or built; re-emit one combined report from existing CSVs.
	if (!Args.MergeInputs.IsEmpty() || !Args.MergeDir.IsEmpty())
	{
		IFileManager::Get().MakeDirectory(*Args.OutDir, /*Tree=*/ true);
		return RunMerge(Args);
	}

	WarnIfNoForcedRebuild();

	ITargetPlatformManagerModule& TPM = GetTargetPlatformManagerRef();
	ITargetPlatform* TargetPlatform = Args.PlatformName.IsEmpty()
		? TPM.GetRunningTargetPlatform()
		: TPM.FindTargetPlatform(Args.PlatformName);

	if (!TargetPlatform)
	{
		UE_LOGF(LogDumpNaniteMeshStats, Error, "Unknown target platform: %ls", *Args.PlatformName);
		return 1;
	}

	UE_LOGF(LogDumpNaniteMeshStats, Display, "Target platform: %ls%ls",
		*TargetPlatform->PlatformName(),
		(TargetPlatform == TPM.GetRunningTargetPlatform()) ? TEXT(" (running)") : TEXT(""));

	IFileManager::Get().MakeDirectory(*Args.OutDir, /*Tree=*/ true);

	TArray<FMeshStats> Meshes;
	FAggregate Agg;
	int32 NumFailed = 0;

	// Building each mesh's Nanite data loads the source asset (and, for landscapes, every Nanite
	// component) into memory. Nothing we keep past a package is a UObject -- Meshes/Agg hold only POD
	// FMeshStats -- so we periodically purge to bound resident memory on a large -DDC=Cold census.
	// GC only happens at the package boundary: FResolvedAsset holds a raw UObject* and a single package
	// can expand to many assets, so collecting mid-inner-loop could free entries still pending in Resolved.
	constexpr int32 AssetsPerGarbageCollect = 200;
	int32 NumAssetsSinceGC = 0;

	for (const FString& Package : Args.Packages)
	{
		TArray<FResolvedAsset> Resolved = ResolveAssets(Package);
		if (Resolved.IsEmpty())
		{
			UE_LOGF(LogDumpNaniteMeshStats, Error,
				"Could not load any Nanite-buildable asset from %ls "
				"(supported: UStaticMesh, UNaniteDisplacedMesh, ALandscapeProxy with bEnableNanite)",
				*Package);
			++NumFailed;
			continue;
		}

		for (const FResolvedAsset& Asset : Resolved)
		{
			const double StartTime = FPlatformTime::Seconds();
			FMeshStats Stats;
			if (!BuildAndCollect(Asset, *TargetPlatform, Stats))
			{
				UE_LOGF(LogDumpNaniteMeshStats, Error, "Build produced no Nanite data for %ls", *Asset.SourcePackagePath);
				++NumFailed;
				continue;
			}
			const double ElapsedSec = FPlatformTime::Seconds() - StartTime;
			UE_LOGF(LogDumpNaniteMeshStats, Display, "Collected %ls stats for %ls (%ls, populated=%ls) in %.2fs",
				*Stats.AssetType, *Stats.AssetPath, LexFallbackType(Stats.FallbackType),
				Stats.bStatsPopulated ? TEXT("true") : TEXT("false"), ElapsedSec);

			Agg.Accumulate(Stats);
			Meshes.Add(MoveTemp(Stats));
			++NumAssetsSinceGC;
		}

		// Safe to collect here: Resolved is fully drained, so no live UObject* survives into the next package.
		if (NumAssetsSinceGC >= AssetsPerGarbageCollect)
		{
			UE_LOGF(LogDumpNaniteMeshStats, Display, "Collected %d mesh(es); running garbage collection to bound memory", Meshes.Num());
			CollectGarbage(RF_NoFlags);
			NumAssetsSinceGC = 0;
		}
	}

	if (Meshes.IsEmpty())
	{
		UE_LOGF(LogDumpNaniteMeshStats, Error, "No meshes were collected; nothing to write");
		return 1;
	}

	if (!WriteOutputs(Args, Meshes, Agg))
	{
		return 1;
	}

	if (NumFailed > 0)
	{
		UE_LOGF(LogDumpNaniteMeshStats, Warning, "%d input package(s) failed to resolve/build; wrote stats for %d mesh(es)",
			NumFailed, Meshes.Num());
	}

	return NumFailed > 0 ? 1 : 0;
}
