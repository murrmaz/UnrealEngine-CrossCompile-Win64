// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshBuild/StaticMeshDerivedDataKey.h"

#include "Engine/StaticMesh.h"
#include "MeshDescription.h"
#include "Modules/ModuleManager.h"
#include "RenderAssetsLogs.h"
#include "RenderUtils.h"
#include "StaticMeshDerivedData.h"
#include "StaticMeshRenderData.h"
#include "UObject/DevObjectVersion.h"

#if WITH_EDITOR
#include "DerivedDataCache.h"
#include "DerivedDataCacheKey.h"
#include "DerivedDataCacheKeyBuilder.h"
#include "Editor/IEditorMeshBuilderProvider.h"
#include "Engine/StaticMeshConsoleVariables.h"
#include "Engine/StaticMeshInternal.h"
#include "Engine/StaticMeshSourceData.h"
#include "IndexBufferOptimization.h"
#include "Interfaces/ITargetPlatform.h"
#include "MeshUtilitiesCommon.h"
#include "PlatformInfo.h"
#include "RawMesh.h"
#include "Serialization/MemoryWriter.h"
#include "StaticMeshBuildDDCKey.h"
#include "StaticMeshBuildGlobals.h"
#include "StaticMeshDescriptionCache.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshLODGroup.h"
#include "StaticMeshNaniteCacheIds.h"
#include "StaticMeshNaniteDataCache.h"
#endif // WITH_EDITOR

#if WITH_EDITOR

static void SerializeBuildSettingsForDDC(FArchive& Ar, FMeshBuildSettings& BuildSettings)
{
	// Note: this serializer is only used to build the mesh DDC key, no versioning is required
	FArchive_Serialize_BitfieldBool(Ar, BuildSettings.bRecomputeNormals);
	FArchive_Serialize_BitfieldBool(Ar, BuildSettings.bRecomputeTangents);
	FArchive_Serialize_BitfieldBool(Ar, BuildSettings.bUseMikkTSpace);
	FArchive_Serialize_BitfieldBool(Ar, BuildSettings.bComputeWeightedNormals);
	FArchive_Serialize_BitfieldBool(Ar, BuildSettings.bRemoveDegenerates);
	FArchive_Serialize_BitfieldBool(Ar, BuildSettings.bBuildReversedIndexBuffer);
	FArchive_Serialize_BitfieldBool(Ar, BuildSettings.bUseHighPrecisionTangentBasis);
	FArchive_Serialize_BitfieldBool(Ar, BuildSettings.bUseFullPrecisionUVs);
	FArchive_Serialize_BitfieldBool(Ar, BuildSettings.bUseBackwardsCompatibleF16TruncUVs);
	FArchive_Serialize_BitfieldBool(Ar, BuildSettings.bGenerateLightmapUVs);

	Ar << BuildSettings.MinLightmapResolution;
	Ar << BuildSettings.SrcLightmapIndex;
	Ar << BuildSettings.DstLightmapIndex;

	if (Ar.IsLoading() && Ar.UEVer() < VER_UE4_BUILD_SCALE_VECTOR)
	{
		float BuildScale(1.0f);
		Ar << BuildScale;
		BuildSettings.BuildScale3D = FVector( BuildScale );
	}
	else
	{
		Ar << BuildSettings.BuildScale3D;
	}

	Ar << BuildSettings.DistanceFieldResolutionScale;
	FArchive_Serialize_BitfieldBool(Ar, BuildSettings.bGenerateDistanceFieldAsIfTwoSided);

	FString ReplacementMeshName = BuildSettings.DistanceFieldReplacementMesh->GetPathName();
	Ar << ReplacementMeshName;
	Ar << BuildSettings.MaxLumenMeshCards;
}

const FString& GetStaticMeshDerivedDataVersion()
{
	static FString CachedVersionString;
	if (CachedVersionString.IsEmpty())
	{
		// Static mesh versioning is controlled by the version reported by the mesh utilities module, which the mesh builder provider appends.
		CachedVersionString = FDevSystemGuids::GetSystemGuid(FDevSystemGuids::Get().STATICMESH_DERIVEDDATA_VER).ToString() + TEXT("_");
		GetEditorMeshBuilderProvider()->AppendToDDCKey(nullptr, CachedVersionString, EMeshBuilderDDCKeyFlags::StaticMeshBuildVersion);
	}
	return CachedVersionString;
}

