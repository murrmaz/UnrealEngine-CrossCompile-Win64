// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MetaHumanGeometryExportTool.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "DNA.h"
#include "DNAAssetUserData.h"
#include "Engine/AssetUserData.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkeletalMeshSocket.h"
#include "Engine/SkinnedAsset.h"
#include "IAssetTools.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Misc/PackageName.h"
#include "SkeletalMeshEngineData.h"
#include "SkinnedAssetCompiler.h"
#include "SkelMeshDNAUtils.h"
#include "MetaHumanSkeletalMeshEditTool.h"
#include "MetaHumanSkeletalMeshUtils.h"
#include "MetaHumanSkeletalMeshEditToolConfig.h"
#include "Tools/MaterialEditing/CharacterMaterialEditConfig.h"
#include "DNAUtils.h"
#include "InterchangeDnaModule.h"
#include "UObject/StrongObjectPtr.h"
#include "MetaHumanTechEditToolsLog.h"
#include "UObject/Package.h"
#include "UObject/UObjectHash.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MetaHumanGeometryExportTool)

#define LOCTEXT_NAMESPACE "MetaHumanTechGeometryExport"

namespace
{
	USkeletalMesh* DuplicateMesh(const USkeletalMesh* InSource, const FString& InPackagePath)
	{
		if (!IsValid(InSource))
		{
			return nullptr;
		}

		FString PackageName;
		FString AssetName;
		IAssetTools::Get().CreateUniqueAssetName(InPackagePath, TEXT(""), PackageName, AssetName);

		if (UPackage* LoadedPackage = FindPackage(nullptr, *PackageName);
			LoadedPackage && FindObject<UObject>(LoadedPackage, *AssetName))
		{
			UE_LOGF(LogMetaHumanTechEditTools, Warning,
				"Geometry export: '%ls' is already occupied by a loaded object; cannot duplicate into it",
				*PackageName);
			return nullptr;
		}

		// Prepare the copy outside /Game so failed duplication does not leave an empty content package.
		const FName StagedName = MakeUniqueObjectName(GetTransientPackage(), InSource->GetClass(), TEXT("GeometryExport"));
		USkeletalMesh* Result = DuplicateObject(InSource, GetTransientPackage(), StagedName);
		if (IsValid(Result))
		{
			Result->ClearFlags(RF_Public | RF_Standalone);
			Result->SetFlags(RF_Transient);
			// Interactive edits update LOD models without updating import descriptions. Finalizing an
			// exported mesh can rebuild from those descriptions, so sync only the new asset.
			FMetaHumanSkeletalMeshUtils::UpdateMeshDescriptionFromLODModel(Result);
			UDNA* ExportDNA = USkelMeshDNAUtils::GetMeshDNAAsset(Result);
			if (ExportDNA)
			{
				UDNAAssetUserData* DNAUserData = Result->GetAssetUserData<UDNAAssetUserData>();
				check(DNAUserData);
				if (!DNAUserData->IsIn(Result))
				{
					// The copied mesh may still reference user data owned by the source. Replace that
					// reference before assigning the export's DNA to it.
					UDNAAssetUserData* OwnedUserData = DuplicateObject(DNAUserData, Result,
						MakeUniqueObjectName(Result, DNAUserData->GetClass(), DNAUserData->GetFName()));
					if (!IsValid(OwnedUserData))
					{
						UE_LOGF(LogMetaHumanTechEditTools, Error,
							"Geometry export: could not duplicate DNA user data for '%ls'", *PackageName);
						return nullptr;
					}
					Result->AddAssetUserData(OwnedUserData);
					DNAUserData = OwnedUserData;
				}
				// Mesh duplication copies the user data but can retain its reference to the source DNA.
				// Keep the exported asset self-contained and never mutate the source's DNA.
				if (!ExportDNA->IsIn(Result))
				{
					UDNA* OwnedDNA = DuplicateObject(ExportDNA, Result);
					if (!IsValid(OwnedDNA))
					{
						UE_LOGF(LogMetaHumanTechEditTools, Error,
							"Geometry export: could not duplicate DNA for '%ls'", *PackageName);
						return nullptr;
					}
					DNAUserData->DNAAsset = OwnedDNA;
					ExportDNA = OwnedDNA;
				}
				const FDNAConfig LegacyConfig = FDNAConfig::Legacy();
				if (ExportDNA->DNAConfig.CoordinateSystem == LegacyConfig.CoordinateSystem
					&& ExportDNA->DNAConfig.RotationSign == LegacyConfig.RotationSign
					&& ExportDNA->DNAConfig.RotationSequence == LegacyConfig.RotationSequence
					&& ExportDNA->DNAConfig.FaceWindingOrder == LegacyConfig.FaceWindingOrder)
				{
					ExportDNA->RestoreLegacyUEMHCCompatibility();
				}
			}
			UPackage* Package = FindPackage(nullptr, *PackageName);
			if (Package && FindObject<UObject>(Package, *AssetName))
			{
				UE_LOGF(LogMetaHumanTechEditTools, Error,
					"Geometry export: '%ls' became occupied before the prepared mesh could be moved", *PackageName);
				return nullptr;
			}
			if (!Package)
			{
				Package = CreatePackage(*PackageName);
			}
			if (!Package || !Result->Rename(*AssetName, Package,
				REN_DontCreateRedirectors | REN_DoNotDirty | REN_NonTransactional))
			{
				UE_LOGF(LogMetaHumanTechEditTools, Error,
					"Geometry export: could not move prepared mesh into '%ls'", *PackageName);
				return nullptr;
			}
			// Preserve transient flags on preview-only inner objects. Only referenced asset data
			// owned by the new mesh needs its preview transient flag cleared for saving.
			const auto MakeOwnedObjectPersistent = [Result](UObject* Object)
			{
				if (IsValid(Object) && Object->IsIn(Result))
				{
					Object->ClearFlags(RF_Transient);
				}
			};
			MakeOwnedObjectPersistent(ExportDNA);
			for (USkeletalMeshSocket* Socket : Result->GetPartial<FSkeletalMeshEngineData>().GetMeshOnlySocketList())
			{
				MakeOwnedObjectPersistent(Socket);
			}
			if (const TArray<UAssetUserData*>* AssetUserData = Result->GetAssetUserDataArray())
			{
				for (UAssetUserData* UserData : *AssetUserData)
				{
					MakeOwnedObjectPersistent(UserData);
				}
			}
			for (const FSkeletalMaterial& MaterialSlot : Result->GetMaterials())
			{
				if (!Cast<UMaterialInstanceDynamic>(MaterialSlot.MaterialInterface))
				{
					MakeOwnedObjectPersistent(MaterialSlot.MaterialInterface);
				}
			}
			Result->ClearFlags(RF_Transient);
			Result->SetFlags(RF_Public | RF_Transactional | RF_Standalone);
			FAssetRegistryModule::AssetCreated(Result);
			Result->MarkPackageDirty();
		}
		return Result;
	}
}

