// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Rendering/SkinWeightProfileDefaults.h"

#include "Animation/SkinWeightProfileManager.h"
#include "Components/SkinnedMeshComponent.h"
#include "ContentStreaming.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "EngineLogs.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkinWeightProfile.h"
#include "SkinnedMeshComponentScopes.h"
#include "UObject/UObjectIterator.h"

#if !WITH_EDITOR
#include "Engine/GameEngine.h"
#endif

class FSkinnedMeshComponentUpdateSkinWeightsContext
{
public:
	FSkinnedMeshComponentUpdateSkinWeightsContext(USkinnedAsset* InSkinnedAsset)
	{
		for (TObjectIterator<USkinnedMeshComponent> It; It; ++It)
		{
			if (It->GetSkinnedAsset() == InSkinnedAsset)
			{
				checkf(!It->IsUnreachable(), TEXT("%s"), *It->GetFullName());

				if (It->IsRenderStateCreated())
				{
					check(It->IsRegistered());
					MeshComponents.Add(*It);
				}
			}
		}
	}

	~FSkinnedMeshComponentUpdateSkinWeightsContext()
	{
		for (USkinnedMeshComponent* Component : MeshComponents)
		{
			if (Component->IsRegistered())
			{
				Component->UpdateSkinWeightOverrideBuffer();
			}
		}
	}

private:
	TArray<USkinnedMeshComponent*> MeshComponents;
};

static void OnDefaultProfileCVarsChanged(IConsoleVariable* Variable)
{
	if (GSkinWeightProfilesLoadByDefaultMode >= 0)
	{
		const bool bClearBuffer = GSkinWeightProfilesLoadByDefaultMode == 2 || GSkinWeightProfilesLoadByDefaultMode == 0;
		const bool bSetBuffer = GSkinWeightProfilesLoadByDefaultMode == 3;

		if (bClearBuffer || bSetBuffer)
		{
			// Make sure no pending skeletal mesh LOD updates
			if (IStreamingManager::Get_Concurrent() && IStreamingManager::Get().IsRenderAssetStreamingEnabled(EStreamableRenderAssetType::SkeletalMesh))
			{
				IStreamingManager::Get().GetRenderAssetStreamingManager().BlockTillAllRequestsFinished();
			}

			for (TObjectIterator<USkeletalMesh> It; It; ++It)
			{
				if (FSkeletalMeshRenderData* RenderData = It->GetResourceForRendering())
				{
					FSkinnedMeshComponentRecreateRenderStateContext RecreateState(*It);
					for (int32 LODIndex = 0; LODIndex < RenderData->LODRenderData.Num(); ++LODIndex)
					{
						FSkinWeightProfilesData& ProfilesData = RenderData->LODRenderData[LODIndex].SkinWeightProfilesData;
						FSkinWeightProfileDefaults::ClearDynamicProfile(**It, ProfilesData);
						if (bSetBuffer)
						{
							FSkinWeightProfileDefaults::SetDynamicProfile(**It, ProfilesData, LODIndex);
						}
					}
				}
			}
		}
	}
}

int32 GSkinWeightProfilesLoadByDefaultMode = -1;
FAutoConsoleVariableRef CVarSkinWeightsLoadByDefaultMode(
	TEXT("r.SkinWeightProfile.LoadByDefaultMode"),
	GSkinWeightProfilesLoadByDefaultMode,
	TEXT("Enables/disables run-time optimization to override the original skin weights with a profile designated as the default to replace it. Can be used to optimize memory for specific platforms or devices")
	TEXT("-1 = disabled")
	TEXT("0 = static disabled")
	TEXT("1 = static enabled")
	TEXT("2 = dynamic disabled")
	TEXT("3 = dynamic enabled"),
	FConsoleVariableDelegate::CreateStatic(&OnDefaultProfileCVarsChanged),
	ECVF_Default
);

