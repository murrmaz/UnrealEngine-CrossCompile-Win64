// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ChaosClothAsset/ClothAssetBase.h"
#if WITH_EDITORONLY_DATA
#include "Animation/AnimationAsset.h"
#endif
#include "EditorFramework/AssetImportData.h"
#include "ChaosClothAsset/ClothAssetPrivate.h"
#include "ChaosClothAsset/ClothComponent.h"
#include "ChaosClothAsset/ClothEngineTools.h"
#include "ChaosClothAsset/ClothSimulationModel.h"
#include "ChaosClothAsset/SkeletalMeshConverterClassProvider.h"
#include "Components/SkeletalMeshComponent.h"
#if WITH_EDITORONLY_DATA
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#endif
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#if WITH_EDITOR
#include "Features/IModularFeatures.h"
#endif
#include "HAL/IConsoleManager.h"
#include "ProfilingDebugging/ResourceSize.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkinnedMeshComponentScopes.h"
#if WITH_EDITORONLY_DATA
#include "StructUtils/PropertyBag.h"
#endif
#include "UObject/AssetRegistryTagsContext.h"
#if WITH_EDITOR
#include "UObject/PackageReload.h"
#endif
#include "UObject/UObjectGlobals.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(ClothAssetBase)
namespace UE::Chaos::ClothAsset::Private
{

	const TCHAR* MinLodQualityLevelCVarName = TEXT("p.ClothAsset.MinLodQualityLevel");
	const TCHAR* MinLodQualityLevelScalabilitySection = TEXT("ViewDistanceQuality");
	int32 MinLodQualityLevel = -1;
	FAutoConsoleVariableRef CVarClothAssetMinLodQualityLevel(
		MinLodQualityLevelCVarName,
		MinLodQualityLevel,
		TEXT("The quality level for the Min stripping LOD. \n"),
		FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* /*Variable*/)
			{
#if WITH_EDITOR || PLATFORM_DESKTOP
				if (GEngine && GEngine->UseClothAssetMinLODPerQualityLevels)
				{
					for (TObjectIterator<UChaosClothAssetBase> It; It; ++It)
					{
						UChaosClothAssetBase* ClothAsset = *It;
						if (ClothAsset && ClothAsset->GetQualityLevelMinLod().PerQuality.Num() > 0)
						{
							FSkinnedMeshComponentRecreateRenderStateContext Context(ClothAsset, false);
						}
					}
				}
#endif
			}),
		ECVF_Scalability);

#if !UE_BUILD_SHIPPING
	FAutoConsoleCommandWithArgsAndOutputDevice CmdClothMemoryReport(
		TEXT("p.ClothAsset.MemoryReport"),
		TEXT("Outputs memory usage for the provided cloth asset name"),
		FConsoleCommandWithArgsAndOutputDeviceDelegate::CreateLambda([](TArray<FString> Args, FOutputDevice& Ar)
		{
			if (Args.Num() != 1)
			{
				Ar.Logf(TEXT("Invalid usage, should be: p.ClothAsset.MemoryReport <ObjectName>"));
				return;
			}

			const FString& ObjectName = Args[0];
			UChaosClothAssetBase* Obj = FindFirstObject<UChaosClothAssetBase>(*ObjectName, EFindFirstObjectOptions::None, ELogVerbosity::Warning, TEXT("p.ClothAsset.MemoryReport"));

			if (Obj)
			{
				UE_LOGF(LogChaosClothAsset, Display, "\n%ls", *Obj->BuildMemoryReport());
			}
		}),
		ECVF_Cheat
	);
#endif //!UE_BUILD_SHIPPING
}

UChaosClothAssetBase::UChaosClothAssetBase(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	MinQualityLevelLOD.SetQualityLevelCVarForCooking(UE::Chaos::ClothAsset::Private::MinLodQualityLevelCVarName, UE::Chaos::ClothAsset::Private::MinLodQualityLevelScalabilitySection);
}

TSharedPtr<const FChaosClothSimulationModel> UChaosClothAssetBase::GetClothSimulationModel(int32 ModelIndex) const
{
	return StaticCastSharedPtr<const FChaosClothSimulationModel>(GetSimulationModel(ModelIndex));
}

PRAGMA_DISABLE_DEPRECATION_WARNINGS
bool UChaosClothAssetBase::HasValidSimulationModels() const
{
	return HasValidClothSimulationModels();
}

int32 UChaosClothAssetBase::GetNumSimulationModels() const
{
	return GetNumClothSimulationModels();
}

FName UChaosClothAssetBase::GetSimulationModelName(int32 ModelIndex) const
{
	return GetClothSimulationModelName(ModelIndex);
}
PRAGMA_ENABLE_DEPRECATION_WARNINGS

TSharedPtr<const FChaosDeformableSimulationModelBase> UChaosClothAssetBase::GetSimulationModel(int32 ModelIndex) const
{
	return GetClothSimulationModel(ModelIndex);
}

