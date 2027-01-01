// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MetaHumanSkeletalMeshEditToolConfig.h"

#include "Algo/Find.h"
#include "IMetaHumanCoreTechLib.h"
#include "MetaHumanCharacterIdentity.h"
#include "MetaHumanCharacterBodyIdentity.h"
#include "MetaHumanResourceArchive.h"
#include "MetaHumanResourceArchiveData.h"
#include "MetaHumanTechEditToolsLog.h"
#include "SkeletalMeshTool/SkeletalMeshToolInternal.h"

#include "DNA.h"
#include "DNAReader.h"
#include "DNAUtils.h"

#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"
#include "Misc/DataValidation.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/Package.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MetaHumanSkeletalMeshEditToolConfig)

namespace UE::MetaHuman::Private
{
	/** Loads a soft DNA reference and returns its reader, or null when unset or unloadable. */
	static TSharedPtr<IDNAReader> LoadDnaReader(const TSoftObjectPtr<UDNA>& InDna)
	{
		if (InDna.IsNull())
		{
			return nullptr;
		}

		// Not const: UDNA::GetDNAReader() is a non-const accessor.
		UDNA* Dna = InDna.LoadSynchronous();
		if (!Dna)
		{
			return nullptr;
		}

		return Dna->GetDNAReader();
	}

	/**
	 * DNA config for the space the solver's model data is authored in. Derived from the same orientation that
	 * selects the UE<->DNA swizzle in FState::FitToTarget, so the two cannot drift. Winding travels with the
	 * coordinate system - keeping source winding across a handedness flip inverts the evaluated normals.
	 */
	FDNAConfig GetSolverDnaConfig(EMetaHumanCharacterOrientation InOrientation)
	{
		// Source is Y-up/Z-front with CCW, which is what Y_UP wants.
		FDNAConfig Config = FDNAConfig::Source(ECoordinateSystemTransformPolicy::Transform);

		// Z_UP faces -Y with Z still up; same handedness flip, so Source's winding still applies.
		if (InOrientation == EMetaHumanCharacterOrientation::Z_UP)
		{
			Config.CoordinateSystem = FCoordinateSystem{ EDirection::Left, EDirection::Back, EDirection::Up };
		}

		return Config;
	}

	/**
	 * Returns InReader's data in InConfig's space, for the solver only: a UDNA asset is normalised to UE
	 * space on import, but the solver's model data stays in the character's authored space. Every other
	 * consumer wants the UE-space reader, so this returns a separate one.
	 *
	 * OutBuffer must outlive the returned reader.
	 */
	TSharedPtr<IDNAReader> ConvertDnaReaderForSolver(const TSharedPtr<IDNAReader>& InReader, const FDNAConfig& InConfig, TArray<uint8>& OutBuffer)
	{
		if (!InReader.IsValid())
		{
			return nullptr;
		}

		// Already in the right space; winding counts as well as axes.
		if (InReader->GetCoordinateSystem() == InConfig.CoordinateSystem &&
			InReader->GetFaceWindingOrder() == InConfig.FaceWindingOrder)
		{
			return InReader;
		}

		SaveDNAToBuffer(InReader.Get(), EDNADataLayer::All, OutBuffer);

		return LoadDNAFromBuffer(&OutBuffer, InConfig);
	}

	/**
	 * Loads the archetype's skeleton, or warns and returns null for unset/unloadable meshes or missing skeletons.
	 * Warnings identify the face/body InLabel and owning InConfigName.
	 */
	static USkeleton* GetArchetypeSkeleton(const TSoftObjectPtr<USkeletalMesh>& InArchetype, const TCHAR* InLabel, const FString& InConfigName)
	{
		// Load the archetype mesh to read its skeleton.
		USkeletalMesh* ArchetypeMesh = InArchetype.LoadSynchronous();
		USkeleton* Skeleton = ArchetypeMesh ? ArchetypeMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton() : nullptr;
		if (!Skeleton)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Warning,
				"Identity config '%ls': cannot derive the %ls archetype skeleton - the %ls archetype mesh %ls",
				*InConfigName, InLabel, InLabel, ArchetypeMesh ? TEXT("has no skeleton assigned") : TEXT("is unset or failed to load"));
			return nullptr;
		}

		return Skeleton;
	}
}