bool UMetaHumanGeometryExportTool::ValidateDestination(const FMetaHumanGeometryExportParams& InParams, FText& OutReason)
{
	if (!InParams.bHead && !InParams.bBody)
	{
		OutReason = LOCTEXT("NoSelection", "Select Head Skeletal Mesh, Body Skeletal Mesh, or both.");
		return false;
	}
	if (InParams.BaseName.IsEmpty())
	{
		OutReason = LOCTEXT("EmptyBaseName", "Enter an asset base name.");
		return false;
	}
	if (!FPackageName::IsValidLongPackageName(InParams.ProjectPath))
	{
		OutReason = LOCTEXT("InvalidProjectPath", "Enter a valid content path.");
		return false;
	}
	if (InParams.bHead && !FPackageName::IsValidLongPackageName(InParams.ProjectPath / (InParams.BaseName + TEXT("_Head"))))
	{
		OutReason = LOCTEXT("InvalidHeadDestination", "The head skeletal mesh asset name is invalid.");
		return false;
	}
	if (InParams.bBody && !FPackageName::IsValidLongPackageName(InParams.ProjectPath / (InParams.BaseName + TEXT("_Body"))))
	{
		OutReason = LOCTEXT("InvalidBodyDestination", "The body skeletal mesh asset name is invalid.");
		return false;
	}
	OutReason = FText::GetEmpty();
	return true;
}