TObjectPtr<UDataflowBaseContent> UChaosClothAssetBase::CreateDataflowContent()
{
	TObjectPtr<UDataflowBaseContent> DataflowContent = Super::CreateDataflowContent();

	DataflowContent->OnContentDataChanged.AddUObject(this, &UChaosClothAssetBase::UpdateSimulationActor);

	return DataflowContent;
}

void UChaosClothAssetBase::UpdateSimulationActor(TObjectPtr<AActor>& SimulationActor) const
{
	TInlineComponentArray<UChaosClothComponent*> ChaosClothComponents(SimulationActor);
	for(UChaosClothComponent* ClothComponent : ChaosClothComponents)
	{
		if(ClothComponent->GetAsset() == this)
		{
#if WITH_EDITOR
			// Update the config properties on the component from the asset.
			ClothComponent->UpdateConfigProperties();
#endif
		}
	}
}

#if WITH_EDITORONLY_DATA
namespace UE::Chaos::ClothAsset::Private
{
	const FName PreviewSkeletalMeshVariableName(TEXT("SkeletalMesh"));
	const FName PreviewAnimationVariableName(TEXT("AnimationAsset"));

	/** Return the override key of the public preview Blueprint variable matching the specified name, or NAME_None when the preview Blueprint has no such variable. */
	FName GetPreviewBlueprintVariableKey(const FDataflowInstance& DataflowInstance, const FName VariableName)
	{
		FName VariableKey = NAME_None;
		if (const UDataflow* const DataflowAsset = DataflowInstance.GetDataflowAsset())
		{
			if (const UBlueprintGeneratedClass* const BlueprintGeneratedClass = Cast<const UBlueprintGeneratedClass>(DataflowAsset->PreviewBlueprintClass))
			{
				if (const UBlueprint* const Blueprint = Cast<const UBlueprint>(BlueprintGeneratedClass->ClassGeneratedBy))
				{
					if (const FBPVariableDescription* const BPVariableDescription =
						Blueprint->NewVariables.FindByPredicate([VariableName](const FBPVariableDescription& Element)
							{
								return Element.VarName == VariableName &&
									!(Element.HasMetaData("BlueprintPrivate") && Element.GetMetaData("BlueprintPrivate") == TEXT("true"));
							}))
					{
						VariableKey = FName(BPVariableDescription->VarGuid.ToString());  // VarGuid instead of the VarName, because the variable name can change and FInstancedPropertyBag::SanitizePropertyName
					}
				}
			}
		}
		return VariableKey;
	}

	template<typename T>
	T* GetPreviewBlueprintVariable(const FDataflowInstance& DataflowInstance, const FName VariableName)
	{
		const FInstancedPropertyBag& BlueprintVariables = DataflowInstance.GetPreviewBlueprintVariableOverrides();
		const TValueOrError<T*, EPropertyBagResult> ValueOrError = BlueprintVariables.GetValueObject<T>(GetPreviewBlueprintVariableKey(DataflowInstance, VariableName));
		return ValueOrError.HasValue() ? ValueOrError.GetValue() : nullptr;
	}

	template<typename T>
	void SetPreviewBlueprintVariable(FDataflowInstance& DataflowInstance, const FName VariableName, T* const Value)
	{
		const FName VariableKey = GetPreviewBlueprintVariableKey(DataflowInstance, VariableName);
		if (!VariableKey.IsNone())
		{
			if (const FProperty* const Property = DataflowInstance.GetDataflowAsset()->PreviewBlueprintClass->FindPropertyByName(VariableName))  // The override must have the Blueprint variable type to be read by the preview scene
			{
				constexpr bool bOverwrite = false;  // Keep an existing override entry, only add the entry when it is missing
				FInstancedPropertyBag& BlueprintVariables = DataflowInstance.GetPreviewBlueprintVariableOverrides();
				BlueprintVariables.AddProperty(VariableKey, Property, bOverwrite);
				BlueprintVariables.SetValueObject(VariableKey, Value);
			}
		}
	}
}

void UChaosClothAssetBase::SetPreviewSceneSkeletalMesh(USkeletalMesh* Mesh)
{
	using namespace UE::Chaos::ClothAsset::Private;
	SetPreviewBlueprintVariable(GetDataflowInstance(), PreviewSkeletalMeshVariableName, Mesh);
}

USkeletalMesh* UChaosClothAssetBase::GetPreviewSceneSkeletalMesh() const
{
	using namespace UE::Chaos::ClothAsset::Private;
	return GetPreviewBlueprintVariable<USkeletalMesh>(GetDataflowInstance(), PreviewSkeletalMeshVariableName);
}

void UChaosClothAssetBase::SetPreviewSceneAnimation(UAnimationAsset* Animation)
{
	using namespace UE::Chaos::ClothAsset::Private;
	SetPreviewBlueprintVariable(GetDataflowInstance(), PreviewAnimationVariableName, Animation);
}

UAnimationAsset* UChaosClothAssetBase::GetPreviewSceneAnimation() const
{
	using namespace UE::Chaos::ClothAsset::Private;
	return GetPreviewBlueprintVariable<UAnimationAsset>(GetDataflowInstance(), PreviewAnimationVariableName);
}
#endif  // #if WITH_EDITORONLY_DATA

