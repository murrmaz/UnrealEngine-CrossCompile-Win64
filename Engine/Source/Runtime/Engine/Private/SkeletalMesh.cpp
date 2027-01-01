// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	SkeletalMesh.cpp: Unreal skeletal mesh and animation implementation.
=============================================================================*/

#include "Engine/SkeletalMesh.h"

#include "Containers/Ticker.h"
#include "RenderingAvailable.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "Engine/Blueprint.h"
#include "Engine/SkeletalMeshSampling.h"
#include "Engine/SkinnedAsset.h"
#include "Engine/SkinnedAssetAsyncCompileUtils.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Engine/SkeletalMeshLODSettings.h"
#include "Engine/StaticMeshMinLODSettings.h"
#include "MaterialShared.h"
#include "Materials/Material.h"
#include "Materials/MaterialRenderProxy.h"
#include "MaterialDomain.h"
#include "Animation/LegacyMorphTarget.h"
#include "Animation/Skeleton.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/SkinnedMeshComponent.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Math/RotationTranslationMatrix.h"
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/FrameworkObjectVersion.h"
#include "UObject/NiagaraObjectVersion.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"
#include "RenderUtils.h"
#include "AssetCompilingManager.h"
#include "UObject/UE5MainStreamObjectVersion.h"
#include "SceneInterface.h"
#include "EngineUtils.h"
#include "EditorSupportDelegates.h"
#include "SkeletalMeshEngineData.h"
#include "SkeletalMeshLegacyCustomVersions.h"
#include "SkeletalMeshLegacyImportData.h"
#include "SkeletalRenderPublic.h"
#include "SkinnedMeshComponentScopes.h"
#include "PhysicsEngine/BodySetup.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "Engine/AssetUserData.h"
#include "Animation/NodeMappingContainer.h"
#include "Rendering/MorphTargetBuild.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkeletalMeshRenderDataInputs.h"
#include "Rendering/NaniteResources.h"
#include "Rendering/RenderCommandPipes.h"
#include "Rendering/SkinWeightProfileDefaults.h"
#include "AnimationRuntime.h"
#include "Animation/AnimSequence.h"
#include "Streaming/SkeletalMeshUpdate.h"
#include "Algo/MaxElement.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/ReleaseObjectVersion.h"
#include "UObject/ICookInfo.h"
#include "GPUSkinCache.h"
#include "UObject/DevObjectVersion.h"
#include "UnrealEngine.h"
#include "EditorFramework/AssetImportData.h"
#include "Engine/SkeletalMeshSocket.h"
#include "ClothingAssetBase.h"
#include "Async/Async.h"
#include "Misc/UObjectToken.h"
#include "Misc/PackageAccessTracking.h"
#include "Misc/PackageAccessTrackingOps.h"
#include "Cooker/CookDependency.h"
#include "PlatformInfo.h"
#include "Animation/SkinWeightProfileManager.h"
#include "BoneWeights.h"
#include "SkeletalMeshAttributes.h"
#include "Algo/AnyOf.h"
#include "Rendering/SkeletalMeshHalfEdgeBufferAccessor.h"
#include "Animation/MeshDeformerCollection.h"
#include "Animation/MeshDeformer.h"
#include "ObjectCacheContext.h"
#include "Nanite/NaniteEngineUtilities.h"

#if WITH_EDITOR
#include "Algo/Transform.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "AssetRegistry/AssetData.h"
#include "Cooker/CookDependencyContext.h"
#include "Cooker/CookEvents.h"
#include "Serialization/CompactBinary.h"
#include "Serialization/CompactBinaryWriter.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderDataBuild.h"
#include "Editor/IEditorMeshBuilderProvider.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "IMeshReductionManagerModule.h"
#include "IMeshReductionInterfaces.h"
#include "SkinnedAssetCompiler.h"
#include "MeshUtilities.h"
#include "NaniteBuilder.h"
#include "NaniteHelper.h"
#include "Engine/SkeletalMeshEditorData.h"
#include "Engine/RendererSettings.h"
#include "Misc/DataValidation.h"
#include "Hash/xxhash.h"
#include "SkeletalMeshBuildData.h"
#include "StaticMeshBuildDDCKey.h"
#include "Streaming/MeshStreamingConsoleVariables.h"
#else
#include "Interfaces/ITargetPlatform.h"
#endif // #if WITH_EDITOR

#if WITH_EDITORONLY_DATA
#include "DerivedDataCacheKey.h"
#include "StaticMeshBuildGlobals.h"
#include "Streaming/UVChannelDensity.h"
#endif

#if RHI_RAYTRACING
#include "RayTracingInstance.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(SkeletalMesh)

#define LOCTEXT_NAMESPACE "SkeletalMesh"

static TAutoConsoleVariable<int32> CVarSkeletalMeshLODMaterialReference(
	TEXT("r.SkeletalMesh.LODMaterialReference"),
	1,
	TEXT("Whether a material needs to be referenced by at least one unstripped mesh LOD to be considered as used."));

static TAutoConsoleVariable<int32> CVarRayTracingSkeletalMeshLODBias(
	TEXT("r.RayTracing.Geometry.SkeletalMeshes.LODBias"),
	0,
	TEXT("Global LOD bias for skeletal meshes in ray tracing.\n")
	TEXT("When non-zero, a different LOD level other than the predicted LOD level will be used for ray tracing. Advanced features like morph targets and cloth simulation may not work properly.\n")
	TEXT("Final LOD level to use in ray tracing is the sum of this global bias and the bias set on each skeletal mesh asset."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarMemoryForSkeletalMeshAssetCompile(
	TEXT("Memory.MemoryForSkeletalMeshAssetCompile"),
	1024 * 4, // 4GiB
	TEXT("Memory in MiB set aside for a SkeletalMeshAsset compile job\n"),
	ECVF_Default);

const TCHAR* GSkeletalMeshMinLodQualityLevelCVarName = TEXT("r.SkeletalMesh.MinLodQualityLevel");
const TCHAR* GSkeletalMeshMinLodQualityLevelScalabilitySection = TEXT("ViewDistanceQuality");
int32 GSkeletalMeshMinLodQualityLevel = -1;
static FAutoConsoleVariableRef CVarSkeletalMeshMinLodQualityLevel(
	GSkeletalMeshMinLodQualityLevelCVarName,
	GSkeletalMeshMinLodQualityLevel,
	TEXT("The quality level for the Min stripping LOD. \n"),
	FConsoleVariableDelegate::CreateStatic(&USkeletalMesh::OnLodStrippingQualityLevelChanged),
	ECVF_Scalability);

#if WITH_EDITORONLY_DATA
static TAutoConsoleVariable<int32> CVarSkeletalMeshDirectConversionOverride(
	TEXT("r.SkeletalMesh.DirectConversionOverride"),
	-1,
	TEXT("Global override for whether skeletal meshes use direct FMeshDescription-to-render-data conversion.\n")
	TEXT(" -1: Use each skeletal mesh's BuildVersion (default).\n")
	TEXT("  0: Force the legacy conversion path for all skeletal meshes.\n")
	TEXT("  1: Force the direct conversion path for all skeletal meshes.\n")
	TEXT("When an override is active, a distinct suffix is appended to the DDC key so the default DDC entries are not polluted."),
	ECVF_Default);

int32 USkeletalMesh::GetDirectConversionOverride()
{
	return CVarSkeletalMeshDirectConversionOverride.GetValueOnAnyThread();
}

bool USkeletalMesh::ShouldUseDirectConversion() const
{
	const int32 Override = GetDirectConversionOverride();
	if (Override == 0)
	{
		return false;
	}
	if (Override > 0)
	{
		return true;
	}
	return BuildVersion >= ESkeletalMeshBuildVersion::DirectMeshDescriptionConversion;
}
#endif

#if WITH_EDITOR
const FName USkeletalMesh::MorphNamesTag("MorphTargetNames");
const FString USkeletalMesh::MorphNamesTagDelimiter(TEXT(";"));

const FName USkeletalMesh::MaterialParamNamesTag("MaterialParamNames");
const FString USkeletalMesh::MaterialParamNamesTagDelimiter(TEXT(";"));
#endif

/*-----------------------------------------------------------------------------
FGPUSkinVertexBase
-----------------------------------------------------------------------------*/

/**
* Serializer
*
* @param Ar - archive to serialize with
*/
void TGPUSkinVertexBase::Serialize(FArchive& Ar)
{
	Ar << TangentX;
	Ar << TangentZ;
}

/*-----------------------------------------------------------------------------
	FClothingAssetData
-----------------------------------------------------------------------------*/

FArchive& operator<<(FArchive& Ar, FClothingAssetData_Legacy& A)
{
	// Serialization to load and skip legacy clothing assets
	if( Ar.IsLoading() )
	{
		uint32 AssetSize;
		Ar << AssetSize;

		if( AssetSize > 0 )
		{
			// Load the binary blob data
			TArray<uint8> Buffer;
			Buffer.AddUninitialized( AssetSize );
			Ar.Serialize( Buffer.GetData(), AssetSize );
		}
	}
	else
	if( Ar.IsSaving() )
	{
		{
			uint32 AssetSize = 0;
			Ar << AssetSize;
		}
	}

	return Ar;
}


FSkeletalMeshClothBuildParams::FSkeletalMeshClothBuildParams()
	: TargetAsset(nullptr)
	, TargetLod(INDEX_NONE)
	, bRemapParameters(false)
	, AssetName("Clothing")
	, LodIndex(0)
	, SourceSection(0)
	, bRemoveFromMesh(false)
	, PhysicsAsset(nullptr)
{

}

#if WITH_EDITOR
// Fold each bound section's cloth render data guid into the derived data key in section order
static void AppendClothingRenderDataToDDCKey(const USkeletalMesh& SkeletalMesh, FString& OutKeySuffix)
{
	// Map each clothing asset's binding guid to its render data guid
	TMap<FGuid, FGuid> BindingToRenderDataGuid;
	for (const UClothingAssetBase* const ClothingAsset : SkeletalMesh.GetPartial<FSkeletalMeshEngineData>().GetMeshClothingAssets())
	{
		if (ClothingAsset)
		{
			if (const FGuid RenderDataKeyGuid = ClothingAsset->GetRenderDataKeyGuid(); RenderDataKeyGuid.IsValid())
			{
				BindingToRenderDataGuid.Add(ClothingAsset->GetAssetGuid(), RenderDataKeyGuid);
			}
		}
	}
	if (BindingToRenderDataGuid.IsEmpty())
	{
		return;
	}

	// Append each bound section's LOD index, imported section index, and render data guid, so moving a cloth to another section re-keys.
	// Bone chunking makes the section order platform dependent, so the imported section index identifies the section.
	const TIndirectArray<FSkeletalMeshLODModel>& LODModels = SkeletalMesh.GetImportedModel()->LODModels;
	for (int32 LODIndex = 0; LODIndex < LODModels.Num(); ++LODIndex)
	{
		for (const FSkelMeshSection& Section : LODModels[LODIndex].Sections)
		{
			if (Section.ChunkedParentSectionIndex == INDEX_NONE && Section.ClothingData.AssetGuid.IsValid())  // Only parent sections own a cloth binding
			{
				if (const FGuid* const RenderDataKeyGuid = BindingToRenderDataGuid.Find(Section.ClothingData.AssetGuid))
				{
					OutKeySuffix += FString::Printf(TEXT("%d_%d_"), LODIndex, Section.OriginalDataSectionIndex);
					OutKeySuffix += RenderDataKeyGuid->ToString(EGuidFormats::Digits);
				}
			}
		}
	}
}

const FString& GetSkeletalMeshDerivedDataVersion()
{
	static FString CachedVersionString = FDevSystemGuids::GetSystemGuid(FDevSystemGuids::Get().SkeletalMeshDerivedDataVersion).ToString();
	return CachedVersionString;
}

namespace SkeletalMeshImpl
{
	// Condition specifically designed to detect if we're going to enter the non-thread safe part of FLODUtilities::SimplifySkeletalMeshLOD while building.
	static bool HasInlineReductions(USkeletalMesh* SkeletalMesh)
	{
		for (int32 LODIndex = 0; LODIndex < SkeletalMesh->GetLODNum(); ++LODIndex)
		{
			if (SkeletalMesh->IsReductionActive(LODIndex))
			{
				if (FSkeletalMeshLODInfo* LODInfo = SkeletalMesh->GetLODInfo(LODIndex))
				{
					// If the BaseLOD has the same index as the LOD itself, it means we're going to have inline reduction where
					// some original data will need to be saved, which is not currently thread-safe.
					if (!LODInfo->bHasBeenSimplified || LODInfo->ReductionSettings.BaseLOD == LODIndex)
					{
						return true;
					}
				}
			}
		}

		return false;
	}
}

#endif // #if WITH_EDITOR

/*-----------------------------------------------------------------------------
	USkeletalMesh
-----------------------------------------------------------------------------*/

USkeletalMesh::USkeletalMesh(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	SetImportedModel(MakeShareable(new FSkeletalMeshModel()));
	SetVertexColorGuid(FGuid());
	SetSupportLODStreaming(FPerPlatformBool(false));
	SetMaxNumStreamedLODs(FPerPlatformInt(0));
	// TODO: support saving some but not all optional LODs
	SetMaxNumOptionalLODs(FPerPlatformInt(0));
#endif
	SetMinLod(FPerPlatformInt(0));
	SetQualityLevelMinLod(0);
	MinQualityLevelLOD.SetQualityLevelCVarForCooking(GSkeletalMeshMinLodQualityLevelCVarName, GSkeletalMeshMinLodQualityLevelScalabilitySection);
	SetDisableBelowMinLodStripping(FPerPlatformBool(false));
PRAGMA_DISABLE_DEPRECATION_WARNINGS
	bSupportRayTracing = true;
	RayTracingMinLOD = 0;
PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

USkeletalMesh::USkeletalMesh(FVTableHelper& Helper)
	: Super(Helper)
{
}

PRAGMA_DISABLE_DEPRECATION_WARNINGS
USkeletalMesh::~USkeletalMesh() = default;
PRAGMA_ENABLE_DEPRECATION_WARNINGS

FSkeletalMeshRenderData* USkeletalMesh::GetSkeletalMeshRenderData() const
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SkeletalMeshRenderData);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return SkeletalMeshRenderData.Get();
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

void USkeletalMesh::SetSkeletalMeshRenderData(TUniquePtr<FSkeletalMeshRenderData>&& InSkeletalMeshRenderData)
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SkeletalMeshRenderData);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	SkeletalMeshRenderData = MoveTemp(InSkeletalMeshRenderData);
	
	if (FSkeletalMeshRenderData* RenderData = SkeletalMeshRenderData.Get())
	{
		RenderData->OwnerName = GetFName();
	}
	
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

FSkeletalMeshRenderData* USkeletalMesh::GetResourceForRendering() const
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SkeletalMeshRenderData);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return SkeletalMeshRenderData.Get();
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

bool USkeletalMesh::HasValidNaniteData() const
{
	if (const FSkeletalMeshRenderData* RenderData = GetResourceForRendering())
	{
		return RenderData->HasValidNaniteData();
	}

	return false;
}

void USkeletalMesh::PostInitProperties()
{
#if WITH_EDITORONLY_DATA
	if (!HasAnyFlags(RF_ClassDefaultObject))
	{
		GetPartial<FSkeletalMeshEngineData>().SetAssetImportData(NewObject<UAssetImportData>(this, TEXT("AssetImportData")));
	}
#endif
#if WITH_EDITOR
	if (HasAnyFlags(RF_ClassDefaultObject))
	{
		// Ensure modules are loaded and statics are initialized on the main thread before usage in other threads
		GetSkeletalMeshDerivedDataVersion();
		Nanite::IBuilderModule::Get().GetVersionString();
	}
#endif

	Super::PostInitProperties();
}

FBoxSphereBounds USkeletalMesh::GetBounds() const
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::ExtendedBounds, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return ExtendedBounds;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

FBoxSphereBounds USkeletalMesh::GetImportedBounds() const
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::ImportedBounds, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return ImportedBounds;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

void USkeletalMesh::SetImportedBounds(const FBoxSphereBounds& InBounds)
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::ImportedBounds);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	ImportedBounds = InBounds;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	CalculateExtendedBounds();
}

void USkeletalMesh::SetPositiveBoundsExtension(const FVector& InExtension)
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::PositiveBoundsExtension);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	PositiveBoundsExtension = InExtension;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	CalculateExtendedBounds();
}

void USkeletalMesh::SetNegativeBoundsExtension(const FVector& InExtension)
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::NegativeBoundsExtension);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	NegativeBoundsExtension = InExtension;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	CalculateExtendedBounds();
}

void USkeletalMesh::CalculateExtendedBounds()
{
	FBoxSphereBounds CalculatedBounds = GetImportedBounds();
	if (HasValidNaniteData())
	{
		// Use bounds from Nanite build, as they might differ from mesh description bounds, especially for assemblies
		const FBoxSphereBounds3f& NaniteBounds = GetResourceForRendering()->NaniteResourcesPtr->MeshBounds;
		CalculatedBounds.Origin			= FVector(NaniteBounds.Origin);
		CalculatedBounds.BoxExtent		= FVector(NaniteBounds.BoxExtent);
		CalculatedBounds.SphereRadius	= NaniteBounds.SphereRadius;
	}

	// Convert to Min and Max
	FVector Min = CalculatedBounds.Origin - CalculatedBounds.BoxExtent;
	FVector Max = CalculatedBounds.Origin + CalculatedBounds.BoxExtent;
	// Apply bound extensions
	Min -= GetNegativeBoundsExtension();
	Max += GetPositiveBoundsExtension();
	// Convert back to Origin, Extent and update SphereRadius
	CalculatedBounds.Origin = (Min + Max) / 2;
	CalculatedBounds.BoxExtent = (Max - Min) / 2;
	CalculatedBounds.SphereRadius = CalculatedBounds.BoxExtent.Size();

	SetExtendedBounds(CalculatedBounds);
}

void USkeletalMesh::ValidateBoundsExtension()
{
	FVector HalfExtent = GetImportedBounds().BoxExtent;

	FVector::FReal MaxVal = MAX_flt;
	FVector Bounds = GetPositiveBoundsExtension();
	Bounds.X = FMath::Clamp(Bounds.X, -HalfExtent.X, MaxVal);
	Bounds.Y = FMath::Clamp(Bounds.Y, -HalfExtent.Y, MaxVal);
	Bounds.Z = FMath::Clamp(Bounds.Z, -HalfExtent.Z, MaxVal);
	SetPositiveBoundsExtension(Bounds);

	Bounds = GetNegativeBoundsExtension();
	Bounds.X = FMath::Clamp(Bounds.X, -HalfExtent.X, MaxVal);
	Bounds.Y = FMath::Clamp(Bounds.Y, -HalfExtent.Y, MaxVal);
	Bounds.Z = FMath::Clamp(Bounds.Z, -HalfExtent.Z, MaxVal);
	SetNegativeBoundsExtension(Bounds);
}

#if WITH_EDITOR

bool USkeletalMesh::IsReadyToRenderInThumbnail() const
{
	if (IsCompiling() || !GetResourceForRendering())
	{
		return false;
	}

	//Since skeletal mesh use material, we want to avoid drawing thumbnail when shader are compiling
	for (const FSkeletalMaterial& SkeletalMaterial : GetMaterials())
	{
		if (SkeletalMaterial.MaterialInterface && SkeletalMaterial.MaterialInterface->IsCompiling())
		{
			return false;
		}
	}

	return true;
}

bool USkeletalMesh::IsInitialBuildDone() const
{
	//We are consider built if we have a valid lod model and a valid inline reduction cache
	return GetImportedModel() != nullptr &&
		GetImportedModel()->LODModels.Num() > 0 &&
		GetImportedModel()->LODModels[0].Sections.Num() > 0 &&
		GetImportedModel()->InlineReductionCacheDatas.Num() > 0;
}

/* Return true if the reduction settings are setup to reduce a LOD*/
bool USkeletalMesh::IsReductionActive(int32 LODIndex) const
{
	//Invalid LOD are not reduced
	if(!IsValidLODIndex(LODIndex))
	{
		return false;
	}

	bool bReductionActive = false;
	if (IMeshReduction* ReductionModule = FModuleManager::Get().LoadModuleChecked<IMeshReductionManagerModule>("MeshReductionInterface").GetSkeletalMeshReductionInterface())
	{
		FSkeletalMeshOptimizationSettings ReductionSettings = GetReductionSettings(LODIndex);
		uint32 LODVertexNumber = MAX_uint32;
		uint32 LODTriNumber = MAX_uint32;
		const FSkeletalMeshLODInfo* LODInfoPtr = GetLODInfo(LODIndex);
		const bool bLODHasBeenSimplified = LODInfoPtr && LODInfoPtr->bHasBeenSimplified;
		//If we are not inline reduced, we wont set the LODVertexNumber and LODTriNumber from the LODModel or from the cache.
		const bool bInlineReduction = LODInfoPtr && (LODInfoPtr->ReductionSettings.BaseLOD == LODIndex);
		if (bInlineReduction && GetImportedModel() && GetImportedModel()->LODModels.IsValidIndex(LODIndex))
		{
			if (!bLODHasBeenSimplified)
			{
				LODVertexNumber = 0;
				LODTriNumber = 0;
				const FSkeletalMeshLODModel& LODModel = GetImportedModel()->LODModels[LODIndex];
				//We can take the vertices and triangles count from the source model
				for (int32 SectionIndex = 0; SectionIndex < LODModel.Sections.Num(); ++SectionIndex)
				{
					const FSkelMeshSection& Section = LODModel.Sections[SectionIndex];

					//Make sure the count fit in a uint32
					LODVertexNumber += Section.NumVertices < 0 ? 0 : Section.NumVertices;
					LODTriNumber += Section.NumTriangles;
				}
			}
			else if (GetImportedModel()->InlineReductionCacheDatas.IsValidIndex(LODIndex))
			{
				//In this case we have to use the inline cache reduction data to know how many vertices/triangles we have before the reduction
				GetImportedModel()->InlineReductionCacheDatas[LODIndex].GetCacheGeometryInfo(LODVertexNumber, LODTriNumber);
			}
		}
		bReductionActive = ReductionModule->IsReductionActive(ReductionSettings, LODVertexNumber, LODTriNumber);
	}
	return bReductionActive;
}

/* Get a copy of the reduction settings for a specified LOD index. */
FSkeletalMeshOptimizationSettings USkeletalMesh::GetReductionSettings(int32 LODIndex) const
{
	check(IsValidLODIndex(LODIndex));
	const FSkeletalMeshLODInfo& CurrentLODInfo = *(GetLODInfo(LODIndex));
	return CurrentLODInfo.ReductionSettings;
}

#endif

void USkeletalMesh::UpdateSkeletalMaterialsInfoCache(const TArray<FSkeletalMaterial>& InMaterials)
{
	FScopeLock Lock(&MaterialsInfoCriticalSection);
	SkeletalMaterialsInfoCache.Reset();
	for (int32 Index = 0; Index < InMaterials.Num(); Index++)
	{
		FName MaterialSlotName = InMaterials[Index].MaterialSlotName;
		FString MaterialObjectPath = InMaterials[Index].MaterialInterface ? InMaterials[Index].MaterialInterface->GetPathName() : FString();
		SkeletalMaterialsInfoCache.Add(FSkeletalMaterialMinimalInfo(MaterialSlotName, MaterialObjectPath));
	}
}

#define MATERIAL_SLOT_DELIMITER TEXT(">")
#define MATERIAL_SLOT_PAIR_DELIMITER TEXT(",")

const FString USkeletalMesh::ExportSkeletalMaterialsInfo() const
{
	FScopeLock Lock(&MaterialsInfoCriticalSection);
	FString OutText;
	for (const FSkeletalMaterialMinimalInfo& Slot : SkeletalMaterialsInfoCache)
	{
		OutText += Slot.MaterialSlotName.ToString();
		OutText += MATERIAL_SLOT_PAIR_DELIMITER;
		OutText += FString::Printf(TEXT("\'%s\'"), *Slot.MaterialObjectPath);  // Add quotes so object path is recognized during asset header patching
		OutText += MATERIAL_SLOT_DELIMITER;
	}
	return OutText;
}

const TArray<FSkeletalMaterialMinimalInfo> USkeletalMesh::GetCopyOfSkeletalMaterialsInfo() const
{
	FScopeLock Lock(&MaterialsInfoCriticalSection);
	return SkeletalMaterialsInfoCache;
}

const TArray<FSkeletalMaterialMinimalInfo> USkeletalMesh::ImportSkeletalMaterialsInfo(const FString& InData)
{
	TArray<FSkeletalMaterialMinimalInfo> OutArray;
	if (!InData.IsEmpty())
	{
		TArray<FString> Slot;
		const int32 NumPairs = InData.ParseIntoArray(Slot, MATERIAL_SLOT_DELIMITER, true);
		for (int32 Index = 0; Index < NumPairs; Index++)
		{
			TArray<FString> Pair;
			int32 NumEntries = Slot[Index].ParseIntoArray(Pair, MATERIAL_SLOT_PAIR_DELIMITER, true);
			if (NumEntries == 2)
			{
				// Remove quotes
				Pair[1].RemoveFromStart(TEXT("\'"));
				Pair[1].RemoveFromEnd(TEXT("\'"));

				OutArray.Add(FSkeletalMaterialMinimalInfo(FName(Pair[0]), Pair[1]));
			}
		}
	}
	return OutArray;
}


void USkeletalMesh::SetMaterials(const TArray<FSkeletalMaterial>& InMaterials)
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::Materials);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	Materials = InMaterials;
	UpdateSkeletalMaterialsInfoCache(Materials);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

#if WITH_EDITORONLY_DATA

bool USkeletalMesh::IsNaniteEnabled() const
{
	return NaniteSettings.bEnabled;
}

bool USkeletalMesh::BuildsNaniteDeformationData() const
{
	return bSupportNaniteDeformation || GetMorphTargetNames().Num() > 0;
}

bool USkeletalMesh::IsNaniteAssembly() const
{
	return NaniteSettings.NaniteAssemblyData.IsValid();
}

void USkeletalMesh::RecacheNaniteAssemblyReferences(bool bWaitForAsyncCompile)
{
	if (AssemblyReferenceCache.Num() > 0)
	{
		ClearCachedNaniteAssemblyReferences();
	}

	if (!IsNaniteAssembly())
	{
		return;
	}

	check(IsInGameThread());

	// Load referenced skeletal meshes for the Nanite assembly build
	// TODO: Nanite-Assemblies - Handle assemblies of assemblies
	// TODO: Nanite-Assemblies - Detect and error on cyclic dependencies

	AssemblyReferenceCache.Reserve(NaniteSettings.NaniteAssemblyData.Parts.Num());
	for (const FNaniteAssemblyPart& PartData : NaniteSettings.NaniteAssemblyData.Parts)
	{
		FCookLoadScope Scope(ECookLoadType::EditorOnly);
		USkeletalMesh* Ref = (USkeletalMesh*)StaticLoadAsset(USkeletalMesh::StaticClass(), PartData.MeshObjectPath.GetAssetPath());
		if (Ref == nullptr)
		{
			UE_LOGF(
				LogSkeletalMesh, Warning,
				"Failed to load skeletal mesh %ls when precaching Nanite Assembly references for %ls.",
				*PartData.MeshObjectPath.GetAssetPathString(), *GetPathName()
			);
		}
		AssemblyReferenceCache.Add(Ref);
	}

	for (TObjectPtr<USkeletalMesh>& Ref : AssemblyReferenceCache)
	{
		if (Ref)
		{
			if (bWaitForAsyncCompile)
			{
				Ref->WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::All);
			}
		
		#if WITH_EDITOR
			Ref->OnPostMeshCached().AddUObject(this, &USkeletalMesh::OnNaniteAssemblyReferenceCached);
		#endif
		}
	}
}

bool USkeletalMesh::HasCachedNaniteAssemblyReferences() const
{
	return !IsNaniteAssembly() || AssemblyReferenceCache.Num() == NaniteSettings.NaniteAssemblyData.Parts.Num();
}

void USkeletalMesh::ClearCachedNaniteAssemblyReferences()
{
	check(IsInGameThread());
#if WITH_EDITOR
	for (USkeletalMesh* Ref : AssemblyReferenceCache)
	{
		if (Ref != nullptr)
		{
			Ref->OnPostMeshCached().RemoveAll(this);
		}
	}
#endif
	AssemblyReferenceCache.Empty();
}

const TArray<TObjectPtr<USkeletalMesh>>& USkeletalMesh::GetCachedNaniteAssemblyReferences() const
{
	return AssemblyReferenceCache;
}

#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR

void USkeletalMesh::CacheClothDependencies()
{
	ClothDependencyCache.Reset();
	TArray<USkinnedAsset*> Dependencies;
	for (UClothingAssetBase* const ClothingAsset : GetPartial<FSkeletalMeshEngineData>().GetMeshClothingAssets())
	{
		if (ClothingAsset)
		{
			Dependencies.Reset();
			ClothingAsset->GetSkinnedAssetDependencies(Dependencies);
			for (USkinnedAsset* const Dependency : Dependencies)
			{
				if (Dependency)
				{
					ClothDependencyCache.AddUnique(Dependency);
				}
			}
		}
	}
}

int64 USkeletalMesh::GetRequiredMemoryForCompile() const
{
	// Compute a rough upper-bound estimate of build memory from cached source model statistics
	// (without unpacking mesh description bulk data). Applies to both direct and legacy build paths.
	// Falls back to Memory.MemoryForSkeletalMeshAssetCompile when cached stats are unavailable.
	FSkinnedAssetAsyncBuildScope AsyncBuildScope(this);

	const int32 NumSourceModels = GetNumSourceModels();
	if (NumSourceModels == 0)
	{
		// No source models, so no render data will be generated. 
		return 0;
	}

	int64 SumImportedVertices = 0;
	int64 SumImportedTriangles = 0;
	int64 LOD0Vertices = 0;
	int64 LOD0Triangles = 0;
	int32 NumGeneratedLODs = 0;
	int64 NumMorphTargets = GetNumMorphTargets();

	for (int32 LODIndex = 0; LODIndex < NumSourceModels; ++LODIndex)
	{
		const FSkeletalMeshSourceModel& SourceModel = GetSourceModel(LODIndex);
		const int64 VertCount = SourceModel.GetVertexCountFast();
		const int64 TriCount = SourceModel.GetTriangleCountFast();

		if (VertCount > 0 || TriCount > 0)
		{
			SumImportedVertices += VertCount;
			SumImportedTriangles += TriCount;
			if (LODIndex == 0)
			{
				LOD0Vertices = VertCount;
				LOD0Triangles = TriCount;
			}

			// Avoid calling GetMorphTargetNames() when uninitialized (sentinel { NAME_None }) so we never unpack bulk data here.
			if (!(SourceModel.CachedMorphTargetNames.Num() == 1 && SourceModel.CachedMorphTargetNames[0] == NAME_None))
			{
				NumMorphTargets = FMath::Max<int64>(NumMorphTargets, SourceModel.CachedMorphTargetNames.Num());
			}
		}
		else if (LODIndex > 0)
		{
			++NumGeneratedLODs;
		}
	}

	if (SumImportedVertices == 0 && SumImportedTriangles == 0)
	{
		return 1024ll * 1024ll * static_cast<int64>(CVarMemoryForSkeletalMeshAssetCompile.GetValueOnAnyThread());
	}

	// Empirically fitted upper bound across stratified Fortnite skeletal meshes (direct and legacy paths):
	//   128 MiB base
	// + 2 KiB / imported vertex + 1 KiB / imported triangle (mesh description, conversion, render buffers)
	// + 128 B / (LOD0 vertex * morph target) + 2 MiB / morph target (morph deltas + normal rebuild)
	// + 2.5 KiB / (LOD0 triangle * generated LOD) (parallel quadric reduction working sets)
	constexpr int64 BaseOverheadBytes = 128ll * 1024ll * 1024ll;
	constexpr int64 BytesPerImportedVertex = 2048ll;
	constexpr int64 BytesPerImportedTriangle = 1024ll;
	constexpr int64 BytesPerMorphVertex = 128ll;
	constexpr int64 BytesPerMorphFixed = 2ll * 1024ll * 1024ll;
	constexpr int64 BytesPerGeneratedLODTriangle = 2560ll;

	const int64 EstimateBytes = BaseOverheadBytes
		+ BytesPerImportedVertex * SumImportedVertices
		+ BytesPerImportedTriangle * SumImportedTriangles
		+ BytesPerMorphVertex * LOD0Vertices * NumMorphTargets
		+ BytesPerMorphFixed * NumMorphTargets
		+ BytesPerGeneratedLODTriangle * LOD0Triangles * NumGeneratedLODs;

	return EstimateBytes;
}

bool USkeletalMesh::HasCompileDependencies() const
{
	return IsNaniteAssembly() || ClothDependencyCache.Num();
}

bool USkeletalMesh::HasAnyDependenciesCompiling() const
{
	for (USkeletalMesh* Dependency : AssemblyReferenceCache)
	{
		if (Dependency && Dependency->IsCompiling())
		{
			return true;
		}
	}
	for (const TWeakObjectPtr<USkinnedAsset>& Dependency : ClothDependencyCache)
	{
		if (USkinnedAsset* const ResolvedDependency = Dependency.Get())
		{
			if (ResolvedDependency && ResolvedDependency->IsCompiling())
			{
				return true;
			}
		}
	}
	return false;
}

TArray<USkinnedAsset*> USkeletalMesh::GetSkinnedAssetDependencies() const
{
	TArray<USkinnedAsset*> Deps;
	Deps.Reserve(AssemblyReferenceCache.Num() + ClothDependencyCache.Num());
	for (USkeletalMesh* SkeletalMesh : GetCachedNaniteAssemblyReferences())
	{
		if (SkeletalMesh)
		{
			Deps.Add(SkeletalMesh);
		}
	}
	for (const TWeakObjectPtr<USkinnedAsset>& Dependency : ClothDependencyCache)
	{
		if (USkinnedAsset* const ResolvedDependency = Dependency.Get())
		{
			Deps.Add(ResolvedDependency);
		}
	}
	return Deps;
}

void USkeletalMesh::OnNaniteAssemblyReferenceCached(USkeletalMesh* Reference)
{
	// Called from another mesh's notification; what the rebuild reads is a build input of this mesh's package.
	UE_TRACK_REFERENCING_PACKAGE_SCOPED(this, PackageAccessTrackingOps::NAME_CookerBuildObject);
	// Building the DDC key reads every assembly part, so a part that is still compiling or locked by LockPropertiesUntil()
	// would force the game thread to wait on its parked async task and deadlock. The last part to finish broadcasts PostMeshCached again.
	if (!IsCompiling() && !HasAnyDependenciesCompiling())
	{
		// Check to see if we need to rebuild and recache render data for the running platform
		FString CurrentDDCKey = BuildDerivedDataKey(GetTargetPlatformManagerRef().GetRunningTargetPlatform());
		FSkeletalMeshRenderData* PlatformRenderData = GetSkeletalMeshRenderData();
		while (PlatformRenderData && PlatformRenderData->DerivedDataKey != CurrentDDCKey)
		{
			PlatformRenderData = PlatformRenderData->NextCachedRenderData.Get();
		}

		if (PlatformRenderData == nullptr)
		{
			Build();
		}
	}
}

