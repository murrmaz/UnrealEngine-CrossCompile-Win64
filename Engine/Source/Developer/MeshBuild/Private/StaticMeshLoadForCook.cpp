// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// What a static mesh loaded with its source data needs before it cooks in a process that has no build partial for it.

#include "StaticMeshDerivedData.h"

#if WITH_EDITOR

#include "Engine/StaticMeshMinLODSettings.h"
#include "MaterialSlotNames.h"
#include "Materials/MaterialInterface.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/CoreMisc.h"
#include "RenderAssetsLogs.h"
#include "StaticMeshBuildGlobals.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshRenderData.h"
#include "UObject/EditorObjectVersion.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/ObjectVersion.h"
#include "UObject/ReleaseObjectVersion.h"
#include "UObject/RenderingObjectVersion.h"

namespace UE::MeshBuild::Private
{

static bool HasNonUniformBuildScale(const FStaticMeshEditorData& EditorData)
{
	return EditorData.GetSourceModels().ContainsByPredicate([](const FStaticMeshSourceModel& SourceModel)
	{
		return !SourceModel.BuildSettings.BuildScale3D.AllComponentsEqual();
	});
}

// The setting is a property of UMeshBudgetProjectSettings, a class of Engine.
static bool DoesProjectAssignLODGroups()
{
	bool bEnabled = false;
	GConfig->GetBool(TEXT("/Script/Engine.MeshBudgetProjectSettings"), TEXT("bEnableStaticMeshBudget"), bEnabled, GEngineIni);
	return bEnabled;
}

// Whether a minimum LOD, the default or one of its overrides, isn't a LOD of the mesh.
template <typename MinLODType, typename OverridesType>
static bool HasInvalidMinLOD(const MinLODType& MinLOD, const OverridesType& Overrides, int32 NumLODs)
{
	const auto IsInvalid = [NumLODs](int32 LODIndex) { return LODIndex < 0 || LODIndex >= FMath::Max(NumLODs, 1); };
	bool bInvalid = IsInvalid(MinLOD.Default);
	for (const auto& Override : Overrides)
	{
		bInvalid |= IsInvalid(Override.Value);
	}
	return bInvalid;
}

// Why the editor's post-load would change the mesh before or after it builds, or null when it wouldn't.
static const TCHAR* FindMissingFixup(const UStaticMesh& Mesh, const FStaticMeshEditorData& EditorData)
{
	const int32 NumLODs = EditorData.GetNumSourceModels();
	const int32 ReleaseVersion = Mesh.GetLinkerCustomVersion(FReleaseObjectVersion::GUID);

	if (Mesh.GetPartial<FStaticMeshDerivedData>().NeedsExtendedBounds())
	{
		return TEXT("it was saved before the extended bounds were stored with the mesh");
	}
	if (Mesh.GetRequiresLODDistanceConversion() || Mesh.GetRequiresLODScreenSizeConversion())
	{
		return TEXT("its LOD screen sizes are in an older unit");
	}
	if (ReleaseVersion < FReleaseObjectVersion::SpeedTreeBillboardSectionInfoFixup && Mesh.SpeedTreeWind.IsValid() && NumLODs > 1)
	{
		return TEXT("its SpeedTree billboard has no section info");
	}
	if (Mesh.GetLinkerCustomVersion(FEditorObjectVersion::GUID) < FEditorObjectVersion::RefactorMeshEditorMaterials && Mesh.GetStaticMaterials().Num() > 1)
	{
		return TEXT("its material slots may repeat");
	}
	if (Mesh.GetLinkerCustomVersion(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::FixedMeshUVDensity
		|| Mesh.GetStaticMaterials().ContainsByPredicate([](const FStaticMaterial& Material) { return !Material.UVChannelData.bInitialized; }))
	{
		return TEXT("its UV densities are missing or out of date");
	}
	if (Mesh.GetLinkerCustomVersion(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::FixedTangentTransformForNonuniformBuildScale
		&& HasNonUniformBuildScale(EditorData))
	{
		return TEXT("its non-uniform build scale needs the older tangent transform");
	}
	if (DoesProjectAssignLODGroups())
	{
		return TEXT("the project assigns LOD groups by the static mesh budget");
	}

	const FPerPlatformInt& PlatformMinLOD = Mesh.GetMinLOD();
	const FPerQualityLevelInt& QualityMinLOD = Mesh.GetQualityLevelMinLOD();
	if (UE::StaticMesh::FStaticMeshMinLODSettings::UsePerQualityLevel())
	{
		if (QualityMinLOD.Default == 0 && QualityMinLOD.PerQuality.IsEmpty() && (PlatformMinLOD.Default != 0 || !PlatformMinLOD.PerPlatform.IsEmpty()))
		{
			return TEXT("the project sets the minimum LOD per quality level, and this mesh sets it per platform");
		}
		if (HasInvalidMinLOD(QualityMinLOD, QualityMinLOD.PerQuality, NumLODs))
		{
			return TEXT("its minimum LOD isn't one of its LODs");
		}
	}
	else if (HasInvalidMinLOD(PlatformMinLOD, PlatformMinLOD.PerPlatform, NumLODs))
	{
		return TEXT("its minimum LOD isn't one of its LODs");
	}
	return nullptr;
}

} // namespace UE::MeshBuild::Private

void FStaticMeshDerivedData::PrepareSettingsForBuild()
{
	UStaticMesh& Mesh = GetOwner();
	if (UE::StaticMesh::Private::GUpdateMeshLODGroupSettingsAtLoad && Mesh.GetLODGroup() != NAME_None)
	{
		Mesh.GetPartial<FStaticMeshEditorData>().SetLODGroup(Mesh.GetLODGroup());
	}
	UE::MeshBuild::FMaterialSlotNames::Fixup(Mesh.GetStaticMaterials());
}

bool FStaticMeshDerivedData::NeedsExtendedBounds() const
{
	const UStaticMesh& Mesh = GetOwner();
	return Mesh.GetLinkerUEVersion() < VER_UE4_STATIC_MESH_EXTENDED_BOUNDS
		|| Mesh.GetLinkerCustomVersion(FReleaseObjectVersion::GUID) < FReleaseObjectVersion::StaticMeshExtendedBoundsFix;
}

void FStaticMeshDerivedData::PrepareLoadedMeshForCook()
{
	UStaticMesh& Mesh = GetOwner();

	// First, because it can add LODs, and the check below compares the minimum LOD with their number
	PrepareSettingsForBuild();
	if (const TCHAR* Reason = UE::MeshBuild::Private::FindMissingFixup(Mesh, Mesh.GetPartial<FStaticMeshEditorData>()))
	{
		UE_LOGF(LogStaticMesh, Error, "%ls can't be cooked correctly by this process: %ls. Resave it in the editor, or cook it with the editor.", *Mesh.GetPathName(), Reason);
	}

	PrepareSourceForBuild();
	Mesh.SetRenderData(MakeUnique<FStaticMeshRenderData>());
}

void FStaticMeshDerivedData::CheckSectionInfoForCook(const FStaticMeshRenderData& RenderData) const
{
	const UStaticMesh& Mesh = GetOwner();
	const FStaticMeshEditorData& EditorData = Mesh.GetPartial<FStaticMeshEditorData>();
	const FMeshSectionInfoMap& SectionInfoMap = Mesh.GetSectionInfoMap();
	const FMeshSectionInfoMap& OriginalMap = Mesh.GetOriginalSectionInfoMap();
	for (int32 LODIndex = 0; LODIndex < RenderData.LODResources.Num(); ++LODIndex)
	{
		const bool bIsGeneratedLOD = LODIndex > 0 && (!EditorData.IsMeshDescriptionValid(LODIndex) || EditorData.IsReductionActive(LODIndex));
		for (int32 SectionIndex = 0; SectionIndex < RenderData.LODResources[LODIndex].Sections.Num(); ++SectionIndex)
		{
			const int32 MaterialIndex = SectionInfoMap.Get(LODIndex, SectionIndex).MaterialIndex;
			bool bHasInfo = SectionInfoMap.IsValidSection(LODIndex, SectionIndex);
			if (!bHasInfo && bIsGeneratedLOD && SectionInfoMap.IsValidSection(0, SectionIndex))
			{
				// It cooks with the material of the base LOD's section. The editor takes the original one, or else the one it was built with
				const int32 OriginalIndex = OriginalMap.IsValidSection(LODIndex, SectionIndex) ? OriginalMap.Get(LODIndex, SectionIndex).MaterialIndex : INDEX_NONE;
				const int32 BuiltIndex = RenderData.LODResources[LODIndex].Sections[SectionIndex].MaterialIndex;
				bHasInfo = MaterialIndex == (Mesh.GetStaticMaterials().IsValidIndex(OriginalIndex) ? OriginalIndex : BuiltIndex);
			}
			if (!bHasInfo || !Mesh.GetStaticMaterials().IsValidIndex(MaterialIndex))
			{
				UE_LOGF(LogStaticMesh, Error, "%ls can't be cooked correctly by this process: section %d of LOD %d has no valid material slot. Resave it in the editor.",
					*Mesh.GetPathName(), SectionIndex, LODIndex);
				return;
			}
		}
	}
}

#endif // WITH_EDITOR