namespace StaticMeshDerivedDataTimings
{
	int64 GetCycles = 0;
	int64 BuildCycles = 0;
	int64 ConvertCycles = 0;

	static void DumpTimings()
	{
		UE_LOGF(LogStaticMesh,Log,"Derived Data Times: Get=%.3fs Build=%.3fs ConvertLegacy=%.3fs",
			FPlatformTime::ToSeconds(GetCycles),
			FPlatformTime::ToSeconds(BuildCycles),
			FPlatformTime::ToSeconds(ConvertCycles)
			);
	}

	static FAutoConsoleCommand DumpTimingsCmd(
		TEXT("sm.DerivedDataTimings"),
		TEXT("Dumps derived data timings to the log."),
		FConsoleCommandDelegate::CreateStatic(DumpTimings)
		);
}

namespace UE::StaticMesh::Private
{

FString BuildStaticMeshDerivedDataKey(const FString& KeySuffix)
{
	return UE::DerivedData::BuildLegacyCacheKeyString(
		TEXT("STATICMESH"),
		GetStaticMeshDerivedDataVersion(),
		KeySuffix);
}

} // namespace UE::StaticMesh::Private

/** The bUsesNaniteBuild gate: whether the cached payload for this platform depends on the Nanite build. */
static bool UsesNaniteBuild(const ITargetPlatform* TargetPlatform, const UStaticMesh* Mesh)
{
	// Include the Nanite contribution only when the cached payload depends on it, meaning the target uses the Nanite
	// resources, or the fallback is built by Nanite reduction. Unreduced fallbacks simply use the input mesh data, so we can
	// reduce churn of unaffected assets by excluding the Nanite part of the key for those platforms/assets.
	if (!Mesh->IsNaniteEnabled())
	{
		return false;
	}

	if (DoesTargetPlatformSupportNanite(TargetPlatform))
	{
		return true;
	}

	const FMeshDescriptionBulkData* HiResMeshDescriptionBulkData = const_cast<UStaticMesh*>(Mesh)->GetPartial<FStaticMeshEditorData>().GetHiResSourceModel().GetMeshDescriptionBulkData();
	const bool bHasHiResSource = HiResMeshDescriptionBulkData && !HiResMeshDescriptionBulkData->IsEmpty();
	if (bHasHiResSource)
	{
		return false;
	}

	return Mesh->GetNaniteSettings().IsFallbackPotentiallyReduced() ||
		Mesh->GetRayTracingProxySettings().IsPotentiallyReduced();
}

/**
 * Appends every per-mesh input that shapes the Nanite build output, recursing into assembly
 * references (parts are rebuilt from part source data, so part source inputs suffice). The
 * visited set deduplicates repeated parts and guards against reference cycles; structural
 * part/node layout is covered by the NaniteAssemblyData hash inside the settings serializer.
 */