#endif

bool USkeletalMesh::HasActiveClothingAssets() const
{
#if WITH_EDITOR
	return ComputeActiveClothingAssets();
#else
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return bHasActiveClothingAssets;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
#endif
}

bool USkeletalMesh::HasActiveClothingAssetsForLOD(int32 LODIndex) const
{
	if (FSkeletalMeshRenderData* Resource = GetResourceForRendering())
	{
		if (Resource->LODRenderData.IsValidIndex(LODIndex))
		{
			const FSkeletalMeshLODRenderData& LodData = Resource->LODRenderData[LODIndex];
			const int32 NumSections = LodData.RenderSections.Num();
			for (int32 SectionIdx = 0; SectionIdx < NumSections; ++SectionIdx)
			{
				const FSkelMeshRenderSection& Section = LodData.RenderSections[SectionIdx];

				if (Section.ClothingData.AssetGuid.IsValid())
				{
					return true;
				}
			}
		}
	}

	return false;
}

bool USkeletalMesh::ComputeActiveClothingAssets() const
{
	if (FSkeletalMeshRenderData* Resource = GetResourceForRendering())
	{
		for (const FSkeletalMeshLODRenderData& LodData : Resource->LODRenderData)
		{
			const int32 NumSections = LodData.RenderSections.Num();
			for (int32 SectionIdx = 0; SectionIdx < NumSections; ++SectionIdx)
			{
				const FSkelMeshRenderSection& Section = LodData.RenderSections[SectionIdx];

				if(Section.ClothingData.AssetGuid.IsValid())
				{
					return true;
				}
			}
		}
	}

	return false;
}

bool USkeletalMesh::NeedCPUData(int32 LODIndex) const
{
	return GetSamplingInfo().IsSamplingEnabled(this, LODIndex);
}

#if WITH_EDITOR
// Meshes create their render resources at the end of PostLoad or of a build, only when the process can render.
static UE::RenderCore::FOnRenderingAvailableRegistration GSkeletalMeshesRenderingAvailable(ERenderingAvailablePhase::Resources, []()
{
	UE::RenderCore::RedoForAllObjects<USkeletalMesh>([](USkeletalMesh& Mesh)
	{
		if (Mesh.GetResourceForRendering() && !Mesh.GetResourceForRendering()->IsInitialized())
		{
			Mesh.InitResources();
		}
	});
});
#endif // WITH_EDITOR

void USkeletalMesh::InitResources()
{
	LLM_SCOPE_BYNAME(TEXT("SkeletalMesh/InitResources")); // This is an important test case for SCOPE_BYNAME without a matching LLM_DEFINE_TAG

	UpdateUVChannelData(false);
	CachedSRRState.Clear();

	FSkeletalMeshRenderData* SkelMeshRenderData = GetResourceForRendering();
	if (SkelMeshRenderData)
	{
#if WITH_EDITOR
		//Editor sanity check, we must ensure all the data is in sync between LODModel, RenderData and UserSectionsData
		if (GetImportedModel())
		{
			for (int32 LODIndex = 0; LODIndex < GetLODNum(); ++LODIndex)
			{
				if (!GetImportedModel()->LODModels.IsValidIndex(LODIndex) || !GetSkeletalMeshRenderData()->LODRenderData.IsValidIndex(LODIndex))
				{
					continue;
				}
				const FSkeletalMeshLODModel& ImportLODModel = GetImportedModel()->LODModels[LODIndex];
				FSkeletalMeshLODRenderData& RenderLODModel = GetSkeletalMeshRenderData()->LODRenderData[LODIndex];
				checkf(ImportLODModel.Sections.Num() == RenderLODModel.RenderSections.Num(), TEXT("Mismatch between import and render LOD model section count for %s LOD %d. %d vs %d"),
					*GetPathName(), LODIndex, ImportLODModel.Sections.Num(), RenderLODModel.RenderSections.Num());
				for (int32 SectionIndex = 0; SectionIndex < ImportLODModel.Sections.Num(); ++SectionIndex)
				{
					const FSkelMeshSection& ImportSection = ImportLODModel.Sections[SectionIndex];
					
					//In Editor we want to make sure the data is in sync between UserSectionsData and LODModel Sections
					const FSkelMeshSourceSectionUserData& SectionUserData = ImportLODModel.UserSectionsData.FindChecked(ImportSection.OriginalDataSectionIndex);
					bool bImportDataInSync = SectionUserData.bDisabled == ImportSection.bDisabled &&
						SectionUserData.bCastShadow == ImportSection.bCastShadow &&
						SectionUserData.bVisibleInRayTracing == ImportSection.bVisibleInRayTracing &&
						SectionUserData.bRecomputeTangent == ImportSection.bRecomputeTangent &&
						SectionUserData.RecomputeTangentsVertexMaskChannel == ImportSection.RecomputeTangentsVertexMaskChannel;
					//Check the cloth only for parent section, since chunked section should not have cloth
					if (bImportDataInSync && ImportSection.ChunkedParentSectionIndex == INDEX_NONE)
					{
						bImportDataInSync = SectionUserData.CorrespondClothAssetIndex == ImportSection.CorrespondClothAssetIndex &&
							SectionUserData.ClothingData.AssetGuid == ImportSection.ClothingData.AssetGuid &&
							SectionUserData.ClothingData.AssetLodIndex == ImportSection.ClothingData.AssetLodIndex;
					}
					
					//In Editor we want to make sure the data is in sync between UserSectionsData and RenderSections
					const FSkelMeshRenderSection& RenderSection = RenderLODModel.RenderSections[SectionIndex];
					bool bRenderDataInSync = SectionUserData.bDisabled == RenderSection.bDisabled &&
						SectionUserData.bCastShadow == RenderSection.bCastShadow &&
						SectionUserData.bVisibleInRayTracing == RenderSection.bVisibleInRayTracing &&
						SectionUserData.bRecomputeTangent == RenderSection.bRecomputeTangent &&
						SectionUserData.RecomputeTangentsVertexMaskChannel == RenderSection.RecomputeTangentsVertexMaskChannel &&
						SectionUserData.CorrespondClothAssetIndex == RenderSection.CorrespondClothAssetIndex &&
						SectionUserData.ClothingData.AssetGuid == RenderSection.ClothingData.AssetGuid &&
						SectionUserData.ClothingData.AssetLodIndex == RenderSection.ClothingData.AssetLodIndex;

					if (!bImportDataInSync || !bRenderDataInSync)
					{
						UE_ASSET_LOG(LogSkeletalMesh, Error, this, TEXT("Data out of sync in lod %d. bImportDataInSync=%d, bRenderDataInSync=%d. This happen when DDC cache has corrupted data (Key has change during the skeletalmesh build)"), LODIndex, bImportDataInSync, bRenderDataInSync);
					}
				}
			}
		}
#endif
		bool bAllLODsLookValid = true;	// TODO figure this out
		for (int32 LODIdx = 0; LODIdx < GetSkeletalMeshRenderData()->LODRenderData.Num(); ++LODIdx)
		{
			const FSkeletalMeshLODRenderData& LODRenderData = GetSkeletalMeshRenderData()->LODRenderData[LODIdx];
			if (!LODRenderData.GetNumVertices() && (!LODRenderData.bIsLODOptional || LODRenderData.BuffersSize > 0))
			{
				bAllLODsLookValid = false;
				break;
			}
		}

		{
			const int32 NumLODs = SkelMeshRenderData->LODRenderData.Num();
			const int32 MinFirstLOD = GetMinLodIdx(true);

			CachedSRRState.NumNonStreamingLODs = SkelMeshRenderData->NumInlinedLODs;
			CachedSRRState.NumNonOptionalLODs = SkelMeshRenderData->NumNonOptionalLODs;
			// Limit the number of LODs based on MinLOD value.
			CachedSRRState.MaxNumLODs = FMath::Clamp<int32>(NumLODs - MinFirstLOD, SkelMeshRenderData->NumInlinedLODs, NumLODs);
			CachedSRRState.AssetLODBias = MinFirstLOD;
			CachedSRRState.LODBiasModifier = SkelMeshRenderData->LODBiasModifier;
			// The optional LOD might be culled now.
			CachedSRRState.NumNonOptionalLODs = FMath::Min(CachedSRRState.NumNonOptionalLODs, CachedSRRState.MaxNumLODs);
			// Set LOD count to fit the current state.
			CachedSRRState.NumResidentLODs = NumLODs - SkelMeshRenderData->CurrentFirstLODIdx;
			CachedSRRState.NumRequestedLODs = CachedSRRState.NumResidentLODs;
			// Set whether the mips can be streamed.
			CachedSRRState.bSupportsStreaming = !NeverStream && bAllLODsLookValid && CachedSRRState.NumNonStreamingLODs != CachedSRRState.MaxNumLODs;
		}

		// TODO : Update RenderData->CurrentFirstLODIdx based on whether IStreamingManager::Get().IsRenderAssetStreamingEnabled(EStreamableRenderAssetType::SkeletalMesh).

		UE::SkeletalMeshRenderData::InitResources(*SkelMeshRenderData, GetHasVertexColors(), *this);
		CachedSRRState.bHasPendingInitHint = true;

		// For now in the editor force all LODs to stream to make sure tools have all LODs available
		if (GIsEditor && CachedSRRState.bSupportsStreaming)
		{
			bForceMiplevelsToBeResident = true;
		}
	}

	LinkStreaming();
}


void USkeletalMesh::ReleaseResources()
{
	FSkeletalMeshRenderData* SkelMeshRenderData = GetResourceForRendering();
	if (SkelMeshRenderData && SkelMeshRenderData->IsInitialized())
	{

		if(GIsEditor && !GIsPlayInEditorWorld)
		{
			//Flush the rendering command to be sure there is no command left that can create/modify a rendering ressource
			FlushRenderingCommands();
		}

		UE::SkeletalMeshRenderData::ReleaseResources(*SkelMeshRenderData);

		// insert a fence to signal when these commands completed
		ReleaseResourcesFence.BeginFence();
	}
}

#if WITH_EDITORONLY_DATA
int32 USkeletalMesh::GetNumImportedVertices() const
{
	const FSkeletalMeshModel* SkeletalMeshModel = GetImportedModel();
	if (SkeletalMeshModel && !SkeletalMeshModel->LODModels.IsEmpty())
	{
		const int32 MaxIndex = SkeletalMeshModel->LODModels[0].MaxImportVertex;
		return (MaxIndex > 0) ? (MaxIndex + 1) : 0;
	}

	return 0;
}
#endif

const FMeshUVChannelInfo* USkeletalMesh::GetUVChannelData(int32 MaterialIndex) const
{
	if (GetMaterials().IsValidIndex(MaterialIndex))
	{
		ensure(GetMaterials()[MaterialIndex].UVChannelData.bInitialized);
		return &GetMaterials()[MaterialIndex].UVChannelData;
	}

	return nullptr;
}

void USkeletalMesh::GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize)
{
	Super::GetResourceSizeEx(CumulativeResourceSize);
	// Default implementation handles subobjects

	if (GetSkeletalMeshRenderData())
	{
		GetSkeletalMeshRenderData()->GetResourceSizeEx(CumulativeResourceSize);
	}

	CumulativeResourceSize.AddDedicatedSystemMemoryBytes(GetRefBasesInvMatrix().GetAllocatedSize());
	CumulativeResourceSize.AddDedicatedSystemMemoryBytes(GetRefSkeleton().GetDataSize());
}

int32 USkeletalMesh::CalcCumulativeLODSize(int32 NumLODs) const
{
	uint32 Accum = 0;
	const int32 LODCount = GetLODNum();
	const int32 LastLODIdx = LODCount - NumLODs;
	for (int32 LODIdx = LODCount - 1; LODIdx >= LastLODIdx; --LODIdx)
	{
		Accum += GetSkeletalMeshRenderData()->LODRenderData[LODIdx].BuffersSize;
	}
	check(Accum >= 0u);
	return Accum;
}

FIoFilenameHash USkeletalMesh::GetMipIoFilenameHash(const int32 MipIndex) const
{
	if (GetSkeletalMeshRenderData() && GetSkeletalMeshRenderData()->LODRenderData.IsValidIndex(MipIndex))
	{
		return GetSkeletalMeshRenderData()->LODRenderData[MipIndex].StreamingBulkData.GetIoFilenameHash();
	}
	else
	{
		return INVALID_IO_FILENAME_HASH;
	}
}

bool USkeletalMesh::DoesMipDataExist(const int32 MipIndex) const
{
	return GetSkeletalMeshRenderData() && GetSkeletalMeshRenderData()->LODRenderData.IsValidIndex(MipIndex) && GetSkeletalMeshRenderData()->LODRenderData[MipIndex].StreamingBulkData.DoesExist();
}

bool USkeletalMesh::HasPendingRenderResourceInitialization() const
{
	// Verify we're not compiling before accessing the renderdata to avoid forcing the compilation
	// to finish during garbage collection. If we're still compiling, the render data has not
	// yet been created, hence it is not possible we're actively streaming anything from it...

	// Only check !bReadyForStreaming if the render data is initialized from UE::SkeletalMeshRenderData::InitResources(), 
	// otherwise no render commands are pending and the state will never resolve.
	// Note that bReadyForStreaming is set on the renderthread.
	return !IsCompiling() && GetSkeletalMeshRenderData() && GetSkeletalMeshRenderData()->IsInitialized() && !GetSkeletalMeshRenderData()->bReadyForStreaming;
}

bool USkeletalMesh::StreamOut(int32 NewMipCount)
{
	check(IsInGameThread());
	
	FSkeletalMeshRenderData* RenderData = GetResourceForRendering();
	if (!RenderData || !RenderData->IsInitialized())
	{
		return false;
	}
	
	if (!HasPendingInitOrStreaming() && CachedSRRState.StreamOut(NewMipCount))
	{
		PendingUpdate = new FSkeletalMeshStreamOut(this);
		return !PendingUpdate->IsCancelled();
	}
	return false;
}

bool USkeletalMesh::StreamIn(int32 NewMipCount, bool bHighPrio)
{
	check(IsInGameThread());
	
	FSkeletalMeshRenderData* RenderData = GetResourceForRendering();
	if (!RenderData || !RenderData->IsInitialized())
	{
		return false;
	}
	
	if (!HasPendingInitOrStreaming() && CachedSRRState.StreamIn(NewMipCount))
	{
		FRenderAssetUpdate::EThreadType CreateResourcesThread = GRHISupportsAsyncTextureCreation
			? FRenderAssetUpdate::TT_Async
			: FRenderAssetUpdate::TT_Render;

#if WITH_EDITOR
		// If editor data is available for the current platform, and the package isn't actually cooked.
		if (FPlatformProperties::HasEditorOnlyData() && !GetOutermost()->bIsCookedForEditor)
		{
			PendingUpdate = new FSkeletalMeshStreamIn_DDC(this, CreateResourcesThread);
		}
		else
#endif
		{
			PendingUpdate = new FSkeletalMeshStreamIn_IO(this, bHighPrio, CreateResourcesThread);
		}
		return !PendingUpdate->IsCancelled();
	}
	return false;
}

void USkeletalMesh::CancelAllPendingStreamingActions()
{
	FlushRenderingCommands();

	for (TObjectIterator<USkeletalMesh> It; It; ++It)
	{
		(*It)->CancelPendingStreamingRequest();
	}

	FlushRenderingCommands();
}

/**
 * Operator for MemCount only, so it only serializes the arrays that needs to be counted.
*/
FArchive &operator<<( FArchive& Ar, FSkeletalMeshLODInfo& I )
{
	Ar << I.LODMaterialMap;

#if WITH_EDITORONLY_DATA
	if ( Ar.IsLoading() && Ar.UEVer() < VER_UE4_MOVE_SKELETALMESH_SHADOWCASTING )
	{
		Ar << I.bEnableShadowCasting_DEPRECATED;
	}
#endif

	// fortnite version
	Ar.UsingCustomVersion(FFortniteMainBranchObjectVersion::GUID);
	Ar.UsingCustomVersion(FSkeletalMeshCustomVersion::GUID);
	if (Ar.CustomVer(FSkeletalMeshCustomVersion::GUID) < FSkeletalMeshCustomVersion::RemoveTriangleSorting)
	{
		uint8 DummyTriangleSorting;
		Ar << DummyTriangleSorting;

		uint8 DummyCustomLeftRightAxis;
		Ar << DummyCustomLeftRightAxis;

		FName DummyCustomLeftRightBoneName;
		Ar << DummyCustomLeftRightBoneName;
		}


	return Ar;
}

void RefreshSkelMeshOnPhysicsAssetChange(const USkeletalMesh* InSkeletalMesh)
{
	if (InSkeletalMesh)
	{
		for (FThreadSafeObjectIterator Iter(USkeletalMeshComponent::StaticClass()); Iter; ++Iter)
		{
			USkeletalMeshComponent* SkeletalMeshComponent = Cast<USkeletalMeshComponent>(*Iter);
			// if PhysicsAssetOverride is null, it uses SkeletalMesh Physics Asset, so I'll need to update here
			if  (SkeletalMeshComponent->GetSkeletalMeshAsset() == InSkeletalMesh &&
				 SkeletalMeshComponent->PhysicsAssetOverride == nullptr)
			{
				// it needs to recreate IF it already has been created
				if (SkeletalMeshComponent->IsPhysicsStateCreated())
				{
					// do not call SetPhysAsset as it will setup physics asset override
					SkeletalMeshComponent->RecreatePhysicsState();
					SkeletalMeshComponent->UpdateHasValidBodies();
				}
			}
		}
#if WITH_EDITOR
		FEditorSupportDelegates::RedrawAllViewports.Broadcast();
#endif // WITH_EDITOR
	}
}

#if WITH_EDITOR

int32 USkeletalMesh::StackPostEditChange()
{
	check(PostEditChangeStackCounter >= 0);
	//Return true if this is the first stack ID
	PostEditChangeStackCounter++;
	return PostEditChangeStackCounter;
}

int32 USkeletalMesh::UnStackPostEditChange()
{
	check(PostEditChangeStackCounter > 0);
	PostEditChangeStackCounter--;
	return PostEditChangeStackCounter;
}

void USkeletalMesh::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	static const FName bSupportRayTracingPropName = GET_MEMBER_NAME_CHECKED(USkeletalMesh, bSupportRayTracing);
	static const FName RayTracingMinLODPropName = GET_MEMBER_NAME_CHECKED(USkeletalMesh, RayTracingMinLOD);
	static const FName ClothLODBiasModePropName = GET_MEMBER_NAME_CHECKED(USkeletalMesh, ClothLODBiasMode);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	static const FName PhysicsAssetPropName = FSkeletalMeshEngineData::GetPhysicsAssetMemberName();

	check(IsInGameThread());

	if (PostEditChangeStackCounter > 0)
	{
		//Ignore those call when we have an active delay stack
		return;
	}
	
	//Block any re-entrant call by incrementing PostEditChangeStackCounter. It will be decremented when we exit scope.
	constexpr bool bCallPostEditChange = false;
	constexpr bool bReRegisterComponents = false;
	FScopedSkeletalMeshPostEditChange BlockRecursiveCallScope(this, bCallPostEditChange, bReRegisterComponents);

	FProperty* PropertyThatChanged = PropertyChangedEvent.Property;
	
	
	if (GIsEditor &&
		PropertyThatChanged &&
		(PropertyThatChanged->GetFName() == bSupportRayTracingPropName ||
		 PropertyThatChanged->GetFName() == RayTracingMinLODPropName ||
		 PropertyThatChanged->GetFName() == ClothLODBiasModePropName))
	{
		// Update the extra cloth deformer mapping LOD bias using this cloth entry
		for (UClothingAssetBase* const ClothingAsset : GetPartial<FSkeletalMeshEngineData>().GetMeshClothingAssets())
		{
			if (ClothingAsset)
			{
				ClothingAsset->UpdateAllLODBiasMappings(this);
			}
		}

		// Invalidate the DDC, since the bias mappings are cached with the mesh sections, this needs to be done before the call to Build()
		InvalidateDeriveDataCacheGUID();
	}

	bool bWasBuilt = false;
	bool bHasToReregisterComponent = false;
	// Don't invalidate render data when dragging sliders, too slow
	if (PropertyChangedEvent.ChangeType != EPropertyChangeType::Interactive)
	{
		Build();
		bWasBuilt = true;
		bHasToReregisterComponent = true;
	}

	if( GIsEditor &&
		PropertyThatChanged &&
		PropertyThatChanged->GetFName() == PhysicsAssetPropName )
	{
		RefreshSkelMeshOnPhysicsAssetChange(this);
	}

	if ( GIsEditor &&
		 PropertyThatChanged &&
		 PropertyThatChanged->GetFName() == FSkeletalMeshEngineData::GetEnablePerPolyCollisionMemberName()
		)
	{
		GetPartial<FSkeletalMeshEngineData>().BuildPhysicsData();
	}

	if (FProperty* MemberProperty = PropertyChangedEvent.MemberProperty)
	{
		if (MemberProperty->GetFName() == GetPositiveBoundsExtensionMemberName() ||
			MemberProperty->GetFName() == GetNegativeBoundsExtensionMemberName())
		{
			// If the bounds extensions change, recalculate extended bounds.
			ValidateBoundsExtension();
			CalculateExtendedBounds();
			bHasToReregisterComponent = true;
		}
	}
		
	if (PropertyThatChanged && PropertyThatChanged->GetFName() == FSkeletalMeshEngineData::GetPostProcessAnimBlueprintMemberName())
	{
		bHasToReregisterComponent = true;
	}

	if (bHasToReregisterComponent)
	{
		FScopedSkeletalMeshReregisterContexts ReregisterContext(this);
	}

	// Those are already handled by the Build method, no need to process those if Build() has been called.
	if (!bWasBuilt)
	{
		if (PropertyThatChanged && PropertyChangedEvent.MemberProperty)
		{
			if (PropertyChangedEvent.MemberProperty->GetFName() == GetSamplingInfoMemberName())
			{
				GetSamplingInfoInternal().BuildRegions(this);
			}
			else if (PropertyChangedEvent.MemberProperty->GetFName() == GET_MEMBER_NAME_CHECKED(FSkeletalMeshLODInfo, bSupportUniformlyDistributedSampling))
			{
				GetSamplingInfoInternal().BuildWholeMesh(this);
			}
		}
		else
		{
			//Rebuild the lot. No property could mean a reimport.
			GetSamplingInfoInternal().BuildRegions(this);
			GetSamplingInfoInternal().BuildWholeMesh(this);
		}

		UpdateUVChannelData(true);
		GetPartial<FSkeletalMeshBuildData>().UpdateGenerateUpToData();
	}

	OnMeshChanged.Broadcast();

	for (UAssetUserData* Datum : AssetUserData)
	{
		if (Datum != nullptr)
		{
			Datum->PostEditChangeOwner(PropertyChangedEvent);
		}
	}
	for (UAssetUserData* Datum : GetAssetUserDataEditorOnly())
	{
		if (Datum != nullptr)
		{
			Datum->PostEditChangeOwner(PropertyChangedEvent);
		}
	}

	UpdateSkeletalMaterialsInfoCache(GetMaterials());

	Super::PostEditChangeProperty(PropertyChangedEvent);

	//The stack counter here should be 1 since the BlockRecursiveCallScope protection has the lock and it will be decrement to 0 when we get out of the function scope
	check(PostEditChangeStackCounter == 1);
}

bool USkeletalMesh::IsTransacting() const
{
	return bTransacting;
}

void USkeletalMesh::PreEditChange(FProperty* PropertyAboutToChange)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(USkeletalMesh::PreEditChange);

	//Don't call finish compile if this skeletal mesh is compiling and we are in a FSkinnedAssetAsyncBuildScope for this skeletal mesh.
	//If on the game thread we call LockPropertyUntil and we call PreEditChange after, in such a case a deadlock will happen if
	//we call finish compile on this skeletal mesh.
	if (FSkinnedAssetAsyncBuildScope::ShouldWaitOnLockedProperties(this))
	{
		// Tell the compiler to finish compiling us if we have a pending
		// compilation ongoing plus any dependency (i.e. UGroomBindings).
		FAssetCompilingManager::Get().FinishCompilationForObjects({ this });
	}

	Super::PreEditChange(PropertyAboutToChange);
}

void USkeletalMesh::PreEditUndo()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(USkeletalMesh::PreEditUndo);

	// Tell the compiler to finish compiling us if we have a pending
	// compilation ongoing plus any dependency (i.e. UGroomBindings).
	FAssetCompilingManager::Get().FinishCompilationForObjects({ this });

	// Remove any cached linkup in case the reference skeleton changes
	if (USkeleton* Skel = GetPartial<FSkeletalMeshEngineData>().GetSkeleton())
	{
		Skel->RemoveLinkup(this);
	}

	bTransacting = true;

	Super::PreEditUndo();
}

void USkeletalMesh::PostEditUndo()
{
	check(IsInGameThread());

	// Rebuild the reference skeleton before Super::PostEditUndo builds the mesh and re-registers its components.
	if (const USkeleton* Skeleton = GetPartial<FSkeletalMeshEngineData>().GetSkeleton())
	{
		constexpr bool bRebuildNameMap = false;
		USkeleton::RebuildRefSkeleton(GetRefSkeleton(), Skeleton, bRebuildNameMap);
	}

	Super::PostEditUndo();
	
	{
		FScopedSkeletalMeshReregisterContexts ReregisterContext(this);
	}

	RebuildMorphTargetIndexMap();

	UpdateSkeletalMaterialsInfoCache(GetMaterials());

	bTransacting = false;
}

void USkeletalMesh::CheckForValidMinLODs(FPerQualityLevelInt& QualityLocalMinLOD, FPerPlatformInt& LocalMinLOD, int32& OutMinAvailableLOD, TArray<TPair<int32, FName>>& OutInvalidMinLODs) const
{
	const FSkeletalMeshRenderData* LocalRenderData = GetSkeletalMeshRenderData();
	if (!LocalRenderData)
	{
		return;
	}

	OutMinAvailableLOD = FMath::Max<int32>(LocalRenderData->LODRenderData.Num() - 1, 0);

	auto CheckValidMinLOD = [LocalRenderData, OutMinAvailableLOD, &OutInvalidMinLODs](int32& LODIdx, FName OverrideName)
	{
		if (!LocalRenderData->LODRenderData.IsValidIndex(LODIdx))
		{
			OutInvalidMinLODs.Emplace(LODIdx, OverrideName);
			LODIdx = OutMinAvailableLOD;
		}
	};

	if (IsMinLodQualityLevelEnable())
	{
		QualityLocalMinLOD = GetQualityLevelMinLod();
		CheckValidMinLOD(QualityLocalMinLOD.Default, NAME_None);

		for (TMap<int32, int32>::TIterator It(QualityLocalMinLOD.PerQuality); It; ++It)
		{
			CheckValidMinLOD(It.Value(), QualityLevelProperty::QualityLevelToFName(It.Key()));
		}
	}
	else
	{
		LocalMinLOD = GetMinLod();
		CheckValidMinLOD(LocalMinLOD.Default, NAME_None);

		for (TMap<FName, int32>::TIterator It(LocalMinLOD.PerPlatform); It; ++It)
		{
			CheckValidMinLOD(It.Value(), It.Key());
		}
	}
}

EDataValidationResult USkeletalMesh::IsDataValid(FDataValidationContext& Context) const
{
	EDataValidationResult ValidationResult = Super::IsDataValid(Context);
	// Do not validate a cooked skeletal mesh asset.
	if (GetPackage()->HasAnyPackageFlags(PKG_Cooked) == false)
	{
		const USkeleton* Skeleton = GetPartial<FSkeletalMeshEngineData>().GetSkeleton();
		if (!Skeleton)
		{
			//We must have a valid skeleton
			Context.AddError(LOCTEXT("SkeletalMeshValidation_NoSkeleton", "This skeletal mesh asset has no Skeleton. Skeletal mesh asset need a valid skeleton."));
			ValidationResult = EDataValidationResult::Invalid;
		}
		else
		{
			//Validate if the skeleton is compatible with this skeletal mesh
			if (!Skeleton->IsCompatibleMesh(this))
			{
				Context.AddError(FText::Format(LOCTEXT("SkeletalMeshValidation_IncompatibleSkeleton", "This skeletal mesh asset has an incompatible Skeleton '{0}'. Assign a compatible skeleton to this skeletal mesh asset."), FText::FromString(GetPathNameSafe(Skeleton))));
				ValidationResult = EDataValidationResult::Invalid;
			}
		}
		
		const int32 NumRealBones = GetRefSkeleton().GetRawBoneNum();
		const TArray<FTransform>& RawRefBonePose = GetRefSkeleton().GetRawRefBonePose();

		// Precompute the Mesh.RefBasesInverse.
		for (int32 BoneIndex = 0; BoneIndex < NumRealBones; BoneIndex++)
		{
			//Validate skeleton bone index
			if (!GetRefSkeleton().IsValidRawIndex(BoneIndex))
			{
				Context.AddError(LOCTEXT("SkeletalMeshValidation_InvalidBoneIndex", "This skeletal mesh asset has invalid bone index. Asset is corrupted and must be re-create"));
				ValidationResult = EDataValidationResult::Invalid;
			}

			//Validate Parent bone index
			if (BoneIndex > 0)
			{
				int32 Parent = GetRefSkeleton().GetRawParentIndex(BoneIndex);
				if (!GetRefSkeleton().IsValidRawIndex(Parent))
				{
					Context.AddError(LOCTEXT("SkeletalMeshValidation_InvalidParentBoneIndex", "This skeletal mesh asset has invalid parent bone index. Asset is corrupted and must be re-create"));
					ValidationResult = EDataValidationResult::Invalid;
				}
			}

			//Validate transform do not contains nan
			const FTransform& BoneTransform = RawRefBonePose[BoneIndex];
			if (BoneTransform.ContainsNaN())
			{
				Context.AddError(LOCTEXT("SkeletalMeshValidation_PoseMatrixContainNan", "This skeletal mesh asset has NAN (invalid float number) value in the pose matrix. Asset is corrupted and must be re-create"));
				ValidationResult = EDataValidationResult::Invalid;
			}
		}
	}

	{
		// check the MinLOD values are all within range
		FPerQualityLevelInt QualityLocalMinLOD;
		FPerPlatformInt LocalMinLOD;
		int32 MinAvailableLOD = INDEX_NONE;
		TArray<TPair<int32, FName>> InvalidMinLODs;
		CheckForValidMinLODs(QualityLocalMinLOD, LocalMinLOD, MinAvailableLOD, InvalidMinLODs);
		if (InvalidMinLODs.Num() > 0)
		{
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
					Context.AddWarning(FText::Format(LOCTEXT("LoadError_BadMinLOD", "Min LOD value of {MinLOD} is out of range 0..{MinAvailLOD}."), Arguments));
				}
				else
				{
					Context.AddWarning(FText::Format(LOCTEXT("LoadError_BadMinLODWithOverride", "Min LOD override of {MinLOD} for {OverrideName} is out of range 0..{MinAvailLOD}."), Arguments));
				}
			}
			// Validation should not fail here, since MinLOD gets fixed up when the asset is loaded
		}
	}

	return ValidationResult;
}

#endif // WITH_EDITOR

void USkeletalMesh::BeginDestroy()
{
	check(IsInGameThread());

	Super::BeginDestroy();

	if (FSkinWeightProfileManager * Manager = FSkinWeightProfileManager::Get(GetWorld()))
	{
		Manager->CancelSkinWeightProfileRequest(this);
	}

#if WITH_EDITOR
	// Before trying to touch GetSkeleton which might cause a wait on the async task,
	// tell the async task we don't need it anymore so it gets cancelled if possible.
	TryCancelAsyncTasks();

	ClearCachedNaniteAssemblyReferences();
#endif

	// remove the cache of link up
	if (USkeleton* Skeleton = GetPartial<FSkeletalMeshEngineData>().GetSkeleton())
	{
		Skeleton->RemoveLinkup(this);
	}

	// Release the mesh's render resources now if no pending streaming op.
	if (!HasPendingInitOrStreaming())
	{
		ReleaseResources();
	}
}

bool USkeletalMesh::IsReadyForFinishDestroy()
{
#if WITH_EDITOR
	// We're being garbage collected and might still have async tasks pending
	if (!TryCancelAsyncTasks())
	{
		return false;
	}
#endif

	if (!Super::IsReadyForFinishDestroy())
	{
		return false;
	}

	// Match BeginDestroy() by checking for HasPendingInitOrStreaming().
	if (HasPendingInitOrStreaming())
	{
		return false;
	}

	ReleaseResources();

	// see if we have hit the resource flush fence
	return ReleaseResourcesFence.IsFenceComplete();
}

#if WITH_EDITOR
void CachePlatform(USkeletalMesh* Mesh, const ITargetPlatform* TargetPlatform, FSkeletalMeshRenderData* PlatformRenderData, const bool bIsSerializeSaving)
{
	//Cache the platform, dcc should be valid so it will be fast
	check(TargetPlatform);

	if (!Mesh->HasCachedNaniteAssemblyReferences() &&
		ensureMsgf(IsInGameThread(), TEXT("Nanite Assembly references were not pre-cached on the game thread. Build will likely fail")))
	{
		Mesh->RecacheNaniteAssemblyReferences();
	}

	FSkinnedAssetBuildContext Context;
	Context.bIsSerializeSaving = bIsSerializeSaving;
	UE::SkeletalMeshRenderData::Cache(*PlatformRenderData, TargetPlatform, Mesh, &Context);
	if (Context.FinishBuildMorphTargetData.IsValid())
	{
		// Morph target is only supported on USkeletalMesh
		Context.FinishBuildMorphTargetData->ApplyEditorData(Mesh, Context.bIsSerializeSaving);
	}
}

