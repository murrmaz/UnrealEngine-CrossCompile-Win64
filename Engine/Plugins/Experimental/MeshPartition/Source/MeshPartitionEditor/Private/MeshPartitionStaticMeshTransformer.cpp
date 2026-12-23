// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPartitionStaticMeshTransformer.h"

#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSourceData.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "MeshPartitionDependencyInterface.h"
#include "MeshPartitionEditorModule.h"
#include "MeshPartitionEditorUtils.h"
#include "MeshPartitionCompiledSection.h"
#include "MeshPartitionMeshData.h"
#include "MeshPartitionMeshSkirt.h"
#include "MeshPartitionPreviewSection.h"
#include "MeshPartitionSimplifyUtils.h"
#include "MeshPartitionStaticMeshDescriptor.h"
#include "DynamicMeshToMeshDescription.h"
#include "SceneManagement.h"

#include "HAL/IConsoleManager.h"
#include "Hash/Blake3.h"
#include "MeshPartitionDependencyContext.h"
#include "MeshPartitionDerivedDataUtils.h"
#include "MeshPartitionHashUtils.h"
#include "ProfilingDebugging/CookStats.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Serialization/CustomVersion.h"
#include "Serialization/LargeMemoryWriter.h"
#include "Serialization/MemoryReader.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineData.h"

namespace UE::MeshPartition::StaticMeshTransformerPrivate
{
	const FDerivedDataChannel& GetSimplifiedLODChannel()
	{
		static const FDerivedDataChannel Channel{
			UE::DerivedData::FCacheBucket(TEXT("MeshPartitionSimplifiedLOD")),
			UE::DerivedData::FValueId::FromName("SimplifiedMeshPartitionLODMesh"),
			UE::FSharedString(TEXT("MeshPartitionLOD")) };
		return Channel;
	}

	void SerializeSimplifiedLODPayload(FArchive& Ar, Geometry::FDynamicMesh3& InOutMesh, MeshPartition::FSimplifyMeasuredDeviation& InOutDeviation)
	{
		Ar << InOutDeviation.SymmetricMaxDeviation;
		Ar << InOutDeviation.OneSidedMaxDeviation;

		InOutMesh.Serialize(Ar);
	}

	const FCustomVersionContainer& GetSimplifiedLODPayloadCustomVersions()
	{
		static const FCustomVersionContainer CustomVersions = HarvestPayloadCustomVersions(
			[](FArchive& Ar)
			{
				Geometry::FDynamicMesh3 EmptyMesh;
				MeshPartition::FSimplifyMeasuredDeviation EmptyDeviation;
				SerializeSimplifiedLODPayload(Ar, EmptyMesh, EmptyDeviation);
			});
		return CustomVersions;
	}

	/** Puts skirt triangles in their own triangle group. The group boundary is the set of edges between skirt and surface. */
	void SetSkirtTriangleGroup(Geometry::FDynamicMesh3& InOutMesh, TConstArrayView<int32> InSkirtTriangleIDs)
	{
		InOutMesh.EnableTriangleGroups(0);
		for (int32 TID : InSkirtTriangleIDs)
		{
			if (InOutMesh.IsTriangle(TID))
			{
				InOutMesh.SetTriangleGroup(TID, 1);
			}
		}
	}

	// Generate a new random guid before submitting any change to simplified LOD results
	FGuid GetSimplifiedLODBuildVersionKey()
	{
		static const FGuid SimplifiedLODBuildVersionKey(TEXT("864c8f41-aace-436b-b78d-64f1fe319bc8"));
		return SimplifiedLODBuildVersionKey;
	}

	FBlake3Hash ComputeSimplifiedLODBuildKey(const FMeshPartitionSimplifyCoreParams& InCoreParams, const FMeshNormalTangentSettings& InNormalTangentSettings, const bool bInPreserveSkirtBorder, const FBlake3Hash& InMeshContentHash)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::StaticMesh::ComputeSimplifiedLODBuildKey);

		MeshPartition::FDependencyHash SettingsHash;

		SettingsHash += GetSimplifiedLODBuildVersionKey();

		for (const ::FCustomVersion& CustomVersion : GetSimplifiedLODPayloadCustomVersions().GetAllVersions())
		{
			SettingsHash += CustomVersion.Key;
			SettingsHash += CustomVersion.Version;
		}

		SettingsHash.AddUStructDependencyViaReflection(InCoreParams);

		SettingsHash += InNormalTangentSettings.ShouldRecomputeTangents();

		// Hash only when set
		if (bInPreserveSkirtBorder)
		{
			SettingsHash += bInPreserveSkirtBorder;
		}
		InNormalTangentSettings.MaterialTangentSettings.GatherDependencies(SettingsHash);

		FBlake3 Hasher;

		AppendHashPODType(Hasher, SettingsHash.GetDependentDataHash());

		AppendHashPODType(Hasher, MeshPartition::FMeshData::GetVersionKey());
		AppendHashPODType(Hasher, InMeshContentHash);

		return Hasher.Finalize();
	}

	struct FSimplifiedLODBuildState
	{
		FMeshPartitionTransformerSimplificationSettings ResolvedSettings;

		FBlake3Hash BuildKey;

		Geometry::FDynamicMesh3 SimplifiedMesh;

		MeshPartition::FSimplifyMeasuredDeviation Deviations;

		int32 BeforeTriangleCount = 0;
	};

	void SaveSimplifiedLODToDDC(const FBlake3Hash& InBuildKey, const Geometry::FDynamicMesh3& InSimplifiedMesh, const MeshPartition::FSimplifyMeasuredDeviation& InDeviation)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::SaveSimplifiedLODToDDC);

		// Note: important for this archive to be bIsPersistent = false otherwise the serialize function of FDynamicMesh
		// will try to compress its buffers. Instead, the full payload is compressed and we would end up double compressing it unnecessarily.
		FLargeMemoryWriter Ar(0, /*bIsPersistent*/ false);

		SerializeSimplifiedLODPayload(Ar, const_cast<Geometry::FDynamicMesh3&>(InSimplifiedMesh), const_cast<MeshPartition::FSimplifyMeasuredDeviation&>(InDeviation));

		SaveDerivedDataPayload(GetSimplifiedLODChannel(), InBuildKey, MakeMemoryView(Ar.GetData(), Ar.TotalSize()));
	}
} // namespace UE::MeshPartition::StaticMeshTransformerPrivate

