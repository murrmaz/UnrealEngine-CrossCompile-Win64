// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshBuild/StaticMeshBuildEvents.h"

#if WITH_EDITOR

#include "AI/Navigation/NavCollisionBase.h"
#include "Async/Async.h"
#include "Engine/StaticMeshMinLODSettings.h"
#include "Engine/StaticMeshSourceData.h"
#include "EngineLogs.h"
#include "Framework/Docking/TabManager.h"
#include "Framework/Notifications/NotificationManager.h"
#include "Logging/MessageLog.h"
#include "Logging/TokenizedMessage.h"
#include "MaterialSlotNames.h"
#include "MeshBudgetProjectSettings.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/DataDrivenPlatformInfoRegistry.h"
#include "Misc/UObjectToken.h"
#include "Modules/ModuleManager.h"
#include "PerQualityLevelProperties.h"
#include "PhysicsEngine/BodySetup.h"
#include "PlatformInfo.h"
#include "RawMesh.h"
#include "RHI.h"
#include "StaticMeshBuild/StaticMeshDerivedDataKey.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineData.h"
#include "StaticMeshResources.h"
#include "Tasks/Task.h"
#include "UObject/ObjectVersion.h"
#include "UObject/Package.h"
#include "UObject/ReleaseObjectVersion.h"
#include "UObject/StrongObjectPtr.h"
#include "Widgets/Notifications/SNotificationList.h"

// Same namespace as when this code lived in StaticMesh.cpp, so the localization keys of the load messages don't change.
#define LOCTEXT_NAMESPACE "StaticMesh"