static FSkeletalMeshRenderData& GetPlatformSkeletalMeshRenderData(USkeletalMesh* Mesh, const ITargetPlatform* TargetPlatform, const bool bIsSerializeSaving)
{
	const FString PlatformDerivedDataKey = Mesh->BuildDerivedDataKey(TargetPlatform);
	FSkeletalMeshRenderData* PlatformRenderData = Mesh->GetResourceForRendering();
	if (Mesh->GetOutermost()->bIsCookedForEditor)
	{
		check(PlatformRenderData);
		return *PlatformRenderData;
	}

	const bool bTargetRequiresCPUMorphTangents = TargetPlatform != nullptr
		&& !TargetPlatform->IsServerOnly()
		&& UE::MorphTargetBuild::DoesCookTargetRequireCPUMorphTangents(*TargetPlatform);
	const EShaderPlatform TargetMorphShaderPlatform = TargetPlatform != nullptr
		? UE::MorphTargetBuild::GetCookTargetMorphShaderPlatform(*TargetPlatform)
		: GMaxRHIShaderPlatform;

	auto IsMorphBufferCompatibleForPlatform = [Mesh, bTargetRequiresCPUMorphTangents, TargetMorphShaderPlatform](const FSkeletalMeshRenderData& Candidate) -> bool
	{
		if (Mesh->GetNumMorphTargets() == 0)
		{
			return true;
		}
		for (const FSkeletalMeshLODRenderData& LODData : Candidate.LODRenderData)
		{
			if (!LODData.MorphTargetVertexInfoBuffers.IsMorphResourcesInitialized())
			{
				continue;
			}
			if (bTargetRequiresCPUMorphTangents)
			{
				if (LODData.MorphTargetVertexInfoBuffers.IsRHIInitialized()
					|| !LODData.MorphTargetVertexInfoBuffers.IsMorphCPUDataValid()
					|| !LODData.MorphTargetVertexInfoBuffers.HasCookedCPUMorphTangentsForShaderPlatform(TargetMorphShaderPlatform))
				{
					return false;
				}
			}
			else if (LODData.MorphTargetVertexInfoBuffers.HasEncodedTangentsForAllVertices()
				&& FMorphTargetVertexInfoBuffers::IsPlatformShaderSupported(TargetMorphShaderPlatform))
			{
				return false;
			}
		}
		return true;
	};

	while (PlatformRenderData && (PlatformRenderData->DerivedDataKey != PlatformDerivedDataKey || !IsMorphBufferCompatibleForPlatform(*PlatformRenderData)))
	{
		PlatformRenderData = PlatformRenderData->NextCachedRenderData.Get();
	}

	if (PlatformRenderData == nullptr)
	{
		// Cache render data for this platform and insert it in to the linked list.
		PlatformRenderData = new FSkeletalMeshRenderData();
		CachePlatform(Mesh, TargetPlatform, PlatformRenderData, bIsSerializeSaving);
		check(PlatformRenderData->DerivedDataKey == PlatformDerivedDataKey);
		Swap(PlatformRenderData->NextCachedRenderData, Mesh->GetResourceForRendering()->NextCachedRenderData);
		Mesh->GetResourceForRendering()->NextCachedRenderData = TUniquePtr<FSkeletalMeshRenderData>(PlatformRenderData);
	}
	check(PlatformRenderData->DerivedDataKey == PlatformDerivedDataKey);
	check(PlatformRenderData);
	return *PlatformRenderData;
}

FScopedSkeletalMeshRenderData::FScopedSkeletalMeshRenderData(USkeletalMesh* InMesh)
{
	Mesh = InMesh;
	if (Mesh)
	{
		// Lock the skeletal mesh properties since we call USkeletalMesh::Cache() function (through GetPlatformSkeletalMeshRenderData -> CachePlatform -> Cache) 
		// and which could be called by other threads at the same time
		Lock = Mesh->LockPropertiesUntil();
	}
}

FScopedSkeletalMeshRenderData::~FScopedSkeletalMeshRenderData()
{
	if (Lock)
	{
		check(Mesh);
		Lock->Trigger();
		//After we trigger the event we must tick the FSkinnedAssetCompilingManager so it clear the skeletal mesh AsyncTask and call
		//FinishAsyncTaskInternal to terminate the LockPropertiesUntil
		FSkinnedAssetCompilingManager::Get().FinishCompilation({ Mesh });
	}

	Data = nullptr;
	Mesh = nullptr;
	Lock = nullptr;
}

const FSkeletalMeshRenderData* FScopedSkeletalMeshRenderData::GetData() const
{
	return Data;
}

void USkeletalMesh::GetPlatformSkeletalMeshRenderData(const ITargetPlatform* TargetPlatform, FScopedSkeletalMeshRenderData& Out)
{
	if (Out.Mesh && Out.Lock)
	{
		constexpr bool bIsSerializeSaving = false;
		Out.Data = &::GetPlatformSkeletalMeshRenderData(Out.Mesh, TargetPlatform, bIsSerializeSaving);
	}
}
#endif

LLM_DEFINE_TAG(SkeletalMesh_Serialize); // This is an important test case for LLM_DEFINE_TAG

void USkeletalMesh::Serialize( FArchive& Ar )
{
	LLM_SCOPE_BYNAME(TEXT("SkeletalMesh/Serialize")); // This is an important test case for SCOPE_BYNAME with a matching LLM_DEFINE_TAG
	DECLARE_SCOPE_CYCLE_COUNTER( TEXT("USkeletalMesh::Serialize"), STAT_SkeletalMesh_Serialize, STATGROUP_LoadTime );
	TRACE_CPUPROFILER_EVENT_SCOPE(USkeletalMesh::Serialize);

#if WITH_EDITOR
	// Skip serialization during compilation if told to do so.
	if (IsCompiling() && Ar.ShouldSkipCompilingAssets())
	{
		return;
	}

	// Don't try to finish compilation while still in the loader as we can't possibly have our mesh being compiled if it has not been loaded yet.
	if (!IsInAsyncLoadingThread() && !IsInParallelLoadingThread())
	{
		// Since UPROPERTY are accessed directly by offset during serialization instead of using accessors, 
		// the protection put in place to automatically finish compilation if a locked property is accessed will not work. 
		// We have no choice but to force finish the compilation here to avoid potential race conditions between 
		// async compilation and the serialization.
		FSkinnedAssetCompilingManager::FFinishCompilationOptions FinishCompilationOptions;
		FinishCompilationOptions.bIncludeDependentAssets = Ar.IsLoading(); // Wait for dependent assets if we're about to be editing ourselves
		FSkinnedAssetCompilingManager::Get().FinishCompilation({ this }, FinishCompilationOptions);
	}

	if (Ar.IsSaving() && !Ar.IsCooking())
	{
		// If saving out to disk, ensure that all source models have had their raw mesh bulk data converted to mesh description,
		// since the bulk data won't be reloaded.
		for (int32 LODIndex = 0; LODIndex < GetNumSourceModels(); LODIndex++)
		{
			GetSourceModel(LODIndex).EnsureRawMeshBulkDataIsConvertedToNew();
		}
		
		// Ensure source models and LODs match.
		SetNumSourceModels(GetLODNum());

		if (Ar.GetSavePackageData() != nullptr)
		{
			// A null or garbage bulk data object is not exported, so the mesh would be saved without its mesh description and fail
			// to build when it is next loaded. Catch it here, in the session that produced the bad state.
			for (int32 LODIndex = 0; LODIndex < GetNumSourceModels(); LODIndex++)
			{
				ensureMsgf(IsValid(GetSourceModel(LODIndex).MeshDescriptionBulkData),
					TEXT("Saving %s with invalid mesh description bulk data for LOD %d"), *GetPathName(), LODIndex);
			}
		}
	}
	
#endif

	Super::Serialize(Ar);

	Ar.UsingCustomVersion(FFrameworkObjectVersion::GUID);
	Ar.UsingCustomVersion(FEditorObjectVersion::GUID);
	Ar.UsingCustomVersion(FSkeletalMeshCustomVersion::GUID);
	Ar.UsingCustomVersion(FRenderingObjectVersion::GUID);
	Ar.UsingCustomVersion(FFortniteMainBranchObjectVersion::GUID);
	Ar.UsingCustomVersion(FNiagaraObjectVersion::GUID);
	Ar.UsingCustomVersion(FUE5MainStreamObjectVersion::GUID);

	FStripDataFlags StripFlags( Ar );

	FBoxSphereBounds LocalImportedBounds = GetImportedBounds();
	Ar << LocalImportedBounds;
	SetImportedBounds(LocalImportedBounds);

	Ar << GetMaterials();

	Ar << GetRefSkeleton();

	// The inverse ref pose matrices depend only on the raw ref pose. Calculate them here, on the async loading thread,
	// to keep the work out of PostLoad, which runs on the game thread. A transaction restores them further down.
	if (Ar.IsLoading() && !Ar.IsTransacting())
	{
		// Clear the old matrices, or a mesh that loads in place with the same bone count keeps stale ones.
		GetRefBasesInvMatrix().Reset();
		GetCachedComposedRefPoseMatrices().Reset();
		CalculateInvRefMatrices();
	}

	if (Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) >= FFortniteMainBranchObjectVersion::MorphTargetNonUObjectStorage)
	{
		Ar << MorphTargetNames;
		if (Ar.IsLoading())
		{
			RebuildMorphTargetIndexMap();
		}
	}

#if WITH_EDITORONLY_DATA
	// Serialize the source model (if we want editor data)
	if (!StripFlags.IsEditorDataStripped())
	{
		FSkeletalMeshModelLegacyLoadInputs LegacyLoadInputs;
		if (Ar.IsLoading())
		{
			LegacyLoadInputs.bHasVertexColors = GetHasVertexColors();
			for (int32 LODIndex = 0; LODIndex < GetLODNum(); ++LODIndex)
			{
				LegacyLoadInputs.HasLODBeenSimplified.Add(GetLODInfo(LODIndex)->bHasBeenSimplified);
			}
		}
		GetImportedModel()->Serialize(Ar, this, LegacyLoadInputs);
	}
#endif // WITH_EDITORONLY_DATA

	if (Ar.CustomVer(FSkeletalMeshCustomVersion::GUID) >= FSkeletalMeshCustomVersion::SplitModelAndRenderData)
	{
		bool bCooked = Ar.IsCooking();
		Ar << bCooked;

		const bool bIsDuplicating = Ar.HasAnyPortFlags(PPF_Duplicate);

		// Inline the derived data for cooked builds. Never include render data when
		// counting memory as it is included by GetResourceSize.
		if ((bIsDuplicating || bCooked) && !IsTemplate() && !Ar.IsCountingMemory())
		{
			if (Ar.IsLoading())
			{
				SetSkeletalMeshRenderData(MakeUnique<FSkeletalMeshRenderData>());
				UE::SkeletalMeshRenderData::Serialize(*GetSkeletalMeshRenderData(), Ar, *this);
			}
			else if (Ar.IsSaving())
			{

				FSkeletalMeshRenderData* LocalSkeletalMeshRenderData = GetSkeletalMeshRenderData();
				if (bCooked)
				{
#if WITH_EDITORONLY_DATA
					ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
					const ITargetPlatform* ArchiveCookingTarget = Ar.CookingTarget();
					constexpr bool bIsSerializeSaving = true;
					if (ArchiveCookingTarget)
					{
						LocalSkeletalMeshRenderData = &::GetPlatformSkeletalMeshRenderData(this, ArchiveCookingTarget, bIsSerializeSaving);
					}
					else
					{
						//Fall back in case we use an archive that the cooking target has not been set (i.e. Duplicate archive)
						check(RunningPlatform != nullptr);
						LocalSkeletalMeshRenderData = &::GetPlatformSkeletalMeshRenderData(this, RunningPlatform, bIsSerializeSaving);
					}
#endif
				}
				UE::SkeletalMeshRenderData::Serialize(*LocalSkeletalMeshRenderData, Ar, *this);
			}
		}
	}

	// make sure we're counting properly
	if ((!Ar.IsLoading() && !Ar.IsSaving()) || Ar.IsTransacting())
	{
		Ar << GetRefBasesInvMatrix();
	}

	if( Ar.UEVer() < VER_UE4_REFERENCE_SKELETON_REFACTOR )
	{
		TMap<FName, int32> DummyNameIndexMap;
		Ar << DummyNameIndexMap;
	}

	//@todo legacy
	TArray<UObject*> DummyObjs;
	Ar << DummyObjs;

	if (Ar.IsLoading() && Ar.CustomVer(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::TextureStreamingMeshUVChannelData)
	{
		TArray<float> CachedStreamingTextureFactors;
		Ar << CachedStreamingTextureFactors;
	}

#if WITH_EDITORONLY_DATA
	if ( !StripFlags.IsEditorDataStripped() )
	{
		// Backwards compat for old SourceData member
		// Doing a <= check here as no asset from UE streams could ever have been saved at exactly 11, but a stray no-op vesion increment was added
		// in Fortnite/Main meaning some assets there were at exactly version 11. Doing a <= allows us to properly apply this version even to those assets
		if (Ar.IsLoading() && Ar.CustomVer(FSkeletalMeshCustomVersion::GUID) <= FSkeletalMeshCustomVersion::RemoveSourceData)
		{
			bool bHaveSourceData = false;
			Ar << bHaveSourceData;
			if (bHaveSourceData)
			{
				FSkeletalMeshLODModel DummyLODModel;
				DummyLODModel.Serialize(Ar, this, GetHasVertexColors());
			}
		}
	}

	if ( Ar.IsLoading() && Ar.UEVer() < VER_UE4_ASSET_IMPORT_DATA_AS_JSON && !GetPartial<FSkeletalMeshEngineData>().GetAssetImportData())
	{
		// AssetImportData should always be valid
		GetPartial<FSkeletalMeshEngineData>().SetAssetImportData(NewObject<UAssetImportData>(this, TEXT("AssetImportData")));
	}
	
	// SourceFilePath and SourceFileTimestamp were moved into a subobject
	if ( Ar.IsLoading() && Ar.UEVer() < VER_UE4_ADDED_FBX_ASSET_IMPORT_DATA && GetPartial<FSkeletalMeshEngineData>().GetAssetImportData())
	{
		// AssetImportData should always have been set up in the constructor where this is relevant
		FAssetImportInfo Info;
		Info.Insert(FAssetImportInfo::FSourceFile(SourceFilePath_DEPRECATED));
		GetPartial<FSkeletalMeshEngineData>().GetAssetImportData()->SourceData = MoveTemp(Info);
		
		SourceFilePath_DEPRECATED = TEXT("");
		SourceFileTimestamp_DEPRECATED = TEXT("");
	}

	if (Ar.UEVer() >= VER_UE4_APEX_CLOTH)
	{
		if(Ar.CustomVer(FSkeletalMeshCustomVersion::GUID) < FSkeletalMeshCustomVersion::NewClothingSystemAdded)
		{
			// Serialize non-UPROPERTY ApexClothingAsset data.
			for (FClothingAssetData_Legacy& ClothingAsset : GetPartial<FSkeletalMeshEngineData>().GetClothingAssets_DEPRECATED())
			{
				Ar << ClothingAsset;
			}
		}

		if (Ar.UEVer() < VER_UE4_REFERENCE_SKELETON_REFACTOR)
		{
			RebuildRefSkeletonNameToIndexMap();
		}
	}

	if ( Ar.IsLoading() && Ar.UEVer() < VER_UE4_MOVE_SKELETALMESH_SHADOWCASTING )
	{
		// Previous to this version, shadowcasting flags were stored in the LODInfo array
		// now they're in the Materials array so we need to move them over
		MoveDeprecatedShadowFlagToMaterials();
	}

	if (Ar.UEVer() < VER_UE4_SKELETON_ASSET_PROPERTY_TYPE_CHANGE)
	{
		GetPartial<FSkeletalMeshEngineData>().GetPreviewAttachedAssetContainer().SaveAttachedObjectsFromDeprecatedProperties();
	}
#endif

	FSkeletalMeshEngineData& EngineData = GetPartial<FSkeletalMeshEngineData>();
	if (EngineData.GetEnablePerPolyCollision())
	{
		UBodySetup* LocalBodySetup = EngineData.GetBodySetup();
		Ar << LocalBodySetup;
		EngineData.SetBodySetup(LocalBodySetup);
	}

#if WITH_EDITORONLY_DATA
	if (Ar.CustomVer(FEditorObjectVersion::GUID) < FEditorObjectVersion::RefactorMeshEditorMaterials)
	{
		MoveMaterialFlagsToSections();
	}
#endif

#if WITH_EDITORONLY_DATA
	SetRequiresLODScreenSizeConversion(Ar.CustomVer(FFrameworkObjectVersion::GUID) < FFrameworkObjectVersion::LODsUseResolutionIndependentScreenSize);
	SetRequiresLODHysteresisConversion(Ar.CustomVer(FFrameworkObjectVersion::GUID) < FFrameworkObjectVersion::LODHysteresisUseResolutionIndependentScreenSize);
#endif

	if (Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::ConvertReductionSettingOptions)
	{
		for (int32 LodIndex = 1, LODCount = GetLODNum(); LodIndex < LODCount; LodIndex++)
		{
			FSkeletalMeshLODInfo& ThisLODInfo = *GetLODInfo(LodIndex);
			// prior to this version, both of them were used
			ThisLODInfo.ReductionSettings.ReductionMethod = SMOT_TriangleOrDeviation;
			if (ThisLODInfo.ReductionSettings.MaxDeviationPercentage == 0.f)
			{
				// 0.f and 1.f should produce same result. However, it is bad to display 0.f in the slider
				// as 0.01 and 0.f causes extreme confusion. 
				ThisLODInfo.ReductionSettings.MaxDeviationPercentage = 1.f;
			}
		}
	}

	if (Ar.IsLoading() && Ar.CustomVer(FEditorObjectVersion::GUID) < FEditorObjectVersion::SkeletalMeshBuildRefactor)
	{
		for (int32 LodIndex = 0, LODCount = GetLODNum(); LodIndex < LODCount; LodIndex++)
		{
			FSkeletalMeshLODInfo& ThisLODInfo = *GetLODInfo(LodIndex);
			// Restore the deprecated settings
			ThisLODInfo.BuildSettings.bUseFullPrecisionUVs = bUseFullPrecisionUVs_DEPRECATED;
			ThisLODInfo.BuildSettings.bUseHighPrecisionTangentBasis = bUseHighPrecisionTangentBasis_DEPRECATED;
			ThisLODInfo.BuildSettings.bRemoveDegenerates = true;
			//We cannot get back the imported build option here since those option are store in the UAssetImportData which FBX has derive in the UnrealEd module
			//We are in engine module so there is no way to recover this data.
			//Anyway because the asset was not re-import yet the build settings will not be shown in the UI and the asset will not be build
			//With the new build until it get re-import (geo and skinning)
			//So we will leave the default value for the rest of the new build settings
		}
	}
	
	// Automatically detect assets saved before CL 16135278 which changed F16 to RTNE
	//	set them to bUseBackwardsCompatibleF16TruncUVs
	if (Ar.IsLoading() && Ar.CustomVer(FUE5MainStreamObjectVersion::GUID) < FUE5MainStreamObjectVersion::DirLightsAreAtmosphereLightsByDefault)
	{
		for (int32 LodIndex = 0, LODCount = GetLODNum(); LodIndex < LODCount; LodIndex++)
		{
			FSkeletalMeshLODInfo& ThisLODInfo = *GetLODInfo(LodIndex);

			ThisLODInfo.BuildSettings.bUseBackwardsCompatibleF16TruncUVs = true;
		}
	}

#if WITH_EDITOR
	// Preload MeshClothingAssets because we call ConditionalPostLoad on them in our PostLoad. The PostLoad of these assets requires the data to actually have been loaded already
	if (Ar.IsLoading() && !Ar.IsTransacting())
	{
		for (UClothingAssetBase* MeshClothingAsset : EngineData.GetMeshClothingAssets())
		{
			if (MeshClothingAsset)
			{
				Ar.Preload(MeshClothingAsset);
			}
		}

		for (UMorphTarget* LegacyMorphTarget : EngineData.MorphTargets_DEPRECATED)
		{
			if (LegacyMorphTarget)
			{
				Ar.Preload(LegacyMorphTarget);
			}
		}
	}
#endif //WITH_EDITOR

	if (Ar.IsLoading())
	{
		UpdateSkeletalMaterialsInfoCache(GetMaterials());
	}
}

#if WITH_EDITORONLY_DATA
void USkeletalMesh::DeclareCustomVersions(FArchive& Ar, const UClass* SpecificSubclass)
{
	Super::DeclareCustomVersions(Ar, SpecificSubclass);
	FSkeletalMaterial::DeclareCustomVersions(Ar);
	FSkeletalMeshLODModel::DeclareCustomVersions(Ar);
}
#endif

void USkeletalMesh::GetPreloadDependencies(TArray<UObject*>& OutDeps)
{
	Super::GetPreloadDependencies(OutDeps);
	OutDeps.Add(GetPartial<FSkeletalMeshEngineData>().GetSkeleton());
}

void USkeletalMesh::FlushRenderState()
{
	//TComponentReregisterContext<USkeletalMeshComponent> ReregisterContext;

	// Release the mesh's render resources.
	ReleaseResources();

	// Flush the resource release commands to the rendering thread to ensure that the edit change doesn't occur while a resource is still
	// allocated, and potentially accessing the mesh data.
	ReleaseResourcesFence.Wait();
}

#if WITH_EDITOR

void USkeletalMesh::PrepareForAsyncCompilation()
{
	// Make sure the target platform is properly initialized before accessing it from multiple threads
	ITargetPlatformManagerModule& TargetPlatformManager = GetTargetPlatformManagerRef();
	ITargetPlatform* RunningPlatform = TargetPlatformManager.GetRunningTargetPlatform();
	check(RunningPlatform);

	// Ensure those modules are loaded on the main thread - we'll need them in async tasks
	FModuleManager::Get().LoadModuleChecked<IMeshUtilities>(TEXT("MeshUtilities"));
	FModuleManager::Get().LoadModuleChecked<IMeshReductionManagerModule>(TEXT("MeshReductionInterface"));
	IEditorMeshBuilderProvider* MeshBuilderProvider = GetEditorMeshBuilderProvider();
	MeshBuilderProvider->LoadForPlatform(nullptr);
	for (const ITargetPlatform* TargetPlatform : TargetPlatformManager.GetActiveTargetPlatforms())
	{
		MeshBuilderProvider->LoadForPlatform(TargetPlatform);
	}

	// Release any property that are not touched by async build/postload here

	// The properties are still protected so if an async step tries to 
	// use them without protection, it will assert and will mean we have
	// to either avoid touching them asynchronously or we need to remove
	// the release property here at the cost of maybe causing more stalls
	// from the game thread.

	// Not touched during async build and can cause stalls when the content browser refresh its tiles.
	ReleaseAsyncProperty((uint64)ESkeletalMeshAsyncProperties::ThumbnailInfo);
}

void USkeletalMesh::Build()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(USkeletalMesh::Build);

	// Tell the compiler to finish compiling us if we have a pending
	// compilation ongoing plus any dependency (i.e. UGroomBindings).
	FAssetCompilingManager::Get().FinishCompilationForObjects({this});

	FSkinnedAssetAsyncBuildScope AsyncBuildScope(this);

	FSkinnedAssetBuildContext Context;
	BeginBuildInternal(Context);
	
	if (FSkinnedAssetCompilingManager::Get().IsAsyncCompilationAllowed(this))
	{
		PrepareForAsyncCompilation();

		FQueuedThreadPool* SkeletalMeshThreadPool = FSkinnedAssetCompilingManager::Get().GetThreadPool();
		EQueuedWorkPriority BasePriority = FSkinnedAssetCompilingManager::Get().GetBasePriority(this);
		check(AsyncTask == nullptr);
		const int64 RequiredMemory = GetRequiredMemoryForCompile();
		AsyncTask = MakeUnique<FSkinnedAssetAsyncBuildTask>(this, MoveTemp(Context));
		if (!HasAnyDependenciesCompiling())
		{
			AsyncTask->StartBackgroundTask(SkeletalMeshThreadPool, BasePriority, EQueuedWorkFlags::DoNotRunInsideBusyWait, RequiredMemory, TEXT("SkeletalMesh"));
		}

		if (HasCompileDependencies())
		{
			FSkinnedAssetCompilingManager::Get().AddSkinnedAssetsWithDependencies({ this });
		}
		else
		{
			FSkinnedAssetCompilingManager::Get().AddSkinnedAssets({ this });
		}
	}
	else
	{
		ExecuteBuildInternal(Context);
		FinishBuildInternal(Context);
	}
}

void USkeletalMesh::BeginBuildInternal(FSkinnedAssetBuildContext& Context)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(USkeletalMesh::BeginBuildInternal);

	// Unregister all instances of this component
	Context.RecreateRenderStateContext = MakeUnique<FSkinnedMeshComponentRecreateRenderStateContext>(this, false);

	// Release the skeletal mesh's resources.
	ReleaseResources();

	if (!HasCachedNaniteAssemblyReferences())
	{
		RecacheNaniteAssemblyReferences(false);
	}

	CacheClothDependencies();

	// Make sure the InlineReductionCacheDatas structure has enough room for all available LODs. Since the reduction can happen on multiple threads
	// this has to happen before we trigger the mesh build.
	GetImportedModel()->InlineReductionCacheDatas.SetNum(GetNumSourceModels());
	
	// Flush the resource release commands to the rendering thread to ensure that the build doesn't occur while a resource is still
	// allocated, and potentially accessing the USkeletalMesh.
	ReleaseResourcesFence.Wait();

	// Lock all properties that should not be modified/accessed during async post-load
	AcquireAsyncProperty();
}

void USkeletalMesh::ExecuteBuildInternal(FSkinnedAssetBuildContext& Context)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(USkeletalMesh::ExecuteBuildInternal);

	// This scope allows us to use any locked properties without causing stalls
	FSkinnedAssetAsyncBuildScope AsyncBuildScope(this);

	// rebuild render data from imported model
	CacheDerivedData(&Context);

	GetSamplingInfoInternal().BuildRegions(this);
	GetSamplingInfoInternal().BuildWholeMesh(this);

	UpdateUVChannelData(true);
	GetPartial<FSkeletalMeshBuildData>().UpdateGenerateUpToData();
}

void USkeletalMesh::ApplyFinishBuildInternalData(FSkinnedAssetCompilationContext* ContextPtr)
{
	//We cannot execute this code outside of the game thread
	checkf(IsInGameThread(), TEXT("Cannot execute function USkeletalMesh::ApplyFinishBuildInternalData asynchronously. Asset: %s"), *this->GetFullName());
	check(ContextPtr);

	//Apply the morphtargets change if any
	if (ContextPtr->FinishBuildMorphTargetData.IsValid())
	{
		// Morph target is only supported on USkeletalMesh
		ContextPtr->FinishBuildMorphTargetData->ApplyEditorData(this, ContextPtr->bIsSerializeSaving);
	}
}

void USkeletalMesh::FinishBuildInternal(FSkinnedAssetBuildContext& Context)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(USkeletalMesh::FinishBuildInternal);

	ReleaseAsyncProperty();

	ApplyFinishBuildInternalData(&Context);
	
	// Note: meshes can be built during automated importing.  We should not create resources in that case
	// as they will never be released when this object is deleted
	if (FApp::CanEverRender())
	{
		// Reinitialize the skeletal mesh's resources.
		InitResources();
	}

	// Listeners are not build inputs of the package in scope.
	UE_COOK_DISABLE_PACKAGE_ACCESS_TRACKING_SCOPED();
	PostMeshCached.Broadcast(this);
}

FEvent* USkeletalMesh::LockPropertiesUntil()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(USkeletalMesh::Import);
	
	check(IsInGameThread());
	
	FEvent* Event = FPlatformProcess::GetSynchEventFromPool();
	check(Event);

	// Tell the compiler to finish compiling us if we have a pending
	// compilation ongoing plus any dependency (i.e. UGroomBindings).
	FAssetCompilingManager::Get().FinishCompilationForObjects({ this });

	CacheClothDependencies();

	//Use the async task compile to lock the properties
	FSkinnedAsyncTaskContext Context(Event);
	BeginAsyncTaskInternal(Context);
	PrepareForAsyncCompilation();
	FQueuedThreadPool* SkeletalMeshThreadPool = FSkinnedAssetCompilingManager::Get().GetThreadPool();
	EQueuedWorkPriority BasePriority = FSkinnedAssetCompilingManager::Get().GetBasePriority(this);
	check(AsyncTask == nullptr);

	const int64 RequiredMemory = GetRequiredMemoryForCompile();

	AsyncTask = MakeUnique<FSkinnedAssetAsyncBuildTask>(this, MoveTemp(Context));
	if (!HasAnyDependenciesCompiling())
	{
		AsyncTask->StartBackgroundTask(SkeletalMeshThreadPool, BasePriority, EQueuedWorkFlags::DoNotRunInsideBusyWait, RequiredMemory, TEXT("SkeletalMeshAsset"));
	}

	if (HasCompileDependencies())
	{
		FSkinnedAssetCompilingManager::Get().AddSkinnedAssetsWithDependencies({ this });
	}
	else
	{
		FSkinnedAssetCompilingManager::Get().AddSkinnedAssets({ this });
	}
	return Event;
}

void USkeletalMesh::BeginAsyncTaskInternal(FSkinnedAsyncTaskContext& Context)
{
	check(IsInGameThread());

	AcquireAsyncProperty();
	//Allow thumbnail data so content browser get refresh properly
	ReleaseAsyncProperty((uint64)ESkeletalMeshAsyncProperties::ThumbnailInfo);
}

void USkeletalMesh::ExecuteAsyncTaskInternal(FSkinnedAsyncTaskContext& Context)
{
	if (ensure(Context.Event))
	{
		Context.Event->Wait();
		FPlatformProcess::ReturnSynchEventToPool(Context.Event);
	}
}

void USkeletalMesh::FinishAsyncTaskInternal(FSkinnedAsyncTaskContext& Context)
{
	check(IsInGameThread());
	ReleaseAsyncProperty();
}

#endif // #if WITH_EDITOR

void USkeletalMesh::PreSave(FObjectPreSaveContext ObjectSaveContext)
{
	// check the parent index of the root bone is invalid
	check((GetRefSkeleton().GetNum() == 0) || (GetRefSkeleton().GetRefBoneInfo()[0].ParentIndex == INDEX_NONE));

	Super::PreSave(ObjectSaveContext);
}

// Pre-calculate refpose-to-local transforms
void USkeletalMesh::CalculateInvRefMatrices()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(USkeletalMesh::CalculateInvRefMatrices);

	// Get the arrays once. Each accessor call can wait on an async build, so do not call them per bone.
	const FReferenceSkeleton& LocalRefSkeleton = GetRefSkeleton();
	const int32 NumRealBones = LocalRefSkeleton.GetRawBoneNum();
	const TArray<FTransform>& RawRefBonePose = LocalRefSkeleton.GetRawRefBonePose();

	TArray<FMatrix44f>& RefBasesInvMatrices = GetRefBasesInvMatrix();
	TArray<FMatrix>& ComposedRefPoseMatrices = GetCachedComposedRefPoseMatrices();

	if(RefBasesInvMatrices.Num() != NumRealBones)
	{
		RefBasesInvMatrices.Empty(NumRealBones);
		RefBasesInvMatrices.AddUninitialized(NumRealBones);

		// Reset cached mesh-space ref pose
		ComposedRefPoseMatrices.Empty(NumRealBones);
		ComposedRefPoseMatrices.AddUninitialized(NumRealBones);

		// Precompute the Mesh.RefBasesInverse.
		for( int32 b=0; b<NumRealBones; b++)
		{
			// Render the default pose. This matches GetRefPoseMatrix.
			FTransform BoneTransform = RawRefBonePose[b];
			BoneTransform.NormalizeRotation();
			ComposedRefPoseMatrices[b] = BoneTransform.ToMatrixWithScale();

			// Construct mesh-space skeletal hierarchy.
			if( b>0 )
			{
				const int32 Parent = LocalRefSkeleton.GetRawParentIndex(b);
				ComposedRefPoseMatrices[b] = ComposedRefPoseMatrices[b] * ComposedRefPoseMatrices[Parent];
			}

			FVector XAxis, YAxis, ZAxis;

			ComposedRefPoseMatrices[b].GetScaledAxes(XAxis, YAxis, ZAxis);
			if(	XAxis.IsNearlyZero(UE_SMALL_NUMBER) &&
				YAxis.IsNearlyZero(UE_SMALL_NUMBER) &&
				ZAxis.IsNearlyZero(UE_SMALL_NUMBER))
			{
				// this is not allowed, warn them 
				UE_LOGF(LogSkeletalMesh, Warning, "Reference Pose for asset %ls for joint (%ls) includes NIL matrix. Zero scale isn't allowed on ref pose. ", *GetPathName(), *LocalRefSkeleton.GetBoneName(b).ToString());
			}

			// Precompute inverse so we can use from-refpose-skin vertices.
			RefBasesInvMatrices[b] = FMatrix44f(ComposedRefPoseMatrices[b].Inverse());
		}
	}
}

#if WITH_EDITOR

void USkeletalMesh::CalculateRequiredBones(FSkeletalMeshLODModel& LODModel, const struct FReferenceSkeleton& InRefSkeleton, const TMap<FBoneIndexType, FBoneIndexType> * BonesToRemove)
{
	// RequiredBones for base model includes all raw bones.
	int32 RequiredBoneCount = InRefSkeleton.GetRawBoneNum();
	LODModel.RequiredBones.Empty(RequiredBoneCount);
	for(int32 i=0; i<RequiredBoneCount; i++)
	{
		// Make sure it's not in BonesToRemove
		// @Todo change this to one TArray
		if (!BonesToRemove || BonesToRemove->Find(i) == nullptr)
		{
			LODModel.RequiredBones.Add(i);
		}
	}

	LODModel.RequiredBones.Shrink();	
}

#endif

///////////////////////////////////////////////////////////////////////
//// Source Model API

int32 USkeletalMesh::GetNumSourceModels() const
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SourceModels);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return SourceModels.Num();
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

bool USkeletalMesh::IsSourceModelValid(const int32 InLODIndex) const
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SourceModels);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return SourceModels.IsValidIndex(InLODIndex);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}


FSkeletalMeshSourceModel& USkeletalMesh::AddSourceModel(const bool bAutoGenerated)
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SourceModels|ESkeletalMeshAsyncProperties::ImportedModel);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS

	const int32 LODIndex = SourceModels.Num(); 
	FSkeletalMeshSourceModel& Model = SourceModels.AddDefaulted_GetRef();
	Model.Initialize(this);

	const USkeletalMeshLODSettings* DefaultSetting = GetDefaultLODSetting();

	// Set the LOD settings from the default LOD settings and populate with that.
	DefaultSetting->SetLODSettingsToMesh(this, LODIndex);
	
	// If the new LOD is requested to be auto-generated, then set the reduction settings to use the same settings
	// but decimate 2x as much.
	if (LODIndex > 0 && bAutoGenerated)
	{
		CopyAutogeneratedLODInfoFromPreviousLOD(LODIndex);
	}
	
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

	return Model;
}


void USkeletalMesh::SetNumSourceModels(const int32 InNumSourceModels)
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SourceModels|ESkeletalMeshAsyncProperties::ImportedModel);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	const int32 OldNumSourceModels = SourceModels.Num();

#if WITH_EDITOR
	// If we're lowering the LOD count, clear out any mesh data stored immediately rather
	// than wait for GC to do the work.
	if (OldNumSourceModels > InNumSourceModels)
	{
		for (int32 Index = InNumSourceModels; Index < OldNumSourceModels; Index++)
		{
			FSkeletalMeshSourceModel& SourceModel = SourceModels[Index];
			SourceModel.ClearAllMeshData();

			if (ImportedModel->InlineReductionCacheDatas.IsValidIndex(Index))
			{
				ImportedModel->InlineReductionCacheDatas.RemoveAt(Index);
			}
		}
	}
