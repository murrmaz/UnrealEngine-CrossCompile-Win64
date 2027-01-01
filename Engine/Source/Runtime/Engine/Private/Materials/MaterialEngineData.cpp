// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialEngineData.h"
#include "Materials/MaterialInstanceConstantEngineData.h"
#include "Materials/MaterialInstanceDynamicEngineData.h"
#include "Materials/MaterialInstanceEngineData.h"
#include "Materials/MaterialInterfaceEngineData.h"

#include "Engine/Engine.h"
#include "Engine/NeuralProfile.h"
#include "Engine/Texture.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureStreamingTypes.h"
#include "Engine/ToonProfile.h"
#include "MaterialCachedData.h"
#include "MaterialDomain.h"
#include "Materials/IMaterialHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInstanceSupport.h"
#include "Materials/MaterialRenderProxy.h"
#include "MaterialShared.h"
#include "PhysicalMaterials/PhysicalMaterial.h"
#include "PhysicalMaterials/PhysicalMaterialMask.h"
#include "Rendering/ToonProfileAtlas.h"
#include "RenderingThread.h"
#include "SceneManagement.h"
#include "SceneView.h"
#include "Streaming/StreamableRenderResourceState.h"
#include "Streaming/TextureStreamingHelpers.h"
#include "UObject/FortniteMainBranchObjectVersion.h"

#if WITH_EDITORONLY_DATA
#include "EditorFramework/AssetImportData.h"
#include "Materials/MaterialInterfaceBuildData.h"
#endif

#if WITH_EDITOR
#include "Materials/MaterialUpdateContext.h"
#include "ObjectCacheEventSink.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialEngineData)
#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialInstanceConstantEngineData)
#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialInstanceDynamicEngineData)
#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialInstanceEngineData)
#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialInterfaceEngineData)

static EMaterialGetParameterValueFlags MakeEngineParameterValueFlags(bool bOveriddenOnly)
{
	EMaterialGetParameterValueFlags Result = EMaterialGetParameterValueFlags::CheckInstanceOverrides;
	if (!bOveriddenOnly)
	{
		Result |= EMaterialGetParameterValueFlags::CheckNonOverrides;
	}
	return Result;
}

static FPostProcessMaterialNode* FindExistingBlendablePostProcessNode(const FFinalPostProcessSettings& Dest, const UMaterialInterface* Material, const UMaterial* Base)
{
	EBlendableLocation Location = Material->GetBlendableLocation(Base);
	int32 Priority = Material->GetBlendablePriority(Base);

	FBlendableEntry* Iterator = nullptr;

	for (FPostProcessMaterialNode* DataPtr = Dest.BlendableManager.IterateBlendables<FPostProcessMaterialNode>(Iterator); DataPtr; DataPtr = Dest.BlendableManager.IterateBlendables<FPostProcessMaterialNode>(Iterator))
	{
		// Only consider materials that are set as blendable, and only nodes with a MID: the caller blends into the node
		// through GetMID(). For a matching node built without a MID this returns null, and OverrideBlendableSettings pushes
		// a new node with a MID from View.State->GetReusableMID.
		if (DataPtr->GetIsBlendable() && DataPtr->HasMID() && DataPtr->GetLocation() == Location && DataPtr->GetPriority() == Priority && DataPtr->GetMID()->GetMaterial() == Base)
		{
			return DataPtr;
		}
	}

	return nullptr;
}

FMaterialInterfaceEngineData::FMaterialInterfaceEngineData() = default;
FMaterialInterfaceEngineData::~FMaterialInterfaceEngineData() = default;

UPhysicalMaterial* FMaterialInterfaceEngineData::GetPhysicalMaterial() const
{
	LowLevelFatalError(TEXT("Pure virtual not implemented (%s)"), TEXT("FMaterialInterfaceEngineData::GetPhysicalMaterial"));
	return nullptr;
}

UPhysicalMaterialMask* FMaterialInterfaceEngineData::GetPhysicalMaterialMask() const
{
	LowLevelFatalError(TEXT("Pure virtual not implemented (%s)"), TEXT("FMaterialInterfaceEngineData::GetPhysicalMaterialMask"));
	return nullptr;
}

UPhysicalMaterial* FMaterialInterfaceEngineData::GetPhysicalMaterialFromMap(int32 Index) const
{
	LowLevelFatalError(TEXT("Pure virtual not implemented (%s)"), TEXT("FMaterialInterfaceEngineData::GetPhysicalMaterialFromMap"));
	return nullptr;
}

