// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Animation/SkinWeightProfileManager.h"
#include "AssetCompilingManager.h"
#include "ContentStreaming.h"
#include "Engine/SkeletalMesh.h"
#include "HAL/IConsoleManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkinWeightProfile.h"
#include "Rendering/SkinWeightProfileDefaults.h"
#include "RenderingThread.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

#if WITH_DEV_AUTOMATION_TESTS

/** A mesh with the profiles "NotDefault" and "Default". Its last LOD has one vertex, and "Default" is the default from that LOD on. */
class FSkinWeightProfileTestMesh
{
public:
	explicit FSkinWeightProfileTestMesh(int32 NumLODs)
		: Mesh(NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient))
		, Stack(FName("Default"))
	{
		TArray<FSkinWeightProfileInfo>& Profiles = Mesh->GetSkinWeightProfiles();
		Profiles.SetNum(2);
		Profiles[0].Name = "NotDefault";
		Profiles[1].Name = "Default";
		Profiles[1].DefaultProfile.Default = true;
		Profiles[1].DefaultProfileFromLODIndex.Default = NumLODs - 1;

		Mesh->AllocateResourceForRendering();
		FSkeletalMeshRenderData* RenderData = Mesh->GetResourceForRendering();
		for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
		{
			RenderData->LODRenderData.Add(MakeRefCount<FSkeletalMeshLODRenderData>());
		}

		FSkinWeightInfo BaseWeights;
		FMemory::Memzero(BaseWeights);
		BaseWeights.InfluenceBones[0] = 1;
		BaseWeights.InfluenceWeights[0] = MAX_uint16;

		FSkinWeightVertexBuffer& Base = GetLOD().SkinWeightVertexBuffer;
		Base.SetNeedsCPUAccess(true);
		Base.SetMaxBoneInfluences(4);
		Base = TArray<FSkinWeightInfo>{ BaseWeights };

		GetProfilesData().Init(&Base);
		AddWeights("NotDefault", 3);
		AddWeights("Default", 2);
	}

	~FSkinWeightProfileTestMesh()
	{
		GetProfilesData().ClearDefaultProfileStack();
		GetProfilesData().ReleaseResources();
		FlushRenderingCommands();
		Mesh->MarkAsGarbage();
	}

	FSkeletalMeshLODRenderData& GetLOD() const { return Mesh->GetResourceForRendering()->LODRenderData.Last(); }
	FSkinWeightProfilesData& GetProfilesData() const { return GetLOD().SkinWeightProfilesData; }
	FBoneIndexType GetBaseBone() const { return GetLOD().SkinWeightVertexBuffer.GetVertexSkinWeights(0).InfluenceBones[0]; }

	USkeletalMesh* Mesh;
	const FSkinWeightProfileStack Stack;

private:
	void AddWeights(FName ProfileName, uint8 Bone)
	{
		FRuntimeSkinWeightProfileData& Profile = GetProfilesData().AddOverrideData(ProfileName);
		Profile.NumWeightsPerVertex = 4;
		Profile.BoneIDs = { Bone, 0, 0, 0 };
		Profile.BoneWeights = { 255, 0, 0, 0 };
		Profile.VertexIndexToInfluenceOffset.Add(0, 0);
	}
};