static void AppendNaniteMeshKeyInputs(UE::DerivedData::FCacheKeyBuilder& Key, const ITargetPlatform* TargetPlatform, const UStaticMesh* Mesh, TSet<const UStaticMesh*>& Visited)
{
	bool bAlreadyVisited = false;
	Visited.Add(Mesh, &bAlreadyVisited);
	if (bAlreadyVisited)
	{
		return;
	}

	UStaticMesh* MutableMesh = const_cast<UStaticMesh*>(Mesh);
	const FStaticMeshEditorData& ConstEditorData = Mesh->GetPartial<FStaticMeshEditorData>();
	FStaticMeshEditorData& EditorData = MutableMesh->GetPartial<FStaticMeshEditorData>();

	const bool bTargetSupportsNanite = DoesTargetPlatformSupportNanite(TargetPlatform);
	Key << bTargetSupportsNanite;

	// LOD0 identity is always an input: hi-res content problems (empty description, section
	// count mismatch) make the builder fall back to LOD0, a content-dependent decision.
	FMeshDescriptionCacheId LOD0Id;
	if (ConstEditorData.IsSourceModelValid(0))
	{
		if (const FMeshDescriptionBulkData* MeshDescriptionBulkData = EditorData.GetSourceModel(0).GetMeshDescriptionBulkData())
		{
			LOD0Id = MeshDescriptionBulkData->GetUnversionedCacheId();
		}
	}
	Key << LOD0Id.Hash;

	// Hi-res identity participates only when the target can consume it, mirroring the
	// monolithic key's hi-res gate.
	const FMeshDescriptionBulkData* HiResMeshDescriptionBulkData = ConstEditorData.GetHiResSourceModel().GetMeshDescriptionBulkData();
	const bool bHasHiResSource = HiResMeshDescriptionBulkData && !HiResMeshDescriptionBulkData->IsEmpty();

	FMeshDescriptionCacheId HiResId;
	if (bTargetSupportsNanite && bHasHiResSource)
	{
		HiResId = HiResMeshDescriptionBulkData->GetUnversionedCacheId();
	}
	Key << HiResId.Hash;

	// Uncorrected settings, to a single source of truth with the build (CorrectFallbackSettings
	// is deterministic from keyed inputs). Includes the NaniteAssemblyData structural hash.
	UE::MeshBuild::SerializeNaniteSettingsForDDC(Key, MutableMesh->GetNaniteSettings(), Mesh->IsNaniteForceEnabled());

	if (Mesh->IsNaniteAssembly() && NaniteAssembliesSupported())
	{
		check(Mesh->HasCachedNaniteAssemblyReferences());
		for (UStaticMesh* Reference : Mesh->GetCachedNaniteAssemblyReferences())
		{
			if (Reference != nullptr)
			{
				AppendNaniteMeshKeyInputs(Key, TargetPlatform, Reference, Visited);
			}
			else
			{
				FString MissingReference(TEXT("!!!MISSING!!!"));
				Key << MissingReference;
			}
		}
	}

	// LOD0 build settings shape the Nanite input mesh (build scale, tangent policy, lightmap
	// UV generation). Deliberate slight over-keying: the full settings are serialized.
	if (ConstEditorData.IsSourceModelValid(0))
	{
		FStaticMeshSourceModel& LOD0SourceModel = EditorData.GetSourceModel(0);
		SerializeBuildSettingsForDDC(Key, LOD0SourceModel.BuildSettings);

		// Lightmap UV generation runs on the Nanite input path and consumes this version.
		int32 LightmapUVVersion = Mesh->GetLightmapUVVersion();
		Key << LightmapUVVersion;

		if (!LOD0SourceModel.BuildSettings.BuildScale3D.AllComponentsEqual())
		{
			bool bLegacyTangentScaling = Mesh->GetLegacyTangentScaling();
			Key << bLegacyTangentScaling;
		}
	}

	// LOD0 section material indices are baked into the Nanite material triangles.
	{
		const FMeshSectionInfoMap& SectionInfoMap = MutableMesh->GetSectionInfoMap();
		int32 NumLOD0Sections = SectionInfoMap.GetSectionNumber(0);
		Key << NumLOD0Sections;
		for (int32 SectionIndex = 0; SectionIndex < NumLOD0Sections; ++SectionIndex)
		{
			int32 MaterialIndex = SectionInfoMap.Get(0, SectionIndex).MaterialIndex;
			Key << MaterialIndex;
		}
	}

	// The ray tracing fallback is built by the same Nanite builder invocation, so its shaping
	// settings are inputs of this record (mirrors PrepareRayTracingFallbackBuild's gates).
	const bool bUsesRayTracingProxy = Mesh->bSupportRayTracing && UStaticMesh::DoesTargetPlatformUseRayTracing(TargetPlatform)
		&& UE::StaticMesh::Private::CVarStaticMeshRayTracingProxies.GetValueOnAnyThread()
		&& (Mesh->GetRayTracingProxySettings().bEnabled || ShouldGenerateRayTracingProxiesByDefault());
	Key << bUsesRayTracingProxy;
	if (bUsesRayTracingProxy)
	{
		UE::MeshBuild::SerializeRayTracingProxySettingsForDDC(Key, MutableMesh->GetRayTracingProxySettings());
		int32 LOD1MaxNumOfTriangles = UE::StaticMesh::Private::CVarStaticMeshRayTracingProxiesLOD1MaxNumOfTriangles.GetValueOnAnyThread();
		Key << LOD1MaxNumOfTriangles;
	}
}