void FMaterialInterfaceEngineData::OverrideBlendableSettings(FSceneView& View, float Weight) const
{
	check(Weight > 0.0f && Weight <= 1.0f);

	const UMaterialInterface& Owner = GetOwner();
	FFinalPostProcessSettings& Dest = View.FinalPostProcessSettings;

	const UMaterial* Base = Owner.GetMaterial();

	// should we use UMaterial::GetDefaultMaterial(Domain) instead of skipping the material

	if (!Base || Base->MaterialDomain != MD_PostProcess)
	{
		return;
	}

	if (View.IsRuntimeReflectionCapture())
	{
		// Runtime reflection captures support applying a post process material, even when no View.State is set.
		// These can't use a MID because they have no View.State to store it on, but since it's a singleton material,
		// it can't blend, and so it doesn't need one.  The "const_cast" is unavoidable here, as FPostProcessMaterialNode
		// supports modification of the material interface when it's a MID, forcing the member to be non-const, but it
		// won't actually be modified when not a MID.
		FPostProcessMaterialNode MaterialNode(const_cast<UMaterialInterface*>(&Owner), Owner.GetBlendableLocation(Base), 0, false);
		Dest.BlendableManager.PushBlendableData(1.0f, MaterialNode);
		return;
	}
	else if (!View.State)
	{
		return;
	}

	// Materials that write to UserSceneTexture outputs are automatically non-blendable
	bool bIsBlendable = Base->bIsBlendable && Owner.GetUserSceneTextureOutput(Base) == NAME_None;

	FPostProcessMaterialNode* DestNode = bIsBlendable ? FindExistingBlendablePostProcessNode(Dest, &Owner, Base) : nullptr;

	// is this the first one of this material?
	if (!DestNode)
	{
		UMaterialInstanceDynamic* InitialMID = View.State->GetReusableMID(const_cast<UMaterialInterface*>(&Owner));

		if (InitialMID)
		{
			// If the initial node is faded in partly we add the base material (it's assumed to be the neutral state, see docs)
			// and then blend in the material instance (it it's the base there is no need for that)
			const UMaterialInterface* SourceData = (Weight < 1.0f) ? Base : &Owner;

			InitialMID->CopyScalarAndVectorParameters(*SourceData, View.GetShaderPlatform());

			FPostProcessMaterialNode InitialNode(InitialMID, Owner.GetBlendableLocation(Base), Owner.GetBlendablePriority(Base), bIsBlendable);

			// no blending needed on this one
			FPostProcessMaterialNode* InitialDestNode = Dest.BlendableManager.PushBlendableData(1.0f, InitialNode);

			if (Weight < 1.0f && &Owner != Base)
			{
				// We are not done, we still need to fade with SrcMID
				DestNode = InitialDestNode;
			}
		}
	}

	if (DestNode)
	{
		// we apply this material on top of an existing one
		UMaterialInstanceDynamic* DestMID = DestNode->GetMID();
		check(DestMID);

		// The blending functions below only work on instances, so skip blending if we are just a material interface.
		// This can happen in two scenarios:
		// 1. A wrong material type is assigned into the post process material array.
		// 2. The same material is placed in twice.  The MID lookup code above won't create two separate MIDs for the same
		//    material resulting in this code trying to blend a MID w/ a MaterialInterface.
		if (Owner.IsA<UMaterialInstance>())
		{
			// Attempt to cast the UMaterialInterface to a UMaterialInstance pointer.
			UMaterialInstance* SrcMI = static_cast<UMaterialInstance*>(const_cast<UMaterialInterface*>(&Owner));
			check(SrcMI);

			// Here we could check for Weight=1.0 and use copy instead of interpolate but that case quite likely not intended anyway.

			// a material already exists, blend (Scalar and Vector parameters) with existing ones
			DestMID->K2_InterpolateMaterialInstanceParams(DestMID, SrcMI, Weight);
		}
	}
}

uint32 FMaterialInterfaceEngineData::NumToonProfile_Internal() const
{
	return 0u;
}

UToonProfile* FMaterialInterfaceEngineData::GetToonProfile_Internal(uint32 Index) const
{
	return nullptr;
}

const FDefaultToonProfileEntry* FMaterialInterfaceEngineData::GetToonProfileEntry_Internal(uint32 Index) const
{
	return nullptr;
}

UToonProfile* FMaterialInterfaceEngineData::GetToonProfileOverride_Internal() const
{
	return nullptr;
}

UNeuralProfile* FMaterialInterfaceEngineData::GetNeuralProfile_Internal() const
{
	return nullptr;
}

bool FMaterialInterfaceEngineData::GetTextureCollectionParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, UTextureCollection*& OutValue, bool bOveriddenOnly) const
{
	FMaterialParameterMetadata Result;
	if (GetOwner().GetParameterValue(EMaterialParameterType::TextureCollection, ParameterInfo, Result, MakeEngineParameterValueFlags(bOveriddenOnly)))
	{
		OutValue = Result.Value.TextureCollection;
		return true;
	}
	return false;
}

bool FMaterialInterfaceEngineData::GetRuntimeVirtualTextureParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, URuntimeVirtualTexture*& OutValue, bool bOveriddenOnly) const
{
	FMaterialParameterMetadata Result;
	if (GetOwner().GetParameterValue(EMaterialParameterType::RuntimeVirtualTexture, ParameterInfo, Result, MakeEngineParameterValueFlags(bOveriddenOnly)))
	{
		OutValue = Result.Value.RuntimeVirtualTexture;
		return true;
	}
	return false;
}