TArray<FName> UMetaHumanSkeletalMeshEditToolConfig::GetBodyMeshSetNames() const
{
	TArray<FName> Names;
	Names.Reserve(BodyMeshSet.Num());
	for (const FMetaHumanIdentityBodyMesh& Body : BodyMeshSet)
	{
		Names.Add(Body.Name);
	}
	return Names;
}

EMetaHumanCharacterOrientation UMetaHumanSkeletalMeshEditToolConfig::GetCharacterOrientation() const
{
	return HeadOrientation == EMetaHumanIdentityHeadOrientation::Z_UP
		? EMetaHumanCharacterOrientation::Z_UP
		: EMetaHumanCharacterOrientation::Y_UP;
}

const FMetaHumanIdentityBodyMesh* UMetaHumanSkeletalMeshEditToolConfig::FindBodyMesh(FName InName) const
{
	return Algo::FindBy(BodyMeshSet, InName, &FMetaHumanIdentityBodyMesh::Name);
}

const FMetaHumanIdentityBodyMesh* UMetaHumanSkeletalMeshEditToolConfig::FindDefaultBodyMesh() const
{
	return FindBodyMesh(DefaultBodyMesh);
}

USkeletalMesh* UMetaHumanSkeletalMeshEditToolConfig::LoadDefaultBodyCombinedMesh() const
{
	if (const FMetaHumanIdentityBodyMesh* DefaultBody = FindDefaultBodyMesh())
	{
		return DefaultBody->CombinedMesh.LoadSynchronous();
	}

	return nullptr;
}

TSharedPtr<IDNAReader> UMetaHumanSkeletalMeshEditToolConfig::LoadCombinedBodyDnaReader() const
{
	return UE::MetaHuman::Private::LoadDnaReader(CombinedBodyDna);
}

USkeleton* UMetaHumanSkeletalMeshEditToolConfig::GetFaceArchetypeSkeleton() const
{
	return UE::MetaHuman::Private::GetArchetypeSkeleton(FaceArchetypeMesh, TEXT("face"), GetName());
}

USkeleton* UMetaHumanSkeletalMeshEditToolConfig::GetBodyArchetypeSkeleton() const
{
	return UE::MetaHuman::Private::GetArchetypeSkeleton(BodyArchetypeMesh, TEXT("body"), GetName());
}

FString UMetaHumanSkeletalMeshEditToolConfig::ResolveDirectory(const FDirectoryPath& InDirectory) const
{
	FString ContentPath;
	if (!FPackageName::IsValidTextForLongPackageName(InDirectory.Path)
		|| !FPackageName::TryConvertLongPackageNameToFilename(InDirectory.Path, ContentPath))
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error,
			"Identity config '%ls': expected a full mounted content path, got '%ls'", *GetName(), *InDirectory.Path);
		return FString();
	}

	return ContentPath;
}

void UMetaHumanSkeletalMeshEditToolConfig::BeginDestroy()
{
	UnmountFaceIdentityModel();

	Super::BeginDestroy();
}

FString UMetaHumanSkeletalMeshEditToolConfig::MountFaceIdentityModel() const
{
	UnmountFaceIdentityModel();

	if (!FaceIdentityModel)
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error, "Identity config '%ls': FaceIdentityModel is unset", *GetName());
		return FString();
	}

	// The asset's own file system location: unique per asset, so configs sharing one asset share one directory.
	// Nothing needs to exist there on disk.
	FString MountDir;
	if (!FPackageName::TryConvertLongPackageNameToFilename(FaceIdentityModel->GetPackage()->GetName(), MountDir))
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error,
			"Identity config '%ls': face model '%ls' is not in a mounted content path", *GetName(), *FaceIdentityModel->GetPathName());
		return FString();
	}

	const TSharedRef<IMetaHumanResourceArchive> Archive = FaceIdentityModel->CreateArchive();
	const int32 NumFiles = Archive->GetFileNames().Num();
	if (NumFiles == 0)
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error,
			"Identity config '%ls': face model '%ls' holds no files; ingest its source directory", *GetName(), *FaceIdentityModel->GetPathName());
		return FString();
	}

	if (!IMetaHumanCoreTechLib::Get().MountResourceArchive(MountDir, Archive))
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error,
			"Identity config '%ls': failed to mount face model '%ls' at '%ls'", *GetName(), *FaceIdentityModel->GetPathName(), *MountDir);
		return FString();
	}

	UE_LOGF(LogMetaHumanTechEditTools, Log,
		"Identity config '%ls': mounted face model '%ls' (%i files) at '%ls'",
		*GetName(), *FaceIdentityModel->GetPathName(), NumFiles, *MountDir);

	MountedFaceModelArchive = Archive;
	MountedFaceModelDir = MountDir;
	return MountDir;
}