void UChaosClothAssetBase::PostLoad()
{
	Super::PostLoad();

#if WITH_EDITORONLY_DATA
	// Move the deprecated Cloth Editor preview assets to the unset Dataflow preview Blueprint variables
	if (!PreviewSceneSkeletalMesh_DEPRECATED.IsNull() && !GetPreviewSceneSkeletalMesh())
	{
		SetPreviewSceneSkeletalMesh(PreviewSceneSkeletalMesh_DEPRECATED.LoadSynchronous());
	}
	if (!PreviewSceneAnimation_DEPRECATED.IsNull() && !GetPreviewSceneAnimation())
	{
		SetPreviewSceneAnimation(PreviewSceneAnimation_DEPRECATED.LoadSynchronous());
	}
	PreviewSceneSkeletalMesh_DEPRECATED.Reset();
	PreviewSceneAnimation_DEPRECATED.Reset();
#endif  // WITH_EDITORONLY_DATA
}

void UChaosClothAssetBase::GetAssetRegistryTags(FAssetRegistryTagsContext Context) const
{
#if WITH_EDITORONLY_DATA
	if (AssetImportData)
	{
		// Create the standard asset registry tag with our asset import data info (source filename, timestamp, etc.)
		Context.AddTag(FAssetRegistryTag(SourceFileTagName(), AssetImportData->GetSourceData().ToJson(), FAssetRegistryTag::TT_Hidden));
	}
#endif

	Super::GetAssetRegistryTags(Context);
}

int32 UChaosClothAssetBase::GetMinLodQualityLevel() const
{
	return UE::Chaos::ClothAsset::Private::MinLodQualityLevel;
}

bool UChaosClothAssetBase::IsMinLodQualityLevelEnable() const
{
	return (GEngine && GEngine->UseClothAssetMinLODPerQualityLevels);
}

#if WITH_EDITOR
bool UChaosClothAssetBase::ExportToSkeletalMesh(USkeletalMesh& SkeletalMesh) const
{
	using namespace UE::Chaos::ClothAsset;
	using namespace UE::Geometry;

	const TArray<IClothAssetSkeletalMeshConverterClassProvider*> ClassProviders =
		IModularFeatures::Get().GetModularFeatureImplementations<IClothAssetSkeletalMeshConverterClassProvider>(IClothAssetSkeletalMeshConverterClassProvider::FeatureName);
	if (const IClothAssetSkeletalMeshConverterClassProvider* const ClassProvider = ClassProviders.Num() ? ClassProviders[0] : nullptr)
	{
		if (const TSubclassOf<UClothAssetSkeletalMeshConverter> ClothAssetSkeletalMeshConverterClass = ClassProvider->GetClothAssetSkeletalMeshConverter())
		{
			if (UClothAssetSkeletalMeshConverter* const ClothAssetSkeletalMeshConverter = ClothAssetSkeletalMeshConverterClass->GetDefaultObject<UClothAssetSkeletalMeshConverter>())
			{
				return ClothAssetSkeletalMeshConverter->ExportToSkeletalMesh(*this, SkeletalMesh);
			}
		}
	}
	else
	{
		UE_LOGF(LogChaosClothAsset, Error, "The export to SkeletalMesh has failed: Cannot find a SkeletalMesh converter. Make sure to enable the ChaosClothAssetEditor plugin.");
	}
	return false;
}

UChaosClothAssetBase* UChaosClothAssetBase::CreateSimModelPreviewAsset(
	const UChaosClothAssetBase& SourceAsset,
	UObject* Outer,
	EObjectFlags Flags,
	UMaterialInterface* Material)
{
	using namespace UE::Chaos::ClothAsset;

	// Build render data from the source asset's simulation models
	TUniquePtr<FSkeletalMeshRenderData> SimRenderData = FClothEngineTools::BuildSimPreviewRenderData(SourceAsset);
	if (!SimRenderData)
	{
		return nullptr;
	}

	// Create a transient asset of the same concrete type as the source
	UChaosClothAssetBase* const Preview = NewObject<UChaosClothAssetBase>(Outer, SourceAsset.GetClass(), NAME_None, Flags);

	// Apply the preview material
	Preview->Materials.Reset(1);
	if (Material)
	{
		constexpr bool bEnableShadowCasting = true;
		constexpr bool bRecomputeTangent = false;
		Preview->Materials.Emplace(Material, bEnableShadowCasting, bRecomputeTangent, Material->GetFName());
	}

	// Copy the reference skeleton and set up a single LOD
	Preview->SetReferenceSkeleton(&SourceAsset.GetRefSkeleton());
	Preview->LODInfo.Reset(1);
	Preview->LODInfo.AddDefaulted();

	// Assign the render data and finalize GPU resources
	Preview->SetResourceForRendering(MoveTemp(SimRenderData));
	Preview->CalculateBounds();
	if (FApp::CanEverRender())
	{
		Preview->InitResources();
	}
	Preview->CalculateInvRefMatrices();
	return Preview;
}
#endif  // #if WITH_EDITOR