bool FMaterialInterfaceEngineData::GetSparseVolumeTextureParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, USparseVolumeTexture*& OutValue, bool bOveriddenOnly) const
{
	FMaterialParameterMetadata Result;
	if (GetOwner().GetParameterValue(EMaterialParameterType::SparseVolumeTexture, ParameterInfo, Result, MakeEngineParameterValueFlags(bOveriddenOnly)))
	{
		OutValue = Result.Value.SparseVolumeTexture;
		return true;
	}
	return false;
}

bool FMaterialInterfaceEngineData::GetToonProfileParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, UToonProfile*& OutValue, bool bOveriddenOnly) const
{
	FMaterialParameterMetadata Result;
	if (GetOwner().GetParameterValue(EMaterialParameterType::ToonProfile, ParameterInfo, Result, MakeEngineParameterValueFlags(bOveriddenOnly)))
	{
		OutValue = Result.Value.ToonProfile;
		return true;
	}
	return false;
}

bool FMaterialInterfaceEngineData::GetFontParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, UFont*& OutFontValue, int32& OutFontPage, bool bOveriddenOnly) const
{
	FMaterialParameterMetadata Result;
	if (GetOwner().GetParameterValue(EMaterialParameterType::Font, ParameterInfo, Result, MakeEngineParameterValueFlags(bOveriddenOnly)))
	{
		OutFontValue = Result.Value.Font.Value;
		OutFontPage = Result.Value.Font.Page;
		return true;
	}
	return false;
}

void UE::MaterialEngine::GetStreamingRenderAssetPrimitiveInfo(
	const FMaterialCachedTexturesSamplingInfo& CachedSamplingInfo,
	const FBoxSphereBounds& ComponentBounds,
	const float ComponentScaling,
	const FMeshUVChannelInfo& InUVChannelData,
	const EMaterialQualityLevel::Type& MaterialQualityLevel,
	TArray<FStreamingRenderAssetPrimitiveInfo>& OutStreamingTextures)
{
	const TArray<uint16>& Mapping = CachedSamplingInfo.ShaderPlatformMapping.QualityMapping[MaterialQualityLevel];

	for (const uint16& SamplingInfoIndex : Mapping)
	{
		check(CachedSamplingInfo.TextureSamplingInfos.IsValidIndex(SamplingInfoIndex));
		const FTextureSamplingInfo& TextureSamplingInfo = CachedSamplingInfo.TextureSamplingInfos[SamplingInfoIndex];
		check(TextureSamplingInfo.Texture);

		const float TextureDensity = [&]
		{
			const float MaterialDensity = TextureSamplingInfo.GetTextureDensity(InUVChannelData);
			// fallback based on FStreamingTextureLevelContext::ProcessMaterial
			if (!MaterialDensity)
			{
				return InUVChannelData.LocalUVDensities[0];
			}
			return MaterialDensity;
		}();

		FStreamingRenderAssetPrimitiveInfo& Info = OutStreamingTextures.AddDefaulted_GetRef();
		Info.RenderAsset = TextureSamplingInfo.Texture;
		Info.TexelFactor = TextureDensity * ComponentScaling;
		Info.PackedRelativeBox = PackedRelativeBox_Identity;
		UnpackRelativeBox(ComponentBounds, Info.PackedRelativeBox, Info.Bounds);

		// checkSlow rather than ensure: this runs per-texture-per-primitive on every SSAM registration.
		// The invariant is that TextureDensity (from the cache or UV fallback) and ComponentScaling are finite;
		// non-finite values imply an upstream bug worth catching in Debug builds, not worth the per-call cost
		// in Development/Test/Shipping.
		checkSlow(FMath::IsFinite(Info.TexelFactor));
	}
}

FMaterialEngineData::FMaterialEngineData() = default;
FMaterialEngineData::~FMaterialEngineData() = default;

UPhysicalMaterial* FMaterialEngineData::GetPhysicalMaterial() const
{
	if (GEngine)
	{
		const FMaterialEngineProperties& EngineProps = GetOwner().GetPartial<FMaterialEngineProperties>();
		return (EngineProps.PhysMaterial != nullptr) ? EngineProps.PhysMaterial.Get() : GEngine->GetDefaultPhysMaterial();
	}
	return nullptr;
}

UPhysicalMaterialMask* FMaterialEngineData::GetPhysicalMaterialMask() const
{
	return GetOwner().GetPartial<FMaterialEngineProperties>().PhysMaterialMask;
}

UPhysicalMaterial* FMaterialEngineData::GetPhysicalMaterialFromMap(int32 Index) const
{
	if (Index >= 0 && Index < EPhysicalMaterialMaskColor::MAX)
	{
		return GetOwner().GetPartial<FMaterialEngineProperties>().PhysicalMaterialMap[Index];
	}
	return nullptr;
}

UNeuralProfile* FMaterialEngineData::GetNeuralProfile_Internal() const
{
	checkSlow(IsInGameThread());
	return NeuralProfile;
}