namespace UE::MeshPartition
{

namespace MeshPartitionStaticMeshTransformerLocals
{

namespace Constants
{
	// Reference parameters for converting a world-space geometric deviation into a ScreenSize threshold.
	// Mirrors UStaticMesh::CalculateViewDistance + the FStaticMeshRenderData::ResolveSectionInfo auto-
	// compute path in Source/Runtime/Engine/Private/StaticMesh.cpp so the values we author are
	// comparable to manually-set ScreenSize values from the static mesh editor.
	constexpr float AutoScreenSizeReferenceWidth    = 1920.0f;
	constexpr float AutoScreenSizeReferenceHeight   = 1080.0f;
	constexpr float AutoScreenSizeReferenceHalfFOV  = UE_PI * 0.25f;
}

float ComputeAutoScreenSize(double InMaxDeviation, double InBoundsSphereRadius, float InPixelError)
{
	if (InMaxDeviation <= 0.0 || InBoundsSphereRadius <= 0.0)
	{
		return 0.0f;
	}

	// Solve for the view distance at which InMaxDeviation projects to InPixelError pixels under
	// the reference projection. The 960 factor is ScreenWidth/2 * cot(HFOV/2) with HFOV=90 and
	// Width=1920, matching CalculateViewDistance in StaticMesh.cpp.
	const double ViewDistance = (InMaxDeviation * 960.0) / FMath::Max((double)InPixelError, (double)UE_SMALL_NUMBER);

	const FPerspectiveMatrix ProjMatrix(Constants::AutoScreenSizeReferenceHalfFOV, Constants::AutoScreenSizeReferenceWidth, Constants::AutoScreenSizeReferenceHeight, 1.0f);

	// Offset the view distance by SphereRadius so the distance is to the bounds, not the centre -
	// matches the offset applied in FStaticMeshRenderData::ResolveSectionInfo (StaticMesh.cpp:3134).
	return ComputeBoundsScreenSize(
		FVector::ZeroVector,
		static_cast<float>(InBoundsSphereRadius),
		FVector(0.0, 0.0, ViewDistance + InBoundsSphereRadius),
		ProjMatrix);
}

// Inverse of ComputeAutoScreenSize: returns the world-space MaxDeviation that would project to
// InPixelError pixels at the same reference projection when the bounds occupy InScreenSize of
// the screen. Returns 0 when the requested ScreenSize is at/above the FOV-bounded ceiling
// (~2*ScreenMultiple, ~1.78 for 16:9 HFOV=90) since no positive view distance exists outside
// the bounds for those screen sizes.
double ComputeMaxDeviationForScreenSize(double InScreenSize, double InBoundsSphereRadius, float InPixelError)
{
	if (InScreenSize <= 0.0 || InBoundsSphereRadius <= 0.0)
	{
		return 0.0;
	}

	const FPerspectiveMatrix ProjMatrix(Constants::AutoScreenSizeReferenceHalfFOV, Constants::AutoScreenSizeReferenceWidth, Constants::AutoScreenSizeReferenceHeight, 1.0f);
	const double TwoScreenMultiple = 2.0 * FMath::Max(0.5 * (double)ProjMatrix.M[0][0], 0.5 * (double)ProjMatrix.M[1][1]);

	if (InScreenSize >= TwoScreenMultiple)
	{
		return 0.0;
	}

	// Invert ComputeBoundsScreenSize: Dist = 2*ScreenMultiple * R / SS, then subtract R to get
	// ViewDistance (camera offset from bounds, mirroring the +R offset in ComputeAutoScreenSize).
	const double Dist = TwoScreenMultiple * InBoundsSphereRadius / InScreenSize;
	const double ViewDistance = Dist - InBoundsSphereRadius;
	return ViewDistance * (double)InPixelError / 960.0;
}

// Geometric ScreenSize fallback for LODs where neither the user nor the simplifier supplies a
// value. Mirrors the engine's auto-compute path (StaticMesh.cpp:3115) - we disable the engine
// fallback by calling SetAutoComputeLODScreenSize(false), so we must reproduce its progression.
float GetGeometricFallbackScreenSize(const int32 InLODIndex)
{
	constexpr float AutoComputeLODPowerBase = 0.75f; // Mirrors UE::StaticMesh::Private::Constants::AutoComputeLODPowerBase.
	return (InLODIndex == 0) ? 1.0f : FMath::Pow(AutoComputeLODPowerBase, InLODIndex);
}

// Resolve mode-driven derived fields. The user-facing settings declare *intent*; the simplifier
// consumes raw numbers (ErrorTolerance, MaxTrianglesFraction). For modes that derive one of those
// from ScreenSize, compute the derived value here so the downstream simplifier path stays
// mode-agnostic.
FMeshPartitionTransformerSimplificationSettings ResolveSimplifierSettings(
	const FMeshPartitionTransformerSimplificationSettings& InSettings,
	double InBoundsSphereRadius)
{
	FMeshPartitionTransformerSimplificationSettings Resolved = InSettings;

	switch (InSettings.Mode)
	{
	case EMeshPartitionSimplificationMode::AutoErrorToleranceFromScreenSize:
		if (InSettings.ScreenSize > 0.0f && InBoundsSphereRadius > 0.0)
		{
			const double DerivedTolerance = ComputeMaxDeviationForScreenSize(
				InSettings.ScreenSize, InBoundsSphereRadius, InSettings.PixelError);
			Resolved.ErrorTolerance = static_cast<float>(DerivedTolerance);
		}
		break;

	case EMeshPartitionSimplificationMode::TriangleCountFromScreenSize:
		Resolved.ErrorTolerance = 0.f;
		if (InSettings.ScreenSize > 0.0f)
		{
			Resolved.MaxTrianglesFraction = FMath::Clamp(InSettings.ScreenSize, 0.f, 1.f);
		}
		break;

	case EMeshPartitionSimplificationMode::AutoScreenSizeFromError:
	case EMeshPartitionSimplificationMode::Custom:
	default:
		break;
	}

	return Resolved;
}

} // namespace MeshPartitionStaticMeshTransformerLocals

UE::Tasks::FTask FStaticMeshTransformer::Launch(MeshPartition::FTransformerContext& InTransformerContext) const
{
	using namespace StaticMeshTransformerPrivate;
	
	//                    ┌──────────────────────┐
	//                    │  CreateStaticMeshes  │  [game thread]
	//                    │  one mesh per unit   │
	//                    └──────────┬───────────┘
	//                               v
	//              ┌────────────────┴────────────────┐
	//              │      fan out over N units       │
	//              └────────────────┬────────────────┘
	//         ┌─────────────────────┼─────────────────────┐
	//         v                     v                     v
	// ┌───────────────┐     ┌───────────────┐     ┌───────────────┐
	// │ StartStaticM. │     │ StartStaticM. │ ... │ StartStaticM. │  [workers]
	// └───────┬───────┘     └───────┬───────┘     └───────┬───────┘
	//         │                     │                     │
	//         └─────────────────────┼─────────────────────┘
	//                               v
	//              ┌────────────────┴────────────────┐
	//              │     fan out over reduced LODs   │
	//              └────────────────┬────────────────┘
	//                    ┌──────────┴──────────┐
	//                    v                     v
	//            ┌───────────────┐     ┌───────────────┐
	//            │  DDC request  │ ... │  DDC request  │
	//            └───────┬───────┘     └───────┬───────┘
	//                    v                     v
	//            ┌───────────────────────────────────┐
	//            │       BuildSimplifiedLOD          │
	//            │   hit? ──> deserialize payload    │
	//            │   miss? ─> simplify + write DDC   │
	//            └────────────────┬──────────────────┘
	//                             v
	//            ┌───────────────────────────────────┐
	//            │        BuildStaticMeshLODs        │
	//            │  mesh descriptions + ScreenSize   │
	//            └────────────────┬──────────────────┘
	//                             v
	//                 ┌───────────────────────┐
	//                 │  FinalizeStaticMeshes │  [game thread]
	//                 │  Nanite + attach      │
	//                 └───────────────────────┘

	const int32 UnitCount = InTransformerContext.TransformerUnits.Num();

	UE::Tasks::TTask<TArray<UStaticMesh*>> CreateStaticMeshesTask = UE::Tasks::Launch(TEXT("FStaticMeshTransformer::CreateStaticMeshes"), [this,
		&InTransformerContext]() mutable
		{
			return CreateStaticMeshes(InTransformerContext);
		},
		UE::Tasks::ETaskPriority::Normal,
		UE::Tasks::EExtendedTaskPriority::GameThreadNormalPri
	);

	// Finalize consumes CreateStaticMeshesTask's result, so it is a prerequisite even when there are no units to build.
	TArray<UE::Tasks::FTask> FinalizePrerequisites;
	FinalizePrerequisites.Reserve(UnitCount + 1);
	FinalizePrerequisites.Add(CreateStaticMeshesTask);

	for (int32 Index = 0; Index < UnitCount; ++Index)
	{
		FinalizePrerequisites.Add(UE::Tasks::Launch(TEXT("FStaticMeshTransformer::BuildMesh"),
			[this, &InTransformerContext, CreateStaticMeshesTask, Index]() mutable
			{
				UE::Tasks::AddNested(StartStaticMeshBuild(InTransformerContext, CreateStaticMeshesTask, Index));
			},
			UE::Tasks::Prerequisites(CreateStaticMeshesTask)
		));
	}

	return UE::Tasks::Launch(TEXT("FStaticMeshTransformer::FinalizeStaticMeshes"),
		[this, CreateStaticMeshesTask, &InTransformerContext]() mutable
		{
			FinalizeStaticMeshes(InTransformerContext, CreateStaticMeshesTask);
		},
		UE::Tasks::Prerequisites(FinalizePrerequisites),
		UE::Tasks::ETaskPriority::Normal,
		UE::Tasks::EExtendedTaskPriority::GameThreadNormalPri
	);
}

void FStaticMeshTransformer::GatherDependencies(MeshPartition::IDependencyInterface& InDependencies) const
{
	InDependencies += CollisionProfile.Name;
	
	for (const MeshPartition::FLODSettings& LOD : LODs)
	{
		InDependencies += LOD.bReduceMesh;
		
		if (LOD.bReduceMesh)
		{
			InDependencies.AddUStructDependencyViaReflection(LOD.SimplifierSettings);
			InDependencies += StaticMeshTransformerPrivate::GetSimplifiedLODBuildVersionKey();
		}
	}

	InDependencies += LODStreaming;
	InDependencies += NumStreamedLODs;
	InDependencies += bCanEverAffectNavigation;
	InDependencies += bApplyMeshSkirt;
	if (bApplyMeshSkirt)
	{
		InDependencies += MeshSkirtSettings.Width;
		InDependencies += MeshSkirtSettings.PushDown;
		InDependencies += MeshSkirtSettings.PushMethod;
		InDependencies += MeshSkirtSettings.PushDirection;
		InDependencies += MeshSkirtSettings.VertexSnapTolerance;
		InDependencies += MeshSkirtSettings.BoundaryMinPerimeter;
		InDependencies += bExtrapolateSkirtUVs;
	}
	const uint8 OptionalFlags = (bApplyMeshSkirt && bPreserveSkirtBorder ? 1 : 0) | (bUseFullPrecisionUVs ? 2 : 0) | (bCastFarShadow ? 4 : 0);
	if (OptionalFlags != 0)
	{
		InDependencies += OptionalFlags;
	}
	InDependencies += bUseNanite;
	InDependencies += NaniteFallbackMode;
	InDependencies += NaniteFallbackTarget;
	InDependencies += NaniteFallbackPercentTriangles;
	InDependencies += NaniteFallbackRelativeError;

	InDependencies += bEnableRayTracingProxy;
	InDependencies += RayTracingFallbackTarget;
	InDependencies += RayTracingFallbackRelativeError;
	InDependencies += RayTracingFallbackPercentTriangles;
}

TArray<UStaticMesh*> FStaticMeshTransformer::CreateStaticMeshes(MeshPartition::FTransformerContext& InTransformerContext) const
{
	check(IsInGameThread());
		   	
	TArray<UStaticMesh*> Results;
		   	
	if (InTransformerContext.bWasCancelled)
	{
		return Results;
	}
		   	
	for (const MeshPartition::FTransformerUnit& TransformerUnit : InTransformerContext.TransformerUnits)
	{
		AActor* Section = MeshPartition::ResolveSection(TransformerUnit);

		if (!ensure(TransformerUnit.MeshData.IsValid()) || (TransformerUnit.MeshData->TriangleCount() == 0) || (Section == nullptr))
		{
			// Still add nullptr to preserve 1-1 num between TransformerUnits and StaticMeshes
			Results.Add(nullptr);
			continue;
		}

		UStaticMesh* StaticMesh = MeshPartition::EditorUtils::CreateStaticMesh(Section, TEXT("MeshPartitionStaticMesh"));
		StaticMesh->SetInternalFlags(EInternalObjectFlags::Async);
		   	
		if (!bCanEverAffectNavigation)
		{
			StaticMesh->GetPartial<FStaticMeshEngineData>().MarkAsNotHavingNavigationData();
		}

		Results.Add(StaticMesh);
	}
		   	
	return Results;
}

UE::Tasks::FTask FStaticMeshTransformer::StartStaticMeshBuild(MeshPartition::FTransformerContext& InTransformerContext, UE::Tasks::TTask<TArray<UStaticMesh*>>& InCreateStaticMeshesTask, const int32 InTransformerUnitIndex) const
{
	using namespace StaticMeshTransformerPrivate;

	if ((InTransformerContext.bWasCancelled) || (InTransformerContext.TransformerUnits.Num() <= InTransformerUnitIndex))
	{
		return {};
	}

	UStaticMesh* StaticMesh = nullptr;
	const MeshPartition::FTransformerUnit& TransformerUnit = InTransformerContext.TransformerUnits[InTransformerUnitIndex];
	
	{
		TArray<UStaticMesh*>& StaticMeshes = InCreateStaticMeshesTask.GetResult();
					
		if (InTransformerUnitIndex >= StaticMeshes.Num())
		{
			return {};
		}
					
		StaticMesh = StaticMeshes[InTransformerUnitIndex];
	}

	// static mesh can be null if the built section had no data, we would not have created the static mesh for it.
	if (StaticMesh == nullptr)
	{
		return {};
	}

	if (!ensure(TransformerUnit.MeshData != nullptr))
	{
		return {};
	}
			
	if (!ensure(IsValid(StaticMesh)))
	{
		UE_LOGF(LogMegaMeshEditor, Error, "Cannot get StaticMesh.");
		return {};
	}

	// The LOD build below runs as a continuation task that can outlive this function, so any destructive
	// mutation of the transformer mesh data must be performed on a heap-owned copy of the mesh.
	TSharedRef<const FMeshData> MeshDataToConvert = TransformerUnit.MeshData.ToSharedRef();

	const TSharedRef<TArray<int32>> SkirtTriangleIDs = MakeShared<TArray<int32>>();

	const bool bMustModifyTransformerMesh = TransformerUnit.NormalTangentSettings.bRecomputeNormals || bApplyMeshSkirt;
	if (bMustModifyTransformerMesh)
	{
		TSharedRef<FMeshData> ModifiedMeshData = MakeShared<FMeshData>();
		ModifiedMeshData->Copy(*TransformerUnit.MeshData);
		
		if (TransformerUnit.NormalTangentSettings.bRecomputeNormals)
		{
			ModifiedMeshData->RecomputeNormals();
		}

		if (bApplyMeshSkirt)
		{
			MeshPartition::AddMeshSkirt(*ModifiedMeshData, MeshSkirtSettings, bExtrapolateSkirtUVs, bPreserveSkirtBorder ? &SkirtTriangleIDs.Get() : nullptr);
		}
		
		MeshDataToConvert = ModifiedMeshData;
	}

	if (LODs.Num() == 0)
	{
		StaticMesh->GetPartial<FStaticMeshEditorData>().SetNumSourceModels(1);
		StaticMesh->GetPartial<FStaticMeshEditorData>().CreateMeshDescription(0);
		FStaticMeshSourceModel& SourceModel = StaticMesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0);

		// normals already computed before applying the skirt
		MeshPartition::FMeshNormalTangentSettings SourceModelSettings = TransformerUnit.NormalTangentSettings;
		SourceModelSettings.bRecomputeNormals = false;
		MeshPartition::EditorUtils::BuildSourceModel(SourceModel, *MeshDataToConvert, SourceModelSettings);
		SourceModel.BuildSettings.bUseFullPrecisionUVs = bUseFullPrecisionUVs;
		return {};
	}