void UMetaHumanGeometryExportTool::Initialize(const FInitParams& InParams)
{
	ToolName = InParams.ToolName;
	CachedInput = InParams.Input;
}

void UMetaHumanGeometryExportTool::SetSkelMeshState(const FMetaHumanSkelMeshToolEditState& InState)
{
	CachedInput.IdentityState = InState;
	GeneratedHead = nullptr;
	GeneratedBody = nullptr;
}

void UMetaHumanGeometryExportTool::SetMaterialState(FName InToolName, const FInstancedPropertyBag& InState)
{
	for (FMetaHumanGeometryExportMaterialState& MaterialState : CachedInput.MaterialStates)
	{
		if (MaterialState.ToolName == InToolName)
		{
			MaterialState.State = InState;
			return;
		}
	}
}

void UMetaHumanGeometryExportTool::SetMaterialOverrideState(const FCharacterMaterialOverrideState& InState)
{
	CachedInput.MaterialOverrideState = InState;
}

TArray<FString> UMetaHumanGeometryExportTool::GetAppearanceNames() const
{
	TArray<FString> Names;
	if (const UCharacterMaterialEditConfigSet* ConfigSet = CachedInput.MaterialEditConfigSet)
	{
		for (const TPair<FName, TObjectPtr<UCharacterMaterialAppearance>>& Pair : ConfigSet->Appearances)
		{
			if (IsValid(Pair.Value))
			{
				Names.Add(Pair.Key.ToString());
			}
		}
	}
	return Names;
}

FName UMetaHumanGeometryExportTool::GetDefaultAppearance() const
{
	const UCharacterMaterialEditConfigSet* ConfigSet = CachedInput.MaterialEditConfigSet;
	return IsValid(ConfigSet) ? ConfigSet->DefaultAppearance : NAME_None;
}

FString UMetaHumanGeometryExportTool::GetExportBaseName() const
{
	return !CachedInput.CharacterName.IsEmpty() ? CachedInput.CharacterName : TEXT("MetaHuman");
}