int32 GSkinWeightProfilesDefaultLODOverride = -1;
FAutoConsoleVariableRef CVarSkinWeightProfilesDefaultLODOverride(
	TEXT("r.SkinWeightProfile.DefaultLODOverride"),
	GSkinWeightProfilesDefaultLODOverride,
	TEXT("Override LOD index from which on the default Skin Weight Profile should override the Skeletal Mesh's default Skin Weights"),
	FConsoleVariableDelegate::CreateStatic(&OnDefaultProfileCVarsChanged),
	ECVF_Scalability
);

int32 GSkinWeightProfilesAllowedFromLOD = -1;
static FAutoConsoleVariableRef CVarSkinWeightProfilesAllowedFromLOD(
	TEXT("r.SkinWeightProfile.AllowedFromLOD"),
	GSkinWeightProfilesAllowedFromLOD,
	TEXT("Override LOD index from which on the Skin Weight Profile can be applied"),
	FConsoleVariableDelegate::CreateStatic(&OnDefaultProfileCVarsChanged),
	ECVF_Scalability
);

/** Redirection for old CVars **/

static FAutoConsoleVariableDeprecated CVarSkinWeightProfilesAllowedFromLODDeprecated(
	TEXT("a.SkinWeightProfile.AllowedFromLOD"),
	TEXT("r.SkinWeightProfile.AllowedFromLOD"),
	TEXT("5.8"),
	EShadowCVarBehavior::Warn,
	EShadowCVarBehavior::Ensure,
	TEXT("Use r.SkinWeightProfile.AllowedFromLOD instead")
);

static FAutoConsoleVariableDeprecated CVarSkinWeightProfilesDefaultLODOverrideDeprecated(
	TEXT("a.SkinWeightProfile.DefaultLODOverride"),
	TEXT("r.SkinWeightProfile.DefaultLODOverride"),
	TEXT("5.8"),
	EShadowCVarBehavior::Warn,
	EShadowCVarBehavior::Ensure,
	TEXT("Use r.SkinWeightProfile.DefaultLODOverride instead")
);

static FAutoConsoleVariableDeprecated CVarSkinWeightsLoadByDefaultModeDeprecated(
	TEXT("a.SkinWeightProfile.LoadByDefaultMode"),
	TEXT("r.SkinWeightProfile.LoadByDefaultMode"),
	TEXT("5.8"),
	EShadowCVarBehavior::Warn,
	EShadowCVarBehavior::Ensure,
	TEXT("Use r.SkinWeightProfile.LoadByDefaultMode instead")
);

/** End redirection for old CVars **/

FSkinWeightProfileDefaults::FOnPickOverrideSkinWeightProfile FSkinWeightProfileDefaults::OnPickOverrideSkinWeightProfile;

int32 FSkinWeightProfileDefaults::FindDefaultProfile(TConstArrayView<FSkinWeightProfileInfo> Profiles, int32 LODIndex)
{
	// Setup to not apply any skin weight profiles at this LOD level
	if (LODIndex < GSkinWeightProfilesAllowedFromLOD)
	{
		return INDEX_NONE;
	}

	return Profiles.IndexOfByPredicate([LODIndex](const FSkinWeightProfileInfo& ProfileInfo)
	{
		// In case the default LOD index has been overridden check against that
		const int32 FromLODIndex = GSkinWeightProfilesDefaultLODOverride >= 0 ? GSkinWeightProfilesDefaultLODOverride : ProfileInfo.DefaultProfileFromLODIndex.Default;
		return ProfileInfo.DefaultProfile.Default && LODIndex >= FromLODIndex;
	});
}