	const int32 LODCount = LODs.Num();
	check(LODCount > 0);

	StaticMesh->GetPartial<FStaticMeshEditorData>().SetNumSourceModels(LODCount);

	// We always author per-LOD ScreenSizes below (manual, deviation-derived, or geometric fallback),
	// so disable the engine's auto-compute path. FStaticMeshRenderData::ResolveSectionInfo otherwise
	// falls back to Pow(0.75, LODIndex) because we never populate FStaticMeshLODResources::MaxDeviation,
	// which would just race our own wire-up.
	StaticMesh->SetAutoComputeLODScreenSize(false);

	// Reference radius used to convert achieved geometric deviation into a ScreenSize threshold.
	// Computed once - bounds don't change per-LOD. Diagonal length / 2 = encompassing sphere radius.
	const UE::Geometry::FAxisAlignedBox3d MeshBounds = MeshDataToConvert->GetBounds();
	const double BoundsSphereRadius = MeshBounds.DiagonalLength() * 0.5;

	// An empty section produces empty LODs, which are cheaper to regenerate than to round trip through the cache.
	const bool bAnyLODWillSimplify = MeshDataToConvert->TriangleCount() > 0 &&
		LODs.ContainsByPredicate([](const MeshPartition::FLODSettings& InLODSettings) { return InLODSettings.bReduceMesh; });