void UMetaHumanSkeletalMeshEditToolConfig::UnmountFaceIdentityModel() const
{
	if (MountedFaceModelArchive.IsValid() && IMetaHumanCoreTechLib::IsAvailable()
		&& !IMetaHumanCoreTechLib::Get().UnmountResourceArchive(MountedFaceModelDir, MountedFaceModelArchive.ToSharedRef()))
	{
		UE_LOGF(LogMetaHumanTechEditTools, Warning,
			"Identity config '%ls': face model mount at '%ls' was already removed", *GetName(), *MountedFaceModelDir);
	}

	MountedFaceModelArchive.Reset();
	MountedFaceModelDir.Reset();
}

TSharedPtr<UMetaHumanSkeletalMeshEditTool::FIdentityModels> UMetaHumanSkeletalMeshEditToolConfig::GetOrBuildIdentityModels() const
{
	// Shares cached models while the asset is loaded; later calls retry failed builds.
	if (!CachedIdentityModels.IsValid() || !CachedIdentityModels->Face.IsValid())
	{
		BuildIdentityModels();
	}

	return CachedIdentityModels;
}

void UMetaHumanSkeletalMeshEditToolConfig::BuildIdentityModels() const
{
	using namespace UE::MetaHuman::Private;

	// Start null; only publish fully-built models on success so a partial failure leaves the cache invalid.
	CachedIdentityModels.Reset();

	// Checked before anything is loaded: solver init costs seconds.
	TArray<FText> PartLayoutErrors;
	ValidateHeadFitPartMeshIndices(PartLayoutErrors);
	if (!PartLayoutErrors.IsEmpty())
	{
		for (const FText& PartLayoutError : PartLayoutErrors)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error,
				"Identity config '%ls': %ls", *GetName(), *PartLayoutError.ToString());
		}
		return;
	}

	// Loads DNA assets and reports config errors instead of using CreateIdentityModels' file paths and checks.
	const TSharedPtr<IDNAReader> FaceArchetypeReader = LoadDnaReader(FaceArchetypeDna);
	const TSharedPtr<IDNAReader> CombinedBodyReader = LoadDnaReader(CombinedBodyDna);
	if (!FaceArchetypeReader.IsValid() || !CombinedBodyReader.IsValid())
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error,
			"Identity config '%ls': failed to build identity - a required DNA is unset or failed to load "
			"(FaceArchetypeDna: %ls, CombinedBodyDna: %ls)",
			*GetName(),
			FaceArchetypeReader.IsValid() ? TEXT("loaded") : TEXT("null"),
			CombinedBodyReader.IsValid() ? TEXT("loaded") : TEXT("null"));
		return;
	}

	const FString FaceModelPath = MountFaceIdentityModel();
	if (FaceModelPath.IsEmpty())
	{
		return;
	}

	const EMetaHumanCharacterOrientation Orientation = GetCharacterOrientation();

	// Solver-space copies of both readers, separate from the UE-space ones published on FIdentityModels.
	// The buffers are declared here so they outlive the readers; Init consumes them synchronously.
	TArray<uint8> FaceSolverDnaBuffer;
	TArray<uint8> CombinedSolverDnaBuffer;
	const FDNAConfig SolverDnaConfig = GetSolverDnaConfig(Orientation);
	const TSharedPtr<IDNAReader> FaceSolverReader = ConvertDnaReaderForSolver(FaceArchetypeReader, SolverDnaConfig, FaceSolverDnaBuffer);
	const TSharedPtr<IDNAReader> CombinedSolverReader = ConvertDnaReaderForSolver(CombinedBodyReader, SolverDnaConfig, CombinedSolverDnaBuffer);
	if (!FaceSolverReader.IsValid() || !CombinedSolverReader.IsValid())
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error,
			"Identity config '%ls': failed to build identity - could not convert the archetype DNA into the "
			"solver's coordinate system",
			*GetName());
		return;
	}

	const TSharedPtr<FMetaHumanCharacterIdentity> Face = MakeShared<FMetaHumanCharacterIdentity>();
	if (!Face->Init(FaceModelPath, CombinedSolverReader->Unwrap(), FaceSolverReader->Unwrap(), Orientation))
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error,
			"Identity config '%ls': failed to build identity - the face solver failed to initialize "
			"(face model mounted at '%ls')",
			*GetName(), *FaceModelPath);
		return;
	}

	// Fixed bodies need no solver/model directories; a null FIdentityModels::Body skips body solver restoration and updates.
	TSharedPtr<FMetaHumanCharacterBodyIdentity> Body;

	// Load BodyArchetypeDna only in parametric mode; EditConditionHides does not clear saved values.
	TSharedPtr<IDNAReader> BodyArchetypeReader;
	if (BodyMode == EMetaHumanIdentityBodyMode::ParametricModel)
	{
		const FString BodyModelPath = ResolveDirectory(BodyIdentityModelDir);
		const FString LegacyBodiesPath = ResolveDirectory(LegacyBodiesDir);

		Body = MakeShared<FMetaHumanCharacterBodyIdentity>();
		if (!Body->Init(BodyModelPath, LegacyBodiesPath, Face))
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error,
				"Identity config '%ls': failed to build identity - the body solver failed to initialize "
				"(body model dir '%ls', legacy bodies dir '%ls')",
				*GetName(), *BodyModelPath, *LegacyBodiesPath);
			return;
		}

		// Check the soft pointer to distinguish absent DNA from a failed load, which must report an error.
		
		if (!BodyArchetypeDna.IsNull())
		{
			BodyArchetypeReader = LoadDnaReader(BodyArchetypeDna);
			if (!BodyArchetypeReader)
			{
				UE_LOGF(LogMetaHumanTechEditTools, Error,
					"Identity config '%ls': failed to build identity - body archetype DNA '%ls' is authored but could "
					"not be loaded",
					*GetName(), *BodyArchetypeDna.ToString());
				return;
			}
		}
	}

	// Publish complete models with their archetype readers so later calls do not reload the assets.
	CachedIdentityModels = MakeShared<UMetaHumanSkeletalMeshEditTool::FIdentityModels>();
	CachedIdentityModels->Face = Face;
	CachedIdentityModels->Body = Body;
	CachedIdentityModels->FaceArchetypeDna = FaceArchetypeReader;
	CachedIdentityModels->BodyArchetypeDna = BodyArchetypeReader;
	CachedIdentityModels->CombinedArchetypeDna = CombinedBodyReader;
	CachedIdentityModels->HeadFitPartMeshIndices = ResolveHeadFitPartMeshIndices(*Face);
}

