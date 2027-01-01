// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SkeletalMeshSceneProxy.h"
#include "ShowFlags/VisualizeShowFlags.h"
#include "ShowFlags/DebugShowFlags.h"
#include "ShowFlags/PrimitiveShowFlags.h"
#include "Animation/MorphTarget.h"
#include "Components/SkeletalMeshComponent.h"
#include "EngineModule.h"
#include "Materials/MaterialInterfaceEngineData.h"
#include "PrimitiveSceneInfo.h"
#include "RendererInterface.h"
#include "Engine/MaterialOverlayHelper.h"
#include "Engine/SkeletalMesh.h"
#include "EngineUtils.h"
#include "MaterialDomain.h"
#include "MaterialShared.h"
#include "Materials/Material.h"
#include "Materials/MaterialRenderProxy.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "PhysicsEngine/SkeletalBodySetup.h"
#include "RayTracingInstance.h"
#include "Rendering/RenderCommandPipes.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SceneInterface.h"
#include "SceneView.h"
#include "SkinningSceneExtensionInterface.h"
#include "SkinningSceneExtensionProxy.h"
#include "SkinningCacheRayTracingInstances.h"
#include "SkeletalDebugRendering.h"
#include "SkeletalRenderPublic.h"
#include "SkinnedAssetEngineFunctions.h"
#include "SkinnedMeshComponentScopes.h"
#include "SkinnedMeshSceneProxyDesc.h"
#include "UnrealEngine.h"
#include "MeshCardRepresentation.h"
#include "SkinningDefinitions.h"
#include "ComponentRecreateRenderStateContext.h"
#include "PSOPrecacheSettings.h"
#include "MeshComponentDebugRendering.h"
#include "InstanceDataSceneProxy.h"
#include "DynamicMeshBuilder.h"
#include "MaterialCache/MaterialCacheMaterial.h"

#if WITH_EDITOR
#include "Components/BrushComponent.h"
#include "Engine/Brush.h"
#include "Materials/MaterialInterfaceBuildData.h"
#include "MeshPaintVisualize.h"
#endif

// Highlights skeletal meshes that are rendered as static meshes in shadow depths
#define VISUALIZE_STATIC_SHADOW_SKELETAL_MESHES_SHOW_FLAGS(Flag, FixedFlag) \
	FixedFlag(0, Enabled, NSLOCTEXT("UnrealEd", "VisualizeStaticShadowSkeletalMeshesSF", "Static Shadow Skeletal Meshes"), .DefaultOn = EShowFlagInitModes::None)

UE_DEFINE_MODULAR_SHOW_FLAGS(FVisualizeStaticShadowSkeletalMeshesShowFlags, VisualizeStaticShadowSkeletalMeshes, SFG_Developer, VISUALIZE_STATIC_SHADOW_SKELETAL_MESHES_SHOW_FLAGS)
#undef VISUALIZE_STATIC_SHADOW_SKELETAL_MESHES_SHOW_FLAGS

DECLARE_CYCLE_STAT(TEXT("GetShadowShapes"), STAT_GetShadowShapes, STATGROUP_Anim);

TAutoConsoleVariable<int32> CVarDebugDrawSimpleBones(TEXT("a.DebugDrawSimpleBones"), 0, TEXT("When drawing bones (using Show Bones), draw bones as simple lines."));
TAutoConsoleVariable<int32> CVarDebugDrawBoneAxes(TEXT("a.DebugDrawBoneAxes"), 0, TEXT("When drawing bones (using Show Bones), draw bone axes."));

static TAutoConsoleVariable<int32> CVarRayTracingSkeletalMeshes(
	TEXT("r.RayTracing.Geometry.SkeletalMeshes"),
	1,
	TEXT("Defines if skeletal meshes are added to the ray tracing scene.\n")
	TEXT(" 0: raytracing cached MDCs for skeletal meshes are not created.\n")
	TEXT(" 1: raytracing cached MDCs for skeletal meshes are created and instances are added to the RayTracing scene (default).\n")
	TEXT(" 2: Skeletal meshes are runtime culled from the RayTracing scene, but keeps the cached state for fast toggling."),
	ECVF_Scalability);

static TAutoConsoleVariable<int32> CVarRayTracingInstancedSkeletalMeshes(
	TEXT("r.RayTracing.Geometry.InstancedSkeletalMeshes"),
	1,
	TEXT("Defines if Instanced Skeletal meshes are added to the ray tracing scene.\n")
	TEXT(" 0: raytracing cached MDCs for Instanced Skeletal meshes are not created.\n")
	TEXT(" 1: raytracing cached MDCs for Instanced Skeletal meshes are created and instances are added to the RayTracing scene (default).\n")
	TEXT(" 2: Instanced Skeletal meshes are runtime culled from the RayTracing scene, but keeps the cached state for fast toggling."));

static TAutoConsoleVariable<int32> CVarRayTracingSupportSkeletalMeshes(
	TEXT("r.RayTracing.Geometry.SupportSkeletalMeshes"),
	1,
	TEXT("Whether the project supports skeletal meshes in ray tracing effects. ")
	TEXT("Turning this off disables creation of all skeletal mesh ray tracing GPU resources, saving GPU memory and time. ")
	TEXT("This setting is read-only at runtime. (default: 1)"),
	ECVF_ReadOnly);

bool GSkeletalMeshUseCachedMDCs = true;
static FAutoConsoleVariableRef CVarSkeletalMeshUseCachedMDCs(
	TEXT("r.SkeletalMesh.UseCachedMDCs"),
	GSkeletalMeshUseCachedMDCs,
	TEXT("Whether skeletal meshes will take the cached MDC path."),
	ECVF_RenderThreadSafe);

static TAutoConsoleVariable<int32> CVarMeshCardRepresentationSkeletalMesh(
	TEXT("r.MeshCardRepresentation.SkeletalMesh"),
	1,
	TEXT("Whether to allow generating mesh cards for skeletal meshes."),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* InVariable) { FSkinnedMeshComponentRecreateRenderStateContext Context(nullptr); }),
	ECVF_Scalability | ECVF_RenderThreadSafe);

const FQuat SphylBasis(FVector(1.0f / FMath::Sqrt(2.0f), 0.0f, 1.0f / FMath::Sqrt(2.0f)), UE_PI);

bool AllowLumenCardGenerationForSkeletalMeshes(EShaderPlatform Platform)
{
	return CVarMeshCardRepresentationSkeletalMesh.GetValueOnAnyThread() != 0
		&& DoesPlatformSupportLumenGI(Platform);
}

/** 
 * Constructor. 
 * @param	Component - skeletal mesh primitive being added
 */
FSkeletalMeshSceneProxy::FSkeletalMeshSceneProxy(const USkinnedMeshComponent* Component, FSkeletalMeshRenderData* InRenderData)
	: FSkeletalMeshSceneProxy(FSkinnedMeshSceneProxyDesc(Component), InRenderData)
{ }

FSkeletalMeshSceneProxy::FSkeletalMeshSceneProxy(const FSkinnedMeshSceneProxyDesc& InMeshDesc, FSkeletalMeshRenderData* InRenderData, int32 InMinLODLevel)
	: FSkeletalMeshSceneProxy(InMeshDesc, InRenderData)
{ }

PRAGMA_DISABLE_DEPRECATION_WARNINGS // PhysicsAssetForDebug initialization
FSkeletalMeshSceneProxy::FSkeletalMeshSceneProxy(const FSkinnedMeshSceneProxyDesc& InMeshDesc, FSkeletalMeshRenderData* InRenderData)
		:	FPrimitiveSceneProxy(InMeshDesc, InMeshDesc.GetSkinnedAsset()->GetFName())
		,	Owner(Cast<AActor>(InMeshDesc.GetOwner()))
		,	MeshObject(InMeshDesc.MeshObject)
		,	SkinnedAsset(InMeshDesc.GetSkinnedAsset())
		,	SceneExtensionProxy(MeshObject->CreateSceneExtensionProxy(InMeshDesc.GetSkinnedAsset(), true))
		,	RenderData(InRenderData)
		,	MinLODLevel(InMeshDesc.MinLODLevel)
		,	ForceStreamedLOD(InMeshDesc.ForceStreamedLOD)
#if ENABLE_MESH_COMPONENT_DEBUG_RENDERING
		,	DebugDrawCollisionData(InMeshDesc.DebugDrawCollisionData)
		,	DebugCollisionTraceFlag(InMeshDesc.DebugCollisionTraceFlag)
		,	DebugCollisionResponseToChannels(InMeshDesc.DebugCollisionResponseToChannels)
#endif
#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
		,	PhysicsAssetForDebug(InMeshDesc.GetPhysicsAsset())
#endif
		,	OverlayMaterial(InMeshDesc.GetOverlayMaterial())
		,	OverlayMaterialMaxDrawDistance(InMeshDesc.GetOverlayMaterialMaxDrawDistance())
		,	WPODisableDistance(static_cast<float>(InMeshDesc.WorldPositionOffsetDisableDistance))
#if RHI_RAYTRACING
		,	bAnySegmentUsesWorldPositionOffset(false)
#endif
		,	bForceWireframe(InMeshDesc.bForceWireframe)
		,	bCanHighlightSelectedSections(InMeshDesc.bCanHighlightSelectedSections)
		,	bRenderStatic(InMeshDesc.bRenderStatic)
		,	bRenderShadowStatic(InMeshDesc.bRenderShadowStatic)
#if ENABLE_MESH_COMPONENT_DEBUG_RENDERING
		,	bDrawDebugSkeleton(InMeshDesc.ShouldDrawDebugSkeleton())
#endif
		,	bAllowDynamicMeshBounds(FMath::IsNearlyEqual(InMeshDesc.BoundsScale, 1.0f))
#if WITH_EDITOR
		,	bPreferTrianglesForWireframe(InMeshDesc.bPreferTrianglesForWireframe)
#endif
		,	FeatureLevel(GetScene().GetFeatureLevel())
		,	MaterialRelevance(InMeshDesc.GetMaterialRelevance(GetScene().GetShaderPlatform()))
#if ENABLE_MESH_COMPONENT_DEBUG_RENDERING
		,	DebugDrawColor(InMeshDesc.GetDebugDrawColor())