	const bool bAllowDDCRead = bAnyLODWillSimplify && IsMeshPartitionDerivedDataReadEnabled();
	const bool bAllowDDCWrite = bAnyLODWillSimplify && IsMeshPartitionDerivedDataWriteEnabled();

	// Every reduced LOD simplifies the same input mesh (skirt and normals already applied above), so hash its
	// contents once here; the per-LOD build keys below combine it with each LOD's resolved simplifier settings.
	FBlake3Hash MeshContentHash;
	if (bAllowDDCRead || bAllowDDCWrite)
	{
		FBlake3 MeshHasher;
		AppendHash(MeshHasher, *MeshDataToConvert);
		MeshContentHash = MeshHasher.Finalize();
	}

	TSharedRef<TArray<FSimplifiedLODBuildState>> LODStates = MakeShared<TArray<FSimplifiedLODBuildState>>();
	LODStates->SetNum(LODCount);

	TArray<UE::Tasks::FTask> PendingLODBuilds;

	for (int32 LODIndex = 0; LODIndex < LODCount; ++LODIndex)
	{
		const MeshPartition::FLODSettings& LODSettings = LODs[LODIndex];
		FSimplifiedLODBuildState& LODState = (*LODStates)[LODIndex];

		// In modes that derive simplification *from* ScreenSize, an unauthored ScreenSize (== 0) would
		// otherwise leave the resolver with nothing to feed the simplifier - it would bail with
		// "no simplification requested" despite bReduceMesh being set. Substitute the geometric
		// fallback so the resolver has a sensible target, and the final wire-up in BuildStaticMeshLODs
		// echoes the same value back into LODSourceModel.ScreenSize.Default.
		FMeshPartitionTransformerSimplificationSettings ResolverInput = LODSettings.SimplifierSettings;
		const bool bScreenSizeIsDriver =
			ResolverInput.Mode == EMeshPartitionSimplificationMode::AutoErrorToleranceFromScreenSize ||
			ResolverInput.Mode == EMeshPartitionSimplificationMode::TriangleCountFromScreenSize;
		if (bScreenSizeIsDriver && ResolverInput.ScreenSize <= 0.0f)
		{
			ResolverInput.ScreenSize = MeshPartitionStaticMeshTransformerLocals::GetGeometricFallbackScreenSize(LODIndex);
			UE_LOGF(LogMegaMeshEditor, Display,
				"Static mesh transformer: LOD%d ScreenSize unauthored in ScreenSize-driver mode, using geometric fallback %.6f for simplifier input",
				LODIndex,
				ResolverInput.ScreenSize);
		}

		// Resolve mode-derived fields (e.g. ErrorTolerance from ScreenSize in mode 2,
		// MaxTrianglesFraction from ScreenSize in mode 3) before any consumer reads them.
		LODState.ResolvedSettings =
			MeshPartitionStaticMeshTransformerLocals::ResolveSimplifierSettings(ResolverInput, BoundsSphereRadius);

		const bool bWillSimplify = LODSettings.bReduceMesh && MeshDataToConvert->TriangleCount() > 0;

		if (!bWillSimplify)
		{
			continue;
		}

		PendingLODBuilds.Add(StartLODSimplification(InTransformerContext, TransformerUnit, MeshDataToConvert, SkirtTriangleIDs, LODIndex, MeshContentHash, bAllowDDCRead, bAllowDDCWrite, LODStates));
	}