uint32 FMaterialEngineData::NumToonProfile_Internal() const
{
	return ToonProfiles.Num();
}

UToonProfile* FMaterialEngineData::GetToonProfile_Internal(uint32 Index) const
{
	checkSlow(IsInGameThread());
	check(Index < uint32(ToonProfiles.Num()));
	return ToonProfiles[Index].ToonProfile;
}

const FDefaultToonProfileEntry* FMaterialEngineData::GetToonProfileEntry_Internal(uint32 Index) const
{
	checkSlow(IsInGameThread());
	check(Index < uint32(ToonProfiles.Num()));
	return &ToonProfiles[Index];
}

TArrayView<const TObjectPtr<UPhysicalMaterial>> FMaterialEngineData::GetRenderTracePhysicalMaterialOutputs() const
{
	return MakeArrayView(GetOwner().GetPartial<FMaterialEngineProperties>().RenderTracePhysicalMaterialOutputs);
}

void FMaterialEngineData::SetRenderTracePhysicalMaterialOutputs(TArrayView<TObjectPtr<UPhysicalMaterial>> PhysicalMaterials)
{
	GetOwner().GetPartial<FMaterialEngineProperties>().RenderTracePhysicalMaterialOutputs = PhysicalMaterials;
}

FMaterialInstanceEngineData::FMaterialInstanceEngineData() = default;
FMaterialInstanceEngineData::~FMaterialInstanceEngineData() = default;

UPhysicalMaterial* FMaterialInstanceEngineData::GetPhysicalMaterial() const
{
	const UMaterialInstance& Owner = GetOwner();
	if (Owner.GetReentrantFlag())
	{
		return UMaterial::GetDefaultMaterial(MD_Surface)->GetPartial<FMaterialInterfaceEngineData>().GetPhysicalMaterial();
	}

	FMICReentranceGuard Guard(const_cast<UMaterialInstance*>(&Owner)); // should not need this to determine loop

	if (Owner.bOverridePhysMaterial)
	{
		const FMaterialInstanceEngineProperties& EngineProps = Owner.GetPartial<FMaterialInstanceEngineProperties>();
		if (EngineProps.PhysMaterial)
		{
			return EngineProps.PhysMaterial;
		}
		else
		{
			UPhysicalMaterial* DefaultPhysMaterial = GEngine->GetDefaultPhysMaterial();
			check(DefaultPhysMaterial != nullptr);
			return DefaultPhysMaterial;
		}
	}
	else if (Owner.Parent)
	{
		// If no physical material has been associated with this instance, simply use the parent's physical material.
		return Owner.Parent->GetPartial<FMaterialInterfaceEngineData>().GetPhysicalMaterial();
	}
	else
	{
		// no material specified and no parent, fall back to default physical material
		UPhysicalMaterial* DefaultPhysMaterial = GEngine->GetDefaultPhysMaterial();
		check(DefaultPhysMaterial != nullptr);
		return DefaultPhysMaterial;
	}
}

UPhysicalMaterialMask* FMaterialInstanceEngineData::GetPhysicalMaterialMask() const
{
	return nullptr;
}

UPhysicalMaterial* FMaterialInstanceEngineData::GetPhysicalMaterialFromMap(int32 Index) const
{
	if (Index < 0 || Index >= EPhysicalMaterialMaskColor::MAX)
	{
		return nullptr;
	}
	return GetOwner().GetPartial<FMaterialInstanceEngineProperties>().PhysicalMaterialMap[Index];
}

uint32 FMaterialInstanceEngineData::NumToonProfile_Internal() const
{
	// Return the toon profile count form the root material.
	checkSlow(IsInGameThread());
	return GetOwner().GetPartial<FMaterialInstanceEngineProperties>().MaterialInstanceToonProfiles.Num();
}

UToonProfile* FMaterialInstanceEngineData::GetToonProfile_Internal(uint32 Index) const
{
	// Return the Toon profile from the root material.
	checkSlow(IsInGameThread());
	const FMaterialInstanceEngineProperties& EngineProps = GetOwner().GetPartial<FMaterialInstanceEngineProperties>();
	check(Index < uint32(EngineProps.MaterialInstanceToonProfiles.Num()));
	return EngineProps.MaterialInstanceToonProfiles[Index].ToonProfile;
}

const FDefaultToonProfileEntry* FMaterialInstanceEngineData::GetToonProfileEntry_Internal(uint32 Index) const
{
	// Return the Toon profile from the root material.
	checkSlow(IsInGameThread());
	const FMaterialInstanceEngineProperties& EngineProps = GetOwner().GetPartial<FMaterialInstanceEngineProperties>();
	check(Index < uint32(EngineProps.MaterialInstanceToonProfiles.Num()));
	return &EngineProps.MaterialInstanceToonProfiles[Index];
}

UToonProfile* FMaterialInstanceEngineData::GetToonProfileOverride_Internal() const
{
	return nullptr;
}