#endif
		,	StreamingDistanceMultiplier(FMath::Max(0.0f, InMeshDesc.StreamingDistanceMultiplier))
{
	check(MeshObject);
	check(RenderData);

	bEvaluateWorldPositionOffset = InMeshDesc.EvaluateWorldPositionOffset();

#if WITH_EDITOR
	PoseWatchDynamicData = nullptr;
#endif

	// Skinning is supported by this proxy
	bSkinnedMesh = true;
	bInstancedSkinnedMesh = SceneExtensionProxy && SceneExtensionProxy->UseInstancing();
	bDoesMeshBatchesUseSceneInstanceCount = bInstancedSkinnedMesh;
	NumLODs = RenderData->LODRenderData.Num();

#if RHI_RAYTRACING
	bHasRayTracingRepresentation = RenderData->bSupportRayTracing && (bRenderStatic || CVarRayTracingSupportSkeletalMeshes.GetValueOnAnyThread() != 0);
	bUseRayTracingCache = bHasRayTracingRepresentation && !bRenderStatic && MeshObject->SkinningSceneExtensionPrivateData.IsSkinningCacheEligible(ESkinningCacheEligibility::RayTracing);
	bRayTraceStatic = bRenderStatic || (bInstancedSkinnedMesh && !bUseRayTracingCache);
#endif

	SetWireframeColor(InMeshDesc.GetWireframeColor());

	// Skeletal meshes DO deform internally, unless bRenderStatic is used to force static mesh behaviour.
	bHasDeformableMesh = !bRenderStatic;

	bIsCPUSkinned = MeshObject->IsCPUSkinned();

	bCastCapsuleDirectShadow = InMeshDesc.bCastDynamicShadow && InMeshDesc.CastShadow && InMeshDesc.bCastCapsuleDirectShadow && !InMeshDesc.bIsFirstPerson;
	bCastsDynamicIndirectShadow = InMeshDesc.bCastDynamicShadow && InMeshDesc.CastShadow && InMeshDesc.bCastCapsuleIndirectShadow && !InMeshDesc.bIsFirstPerson;

	DynamicIndirectShadowMinVisibility = FMath::Clamp(InMeshDesc.CapsuleIndirectShadowMinVisibility, 0.0f, 1.0f);

	// Force inset shadows if capsule shadows are requested, as they can't be supported with full scene shadows
	bCastInsetShadow = bCastInsetShadow || bCastCapsuleDirectShadow;

	// Get the pre-skinned local bounds
	InMeshDesc.GetPreSkinnedLocalBounds(PreSkinnedLocalBounds);

	InMeshDesc.GetMaterialSlotsOverlayMaterial(MaterialSlotsOverlayMaterial);

	if(InMeshDesc.bPerBoneMotionBlur)
	{
		bAlwaysHasVelocity = true;
	}

	const bool bUsePSOPrecacheFallbackMaterial = InMeshDesc.UsePSOPrecacheFallbackMaterial();

	// Enable dynamic triangle reordering to remove/reduce sorting issue when rendered with a translucent material (i.e., order-independent-transparency)
	bSupportsSortedTriangles = InMeshDesc.bSortTriangles;

	// setup materials and performance classification for each LOD.
	extern bool GForceDefaultMaterial;
	const bool bCastShadow = InMeshDesc.CastShadow;
	bool bAnySectionCastsShadow = false;
	bool bAnySectionHasSkelMeshUsage = false;
	bool bAnySectionHasMeshDeformerUsage = false;
	bool bAnySectionDrawsGlobalOverlay = false;

	TArray<TBitArray<>> MorphedSectionsPerLOD;
	MorphedSectionsPerLOD.SetNum(RenderData->LODRenderData.Num());
	for (int32 LODIdx = 0; LODIdx < RenderData->LODRenderData.Num(); LODIdx++)
	{
		const FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[LODIdx];
		MorphedSectionsPerLOD[LODIdx].Init(false, LODData.RenderSections.Num());
		for (const FMorphTargetLODRenderMetadata& MorphMetadata : LODData.MorphTargetMetadata)
		{
			for (const int32 MorphedSectionIndex : MorphMetadata.SectionIndices)
			{
				if (MorphedSectionsPerLOD[LODIdx].IsValidIndex(MorphedSectionIndex))
				{
					MorphedSectionsPerLOD[LODIdx][MorphedSectionIndex] = true;
				}
			}
		}
	}

	LODSections.Reserve(RenderData->LODRenderData.Num());
	LODSections.AddZeroed(RenderData->LODRenderData.Num());
	for(int32 LODIdx=MinLODLevel; LODIdx < RenderData->LODRenderData.Num(); LODIdx++)
	{
		const FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[LODIdx];
		const FSkeletalMeshLODInfo& Info = *(InMeshDesc.GetSkinnedAsset()->GetLODInfo(LODIdx));

		FLODSectionElements& LODSection = LODSections[LODIdx];

		// Presize the array
		LODSection.SectionElements.Empty(LODData.RenderSections.Num() );
		for(int32 SectionIndex = 0;SectionIndex < LODData.RenderSections.Num();SectionIndex++)
		{
			const FSkelMeshRenderSection& Section = LODData.RenderSections[SectionIndex];

			// If we are at a dropped LOD, route material index through the LODMaterialMap in the LODInfo struct.
			int32 UseMaterialIndex = Section.MaterialIndex;			
			{
				if(SectionIndex < Info.LODMaterialMap.Num() && InMeshDesc.GetSkinnedAsset()->IsValidMaterialIndex(Info.LODMaterialMap[SectionIndex]))
				{
					UseMaterialIndex = Info.LODMaterialMap[SectionIndex];
					UseMaterialIndex = FMath::Clamp( UseMaterialIndex, 0, InMeshDesc.GetSkinnedAsset()->GetNumMaterials());
				}
			}

			// If Section is hidden, do not cast shadow
			const bool bSectionHidden = MeshObject->IsMaterialHidden(LODIdx,UseMaterialIndex);

			// If the material is NULL, or isn't flagged for use with skeletal meshes, it will be replaced by the default material.
			IMaterial* Material = InMeshDesc.GetMaterial(UseMaterialIndex);

			// Blend mode, usage flags and relevance are decided by the asset.
			const UMaterialInterface* MaterialAsset = Material ? Material->GetSourceAsset() : nullptr;

			bool bUseDefaultMaterial = (GForceDefaultMaterial && MaterialAsset && !IsTranslucentBlendMode(*MaterialAsset));
			if (bUsePSOPrecacheFallbackMaterial || bUseDefaultMaterial)
			{
				UMaterial* FallbackMaterial = (bUseDefaultMaterial || UPSOPrecacheSettingsManager::GetFallbackMaterial() == nullptr) ? UMaterial::GetDefaultMaterial(MD_Surface) : UPSOPrecacheSettingsManager::GetFallbackMaterial();
				Material = FallbackMaterial;
				MaterialAsset = FallbackMaterial;
				MaterialRelevance |= FallbackMaterial->GetRelevance(GetScene().GetShaderPlatform());
			}

			// validate usage based on technique
			const bool bUsesMeshDeformer = InMeshDesc.GetMeshDeformerInstanceForLOD(LODIdx) != nullptr;
			const EMaterialUsage RequiredUsage = bUsesMeshDeformer ? MATUSAGE_MeshDeformer : MATUSAGE_SkeletalMesh;
			bAnySectionHasMeshDeformerUsage |= RequiredUsage == MATUSAGE_MeshDeformer;
			bAnySectionHasSkelMeshUsage |= RequiredUsage == MATUSAGE_SkeletalMesh;
			bool bValidUsage = MaterialAsset && MaterialAsset->CheckMaterialUsage_Concurrent(RequiredUsage);

			// Instanced skinned meshes use inline GPU skinning and need their own usage flag
			// to ensure shader permutations are compiled even when r.SkinCache.CompileShaders=2.
			if (bInstancedSkinnedMesh)
			{
				bValidUsage &= MaterialAsset && MaterialAsset->CheckMaterialUsage_Concurrent(MATUSAGE_InstancedSkinnedMesh);
			}

			// if this is a clothing section, then enabled and will be drawn but the corresponding original section should be disabled
			const bool bClothSection = Section.HasClothingData();
			if (bClothSection)
			{
				bValidUsage &= MaterialAsset && MaterialAsset->CheckMaterialUsage_Concurrent(MATUSAGE_Clothing);
			}

			if(!MaterialAsset || !bValidUsage)
			{
				UE_CLOGF(MaterialAsset && !bValidUsage, LogSkeletalMesh, Warning,
					"Material with missing usage flag was applied to skeletal mesh %ls",
					*InMeshDesc.GetSkinnedAsset()->GetPathName());

				UMaterial* DefaultMaterial = UMaterial::GetDefaultMaterial(MD_Surface);
				Material = DefaultMaterial;
				MaterialAsset = DefaultMaterial;
				MaterialRelevance |= DefaultMaterial->GetRelevance(GetScene().GetShaderPlatform());
			}

			const bool bSectionCastsShadow = !bSectionHidden && bCastShadow &&
				(InMeshDesc.GetSkinnedAsset()->IsValidMaterialIndex(UseMaterialIndex) == false || Section.bCastShadow);

			bAnySectionCastsShadow |= bSectionCastsShadow;

#if RHI_RAYTRACING
			bAnySegmentUsesWorldPositionOffset |= MaterialRelevance.bUsesWorldPositionOffset;
#endif

			UMaterialInterface* SectionOverlayMaterial = FMaterialOverlayHelper::GetOverlayMaterial(MaterialSlotsOverlayMaterial, UseMaterialIndex);

			if (SectionOverlayMaterial != nullptr)
			{
				if (!SectionOverlayMaterial->CheckMaterialUsage_Concurrent(MATUSAGE_SkeletalMesh))
				{
					SectionOverlayMaterial = nullptr;
					UE_LOGF(LogSkeletalMesh, Warning, "Overlay material per section with missing usage flag was applied to skeletal mesh[%ls] LOD %d, section index %d.", *InMeshDesc.GetSkinnedAsset()->GetPathName(), LODIdx, SectionIndex);
					FMaterialOverlayHelper::ForceMaterial(MaterialSlotsOverlayMaterial, UseMaterialIndex, SectionOverlayMaterial);
				}
				else if (bUsePSOPrecacheFallbackMaterial)
				{
					SectionOverlayMaterial = nullptr;
					FMaterialOverlayHelper::ForceMaterial(MaterialSlotsOverlayMaterial, UseMaterialIndex, SectionOverlayMaterial);
				}
			}

			LODSection.SectionElements.Add(
				FSectionElementInfo(
					Material,
					bSectionCastsShadow,
					UseMaterialIndex,
					SectionOverlayMaterial
					));
			if (MorphedSectionsPerLOD[LODIdx][SectionIndex])
			{
				MaterialsPendingMorphCheck_GameThread.Add(Material);
			}

			bAnySectionDrawsGlobalOverlay |= (SectionOverlayMaterial == nullptr);
		}
	}

	if (OverlayMaterial != nullptr)
	{
		// Usage flags are decided by the asset. The overlay comes straight from the desc, so this check
		// is also where an unresolved asset gets dropped.
		const UMaterialInterface* OverlayAsset = OverlayMaterial->GetSourceAsset();

		bool bInvalidUsage = (OverlayAsset == nullptr);
		if (bAnySectionHasSkelMeshUsage && OverlayAsset && !OverlayAsset->CheckMaterialUsage_Concurrent(MATUSAGE_SkeletalMesh))
		{
			bInvalidUsage = true;
			UE_LOGF(LogSkeletalMesh, Warning, "Overlay material with missing skel mesh usage flag was applied to skeletal mesh %ls", *InMeshDesc.GetSkinnedAsset()->GetPathName());
		}
		if (bAnySectionHasMeshDeformerUsage && OverlayAsset && !OverlayAsset->CheckMaterialUsage_Concurrent(MATUSAGE_MeshDeformer))
		{
			bInvalidUsage = true;
			UE_LOGF(LogSkeletalMesh, Warning, "Overlay material with missing mesh deformer usage flag was applied to skeletal mesh %ls", *InMeshDesc.GetSkinnedAsset()->GetPathName());
		}
		if (bInvalidUsage || bUsePSOPrecacheFallbackMaterial)
		{
			OverlayMaterial = nullptr;
		}
	}

	// The component's relevance leaves out the global overlay when every slot has an overlay, but a rejected slot overlay falls back to it.
	if (OverlayMaterial != nullptr && bAnySectionDrawsGlobalOverlay)
	{
		MaterialRelevance |= OverlayMaterial->GetSourceAsset()->GetRelevance_Concurrent(GetScene().GetShaderPlatform());
	}

	bCastDynamicShadow = bCastDynamicShadow && bAnySectionCastsShadow;

	// Copy out shadow physics asset data
	if (UPhysicsAsset* ShadowPhysicsAsset = InMeshDesc.GetSkinnedAsset()->GetPartial<FSkinnedAssetEngineFunctions>().GetShadowPhysicsAsset())
	{
		if (InMeshDesc.CastShadow && (InMeshDesc.bCastCapsuleDirectShadow || InMeshDesc.bCastCapsuleIndirectShadow))
		{
			for (int32 BodyIndex = 0; BodyIndex < ShadowPhysicsAsset->SkeletalBodySetups.Num(); BodyIndex++)
			{
				const UBodySetup* BodySetup = ShadowPhysicsAsset->SkeletalBodySetups[BodyIndex];
				const int32 BoneIndex = InMeshDesc.GetBoneIndex(BodySetup->BoneName);

				if (BoneIndex != INDEX_NONE)
				{
					const FMatrix& RefBoneMatrix = InMeshDesc.GetSkinnedAsset()->GetComposedRefPoseMatrix(BoneIndex);

					const int32 NumSpheres = BodySetup->AggGeom.SphereElems.Num();
					for (int32 SphereIndex = 0; SphereIndex < NumSpheres; SphereIndex++)
					{
						const FKSphereElem& SphereShape = BodySetup->AggGeom.SphereElems[SphereIndex];
						ShadowCapsuleData.Emplace(BoneIndex, FCapsuleShape(RefBoneMatrix.TransformPosition(SphereShape.Center), SphereShape.Radius, FVector(0.0f, 0.0f, 1.0f), 0.0f));
					}

					const int32 NumCapsules = BodySetup->AggGeom.SphylElems.Num();
					for (int32 CapsuleIndex = 0; CapsuleIndex < NumCapsules; CapsuleIndex++)
					{
						const FKSphylElem& SphylShape = BodySetup->AggGeom.SphylElems[CapsuleIndex];
						ShadowCapsuleData.Emplace(BoneIndex, FCapsuleShape(RefBoneMatrix.TransformPosition(SphylShape.Center), SphylShape.Radius, RefBoneMatrix.TransformVector((SphylShape.Rotation.Quaternion() * SphylBasis).Vector()), SphylShape.Length));
					}

					if (NumSpheres > 0 || NumCapsules > 0)
					{
						ShadowCapsuleBoneIndices.AddUnique(BoneIndex);
					}
				}
			}
		}
	}

	// Sort to allow merging with other bone hierarchies
	if (ShadowCapsuleBoneIndices.Num())
	{
		ShadowCapsuleBoneIndices.Sort();
	}

	// True by constructors of proxy types which support gathering of UStreamableAssets
	bImplementsStreamableAssetGathering = true;

	EnableGPUSceneSupportFlags();
	
	if (IsAllowingApproximateOcclusionQueries())
	{
		bAllowApproximateOcclusion = (bAllowApproximateOcclusion || bRenderStatic);
	}

	bStaticElementsAlwaysUseProxyPrimitiveUniformBuffer = true;
	bOpaqueOrMasked = MaterialRelevance.bOpaque || MaterialRelevance.bMasked;
	bSupportsMaterialCache = MaterialRelevance.bSamplesMaterialCache;

	if (bSupportsMaterialCache)
	{
		bAutoBindsMaterialCacheField = DoesAnyMaterialAutoBindMaterialCacheField(InMeshDesc);
	}

	UpdateVisibleInLumenScene();
	UpdateLumenCardsFromBounds();
}
PRAGMA_ENABLE_DEPRECATION_WARNINGS