	return UE::Tasks::Launch(TEXT("FStaticMeshTransformer::BuildStaticMeshLODs"),
		[this, &InTransformerContext, &TransformerUnit, StaticMesh, MeshDataToConvert, BoundsSphereRadius, LODStates]()
		{
			BuildStaticMeshLODs(InTransformerContext, TransformerUnit, StaticMesh, MeshDataToConvert, BoundsSphereRadius, *LODStates);
		},
		UE::Tasks::Prerequisites(PendingLODBuilds));
}

UE::Tasks::FTask FStaticMeshTransformer::StartLODSimplification(const MeshPartition::FTransformerContext& InTransformerContext, const MeshPartition::FTransformerUnit& InTransformerUnit, const TSharedRef<const MeshPartition::FMeshData>& InMeshData, const TSharedRef<const TArray<int32>>& InSkirtTriangleIDs, const int32 InLODIndex, const FBlake3Hash& InMeshContentHash, const bool bInAllowDDCRead, const bool bInAllowDDCWrite, const TSharedRef<TArray<StaticMeshTransformerPrivate::FSimplifiedLODBuildState>>& InLODStates) const
{
	using namespace StaticMeshTransformerPrivate;

	FSimplifiedLODBuildState& LODState = (*InLODStates)[InLODIndex];

	if (bInAllowDDCRead || bInAllowDDCWrite)
	{
		LODState.BuildKey = ComputeSimplifiedLODBuildKey(LODState.ResolvedSettings.ToCoreParams(), InTransformerUnit.NormalTangentSettings, !InSkirtTriangleIDs->IsEmpty(), InMeshContentHash);
	}

	// Lifetime note: both paths' task lambdas must capture the LODStates array to ensure it stays alive for the duration of the tasks.

	if (bInAllowDDCRead)
	{
		return RequestDerivedDataPayload(GetSimplifiedLODChannel(), LODState.BuildKey, InTransformerContext.DDCRequestOwner,
			[this, &InTransformerContext, &InTransformerUnit, InMeshData, InSkirtTriangleIDs, InLODStates, InLODIndex, bInAllowDDCWrite](FSharedBuffer&& InPayload)
			{
				BuildSimplifiedLOD(InTransformerContext, InTransformerUnit, *InMeshData, *InSkirtTriangleIDs, InLODIndex, MoveTemp(InPayload), bInAllowDDCWrite, (*InLODStates)[InLODIndex]);
			});
	}
	else
	{
		return UE::Tasks::Launch(TEXT("FStaticMeshTransformer::BuildSimplifiedLOD"),
			[this, &InTransformerContext, &InTransformerUnit, InMeshData, InSkirtTriangleIDs, InLODStates, InLODIndex, bInAllowDDCWrite]()
			{
				BuildSimplifiedLOD(InTransformerContext, InTransformerUnit, *InMeshData, *InSkirtTriangleIDs, InLODIndex, FSharedBuffer(), bInAllowDDCWrite, (*InLODStates)[InLODIndex]);
			});
	}
}