/** Fixes up static meshes that were imported with sections that had zero triangles. */
static void FixupZeroTriangleSections(UStaticMesh& Mesh)
{
	FStaticMeshRenderData& RenderData = *Mesh.GetRenderData();
	FMeshSectionInfoMap& SectionInfoMap = Mesh.GetSectionInfoMap();
	TArray<FStaticMaterial>& StaticMaterials = Mesh.GetStaticMaterials();

	if (RenderData.MaterialIndexToImportIndex.Num() > 0 && RenderData.LODResources.Num())
	{
		TArray<int32> MaterialMap;
		FMeshSectionInfoMap NewSectionInfoMap;

		// Iterate over all sections of all LODs and identify all material indices that need to be remapped.
		for (int32 LODIndex = 0; LODIndex < RenderData.LODResources.Num(); ++ LODIndex)
		{
			FStaticMeshLODResources& LOD = RenderData.LODResources[LODIndex];
			int32 NumSections = LOD.Sections.Num();

			for (int32 SectionIndex = 0; SectionIndex < NumSections; ++SectionIndex)
			{
				FMeshSectionInfo DefaultSectionInfo(SectionIndex);
				if (RenderData.MaterialIndexToImportIndex.IsValidIndex(SectionIndex))
				{
					int32 ImportIndex = RenderData.MaterialIndexToImportIndex[SectionIndex];
					FMeshSectionInfo SectionInfo = SectionInfoMap.Get(LODIndex, ImportIndex);
					int32 OriginalMaterialIndex = SectionInfo.MaterialIndex;

					// If import index == material index, remap it.
					if (SectionInfo.MaterialIndex == ImportIndex)
					{
						SectionInfo.MaterialIndex = SectionIndex;
					}

					// Update the material mapping table.
					while (SectionInfo.MaterialIndex >= MaterialMap.Num())
					{
						MaterialMap.Add(INDEX_NONE);
					}
					if (SectionInfo.MaterialIndex >= 0)
					{
						MaterialMap[SectionInfo.MaterialIndex] = OriginalMaterialIndex;
					}

					// Update the new section info map if needed.
					if (SectionInfo != DefaultSectionInfo)
					{
						NewSectionInfoMap.Set(LODIndex, SectionIndex, SectionInfo);
					}
				}
			}
		}

		// Compact the materials array.
		for (int32 i = RenderData.LODResources[0].Sections.Num(); i < MaterialMap.Num(); ++i)
		{
			if (MaterialMap[i] == INDEX_NONE)
			{
				int32 NextValidIndex = i+1;
				for (; NextValidIndex < MaterialMap.Num(); ++NextValidIndex)
				{
					if (MaterialMap[NextValidIndex] != INDEX_NONE)
					{
						break;
					}
				}
				if (MaterialMap.IsValidIndex(NextValidIndex))
				{
					MaterialMap[i] = MaterialMap[NextValidIndex];
					for (TMap<uint32,FMeshSectionInfo>::TIterator It(NewSectionInfoMap.Map); It; ++It)
					{
						FMeshSectionInfo& SectionInfo = It.Value();
						if (SectionInfo.MaterialIndex == NextValidIndex)
						{
							SectionInfo.MaterialIndex = i;
						}
					}
				}
				MaterialMap.RemoveAt(i, NextValidIndex - i);
			}
		}

		SectionInfoMap.Clear();
		SectionInfoMap.CopyFrom(NewSectionInfoMap);

		// Check if we need to remap materials.
		bool bRemapMaterials = false;
		for (int32 MaterialIndex = 0; MaterialIndex < MaterialMap.Num(); ++MaterialIndex)
		{
			if (MaterialMap[MaterialIndex] != MaterialIndex)
			{
				bRemapMaterials = true;
				break;
			}
		}

		// Remap the materials array if needed.
		if (bRemapMaterials)
		{
			TArray<FStaticMaterial> OldMaterials;
			Exchange(StaticMaterials,OldMaterials);
			StaticMaterials.Empty(MaterialMap.Num());
			for (int32 MaterialIndex = 0; MaterialIndex < MaterialMap.Num(); ++MaterialIndex)
			{
				FStaticMaterial StaticMaterial;
				int32 OldMaterialIndex = MaterialMap[MaterialIndex];
				if (OldMaterials.IsValidIndex(OldMaterialIndex))
				{
					StaticMaterial = OldMaterials[OldMaterialIndex];
				}
				StaticMaterials.Add(StaticMaterial);
			}
		}
	}
	else
	{
		int32 FoundMaxMaterialIndex = -1;
		TSet<int32> DiscoveredMaterialIndices;

		// Find the maximum material index that is used by the mesh
		// Also keep track of which materials are actually used in the array
		for(int32 LODIndex = 0; LODIndex < RenderData.LODResources.Num(); ++LODIndex)
		{
			if (RenderData.LODResources.IsValidIndex(LODIndex))
			{
				FStaticMeshLODResources& LOD = RenderData.LODResources[LODIndex];
				int32 NumSections = LOD.Sections.Num();
				for (int32 SectionIndex = 0; SectionIndex < NumSections; ++SectionIndex)
				{
					FMeshSectionInfo Info = SectionInfoMap.Get(LODIndex, SectionIndex);
					if(Info.MaterialIndex > FoundMaxMaterialIndex)
					{
						FoundMaxMaterialIndex = Info.MaterialIndex;
					}

					DiscoveredMaterialIndices.Add(Info.MaterialIndex);
				}
			}
		}

		// NULL references to materials in indices that are not used by any LOD.
		// This is to fix up an import bug which caused more materials to be added to this array than needed.
		for ( int32 MaterialIdx = 0; MaterialIdx < StaticMaterials.Num(); ++MaterialIdx )
		{
			if ( !DiscoveredMaterialIndices.Contains(MaterialIdx) )
			{
				// Materials that are not used by any LOD resource should not be in this array.
				StaticMaterials[MaterialIdx].MaterialInterface = nullptr;
			}
		}

		// Remove entries at the end of the materials array.
		if (StaticMaterials.Num() > (FoundMaxMaterialIndex + 1))
		{
			StaticMaterials.RemoveAt(FoundMaxMaterialIndex+1, StaticMaterials.Num() - FoundMaxMaterialIndex - 1);
		}
	}
}