// Diagnostic salt used by determinism-investigation tools (DumpNaniteFingerprint -Iterations).
// Set/cleared via UE::StaticMesh::SetDiagnosticDDCKeySalt; sequential set->build->wait usage means
// no concurrent access in practice, so a plain file-scope FString is sufficient. Folded into BOTH
// the outer StaticMesh render-data key (BuildStaticMeshDerivedDataKeySuffix) and the separate
// Nanite mesh cache key (TryMakeNaniteMeshCacheKey) so a salted iteration misses both records and
// actually reruns the Nanite builder rather than reloading identical cached Nanite output.
static FString GDiagnosticStaticMeshDDCKeySalt;

void UE::StaticMesh::SetDiagnosticDDCKeySalt(FStringView Salt)
{
	GDiagnosticStaticMeshDDCKeySalt = FString(Salt);
}

FString UE::StaticMesh::GetDiagnosticDDCKeySalt()
{
	return GDiagnosticStaticMeshDDCKeySalt;
}

namespace UE::StaticMesh
{

bool TryMakeNaniteMeshCacheKey(const ITargetPlatform* TargetPlatform, const UStaticMesh* Mesh, DerivedData::FCacheKey& OutKey)
{
	if (!UsesNaniteBuild(TargetPlatform, Mesh))
	{
		return false;
	}

	// Bump to orphan all existing Nanite build records when the record layout or key
	// composition changes.
	static constexpr FGuid SchemaVersion(TEXT("8F3A2C71-6E04-4D9B-B5A8-1C7E0D62F394"));

	DerivedData::FCacheKeyBuilder Key;
	Key << SchemaVersion;

	FString BuilderVersion;
	GetEditorMeshBuilderProvider()->AppendToDDCKey(nullptr, BuilderVersion, EMeshBuilderDDCKeyFlags::NaniteBuildVersion);
	Key << BuilderVersion;

	TSet<const UStaticMesh*> Visited;
	AppendNaniteMeshKeyInputs(Key, TargetPlatform, Mesh, Visited);

	// TODO: This CVar is invariant of Nanite settings and technically applies to both static and
	// skeletal mesh; it belongs in the Nanite builder version when a Nanite key bump is
	// acceptable (it would invalidate skeletal meshes too). If you are bumping the Nanite key,
	// remove this block and uncomment the one found in Nanite::FBuilderModule::GetVersionString.
	{
		// Value of this CVar may effect adaptive tessellation
		static const TConsoleVariableData<int32>* CVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.Nanite.AdaptiveTessellation.Mode"));
		if (CVar)
		{
			const int32 Mode = CVar->GetValueOnAnyThread();
			if (Mode != 0)
			{
				// no invalidation needed for mode 0, which corresponds to behavior before CVar was introduced
				Key << Mode;
			}
		}
	}

	if (GIsAutomationTesting && Mesh->BuildCacheAutomationTestGuid.IsValid())
	{
		Key << Mesh->BuildCacheAutomationTestGuid;
	}

	if (!GDiagnosticStaticMeshDDCKeySalt.IsEmpty())
	{
		Key << GDiagnosticStaticMeshDDCKeySalt;
	}

	OutKey = Key.Build(GetNaniteMeshCacheBucket());
	return true;
}

} // namespace UE::StaticMesh