#endif
	
	SourceModels.SetNum(InNumSourceModels);

	for (int32 Index = OldNumSourceModels; Index < InNumSourceModels; Index++)
	{
		SourceModels[Index].Initialize(this);
	}
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}


void USkeletalMesh::RemoveSourceModel(const int32 InLODIndex)
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SourceModels|ESkeletalMeshAsyncProperties::ImportedModel);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	if (ensure(SourceModels.IsValidIndex(InLODIndex)))
	{
#if WITH_EDITOR
		FSkeletalMeshSourceModel& SourceModel = SourceModels[InLODIndex];
		
		SourceModel.ClearAllMeshData();
		if (ImportedModel->InlineReductionCacheDatas.IsValidIndex(InLODIndex))
		{
			ImportedModel->InlineReductionCacheDatas.RemoveAt(InLODIndex);
		}
#endif
		SourceModels.RemoveAt(InLODIndex);
	}
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}


TConstArrayView<FSkeletalMeshSourceModel> USkeletalMesh::GetAllSourceModels() const
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SourceModels);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return SourceModels;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

TArrayView<FSkeletalMeshSourceModel> USkeletalMesh::GetAllSourceModels()
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SourceModels);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return SourceModels;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

const FSkeletalMeshSourceModel& USkeletalMesh::GetSourceModel(const int32 InLODIndex) const
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SourceModels);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	check(SourceModels.IsValidIndex(InLODIndex));
	return SourceModels[InLODIndex];
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

FSkeletalMeshSourceModel& USkeletalMesh::GetSourceModel(const int32 InLODIndex)
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SourceModels);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	check(SourceModels.IsValidIndex(InLODIndex));
	return SourceModels[InLODIndex];
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}


///////////////////////////////////////////////////////////////////////
//// Mesh Description API

#if WITH_EDITOR

FMeshDescription* USkeletalMesh::GetMeshDescription(const int32 InLODIndex) const
{
	if (!ensure(IsValidLODIndex(InLODIndex)))
	{
		return nullptr;
	}

	return GetSourceModel(InLODIndex).GetMeshDescription();
}


bool USkeletalMesh::CloneMeshDescription(const int32 InLODIndex, FMeshDescription& OutMeshDescription) const
{
	if (!ensure(IsValidLODIndex(InLODIndex)))
	{
		return false;
	}

	return GetSourceModel(InLODIndex).CloneMeshDescription(OutMeshDescription);
}


bool USkeletalMesh::HasMeshDescription(const int32 InLODIndex) const
{
	if (!ensure(IsValidLODIndex(InLODIndex)))
	{
		return false;
	}

	return GetSourceModel(InLODIndex).HasMeshDescription();
}


FMeshDescription* USkeletalMesh::CreateMeshDescription(const int32 InLODIndex)
{
	if (!ensure(IsValidLODIndex(InLODIndex)))
	{
		return nullptr;
	}

	return GetSourceModel(InLODIndex).CreateMeshDescription();
}


FMeshDescription* USkeletalMesh::CreateMeshDescription(const int32 InLODIndex, FMeshDescription&& InMeshDescription)
{
	FMeshDescription* MeshDescription = CreateMeshDescription(InLODIndex);
	if (MeshDescription)
	{
		*MeshDescription = MoveTemp(InMeshDescription);
	}

	return MeshDescription;
}


bool USkeletalMesh::CommitMeshDescription(
	const int32 InLODIndex,
	const FCommitMeshDescriptionParams& InParams
	)
{
	if (!ensure(IsValidLODIndex(InLODIndex)))
	{
		return false;
	}

	FSkeletalMeshSourceModel& SourceModel = GetSourceModel(InLODIndex);
	if (!ensure(SourceModel.IsInitialized()))
	{
		return false;
	}

	const bool bUseHashAsGuid = !InParams.bForceUpdate;
	SourceModel.CommitMeshDescription(bUseHashAsGuid);

	if (InLODIndex == 0)
	{
		SetImportedBounds(SourceModel.GetBoundsFast());
	}
	
	if (SourceModel.HasMeshDescription())
	{
		if (InParams.bUpdateMorphTargets)
		{
			static FCriticalSection MorphTargetUpdateMutex;

			// Since MorphTargetNames/MorphTargetIndexMap are USkeletalMesh members, guard concurrent multi-LOD commits.
			FScopeLock ScopeLock(&MorphTargetUpdateMutex);

			TSet<FName> ValidMorphTargetNames;
			for (const FSkeletalMeshSourceModel& OtherSourceModel : GetAllSourceModels())
			{
				ValidMorphTargetNames.Append(OtherSourceModel.GetMorphTargetNames());
			}
			if (const FSkeletalMeshModel* ExistingModel = GetImportedModel())
			{
				for (int32 ExistingLODIndex = 0; ExistingLODIndex < ExistingModel->LODModels.Num(); ++ExistingLODIndex)
				{
					if (!HasMeshDescription(ExistingLODIndex))
					{
						for (const TPair<FName, FMorphTargetLODModel>& Pair : ExistingModel->LODModels[ExistingLODIndex].MorphTargets)
						{
							if (Pair.Key != NAME_None)
							{
								ValidMorphTargetNames.Add(Pair.Key);
							}
						}
					}
				}
			}

			WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MorphTargetNames);
			bool bMorphTargetsChanged = false;
			if (MorphTargetNames.RemoveAll([&ValidMorphTargetNames](FName InName)
				{
					return !ValidMorphTargetNames.Contains(InName);
				}) != 0)
			{
				bMorphTargetsChanged = true;
			}

			TSet<FName> ExistingMorphTargetNames(MorphTargetNames);
			for (const FName MorphTargetName : ValidMorphTargetNames)
			{
				if (!ExistingMorphTargetNames.Contains(MorphTargetName))
				{
					MorphTargetNames.Add(MorphTargetName);
					ExistingMorphTargetNames.Add(MorphTargetName);
					bMorphTargetsChanged = true;
				}
			}

			if (FSkeletalMeshModel* SkelMeshModel = GetImportedModel())
			{
				for (int32 LODIndex = 0; LODIndex < SkelMeshModel->LODModels.Num(); ++LODIndex)
				{
					TMap<FName, FMorphTargetLODModel>& LodMorphs = SkelMeshModel->LODModels[LODIndex].MorphTargets;
					for (TMap<FName, FMorphTargetLODModel>::TIterator It = LodMorphs.CreateIterator(); It; ++It)
					{
						if (!ValidMorphTargetNames.Contains(It.Key()))
						{
							It.RemoveCurrent();
							bMorphTargetsChanged = true;
						}
					}
				}
			}

			if (bMorphTargetsChanged)
			{
				RebuildMorphTargetIndexMap();

				if (IsInGameThread())
				{
					const FSkinnedMeshComponentRecreateRenderStateContext RecreateContext(this);
					RefreshComponentMorphTargets();
				}
			}
		}
	
		if (InParams.bUpdateSkinWeightProfiles)
		{
			static FCriticalSection ProfileUpdateMutex;

			// Since SkinWeightProfiles is a USkeletalMesh member, we want to avoid multiple
			// threads all mutating it at the same time, in case we have a geometry processor
			// that is committing multiple meshes across differing LODs simultaneously.
			FScopeLock ScopeLock(&ProfileUpdateMutex);
			
			TArray<FSkinWeightProfileInfo>& ExistingProfiles = GetSkinWeightProfiles();
			TSet<FName> ExistingProfileNames;

			for (const FSkinWeightProfileInfo& ProfileInfo: ExistingProfiles)
			{
				ExistingProfileNames.Add(ProfileInfo.Name);
			}

			// Get all profiles from the models on all LODs, since we may have some that aren't
			// defined on the skeletal mesh's list of profiles.
			TSet<FName> ValidProfileNames;
			for (const FSkeletalMeshSourceModel& OtherSourceModel: GetAllSourceModels())
			{
				ValidProfileNames.Append(OtherSourceModel.GetSkinWeightProfileNames());
			}
			for (const FName& ProfileName: ValidProfileNames)
			{
				if (!ExistingProfileNames.Contains(ProfileName))
				{
					FSkinWeightProfileInfo& NewProfile = ExistingProfiles.AddDefaulted_GetRef();
					NewProfile.Name = ProfileName;
				}
			}

			// Remove all profiles listed on the skeletal mesh that no longer have a correspondence 
			// on the source models. 
			ExistingProfiles.RemoveAll([&ValidProfileNames](const FSkinWeightProfileInfo& InProfileInfo)
			{
				return !ValidProfileNames.Contains(InProfileInfo.Name);
			});
		}
		
		if (InParams.bUpdateVertexAttributes)
		{
			TSet<FName> MeshVertexAttributes;
			
			// NOTE: We're currently limited to just single-channel attributes for rendering.
			SourceModel.GetMeshDescription()->VertexAttributes().ForEachByType<float>([&MeshVertexAttributes](const FName InAttributeName, TVertexAttributesConstRef<float> InAttributeRef)
			{
				if (!FSkeletalMeshAttributes::IsReservedAttributeName(InAttributeName))
				{
					MeshVertexAttributes.Add(InAttributeName);
				}
			});

			bool bVertexAttributesChanged = false;
			TArray<FSkeletalMeshVertexAttributeInfo>& ExistingVertexAttributes = GetLODInfo(InLODIndex)->VertexAttributes;
			TSet<FName> ExistingVertexAttributeNames;
			for (const FSkeletalMeshVertexAttributeInfo& AttributeInfo: ExistingVertexAttributes)
			{
				ExistingVertexAttributeNames.Add(AttributeInfo.Name);
			}
			
			for (FName AttributeName: MeshVertexAttributes)
			{
				if (!ExistingVertexAttributeNames.Contains(AttributeName))
				{
					FSkeletalMeshVertexAttributeInfo& NewAttribute = ExistingVertexAttributes.AddDefaulted_GetRef();
					NewAttribute.Name = AttributeName;

					bVertexAttributesChanged = true;
				}
			}

			// Remove all attributes from the LOD that no longer exist on the mesh.
			if (ExistingVertexAttributes.RemoveAll([&MeshVertexAttributes](const FSkeletalMeshVertexAttributeInfo& InInfo)
				{
					return !MeshVertexAttributes.Contains(InInfo.Name);
				}))
			{
				bVertexAttributesChanged = true;
			}

			if (bVertexAttributesChanged)
			{
#if WITH_EDITOR
				// Notify UI and other systems of the change
				ExecuteOnGameThread(UE_SOURCE_LOCATION,
					[WeakSkelMesh = TWeakObjectPtr<USkeletalMesh>(this)]()
					{
						if (USkeletalMesh* SkeletalMesh = WeakSkelMesh.Get())
						{
							SkeletalMesh->GetOnVertexAttributesArrayChanged().Broadcast();
						}
					});	
#endif			
			}
			
			if (InParams.bUpdateVertexColors)
			{
				FGuid SourceVertexColorGuid{};	// Zero-initialized
				bool bSourceHasVertexColors = false;
				for (const FSkeletalMeshSourceModel& OtherSourceModel: GetAllSourceModels())
				{
					TOptional<FGuid> SourceModelVertexColorGuid = OtherSourceModel.GetVertexColorGuid();
					if (SourceModelVertexColorGuid.IsSet())
					{
						bSourceHasVertexColors = true;
						SourceVertexColorGuid = FGuid::Combine(SourceVertexColorGuid, *SourceModelVertexColorGuid);
					}
				}
				
				SetHasVertexColors(bSourceHasVertexColors);
				if (bSourceHasVertexColors)
				{
					SetVertexColorGuid(SourceVertexColorGuid);
				}
			}
		}
	}

	const FMeshDescriptionBulkData* BulkData = SourceModel.GetMeshDescriptionBulkData();
	if (BulkData && ensure(GetImportedModel()->LODModels.IsValidIndex(InLODIndex)))
	{
		FSkeletalMeshLODModel& LODModel = GetImportedModel()->LODModels[InLODIndex];

		LODModel.RawSkeletalMeshBulkDataID = BulkData->GetUnversionedIdString();
		LODModel.bIsBuildDataAvailable = !BulkData->IsEmpty();
		LODModel.bIsRawSkeletalMeshBulkDataEmpty = BulkData->IsEmpty();
	}

	if (InParams.bUpdateBuildVersion || InParams.bForceUpdate)
	{
		// Set the render mesh build version to the latest to ensure we regenerate with all appropriate 
		// render mesh fixes, in case the mesh didn't change. If bForceUpdate is true, then we force a
		// GUID change regardless, which will amount to the same.
		BuildVersion = ESkeletalMeshBuildVersion::Latest;
	}

	if (IsInGameThread() && InParams.bMarkPackageDirty)
	{
		(void)MarkPackageDirty();
	}
	
	return true;
}


bool USkeletalMesh::ModifyMeshDescription(const int32 InLODIndex, const bool bInAlwaysMarkPackageDirty)
{
	if (!ensure(IsValidLODIndex(InLODIndex)))
	{
		return false;
	}

	return GetSourceModel(InLODIndex).MeshDescriptionBulkData->Modify(bInAlwaysMarkPackageDirty);
}


void USkeletalMesh::ClearMeshDescription(const int32 InLODIndex)
{
	if (!ensure(IsValidLODIndex(InLODIndex)))
	{
		return;
	}

	return GetSourceModel(InLODIndex).ClearMeshDescription();
}


void USkeletalMesh::ClearAllMeshDescriptions()
{
	for (int32 LODIndex = 0, LODCount = GetLODNum(); LODIndex < LODCount; LODIndex++)
	{
		ClearMeshDescription(LODIndex);
	}
}


void USkeletalMesh::ClearMeshDescriptionAndBulkData(const int32 InLODIndex)
{
	if (!ensure(IsValidLODIndex(InLODIndex)))
	{
		return;
	}

	return GetSourceModel(InLODIndex).ClearAllMeshData();
}

void USkeletalMesh::Clear()
{
	if (GetNumMorphTargets() > 0)
	{
		UnregisterAllMorphTarget();
	}

#if WITH_EDITORONLY_DATA
	if (FSkeletalMeshModel* ImportedResource = GetImportedModel())
	{
		ImportedResource->EmptyOriginalReductionSourceMeshData();
		ImportedResource->LODModels.Empty();
		ImportedResource->InlineReductionCacheDatas.Empty();
	}
#endif

	SetNumSourceModels(0);
	GetMaterials().Empty();
	GetRefSkeleton().Empty();
	FSkeletalMeshEngineData& EngineData = GetPartial<FSkeletalMeshEngineData>();
	EngineData.SetSkeleton(nullptr);
	EngineData.SetPhysicsAsset(nullptr);
	GetRefBasesInvMatrix().Empty();
	GetCachedComposedRefPoseMatrices().Empty();
	EngineData.GetMeshOnlySocketList().Empty();
	EngineData.GetNodeMappingData().Empty();
	EngineData.GetMeshClothingAssets().Empty();
	SetHasActiveClothingAssets(false);
	GetSkinWeightProfiles().Empty();

	ReleaseResources();
#if WITH_EDITOR
	InvalidateDeriveDataCacheGUID();
#else
	EngineData.RebuildSocketMap();
#endif
}


void USkeletalMesh::LoadLODImportedData(const int32 LODIndex, FSkeletalMeshImportData& OutMesh) const
{
	if (!ensure(IsValidLODIndex(LODIndex)))
	{
		return;
	}

	if (const FMeshDescription* MeshDescription = GetMeshDescription(LODIndex))
	{
		if (!MeshDescription->IsEmpty())
		{
			OutMesh = FSkeletalMeshImportData::CreateFromMeshDescription(*MeshDescription);
		}
	}
}

void USkeletalMesh::SaveLODImportedData(const int32 LODIndex, const FSkeletalMeshImportData& InMesh)
{
	if (!ensure(IsValidLODIndex(LODIndex)))
	{
		return;
	}
	
	FMeshDescription MeshDescription;

	if (InMesh.GetMeshDescription(nullptr, {}, &GetLODInfo(LODIndex)->BuildSettings, MeshDescription))
	{
		CreateMeshDescription(LODIndex, MoveTemp(MeshDescription));
		CommitMeshDescription(LODIndex);
	}
}


void USkeletalMesh::CreateUserSectionsDataForLegacyAssets()
{
	//Fill up the Section ChunkedParentSectionIndex and OriginalDataSectionIndex
	//We also want to create the UserSectionsData structure so the user can change the section data
	for (int32 LodIndex = 0, LODCount = GetLODNum(); LodIndex < LODCount; LodIndex++)
	{
		FSkeletalMeshLODInfo& ThisLODInfo = *GetLODInfo(LodIndex);
		FSkeletalMeshLODModel& ThisLODModel = GetImportedModel()->LODModels[LodIndex];

		//Reset the reduction setting to a non active state if the asset has active reduction but have no RawSkeletalMeshBulkData (we cannot reduce it)
		const bool bIsLODReductionActive = IsReductionActive(LodIndex);


		bool bMustUseReductionSourceData = bIsLODReductionActive
			&& ThisLODInfo.bHasBeenSimplified
			&& GetImportedModel()->OriginalReductionSourceMeshData_DEPRECATED.IsValidIndex(LodIndex)
			&& !(GetImportedModel()->OriginalReductionSourceMeshData_DEPRECATED[LodIndex]->IsEmpty());

		if (bIsLODReductionActive && !ThisLODInfo.bHasBeenSimplified && !HasMeshDescription(LodIndex))
		{
			if (LodIndex > ThisLODInfo.ReductionSettings.BaseLOD)
			{
				ThisLODInfo.bHasBeenSimplified = true;
			}
			else if (LodIndex == ThisLODInfo.ReductionSettings.BaseLOD)
			{
				if (ThisLODInfo.ReductionSettings.TerminationCriterion == SMTC_AbsNumOfTriangles
					|| ThisLODInfo.ReductionSettings.TerminationCriterion == SMTC_AbsNumOfVerts
					|| ThisLODInfo.ReductionSettings.TerminationCriterion == SMTC_AbsTriangleOrVert)
				{
					//MaxNum.... cannot be inactive, switch to NumOfTriangle
					ThisLODInfo.ReductionSettings.TerminationCriterion = SMTC_NumOfTriangles;
				}

				//Now that we use triangle or vert num, set an inactive value
				if (ThisLODInfo.ReductionSettings.TerminationCriterion == SMTC_NumOfTriangles
					|| ThisLODInfo.ReductionSettings.TerminationCriterion == SMTC_TriangleOrVert)
				{
					ThisLODInfo.ReductionSettings.NumOfTrianglesPercentage = 1.0f;
				}
				if (ThisLODInfo.ReductionSettings.TerminationCriterion == SMTC_NumOfVerts
					|| ThisLODInfo.ReductionSettings.TerminationCriterion == SMTC_TriangleOrVert)
				{
					ThisLODInfo.ReductionSettings.NumOfVertPercentage = 1.0f;
				}
			}
			bMustUseReductionSourceData = false;
		}

		ThisLODModel.UpdateChunkedSectionInfo(GetName());

		if (bMustUseReductionSourceData)
		{
			//We must load the reduction source model, since reduction can remove section
			FSkeletalMeshLODModel ReductionSrcLODModel;
			TMap<FString, TArray<FMorphTargetDelta>> TmpMorphTargetData;
			GetImportedModel()->OriginalReductionSourceMeshData_DEPRECATED[LodIndex]->LoadReductionData(ReductionSrcLODModel, TmpMorphTargetData, this, GetHasVertexColors());
			
			//Fill the user data with the original value
			TMap<int32, FSkelMeshSourceSectionUserData> BackupUserSectionsData = ThisLODModel.UserSectionsData;
			ThisLODModel.UserSectionsData.Empty();

			ThisLODModel.UserSectionsData = ReductionSrcLODModel.UserSectionsData;

			//Now restore the reduce section user change and adjust the originalDataSectionIndex to point on the correct UserSectionData
			TBitArray<> SourceSectionMatched;
			SourceSectionMatched.Init(false, ReductionSrcLODModel.Sections.Num());
			for (int32 SectionIndex = 0; SectionIndex < ThisLODModel.Sections.Num(); ++SectionIndex)
			{
				FSkelMeshSection& Section = ThisLODModel.Sections[SectionIndex];
				FSkelMeshSourceSectionUserData& BackupUserData = FSkelMeshSourceSectionUserData::GetSourceSectionUserData(BackupUserSectionsData, Section);
				for (int32 SourceSectionIndex = 0; SourceSectionIndex < ReductionSrcLODModel.Sections.Num(); ++SourceSectionIndex)
				{
					if (SourceSectionMatched[SourceSectionIndex])
					{
						continue;
					}
					FSkelMeshSection& SourceSection = ReductionSrcLODModel.Sections[SourceSectionIndex];
					FSkelMeshSourceSectionUserData& UserData = FSkelMeshSourceSectionUserData::GetSourceSectionUserData(ThisLODModel.UserSectionsData, SourceSection);
					if (Section.MaterialIndex == SourceSection.MaterialIndex)
					{
						Section.OriginalDataSectionIndex = SourceSection.OriginalDataSectionIndex;
						UserData = BackupUserData;
						SourceSectionMatched[SourceSectionIndex] = true;
						break;
					}
				}
			}
			ThisLODModel.SyncronizeUserSectionsDataArray();
		}
	}
}

void USkeletalMesh::PostLoadValidateUserSectionData()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(USkeletalMesh::PostLoadValidateUserSectionData);

	for (int32 LodIndex = 0; LodIndex < GetLODNum(); LodIndex++)
	{
		const FSkeletalMeshLODInfo* LODInfoPtr = GetLODInfo(LodIndex);
		if (!LODInfoPtr || !LODInfoPtr->bHasBeenSimplified)
		{
			//We validate only generated LOD from a base LOD
			continue;
		}

		const int32 ReductionBaseLOD = LODInfoPtr->ReductionSettings.BaseLOD;
		if (!GetImportedModel()->LODModels.IsValidIndex(ReductionBaseLOD))
		{
			//The base LOD should always be valid for generated LOD
			UE_ASSET_LOG(LogSkeletalMesh, Display, this, TEXT("This asset generated lod %d, is base on an invalid LOD index %d."), LodIndex, ReductionBaseLOD);
			continue;
		}
		FSkeletalMeshLODModel& BaseReductionLODModel = GetImportedModel()->LODModels[ReductionBaseLOD];
		FSkeletalMeshLODModel& ThisLODModel = GetImportedModel()->LODModels[LodIndex];
		const int32 SectionNum = ThisLODModel.Sections.Num();
		bool bLODHaveSectionIssue = false;
		{
			// Reduction preserves UserSectionsData entries from dropped sections so their settings survive if a later rebuild brings
			// those sections back, leaving UserSectionsData larger than Sections and OriginalDataSectionIndex non-contiguous.
			// Validate that every parent section maps to its own existing UserSectionsData entry.
			TSet<int32> UsedOriginalDataSectionIndices;
			UsedOriginalDataSectionIndices.Reserve(SectionNum);
			for (int32 SectionIndex = 0; SectionIndex < SectionNum; ++SectionIndex)
			{
				const FSkelMeshSection& Section = ThisLODModel.Sections[SectionIndex];
				if (Section.ChunkedParentSectionIndex != INDEX_NONE)
				{
					if (!ThisLODModel.Sections.IsValidIndex(Section.ChunkedParentSectionIndex)
						|| Section.OriginalDataSectionIndex != ThisLODModel.Sections[Section.ChunkedParentSectionIndex].OriginalDataSectionIndex)
					{
						bLODHaveSectionIssue = true;
						break;
					}
					continue;
				}

				bool bAlreadyUsed = false;
				UsedOriginalDataSectionIndices.Add(Section.OriginalDataSectionIndex, &bAlreadyUsed);
				if (bAlreadyUsed || Section.OriginalDataSectionIndex < 0 || !ThisLODModel.UserSectionsData.Contains(Section.OriginalDataSectionIndex))
				{
					bLODHaveSectionIssue = true;
					break;
				}
			}
			if (!bLODHaveSectionIssue)
			{
				continue;
			}
		}

		//Force the source UserSectionData, then restore the UserSectionData value each section was using
		//We use the source section user data entry in case we do not have any override
		TMap<int32, FSkelMeshSourceSectionUserData> NewUserSectionsData;

		int32 CurrentOriginalSectionIndex = -1;
		for (int32 SectionIndex = 0; SectionIndex < SectionNum; ++SectionIndex)
		{
			FSkelMeshSection& Section = ThisLODModel.Sections[SectionIndex];
			if (Section.ChunkedParentSectionIndex != INDEX_NONE)
			{
				//The section zero must never be a chunked children
				if (!ensure(CurrentOriginalSectionIndex >= 0))
				{
					CurrentOriginalSectionIndex = 0;
				}
				//We do not restore user section data for chunked section, the parent has already fix it
				Section.OriginalDataSectionIndex = CurrentOriginalSectionIndex;
				continue;
			}

			//Parent (non chunked) section must increment the index
			CurrentOriginalSectionIndex++;

			FSkelMeshSourceSectionUserData& SectionUserData = NewUserSectionsData.FindOrAdd(CurrentOriginalSectionIndex);
			if(const FSkelMeshSourceSectionUserData* BackupSectionUserData = ThisLODModel.UserSectionsData.Find(Section.OriginalDataSectionIndex))
			{
				SectionUserData = *BackupSectionUserData;
			}
			else if(const FSkelMeshSourceSectionUserData* BaseSectionUserData = BaseReductionLODModel.UserSectionsData.Find(CurrentOriginalSectionIndex))
			{
				SectionUserData = *BaseSectionUserData;
			}

			Section.OriginalDataSectionIndex = CurrentOriginalSectionIndex;
		}
		ThisLODModel.UserSectionsData = NewUserSectionsData;

		UE_ASSET_LOG(LogSkeletalMesh, Display, this, TEXT("Fix some section data of this asset for lod %d. Verify all sections of this mesh are ok and save the asset to fix this issue."), LodIndex);
	}
}

bool USkeletalMesh::IsAsyncTaskComplete() const
{
	return AsyncTask == nullptr || AsyncTask->IsWorkDone();
}


void USkeletalMesh::PostLoadVerifyAndFixBadTangent()
{
	IMeshUtilities& MeshUtilities = FModuleManager::Get().LoadModuleChecked<IMeshUtilities>("MeshUtilities");
	bool bFoundBadTangents = false;
	for (int32 LodIndex = 0; LodIndex < GetLODNum(); LodIndex++)
	{
		if (HasMeshDescription(LodIndex))
		{
			//No need to verify skeletalmesh that have valid imported data, the tangents will always exist in this case
			continue;
		}
		const FSkeletalMeshLODInfo* LODInfoPtr = GetLODInfo(LodIndex);
		if (!LODInfoPtr || LODInfoPtr->bHasBeenSimplified)
		{
			//No need to validate simplified LOD
			continue;
		}

		auto ComputeTriangleTangent = [&MeshUtilities](const FSoftSkinVertex& VertexA, const FSoftSkinVertex& VertexB, const FSoftSkinVertex& VertexC, TArray<FVector3f>& OutTangents)
		{
			MeshUtilities.CalculateTriangleTangent(VertexA, VertexB, VertexC, OutTangents, FLT_MIN);
		};

		FSkeletalMeshLODModel& ThisLODModel = GetImportedModel()->LODModels[LodIndex];
		const int32 SectionNum = ThisLODModel.Sections.Num();
		TArray<FSoftSkinVertex> Vertices;
		TMap<int32, TArray<FVector3f>> TriangleTangents;

		for (int32 SectionIndex = 0; SectionIndex < SectionNum; ++SectionIndex)
		{
			FSkelMeshSection& Section = ThisLODModel.Sections[SectionIndex];
			const int32 NumVertices = Section.GetNumVertices();
			const int32 SectionBaseIndex = Section.BaseIndex;
			const int32 SectionNumTriangles = Section.NumTriangles;
			TArray<uint32>& IndexBuffer = ThisLODModel.IndexBuffer;
			//We inspect triangle per section so we need to reset the array when we start a new section.
			TriangleTangents.Empty(SectionNumTriangles);
			for (int32 FaceIndex = 0; FaceIndex < SectionNumTriangles; ++FaceIndex)
			{
				int32 BaseFaceIndexBufferIndex = SectionBaseIndex + (FaceIndex * 3);
				if (!ensure(IndexBuffer.IsValidIndex(BaseFaceIndexBufferIndex)) || !ensure(IndexBuffer.IsValidIndex(BaseFaceIndexBufferIndex + 2)))
				{
					break;
				}
				for (int32 Corner = 0; Corner < 3; ++Corner)
				{
					const int32 CornerIndexBufferIndex = BaseFaceIndexBufferIndex + Corner;
					ensure(IndexBuffer.IsValidIndex(CornerIndexBufferIndex));
					int32 VertexIndex = IndexBuffer[CornerIndexBufferIndex] - Section.BaseVertexIndex;
					ensure(Section.SoftVertices.IsValidIndex(VertexIndex));
					FSoftSkinVertex& SoftSkinVertex = Section.SoftVertices[VertexIndex];

					bool bNeedToOrthonormalize = false;

					//Make sure we have normalized tangents
					auto NormalizedTangent = [&bNeedToOrthonormalize, &bFoundBadTangents](FVector3f& Tangent)
					{
						if (Tangent.ContainsNaN() || Tangent.SizeSquared() < UE_THRESH_VECTOR_NORMALIZED)
						{
							//This is a degenerated tangent, we will set it to zero. It will be fix by the
							//FixTangent lambda function.
							Tangent = FVector3f::ZeroVector;
							//If we can fix this tangents, we have to orthonormalize the result
							bNeedToOrthonormalize = true;
							bFoundBadTangents = true;
							return false;
						}
						else if (!Tangent.IsNormalized())
						{
							//This is not consider has a bad normal since the tangent vector is not near zero.
							//We are just making sure the tangent is normalize.
							Tangent.Normalize();
						}
						return true;
					};

					/** Call this lambda only if you need to fix the tangent */
					auto FixTangent = [&IndexBuffer, &Section, &TriangleTangents, &ComputeTriangleTangent, &BaseFaceIndexBufferIndex](FVector3f& TangentA, const FVector3f& TangentB, const FVector3f& TangentC, const int32 Offset)
					{
						//If the two other axis are valid, fix the tangent with a cross product and normalize the answer.
						if (TangentB.IsNormalized() && TangentC.IsNormalized())
						{
							TangentA = FVector3f::CrossProduct(TangentB, TangentC);
							TangentA.Normalize();
							return true;
						}

						//We do not have any valid data to help us for fixing this normal so apply the triangle normals, this will create a faceted mesh but this is better then a black not shade mesh.
						TArray<FVector3f>& Tangents = TriangleTangents.FindOrAdd(BaseFaceIndexBufferIndex);
						if (Tangents.Num() == 0)
						{
							const int32 VertexIndex0 = IndexBuffer[BaseFaceIndexBufferIndex] - Section.BaseVertexIndex;
							const int32 VertexIndex1 = IndexBuffer[BaseFaceIndexBufferIndex + 1] - Section.BaseVertexIndex;
							const int32 VertexIndex2 = IndexBuffer[BaseFaceIndexBufferIndex + 2] - Section.BaseVertexIndex;
							if (!ensure(
								Section.SoftVertices.IsValidIndex(VertexIndex0) &&
								Section.SoftVertices.IsValidIndex(VertexIndex1) &&
								Section.SoftVertices.IsValidIndex(VertexIndex2) ) )
							{
								//We found bad vertex indices, we cannot compute this face tangents.
								return false;
							}
							ComputeTriangleTangent(Section.SoftVertices[VertexIndex0], Section.SoftVertices[VertexIndex1], Section.SoftVertices[VertexIndex2], Tangents);
							const FVector3f Axis[3] = { {1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f} };
							if (!ensure(Tangents.Num() == 3))
							{
								Tangents.Empty(3);
								Tangents.AddZeroed(3);
							}
							for (int32 TangentIndex = 0; TangentIndex < Tangents.Num(); ++TangentIndex)
							{
								if (Tangents[TangentIndex].IsNearlyZero())
								{
									Tangents[TangentIndex] = Axis[TangentIndex];
								}
							}
							if (!ensure(Tangents.Num() == 3))
							{
								//We are not able to compute the triangle tangent, this is probably a degenerated triangle
								Tangents.Empty(3);

								Tangents.Add(Axis[0]);
								Tangents.Add(Axis[1]);
								Tangents.Add(Axis[2]);
							}
						}
						//Use the offset to know which tangent type we are setting (0: Tangent X, 1: bi-normal Y, 2: Normal Z)
						TangentA = Tangents[(Offset) % 3];
						return TangentA.IsNormalized();
					};

					//The SoftSkinVertex TangentZ is a FVector4 so we must use a temporary FVector to be able to pass reference
					FVector3f TangentZ = SoftSkinVertex.TangentZ;
					//Make sure the tangent space is normalize before fixing bad tangent, because we want to do a cross product
					//of 2 valid axis if possible. If not possible we will use the triangle normal which give a faceted triangle.
					bool ValidTangentX = NormalizedTangent(SoftSkinVertex.TangentX);
					bool ValidTangentY = NormalizedTangent(SoftSkinVertex.TangentY);
					bool ValidTangentZ = NormalizedTangent(TangentZ);

					if (!ValidTangentX)
					{
						ValidTangentX = FixTangent(SoftSkinVertex.TangentX, SoftSkinVertex.TangentY, TangentZ, 0);
					}
					if (!ValidTangentY)
					{
						ValidTangentY = FixTangent(SoftSkinVertex.TangentY, TangentZ, SoftSkinVertex.TangentX, 1);
					}
					if (!ValidTangentZ)
					{
						ValidTangentZ = FixTangent(TangentZ, SoftSkinVertex.TangentX, SoftSkinVertex.TangentY, 2);
					}

					//Make sure the result tangent space is orthonormal, only if we succeed to fix all tangents
					if (bNeedToOrthonormalize && ValidTangentX && ValidTangentY && ValidTangentZ)
					{
						FVector3f::CreateOrthonormalBasis(
							SoftSkinVertex.TangentX,
							SoftSkinVertex.TangentY,
							TangentZ
						);
					}
					SoftSkinVertex.TangentZ = TangentZ;
				}
			}
		}
	}
	if (bFoundBadTangents)
	{
		//Notify the user that we have to fix the normals on this model.
		UE_ASSET_LOG(LogSkeletalMesh, Display, this, TEXT("Find and fix some bad tangent! please re-import this skeletal mesh asset to fix the issue. The shading of the skeletal mesh will be bad and faceted."));
	}
}

