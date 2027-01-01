// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SkeletalMeshBuildData.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Animation/MorphTarget.h"
#include "Animation/Skeleton.h"
#include "BoneWeights.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkinnedAssetCommon.h"
#include "MeshDescription.h"
#include "Misc/AutomationTest.h"
#include "Misc/SecureHash.h"
#include "ReferenceSkeleton.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshVertexBuffer.h"
#include "Rendering/SkinWeightVertexBuffer.h"
#include "ScopedTransaction.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshEngineData.h"
#include "SkeletalMeshLegacyCustomVersions.h"
#include "SkinnedAssetCompiler.h"
#include "StripDataFlags.h"
#include "UObject/Package.h"
#include "UObject/UE5MainStreamObjectVersion.h"

namespace UE::SkeletalMeshBuildData::Tests
{
namespace
{
	constexpr EAutomationTestFlags TestFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;

	const FName AuthoredMorph("Authored");
	const FName HeavyProfile("Heavy");
	const FName LightProfile("Light");

	/** Keeps the edits that a test makes out of the editor's undo history. */
	struct FDiscardedTransaction : FScopedTransaction
	{
		FDiscardedTransaction() : FScopedTransaction(INVTEXT("SkeletalMeshBuildData test")) {}
		~FDiscardedTransaction() { Cancel(); }
	};

	/** Builds a mesh with two LODs of two sections, which all have the morph target and the skin weight profiles above. */
	USkeletalMesh* MakeMesh()
	{
		const FName RootBone("Root");
		USkeleton* Skeleton = NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient);
		{
			FReferenceSkeletonModifier Modifier(Skeleton);
			Modifier.Add(FMeshBoneInfo(RootBone, RootBone.ToString(), INDEX_NONE), FTransform::Identity);
		}
		FReferenceSkeleton RefSkeleton;
		{
			FReferenceSkeletonModifier Modifier(RefSkeleton, Skeleton);
			Modifier.Add(FMeshBoneInfo(RootBone, RootBone.ToString(), INDEX_NONE), FTransform::Identity);
		}

		const FName SlotNames[] = { FName("Slot0"), FName("Slot1") };
		TArray<FSkeletalMaterial> Materials;
		for (const FName SlotName : SlotNames)
		{
			Materials.Emplace(nullptr, SlotName, SlotName);
		}

		USkeletalMesh* Mesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient | RF_Transactional);
		Mesh->PreEditChange(nullptr);
		Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton);
		Mesh->SetRefSkeleton(RefSkeleton);
		Mesh->CalculateInvRefMatrices();
		Mesh->SetMaterials(MoveTemp(Materials));

		for (int32 LODIndex = 0; LODIndex < 2; ++LODIndex)
		{
			FMeshDescription Description;
			FSkeletalMeshAttributes Attributes(Description);
			Attributes.Register();

			const FBoneID BoneID = Attributes.CreateBone();
			Attributes.GetBoneNames().Set(BoneID, RootBone);
			Attributes.GetBoneParentIndices().Set(BoneID, INDEX_NONE);
			Attributes.GetBonePoses().Set(BoneID, FTransform::Identity);

			Attributes.RegisterMorphTargetAttribute(AuthoredMorph, false);
			Attributes.RegisterSkinWeightAttribute(HeavyProfile);
			Attributes.RegisterSkinWeightAttribute(LightProfile);

			for (int32 SectionIndex = 0; SectionIndex < 2; ++SectionIndex)
			{
				const FPolygonGroupID PolygonGroup = Description.CreatePolygonGroup();
				Attributes.GetPolygonGroupMaterialSlotNames().Set(PolygonGroup, SlotNames[SectionIndex]);

				const FVector3f Offset(SectionIndex * 20.0f, 0.0f, 0.0f);
				const FVector3f Corners[] = { FVector3f(0.0f, 0.0f, 0.0f), FVector3f(0.0f, 10.0f, 0.0f), FVector3f(10.0f, 0.0f, 0.0f) };
				TArray<FVertexInstanceID> Instances;
				for (const FVector3f& Corner : Corners)
				{
					const FVertexID Vertex = Description.CreateVertex();
					Attributes.GetVertexPositions()[Vertex] = Corner + Offset;
					Attributes.GetVertexMorphPositionDelta(AuthoredMorph)[Vertex] = FVector3f(0.0f, 0.0f, 5.0f);

					const FVertexInstanceID Instance = Description.CreateVertexInstance(Vertex);
					Attributes.GetVertexInstanceUVs().Set(Instance, 0, FVector2f(Corner.X, Corner.Y) / 10.0f);
					Attributes.GetVertexInstanceNormals()[Instance] = FVector3f(0.0f, 0.0f, 1.0f);
					Attributes.GetVertexInstanceTangents()[Instance] = FVector3f(1.0f, 0.0f, 0.0f);
					Attributes.GetVertexInstanceBinormalSigns()[Instance] = 1.0f;
					Instances.Add(Instance);
				}
				Description.CreateTriangle(PolygonGroup, { Instances[0], Instances[1], Instances[2] });
			}

			const UE::AnimationCore::FBoneWeight RootWeight(0, 1.0f);
			for (const FName Profile : { FName(NAME_None), HeavyProfile, LightProfile })
			{
				FSkinWeightsVertexAttributesRef SkinWeights = Attributes.GetVertexSkinWeights(Profile);
				for (const FVertexID Vertex : Description.Vertices().GetElementIDs())
				{
					SkinWeights.Set(Vertex, TConstArrayView<UE::AnimationCore::FBoneWeight>(&RootWeight, 1));
				}
			}

			FSkeletalMeshLODInfo LODInfo;
			LODInfo.BuildSettings.bRecomputeNormals = false;
			LODInfo.BuildSettings.bRecomputeTangents = false;
			LODInfo.ReductionSettings.NumOfTrianglesPercentage = 1.0f;
			LODInfo.ReductionSettings.NumOfVertPercentage = 1.0f;
			LODInfo.ReductionSettings.MaxDeviationPercentage = 0.0f;
			LODInfo.ReductionSettings.BaseLOD = LODIndex;
			Mesh->AddLODInfo(LODInfo);
			Mesh->GetImportedModel()->LODModels.Add(new FSkeletalMeshLODModel());
			Mesh->CreateMeshDescription(LODIndex, MoveTemp(Description));
			Mesh->CommitMeshDescription(LODIndex);
		}

		Mesh->PostEditChange();
		FSkinnedAssetCompilingManager::Get().FinishCompilation({ Mesh });
		return Mesh;
	}

	/** Returns the mesh, or null after reporting an error if the build didn't give the two LODs of two sections. */
	USkeletalMesh* MakeCheckedMesh(FAutomationTestBase& Test)
	{
		USkeletalMesh* Mesh = MakeMesh();
		const FSkeletalMeshModel* Model = Mesh->GetImportedModel();
		if (!Test.TestNotNull(TEXT("The mesh has an imported model"), Model))
		{
			return nullptr;
		}
		if (!Test.TestEqual(TEXT("Number of LODs"), Model->LODModels.Num(), 2)
			|| !Test.TestEqual(TEXT("Number of sections in LOD 0"), Model->LODModels[0].Sections.Num(), 2)
			|| !Test.TestEqual(TEXT("Number of sections in LOD 1"), Model->LODModels[1].Sections.Num(), 2))
		{
			return nullptr;
		}
		return Mesh;
	}

	TMap<FName, FMorphTargetLODModel> MakeMorphs(TConstArrayView<FName> Names)
	{
		TMap<FName, FMorphTargetLODModel> Morphs;
		for (const FName Name : Names)
		{
			FMorphTargetDelta& Delta = Morphs.Add(Name).Vertices.AddDefaulted_GetRef();
			Delta.PositionDelta = FVector3f(1.0f, 0.0f, 0.0f);
		}
		return Morphs;
	}

	TArray<FName> GetProfileNames(const USkeletalMesh& Mesh)
	{
		TArray<FName> Names;
		for (const FSkinWeightProfileInfo& Profile : Mesh.GetSkinWeightProfiles())
		{
			Names.Add(Profile.Name);
		}
		Names.Sort(FNameLexicalLess());
		return Names;
	}

	bool HasSourceProfile(const USkeletalMesh& Mesh, int32 LODIndex, FName Name)
	{
		const FMeshDescription* Description = Mesh.GetMeshDescription(LODIndex);
		return Description && FSkeletalMeshConstAttributes(*Description).GetSkinWeightProfileNames().Contains(Name);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMorphTargetNamesTest, "System.Engine.SkeletalMeshBuildData.MorphTargetNames", TestFlags)