FSkeletalMeshSceneProxy::~FSkeletalMeshSceneProxy()
{
	if (CardRepresentationData)
	{
		delete CardRepresentationData;
		CardRepresentationData = nullptr;
	}
}

void FSkeletalMeshSceneProxy::GetStreamableRenderAssetInfo(const FBoxSphereBounds& InPrimitiveBounds, TArray<FStreamingRenderAssetPrimitiveInfo>& OutStreamableRenderAssets) const
{
	const EMaterialQualityLevel::Type QualityLevel = GetCurrentMaterialQualityLevelChecked();
	for (const FLODSectionElements& LOD : LODSections)
	{
		for (const FSectionElementInfo& Section : LOD.SectionElements)
		{
			if (const IMaterial* ShadingMaterial = Section.StreamingMaterial)
			{
				GetMaterialStreamableRenderAssetInfo(*ShadingMaterial, Section.UseMaterialIndex, InPrimitiveBounds, QualityLevel, OutStreamableRenderAssets);
			}
		}
	}

	if (SkinnedAsset->IsStreamable())
	{
		// Positive texel factor = component sphere bound diameter (mesh texel factors aren't UV densities, so bAffectedByComponentScale must be false).
		// Negative texel factor encodes a forced streamed LOD index for the streaming manager: ForceStreamedLOD must be < LODNum
		// so the subtraction yields a strictly negative value. USkinnedMeshComponent::SetForceStreamedLOD clamps to [0, NumLODs-1],
		// but FSkinnedMeshSceneProxyDesc::ForceStreamedLOD is a plain int32 field with no clamp, and direct desc writers
		// (e.g. FastGeo serialization) bypass that path. Clamp defensively here.
		const int32 LODNum = SkinnedAsset->GetLODNum();
		if (LODNum > 0)
		{
			// Single relaxed load: SetForceStreamedLOD can race this gather; one snapshot keeps
			// the ensure and the encoding consistent with each other.
			const int32 LocalForceStreamedLOD = ForceStreamedLOD.load(std::memory_order_relaxed);
			ensureMsgf(LocalForceStreamedLOD < LODNum, TEXT("ForceStreamedLOD (%d) >= LODNum (%d) on %s; clamping to LODNum-1 to keep TexelFactor strictly negative."), LocalForceStreamedLOD, LODNum, *SkinnedAsset->GetName());
			const float TexelFactor = LocalForceStreamedLOD >= 0
				? static_cast<float>(FMath::Min(LocalForceStreamedLOD, LODNum - 1) - LODNum)
				: InPrimitiveBounds.SphereRadius * 2.0f;
			const bool bAllowInvalidTexelFactorWhenUnregistered = false;
			const bool bAffectedByComponentScale = false;
			OutStreamableRenderAssets.Add(FStreamingRenderAssetPrimitiveInfo(SkinnedAsset, InPrimitiveBounds, TexelFactor, PackedRelativeBox_Identity, bAllowInvalidTexelFactorWhenUnregistered, bAffectedByComponentScale));
		}
	}
}

void FSkeletalMeshSceneProxy::GetMaterialStreamableRenderAssetInfo(const IMaterial& Material, int32 UseMaterialIndex, const FBoxSphereBounds& InPrimitiveBounds, EMaterialQualityLevel::Type QualityLevel, TArray<FStreamingRenderAssetPrimitiveInfo>& OutStreamableRenderAssets) const
{
	const static FMeshUVChannelInfo Fallback(1.0f);
	const FMeshUVChannelInfo* UVChannelData = SkinnedAsset->GetUVChannelData(UseMaterialIndex);
	const FMeshUVChannelInfo* UsedUVChannelData = UVChannelData ? UVChannelData : &Fallback;

	if (TSharedPtr<const FMaterialCachedTexturesSamplingInfo> CachedSamplingInfo = Material.GetCachedTexturesSamplingInfo())
	{
		// Scales the material texture entries only, not the mesh entry.
		UE::MaterialEngine::GetStreamingRenderAssetPrimitiveInfo(*CachedSamplingInfo, InPrimitiveBounds, StreamingDistanceMultiplier, *UsedUVChannelData, QualityLevel, OutStreamableRenderAssets);
	}
	else
	{
		// Unexpected - Cache unavailable
		// Skip this material, the streamer won't see this material's textures.
		ensureMsgf(IsRunningCookCommandlet(), TEXT("No cached texture sampling info for material %s; skipping its textures in the streaming report."), *Material.GetUObject()->GetName());
	}
}

void FSkeletalMeshSceneProxy::SetForceStreamedLOD(int32 InForceStreamedLOD)
{
	ForceStreamedLOD.store(InForceStreamedLOD, std::memory_order_relaxed);
}

// FPrimitiveSceneProxy interface.

/** 
 * Iterates over sections,chunks,elements based on current instance weight usage 
 */
class FSkeletalMeshSectionIter
{
public:
	FSkeletalMeshSectionIter(const int32 InLODIdx, const FSkeletalMeshObject& InMeshObject, const FSkeletalMeshLODRenderData& InLODData, const FSkeletalMeshSceneProxy::FLODSectionElements& InLODSectionElements, bool bIgnorePreviewFilter = false)
		: SectionIndex(0)
		, MeshObject(InMeshObject)
		, LODSectionElements(InLODSectionElements)
		, Sections(InLODData.RenderSections)
#if WITH_EDITORONLY_DATA
		, SectionIndexPreview(bIgnorePreviewFilter ? INDEX_NONE : InMeshObject.SectionIndexPreview)
		, MaterialIndexPreview(bIgnorePreviewFilter ? INDEX_NONE : InMeshObject.MaterialIndexPreview)
#endif
	{
		while (NotValidPreviewSection())
		{
			SectionIndex++;
		}
	}
	FORCEINLINE FSkeletalMeshSectionIter& operator++()
	{
		do 
		{
		SectionIndex++;
		} while (NotValidPreviewSection());
		return *this;
	}
	FORCEINLINE explicit operator bool() const
	{
		return ((SectionIndex < Sections.Num()) && LODSectionElements.SectionElements.IsValidIndex(GetSectionElementIndex()));
	}
	FORCEINLINE const FSkelMeshRenderSection& GetSection() const
	{
		return Sections[SectionIndex];
	}
	FORCEINLINE const int32 GetSectionElementIndex() const
	{
		return SectionIndex;
	}
	FORCEINLINE const FSkeletalMeshSceneProxy::FSectionElementInfo& GetSectionElementInfo() const
	{
		int32 SectionElementInfoIndex = GetSectionElementIndex();
		return LODSectionElements.SectionElements[SectionElementInfoIndex];
	}
	FORCEINLINE bool NotValidPreviewSection()
	{
#if WITH_EDITORONLY_DATA
		if (MaterialIndexPreview == INDEX_NONE)
		{
			int32 ActualPreviewSectionIdx = SectionIndexPreview;

			return	(SectionIndex < Sections.Num()) &&
				((ActualPreviewSectionIdx >= 0) && (ActualPreviewSectionIdx != SectionIndex));
		}
		else
		{
			int32 ActualPreviewMaterialIdx = MaterialIndexPreview;
			int32 ActualPreviewSectionIdx = INDEX_NONE;
			if (ActualPreviewMaterialIdx != INDEX_NONE && Sections.IsValidIndex(SectionIndex))
			{
				const FSkeletalMeshSceneProxy::FSectionElementInfo& SectionInfo = LODSectionElements.SectionElements[SectionIndex];
				if (SectionInfo.UseMaterialIndex == ActualPreviewMaterialIdx)
				{
					ActualPreviewSectionIdx = SectionIndex;
				}
			}

			return	(SectionIndex < Sections.Num()) &&
				((ActualPreviewMaterialIdx >= 0) && (ActualPreviewSectionIdx != SectionIndex));
		}
#else
		return false;
#endif
	}
private:
	int32 SectionIndex;
	const FSkeletalMeshObject& MeshObject;
	const FSkeletalMeshSceneProxy::FLODSectionElements& LODSectionElements;
	const TArray<FSkelMeshRenderSection>& Sections;
#if WITH_EDITORONLY_DATA
	const int32 SectionIndexPreview;
	const int32 MaterialIndexPreview;
#endif
};

#if WITH_EDITOR
HHitProxy* FSkeletalMeshSceneProxy::CreateHitProxies(UPrimitiveComponent* Component, TArray<TRefCountPtr<HHitProxy> >& OutHitProxies)
{
	if ( Component->GetOwner() )
	{
		if ( LODSections.Num() > 0 )
		{
			for ( int32 LODIndex = MinLODLevel; LODIndex < RenderData->LODRenderData.Num(); LODIndex++ )
			{
				const FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[LODIndex];

				FLODSectionElements& LODSection = LODSections[LODIndex];

				check(LODSection.SectionElements.Num() == LODData.RenderSections.Num());

				for ( int32 SectionIndex = 0; SectionIndex < LODData.RenderSections.Num(); SectionIndex++ )
				{
					HHitProxy* ActorHitProxy;

					// The slot the section renders with, after the LOD material map.
					const int32 MaterialIndex = LODSection.SectionElements[SectionIndex].UseMaterialIndex;
					if ( Component->GetOwner()->IsA(ABrush::StaticClass()) && Component->IsA(UBrushComponent::StaticClass()) )
					{
						ActorHitProxy = new HActor(Component->GetOwner(), Component, HPP_Wireframe, SectionIndex, MaterialIndex);
					}
					else
					{
						ActorHitProxy = new HActor(Component->GetOwner(), Component, Component->HitProxyPriority, SectionIndex, MaterialIndex);
					}

					// Set the hitproxy.
					check(LODSection.SectionElements[SectionIndex].HitProxyId == FHitProxyId());
					LODSection.SectionElements[SectionIndex].HitProxyId = ActorHitProxy->Id;
					OutHitProxies.Add(ActorHitProxy);
				}
			}
		}
		else
		{
			return FPrimitiveSceneProxy::CreateHitProxies(Component, OutHitProxies);
		}
	}

	return NULL;
}
#endif

void FSkeletalMeshSceneProxy::DrawStaticElements(FStaticPrimitiveDrawInterface* PDI)
{
	if (!MeshObject)
	{
		return;
	}

	if (!HasViewDependentDPG())
	{
		ESceneDepthPriorityGroup PrimitiveDPG = GetStaticDepthPriorityGroup();

		for (int32 LODIndex = MinLODLevel; LODIndex < NumLODs; ++LODIndex)
		{
			const FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[LODIndex];

			if (LODSections.Num() > 0 && LODData.GetNumVertices() > 0)
			{
				float ScreenSize = MeshObject->GetScreenSize(LODIndex);
				const FLODSectionElements& LODSection = LODSections[LODIndex];
				check(LODSection.SectionElements.Num() == LODData.RenderSections.Num());

				for (FSkeletalMeshSectionIter Iter(LODIndex, *MeshObject, LODData, LODSection); Iter; ++Iter)
				{
					const FSkelMeshRenderSection& Section = Iter.GetSection();
					const int32 SectionIndex = Iter.GetSectionElementIndex();
					const FVertexFactory* VertexFactory = MeshObject->GetStaticSkinVertexFactory(LODIndex, SectionIndex, ESkinVertexFactoryMode::Default);

					if (!VertexFactory || Section.NumTriangles == 0)
					{
						// hide this part
						continue;
					}

					const FSectionElementInfo& SectionElementInfo = Iter.GetSectionElementInfo();

					// If hidden skip the draw
					if (MeshObject->IsMaterialHidden(LODIndex, SectionElementInfo.UseMaterialIndex) || Section.bDisabled)
					{
						continue;
					}

				#if WITH_EDITOR
					if (GIsEditor)
					{
						PDI->SetHitProxy(SectionElementInfo.HitProxyId);
					}
				#endif // WITH_EDITOR

					FMeshBatch MeshElement;
					GetStaticMeshBatch(LODData, LODIndex, Section, SectionIndex, SectionElementInfo, VertexFactory, PrimitiveDPG, MeshElement);

					if (bRenderShadowStatic)
					{
						FMeshBatch ShadowMeshBatch;
						if (GetStaticShadowMeshBatch(LODIndex, MeshElement, ShadowMeshBatch))
						{
							PDI->DrawMesh(ShadowMeshBatch, ScreenSize);
						}
					}

					PDI->DrawMesh(MeshElement, ScreenSize);

					IMaterial* SectionOverlayMaterial = (SectionElementInfo.PerSectionOverlayMaterial != nullptr) ? SectionElementInfo.PerSectionOverlayMaterial : OverlayMaterial;
					if (SectionOverlayMaterial != nullptr)
					{
						FMeshBatch OverlayMeshBatch;
						GetOverlayMeshBatch(LODData, SectionOverlayMaterial, MeshElement, OverlayMeshBatch);
						// Reuse mesh ScreenSize as cull distance for an overlay. Overlay does not need to compute LOD so we can avoid adding new members into MeshBatch or MeshRelevance
						float OverlayMeshScreenSize = OverlayMaterialMaxDrawDistance;
						PDI->DrawMesh(OverlayMeshBatch, OverlayMeshScreenSize);
					}
				}
			}
		}
	}
}