static void SanitizeRecoveredLODModelSections(const USkeletalMesh& SkeletalMesh, FSkeletalMeshLODModel& LODModel, const int32 LODIndex)
{
	const int32 SectionNum = LODModel.Sections.Num();
	if (SectionNum == 0)
	{
		return;
	}

	const TArray<FSkeletalMaterial>& Materials = SkeletalMesh.GetMaterials();
	auto ResolveEffectiveMaterialIndex = [&Materials, LODIndex](const int32 RawMaterialIndex) -> int32
	{
		if (LODIndex == 0 && Materials.IsValidIndex(RawMaterialIndex))
		{
			const FName SlotName = Materials[RawMaterialIndex].ImportedMaterialSlotName;
			const int32 FirstMatchingIndex = Materials.IndexOfByPredicate([SlotName](const FSkeletalMaterial& Material)
			{
				return Material.ImportedMaterialSlotName == SlotName;
			});
			if (FirstMatchingIndex != INDEX_NONE)
			{
				return FirstMatchingIndex;
			}
		}
		return RawMaterialIndex;
	};

	TArray<int32> SectionEffectiveMaterialIndices;
	SectionEffectiveMaterialIndices.Reserve(SectionNum);

	TArray<int32> SortedMaterialIndices;
	SortedMaterialIndices.Reserve(SectionNum);

	for (const FSkelMeshSection& Section : LODModel.Sections)
	{
		const int32 EffectiveMaterialIndex = ResolveEffectiveMaterialIndex(Section.MaterialIndex);
		SectionEffectiveMaterialIndices.Add(EffectiveMaterialIndex);
		if (Section.NumTriangles > 0)
		{
			SortedMaterialIndices.AddUnique(EffectiveMaterialIndex);
		}
	}

	if (SortedMaterialIndices.IsEmpty())
	{
		return;
	}
	SortedMaterialIndices.Sort();

	TMap<int32, int32> MaterialToNewOriginalIndex;
	MaterialToNewOriginalIndex.Reserve(SortedMaterialIndices.Num());
	for (int32 NewOriginalIndex = 0; NewOriginalIndex < SortedMaterialIndices.Num(); ++NewOriginalIndex)
	{
		MaterialToNewOriginalIndex.Add(SortedMaterialIndices[NewOriginalIndex], NewOriginalIndex);
	}

	// Only sanitize when the serialized LODModel has uninitialized/invalid OriginalDataSectionIndex or UserSectionsData
	// entries, dangling cloth references to missing clothing assets, or multiple parent sections that collapse into the
	// same polygon group when recovered to FMeshDescription (e.g., legacy 75-bone-chunked cloth sections promoted to
	// parent sections by UpdateChunkedSectionInfo).
	bool bNeedsSanitize = false;
	for (const TPair<int32, FSkelMeshSourceSectionUserData>& Pair : LODModel.UserSectionsData)
	{
		if (Pair.Key < 0
			|| (Pair.Value.ClothingData.AssetGuid.IsValid() && SkeletalMesh.GetPartial<FSkeletalMeshEngineData>().GetClothingAsset(Pair.Value.ClothingData.AssetGuid) == nullptr))
		{
			bNeedsSanitize = true;
			break;
		}
	}

	if (!bNeedsSanitize)
	{
		TSet<int32> SeenParentNewIndices;
		SeenParentNewIndices.Reserve(SortedMaterialIndices.Num());
		for (int32 SectionIndex = 0; SectionIndex < SectionNum; ++SectionIndex)
		{
			const FSkelMeshSection& Section = LODModel.Sections[SectionIndex];
			if (Section.OriginalDataSectionIndex < 0)
			{
				bNeedsSanitize = true;
				break;
			}
			if (Section.ChunkedParentSectionIndex != INDEX_NONE)
			{
				if (!LODModel.Sections.IsValidIndex(Section.ChunkedParentSectionIndex)
					|| Section.HasClothingData())
				{
					bNeedsSanitize = true;
					break;
				}
				continue;
			}
			if (!LODModel.UserSectionsData.Contains(Section.OriginalDataSectionIndex))
			{
				bNeedsSanitize = true;
				break;
			}
			if (Section.NumTriangles > 0)
			{
				const int32* NewOriginalIndexPtr = MaterialToNewOriginalIndex.Find(SectionEffectiveMaterialIndices[SectionIndex]);
				if (NewOriginalIndexPtr)
				{
					bool bAlreadySeen = false;
					SeenParentNewIndices.Add(*NewOriginalIndexPtr, &bAlreadySeen);
					if (bAlreadySeen)
					{
						bNeedsSanitize = true;
						break;
					}
				}
			}
		}
	}

	if (!bNeedsSanitize)
	{
		return;
	}

	const int32 NumNewSections = SortedMaterialIndices.Num();
	TArray<int32> RepSectionIndices;
	RepSectionIndices.Init(INDEX_NONE, NumNewSections);

	// Choose the lowest-index parent section (falling back to lowest-index section) for each merged material
	// so ChunkedParentSectionIndex < SectionIndex holds for collapsed duplicates.
	for (int32 SectionIndex = 0; SectionIndex < SectionNum; ++SectionIndex)
	{
		const FSkelMeshSection& Section = LODModel.Sections[SectionIndex];
		if (Section.NumTriangles == 0)
		{
			continue;
		}
		if (const int32* NewOriginalIndexPtr = MaterialToNewOriginalIndex.Find(SectionEffectiveMaterialIndices[SectionIndex]))
		{
			const int32 NewOriginalIndex = *NewOriginalIndexPtr;
			if (RepSectionIndices[NewOriginalIndex] == INDEX_NONE
				|| (Section.ChunkedParentSectionIndex == INDEX_NONE && LODModel.Sections[RepSectionIndices[NewOriginalIndex]].ChunkedParentSectionIndex != INDEX_NONE))
			{
				RepSectionIndices[NewOriginalIndex] = SectionIndex;
			}
		}
	}

	auto HasValidClothingAsset = [&SkeletalMesh](const FClothingSectionData& ClothingData) -> bool
	{
		return ClothingData.AssetGuid.IsValid() && SkeletalMesh.GetPartial<FSkeletalMeshEngineData>().GetClothingAsset(ClothingData.AssetGuid) != nullptr;
	};

	// Build UserSectionsData in ascending 0..NumNewSections-1 order to match BuildSkeletalMesh / SyncronizeUserSectionsDataArray.
	TMap<int32, FSkelMeshSourceSectionUserData> NewUserSectionsData;
	NewUserSectionsData.Reserve(NumNewSections);
	for (int32 NewOriginalIndex = 0; NewOriginalIndex < NumNewSections; ++NewOriginalIndex)
	{
		const int32 RepSectionIndex = RepSectionIndices[NewOriginalIndex];
		if (!ensure(LODModel.Sections.IsValidIndex(RepSectionIndex)))
		{
			continue;
		}

		FSkelMeshSection& RepSection = LODModel.Sections[RepSectionIndex];
		FSkelMeshSourceSectionUserData& NewData = NewUserSectionsData.Add(NewOriginalIndex);
		const FSkelMeshSourceSectionUserData* ExistingData = (RepSection.OriginalDataSectionIndex >= 0)
			? LODModel.UserSectionsData.Find(RepSection.OriginalDataSectionIndex)
			: nullptr;
		if (ExistingData)
		{
			NewData = *ExistingData;
		}
		else
		{
			NewData.bDisabled = RepSection.bDisabled;
			NewData.bCastShadow = RepSection.bCastShadow;
			NewData.bVisibleInRayTracing = RepSection.bVisibleInRayTracing;
			NewData.bRecomputeTangent = RepSection.bRecomputeTangent;
			NewData.RecomputeTangentsVertexMaskChannel = RepSection.RecomputeTangentsVertexMaskChannel;
			NewData.GenerateUpToLodIndex = RepSection.GenerateUpToLodIndex;
			NewData.CorrespondClothAssetIndex = RepSection.CorrespondClothAssetIndex;
			NewData.ClothingData = RepSection.ClothingData;
		}

		if (NewData.CorrespondClothAssetIndex < -1)
		{
			NewData.CorrespondClothAssetIndex = INDEX_NONE;
		}

		// Discard any dangling cloth reference whose clothing asset no longer exists on the mesh before falling back to
		// section-level or collapsed-section cloth bindings, so stale GUIDs never mask a valid binding and
		// UnbindClothingAndBackup / RestoreClothingFromBackup do not mutate the DDC key after the build.
		if (!HasValidClothingAsset(NewData.ClothingData))
		{
			NewData.ClothingData.AssetGuid = FGuid();
			NewData.ClothingData.AssetLodIndex = INDEX_NONE;
			NewData.CorrespondClothAssetIndex = INDEX_NONE;
		}
		if (RepSection.HasClothingData() && !HasValidClothingAsset(RepSection.ClothingData))
		{
			RepSection.ClothMappingDataLODs.Empty();
		}
		if (!HasValidClothingAsset(NewData.ClothingData) && HasValidClothingAsset(RepSection.ClothingData))
		{
			NewData.ClothingData = RepSection.ClothingData;
			NewData.CorrespondClothAssetIndex = (RepSection.CorrespondClothAssetIndex < -1) ? INDEX_NONE : RepSection.CorrespondClothAssetIndex;
		}

		// If the representative section has no valid cloth binding/mapping, promote the first collapsed section
		// sharing this material that references an existing clothing asset so UnbindClothingAndBackup /
		// RestoreClothingFromBackup preserves the binding.
		if (!RepSection.HasClothingData() || !HasValidClothingAsset(NewData.ClothingData))
		{
			for (int32 SectionIndex = 0; SectionIndex < SectionNum; ++SectionIndex)
			{
				if (SectionIndex == RepSectionIndex)
				{
					continue;
				}
				FSkelMeshSection& CandidateSection = LODModel.Sections[SectionIndex];
				if (CandidateSection.NumTriangles == 0 || !HasValidClothingAsset(CandidateSection.ClothingData))
				{
					continue;
				}
				const int32* CandidateNewIndexPtr = MaterialToNewOriginalIndex.Find(SectionEffectiveMaterialIndices[SectionIndex]);
				if (!CandidateNewIndexPtr || *CandidateNewIndexPtr != NewOriginalIndex)
				{
					continue;
				}
				if (!HasValidClothingAsset(NewData.ClothingData))
				{
					NewData.ClothingData = CandidateSection.ClothingData;
					NewData.CorrespondClothAssetIndex = (CandidateSection.CorrespondClothAssetIndex < -1) ? INDEX_NONE : CandidateSection.CorrespondClothAssetIndex;
				}
				if (!RepSection.HasClothingData() && CandidateSection.HasClothingData()
					&& CandidateSection.ClothingData.AssetGuid == NewData.ClothingData.AssetGuid)
				{
					RepSection.ClothMappingDataLODs = MoveTemp(CandidateSection.ClothMappingDataLODs);
					break;
				}
			}
		}
	}

	// Representative sections become parents with 0..NumNewSections-1; collapsed duplicates and chunked children point to
	// their representative parent with cleared cloth data so GetAllLodMeshClothingAssetBindings and
	// AppendClothingRenderDataToDDCKey see exactly one binding per merged section.
	for (int32 SectionIndex = 0; SectionIndex < SectionNum; ++SectionIndex)
	{
		FSkelMeshSection& Section = LODModel.Sections[SectionIndex];
		const int32* NewOriginalIndexPtr = (Section.NumTriangles > 0)
			? MaterialToNewOriginalIndex.Find(SectionEffectiveMaterialIndices[SectionIndex])
			: nullptr;
		const int32 NewOriginalIndex = NewOriginalIndexPtr ? *NewOriginalIndexPtr : 0;
		const int32 RepSectionIndex = RepSectionIndices[NewOriginalIndex];

		if (SectionIndex == RepSectionIndex)
		{
			Section.ChunkedParentSectionIndex = INDEX_NONE;
			Section.OriginalDataSectionIndex = NewOriginalIndex;
		}
		else
		{
			Section.ChunkedParentSectionIndex = RepSectionIndex;
			Section.OriginalDataSectionIndex = NewOriginalIndex;
			Section.ClothMappingDataLODs.Empty();
			Section.ClothingData.AssetGuid = FGuid();
			Section.ClothingData.AssetLodIndex = INDEX_NONE;
			Section.CorrespondClothAssetIndex = INDEX_NONE;
		}
	}

	LODModel.UserSectionsData = MoveTemp(NewUserSectionsData);
	LODModel.SyncronizeUserSectionsDataArray(/*bResetNonUsedSection=*/ false);
}

namespace UE::SkeletalMesh::Private
{
	void AddMorphTarget(FSkeletalMeshImportData& ImportData, const FName InMorphTargetName, const FMorphTargetLODModel& InMorphTargetModel, const TArray<uint32>& InVertexMap)
	{
		ImportData.MorphTargetNames.Add(InMorphTargetName.ToString());
		FSkeletalMeshImportData& MorphTargetDst = ImportData.MorphTargets.AddDefaulted_GetRef();
		TSet<uint32>& ModifiedPoints = ImportData.MorphTargetModifiedPoints.AddDefaulted_GetRef();

		for (const FMorphTargetDelta& Delta: InMorphTargetModel.Vertices)
		{
			if (InVertexMap.IsValidIndex(Delta.SourceIdx))
			{
				const int32 MappedIndex = InVertexMap[Delta.SourceIdx];

				if (ImportData.Points.IsValidIndex(MappedIndex))
				{
					ModifiedPoints.Add(MappedIndex);
					MorphTargetDst.Points.Add(Delta.PositionDelta + ImportData.Points[MappedIndex]);
				}
			}
		}
	}

	void AddSkinWeightProfile(FSkeletalMeshImportData& ImportData, const FName InProfileName, const FImportedSkinWeightProfileData& InProfileData, const TArray<int32>& InVertexMap, const TArray<FBoneIndexType>& InBoneIndexMap)
	{
		ImportData.AlternateInfluenceProfileNames.Add(InProfileName.ToString());
		FSkeletalMeshImportData& TargetProfileData = ImportData.AlternateInfluences.AddDefaulted_GetRef();

		TargetProfileData.Points = ImportData.Points;
		TargetProfileData.Wedges = ImportData.Wedges;
		TargetProfileData.Faces = ImportData.Faces;
		TargetProfileData.RefBonesBinary = ImportData.RefBonesBinary;
		TargetProfileData.Influences.Reserve(InProfileData.SourceModelInfluences.Num());

		// We can't use the SourceModelInfluences since it may come from a alt skin mesh that didn't have the exact
		// same point location and was therefore projected onto base base mesh. However, those points no longer exist
		// and so we can't rely on them. Instead we reverse map back the LOD model influences onto the import model
		// using the vertex map. We need to keep track of which target point we've set since points may have gotten split,
		// and the vertex map can point to the same point multiple times, and we don't want to end up with double weights.

		// The vertex map refers to the points as they were before smoothing groups split them, so every point that was split
		// from the same original point gets the weights. Without them, the split points would end up bound to the root bone.
		const bool bHasOriginalPointMap = (ImportData.PointToRawMap.Num() == ImportData.Points.Num());
		TMultiMap<int32, int32> OriginalPointToPoints;
		if (bHasOriginalPointMap)
		{
			OriginalPointToPoints.Reserve(ImportData.Points.Num());
			for (int32 PointIndex = 0; PointIndex < ImportData.Points.Num(); PointIndex++)
			{
				OriginalPointToPoints.Add(ImportData.PointToRawMap[PointIndex], PointIndex);
			}
		}

		TSet<int32> ProcessedVertex;
		TArray<int32, TInlineAllocator<8>> TargetVertexIndices;
		for (int32 VertexIndex = 0; VertexIndex < InProfileData.SkinWeights.Num(); VertexIndex++)
		{
			const FRawSkinWeight& SourceWeights = InProfileData.SkinWeights[VertexIndex];
			const int32 OriginalVertexIndex = InVertexMap[VertexIndex];

			if (ProcessedVertex.Contains(OriginalVertexIndex))
			{
				continue;
			}
			ProcessedVertex.Add(OriginalVertexIndex);

			TargetVertexIndices.Reset();
			if (bHasOriginalPointMap)
			{
				OriginalPointToPoints.MultiFind(OriginalVertexIndex, TargetVertexIndices);
			}
			else
			{
				TargetVertexIndices.Add(OriginalVertexIndex);
			}

			for (const int32 TargetVertexIndex : TargetVertexIndices)
			{
				for (int32 InfluenceIndex = 0; InfluenceIndex < MAX_TOTAL_INFLUENCES; InfluenceIndex++)
				{
					if (SourceWeights.InfluenceWeights[InfluenceIndex] == 0)
					{
						continue;
					}

					if (InBoneIndexMap.IsValidIndex(SourceWeights.InfluenceBones[InfluenceIndex]))
					{
						SkeletalMeshImportData::FRawBoneInfluence TargetInfluence;
						TargetInfluence.VertexIndex = TargetVertexIndex;
						TargetInfluence.BoneIndex = InBoneIndexMap[SourceWeights.InfluenceBones[InfluenceIndex]];
						TargetInfluence.Weight = SourceWeights.InfluenceWeights[InfluenceIndex] / 65535.0f;
						TargetProfileData.Influences.Add(TargetInfluence);
					}
				}
			}
		}
	}
} // namespace UE::SkeletalMesh::Private