FMaterialInstanceConstantEngineData::FMaterialInstanceConstantEngineData() = default;
FMaterialInstanceConstantEngineData::~FMaterialInstanceConstantEngineData() = default;

UPhysicalMaterialMask* FMaterialInstanceConstantEngineData::GetPhysicalMaterialMask() const
{
	return GetOwner().GetPartial<FMaterialInstanceConstantEngineProperties>().PhysMaterialMask;
}

UTextureCollection* FMaterialInstanceConstantEngineData::K2_GetTextureCollectionParameterValue(FName ParameterName)
{
	UTextureCollection* Result = nullptr;
	GetTextureCollectionParameterValue(ParameterName, Result);
	return Result;
}

FMaterialInstanceDynamicEngineData::FMaterialInstanceDynamicEngineData() = default;
FMaterialInstanceDynamicEngineData::~FMaterialInstanceDynamicEngineData() = default;

void FMaterialInstanceDynamicEngineData::SetRuntimeVirtualTextureParameterValue(FName ParameterName, URuntimeVirtualTexture* Value)
{
	GetOwner().SetRuntimeVirtualTextureParameterValueInternal(FMaterialParameterInfo(ParameterName), Value);
}

void FMaterialInstanceDynamicEngineData::SetRuntimeVirtualTextureParameterValueByInfo(const FMaterialParameterInfo& ParameterInfo, URuntimeVirtualTexture* Value)
{
	GetOwner().SetRuntimeVirtualTextureParameterValueInternal(ParameterInfo, Value);
}

void FMaterialInstanceDynamicEngineData::SetMaterialCacheFieldParameterValue(FName ParameterName, UMaterialCacheField* Value)
{
	GetOwner().SetMaterialCacheFieldParameterValueInternal(FMaterialParameterInfo(ParameterName), Value);
}

void FMaterialInstanceDynamicEngineData::SetMaterialCacheFieldParameterValueByInfo(const FMaterialParameterInfo& ParameterInfo, UMaterialCacheField* Value)
{
	GetOwner().SetMaterialCacheFieldParameterValueInternal(ParameterInfo, Value);
}

void FMaterialInstanceDynamicEngineData::SetSparseVolumeTextureParameterValue(FName ParameterName, USparseVolumeTexture* Value)
{
	GetOwner().SetSparseVolumeTextureParameterValueInternal(FMaterialParameterInfo(ParameterName), Value);
}

void FMaterialInstanceDynamicEngineData::SetTextureCollectionParameterValueByInfo(const FMaterialParameterInfo& ParameterInfo, UTextureCollection* Value)
{
	GetOwner().SetTextureCollectionParameterValueInternal(ParameterInfo, Value);
}

void FMaterialInstanceDynamicEngineData::SetTextureCollectionParameterValue(FName ParameterName, UTextureCollection* Value)
{
	FMaterialParameterInfo ParameterInfo(ParameterName);
	SetTextureCollectionParameterValueByInfo(ParameterInfo, Value);
}

UTextureCollection* FMaterialInstanceDynamicEngineData::K2_GetTextureCollectionParameterValueByInfo(const FMaterialParameterInfo& ParameterInfo)
{
	UTextureCollection* Result = nullptr;
	GetTextureCollectionParameterValue(ParameterInfo, Result);
	return Result;
}

UTextureCollection* FMaterialInstanceDynamicEngineData::K2_GetTextureCollectionParameterValue(FName ParameterName)
{
	FMaterialParameterInfo ParameterInfo(ParameterName);
	return K2_GetTextureCollectionParameterValueByInfo(ParameterInfo);
}

void FMaterialInstanceDynamicEngineData::SetFontParameterValue(const FMaterialParameterInfo& ParameterInfo, UFont* FontValue, int32 FontPage)
{
	GetOwner().SetFontParameterValueInternal(ParameterInfo, FontValue, FontPage);
}

void FMaterialInterfaceEngineData::BeginDestroy()
{
#if WITH_EDITOR
	FObjectCacheEventSink::NotifyMaterialDestroyed_Concurrent(&GetOwner());
#endif
}

bool FMaterialInstanceEngineExtension::AreRenderRelevantExtensionOverridesRedundant(const UMaterialInterface& Parent) const
{
	const FMaterialInterfaceEngineData& EngineData = GetOwner().GetPartial<FMaterialInterfaceEngineData>();
	const FMaterialInterfaceEngineData& ParentEngineData = Parent.GetPartial<FMaterialInterfaceEngineData>();

	if (Substrate::IsSubstrateEnabled())
	{
		const uint32 NumToonProfiles = EngineData.NumToonProfile_Internal();
		if (NumToonProfiles > 0)
		{
			if (NumToonProfiles == ParentEngineData.NumToonProfile_Internal())
			{
				for (uint32 i = 0; i < NumToonProfiles; ++i)
				{
					if (EngineData.GetToonProfileEntry_Internal(i)->ToonProfile != ParentEngineData.GetToonProfileEntry_Internal(i)->ToonProfile)
					{
						return false;
					}
				}
			}
			else
			{
				return false;
			}
		}
	}

	return true;
}