bool UMetaHumanGeometryExportTool::GenerateGeometry(
	const FMetaHumanGeometryExportInput& InInput, bool bRequireFaceDNA,
	FMetaHumanSkelMeshToolMeshTargets& OutTargets)
{
	GeneratedHead = nullptr;
	GeneratedBody = nullptr;
	OutTargets = {};
	if (!IsValid(InInput.MeshConfig) ||
		InInput.MeshConfig->BodyMode != EMetaHumanIdentityBodyMode::FixedMeshSet)
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error,
			"Mesh generation for '%ls': identity config '%ls' is missing or does not support FixedMeshSet",
			*InInput.CharacterName, *GetNameSafe(InInput.MeshConfig.Get()));
		return false;
	}

	const TStrongObjectPtr<UMetaHumanSkeletalMeshEditTool> MeshSolver(NewObject<UMetaHumanSkeletalMeshEditTool>());
	const UMetaHumanSkeletalMeshEditTool::FInitParams InitParams
	{
		.Config = InInput.MeshConfig.Get(),
		.InitialState = InInput.IdentityState,
		.OuterForGeneratedAssets = GetTransientPackage(),
	};
	if (!MeshSolver->Initialize(InitParams))
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error,
			"Mesh generation for '%ls': failed to initialize the edit tool from identity config '%ls'",
			*InInput.CharacterName, *InInput.MeshConfig->GetName());
		MeshSolver->Shutdown();
		return false;
	}
	const auto FailGeneration = [&]()
	{
		MeshSolver->Shutdown();
		OutTargets = {};
		GeneratedHead = nullptr;
		GeneratedBody = nullptr;
		return false;
	};
	OutTargets = MeshSolver->RebuildTargetsAndAttach();
	GeneratedHead = OutTargets.FaceMesh;
	GeneratedBody = OutTargets.BodyMesh;
	if (!IsValid(GeneratedHead) || !IsValid(GeneratedBody))
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error,
			"Mesh generation for '%ls': failed to solve meshes from identity config '%ls' (head: %ls, body: %ls)",
			*InInput.CharacterName, *InInput.MeshConfig->GetName(),
			IsValid(GeneratedHead) ? TEXT("generated") : TEXT("missing"),
			IsValid(GeneratedBody) ? TEXT("generated") : TEXT("missing"));
		return FailGeneration();
	}

	// A body-only export does not consume the solved head or its DNA.
	if (!bRequireFaceDNA)
	{
		MeshSolver->Shutdown();
		return true;
	}

	// The saved face DNA is authoritative for rigged characters. Otherwise serialize the committed
	// parametric state over the archetype DNA attached to the newly solved mesh.
	TSharedPtr<IDNAReader> SolvedDna;
	if (InInput.IdentityState.bHasFaceDNA)
	{
		TArray<uint8> FaceDNABuffer = InInput.IdentityState.FaceDNABuffer;
		SolvedDna = ReadDNAFromBuffer(&FaceDNABuffer);
	}
	else if (const TSharedPtr<IDNAReader> ArchetypeDna = USkelMeshDNAUtils::GetDNAReader(GeneratedHead))
	{
		SolvedDna = MeshSolver->GetFaceDNAFromState(ArchetypeDna);

		// The solved head carries the fixed body's neck weights, but the state DNA has the archetype's; match the DNA to the mesh.
		// The config decides the body mode, as in the solver's initialization; the saved state's flag may not be normalized yet.
		if (SolvedDna && InInput.MeshConfig->BodyMode == EMetaHumanIdentityBodyMode::FixedMeshSet)
		{
			if (const TSharedPtr<IDNAReader> WeightedDna = MeshSolver->MakeFixedBodyFaceDna(SolvedDna.ToSharedRef()))
			{
				SolvedDna = WeightedDna;
			}
			else
			{
				UE_LOGF(LogMetaHumanTechEditTools, Warning,
					"Mesh generation for '%ls': could not apply the fixed body's neck skin weights to the face DNA; it keeps the archetype weights",
					*InInput.CharacterName);
			}
		}
	}
	if (!SolvedDna)
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error,
			"Mesh generation for '%ls': could not build solved face DNA from identity config '%ls'",
			*InInput.CharacterName, *InInput.MeshConfig->GetName());
		return FailGeneration();
	}
	// Attachment has a void return type and may leave the previous DNA in place on failure.
	const UDNAAssetUserData* PreviousDNAUserData = GeneratedHead->GetAssetUserData<UDNAAssetUserData>();
	FInterchangeDnaModule::GetModule().CreateAndAttachDNAToSkeletalMesh(GeneratedHead, SolvedDna);
	const UDNAAssetUserData* SolvedDNAUserData = GeneratedHead->GetAssetUserData<UDNAAssetUserData>();
	if (!IsValid(SolvedDNAUserData) || SolvedDNAUserData == PreviousDNAUserData
		|| !IsValid(SolvedDNAUserData->DNAAsset) || !SolvedDNAUserData->DNAAsset->GetDNAReader())
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error,
			"Mesh generation for '%ls': could not attach solved face DNA from identity config '%ls'",
			*InInput.CharacterName, *InInput.MeshConfig->GetName());
		return FailGeneration();
	}
	MeshSolver->Shutdown();
	return true;
}

