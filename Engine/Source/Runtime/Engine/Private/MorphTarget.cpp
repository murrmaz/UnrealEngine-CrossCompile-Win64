// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Animation/MorphTarget.h"
#include "Animation/LegacyMorphTarget.h"

#include "Engine/SkeletalMesh.h"
#include "EngineUtils.h"
#include "Algo/AnyOf.h"
#include "Serialization/MemoryArchive.h"

#if WITH_EDITOR
#include "Rendering/SkeletalMeshModel.h"
#endif

//////////////////////////////////////////////////////////////////////////

#include UE_INLINE_GENERATED_CPP_BY_NAME(LegacyMorphTarget)

UMorphTarget::UMorphTarget(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
}


void UMorphTarget::Serialize(FArchive& Ar)
{
	LLM_SCOPE(ELLMTag::Animation);

	Super::Serialize(Ar);
	Ar.UsingCustomVersion(FEditorObjectVersion::GUID);
	Ar.UsingCustomVersion(FFortniteMainBranchObjectVersion::GUID);

	if (!Ar.IsLoading() || Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) >= FFortniteMainBranchObjectVersion::MorphTargetNonUObjectStorage)
	{
		return;
	}

	FStripDataFlags StripFlags(Ar);
	if (StripFlags.IsAudioVisualDataStripped())
	{
		return;
	}

	bool bCooked = false;
	if (Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) >= FFortniteMainBranchObjectVersion::MorphTargetCookedCPUDataCompressed)
	{
		Ar << bCooked;
	}

	TArray<FMorphTargetLODModel> LoadedMorphLODModels;
	Ar << LoadedMorphLODModels;

	if (bCooked)
	{
		bool bStoreCompressedVertices = false;
		Ar << bStoreCompressedVertices;

		if (bStoreCompressedVertices)
		{
			int32 NumLODs = 0;
			Ar << NumLODs;

			for (int32 LODIndex = 0; LODIndex < NumLODs && !Ar.IsError(); ++LODIndex)
			{
				TArray<UE::MorphTargetVertexCodec::FDeltaBatchHeader> PackedDeltaHeaders;
				TArray<uint32> PackedDeltaData;
				float PositionPrecision = 0.0f;
				float TangentPrecision = 0.0f;

				Ar << PackedDeltaHeaders;
				Ar << PackedDeltaData;
				Ar << PositionPrecision;
				Ar << TangentPrecision;

#if WITH_EDITORONLY_DATA
				if (LoadedMorphLODModels.IsValidIndex(LODIndex))
				{
					UE::MorphTargetVertexCodec::Decode(PackedDeltaHeaders, PackedDeltaData, PositionPrecision, TangentPrecision, LoadedMorphLODModels[LODIndex].Vertices);
				}
#endif
			}
		}
	}

#if WITH_EDITORONLY_DATA
	LegacyLoadedMorphLODModels = MoveTemp(LoadedMorphLODModels);
#endif
}

#if WITH_EDITORONLY_DATA
void UMorphTarget::DeclareCustomVersions(FArchive& Ar, const UClass* SpecificSubclass)
{
	Super::DeclareCustomVersions(Ar, SpecificSubclass);
	FMorphTargetLODModel MorphLODModel;
	Ar << MorphLODModel;
}
#endif

#if WITH_EDITOR
namespace
{
	void SerializeMorphLODModels(FMemoryArchive& Ar, TArray<FMorphTargetLODModel>& MorphLODModels)
	{
		int32 MorphLODModelNumber = 0;
		if (Ar.IsLoading())
		{
			Ar << MorphLODModelNumber;
			MorphLODModels.Empty(MorphLODModelNumber);
			MorphLODModels.AddDefaulted(MorphLODModelNumber);
		}
		else
		{
			MorphLODModelNumber = MorphLODModels.Num();
			Ar << MorphLODModelNumber;
		}

		for (int32 MorphIndex = 0; MorphIndex < MorphLODModelNumber; ++MorphIndex)
		{
			Ar << MorphLODModels[MorphIndex];
		}
	}
}

void FFinishBuildMorphTargetData::LoadFromMemoryArchive(FMemoryArchive& Ar)
{
	check(Ar.IsLoading());

	if (!ensureMsgf(!bApplyMorphTargetsData, TEXT("Error in FFinishBuildMorphTargetData::LoadFromMemoryArchive. The compilation context morph targets data was already set.")))
	{
		MorphBuildEntries.Empty();
		bApplyMorphTargetsData = false;
	}
	bApplyMorphTargetsData = true;

	int32 MorphTargetNumber = 0;
	Ar << MorphTargetNumber;
	MorphBuildEntries.Reset(MorphTargetNumber);
	for (int32 MorphTargetIndex = 0; MorphTargetIndex < MorphTargetNumber; ++MorphTargetIndex)
	{
		FMorphBuildEntry& Entry = MorphBuildEntries.AddDefaulted_GetRef();
		Ar << Entry.MorphTargetName;
		SerializeMorphLODModels(Ar, Entry.MorphLODModels);
	}
}