bool FMaterialInstanceEngineExtension::AreNonRenderExtensionOverridesRedundant(const UMaterialInterface& Parent) const
{
	const FMaterialInterfaceEngineData& EngineData = GetOwner().GetPartial<FMaterialInterfaceEngineData>();
	const FMaterialInterfaceEngineData& ParentEngineData = Parent.GetPartial<FMaterialInterfaceEngineData>();

	// Physical materials never reach the renderer; they only matter to the descriptor and cook consumers of IsRedundant().
	if (EngineData.GetPhysicalMaterial() != ParentEngineData.GetPhysicalMaterial())
	{
		return false;
	}
	for (int32 i = 0; i < EPhysicalMaterialMaskColor::MAX; ++i)
	{
		if (EngineData.GetPhysicalMaterialFromMap(i) != ParentEngineData.GetPhysicalMaterialFromMap(i))
		{
			return false;
		}
	}

	return true;
}

bool FMaterialInstanceEngineExtension::AreExtensionOverridesEquivalent(const UMaterialInstance& Other) const
{
	return GetOwner().GetPartial<FMaterialInstanceEngineProperties>().PhysMaterial == Other.GetPartial<FMaterialInstanceEngineProperties>().PhysMaterial;
}

const UE::Materials::FMaterialProfileType* FMaterialInstanceEngineExtension::GetToonProfileType() const
{
	return ToonProfile::GetMaterialProfileType();
}

void FMaterialInstanceEngineExtension::PropagateInstanceToonProfiles()
{
	UMaterialInstance& Instance = GetOwner();
	FMaterialInstanceEngineProperties& EngineProps = Instance.GetPartial<FMaterialInstanceEngineProperties>();
	EngineProps.MaterialInstanceToonProfiles.Empty();
	if (Instance.Parent)
	{
		// For toon profiles, we need to cache the overridden profiles on the instance proxy, or the parent profiles if not overriden.
		const FMaterialInterfaceEngineData& ParentEngineData = Instance.Parent->GetPartial<FMaterialInterfaceEngineData>();
		const uint32 NumProfileParameters = ParentEngineData.NumToonProfile_Internal();
		EngineProps.MaterialInstanceToonProfiles.Reserve(NumProfileParameters);
		for (uint32 Index = 0; Index < NumProfileParameters; ++Index)
		{
			const FDefaultToonProfileEntry* ParentEntry = ParentEngineData.GetToonProfileEntry_Internal(Index);
			if (ParentEntry)
			{
				FDefaultToonProfileEntry& NewEntry = EngineProps.MaterialInstanceToonProfiles.AddDefaulted_GetRef();

				UToonProfile* OverrideProfile = nullptr;
				if (Instance.GetPartial<FMaterialInterfaceEngineData>().GetToonProfileParameterValue(FHashedMaterialParameterInfo(ParentEntry->ParameterName), OverrideProfile)
					&& OverrideProfile != nullptr)
				{
					NewEntry.ToonProfile = OverrideProfile;
					NewEntry.ParameterName = ParentEntry->ParameterName;
				}
				else
				{
					NewEntry = *ParentEntry;
				}
			}
		}
	}
}

