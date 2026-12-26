// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "DumpNaniteFingerprintCommandlet.h"

#include "AssetRegistry/ARFilter.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "CollectionManagerModule.h"
#include "Engine/Level.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "ICollectionContainer.h"
#include "ICollectionManager.h"
#include "LandscapeNaniteComponent.h"
#include "LandscapeProxy.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Misc/CommandLine.h"
#include "Misc/Crc.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "DerivedDataCacheKey.h"
#include "Misc/ScopeExit.h"
#include "Nanite/NaniteMeshDataSection.h"
#include "NaniteDisplacedMesh.h"
#include "NaniteDisplacedMeshLog.h"
#include "RayTracingGeometry.h"
#include "Rendering/NaniteResources.h"
#include "RenderUtils.h"
#include "Serialization/MemoryWriter.h"
#include "StaticMeshBuild/StaticMeshBuildEvents.h"
#include "StaticMeshDerivedData.h"
#include "StaticMeshEngineRenderData.h"
#include "StaticMeshNaniteBuildData.h"
#include "StaticMeshNaniteData.h"
#include "StaticMeshResources.h"
#include "UObject/Package.h"
#include "UObject/UObjectHash.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(DumpNaniteFingerprintCommandlet)

DEFINE_LOG_CATEGORY_STATIC(LogDumpNaniteFingerprint, Log, All);

namespace UE::NaniteDisplacedMesh::Private::DumpFingerprint
{
	struct FCommandletArgs
	{
		TArray<FString> Packages;
		FString OutFile;
		FString OutDir;
		FString PlatformName; // Empty => running platform.
		int32 Iterations = 1; // > 1 enables loop-and-dedup mode (writes distinct fingerprints + summary).
		// When set, multi-iteration mode only writes its per-fingerprint and summary files if
		// the run actually observed divergence (>1 unique fingerprint or any failures).
		// Deterministic assets produce no output files. Useful for batch runs where the goal
		// is to surface only the assets that need investigation.
		bool bOnlyWriteOnDivergence = false;

		// Asset enumeration mode: scan the asset registry for Nanite-enabled assets and
		// write a -PackageList-compatible text file. Used to generate a representative
		// content slice without manually maintaining the list.
		bool bEnumerateNaniteAssets = false;
		FString PathFilter;              // e.g. /Game/Athena — limits the AR scan
		FString CollectionFilter;        // e.g. "Audit_InCook" or "Local:Foo/Bar" — narrows
		                                  // AR queries to assets in the named collection. ANDs
		                                  // with PathFilter when both are set.
		FString DebugScanPath;           // e.g. /Game/NaniteDisplacement — diagnostic only;
		                                  // scans this path with no class filter and logs the
		                                  // unique class paths found. Used to figure out why a
		                                  // class query is returning zero results for a path you
		                                  // know contains assets.
		bool bRescanAllContent = false;  // -RescanAllContent forces ScanPathsSynchronous on /Game
		                                  // before any per-type query. Slow on first run for big
		                                  // projects (cached on subsequent runs) but ensures the
		                                  // AR has everything indexed — covers content paths the
		                                  // default scan misses (external-actor packaging, plugin
		                                  // content, project-specific exclusions in DefaultEngine.ini).
		bool bSkipStaticMesh = false;    // -SkipStaticMesh excludes UStaticMesh from the list
		bool bSkipDisplacedMesh = false; // -SkipDisplacedMesh excludes UNaniteDisplacedMesh
		bool bIncludeLandscapes = false; // -IncludeLandscapes scans UWorld assets for landscape
		                                  // proxies with bEnableNanite. Opt-in because it loads
		                                  // every matching UWorld, which is slow at Fortnite scale.
		bool bIncludeNonNaniteStaticMeshes = false; // -IncludeNonNaniteStaticMeshes lists ALL
		                                  // UStaticMesh, not just NaniteEnabled=True ones (for a
		                                  // Nanite-vs-non-Nanite build-size census).
		bool bIncludeSkeletalMeshes = false; // -IncludeSkeletalMeshes lists USkeletalMesh (Nanite
		                                  // and non-Nanite).
		// > 0 enables sampling: SampleSize per asset type, applied independently. Up to five asset types
		// are sampled separately — Nanite UStaticMesh, non-Nanite UStaticMesh (-IncludeNonNaniteStaticMeshes),
		// UNaniteDisplacedMesh, USkeletalMesh (-IncludeSkeletalMeshes), and landscape worlds
		// (-IncludeLandscapes) — so up to 5N total when every -Include* type is enabled. Nanite UStaticMesh
		// is stratified into 5 log-scale triangle-count buckets; the other types use a package-path-hash
		// pseudo-shuffle. Selection is deterministic across runs given the same asset set.
		int32 SampleSize = 0;
	};

	struct FFingerprintInputs
	{
		Nanite::FResources* Resources = nullptr;
		// Cache identity of the streaming pages. Static meshes only; displaced meshes inline their pages.
		const FStaticMeshNaniteEditorData* NaniteEditorData = nullptr;

		// Stored in the form that actually hits the DDC: FMeshDataSectionArray is converted
		// to FStaticMeshSectionArray at PutValue time for displaced meshes; static meshes are
		// natively FStaticMeshSectionArray. Section fields below (bool flags, UV densities)
		// only exist on FStaticMeshSection, so we use it as the unified representation.
		FStaticMeshSectionArray Sections;
		FString AssetTypeName;

		// Bytes that hit the DDC for this asset type.
		//   NaniteDisplacedMesh: FResources::Serialize + FStaticMeshSectionArray serialize.
		//   UStaticMesh:         FStaticMeshRenderData::Serialize (the "MeshData" DDC value;
		//                        per-LOD SerializeBuffers is not ENGINE_API-exported so it
		//                        is not included here).
		uint32 DDCPayloadCrc = 0;
		int64  DDCPayloadBytes = 0;

		// Just the FResources::Serialize portion. Comparable across both asset types and
		// useful for narrowing "did Nanite output change?" independently of surrounding state.
		uint32 NanitePayloadCrc = 0;
		int64  NanitePayloadBytes = 0;

		// Literal DDC key string + per-LOD keys for static meshes. The string is what gets
		// hashed into ddc_key_hash, so when the hash flips between two builds (different
		// platforms, CL bumps, CVar flips), a textual diff on this field shows exactly
		// which suffix tokens changed (_arm64, RT0/RT1, _TOO/_NVTS, _IB<x>, etc.).
		FString StaticMeshDerivedDataKey;
		TArray<FString> LODDerivedDataKeys;

		// Multi-line textual breakdown of the components feeding CreateDerivedDataKeyHash
		// for displaced meshes (returned by UNaniteDisplacedMesh::GetDerivedDataKeyDescription).
		// The embedded base_mesh_static_mesh_key carries the same per-platform suffix tokens
		// that StaticMeshDerivedDataKey shows for static-mesh assets, so cross-platform key
		// flips can be localized via diff.
		FString DisplacedMeshDerivedDataKeyDescription;

		// Ray tracing fallback / proxy (UStaticMesh only — UNaniteDisplacedMesh carries no
		// static-mesh RT proxy). The proxy is the output fed by PrepareRayTracingFallbackBuild
		// and lives on FStaticMeshRenderData as a sibling of the Nanite resources, so it is NOT
		// part of FResources: none of NanitePayloadCrc / the crc_* buffer fields / per-page /
		// per-section signals reflect it. It only folds opaquely into DDCPayloadCrc (the full
		// FStaticMeshRenderData::Serialize). RayTracingProxy is borrowed from the live RenderData
		// (owned by the UStaticMesh, which outlives EmitFingerprint) — do not free it here.
		bool bHaveRayTracingProxySettings = false;
		FMeshRayTracingProxySettings RayTracingProxySettings;
		FStaticMeshRayTracingProxy* RayTracingProxy = nullptr;
	};

	static bool ParseArgs(const FString& FullCommandLine, FCommandletArgs& OutArgs)
	{
		TArray<FString> Tokens;
		TArray<FString> Switches;
		UCommandlet::ParseCommandLine(*FullCommandLine, Tokens, Switches);

		FString SinglePackage;
		FString PackageListPath;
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
					UE_LOGF(LogDumpNaniteFingerprint, Error, "Could not read -PackageList file: %ls", *PackageListPath);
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
			else if (FParse::Value(*Switch, TEXT("OutFile="), OutArgs.OutFile))
			{
			}
			else if (FParse::Value(*Switch, TEXT("OutDir="), OutArgs.OutDir))
			{
			}
			else if (FParse::Value(*Switch, TEXT("Platform="), OutArgs.PlatformName))
			{
			}
			else if (FParse::Value(*Switch, TEXT("Iterations="), OutArgs.Iterations))
			{
			}
			else if (FParse::Value(*Switch, TEXT("PathFilter="), OutArgs.PathFilter))
			{
			}
			else if (FParse::Value(*Switch, TEXT("CollectionFilter="), OutArgs.CollectionFilter))
			{
			}
			else if (FParse::Value(*Switch, TEXT("DebugScanPath="), OutArgs.DebugScanPath))
			{
			}
			else if (Switch.Equals(TEXT("RescanAllContent"), ESearchCase::IgnoreCase))
			{
				OutArgs.bRescanAllContent = true;
			}
			else if (FParse::Value(*Switch, TEXT("SampleSize="), OutArgs.SampleSize))
			{
			}
			else if (Switch.Equals(TEXT("EnumerateNaniteAssets"), ESearchCase::IgnoreCase))
			{
				OutArgs.bEnumerateNaniteAssets = true;
			}
			else if (Switch.Equals(TEXT("SkipStaticMesh"), ESearchCase::IgnoreCase))
			{
				OutArgs.bSkipStaticMesh = true;
			}
			else if (Switch.Equals(TEXT("SkipDisplacedMesh"), ESearchCase::IgnoreCase))
			{
				OutArgs.bSkipDisplacedMesh = true;
			}
			else if (Switch.Equals(TEXT("IncludeLandscapes"), ESearchCase::IgnoreCase))
			{
				OutArgs.bIncludeLandscapes = true;
			}
			else if (Switch.Equals(TEXT("IncludeNonNaniteStaticMeshes"), ESearchCase::IgnoreCase))
			{
				OutArgs.bIncludeNonNaniteStaticMeshes = true;
			}
			else if (Switch.Equals(TEXT("IncludeSkeletalMeshes"), ESearchCase::IgnoreCase))
			{
				OutArgs.bIncludeSkeletalMeshes = true;
			}
			else if (Switch.Equals(TEXT("OnlyWriteOnDivergence"), ESearchCase::IgnoreCase))
			{
				OutArgs.bOnlyWriteOnDivergence = true;
			}
		}

		// Enumerate mode has its own validation — only needs OutFile, no packages.
		if (OutArgs.bEnumerateNaniteAssets)
		{
			if (OutArgs.OutFile.IsEmpty())
			{
				UE_LOGF(LogDumpNaniteFingerprint, Error, "-EnumerateNaniteAssets requires -OutFile=path.txt");
				return false;
			}
			if (OutArgs.bSkipStaticMesh && OutArgs.bSkipDisplacedMesh && !OutArgs.bIncludeLandscapes && !OutArgs.bIncludeSkeletalMeshes)
			{
				UE_LOGF(LogDumpNaniteFingerprint, Error,
					"Cannot skip both UStaticMesh and UNaniteDisplacedMesh without -IncludeLandscapes or -IncludeSkeletalMeshes — result would be empty");
				return false;
			}
			if (OutArgs.SampleSize < 0)
			{
				UE_LOGF(LogDumpNaniteFingerprint, Error, "-SampleSize must be >= 0 (0 disables sampling, got %d)", OutArgs.SampleSize);
				return false;
			}
			return true;
		}

		if (OutArgs.Packages.IsEmpty())
		{
			UE_LOGF(LogDumpNaniteFingerprint, Error, "No packages specified. Pass -Package=/Game/... or -PackageList=foo.txt (or -EnumerateNaniteAssets to generate one)");
			return false;
		}

		if (OutArgs.Iterations < 1)
		{
			UE_LOGF(LogDumpNaniteFingerprint, Error, "-Iterations must be >= 1 (got %d)", OutArgs.Iterations);
			return false;
		}