void FStaticMeshTransformer::BuildSimplifiedLOD(const MeshPartition::FTransformerContext& InTransformerContext, const MeshPartition::FTransformerUnit& InTransformerUnit, const MeshPartition::FMeshData& InMeshData, TConstArrayView<int32> InSkirtTriangleIDs, const int32 InLODIndex, FSharedBuffer&& InPayload, const bool bInAllowDDCWrite, StaticMeshTransformerPrivate::FSimplifiedLODBuildState& InOutLODState) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FStaticMeshTransformer::BuildSimplifiedLOD);

	using namespace StaticMeshTransformerPrivate;

	if (InTransformerContext.bWasCancelled)
	{
		return;
	}

	Geometry::FDynamicMesh3& DynamicMesh = InOutLODState.SimplifiedMesh;
	MeshPartition::FSimplifyMeasuredDeviation& Deviations = InOutLODState.Deviations;

	InOutLODState.BeforeTriangleCount = InMeshData.TriangleCount();

	bool bLoadedFromDDC = false;
	const FSharedBuffer Payload = MoveTemp(InPayload);
	if (!Payload.IsNull())
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::StaticMesh::SerializeSimplifiedLODFromDDC);

		FMemoryReaderView Reader(Payload.GetView());
		Reader.SetCustomVersions(GetSimplifiedLODPayloadCustomVersions());

		SerializeSimplifiedLODPayload(Reader, DynamicMesh, Deviations);
		if (!Reader.IsError())
		{
			bLoadedFromDDC = true;
		}
		else
		{
			UE_LOGF(LogMegaMeshEditor, Warning, "Failed to deserialize cached simplified LOD%d payload %ls; rebuilding.", InLODIndex, *LexToString(InOutLODState.BuildKey));
			DynamicMesh.Clear();
			Deviations = {};
		}
	}
	
	if (!bLoadedFromDDC)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::StaticMesh::BuildSimplifiedLOD);
		InMeshData.ConvertToDynamicMesh(DynamicMesh);
		InOutLODState.BeforeTriangleCount = DynamicMesh.TriangleCount();

		const FMeshPartitionSimplifyCoreParams CoreParams = InOutLODState.ResolvedSettings.ToCoreParams();

		// Normals were already recomputed before the skirt was added (see BuildStaticMesh),
		// so don't let the simplifier overwrite them post-weld.
		const bool bConstrainSkirtBorder = !InSkirtTriangleIDs.IsEmpty();
		if (bConstrainSkirtBorder)
		{
			SetSkirtTriangleGroup(DynamicMesh, InSkirtTriangleIDs);
		}

		MeshPartition::SimplifyDynamicMesh(DynamicMesh, CoreParams, /*bShouldRecomputeNormals*/ false, InTransformerUnit.NormalTangentSettings.ShouldRecomputeTangents(),
			/*bFullyConstrainOpenBoundary*/ false, /*InFullyConstrainedVerts*/ nullptr,
			/*InDensityWeightLayer*/ nullptr, /*InRelativeDensity*/ 0.f, &Deviations, bConstrainSkirtBorder);

		if (bConstrainSkirtBorder)
		{
			DynamicMesh.DiscardTriangleGroups();
		}

		if (bInAllowDDCWrite && !InTransformerContext.bWasCancelled)
		{
			SaveSimplifiedLODToDDC(InOutLODState.BuildKey, DynamicMesh, Deviations);
		}
	}

	const int32 AfterTriangleCount = DynamicMesh.TriangleCount();
	const float RetainedFraction = InOutLODState.BeforeTriangleCount > 0 ? (float)AfterTriangleCount / (float)InOutLODState.BeforeTriangleCount : 0.f;

	// Report achieved deviation alongside the user-authored ErrorTolerance so tuning the
	// tolerance against the actual outcome is straightforward. Achieved can exceed the
	// authored value when MaxTrianglesFraction forced extra collapses past the tolerance;
	// the retained fraction shows whether the triangle-fraction caps were the binding limit.
	// Symmetric vs one-sided diverging signals features dropped entirely by the simplifier.
	UE_LOGF(LogMegaMeshEditor, Display,
		"Static mesh transformer LOD%d simplified: %d -> %d tris (%.1f%% retained), ErrorTolerance=%.6f, achieved MaxDeviation symmetric=%.6f one-sided=%.6f",
		InLODIndex,
		InOutLODState.BeforeTriangleCount,
		AfterTriangleCount,
		RetainedFraction * 100.f,
		InOutLODState.ResolvedSettings.ErrorTolerance,
		Deviations.SymmetricMaxDeviation,
		Deviations.OneSidedMaxDeviation);
}