bool FMorphTargetNamesTest::RunTest(const FString& Parameters)
{
	USkeletalMesh* Mesh = MakeCheckedMesh(*this);
	if (!Mesh)
	{
		return false;
	}
	FSkeletalMeshBuildData& BuildData = Mesh->GetPartial<FSkeletalMeshBuildData>();
	const FName Alpha("Alpha");
	const FName Zeta("Zeta");

	BuildData.SetMorphTargetsForLOD(0, MakeMorphs({ Zeta, Alpha }));
	TestEqual(TEXT("New names come after the existing one, sorted"), TArray<FName>(Mesh->GetMorphTargetNames()), TArray<FName>({ AuthoredMorph, Alpha, Zeta }));
	TestEqual(TEXT("The index of a new name can be looked up"), Mesh->FindMorphTargetIndex(Zeta), 2);
	TestTrue(TEXT("The LOD has the new morph target"), Mesh->GetImportedModel()->LODModels[0].MorphTargets.Contains(Zeta));

	BuildData.SetMorphTargetsForLOD(0, MakeMorphs({ Zeta }));
	TestEqual(TEXT("A name that no LOD has any more is removed"), TArray<FName>(Mesh->GetMorphTargetNames()), TArray<FName>({ AuthoredMorph, Zeta }));

	for (FSkeletalMeshLODModel& Model : Mesh->GetImportedModel()->LODModels)
	{
		Model.MorphTargets.Empty();
	}
	BuildData.RebuildMorphTargetNamesFromLODModels(true);
	TestEqual(TEXT("Unused names stay when asked to"), TArray<FName>(Mesh->GetMorphTargetNames()), TArray<FName>({ AuthoredMorph, Zeta }));
	BuildData.RebuildMorphTargetNamesFromLODModels();
	TestEqual(TEXT("A name that only the source mesh has stays"), TArray<FName>(Mesh->GetMorphTargetNames()), TArray<FName>({ AuthoredMorph }));
	TestEqual(TEXT("The index of a removed name can't be looked up"), Mesh->FindMorphTargetIndex(Zeta), static_cast<int32>(INDEX_NONE));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FBlueprintFunctionsTest, "System.Engine.SkeletalMeshBuildData.BlueprintFunctions", TestFlags)