void FStaticMeshBuildEvents::CheckForMissingShaderModels()
{
#if PLATFORM_WINDOWS || PLATFORM_LINUX
	static bool bWarnedAboutMissingShaderModel = false;
	if (GIsEditor && GetOwner().IsNaniteEnabled() && !bWarnedAboutMissingShaderModel)
	{
		auto CopySM6Format = [](const TCHAR* ShaderFormatName, const TArray<FString>& SrcArray, TArray<FString>& DstArray)
		{
			if (SrcArray.Contains(ShaderFormatName))
			{
				DstArray.AddUnique(ShaderFormatName);
			}
		};

		TArray<FString> D3D11TargetedShaderFormats;
		TArray<FString> D3D12TargetedShaderFormats;
		TArray<FString> WindowsVulkanTargetedShaderFormats;
		TArray<FString> WindowsTargetedRHIs;
		TArray<FString> LinuxVulkanTargetedShaderFormats;
		TArray<FString> LinuxTargetedRHIs;

#if PLATFORM_WINDOWS
		// Gather all Windows shader format settings
		{
			GConfig->GetArray(TEXT("/Script/WindowsTargetPlatform.WindowsTargetSettings"), TEXT("TargetedRHIs"), WindowsTargetedRHIs, GEngineIni);

			// If using Vulkan in Windows, warn about Vulkan settings
			if (IsVulkanPlatform(GMaxRHIShaderPlatform))
			{
				GConfig->GetArray(TEXT("/Script/WindowsTargetPlatform.WindowsTargetSettings"), TEXT("VulkanTargetedShaderFormats"), WindowsVulkanTargetedShaderFormats, GEngineIni);
				CopySM6Format(TEXT("SF_VULKAN_SM6"), WindowsTargetedRHIs, WindowsVulkanTargetedShaderFormats);
			}
			else
			{
				GConfig->GetArray(TEXT("/Script/WindowsTargetPlatform.WindowsTargetSettings"), TEXT("D3D11TargetedShaderFormats"), D3D11TargetedShaderFormats, GEngineIni);
				GConfig->GetArray(TEXT("/Script/WindowsTargetPlatform.WindowsTargetSettings"), TEXT("D3D12TargetedShaderFormats"), D3D12TargetedShaderFormats, GEngineIni);
				CopySM6Format(TEXT("PCD3D_SM6"), WindowsTargetedRHIs, D3D12TargetedShaderFormats);
			}
		}
#elif PLATFORM_LINUX
		// Gather all Linux shader format settings
		GConfig->GetArray(TEXT("/Script/LinuxTargetPlatform.LinuxTargetSettings"), TEXT("VulkanTargetedShaderFormats"), LinuxVulkanTargetedShaderFormats, GEngineIni);
		GConfig->GetArray(TEXT("/Script/LinuxTargetPlatform.LinuxTargetSettings"), TEXT("TargetedRHIs"), LinuxTargetedRHIs, GEngineIni);
		CopySM6Format(TEXT("SF_VULKAN_SM6_LINUX"), LinuxTargetedRHIs, LinuxVulkanTargetedShaderFormats);
		// still accept legacy Linux shader format name while migrating
		if (LinuxTargetedRHIs.Contains("SF_VULKAN_SM6"))
		{
			LinuxVulkanTargetedShaderFormats.AddUnique("SF_VULKAN_SM6_LINUX");
		}
#elif PLATFORM_MAC
		// TODO: Gather all Mac shader format settings
#endif

		const bool bProjectUsesD3D = (D3D11TargetedShaderFormats.Num() + D3D12TargetedShaderFormats.Num()) > 0;
		const bool bProjectMissingD3DSM6 = (bProjectUsesD3D && !D3D12TargetedShaderFormats.Contains(TEXT("PCD3D_SM6")));

		const bool bProjectUsesWindowsVulkan = (WindowsVulkanTargetedShaderFormats.Num() > 0);
		const bool bProjectMissingWindowsVulkanSM6 = (bProjectUsesWindowsVulkan && !WindowsVulkanTargetedShaderFormats.Contains(TEXT("SF_VULKAN_SM6")));

		const bool bProjectUsesLinuxVulkan = (LinuxTargetedRHIs.Num() > 0) || (LinuxVulkanTargetedShaderFormats.Num() > 0);
		const bool bProjectMissingLinuxVulkanSM6 = (bProjectUsesLinuxVulkan && !LinuxVulkanTargetedShaderFormats.Contains(TEXT("SF_VULKAN_SM6_LINUX")));

		if (bProjectMissingD3DSM6 || bProjectMissingWindowsVulkanSM6 || bProjectMissingLinuxVulkanSM6)
		{
			bWarnedAboutMissingShaderModel = true;

			auto DismissNotification = [This = TStrongObjectPtr(&GetOwner())]
			{
				if (UStaticMesh* Mesh = This.Get())
				{
					FStaticMeshBuildEvents& Events = Mesh->GetPartial<FStaticMeshBuildEvents>();
					if (TSharedPtr<SNotificationItem> NotificationPin = Events.ShaderModelNotificationPtr.Pin())
					{
						NotificationPin->SetCompletionState(SNotificationItem::CS_None);
						NotificationPin->ExpireAndFadeout();
						Events.ShaderModelNotificationPtr.Reset();
					}
				}
			};

			auto OpenProjectSettings = []()
			{
				FGlobalTabmanager::Get()->TryInvokeTab(FName("ProjectSettings"));
			};

			FNotificationInfo Info(LOCTEXT("NeedProjectSettings", "Missing Project Settings!"));
			Info.bFireAndForget = false;
			Info.FadeOutDuration = 0.0f;
			Info.ExpireDuration = 0.0f;
			Info.WidthOverride = FOptionalSize();

			Info.ButtonDetails.Add(FNotificationButtonInfo(
				LOCTEXT("GuidelineDismiss", "Dismiss"),
				LOCTEXT("GuidelineDismissTT", "Dismiss this notification."),
				FSimpleDelegate::CreateLambda(DismissNotification),
				SNotificationItem::CS_None));

			Info.Text = LOCTEXT("NeedProjectSettings", "Missing Project Settings!");
			Info.HyperlinkText = LOCTEXT("ProjectSettingsHyperlinkText", "Open Project Settings");
			Info.Hyperlink = FSimpleDelegate::CreateLambda(OpenProjectSettings);

			if (bProjectMissingD3DSM6)
			{
				Info.SubText = LOCTEXT("NaniteNeedsSM6Setting", "Shader Model 6 (SM6) is required to use Nanite assets. Please enable this in:\n  Project Settings -> Platforms -> Windows -> D3D12 Targeted Shader Formats\nNanite assets will not display properly until this is enabled.");
			}
			else if (bProjectMissingWindowsVulkanSM6)
			{
				Info.SubText = LOCTEXT("NaniteNeedsSM6VulkanSM6WindowsSetting", "Shader Model 6 (SM6) is required to use Nanite assets. Please enable this in:\n  Project Settings -> Platforms -> Windows -> Vulkan Targeted Shader Formats\nNanite assets will not display properly in Vulkan on Windows until this is enabled.");
			}
			else if (bProjectMissingLinuxVulkanSM6)
			{
				Info.SubText = LOCTEXT("NaniteNeedsSM6VulkanSM6LinuxSetting", "Shader Model 6 (SM6) is required to use Nanite assets. Please enable this in:\n  Project Settings -> Platforms -> Linux -> Targeted RHIs\nNanite assets will not display properly in Vulkan on Linux until this is enabled.");
			}

			ShaderModelNotificationPtr = FSlateNotificationManager::Get().AddNotification(Info);
		}
	}
#endif // PLATFORM_WINDOWS || PLATFORM_LINUX
}