namespace UE::StaticMesh::Private
{

FString BuildStaticMeshDerivedDataKeySuffix(const ITargetPlatform* TargetPlatform, UStaticMesh* Mesh, const FStaticMeshLODGroup& LODGroup, UE::DerivedData::FCacheKey* OutNaniteMeshKey)
{
	FString KeySuffix;
	TArray<uint8> TempBytes;
	TempBytes.Reserve(64);

	FStaticMeshEditorData& EditorData = Mesh->GetPartial<FStaticMeshEditorData>();
	const FMeshDescriptionBulkData* HiResMeshDescriptionBulkData = EditorData.GetHiResSourceModel().GetMeshDescriptionBulkData();
	const bool bHasHiResSource = HiResMeshDescriptionBulkData && !HiResMeshDescriptionBulkData->IsEmpty();
	const bool bTargetSupportsNanite = DoesTargetPlatformSupportNanite(TargetPlatform);

	// The Nanite contribution to this key is the chained NaniteMesh record key: it covers the
	// builder version, the Nanite settings, the input identities, and (for assemblies) every
	// referenced part's inputs. Nanite-only input changes therefore re-key this record without
	// invalidating anything the LOD chain alone depends on, and vice versa.
	UE::DerivedData::FCacheKey NaniteMeshKey;
	const bool bUsesNaniteBuild = UE::StaticMesh::TryMakeNaniteMeshCacheKey(TargetPlatform, Mesh, NaniteMeshKey);
	if (OutNaniteMeshKey != nullptr)
	{
		*OutNaniteMeshKey = bUsesNaniteBuild ? NaniteMeshKey : UE::DerivedData::FCacheKey();
	}
	if (bUsesNaniteBuild)
	{
		KeySuffix.Appendf(TEXT("%s_"), *LexToString(NaniteMeshKey.Hash));
	}

	// Add LightmapUVVersion to key going forward
	if ( (ELightmapUVVersion)Mesh->GetLightmapUVVersion() > ELightmapUVVersion::BitByBit )
	{
		KeySuffix += LexToString(Mesh->GetLightmapUVVersion());
	}
#if WITH_EDITOR
	if (GIsAutomationTesting && Mesh->BuildCacheAutomationTestGuid.IsValid())
	{
		//If we are in automation testing and the BuildCacheAutomationTestGuid was set
		KeySuffix += Mesh->BuildCacheAutomationTestGuid.ToString(EGuidFormats::Digits);
	}
#endif

	if (bUsesNaniteBuild)
	{
		// These shape the render data payload (fallback stripping, UV density computation), not
		// the Nanite record's content, so they stay in this key rather than the chained one.
		if (ShouldStripNaniteFallbackMesh(TargetPlatform, Mesh))
		{
			KeySuffix += TEXT("NFMSV2");
		}

		if (UE::MeshBuild::FNaniteBuildSettings::ShouldUseSourceMeshForUVDensity(Mesh->GetNaniteSettings()))
		{
			KeySuffix += TEXT("_SMUVD_");
		}
	}

	int32 NumLODs = EditorData.GetNumSourceModels();
	bool bHasNonUniformBuildScale = false;
	for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
	{
		FStaticMeshSourceModel& SrcModel = EditorData.GetSourceModel(LODIndex);
		if (!SrcModel.BuildSettings.BuildScale3D.AllComponentsEqual())
		{
			bHasNonUniformBuildScale = true;
		}

		check(SrcModel.RawMeshBulkData->IsEmpty());
		const FMeshDescriptionBulkData* MeshDescriptionBulkData = SrcModel.GetMeshDescriptionBulkData();
		const bool bMeshDescriptionValid = MeshDescriptionBulkData && !MeshDescriptionBulkData->IsEmpty();
		if (bMeshDescriptionValid)
		{
			KeySuffix += MeshDescriptionBulkData->GetUnversionedIdString();
		}
		else
		{
			// If mesh description bulk data is empty, this is a generated LOD
			KeySuffix += "_";
		}

		// Serialize the build and reduction settings into a temporary array. The archive
		// is flagged as persistent so that machines of different endianness produce
		// identical binary results.
		TempBytes.Reset();
		FMemoryWriter Ar(TempBytes, /*bIsPersistent=*/ true);

		if (LODIndex == 0 || bMeshDescriptionValid)
		{
			// Only include the build settings into the DDC key for LOD that will use them (generated LOD use the base model's)
			SerializeBuildSettingsForDDC(Ar, SrcModel.BuildSettings);
		}

		ANSICHAR Flag[2] = { SrcModel.BuildSettings.bUseFullPrecisionUVs ? '1' : '0', '\0' };
		Ar.Serialize(Flag, 1);

		FMeshReductionSettings FinalReductionSettings = LODGroup.GetSettings(SrcModel.ReductionSettings, LODIndex);
		UE::MeshBuild::SerializeReductionSettingsForDDC(Ar, FinalReductionSettings);

		// Now convert the raw bytes to a string.
		const uint8* SettingsAsBytes = TempBytes.GetData();
		KeySuffix.Reserve(KeySuffix.Len() + TempBytes.Num() + 1);
		for (int32 ByteIndex = 0; ByteIndex < TempBytes.Num(); ++ByteIndex)
		{
			ByteToHex(SettingsAsBytes[ByteIndex], KeySuffix);
		}
	}

	// Note: this ifdef is for consistency/generality but this whole function is part of a giant multi-thousand-line editor-only block
#if WITH_EDITORONLY_DATA
	if (bHasNonUniformBuildScale) // intentionally only affect key suffix if there is actual non-uniform scaling; otherwise legacy tangent scaling has no effect
	{
		KeySuffix += "LTS";
		KeySuffix.AppendChar(Mesh->GetLegacyTangentScaling() ? TEXT('1') : TEXT('0'));
	}
#endif

	// Add hi-res mesh description into DDC key (only on platforms that build from it)
	if (bTargetSupportsNanite && bHasHiResSource)
	{
		KeySuffix += HiResMeshDescriptionBulkData->GetUnversionedIdString();
	}
	else
	{
		KeySuffix += "_";
	}

	if (Mesh->bSupportRayTracing && UStaticMesh::DoesTargetPlatformUseRayTracing(TargetPlatform))
	{
		KeySuffix += TEXT("RT1");

		// Ray tracing on-demand is always supported (reference-based residency).
		KeySuffix += TEXT("_RBR");

		if (CVarStaticMeshRayTracingProxies.GetValueOnAnyThread() && (Mesh->GetRayTracingProxySettings().bEnabled || ShouldGenerateRayTracingProxiesByDefault()))
		{
			TempBytes.Reset();
			FMemoryWriter Ar(TempBytes, /*bIsPersistent=*/ true);
			UE::MeshBuild::SerializeRayTracingProxySettingsForDDC(Ar, Mesh->GetRayTracingProxySettings());

			const uint8* SettingsAsBytes = TempBytes.GetData();
			KeySuffix.Reserve(KeySuffix.Len() + TempBytes.Num() + 1);
			for (int32 ByteIndex = 0; ByteIndex < TempBytes.Num(); ++ByteIndex)
			{
				ByteToHex(SettingsAsBytes[ByteIndex], KeySuffix);
			}

			const int32 LOD1MaxNumOfTriangles = CVarStaticMeshRayTracingProxiesLOD1MaxNumOfTriangles.GetValueOnAnyThread();
			KeySuffix += FString::Printf(TEXT("_LOD1(T%d)"), LOD1MaxNumOfTriangles);
		}
	}
	else
	{
		KeySuffix += TEXT("RT0");
	}

	KeySuffix.AppendChar(Mesh->bSupportUniformlyDistributedSampling ? TEXT('1') : TEXT('0'));

	// Only affects the key of fast build meshes to avoid invalidating the regular static mesh DDC.
	if (Mesh->bDoFastBuild)
	{
		KeySuffix += TEXT("_FB");
	}

	// Value of r.TriangleOrderOptimization affects index buffer <-> painted vertex color correspondence (see UE-51421).
	// MeshBuild registers it; Engine links MeshBuild wherever this code is built.
	const int32 TriangleOrderOptimization = UE::MeshBuild::GetTriangleOrderOptimization();
	switch (TriangleOrderOptimization)
	{
		case 2:
			KeySuffix += TEXT("_NoTOO");
			break;
		case 0:
			KeySuffix += TEXT("_NVTS");
			break;
		case 1:
			// intentional - default value will not influence DDC to avoid unnecessary invalidation
			break;
		default:
			KeySuffix += FString::Printf(TEXT("_TOO%d"), TriangleOrderOptimization);	//	 allow unknown values transparently
			break;
	}

	// A mesh cooks offline BVH only when it has an RT representation (dedicated or bUsingRenderingLODs proxy,
	// both imply bSupportRayTracing) and the target uses ray tracing; only then must the key keep the suffix.
	EMeshBuilderDDCKeyFlags MeshBuilderKeyFlags = EMeshBuilderDDCKeyFlags::None;
	if (!(Mesh->bSupportRayTracing && UStaticMesh::DoesTargetPlatformUseRayTracing(TargetPlatform)))
	{
		MeshBuilderKeyFlags |= EMeshBuilderDDCKeyFlags::NoOfflineRayTracingData;
	}
	GetEditorMeshBuilderProvider()->AppendToDDCKey(TargetPlatform, KeySuffix, MeshBuilderKeyFlags);

	if (TargetPlatform->GetPlatformInfo().PlatformGroupName == TEXT("Desktop")
		&& CVarStripMinLodDataDuringCooking.GetValueOnAnyThread() != 0
		&& CVarStaticMeshKeepMobileMinLODSettingOnDesktop.GetValueOnAnyThread() != 0)
	{
		KeySuffix += TEXT("_MinMLOD");
	}

	// Append the section material slot mappings for LOD0, as they are baked into the Nanite build.
	const FMeshSectionInfoMap& SectionInfoMap = Mesh->GetSectionInfoMap();
	int32 NumLOD0Sections = SectionInfoMap.GetSectionNumber(0);
	KeySuffix += TEXT("_");
	for (int32 SectionIndex = 0; SectionIndex < NumLOD0Sections; SectionIndex++)
	{
		KeySuffix += LexToString(SectionInfoMap.Get(0, SectionIndex).MaterialIndex);
	}

	// Fold the per-LOD record framing into the key so a record's non-inlined LOD buffers are
	// always read back with the same framing they were written with; toggling the cvar re-keys
	// and rebuilds rather than misinterpreting a record built with the other framing.
	if (CVarStaticMeshPerLODCacheRecords.GetValueOnAnyThread())
	{
		KeySuffix += TEXT("_PLR");
	}

#if PLATFORM_CPU_ARM_FAMILY
	// Separate out arm keys as x64 and arm64 clang do not generate the same data for a given
	// input. Add the arm specifically so that a) we avoid rebuilding the current DDC and
	// b) we can remove it once we get arm64 to be consistent.
	KeySuffix.Append(TEXT("_arm64"));
#endif

	// Settings for optional index buffers.
	const int32 bDepthOnlyIndexBuffers = FStaticMeshLODResources::AreDepthOnlyIndexBuffersEnabled() ? 1 : 0;
	const int32 bReversedIndexBuffers = FStaticMeshLODResources::AreReversedIndexBuffersEnabled() ? 1 : 0;

	KeySuffix += FString::Printf(TEXT("_IB%x"), (bDepthOnlyIndexBuffers << 0) | (bReversedIndexBuffers << 1));

	// Optional diagnostic salt to force the DDC key to differ across otherwise-identical builds
	// so each iteration of a determinism sweep is a natural cache miss and re-runs the builder.
	// DumpNaniteFingerprint strips the "_DIAG_" suffix before displaying the key so fingerprints
	// stay comparable across iterations.
	if (!GDiagnosticStaticMeshDDCKeySalt.IsEmpty())
	{
		KeySuffix += TEXT("_DIAG_");
		KeySuffix += GDiagnosticStaticMeshDDCKeySalt;
	}

	return KeySuffix;
}

} // namespace UE::StaticMesh::Private

namespace UE::Private::StaticMesh
{

#if WITH_EDITOR
FString BuildStaticMeshDerivedDataKey(const ITargetPlatform* TargetPlatform, UStaticMesh* Mesh, const FStaticMeshLODGroup& LODGroup)
{
	return UE::StaticMesh::Private::BuildStaticMeshDerivedDataKey(UE::StaticMesh::Private::BuildStaticMeshDerivedDataKeySuffix(TargetPlatform, Mesh, LODGroup));
}
#endif

} // UE::Private::StaticMesh

namespace UE::StaticMesh::Private
{

FString BuildStaticMeshLODDerivedDataKey(const FString& KeySuffix, int32 LODIdx)
{
	return UE::DerivedData::BuildLegacyCacheKeyString(
		TEXT("STATICMESH"),
		GetStaticMeshDerivedDataVersion(),
		FString::Printf(TEXT("%s_LOD%d"), *KeySuffix, LODIdx));
}

} // namespace UE::StaticMesh::Private

#endif // WITH_EDITOR
