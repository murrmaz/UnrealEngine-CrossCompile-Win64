// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "BoneContainer.h"
#include "BoneWeights.h"
#include "ClothPhysicalMeshData.h"
#include "ClothingAsset.h"
#include "CoreTypes.h"
#include "DerivedDataCache.h"
#include "DerivedDataCacheKey.h"
#include "DerivedDataRequestOwner.h"
#include "DerivedDataValue.h"
#include "Engine/NaniteAssemblyData.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Hash/xxhash.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "LODUtilities.h"
#include "Logging/StructuredLog.h"
#include "Memory/SharedBuffer.h"
#include "MeshDescription.h"
#include "Misc/AutomationTest.h"
#include "Misc/FeedbackContext.h"
#include "Misc/Guid.h"
#include "ReferenceSkeleton.h"
#include "RenderUtils.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshEngineData.h"
#include "SkeletalMeshReductionSettings.h"
#include "SkinnedAssetCompiler.h"
#include "SkinnedMeshComponentScopes.h"
#include "UObject/Package.h"
#include "UObject/SoftObjectPath.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"
#include <atomic>

#if WITH_DEV_AUTOMATION_TESTS

namespace SkeletalSimplifier::Tests
{
	/** Which of the two builds a mesh goes through: LOD by LOD from its import data, or all LODs directly from their mesh descriptions. */
	enum class EMeshBuildPath : uint8
	{
		ImportData,
		Direct,
	};

	static const TCHAR* LexToString(const EMeshBuildPath Path)
	{
		return Path == EMeshBuildPath::Direct ? TEXT("Direct") : TEXT("ImportData");
	}

	static void FinishMeshCompilation(USkeletalMesh& Mesh)
	{
		USkinnedAsset* SkinnedAssets[] = { &Mesh };
		FSkinnedAssetCompilingManager::Get().FinishCompilation(SkinnedAssets);
	}

	/** Builds the mesh under a new key, so that the result can't come from the cache. */
	static void BuildUncached(USkeletalMesh& Mesh)
	{
		{
			FScopedSkeletalMeshPostEditChange ScopedPostEditChange(&Mesh);
			Mesh.InvalidateDeriveDataCacheGUID();
		}
		FinishMeshCompilation(Mesh);
	}

	/** Copies the mesh into a package of its own, where an assembly can find it by path. */
	static USkeletalMesh* CopyMesh(USkeletalMesh& Source, const EMeshBuildPath Path, const FString& Name)
	{
		UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Temp/SkeletalMeshBuildPathTests/%s"), *Name));
		Package->MarkAsFullyLoaded();
		USkeletalMesh* Mesh = DuplicateObject<USkeletalMesh>(&Source, Package, *Name);
		FinishMeshCompilation(*Mesh);
		// The copy has the flags of the source asset, and the editor never collects standalone objects
		Mesh->ClearFlags(RF_Standalone);

		// The build version chooses the build. Assets only ever move to a newer one, so there is no function to set it.
		const FEnumProperty* BuildVersionProperty = FindFProperty<FEnumProperty>(USkeletalMesh::StaticClass(), TEXT("BuildVersion"));
		if (ensure(BuildVersionProperty))
		{
			*BuildVersionProperty->ContainerPtrToValuePtr<ESkeletalMeshBuildVersion>(Mesh) =
				Path == EMeshBuildPath::Direct ? ESkeletalMeshBuildVersion::Latest : ESkeletalMeshBuildVersion::Initial;
		}
		BuildUncached(*Mesh);
		return Mesh;
	}

	/** Hashes everything the last build of the mesh stored: morph targets, LOD models, render data and Nanite data. Zero if nothing was stored. */
	static uint64 HashBuiltData(const USkeletalMesh& Mesh, int64& OutSize)
	{
		using namespace UE::DerivedData;

		OutSize = 0;
		const FSkeletalMeshRenderData* RenderData = Mesh.GetResourceForRendering();
		if (!RenderData)
		{
			return 0;
		}

		uint64 Hash = 0;
		GetCache().WaitForIdle();
		FRequestOwner Owner(EPriority::Blocking);
		GetCache().GetValue({{UE::FSharedString(Mesh.GetPathName()), ConvertLegacyCacheKey(RenderData->DerivedDataKey)}}, Owner,
			[&Hash, &OutSize](FCacheGetValueResponse&& Response)
			{
				if (Response.Status == EStatus::Ok)
				{
					const FSharedBuffer Data = Response.Value.GetData().Decompress();
					Hash = FXxHash64::HashBuffer(Data.GetView()).Hash;
					OutSize = int64(Data.GetSize());
				}
			});
		Owner.Wait();
		return Hash;
	}

	/** Checks that the mesh goes through the build it was copied for, which a console variable can override. */
	static bool TestBuildPath(FAutomationTestBase& Test, const FString& What, const USkeletalMesh& Mesh, const EMeshBuildPath Path)
	{
		return Test.TestEqual(FString::Printf(TEXT("%s: converts mesh descriptions directly"), *What), Mesh.ShouldUseDirectConversion(), Path == EMeshBuildPath::Direct);
	}