#if !WITH_EDITOR
void FSkinWeightProfileDefaults::OverrideBaseBuffer(const USkeletalMesh& Mesh, FSkinWeightProfilesData& ProfilesData, int32 LODIndex)
{
	if (GSkinWeightProfilesLoadByDefaultMode != 1)
	{
		return;
	}

	const TArray<FSkinWeightProfileInfo>& Profiles = Mesh.GetSkinWeightProfiles();

	int32 DefaultProfileIndex = INDEX_NONE;
	if (!OnPickOverrideSkinWeightProfile.IsBound())
	{
		DefaultProfileIndex = FindDefaultProfile(Profiles, LODIndex);
	}
	else if (LODIndex >= GSkinWeightProfilesAllowedFromLOD)
	{
		DefaultProfileIndex = OnPickOverrideSkinWeightProfile.Execute(&Mesh, MakeArrayView(Profiles), LODIndex);
	}

	if (DefaultProfileIndex != INDEX_NONE)
	{
		ProfilesData.OverrideBaseBuffer(Profiles[DefaultProfileIndex].Name);
	}
}
#endif

void FSkinWeightProfileDefaults::SetDynamicProfile(USkeletalMesh& Mesh, FSkinWeightProfilesData& ProfilesData, int32 LODIndex, bool bSerialization)
{
	if (ProfilesData.IsStaticOverridden())
	{
		if (ProfilesData.ShouldEmitOverrideWarning())
		{
			UE_LOGF(LogSkeletalMesh, Error, "[%ls] Skeletal Mesh has overridden the default Skin Weights buffer during serialization, cannot set any other skin weight profile.", *Mesh.GetName());
		}
		return;
	}

	if (GSkinWeightProfilesLoadByDefaultMode != 3 || ProfilesData.GetDefaultOverrideBuffer())
	{
		return;
	}

	const TArray<FSkinWeightProfileInfo>& Profiles = Mesh.GetSkinWeightProfiles();
	const int32 DefaultProfileIndex = FindDefaultProfile(Profiles, LODIndex);
	if (DefaultProfileIndex == INDEX_NONE)
	{
		return;
	}

	const FName ProfileName = Profiles[DefaultProfileIndex].Name;
	const FSkinWeightProfileStack ProfileStack(ProfileName);
	if (ProfilesData.GetOverrideBuffer(ProfileStack))
	{
		ProfilesData.SetDefaultProfileStack(ProfileStack);
	}
	else if (bSerialization)
	{
		// During serialization the CPU copy of the weights should still be available
		if (ProfilesData.ContainsProfile(ProfileName))
		{
			FSkinnedMeshComponentUpdateSkinWeightsContext Context(&Mesh);
			ProfilesData.CreateDefaultOverrideBuffer(ProfileName, FName(USkinnedAsset::GetLODPathName(&Mesh, LODIndex)));
		}
	}
	else
	{
		FRequestFinished Callback = [DataPtr = &ProfilesData](TWeakObjectPtr<USkeletalMesh> WeakMesh, FSkinWeightProfileStack RequestedStack)
		{
			if (WeakMesh.IsValid())
			{
				FSkinnedMeshComponentRecreateRenderStateContext RecreateState(WeakMesh.Get());
				DataPtr->SetDefaultProfileStack(RequestedStack);
			}
		};

		UWorld* World = nullptr;
#if WITH_EDITOR
		World = GWorld;
#else
		if (UGameEngine* GameEngine = Cast<UGameEngine>(GEngine))
		{
			World = GameEngine->GetGameWorld();
		}
#endif

		if (World)
		{
			if (FSkinWeightProfileManager* Manager = FSkinWeightProfileManager::Get(World))
			{
				Manager->RequestSkinWeightProfileStack(ProfileStack, &Mesh, &Mesh, Callback, LODIndex);
			}
		}
	}
}

void FSkinWeightProfileDefaults::ClearDynamicProfile(const USkeletalMesh& Mesh, FSkinWeightProfilesData& ProfilesData)
{
	if (ProfilesData.IsStaticOverridden())
	{
		UE_LOGF(LogSkeletalMesh, Error, "[%ls] Skeletal Mesh has overridden the default Skin Weights buffer during serialization, cannot clear the skin weight profile.", *Mesh.GetName());
		return;
	}

	ProfilesData.ClearDefaultProfileStack();
}