void FStaticMeshBuildEvents::BeginPostLoad(FStaticMeshPostLoadContext& Context)
{
	UStaticMesh& Mesh = GetOwner();
	FStaticMeshEditorData& EditorData = Mesh.GetPartial<FStaticMeshEditorData>();

	// Make sure every static FString's are built and cached on the main thread
	// before trying to access it from multiple threads
	GetStaticMeshDerivedDataVersion();

	CheckForMissingShaderModels();

	// Lock all properties that should not be modified/accessed during async post-load
	Mesh.AcquireAsyncProperty();

	// This scope allows us to use any locked properties without causing stalls
	FStaticMeshAsyncBuildScope AsyncBuildScope(&Mesh);

	FMeshBudgetProjectSettingsUtils::SetLodGroupForStaticMesh(&Mesh);

	if (EditorData.GetNumSourceModels() > 0)
	{
		static const auto CVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.GenerateMeshDistanceFields"));

		if (CVar->GetValueOnAnyThread(true) != 0 || Mesh.bGenerateMeshDistanceField)
		{
			for (int32 MaterialIndex = 0; MaterialIndex < Mesh.GetStaticMaterials().Num(); MaterialIndex++)
			{
				UMaterialInterface* MaterialInterface = Mesh.GetStaticMaterials()[MaterialIndex].MaterialInterface;
				if (MaterialInterface)
				{
					// Make sure dependency is postloaded
					MaterialInterface->ConditionalPostLoad();
				}
			}

			UStaticMesh* DistanceFieldReplacementMesh = EditorData.GetSourceModel(0).BuildSettings.DistanceFieldReplacementMesh;

			if (DistanceFieldReplacementMesh)
			{
				DistanceFieldReplacementMesh->ConditionalPostLoad();
			}
		}
	}

	Context.bIsCookedForEditor = Mesh.IsLoadedFromCookedPackage();
	if (!Context.bIsCookedForEditor)
	{
		// Needs to happen before 'CacheDerivedData'
		if (Mesh.GetLinkerUEVersion() < VER_UE4_BUILD_SCALE_VECTOR)
		{
			int32 NumLODs = EditorData.GetNumSourceModels();
			for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
			{
				FStaticMeshSourceModel& SrcModel = EditorData.GetSourceModel(LODIndex);
				SrcModel.BuildSettings.BuildScale3D = FVector(SrcModel.BuildSettings.BuildScale_DEPRECATED);
			}
		}

		if (Mesh.GetLinkerUEVersion() < VER_UE4_LIGHTMAP_MESH_BUILD_SETTINGS)
		{
			for (int32 i = 0; i < EditorData.GetNumSourceModels(); i++)
			{
				EditorData.GetSourceModel(i).BuildSettings.bGenerateLightmapUVs = false;
			}
		}

		if (Mesh.GetLinkerUEVersion() < VER_UE4_MIKKTSPACE_IS_DEFAULT)
		{
			for (int32 i = 0; i < EditorData.GetNumSourceModels(); ++i)
			{
				EditorData.GetSourceModel(i).BuildSettings.bUseMikkTSpace = true;
			}
		}

		if (Mesh.GetLinkerUEVersion() < VER_UE4_BUILD_MESH_ADJ_BUFFER_FLAG_EXPOSED)
		{
			FRawMesh TempRawMesh;
			uint32 TotalIndexCount = 0;

			for (int32 i = 0; i < EditorData.GetNumSourceModels(); ++i)
			{
				// At this stage in loading, we have not yet converted a legacy asset's RawMesh to MeshDescription,
				// so access RawMesh directly instead of through the FStaticMeshSourceModel API,
				// because we don't want to perform an automatic conversion to MeshDescription at this point -
				// this will be done below in CacheDerivedData().
				// This is a path for legacy assets.
				if (!EditorData.GetSourceModel(i).RawMeshBulkData->IsEmpty())
				{
					EditorData.GetSourceModel(i).RawMeshBulkData->LoadRawMesh(TempRawMesh);
					TotalIndexCount += TempRawMesh.WedgeIndices.Num();
				}
			}
		}

		// The LODGroup update on load must happen before CacheDerivedData so we don't have to rebuild it after
		if (UE::StaticMesh::Private::GUpdateMeshLODGroupSettingsAtLoad && Mesh.GetLODGroup() != NAME_None)
		{
			EditorData.SetLODGroup(Mesh.GetLODGroup());
		}

		// The async part of the load may build the mesh, which uses these modules, and modules can only be loaded on the
		// game thread: load them here, where nothing else in post-load needs them.
		FModuleManager::Get().LoadModule("NaniteBuilder");
		FModuleManager::Get().LoadModuleChecked<IModuleInterface>("MeshUtilities");
		UE::MeshBuild::FMaterialSlotNames::Fixup(Mesh.GetStaticMaterials());

		const int32 CustomVersion = Mesh.GetLinkerCustomVersion(FReleaseObjectVersion::GUID);
		if (Mesh.GetLinkerUEVersion() < VER_UE4_STATIC_MESH_EXTENDED_BOUNDS || CustomVersion < FReleaseObjectVersion::StaticMeshExtendedBoundsFix)
		{
			// A stall is almost guaranteed during async build because mesh bounds are used extensively from many different places.
			Context.bShouldComputeExtendedBounds = true;
			UE_LOGF(LogStaticMesh, Log, "%ls should be resaved to improve async compilation performance.", *Mesh.GetFullName());
		}
		else
		{
			// Do not stall on this property if it doesn't need to be recomputed after rebuild.
			Mesh.ReleaseAsyncProperty(EStaticMeshAsyncProperties::ExtendedBounds);
		}
	}

	Context.bIsCookedForEditor = Mesh.IsLoadedFromCookedPackage();
	Context.bNeedsMaterialFixup = UE::StaticMesh::Private::GStaticMeshesThatNeedMaterialFixup.Get(&Mesh);

	// The async post load uses them, and they can only be created on the game thread
	Mesh.GetPartial<FStaticMeshEngineData>().CreateCollisionObjects();
}