	/** Builds the mesh twice, checks that both builds store the same data, and logs its hash to compare builds of different editors. */
	static void TestBuiltData(FAutomationTestBase& Test, const FString& What, USkeletalMesh& Mesh, const EMeshBuildPath Path)
	{
		TestBuildPath(Test, What, Mesh, Path);

		// The first build may still correct the section data that is part of the key
		BuildUncached(Mesh);

		int64 Sizes[2];
		uint64 Hashes[2];
		for (int32 Index = 0; Index < 2; ++Index)
		{
			BuildUncached(Mesh);
			Hashes[Index] = HashBuiltData(Mesh, Sizes[Index]);
		}

		Test.TestTrue(FString::Printf(TEXT("%s: the build stores data"), *What), Sizes[0] > 0);
		Test.TestEqual(FString::Printf(TEXT("%s: size of the data of two builds"), *What), Sizes[0], Sizes[1]);
		Test.TestEqual(FString::Printf(TEXT("%s: hash of the data of two builds"), *What), Hashes[0], Hashes[1]);
		Test.AddInfo(FString::Printf(TEXT("BuiltData %s: %016llx, %lld bytes"), *What, Hashes[0], Sizes[0]));
	}

	static void EnableNanite(USkeletalMesh& Mesh, const FNaniteAssemblyData& AssemblyData = {})
	{
		FMeshNaniteSettings Settings = Mesh.GetNaniteSettings();
		Settings.bEnabled = true;
		Settings.NaniteAssemblyData = AssemblyData;
		Mesh.SetNaniteSettings(Settings);
	}

	/** Gives a LOD what a character mesh can have on top of its geometry: a morph target, a skin weight profile, a bone to remove and clothing. */
	static bool AddCharacterFeatures(FAutomationTestBase& Test, USkeletalMesh& Mesh, const FName MorphName, const FName ProfileName, const int32 LODIndex = 0)
	{
		FMeshDescription* MeshDescription = Mesh.GetMeshDescription(LODIndex);
		if (!Test.TestNotNull(TEXT("The LOD has a mesh description"), MeshDescription))
		{
			return false;
		}

		FSkeletalMeshAttributes Attributes(*MeshDescription);
		Attributes.RegisterMorphTargetAttribute(MorphName, /*bIncludeNormals*/ false);
		Attributes.RegisterSkinWeightAttribute(ProfileName);
		TVertexAttributesRef<FVector3f> MorphDeltas = Attributes.GetVertexMorphPositionDelta(MorphName);
		FSkinWeightsVertexAttributesRef ProfileWeights = Attributes.GetVertexSkinWeights(ProfileName);
		for (const FVertexID VertexID : MeshDescription->Vertices().GetElementIDs())
		{
			MorphDeltas[VertexID] = FVector3f(3.0f, -2.0f, 5.0f);
			ProfileWeights.Set(VertexID, { UE::AnimationCore::FBoneWeight(0, 1.0f) });
		}

		USkeletalMesh::FCommitMeshDescriptionParams CommitParams;
		CommitParams.bUpdateBuildVersion = false;
		Mesh.CommitMeshDescription(LODIndex, CommitParams);

		// Bones are sorted parents first, so no other bone in use depends on the last one
		const int32 BoneToRemove = Mesh.GetImportedModel()->LODModels[LODIndex].ActiveBoneIndices.Last();
		Mesh.GetLODInfo(LODIndex)->BonesToRemove.Add(FBoneReference(Mesh.GetRefSkeleton().GetBoneName(BoneToRemove)));
		BuildUncached(Mesh);

		// The asset GUID is part of the built data, so it has to be the same in every editor
		UClothingAssetCommon* Clothing = NewObject<UClothingAssetCommon>(&Mesh);
		const FStructProperty* AssetGuidProperty = FindFProperty<FStructProperty>(UClothingAssetCommon::StaticClass(), TEXT("AssetGuid"));
		if (!Test.TestNotNull(TEXT("The clothing asset has a GUID"), AssetGuidProperty))
		{
			return false;
		}
		*AssetGuidProperty->ContainerPtrToValuePtr<FGuid>(Clothing) = FGuid(1, 2, 3, 4);
		Clothing->UsedBoneNames.Add(Mesh.GetRefSkeleton().GetBoneName(0));
		Clothing->UsedBoneIndices.Add(0);
		Clothing->ReferenceBoneIndex = 0;

		FClothPhysicalMeshData& SimMesh = Clothing->LodData.AddDefaulted_GetRef().PhysicalMeshData;
		SimMesh.Vertices = { FVector3f(0.0f, 0.0f, 0.0f), FVector3f(10.0f, 0.0f, 0.0f), FVector3f(0.0f, 10.0f, 0.0f) };
		SimMesh.Normals.Init(FVector3f(0.0f, 0.0f, 1.0f), 3);
		SimMesh.Indices = { 0, 1, 2 };
		SimMesh.MaxBoneWeights = 1;
		SimMesh.NumFixedVerts = 1;
		SimMesh.BoneData.SetNum(3);
		for (FClothVertBoneData& BoneData : SimMesh.BoneData)
		{
			BoneData.NumInfluences = 1;
			BoneData.BoneIndices[0] = 0;
			BoneData.BoneWeights[0] = 1.0f;
		}
		SimMesh.AddWeightMap(EWeightMapTargetCommon::MaxDistance).Values = { 0.0f, 10.0f, 10.0f };

		bool bIsBound = false;
		{
			FScopedSkeletalMeshPostEditChange ScopedPostEditChange(&Mesh);
			Mesh.GetPartial<FSkeletalMeshEngineData>().GetMeshClothingAssets().Add(Clothing);
			bIsBound = Clothing->BindToSkeletalMesh(&Mesh, LODIndex, 0, 0);

			// A build takes the clothing of a section from its user data
			FSkeletalMeshLODModel& LODModel = Mesh.GetImportedModel()->LODModels[LODIndex];
			const FSkelMeshSection& Section = LODModel.Sections[0];
			FSkelMeshSourceSectionUserData& SectionUserData = LODModel.UserSectionsData.FindOrAdd(Section.OriginalDataSectionIndex);
			SectionUserData.CorrespondClothAssetIndex = Section.CorrespondClothAssetIndex;
			SectionUserData.ClothingData = Section.ClothingData;
		}
		FinishMeshCompilation(Mesh);
		return Test.TestTrue(TEXT("The clothing binds to section 0"), bIsBound);
	}