void FFinishBuildMorphTargetData::SaveFromLODModels(
	FMemoryArchive& Ar,
	TConstArrayView<FName> MorphTargetNames,
	const FSkeletalMeshModel& SkelMeshModel,
	int32 MinLODCount)
{
	check(Ar.IsSaving());

	int32 MorphTargetNumber = MorphTargetNames.Num();
	Ar << MorphTargetNumber;

	const int32 NumLODs = SkelMeshModel.LODModels.Num();
	const int32 ClampedMinLODCount = FMath::Clamp(MinLODCount, 0, NumLODs);
	for (FName MorphTargetName : MorphTargetNames)
	{
		Ar << MorphTargetName;

		int32 HighestValidLOD = INDEX_NONE;
		for (int32 LODIndex = NumLODs - 1; LODIndex >= 0; --LODIndex)
		{
			if (const FMorphTargetLODModel* FoundModel = SkelMeshModel.LODModels[LODIndex].MorphTargets.Find(MorphTargetName))
			{
				if (!FoundModel->Vertices.IsEmpty() || !FoundModel->SourceFilename.IsEmpty() || FoundModel->bGeneratedByEngine)
				{
					HighestValidLOD = LODIndex;
					break;
				}
			}
		}

		int32 MorphLODModelNumber = FMath::Max((HighestValidLOD != INDEX_NONE) ? (HighestValidLOD + 1) : 0, ClampedMinLODCount);
		Ar << MorphLODModelNumber;

		for (int32 LODIndex = 0; LODIndex < MorphLODModelNumber; ++LODIndex)
		{
			if (const FMorphTargetLODModel* FoundModel = SkelMeshModel.LODModels[LODIndex].MorphTargets.Find(MorphTargetName))
			{
				if (!FoundModel->Vertices.IsEmpty() || !FoundModel->SourceFilename.IsEmpty() || FoundModel->bGeneratedByEngine)
				{
					FMorphTargetLODModel MutableCopy = *FoundModel;
					Ar << MutableCopy;
					continue;
				}
			}

			FMorphTargetLODModel EmptyModel;
			Ar << EmptyModel;
		}
	}
}

void FFinishBuildMorphTargetData::ApplyEditorData(USkeletalMesh* SkeletalMesh, bool bIsSerializeSaving) const
{
	if (!bApplyMorphTargetsData)
	{
		return;
	}

	if (SkeletalMesh->HasAnyFlags(RF_BeginDestroyed | RF_FinishDestroyed))
	{
		return;
	}

	FSkeletalMeshModel* SkelMeshModel = SkeletalMesh->GetImportedModel();
	check(SkelMeshModel);

	for (int32 LODIndex = 0; LODIndex < SkelMeshModel->LODModels.Num(); ++LODIndex)
	{
		SkelMeshModel->LODModels[LODIndex].MorphTargets.Reset();
	}

	TArray<FName> OrderedNames;
	OrderedNames.Reserve(MorphBuildEntries.Num());
	TSet<FName> SeenNames;
	SeenNames.Reserve(MorphBuildEntries.Num());

	const TConstArrayView<FName> ExistingMeshNames = SkeletalMesh->GetMorphTargetNames();
	TSet<FName> ExistingRegisteredNames(ExistingMeshNames);
	bool bLoadedSourceModelNames = false;

	for (const FMorphBuildEntry& Entry : MorphBuildEntries)
	{
		if (Entry.MorphTargetName == NAME_None || SeenNames.Contains(Entry.MorphTargetName))
		{
			continue;
		}

		const bool bHasAnyVertices = Algo::AnyOf(Entry.MorphLODModels, [](const FMorphTargetLODModel& Model)
		{
			return !Model.Vertices.IsEmpty();
		});
		if (!bHasAnyVertices && !ExistingRegisteredNames.Contains(Entry.MorphTargetName))
		{
			if (!bLoadedSourceModelNames)
			{
				bLoadedSourceModelNames = true;
				for (const FSkeletalMeshSourceModel& SourceModel : SkeletalMesh->GetAllSourceModels())
				{
					ExistingRegisteredNames.Append(SourceModel.GetMorphTargetNames());
				}
			}
			if (!ExistingRegisteredNames.Contains(Entry.MorphTargetName))
			{
				continue;
			}
		}

		SeenNames.Add(Entry.MorphTargetName);
		OrderedNames.Add(Entry.MorphTargetName);

		const int32 MaxLOD = FMath::Min(Entry.MorphLODModels.Num(), SkelMeshModel->LODModels.Num());
		for (int32 LODIndex = 0; LODIndex < MaxLOD; ++LODIndex)
		{
			const FMorphTargetLODModel& SourceEntryModel = Entry.MorphLODModels[LODIndex];
			if (!SourceEntryModel.Vertices.IsEmpty() || !SourceEntryModel.SourceFilename.IsEmpty() || SourceEntryModel.bGeneratedByEngine)
			{
				SkelMeshModel->LODModels[LODIndex].MorphTargets.Add(Entry.MorphTargetName, SourceEntryModel);
			}
		}
	}

	SkeletalMesh->SetMorphTargetNames(OrderedNames);
}

#endif // WITH_EDITOR