TMap<FName, int32> UMetaHumanSkeletalMeshEditToolConfig::ResolveHeadFitPartMeshIndices(const FMetaHumanCharacterIdentity& InFace) const
{
	using namespace UE::MetaHuman::Private;

	// Copied as declared; there is no fallback layout.
	TMap<FName, int32> Resolved = HeadFitPartMeshIndices;

	// The archetype-dependent half of validation; the rest ran before the solver was built. The resolved
	// mesh name is logged with each part, since an index naming "saliva" reads very differently to "eyes".
	const int32 NumMeshes = InFace.GetNumMeshes();
	for (auto It = Resolved.CreateIterator(); It; ++It)
	{
		if (It.Value() < 0 || It.Value() >= NumMeshes)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error,
				"Identity config '%ls': head part '%ls' is mapped to DNA mesh index %i, which this archetype "
				"does not have (%i meshes); the part will be skipped",
				*GetName(), *It.Key().ToString(), It.Value(), NumMeshes);
			It.RemoveCurrent();
			continue;
		}

		// A mesh with no vertices cannot be fit against.
		const int32 NumVertices = InFace.GetNumLOD0MeshVertices(It.Value());
		if (NumVertices <= 0)
		{
			UE_LOGF(LogMetaHumanTechEditTools, Error,
				"Identity config '%ls': head part '%ls' is mapped to DNA mesh %i ('%ls'), which reports %i "
				"vertices; the part will be skipped",
				*GetName(), *It.Key().ToString(), It.Value(), *InFace.GetMeshName(It.Value()), NumVertices);
			It.RemoveCurrent();
			continue;
		}

		UE_LOGF(LogMetaHumanTechEditTools, Verbose,
			"Identity config '%ls': head part '%ls' -> DNA mesh %i ('%ls', %i vertices)",
			*GetName(), *It.Key().ToString(), It.Value(), *InFace.GetMeshName(It.Value()), NumVertices);
	}

	return Resolved;
}