		const bool bSingle = OutArgs.Packages.Num() == 1;
		if (bSingle && OutArgs.OutFile.IsEmpty() && OutArgs.OutDir.IsEmpty())
		{
			UE_LOGF(LogDumpNaniteFingerprint, Error, "Specify -OutFile= for single-package mode or -OutDir= for batch mode");
			return false;
		}
		if (!bSingle && OutArgs.OutDir.IsEmpty())
		{
			UE_LOGF(LogDumpNaniteFingerprint, Error, "Batch mode requires -OutDir=");
			return false;
		}
		if (OutArgs.Iterations > 1 && OutArgs.OutDir.IsEmpty())
		{
			UE_LOGF(LogDumpNaniteFingerprint, Error, "-Iterations>1 requires -OutDir= (writes one file per distinct fingerprint plus a summary)");
			return false;
		}
		return true;
	}

	static void WarnIfNoDDCVerify(const FCommandletArgs& Args)
	{
		// Iteration mode forces a rebuild every iteration via the per-iteration DDC salt, so
		// -DDC-Verify is only meaningful for a single build; warning in iteration mode would
		// wrongly imply the fingerprint might be a stale cache hit.
		if (Args.Iterations > 1)
		{
			return;
		}

		const TCHAR* CmdLine = FCommandLine::Get();

		// Bare -DDC-Verify covers everything; -DDC-Verify=Foo filters to one bucket.
		const bool bHasBare = FParse::Param(CmdLine, TEXT("DDC-Verify"));
		const bool bHasFiltered = FCString::Stristr(CmdLine, TEXT("-DDC-Verify=")) != nullptr;
		if (!bHasBare && !bHasFiltered)
		{
			UE_LOGF(LogDumpNaniteFingerprint, Warning,
				"-DDC-Verify is NOT set on the command line. The fingerprint will reflect "
				"DDC-cached bytes if the cache hits, NOT the current builder code. To force "
				"the builder to actually run, re-invoke with -DDC-Verify=NaniteDisplacedMesh "
				"(displaced meshes), -DDC-Verify=StaticMesh (static meshes), or just -DDC-Verify.");
		}
	}

	// Iteration mode salts the DDC key per iteration to force re-builds. Each iteration
	// writes a salt-keyed entry to the local DDC that will never be re-read, so without
	// -DDC=Cold the local cache fills up with garbage. Warn loudly so users know to opt in.
	static void WarnIfNoColdDDC(const FCommandletArgs& Args)
	{
		if (Args.Iterations <= 1)
		{
			return;
		}
		const TCHAR* CmdLine = FCommandLine::Get();
		const bool bHasColdDDC = FCString::Stristr(CmdLine, TEXT("-DDC=Cold")) != nullptr
			|| FCString::Stristr(CmdLine, TEXT("-DDC=\"Cold\"")) != nullptr;
		if (!bHasColdDDC)
		{
			UE_LOGF(LogDumpNaniteFingerprint, Warning,
				"-Iterations=%d uses per-iteration salted DDC keys to force builds. "
				"Each iteration writes a fresh entry to the local DDC that will never "
				"be re-read, polluting the cache. Re-run with -DDC=Cold to avoid "
				"local DDC bloat during diagnostic runs.",
				Args.Iterations);
		}
	}

	// Sanitize a package path into a filename component: "/Game/Foo/Bar" -> "Game_Foo_Bar".
	static FString SanitizeForFilename(const FString& PackagePath)
	{
		FString Result = PackagePath;
		Result.ReplaceInline(TEXT("/"), TEXT("_"));
		Result.ReplaceInline(TEXT("\\"), TEXT("_"));
		Result.ReplaceInline(TEXT(":"), TEXT("_"));
		Result.ReplaceInline(TEXT("."), TEXT("_"));
		while (Result.StartsWith(TEXT("_")))
		{
			Result.RemoveAt(0);
		}
		return Result;
	}

	// SanitizeForFilename is not injective: '/', '\\', ':', '.' and any existing '_' all collapse
	// to '_', so distinct package paths (e.g. /Game/Foo/Bar and /Game/Foo_Bar) can map to the same
	// base and silently overwrite each other's output. Make each base unique across the batch by
	// appending _2, _3, ... on collision. UsedLowercase tracks claimed bases case-insensitively,
	// since the destination filesystem may be case-insensitive. Returns the disambiguated base.
	static FString MakeUniqueFilenameBase(const FString& Base, TSet<FString>& UsedLowercase)
	{
		FString Candidate = Base;
		int32 Suffix = 2;
		while (UsedLowercase.Contains(Candidate.ToLower()))
		{
			Candidate = FString::Printf(TEXT("%ls_%d"), *Base, Suffix++);
		}
		UsedLowercase.Add(Candidate.ToLower());
		return Candidate;
	}

	template <typename ElementType, typename AllocatorType>
	static uint32 CrcOf(const TArray<ElementType, AllocatorType>& Array)
	{
		if (Array.Num() == 0)
		{
			return 0;
		}
		return FCrc::MemCrc32(Array.GetData(), Array.Num() * Array.GetTypeSize());
	}

	static uint32 CrcOfBulk(FByteBulkData& BulkData)
	{
		const int64 Size = BulkData.GetBulkDataSize();
		if (Size <= 0)
		{
			return 0;
		}
		const void* Ptr = BulkData.LockReadOnly();
		ON_SCOPE_EXIT { BulkData.Unlock(); };
		if (!Ptr)
		{
			return 0;
		}
		return FCrc::MemCrc32(Ptr, static_cast<int32>(Size));
	}

	static FString F6(float V)
	{
		return FString::Printf(TEXT("%.6f"), V);
	}

	static const TCHAR* LexFallbackTarget(ENaniteFallbackTarget Target)
	{
		switch (Target)
		{
		case ENaniteFallbackTarget::Auto:             return TEXT("Auto");
		case ENaniteFallbackTarget::PercentTriangles: return TEXT("PercentTriangles");
		case ENaniteFallbackTarget::RelativeError:    return TEXT("RelativeError");
		default:                                      return TEXT("Unknown");
		}
	}

	// CRC the bytes a render buffer writes through its own Serialize(Ar, bNeedsCPUAccess) path.
	// Mirrors FStaticMeshRayTracingProxyLOD::SerializeBuffers (which is not ENGINE_API-exported,
	// so we can't call it directly) by invoking each buffer's exported Serialize against an
	// in-memory archive. IsCooking() is false on FMemoryWriter64, matching the non-cooked,
	// buffers-inlined path the fingerprint already emulates elsewhere. Works for
	// FPositionVertexBuffer / FStaticMeshVertexBuffer / FColorVertexBuffer / FRawStaticIndexBuffer
	// (all share the (FArchive&, bool) Serialize signature).
	template <typename BufferType>
	static uint32 CrcOfSerializedBuffer(BufferType& Buffer, int64& OutBytes)
	{
		TArray64<uint8> Buffer64;
		FMemoryWriter64 Ar(Buffer64, /*bIsPersistent=*/ true);
		Buffer.Serialize(Ar, /*bNeedsCPUAccess=*/ false);
		OutBytes = Buffer64.Num();
		return Buffer64.Num() > 0 ? FCrc::MemCrc32(Buffer64.GetData(), static_cast<int32>(Buffer64.Num())) : 0;
	}

	// CRC a contiguous byte container directly (avoids template deduction through the
	// TResourceArray<uint8> / TArray inheritance used by FRayTracingGeometry::RawData).
	static uint32 CrcOfBytes(const uint8* Data, int32 NumBytes)
	{
		return NumBytes > 0 ? FCrc::MemCrc32(Data, NumBytes) : 0;
	}

	// Serialize FResources alone (the Nanite-portion DDC blob, comparable across asset types).
	// Salt-invariant by construction: FResources::Serialize writes only built content
	// (ResourceFlags, RootData, PageStreamingStates, geometry metadata; streaming pages live in the
	// DDC and aren't inlined here). It does NOT see the DDCKey / DDCRawHash fields the
	// diagnostic salt perturbs, so identical builder output hashes identically across salted
	// iterations. (The printed ddc_key_hash / ddc_raw_hash below read those fields directly and DO
	// vary, which is why they're suppressed from the text — but that never reaches this CRC.)
	static void ComputeNanitePayloadCrc(Nanite::FResources& Res, UObject* Owner, uint32& OutCrc, int64& OutBytes)
	{
		TArray64<uint8> Buffer;
		FMemoryWriter64 Ar(Buffer, /*bIsPersistent=*/ true);
		Nanite::SerializeResources(Ar, Res, Owner, /*bCooked=*/ false);
		OutBytes = Buffer.Num();
		OutCrc = OutBytes > 0 ? FCrc::MemCrc32(Buffer.GetData(), static_cast<int32>(Buffer.Num())) : 0;
	}

	// Emulate the DDC payload composition for a NaniteDisplacedMesh, mirroring the build
	// task at NaniteDisplacedMesh.cpp BuildData -> PutValue path: FResources::Serialize
	// followed by Ar << FStaticMeshSectionArray (converted from MeshSections).
	static void ComputeDisplacedMeshDDCPayloadCrc(
		Nanite::FResources& Res,
		UNaniteDisplacedMesh* DisplacedMesh,
		const Nanite::FMeshDataSectionArray& MeshSections,
		uint32& OutCrc,
		int64& OutBytes)
	{
		TArray64<uint8> Buffer;
		FMemoryWriter64 Ar(Buffer, /*bIsPersistent=*/ true);
		Nanite::SerializeResources(Ar, Res, DisplacedMesh, /*bCooked=*/ false);
		FStaticMeshSectionArray SMSections = Nanite::BuildStaticMeshSections(MeshSections);
		Ar << SMSections;
		OutBytes = Buffer.Num();
		OutCrc = OutBytes > 0 ? FCrc::MemCrc32(Buffer.GetData(), static_cast<int32>(Buffer.Num())) : 0;
	}

	// Serialize the whole FStaticMeshRenderData for the static mesh DDC "MeshData" value.
	// Per-LOD SerializeBuffers (not ENGINE_API-exported) is omitted; for Nanite-enabled
	// assets, LODResources buffers are typically empty so the gap is small in practice.
	// Salt-invariant: with bCooked=false the Nanite record is not inlined (RenderData::Serialize
	// only serializes it under bCooked), and RenderData::Serialize never writes DerivedDataKey, so
	// the salted keys don't reach this CRC either.
	static void ComputeStaticMeshDDCPayloadCrc(
		FStaticMeshRenderData& RenderData,
		UStaticMesh* StaticMesh,
		uint32& OutCrc,
		int64& OutBytes)
	{
		TArray64<uint8> Buffer;
		FMemoryWriter64 Ar(Buffer, /*bIsPersistent=*/ true);
		RenderData.Serialize(Ar, StaticMesh, /*bCooked=*/ false);
		OutBytes = Buffer.Num();
		OutCrc = OutBytes > 0 ? FCrc::MemCrc32(Buffer.GetData(), static_cast<int32>(Buffer.Num())) : 0;
	}

	static void EmitFingerprint(
		FStringBuilderBase& Out,
		const UObject& Asset,
		const ITargetPlatform& Platform,
		const FFingerprintInputs& Inputs)
	{
		Nanite::FResources& Res = *Inputs.Resources;
		const FStaticMeshSectionArray& Sections = Inputs.Sections;

		Out.Appendf(TEXT("# Nanite Fingerprint v3\n"));
		Out.Appendf(TEXT("asset                        = %ls\n"), *Asset.GetPathName());
		Out.Appendf(TEXT("asset_type                   = %ls\n"), *Inputs.AssetTypeName);
		Out.Appendf(TEXT("target_platform              = %ls\n"), *Platform.PlatformName());
		Out.Append(TEXT("\n"));

		// Single-CRC change signals. For displaced meshes ddc_payload_crc mirrors the exact bytes
		// that hit the cache (FResources + sections, the single-value DDC layout). For static meshes
		// it is an APPROXIMATION, not the full DDC payload: ComputeStaticMeshDDCPayloadCrc omits the
		// non-exported per-LOD SerializeBuffers and, serializing with bCooked=false, excludes the
		// separate Nanite record — so a difference confined to LOD vertex/index buffers or the Nanite
		// data won't move this value. Use nanite_payload_crc (below) to compare the Nanite portion of
		// static meshes; it isolates the FResources bytes and is comparable across asset types.
		Out.Append(TEXT("# DDC payload\n"));
		Out.Appendf(TEXT("ddc_payload_crc              = 0x%08x\n"), Inputs.DDCPayloadCrc);
		Out.Appendf(TEXT("ddc_payload_bytes            = %lld\n"), (long long)Inputs.DDCPayloadBytes);
		Out.Appendf(TEXT("nanite_payload_crc           = 0x%08x\n"), Inputs.NanitePayloadCrc);
		Out.Appendf(TEXT("nanite_payload_bytes         = %lld\n"), (long long)Inputs.NanitePayloadBytes);

		// Static mesh splits streaming bulk data into a separate "NaniteStreamingData" DDC
		// value and stores its key/hash in FStaticMeshNaniteEditorData to re-fetch it later. Displaced mesh
		// uses a single-value layout where streaming data is inlined into the payload, so
		// no separate cache identifier exists and the hashes are not populated.
		// The diagnostic salt perturbs the DDC key per iteration to force builds, which
		// means ddc_key_hash / ddc_raw_hash and the literal key strings would otherwise
		// vary across iterations even when the built data is identical. Suppress and
		// strip them when salt is active so fingerprints stay comparable. This is a
		// text-only concern: the fields are read directly from the editor data here, but they
		// are not serialized, so the payload CRCs above stay salt-invariant either way.
		const bool bDiagnosticSaltActive = !UE::StaticMesh::GetDiagnosticDDCKeySalt().IsEmpty()
			|| !UNaniteDisplacedMesh::GetDiagnosticDDCKeySalt().IsEmpty();

		const bool bStreamingInDDC = (Res.ResourceFlags & NANITE_RESOURCE_FLAG_STREAMING_DATA_IN_DDC) != 0;
		Out.Appendf(TEXT("streaming_data_in_ddc        = %ls\n"), bStreamingInDDC ? TEXT("true") : TEXT("false"));
		if (bStreamingInDDC)
		{
			if (bDiagnosticSaltActive)
			{
				Out.Append(TEXT("ddc_key_hash                 = (suppressed: diagnostic salt active)\n"));
				Out.Append(TEXT("ddc_raw_hash                 = (suppressed: diagnostic salt active)\n"));
			}
			else if (Inputs.NaniteEditorData)
			{
				Out.Appendf(TEXT("ddc_key_hash                 = %ls\n"), *LexToString(Inputs.NaniteEditorData->DDCKey.AsCacheKey()->Hash));
				Out.Appendf(TEXT("ddc_raw_hash                 = %ls\n"), *LexToString(Inputs.NaniteEditorData->DDCRawHash));
			}
		}
		Out.Append(TEXT("\n"));

		// DDC key composition.
		//   Static meshes: literal key string + per-LOD key strings (engine hashes these
		//   strings into ddc_key_hash directly).
		//   Displaced meshes: multi-line breakdown of the components that go into
		//   CreateDerivedDataKeyHash's Blake3 hasher — version GUIDs, the embedded base
		//   mesh's static mesh DDC key (which carries the platform-variable suffix
		//   tokens), displacement-map params, optional ARM suffix.
		// Diffing this section between two fingerprints reveals exactly which input
		// caused the DDC key to flip (_arm64, RT0/RT1, _TOO/_NVTS, _IB<x>, _MinMLOD,
		// _RBR, _VOXEL2, _CURVE, _ASSEMBLIES3, version GUID bumps, …).
		// Strip the "_DIAG_<salt>" suffix appended by BuildStaticMeshDerivedDataKeySuffix
		// during diagnostic runs, so the displayed key stays comparable across iterations.
		auto StripDiagSuffix = [](const FString& Key) -> FString
		{
			const int32 DiagPos = Key.Find(TEXT("_DIAG_"));
			return DiagPos == INDEX_NONE ? Key : Key.Left(DiagPos);
		};

		if (!Inputs.StaticMeshDerivedDataKey.IsEmpty())
		{
			Out.Append(TEXT("# DDC key composition\n"));
			Out.Appendf(TEXT("ddc_key_full                 = %ls\n"), *StripDiagSuffix(Inputs.StaticMeshDerivedDataKey));
			for (int32 i = 0; i < Inputs.LODDerivedDataKeys.Num(); ++i)
			{
				Out.Appendf(TEXT("ddc_key_lod[%d]               = %ls\n"), i, *StripDiagSuffix(Inputs.LODDerivedDataKeys[i]));
			}
			Out.Append(TEXT("\n"));
		}
		else if (!Inputs.DisplacedMeshDerivedDataKeyDescription.IsEmpty())
		{
			Out.Append(TEXT("# DDC key composition\n"));
			// The description embeds the base mesh's static mesh DDC key (the
			// "base_mesh_static_mesh_key" line), which carries the same _DIAG_<salt>
			// suffix that BuildStaticMeshDerivedDataKeySuffix appends when the static-mesh
			// diagnostic salt is active. Strip per line so the description stays
			// comparable across iterations — same treatment we apply to ddc_key_full
			// in the static-mesh branch above. Bare append when salt is inactive.
			if (bDiagnosticSaltActive)
			{
				TArray<FString> Lines;
				Inputs.DisplacedMeshDerivedDataKeyDescription.ParseIntoArrayLines(Lines, /*bCullEmpty=*/ false);
				for (const FString& Line : Lines)
				{
					Out.Append(StripDiagSuffix(Line));
					Out.Append(TEXT("\n"));
				}
			}
			else
			{
				Out.Append(*Inputs.DisplacedMeshDerivedDataKeyDescription);
			}
			Out.Append(TEXT("\n"));
		}

		Out.Append(TEXT("# Inputs\n"));
		Out.Appendf(TEXT("num_input_triangles          = %u\n"), Res.NumInputTriangles);
		Out.Appendf(TEXT("num_input_vertices           = %u\n"), Res.NumInputVertices);
		Out.Appendf(TEXT("num_input_curves             = %u\n"), Res.NumInputCurves);
		Out.Append(TEXT("\n"));

		Out.Append(TEXT("# Layout\n"));
		Out.Appendf(TEXT("num_root_pages               = %u\n"), Res.NumRootPages);
		Out.Appendf(TEXT("num_clusters                 = %u\n"), Res.NumClusters);
		Out.Appendf(TEXT("num_hierarchy_nodes          = %u\n"), Res.NumHierarchyNodes);
		Out.Appendf(TEXT("num_hierarchy_dwords         = %u\n"), Res.NumHierarchyDwords);
		Out.Appendf(TEXT("num_resident_clusters        = %u\n"), Res.NumResidentClusters);
		Out.Appendf(TEXT("num_assembly_transforms      = %u\n"), Res.NumAssemblyTransforms);
		Out.Appendf(TEXT("position_precision           = %d\n"), Res.PositionPrecision);
		Out.Appendf(TEXT("normal_precision             = %d\n"), Res.NormalPrecision);
		Out.Appendf(TEXT("tangent_precision            = %d  # in-memory only, not serialized to DDC\n"), Res.TangentPrecision);
		Out.Appendf(TEXT("resource_flags               = 0x%08x\n"), Res.ResourceFlags);
		Out.Appendf(TEXT("voxel_materials_mask         = 0x%016llx\n"), (long long unsigned)Res.VoxelMaterialsMask);
		Out.Appendf(TEXT("persistent_hash              = 0x%08x\n"), Res.PersistentHash);
		Out.Append(TEXT("\n"));

		Out.Append(TEXT("# Bounds\n"));
		const FVector3f Origin(Res.MeshBounds.Origin);
		const FVector3f Extent(Res.MeshBounds.BoxExtent);
		Out.Appendf(TEXT("mesh_bounds_origin           = (%ls, %ls, %ls)\n"), *F6(Origin.X), *F6(Origin.Y), *F6(Origin.Z));
		Out.Appendf(TEXT("mesh_bounds_extent           = (%ls, %ls, %ls)\n"), *F6(Extent.X), *F6(Extent.Y), *F6(Extent.Z));
		Out.Appendf(TEXT("mesh_bounds_sphere_radius    = %ls\n"), *F6(Res.MeshBounds.SphereRadius));
		Out.Append(TEXT("\n"));

		Out.Append(TEXT("# Buffer sizes\n"));
		Out.Appendf(TEXT("root_data_bytes              = %d\n"), Res.RootData.Num());
		Out.Appendf(TEXT("streamable_pages_bytes       = %lld\n"), (long long)Res.StreamablePages.GetBulkDataSize());
		Out.Appendf(TEXT("hierarchy_nodes_count        = %d\n"), Res.HierarchyNodes.Num());
		Out.Appendf(TEXT("hierarchy_root_offsets_count = %d\n"), Res.HierarchyRootOffsets.Num());
		Out.Appendf(TEXT("page_streaming_states_count  = %d\n"), Res.PageStreamingStates.Num());
		Out.Appendf(TEXT("page_dependencies_count      = %d\n"), Res.PageDependencies.Num());
		Out.Appendf(TEXT("page_range_lookup_count      = %d\n"), Res.PageRangeLookup.Num());
		Out.Appendf(TEXT("assembly_transforms_count    = %d\n"), Res.AssemblyTransforms.Num());
		Out.Appendf(TEXT("assembly_bone_attach_count   = %d\n"), Res.AssemblyBoneAttachmentData.Num());
		Out.Appendf(TEXT("bone_indices_count           = %d\n"), Res.BoneIndices.Num());
		Out.Appendf(TEXT("sections_count               = %d\n"), Sections.Num());
		Out.Append(TEXT("\n"));

		// Bytewise CRCs of each buffer. Same algorithm as LOG_CRC in the builder
		// (FCrc::MemCrc32 over the contiguous bytes) so values are comparable to
		// what shows up when LOG_CRC is enabled in ClusterDAG.h.
		Out.Append(TEXT("# Bytewise CRCs (FCrc::MemCrc32)\n"));
		Out.Appendf(TEXT("crc_root_data                = 0x%08x\n"), CrcOf(Res.RootData));
		Out.Appendf(TEXT("crc_streamable_pages         = 0x%08x\n"), CrcOfBulk(Res.StreamablePages));
		Out.Appendf(TEXT("crc_hierarchy_nodes          = 0x%08x\n"), CrcOf(Res.HierarchyNodes));
		Out.Appendf(TEXT("crc_hierarchy_root_offsets   = 0x%08x\n"), CrcOf(Res.HierarchyRootOffsets));
		Out.Appendf(TEXT("crc_page_streaming_states    = 0x%08x\n"), CrcOf(Res.PageStreamingStates));
		Out.Appendf(TEXT("crc_page_dependencies        = 0x%08x\n"), CrcOf(Res.PageDependencies));
		Out.Appendf(TEXT("crc_page_range_lookup        = 0x%08x\n"), CrcOf(Res.PageRangeLookup));
		Out.Appendf(TEXT("crc_assembly_transforms      = 0x%08x\n"), CrcOf(Res.AssemblyTransforms));
		Out.Appendf(TEXT("crc_assembly_bone_attach     = 0x%08x\n"), CrcOf(Res.AssemblyBoneAttachmentData));
		Out.Appendf(TEXT("crc_bone_indices             = 0x%08x\n"), CrcOf(Res.BoneIndices));
		Out.Append(TEXT("\n"));

		// Per-page CRCs. Root pages live in RootData[BulkOffset..+BulkSize]; streaming pages
		// live in StreamablePages[BulkOffset..+BulkSize]. Lock the bulk data once for the
		// whole loop and slice from there.
		Out.Append(TEXT("# Per-page (sorted by index)\n"));
		const uint8* StreamablePtr = nullptr;
		const int64 StreamableSize = Res.StreamablePages.GetBulkDataSize();
		if (StreamableSize > 0)
		{
			StreamablePtr = static_cast<const uint8*>(Res.StreamablePages.LockReadOnly());
		}
		ON_SCOPE_EXIT
		{
			if (StreamablePtr)
			{
				Res.StreamablePages.Unlock();
			}
		};

		for (int32 PageIndex = 0; PageIndex < Res.PageStreamingStates.Num(); ++PageIndex)
		{
			const Nanite::FPageStreamingState& State = Res.PageStreamingStates[PageIndex];
			const bool bRoot = Res.IsRootPage(static_cast<uint32>(PageIndex));

			uint32 PageCrc = 0;
			if (bRoot)
			{
				if (Res.RootData.IsValidIndex(static_cast<int32>(State.BulkOffset)) &&
					static_cast<int64>(State.BulkOffset) + State.BulkSize <= Res.RootData.Num())
				{
					PageCrc = FCrc::MemCrc32(Res.RootData.GetData() + State.BulkOffset, State.BulkSize);
				}
			}
			else if (StreamablePtr)
			{
				if (static_cast<int64>(State.BulkOffset) + State.BulkSize <= StreamableSize)
				{
					PageCrc = FCrc::MemCrc32(StreamablePtr + State.BulkOffset, State.BulkSize);
				}
			}

			Out.Appendf(TEXT("page[%d].is_root             = %ls\n"), PageIndex, bRoot ? TEXT("true") : TEXT("false"));
			Out.Appendf(TEXT("page[%d].bulk_offset         = %u\n"), PageIndex, State.BulkOffset);
			Out.Appendf(TEXT("page[%d].bytes               = %u\n"), PageIndex, State.BulkSize);
			Out.Appendf(TEXT("page[%d].page_size           = %u\n"), PageIndex, State.PageSize);
			Out.Appendf(TEXT("page[%d].dep_start           = %u\n"), PageIndex, State.DependenciesStart);
			Out.Appendf(TEXT("page[%d].dep_count           = %u\n"), PageIndex, State.DependenciesNum);
			Out.Appendf(TEXT("page[%d].max_hierarchy_depth = %u\n"), PageIndex, (uint32)State.MaxHierarchyDepth);
			Out.Appendf(TEXT("page[%d].flags               = 0x%02x\n"), PageIndex, (uint32)State.Flags);
			Out.Appendf(TEXT("page[%d].crc                 = 0x%08x\n"), PageIndex, PageCrc);
		}
		Out.Append(TEXT("\n"));

		// Sections are dumped in their FStaticMeshSection form, which is what hits the DDC
		// for displaced meshes (after Nanite::BuildStaticMeshSections conversion) and is
		// native for static meshes. Includes the bool flags and editor-only UV densities
		// that FMeshDataSection's flat representation didn't expose.
		Out.Append(TEXT("# Per-section\n"));
		for (int32 SectionIndex = 0; SectionIndex < Sections.Num(); ++SectionIndex)
		{
			const FStaticMeshSection& Section = Sections[SectionIndex];
			Out.Appendf(TEXT("section[%d].material_index            = %d\n"), SectionIndex, Section.MaterialIndex);
			Out.Appendf(TEXT("section[%d].first_index               = %u\n"), SectionIndex, Section.FirstIndex);
			Out.Appendf(TEXT("section[%d].num_triangles             = %u\n"), SectionIndex, Section.NumTriangles);
			Out.Appendf(TEXT("section[%d].min_vertex                = %u\n"), SectionIndex, Section.MinVertexIndex);
			Out.Appendf(TEXT("section[%d].max_vertex                = %u\n"), SectionIndex, Section.MaxVertexIndex);
			Out.Appendf(TEXT("section[%d].enable_collision          = %ls\n"), SectionIndex, Section.bEnableCollision ? TEXT("true") : TEXT("false"));
			Out.Appendf(TEXT("section[%d].cast_shadow               = %ls\n"), SectionIndex, Section.bCastShadow ? TEXT("true") : TEXT("false"));
			Out.Appendf(TEXT("section[%d].visible_in_raytracing     = %ls\n"), SectionIndex, Section.bVisibleInRayTracing ? TEXT("true") : TEXT("false"));
			Out.Appendf(TEXT("section[%d].affect_distance_field     = %ls\n"), SectionIndex, Section.bAffectDistanceFieldLighting ? TEXT("true") : TEXT("false"));
			Out.Appendf(TEXT("section[%d].force_opaque              = %ls\n"), SectionIndex, Section.bForceOpaque ? TEXT("true") : TEXT("false"));
		#if WITH_EDITORONLY_DATA
			for (int32 UVIndex = 0; UVIndex < MAX_STATIC_TEXCOORDS; ++UVIndex)
			{
				Out.Appendf(TEXT("section[%d].uv_density[%d]            = %ls\n"), SectionIndex, UVIndex, *F6(Section.UVDensities[UVIndex]));
				Out.Appendf(TEXT("section[%d].uv_weight[%d]             = %ls\n"), SectionIndex, UVIndex, *F6(Section.Weights[UVIndex]));
			}
		#endif
		}

		// Ray tracing fallback / proxy. This is the output PrepareRayTracingFallbackBuild feeds,
		// and it lives on FStaticMeshRenderData as a sibling of the Nanite resources — NOT inside
		// FResources. So none of the nanite_payload_crc / crc_* / per-page / per-section signals
		// above move when only the RT fallback changes; it merely folds opaquely into
		// ddc_payload_crc (the full FStaticMeshRenderData serialize, UStaticMesh only). The fields
		// below break it out as its own comparable signal so a divergence isolated to the RT
		// fallback (the reduced fallback geometry or the offline BVH blob) is visible directly.
		// Settings are always emitted for static meshes; rt_proxy_present + rt_proxy_generate_by_default
		// together explain why an asset whose rt_proxy_settings.enabled is false can still carry a
		// proxy (default-generation gate + platform UsesRayTracing + r.StaticMesh.RayTracingProxies).
		// UNaniteDisplacedMesh has no static-mesh RT proxy, so this section is suppressed for it.
		if (Inputs.bHaveRayTracingProxySettings)
		{
			const FMeshRayTracingProxySettings& RT = Inputs.RayTracingProxySettings;
			Out.Append(TEXT("\n# Ray tracing proxy settings (FMeshRayTracingProxySettings)\n"));
			Out.Appendf(TEXT("rt_proxy_settings.enabled                 = %ls\n"), RT.bEnabled ? TEXT("true") : TEXT("false"));
			Out.Appendf(TEXT("rt_proxy_settings.fallback_target         = %ls (%d)\n"), LexFallbackTarget(RT.FallbackTarget), (int32)RT.FallbackTarget);
			Out.Appendf(TEXT("rt_proxy_settings.fallback_pct_triangles  = %ls\n"), *F6(RT.FallbackPercentTriangles));
			Out.Appendf(TEXT("rt_proxy_settings.fallback_relative_error = %ls\n"), *F6(RT.FallbackRelativeError));
			Out.Appendf(TEXT("rt_proxy_settings.foliage_overoccl_bias   = %ls\n"), *F6(RT.FoliageOverOcclusionBias));
			Out.Appendf(TEXT("rt_proxy_generate_by_default              = %ls\n"), ShouldGenerateRayTracingProxiesByDefault() ? TEXT("true") : TEXT("false"));

			FStaticMeshRayTracingProxy* Proxy = Inputs.RayTracingProxy;
			Out.Appendf(TEXT("rt_proxy_present                          = %ls\n"), Proxy ? TEXT("true") : TEXT("false"));
			if (Proxy)
			{
				Out.Appendf(TEXT("rt_proxy_using_rendering_lods             = %ls\n"), Proxy->bUsingRenderingLODs ? TEXT("true") : TEXT("false"));
				Out.Appendf(TEXT("rt_proxy_lod_count                        = %d\n"), Proxy->LODs.Num());

				for (int32 LODIndex = 0; LODIndex < Proxy->LODs.Num(); ++LODIndex)
				{
					FStaticMeshRayTracingProxyLOD& LOD = Proxy->LODs[LODIndex];
					Out.Appendf(TEXT("rt_proxy_lod[%d].owns_buffers              = %ls\n"), LODIndex, LOD.bOwnsBuffers ? TEXT("true") : TEXT("false"));
					Out.Appendf(TEXT("rt_proxy_lod[%d].owns_rt_geometry          = %ls\n"), LODIndex, LOD.bOwnsRayTracingGeometry ? TEXT("true") : TEXT("false"));
					Out.Appendf(TEXT("rt_proxy_lod[%d].buffers_inlined           = %ls\n"), LODIndex, LOD.bBuffersInlined ? TEXT("true") : TEXT("false"));
					Out.Appendf(TEXT("rt_proxy_lod[%d].buffers_size              = %u\n"), LODIndex, LOD.BuffersSize);
					Out.Appendf(TEXT("rt_proxy_lod[%d].offline_bvh_offset        = %u\n"), LODIndex, LOD.OfflineBVHOffset);
					Out.Appendf(TEXT("rt_proxy_lod[%d].offline_bvh_size          = %u\n"), LODIndex, LOD.OfflineBVHSize);
					Out.Appendf(TEXT("rt_proxy_lod[%d].streamable_data_bytes     = %lld\n"), LODIndex, (long long)LOD.StreamableData.GetBulkDataSize());
					Out.Appendf(TEXT("rt_proxy_lod[%d].streamable_data_crc       = 0x%08x\n"), LODIndex, CrcOfBulk(LOD.StreamableData));

					// Sections (the fallback's material ranges). When bUsingRenderingLODs these
					// alias FStaticMeshLODResources[LODIndex].Sections rather than being owned.
					if (LOD.Sections)
					{
						const FStaticMeshSectionArray& ProxySections = *LOD.Sections;
						Out.Appendf(TEXT("rt_proxy_lod[%d].sections_count           = %d\n"), LODIndex, ProxySections.Num());
						Out.Appendf(TEXT("rt_proxy_lod[%d].sections_crc             = 0x%08x\n"), LODIndex,
							CrcOfBytes(reinterpret_cast<const uint8*>(ProxySections.GetData()), ProxySections.Num() * ProxySections.GetTypeSize()));
						for (int32 SectionIndex = 0; SectionIndex < ProxySections.Num(); ++SectionIndex)
						{
							const FStaticMeshSection& Section = ProxySections[SectionIndex];
							Out.Appendf(TEXT("rt_proxy_lod[%d].section[%d].material_index = %d\n"), LODIndex, SectionIndex, Section.MaterialIndex);
							Out.Appendf(TEXT("rt_proxy_lod[%d].section[%d].first_index    = %u\n"), LODIndex, SectionIndex, Section.FirstIndex);
							Out.Appendf(TEXT("rt_proxy_lod[%d].section[%d].num_triangles  = %u\n"), LODIndex, SectionIndex, Section.NumTriangles);
						}
					}
					else
					{
						Out.Appendf(TEXT("rt_proxy_lod[%d].sections_count           = (null)\n"), LODIndex);
					}

					// Owned fallback vertex/index buffers (the reduced RT mesh). Only meaningful
					// when the LOD owns its buffers; under bUsingRenderingLODs they alias the
					// render LOD buffers and are covered (such as they are) by ddc_payload_crc.
					if (LOD.bOwnsBuffers && LOD.VertexBuffers && LOD.IndexBuffer)
					{
						int64 PosBytes = 0, VtxBytes = 0, ColBytes = 0, IdxBytes = 0;
						const uint32 PosCrc = CrcOfSerializedBuffer(LOD.VertexBuffers->PositionVertexBuffer, PosBytes);
						const uint32 VtxCrc = CrcOfSerializedBuffer(LOD.VertexBuffers->StaticMeshVertexBuffer, VtxBytes);
						const uint32 ColCrc = CrcOfSerializedBuffer(LOD.VertexBuffers->ColorVertexBuffer, ColBytes);
						const uint32 IdxCrc = CrcOfSerializedBuffer(*LOD.IndexBuffer, IdxBytes);
						Out.Appendf(TEXT("rt_proxy_lod[%d].num_vertices             = %u\n"), LODIndex, LOD.VertexBuffers->PositionVertexBuffer.GetNumVertices());
						Out.Appendf(TEXT("rt_proxy_lod[%d].num_indices              = %d\n"), LODIndex, LOD.IndexBuffer->GetNumIndices());
						Out.Appendf(TEXT("rt_proxy_lod[%d].crc_position_buffer      = 0x%08x  # %lld bytes\n"), LODIndex, PosCrc, (long long)PosBytes);
						Out.Appendf(TEXT("rt_proxy_lod[%d].crc_vertex_buffer        = 0x%08x  # %lld bytes\n"), LODIndex, VtxCrc, (long long)VtxBytes);
						Out.Appendf(TEXT("rt_proxy_lod[%d].crc_color_buffer         = 0x%08x  # %lld bytes\n"), LODIndex, ColCrc, (long long)ColBytes);
						Out.Appendf(TEXT("rt_proxy_lod[%d].crc_index_buffer         = 0x%08x  # %lld bytes\n"), LODIndex, IdxCrc, (long long)IdxBytes);
					}

					// Offline ray tracing geometry (prebuilt BVH blob), when this LOD owns it.
					if (LOD.bOwnsRayTracingGeometry && LOD.RayTracingGeometry)
					{
						const TResourceArray<uint8>& Raw = LOD.RayTracingGeometry->RawData;
						Out.Appendf(TEXT("rt_proxy_lod[%d].rt_geometry_raw_bytes    = %d\n"), LODIndex, Raw.Num());
						Out.Appendf(TEXT("rt_proxy_lod[%d].rt_geometry_raw_crc      = 0x%08x\n"), LODIndex,
							CrcOfBytes(Raw.GetData(), Raw.Num()));
					}
				}
			}
		}
	}

	// Load the package and locate the first UNaniteDisplacedMesh OR UStaticMesh in it.
	// Accepts "/Game/Foo" (we infer leaf object name) and "/Game/Foo.Foo".
	struct FResolvedAsset
	{
		UObject* Object = nullptr;
		FString  SourcePackagePath;  // original -Package= / -PackageList entry
		FString  Descriptor;          // empty for direct UStaticMesh / UNaniteDisplacedMesh; for
		                              // landscapes, "ls_<proxy>_nc<idx>" to disambiguate per-component
		                              // output files when one package yields multiple meshes.
	};

	// Scan an ALandscapeProxy for Nanite-enabled components and append their underlying
	// UStaticMesh objects to OutAssets. Landscape proxies live inside world packages and
	// expose multiple Nanite components (one per landscape "section"); each component's
	// static mesh is the actual Nanite source we want to fingerprint.
	static void AppendLandscapeAssets(ALandscapeProxy* Proxy, const FString& PathArg, TArray<FResolvedAsset>& OutAssets)
	{
		// bEnableNanite is protected; use the virtual public accessor on ALandscapeProxy.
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

	// Returns one entry per Nanite-buildable asset reachable from PathArg. Empty TArray on
	// failure. Most inputs produce a single entry; landscape packages may produce multiple
	// (one per Nanite component on each Nanite-enabled landscape proxy).
	static TArray<FResolvedAsset> ResolveAssets(const FString& PathArg)
	{
		TArray<FResolvedAsset> Assets;

		FString ObjectPath = PathArg;
		if (!ObjectPath.Contains(TEXT(".")))
		{
			const FString Leaf = FPaths::GetBaseFilename(ObjectPath);
			ObjectPath = ObjectPath + TEXT(".") + Leaf;
		}

		// Try each known direct asset type at the inferred object path first.
		if (UNaniteDisplacedMesh* DisplacedMesh = LoadObject<UNaniteDisplacedMesh>(nullptr, *ObjectPath))
		{
			Assets.Add({DisplacedMesh, PathArg, FString()});
			return Assets;
		}
		if (UStaticMesh* StaticMesh = LoadObject<UStaticMesh>(nullptr, *ObjectPath))
		{
			Assets.Add({StaticMesh, PathArg, FString()});
			return Assets;
		}

		UPackage* Package = LoadPackage(nullptr, *PathArg, LOAD_None);
		if (!Package)
		{
			return Assets;
		}

		// If the package contains a world, expand to per-Nanite-component static meshes
		// on every Nanite-enabled ALandscapeProxy (covers ALandscape and
		// ALandscapeStreamingProxy via the base-class cast).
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

		// Fallback: package may directly contain a Nanite asset under a non-standard name.
		ForEachObjectWithPackage(Package, [&Assets, &PathArg](UObject* Obj)
		{
			if (Obj->IsA<UNaniteDisplacedMesh>() || Obj->IsA<UStaticMesh>())
			{
				Assets.Add({Obj, PathArg, FString()});
				return false; // first match only — direct package asset, single result
			}
			return true;
		}, EGetObjectsFlags::None);
		return Assets;
	}

	// Trigger a build (subject to DDC) and populate the unified fingerprint inputs.
	// DDC-Verify on the command line forces the underlying builder to actually run
	// even when these in-process caches don't short-circuit.
	static bool BuildFingerprintInputs(UObject& Asset, ITargetPlatform& TargetPlatform, FFingerprintInputs& OutInputs)
	{
		if (UNaniteDisplacedMesh* DisplacedMesh = Cast<UNaniteDisplacedMesh>(&Asset))
		{
			// Drop any in-process cached data so the underlying BeginCacheDerivedData
			// doesn't short-circuit on the DataKeyHash/DataByPlatformKeyHash early-out.
			// ClearAllCachedCookedPlatformData also empties DataByPlatformKeyHash, so
			// per-platform iterations actually re-run the builder.
			DisplacedMesh->FinishAsyncTasks();
			DisplacedMesh->ClearAllCachedCookedPlatformData();

			DisplacedMesh->BeginCacheForCookedPlatformData(&TargetPlatform);
			while (!DisplacedMesh->IsCachedCookedPlatformDataLoaded(&TargetPlatform))
			{
				FPlatformProcess::Sleep(0.01f);
			}

			// Use the platform-aware accessor: running-platform data lives in the main
			// Data field, non-running in the private per-platform cache, but
			// GetNaniteDataForPlatform handles both transparently.
			FNaniteData* PlatformData = DisplacedMesh->GetNaniteDataForPlatform(&TargetPlatform);
			if (!PlatformData)
			{
				UE_LOGF(LogDumpNaniteFingerprint, Error,
					"Failed to retrieve Nanite data for platform %ls on %ls",
					*TargetPlatform.PlatformName(), *DisplacedMesh->GetPathName());
				return false;
			}

			OutInputs.Resources = PlatformData->ResourcesPtr.Get();
			const Nanite::FMeshDataSectionArray& MeshSections = PlatformData->MeshSections;
			OutInputs.Sections = Nanite::BuildStaticMeshSections(MeshSections);
			OutInputs.AssetTypeName = TEXT("NaniteDisplacedMesh");
			OutInputs.DisplacedMeshDerivedDataKeyDescription = DisplacedMesh->GetDerivedDataKeyDescription(&TargetPlatform);

			if (OutInputs.Resources)
			{
				ComputeNanitePayloadCrc(
					*OutInputs.Resources,
					DisplacedMesh,
					OutInputs.NanitePayloadCrc,
					OutInputs.NanitePayloadBytes
				);
	
				ComputeDisplacedMeshDDCPayloadCrc(
					*OutInputs.Resources,
					DisplacedMesh,
					MeshSections,
					OutInputs.DDCPayloadCrc,
					OutInputs.DDCPayloadBytes
				);
			}

			return OutInputs.Resources != nullptr;
		}

		if (UStaticMesh* StaticMesh = Cast<UStaticMesh>(&Asset))
		{
			ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
			const bool bRunningPlatform = (&TargetPlatform == RunningPlatform);

			FStaticMeshRenderData* RenderData = nullptr;
			if (bRunningPlatform)
			{
				// Replace RenderData wholesale. Cache() mediates through DDC; pair with
				// -DDC-Verify=StaticMesh to force the underlying builder to actually run.
				StaticMesh->GetPartial<FStaticMeshBuildEvents>().CacheDerivedData();
				RenderData = StaticMesh->GetRenderData();
			}
			else
			{
				// Ensure the running-platform RenderData exists (GetPlatformStaticMeshRenderData
				// compares the target platform's key against it first). Then clear the non-running cache
				// so this call actually triggers a rebuild for TargetPlatform instead of
				// returning a previously-cached entry on subsequent iterations.
				if (!StaticMesh->GetRenderData())
				{
					StaticMesh->GetPartial<FStaticMeshBuildEvents>().CacheDerivedData();
				}
				StaticMesh->ClearAllCachedCookedPlatformData();
				RenderData = &UStaticMesh::GetPlatformStaticMeshRenderData(StaticMesh, &TargetPlatform);
			}

			if (!RenderData || RenderData->LODResources.Num() == 0)
			{
				UE_LOGF(LogDumpNaniteFingerprint, Warning, "Static mesh '%ls' has no render data for platform %ls",
					*StaticMesh->GetPathName(), *TargetPlatform.PlatformName());
				return false;
			}

			OutInputs.Resources = RenderData->GetNaniteResources();
			OutInputs.Sections = RenderData->LODResources[0].Sections;
			OutInputs.AssetTypeName = TEXT("StaticMesh");
			if (const FStaticMeshRenderDataBuildData* BuildData = StaticMesh->GetPartial<FStaticMeshDerivedData>().FindBuildData(*RenderData))
			{
				OutInputs.NaniteEditorData = &BuildData->NaniteBuildData->EditorData;
				OutInputs.StaticMeshDerivedDataKey = BuildData->DerivedDataKey;
			}

			// Ray tracing fallback / proxy: settings live on the asset, the built proxy on the
			// RenderData (null when no proxy was generated for this platform/CVar combination).
			// RenderData is owned by the UStaticMesh and outlives EmitFingerprint, so borrowing
			// the pointer is safe. EmitFingerprint never frees it.
			OutInputs.bHaveRayTracingProxySettings = true;
			OutInputs.RayTracingProxySettings = StaticMesh->GetRayTracingProxySettings();
			OutInputs.RayTracingProxy = RenderData->RayTracingProxy;
			OutInputs.LODDerivedDataKeys.Reserve(RenderData->LODEditorData.Num());
			for (const FStaticMeshLODEditorData& LODEditorData : RenderData->LODEditorData)
			{
				OutInputs.LODDerivedDataKeys.Add(LODEditorData.DerivedDataKey);
			}

			if (OutInputs.Resources)
			{
				ComputeNanitePayloadCrc(*OutInputs.Resources, StaticMesh,
					OutInputs.NanitePayloadCrc, OutInputs.NanitePayloadBytes);
			}
			ComputeStaticMeshDDCPayloadCrc(*RenderData, StaticMesh,
				OutInputs.DDCPayloadCrc, OutInputs.DDCPayloadBytes);
			return OutInputs.Resources != nullptr;
		}

		return false;
	}

	// Log-scale triangle-count buckets for stratified sampling of UStaticMesh. Boundaries
	// are powers of ten so a typical Fortnite slice (kit pieces, prop meshes, hero assets,
	// terrain) naturally distributes across them.
	static constexpr int32 NumTriangleBuckets = 5;
	static const TCHAR* TriangleBucketLabels[NumTriangleBuckets] = {
		TEXT("< 1k tris"),
		TEXT("1k - 10k"),
		TEXT("10k - 100k"),
		TEXT("100k - 1M"),
		TEXT("1M+"),
	};

	static int32 BucketByTriangles(int64 Triangles)
	{
		if (Triangles < 1000)    { return 0; }
		if (Triangles < 10000)   { return 1; }
		if (Triangles < 100000)  { return 2; }
		if (Triangles < 1000000) { return 3; }
		return 4;
	}

	struct FAssetCandidate
	{
		FString PackagePath;
		int64   NaniteTriangles = 0;
		int32   Bucket = 0;
		uint32  ShuffleHash = 0;
	};

	// Deterministic pseudo-shuffle: sort by a hash of the package path so the "first K"
	// pick is stable across runs but unbiased by directory layout (alphabetic first-K
	// would concentrate the sample in the lexicographically-earliest content paths).
	static void DeterministicTakeFirstK(TArray<FAssetCandidate>& InOutCandidates, int32 K)
	{
		InOutCandidates.Sort([](const FAssetCandidate& A, const FAssetCandidate& B)
		{
			return A.ShuffleHash != B.ShuffleHash ? A.ShuffleHash < B.ShuffleHash : A.PackagePath < B.PackagePath;
		});
		if (InOutCandidates.Num() > K)
		{
			InOutCandidates.SetNum(K, EAllowShrinking::Yes);
		}
	}

	// Walk the asset registry for Nanite-enabled UStaticMesh + UNaniteDisplacedMesh assets
	// and write a -PackageList-compatible text file. Uses AR tag inspection (no asset
	// loads) so a Fortnite-scale content slice resolves in seconds rather than hours.
	// -SampleSize=N enables sampling per asset type independently (up to 5N total when every -Include*
	// type is enabled): Nanite UStaticMesh stratified into 5 log-scale triangle-count buckets;
	// UNaniteDisplacedMesh, non-Nanite UStaticMesh, USkeletalMesh, and landscape worlds via a
	// deterministic package-path-hash pseudo-shuffle.
	static int32 EnumerateNaniteAssets(const FCommandletArgs& Args)
	{
		IAssetRegistry& AssetRegistry = IAssetRegistry::GetChecked();
		UE_LOGF(LogDumpNaniteFingerprint, Display, "Waiting for asset registry scan to complete...");
		AssetRegistry.WaitForCompletion();

		// -RescanAllContent: force-scan the entire /Game tree so the AR catches content
		// paths that aren't in its default scan (external actors, plugin content folders,
		// project-specific exclusions). Slow on first run for big projects, fast on
		// subsequent runs because results are cached.
		if (Args.bRescanAllContent)
		{
			const double ScanStart = FPlatformTime::Seconds();
			UE_LOGF(LogDumpNaniteFingerprint, Display,
				"-RescanAllContent: forcing ScanPathsSynchronous on /Game (slow on first run)...");
			TArray<FString> ScanPaths = { TEXT("/Game") };
			AssetRegistry.ScanPathsSynchronous(ScanPaths, /*bForceRescan=*/ false);
			UE_LOGF(LogDumpNaniteFingerprint, Display,
				"-RescanAllContent: scan complete in %.2fs", FPlatformTime::Seconds() - ScanStart);
		}

		// Diagnostic: dump unique class paths the AR has indexed under DebugScanPath. Use this
		// to figure out why a class query returns zero results for a path that you know
		// contains assets. Common findings:
		//   - The path isn't in the AR's scan paths at all (zero assets reported here).
		//   - The class path the AR has recorded is different from the one we query for
		//     (assets exist under e.g. /Script/OldModule.OldName instead of the current path).
		//   - The assets are blueprint-generated or some other indirected class.
		if (!Args.DebugScanPath.IsEmpty())
		{
			// First try without scanning. If the AR already knows about the path, it'll have entries.
			FARFilter DebugFilter;
			DebugFilter.PackagePaths.Add(FName(*Args.DebugScanPath));
			DebugFilter.bRecursivePaths = true;
			TArray<FAssetData> Found;
			AssetRegistry.GetAssets(DebugFilter, Found);

			// If nothing came back, force a scan and try again — covers cases where the AR
			// hasn't covered the path during its default scan.
			if (Found.IsEmpty())
			{
				UE_LOGF(LogDumpNaniteFingerprint, Display,
					"DebugScanPath %ls: 0 assets pre-scan, forcing ScanPathsSynchronous and retrying...",
					*Args.DebugScanPath);
				TArray<FString> ScanPaths = { Args.DebugScanPath };
				AssetRegistry.ScanPathsSynchronous(ScanPaths, /*bForceRescan=*/ false);
				AssetRegistry.GetAssets(DebugFilter, Found);
			}

			UE_LOGF(LogDumpNaniteFingerprint, Display,
				"DebugScanPath %ls: %d total asset(s) indexed", *Args.DebugScanPath, Found.Num());

			TMap<FString, int32> ClassCounts;
			for (const FAssetData& Data : Found)
			{
				ClassCounts.FindOrAdd(Data.AssetClassPath.ToString())++;
			}
			TArray<TPair<FString, int32>> SortedClasses;
			SortedClasses.Reserve(ClassCounts.Num());
			for (const TPair<FString, int32>& Pair : ClassCounts)
			{
				SortedClasses.Add(Pair);
			}
			SortedClasses.Sort([](const TPair<FString, int32>& A, const TPair<FString, int32>& B) { return A.Value > B.Value; });
			for (const TPair<FString, int32>& Pair : SortedClasses)
			{
				UE_LOGF(LogDumpNaniteFingerprint, Display, "  %-6d %ls", Pair.Value, *Pair.Key);
			}
			if (Found.Num() > 0 && Found.Num() <= 10)
			{
				UE_LOGF(LogDumpNaniteFingerprint, Display, "  Sample asset paths:");
				for (const FAssetData& Data : Found)
				{
					UE_LOGF(LogDumpNaniteFingerprint, Display, "    %ls  (class: %ls)",
						*Data.GetObjectPathString(), *Data.AssetClassPath.ToString());
				}
			}
		}

		const FName NaniteEnabledTag(TEXT("NaniteEnabled"));
		const FName NaniteTrianglesTag(TEXT("NaniteTriangles"));

		// Resolve -CollectionFilter once — its members narrow every per-type AR query
		// below. Path matches the GenerateNaniteDisplacedMeshCommandlet's behavior:
		// accepts collection-path syntax (e.g. "Local:Foo/Bar") or a bare name.
		TArray<FSoftObjectPath> CollectionSoftPaths;
		if (!Args.CollectionFilter.IsEmpty())
		{
			ICollectionManager& CollectionManager = FCollectionManagerModule::GetModule().Get();
			TSharedPtr<ICollectionContainer> CollectionContainer;
			FName CollectionName;
			ECollectionShareType::Type ShareType = ECollectionShareType::CST_All;
			if (!CollectionManager.TryParseCollectionPath(Args.CollectionFilter, &CollectionContainer, &CollectionName, &ShareType))
			{
				UE_LOGF(LogDumpNaniteFingerprint, Error,
					"Could not resolve collection '%ls'. Expected a name or collection-path "
					"(e.g. 'Audit_InCook' or 'Local:Foo/Bar').", *Args.CollectionFilter);
				return 1;
			}
			CollectionContainer->GetObjectsInCollection(CollectionName, ShareType, CollectionSoftPaths, ECollectionRecursionFlags::SelfAndChildren);
			UE_LOGF(LogDumpNaniteFingerprint, Display,
				"Collection '%ls' resolved to %d object(s) — restricting all AR queries to this set",
				*Args.CollectionFilter, CollectionSoftPaths.Num());
			if (CollectionSoftPaths.IsEmpty())
			{
				UE_LOGF(LogDumpNaniteFingerprint, Warning,
					"Collection '%ls' contains zero objects — result will be empty", *Args.CollectionFilter);
			}
		}

		// A requested collection that resolved to zero objects must yield an empty result (per the
		// warning above), NOT silently match every asset. An empty CollectionSoftPaths adds no
		// SoftObjectPaths constraint to the AR filter (and the displaced-mesh fallback's collection
		// gate goes inert too), so skip all gathering below rather than enumerate the whole project.
		const bool bEmptyCollectionResult = !Args.CollectionFilter.IsEmpty() && CollectionSoftPaths.IsEmpty();

		auto BuildFilter = [&Args, &CollectionSoftPaths](UClass* Class)
		{
			FARFilter Filter;
			Filter.ClassPaths.Add(Class->GetClassPathName());
			// Defensive — UNaniteDisplacedMesh has no subclasses in practice but if a
			// project subclasses it we still want them. Same for landscape proxies
			// (ALandscape and ALandscapeStreamingProxy both inherit ALandscapeProxy,
			// though we filter UWorld here, not actor classes).
			Filter.bRecursiveClasses = true;
			// Restrict to on-disk assets — matches GenerateNaniteDisplacedMeshCommandlet's
			// pattern and avoids surprises from transient in-memory state during enumeration.
			Filter.bIncludeOnlyOnDiskAssets = true;
			if (!Args.PathFilter.IsEmpty())
			{
				Filter.PackagePaths.Add(FName(*Args.PathFilter));
				Filter.bRecursivePaths = true;
			}
			// FARFilter components AND together: setting SoftObjectPaths restricts results
			// to assets that are in the collection AND under the path AND of the class.
			if (!CollectionSoftPaths.IsEmpty())
			{
				Filter.SoftObjectPaths = CollectionSoftPaths;
			}
			return Filter;
		};

		UE_LOGF(LogDumpNaniteFingerprint, Display,
			"AR query class paths -- UStaticMesh: %ls, UNaniteDisplacedMesh: %ls, UWorld: %ls",
			*UStaticMesh::StaticClass()->GetClassPathName().ToString(),
			*UNaniteDisplacedMesh::StaticClass()->GetClassPathName().ToString(),
			*UWorld::StaticClass()->GetClassPathName().ToString());

		// Gather all candidates first — sampling applies on top.
		TArray<FAssetCandidate> StaticMeshCandidates;
		TArray<FAssetCandidate> NonNaniteStaticMeshCandidates; // only populated with -IncludeNonNaniteStaticMeshes
		int32 NumStaticMeshScanned = 0;
		if (!Args.bSkipStaticMesh && !bEmptyCollectionResult)
		{
			TArray<FAssetData> StaticMeshes;
			AssetRegistry.GetAssets(BuildFilter(UStaticMesh::StaticClass()), StaticMeshes);
			NumStaticMeshScanned = StaticMeshes.Num();
			UE_LOGF(LogDumpNaniteFingerprint, Display,
				"AR query for UStaticMesh returned %d asset(s)", StaticMeshes.Num());
			for (const FAssetData& Data : StaticMeshes)
			{
				FString NaniteEnabledStr;
				const bool bIsNaniteEnabled = Data.GetTagValue(NaniteEnabledTag, NaniteEnabledStr)
					&& NaniteEnabledStr.Equals(TEXT("True"), ESearchCase::IgnoreCase);
				if (!bIsNaniteEnabled)
				{
					// Non-Nanite static mesh: only listed when explicitly requested. No triangle
					// tag / bucket (that's a Nanite tag), so it samples uniformly like displaced.
					if (Args.bIncludeNonNaniteStaticMeshes)
					{
						FAssetCandidate C;
						C.PackagePath = Data.PackageName.ToString();
						C.ShuffleHash = FCrc::StrCrc32(*C.PackagePath);
						NonNaniteStaticMeshCandidates.Add(MoveTemp(C));
					}
					continue;
				}
				FAssetCandidate C;
				C.PackagePath = Data.PackageName.ToString();
				FString TrianglesStr;
				if (Data.GetTagValue(NaniteTrianglesTag, TrianglesStr))
				{
					C.NaniteTriangles = FCString::Atoi64(*TrianglesStr);
				}
				C.Bucket = BucketByTriangles(C.NaniteTriangles);
				C.ShuffleHash = FCrc::StrCrc32(*C.PackagePath);
				StaticMeshCandidates.Add(MoveTemp(C));
			}
		}
		const int32 NumStaticMeshNaniteEnabled = StaticMeshCandidates.Num();
		if (!Args.bSkipStaticMesh)
		{
			UE_LOGF(LogDumpNaniteFingerprint, Display,
				"  -> %d of %d had NaniteEnabled=True", NumStaticMeshNaniteEnabled, NumStaticMeshScanned);
		}

		TArray<FAssetCandidate> DisplacedMeshCandidates;
		if (!Args.bSkipDisplacedMesh && !bEmptyCollectionResult)
		{
			TArray<FAssetData> DisplacedMeshes;
			AssetRegistry.GetAssets(BuildFilter(UNaniteDisplacedMesh::StaticClass()), DisplacedMeshes);
			UE_LOGF(LogDumpNaniteFingerprint, Display,
				"AR query for UNaniteDisplacedMesh returned %d asset(s)", DisplacedMeshes.Num());

			// Fallback: if the filter-based query returned nothing, also try the simpler
			// GetAssetsByClass entry point. Some asset-registry configurations index
			// plugin-class assets in a way that surfaces them through GetAssetsByClass
			// but not GetAssets(Filter). If both return 0, the displaced meshes really
			// aren't reachable through the AR — likely they live in a path the AR
			// hasn't scanned (e.g. an external plugin's content directory).
			if (DisplacedMeshes.IsEmpty())
			{
				// Force a scan of the conventional UNaniteDisplacedMesh content path before
				// retrying. The AR's default scan sometimes misses NaniteDisplacement subtrees
				// (especially when displaced meshes are generated by a separate commandlet and
				// the editor instance running our enumeration hasn't independently observed them).
				TArray<FString> ScanPaths = { TEXT("/Game/NaniteDisplacement") };
				if (!Args.PathFilter.IsEmpty())
				{
					ScanPaths.AddUnique(Args.PathFilter);
				}
				UE_LOGF(LogDumpNaniteFingerprint, Display,
					"UNaniteDisplacedMesh primary query returned 0 — forcing ScanPathsSynchronous on %d candidate path(s) and retrying",
					ScanPaths.Num());
				AssetRegistry.ScanPathsSynchronous(ScanPaths, /*bForceRescan=*/ false);

				// Retry the filtered query first (cheaper and respects collection/path filters).
				AssetRegistry.GetAssets(BuildFilter(UNaniteDisplacedMesh::StaticClass()), DisplacedMeshes);
				UE_LOGF(LogDumpNaniteFingerprint, Display,
					"Post-scan AR query for UNaniteDisplacedMesh returned %d asset(s)", DisplacedMeshes.Num());

				TArray<FAssetData> ByClassFallback;
				AssetRegistry.GetAssetsByClass(UNaniteDisplacedMesh::StaticClass()->GetClassPathName(),
					ByClassFallback, /*bSearchSubClasses=*/ true);
				UE_LOGF(LogDumpNaniteFingerprint, Display,
					"Fallback GetAssetsByClass for UNaniteDisplacedMesh returned %d asset(s)", ByClassFallback.Num());

				// If the post-rescan filtered query found things, we already have what we need
				// and don't bother with the unfiltered fallback merge below.
				const bool bSkipFallbackMerge = !DisplacedMeshes.IsEmpty();

				// Apply PathFilter/CollectionFilter post-hoc on the fallback path since
				// GetAssetsByClass doesn't accept those constraints.
				const bool bHasPath = !Args.PathFilter.IsEmpty();
				const bool bHasCollection = !CollectionSoftPaths.IsEmpty();
				TSet<FSoftObjectPath> CollectionSet;
				if (bHasCollection)
				{
					CollectionSet.Reserve(CollectionSoftPaths.Num());
					for (const FSoftObjectPath& Path : CollectionSoftPaths)
					{
						CollectionSet.Add(Path);
					}
				}
				if (!bSkipFallbackMerge)
				{
					// Enforce a path-component boundary so PathFilter "/Game/Foo" matches "/Game/Foo"
					// and "/Game/Foo/Bar" but not the sibling "/Game/Foobar" (a raw StartsWith would).
					// Mirrors the asset registry's recursive PackagePaths filter.
					FString PathBase = Args.PathFilter;
					PathBase.RemoveFromEnd(TEXT("/"));
					for (const FAssetData& Data : ByClassFallback)
					{
						if (bHasPath)
						{
							const FString PackagePathStr = Data.PackagePath.ToString();
							const bool bUnderPath = PackagePathStr == PathBase
								|| PackagePathStr.StartsWith(PathBase + TEXT("/"));
							if (!bUnderPath)
							{
								continue;
							}
						}
						if (bHasCollection && !CollectionSet.Contains(Data.GetSoftObjectPath()))
						{
							continue;
						}
						DisplacedMeshes.Add(Data);
					}
					UE_LOGF(LogDumpNaniteFingerprint, Display,
						"After PathFilter/CollectionFilter, fallback contributed %d asset(s)", DisplacedMeshes.Num());
				}
			}

			for (const FAssetData& Data : DisplacedMeshes)
			{
				// All UNaniteDisplacedMesh are Nanite by construction. No triangle tag for
				// stratification; we shuffle uniformly.
				FAssetCandidate C;
				C.PackagePath = Data.PackageName.ToString();
				C.ShuffleHash = FCrc::StrCrc32(*C.PackagePath);
				DisplacedMeshCandidates.Add(MoveTemp(C));
			}
		}
		const int32 NumDisplacedMeshTotal = DisplacedMeshCandidates.Num();

		// Skeletal-mesh scan: opt-in via -IncludeSkeletalMeshes. Lists every USkeletalMesh (Nanite
		// and non-Nanite) via a plain class query; samples uniformly like displaced meshes.
		TArray<FAssetCandidate> SkeletalMeshCandidates;
		if (Args.bIncludeSkeletalMeshes && !bEmptyCollectionResult)
		{
			TArray<FAssetData> SkeletalMeshes;
			AssetRegistry.GetAssets(BuildFilter(USkeletalMesh::StaticClass()), SkeletalMeshes);
			UE_LOGF(LogDumpNaniteFingerprint, Display,
				"AR query for USkeletalMesh returned %d asset(s)", SkeletalMeshes.Num());
			for (const FAssetData& Data : SkeletalMeshes)
			{
				FAssetCandidate C;
				C.PackagePath = Data.PackageName.ToString();
				C.ShuffleHash = FCrc::StrCrc32(*C.PackagePath);
				SkeletalMeshCandidates.Add(MoveTemp(C));
			}
		}
		const int32 NumSkeletalMeshTotal = SkeletalMeshCandidates.Num();
		const int32 NumNonNaniteStaticTotal = NonNaniteStaticMeshCandidates.Num();

		// Landscape scan: opt-in via -IncludeLandscapes because it requires loading every
		// matching UWorld asset to inspect its actors. Landscapes are not standalone
		// assets in the AR — they're inner objects on ALandscapeProxy actors inside level
		// packages — so there's no tag-based shortcut. We emit the world's package path
		// (not the landscape's name) since ResolveAssets expands a world package into
		// per-Nanite-component static meshes at consumption time.
		TArray<FAssetCandidate> LandscapeWorldCandidates;
		int32 NumWorldsScanned = 0;
		if (Args.bIncludeLandscapes && !bEmptyCollectionResult)
		{
			UE_LOGF(LogDumpNaniteFingerprint, Display,
				"Scanning UWorld assets for Nanite-enabled landscape proxies (this is slow — "
				"each world is loaded; streaming sublevels that aren't loaded by default are not inspected)...");
			TArray<FAssetData> Worlds;
			AssetRegistry.GetAssets(BuildFilter(UWorld::StaticClass()), Worlds);
			NumWorldsScanned = Worlds.Num();
			UE_LOGF(LogDumpNaniteFingerprint, Display,
				"AR query for UWorld returned %d asset(s)", NumWorldsScanned);
			for (int32 WorldIndex = 0; WorldIndex < Worlds.Num(); ++WorldIndex)
			{
				const FAssetData& Data = Worlds[WorldIndex];
				const FString PackagePath = Data.PackageName.ToString();
				if ((WorldIndex % 50) == 0)
				{
					UE_LOGF(LogDumpNaniteFingerprint, Display, "  [%d/%d] %ls", WorldIndex + 1, Worlds.Num(), *PackagePath);
				}
				UPackage* Package = LoadPackage(nullptr, *PackagePath, LOAD_None);
				if (!Package)
				{
					continue;
				}
				UWorld* World = UWorld::FindWorldInPackage(Package);
				if (!World)
				{
					continue;
				}
				bool bHasNaniteLandscape = false;
				for (ULevel* Level : World->GetLevels())
				{
					if (!Level)
					{
						continue;
					}
					for (AActor* Actor : Level->Actors)
					{
						ALandscapeProxy* Proxy = Cast<ALandscapeProxy>(Actor);
						if (Proxy && Proxy->IsNaniteEnabled())
						{
							bHasNaniteLandscape = true;
							break;
						}
					}
					if (bHasNaniteLandscape)
					{
						break;
					}
				}
				if (bHasNaniteLandscape)
				{
					FAssetCandidate C;
					C.PackagePath = PackagePath;
					C.ShuffleHash = FCrc::StrCrc32(*PackagePath);
					LandscapeWorldCandidates.Add(MoveTemp(C));
				}
			}
		}
		const int32 NumLandscapeWorldsTotal = LandscapeWorldCandidates.Num();

		// Per-bucket counts for the header (always computed; only displayed when sampling).
		int32 PerBucketAvailable[NumTriangleBuckets] = {};
		int32 PerBucketSelected[NumTriangleBuckets] = {};
		for (const FAssetCandidate& C : StaticMeshCandidates)
		{
			++PerBucketAvailable[C.Bucket];
		}

		// Apply sampling if requested.
		if (Args.SampleSize > 0)
		{
			if (!StaticMeshCandidates.IsEmpty())
			{
				// Split by bucket, then take a deterministic-shuffle slice from each.
				TArray<FAssetCandidate> ByBucket[NumTriangleBuckets];
				for (FAssetCandidate& C : StaticMeshCandidates)
				{
					ByBucket[C.Bucket].Add(MoveTemp(C));
				}
				StaticMeshCandidates.Reset();

				// Per-bucket budget: Base + 1 for the first (SampleSize % N) buckets so the
				// total adds up to exactly SampleSize when assets are available everywhere.
				const int32 Base  = Args.SampleSize / NumTriangleBuckets;
				const int32 Extra = Args.SampleSize % NumTriangleBuckets;
				for (int32 i = 0; i < NumTriangleBuckets; ++i)
				{
					const int32 Budget = Base + (i < Extra ? 1 : 0);
					DeterministicTakeFirstK(ByBucket[i], Budget);
					PerBucketSelected[i] = ByBucket[i].Num();
					for (FAssetCandidate& C : ByBucket[i])
					{
						StaticMeshCandidates.Add(MoveTemp(C));
					}
				}
			}

			if (!DisplacedMeshCandidates.IsEmpty())
			{
				DeterministicTakeFirstK(DisplacedMeshCandidates, Args.SampleSize);
			}
			if (!LandscapeWorldCandidates.IsEmpty())
			{
				DeterministicTakeFirstK(LandscapeWorldCandidates, Args.SampleSize);
			}
			if (!NonNaniteStaticMeshCandidates.IsEmpty())
			{
				DeterministicTakeFirstK(NonNaniteStaticMeshCandidates, Args.SampleSize);
			}
			if (!SkeletalMeshCandidates.IsEmpty())
			{
				DeterministicTakeFirstK(SkeletalMeshCandidates, Args.SampleSize);
			}
		}
		else
		{
			// No sampling — record full bucket sizes as "selected" for the header.
			for (int32 i = 0; i < NumTriangleBuckets; ++i)
			{
				PerBucketSelected[i] = PerBucketAvailable[i];
			}
		}

		// Combine and alphabetically sort for diff-friendly output.
		TArray<FString> PackagePaths;
		PackagePaths.Reserve(StaticMeshCandidates.Num() + NonNaniteStaticMeshCandidates.Num()
			+ DisplacedMeshCandidates.Num() + SkeletalMeshCandidates.Num() + LandscapeWorldCandidates.Num());
		for (const FAssetCandidate& C : StaticMeshCandidates)
		{
			PackagePaths.Add(C.PackagePath);
		}
		for (const FAssetCandidate& C : NonNaniteStaticMeshCandidates)
		{
			PackagePaths.Add(C.PackagePath);
		}
		for (const FAssetCandidate& C : DisplacedMeshCandidates)
		{
			PackagePaths.Add(C.PackagePath);
		}
		for (const FAssetCandidate& C : SkeletalMeshCandidates)
		{
			PackagePaths.Add(C.PackagePath);
		}
		for (const FAssetCandidate& C : LandscapeWorldCandidates)
		{
			PackagePaths.Add(C.PackagePath);
		}
		PackagePaths.Sort();

		// Build the header.
		FString Output;
		Output += TEXT("# Generated by DumpNaniteFingerprint -EnumerateNaniteAssets\n");
		Output += FString::Printf(TEXT("# Total assets: %d\n"), PackagePaths.Num());
		if (Args.SampleSize > 0)
		{
			Output += FString::Printf(TEXT("# Sample size: %d per asset type "
				"(stratified for Nanite UStaticMesh, pseudo-shuffle for non-Nanite UStaticMesh / "
				"UNaniteDisplacedMesh / USkeletalMesh / landscape worlds, deterministic across runs)\n"),
				Args.SampleSize);
		}
		if (!Args.bSkipStaticMesh)
		{
			Output += FString::Printf(TEXT("# UStaticMesh (Nanite-enabled): %d selected of %d Nanite-enabled / %d scanned\n"),
				StaticMeshCandidates.Num(), NumStaticMeshNaniteEnabled, NumStaticMeshScanned);
			for (int32 i = 0; i < NumTriangleBuckets; ++i)
			{
				Output += FString::Printf(TEXT("#   bucket %d [%-12ls]: %5d selected of %6d available\n"),
					i, TriangleBucketLabels[i], PerBucketSelected[i], PerBucketAvailable[i]);
			}
		}
		if (Args.bIncludeNonNaniteStaticMeshes)
		{
			Output += FString::Printf(TEXT("# UStaticMesh (non-Nanite): %d selected of %d total (of %d static meshes scanned; %d were Nanite-enabled)\n"),
				NonNaniteStaticMeshCandidates.Num(), NumNonNaniteStaticTotal, NumStaticMeshScanned, NumStaticMeshNaniteEnabled);
		}
		if (!Args.bSkipDisplacedMesh)
		{
			Output += FString::Printf(TEXT("# UNaniteDisplacedMesh: %d selected of %d total\n"),
				DisplacedMeshCandidates.Num(), NumDisplacedMeshTotal);
		}
		if (Args.bIncludeSkeletalMeshes)
		{
			Output += FString::Printf(TEXT("# USkeletalMesh (Nanite + non-Nanite): %d selected of %d total\n"),
				SkeletalMeshCandidates.Num(), NumSkeletalMeshTotal);
		}
		if (Args.bIncludeLandscapes)
		{
			Output += FString::Printf(TEXT("# Landscape worlds (>=1 Nanite-enabled ALandscapeProxy): %d selected of %d with-landscape / %d UWorlds scanned\n"),
				LandscapeWorldCandidates.Num(), NumLandscapeWorldsTotal, NumWorldsScanned);
		}
		if (!Args.PathFilter.IsEmpty())
		{
			Output += FString::Printf(TEXT("# Path filter: %ls\n"), *Args.PathFilter);
		}
		if (!Args.CollectionFilter.IsEmpty())
		{
			Output += FString::Printf(TEXT("# Collection filter: %ls (%d object(s))\n"),
				*Args.CollectionFilter, CollectionSoftPaths.Num());
		}
		Output += TEXT("\n");
		for (const FString& Path : PackagePaths)
		{
			Output += Path + TEXT("\n");
		}

		if (!FFileHelper::SaveStringToFile(Output, *Args.OutFile, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
		{
			UE_LOGF(LogDumpNaniteFingerprint, Error, "Failed to write package list to %ls", *Args.OutFile);
			return 1;
		}

		UE_LOGF(LogDumpNaniteFingerprint, Display,
			"Wrote %d package(s) to %ls (UStaticMesh: %d Nanite-enabled of %d scanned, non-Nanite: %d; UNaniteDisplacedMesh: %d/%d; USkeletalMesh: %d; Landscape worlds: %d/%d of %d UWorlds scanned)",
			PackagePaths.Num(), *Args.OutFile,
			StaticMeshCandidates.Num(), NumStaticMeshScanned, NonNaniteStaticMeshCandidates.Num(),
			DisplacedMeshCandidates.Num(), NumDisplacedMeshTotal,
			SkeletalMeshCandidates.Num(),
			LandscapeWorldCandidates.Num(), NumLandscapeWorldsTotal, NumWorldsScanned);
		return 0;
	}

	// Group of iterations whose fingerprint texts hash to the same value.
	struct FIterationGroup
	{
		FString Fingerprint;
		uint32  DisplayHash = 0;   // 32-bit CRC of Fingerprint, used only as a human-facing label
		int32   Count = 0;
		int32   FirstIteration = 0;
		FString AssetTypeName;
		FString FpFileLeaf;        // unique output leaf, assigned once so a DisplayHash collision can't overwrite
	};

	// Build + fingerprint once. Returns false if the build itself failed or produced no
	// Nanite data. Each call re-runs the underlying builder thanks to the in-process
	// cache clear inside BuildFingerprintInputs (and DDC-Verify forcing DDC misses).
	static bool RunOneIteration(UObject& Asset, ITargetPlatform& Platform, FString& OutFingerprint, FString& OutAssetType)
	{
		FFingerprintInputs Inputs;
		if (!BuildFingerprintInputs(Asset, Platform, Inputs))
		{
			return false;
		}

		if (!Inputs.Resources || (Inputs.Resources->NumInputTriangles == 0 && Inputs.Resources->RootData.Num() == 0))
		{
			return false;
		}

		TStringBuilder<8192> Out;
		EmitFingerprint(Out, Asset, Platform, Inputs);
		OutFingerprint = FString(Out);
		OutAssetType = Inputs.AssetTypeName;
		return true;
	}

	static int32 ProcessOne(const FResolvedAsset& ResolvedAsset, const FCommandletArgs& Args, ITargetPlatform& TargetPlatform, TSet<FString>& UsedFilenameBases)
	{
		UObject* Asset = ResolvedAsset.Object;
		check(Asset);

		// Display name used in logs and the SanitizedKey used for output filenames.
		// For direct UStaticMesh / UNaniteDisplacedMesh assets, descriptor is empty so the
		// names match the previous behavior. For landscapes, descriptor disambiguates
		// per-component output (one landscape package can yield multiple fingerprint files).
		const FString PackagePath = ResolvedAsset.SourcePackagePath;
		const FString DisplayName = ResolvedAsset.Descriptor.IsEmpty()
			? PackagePath
			: PackagePath + TEXT("::") + ResolvedAsset.Descriptor;
		const FString RawFilenameBase = SanitizeForFilename(ResolvedAsset.Descriptor.IsEmpty()
			? PackagePath
			: PackagePath + TEXT("__") + ResolvedAsset.Descriptor);
		// Disambiguate against earlier assets in the batch so a non-injective sanitize can't
		// silently overwrite another asset's output (see MakeUniqueFilenameBase).
		const FString SanitizedKey = MakeUniqueFilenameBase(RawFilenameBase, UsedFilenameBases);
		if (SanitizedKey != RawFilenameBase)
		{
			UE_LOGF(LogDumpNaniteFingerprint, Warning,
				"Output filename base '%ls' collides with an earlier asset; using '%ls' to avoid overwrite (asset: %ls)",
				*RawFilenameBase, *SanitizedKey, *DisplayName);
		}

		// -OutFile= is incompatible with multi-asset packages (landscape with several
		// Nanite components) since one file can't hold multiple distinct fingerprints.
		// Force -OutDir= in that case so each component gets its own file.
		if (!ResolvedAsset.Descriptor.IsEmpty() && !Args.OutFile.IsEmpty())
		{
			UE_LOGF(LogDumpNaniteFingerprint, Error,
				"-OutFile is not compatible with landscape packages (multiple Nanite components per package). "
				"Use -OutDir= so each component gets its own file. Asset: %ls", *DisplayName);
			return 1;
		}

		// Single-iteration path: preserves the original -OutFile / -OutDir behavior.
		if (Args.Iterations <= 1)
		{
			const double StartTime = FPlatformTime::Seconds();

			FString Fingerprint;
			FString AssetTypeName;

			if (!RunOneIteration(*Asset, TargetPlatform, Fingerprint, AssetTypeName))
			{
				UE_LOGF(LogDumpNaniteFingerprint, Error, "Build produced no Nanite data for %ls", *DisplayName);
				return 1;
			}

			const double ElapsedSec = FPlatformTime::Seconds() - StartTime;

			const FString OutPath = Args.OutFile.IsEmpty()
				? FPaths::Combine(Args.OutDir, SanitizedKey + TEXT(".txt"))
				: Args.OutFile;

			if (!FFileHelper::SaveStringToFile(Fingerprint, *OutPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
			{
				UE_LOGF(LogDumpNaniteFingerprint, Error, "Could not write fingerprint to %ls", *OutPath);
				return 1;
			}

			UE_LOGF(LogDumpNaniteFingerprint, Display, "Wrote %ls fingerprint for %ls in %.2fs -> %ls",
				*AssetTypeName, *DisplayName, ElapsedSec, *OutPath);

			return 0;
		}

		// Multi-iteration path: build N times, hash each fingerprint text to identify
		// unique outputs, then write one file per distinct fingerprint plus a summary.
		// Each iteration goes through the full BuildFingerprintInputs path, which clears
		// in-process state so the build re-executes (the DDC must miss for the builder to
		// actually run — that's what -DDC-Verify is for).
		const FString Sanitized = SanitizedKey;
		// Keyed by the FULL fingerprint string, not its 32-bit CRC: CRC32 is not collision-free,
		// so keying on the hash could merge two genuinely different builder outputs into one group
		// and silently hide the divergence this tool exists to catch. The CRC is kept per group as
		// a display label only (DisplayHash).
		TMap<FString, FIterationGroup> Groups;
		int32 NumIterFailed = 0;
		const double TotalStart = FPlatformTime::Seconds();

		// Cleanup guard: clear the diagnostic salt on every exit path so leftover state
		// from an aborted iteration loop doesn't pollute subsequent commandlet runs.
		ON_SCOPE_EXIT
		{
			UNaniteDisplacedMesh::SetDiagnosticDDCKeySalt(FStringView());
			UE::StaticMesh::SetDiagnosticDDCKeySalt(FStringView());
		};

		for (int32 i = 1; i <= Args.Iterations; ++i)
		{
			// Force a unique DDC key per iteration. Without this the DDC verify wrapper
			// caches iteration 1's result and iterations 2..N return the cached bytes
			// instead of re-running the builder, defeating the determinism check. The
			// salt feeds into the key construction in CreateDerivedDataKeyHash (displaced
			// mesh) and BuildStaticMeshDerivedDataKeySuffix (static mesh); EmitFingerprint
			// strips it back out so per-iteration fingerprints remain comparable.
			const FString Salt = FString::Printf(TEXT("iter%d_%lld"), i, (long long)FDateTime::Now().GetTicks());
			UNaniteDisplacedMesh::SetDiagnosticDDCKeySalt(Salt);
			UE::StaticMesh::SetDiagnosticDDCKeySalt(Salt);

			const double IterStart = FPlatformTime::Seconds();
			FString Fingerprint;
			FString AssetTypeName;
			if (!RunOneIteration(*Asset, TargetPlatform, Fingerprint, AssetTypeName))
			{
				UE_LOGF(LogDumpNaniteFingerprint, Error, "[%d/%d] %ls: build failed", i, Args.Iterations, *DisplayName);
				++NumIterFailed;
				continue;
			}

			const double IterElapsed = FPlatformTime::Seconds() - IterStart;

			// 32-bit CRC used only as a human-facing label; group identity is the full string below.
			const uint32 Hash = FCrc::MemCrc32(*Fingerprint, Fingerprint.Len() * sizeof(TCHAR));
			FIterationGroup* Existing = Groups.Find(Fingerprint);
			if (Existing)
			{
				++Existing->Count;
				UE_LOGF(LogDumpNaniteFingerprint, Display, "[%d/%d] hash 0x%08x match (group_count=%d) in %.2fs",
					i, Args.Iterations, Existing->DisplayHash, Existing->Count, IterElapsed);
			}
			else
			{
				FIterationGroup New;
				New.Fingerprint    = Fingerprint;
				New.DisplayHash    = Hash;
				New.Count          = 1;
				New.FirstIteration = i;
				New.AssetTypeName  = AssetTypeName;
				Groups.Add(Fingerprint, MoveTemp(New));
				const TCHAR* Verb = (Groups.Num() == 1) ? TEXT("new") : TEXT("DIVERGENCE");
				UE_LOGF(LogDumpNaniteFingerprint, Display, "[%d/%d] hash 0x%08x %ls in %.2fs",
					i, Args.Iterations, Hash, Verb, IterElapsed);
			}
		}
		const double TotalElapsed = FPlatformTime::Seconds() - TotalStart;

		if (Groups.IsEmpty())
		{
			UE_LOGF(LogDumpNaniteFingerprint, Error, "Asset '%ls': all %d iteration(s) failed", *DisplayName, Args.Iterations);
			return 1;
		}

		// In -OnlyWriteOnDivergence mode, skip file output for assets where every successful
		// iteration produced an identical fingerprint and nothing failed. Useful for batch
		// runs over large content slices — only assets that actually need investigation
		// produce files. Per-iteration progress logs still go to the cook log.
		const bool bDivergent = Groups.Num() > 1 || NumIterFailed > 0;
		if (Args.bOnlyWriteOnDivergence && !bDivergent)
		{
			UE_LOGF(LogDumpNaniteFingerprint, Display,
				"Asset %ls: %d iteration(s) deterministic, no output written (-OnlyWriteOnDivergence)",
				*DisplayName, Args.Iterations);
			return 0;
		}

		// Assign each distinct fingerprint a unique output leaf before writing. The filename token is
		// the 32-bit DisplayHash which — unlike the group key — is NOT collision-free, so two distinct
		// groups can share a DisplayHash and would otherwise resolve to the same file (the later write
		// clobbering the earlier, and the summary mis-referencing it). Disambiguate deterministically:
		// order by FirstIteration (unique per group), so the earlier-seen fingerprint keeps the base
		// name and a colliding later one gets a _2/_3 suffix. Reproducible across runs.
		{
			TArray<FIterationGroup*> Ordered;
			Ordered.Reserve(Groups.Num());
			for (TPair<FString, FIterationGroup>& Pair : Groups)
			{
				Ordered.Add(&Pair.Value);
			}
			Ordered.Sort([](const FIterationGroup& A, const FIterationGroup& B) { return A.FirstIteration < B.FirstIteration; });

			TSet<FString> UsedLeaves;
			for (FIterationGroup* Group : Ordered)
			{
				FString Leaf = FString::Printf(TEXT("%ls.fp%08x.txt"), *Sanitized, Group->DisplayHash);
				int32 Suffix = 2;
				while (UsedLeaves.Contains(Leaf.ToLower()))
				{
					Leaf = FString::Printf(TEXT("%ls.fp%08x_%d.txt"), *Sanitized, Group->DisplayHash, Suffix++);
				}
				UsedLeaves.Add(Leaf.ToLower());
				Group->FpFileLeaf = MoveTemp(Leaf);
			}
		}

		// Write distinct fingerprint files.
		for (const TPair<FString, FIterationGroup>& Pair : Groups)
		{
			const FString FpPath = FPaths::Combine(Args.OutDir, Pair.Value.FpFileLeaf);
			if (!FFileHelper::SaveStringToFile(Pair.Value.Fingerprint, *FpPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
			{
				UE_LOGF(LogDumpNaniteFingerprint, Error, "Could not write fingerprint to %ls", *FpPath);
				return 1;
			}
		}

		// Sort the distribution by count (descending), then hash (ascending) as tiebreak.
		TArray<TPair<FString, FIterationGroup>> Sorted;
		Sorted.Reserve(Groups.Num());
		for (const TPair<FString, FIterationGroup>& Pair : Groups)
		{
			Sorted.Add(Pair);
		}
		Sorted.Sort([](const TPair<FString, FIterationGroup>& A, const TPair<FString, FIterationGroup>& B)
		{
			return A.Value.Count != B.Value.Count ? A.Value.Count > B.Value.Count : A.Value.DisplayHash < B.Value.DisplayHash;
		});

		// Emit the summary.
		const FString& AssetTypeName = Sorted[0].Value.AssetTypeName;
		TStringBuilder<2048> Summary;
		Summary.Appendf(TEXT("# Nanite Iteration Summary v1\n"));
		Summary.Appendf(TEXT("asset                = %ls\n"), *Asset->GetPathName());
		Summary.Appendf(TEXT("asset_type           = %ls\n"), *AssetTypeName);
		Summary.Appendf(TEXT("target_platform      = %ls\n"), *TargetPlatform.PlatformName());
		Summary.Appendf(TEXT("iterations_requested = %d\n"), Args.Iterations);
		Summary.Appendf(TEXT("iterations_failed    = %d\n"), NumIterFailed);
		Summary.Appendf(TEXT("unique_fingerprints  = %d\n"), Groups.Num());
		Summary.Appendf(TEXT("total_wall_seconds   = %.2f\n"), TotalElapsed);
		Summary.Append(TEXT("\n# Distribution (count desc, hash asc)\n"));
		for (const TPair<FString, FIterationGroup>& Pair : Sorted)
		{
			Summary.Appendf(TEXT("fp 0x%08x  count=%-4d  first_iter=%-4d  file=%ls\n"),
				Pair.Value.DisplayHash, Pair.Value.Count, Pair.Value.FirstIteration, *Pair.Value.FpFileLeaf);
		}

		const FString SummaryPath = FPaths::Combine(Args.OutDir, Sanitized + TEXT(".summary.txt"));
		if (!FFileHelper::SaveStringToFile(FStringView(Summary), *SummaryPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
		{
			UE_LOGF(LogDumpNaniteFingerprint, Error, "Could not write summary to %ls", *SummaryPath);
			return 1;
		}

		UE_LOGF(LogDumpNaniteFingerprint, Display,
			"Asset %ls: %d iteration(s), %d unique fingerprint(s), %d failure(s), %.2fs total -> %ls",
			*DisplayName, Args.Iterations - NumIterFailed, Groups.Num(), NumIterFailed, TotalElapsed, *SummaryPath);

		// Non-zero exit when divergence was observed — useful for CI usage.
		return (Groups.Num() > 1 || NumIterFailed > 0) ? 1 : 0;
	}
}

UDumpNaniteFingerprintCommandlet::UDumpNaniteFingerprintCommandlet(const FObjectInitializer& Init)
	: Super(Init)
{
}

int32 UDumpNaniteFingerprintCommandlet::Main(const FString& FullCommandLine)
{
	using namespace UE::NaniteDisplacedMesh::Private::DumpFingerprint;

	UE_LOGF(LogDumpNaniteFingerprint, Display, "--------------------------------------------------------------");
	UE_LOGF(LogDumpNaniteFingerprint, Display, "DumpNaniteFingerprint");
	ON_SCOPE_EXIT
	{
		UE_LOGF(LogDumpNaniteFingerprint, Display, "DumpNaniteFingerprint complete");
		UE_LOGF(LogDumpNaniteFingerprint, Display, "--------------------------------------------------------------");
	};

	FCommandletArgs Args;
	if (!ParseArgs(FullCommandLine, Args))
	{
		return 1;
	}

	// Enumerate mode is standalone — generate a package list and exit. No platform
	// resolution, no DDC interaction, no per-asset processing.
	if (Args.bEnumerateNaniteAssets)
	{
		return EnumerateNaniteAssets(Args);
	}

	WarnIfNoDDCVerify(Args);
	WarnIfNoColdDDC(Args);

	ITargetPlatformManagerModule& TPM = GetTargetPlatformManagerRef();
	ITargetPlatform* TargetPlatform = Args.PlatformName.IsEmpty()
		? TPM.GetRunningTargetPlatform()
		: TPM.FindTargetPlatform(Args.PlatformName);

	if (!TargetPlatform)
	{
		UE_LOGF(LogDumpNaniteFingerprint, Error, "Unknown target platform: %ls", *Args.PlatformName);
		return 1;
	}

	UE_LOGF(LogDumpNaniteFingerprint, Display, "Target platform: %ls%ls",
		*TargetPlatform->PlatformName(),
		(TargetPlatform == TPM.GetRunningTargetPlatform()) ? TEXT(" (running)") : TEXT(""));

	if (!Args.OutDir.IsEmpty())
	{
		IFileManager::Get().MakeDirectory(*Args.OutDir, /*Tree=*/ true);
	}

	int32 NumFailed = 0;
	int32 NumResolved = 0;
	// Claimed output filename bases (lowercased) across the whole batch, so distinct assets that
	// sanitize to the same base get a uniqueness suffix instead of overwriting one another.
	TSet<FString> UsedFilenameBases;
	for (const FString& Package : Args.Packages)
	{
		TArray<FResolvedAsset> Resolved = ResolveAssets(Package);
		if (Resolved.IsEmpty())
		{
			UE_LOGF(LogDumpNaniteFingerprint, Error,
				"Could not load any Nanite-buildable asset from %ls "
				"(supported: UStaticMesh, UNaniteDisplacedMesh, ALandscapeProxy with bEnableNanite)",
				*Package);
			++NumFailed;
			continue;
		}
		NumResolved += Resolved.Num();
		for (const FResolvedAsset& Asset : Resolved)
		{
			if (ProcessOne(Asset, Args, *TargetPlatform, UsedFilenameBases) != 0)
			{
				++NumFailed;
			}
		}
	}

	if (NumFailed > 0)
	{
		UE_LOGF(LogDumpNaniteFingerprint, Error, "%d failure(s) across %d resolved asset(s) from %d input package(s)",
			NumFailed, NumResolved, Args.Packages.Num());
		return 1;
	}

	return 0;
}