/** Meshes that load on other threads read the default profile variables, so nothing may load while a test changes them. */
static void FinishSkeletalMeshLoads()
{
	FlushAsyncLoading();
	FAssetCompilingManager::Get().FinishAllCompilation();
	if (IStreamingManager::Get_Concurrent())
	{
		IStreamingManager::Get().BlockTillAllRequestsFinished();
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSkinWeightProfileDefaultsTest,
	"System.Engine.SkinWeightProfile.Defaults",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FSkinWeightProfileDefaultsTest::RunTest(const FString& Parameters)
{
	using FDefaults = FSkinWeightProfileDefaults;

	IConsoleVariable* AllowCPU = IConsoleManager::Get().FindConsoleVariable(TEXT("r.SkinWeightProfile.AllowCPU"));
	if (!TestNotNull(TEXT("The variable that allows the CPU copy exists"), AllowCPU))
	{
		return false;
	}

	FinishSkeletalMeshLoads();

	// Without the CPU copy of the base weights, a buffer needs a readback from the GPU
	const FName TestTag("SkinWeightProfileDefaultsTest");
	AllowCPU->Set(1, ECVF_SetByTemp, TestTag);
	ON_SCOPE_EXIT
	{
		AllowCPU->Unset(ECVF_SetByTemp, TestTag);
	};
	// A value that was typed in the console wins over this
	if (!TestEqual(TEXT("The CPU copy is turned on"), AllowCPU->GetInt(), 1))
	{
		return false;
	}

	// The variables are set directly, because setting the console variables changes every loaded mesh.
	TGuardValue<int32> ModeGuard(GSkinWeightProfilesLoadByDefaultMode, 3);
	TGuardValue<int32> DefaultLODGuard(GSkinWeightProfilesDefaultLODOverride, -1);
	TGuardValue<int32> AllowedLODGuard(GSkinWeightProfilesAllowedFromLOD, -1);

	const FSkinWeightProfileTestMesh TestMesh(3);
	USkeletalMesh& Mesh = *TestMesh.Mesh;
	const FSkinWeightProfileStack& Stack = TestMesh.Stack;
	FSkinWeightProfilesData& ProfilesData = TestMesh.GetProfilesData();
	const TArray<FSkinWeightProfileInfo>& Profiles = Mesh.GetSkinWeightProfiles();

	TestEqual(TEXT("Below the LOD of the profile"), FDefaults::FindDefaultProfile(Profiles, 1), static_cast<int32>(INDEX_NONE));
	TestEqual(TEXT("From the LOD of the profile on"), FDefaults::FindDefaultProfile(Profiles, 2), 1);
	{
		TGuardValue<int32> Guard(GSkinWeightProfilesDefaultLODOverride, 1);
		TestEqual(TEXT("From the overridden LOD on"), FDefaults::FindDefaultProfile(Profiles, 1), 1);
		TestEqual(TEXT("Below the overridden LOD"), FDefaults::FindDefaultProfile(Profiles, 0), static_cast<int32>(INDEX_NONE));
	}
	{
		TGuardValue<int32> Guard(GSkinWeightProfilesAllowedFromLOD, 3);
		TestEqual(TEXT("Below the first LOD with profiles"), FDefaults::FindDefaultProfile(Profiles, 2), static_cast<int32>(INDEX_NONE));
		TestEqual(TEXT("From the first LOD with profiles on"), FDefaults::FindDefaultProfile(Profiles, 3), 1);
	}

	{
		TGuardValue<int32> Guard(GSkinWeightProfilesLoadByDefaultMode, -1);
		Mesh.SetSkinWeightProfilesData(2, ProfilesData);
		FDefaults::SetDynamicProfile(Mesh, ProfilesData, 2, true);
		TestFalse(TEXT("Nothing is set while the mode is off"), ProfilesData.IsDefaultOverridden());
	}

	Mesh.SetSkinWeightProfilesData(1, ProfilesData);
	TestFalse(TEXT("Nothing is set for a LOD without a default profile"), ProfilesData.IsDefaultOverridden());

	Mesh.SetSkinWeightProfilesData(2, ProfilesData);
	TestTrue(TEXT("The default profile is set"), ProfilesData.GetDefaultProfileStack() == Stack);
	TestNotNull(TEXT("The default profile has a buffer"), ProfilesData.GetDefaultOverrideBuffer());

	FDefaults::ClearDynamicProfile(Mesh, ProfilesData);
	TestFalse(TEXT("The default profile is cleared"), ProfilesData.IsDefaultOverridden());

	// After loading, a profile that already has a buffer is used at once
	ProfilesData.ReleaseResources();
	const FSkinWeightVertexBuffer* Buffer = TestMesh.GetLOD().GetSkinWeightProfileVertexBuffer(Stack);
	TestNotNull(TEXT("The profile has a buffer"), Buffer);
	FDefaults::SetDynamicProfile(Mesh, ProfilesData, 2);
	TestTrue(TEXT("The existing buffer is used"), ProfilesData.GetDefaultOverrideBuffer() == Buffer);

	FDefaults::ClearDynamicProfile(Mesh, ProfilesData);
	ProfilesData.ReleaseResources();

	// A profile without a buffer is requested, and used once the manager sees its buffer
	if (FSkinWeightProfileManager* Manager = FSkinWeightProfileManager::Get(GWorld))
	{
		FDefaults::SetDynamicProfile(Mesh, ProfilesData, 2);
		TestFalse(TEXT("A requested profile is not used yet"), ProfilesData.IsDefaultOverridden());

		Buffer = TestMesh.GetLOD().GetSkinWeightProfileVertexBuffer(Stack);
		Manager->DoTick(0.0f, ENamedThreads::GameThread, nullptr);
		TestTrue(TEXT("A requested profile is used once it is ready"), ProfilesData.GetDefaultProfileStack() == Stack);
		TestTrue(TEXT("The buffer of the request is used"), Buffer && ProfilesData.GetDefaultOverrideBuffer() == Buffer);
		Manager->CancelSkinWeightProfileRequest(&Mesh);
	}
	else
	{
		AddInfo(TEXT("There is no world with a skin weight profile manager, so requesting a profile is not tested."));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSkinWeightProfileConsoleVariablesTest,
	"System.Engine.SkinWeightProfile.ConsoleVariables",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FSkinWeightProfileConsoleVariablesTest::RunTest(const FString& Parameters)
{
	FinishSkeletalMeshLoads();

	const FSkinWeightProfileTestMesh TestMesh(MAX_MESH_LOD_COUNT);
	FSkinWeightProfilesData& ProfilesData = TestMesh.GetProfilesData();
	ProfilesData.CreateDefaultOverrideBuffer("Default", "FSkinWeightProfileConsoleVariablesTest");
	const FSkinWeightVertexBuffer* Buffer = ProfilesData.GetDefaultOverrideBuffer();
	TestNotNull(TEXT("The profile has a buffer"), Buffer);

	IConsoleVariable& Mode = *CVarSkinWeightsLoadByDefaultMode;
	const FName TestTag("SkinWeightProfileConsoleVariablesTest");
	{
		// Setting the mode changes every loaded mesh. Only the last LOD may use a profile, which other meshes hardly ever have.
		TGuardValue<int32> DefaultLODGuard(GSkinWeightProfilesDefaultLODOverride, -1);
		TGuardValue<int32> AllowedLODGuard(GSkinWeightProfilesAllowedFromLOD, MAX_MESH_LOD_COUNT - 1);

#if WITH_EDITOR
		// Clearing a profile keeps its buffer in the editor only, elsewhere the profile would be requested again
		ProfilesData.ClearDefaultProfileStack();
		Mode.Set(3, ECVF_SetByTemp, TestTag);
		TestTrue(TEXT("The dynamic mode sets the default profile"), ProfilesData.GetDefaultProfileStack() == TestMesh.Stack);
		TestTrue(TEXT("The dynamic mode uses the existing buffer"), ProfilesData.GetDefaultOverrideBuffer() == Buffer);
#endif

		Mode.Set(2, ECVF_SetByTemp, TestTag);
		TestFalse(TEXT("Turning the dynamic mode off clears the default profile"), ProfilesData.IsDefaultOverridden());
		TestNull(TEXT("Turning the dynamic mode off goes back to the base buffer"), ProfilesData.GetDefaultOverrideBuffer());
	}
	Mode.Unset(ECVF_SetByTemp, TestTag);
	return true;
}

#if !WITH_EDITOR
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSkinWeightProfileStaticDefaultsTest,
	"System.Engine.SkinWeightProfile.StaticDefaults",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FSkinWeightProfileStaticDefaultsTest::RunTest(const FString& Parameters)
{
	using FDefaults = FSkinWeightProfileDefaults;

	FinishSkeletalMeshLoads();

	TGuardValue<int32> ModeGuard(GSkinWeightProfilesLoadByDefaultMode, 1);
	TGuardValue<int32> DefaultLODGuard(GSkinWeightProfilesDefaultLODOverride, -1);
	TGuardValue<int32> AllowedLODGuard(GSkinWeightProfilesAllowedFromLOD, -1);
	TGuardValue<FDefaults::FOnPickOverrideSkinWeightProfile> PickGuard(FDefaults::OnPickOverrideSkinWeightProfile, FDefaults::FOnPickOverrideSkinWeightProfile());

	{
		const FSkinWeightProfileTestMesh TestMesh(3);
		USkeletalMesh& Mesh = *TestMesh.Mesh;
		FSkinWeightProfilesData& ProfilesData = TestMesh.GetProfilesData();

		Mesh.SetSkinWeightProfilesData(1, ProfilesData);
		TestFalse(TEXT("A LOD without a default profile keeps its weights"), ProfilesData.IsStaticOverridden());

		Mesh.SetSkinWeightProfilesData(2, ProfilesData);
		TestTrue(TEXT("The base buffer is overridden"), ProfilesData.IsStaticOverridden());
		TestEqual(TEXT("The base buffer has the weights of the default profile"), static_cast<int32>(TestMesh.GetBaseBone()), 2);

		// No other profile can be used now. Setting one logs an error once, clearing one logs an error every time.
		AddExpectedError(TEXT("cannot set any other skin weight profile"), EAutomationExpectedErrorFlags::Contains, 1);
		AddExpectedError(TEXT("cannot clear the skin weight profile"), EAutomationExpectedErrorFlags::Contains, 1);
		TGuardValue<int32> DynamicGuard(GSkinWeightProfilesLoadByDefaultMode, 3);
		FDefaults::SetDynamicProfile(Mesh, ProfilesData, 2);
		FDefaults::SetDynamicProfile(Mesh, ProfilesData, 2);
		TestNull(TEXT("Other profiles get no buffer"), TestMesh.GetLOD().GetSkinWeightProfileVertexBuffer(FSkinWeightProfileStack(FName("NotDefault"))));
		FDefaults::ClearDynamicProfile(Mesh, ProfilesData);
		TestTrue(TEXT("The base buffer stays overridden"), ProfilesData.IsStaticOverridden() && ProfilesData.GetDefaultProfileStack() == TestMesh.Stack);
	}

	{
		FDefaults::OnPickOverrideSkinWeightProfile.BindLambda([](const USkeletalMesh*, TArrayView<const FSkinWeightProfileInfo>, int32 LODIndex)
		{
			return LODIndex == 1 ? 0 : static_cast<int32>(INDEX_NONE);
		});

		const FSkinWeightProfileTestMesh TestMesh(3);
		FSkinWeightProfilesData& ProfilesData = TestMesh.GetProfilesData();

		TestMesh.Mesh->SetSkinWeightProfilesData(2, ProfilesData);
		TestFalse(TEXT("The game can pick no profile"), ProfilesData.IsStaticOverridden());

		{
			TGuardValue<int32> Guard(GSkinWeightProfilesAllowedFromLOD, 2);
			TestMesh.Mesh->SetSkinWeightProfilesData(1, ProfilesData);
			TestFalse(TEXT("The game is not asked below the first LOD with profiles"), ProfilesData.IsStaticOverridden());
		}

		TestMesh.Mesh->SetSkinWeightProfilesData(1, ProfilesData);
		TestTrue(TEXT("The game picks the profile"), ProfilesData.IsStaticOverridden());
		TestEqual(TEXT("The base buffer has the weights of the picked profile"), static_cast<int32>(TestMesh.GetBaseBone()), 3);
	}
	return true;
}
#endif // !WITH_EDITOR

#endif // WITH_DEV_AUTOMATION_TESTS