void FStaticMeshTransformer::BuildStaticMeshLODs(MeshPartition::FTransformerContext& InTransformerContext, const MeshPartition::FTransformerUnit& InTransformerUnit, UStaticMesh* InStaticMesh, const TSharedRef<const MeshPartition::FMeshData>& InMeshData, const double InBoundsSphereRadius, TArray<StaticMeshTransformerPrivate::FSimplifiedLODBuildState>& InLODStates) const
{
	using namespace StaticMeshTransformerPrivate;

	if (InTransformerContext.bWasCancelled)
	{
		return;
	}

	const int32 LODCount = LODs.Num();
	check(InLODStates.Num() == LODCount);

	// Fill out all of the LOD source models with mesh descriptions and disable engine-side reduction
	// (each LOD already has a fully-baked MeshDescription, either copied from MeshData or simplified).
	for (int32 LODIndex = 0; LODIndex < LODCount; ++LODIndex)
	{
		const MeshPartition::FLODSettings& LODSettings = LODs[LODIndex];
		FSimplifiedLODBuildState& LODState = InLODStates[LODIndex];
		FStaticMeshSourceModel& LODSourceModel = InStaticMesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(LODIndex);
		LODSourceModel.ReductionSettings = {};

		const float GeometricFallbackScreenSize = MeshPartitionStaticMeshTransformerLocals::GetGeometricFallbackScreenSize(LODIndex);

		const bool bScreenSizeIsDriver =
			LODSettings.SimplifierSettings.Mode == EMeshPartitionSimplificationMode::AutoErrorToleranceFromScreenSize ||
			LODSettings.SimplifierSettings.Mode == EMeshPartitionSimplificationMode::TriangleCountFromScreenSize;

		const FMeshPartitionTransformerSimplificationSettings& ResolvedSettings = LODState.ResolvedSettings;

		// bReduceMesh requested + non-empty input is the condition that actually drives the simplifier.
		// Tie BuildSettings to the same predicate so an empty-input reduce request doesn't desync
		// the build flags from the geometry path taken below.
		const bool bWillSimplify = LODSettings.bReduceMesh && InMeshData->TriangleCount() > 0;

		FMeshBuildSettings& BuildSettings = LODSourceModel.BuildSettings;
		// We provide pre-simplified geometry for reduced LODs, so trust the simplifier's
		// normals/tangents instead of asking the build pipeline to recompute them.

		BuildSettings.bRecomputeNormals  = false; // already applied before the skirt
		BuildSettings.bRecomputeTangents = !bWillSimplify && InTransformerUnit.NormalTangentSettings.ShouldRecomputeTangents();
		BuildSettings.bGenerateLightmapUVs = false;
		BuildSettings.bUseFullPrecisionUVs = bUseFullPrecisionUVs;
		BuildSettings.DistanceFieldResolutionScale = 0.0f;
		BuildSettings.MaxLumenMeshCards = 4;

		// Allocate a fresh empty MeshDescription on the source model - the static mesh has no
		// pre-existing cache or bulk data on creation, so GetOrCacheMeshDescription() would return null.
		FMeshDescription* LODMeshDescription = LODSourceModel.CreateMeshDescription();

		if (!ensure(LODMeshDescription != nullptr))
		{
			continue;
		}

		double AchievedMaxDeviation = 0.0;
		if (bWillSimplify)
		{
			AchievedMaxDeviation = LODState.Deviations.SymmetricMaxDeviation;

			FDynamicMeshToMeshDescription Converter;
			Converter.Convert(&LODState.SimplifiedMesh, *LODMeshDescription, true);

			// Release the simplified mesh now that it has been converted into the source model.
			LODState.SimplifiedMesh = FDynamicMesh3();
		}
		else
		{
			InMeshData->ConvertToMeshDescription(*LODMeshDescription);
		}
		MeshPartition::EditorUtils::TrySetTangents(InTransformerUnit.NormalTangentSettings.MaterialTangentSettings, *LODMeshDescription);

		// Force the mesh description to precalculate indexing data structures in this async task
		// so that when this function is eventually called on the GT it will not require any significant computation.
		LODMeshDescription->BuildIndexers();

		// Always compute the auto value when we have a deviation measurement, so the log can
		// report it alongside any manually-authored ScreenSize for tuning comparisons - even
		// when this mesh isn't opting in to author ScreenSize at all.
		const float AutoScreenSize = (bWillSimplify && AchievedMaxDeviation > 0.0)
			? MeshPartitionStaticMeshTransformerLocals::ComputeAutoScreenSize(AchievedMaxDeviation, InBoundsSphereRadius, ResolvedSettings.PixelError)
			: 0.0f;

		// ScreenSize wire-up. Engine auto-compute is disabled in BuildStaticMesh, so every LOD gets a value from
		// here. In AutoScreenSizeFromError mode the authored ScreenSize is greyed out in the UI -
		// prefer the auto value so any stale manual entry doesn't quietly override the derived one.
		// For ScreenSize-driver modes (2/3) where the user left ScreenSize at 0, the wire-up echoes
		// back the same geometric fallback the resolver used so the LOD activates at the ScreenSize
		// it was simplified for.
		const bool bPreferAutoScreenSize = LODSettings.SimplifierSettings.Mode == EMeshPartitionSimplificationMode::AutoScreenSizeFromError;
		const TCHAR* ScreenSizeSource = TEXT("unset");
		if (LODIndex == 0)
		{
			LODSourceModel.ScreenSize.Default = 1.0f;
			ScreenSizeSource = TEXT("LOD0 anchor");
		}
		else if (bPreferAutoScreenSize && AutoScreenSize > 0.0f)
		{
			LODSourceModel.ScreenSize.Default = AutoScreenSize;
			ScreenSizeSource = TEXT("auto");
		}
		else if (LODSettings.SimplifierSettings.ScreenSize > 0.0f)
		{
			LODSourceModel.ScreenSize.Default = LODSettings.SimplifierSettings.ScreenSize;
			ScreenSizeSource = TEXT("manual");
		}
		else if (bScreenSizeIsDriver)
		{
			// Modes 2/3 with unauthored ScreenSize: keep the LOD activation in sync with what the
			// simplifier was actually told to target (the resolver input in BuildStaticMesh substituted
			// this same geometric fallback).
			LODSourceModel.ScreenSize.Default = GeometricFallbackScreenSize;
			ScreenSizeSource = TEXT("fallback");
		}
		else if (AutoScreenSize > 0.0f)
		{
			LODSourceModel.ScreenSize.Default = AutoScreenSize;
			ScreenSizeSource = TEXT("auto");
		}
		else
		{
			LODSourceModel.ScreenSize.Default = GeometricFallbackScreenSize;
			ScreenSizeSource = TEXT("fallback");
		}

		UE_LOGF(LogMegaMeshEditor, Display,
			"Static mesh transformer: LOD%d ScreenSize=%.6f (source: %ls, calculated (from actual geometric deviation and PixelError): %.6f)",
			LODIndex,
			LODSourceModel.ScreenSize.Default,
			ScreenSizeSource,
			AutoScreenSize);

		// Use the hash as the guid to ensure that given the same input mesh data, we always hit the cache for the static mesh/nanite build.
		LODSourceModel.CommitMeshDescription(/* bUseHashAsGuid */ true);
	}

	InStaticMesh->SetLODStreaming(LODStreaming);
	InStaticMesh->GetNumStreamedLODs() = NumStreamedLODs;
}