void FSkeletalMeshSceneProxy::GetDynamicMeshElements(const TArray<const FSceneView*>& Views, const FSceneViewFamily& ViewFamily, uint32 VisibilityMap, FMeshElementCollector& Collector) const
{
	QUICK_SCOPE_CYCLE_COUNTER(STAT_FSkeletalMeshSceneProxy_GetMeshElements);
	GetMeshElementsConditionallySelectable(Views, ViewFamily, true, VisibilityMap, Collector);
}

void FSkeletalMeshSceneProxy::GetMeshElementsConditionallySelectable(const TArray<const FSceneView*>& Views, const FSceneViewFamily& ViewFamily, bool bInSelectable, uint32 VisibilityMap, FMeshElementCollector& Collector, EMeshElements Elements) const
{
	if (MeshObject == nullptr)
	{
		return;
	}

	TRACE_CPUPROFILER_EVENT_SCOPE(SkeletalMesh);

	const FEngineShowFlags& EngineShowFlags = ViewFamily.EngineShowFlags;

#if ENABLE_MESH_COMPONENT_DEBUG_RENDERING
	bool bDebugDrawSimpleCollision = false;
	bool bDebugDrawComplexCollision = false;
	const bool bInCollisionView = UE::MeshComponentDebugRender::IsCollisionView(
		*this, EngineShowFlags, DebugCollisionTraceFlag, DebugCollisionResponseToChannels,
		bDebugDrawSimpleCollision, bDebugDrawComplexCollision);
	bool bAnySectionCastStaticShadow = false;
#else
	constexpr bool bInCollisionView = false;
#endif

	const int32 FirstLODIdx = RenderData->GetFirstValidLODIdx(RenderData->CurrentFirstLODIdx);
	if (FirstLODIdx == INDEX_NONE)
	{
#if DO_CHECK
		UE_LOGF(LogSkeletalMesh, Warning, "Skeletal mesh %ls has no valid LODs for rendering.", *GetResourceName().ToString());
#endif
	}
	else
	{
		const bool bDrawsSections = (Elements == EMeshElements::SectionsAndDebug);
		const bool bDrawsEveryLOD = (InstanceLODSelection == EInstanceLODSelection::Override);
		const int32 MinDrawnLOD = bDrawsEveryLOD ? FMath::Max(FirstLODIdx, MinLODLevel) : MeshObject->GetLOD();
		const int32 MaxDrawnLOD = bDrawsEveryLOD ? RenderData->LODRenderData.Num() - 1 : MinDrawnLOD;
		for (int32 LODIndex = MinDrawnLOD; LODIndex <= MaxDrawnLOD; ++LODIndex)
		{
			check(LODIndex < RenderData->LODRenderData.Num());
			const FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[LODIndex];

			// Suppress the mesh draw under collision view modes - physics bodies are drawn below.
			if (LODSections.Num() > 0 && LODIndex >= FirstLODIdx && !bInCollisionView && LODData.GetNumVertices() > 0)
			{
				const FLODSectionElements& LODSection = LODSections[LODIndex];

				check(LODSection.SectionElements.Num() == LODData.RenderSections.Num());

				for (FSkeletalMeshSectionIter Iter(LODIndex, *MeshObject, LODData, LODSection); Iter; ++Iter)
				{
					const FSkelMeshRenderSection& Section = Iter.GetSection();
					const int32 SectionIndex = Iter.GetSectionElementIndex();
					const FSectionElementInfo& SectionElementInfo = Iter.GetSectionElementInfo();

					bool bSectionSelected = false;

#if WITH_EDITORONLY_DATA
					// TODO: This is not threadsafe! A render command should be used to propagate SelectedEditorSection to the scene proxy.
					if (MeshObject->SelectedEditorMaterial != INDEX_NONE)
					{
						bSectionSelected = (MeshObject->SelectedEditorMaterial == SectionElementInfo.UseMaterialIndex);
					}
					else
					{
						bSectionSelected = (MeshObject->SelectedEditorSection == SectionIndex);
					}
			
#endif
					// If hidden skip the draw
					if (MeshObject->IsMaterialHidden(LODIndex, SectionElementInfo.UseMaterialIndex) || Section.bDisabled || Section.NumTriangles == 0)
					{
						continue;
					}

					if (bDrawsSections)
					{
						GetDynamicElementsSection(Views, ViewFamily, VisibilityMap, LODData, LODIndex, SectionIndex, bSectionSelected, SectionElementInfo, bInSelectable, Collector);
					}

#if ENABLE_MESH_COMPONENT_DEBUG_RENDERING
					if (bRenderShadowStatic && !bAnySectionCastStaticShadow)
					{
						FMeshBatch MeshBatch;
						MeshBatch.CastShadow = SectionElementInfo.bEnableShadowCasting;
						MeshBatch.MaterialRenderProxy = SectionElementInfo.Material->GetRenderProxy();
					
						FMeshBatch ShadowMeshBatch;
						if (GetStaticShadowMeshBatch(LODIndex, MeshBatch, ShadowMeshBatch))
						{
							bAnySectionCastStaticShadow = true;
						}
					}
#endif
				}
			}
		}
	}

#if ENABLE_MESH_COMPONENT_DEBUG_RENDERING
	// Physics-asset bodies & constraints.
	if (DebugDrawCollisionData.IsValid() && MeshObject->GetComponentSpaceTransforms())
	{
		const TArray<FTransform>& ComponentSpaceTransforms = *MeshObject->GetComponentSpaceTransforms();

		const UE::MeshComponentDebugRender::FSkinnedMeshCollisionDrawParams Params 
		{
			.Proxy						= this,
			.Views						= &Views,
			.ViewFamily					= &ViewFamily,
			.VisibilityMap				= VisibilityMap,
			.Collector					= &Collector,
			.CollisionData				= DebugDrawCollisionData.Get(),
			.ComponentSpaceTransforms	= ComponentSpaceTransforms,
			.bInCollisionView			= bInCollisionView,
			.bDrawSimpleCollision		= bDebugDrawSimpleCollision,
			.bDrawCollisionWireframe	= EngineShowFlags.As<FDebugShowFlags>().Collision && IsCollisionEnabled()
		};
		UE::MeshComponentDebugRender::DrawSkinnedMeshCollision(Params);
	}

	// Per-view items: per-bone mass, skeleton, pose-watch, bounds.
	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ++ViewIndex)
	{
		if ((VisibilityMap & (1 << ViewIndex)) == 0)
		{
			continue;
		}

		if (EngineShowFlags.As<FDebugShowFlags>().MassProperties && DebugMassData.Num() > 0)
		{
			FPrimitiveDrawInterface* PDI = Collector.GetPDI(ViewIndex);
			if (MeshObject->GetComponentSpaceTransforms())
			{
				const TArray<FTransform>& ComponentSpaceTransforms = *MeshObject->GetComponentSpaceTransforms();
				for (const FDebugMassData& DebugMass : DebugMassData)
				{
					if (ComponentSpaceTransforms.IsValidIndex(DebugMass.BoneIndex))
					{
						const FTransform BoneToWorld = ComponentSpaceTransforms[DebugMass.BoneIndex] * FTransform(GetLocalToWorld());
						DebugMass.DrawDebugMass(PDI, BoneToWorld);
					}
				}
			}
		}

		if (EngineShowFlags.As<FPrimitiveShowFlags>().SkeletalMeshes)
		{
			RenderBounds(Collector.GetPDI(ViewIndex), EngineShowFlags, GetBounds(), IsSelected());
		}

		if (bAnySectionCastStaticShadow)
		{
			DebugDrawStaticShadowIndicators(ViewIndex, Collector, EngineShowFlags);
		}

		if (EngineShowFlags.As<FDebugShowFlags>().Bones || bDrawDebugSkeleton)
		{
			DebugDrawSkeleton(ViewIndex, Collector, EngineShowFlags);
		}

#if WITH_EDITOR
		DebugDrawPoseWatchSkeletons(ViewIndex, Collector, EngineShowFlags);
#endif
	}
#endif
}

void FSkeletalMeshSceneProxy::UpdateLumenCardsFromBounds()
{
	if (CardRepresentationData)
	{
		delete CardRepresentationData;
		CardRepresentationData = nullptr;
	}

	if (!bVisibleInLumenScene || !AllowLumenCardGenerationForSkeletalMeshes(GetFeatureLevelShaderPlatform(FeatureLevel)))
	{
		return;
	}

	CardRepresentationData = new FCardRepresentationData;
	FMeshCardsBuildData& CardData = CardRepresentationData->MeshCardsBuildData;

	CardData.Bounds = PreSkinnedLocalBounds.GetBox();
	// Skeletal meshes usually doesn't match their surface cache very well due to animation.
	// Mark as two-sided so a high sampling bias is used and hits are accepted even if they don't match well
	CardData.bMostlyTwoSided = true;

	MeshCardRepresentation::SetCardsFromBounds(CardData);
}

const FCardRepresentationData* FSkeletalMeshSceneProxy::GetMeshCardRepresentation() const
{
	return CardRepresentationData;
}

void FSkeletalMeshSceneProxy::GetStaticMeshBatch(
	const FSkeletalMeshLODRenderData& LODData,
	const int32 LODIndex,
	const FSkelMeshRenderSection& Section,
	const int32 SectionIndex,
	const FSectionElementInfo& SectionElementInfo,
	const FVertexFactory* VertexFactory,
	ESceneDepthPriorityGroup PrimitiveDPG,
	FMeshBatch& OutMeshBatch) const
{
	FMeshBatchElement& BatchElement = OutMeshBatch.Elements[0];
	OutMeshBatch.DepthPriorityGroup = PrimitiveDPG;
	OutMeshBatch.VertexFactory = VertexFactory;
	OutMeshBatch.MaterialRenderProxy = SectionElementInfo.Material->GetRenderProxy();
	{
		const FMaterial& Material = OutMeshBatch.MaterialRenderProxy->GetIncompleteMaterialWithFallback(GetScene().GetFeatureLevel());
		OutMeshBatch.bDitheredLODTransition = bRenderStatic && Material.IsDitheredLODTransition();
	}
	OutMeshBatch.ReverseCulling = IsLocalToWorldDeterminantNegative();
	OutMeshBatch.CastShadow = SectionElementInfo.bEnableShadowCasting;
#if RHI_RAYTRACING
	OutMeshBatch.CastRayTracedShadow = OutMeshBatch.CastShadow && bCastDynamicShadow;
#endif
	OutMeshBatch.Type = PT_TriangleList;
	OutMeshBatch.LODIndex = LODIndex;
	OutMeshBatch.SegmentIndex = SectionIndex;
	OutMeshBatch.MeshIdInPrimitive = SectionIndex;

	if (bAllowDynamicMeshBounds)
	{
		const int32 SkinningCacheBoundsIndex = MeshObject->SkinningSceneExtensionPrivateData.GetDynamicMeshBoundsIndex(LODIndex);
		const int32 DynamicBoundsStartOffset = MeshObject->GetDynamicBoundsStartOffset(LODIndex);
		if (SkinningCacheBoundsIndex != INDEX_NONE)
		{
			OutMeshBatch.DynamicMeshBoundsIndex = SkinningCacheBoundsIndex;
		}
		else if (DynamicBoundsStartOffset >= 0)
		{
			OutMeshBatch.DynamicMeshBoundsIndex = DynamicBoundsStartOffset + SectionIndex;
		}
	}

	BatchElement.PrimitiveUniformBuffer = GetUniformBuffer();
	BatchElement.FirstIndex = Section.BaseIndex;
	BatchElement.MinVertexIndex = Section.BaseVertexIndex;
	BatchElement.MaxVertexIndex = LODData.GetNumVertices() - 1;
	BatchElement.NumPrimitives = Section.NumTriangles;
	BatchElement.IndexBuffer = LODData.MultiSizeIndexContainer.GetIndexBuffer();
	BatchElement.bFetchInstanceCountFromScene = bInstancedSkinnedMesh;
	BatchElement.NumInstances = GetInstanceDataHeader().NumInstances;

	if (InstanceLODSelection == EInstanceLODSelection::ScreenSize)
	{
		BatchElement.MaxScreenSize = (LODIndex > 0)                    ? MeshObject->GetScreenSize(LODIndex)     : 0.0f;
		BatchElement.MinScreenSize = (LODIndex + 1 < (int32)NumLODs)   ? MeshObject->GetScreenSize(LODIndex + 1) : 0.0f;
	}
}