void USkeletalMesh::PostLoadRecoverConvertLODModelsToMeshDescription()
{
	// Make sure we have enough space in the FMeshDescription storage for all the recovered LOD models.
	if (GetNumSourceModels() < GetImportedModel()->LODModels.Num())
	{
		SetNumSourceModels(GetImportedModel()->LODModels.Num());
	}

	// If we didn't get any meshes from the bulk data, then try to recover them from the LODModel listings.
	for (int32 LODIndex = 0; LODIndex < GetImportedModel()->LODModels.Num(); ++LODIndex)
	{
		if (HasMeshDescription(LODIndex))
		{
			continue;
		}

		// If the mesh was not pulled out of the reduction data, we need to reset the LOD settings
		// so that the mesh doesn't get reduced again if it gets regenerated.
		FSkeletalMeshLODInfo* MeshLODInfo = GetLODInfo(LODIndex);
		const bool bReductionActive = IsReductionActive(LODIndex);
		const bool bInlineReduction = (MeshLODInfo->ReductionSettings.BaseLOD == LODIndex);
		if (!bReductionActive || bInlineReduction)
		{
			FSkeletalMeshLODModel& LODModel = GetImportedModel()->LODModels[LODIndex];
			FMeshDescription MeshDescription;
			GetPartial<FSkeletalMeshBuildData>().GetMeshDescriptionFromLODModel(LODIndex, MeshDescription);
			if (CreateMeshDescription(LODIndex, MoveTemp(MeshDescription)) == nullptr)
			{
				// Nothing was recovered, so leave settings alone rather than clearing them for a mesh that still has to be regenerated.
				continue;
			}
			CommitMeshDescription(LODIndex);

			SanitizeRecoveredLODModelSections(*this, LODModel, LODIndex);
			
			// Ensure normals aren't automatically computed when we rebuild.
			FSkeletalMeshBuildSettings& BuildSettings = MeshLODInfo->BuildSettings;
			BuildSettings.bRecomputeNormals = false;

			// Reset the reduction settings so that we don't re-reduce the mesh and possibly lose morph targets
			// in the process.
			FSkeletalMeshOptimizationSettings& ReductionSettings = MeshLODInfo->ReductionSettings;
		
			//Remove the reduction settings
			ReductionSettings.NumOfTrianglesPercentage = 1.0f;
			ReductionSettings.NumOfVertPercentage = 1.0f;
			ReductionSettings.MaxNumOfTrianglesPercentage = MAX_uint32;
			ReductionSettings.MaxNumOfVertsPercentage = MAX_uint32;
			ReductionSettings.TerminationCriterion = SMTC_NumOfTriangles;
			MeshLODInfo->bHasBeenSimplified = false;
		}
		else if (MeshLODInfo->LODMaterialMap.IsEmpty()
			&& GetLinkerCustomVersion(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::MeshDescriptionForSkeletalMesh
			&& GetImportedModel()->LODModels.IsValidIndex(MeshLODInfo->ReductionSettings.BaseLOD))
		{
			// Generated LODs (not inline) do not need imported data. We do need a material map though,
			// because in many cases the map was not created when a section material got overridden, so reconstruct one if it isn't available.
			const FSkeletalMeshLODModel& BaseLODModel = GetImportedModel()->LODModels[MeshLODInfo->ReductionSettings.BaseLOD];
			const FSkeletalMeshLODModel& LODModel = GetImportedModel()->LODModels[LODIndex];
			TArray<int32> MaterialMap;
			MaterialMap.Init(INDEX_NONE, LODModel.Sections.Num());

			if (BaseLODModel.Sections.Num() == LODModel.Sections.Num())
			{
				for (int32 SectionIndex = 0; SectionIndex < LODModel.Sections.Num(); SectionIndex++)
				{
					const int32 MaterialIndex = LODModel.Sections[SectionIndex].MaterialIndex;
					if (BaseLODModel.Sections[SectionIndex].MaterialIndex != MaterialIndex)
					{
						MaterialMap[SectionIndex] = MaterialIndex;
					}
				}
			}
			else
			{
				// On a generated LOD that dropped base sections, OriginalDataSectionIndex is numbered within the generated LOD
				// rather than indexing BaseLODModel.Sections. Only treat a section's MaterialIndex as a legacy override when
				// BaseLODModel does not have an unclaimed parent section with that MaterialIndex.
				TMap<int32, int32> RemainingBaseMaterialCounts;
				RemainingBaseMaterialCounts.Reserve(BaseLODModel.Sections.Num());
				for (const FSkelMeshSection& BaseSection : BaseLODModel.Sections)
				{
					if (BaseSection.ChunkedParentSectionIndex == INDEX_NONE)
					{
						++RemainingBaseMaterialCounts.FindOrAdd(BaseSection.MaterialIndex, 0);
					}
				}
				for (int32 SectionIndex = 0; SectionIndex < LODModel.Sections.Num(); SectionIndex++)
				{
					const FSkelMeshSection& Section = LODModel.Sections[SectionIndex];
					if (Section.ChunkedParentSectionIndex != INDEX_NONE)
					{
						if (MaterialMap.IsValidIndex(Section.ChunkedParentSectionIndex))
						{
							MaterialMap[SectionIndex] = MaterialMap[Section.ChunkedParentSectionIndex];
						}
						continue;
					}
					int32* ExistingBaseCount = RemainingBaseMaterialCounts.Find(Section.MaterialIndex);
					if (ExistingBaseCount && *ExistingBaseCount > 0)
					{
						--(*ExistingBaseCount);
					}
					else
					{
						MaterialMap[SectionIndex] = Section.MaterialIndex;
					}
				}
			}
			if (Algo::AnyOf(MaterialMap, [](int32 Item) { return Item != INDEX_NONE; }))
			{
				MeshLODInfo->LODMaterialMap = MoveTemp(MaterialMap);
			}
		}
	}
}


#endif // WITH_EDITOR

bool USkeletalMesh::IsPostLoadThreadSafe() const
{
	return false;	// PostLoad is not thread safe
}

bool USkeletalMesh::HasHalfEdgeBuffer(int32 LODIndex) const
{
	const FSkeletalMeshLODInfo* Info = GetLODInfo(LODIndex);
	if (!Info)
	{
		return false;
	}
	
	if (!Info->bAllowMeshDeformer)
	{
		return false;
	}
	
	if (Info->bBuildHalfEdgeBuffers)
	{
		return true;
	}
	
	const FSkeletalMeshEngineData& EngineData = GetPartial<FSkeletalMeshEngineData>();
	if (SkeletalMeshHalfEdgeBufferAccessor::IsHalfEdgeRequired(EngineData.GetDefaultMeshDeformer()))
	{
		return true;
	}

	if (EngineData.GetTargetMeshDeformers())
	{
		for (const TSoftObjectPtr<UMeshDeformer>& MeshDeformer : EngineData.GetTargetMeshDeformers()->GetMeshDeformers())
		{
			if (SkeletalMeshHalfEdgeBufferAccessor::IsHalfEdgeRequired(MeshDeformer))
			{
				return true;
			}
		}	
	}
	
	return false;
}

void USkeletalMesh::BeginPostLoadInternal(FSkinnedAssetPostLoadContext& Context)
{
#if WITH_EDITOR
	TRACE_CPUPROFILER_EVENT_SCOPE(USkeletalMesh::BeginPostLoadInternal);

	// Lock all properties that should not be modified/accessed during async post-load
	AcquireAsyncProperty();

	// This scope allows us to use any locked properties without causing stalls
	FSkinnedAssetAsyncBuildScope AsyncBuildScope(this);

	// Make sure the cloth assets have finished loading
	// TODO: Remove all UObject PostLoad dependencies.
	//       Even with these ConditionalPostLoad calls, the UObject PostLoads' order of execution cannot be guaranted.
	//       E.g. in some instance it has been found that the SkeletalMesh EndLoad can trigger a ConditionalPostLoad
	//       on the cloth assets even before reaching this point.
	//       In these occurences, the cloth asset's RF_NeedsPostLoad flag is already cleared despite its PostLoad still
	//       being un-executed, making the following block code ineffective.
	for (UClothingAssetBase* MeshClothingAsset : GetPartial<FSkeletalMeshEngineData>().GetMeshClothingAssets())
	{
		if (MeshClothingAsset)
		{
			MeshClothingAsset->ConditionalPostLoad();
		}
	}

	// Update the clothing asset dependencies, this is used to access the cloth skinned asset dependencies during the async build
	CacheClothDependencies();

	// Ensure inner skinned asset dependencies are PostLoaded
	// Notes: This is so they register with the compiling manager before this mesh enters the dependency queue.
	//        Unlike the ConditionalPostLoad above, these are standalone assets whose RF_NeedsPostLoad flag is reliably managed by the linker.
	for (const TWeakObjectPtr<USkinnedAsset>& Dependency : ClothDependencyCache)
	{
		if (USkinnedAsset* const ResolvedDependency = Dependency.Get())
		{
			ResolvedDependency->ConditionalPostLoad();
		}
	}

	TArray<TObjectPtr<UMorphTarget>>& LegacyMorphTargets = GetPartial<FSkeletalMeshEngineData>().MorphTargets_DEPRECATED;

	if (!GetOutermost()->bIsCookedForEditor)
	{
		// SetNumSourceModels only initializes the entries it adds, so a source model that was serialized without its bulk data sub-object
		// stays uninitialized forever and faults the first time anything asks it for a mesh description.
		// Repair those here, while we are still on the game thread and before the async build worker gets hold of the mesh.
		const int32 NumSourceModels = GetNumSourceModels();
		for (int32 SourceModelIndex = 0; SourceModelIndex < NumSourceModels; ++SourceModelIndex)
		{
			FSkeletalMeshSourceModel& SourceModel = GetSourceModel(SourceModelIndex);
			if (!SourceModel.IsInitialized())
			{
				UE_ASSET_LOG(LogSkeletalMesh, Warning, this,
					TEXT("Source model for LOD %d has no mesh description bulk data; reinitializing it. "
					"The imported geometry for this LOD may have been lost."), SourceModelIndex);
				SourceModel.Initialize(this);
			}
		}
		
		// If LODInfo is missing - create array of correct size.
		while (GetNumSourceModels() < GetImportedModel()->LODModels.Num())
		{
			FSkeletalMeshLODInfo NewLODInfo;
			NewLODInfo.LODHysteresis = 0.02f;
			AddLODInfo(NewLODInfo);
		}

		// load LODinfo if using shared asset, it can override existing bone remove settings
		if (GetLODSettings() != nullptr)
		{
			//before we copy
			if (GetLinkerCustomVersion(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::AddBakePoseOverrideForSkeletalMeshReductionSetting)
			{
				// if LODsetting doesn't have BakePose, but this does, we'll have to copy that to BakePoseOverride
				const int32 NumSettings = FMath::Min(GetLODSettings()->GetNumberOfSettings(), GetLODNum());
				for (int32 Index = 0; Index < NumSettings; ++Index)
				{
					const FSkeletalMeshLODGroupSettings& GroupSetting = GetLODSettings()->GetSettingsForLODLevel(Index);
					// if lod setting doesn't have bake pose, but this lod does, that means this bakepose has to move to BakePoseOverride
					// since we want to match what GroupSetting has
					FSkeletalMeshLODInfo& ThisLODInfo = *GetLODInfo(Index);
					if (GroupSetting.BakePose == nullptr && ThisLODInfo.BakePose)
					{
						// in this case,
						ThisLODInfo.BakePoseOverride = ThisLODInfo.BakePose;
						ThisLODInfo.BakePose = nullptr;
					}
				}
			}
			GetLODSettings()->SetLODSettingsToMesh(this);
		}

		if (GetLinkerCustomVersion(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::MeshDescriptionForSkeletalMesh)
		{
			// Ensure we have source model storage that matches the number of LODs defined on this mesh.
			SetNumSourceModels(GetLODNum());
		}
		

		if (GetLinkerUEVersion() < VER_UE4_SORT_ACTIVE_BONE_INDICES)
		{
			for (FSkeletalMeshLODModel& LODModel: GetImportedModel()->LODModels)
			{
				LODModel.ActiveBoneIndices.Sort();
			}
		}

		// make sure older versions contain active bone indices with parents present
		// even if they're not skinned, missing matrix calculation will mess up skinned children
		if (GetLinkerCustomVersion(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::EnsureActiveBoneIndicesToContainParents)
		{
			for (FSkeletalMeshLODModel& LODModel: GetImportedModel()->LODModels)
			{
				GetRefSkeleton().EnsureParentsExistAndSort(LODModel.ActiveBoneIndices);
			}
		}

		if (!LegacyMorphTargets.IsEmpty())
		{
			FSkeletalMeshModel* SkelMeshModel = GetImportedModel();
			const bool bRepairSectionIndices = GetLinkerCustomVersion(FEditorObjectVersion::GUID) < FEditorObjectVersion::AddedMorphTargetSectionIndices;
			TArray<FName> MigratedMorphNames;
			MigratedMorphNames.Reserve(LegacyMorphTargets.Num());
			TSet<FName> SeenMorphNames;
			SeenMorphNames.Reserve(LegacyMorphTargets.Num());

			for (UMorphTarget* LegacyMorphTarget : LegacyMorphTargets)
			{
				if (!LegacyMorphTarget)
				{
					continue;
				}

				const FName ShapeName = LegacyMorphTarget->GetFName();
				TArray<FMorphTargetLODModel>& LegacyLODModels = LegacyMorphTarget->GetLegacyLoadedMorphLODModels();

				if (ShapeName != NAME_None && !SeenMorphNames.Contains(ShapeName))
				{
					if (SkelMeshModel != nullptr)
					{
						const int32 MaxLOD = FMath::Min(LegacyLODModels.Num(), SkelMeshModel->LODModels.Num());
						for (int32 LODIndex = 0; LODIndex < MaxLOD; ++LODIndex)
						{
							FMorphTargetLODModel& LegacyModel = LegacyLODModels[LODIndex];
							if (LegacyModel.Vertices.IsEmpty() && LegacyModel.SourceFilename.IsEmpty() && !LegacyModel.bGeneratedByEngine)
							{
								continue;
							}

							if (bRepairSectionIndices && !LegacyModel.Vertices.IsEmpty())
							{
								LegacyModel.SectionIndices.Empty();
								const FSkeletalMeshLODModel& LODModel = SkelMeshModel->LODModels[LODIndex];
								for (const FMorphTargetDelta& Delta : LegacyModel.Vertices)
								{
									if (LegacyModel.SectionIndices.Num() >= LODModel.Sections.Num())
									{
										break;
									}
									for (int32 SectionIdx = 0; SectionIdx < LODModel.Sections.Num(); ++SectionIdx)
									{
										if (LegacyModel.SectionIndices.Contains(SectionIdx))
										{
											continue;
										}
										const uint32 BaseVertexBufferIndex = static_cast<uint32>(LODModel.Sections[SectionIdx].GetVertexBufferIndex());
										const uint32 LastVertexBufferIndex = BaseVertexBufferIndex + LODModel.Sections[SectionIdx].GetNumVertices();
										if (BaseVertexBufferIndex <= Delta.SourceIdx && Delta.SourceIdx < LastVertexBufferIndex)
										{
											LegacyModel.SectionIndices.AddUnique(SectionIdx);
											break;
										}
									}
								}
							}

							LegacyModel.NumVertices = LegacyModel.Vertices.Num();
							SkelMeshModel->LODModels[LODIndex].MorphTargets.Add(ShapeName, MoveTemp(LegacyModel));
						}
					}

					SeenMorphNames.Add(ShapeName);
					MigratedMorphNames.Add(ShapeName);
				}

				LegacyLODModels.Empty();
				LegacyMorphTarget->ClearFlags(RF_Standalone | RF_Public);
				LegacyMorphTarget->SetFlags(RF_Transient);
			}

			LegacyMorphTargets.Empty();
			SetMorphTargetNames(MigratedMorphNames);
		}

		if (GetLinkerCustomVersion(FEditorObjectVersion::GUID) < FEditorObjectVersion::SkeletalMeshMoveEditorSourceDataToPrivateAsset)
		{
			for (int32 LODIndex = 0; LODIndex < GetImportedModel()->LODModels.Num(); ++LODIndex)
			{
				FSkeletalMeshLODModel& ThisLODModel = GetImportedModel()->LODModels[LODIndex];
				
				//We can have partial data if the asset was save after the split workflow implementation
				//Use the deprecated member to retrieve this data
				if (GetLinkerCustomVersion(FFortniteMainBranchObjectVersion::GUID) >= FFortniteMainBranchObjectVersion::NewSkeletalMeshImporterWorkflow)
				{
					//Get the deprecated data 
					FRawSkeletalMeshBulkData* RawSkeletalMeshBulkData_DEPRECATED;
					{
						PRAGMA_DISABLE_DEPRECATION_WARNINGS
						RawSkeletalMeshBulkData_DEPRECATED = &ThisLODModel.GetRawSkeletalMeshBulkData_DEPRECATED();
						PRAGMA_ENABLE_DEPRECATION_WARNINGS
					}
					check(RawSkeletalMeshBulkData_DEPRECATED);
					if (!RawSkeletalMeshBulkData_DEPRECATED->IsEmpty())
					{
						FSkeletalMeshImportData SkeletalMeshImportData;
						RawSkeletalMeshBulkData_DEPRECATED->LoadRawMesh(SkeletalMeshImportData);

						// Some older versions of the bulk data did not store the morph targets or alternate skin profiles, but they're 
						// available on the skeletal mesh's LOD model. Try to back-fill from the LOD model.
						if (SkeletalMeshImportData.MorphTargets.IsEmpty() && !ThisLODModel.MorphTargets.IsEmpty())
						{
							for (const FName MorphTargetName : GetMorphTargetNames())
							{
								const FMorphTargetLODModel* MorphTargetModel = ThisLODModel.MorphTargets.Find(MorphTargetName);
								if (!MorphTargetModel || MorphTargetModel->Vertices.IsEmpty())
								{
									continue;
								}

								// Confusingly, morph targets need FSkeletalMeshLODModel::RawPointIndices2 to map back to the import model, whereas
								// skin weight profiles need MeshToImportVertexMap.
								UE::SkeletalMesh::Private::AddMorphTarget(SkeletalMeshImportData, MorphTargetName, *MorphTargetModel, ThisLODModel.GetRawPointIndices());
							}
						}

						if (SkeletalMeshImportData.AlternateInfluences.IsEmpty() && !GetSkinWeightProfiles().IsEmpty() && !ThisLODModel.SkinWeightProfiles.IsEmpty())
						{
							for (const TPair<FName, FImportedSkinWeightProfileData>& SkinWeightProfileInfo: ThisLODModel.SkinWeightProfiles)
							{
								UE::SkeletalMesh::Private::AddSkinWeightProfile(SkeletalMeshImportData, SkinWeightProfileInfo.Key, SkinWeightProfileInfo.Value,
									ThisLODModel.MeshToImportVertexMap, ThisLODModel.ActiveBoneIndices);
							}
						}

						TArray<FName> MaterialSlotNames;
						Algo::Transform(GetMaterials(), MaterialSlotNames, &FSkeletalMaterial::ImportedMaterialSlotName);

						FMeshDescription MeshDescription;
						if (SkeletalMeshImportData.GetMeshDescription(this, MaterialSlotNames, &GetLODInfo(LODIndex)->BuildSettings, MeshDescription))
						{
							CreateMeshDescription(LODIndex, MoveTemp(MeshDescription));
							CommitMeshDescription(LODIndex);
						}
					}
					//Empty the DEPRECATED member
					FSkeletalMeshImportData EmptyMeshData;
					RawSkeletalMeshBulkData_DEPRECATED->SaveRawMesh(EmptyMeshData);
					RawSkeletalMeshBulkData_DEPRECATED->EmptyBulkData();
				}
			}
		}

		if (GetLinkerCustomVersion(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::MeshDescriptionForSkeletalMesh)
		{
			// Transfer all bulk data from the deprecated private bulk storage objects to the new source model structure.
			// When the user asks for mesh description from the bulk data, the raw mesh bulk data will be unpacked, converted and
			// discarded.
			PRAGMA_DISABLE_DEPRECATION_WARNINGS
			USkeletalMeshEditorData* ImportData = MeshEditorDataObject_DEPRECATED;
			PRAGMA_ENABLE_DEPRECATION_WARNINGS

			if (ImportData)
			{
				for (int32 LODIndex = 0, LODNum = GetLODNum(); LODIndex < LODNum; LODIndex++)
				{
					if (LODIndex < ImportData->RawSkeletalMeshBulkDatas.Num() &&
						!ImportData->RawSkeletalMeshBulkDatas[LODIndex]->IsEmpty() &&
						ImportData->RawSkeletalMeshBulkDatas[LODIndex]->IsBuildDataAvailable())
					{
						FSkeletalMeshSourceModel& SourceModel = GetSourceModel(LODIndex);
						SourceModel.RawMeshBulkData = ImportData->RawSkeletalMeshBulkDatas[LODIndex];
						// When we do on-demand conversion of the raw mesh bulk data, we need to know which
						// LOD we came from so that we can grab the appropriate reconstruction data from the 
						// correct FSkeletalMeshModel::LODModels variant.
						SourceModel.RawMeshBulkDataLODIndex = LODIndex; 
					}
				}
			}
		}
		
		if (GetLinkerCustomVersion(FEditorObjectVersion::GUID) < FEditorObjectVersion::SkeletalMeshBuildRefactor)
		{
			CreateUserSectionsDataForLegacyAssets();
		}

		GetPartial<FSkeletalMeshBuildData>().ValidateAllLodMaterialIndexes();

		RecacheNaniteAssemblyReferences(false);
	}
	else if (!LegacyMorphTargets.IsEmpty())
	{
		TArray<FName> MigratedMorphNames;
		MigratedMorphNames.Reserve(LegacyMorphTargets.Num());
		for (UMorphTarget* LegacyMorphTarget : LegacyMorphTargets)
		{
			if (LegacyMorphTarget)
			{
				const FName ShapeName = LegacyMorphTarget->GetFName();
				if (ShapeName != NAME_None)
				{
					MigratedMorphNames.AddUnique(ShapeName);
				}
				LegacyMorphTarget->GetLegacyLoadedMorphLODModels().Empty();
				LegacyMorphTarget->ClearFlags(RF_Standalone | RF_Public);
				LegacyMorphTarget->SetFlags(RF_Transient);
			}
		}
		LegacyMorphTargets.Empty();
		if (MorphTargetNames.IsEmpty())
		{
			SetMorphTargetNames(MigratedMorphNames);
		}
	}

#endif // #if WITH_EDITOR
}

#if WITH_EDITORONLY_DATA
// Nanite cloth data version: in the derived data key of the meshes with clothing assets, and in the class schema for incremental cooks
static const TCHAR* const GNaniteClothDataVersion = TEXT("_NSKCLOTH_19");

// Nanite deformation data version: in the derived data key of the meshes built with it (BuildsNaniteDeformationData), and in the class
// schema for incremental cooks
static const TCHAR* const GNaniteDeformationDataVersion = TEXT("_NSKDEFORM_8");

// Read by the skeletal mesh build (SkeletalMeshBuilder.cpp) and part of the derived data key of the meshes built with deformation data
static TAutoConsoleVariable<int32> CVarNaniteDeformationUniqueUVs(
	TEXT("r.Nanite.Skinning.MorphTargets.UniqueUVs"),
	1,
	TEXT("How the build of a Nanite skeletal mesh with morph targets or Support Nanite Deformation picks the UV channel of the Nanite deformation atlas.\n")
	TEXT("0: UV channel 0 as it is.\n")
	TEXT("1: UV channel 0 when its triangles are inside 0-1 and don't overlap where the mesh deforms, a generated channel otherwise (default).\n")
	TEXT("2: Always a generated channel."),
	ECVF_ReadOnly);

void USkeletalMesh::AppendToClassSchema(FAppendToClassSchemaContext& Context)
{
	Super::AppendToClassSchema(Context);

	// Adding this invalidates skeletal mesh cook data when render data serialization changes
	const FString& DerivedDataVersion = GetSkeletalMeshDerivedDataVersion();
	Context.Update(*DerivedDataVersion, DerivedDataVersion.Len() * sizeof(**DerivedDataVersion));

	// Also let changes to Nanite builder version invalidate cook data, as it can invalidate a subset of meshes
	static const FString CachedNaniteVersion = Nanite::IBuilderModule::Get().GetVersionString();
	Context.Update(*CachedNaniteVersion, CachedNaniteVersion.Len() * sizeof(**CachedNaniteVersion));

	Context.Update(GNaniteClothDataVersion, FCString::Strlen(GNaniteClothDataVersion) * sizeof(TCHAR));
	Context.Update(GNaniteDeformationDataVersion, FCString::Strlen(GNaniteDeformationDataVersion) * sizeof(TCHAR));

	// One-time bootstrap token so incremental cooks populate per-instance BuildVersion cook dependencies
	// recorded in USkeletalMesh::OnCookEvent. Future per-BuildVersion bumps belong in GetBuildVersionKeySuffix.
	static const TCHAR* const GSkeletalMeshBuildVersionCookDepBootstrap = TEXT("SKBV_COOKDEP_1");
	Context.Update(GSkeletalMeshBuildVersionCookDepBootstrap, FCString::Strlen(GSkeletalMeshBuildVersionCookDepBootstrap) * sizeof(TCHAR));
}

#if WITH_EDITOR
// Per-BuildVersion DDC and incremental-cook key suffix. Use this if an issue was discovered for a specific
// build version that affects DDC-stored data that needs invalidating, but only for that build version.
// Both USkeletalMesh::BuildDerivedDataKey and HashSkeletalMeshBuildVersionForCook consume this function directly,
// so bumping a version's suffix here updates both the DDC key and incremental-cook invalidation together
// (affecting only meshes built with that ESkeletalMeshBuildVersion).
static FString GetBuildVersionKeySuffix(ESkeletalMeshBuildVersion InBuildVersion)
{
	if (InBuildVersion == ESkeletalMeshBuildVersion::Initial)
	{
		return FString();
	}

	const TCHAR* BumpSuffix = TEXT("");
	switch (InBuildVersion)
	{
	case ESkeletalMeshBuildVersion::DirectMeshDescriptionConversion:
		// Best to pick a series of random numbers to avoid an issue with fixes in branches landing on the
		// same bump suffix.
		BumpSuffix = TEXT("_a7a6a32b");
		break;
	default:
		break;
	}
	return FString::Printf(TEXT("_SKBV%d%s"), static_cast<int32>(InBuildVersion), BumpSuffix);
}

namespace UE::SkeletalMesh::Private
{
constexpr int32 SkeletalMeshBuildVersionForCookSchemaVersion = 1;

void HashSkeletalMeshBuildVersionForCook(FCbFieldViewIterator Args, UE::Cook::FCookDependencyContext& Context)
{
	FCbFieldViewIterator ArgField(Args);
	const int32 Version = (ArgField++).AsInt32();
	if (Version != SkeletalMeshBuildVersionForCookSchemaVersion)
	{
		Context.LogError(FString::Printf(TEXT("Unsupported version %d."), Version));
		return;
	}
	const ESkeletalMeshBuildVersion MeshBuildVersion = static_cast<ESkeletalMeshBuildVersion>((ArgField++).AsInt32());
	const FString KeySuffix = GetBuildVersionKeySuffix(MeshBuildVersion);
	Context.Update(*KeySuffix, KeySuffix.Len() * sizeof(TCHAR));
}

UE_COOK_DEPENDENCY_FUNCTION(HashSkeletalMeshBuildVersionForCook, HashSkeletalMeshBuildVersionForCook);

void RecordSkeletalMeshBuildVersionForCook(UE::Cook::FCookEventContext& CookContext, ESkeletalMeshBuildVersion MeshBuildVersion)
{
	FCbWriter Writer;
	Writer << SkeletalMeshBuildVersionForCookSchemaVersion;
	Writer << static_cast<int32>(MeshBuildVersion);
	CookContext.AddLoadBuildDependency(UE::Cook::FCookDependency::Function(
		UE_COOK_DEPENDENCY_FUNCTION_CALL(HashSkeletalMeshBuildVersionForCook), Writer.Save()));
}
} // namespace UE::SkeletalMesh::Private

void USkeletalMesh::OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext)
{
	Super::OnCookEvent(CookEvent, CookContext);
	if (CookEvent == UE::Cook::ECookEvent::PlatformCookDependencies && CookContext.IsCooking())
	{
		UE::SkeletalMesh::Private::RecordSkeletalMeshBuildVersionForCook(CookContext, BuildVersion);

		// The derived data of these meshes depends on a console variable (see the Nanite deformation data version)
		if (BuildsNaniteDeformationData())
		{
			CookContext.AddLoadBuildDependency(UE::Cook::FCookDependency::ConsoleVariable(TEXTVIEW("r.Nanite.Skinning.MorphTargets.UniqueUVs")));
		}
	}
}
#endif // WITH_EDITOR

void USkeletalMesh::DeclareConstructClasses(TArray<FTopLevelAssetPath>& OutConstructClasses, const UClass* SpecificSubclass)
{
	Super::DeclareConstructClasses(OutConstructClasses, SpecificSubclass);

	OutConstructClasses.Add(FTopLevelAssetPath(USkeletalMeshEditorData::StaticClass()));
}
#endif

void USkeletalMesh::PostLoad()
{
	LLM_SCOPE(ELLMTag::SkeletalMesh);
	
	// Rebuild the ref skeleton to match the skeleton
	if (USkeleton* Skeleton = GetPartial<FSkeletalMeshEngineData>().GetSkeleton())
	{
		Skeleton->ConditionalPostLoad();

		constexpr bool bRebuildNameMap = false;
		USkeleton::RebuildRefSkeleton(GetRefSkeleton(), Skeleton, bRebuildNameMap);
	}
	
	Super::PostLoad();
}

#if WITH_EDITOR
void USkeletalMesh::PrepareDerivedDataForActiveTargetPlatforms()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(USkeletalMesh::PrepareDerivedDataForActiveTargetPlatforms);

	ITargetPlatformManagerModule& TargetPlatformManager = GetTargetPlatformManagerRef();
	ITargetPlatform* RunningPlatform = TargetPlatformManager.GetRunningTargetPlatform();
	const TArray<ITargetPlatform*>& TargetPlatforms = TargetPlatformManager.GetActiveTargetPlatforms();
	for (int32 PlatformIndex = 0; PlatformIndex < TargetPlatforms.Num(); ++PlatformIndex)
	{
		ITargetPlatform* Platform = TargetPlatforms[PlatformIndex];
		if (Platform != RunningPlatform)
		{
			// Make sure to cache platform data so it doesn't happen lazily during serialization of the skeletal mesh
			constexpr bool bIsSerializeSaving = false;
			::GetPlatformSkeletalMeshRenderData(this, Platform, bIsSerializeSaving);
		}
	}
}
#endif

void USkeletalMesh::ExecutePostLoadInternal(FSkinnedAssetPostLoadContext& Context)
{
#if WITH_EDITOR
	TRACE_CPUPROFILER_EVENT_SCOPE(USkeletalMesh::ExecutePostLoadInternal);

	// This scope allows us to use any locked properties without causing stalls
	FSkinnedAssetAsyncBuildScope AsyncBuildScope(this);

	// If loading older skeletal meshes, copy over the old LOD info into the source models, since source models are now the ground truth for LOD info.
	if (!LODInfo_DEPRECATED.IsEmpty())
	{
		// Ensure we have source model storage that matches the number of LODs defined on this mesh since we're not doing any translation from
		// old models. 
		SetNumSourceModels(LODInfo_DEPRECATED.Num());

		for (int32 LODIndex = 0; LODIndex < LODInfo_DEPRECATED.Num(); LODIndex++)
		{
			FSkeletalMeshLODInfo& TargetLODInfo = GetSourceModel(LODIndex);
			TargetLODInfo = LODInfo_DEPRECATED[LODIndex];
		}
		
		// Clean out the old LOD info to ensure no-one mistakenly does anything with it.
		LODInfo_DEPRECATED.Empty();
	}

	if (!GetOutermost()->bIsCookedForEditor)
	{
		GetPartial<FSkeletalMeshBuildData>().RemoveLegacyClothingSections();

		GetPartial<FSkeletalMeshBuildData>().UpdateGenerateUpToData();

		PostLoadValidateUserSectionData();

		// Fixup missing material slot names and import slot names, so that mesh editing 
		// preserves material assignments.
		IMeshUtilities* MeshUtilities = FModuleManager::Get().LoadModulePtr<IMeshUtilities>("MeshUtilities");
		if (MeshUtilities)
		{
			MeshUtilities->FixupMaterialSlotNames(this);
		}

		PostLoadRecoverConvertLODModelsToMeshDescription();		

		PostLoadVerifyAndFixBadTangent();
		
		if (GetResourceForRendering() == nullptr)
		{
			CacheDerivedData(&Context);
			Context.bHasCachedDerivedData = true;
		}

		// Additionally cache derived data for any other platforms we care about.
		PrepareDerivedDataForActiveTargetPlatforms();
	}
	else
	{
		// Make sure that we have empty bulk data objects for each fo the source models, since
		// the source models assume that the bulk data objects are always present, even if they
		// contain nothing.
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		for (FSkeletalMeshSourceModel& SourceModel: SourceModels)
		{
			SourceModel.Initialize(this);
		}
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	// check the MinLOD values are all within range
	FPerQualityLevelInt QualityLocalMinLOD;
	FPerPlatformInt LocalMinLOD;
	int32 MinAvailableLOD = INDEX_NONE;
	TArray<TPair<int32, FName>> InvalidMinLODs;
	CheckForValidMinLODs(QualityLocalMinLOD, LocalMinLOD, MinAvailableLOD, InvalidMinLODs);
	if (InvalidMinLODs.Num())
	{
		if (IsMinLodQualityLevelEnable())
		{
			SetQualityLevelMinLod(QualityLocalMinLOD);
		}
		else
		{
			SetMinLod(LocalMinLOD);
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
				UE_ASSET_LOG(LogSkeletalMesh, Warning, this, TEXT("%s"), *MinLODError.ToString());
			}
		}
		else
		{
			TSharedRef<FUObjectToken> TokenRef = FUObjectToken::Create(this);
			Async(EAsyncExecution::TaskGraphMainThread,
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


#endif // WITH_EDITOR
}

void USkeletalMesh::FinishPostLoadInternal(FSkinnedAssetPostLoadContext& Context)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(USkeletalMesh::FinishPostLoadInternal);
	
#if WITH_EDITOR

	// This scope allows us to use any locked properties without causing stalls
	FSkinnedAssetAsyncBuildScope AsyncBuildScope(this);

	//Make sure unused cloth are unbind
	FSkeletalMeshEngineData& EngineData = GetPartial<FSkeletalMeshEngineData>();
	if (EngineData.GetMeshClothingAssets().Num() > 0)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(UnbindUnusedCloths);

		TArray<UClothingAssetBase*> InUsedClothingAssets;
		EngineData.GetClothingAssetsInUse(InUsedClothingAssets);
		//Look if we have some cloth binding to unbind
		for (UClothingAssetBase* MeshClothingAsset : EngineData.GetMeshClothingAssets())
		{
			if (MeshClothingAsset == nullptr)
			{
				continue;
			}
			bool bFound = false;
			for (UClothingAssetBase* UsedMeshClothingAsset : InUsedClothingAssets)
			{
				if (UsedMeshClothingAsset->GetAssetGuid() == MeshClothingAsset->GetAssetGuid())
				{
					bFound = true;
					break;
				}
			}
			if (!bFound)
			{
				//No post edit change and no reregister, we just prevent the inner scope to call postedit change and reregister
				FScopedSkeletalMeshPostEditChange ScopedPostEditChange(this, false, false);
				//Make sure the asset is unbind, some old code path was allowing to have bind cloth asset not present in the imported model.
				//The old inline reduction code was not rebinding the cloth asset nor unbind it.
				MeshClothingAsset->UnbindFromSkeletalMesh(this, INDEX_NONE, INDEX_NONE);
			}
		}
	}
#endif // WITH_EDITOR

#if WITH_EDITORONLY_DATA
	if (GetLinkerCustomVersion(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::FixedMeshUVDensity)
	{
		UpdateUVChannelData(true);
	}
#endif // WITH_EDITOR

#if WITH_EDITOR
	ApplyFinishBuildInternalData(&Context);
#endif
	// should do this before InitResources.
	InitMorphTargets();

	// initialize rendering resources
	if (FApp::CanEverRender())
	{
		InitResources();
	}
	else
	{
		// Update any missing data when cooking.
		UpdateUVChannelData(false);
	}

	// Serialize normally calculates the matrices already, which makes this call a no-op.
	CalculateInvRefMatrices();

	// Bounds have been loaded - apply extensions.
	CalculateExtendedBounds();

#if WITH_EDITORONLY_DATA
	if (GetRequiresLODScreenSizeConversion() || GetRequiresLODHysteresisConversion())
	{
		// Convert screen area to screen size
		ConvertLegacyLODScreenSize();
	}
#endif

	SetHasActiveClothingAssets(ComputeActiveClothingAssets());

#if WITH_EDITOR
	if (GetLinkerCustomVersion(FNiagaraObjectVersion::GUID) < FNiagaraObjectVersion::SkeletalMeshVertexSampling)
	{
		GetSamplingInfoInternal().BuildRegions(this);
		GetSamplingInfoInternal().BuildWholeMesh(this);
	}
#endif

#if !WITH_EDITOR
	GetPartial<FSkeletalMeshEngineData>().RebuildSocketMap();
#endif // !WITH_EDITOR

#if WITH_EDITORONLY_DATA
	FPerPlatformInt PerPlatformData = GetMinLod();
	FPerQualityLevelInt PerQualityLevelData = GetQualityLevelMinLod();

	// Convert PerPlatForm data to PerQuality if perQuality data have not been serialized.
	// Also test default value, since PerPLatformData can have Default !=0 and no PerPlaform data overrides.
	bool bConvertMinLODData = (PerQualityLevelData.PerQuality.Num() == 0 && PerQualityLevelData.Default == 0) && (PerPlatformData.PerPlatform.Num() != 0 || PerPlatformData.Default != 0);

	if (GEngine && GEngine->UseSkeletalMeshMinLODPerQualityLevels && bConvertMinLODData)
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

					QualityLevels = QualityLevelProperty::PerPlatformOverrideMapping(PlatformEntry, this);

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
			SetQualityLevelMinLod(PerQualityLevelData);
		}
	}
#endif

	ReleaseAsyncProperty();
#if WITH_EDITOR
	if (Context.bHasCachedDerivedData)
	{
		//We must call PostMeshCached after:
		// - The async properties are release
		// - The init resource is done
		PostMeshCached.Broadcast(this);
	}
#endif //WITH_EDITOR
}

#if WITH_EDITORONLY_DATA

void USkeletalMesh::RebuildRefSkeletonNameToIndexMap()
{
	TArray<FBoneIndexType> DuplicateBones;
	// Make sure we have no duplicate bones. Some content got corrupted somehow. :(
	GetRefSkeleton().RemoveDuplicateBones(GetFName(), USkeleton::GetDerivedBones(GetPartial<FSkeletalMeshEngineData>().GetSkeleton()), DuplicateBones);

	// If we have removed any duplicate bones, we need to fix up any broken LODs as well.
	// Each index is the one the bone had after the removals before it, so the lists have to be fixed up in the same order.
	for (int32 Index = 0; Index < DuplicateBones.Num(); Index++)
	{
		const FBoneIndexType& DuplicateBoneIndex = DuplicateBones[Index];
		for (FSkeletalMeshLODModel& LODModel: GetImportedModel()->LODModels)
		{
			int32 FoundIndex;
			if (LODModel.RequiredBones.Find(DuplicateBoneIndex, FoundIndex))
			{
				LODModel.RequiredBones.RemoveAt(FoundIndex, 1);
				// we need to shift indices of the remaining bones.
				for (int32 BoneIndex = FoundIndex; BoneIndex < LODModel.RequiredBones.Num(); BoneIndex++)
				{
					LODModel.RequiredBones[BoneIndex] = LODModel.RequiredBones[BoneIndex] - 1;
				}
			}
			
			if (LODModel.ActiveBoneIndices.Find(DuplicateBoneIndex, FoundIndex))
			{
				LODModel.ActiveBoneIndices.RemoveAt(FoundIndex, 1);
				// we need to shift indices of the remaining bones.
				for (int32 BoneIndex = FoundIndex; BoneIndex < LODModel.ActiveBoneIndices.Num(); BoneIndex++)
				{
					LODModel.ActiveBoneIndices[BoneIndex] = LODModel.ActiveBoneIndices[BoneIndex] - 1;
				}
			}
		}
	}

	// The model was hashed when it was loaded, before this repair. Hash it again, so that the derived data key follows the repaired bones.
	if (!DuplicateBones.IsEmpty())
	{
		GetImportedModel()->GenerateGUIDFromHash(this);
	}

	// Rebuild name table.
	GetRefSkeleton().RebuildNameToIndexMap();
}

#endif


void USkeletalMesh::GetAssetRegistryTags(FAssetRegistryTagsContext Context) const
{
#if WITH_EDITOR
	// Avoid accessing properties being compiled, this function will get called again after compilation is finished.
	if (IsCompiling())
	{
		IAssetRegistry* AssetRegistry = IAssetRegistry::Get();
		if (AssetRegistry)
		{
			FAssetData AssetData = AssetRegistry->GetAssetByObjectPath(FSoftObjectPath(this), true /* bIncludeOnlyOnDiskAssets */);
			AssetData.EnumerateTags([&Context](const TPair<FName, FAssetTagValueRef>& Pair)
				{
					Context.AddTag(FAssetRegistryTag(Pair.Key, Pair.Value.GetStorageString(), FAssetRegistryTag::TT_Alphabetical));
				});
		}
		return;
	}
#endif

	int32 NumTriangles = 0;
	int32 NumVertices = 0;
	FSkeletalMeshRenderData* SkelMeshRenderData = GetResourceForRendering();
	if (SkelMeshRenderData && SkelMeshRenderData->LODRenderData.Num() > 0)
	{
		const FSkeletalMeshLODRenderData& LODData = SkelMeshRenderData->LODRenderData[0];
		NumTriangles = LODData.GetTotalFaces();
		NumVertices = LODData.GetNumVertices();
	}

#if WITH_EDITORONLY_DATA
	const FSkeletalMeshEngineData& EngineData = GetPartial<FSkeletalMeshEngineData>();
	uint64 PhysicsSize = 0;

	if (UBodySetup* MeshBodySetup = EngineData.GetBodySetup())
	{
		FResourceSizeEx EstimatedSize(EResourceSizeMode::EstimatedTotal);
		MeshBodySetup->GetResourceSizeEx(EstimatedSize);
		PhysicsSize = EstimatedSize.GetTotalMemoryBytes();
	}

	if (UPhysicsAsset* PhysAssetSetup = EngineData.GetPhysicsAsset())
	{
		FResourceSizeEx EstimatedSize(EResourceSizeMode::EstimatedTotal);
		PhysAssetSetup->GetResourceSizeEx(EstimatedSize);
		PhysicsSize += EstimatedSize.GetTotalMemoryBytes();
	}
	Context.AddTag(FAssetRegistryTag("PhysicsSize", FString::Printf(TEXT("%llu"), PhysicsSize), FAssetRegistryTag::TT_Numerical, FAssetRegistryTag::TD_Memory));
#endif
	
	const int32 NumLODs = GetLODNum();

	int32 NumNaniteTriangles = GetNumNaniteTriangles();
	int32 NumNaniteVertices = GetNumNaniteVertices();

	uint64 EstimatedCompressedSize = 0;
	uint64 EstimatedNaniteCompressedSize = 0;
#if WITH_EDITORONLY_DATA && 0 // TODO: Nanite-Skinning
	if (GetResourceForRendering())
	{
		EstimatedCompressedSize = (int32)GetResourceForRendering()->EstimatedCompressedSize;
		EstimatedNaniteCompressedSize = (int32)GetResourceForRendering()->EstimatedNaniteTotalCompressedSize;
	}
#endif

#if WITH_EDITORONLY_DATA
	Context.AddTag(FAssetRegistryTag("NaniteEnabled", IsNaniteEnabled() ? TEXT("True") : TEXT("False"), FAssetRegistryTag::TT_Alphabetical));
#endif

	Context.AddTag(FAssetRegistryTag("NaniteTriangles", FString::FromInt(NumNaniteTriangles), FAssetRegistryTag::TT_Numerical));
	Context.AddTag(FAssetRegistryTag("NaniteVertices", FString::FromInt(NumNaniteVertices), FAssetRegistryTag::TT_Numerical));
	Context.AddTag(FAssetRegistryTag("Vertices", FString::FromInt(NumVertices), FAssetRegistryTag::TT_Numerical));
	Context.AddTag(FAssetRegistryTag("Triangles", FString::FromInt(NumTriangles), FAssetRegistryTag::TT_Numerical));
	Context.AddTag(FAssetRegistryTag("LODs", FString::FromInt(NumLODs), FAssetRegistryTag::TT_Numerical));
	Context.AddTag(FAssetRegistryTag("Bones", FString::FromInt(GetRefSkeleton().GetRawBoneNum()), FAssetRegistryTag::TT_Numerical));
	Context.AddTag(FAssetRegistryTag("MorphTargets", FString::FromInt(GetNumMorphTargets()), FAssetRegistryTag::TT_Numerical));
	Context.AddTag(FAssetRegistryTag("SkinWeightProfiles", FString::FromInt(GetSkinWeightProfiles().Num()), FAssetRegistryTag::TT_Numerical));
	Context.AddTag(FAssetRegistryTag("EstTotalCompressedSize", FString::Printf(TEXT("%llu"), EstimatedCompressedSize), FAssetRegistryTag::TT_Numerical, FAssetRegistryTag::TD_Memory));
	Context.AddTag(FAssetRegistryTag("EstNaniteCompressedSize", FString::Printf(TEXT("%llu"), EstimatedNaniteCompressedSize), FAssetRegistryTag::TT_Numerical, FAssetRegistryTag::TD_Memory));
	Context.AddTag(FAssetRegistryTag(GetMaterialsMemberName(), ExportSkeletalMaterialsInfo(), FAssetRegistryTag::TT_Hidden));

#if WITH_EDITORONLY_DATA
	if (UAssetImportData* AssetImportData = EngineData.GetAssetImportData())
	{
		Context.AddTag( FAssetRegistryTag(SourceFileTagName(), AssetImportData->GetSourceData().ToJson(), FAssetRegistryTag::TT_Hidden) );
#if WITH_EDITOR
		AssetImportData->AppendAssetRegistryTags(Context);
#endif
	}

	FString MaxBoneInfluencesString;
	if (GetImportedModel())
	{
		// Find the LOD with the highest maximum bone influences
		//
		// This will be nullptr if LODModels is empty
		const FSkeletalMeshLODModel* MaxBoneInfluencesLODModel = Algo::MaxElementBy(GetImportedModel()->LODModels, &FSkeletalMeshLODModel::GetMaxBoneInfluences);

		if (MaxBoneInfluencesLODModel)
		{
			// Note: the max bone influences value may be affected by project settings such as r.GPUSkin.UnlimitedBoneInfluences.
			MaxBoneInfluencesString = FString::FromInt(MaxBoneInfluencesLODModel->GetMaxBoneInfluences());
		}
	}

	// The tag must be added unconditionally, because some code calls this function on the CDO to find out what
	// tags are available.
	Context.AddTag(FAssetRegistryTag("MaxBoneInfluences", MaxBoneInfluencesString, FAssetRegistryTag::TT_Numerical));

	// Expose morph target names to the asset registry
	{
		TStringBuilder<256> MorphNamesBuilder;
		MorphNamesBuilder.Append(MorphNamesTagDelimiter);

		for (const FName MorphTargetName : GetMorphTargetNames())
		{
			if (MorphTargetName == NAME_None)
			{
				continue;
			}
			MorphTargetName.AppendString(MorphNamesBuilder);
			MorphNamesBuilder.Append(MorphNamesTagDelimiter);
		}

		Context.AddTag(FAssetRegistryTag(MorphNamesTag, MorphNamesBuilder.ToString(), FAssetRegistryTag::TT_Hidden));
	}

	// Expose material scalar params (these can be driven by curves)
	{
		TStringBuilder<256> MaterialParamNamesBuilder;
		MaterialParamNamesBuilder.Append(MaterialParamNamesTagDelimiter);

		for (const FSkeletalMaterial& SkeletalMaterial : GetMaterials())
		{
			UMaterial* Material = (SkeletalMaterial.MaterialInterface != nullptr) ? SkeletalMaterial.MaterialInterface->GetMaterial() : nullptr;
			if (Material)
			{
				TArray<FMaterialParameterInfo> OutParameterInfo;
				TArray<FGuid> OutParameterIds;
				SkeletalMaterial.MaterialInterface->GetAllScalarParameterInfo(OutParameterInfo, OutParameterIds);

				for (const FMaterialParameterInfo& MaterialParameterInfo : OutParameterInfo)
				{
					MaterialParameterInfo.Name.AppendString(MaterialParamNamesBuilder);
					MaterialParamNamesBuilder.Append(MorphNamesTagDelimiter);
				}
			}
		}

		Context.AddTag(FAssetRegistryTag(MaterialParamNamesTag, MaterialParamNamesBuilder.ToString(), FAssetRegistryTag::TT_Hidden));
	}

	// Allow asset user data to output tags
	for(UAssetUserData* AssetUserDataItem : *GetAssetUserDataArray())
	{
		if(AssetUserDataItem)
		{
			AssetUserDataItem->GetAssetRegistryTags(Context);
		}
	}
#endif // WITH_EDITORONLY_DATA
	
	Super::GetAssetRegistryTags(Context);
}

#if WITH_EDITOR
void USkeletalMesh::GetAssetRegistryTagMetadata(TMap<FName, FAssetRegistryTagMetadata>& OutMetadata) const
{
	Super::GetAssetRegistryTagMetadata(OutMetadata);

	OutMetadata.Add("NaniteEnabled",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("USkeletalMesh", "NaniteEnabled_Label", "Nanite Enabled"))
		);

	OutMetadata.Add("NaniteTriangles",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("USkeletalMesh", "NaniteTriangles_Label", "Nanite Triangles"))
		);

	OutMetadata.Add("NaniteVertices",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("USkeletalMesh", "NaniteVertices_Label", "Nanite Vertices"))
		);

	OutMetadata.Add("Vertices",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("USkeletalMesh", "Vertices_Label", "Vertices"))
		);

	OutMetadata.Add("Triangles",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("USkeletalMesh", "Triangles_Label", "Triangles"))
		);

	OutMetadata.Add("LODs",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("USkeletalMesh", "LODs_Label", "LODs"))
		);

	OutMetadata.Add("Bones",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("USkeletalMesh", "Bones_Label", "Bones"))
		);

	OutMetadata.Add("MorphTargets",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("USkeletalMesh", "MorphTargets_Label", "Morph Targets"))
		);

	OutMetadata.Add("SkinWeightProfiles",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("USkeletalMesh", "SkinWeightProfiles_Label", "Skin Weight Profiles"))
		);

	OutMetadata.Add("EstTotalCompressedSize",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("USkeletalMesh", "EstTotalCompressedSize_Label", "Estimated Total Compressed Size"))
		);

	OutMetadata.Add("EstNaniteCompressedSize",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("USkeletalMesh", "EstNaniteCompressedSize_Label", "Estimated Nanite Compressed Size"))
		);

	OutMetadata.Add("MaxBoneInfluences",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("USkeletalMesh", "MaxBoneInfluences_Label", "Max Bone Influences"))
		);

	OutMetadata.Add("PhysicsSize",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("USkeletalMesh", "PhysicsSize_Label", "Physics Size"))
		);

	OutMetadata.Add("PhysicsAsset",
		FAssetRegistryTagMetadata()
			.SetDisplayName(NSLOCTEXT("USkeletalMesh", "PhysicsAsset_Label", "Physics Asset"))
			.SetImportantValue(TEXT("None"))
		);
}
#endif

void USkeletalMesh::DebugVerifySkeletalMeshLOD()
{
	// if LOD do not have displayfactor set up correctly
	const int32 NumLODs = GetLODNum();
	if (NumLODs > 1)
	{
		for(int32 LODIndex = 1; LODIndex < NumLODs; LODIndex++)
		{
			const float DefaultScreenSize = GetLODInfo(LODIndex)->ScreenSize.Default;
			if (DefaultScreenSize <= 0.1f)
			{
				// too small
				UE_LOGF(LogSkeletalMesh, Warning, "SkelMeshLOD (%ls) : ScreenSize for LOD %d may be too small (%0.5f)", *GetPathName(), LODIndex, DefaultScreenSize);
			}
		}
	}
	else
	{
		// no LODInfo
		UE_LOGF(LogSkeletalMesh, Warning, "SkelMeshLOD (%ls) : LOD does not exist", *GetPathName());
	}
}

void USkeletalMesh::InitMorphTargetsAndRebuildRenderData()
{
#if WITH_EDITOR
	FScopedSkeletalMeshPostEditChange ScopedPostEditChange(this);
#endif
	
	// need to refresh the map
	InitMorphTargets();

	if (IsInGameThread())
	{
		MarkPackageDirty();
		RefreshComponentMorphTargets();
	}
}

void USkeletalMesh::RefreshComponentMorphTargets()
{
	for (TObjectIterator<USkeletalMeshComponent> It; It; ++It)
	{
		if (It->GetSkeletalMeshAsset() == this)
		{
			It->RefreshMorphTargets();
		}
	}
}