namespace UE::Materials::Private
{
/** Sends the profiles of the Engine data of Material to Proxy on the render thread. */
static void SyncEngineRenderProxyProfiles(UMaterialInterface& Material, FMaterialRenderProxy& Proxy)
{
	const FMaterialInterfaceEngineData& EngineData = Material.GetPartial<FMaterialInterfaceEngineData>();

	UMaterial* BaseMaterial = Material.GetMaterial();
	if (BaseMaterial && BaseMaterial->IsPostProcessMaterial())
	{
		struct FEntry
		{
			UNeuralProfile* Profile = nullptr;
			FNeuralProfileStruct Setting;
			FGuid Guid;
		};

		UNeuralProfile* LocalNeuralProfile = EngineData.GetNeuralProfile_Internal();

		if (LocalNeuralProfile)
		{
			FEntry Entry;
			Entry.Profile = LocalNeuralProfile;
			Entry.Setting = LocalNeuralProfile->Settings;
			Entry.Guid = LocalNeuralProfile->Guid;

			FMaterialRenderProxy* InProxy = &Proxy;
			const UE::Materials::FMaterialProfileRef NeuralRef{ NeuralProfile::GetMaterialProfileType(), LocalNeuralProfile };
			ENQUEUE_RENDER_COMMAND(UpdateMaterialRenderProxyNNEModelData)(
				[NeuralRef, InProxy, Entry, BaseMaterial](FRHICommandListImmediate& RHICmdList)
				{
					const uint32 AllocationId = NeuralProfile::AddOrUpdateProfile(Entry.Profile, Entry.Guid, Entry.Setting);
					check(AllocationId >= 0 && AllocationId < MAX_NEURAL_PROFILE_COUNT);

					BaseMaterial->NeuralProfileId = AllocationId;
					InProxy->SetNeuralProfileRT(NeuralRef);
				});
		}
	}

	if (Substrate::IsSubstrateEnabled())
	{
		FMaterialRenderProxy* InProxy = &Proxy;

		// Toon profiles
		{
			struct FEntry
			{
				UToonProfile* Profile = nullptr;
				FToonProfileStruct Settings;
				FName ParameterName;
				FGuid Guid;
			};
			TArray<FEntry> Entries;
			for (int32 It = 0, Count = EngineData.NumToonProfile_Internal(); It < Count; ++It)
			{
				FEntry& Entry = Entries.AddDefaulted_GetRef();
				const FDefaultToonProfileEntry* ToonProfileEntry = EngineData.GetToonProfileEntry_Internal(It);
				if (ToonProfileEntry && ToonProfileEntry->ToonProfile)
				{
					Entry.Profile = ToonProfileEntry->ToonProfile;
					Entry.Settings = ToonProfileEntry->ToonProfile->Settings;
					Entry.Guid = ToonProfileEntry->ToonProfile->Guid;
					Entry.ParameterName = ToonProfileEntry->ParameterName;
				}
			}

			if (Entries.Num() > 0)
			{
				const UE::Materials::FMaterialProfileType* ToonType = ToonProfile::GetMaterialProfileType();
				ENQUEUE_RENDER_COMMAND(UpdateMaterialRenderProxyToon)(
					[InProxy, Entries, ToonType](FRHICommandListImmediate& RHICmdList)
					{
						InProxy->ClearToonProfileRT();
						for (const FEntry& Entry : Entries)
						{
							if (Entry.Profile)
							{
								const uint32 AllocationId = ToonProfile::AddOrUpdateProfile(Entry.Profile, Entry.Guid, Entry.Settings);
								check(AllocationId >= 0 && AllocationId < MAX_TOON_PROFILE_COUNT);
							}
							InProxy->AddToonProfileRT({ ToonType, Entry.Profile }, Entry.ParameterName);
						}
					});
			}
		}
	}
}

#if WITH_EDITOR
/** Recompiles Material for rendering, with everything that renders with it. */
static void RecompileWithDependents(UMaterialInterface& Material)
{
	FMaterialUpdateContext UpdateContext;
	UpdateContext.AddMaterialInterface(&Material);
	Material.ForceRecompileForRendering();
}
#endif
} // namespace UE::Materials::Private

bool FMaterialEngineExtension::HasRenderTraceOutputs() const
{
	return GetOwner().GetPartial<FMaterialEngineData>().GetRenderTracePhysicalMaterialOutputs().Num() > 0;
}

void FMaterialEngineExtension::SyncRenderProxyProfiles(FMaterialRenderProxy& Proxy)
{
	UE::Materials::Private::SyncEngineRenderProxyProfiles(GetOwner(), Proxy);
}

#if WITH_EDITOR
void FMaterialEngineExtension::OnEditorMaterialChanged()
{
	FObjectCacheEventSink::NotifyMaterialChanged_Concurrent(&GetOwner());
}

void FMaterialEngineExtension::OnEditorReferencedTexturesChanged()
{
	FObjectCacheEventSink::NotifyReferencedTextureChanged_Concurrent(&GetOwner());
}

void FMaterialEngineExtension::RecompileWithDependents()
{
	UE::Materials::Private::RecompileWithDependents(GetOwner());
}
#endif

void FMaterialInstanceEngineExtension::SyncRenderProxyProfiles(FMaterialRenderProxy& Proxy)
{
	UE::Materials::Private::SyncEngineRenderProxyProfiles(GetOwner(), Proxy);
}

void FMaterialInstanceEngineExtension::SerializeLegacyExtensionData(FArchive& Ar)
{
#if WITH_EDITOR
	if (Ar.IsLoading() && Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::AddPhysMatOverrideFlag)
	{
		// Set flag on materials which had Phys Mat already overriden
		GetOwner().bOverridePhysMaterial = bool(GetOwner().GetPartial<FMaterialInstanceEngineProperties>().PhysMaterial);
	}
#endif
}

#if WITH_EDITOR
void FMaterialInstanceEngineExtension::OnEditorMaterialChanged()
{
	FObjectCacheEventSink::NotifyMaterialChanged_Concurrent(&GetOwner());
}

void FMaterialInstanceEngineExtension::OnEditorReferencedTexturesChanged()
{
	FObjectCacheEventSink::NotifyReferencedTextureChanged_Concurrent(&GetOwner());
}

void FMaterialInstanceEngineExtension::RecompileWithDependents()
{
	UE::Materials::Private::RecompileWithDependents(GetOwner());
}
#endif

#if WITH_EDITORONLY_DATA
namespace UE::Materials::Private
{
	/** The editor build data that materials and material instances share, kept in their FMaterialInterfaceBuildData. */
	struct FInterfaceBuildDataExtension
	{
		static bool IsTextureStreamingDataOutdated(const UMaterialInterface& Material, int32 CurrentVersion)
		{
			return Material.GetPartial<FMaterialInterfaceBuildData>().TextureStreamingDataVersion != CurrentVersion;
		}