bool FStaticMeshBuildEvents::ExecutePostLoad(FStaticMeshPostLoadContext& Context)
{
	UStaticMesh& Mesh = GetOwner();

	if (!Context.bIsCookedForEditor)
	{
		// Generate and cache render data
		CacheDerivedData();
		if (Mesh.IsNaniteAssembly())
		{
			Mesh.CalculateExtendedBounds(); // in case of changes due to references
		}
	}

	if (UE::Tasks::FCancellationTokenScope::IsCurrentWorkCanceled())
	{
		return false;
	}

	Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup()->CreatePhysicsMeshes();

	if (!Context.bIsCookedForEditor)
	{
		//Fix up the material to remove redundant material, this is needed since the material refactor where we do not have anymore copy of the materials
		//in the materials list
		if (Mesh.GetRenderData() && Mesh.bCleanUpRedundantMaterialPostLoad)
		{
			bool bMaterialChange = false;
			TArray<FStaticMaterial> CompactedMaterial;
			for (int32 LODIndex = 0; LODIndex < Mesh.GetRenderData()->LODResources.Num(); ++LODIndex)
			{
				if (Mesh.GetRenderData()->LODResources.IsValidIndex(LODIndex))
				{
					FStaticMeshLODResources& LOD = Mesh.GetRenderData()->LODResources[LODIndex];
					const int32 NumSections = LOD.Sections.Num();
					for (int32 SectionIndex = 0; SectionIndex < NumSections; ++SectionIndex)
					{
						const int32 MaterialIndex = LOD.Sections[SectionIndex].MaterialIndex;
						if (Mesh.GetStaticMaterials().IsValidIndex(MaterialIndex))
						{
							if (LODIndex == 0)
							{
								//We do not compact LOD 0 material
								CompactedMaterial.Add(Mesh.GetStaticMaterials()[MaterialIndex]);
							}
							else
							{
								FMeshSectionInfo MeshSectionInfo = Mesh.GetSectionInfoMap().Get(LODIndex, SectionIndex);
								int32 CompactedIndex = INDEX_NONE;
								if (Mesh.GetStaticMaterials().IsValidIndex(MeshSectionInfo.MaterialIndex))
								{
									for (int32 CompactedMaterialIndex = 0; CompactedMaterialIndex < CompactedMaterial.Num(); ++CompactedMaterialIndex)
									{
										const FStaticMaterial& StaticMaterial = CompactedMaterial[CompactedMaterialIndex];
										if (Mesh.GetStaticMaterials()[MeshSectionInfo.MaterialIndex].MaterialInterface == StaticMaterial.MaterialInterface)
										{
											CompactedIndex = CompactedMaterialIndex;
											break;
										}
									}
								}

								if (CompactedIndex == INDEX_NONE)
								{
									CompactedIndex = CompactedMaterial.Add(Mesh.GetStaticMaterials()[MaterialIndex]);
								}
								if (MeshSectionInfo.MaterialIndex != CompactedIndex)
								{
									MeshSectionInfo.MaterialIndex = CompactedIndex;
									Mesh.GetSectionInfoMap().Set(LODIndex, SectionIndex, MeshSectionInfo);
									bMaterialChange = true;
								}
							}
						}
					}
				}
			}
			//If we change some section material index or there is unused material, we must use the new compacted material list.
			if (bMaterialChange || CompactedMaterial.Num() < Mesh.GetStaticMaterials().Num())
			{
				Mesh.GetStaticMaterials().Empty(CompactedMaterial.Num());
				for (const FStaticMaterial& Material : CompactedMaterial)
				{
					Mesh.GetStaticMaterials().Add(Material);
				}
				//Make sure the physic data is recompute
				if (Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup())
				{
					Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup()->InvalidatePhysicsData();
					UE_LOGF(LogStaticMesh, Warning, "Mesh %ls is recomputing physics on load. It must be resaved before it will cook deterministically. Please resave %ls.", *Mesh.GetName(), *Mesh.GetPathName());
				}
			}
			Mesh.bCleanUpRedundantMaterialPostLoad = false;
		}

		if (Mesh.GetRenderData() && Context.bNeedsMaterialFixup)
		{
			FixupZeroTriangleSections(Mesh);
		}
	}

	if (Mesh.GetRenderData())
	{
#if WITH_EDITORONLY_DATA
		FPerPlatformInt PerPlatformData = Mesh.GetMinLOD();
		FPerQualityLevelInt PerQualityLevelData = Mesh.GetQualityLevelMinLOD();

		// Convert PerPlatForm data to PerQuality if perQuality data have not been serialized.
		// Also test default value, since PerPLatformData can have Default !=0 and no PerPlaform data overrides.
		bool bConvertMinLODData = (PerQualityLevelData.PerQuality.Num() == 0 && PerQualityLevelData.Default == 0) && (PerPlatformData.PerPlatform.Num() != 0 || PerPlatformData.Default != 0);

		if (UE::StaticMesh::FStaticMeshMinLODSettings::UsePerQualityLevel() && bConvertMinLODData)
		{
			// get the platform groups
			const TArray<FName>& PlatformGroupNameArray = PlatformInfo::GetAllPlatformGroupNames();

			// Make sure all platforms and groups are known before updating any of them. Missing platforms would not properly be converted to PerQuality if some of them were known and others were not.
			bool bAllPlatformsKnown = true;
			for (const TPair<FName, int32>& Pair : PerPlatformData.PerPlatform)
			{
				const bool bIsPlatformGroup = PlatformGroupNameArray.Contains(Pair.Key);
				const bool bIsKnownPlatform = (FDataDrivenPlatformInfoRegistry::GetPlatformInfo(Pair.Key).IniPlatformName.IsNone() == false);
				if (!bIsPlatformGroup && !bIsKnownPlatform)
				{
					bAllPlatformsKnown = false;
					break;
				}
			}

			if (bAllPlatformsKnown)
			{
				//assign the default value
				PerQualityLevelData.Default = PerPlatformData.Default;

				// iterate over all platform and platform group entry: ex: XBOXONE = 2, CONSOLE=1, MOBILE = 3
				if (PerQualityLevelData.PerQuality.Num() == 0)
				{
					TMap<FName, int32> SortedPerPlatforms = PerPlatformData.PerPlatform;
					SortedPerPlatforms.KeySort([&](const FName& A, const FName& B) { return (PlatformGroupNameArray.Contains(A) > PlatformGroupNameArray.Contains(B)); });

					for (const TPair<FName, int32>& Pair : SortedPerPlatforms)
					{
						FSupportedQualityLevelArray QualityLevels;
						FString PlatformEntry = Pair.Key.ToString();

						QualityLevels = QualityLevelProperty::PerPlatformOverrideMapping(PlatformEntry, &Mesh);

						// we now have a range of quality levels supported on that platform or from that group
						// note:
						// -platform group overrides will be applied first
						// -platform override sharing the same quality level will take the smallest MinLOD value between them
						// -ex: if XboxOne and PS4 maps to high and XboxOne MinLOD = 2 and PS4 MINLOD = 1, MINLOD 1 will be selected
						for (int32& QLKey : QualityLevels)
						{
							int32* Value = PerQualityLevelData.PerQuality.Find(QLKey);
							if (Value != nullptr)
							{
								*Value = FMath::Min(Pair.Value, *Value);
							}
							else
							{
								PerQualityLevelData.PerQuality.Add(QLKey, Pair.Value);
							}
						}
					}
				}
				Mesh.SetQualityLevelMinLOD(PerQualityLevelData);
			}
		}
#endif
	}

	// check the MinLOD values are all within range
	FPerQualityLevelInt QualityLocalMinLOD;
	FPerPlatformInt LocalMinLOD;
	int32 MinAvailableLOD = INDEX_NONE;
	TArray<TPair<int32, FName>> InvalidMinLODs;
	Mesh.CheckForValidMinLODs(QualityLocalMinLOD, LocalMinLOD, MinAvailableLOD, InvalidMinLODs);
	if (InvalidMinLODs.Num())
	{
		if (Mesh.IsMinLodQualityLevelEnable())
		{
			Mesh.SetQualityLevelMinLOD(QualityLocalMinLOD);
		}
		else
		{
			Mesh.SetMinLOD(LocalMinLOD);
		}

		TArray<FText> MinLODErrors;
		for (const TPair<int32, FName>& InvalidMinLOD : InvalidMinLODs)
		{
			const int32 LODIdx = InvalidMinLOD.Key;
			const FName OverrideName = InvalidMinLOD.Value;

			FFormatNamedArguments Arguments;
			Arguments.Add(TEXT("MinLOD"), FText::AsNumber(LODIdx));
			Arguments.Add(TEXT("MinAvailLOD"), FText::AsNumber(MinAvailableLOD));
			Arguments.Add(TEXT("OverrideName"), FText::FromName(OverrideName));
			if (OverrideName.IsNone())
			{
				MinLODErrors.Add(FText::Format(LOCTEXT("LoadError_BadMinLOD_Fixed", "Min LOD value of {MinLOD} is out of range 0..{MinAvailLOD} and has been adjusted to {MinAvailLOD}. Please verify and resave the asset."), Arguments));
			}
			else
			{
				MinLODErrors.Add(FText::Format(LOCTEXT("LoadError_BadMinLODWithOverride_Fixed", "Min LOD override of {MinLOD} for {OverrideName} is out of range 0..{MinAvailLOD} and has been adjusted to {MinAvailLOD}. Please verify and resave the asset."), Arguments));
			}
		}

		if (IsRunningCommandlet())
		{
			for (const FText& MinLODError : MinLODErrors)
			{
				UE_ASSET_LOG(LogStaticMesh, Warning, &Mesh, TEXT("%s"), *MinLODError.ToString());
			}
		}
		else
		{
			TSharedRef<FUObjectToken> TokenRef = FUObjectToken::Create(&Mesh);
			Async(
				EAsyncExecution::TaskGraphMainThread,
				// No choice to MoveTemp here, the SharedRef is not thread safe so it cannot
				// be copied to another thread, only moved.
				[Token = MoveTemp(TokenRef), MinAvailableLOD, MinLODErrors]()
				{
					for (const FText& MinLODError : MinLODErrors)
					{
						FMessageLog("LoadErrors").Warning()
							->AddToken(Token)
							->AddToken(FTextToken::Create(MinLODError));
					}

					FMessageLog("LoadErrors").Open();
				}
			);
		}
	}

	return true;
}