	/** Checks that the build kept what AddCharacterFeatures added. */
	static void TestCharacterFeatures(FAutomationTestBase& Test, const FString& What, const USkeletalMesh& Mesh, const FName MorphName, const FName ProfileName, const int32 LODIndex = 0)
	{
		const FSkeletalMeshLODModel& LODModel = Mesh.GetImportedModel()->LODModels[LODIndex];
		const int32 RemovedBone = Mesh.GetRefSkeleton().FindBoneIndex(Mesh.GetLODInfo(LODIndex)->BonesToRemove[0].BoneName);
		Test.TestTrue(What + TEXT(": has the morph target"), LODModel.MorphTargets.Contains(MorphName));
		Test.TestTrue(What + TEXT(": has the skin weight profile"), LODModel.SkinWeightProfiles.Contains(ProfileName));
		Test.TestFalse(What + TEXT(": has the removed bone"), LODModel.ActiveBoneIndices.Contains(FBoneIndexType(RemovedBone)));
		Test.TestTrue(What + TEXT(": has the clothing"), LODModel.Sections.ContainsByPredicate([](const FSkelMeshSection& Section) { return Section.HasClothingData(); }));
	}

	static void AddAssemblyPart(FNaniteAssemblyData& AssemblyData, const USkeletalMesh& PartMesh)
	{
		const int32 PartIndex = AssemblyData.Parts.AddDefaulted();
		AssemblyData.Parts[PartIndex].MeshObjectPath = FSoftObjectPath(&PartMesh);

		for (int32 NodeIndex = 0; NodeIndex < 2; ++NodeIndex)
		{
			FNaniteAssemblyNode& Node = AssemblyData.Nodes.AddDefaulted_GetRef();
			Node.PartIndex = PartIndex;
			Node.Transform.SetTranslation(FVector3f(200.0f * PartIndex, 200.0f * NodeIndex, 0.0f));
			FNaniteAssemblyBoneInfluence& Influence = Node.BoneInfluences.AddDefaulted_GetRef();
			Influence.BoneIndex = NodeIndex;
		}
	}

	static USkeletalMesh* LoadSourceMesh(FAutomationTestBase& Test)
	{
		USkeletalMesh* SourceMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
		if (Test.TestNotNull(TEXT("The source mesh loads"), SourceMesh))
		{
			FinishMeshCompilation(*SourceMesh);
		}
		return SourceMesh;
	}

	static int32 CountTriangles(const USkeletalMesh& Mesh, const int32 LODIndex)
	{
		int32 NumTriangles = 0;
		for (const FSkelMeshSection& Section : Mesh.GetImportedModel()->LODModels[LODIndex].Sections)
		{
			NumTriangles += Section.NumTriangles;
		}
		return NumTriangles;
	}

	/** Counts the weights instead of using the bone count of the sections, which the direct build never sets below the default. */
	static int32 CountBonesPerVertex(const USkeletalMesh& Mesh, const int32 LODIndex)
	{
		int32 MaxBones = 0;
		for (const FSkelMeshSection& Section : Mesh.GetImportedModel()->LODModels[LODIndex].Sections)
		{
			for (const FSoftSkinVertex& Vertex : Section.SoftVertices)
			{
				int32 NumBones = 0;
				for (const uint16 Weight : Vertex.InfluenceWeights)
				{
					NumBones += Weight > 0 ? 1 : 0;
				}
				MaxBones = FMath::Max(MaxBones, NumBones);
			}
		}
		return MaxBones;
	}

	static bool CanBuildNanite(FAutomationTestBase& Test)
	{
		if (DoesTargetPlatformSupportNanite(GetTargetPlatformManagerRef().GetRunningTargetPlatform()))
		{
			return true;
		}
		Test.AddInfo(TEXT("Nanite is not enabled for this project or platform, so it is not tested."));
		return false;
	}

	static bool HasNaniteData(const USkeletalMesh& Mesh)
	{
		const FSkeletalMeshRenderData* RenderData = Mesh.GetResourceForRendering();
		return RenderData && RenderData->HasValidNaniteData();
	}

	static uint64 BuildAndHash(USkeletalMesh& Mesh)
	{
		int64 Size = 0;
		BuildUncached(Mesh);
		return HashBuiltData(Mesh, Size);
	}

	/** Counts the errors logged about skeletal meshes while it exists. An expected warning also hides errors, so a test can't tell them apart without it. */
	class FScopedSkeletalMeshErrorCounter final : public FFeedbackContext
	{
	public:
		FScopedSkeletalMeshErrorCounter()
			: Previous(GWarn)
		{
			GWarn = this;
		}

		virtual ~FScopedSkeletalMeshErrorCounter() override
		{
			GWarn = Previous;
		}