		static bool IsTextureStreamingDataSorted(const UMaterialInterface& Material)
		{
			return Material.GetPartial<FMaterialInterfaceBuildData>().bTextureStreamingDataSorted;
		}

		static void SetTextureStreamingDataSorted(UMaterialInterface& Material, bool bSorted)
		{
			Material.GetPartial<FMaterialInterfaceBuildData>().bTextureStreamingDataSorted = bSorted;
		}

		static void ResetTextureStreamingDataBuildState(UMaterialInterface& Material, int32 Version)
		{
			FMaterialInterfaceBuildData& BuildData = Material.GetPartial<FMaterialInterfaceBuildData>();
			BuildData.bTextureStreamingDataSorted = false;
			BuildData.TextureStreamingDataMissingEntries.Empty();
			BuildData.TextureStreamingDataVersion = Version;
		}

		static bool GetAssetImportDataJson(const UMaterialInterface& Material, FString& OutJson)
		{
			const UAssetImportData* AssetImportData = Material.GetPartial<FMaterialInterfaceBuildData>().AssetImportData;
			if (AssetImportData)
			{
				OutJson = AssetImportData->GetSourceData().ToJson();
				return true;
			}
			return false;
		}

		static FGuid GetBuildLightingGuid(const UMaterialInterface& Material)
		{
			return Material.GetPartial<FMaterialInterfaceBuildData>().LightingGuid;
		}

		static void SetBuildLightingGuid(UMaterialInterface& Material, const FGuid& Guid)
		{
			Material.GetPartial<FMaterialInterfaceBuildData>().LightingGuid = Guid;
		}
	};
}

bool FMaterialEngineExtension::IsTextureStreamingDataOutdated(int32 CurrentVersion) const
{
	return UE::Materials::Private::FInterfaceBuildDataExtension::IsTextureStreamingDataOutdated(GetOwner(), CurrentVersion);
}

bool FMaterialEngineExtension::IsTextureStreamingDataSorted() const
{
	return UE::Materials::Private::FInterfaceBuildDataExtension::IsTextureStreamingDataSorted(GetOwner());
}

void FMaterialEngineExtension::SetTextureStreamingDataSorted(bool bSorted)
{
	UE::Materials::Private::FInterfaceBuildDataExtension::SetTextureStreamingDataSorted(GetOwner(), bSorted);
}

void FMaterialEngineExtension::ResetTextureStreamingDataBuildState(int32 Version)
{
	UE::Materials::Private::FInterfaceBuildDataExtension::ResetTextureStreamingDataBuildState(GetOwner(), Version);
}

bool FMaterialEngineExtension::GetAssetImportDataJson(FString& OutJson) const
{
	return UE::Materials::Private::FInterfaceBuildDataExtension::GetAssetImportDataJson(GetOwner(), OutJson);
}

FGuid FMaterialEngineExtension::GetBuildLightingGuid() const
{
	return UE::Materials::Private::FInterfaceBuildDataExtension::GetBuildLightingGuid(GetOwner());
}

void FMaterialEngineExtension::SetBuildLightingGuid(const FGuid& Guid)
{
	UE::Materials::Private::FInterfaceBuildDataExtension::SetBuildLightingGuid(GetOwner(), Guid);
}

bool FMaterialInstanceEngineExtension::IsTextureStreamingDataOutdated(int32 CurrentVersion) const
{
	return UE::Materials::Private::FInterfaceBuildDataExtension::IsTextureStreamingDataOutdated(GetOwner(), CurrentVersion);
}

bool FMaterialInstanceEngineExtension::IsTextureStreamingDataSorted() const
{
	return UE::Materials::Private::FInterfaceBuildDataExtension::IsTextureStreamingDataSorted(GetOwner());
}

void FMaterialInstanceEngineExtension::SetTextureStreamingDataSorted(bool bSorted)
{
	UE::Materials::Private::FInterfaceBuildDataExtension::SetTextureStreamingDataSorted(GetOwner(), bSorted);
}

void FMaterialInstanceEngineExtension::ResetTextureStreamingDataBuildState(int32 Version)
{
	UE::Materials::Private::FInterfaceBuildDataExtension::ResetTextureStreamingDataBuildState(GetOwner(), Version);
}

bool FMaterialInstanceEngineExtension::GetAssetImportDataJson(FString& OutJson) const
{
	return UE::Materials::Private::FInterfaceBuildDataExtension::GetAssetImportDataJson(GetOwner(), OutJson);
}

FGuid FMaterialInstanceEngineExtension::GetBuildLightingGuid() const
{
	return UE::Materials::Private::FInterfaceBuildDataExtension::GetBuildLightingGuid(GetOwner());
}

void FMaterialInstanceEngineExtension::SetBuildLightingGuid(const FGuid& Guid)
{
	UE::Materials::Private::FInterfaceBuildDataExtension::SetBuildLightingGuid(GetOwner(), Guid);
}
#endif // WITH_EDITORONLY_DATA