void FStaticMeshBuildEvents::FinishExecutePostLoad(FStaticMeshPostLoadContext& Context)
{
	UStaticMesh& Mesh = GetOwner();

	if (Context.bShouldComputeExtendedBounds)
	{
		Mesh.CalculateExtendedBounds();
		Mesh.ReleaseAsyncProperty(EStaticMeshAsyncProperties::ExtendedBounds);
	}

	// Those are going to apply modifications to RenderData and should execute before we release
	// the lock and send the InitResources.

	// Conversion of LOD distance need valid bounds it must be call after the extended Bounds fixup
	// Only required in an editor build as other builds process this in a different place
	if (Mesh.GetRequiresLODDistanceConversion())
	{
		// Convert distances to Display Factors
		Mesh.GetPartial<FStaticMeshEditorData>().ConvertLegacyLODDistance();
	}

	if (Mesh.GetRequiresLODScreenSizeConversion())
	{
		// Convert screen area to screen size
		Mesh.GetPartial<FStaticMeshEditorData>().ConvertLegacyLODScreenArea();
	}

	// Always redo the whole SectionInfoMap to be sure it contain only valid data, sourced from
	// data independent of the (possibly cache-fetched) render data so built output cannot feed
	// back into the derived data key.
	Mesh.RebuildSectionInfoMap();

	// Additionally cache derived data for any other platforms we care about.
	// This must be done after the sectioninfomap fixups to make sure the DDC key matches
	// the one the cooker will generate during save.
	if (!Context.bIsCookedForEditor)
	{
		PrepareDerivedDataForActiveTargetPlatforms();
	}

	Mesh.ReleaseAsyncProperty(EStaticMeshAsyncProperties::SectionInfoMap);
	Mesh.ReleaseAsyncProperty(EStaticMeshAsyncProperties::OriginalSectionInfoMap);

	// StaticMaterials has no writers past this point in the async post-load (material compaction,
	// FixupZeroTriangleSections and the UV-density fix above are the last ones; FinishPostLoadInternal's
	// UpdateUVChannelData runs on the game thread). Release it here instead of in the final release-all:
	// game-thread readers such as UStaticMesh::GetMaterial otherwise force a full per-mesh
	// FinishCompilation, which serializes cook world-partition PostLoads behind every mesh's build.
	Mesh.ReleaseAsyncProperty(EStaticMeshAsyncProperties::StaticMaterials);

	// Release cached mesh descriptions until they are loaded on demand
	Mesh.GetPartial<FStaticMeshEditorData>().ClearMeshDescriptions();

	if (Mesh.GetPartial<FStaticMeshEngineData>().GetNavCollision())
	{
		// Physics meshes need to be ready to gather the collision in Setup().
		Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup()->CreatePhysicsMeshes();
		Mesh.GetPartial<FStaticMeshEngineData>().GetNavCollision()->Setup(Mesh.GetPartial<FStaticMeshEngineData>().GetBodySetup());
	}

	Mesh.ReleaseAsyncProperty(EStaticMeshAsyncProperties::SourceModels);
	Mesh.ReleaseAsyncProperty(EStaticMeshAsyncProperties::HiResSourceModel);
}

#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