void USkeletalMesh::UnregisterAllMorphTarget()
{
#if WITH_EDITOR
	if (FSkeletalMeshModel* SkelMeshModel = GetImportedModel())
	{
		for (int32 LODIndex = 0; LODIndex < SkelMeshModel->LODModels.Num(); ++LODIndex)
		{
			SkelMeshModel->LODModels[LODIndex].MorphTargets.Empty();
		}
	}
#endif
	SetMorphTargetNames({});
	InitMorphTargetsAndRebuildRenderData();
}

void USkeletalMesh::RebuildMorphTargetIndexMap()
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MorphTargetNames, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	TMap<FName, int32>& IndexMap = GetMorphTargetIndexMap();
	IndexMap.Empty(MorphTargetNames.Num());

	for (int32 Index = 0; Index < MorphTargetNames.Num(); ++Index)
	{
		const FName ShapeName = MorphTargetNames[Index];
		if (ShapeName != NAME_None && !IndexMap.Contains(ShapeName))
		{
			IndexMap.Add(ShapeName, Index);
		}
	}
}

TConstArrayView<FName> USkeletalMesh::GetMorphTargetNames() const
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MorphTargetNames, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	return MorphTargetNames;
}

int32 USkeletalMesh::GetNumMorphTargets() const
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MorphTargetNames, ESkinnedAssetAsyncPropertyLockType::ReadOnly);
	return MorphTargetNames.Num();
}

int32 USkeletalMesh::FindMorphTargetIndex(FName MorphTargetName) const
{
	if (MorphTargetName != NAME_None)
	{
		if (const int32* Found = GetMorphTargetIndexMap().Find(MorphTargetName))
		{
			return *Found;
		}
	}

	return INDEX_NONE;
}

void USkeletalMesh::SetMorphTargetNames(TConstArrayView<FName> InMorphTargetNames)
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MorphTargetNames);
	MorphTargetNames.Reset(InMorphTargetNames.Num());
	TSet<FName> SeenNames;
	SeenNames.Reserve(InMorphTargetNames.Num());
	for (const FName MorphName : InMorphTargetNames)
	{
		if (MorphName != NAME_None && !SeenNames.Contains(MorphName))
		{
			SeenNames.Add(MorphName);
			MorphTargetNames.Add(MorphName);
		}
	}
#if WITH_EDITOR
	if (FSkeletalMeshModel* SkelMeshModel = GetImportedModel())
	{
		for (FSkeletalMeshLODModel& LODModel : SkelMeshModel->LODModels)
		{
			for (TMap<FName, FMorphTargetLODModel>::TIterator It = LODModel.MorphTargets.CreateIterator(); It; ++It)
			{
				if (!SeenNames.Contains(It.Key()))
				{
					It.RemoveCurrent();
				}
			}
		}
	}
#endif
	RebuildMorphTargetIndexMap();
	if (IsInGameThread() && !IsCompiling())
	{
		if (FSkeletalMeshRenderData* CurrentRenderData = GetResourceForRendering())
		{
			if (!CurrentRenderData->IsInitialized())
			{
				for (int32 LODIndex = 0; LODIndex < CurrentRenderData->LODRenderData.Num(); ++LODIndex)
				{
#if WITH_EDITOR
					UE::SkeletalMeshRenderData::SyncMorphTargetMetadata(CurrentRenderData->LODRenderData[LODIndex], *this, LODIndex);
#else
					CurrentRenderData->LODRenderData[LODIndex].MorphTargetMetadata.Reset();
#endif
				}
			}
		}
	}
}

void USkeletalMesh::InitMorphTargets(bool bInKeepEmptyMorphTargets)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(USkeletalMesh::InitMorphTargets);
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::MorphTargetNames);

#if WITH_EDITOR
	if (GetImportedModel() != nullptr)
	{
		GetPartial<FSkeletalMeshBuildData>().RebuildMorphTargetNamesFromLODModels(bInKeepEmptyMorphTargets);
		return;
	}
#endif

	RebuildMorphTargetIndexMap();
}

FMatrix USkeletalMesh::GetRefPoseMatrix( int32 BoneIndex ) const
{
 	check( BoneIndex >= 0 && BoneIndex < GetRefSkeleton().GetRawBoneNum() );
	FTransform BoneTransform = GetRefSkeleton().GetRawRefBonePose()[BoneIndex];
	// Make sure quaternion is normalized!
	BoneTransform.NormalizeRotation();
	return BoneTransform.ToMatrixWithScale();
}

FMatrix USkeletalMesh::GetComposedRefPoseMatrix( FName InBoneName ) const
{
	FMatrix LocalPose( FMatrix::Identity );

	if ( InBoneName != NAME_None )
	{
		int32 BoneIndex = GetRefSkeleton().FindBoneIndex(InBoneName);
		if (BoneIndex != INDEX_NONE)
		{
			return GetComposedRefPoseMatrix(BoneIndex);
		}
		else
		{
			USkeletalMeshSocket const* Socket = GetPartial<FSkeletalMeshEngineData>().FindSocket(InBoneName);

			if(Socket != nullptr)
			{
				BoneIndex = GetRefSkeleton().FindBoneIndex(Socket->BoneName);

				if(BoneIndex != INDEX_NONE)
				{
					const FRotationTranslationMatrix SocketMatrix(Socket->RelativeRotation, Socket->RelativeLocation);
					LocalPose = SocketMatrix * GetComposedRefPoseMatrix(BoneIndex);
				}
			}
		}
	}

	return LocalPose;
}

FMatrix USkeletalMesh::GetComposedRefPoseMatrix(int32 InBoneIndex) const
{
	return GetCachedComposedRefPoseMatrices()[InBoneIndex];
}

#if WITH_EDITORONLY_DATA
void USkeletalMesh::MoveDeprecatedShadowFlagToMaterials()
{
	// First, the easy case where there's no LOD info (in which case, default to true!)
	const int32 NumLODs = GetLODNum();
	if (NumLODs == 0)
	{
		for (FSkeletalMaterial& Material: GetMaterials())
		{
			Material.bEnableShadowCasting_DEPRECATED = true;
		}
		return;
	}
	
	TArray<bool> PerLodShadowFlags;
	bool bDifferenceFound = false;

	// Second, detect whether the shadow casting flag is the same for all sections of all lods
	for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
	{
		const FSkeletalMeshLODInfo& MeshLODInfo = *GetLODInfo(LODIndex);
		if ( MeshLODInfo.bEnableShadowCasting_DEPRECATED.Num() )
		{
			PerLodShadowFlags.Add( MeshLODInfo.bEnableShadowCasting_DEPRECATED[0] );
		}

		if ( !AreAllFlagsIdentical( MeshLODInfo.bEnableShadowCasting_DEPRECATED ) )
		{
			// We found a difference in the sections of this LOD!
			bDifferenceFound = true;
			break;
		}
	}

	if ( !bDifferenceFound && !AreAllFlagsIdentical( PerLodShadowFlags ) )
	{
		// Difference between LODs
		bDifferenceFound = true;
	}

	if ( !bDifferenceFound )
	{
		// All the same, so just copy the shadow casting flag to all materials
		for (FSkeletalMaterial& Material: GetMaterials())
		{
			Material.bEnableShadowCasting_DEPRECATED = PerLodShadowFlags.Num() ? PerLodShadowFlags[0] : true;
		}
	}
	else
	{
		FSkeletalMeshModel* Resource = GetImportedModel();
		check( Resource->LODModels.Num() == NumLODs );

		TArray<FSkeletalMaterial> NewMaterialArray;
		TArray<FSkeletalMaterial>& CurrentMaterials = GetMaterials();

		// There was a difference, so we need to build a new material list which has all the combinations of UMaterialInterface and shadow casting flag required
		for ( int32 LODIndex = 0; LODIndex < Resource->LODModels.Num(); ++LODIndex )
		{
			const TArray<bool>& EnableShadowCasting = GetLODInfo(LODIndex)->bEnableShadowCasting_DEPRECATED;
			check(Resource->LODModels[LODIndex].Sections.Num() == EnableShadowCasting.Num());

			for ( int32 SectionIndex = 0; SectionIndex < Resource->LODModels[LODIndex].Sections.Num(); ++SectionIndex )
			{
				NewMaterialArray.Add( FSkeletalMaterial(CurrentMaterials[ Resource->LODModels[LODIndex].Sections[SectionIndex].MaterialIndex ].MaterialInterface, EnableShadowCasting[SectionIndex], false, NAME_None, NAME_None ) );
			}
		}

		// Reassign the materials array to the new one
		SetMaterials(NewMaterialArray);
		int32 NewIndex = 0;

		// Remap the existing LODModels to point at the correct new material index
		for ( int32 LODIndex = 0; LODIndex < Resource->LODModels.Num(); ++LODIndex )
		{
			check( Resource->LODModels[LODIndex].Sections.Num() == GetLODInfo(LODIndex)->bEnableShadowCasting_DEPRECATED.Num() );

			for ( int32 SectionIndex = 0; SectionIndex < Resource->LODModels[LODIndex].Sections.Num(); ++SectionIndex )
			{
				Resource->LODModels[LODIndex].Sections[SectionIndex].MaterialIndex = NewIndex;
				++NewIndex;
			}
		}
	}
}

void USkeletalMesh::MoveMaterialFlagsToSections()
{
	//No LOD we cant set the value
	if (GetLODNum() == 0)
	{
		return;
	}

	TArray<FSkeletalMaterial>& CurrentMaterials = GetMaterials();
	for (FSkeletalMeshLODModel &StaticLODModel : GetImportedModel()->LODModels)
	{
		for (int32 SectionIndex = 0; SectionIndex < StaticLODModel.Sections.Num(); ++SectionIndex)
		{
			FSkelMeshSection &Section = StaticLODModel.Sections[SectionIndex];
			//Prior to FEditorObjectVersion::RefactorMeshEditorMaterials Material index match section index
			if (CurrentMaterials.IsValidIndex(SectionIndex))
			{
				Section.bCastShadow = CurrentMaterials[SectionIndex].bEnableShadowCasting_DEPRECATED;

				Section.bRecomputeTangent = CurrentMaterials[SectionIndex].bRecomputeTangent_DEPRECATED;
			}
			else
			{
				//Default cast shadow to true this is a fail safe code path it should not go here if the data
				//is valid
				Section.bCastShadow = true;
				//Recompute tangent is serialize prior to FEditorObjectVersion::RefactorMeshEditorMaterials
				// We just keep the serialize value
			}
		}
	}
}
#endif // WITH_EDITORONLY_DATA

bool USkeletalMesh::AreAllFlagsIdentical( const TArray<bool>& BoolArray ) const
{
	if ( BoolArray.Num() == 0 )
	{
		return true;
	}

	for ( int32 i = 0; i < BoolArray.Num() - 1; ++i )
	{
		if ( BoolArray[i] != BoolArray[i + 1] )
		{
			return false;
		}
	}

	return true;
}

void USkeletalMesh::AllocateResourceForRendering()
{
	SetSkeletalMeshRenderData(MakeUnique<FSkeletalMeshRenderData>());
}

#if WITH_EDITOR
void USkeletalMesh::InvalidateDeriveDataCacheGUID()
{
	// Create new DDC guid
	GetImportedModel()->GenerateNewGUID();
}

namespace InternalSkeletalMeshHelper
{
	/**
	 * We want to recreate the LODMaterialMap correctly. The hypothesis is the original section will always be the same when we build the skeletalmesh
	 * Max GPU bone per section which drive the chunking which can generate different number of section but the number of original section will always be the same.
	 * So we simply reset the LODMaterialMap and rebuild it with the backup we took before building the skeletalmesh.
	 */
	void CreateLodMaterialMapBackup(const USkeletalMesh* SkeletalMesh, TMap<int32, TArray<int16>>& BackupSectionsPerLOD)
	{
		if (!ensure(SkeletalMesh != nullptr))
		{
			return;
		}
		BackupSectionsPerLOD.Reset();
		const FSkeletalMeshModel* ImportedModel = SkeletalMesh->GetImportedModel();
		if (!ImportedModel)
		{
			return;
		}
		//Create the backup
		for (int32 LODIndex = 0; LODIndex < SkeletalMesh->GetLODNum(); ++LODIndex)
		{
			const FSkeletalMeshLODInfo* LODInfoEntry = SkeletalMesh->GetLODInfo(LODIndex);
			//Do not backup/restore LODMaterialMap if...
			if (!ImportedModel->LODModels.IsValidIndex(LODIndex)
				|| LODInfoEntry == nullptr
				|| LODInfoEntry->LODMaterialMap.Num() == 0 //If there is no LODMaterialMap we have nothing to backup
				|| SkeletalMesh->IsReductionActive(LODIndex) //Reduction will manage the LODMaterialMap, avoid backup restore
				|| !SkeletalMesh->HasMeshDescription(LODIndex)) //Legacy asset are not build, avoid backup restore
			{
				continue;
			}
			const FSkeletalMeshLODModel& LODModel = ImportedModel->LODModels[LODIndex];
			TArray<int16>& BackupSections = BackupSectionsPerLOD.FindOrAdd(LODIndex);
			const int32 SectionCount = LODModel.Sections.Num();
			BackupSections.Reserve(SectionCount);

			bool bHasIndexedParentSection = false;
			for (int32 SectionIndex = 0; SectionIndex < SectionCount; ++SectionIndex)
			{
				const FSkelMeshSection& Section = LODModel.Sections[SectionIndex];
				if (Section.ChunkedParentSectionIndex == INDEX_NONE && Section.OriginalDataSectionIndex >= 0)
				{
					bHasIndexedParentSection = true;
					break;
				}
			}

			for (int32 SectionIndex = 0; SectionIndex < SectionCount; ++SectionIndex)
			{
				const FSkelMeshSection& Section = LODModel.Sections[SectionIndex];
				if (Section.ChunkedParentSectionIndex == INDEX_NONE)
				{
					const int16 MaterialMapValue = LODInfoEntry->LODMaterialMap.IsValidIndex(SectionIndex)
						? static_cast<int16>(LODInfoEntry->LODMaterialMap[SectionIndex])
						: static_cast<int16>(INDEX_NONE);
					if (bHasIndexedParentSection)
					{
						if (Section.OriginalDataSectionIndex >= 0)
						{
							// Index BackupSections by OriginalDataSectionIndex so RestoreLodMaterialMapBackup matches
							// each section's override even when physical parent-section order differs from OriginalDataSectionIndex.
							if (BackupSections.Num() <= Section.OriginalDataSectionIndex)
							{
								const int32 OldNum = BackupSections.Num();
								BackupSections.SetNum(Section.OriginalDataSectionIndex + 1);
								for (int32 FillIndex = OldNum; FillIndex < BackupSections.Num(); ++FillIndex)
								{
									BackupSections[FillIndex] = INDEX_NONE;
								}
							}
							BackupSections[Section.OriginalDataSectionIndex] = MaterialMapValue;
						}
					}
					else
					{
						BackupSections.Add(MaterialMapValue);
					}
				}
			}
		}
	}

	void RestoreLodMaterialMapBackup(USkeletalMesh* SkeletalMesh, const TMap<int32, TArray<int16>>& BackupSectionsPerLOD)
	{
		if (!ensure(SkeletalMesh != nullptr))
		{
			return;
		}
		const FSkeletalMeshModel* ImportedModel = SkeletalMesh->GetImportedModel();
		if (!ImportedModel)
		{
			return;
		}

		for (int32 LODIndex = 0; LODIndex < SkeletalMesh->GetLODNum(); ++LODIndex)
		{
			FSkeletalMeshLODInfo* LODInfoEntry = SkeletalMesh->GetLODInfo(LODIndex);
			if (!ImportedModel->LODModels.IsValidIndex(LODIndex) || LODInfoEntry == nullptr)
			{
				continue;
			}
			const TArray<int16>* BackupSectionsPtr = BackupSectionsPerLOD.Find(LODIndex);
			if (!BackupSectionsPtr || BackupSectionsPtr->IsEmpty())
			{
				continue;
			}

			const TArray<int16>& BackupSections = *BackupSectionsPtr;
			const FSkeletalMeshLODModel& LODModel = ImportedModel->LODModels[LODIndex];
			LODInfoEntry->LODMaterialMap.Reset();
			const int32 SectionCount = LODModel.Sections.Num();
			for (int32 SectionIndex = 0; SectionIndex < SectionCount; ++SectionIndex)
			{
				const FSkelMeshSection& Section = LODModel.Sections[SectionIndex];
				int16 NewLODMaterialMapValue = INDEX_NONE;
				if (BackupSections.IsValidIndex(Section.OriginalDataSectionIndex))
				{
					NewLODMaterialMapValue = BackupSections[Section.OriginalDataSectionIndex];
				}
				LODInfoEntry->LODMaterialMap.Add(NewLODMaterialMapValue);
			}
		}
	}
} //namespace InternalSkeletalMeshHelper

void USkeletalMesh::CacheDerivedData(FSkinnedAssetCompilationContext* ContextPtr)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(USkeletalMesh::CacheDerivedData);
	check(ContextPtr);

	// Cache derived data for the running platform.
	ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	check(RunningPlatform);

	AllocateResourceForRendering();

	// Warn if the platform support minimal number of per vertex bone influences 
	ValidateBoneWeights(RunningPlatform);

	//LODMaterialMap from LODInfo is store in the uasset and not in the DDC, so we want to fix it here
	//to cover the post load and the post edit change. The build can change the number of section and LODMaterialMap is index per section
	//TODO, move LODMaterialmap functionality into the LODModel UserSectionsData which are index per original section (imported section).
	TMap<int32, TArray<int16>> BackupSectionsPerLOD;
	InternalSkeletalMeshHelper::CreateLodMaterialMapBackup(this, BackupSectionsPerLOD);

	UE::SkeletalMeshRenderData::Cache(*GetSkeletalMeshRenderData(), RunningPlatform, this, ContextPtr);

	if (IsNaniteAssembly())
	{
		CalculateExtendedBounds(); // Recaching the render data may mean our bounds have changed
	}

	InternalSkeletalMeshHelper::RestoreLodMaterialMapBackup(this, BackupSectionsPerLOD);
}


void USkeletalMesh::ValidateBoneWeights(const ITargetPlatform* TargetPlatform)
{
	if (TargetPlatform->SupportsFeature(ETargetPlatformFeatures::MobileRendering))
	{
		if (!GetImportedModel())
		{
			return;
		}
		for (int32 LODIndex = 0; LODIndex < GetLODNum(); ++LODIndex)
		{
			if (!GetImportedModel()->LODModels.IsValidIndex(LODIndex))
			{
				continue;
			}
			const FSkeletalMeshLODModel& ImportLODModel = GetImportedModel()->LODModels[LODIndex];

			int32 MaxBoneInfluences = ImportLODModel.GetMaxBoneInfluences();
			if (MaxBoneInfluences > 12 )
			{
				UE_LOGF(LogSkeletalMesh, Warning, "Mesh: %ls has more than 12 max bone influences, it has: %d", *GetFullName(), MaxBoneInfluences);
			}
		}
	}
}

void USkeletalMesh::BeginCacheForCookedPlatformData(const ITargetPlatform* TargetPlatform)
{
}

bool USkeletalMesh::IsCachedCookedPlatformDataLoaded(const ITargetPlatform* TargetPlatform)
{
	if (IsCompiling())
	{
		return false;
	}

	LLM_SCOPE(ELLMTag::SkeletalMesh);
	// Make sure to cache platform data so it doesn't happen lazily during serialization of the skeletal mesh
	constexpr bool bIsSerializeSaving = false;
	::GetPlatformSkeletalMeshRenderData(this, TargetPlatform, bIsSerializeSaving);
	ValidateBoneWeights(TargetPlatform);
	return true;
}

void USkeletalMesh::ClearAllCachedCookedPlatformData()
{
	LLM_SCOPE(ELLMTag::SkeletalMesh);
	GetResourceForRendering()->NextCachedRenderData.Reset();
	Nanite::DropBulkData(*GetResourceForRendering()->NaniteResourcesPtr);
	
	if (FApp::CanEverRender())
	{
		// We need to keep the ddc editor data LODModel for rendering; it can be different (The number of sections, the number of vertices, the number of morphtargets) because of chunking, build or reduction setting that are or will be per platform.
		//Normally this call should be able to read values out of ddc rather than rebuilding, because the ddc for the running platform was cached when we loaded the asset.
		ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
		check(RunningPlatform != nullptr);
		const FString RunningPlatformDerivedDataKey = BuildDerivedDataKey(RunningPlatform);
		FSkeletalMeshRenderData RunningPlatformSkeletalMeshRenderData;
		constexpr bool bIsSerializeSaving = false;
		CachePlatform(this, RunningPlatform, &RunningPlatformSkeletalMeshRenderData, bIsSerializeSaving);
	}
}

#if WITH_EDITORONLY_DATA

void USkeletalMesh::UpdateMaterialUVChannelData(FMeshUVChannelInfo& UVChannelData, int32 MaterialIndex)
{
#if WITH_EDITOR
	// Override the parent implementation to use source data for Nanite meshes with voxels enabled. This is necessary at the moment
	// because triangles generated from voxel data have a UV area of zero, and we need a good approximation from the source triangles
	// for derivatives in voxels
	if (UE::MeshBuild::FNaniteBuildSettings::ShouldUseSourceMeshForUVDensity(NaniteSettings))
	{
		TStaticArray<float, MAX_TEXCOORDS> WeightedUVDensities = {0.0f, 0.0f, 0.0f, 0.0f};
		TStaticArray<float, MAX_TEXCOORDS> Weights = {0.0f, 0.0f, 0.0f, 0.0f};
		
		bool bComputedFromSourceData = false;
		if (FMeshDescription* MeshDescription = GetSourceModel(0).GetMeshDescription())
		{
			const TArray<FSkeletalMaterial>& MeshMaterials = GetMaterials();
			if (MeshMaterials.IsValidIndex(MaterialIndex))
			{
				const FName MaterialSlotName = MeshMaterials[MaterialIndex].ImportedMaterialSlotName;
				FUVDensityAccumulatorSourceMesh Accumulator(*MeshDescription);
				bComputedFromSourceData |= Accumulator.AccumulateDensitiesForMaterial(MaterialSlotName, WeightedUVDensities, Weights);
			}
		}

		if (IsNaniteAssembly())
		{
			check(HasCachedNaniteAssemblyReferences());
			const TArray<FNaniteAssemblyPart>& AssemblyParts = NaniteSettings.NaniteAssemblyData.Parts;
			for (int32 PartIndex = 0; PartIndex < AssemblyParts.Num(); ++PartIndex)
			{
				USkeletalMesh* PartMesh = AssemblyReferenceCache[PartIndex];
				if (PartMesh == nullptr)
				{
					continue;
				}

				FMeshDescription* MeshDescription = PartMesh->GetMeshDescription(0);
				if (MeshDescription == nullptr)
				{
					continue;
				}

				const TArray<FSkeletalMaterial>& PartMaterials = PartMesh->GetMaterials();
				const TArray<int32>& MaterialRemap = AssemblyParts[PartIndex].MaterialRemap;
				TArray<int32, TInlineAllocator<4>> PartMaterialIndices;
				if (MaterialRemap.Num() > 0)
				{
					for (int32 i = 0, N = FMath::Min(PartMaterials.Num(), MaterialRemap.Num()); i < N; ++i)
					{
						if (MaterialRemap[i] == MaterialIndex)
						{
							PartMaterialIndices.Add(i);
						}
					}
				}
				else if (PartMaterials.IsValidIndex(MaterialIndex))
				{
					PartMaterialIndices.Add(MaterialIndex);
				}

				if (PartMaterialIndices.Num() == 0)
				{
					continue;
				}

				TArray<float> InstanceScales;
				for (const FNaniteAssemblyNode& Node : NaniteSettings.NaniteAssemblyData.Nodes)
				{
					if (Node.PartIndex == PartIndex)
					{
						InstanceScales.Add(Node.Transform.GetScale3D().GetMax());
					}
				}
				
				if (InstanceScales.Num() == 0)
				{
					continue;
				}

				FUVDensityAccumulatorSourceMesh Accumulator(*MeshDescription, MoveTemp(InstanceScales));
				for (int32 MaterialIndexInPart : PartMaterialIndices)
				{
					const FName MaterialSlotName = PartMaterials[MaterialIndexInPart].ImportedMaterialSlotName;
					bComputedFromSourceData |= Accumulator.AccumulateDensitiesForMaterial(MaterialSlotName, WeightedUVDensities, Weights);
				}
			}
		}

		if (bComputedFromSourceData)
		{
			UVChannelData.bInitialized = true;
			UVChannelData.bOverrideDensities = false;
			for (int32 CoordinateIndex = 0; CoordinateIndex < TEXSTREAM_MAX_NUM_UVCHANNELS; ++CoordinateIndex)
			{
				UVChannelData.LocalUVDensities[CoordinateIndex] = (Weights[CoordinateIndex] > UE_KINDA_SMALL_NUMBER) ? (WeightedUVDensities[CoordinateIndex] / Weights[CoordinateIndex]) : 0;
			}

			return; // don't call the parent implementation
		}
	}
#endif // WITH_EDITOR

	// Fall back on parent implementation building UV channel data from LOD models
	Super::UpdateMaterialUVChannelData(UVChannelData, MaterialIndex);
}

#endif // WITH_EDITORONLY_DATA

//Serialize the LODInfo and append the result to the KeySuffix to build the LODInfo part of the DDC KEY
//Note: this serializer is only used to build the mesh DDC key, no versioning is required
static void SerializeLODInfoForDDC(USkeletalMesh* SkeletalMesh, const ITargetPlatform* TargetPlatform, bool bUseDirectConversion, FString& KeySuffix)
{
	const bool bIsRunningPlatform = (TargetPlatform == nullptr || TargetPlatform->IsRunningPlatform());
	for (int32 LODIndex = 0; LODIndex < SkeletalMesh->GetLODNum(); ++LODIndex)
	{
		FSkeletalMeshLODInfo& LODInfo = *SkeletalMesh->GetLODInfo(LODIndex);
		bool bValidLODSettings = false;
		if (SkeletalMesh->GetLODSettings() != nullptr)
		{
			const int32 NumSettings = FMath::Min(SkeletalMesh->GetLODSettings()->GetNumberOfSettings(), SkeletalMesh->GetLODNum());
			if (LODIndex < NumSettings)
			{
				bValidLODSettings = true;
			}
		}
		const FSkeletalMeshLODGroupSettings* SkeletalMeshLODGroupSettings = bValidLODSettings ? &SkeletalMesh->GetLODSettings()->GetSettingsForLODLevel(LODIndex) : nullptr;
		const FGuid BuildGUID = LODInfo.ComputeDeriveDataCacheKey(SkeletalMeshLODGroupSettings, bUseDirectConversion, bUseDirectConversion ? TargetPlatform : nullptr);
		if (bIsRunningPlatform)
		{
			LODInfo.BuildGUID = BuildGUID;
		}
		KeySuffix += BuildGUID.ToString(EGuidFormats::Digits);

		KeySuffix += SkeletalMesh->HasHalfEdgeBuffer(LODIndex) ? "1" : "0";
	}
}

extern int32 GStripSkeletalMeshLodsDuringCooking;
extern int32 GSkeletalMeshKeepMobileMinLODSettingOnDesktop;

FString USkeletalMesh::BuildDerivedDataKey(const ITargetPlatform* TargetPlatform)
{
	return BuildDerivedDataKey(TargetPlatform, GetDirectConversionOverride());
}

FString USkeletalMesh::BuildDerivedDataKey(const ITargetPlatform* TargetPlatform, int32 DirectConversionOverride)
{
	const bool bUseDirectConversion = (DirectConversionOverride == 0)
		? false
		: ((DirectConversionOverride > 0) ? true : (BuildVersion >= ESkeletalMeshBuildVersion::DirectMeshDescriptionConversion));
	TArray<uint8> TempBytes;
	TempBytes.Reserve(64);

	FString KeySuffix;

	FString TmpPartialKeySuffix;
	//Synchronize the user data that are part of the key
	GetImportedModel()->SyncronizeLODUserSectionsData();
	TmpPartialKeySuffix = GetImportedModel()->GetIdString();
	KeySuffix += TmpPartialKeySuffix;
	TmpPartialKeySuffix = GetImportedModel()->GetLODModelIdString();
	KeySuffix += TmpPartialKeySuffix;

	AppendClothingRenderDataToDDCKey(*this, KeySuffix);

	//Add the max gpu bone per section (deprecated, kept for DDC key backward compatibility)
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	const int32 MaxGPUSkinBones = FGPUBaseSkinVertexFactory::GetMaxGPUSkinBones(TargetPlatform);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
	KeySuffix += FString::FromInt(MaxGPUSkinBones);

	TmpPartialKeySuffix = TEXT("");
	SerializeLODInfoForDDC(this, TargetPlatform, bUseDirectConversion, TmpPartialKeySuffix);
	KeySuffix += TmpPartialKeySuffix;
	KeySuffix += GetHasVertexColors() ? "1" : "0";
	KeySuffix += GetVertexColorGuid().ToString(EGuidFormats::Digits);

	if (GetEnableLODStreaming(TargetPlatform))
	{
		const int32 MaxStreamedLODs = GetMaxNumStreamedLODs(TargetPlatform);
		const int32 MaxOptionalLODs = GetMaxNumOptionalLODs(TargetPlatform);
		KeySuffix += *FString::Printf(TEXT("1%08x%08x"), MaxStreamedLODs, MaxOptionalLODs);
	}
	else
	{
		KeySuffix += TEXT("0zzzzzzzzzzzzzzzz");
	}

	if (TargetPlatform->GetPlatformInfo().PlatformGroupName == TEXT("Desktop")
		&& GStripSkeletalMeshLodsDuringCooking != 0
		&& GSkeletalMeshKeepMobileMinLODSettingOnDesktop != 0)
	{
		KeySuffix += TEXT("_MinMLOD");
	}

	GetEditorMeshBuilderProvider()->AppendToDDCKey(TargetPlatform, KeySuffix, EMeshBuilderDDCKeyFlags::Skeletal);
	const bool bUnlimitedBoneInfluences = FGPUBaseSkinVertexFactory::GetUnlimitedBoneInfluences(TargetPlatform);
	KeySuffix += bUnlimitedBoneInfluences ? "1" : "0";

	// Include the global default bone influences limit in case any LODs don't set an explicit limit (highly likely)
	KeySuffix += FString::FromInt(GetDefault<URendererSettings>()->DefaultBoneInfluenceLimit.GetValueForPlatform(*TargetPlatform->IniPlatformName()));

	// Include the Nanite version and settings only when the cached payload depends on it, meaning the target uses the Nanite
	// resources, or the fallback is built by Nanite reduction. Unreduced fallbacks simply use the input mesh data, so we can
	// reduce churn of unaffected assets by excluding the Nanite part of the key for those platforms/assets.
	const bool bNaniteRequired = DoesTargetPlatformSupportNanite(TargetPlatform) || Nanite::IsFallbackPotentiallyReduced(this);
	const bool bUsesNaniteBuild = IsNaniteEnabled() && bNaniteRequired;

	if (bUsesNaniteBuild)
	{
		TempBytes.Reset();
		FMemoryWriter Ar(TempBytes, /*bIsPersistent=*/ true);
		UE::MeshBuild::SerializeNaniteSettingsForDDC(Ar, NaniteSettings, false /* Is force enabled */);

		if (IsNaniteAssembly() && NaniteAssembliesSupported())
		{
			// include a hash of the references' DDC keys to invalidate the assembly when its references change
			check(HasCachedNaniteAssemblyReferences());

			TMemoryHasher<FXxHash64Builder, FXxHash64> HashAr;
			HashAr.SetIsPersistent(true);

			for (USkeletalMesh* Reference : AssemblyReferenceCache)
			{
				if (Reference != nullptr)
				{
					FString RefKey = Reference->BuildDerivedDataKey(TargetPlatform);
					HashAr << RefKey;
				}
				else
				{
					static FString MissingKey = "!!!MISSING!!!";
					HashAr << MissingKey;
				}
			}

			uint64 AssemblyDataHash = HashAr.Finalize().Hash;
			Ar << AssemblyDataHash;
		}

		const uint8* SettingsAsBytes = TempBytes.GetData();
		KeySuffix.Reserve(KeySuffix.Len() + TempBytes.Num() + 1);
		for (int32 ByteIndex = 0; ByteIndex < TempBytes.Num(); ++ByteIndex)
		{
			ByteToHex(SettingsAsBytes[ByteIndex], KeySuffix);
		}

		if (UE::MeshBuild::FNaniteBuildSettings::ShouldUseSourceMeshForUVDensity(NaniteSettings))
		{
			KeySuffix += TEXT("_SMUVD_");
		}

		// Nanite skeletal mesh version
		KeySuffix += TEXT("_NSK_WIP_3");

		// Nanite cloth data version. Only meshes with clothing assets are affected, so other meshes keep their key.
		if (GetPartial<FSkeletalMeshEngineData>().GetMeshClothingAssets().Num() > 0)
		{
			KeySuffix += GNaniteClothDataVersion;
		}

		// Nanite deformation data version. Only meshes built with it get the UV rectangles of their cluster groups, so other meshes keep
		// their key.
		if (BuildsNaniteDeformationData())
		{
			KeySuffix += GNaniteDeformationDataVersion;
			KeySuffix += FString::Printf(TEXT("_UV%d"), CVarNaniteDeformationUniqueUVs.GetValueOnAnyThread());
			if (bSupportNaniteDeformation)
			{
				KeySuffix += TEXT("_ALL");
			}
		}
		
		// Now that we take vertex colors into account, add it to the key
		if (GetHasVertexColors())
		{
			KeySuffix += TEXT("_NSK_VC");
		}

		static const FString CachedNaniteVersion = Nanite::IBuilderModule::Get().GetVersionString();
		KeySuffix += *CachedNaniteVersion;
	}
	
	const bool bStoreDuplicatedVertices = GPUSkinCacheStoreDuplicatedVertices();
	KeySuffix += bStoreDuplicatedVertices ? TEXT("_SDV_1") : TEXT("_SDV_0");
	
	// Include the render mesh build version, if set to non-default (shared with incremental-cook dependency hashing).
	KeySuffix += GetBuildVersionKeySuffix(BuildVersion);

	// Invalidate the DDC for meshes that use the "Optimize For Instancing" (unified bone map)
	// path so they rebuild with the unified-bone-map-aware RequiredBones/reparent-target fixes.
	// Only append when the setting is enabled on any LOD so existing meshes that don't use
	// unified bone maps keep their current DDC key and aren't forced to rebuild.
	{
		bool bAnyLODOptimizeForInstancing = false;

		for (int32 LODIndex = 0; LODIndex < GetLODNum(); ++LODIndex)
		{
			if (const FSkeletalMeshLODInfo* LODInfo = GetLODInfo(LODIndex))
			{
				if (LODInfo->BuildSettings.bOptimizeForInstancing)
				{
					bAnyLODOptimizeForInstancing = true;
					break;
				}
			}
		}

		if (bAnyLODOptimizeForInstancing)
		{
			KeySuffix += TEXT("_UBM_REPARENT_02");

			// Skin weight profile data is built in unified bone indices.
			if (!GetSkinWeightProfiles().IsEmpty())
			{
				KeySuffix += TEXT("_SWP_BONES_01");
			}
		}
	}

#if PLATFORM_CPU_ARM_FAMILY
	// Separate out arm keys as x64 and arm64 clang do not generate the same data for a given
	// input. Add the arm specifically so that a) we avoid rebuilding the current DDC and
	// b) we can remove it once we get arm64 to be consistent.
	KeySuffix.Append(TEXT("_arm64"));
#endif

	// When the global direct-conversion override CVar is active, alter the DDC key so overridden builds
	// do not collide with or pollute the normal per-asset DDC entries.
	if (DirectConversionOverride == 0)
	{
		KeySuffix += TEXT("_DCOVR0");
	}
	else if (DirectConversionOverride > 0)
	{
		KeySuffix += TEXT("_DCOVR1");
	}

	static UE::DerivedData::FCacheBucket LegacyBucket(TEXTVIEW("LegacySKELETALMESH"), TEXTVIEW("SkeletalMesh"));
	return UE::DerivedData::BuildLegacyCacheKeyString(
		TEXT("SKELETALMESH"),
		GetSkeletalMeshDerivedDataVersion(),
		KeySuffix
	);
}