bool FSkeletalMeshSceneProxy::GetStaticShadowMeshBatch(int32 LODIndex, FMeshBatch& BaseMeshBatch, FMeshBatch& OutMeshBatch) const
{
	if (!BaseMeshBatch.CastShadow)
	{
		return false;
	}

	const FLocalVertexFactory* VertexFactory = MeshObject->GetStaticShadowVertexFactory(LODIndex);
	if (!VertexFactory)
	{
		return false;
	}

	const FMaterial& Material = BaseMeshBatch.MaterialRenderProxy->GetIncompleteMaterialWithFallback(FeatureLevel);

	const bool bUseDefaultMaterial =
		Material.WritesEveryPixel()
		&& !Material.IsTwoSided()
		&& !Material.IsThinSurface()
		&& !IsTranslucentBlendMode(Material)
		&& !Material.MaterialModifiesMeshPosition_RenderThread()
		&& Material.GetMaterialDomain() == MD_Surface
		&& !Material.IsSky()
		&& !Material.GetShadingModels().HasShadingModel(MSM_SingleLayerWater);

	if (!bUseDefaultMaterial && !Material.IsUsedWithStaticMesh())
	{
		return false;
	}

	OutMeshBatch = BaseMeshBatch;
	OutMeshBatch.VertexFactory = VertexFactory;
	OutMeshBatch.MaterialRenderProxy = bUseDefaultMaterial ? UMaterial::GetDefaultMaterial(MD_Surface)->GetRenderProxy() : OutMeshBatch.MaterialRenderProxy;
	OutMeshBatch.DynamicMeshBoundsIndex = INDEX_NONE;
#if RHI_RAYTRACING
	OutMeshBatch.CastRayTracedShadow = false;
#endif
	OutMeshBatch.bUseForMaterial = false;
	OutMeshBatch.bUseForDepthPass = false;
	OutMeshBatch.bUseAsOccluder = false;

	FMeshBatchElement& BatchElement = OutMeshBatch.Elements[0];
	BatchElement.VertexFactoryUserData = VertexFactory->GetUniformBuffer();

	BaseMeshBatch.CastShadow = false;
	return true;
}

void FSkeletalMeshSceneProxy::GetOverlayMeshBatch(const FSkeletalMeshLODRenderData& LODData, IMaterial* SectionOverlayMaterial, const FMeshBatch& MeshBatch, FMeshBatch& OutOverlayMeshBatch) const
{
	OutOverlayMeshBatch = FMeshBatch(MeshBatch);
	OutOverlayMeshBatch.bOverlayMaterial = true;
	OutOverlayMeshBatch.CastShadow = false;
	OutOverlayMeshBatch.bSelectable = false;
	OutOverlayMeshBatch.MaterialRenderProxy = SectionOverlayMaterial->GetRenderProxy();
	// make sure overlay is always rendered on top of base mesh
	OutOverlayMeshBatch.MeshIdInPrimitive += LODData.RenderSections.Num();
}

void FSkeletalMeshSceneProxy::CreateBaseMeshBatch(
	const FSceneView* View, 
	const FSkeletalMeshLODRenderData& LODData, 
	const int32 LODIndex, 
	const int32 SectionIndex, 
	const FSectionElementInfo& SectionElementInfo, 
	const bool bWantWireframe,
	FMeshBatch& Mesh, 
	ESkinVertexFactoryMode VFMode
	) const
{
	const FSkelMeshRenderSection& Section = LODData.RenderSections[SectionIndex];

	if (Section.bDisabled && VFMode == ESkinVertexFactoryMode::RayTracing)
	{
		// Use static skin vertex factory when section is disabled since the StaticVertexBuffers.PositionVertexBuffer is used to build BLAS 
		// (see FSkeletalMeshObjectGPUSkin::UpdateRayTracingGeometry_Internal)
		// TODO: Should also do this for ESkinVertexFactoryMode::Default?
		Mesh.VertexFactory = MeshObject->GetStaticSkinVertexFactory(LODIndex, SectionIndex, VFMode);
	}
	else
	{
		Mesh.VertexFactory = MeshObject->GetSkinVertexFactory(View, LODIndex, SectionIndex, VFMode);
		Mesh.LODIndex = int8(LODIndex);
	}
	Mesh.MaterialRenderProxy = SectionElementInfo.Material->GetRenderProxy();
#if RHI_RAYTRACING
	Mesh.SegmentIndex = SectionIndex;
	Mesh.CastRayTracedShadow = SectionElementInfo.bEnableShadowCasting && bCastDynamicShadow;
#endif

	FMeshBatchElement& BatchElement = Mesh.Elements[0];
#if WITH_EDITOR
	if (bWantWireframe && 
		LODData.MultiSizeWireframeIndexContainer.IsIndexBufferValid() && 
		!bPreferTrianglesForWireframe && 
		VFMode != ESkinVertexFactoryMode::RayTracing 
		)
	{
		BatchElement.FirstIndex = Section.WireframeBaseIndex;
		BatchElement.IndexBuffer = LODData.MultiSizeWireframeIndexContainer.GetIndexBuffer();
		BatchElement.NumPrimitives = Section.NumWireLines;
		Mesh.Type = PT_LineList;
		
		// If there are no polygon boundaries to display, then skip this section.
		if (Section.NumWireLines == 0)
		{
			Mesh.VertexFactory = nullptr;
		}
	}
	else
#endif
	{
		BatchElement.FirstIndex = Section.BaseIndex;
		BatchElement.IndexBuffer = LODData.MultiSizeIndexContainer.GetIndexBuffer();
		BatchElement.NumPrimitives = Section.NumTriangles;
		Mesh.Type = PT_TriangleList;

	}
	BatchElement.MinVertexIndex = Section.GetVertexBufferIndex();
	BatchElement.MaxVertexIndex = Section.GetVertexBufferIndex() + Section.GetNumVertices() - 1;
	BatchElement.bFetchInstanceCountFromScene = bInstancedSkinnedMesh;
	BatchElement.NumInstances = GetInstanceDataHeader().NumInstances;
	BatchElement.PrimitiveUniformBuffer = GetUniformBuffer();
}

uint8 FSkeletalMeshSceneProxy::GetCurrentFirstLODIdx_Internal() const
{
	return RenderData->CurrentFirstLODIdx;
}

#if !UE_BUILD_SHIPPING
uint8 FSkeletalMeshSceneProxy::GetStreamingLODWantedDeficit() const
{
	if (SkinnedAsset)
	{
		const FStreamableRenderResourceState State = SkinnedAsset->GetStreamableResourceState();
		const uint8 WantedLODs = SkinnedAsset->GetCachedNumWantedLODs();
		if (WantedLODs > 0 && State.NumResidentLODs > 0)
		{
			return static_cast<uint8>(FMath::Max(0, (int32)WantedLODs - (int32)State.NumResidentLODs));
		}
	}
	return 0;
}
#endif

FDesiredLODLevel FSkeletalMeshSceneProxy::GetDesiredLODLevel_RenderThread(const FSceneView* View) const
{
	const int32 LODIndex = MeshObject->GetLOD();
	check(LODIndex >= MinLODLevel);
	if (bRenderStatic)
	{
		return FDesiredLODLevel::CreateFirst(RenderData->GetFirstValidLODIdx(RenderData->CurrentFirstLODIdx));
	}
	return FDesiredLODLevel::CreateFixed(LODIndex);
}

bool FSkeletalMeshSceneProxy::GetCachedGeometry(FRDGBuilder& GraphBuilder, FCachedGeometry& OutCachedGeometry) const 
{
	return MeshObject != nullptr && MeshObject->GetCachedGeometry(GraphBuilder, OutCachedGeometry); 
}

void FSkeletalMeshSceneProxy::GetDynamicElementsSection(const TArray<const FSceneView*>& Views, const FSceneViewFamily& ViewFamily, uint32 VisibilityMap, 
	const FSkeletalMeshLODRenderData& LODData, const int32 LODIndex, const int32 SectionIndex, bool bSectionSelected,
	const FSectionElementInfo& SectionElementInfo, bool bInSelectable, FMeshElementCollector& Collector ) const
{
	const FSkelMeshRenderSection& Section = LODData.RenderSections[SectionIndex];

#if !WITH_EDITOR
	const bool bIsSelected = false;
#else // #if !WITH_EDITOR
	bool bIsSelected = IsSelected();

	// if the mesh isn't selected but the mesh section is selected in the AnimSetViewer, find the mesh component and make sure that it can be highlighted (ie. are we rendering for the AnimSetViewer or not?)
	if( !bIsSelected && bSectionSelected && bCanHighlightSelectedSections )
	{
		bIsSelected = true;
	}
	if (WantsEditorEffects())
	{
		bIsSelected = true;
	}
#endif // #if WITH_EDITOR

	const bool bIsWireframe = ViewFamily.EngineShowFlags.As<FPrimitiveShowFlags>().Wireframe;
	
	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
	{
		if (VisibilityMap & (1 << ViewIndex))
		{
			const FSceneView* View = Views[ViewIndex];

			FMeshBatch& Mesh = Collector.AllocateMesh();
			
			CreateBaseMeshBatch(View, LODData, LODIndex, SectionIndex, SectionElementInfo, bIsWireframe, Mesh);
			//For dynamic mesh elements, Mesh.MeshIdInPrimitive is setup in Collector.AddMesh.
			
			if(!Mesh.VertexFactory)
			{
				// hide this part
				continue;
			}

			Mesh.bWireframe |= bForceWireframe;
			Mesh.bSelectable = bInSelectable;

			FMeshBatchElement& BatchElement = Mesh.Elements[0];

		#if WITH_EDITOR
			Mesh.BatchHitProxyId = SectionElementInfo.HitProxyId;

			if (bSectionSelected && bCanHighlightSelectedSections)
			{
				Mesh.bUseSelectionOutline = true;
			}
			else
			{
				Mesh.bUseSelectionOutline = !bCanHighlightSelectedSections && bIsSelected;
			}
		#endif

#if WITH_EDITORONLY_DATA
#if ENABLE_MESH_COMPONENT_DEBUG_RENDERING
			if ((bIsSelected || MeshPaintVisualize::ShouldVisualizeUnselected()) && ViewFamily.EngineShowFlags.As<FPrimitiveShowFlags>().VertexColors && AllowDebugViewmodes())
			{
				// Note: static mesh renderer does something more complicated involving per-section selection, but whole component selection seems ok for now.
				if (FMaterialRenderProxy* VertexColorVisualizationMaterialInstance = MeshPaintVisualize::GetMaterialRenderProxy(bIsSelected, IsHovered()))
				{
					Collector.RegisterOneFrameMaterialProxy(VertexColorVisualizationMaterialInstance);
					Mesh.MaterialRenderProxy = VertexColorVisualizationMaterialInstance;
				}
			}
#endif // ENABLE_MESH_COMPONENT_DEBUG_RENDERING
#endif // WITH_EDITORONLY_DATA

			Mesh.ReverseCulling = IsLocalToWorldDeterminantNegative();
			Mesh.CastShadow = SectionElementInfo.bEnableShadowCasting;
			Mesh.bCanApplyViewModeOverrides = true;
			Mesh.bUseWireframeSelectionColoring = bIsSelected;

		#if ENABLE_MESH_COMPONENT_DEBUG_RENDERING
			BatchElement.SkinCacheDebugColor = MeshObject->GetSkinCacheVisualizationDebugColor(View->CurrentGPUSkinCacheVisualizationMode, SectionIndex);
			BatchElement.VisualizeElementIndex = SectionIndex;
			Mesh.VisualizeLODIndex = LODIndex;
		#endif

			if (bRenderShadowStatic)
			{
				FMeshBatch LocalShadowMeshBatch;
				if (GetStaticShadowMeshBatch(LODIndex, Mesh, LocalShadowMeshBatch))
				{
					FMeshBatch& ShadowMeshBatch = Collector.AllocateMesh();
					ShadowMeshBatch = MoveTemp(LocalShadowMeshBatch);
					Collector.AddMesh(ViewIndex, ShadowMeshBatch);
				}
			}

			if (ensureMsgf(Mesh.MaterialRenderProxy, TEXT("GetDynamicElementsSection with invalid MaterialRenderProxy. Owner:%s LODIndex:%d UseMaterialIndex:%d"), *GetOwnerName().ToString(), LODIndex, SectionElementInfo.UseMaterialIndex))
			{
				Collector.AddMesh(ViewIndex, Mesh);
			}

			const int32 NumVertices = Section.GetNumVertices();
			INC_DWORD_STAT_BY(STAT_GPUSkinVertices,(uint32)(bIsCPUSkinned ? 0 : NumVertices)); // TODO: Nanite-Skinning
			INC_DWORD_STAT_BY(STAT_SkelMeshTriangles,Mesh.GetNumPrimitives());
			INC_DWORD_STAT(STAT_SkelMeshDrawCalls);

			IMaterial* ActiveOverlayMaterial = SectionElementInfo.PerSectionOverlayMaterial ? SectionElementInfo.PerSectionOverlayMaterial : OverlayMaterial;
			// negative cull distance disables overlay rendering
			if (ActiveOverlayMaterial != nullptr && OverlayMaterialMaxDrawDistance >= 0.f)
			{
				const bool bHasOverlayCullDistance = 
					OverlayMaterialMaxDrawDistance > 0.f && 
					OverlayMaterialMaxDrawDistance != FLT_MAX && 
					!ViewFamily.EngineShowFlags.As<FPrimitiveShowFlags>().DistanceCulledPrimitives;
				
				bool bAddOverlay = true;
				if (bHasOverlayCullDistance)
				{
					// this is already combined with ViewDistanceScale
					float MaxDrawDistanceScale = GetCachedScalabilityCVars().SkeletalMeshOverlayDistanceScale;
					MaxDrawDistanceScale *= GetCachedScalabilityCVars().CalculateFieldOfViewDistanceScale(View->DesiredFOV);
					float DistanceSquared = (GetBounds().Origin - View->ViewMatrices.GetViewOrigin()).SizeSquared();
					if (DistanceSquared > FMath::Square(OverlayMaterialMaxDrawDistance * MaxDrawDistanceScale))
					{
						// distance culled
						bAddOverlay = false;
					}
				}
				
				if (bAddOverlay)
				{
					FMeshBatch& OverlayMeshBatch = Collector.AllocateMesh();
					GetOverlayMeshBatch(LODData, ActiveOverlayMaterial, Mesh, OverlayMeshBatch);
					Collector.AddMesh(ViewIndex, OverlayMeshBatch);
				
					INC_DWORD_STAT_BY(STAT_SkelMeshTriangles, OverlayMeshBatch.GetNumPrimitives());
					INC_DWORD_STAT(STAT_SkelMeshDrawCalls);
				}
			}
		}
	}
}