void FStaticMeshTransformer::FinalizeStaticMeshes(MeshPartition::FTransformerContext& InTransformerContext, UE::Tasks::TTask<TArray<UStaticMesh*>>& InCreateStaticMeshesTask) const
{
	check(IsInGameThread());
		   
	TArray<UStaticMesh*>& StaticMeshes = InCreateStaticMeshesTask.GetResult();

	for (int32 Index = 0; Index < InTransformerContext.TransformerUnits.Num(); ++Index)
	{
		const MeshPartition::FTransformerUnit& TransformerUnit = InTransformerContext.TransformerUnits[Index];
		AActor* Section = MeshPartition::ResolveSection(TransformerUnit);

		if ((Section == nullptr) || !ensure(Index < StaticMeshes.Num()))
		{
			continue;
		}

		UStaticMesh* StaticMesh = StaticMeshes[Index];

		if (StaticMesh != nullptr)
		{
			StaticMesh->ClearInternalFlags(EInternalObjectFlags::Async);
			ForEachObjectWithOuter(StaticMesh, [](UObject* Object)
			{
			   Object->ClearInternalFlags(EInternalObjectFlags::Async);
			});
		}

		FMeshDescription* MeshDescription = (StaticMesh != nullptr) ? StaticMesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(0) : nullptr;

		if (!InTransformerContext.bWasCancelled && (MeshDescription != nullptr) && (MeshDescription->Vertices().Num() != 0))
		{
			MeshPartition::EditorUtils::FFinalizeStaticMeshParams Params;

			Params.StaticMesh = StaticMesh;
			Params.CollisionProfile = CollisionProfile;
			Params.NumLODs = LODs.Num();
			Params.bCanEverAffectNavigation = bCanEverAffectNavigation;
			Params.bSetupSections = true;
			Params.bUseNanite = bUseNanite;
			Params.NaniteFallbackMode = NaniteFallbackMode;
			Params.NaniteFallbackTarget = NaniteFallbackTarget;
			Params.NaniteFallbackPercentTriangles = NaniteFallbackPercentTriangles;
			Params.NaniteFallbackRelativeError = NaniteFallbackRelativeError;

			Params.bEnableRayTracingProxy = bEnableRayTracingProxy;
			Params.RayTracingFallbackTarget = RayTracingFallbackTarget;
			Params.RayTracingFallbackRelativeError = RayTracingFallbackRelativeError;
			Params.RayTracingFallbackPercentTriangles = RayTracingFallbackPercentTriangles;

			FStaticMeshDescriptor Descriptor;
			Descriptor.CollisionProfileName = CollisionProfile.Name;
			Descriptor.bCanEverAffectNavigation = bCanEverAffectNavigation;
			Descriptor.bCastFarShadow = bCastFarShadow;
			Descriptor.UVRegion = TransformerUnit.MeshData->GetUVRegion();

			{
				TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::FStaticMeshTransformer::ComputeSourceBounds);
				Descriptor.LocalMeshBoundsWithoutSkirt = FBox(TransformerUnit.MeshData->GetBounds());
			}

			if (MeshPartition::APreviewSection* PreviewSection = Cast<MeshPartition::APreviewSection>(Section))
			{
				Params.Material = PreviewSection->GetMaterialInstance();
				MeshPartition::EditorUtils::FinalizeStaticMesh(Params);

				PreviewSection->AddMesh(StaticMesh, Descriptor);
			}
			else if (MeshPartition::ACompiledSection* CompiledSection = Cast<MeshPartition::ACompiledSection>(Section))
			{
				Params.Material = CompiledSection->GetMaterialInstance();
				MeshPartition::EditorUtils::FinalizeStaticMesh(Params);

				CompiledSection->AddStaticMesh(StaticMesh, Descriptor);
			}
		}
	}
}

} // namespace UE::MeshPartition