bool FBlueprintFunctionsTest::RunTest(const FString& Parameters)
{
	USkeletalMesh* Mesh = MakeCheckedMesh(*this);
	if (!Mesh)
	{
		return false;
	}
	FSkeletalMeshBuildData& BuildData = Mesh->GetPartial<FSkeletalMeshBuildData>();
	const FDiscardedTransaction Transaction;
	const FName Renamed("Renamed");

	// The component isn't registered, so only the mesh edits refresh its active morph targets.
	USkeletalMeshComponent* Component = NewObject<USkeletalMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient);
	Component->SetSkeletalMeshAsset(Mesh);
	Component->SetMorphTarget(Renamed, 1.0f);
	TestEqual(TEXT("No morph target is active before the rename"), Component->ActiveMorphTargets.Num(), 0);

	TestTrue(TEXT("RenameMorphTarget succeeds"), BuildData.RenameMorphTarget(AuthoredMorph, Renamed));
	FSkinnedAssetCompilingManager::Get().FinishCompilation({ Mesh });
	TestEqual(TEXT("The morph target has the new name"), TArray<FName>(Mesh->GetMorphTargetNames()), TArray<FName>({ Renamed }));
	TestEqual(TEXT("The renamed morph target is active on the component"), Component->ActiveMorphTargets.Num(), 1);
	TestTrue(TEXT("RemoveMorphTarget succeeds"), BuildData.RemoveMorphTarget(Renamed));
	TestEqual(TEXT("The morph target is removed"), Mesh->GetNumMorphTargets(), 0);
	TestEqual(TEXT("The removed morph target isn't active on the component"), Component->ActiveMorphTargets.Num(), 0);
	TestFalse(TEXT("RemoveMorphTarget fails for a name that is gone"), BuildData.RemoveMorphTarget(Renamed));

	TestTrue(TEXT("RemoveSkinWeightProfile succeeds"), BuildData.RemoveSkinWeightProfile(HeavyProfile, true));
	TestEqual(TEXT("The other profile stays"), GetProfileNames(*Mesh), TArray<FName>({ LightProfile }));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkinWeightProfilesTest, "System.Engine.SkeletalMeshBuildData.SkinWeightProfiles", TestFlags)
bool FSkinWeightProfilesTest::RunTest(const FString& Parameters)
{
	USkeletalMesh* Mesh = MakeCheckedMesh(*this);
	if (!Mesh)
	{
		return false;
	}
	FSkeletalMeshBuildData& BuildData = Mesh->GetPartial<FSkeletalMeshBuildData>();
	const FDiscardedTransaction Transaction;
	const FName Renamed("Renamed");
	const FName Missing("Missing");

	TestFalse(TEXT("Rename refuses an empty name"), BuildData.RenameSkinWeightProfile(HeavyProfile, NAME_None));
	TestFalse(TEXT("Rename refuses a name in use"), BuildData.RenameSkinWeightProfile(HeavyProfile, LightProfile));
	TestFalse(TEXT("Rename refuses a missing profile"), BuildData.RenameSkinWeightProfile(Missing, Renamed));
	TestTrue(TEXT("Rename to the same name succeeds"), BuildData.RenameSkinWeightProfile(HeavyProfile, HeavyProfile));
	TestEqual(TEXT("None of these changed the profiles"), GetProfileNames(*Mesh), TArray<FName>({ HeavyProfile, LightProfile }));

	TestTrue(TEXT("Rename succeeds"), BuildData.RenameSkinWeightProfile(HeavyProfile, Renamed, true));
	TestEqual(TEXT("The mesh lists the new name"), GetProfileNames(*Mesh), TArray<FName>({ LightProfile, Renamed }));
	for (int32 LODIndex = 0; LODIndex < 2; ++LODIndex)
	{
		TestTrue(FString::Printf(TEXT("The source mesh of LOD %d has the new name"), LODIndex), HasSourceProfile(*Mesh, LODIndex, Renamed));
		TestFalse(FString::Printf(TEXT("The source mesh of LOD %d lost the old name"), LODIndex), HasSourceProfile(*Mesh, LODIndex, HeavyProfile));
		const TMap<FName, FImportedSkinWeightProfileData>& Profiles = Mesh->GetImportedModel()->LODModels[LODIndex].SkinWeightProfiles;
		TestTrue(FString::Printf(TEXT("The model of LOD %d has the new name"), LODIndex), Profiles.Contains(Renamed));
		TestFalse(FString::Printf(TEXT("The model of LOD %d lost the old name"), LODIndex), Profiles.Contains(HeavyProfile));
	}

	TestFalse(TEXT("Remove returns false for a missing profile"), BuildData.RemoveSkinWeightProfiles({ Missing }));
	TestTrue(TEXT("Remove succeeds"), BuildData.RemoveSkinWeightProfiles({ Renamed, LightProfile }, true));
	TestEqual(TEXT("No profile is left"), Mesh->GetNumSkinWeightProfiles(), 0);
	TestFalse(TEXT("The source mesh of LOD 1 has no profile"), HasSourceProfile(*Mesh, 1, LightProfile));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRemoveMeshSectionTest, "System.Engine.SkeletalMeshBuildData.RemoveMeshSection", TestFlags)