void FSkeletalMeshSceneProxy::CreateRenderThreadResources(FRHICommandListBase& RHICmdList)
{
	if (SceneExtensionProxy)
	{
		SceneExtensionProxy->CreateRenderThreadResources(GetScene(), RHICmdList);
	}
}

void FSkeletalMeshSceneProxy::DestroyRenderThreadResources()
{
	if (SceneExtensionProxy)
	{
		SceneExtensionProxy->DestroyRenderThreadResources();
	}
}

#if RHI_RAYTRACING
bool FSkeletalMeshSceneProxy::HasRayTracingRepresentation() const
{
	return bHasRayTracingRepresentation;
}

ERayTracingPrimitiveFlags FSkeletalMeshSceneProxy::GetRayTracingPrimitiveFlags()
{
	ERayTracingPrimitiveFlags ResultFlags = FPrimitiveSceneProxy::GetRayTracingPrimitiveFlags();

	if (EnumHasAnyFlags(ResultFlags, ERayTracingPrimitiveFlags::UnsupportedProxyType | ERayTracingPrimitiveFlags::Exclude))
	{
		return ResultFlags;
	}

	if (!EnumHasAnyFlags(ResultFlags, ERayTracingPrimitiveFlags::Dynamic))
	{
		// Ray tracing instances are gathered over the same MinLODLevel..NumLODs range as DrawStaticElements(), 
		// so the rendering LOD chain maps one to one onto the ray tracing LODs and screen size selection is valid.
		ResultFlags |= ERayTracingPrimitiveFlags::ComputeLOD;
	}

	return ResultFlags;
}

RayTracing::FGeometryGroupHandle FSkeletalMeshSceneProxy::GetRayTracingGeometryGroupHandle() const
{
	check(IsInRenderingThread() || IsInParallelRenderingThread());
	return RenderData->RayTracingGeometryGroupHandle;
}

TArray<FRayTracingGeometry*> FSkeletalMeshSceneProxy::GetStaticRayTracingGeometries() const
{
	if (IsRayTracingEnabled() && bHasRayTracingRepresentation && bRayTraceStatic)
	{
		TArray<FRayTracingGeometry*> RayTracingGeometries;
		RayTracingGeometries.AddDefaulted(RenderData->LODRenderData.Num());
		for (int32 LODIndex = MinLODLevel; LODIndex < RenderData->LODRenderData.Num(); LODIndex++)
		{
			FSkeletalMeshLODRenderData& LODRenderData = RenderData->LODRenderData[LODIndex];

			// Skip LODs that have their render data stripped
			if (LODRenderData.GetNumVertices() > 0)
			{
				ensure(LODRenderData.NumReferencingStaticSkeletalMeshObjects_RenderThread > 0);
				RayTracingGeometries[LODIndex] = &LODRenderData.StaticRayTracingGeometry;
			}
		}

		return MoveTemp(RayTracingGeometries);
	}

	return {};
}

void FSkeletalMeshSceneProxy::GetRayTracingMeshBatches(int32 LODIndex, bool bIncludeOverlays, TArray<FMeshBatch>& OutMeshBatches) const
{
	if (LODIndex < MinLODLevel || LODIndex >= NumLODs || LODSections.IsEmpty())
	{
		return;
	}

	const FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[LODIndex];

	if (LODData.GetNumVertices() == 0)
	{
		return;
	}

	const FLODSectionElements& LODSection = LODSections[LODIndex];
	check(LODSection.SectionElements.Num() == LODData.RenderSections.Num());

	OutMeshBatches.Reserve(OutMeshBatches.Num() + LODSection.SectionElements.Num());

	const ESceneDepthPriorityGroup PrimitiveDPG = GetStaticDepthPriorityGroup();
	const bool bIgnorePreviewFilter = true;

	for (FSkeletalMeshSectionIter Iter(LODIndex, *MeshObject, LODData, LODSection, bIgnorePreviewFilter); Iter; ++Iter)
	{
		const FSkelMeshRenderSection& Section = Iter.GetSection();
		const int32 SectionIndex = Iter.GetSectionElementIndex();
		const FVertexFactory* VertexFactory = MeshObject->GetStaticSkinVertexFactory(LODIndex, SectionIndex, ESkinVertexFactoryMode::RayTracing);

		if (!VertexFactory || Section.NumTriangles == 0)
		{
			continue;
		}

		const FSectionElementInfo& SectionElementInfo = Iter.GetSectionElementInfo();

		if (MeshObject->IsMaterialHidden(LODIndex, SectionElementInfo.UseMaterialIndex) || Section.bDisabled)
		{
			continue;
		}

		FMeshBatch& MeshElement = OutMeshBatches.AddDefaulted_GetRef();
		GetStaticMeshBatch(LODData, LODIndex, Section, SectionIndex, SectionElementInfo, VertexFactory, PrimitiveDPG, MeshElement);

		IMaterial* SectionOverlayMaterial = (SectionElementInfo.PerSectionOverlayMaterial != nullptr) ? SectionElementInfo.PerSectionOverlayMaterial : OverlayMaterial;

		if (bIncludeOverlays && SectionOverlayMaterial != nullptr)
		{
			FMeshBatch OverlayMeshBatch;
			GetOverlayMeshBatch(LODData, SectionOverlayMaterial, OutMeshBatches.Last(), OverlayMeshBatch);
			OutMeshBatches.Add(MoveTemp(OverlayMeshBatch));
		}
	}
}

void FSkeletalMeshSceneProxy::GetStaticRayTracingInstances(FStaticRayTracingInstances& OutRayTracingInstances)
{
	OutRayTracingInstances.LODs.SetNum(NumLODs);

	for (int32 LODIndex = MinLODLevel; LODIndex < NumLODs; ++LODIndex)
	{
		TArray<FMeshBatch> RayTracingMaterials;
		GetRayTracingMeshBatches(LODIndex, true, RayTracingMaterials);

		if (RayTracingMaterials.IsEmpty())
		{
			continue;
		}

		FRayTracingInstance& OutRayTracingInstance = OutRayTracingInstances.LODs[LODIndex].Instances.AddDefaulted_GetRef();
		OutRayTracingInstance.Geometry = &RenderData->LODRenderData[LODIndex].StaticRayTracingGeometry;
		OutRayTracingInstance.Materials = MoveTemp(RayTracingMaterials);
	}
}

void FSkeletalMeshSceneProxy::GetSkinningCacheRayTracingInstances(FRayTracingInstanceCollector& Collector)
{
	UE::SkinningCache::GatherRayTracingInstances(Collector, GetScene(), *MeshObject, *RenderData, [this](int32 LODIndex, TArray<FMeshBatch>& OutMeshBatches)
	{
		const bool bIncludeOverlays = false;
		GetRayTracingMeshBatches(LODIndex, bIncludeOverlays, OutMeshBatches);
	});
}

void FSkeletalMeshSceneProxy::GetDynamicRayTracingInstances(FRayTracingInstanceCollector& Collector)
{
	if (bUseRayTracingCache)
	{
		GetSkinningCacheRayTracingInstances(Collector);
		return;
	}

	if (!ensure(CVarRayTracingSkeletalMeshes.GetValueOnRenderThread() && CVarRayTracingSupportSkeletalMeshes.GetValueOnRenderThread()))
	{
		return;
	}

	const int32 LODIndex = MeshObject->GetRayTracingLOD();
	FRayTracingGeometry* RayTracingGeometry = MeshObject->GetRayTracingGeometry();
	
	// According to GetMeshElementsConditionallySelectable(), non-resident LODs should just be skipped
	if (LODIndex < RenderData->CurrentFirstLODIdx)
	{
		return;
	}

	if (RayTracingGeometry == nullptr)
	{
		return;
	}

	//#hwrt_todo (FORT-944645): verify why this condition is not fulfilled sometimes
	if (!ensureMsgf(LODIndex == RayTracingGeometry->LODIndex,
		TEXT("Mismatch between MeshObject ray tracing LOD and RayTracingGeometry (%s)."), *MeshObject->GetDebugName().ToString()))
	{
		return;
	}

	check(RayTracingGeometry->GetInitializer().IndexBuffer.IsValid());

	// Update BLAS if build is required, RT geometry is not valid or evicted
	bool bRequiresUpdate = RayTracingGeometry->GetRequiresUpdate() || !RayTracingGeometry->IsValid() || RayTracingGeometry->IsEvicted();
				
	TArray<FMeshBatch>& CollectorMeshBatches = Collector.AllocateMeshBatchArray();

	// Setup materials for each segment
	check(LODIndex < RenderData->LODRenderData.Num());
	const FSkeletalMeshLODRenderData& LODData = RenderData->LODRenderData[LODIndex];

	ensure(LODSections.Num() > 0);
	const FLODSectionElements& LODSection = LODSections[LODIndex];
	check(LODSection.SectionElements.Num() == LODData.RenderSections.Num());

	//#hwrt_todo (UE-113617): verify why this condition is not fulfilled sometimes
	if (!ensure(LODSection.SectionElements.Num() == RayTracingGeometry->GetInitializer().Segments.Num()))
	{
		return;
	}

	TConstArrayView<const FSceneView*> Views = Collector.GetViews();
	const uint32 VisibilityMap = Collector.GetVisibilityMap();

	// RT geometry will be generated based on first active view and then reused for all other views
	// TODO: Expose a way for developers to control whether to reuse RT geometry or create one per-view
	const int32 FirstActiveView = FMath::CountTrailingZeros(VisibilityMap);
	checkf(Views.IsValidIndex(FirstActiveView), TEXT("There should be at least one active view when calling GetDynamicRayTracingInstances(...)."));
			
	const bool bIgnorePreviewFilter = true;

	bool bVFsSupportRayTracingDynamicGeometry = true;

	for (FSkeletalMeshSectionIter Iter(LODIndex, *MeshObject, LODData, LODSection, bIgnorePreviewFilter); Iter; ++Iter)
	{
		const FSkelMeshRenderSection& Section = Iter.GetSection();

		if (!Section.IsValid())
		{
			continue;
		}

		const int32 SectionIndex = Iter.GetSectionElementIndex();
		const FSectionElementInfo& SectionElementInfo = Iter.GetSectionElementInfo();

		FMeshBatch MeshBatch;
		constexpr bool bWantWireframe = false;
		CreateBaseMeshBatch(nullptr, LODData, LODIndex, SectionIndex, SectionElementInfo, bWantWireframe, MeshBatch, ESkinVertexFactoryMode::RayTracing);

		CollectorMeshBatches.Add(MeshBatch);

		if (bAnySegmentUsesWorldPositionOffset && !Section.bDisabled)
		{
			const FVertexFactoryType* VertexFactoryType = MeshBatch.VertexFactory->GetType();

			if (!ensureMsgf(VertexFactoryType->SupportsRayTracingDynamicGeometry(),
				TEXT("Mesh uses world position offset, but the vertex factory does not support ray tracing dynamic geometry. ")
				TEXT("MeshObject: %s, VertexFactory: %s."), *MeshObject->GetDebugName().ToString(), VertexFactoryType->GetName()))
			{
				bVFsSupportRayTracingDynamicGeometry = false;
			}
		}
	}

	if (CollectorMeshBatches.IsEmpty())
	{
		return;
	}

	if (bAnySegmentUsesWorldPositionOffset && bVFsSupportRayTracingDynamicGeometry)
	{
		FRayTracingDynamicGeometryUpdateParams UpdateParams;
		UpdateParams.MeshBatchesView = CollectorMeshBatches;
		UpdateParams.bUsingIndirectDraw = false;
		UpdateParams.NumVertices = LODData.GetNumVertices();
		UpdateParams.VertexBufferSize = LODData.GetNumVertices() * (uint32)sizeof(FVector3f);
		UpdateParams.NumTriangles = RayTracingGeometry->GetInitializer().TotalPrimitiveCount;
		UpdateParams.Geometry = RayTracingGeometry;
		UpdateParams.Buffer = MeshObject->GetRayTracingDynamicVertexBuffer();
		UpdateParams.bApplyWorldPositionOffset = true;
		Collector.AddRayTracingGeometryUpdate(FirstActiveView, MoveTemp(UpdateParams));
	}
	else if (bRequiresUpdate)
	{
		// No compute shader update required - just a BLAS build/update
		FRayTracingDynamicGeometryUpdateParams UpdateParams;
		UpdateParams.Geometry = RayTracingGeometry;
		Collector.AddRayTracingGeometryUpdate(FirstActiveView, MoveTemp(UpdateParams));
	}

	FRayTracingInstance RayTracingInstance;
	RayTracingInstance.Geometry = RayTracingGeometry;
	RayTracingInstance.MaterialsView = CollectorMeshBatches;
	RayTracingInstance.NumTransforms = 1; // Instance transforms are copied from GPUScene while building ray tracing instance buffer.

	for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ViewIndex++)
	{
		if ((VisibilityMap & (1 << ViewIndex)) == 0)
		{
			continue;
		}

		Collector.AddRayTracingInstance(ViewIndex, RayTracingInstance);
	}
}
#endif // RHI_RAYTRACING