bool UMetaHumanGeometryExportTool::GenerateSolvedMeshes(
	const FMetaHumanGeometryExportInput& InInput, FName InAppearance,
	FMetaHumanSkelMeshToolMeshTargets& OutTargets, bool& bOutMaterialsSucceeded)
{
	bOutMaterialsSucceeded = false;
	SolvedMeshSlotsWithoutDirectWrites.Reset();
	if (!GenerateGeometry(InInput, true, OutTargets))
	{
		return false;
	}
	bOutMaterialsSucceeded = ApplySolvedMeshMaterials(InInput, OutTargets, InAppearance, &SolvedMeshSlotsWithoutDirectWrites);
	return true;
}

TArray<FCharacterMaterialMeshSlot> UMetaHumanGeometryExportTool::GetSolvedMeshSlotsWithoutDirectWrites() const
{
	return SolvedMeshSlotsWithoutDirectWrites;
}

FMetaHumanGeometryExportResult UMetaHumanGeometryExportTool::Export(const FMetaHumanGeometryExportParams& InParams)
{
	FMetaHumanGeometryExportResult Result;
	FText Reason;
	if (!ValidateDestination(InParams, Reason))
	{
		UE_LOGF(LogMetaHumanTechEditTools, Error, "Geometry export: invalid destination: %ls",
			*Reason.ToString());
		Result.bHeadFailed = InParams.bHead;
		Result.bBodyFailed = InParams.bBody;
		return Result;
	}
	const FMetaHumanGeometryExportInput& Input = CachedInput;
	FMetaHumanSkelMeshToolMeshTargets Targets;
	if (!GenerateGeometry(Input, InParams.bHead, Targets))
	{
		Result.bHeadFailed = InParams.bHead;
		Result.bBodyFailed = InParams.bBody;
		return Result;
	}

	USkeletalMesh* Head = InParams.bHead
		? DuplicateMesh(Targets.FaceMesh, InParams.ProjectPath / (InParams.BaseName + TEXT("_Head"))) : nullptr;
	USkeletalMesh* Body = InParams.bBody
		? DuplicateMesh(Targets.BodyMesh, InParams.ProjectPath / (InParams.BaseName + TEXT("_Body"))) : nullptr;

	// Export only needs the solved source meshes until duplication finishes.
	GeneratedHead = nullptr;
	GeneratedBody = nullptr;

	Result.bHeadFailed = InParams.bHead && !IsValid(Head);
	Result.bBodyFailed = InParams.bBody && !IsValid(Body);
	if (!Head && !Body)
	{
		return Result;
	}

	FMetaHumanSkelMeshToolMeshTargets ExportTargets;
	ExportTargets.FaceMesh = Head;
	ExportTargets.BodyMesh = Body;
	Result.bMaterialsFailed = !ApplySolvedMeshMaterials(Input, ExportTargets, InParams.Appearance);

	TArray<USkinnedAsset*> ToCompile;
	for (USkeletalMesh* Mesh : { Head, Body })
	{
		if (!Mesh)
		{
			continue;
		}
		for (FSkeletalMaterial& MaterialSlot : Mesh->GetMaterials())
		{
			if (Cast<UMaterialInstanceDynamic>(MaterialSlot.MaterialInterface))
			{
				MaterialSlot.MaterialInterface = UMaterial::GetDefaultMaterial(MD_Surface);
				Result.bMaterialsFailed = true;
			}
		}
		// Mesh-owned preview MIDs may remain after slot replacement. Keep all of them transient.
		ForEachObjectWithOuter(Mesh, [](UObject* InnerObject)
		{
			if (UMaterialInstanceDynamic* DynamicMaterial = Cast<UMaterialInstanceDynamic>(InnerObject))
			{
				DynamicMaterial->SetFlags(RF_Transient);
			}
		}, EGetObjectsFlags::IncludeNestedObjects);
		Mesh->PostEditChange();
		Mesh->MarkPackageDirty();
		Result.Assets.Add(Mesh);
		ToCompile.Add(Mesh);
	}
	FSkinnedAssetCompilingManager::Get().FinishCompilation(ToCompile);
	return Result;
}

#undef LOCTEXT_NAMESPACE