bool FRemoveMeshSectionTest::RunTest(const FString& Parameters)
{
	USkeletalMesh* Mesh = MakeCheckedMesh(*this);
	if (!Mesh)
	{
		return false;
	}
	FSkeletalMeshBuildData& BuildData = Mesh->GetPartial<FSkeletalMeshBuildData>();
	const FDiscardedTransaction Transaction;

	AddExpectedMessagePlain(TEXT("LOD5 does not exist in the mesh"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
	BuildData.RemoveMeshSection(5, 0);
	AddExpectedMessagePlain(TEXT("Section 7 does not exist in LOD0"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
	BuildData.RemoveMeshSection(0, 7);

	BuildData.RemoveMeshSection(0, 1);
	FSkinnedAssetCompilingManager::Get().FinishCompilation({ Mesh });
	FSkeletalMeshLODModel& Model = Mesh->GetImportedModel()->LODModels[0];
	if (!TestEqual(TEXT("The section is still in the model"), Model.Sections.Num(), 2))
	{
		return false;
	}
	TestTrue(TEXT("The section is disabled"), Model.Sections[1].bDisabled);
	TestTrue(TEXT("The section's user data is disabled"), Model.UserSectionsData.FindChecked(Model.Sections[1].OriginalDataSectionIndex).bDisabled);
	TestFalse(TEXT("The other section is enabled"), Model.Sections[0].bDisabled);

	Model.UserSectionsData.FindChecked(Model.Sections[0].OriginalDataSectionIndex).ClothingData.AssetGuid = FGuid::NewGuid();
	AddExpectedMessagePlain(TEXT("clothing is currently bound to Lod0 Section 0"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
	BuildData.RemoveMeshSection(0, 0);
	TestFalse(TEXT("A section with clothing stays enabled"), Model.Sections[0].bDisabled);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSectionDataTest, "System.Engine.SkeletalMeshBuildData.SectionData", TestFlags)
bool FSectionDataTest::RunTest(const FString& Parameters)
{
	USkeletalMesh* Mesh = MakeCheckedMesh(*this);
	if (!Mesh)
	{
		return false;
	}
	FSkeletalMeshBuildData& BuildData = Mesh->GetPartial<FSkeletalMeshBuildData>();
	TArray<FSkelMeshSection>& Sections0 = Mesh->GetImportedModel()->LODModels[0].Sections;
	TArray<FSkelMeshSection>& Sections1 = Mesh->GetImportedModel()->LODModels[1].Sections;
	FSkeletalMeshLODInfo* LODInfo0 = Mesh->GetLODInfo(0);
	FSkeletalMeshLODInfo* LODInfo1 = Mesh->GetLODInfo(1);
	if (!TestNotNull(TEXT("LOD 0 has settings"), LODInfo0) || !TestNotNull(TEXT("LOD 1 has settings"), LODInfo1))
	{
		return false;
	}

	// Material indices
	LODInfo0->LODMaterialMap = { 9, 0 };
	Sections0[0].MaterialIndex = 0;
	Sections0[1].MaterialIndex = 9;
	LODInfo1->LODMaterialMap.Empty();
	Sections1[0].MaterialIndex = 9;
	Sections1[0].OriginalDataSectionIndex = 9;
	Sections1[1].MaterialIndex = 9;
	Sections1[1].OriginalDataSectionIndex = 1;
	BuildData.ValidateAllLodMaterialIndexes();
	TestEqual(TEXT("An invalid entry of the material map is cleared"), LODInfo0->LODMaterialMap[0], static_cast<int32>(INDEX_NONE));
	TestEqual(TEXT("A valid entry of the material map stays"), LODInfo0->LODMaterialMap[1], 0);
	TestEqual(TEXT("An invalid material index becomes that of the material map"), static_cast<int32>(Sections0[1].MaterialIndex), 0);
	TestEqual(TEXT("Without a map it becomes the original section index"), static_cast<int32>(Sections1[1].MaterialIndex), 1);
	TestEqual(TEXT("Without a valid original section index it becomes 0"), static_cast<int32>(Sections1[0].MaterialIndex), 0);

	// The LOD up to which a section is generated
	Sections0[0].GenerateUpToLodIndex = 0;
	Sections0[1].GenerateUpToLodIndex = 1;
	Sections1[0].GenerateUpToLodIndex = 0;
	Sections1[1].GenerateUpToLodIndex = INDEX_NONE;
	BuildData.UpdateGenerateUpToData();
	TestEqual(TEXT("The section's own LOD stays"), Sections0[0].GenerateUpToLodIndex, 0);
	TestEqual(TEXT("A later LOD stays"), Sections0[1].GenerateUpToLodIndex, 1);
	TestEqual(TEXT("An earlier LOD is raised to the section's own"), Sections1[0].GenerateUpToLodIndex, 1);
	TestEqual(TEXT("An unset LOD stays unset"), Sections1[1].GenerateUpToLodIndex, static_cast<int32>(INDEX_NONE));

	// Bones to remove
	const FName Hand("Hand");
	const FName Foot("Foot");
	BuildData.AddBoneToReductionSetting(1, Hand);
	BuildData.AddBoneToReductionSetting(1, TArray<FName>({ Hand, Foot }));
	BuildData.AddBoneToReductionSetting(5, Hand);
	TestEqual(TEXT("LOD 1 removes each bone once"), LODInfo1->BonesToRemove.Num(), 2);
	TestEqual(TEXT("LOD 0 removes no bone"), LODInfo0->BonesToRemove.Num(), 0);

	// Vertex colors
	if (!TestTrue(TEXT("The section has vertices"), Sections0[0].SoftVertices.Num() > 0))
	{
		return false;
	}
	const FVector3f Position = Sections0[0].SoftVertices[0].Position;
	Sections0[0].SoftVertices[0].Color = FColor(10, 20, 30, 40);
	Mesh->SetHasVertexColors(false);
	TestEqual(TEXT("A mesh without vertex colors returns none"), BuildData.GetVertexColorData().Num(), 0);
	Mesh->SetHasVertexColors(true);
	const TMap<FVector3f, FColor> Colors = BuildData.GetVertexColorData();
	const FColor* Color = Colors.Find(Position);
	if (TestNotNull(TEXT("The position has a color"), Color))
	{
		TestEqual(TEXT("The vertex's color"), *Color, FColor(10, 20, 30, 40));
	}
	TestEqual(TEXT("An LOD that doesn't exist returns no colors"), BuildData.GetVertexColorData(5).Num(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FModelSerializationTest, "System.Engine.SkeletalMeshBuildData.ModelSerialization", TestFlags)
bool FModelSerializationTest::RunTest(const FString& Parameters)
{
	USkeletalMesh* Mesh = MakeCheckedMesh(*this);
	if (!Mesh)
	{
		return false;
	}
	FSkeletalMeshModel& Model = *Mesh->GetImportedModel();

	// The model is the same after saving and loading it
	TArray<uint8> Saved;
	{
		FMemoryWriter Ar(Saved, /*bIsPersistent=*/ true);
		Model.Serialize(Ar, Mesh, {});
	}
	FSkeletalMeshModel Loaded;
	{
		FMemoryReader Ar(Saved, /*bIsPersistent=*/ true);
		Loaded.Serialize(Ar, Mesh, {});
		TestTrue(TEXT("Loading reads all that was saved"), !Ar.IsError() && Ar.AtEnd());
	}
	TestEqual(TEXT("The loaded model has the LODs"), Loaded.LODModels.Num(), 2);
	TArray<uint8> SavedAgain;
	{
		FMemoryWriter Ar(SavedAgain, /*bIsPersistent=*/ true);
		Loaded.Serialize(Ar, Mesh, {});
	}
	TestTrue(TEXT("The loaded model is saved as the same bytes"), SavedAgain == Saved);

	// The GUID of old content is in derived data keys. It is made from the path name with its terminating zero, the number of LODs and each LOD
	TArray<uint8> Hashed;
	{
		FMemoryWriter Ar(Hashed, /*bIsPersistent=*/ true);
		int32 NumLODs = Model.LODModels.Num();
		Ar << NumLODs;
		for (FSkeletalMeshLODModel& LODModel : Model.LODModels)
		{
			LODModel.Serialize(Ar, Mesh, /*bOwnerHasVertexColors=*/ true);
		}
	}
	const FString PathName = Mesh->GetPathName();
	FSHA1 Sha;
	Sha.Update(reinterpret_cast<const uint8*>(*PathName), (PathName.Len() + 1) * sizeof(TCHAR));
	Sha.Update(Hashed.GetData(), Hashed.Num());
	Sha.Final();
	uint32 Hash[5];
	Sha.GetHash(reinterpret_cast<uint8*>(Hash));
	Model.GenerateGUIDFromHash(Mesh);
	TestEqual(TEXT("The GUID"), Model.SkeletalMeshModelGUID, FGuid(Hash[0] ^ Hash[4], Hash[1], Hash[2], Hash[3]));
	TestTrue(TEXT("The GUID is a hash"), Model.bGuidIsHash);

	// Derived data has the wireframe of sections only if the mesh is built with it, whatever the version of the archive
	TArray<FSkelMeshSection>& Sections = Model.LODModels[0].Sections;
	Sections[0].WireframeBaseIndex = 12;
	Sections[0].NumWireLines = 34;
	TArray<uint8> SectionBytes[2];
	for (const bool bHasWireframe : { false, true })
	{
		TArray<uint8>& Bytes = SectionBytes[bHasWireframe ? 1 : 0];
		FMemoryWriter Writer(Bytes, /*bIsPersistent=*/ true);
		FSkelMeshSection::SerializeDerivedData(Writer, Sections, bHasWireframe);

		TArray<FSkelMeshSection> LoadedSections;
		LoadedSections.SetNum(5);
		FMemoryReader Reader(Bytes, /*bIsPersistent=*/ true);
		FSkelMeshSection::SerializeDerivedData(Reader, LoadedSections, bHasWireframe);
		TestTrue(TEXT("Loading reads all sections"), !Reader.IsError() && Reader.AtEnd());
		if (TestEqual(TEXT("Number of loaded sections"), LoadedSections.Num(), 2))
		{
			TestEqual(TEXT("The first wireframe index"), LoadedSections[0].WireframeBaseIndex, bHasWireframe ? 12u : 0u);
			TestEqual(TEXT("The number of wireframe lines"), LoadedSections[0].NumWireLines, bHasWireframe ? 34u : 0u);
			TestEqual(TEXT("The number of vertices"), LoadedSections[1].SoftVertices.Num(), Sections[1].SoftVertices.Num());
		}
	}
	TestEqual(TEXT("The wireframe is two numbers for each section"), SectionBytes[1].Num() - SectionBytes[0].Num(), static_cast<int32>(2 * 2 * sizeof(uint32)));

	// Derived data with the wireframe has the format of a saved array of sections
	TArray<uint8> ArrayBytes;
	{
		FMemoryWriter Ar(ArrayBytes, /*bIsPersistent=*/ true);
		Ar << Sections;
	}
	TestTrue(TEXT("The sections are saved as the same bytes"), ArrayBytes == SectionBytes[1]);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLegacyReductionDataTest, "System.Engine.SkeletalMeshBuildData.LegacyReductionData", TestFlags)
bool FLegacyReductionDataTest::RunTest(const FString& Parameters)
{
	USkeletalMesh* Mesh = MakeCheckedMesh(*this);
	if (!Mesh)
	{
		return false;
	}

	// Only the counts are used. Vertices would be written in the current format
	const auto SetCounts = [](FSkeletalMeshLODModel& LODModel, int32 NumVertices, uint32 NumTriangles)
	{
		FSkelMeshSection& Section = LODModel.Sections.AddDefaulted_GetRef();
		Section.NumVertices = NumVertices;
		Section.NumTriangles = NumTriangles;
		LODModel.bIsBuildDataAvailable = true;
	};
	FSkeletalMeshModel Model;
	Model.LODModels.Add(new FSkeletalMeshLODModel());
	Model.LODModels.Add(new FSkeletalMeshLODModel());
	SetCounts(Model.LODModels[0], 30, 10);
	SetCounts(Model.LODModels[1], 15, 5);
	FSkeletalMeshLODModel SourceModel;
	SetCounts(SourceModel, 300, 100);

	// Old versions saved the data that a LOD was reduced from. Now its vertex and triangle counts are saved
	class FOldVersionWriter : public FMemoryWriter
	{
	public:
		explicit FOldVersionWriter(TArray<uint8>& Bytes) : FMemoryWriter(Bytes, /*bIsPersistent=*/ true)
		{
			FCustomVersionContainer Versions = FCurrentCustomVersions::GetAll();
			Versions.SetVersion(FUE5MainStreamObjectVersion::GUID, FUE5MainStreamObjectVersion::ConvertReductionBaseSkeletalMeshBulkDataToInlineReductionCacheData - 1, TEXT("Old"));
			SetCustomVersions(Versions);
		}
		virtual void UsingCustomVersion(const FGuid&) override {}
	};
	TArray<uint8> Saved;
	FOldVersionWriter Writer(Saved);
	{
		FStripDataFlags StripFlags(Writer);
		int32 NumLODs = Model.LODModels.Num();
		Writer << NumLODs;
		for (FSkeletalMeshLODModel& LODModel : Model.LODModels)
		{
			LODModel.Serialize(Writer, Mesh, /*bOwnerHasVertexColors=*/ false);
		}
		Writer << Model.SkeletalMeshModelGUID;
		Writer << Model.bGuidIsHash;

		TArray<uint8> SourceBytes;
		{
			FOldVersionWriter SourceWriter(SourceBytes);
			int32 Version = 0;
			int32 LicenseeVersion = 0;
			TMap<FString, TArray<FMorphTargetDelta>> NoMorphTargets;
			SourceWriter << Version << LicenseeVersion;
			SourceModel.Serialize(SourceWriter, Mesh, /*bOwnerHasVertexColors=*/ false);
			SourceWriter << NoMorphTargets;
		}
		FReductionBaseSkeletalMeshBulkData SourceData[2];
		TArray<FReductionBaseSkeletalMeshBulkData*> SourceDataOfLODs;
		for (FReductionBaseSkeletalMeshBulkData& Data : SourceData)
		{
			Data.BulkData.Lock(LOCK_READ_WRITE);
			FMemory::Memcpy(Data.BulkData.Realloc(SourceBytes.Num()), SourceBytes.GetData(), SourceBytes.Num());
			Data.BulkData.Unlock();
			SourceDataOfLODs.Add(&Data);
		}
		FReductionBaseSkeletalMeshBulkData::Serialize(Writer, SourceDataOfLODs, Mesh, /*bOwnerHasVertexColors=*/ false);
	}

	// A LOD that was simplified gets the counts of its source, others get their own
	const auto TestCounts = [this, &Saved, &Writer, &Model, &SourceModel, Mesh](const TArray<bool>& HasLODBeenSimplified, const TCHAR* What)
	{
		FSkeletalMeshModel Loaded;
		FMemoryReader Reader(Saved, /*bIsPersistent=*/ true);
		Reader.SetCustomVersions(Writer.GetCustomVersions());
		FSkeletalMeshModelLegacyLoadInputs Inputs;
		Inputs.HasLODBeenSimplified = HasLODBeenSimplified;
		Loaded.Serialize(Reader, Mesh, Inputs);
		TestTrue(FString::Printf(TEXT("%s: loading reads all that was saved"), What), !Reader.IsError() && Reader.AtEnd());
		if (TestEqual(FString::Printf(TEXT("%s: number of counts"), What), Loaded.InlineReductionCacheDatas.Num(), 2))
		{
			for (int32 LODIndex = 0; LODIndex < 2; ++LODIndex)
			{
				const bool bSimplified = !HasLODBeenSimplified.IsValidIndex(LODIndex) || HasLODBeenSimplified[LODIndex];
				FInlineReductionCacheData Expected;
				Expected.SetCacheGeometryInfo(bSimplified ? SourceModel : Model.LODModels[LODIndex]);
				TestEqual(FString::Printf(TEXT("%s: vertices of LOD %d"), What, LODIndex), Loaded.InlineReductionCacheDatas[LODIndex].CacheLODVertexCount, Expected.CacheLODVertexCount);
				TestEqual(FString::Printf(TEXT("%s: triangles of LOD %d"), What, LODIndex), Loaded.InlineReductionCacheDatas[LODIndex].CacheLODTriCount, Expected.CacheLODTriCount);
			}
		}
		Loaded.EmptyOriginalReductionSourceMeshData();
	};
	TestCounts({ true, false }, TEXT("LOD 0 simplified"));
	TestCounts({ false }, TEXT("LOD 1 without info"));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLegacyVertexBufferTest, "System.Engine.SkeletalMeshBuildData.LegacyVertexBuffer", TestFlags)
bool FLegacyVertexBufferTest::RunTest(const FString& Parameters)
{
	// Old versions saved the GPU skin vertices in the LOD model. Loading must read past them
	class FOldVersionWriter : public FMemoryWriter
	{
	public:
		FOldVersionWriter(TArray<uint8>& Bytes, int32 SkeletalMeshVersion) : FMemoryWriter(Bytes, /*bIsPersistent=*/ true)
		{
			FCustomVersionContainer Versions = FCurrentCustomVersions::GetAll();
			Versions.SetVersion(FSkeletalMeshCustomVersion::GUID, SkeletalMeshVersion, TEXT("Old"));
			SetCustomVersions(Versions);
		}
		virtual void UsingCustomVersion(const FGuid&) override {}
	};

	const auto TestVersion = [this](int32 Version, bool bFullPrecisionUVs, bool bStripVertices, TOptional<int32> BrokenVertexCount = {})
	{
		const FString What = FString::Printf(TEXT("Version %d, full precision %d, stripped %d, broken count %d"), Version, bFullPrecisionUVs, bStripVertices, BrokenVertexCount.Get(0));
		TArray<uint8> Saved;
		FOldVersionWriter Writer(Saved, Version);

		int32 Empty = 0;
		uint8 IndexSize = sizeof(uint16);
		int32 IndexElementSize = sizeof(uint16);
		uint32 NumVertices = 3;
		uint32 NumTexCoords = 2;
		FString BulkDataID(TEXT("ID"));
		bool bIsBuildDataAvailable = true;
		bool bIsBulkDataEmpty = true;
		int32 MaxImportVertex = 7;
		{
			FStripDataFlags ModelStripFlags(Writer);
			Writer << Empty; // Sections
			Writer << Empty; // User section data
			Writer << IndexSize << IndexElementSize << Empty; // Index buffer
			Writer << Empty; // Active bones
			Writer << Empty; // Imported mesh infos
			Writer << Empty; // Legacy size
			Writer << NumVertices;
			Writer << Empty; // Required bones
			Writer << Empty; // Raw point indices
			Writer << BulkDataID << bIsBuildDataAvailable << bIsBulkDataEmpty;
			Writer << Empty; // Mesh to import vertex map
			Writer << MaxImportVertex;
			Writer << NumTexCoords;
		}
		{
			// The format of FStripDataFlags, which only takes flags from the caller when cooking
			uint8 GlobalStripFlags = bStripVertices ? static_cast<uint8>(FStripDataFlags::EStrippedData::AudioVisual) : 0;
			uint8 ClassStripFlags = 0;
			Writer << GlobalStripFlags << ClassStripFlags;
			Writer << NumTexCoords << bFullPrecisionUVs;
			if (Version < FSkeletalMeshCustomVersion::UseSeparateSkinWeightBuffer)
			{
				bool bExtraBoneInfluences = true;
				Writer << bExtraBoneInfluences;
			}
			FVector MeshExtension(1.0);
			FVector MeshOrigin(2.0);
			Writer << MeshExtension << MeshOrigin;

			const auto WriteVertices = [&Writer, NumVertices]<typename VertexType>(VertexType Vertex)
			{
				Vertex.Position = FVector3f(1.0f, 2.0f, 3.0f);
				TArray<VertexType> Vertices;
				Vertices.Init(Vertex, NumVertices);
				Vertices.BulkSerialize(Writer);
			};
			if (BrokenVertexCount)
			{
				int32 VertexSize = sizeof(TGPUSkinVertexFloat16Uvs<2>);
				Writer << VertexSize << *BrokenVertexCount;
			}
			else if (!bStripVertices && bFullPrecisionUVs)
			{
				WriteVertices(TGPUSkinVertexFloat32Uvs<2>{});
			}
			else if (!bStripVertices)
			{
				WriteVertices(TGPUSkinVertexFloat16Uvs<2>{});
			}
		}
		if (Version >= FSkeletalMeshCustomVersion::UseSeparateSkinWeightBuffer)
		{
			FSkinWeightVertexBuffer SkinWeights;
			Writer << SkinWeights;
		}
		Writer << IndexSize << IndexElementSize << Empty; // Adjacency index buffer
		Writer << Empty; // Morph targets
		int32 Marker = 0x12345678;
		Writer << Marker;

		FSkeletalMeshLODModel Loaded;
		FMemoryReader Reader(Saved, /*bIsPersistent=*/ true);
		Reader.SetCustomVersions(Writer.GetCustomVersions());
		Loaded.Serialize(Reader, GetTransientPackage(), /*bOwnerHasVertexColors=*/ false);
		if (BrokenVertexCount)
		{
			TestTrue(What + TEXT(": loading gives an error"), Reader.IsError());
			return;
		}
		int32 LoadedMarker = 0;
		Reader << LoadedMarker;
		TestEqual(What + TEXT(": the data after the model"), LoadedMarker, Marker);
		TestTrue(What + TEXT(": loading reads all that was saved"), !Reader.IsError() && Reader.AtEnd());
		TestEqual(What + TEXT(": number of vertices"), Loaded.NumVertices, NumVertices);
		TestEqual(What + TEXT(": number of texture coordinates"), Loaded.NumTexCoords, NumTexCoords);
		TestEqual(What + TEXT(": highest imported vertex"), Loaded.MaxImportVertex, MaxImportVertex);
	};
	for (const int32 Version : { FSkeletalMeshCustomVersion::UseSharedColorBufferFormat, FSkeletalMeshCustomVersion::RemoveSourceData })
	{
		TestVersion(Version, /*bFullPrecisionUVs=*/ false, /*bStripVertices=*/ false);
		TestVersion(Version, /*bFullPrecisionUVs=*/ true, /*bStripVertices=*/ false);
		TestVersion(Version, /*bFullPrecisionUVs=*/ false, /*bStripVertices=*/ true);
	}

	AddExpectedError(TEXT("The legacy vertex buffer in .* is invalid"), EAutomationExpectedErrorFlags::Contains, 1);
	TestVersion(FSkeletalMeshCustomVersion::RemoveSourceData, /*bFullPrecisionUVs=*/ false, /*bStripVertices=*/ false, /*BrokenVertexCount=*/ -1);
	// More vertices than there is data
	TestVersion(FSkeletalMeshCustomVersion::RemoveSourceData, /*bFullPrecisionUVs=*/ false, /*bStripVertices=*/ false, /*BrokenVertexCount=*/ MAX_int32);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshDescriptionFromLODModelTest, "System.Engine.SkeletalMeshBuildData.MeshDescriptionFromLODModel", TestFlags)
bool FMeshDescriptionFromLODModelTest::RunTest(const FString& Parameters)
{
	USkeletalMesh* Mesh = MakeCheckedMesh(*this);
	if (!Mesh)
	{
		return false;
	}

	TArray<FSoftSkinVertex>& SoftVertices = Mesh->GetImportedModel()->LODModels[1].Sections[1].SoftVertices;
	if (!TestFalse(TEXT("The section has no vertices"), SoftVertices.IsEmpty()))
	{
		return false;
	}
	SoftVertices[0].Color = FColor::Red;
	for (const bool bHasVertexColors : { false, true })
	{
		Mesh->SetHasVertexColors(bHasVertexColors);

		FMeshDescription Description;
		Mesh->GetPartial<FSkeletalMeshBuildData>().GetMeshDescriptionFromLODModel(1, Description);
		const FSkeletalMeshConstAttributes Attributes(Description);
		TestEqual(TEXT("Number of triangles"), Description.Triangles().Num(), 2);
		TestTrue(TEXT("The morph target"), Attributes.GetMorphTargetNames().Contains(AuthoredMorph));
		TestTrue(TEXT("The skin weight profile"), Attributes.GetSkinWeightProfileNames().Contains(HeavyProfile));

		if (TestEqual(TEXT("Number of bones"), Attributes.GetNumBones(), 1))
		{
			TestEqual(TEXT("The bone's name"), Attributes.GetBoneNames().Get(FBoneID(0)), FName("Root"));
		}

		TArray<FName> SlotNames;
		for (const FPolygonGroupID PolygonGroup : Description.PolygonGroups().GetElementIDs())
		{
			SlotNames.Add(Attributes.GetPolygonGroupMaterialSlotNames().Get(PolygonGroup));
		}
		TestTrue(TEXT("The material slots"), SlotNames == TArray<FName>({ FName("Slot0"), FName("Slot1") }));

		bool bHasRed = false;
		for (const FVertexInstanceID Instance : Description.VertexInstances().GetElementIDs())
		{
			bHasRed |= Attributes.GetVertexInstanceColors().Get(Instance) == FVector4f(1.0f, 0.0f, 0.0f, 1.0f);
		}
		TestEqual(TEXT("The vertex color is there if the mesh has vertex colors"), bHasRed, bHasVertexColors);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FLegacyClothingSectionsTest, "System.Engine.SkeletalMeshBuildData.LegacyClothingSections", TestFlags)
bool FLegacyClothingSectionsTest::RunTest(const FString& Parameters)
{
	const FGuid ClothingGuid = FGuid::NewGuid();
	const auto MakeLegacyMesh = [&ClothingGuid](UPackage* Package)
	{
		// Section 1 is the clothing copy of section 0.
		USkeletalMesh* Mesh = NewObject<USkeletalMesh>(Package, NAME_None, RF_Transient);
		FSkeletalMeshLODModel* Model = new FSkeletalMeshLODModel();
		Mesh->GetImportedModel()->LODModels.Add(Model);
		Model->Sections.SetNum(2);
		for (int32 SectionIndex = 0; SectionIndex < 2; ++SectionIndex)
		{
			FSkelMeshSection& Section = Model->Sections[SectionIndex];
			Section.BaseVertexIndex = SectionIndex * 3;
			Section.BaseIndex = SectionIndex * 3;
			Section.NumTriangles = 1;
			Section.NumVertices = 3;
			Section.SoftVertices.SetNumZeroed(3);
			Section.OriginalDataSectionIndex = SectionIndex;
			Model->UserSectionsData.Add(SectionIndex);
		}
		Model->Sections[0].bLegacyClothingSection_DEPRECATED = true;
		Model->Sections[0].CorrespondClothSectionIndex_DEPRECATED = 1;
		Model->Sections[1].ClothingData.AssetGuid = ClothingGuid;
		Model->Sections[1].ClothMappingDataLODs.AddDefaulted_GetRef().SetNum(3);
		Model->Sections[1].BoneMap = { 4 };
		Model->IndexBuffer = { 0, 1, 2, 3, 4, 5 };
		Model->NumVertices = 6;
		return Mesh;
	};

	// A mesh has the version that its package was saved with. A package without a skeletal mesh was saved without a version for
	// them, which counts as older than all versions.
	UPackage* TexturePackage = LoadPackage(nullptr, TEXT("/Engine/EngineResources/WhiteSquareTexture"), LOAD_None);
	if (!TestNotNull(TEXT("The texture's package loads"), TexturePackage))
	{
		return false;
	}
	USkeletalMesh* OldMesh = MakeLegacyMesh(TexturePackage);
	if (!TestTrue(TEXT("The mesh has an old version"), OldMesh->GetLinkerCustomVersion(FSkeletalMeshCustomVersion::GUID) < FSkeletalMeshCustomVersion::RemoveDuplicatedClothingSections))
	{
		return false;
	}
	OldMesh->GetPartial<FSkeletalMeshBuildData>().RemoveLegacyClothingSections();
	const FSkeletalMeshLODModel& OldModel = OldMesh->GetImportedModel()->LODModels[0];
	if (!TestEqual(TEXT("The copy is removed"), OldModel.Sections.Num(), 1))
	{
		return false;
	}
	TestEqual(TEXT("The copy's vertices are removed"), static_cast<int32>(OldModel.NumVertices), 3);
	TestEqual(TEXT("The copy's indices are removed"), OldModel.IndexBuffer.Num(), 3);
	TestTrue(TEXT("The original section has the clothing"), OldModel.Sections[0].HasClothingData() && OldModel.Sections[0].ClothingData.AssetGuid == ClothingGuid);
	TestEqual(TEXT("The original section has the copy's bones"), OldModel.Sections[0].BoneMap.Num(), 1);
	TestFalse(TEXT("The original section isn't a legacy one any more"), OldModel.Sections[0].bLegacyClothingSection_DEPRECATED);
	TestTrue(TEXT("The user data of the original section has the clothing"), OldModel.UserSectionsData.FindChecked(0).ClothingData.AssetGuid == ClothingGuid);

	USkeletalMesh* NewMesh = MakeLegacyMesh(GetTransientPackage());
	NewMesh->GetPartial<FSkeletalMeshBuildData>().RemoveLegacyClothingSections();
	TestEqual(TEXT("A mesh with the current version doesn't change"), NewMesh->GetImportedModel()->LODModels[0].Sections.Num(), 2);
	return true;
}
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