SIZE_T FSkeletalMeshSceneProxy::GetTypeHash() const
{
	static size_t UniquePointer;
	return reinterpret_cast<size_t>(&UniquePointer);
}

bool FSkeletalMeshSceneProxy::HasDynamicIndirectShadowCasterRepresentation() const
{
	return CastsDynamicShadow() && CastsDynamicIndirectShadow();
}

void FSkeletalMeshSceneProxy::GetShadowShapes(FVector PreViewTranslation, TArray<FCapsuleShape3f>& OutCapsuleShapes) const
{
	SCOPE_CYCLE_COUNTER(STAT_GetShadowShapes);

	TConstArrayView<FMatrix44f> ReferenceToLocalMatrices = MeshObject->GetReferenceToLocalMatrices();
	const FMatrix& ProxyLocalToWorld = GetLocalToWorld();

	int32 CapsuleIndex = OutCapsuleShapes.Num();
	OutCapsuleShapes.SetNum(OutCapsuleShapes.Num() + ShadowCapsuleData.Num(), EAllowShrinking::No);

	for(const TPair<int32, FCapsuleShape>& CapsuleData : ShadowCapsuleData)
	{
		FMatrix ReferenceToWorld = ProxyLocalToWorld;
		if (ReferenceToLocalMatrices.IsValidIndex(CapsuleData.Key))
		{
			ReferenceToWorld = FMatrix(ReferenceToLocalMatrices[CapsuleData.Key]) * ProxyLocalToWorld;
		}
		const float MaxScale = ReferenceToWorld.GetScaleVector().GetMax();

		FCapsuleShape3f& NewCapsule = OutCapsuleShapes[CapsuleIndex++];

		NewCapsule.Center = (FVector4f)(ReferenceToWorld.TransformPosition(CapsuleData.Value.Center) + PreViewTranslation);
		NewCapsule.Radius = CapsuleData.Value.Radius * MaxScale;
		NewCapsule.Orientation = (FVector4f)ReferenceToWorld.TransformVector(CapsuleData.Value.Orientation).GetSafeNormal();
		NewCapsule.Length = CapsuleData.Value.Length * MaxScale;
	}
}

/**
 * Returns the world transform to use for drawing.
 * @param OutLocalToWorld - Will contain the local-to-world transform when the function returns.
 * @param OutWorldToLocal - Will contain the world-to-local transform when the function returns.
 */
bool FSkeletalMeshSceneProxy::GetWorldMatrices( FMatrix& OutLocalToWorld, FMatrix& OutWorldToLocal ) const
{
	OutLocalToWorld = GetLocalToWorld();
	if (OutLocalToWorld.GetScaledAxis(EAxis::X).IsNearlyZero(UE_SMALL_NUMBER) &&
		OutLocalToWorld.GetScaledAxis(EAxis::Y).IsNearlyZero(UE_SMALL_NUMBER) &&
		OutLocalToWorld.GetScaledAxis(EAxis::Z).IsNearlyZero(UE_SMALL_NUMBER))
	{
		return false;
	}
	OutWorldToLocal = GetLocalToWorld().InverseFast();
	return true;
}

/**
 * Relevance is always dynamic for skel meshes unless they are disabled
 */
FPrimitiveViewRelevance FSkeletalMeshSceneProxy::GetViewRelevance(const FSceneView* View) const
{
	// View relevance is updated once per frame per view across all views in the frame (including shadows) so we update the LOD level for next frame here.
	MeshObject->UpdateMinDesiredLODLevel(View, GetBounds());

	const auto& EngineShowFlags = View->Family->EngineShowFlags;

	const auto IsDynamic = [&]
	{
#if !(UE_BUILD_SHIPPING) || WITH_EDITOR
		return IsRichView(*View->Family)
			|| EngineShowFlags.As<FDebugShowFlags>().Bounds
			|| EngineShowFlags.As<FDebugShowFlags>().Bones
			|| EngineShowFlags.As<FDebugShowFlags>().Collision
			|| EngineShowFlags.As<FVisualizeShowFlags>().VisualizeGPUSkinCache
			|| EngineShowFlags.As<FVisualizeStaticShadowSkeletalMeshesShowFlags>().Enabled
			|| (IsSelected() && EngineShowFlags.As<FPrimitiveShowFlags>().VertexColors)
			|| bForceWireframe
			|| bHasSelectedInstances
#if WITH_EDITORONLY_DATA
			|| MeshObject->SelectedEditorMaterial != -1
			|| MeshObject->SelectedEditorSection != -1
			|| (PoseWatchDynamicData && !PoseWatchDynamicData->PoseWatches.IsEmpty())
#endif
			;
#else
		return false;
#endif
	};

	FPrimitiveViewRelevance Result;
	Result.bDrawRelevance = IsShown(View) && !!EngineShowFlags.As<FPrimitiveShowFlags>().SkeletalMeshes;
	Result.bShadowRelevance = IsShadowCast(View);
	Result.bStaticRelevance = (bRenderStatic || GSkeletalMeshUseCachedMDCs)
		&& MeshObject->SupportsStaticRelevance()
		// Switch to dynamic if the mesh object is not ready. GetDynamicMeshElements won't generate any mesh batch in this case.
		// Consequently, this mesh won't be drawn this frame but render time will be updated which triggers an update to the mesh object. 
		&& MeshObject->GetLOD() >= GetCurrentFirstLODIdx_Internal()
		&& !MeshObject->SkinningSceneExtensionPrivateData.NeedsStaticMeshRebuild()
		&& !IsDynamic();
	Result.bDynamicRelevance = ~Result.bStaticRelevance;
	Result.bRenderCustomDepth = ShouldRenderCustomDepth();
	Result.bRenderInMainPass = ShouldRenderInMainPass();
	Result.bRenderInDepthPass = ShouldRenderInDepthPass();
	Result.bUsesLightingChannels = GetLightingChannelMask() != GetDefaultLightingChannelMask();
	Result.bTranslucentSelfShadow = bCastVolumetricTranslucentShadow;
	
#if ENABLE_MESH_COMPONENT_DEBUG_RENDERING
	if (bRenderShadowStatic && EngineShowFlags.As<FVisualizeStaticShadowSkeletalMeshesShowFlags>().Enabled)
	{
		FMaterialRelevance LocalMaterialRelevance = MaterialRelevance;
		LocalMaterialRelevance |= GEngine->EmissiveMeshMaterial->GetRelevance_Concurrent(GetScene().GetShaderPlatform());
		LocalMaterialRelevance.SetPrimitiveViewRelevance(Result);
	}
	else
#endif
	{
		MaterialRelevance.SetPrimitiveViewRelevance(Result);
	}

#if !UE_BUILD_SHIPPING
	Result.bSeparateTranslucency |= EngineShowFlags.As<FDebugShowFlags>().Constraints;
#endif

#if WITH_EDITOR
	//only check these in the editor
	if (Result.bStaticRelevance)
	{
		Result.bEditorStaticSelectionRelevance = (IsSelected() || IsHovered() || WantsEditorEffects());

		Result.bEditorVisualizeLevelInstanceRelevance = IsEditingLevelInstanceChild();
	}
#endif

	Result.bVelocityRelevance = DrawsVelocity() && Result.bOpaque && Result.bRenderInMainPass;

	return Result;
}

bool FSkeletalMeshSceneProxy::CanBeOccluded() const
{
	return !MaterialRelevance.bDisableDepthTest && !MaterialRelevance.bPostMotionBlurTranslucency && !ShouldRenderCustomDepth();
}

bool FSkeletalMeshSceneProxy::IsUsingDistanceCullFade() const
{
	return MaterialRelevance.bUsesDistanceCullFade;
}

/** Util for getting LOD index currently used by this SceneProxy. */
int32 FSkeletalMeshSceneProxy::GetCurrentLODIndex()
{
	if(MeshObject)
	{
		return MeshObject->GetLOD();
	}
	else
	{
		return 0;
	}
}

PRAGMA_DISABLE_DEPRECATION_WARNINGS
void FSkeletalMeshSceneProxy::DebugDrawPhysicsAsset(int32 /*ViewIndex*/, FMeshElementCollector& /*Collector*/, const FEngineShowFlags& /*EngineShowFlags*/) const
{
	// Deprecated in UE 5.9. Collision physics-asset debug rendering now happens automatically inside
	// FSkeletalMeshSceneProxy::GetMeshElementsConditionallySelectable via UE::MeshComponentDebugRender::DrawSkinnedMeshCollision.
}
PRAGMA_ENABLE_DEPRECATION_WARNINGS

#if WITH_EDITOR
void FSkeletalMeshSceneProxy::DebugDrawPoseWatchSkeletons(int32 ViewIndex, FMeshElementCollector& Collector, const FEngineShowFlags& EngineShowFlags) const
{
	FPrimitiveDrawInterface* PDI = Collector.GetPDI(ViewIndex);

	if (PoseWatchDynamicData)
	{
		for (const FAnimNodePoseWatch& PoseWatch : PoseWatchDynamicData->PoseWatches)
		{
			SkeletalDebugRendering::DrawBonesFromPoseWatch(PDI, PoseWatch, true);
		}
	}
}
#endif

void FSkeletalMeshSceneProxy::DebugDrawSkeleton(int32 ViewIndex, FMeshElementCollector& Collector, const FEngineShowFlags& EngineShowFlags) const
{
#if ENABLE_MESH_COMPONENT_DEBUG_RENDERING
	const FMatrix& ProxyLocalToWorld = GetLocalToWorld();

	// Can't draw this, don't have ComponentSpaceTransforms. This happens with sk meshes rendered with FSkeletalMeshObjectStatic.
	if (!MeshObject || !MeshObject->GetComponentSpaceTransforms())
	{
		return;
	}

	FTransform LocalToWorldTransform(ProxyLocalToWorld);

	auto MakeRandomColorForSkeleton = [](uint32 InUID)
	{
		FRandomStream Stream((int32)InUID);
		const uint8 Hue = (uint8)(Stream.FRand()*255.f);
		return FLinearColor::MakeFromHSV8(Hue, 255, 255);
	};

	FPrimitiveDrawInterface* PDI = Collector.GetPDI(ViewIndex);
	TArray<FTransform>& ComponentSpaceTransforms = *MeshObject->GetComponentSpaceTransforms();
	const FReferenceSkeleton& RefSkeleton = SkinnedAsset->GetRefSkeleton();
	const int32 NumBones = FMath::Min(ComponentSpaceTransforms.Num(), RefSkeleton.GetNum());
	
	for (int32 Index = 0; Index < NumBones; ++Index)
	{
		const int32 ParentIndex = RefSkeleton.GetParentIndex(Index);
		FVector Start, End;
		
		FLinearColor LineColor = DebugDrawColor.Get(MakeRandomColorForSkeleton(GetPrimitiveComponentId().PrimIDValue));
		const FTransform Transform = ComponentSpaceTransforms[Index] * LocalToWorldTransform;

		if (ParentIndex >= 0)
		{
			Start = (ComponentSpaceTransforms[ParentIndex] * LocalToWorldTransform).GetLocation();
			End = Transform.GetLocation();
		}
		else
		{
			Start = LocalToWorldTransform.GetLocation();
			End = Transform.GetLocation();
		}

		if(EngineShowFlags.As<FDebugShowFlags>().Bones || bDrawDebugSkeleton)
		{
			if(CVarDebugDrawSimpleBones.GetValueOnRenderThread() != 0)
			{
				PDI->DrawLine(Start, End, LineColor, SDPG_Foreground, 0.0f, 1.0f);
			}
			else
			{
				SkeletalDebugRendering::DrawWireBone(PDI, Start, End, LineColor, SDPG_Foreground);
			}

			if(CVarDebugDrawBoneAxes.GetValueOnRenderThread() != 0)
			{
				SkeletalDebugRendering::DrawAxes(PDI, Transform, SDPG_Foreground);
			}
		}
	}
#endif
}