FString USkeletalMesh::GetDerivedDataKey()
{
	// Cache derived data for the running platform.
	ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	check(RunningPlatform);

	return BuildDerivedDataKey(RunningPlatform);
}

int32 USkeletalMesh::ValidatePreviewAttachedObjects()
{
	int32 NumBrokenAssets = GetPartial<FSkeletalMeshEngineData>().GetPreviewAttachedAssetContainer().ValidatePreviewAttachedObjects();

	if (NumBrokenAssets > 0)
	{
		MarkPackageDirty();
	}
	return NumBrokenAssets;
}

#endif // #if WITH_EDITOR

void USkeletalMesh::ReleaseCPUResources()
{
	FSkeletalMeshRenderData* SkelMeshRenderData = GetResourceForRendering();
	if (SkelMeshRenderData)
	{
		for(int32 Index = 0; Index < SkelMeshRenderData->LODRenderData.Num(); ++Index)
		{
			if (!NeedCPUData(Index))
			{
				SkelMeshRenderData->LODRenderData[Index].ReleaseCPUResources();
			}
		}
	}
}

void USkeletalMesh::AddAssetUserData( UAssetUserData* InUserData)
{
	if (InUserData != nullptr)
	{
		RemoveUserDataOfClass(InUserData->GetClass());
		AssetUserData.Add(InUserData);
	}
}

UAssetUserData* USkeletalMesh::GetAssetUserDataOfClass(TSubclassOf<UAssetUserData> InUserDataClass)
{
	const TArray<UAssetUserData*>* ArrayPtr = GetAssetUserDataArray();
	for (int32 DataIdx = 0; DataIdx < ArrayPtr->Num(); DataIdx++)
	{
		UAssetUserData* Datum = (*ArrayPtr)[DataIdx];
		if (Datum != nullptr && Datum->IsA(InUserDataClass))
		{
			return Datum;
		}
	}
	return nullptr;
}

void USkeletalMesh::RemoveUserDataOfClass(TSubclassOf<UAssetUserData> InUserDataClass)
{
	for (int32 DataIdx = 0; DataIdx < AssetUserData.Num(); DataIdx++)
	{
		UAssetUserData* Datum = AssetUserData[DataIdx];
		if (Datum != nullptr && Datum->IsA(InUserDataClass))
		{
			AssetUserData.RemoveAt(DataIdx);
			return;
		}
	}
#if WITH_EDITOR
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	for (int32 DataIdx = 0; DataIdx < AssetUserDataEditorOnly.Num(); DataIdx++)
	{
		UAssetUserData* Datum = AssetUserDataEditorOnly[DataIdx];
		if (Datum != nullptr && Datum->IsA(InUserDataClass))
		{
			AssetUserDataEditorOnly.RemoveAt(DataIdx);
			return;
		}
	}
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
#endif
}

const TArray<UAssetUserData*>* USkeletalMesh::GetAssetUserDataArray() const
{
#if WITH_EDITOR
	if (IsRunningCookCommandlet())
	{
		return &ToRawPtrTArrayUnsafe(AssetUserData);
	}
	else
	{
		static thread_local TArray<TObjectPtr<UAssetUserData>> CachedAssetUserData;
		CachedAssetUserData.Reset();
		CachedAssetUserData.Append(AssetUserData);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		CachedAssetUserData.Append(AssetUserDataEditorOnly);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
		return &ToRawPtrTArrayUnsafe(CachedAssetUserData);
	}
#else
	return &ToRawPtrTArrayUnsafe(AssetUserData);
#endif
}

////// SKELETAL MESH THUMBNAIL SUPPORT ////////

/** 
 * Returns a one line description of an object for viewing in the thumbnail view of the generic browser
 */
FString USkeletalMesh::GetDesc()
{
	FString DescString;

	FSkeletalMeshRenderData* Resource = GetResourceForRendering();
	if (Resource)
	{
		check(Resource->LODRenderData.Num() > 0);
		DescString = FString::Printf(TEXT("%d Triangles, %d Bones"), Resource->LODRenderData[0].GetTotalFaces(), GetRefSkeleton().GetRawBoneNum());
	}
	return DescString;
}

bool USkeletalMesh::IsSectionUsingCloth(int32 InSectionIndex, bool bCheckCorrespondingSections) const
{
	FSkeletalMeshRenderData* SkelMeshRenderData = GetResourceForRendering();
	if(SkelMeshRenderData)
	{
		for (FSkeletalMeshLODRenderData& LodData : SkelMeshRenderData->LODRenderData)
		{
			if(LodData.RenderSections.IsValidIndex(InSectionIndex))
			{
				FSkelMeshRenderSection* SectionToCheck = &LodData.RenderSections[InSectionIndex];
				return SectionToCheck->HasClothingData();
			}
		}
	}

	return false;
}

#if WITH_EDITORONLY_DATA
void USkeletalMesh::ConvertLegacyLODScreenSize()
{
	if (GetLODNum() == 1)
	{
		// Only one LOD
		GetLODInfo(0)->ScreenSize = 1.0f;
	}
	else
	{
		// Use 1080p, 90 degree FOV as a default, as this should not cause runtime regressions in the common case.
		// LODs will appear different in Persona, however.
		const float HalfFOV = UE_PI * 0.25f;
		const float ScreenWidth = 1920.0f;
		const float ScreenHeight = 1080.0f;
		const FPerspectiveMatrix ProjMatrix(HalfFOV, ScreenWidth, ScreenHeight, 1.0f);
		FBoxSphereBounds Bounds = GetBounds();

		// Multiple models, we should have LOD screen area data.
		for (int32 LODIndex = 0; LODIndex < GetLODNum(); ++LODIndex)
		{
			FSkeletalMeshLODInfo& LODInfoEntry = *GetLODInfo(LODIndex);

			if (GetRequiresLODScreenSizeConversion())
			{
				if (LODInfoEntry.ScreenSize.Default == 0.0f)
				{
					LODInfoEntry.ScreenSize.Default = 1.0f;
				}
				else
				{
					// legacy screen size was scaled by a fixed constant of 320.0f, so its kinda arbitrary. Convert back to distance based metric first.
					const float ScreenDepth = FMath::Max(ScreenWidth / 2.0f * ProjMatrix.M[0][0], ScreenHeight / 2.0f * ProjMatrix.M[1][1]) * Bounds.SphereRadius / (LODInfoEntry.ScreenSize.Default * 320.0f);

					// Now convert using the query function
					LODInfoEntry.ScreenSize.Default = ComputeBoundsScreenSize(FVector::ZeroVector, Bounds.SphereRadius, FVector(0.0f, 0.0f, ScreenDepth), ProjMatrix);
				}
			}

			if (GetRequiresLODHysteresisConversion())
			{
				if (LODInfoEntry.LODHysteresis != 0.0f)
				{
					// Also convert the hysteresis as if it was a screen size topo
					const float ScreenHysteresisDepth = FMath::Max(ScreenWidth / 2.0f * ProjMatrix.M[0][0], ScreenHeight / 2.0f * ProjMatrix.M[1][1]) * Bounds.SphereRadius / (LODInfoEntry.LODHysteresis * 320.0f);
					LODInfoEntry.LODHysteresis = ComputeBoundsScreenSize(FVector::ZeroVector, Bounds.SphereRadius, FVector(0.0f, 0.0f, ScreenHysteresisDepth), ProjMatrix);
				}
			}
		}
	}
}
#endif

FSkeletalMeshLODInfo* USkeletalMesh::GetLODInfo(int32 Index)
{
	if (IsSourceModelValid(Index))
	{
		return &GetSourceModel(Index);
	}
	return nullptr;
}
	
const FSkeletalMeshLODInfo* USkeletalMesh::GetLODInfo(int32 Index) const
{
	if (IsSourceModelValid(Index))
	{
		return &GetSourceModel(Index);
	}
	return nullptr;
}


void USkeletalMesh::CopyAutogeneratedLODInfoFromPreviousLOD(
	const int32 InLODIndex
	)
{
	// The first LOD cannot be auto-generated.
	if (InLODIndex == 0 || !ensure(IsValidLODIndex(InLODIndex)))
	{
		return;
	}

	FSkeletalMeshLODInfo& LODInfo = *GetLODInfo(InLODIndex);
	
	// 
	const int32 PreviousLODIndex = InLODIndex - 1;
	const FSkeletalMeshLODInfo& PreviousLODInfo = *GetLODInfo(PreviousLODIndex);
	LODInfo.ScreenSize.Default = PreviousLODInfo.ScreenSize.Default * 0.5f;
	LODInfo.LODHysteresis = PreviousLODInfo.LODHysteresis;
	LODInfo.BakePose = PreviousLODInfo.BakePose;
	LODInfo.BakePoseOverride = PreviousLODInfo.BakePoseOverride;
	LODInfo.BonesToRemove = PreviousLODInfo.BonesToRemove;
	LODInfo.BonesToPrioritize = PreviousLODInfo.BonesToPrioritize;
	LODInfo.SectionsToPrioritize = PreviousLODInfo.SectionsToPrioritize;
	// now find reduction setting
	for (int32 SubLODIndex = PreviousLODIndex; SubLODIndex >= 0; --SubLODIndex)
	{
		const FSkeletalMeshLODInfo& SubLODInfo = *GetLODInfo(SubLODIndex);
		if (SubLODInfo.bHasBeenSimplified)
		{
			// copy from previous index of LOD info reduction setting
			// this may not match with previous copy - as we're only looking for simplified version
			LODInfo.ReductionSettings = SubLODInfo.ReductionSettings;
			// and make it 50 % of that
			LODInfo.ReductionSettings.NumOfTrianglesPercentage = FMath::Clamp(LODInfo.ReductionSettings.NumOfTrianglesPercentage * 0.5f, 0.f, 1.f);
			// increase maxdeviation, 1.5 is random number
			LODInfo.ReductionSettings.MaxDeviationPercentage = FMath::Clamp(LODInfo.ReductionSettings.MaxDeviationPercentage * 1.5f, 0.f, 1.f);
			break;
		}
	}
}

#if WITH_EDITOR
FSimpleMulticastDelegate& USkeletalMesh::GetOnVertexAttributesArrayChanged()
{
	return OnVertexAttributesArrayChanged;
}
#endif

const UAnimSequence* USkeletalMesh::GetBakePose(int32 LODIndex) const
{
	const FSkeletalMeshLODInfo* LOD = GetLODInfo(LODIndex);
	if (LOD)
	{
		const FSkeletalMeshEngineData& EngineData = GetPartial<FSkeletalMeshEngineData>();
		if (LOD->BakePoseOverride && EngineData.GetSkeleton() && EngineData.GetSkeleton() == LOD->BakePoseOverride->GetSkeleton())
		{
			return LOD->BakePoseOverride;
		}

		// we make sure bake pose uses same skeleton
		if (LOD->BakePose && EngineData.GetSkeleton() && EngineData.GetSkeleton() == LOD->BakePose->GetSkeleton())
		{
			return LOD->BakePose;
		}
	}

	return nullptr;
}

const USkeletalMeshLODSettings* USkeletalMesh::GetDefaultLODSetting() const
{ 
#if WITH_EDITORONLY_DATA
	if (GetLODSettings())
	{
		return GetLODSettings();
	}
#endif // WITH_EDITORONLY_DATA

	return GetDefault<USkeletalMeshLODSettings>();
}

bool USkeletalMesh::IsValidLODIndex(int32 Index) const
{
	return IsSourceModelValid(Index);
}
/* 
	* Returns total number of LOD. USkinnedAsset interface.
	*/
int32 USkeletalMesh::GetLODNum() const
{
	return GetNumSourceModels();
}

int32 USkeletalMesh::GetNumNaniteVertices() const
{
	int32 NumVertices = 0;
	if (HasValidNaniteData())
	{
		const Nanite::FResources& Resources = *GetResourceForRendering()->NaniteResourcesPtr.Get();
		if (Resources.RootData.Num() > 0)
		{
			NumVertices = Resources.NumInputVertices;
		}
	}
	return NumVertices;
}

int32 USkeletalMesh::GetNumNaniteTriangles() const
{
	int32 NumTriangles = 0;
	if (HasValidNaniteData())
	{
		const Nanite::FResources& Resources = *GetResourceForRendering()->NaniteResourcesPtr.Get();
		if (Resources.RootData.Num() > 0)
		{
			NumTriangles = Resources.NumInputTriangles;
		}
	}
	return NumTriangles;
}

bool USkeletalMesh::IsMaterialUsed(int32 MaterialIndex) const
{
	if (GIsEditor || !CVarSkeletalMeshLODMaterialReference.GetValueOnAnyThread())
	{
		return true;
	}

	const FSkeletalMeshRenderData* RenderData = GetSkeletalMeshRenderData();

	if (RenderData)
	{
		for (int32 LODIndex = 0; LODIndex < RenderData->LODRenderData.Num(); ++LODIndex)
		{
			const FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[LODIndex];

			if (LODData.BuffersSize > 0)
			{
				const TArray<int32>& RemappedMaterialIndices = GetLODInfo(LODIndex)->LODMaterialMap;

				for (int32 SectionIndex = 0; SectionIndex < LODData.RenderSections.Num(); ++SectionIndex)
				{
					const FSkelMeshRenderSection& Section = LODData.RenderSections[SectionIndex];
					const int32 UsedMaterialIndex =
						SectionIndex < RemappedMaterialIndices.Num() && GetMaterials().IsValidIndex(RemappedMaterialIndices[SectionIndex]) ?
						RemappedMaterialIndices[SectionIndex] :
						Section.MaterialIndex;
					
					if (UsedMaterialIndex == MaterialIndex)
					{
						return true;
					}
				}
			}
		}
	}

	return false;
}


void USkeletalMesh::AddSkinWeightProfile(const FSkinWeightProfileInfo& Profile) 
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::SkinWeightProfiles); 
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	SkinWeightProfiles.Add(Profile); 
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

void USkeletalMesh::ReleaseSkinWeightProfileResources()
{
	// Mark every component using this mesh dirty so its render state is
	// recreated, dropping cached pointers into the profile buffers
	// (FSkeletalMeshObjectLOD::MeshObjectWeightBuffer, FVertexFactory::Streams,
	// cached FMeshDrawCommands) before we release them.
	// The recreate re-reads FSkelMeshComponentLODInfo::OverrideProfileSkinWeights, so those
	// references are dropped too and the active profiles requested again once released.
	TArray<TPair<TWeakObjectPtr<USkinnedMeshComponent>, FSkinWeightProfileStack>> ProfileStacksToRestore;
	{
		FObjectCacheContextScope ObjectCacheScope;
		for (ISkinnedMeshComponent* Component :
			 ObjectCacheScope.GetContext().GetSkinnedMeshComponents(this))
		{
			IPrimitiveComponent* PrimitiveComponent = Component->GetPrimitiveComponentInterface();
			if (USkinnedMeshComponent* SkinnedMeshComponent = PrimitiveComponent->GetUObject<USkinnedMeshComponent>())
			{
				const FSkinWeightProfileStack ProfileStack = SkinnedMeshComponent->PrepareForSkinWeightProfileBufferRelease();
				// Components being destroyed or whose world is tearing down don't need their profiles back.
				const UWorld* World = SkinnedMeshComponent->GetWorld();
				const AActor* Owner = SkinnedMeshComponent->GetOwner();
				const bool bLeavingWorld = SkinnedMeshComponent->IsBeingDestroyed() || (World && World->bIsTearingDown)
					|| (Owner && Owner->IsActorBeingDestroyed());
				if (!ProfileStack.IsEmpty() && !bLeavingWorld)
				{
					ProfileStacksToRestore.Emplace(SkinnedMeshComponent, ProfileStack);
				}
			}

			if (PrimitiveComponent->IsRenderStateCreated())
			{
				PrimitiveComponent->MarkRenderStateDirty();
			}
		}
	}

	if (FSkeletalMeshRenderData* RenderData = GetResourceForRendering())
	{
		for (FSkeletalMeshLODRenderData& LODData : RenderData->LODRenderData)
		{
			LODData.SkinWeightProfilesData.ReleaseResources();
		}
	}

	for (const TPair<TWeakObjectPtr<USkinnedMeshComponent>, FSkinWeightProfileStack>& ProfileStackToRestore : ProfileStacksToRestore)
	{
		if (USkinnedMeshComponent* SkinnedMeshComponent = ProfileStackToRestore.Key.Get())
		{
			SkinnedMeshComponent->RestoreSkinWeightProfileStack(ProfileStackToRestore.Value);
		}
	}
}

TArray<FString> USkeletalMesh::K2_GetAllSkinWeightProfileNames() const
{
	TArray<FString> Names;
	for (const FSkinWeightProfileInfo& SkinWeightProfile : GetSkinWeightProfiles())
	{
		Names.Add(SkinWeightProfile.Name.ToString());
	}
	return Names;
}

FSkeletalMeshLODInfo& USkeletalMesh::AddLODInfo()
{
	const bool bAutogenerated = GetNumSourceModels() != 0;
	return AddSourceModel(bAutogenerated);
}

int32 USkeletalMesh::AddLODInfo(const FSkeletalMeshLODInfo& NewLODInfo) 
{
	constexpr bool bAutogenerated = false; 
	const int32 NewIndex = GetNumSourceModels();
	FSkeletalMeshSourceModel& Model = AddSourceModel(bAutogenerated);
	static_cast<FSkeletalMeshLODInfo&>(Model) = NewLODInfo;
	return NewIndex;
}

void USkeletalMesh::RemoveLODInfo(int32 Index)
{
	RemoveSourceModel(Index);
}

void USkeletalMesh::ResetLODInfo()
{
	SetNumSourceModels(0);
}

TArray<FSkeletalMeshLODInfo>& USkeletalMesh::GetLODInfoArray()
{
	thread_local TArray<FSkeletalMeshLODInfo> LODInfoArray;

	LODInfoArray.Reset(GetNumSourceModels());
	for (const FSkeletalMeshSourceModel& SourceModel: GetAllSourceModels())
	{
		LODInfoArray.Add(SourceModel);
	}
	return LODInfoArray;
}

const TArray<FSkeletalMeshLODInfo>& USkeletalMesh::GetLODInfoArray() const
{
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return const_cast<USkeletalMesh*>(this)->GetLODInfoArray();
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

#if WITH_EDITOR
bool USkeletalMesh::GetEnableLODStreaming(const ITargetPlatform* TargetPlatform) const
{
	if (NeverStream)
	{
		return false;
	}

	if (UE::MeshStreaming::Private::CVarMeshStreaming.GetValueOnAnyThread() == 0)
	{
		return false;
	}

	check(TargetPlatform);
	// Check whether the target platforms support LOD streaming. 
	// Even if it does, disable streaming if it has editor only data since most tools don't support mesh streaming.
	if (!TargetPlatform->SupportsFeature(ETargetPlatformFeatures::MeshLODStreaming) || TargetPlatform->HasEditorOnlyData())
	{
		return false;
	}

	if (GetOverrideLODStreamingSettings())
	{
		return GetSupportLODStreaming().GetValueForPlatform(*TargetPlatform->IniPlatformName());
	}
	else
	{
		return GetDefault<URendererSettings>()->bStreamSkeletalMeshLODs.GetValueForPlatform(*TargetPlatform->IniPlatformName());
	}
}

int32 USkeletalMesh::GetMaxNumStreamedLODs(const ITargetPlatform* TargetPlatform) const
{
	check(TargetPlatform);
	if (GetOverrideLODStreamingSettings())
	{
		return GetMaxNumStreamedLODs().GetValueForPlatform(*TargetPlatform->IniPlatformName());
	}
	else
	{
		return MAX_MESH_LOD_COUNT;
	}
}

int32 USkeletalMesh::GetMaxNumOptionalLODs(const ITargetPlatform* TargetPlatform) const
{
	check(TargetPlatform);
	if (GetOverrideLODStreamingSettings())
	{
		return GetMaxNumOptionalLODs().GetValueForPlatform(*TargetPlatform->IniPlatformName()) <= 0 ? 0 : MAX_MESH_LOD_COUNT;
	}
	else
	{
		return GetDefault<URendererSettings>()->bDiscardSkeletalMeshOptionalLODs.GetValueForPlatform(*TargetPlatform->IniPlatformName()) ? 0 : MAX_MESH_LOD_COUNT;
	}
}

bool USkeletalMesh::BuildLODModel(FSkeletalMeshRenderData& RenderData, const ITargetPlatform* TargetPlatform, int32 LODIndex)
{
	FSkeletalMeshModel* SkelMeshModel = GetImportedModel();
	check(SkelMeshModel);

	FSkeletalMeshLODInfo* LODInfoPtr = GetLODInfo(LODIndex);
	check(LODInfoPtr);

	//We want to avoid building a LOD if the LOD was generated from a previous LODIndex.
	const bool bIsGeneratedLodNotInline = (LODInfoPtr->bHasBeenSimplified && IsReductionActive(LODIndex) && GetReductionSettings(LODIndex).BaseLOD < LODIndex);

	//Build the source model before the render data, if we are a purely generated LOD we do not need to be build
	if (!bIsGeneratedLodNotInline && HasMeshDescription(LODIndex))
	{
		LODInfoPtr->bHasBeenSimplified = false;
		SkelMeshModel->LODModels[LODIndex].MorphTargets.Reset();
		constexpr bool bRegenDepLODs = true;
		const FSkeletalMeshBuildParameters BuildParameters(this, TargetPlatform, LODIndex, bRegenDepLODs);
		return GetEditorMeshBuilderProvider()->BuildSkeletalMesh(TargetPlatform, RenderData, BuildParameters);
	}
	else
	{
		//We need to synchronize when we are generated mesh or if we have load an old asset that was not re-imported
		SkelMeshModel->LODModels[LODIndex].SyncronizeUserSectionsDataArray();
		return true;
	}
}
#endif

void USkeletalMesh::SetLODSettings(USkeletalMeshLODSettings* InLODSettings)
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::LODSettings);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
#if WITH_EDITORONLY_DATA
	LODSettings = InLODSettings;
	if (LODSettings)
	{
		LODSettings->SetLODSettingsToMesh(this);
	}
#endif // WITH_EDITORONLY_DATA
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

bool USkeletalMesh::GetHasBeenSimplified() const
{
	for (int32 LODIndex = 0, LODCount = GetLODNum(); LODIndex < LODCount; LODIndex++)
	{
		if (GetLODInfo(LODIndex)->bHasBeenSimplified)
		{
			return true;
		}
	}
	return false;
}

#if WITH_EDITORONLY_DATA
FText USkeletalMesh::GetSourceFileLabelFromIndex(int32 SourceFileIndex)
{
	int32 RealSourceFileIndex = SourceFileIndex == INDEX_NONE ? 0 : SourceFileIndex;
	return RealSourceFileIndex == 0 ? NSSkeletalMeshSourceFileLabels::GeoAndSkinningText() : RealSourceFileIndex == 1 ? NSSkeletalMeshSourceFileLabels::GeometryText() : NSSkeletalMeshSourceFileLabels::SkinningText();
}

#endif //WITH_EDITORONLY_DATA


TArray<FString> USkeletalMesh::K2_GetAllMorphTargetNames() const
{
	const TConstArrayView<FName> RegisteredNames = GetMorphTargetNames();
	TArray<FString> Names;
	Names.Reserve(RegisteredNames.Num());
	for (const FName MorphTargetName : RegisteredNames)
	{
		Names.Add(MorphTargetName.ToString());
	}
	return Names;
}

int32 USkeletalMesh::GetMinLodIdx(bool bForceLowestLODIdx) const
{
	if (IsMinLodQualityLevelEnable())
	{
		int32 CurrentMinLodQualityLevel = GSkeletalMeshMinLodQualityLevel;
#if PLATFORM_DESKTOP
		if (GUseMobileLODBiasOnDesktopES31 != 0 && GetRuntimeSwitchedFeatureLevel() == ERHIFeatureLevel::ES3_1)
		{
			// Per-quality meshes store no mobile LOD bias; use Low to match static meshes.
			CurrentMinLodQualityLevel = static_cast<int32>(EPerQualityLevels::Low);
		}
#endif
		return bForceLowestLODIdx ? GetQualityLevelMinLod().GetLowestValue() : GetQualityLevelMinLod().GetValue(CurrentMinLodQualityLevel);
	}
	else
	{
		return GetMinLod().GetValue();
	}
}

int32 USkeletalMesh::GetDefaultMinLod() const
{
	if (IsMinLodQualityLevelEnable())
	{
		return GetQualityLevelMinLod().Default;
	}
	else
	{
		return GetMinLod().Default;
	}
}

void USkeletalMesh::SetMinLodIdx(int32 InMinLOD)
{
	if (IsMinLodQualityLevelEnable())
	{
		SetQualityLevelMinLod(InMinLOD);
	}
	else
	{
		SetMinLod(InMinLOD);
	}
}

bool USkeletalMesh::IsMinLodQualityLevelEnable() const
{
	return (GEngine && GEngine->UseSkeletalMeshMinLODPerQualityLevels);
}

int32 USkeletalMesh::GetPlatformMinLODIdx(const ITargetPlatform* TargetPlatform) const
{
#if WITH_EDITOR
	check(TargetPlatform);

	if (IsMinLodQualityLevelEnable())
	{
		// get all supported quality level from scalability + engine ini files
		return GetQualityLevelMinLod().GetValueForPlatform(TargetPlatform);
	}
	else
	{
		return GetMinLod().GetValueForPlatform(*TargetPlatform->IniPlatformName());
	}
#else
	return 0;
#endif
}

void USkeletalMesh::SetSkinWeightProfilesData(int32 LODIndex, FSkinWeightProfilesData& SkinWeightProfilesData)
{
#if !WITH_EDITOR
	if (GSkinWeightProfilesLoadByDefaultMode == 1)
	{
		// Only allow overriding the base buffer in non-editor builds as it could otherwise be serialized into the asset
		FSkinWeightProfileDefaults::OverrideBaseBuffer(*this, SkinWeightProfilesData, LODIndex);
	}
	else
#endif
	if (GSkinWeightProfilesLoadByDefaultMode == 3)
	{
		FSkinWeightProfileDefaults::SetDynamicProfile(*this, SkinWeightProfilesData, LODIndex, true);
	}
}

FSkinWeightProfilesData* USkeletalMesh::GetSkinWeightProfilesData(int32 LODIndex)
{
	FSkeletalMeshRenderData* RenderData = GetSkeletalMeshRenderData();
	if (RenderData && RenderData->LODRenderData.IsValidIndex(LODIndex))
	{
		FSkeletalMeshLODRenderData& LODRenderData = RenderData->LODRenderData[LODIndex];
		return &LODRenderData.SkinWeightProfilesData;
	}
	
	return nullptr;
}

void USkeletalMesh::OnLodStrippingQualityLevelChanged(IConsoleVariable* Variable) {
#if WITH_EDITOR || PLATFORM_DESKTOP
	if (GEngine && GEngine->UseSkeletalMeshMinLODPerQualityLevels)
	{
		for (TObjectIterator<USkeletalMesh> It; It; ++It)
		{
			USkeletalMesh* SkeletalMesh = *It;
			if (SkeletalMesh && SkeletalMesh->GetQualityLevelMinLod().PerQuality.Num() > 0)
			{
				FSkinnedMeshComponentRecreateRenderStateContext Context(SkeletalMesh, false);
			}
		}
	}
#endif
}

void USkeletalMesh::WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties AsyncProperties, ESkinnedAssetAsyncPropertyLockType LockType) const
{
	// Cast strongly-typed enum to uint64
	WaitUntilAsyncPropertyReleasedInternal((uint64)AsyncProperties, LockType);
}

FString USkeletalMesh::GetAsyncPropertyName(uint64 Property) const
{
	return StaticEnum<ESkeletalMeshAsyncProperties>()->GetValueOrBitfieldAsString(Property);
}

void USkeletalMesh::SetRefSkeleton(const FReferenceSkeleton& InRefSkeleton)
{
	WaitUntilAsyncPropertyReleased(ESkeletalMeshAsyncProperties::RefSkeleton);
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	RefSkeleton = InRefSkeleton;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

	// Remove any cached linkup we might have as it might no longer be valid
	if (USkeleton* Skel = GetPartial<FSkeletalMeshEngineData>().GetSkeleton())
	{
		Skel->RemoveLinkup(this);
	}
}

//////////////////////////////////////////////////////////////////////////

FVector GetRefVertexLocationTyped(
	const USkeletalMesh* Mesh,
	const FSkelMeshRenderSection& Section,
	const FPositionVertexBuffer& PositionBuffer,
	const FSkinWeightVertexBuffer& SkinWeightVertexBuffer,
	const int32 VertIndex
)
{
	FVector SkinnedPos(0, 0, 0);

	// Do soft skinning for this vertex.
	int32 BufferVertIndex = Section.GetVertexBufferIndex() + VertIndex;
	int32 MaxBoneInfluences = SkinWeightVertexBuffer.GetMaxBoneInfluences();

#if !PLATFORM_LITTLE_ENDIAN
	// uint8[] elements in LOD.VertexBufferGPUSkin have been swapped for VET_UBYTE4 vertex stream use
	for (int32 InfluenceIndex = MAX_INFLUENCES - 1; InfluenceIndex >= MAX_INFLUENCES - MaxBoneInfluences; InfluenceIndex--)
#else
	for (int32 InfluenceIndex = 0; InfluenceIndex < MaxBoneInfluences; InfluenceIndex++)
#endif
	{
		const float	Weight = (float)SkinWeightVertexBuffer.GetBoneWeight(BufferVertIndex, InfluenceIndex) * UE::AnimationCore::InvMaxRawBoneWeightFloat;
		{
			const FMatrix BoneTransformMatrix = FMatrix::Identity;
			SkinnedPos += BoneTransformMatrix.TransformPosition((FVector)PositionBuffer.VertexPosition(BufferVertIndex)) * Weight;
		}
	}

	return SkinnedPos;
}

FVector GetSkeletalMeshRefVertLocation(const USkeletalMesh* Mesh, const FSkeletalMeshLODRenderData& LODData, const FSkinWeightVertexBuffer& SkinWeightVertexBuffer, const int32 VertIndex)
{
	int32 SectionIndex;
	int32 VertIndexInChunk;
	LODData.GetSectionFromVertexIndex(VertIndex, SectionIndex, VertIndexInChunk);
	const FSkelMeshRenderSection& Section = LODData.RenderSections[SectionIndex];
	return GetRefVertexLocationTyped(Mesh, Section, LODData.StaticVertexBuffers.PositionVertexBuffer, SkinWeightVertexBuffer, VertIndexInChunk);
}

//GetRefTangentBasisTyped
void GetRefTangentBasisTyped(const USkeletalMesh* Mesh, const FSkelMeshRenderSection& Section, const FStaticMeshVertexBuffer& StaticVertexBuffer, const FSkinWeightVertexBuffer& SkinWeightVertexBuffer, const int32 VertIndex, FVector3f& OutTangentX, FVector3f& OutTangentY, FVector3f& OutTangentZ)
{
	OutTangentX = FVector3f::ZeroVector;
	OutTangentY = FVector3f::ZeroVector;
	OutTangentZ = FVector3f::ZeroVector;

	// Do soft skinning for this vertex.
	const int32 BufferVertIndex = Section.GetVertexBufferIndex() + VertIndex;
	const int32 MaxBoneInfluences = SkinWeightVertexBuffer.GetMaxBoneInfluences();

	const FVector3f VertexTangentX = StaticVertexBuffer.VertexTangentX(BufferVertIndex);
	const FVector3f VertexTangentY = StaticVertexBuffer.VertexTangentY(BufferVertIndex);
	const FVector3f VertexTangentZ = StaticVertexBuffer.VertexTangentZ(BufferVertIndex);

#if !PLATFORM_LITTLE_ENDIAN
	// uint8[] elements in LOD.VertexBufferGPUSkin have been swapped for VET_UBYTE4 vertex stream use
	for (int32 InfluenceIndex = MAX_INFLUENCES - 1; InfluenceIndex >= MAX_INFLUENCES - MaxBoneInfluences; InfluenceIndex--)
#else
	for (int32 InfluenceIndex = 0; InfluenceIndex < MaxBoneInfluences; InfluenceIndex++)
#endif
	{
		const float	Weight = (float)SkinWeightVertexBuffer.GetBoneWeight(BufferVertIndex, InfluenceIndex) * UE::AnimationCore::InvMaxRawBoneWeightFloat;
		const FMatrix44f BoneTransformMatrix = FMatrix44f::Identity;
		OutTangentX += BoneTransformMatrix.TransformVector(VertexTangentX) * Weight;
		OutTangentY += BoneTransformMatrix.TransformVector(VertexTangentY) * Weight;
		OutTangentZ += BoneTransformMatrix.TransformVector(VertexTangentZ) * Weight;
	}
}

void GetSkeletalMeshRefTangentBasis(const USkeletalMesh* Mesh, const FSkeletalMeshLODRenderData& LODData, const FSkinWeightVertexBuffer& SkinWeightVertexBuffer, const int32 VertIndex, FVector3f& OutTangentX, FVector3f& OutTangentY, FVector3f& OutTangentZ)
{
	int32 SectionIndex;
	int32 VertIndexInChunk;
	LODData.GetSectionFromVertexIndex(VertIndex, SectionIndex, VertIndexInChunk);
	const FSkelMeshRenderSection& Section = LODData.RenderSections[SectionIndex];
	GetRefTangentBasisTyped(Mesh, Section, LODData.StaticVertexBuffers.StaticMeshVertexBuffer, SkinWeightVertexBuffer, VertIndexInChunk, OutTangentX, OutTangentY, OutTangentZ);
}

#undef LOCTEXT_NAMESPACE