void UMetaHumanSkeletalMeshEditToolConfig::ValidateHeadFitPartMeshIndices(TArray<FText>& OutErrors) const
{
	using namespace UE::MetaHuman::Private;

	if (HeadFitPartMeshIndices.IsEmpty())
	{
		// Reported on its own, ahead of the missing-head error below, which would describe only the symptom.
		OutErrors.Add(NSLOCTEXT("MetaHumanSkeletalMeshEditToolConfig", "HeadFitPartsEmpty",
			"HeadFitPartMeshIndices is empty. Every character must declare which DNA mesh holds each of its head parts; nothing infers the layout."));
		return;
	}

	if (!HeadFitPartMeshIndices.Contains(HeadFitPartNames::Head))
	{
		OutErrors.Add(FText::Format(
			NSLOCTEXT("MetaHumanSkeletalMeshEditToolConfig", "HeadFitPartsNoHead",
				"HeadFitPartMeshIndices declares no '{0}' entry. Nothing can be conformed without one; check for a misspelled part name."),
			FText::FromName(HeadFitPartNames::Head)));
	}

	TMap<int32, FName> PartsByMeshIndex;
	for (const TPair<FName, int32>& Part : HeadFitPartMeshIndices)
	{
		if (Part.Value < 0)
		{
			OutErrors.Add(FText::Format(
				NSLOCTEXT("MetaHumanSkeletalMeshEditToolConfig", "HeadFitPartsNegativeIndex",
					"Head part '{0}' is mapped to DNA mesh index {1}. Indices must be zero or greater."),
				FText::FromName(Part.Key), Part.Value));
			continue;
		}

		if (const FName* Existing = PartsByMeshIndex.Find(Part.Value))
		{
			OutErrors.Add(FText::Format(
				NSLOCTEXT("MetaHumanSkeletalMeshEditToolConfig", "HeadFitPartsDuplicateIndex",
					"Head parts '{0}' and '{1}' are both mapped to DNA mesh index {2}. Each part needs its own mesh."),
				FText::FromName(*Existing), FText::FromName(Part.Key), Part.Value));
			continue;
		}

		PartsByMeshIndex.Add(Part.Value, Part.Key);
	}
}

#if WITH_EDITOR
EDataValidationResult UMetaHumanSkeletalMeshEditToolConfig::IsDataValid(FDataValidationContext& Context) const
{
	EDataValidationResult Result = Super::IsDataValid(Context);

	if (!FaceIdentityModel)
	{
		Context.AddError(NSLOCTEXT("MetaHumanSkeletalMeshEditToolConfig", "FaceIdentityModelUnset",
			"FaceIdentityModel is unset. The face identity solver cannot be built without it."));
		Result = EDataValidationResult::Invalid;
	}

	TArray<FText> PartErrors;
	ValidateHeadFitPartMeshIndices(PartErrors);
	for (const FText& PartError : PartErrors)
	{
		Context.AddError(PartError);
		Result = EDataValidationResult::Invalid;
	}

	return Result;
}
#endif