		virtual void Serialize(const TCHAR* V, ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			Count(Verbosity, Category);
			Previous->Serialize(V, Verbosity, Category);
		}

		virtual void Serialize(const TCHAR* V, ELogVerbosity::Type Verbosity, const FName& Category, double Time) override
		{
			Count(Verbosity, Category);
			Previous->Serialize(V, Verbosity, Category, Time);
		}

		virtual void SerializeRecord(const UE::FLogRecord& Record) override
		{
			Count(Record.GetVerbosity(), Record.GetCategoryName());
			Previous->SerializeRecord(Record);
		}

		// Meshes are built on worker threads
		std::atomic<int32> NumErrors = 0;

	private:
		void Count(const ELogVerbosity::Type Verbosity, const FName& Category)
		{
			if (Verbosity == ELogVerbosity::Error && Category == TEXT("LogSkeletalMesh"))
			{
				++NumErrors;
			}
		}

		FFeedbackContext* Previous;
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshBuildPathDataTest, "System.SkeletalMeshReduction.BuildPaths.BuiltData", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshBuildPathDataTest::RunTest(const FString& Parameters)
{
	using namespace SkeletalSimplifier::Tests;

	USkeletalMesh* SourceMesh = LoadSourceMesh(*this);
	if (!SourceMesh)
	{
		return false;
	}

	constexpr EMeshBuildPath Paths[] = { EMeshBuildPath::ImportData, EMeshBuildPath::Direct };

	// Meshes on their own: as imported, with LODs reduced from LOD 0, and with Nanite data and a fallback mesh
	TArray<TStrongObjectPtr<USkeletalMesh>> PartMeshes;
	for (const EMeshBuildPath Path : Paths)
	{
		const FString PathName = LexToString(Path);

		TStrongObjectPtr<USkeletalMesh> Mesh(CopyMesh(*SourceMesh, Path, PathName + TEXT("Mesh")));
		TestBuiltData(*this, PathName + TEXT(" mesh"), *Mesh, Path);
		PartMeshes.Add(Mesh);

		TStrongObjectPtr<USkeletalMesh> ReducedMesh(CopyMesh(*SourceMesh, Path, PathName + TEXT("Reduced")));
		constexpr int32 NumLODs = 3;
		FLODUtilities::RegenerateLOD(ReducedMesh.Get(), GetTargetPlatformManagerRef().GetRunningTargetPlatform(), NumLODs, /*bRegenerateEvenIfImported*/ true, /*bGenerateBaseLOD*/ false);
		FinishMeshCompilation(*ReducedMesh);
		if (TestEqual(TEXT("LOD count"), ReducedMesh->GetLODNum(), NumLODs))
		{
			for (int32 LODIndex = 1; LODIndex < NumLODs; ++LODIndex)
			{
				FSkeletalMeshOptimizationSettings& Reduction = ReducedMesh->GetLODInfo(LODIndex)->ReductionSettings;
				Reduction.TerminationCriterion = SMTC_NumOfTriangles;
				Reduction.NumOfTrianglesPercentage = 0.5f / LODIndex;
				Reduction.BaseLOD = 0;
			}
			TestBuiltData(*this, PathName + TEXT(" mesh with reduced LODs"), *ReducedMesh, Path);
		}

		TStrongObjectPtr<USkeletalMesh> NaniteMesh(CopyMesh(*SourceMesh, Path, PathName + TEXT("Nanite")));
		EnableNanite(*NaniteMesh);
		TestBuiltData(*this, PathName + TEXT(" Nanite mesh"), *NaniteMesh, Path);

		// A Nanite mesh with morph targets also gets the UVs of the Nanite deformation atlas
		TStrongObjectPtr<USkeletalMesh> CharacterMesh(CopyMesh(*SourceMesh, Path, PathName + TEXT("Character")));
		EnableNanite(*CharacterMesh);
		const FName MorphName("BuildPathMorph");
		const FName ProfileName("BuildPathProfile");
		if (AddCharacterFeatures(*this, *CharacterMesh, MorphName, ProfileName))
		{
			TestBuiltData(*this, PathName + TEXT(" character mesh"), *CharacterMesh, Path);
			TestCharacterFeatures(*this, PathName + TEXT(" character mesh"), *CharacterMesh, MorphName, ProfileName);
		}
	}

	// Assemblies: the build of the assembly and the builds of its parts are chosen per mesh, so every mix has to work
	if (!NaniteAssembliesSupported())
	{
		AddInfo(TEXT("Nanite assemblies are not enabled for this project, so they are not tested."));
		return true;
	}

	for (const EMeshBuildPath Path : Paths)
	{
		for (int32 PartMask = 1; PartMask < 4; ++PartMask)
		{
			FNaniteAssemblyData AssemblyData;
			FString Name = FString::Printf(TEXT("%sAssemblyOf"), LexToString(Path));
			for (int32 PartIndex = 0; PartIndex < PartMeshes.Num(); ++PartIndex)
			{
				if (PartMask & (1 << PartIndex))
				{
					AddAssemblyPart(AssemblyData, *PartMeshes[PartIndex]);
					Name += LexToString(Paths[PartIndex]);
				}
			}

			TStrongObjectPtr<USkeletalMesh> Assembly(CopyMesh(*SourceMesh, Path, Name));
			EnableNanite(*Assembly, AssemblyData);
			TestTrue(Name + TEXT(": is an assembly"), Assembly->IsNaniteAssembly());
			TestBuiltData(*this, Name, *Assembly, Path);
		}
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshBuildPathFailedNaniteTest, "System.SkeletalMeshReduction.BuildPaths.FailedNanite", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshBuildPathFailedNaniteTest::RunTest(const FString& Parameters)
{
	using namespace SkeletalSimplifier::Tests;

	USkeletalMesh* SourceMesh = LoadSourceMesh(*this);
	if (!SourceMesh)
	{
		return false;
	}

	if (!CanBuildNanite(*this))
	{
		return true;
	}

	enum class EFailure : uint8
	{
		// An assembly can't be built without the mesh of one of its parts. Without support for assemblies none can be built.
		MissingPart,
		// The Nanite builder rejects the materials of a mesh that is no assembly
		TooManyMaterials,
	};

	const FSoftObjectPath MissingPartPath(TEXT("/Temp/SkeletalMeshBuildPathTests/MissingPart.MissingPart"));
	constexpr int32 AnyNumber = 0;
	AddExpectedMessagePlain(TEXT("Failed to build Nanite Assembly"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, AnyNumber);
	// The whole path, because an expected message also hides the errors of this test that contain it
	AddExpectedMessagePlain(MissingPartPath.GetLongPackageName(), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, AnyNumber);
	AddExpectedMessagePlain(TEXT("Reduce the number of materials to enable Nanite"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, AnyNumber);
	AddExpectedMessagePlain(TEXT("Failed to build Nanite for skeletal mesh /Temp/SkeletalMeshBuildPathTests/"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, AnyNumber);
	AddExpectedMessagePlain(TEXT("Failed to build the LOD models of skeletal mesh"), ELogVerbosity::Error, EAutomationExpectedMessageFlags::Contains, AnyNumber);

	const FName MorphName("BuildPathMorph");
	const FName ProfileName("BuildPathProfile");
	FScopedSkeletalMeshErrorCounter ErrorCounter;

	const auto TestFailure = [&](const EMeshBuildPath Path, const EFailure Failure, const bool bHasCharacterFeatures)
	{
		const FString What = FString::Printf(TEXT("%s%s%s"), LexToString(Path),
			Failure == EFailure::MissingPart ? TEXT("MissingPart") : TEXT("TooManyMaterials"),
			bHasCharacterFeatures ? TEXT("Character") : TEXT("Mesh"));

		TStrongObjectPtr<USkeletalMesh> Mesh(CopyMesh(*SourceMesh, Path, What));
		if (!TestBuildPath(*this, What, *Mesh, Path))
		{
			return;
		}
		EnableNanite(*Mesh);
		if (bHasCharacterFeatures && !AddCharacterFeatures(*this, *Mesh, MorphName, ProfileName))
		{
			return;
		}

		// The first build may still correct the section data that is part of the key
		BuildUncached(*Mesh);
		const uint64 HashBefore = BuildAndHash(*Mesh);
		TestNotEqual(What + TEXT(": the build before the failed one stores data"), HashBefore, uint64(0));
		TestTrue(What + TEXT(": has Nanite data before the failed build"), HasNaniteData(*Mesh));

		const TArray<FSkeletalMaterial> Materials = Mesh->GetMaterials();
		if (Failure == EFailure::MissingPart)
		{
			FNaniteAssemblyData BrokenAssembly;
			AddAssemblyPart(BrokenAssembly, *Mesh);
			BrokenAssembly.Parts[0].MeshObjectPath = MissingPartPath;
			EnableNanite(*Mesh, BrokenAssembly);
		}
		else
		{
			// Sections find their material by its name, so these move the materials in use past the last index Nanite supports
			constexpr int32 NumExtraMaterials = 64;
			TArray<FSkeletalMaterial> TooManyMaterials;
			for (int32 Index = 0; Index < NumExtraMaterials; ++Index)
			{
				const FName SlotName("BuildPathExtraMaterial", Index + 1);
				FSkeletalMaterial& Material = TooManyMaterials.AddDefaulted_GetRef();
				Material.MaterialSlotName = SlotName;
				Material.ImportedMaterialSlotName = SlotName;
			}
			TooManyMaterials.Append(Materials);
			Mesh->SetMaterials(TooManyMaterials);
		}
		ErrorCounter.NumErrors = 0;
		const uint64 HashOfFailure = BuildAndHash(*Mesh);

		// An error fails a cook. The import data build completes the mesh without Nanite data, so it only warns.
		TestEqual(What + TEXT(": the failed build logs an error"), ErrorCounter.NumErrors > 0, Path == EMeshBuildPath::Direct);

		TestFalse(What + TEXT(": has Nanite data after the failed build"), HasNaniteData(*Mesh));
		TestTrue(What + TEXT(": still has triangles after the failed build"), CountTriangles(*Mesh, 0) > 0);

		// For a project without support for assemblies, the import data build of one without Nanite data is the right one.
		// Clothing is part of the key: a build that loses it would store its data under another key than the one read here.
		const bool bStoresData = Failure == EFailure::MissingPart && Path == EMeshBuildPath::ImportData && !NaniteAssembliesSupported();
		TestEqual(What + TEXT(": the failed build stores data"), HashOfFailure != 0, bStoresData);

		if (bHasCharacterFeatures)
		{
			if (Path == EMeshBuildPath::ImportData)
			{
				TestCharacterFeatures(*this, What + TEXT(" after the failed build"), *Mesh, MorphName, ProfileName);
			}
			else
			{
				TestTrue(What + TEXT(": still has clothing after the failed build"), Mesh->GetImportedModel()->LODModels[0].HasClothData());
			}
		}

		// A failed build leaves nothing behind that changes the next one
		EnableNanite(*Mesh);
		Mesh->SetMaterials(Materials);
		TestEqual(What + TEXT(": the build after the failed one stores the same data as before"), BuildAndHash(*Mesh), HashBefore);
		TestTrue(What + TEXT(": has Nanite data again"), HasNaniteData(*Mesh));
		if (bHasCharacterFeatures)
		{
			TestCharacterFeatures(*this, What + TEXT(" after the next build"), *Mesh, MorphName, ProfileName);
		}
	};

	for (const EMeshBuildPath Path : { EMeshBuildPath::ImportData, EMeshBuildPath::Direct })
	{
		for (const EFailure Failure : { EFailure::MissingPart, EFailure::TooManyMaterials })
		{
			for (const bool bHasCharacterFeatures : { false, true })
			{
				TestFailure(Path, Failure, bHasCharacterFeatures);
			}
		}
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshBuildPathNaniteFallbackTest, "System.SkeletalMeshReduction.BuildPaths.NaniteFallback", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshBuildPathNaniteFallbackTest::RunTest(const FString& Parameters)
{
	using namespace SkeletalSimplifier::Tests;

	USkeletalMesh* SourceMesh = LoadSourceMesh(*this);
	if (!SourceMesh)
	{
		return false;
	}

	if (!CanBuildNanite(*this))
	{
		return true;
	}

	for (const EMeshBuildPath Path : { EMeshBuildPath::ImportData, EMeshBuildPath::Direct })
	{
		const FString PathName = LexToString(Path);
		TStrongObjectPtr<USkeletalMesh> Mesh(CopyMesh(*SourceMesh, Path, PathName + TEXT("Fallback")));
		if (!TestBuildPath(*this, PathName, *Mesh, Path))
		{
			continue;
		}
		const int32 NumSections = Mesh->GetImportedModel()->LODModels[0].Sections.Num();
		const int32 NumTriangles = CountTriangles(*Mesh, 0);

		// LOD 0 is the fallback mesh: the source mesh itself when nothing is reduced, and otherwise what Nanite made of it
		for (const float PercentTriangles : { 1.0f, 0.25f })
		{
			const FString What = FString::Printf(TEXT("%s with %.0f%% of the triangles"), *PathName, PercentTriangles * 100.0f);

			FMeshNaniteSettings Settings = Mesh->GetNaniteSettings();
			Settings.bEnabled = true;
			Settings.GenerateFallback = ENaniteGenerateFallback::Enabled;
			Settings.FallbackTarget = ENaniteFallbackTarget::PercentTriangles;
			Settings.FallbackPercentTriangles = PercentTriangles;
			Mesh->SetNaniteSettings(Settings);
			BuildUncached(*Mesh);

			TestTrue(What + TEXT(": has Nanite data"), HasNaniteData(*Mesh));
			TestEqual(What + TEXT(": section count"), Mesh->GetImportedModel()->LODModels[0].Sections.Num(), NumSections);

			const int32 NumFallbackTriangles = CountTriangles(*Mesh, 0);
			if (PercentTriangles < 1.0f)
			{
				TestNearlyEqual(What + TEXT(": triangles of the fallback mesh"), float(NumFallbackTriangles), NumTriangles * PercentTriangles, NumTriangles * 0.05f);
			}
			else
			{
				TestEqual(What + TEXT(": triangles of the fallback mesh"), NumFallbackTriangles, NumTriangles);
			}
		}
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshBuildPathSettingsTest, "System.SkeletalMeshReduction.BuildPaths.BuildSettings", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshBuildPathSettingsTest::RunTest(const FString& Parameters)
{
	using namespace SkeletalSimplifier::Tests;

	USkeletalMesh* SourceMesh = LoadSourceMesh(*this);
	if (!SourceMesh)
	{
		return false;
	}

	// Each of these has to reach the build, where it changes the built data
	struct FSettingChange
	{
		const TCHAR* Name;
		void (*Apply)(FSkeletalMeshBuildSettings& Settings);
		// The settings to compare with, where those are not the base settings
		void (*ApplyBefore)(FSkeletalMeshBuildSettings& Settings) = nullptr;
	};
	const FSettingChange Changes[] =
	{
		{ TEXT("RecomputeNormals"), [](FSkeletalMeshBuildSettings& Settings) { Settings.bRecomputeNormals = false; } },
		// MikkTSpace computes the tangents whenever it computes the normals
		{ TEXT("RecomputeTangents"), [](FSkeletalMeshBuildSettings& Settings) { Settings.bRecomputeTangents = false; },
			[](FSkeletalMeshBuildSettings& Settings) { Settings.bRecomputeNormals = false; } },
		// Computed tangents differ where the UVs do, which splits the vertices whatever the threshold is
		{ TEXT("ThresholdUV"), [](FSkeletalMeshBuildSettings& Settings) { Settings.ThresholdUV = 10.0f; },
			[](FSkeletalMeshBuildSettings& Settings) { Settings.bRecomputeNormals = false; Settings.bRecomputeTangents = false; } },
		{ TEXT("UseMikkTSpace"), [](FSkeletalMeshBuildSettings& Settings) { Settings.bUseMikkTSpace = false; } },
		{ TEXT("ComputeWeightedNormals"), [](FSkeletalMeshBuildSettings& Settings) { Settings.bComputeWeightedNormals = true; } },
		{ TEXT("ThresholdPosition"), [](FSkeletalMeshBuildSettings& Settings) { Settings.ThresholdPosition = 1.0f; } },
		{ TEXT("ThresholdTangentNormal"), [](FSkeletalMeshBuildSettings& Settings) { Settings.ThresholdTangentNormal = 0.5f; } },
		{ TEXT("BoneInfluenceLimit"), [](FSkeletalMeshBuildSettings& Settings) { Settings.BoneInfluenceLimit = 1; } },
	};

	FSkeletalMeshBuildSettings BaseSettings;
	BaseSettings.bRecomputeNormals = true;
	BaseSettings.bRecomputeTangents = true;
	BaseSettings.bUseMikkTSpace = true;
	BaseSettings.BoneInfluenceLimit = 4; // The limit of the project settings is used for zero

	for (const EMeshBuildPath Path : { EMeshBuildPath::ImportData, EMeshBuildPath::Direct })
	{
		const FString PathName = LexToString(Path);
		TStrongObjectPtr<USkeletalMesh> Mesh(CopyMesh(*SourceMesh, Path, PathName + TEXT("Settings")));
		if (!TestBuildPath(*this, PathName, *Mesh, Path))
		{
			continue;
		}

		// The source mesh has no tangents, and the build always computes those that are missing
		FMeshDescription* MeshDescription = Mesh->GetMeshDescription(0);
		if (!TestNotNull(PathName + TEXT(": LOD 0 has a mesh description"), MeshDescription))
		{
			continue;
		}
		FSkeletalMeshAttributes Attributes(*MeshDescription);
		TVertexInstanceAttributesRef<FVector3f> Tangents = Attributes.GetVertexInstanceTangents();
		TVertexInstanceAttributesRef<float> BinormalSigns = Attributes.GetVertexInstanceBinormalSigns();
		for (const FVertexInstanceID VertexInstanceID : MeshDescription->VertexInstances().GetElementIDs())
		{
			Tangents[VertexInstanceID] = FVector3f(1.0f, 0.0f, 0.0f);
			BinormalSigns[VertexInstanceID] = 1.0f;
		}
		USkeletalMesh::FCommitMeshDescriptionParams CommitParams;
		CommitParams.bUpdateBuildVersion = false;
		Mesh->CommitMeshDescription(0, CommitParams);

		const auto BuildWith = [&Mesh](const FSkeletalMeshBuildSettings& Settings)
		{
			Mesh->GetLODInfo(0)->BuildSettings = Settings;
			return BuildAndHash(*Mesh);
		};

		// The first build may still correct the section data that is part of the key
		BuildWith(BaseSettings);
		const uint64 BaseHash = BuildWith(BaseSettings);
		TestNotEqual(PathName + TEXT(": the build stores data"), BaseHash, uint64(0));
		TestTrue(PathName + TEXT(": has vertices with more than one bone"), CountBonesPerVertex(*Mesh, 0) > 1);

		for (const FSettingChange& Change : Changes)
		{
			FSkeletalMeshBuildSettings Settings = BaseSettings;
			uint64 HashBefore = BaseHash;
			if (Change.ApplyBefore)
			{
				Change.ApplyBefore(Settings);
				HashBefore = BuildWith(Settings);
			}

			Change.Apply(Settings);
			const uint64 Hash = BuildWith(Settings);
			TestNotEqual(FString::Printf(TEXT("%s: stored data with another %s"), *PathName, Change.Name), Hash, uint64(0));
			TestNotEqual(FString::Printf(TEXT("%s: built data with another %s"), *PathName, Change.Name), Hash, HashBefore);

			if (Settings.BoneInfluenceLimit != BaseSettings.BoneInfluenceLimit)
			{
				TestEqual(PathName + TEXT(": bones per vertex with a limit"), CountBonesPerVertex(*Mesh, 0), Settings.BoneInfluenceLimit);
			}
		}

		TestEqual(PathName + TEXT(": built data with the first settings again"), BuildWith(BaseSettings), BaseHash);
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshBuildPathImportedLODsTest, "System.SkeletalMeshReduction.BuildPaths.ImportedLODs", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshBuildPathImportedLODsTest::RunTest(const FString& Parameters)
{
	using namespace SkeletalSimplifier::Tests;

	USkeletalMesh* SourceMesh = LoadSourceMesh(*this);
	if (!SourceMesh)
	{
		return false;
	}

	// LOD 0 and LOD 1 have a mesh of their own, and LOD 2 is reduced from LOD 1
	constexpr int32 NumLODs = 3;
	const FName MorphName("BuildPathMorph");
	const FName ProfileName("BuildPathProfile");

	TArray<TStrongObjectPtr<USkeletalMesh>> Meshes;
	for (const EMeshBuildPath Path : { EMeshBuildPath::ImportData, EMeshBuildPath::Direct })
	{
		const FString PathName = LexToString(Path);
		TStrongObjectPtr<USkeletalMesh> Mesh(CopyMesh(*SourceMesh, Path, PathName + TEXT("ImportedLODs")));
		const int32 NumSourceTriangles = CountTriangles(*Mesh, 0);

		{
			FScopedSkeletalMeshPostEditChange ScopedPostEditChange(Mesh.Get());

			FSkeletalMeshLODInfo ImportedLODInfo;
			ImportedLODInfo.ReductionSettings.NumOfTrianglesPercentage = 1.0f;
			ImportedLODInfo.ReductionSettings.NumOfVertPercentage = 1.0f;
			ImportedLODInfo.ReductionSettings.MaxDeviationPercentage = 0.0f;
			ImportedLODInfo.ReductionSettings.BaseLOD = 1;
			ImportedLODInfo.BuildSettings = Mesh->GetLODInfo(0)->BuildSettings;
			Mesh->AddLODInfo(ImportedLODInfo);
			Mesh->GetImportedModel()->LODModels.Add(new FSkeletalMeshLODModel());

			USkeletalMesh::FCommitMeshDescriptionParams CommitParams;
			CommitParams.bUpdateBuildVersion = false;
			Mesh->CreateMeshDescription(1, CopyTemp(*Mesh->GetMeshDescription(0)));
			Mesh->CommitMeshDescription(1, CommitParams);
		}
		FinishMeshCompilation(*Mesh);

		if (!AddCharacterFeatures(*this, *Mesh, MorphName, ProfileName, 1))
		{
			continue;
		}

		FLODUtilities::RegenerateLOD(Mesh.Get(), GetTargetPlatformManagerRef().GetRunningTargetPlatform(), NumLODs, /*bRegenerateEvenIfImported*/ false, /*bGenerateBaseLOD*/ false);
		FinishMeshCompilation(*Mesh);
		if (!TestEqual(PathName + TEXT(": LOD count"), Mesh->GetLODNum(), NumLODs))
		{
			continue;
		}
		FSkeletalMeshOptimizationSettings& Reduction = Mesh->GetLODInfo(2)->ReductionSettings;
		Reduction.TerminationCriterion = SMTC_NumOfTriangles;
		Reduction.NumOfTrianglesPercentage = 0.5f;
		Reduction.BaseLOD = 1;
		// Only LOD 1 removes a bone, so LOD 2 can only be without it by being reduced from LOD 1
		Mesh->GetLODInfo(2)->BonesToRemove.Empty();

		TestBuiltData(*this, PathName + TEXT(" mesh with imported LODs"), *Mesh, Path);

		const FSkeletalMeshLODModel& LODModel0 = Mesh->GetImportedModel()->LODModels[0];
		TestEqual(PathName + TEXT(": triangles of LOD 0"), CountTriangles(*Mesh, 0), NumSourceTriangles);
		TestFalse(PathName + TEXT(": LOD 0 has the morph target of LOD 1"), LODModel0.MorphTargets.Contains(MorphName));
		TestFalse(PathName + TEXT(": LOD 0 has the skin weight profile of LOD 1"), LODModel0.SkinWeightProfiles.Contains(ProfileName));
		TestFalse(PathName + TEXT(": LOD 0 has the clothing of LOD 1"), LODModel0.HasClothData());

		TestEqual(PathName + TEXT(": triangles of LOD 1"), CountTriangles(*Mesh, 1), NumSourceTriangles);
		TestCharacterFeatures(*this, PathName + TEXT(" LOD 1"), *Mesh, MorphName, ProfileName, 1);

		TestNearlyEqual(PathName + TEXT(": triangles of LOD 2"), float(CountTriangles(*Mesh, 2)), NumSourceTriangles * 0.5f, NumSourceTriangles * 0.05f);
		const FBoneIndexType RemovedBone = FBoneIndexType(Mesh->GetRefSkeleton().FindBoneIndex(Mesh->GetLODInfo(1)->BonesToRemove[0].BoneName));
		TestTrue(PathName + TEXT(": LOD 0 has the bone that LOD 1 removes"), LODModel0.ActiveBoneIndices.Contains(RemovedBone));
		TestFalse(PathName + TEXT(": LOD 2 has the bone that LOD 1 removes"), Mesh->GetImportedModel()->LODModels[2].ActiveBoneIndices.Contains(RemovedBone));
		Meshes.Add(MoveTemp(Mesh));
	}

	// Both builds have to make the same mesh of what isn't reduced
	if (TestEqual(TEXT("Meshes built"), Meshes.Num(), 2))
	{
		for (int32 LODIndex = 0; LODIndex < 2; ++LODIndex)
		{
			const FSkeletalMeshLODModel& ImportDataModel = Meshes[0]->GetImportedModel()->LODModels[LODIndex];
			const FSkeletalMeshLODModel& DirectModel = Meshes[1]->GetImportedModel()->LODModels[LODIndex];
			if (TestEqual(FString::Printf(TEXT("LOD %d: sections of both builds"), LODIndex), DirectModel.Sections.Num(), ImportDataModel.Sections.Num()))
			{
				for (int32 SectionIndex = 0; SectionIndex < DirectModel.Sections.Num(); ++SectionIndex)
				{
					const FString What = FString::Printf(TEXT("LOD %d section %d of both builds"), LODIndex, SectionIndex);
					TestEqual(What + TEXT(": triangles"), DirectModel.Sections[SectionIndex].NumTriangles, ImportDataModel.Sections[SectionIndex].NumTriangles);
					TestEqual(What + TEXT(": material"), DirectModel.Sections[SectionIndex].MaterialIndex, ImportDataModel.Sections[SectionIndex].MaterialIndex);
				}
			}
			TestTrue(FString::Printf(TEXT("LOD %d: bones of both builds"), LODIndex), DirectModel.ActiveBoneIndices == ImportDataModel.ActiveBoneIndices);
		}
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