void FSkeletalMeshSceneProxy::DebugDrawStaticShadowIndicators(int32 ViewIndex, FMeshElementCollector& Collector, const FEngineShowFlags& EngineShowFlags) const
{
#if ENABLE_MESH_COMPONENT_DEBUG_RENDERING
	if (EngineShowFlags.As<FVisualizeStaticShadowSkeletalMeshesShowFlags>().Enabled)
	{
		const FLinearColor WireColor(1.0f, 0.0f, 1.0f, 1.0f);
		const FLinearColor FaceColor(1.0f, 0.0f, 1.0f, 0.25f);

		const FColoredMaterialRenderProxy* FaceMaterialRenderProxy = &Collector.AllocateOneFrameResource<FColoredMaterialRenderProxy>(GEngine->EmissiveMeshMaterial->GetRenderProxy(), FaceColor);
		FPrimitiveDrawInterface* PDI = Collector.GetPDI(ViewIndex);

		auto DrawTranslucentBox = [&](const FMatrix& BoxToWorld, const FBox& Box)
		{
			DrawWireBox(PDI, BoxToWorld, Box, WireColor, SDPG_World);

			FDynamicMeshBuilder MeshBuilder(FeatureLevel);

			for (int32 VertIndex = 0; VertIndex < 8; ++VertIndex)
			{
				FVector BoxVertex;
				BoxVertex.X = VertIndex & 0x1 ? Box.Max.X : Box.Min.X;
				BoxVertex.Y = VertIndex & 0x2 ? Box.Max.Y : Box.Min.Y;
				BoxVertex.Z = VertIndex & 0x4 ? Box.Max.Z : Box.Min.Z;
				MeshBuilder.AddVertex(FVector3f(BoxVertex), FVector2f::ZeroVector, FVector3f::XAxisVector, FVector3f::YAxisVector, FVector3f::ZAxisVector, FColor::White);
			}

			const int32 BoxIndices[6][4] =
			{
				{ 0, 2, 3, 1 },	// back, -z
				{ 4, 5, 7, 6 },	// front, +z
				{ 0, 4, 6, 2 },	// left, -x
				{ 1, 3, 7, 5 },	// right, +x,
				{ 0, 4, 5, 1 },	// bottom, -y
				{ 2, 3, 7, 6 }	// top, +y
			};

			for (int32 FaceIndex = 0; FaceIndex < 6; ++FaceIndex)
			{
				MeshBuilder.AddTriangle(BoxIndices[FaceIndex][0], BoxIndices[FaceIndex][2], BoxIndices[FaceIndex][1]);
				MeshBuilder.AddTriangle(BoxIndices[FaceIndex][0], BoxIndices[FaceIndex][3], BoxIndices[FaceIndex][2]);
			}

			MeshBuilder.GetMesh(BoxToWorld, FaceMaterialRenderProxy, SDPG_World, false, false, false, ViewIndex, Collector);
		};

		const FInstanceSceneDataBuffers* InstanceData = GetInstanceSceneDataBuffers();

		if (InstanceData && !InstanceData->IsInstanceDataGPUOnly() && InstanceData->GetNumInstances() > 0)
		{
			for (int32 InstanceIndex = 0; InstanceIndex < InstanceData->GetNumInstances(); ++InstanceIndex)
			{
				if (InstanceData->GetInstanceVisible(InstanceIndex))
				{
					DrawTranslucentBox(InstanceData->GetInstanceToWorld(InstanceIndex), InstanceData->GetInstanceLocalBounds(InstanceIndex).ToBox());
				}
			}
		}
		else
		{
			DrawTranslucentBox(GetLocalToWorld(), GetLocalBounds().GetBox());
		}
	}
#endif
}

void FSkeletalMeshSceneProxy::UpdateMorphMaterialUsage_GameThread(const FMorphTargetWeightMap& ActiveMorphTargets)
{
	if (MaterialsPendingMorphCheck_GameThread.IsEmpty() || !RenderData)
	{
		return;
	}

	const int32 NumMorphedLODs = FMath::Min(RenderData->LODRenderData.Num(), LODSections.Num());
	TSet<IMaterial*> MaterialsToSwap;
	for (const TPair<int32, int32>& ActiveMorphTarget : ActiveMorphTargets)
	{
		const int32 MorphIndex = ActiveMorphTarget.Key;
		for (int32 LODIndex = 0; LODIndex < NumMorphedLODs; LODIndex++)
		{
			const TArray<FMorphTargetLODRenderMetadata>& MorphMetadata = RenderData->LODRenderData[LODIndex].MorphTargetMetadata;
			if (!MorphMetadata.IsValidIndex(MorphIndex))
			{
				continue;
			}

			const TArray<FSectionElementInfo>& SectionElements = LODSections[LODIndex].SectionElements;
			for (const int32 SectionIndex : MorphMetadata[MorphIndex].SectionIndices)
			{
				if (!SectionElements.IsValidIndex(SectionIndex))
				{
					continue;
				}

				IMaterial* Material = SectionElements[SectionIndex].StreamingMaterial;
				if (!MaterialsPendingMorphCheck_GameThread.Remove(Material))
				{
					continue;
				}

				const UMaterialInterface* MaterialAsset = Material ? Material->GetSourceAsset() : nullptr;
				const bool bHasMorphUsage = MaterialAsset && MaterialAsset->CheckMaterialUsage_Concurrent(MATUSAGE_MorphTargets);
				if (!bHasMorphUsage)
				{
					MaterialsToSwap.Add(Material);
				}
			}
		}
	}

	if (MaterialsToSwap.IsEmpty())
	{
		return;
	}

	UMaterialInterface* DefaultMaterial = UMaterial::GetDefaultMaterial(MD_Surface);
	const FMaterialRelevance DefaultRelevance = DefaultMaterial->GetRelevance(GetScene().GetShaderPlatform());
	ENQUEUE_RENDER_COMMAND(UpdateSkelProxyLODSectionElementsCmd)(UE::RenderCommandPipe::SkeletalMesh,
		[this, MaterialsToSwap = MoveTemp(MaterialsToSwap), DefaultMaterial, DefaultRelevance]
		{
			for (FLODSectionElements& LODSection : LODSections)
			{
				for (FSectionElementInfo& SectionElement : LODSection.SectionElements)
				{
					if (MaterialsToSwap.Contains(SectionElement.Material))
					{
						SectionElement.Material = DefaultMaterial;
					}
				}
			}

			MaterialRelevance |= DefaultRelevance;
			bOpaqueOrMasked = MaterialRelevance.bOpaque || MaterialRelevance.bMasked;

			if (FPrimitiveSceneInfo* PrimitiveSceneInfo = GetPrimitiveSceneInfo())
			{
				GetScene().RequestStaticMeshRebuild(*PrimitiveSceneInfo);
			}
		});
}

#if WITH_EDITORONLY_DATA

bool FSkeletalMeshSceneProxy::GetPrimitiveDistance(int32 LODIndex, int32 SectionIndex, const FVector& ViewOrigin, float& PrimitiveDistance) const
{

	if (FPrimitiveSceneProxy::GetPrimitiveDistance(LODIndex, SectionIndex, ViewOrigin, PrimitiveDistance))
	{
		const float OneOverDistanceMultiplier = 1.f / FMath::Max<float>(UE_SMALL_NUMBER, StreamingDistanceMultiplier);
		PrimitiveDistance *= OneOverDistanceMultiplier;
		return true;
	}
	return false;
}

bool FSkeletalMeshSceneProxy::GetMeshUVDensities(int32 LODIndex, int32 SectionIndex, FVector4& WorldUVDensities) const
{
	if (LODSections.IsValidIndex(LODIndex) && LODSections[LODIndex].SectionElements.IsValidIndex(SectionIndex))
	{
		// The LOD-section data is stored per material index as it is only used for texture streaming currently.
		const int32 MaterialIndex = LODSections[LODIndex].SectionElements[SectionIndex].UseMaterialIndex;
		if (RenderData && RenderData->UVChannelDataPerMaterial.IsValidIndex(MaterialIndex))
		{
			const float TransformScale = GetLocalToWorld().GetMaximumAxisScale();
			const float* LocalUVDensities = RenderData->UVChannelDataPerMaterial[MaterialIndex].LocalUVDensities;

			WorldUVDensities.Set(
				LocalUVDensities[0] * TransformScale,
				LocalUVDensities[1] * TransformScale,
				LocalUVDensities[2] * TransformScale,
				LocalUVDensities[3] * TransformScale);
			
			return true;
		}
	}
	return FPrimitiveSceneProxy::GetMeshUVDensities(LODIndex, SectionIndex, WorldUVDensities);
}

bool FSkeletalMeshSceneProxy::GetMaterialTextureScales(int32 LODIndex, int32 SectionIndex, const FMaterialRenderProxy* MaterialRenderProxy, FVector4f* OneOverScales, FIntVector4* UVChannelIndices) const
{
	if (LODSections.IsValidIndex(LODIndex) && LODSections[LODIndex].SectionElements.IsValidIndex(SectionIndex))
	{
		const IMaterial* SectionMaterial = LODSections[LODIndex].SectionElements[SectionIndex].Material;
		const UMaterialInterface* Material = SectionMaterial ? SectionMaterial->GetSourceAsset() : nullptr;
		if (Material)
		{
			// This is thread safe because material texture data is only updated while the renderthread is idle.
			for (const FMaterialTextureInfo& TextureData : Material->GetTextureStreamingData())
			{
				const int32 TextureIndex = TextureData.TextureIndex;
				if (TextureData.IsValid(true))
				{
					OneOverScales[TextureIndex / 4][TextureIndex % 4] = 1.f / TextureData.SamplingScale;
					UVChannelIndices[TextureIndex / 4][TextureIndex % 4] = TextureData.UVChannelIndex;
				}
			}
			for (const FMaterialTextureInfo& TextureData : Material->GetPartial<FMaterialInterfaceBuildData>().TextureStreamingDataMissingEntries)
			{
				const int32 TextureIndex = TextureData.TextureIndex;
				if (TextureIndex >= 0 && TextureIndex < TEXSTREAM_MAX_NUM_TEXTURES_PER_MATERIAL)
				{
					OneOverScales[TextureIndex / 4][TextureIndex % 4] = 1.f;
					UVChannelIndices[TextureIndex / 4][TextureIndex % 4] = 0;
				}
			}
			return true;
		}
	}
	return false;
}
#endif

void FSkeletalMeshSceneProxy::OnTransformChanged(FRHICommandListBase& RHICmdList)
{
	// OnTransformChanged is called on the following frame after FSkeletalMeshObject::Update(), thus omit '+ 1' to frame number.
	MeshObject->RefreshClothingTransforms(GetLocalToWorld(), GetScene().GetFrameNumber());
}

bool FSkeletalMeshSceneProxy::GetInstanceWorldPositionOffsetDisableDistance(float& OutWPODisableDistance) const
{
	OutWPODisableDistance = WPODisableDistance;
	return WPODisableDistance > 0.f;
}

void FSkeletalMeshSceneProxy::SetWorldPositionOffsetDisableDistance_GameThread(int32 NewValue)
{
	check(IsInGameThread());
	ENQUEUE_RENDER_COMMAND(CmdSetSkelMeshWPODisableDistance)(
		[this, NewValue](FRHICommandList&)
		{
			const float NewFloatValue = static_cast<float>(NewValue);
			const bool bUpdate = !FMath::IsNearlyEqual(WPODisableDistance, NewFloatValue);
			const bool bToggleZero = bUpdate && (WPODisableDistance == 0.f || NewFloatValue == 0.f);
			if (bUpdate)
			{
				WPODisableDistance = NewFloatValue;
				if (FPrimitiveSceneInfo* PrimitiveSceneInfo = GetPrimitiveSceneInfo())
				{
					GetScene().RequestUniformBufferUpdate(*PrimitiveSceneInfo);
					GetScene().RequestGPUSceneUpdate(*PrimitiveSceneInfo, EPrimitiveDirtyState::ChangedOther);
					if (bToggleZero)
					{
						GetRendererModule().RequestStaticMeshUpdate(PrimitiveSceneInfo);
					}
				}
			}
		});
}

FSkinningSceneExtensionProxy* FSkeletalMeshSceneProxy::GetSkinningSceneExtensionProxy() const
{
	return SceneExtensionProxy.Get();
}
