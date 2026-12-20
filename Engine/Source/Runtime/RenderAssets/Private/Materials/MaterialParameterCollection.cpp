// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialParameterCollection.h"

#include "HAL/IConsoleManager.h"
#include "Materials/IMaterialBuildHost.h"
#include "Materials/IParameterCollectionHost.h"
#include "Misc/App.h"
#include "RenderAssetsLogs.h"
#include "RenderingAvailable.h"
#include "ShaderParameterMetadata.h"
#include "Templates/Tuple.h"
#include "UObject/UObjectIterator.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialParameterCollection)

static int32 GMaterialParameterCollectionMaxVectorStorage = 1280;
static FAutoConsoleVariableRef CVarMaterialParameterCollectionMaxVectorStorage(
	TEXT("r.MPC.MaxVectorStorage"),
	GMaterialParameterCollectionMaxVectorStorage,
	TEXT("The maximum number of vectors allowed in a parameter collection without generating a warning."),
	ECVF_RenderThreadSafe
);

UMaterialParameterCollection::UMaterialParameterCollection(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
	, ReleasedByRT(true)
{
	DefaultResource = nullptr;
}

void UMaterialParameterCollection::PostInitProperties()
{
	Super::PostInitProperties();

	if (LIKELY(!HasAnyFlags(RF_ClassDefaultObject) && FApp::CanEverRender()))
	{
		// Default resources are scene-less.
		DefaultResource = UE::Materials::GetParameterCollectionHost().CreateDefaultResource();
	}
}

void UMaterialParameterCollection::PostLoad()
{
	Super::PostLoad();

	if (Base)
	{
		// Determine if the structure of the Base has changed.
		if (BaseStateId != Base->StateId)
		{
			UpdateOverrides(Base);
		}
	}
	else
	{
		// Determine if there used to be a Base.
		if (BaseStateId != FGuid())
		{
			BaseStateId = FGuid();
			StateId = FGuid::NewGuid();
			ScalarParameterBaseOverrides.Empty();
			VectorParameterBaseOverrides.Empty();
		}
	}

	if (!StateId.IsValid())
	{
		StateId = FGuid::NewGuid();
	}

	CreateBufferStruct();
	SetupWorldParameterCollectionInstances();
	UpdateDefaultResource(true);
}

void UMaterialParameterCollection::SetupWorldParameterCollectionInstances()
{
	UE::Materials::GetParameterCollectionHost().AddCollectionToWorlds(*this);
}

bool UMaterialParameterCollection::IsReadyForFinishDestroy()
{
	bool bIsReady = Super::IsReadyForFinishDestroy();
	return bIsReady && ReleasedByRT;
}

void UMaterialParameterCollection::FinishDestroy()
{
	if (DefaultResource)
	{
		UE::Materials::GetParameterCollectionHost().DestroyDefaultResource(*DefaultResource);
		DefaultResource = nullptr;
	}

	Super::FinishDestroy();
}

#if WITH_EDITOR

int32 PreviousTotalVectorStorage = 0;

void UMaterialParameterCollection::PreEditChange(FProperty* PropertyThatWillChange)
{
	// On every call: an undo or a direct call reaches the tracker only through the notification of a modified object, which is
	// sent once per object per frame.
	UE::Materials::GetMaterialBuildHost().AsyncCache_CancelForEdit(*this);

	Super::PreEditChange(PropertyThatWillChange);

	PreviousTotalVectorStorage = GetTotalVectorStorage();
}

void UMaterialParameterCollection::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (Base && (!BaseStateId.IsValid() || BaseStateId != Base->StateId))
	{
		BaseStateId = Base->StateId;

		// Verify that a new Base does not create a circular dependency.
		for (UMaterialParameterCollection* BaseCollection = Base; BaseCollection; BaseCollection = BaseCollection->Base)
		{
			if (BaseCollection == this)
			{
				Base = nullptr;
				break;
			}
		}
	}

	if (!Base)
	{
		// Clear Base-dependent state.
		BaseStateId = FGuid();
		ScalarParameterBaseOverrides.Empty();
		VectorParameterBaseOverrides.Empty();
	}

	SanitizeParameters(&UMaterialParameterCollection::ScalarParameters);
	SanitizeParameters(&UMaterialParameterCollection::VectorParameters);

	// If the storage total has changed, an element has been added or removed, and we need to update the uniform buffer layout,
	// Which also requires recompiling any referencing materials
	int32 TotalVectorStorage = GetTotalVectorStorage();
	if (TotalVectorStorage != PreviousTotalVectorStorage)
	{
		// Generate a new Id so that unloaded materials that reference this collection will update correctly on load
		// Now that we changed the guid, we must recompile all materials which reference this collection
		StateId = FGuid::NewGuid();

		// Update the uniform buffer layout
		CreateBufferStruct();

		// If this collection is the base of another collection, the other collection must be updated.
		TArray<UMaterialParameterCollection*> DerivedCollections;
		for (TObjectIterator<UMaterialParameterCollection> It(RF_ClassDefaultObject, EInternalObjectFlags::Garbage); It; ++It)
		{
			UMaterialParameterCollection* Collection = *It;
			if (Collection != this && Collection->UpdateOverrides(this))
			{
				Collection->CreateBufferStruct();
				DerivedCollections.Add(Collection);
			}
		}

		// Recompile the materials that use this collection, and recreate the uniform buffers of every world's instances.
		UE::Materials::GetParameterCollectionHost().UpdateUsersOfEditedCollection(*this, /*bLayoutChanged*/ true, [this, &DerivedCollections]()
		{
			UpdateDefaultResource(true);

			// Updated the default resource of any derived collections that are loaded.
			for (UMaterialParameterCollection* DerivedCollection : DerivedCollections)
			{
				DerivedCollection->UpdateDefaultResource(true);
			}
		});
	}
	else
	{
		// If this collection is the base of another collection, the other collection must be updated.
		for (TObjectIterator<UMaterialParameterCollection> It(RF_ClassDefaultObject, EInternalObjectFlags::Garbage); It; ++It)
		{
			UMaterialParameterCollection* Collection = *It;
			if (Collection != this)
			{
				Collection->UpdateOverrides(this);
			}
		}

		// We didn't need to recreate the uniform buffer, just update its contents
		UE::Materials::GetParameterCollectionHost().UpdateUsersOfEditedCollection(*this, /*bLayoutChanged*/ false, [this]()
		{
			UpdateDefaultResource(false);
		});
	}

#if WITH_EDITOR
	CollectionChangedDelegate.Broadcast();
#endif

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

FName UMaterialParameterCollection::GetBaseParameterCollectionMemberName()
{
	return GET_MEMBER_NAME_CHECKED(UMaterialParameterCollection, Base);
}

#endif // WITH_EDITOR

TTuple<FString, int32> SplitParameterName(FName ParameterName)
{
	FString NameString;
	ParameterName.ToString(NameString);

	int32 Number = 0;
	int32 NumberStartIndex = NameString.FindLastCharByPredicate([](TCHAR Letter){ return !FChar::IsDigit(Letter); }) + 1;
	if (NumberStartIndex < NameString.Len())
	{
		ensure(TCString<TCHAR>::IsNumeric(&NameString[NumberStartIndex]));
		TTypeFromString<int32>::FromString(Number, &NameString[NumberStartIndex]);
		NameString.LeftInline(NumberStartIndex);
	}

	if (NameString.IsEmpty())
	{
		NameString = TEXT("Param");
	}

	return { MoveTemp(NameString), Number };
}

template<typename FCollectionParameterType>
void UMaterialParameterCollection::SanitizeParameters(TArray<FCollectionParameterType> UMaterialParameterCollection::* CollectionParameters)
{
	TSet<FGuid> ActiveParameterIds;
	TMap<FString, TSet<int32>> ActiveParameterNames;

	// Collect active parameter ids and names from any base collections.
	// SanitizeParameters should be called when base collections have already been sanitized.
	for (const UMaterialParameterCollection* BaseCollection = Base; BaseCollection; BaseCollection = BaseCollection->Base)
	{
		// Add each parameter in each base.
		for (int32 BaseParameterIndex = 0; BaseParameterIndex < (BaseCollection->*CollectionParameters).Num(); ++BaseParameterIndex)
		{
			const FCollectionParameterType& BaseCollectionParameter = (BaseCollection->*CollectionParameters)[BaseParameterIndex];

			// Update the set of active ids.
			ActiveParameterIds.Add(BaseCollectionParameter.Id);

			// Split the parameter name into a name and number.
			TTuple<FString, int32> ParameterNameAndNumber = SplitParameterName(BaseCollectionParameter.ParameterName);

			// Update the map of active parameter numbers.
			ActiveParameterNames.FindOrAdd(get<0>(ParameterNameAndNumber)).Add(get<1>(ParameterNameAndNumber));
		}
	}

	// Sanitize each parameter in the collection.
	for (int32 ParameterIndex = 0; ParameterIndex < (this->*CollectionParameters).Num(); ++ParameterIndex)
	{
		FCollectionParameterType& CollectionParameter = (this->*CollectionParameters)[ParameterIndex];

		// Ensure the parameter has a unique id.
		while (ActiveParameterIds.Contains(CollectionParameter.Id))
		{
			CollectionParameter.Id = FGuid::NewGuid();
		}
		ActiveParameterIds.Add(CollectionParameter.Id);

		// Split the parameter name into a name and number.
		TTuple<FString, int32> ParameterNameAndNumber = SplitParameterName(CollectionParameter.ParameterName);

		// Find the next available parameter number for the parameter name.
		int32 ParameterNumber = get<1>(ParameterNameAndNumber);
		TSet<int32>& ActiveParameterNumbers = ActiveParameterNames.FindOrAdd(get<0>(ParameterNameAndNumber));
		while (ActiveParameterNumbers.Contains(ParameterNumber))
		{
			++ParameterNumber;
		}
		ActiveParameterNumbers.Add(ParameterNumber);

		// If the parameter number has changed, update the parameter name.
		if (ParameterNumber != get<1>(ParameterNameAndNumber))
		{
			CollectionParameter.ParameterName = FName(*FString::Printf(TEXT("%s%u"), *get<0>(ParameterNameAndNumber), ParameterNumber));
		}
	}
}

bool UMaterialParameterCollection::UpdateOverrides(UMaterialParameterCollection* BaseCollection)
{
	if (!Base || (Base != BaseCollection && !Base->UpdateOverrides(BaseCollection)))
	{
		// Indicate that this collection is not based on the BaseCollection.
		return false;
	}

	// Ensure the collection's parameter names account for the base.
	SanitizeParameters(&UMaterialParameterCollection::ScalarParameters);
	SanitizeParameters(&UMaterialParameterCollection::VectorParameters);

	// If the BaseStateId is up-to-date, the base overrides should be as well.
	if (BaseStateId == Base->StateId)
	{
		return true;
	}

	BaseStateId = Base->StateId;

	// Generate a new Id so that unloaded materials that reference this collection will update correctly on load.
	// All materials that reference this collection must be recompiled.
	StateId = FGuid::NewGuid();

	// Remove missing scalar parameter overrides.
	TMap<FGuid, float> ScalarParameterBaseOverridesCache;
	Swap(ScalarParameterBaseOverridesCache, ScalarParameterBaseOverrides);
	ScalarParameterBaseOverrides.Empty(ScalarParameterBaseOverridesCache.Num());
	for (auto& Entry : ScalarParameterBaseOverridesCache)
	{
		if (Base->GetParameterName(Entry.Key) != NAME_None)
		{
			ScalarParameterBaseOverrides.Add(Entry);
		}
	}

	// Remove missing vector parameter overrides.
	TMap<FGuid, FLinearColor> VectorParameterBaseOverridesCache;
	Swap(VectorParameterBaseOverridesCache, VectorParameterBaseOverrides);
	VectorParameterBaseOverrides.Empty(VectorParameterBaseOverridesCache.Num());
	for (auto& Entry : VectorParameterBaseOverridesCache)
	{
		if (Base->GetParameterName(Entry.Key) != NAME_None)
		{
			VectorParameterBaseOverrides.Add(Entry);
		}
	}

	// Indicate that this collection is based on the BaseCollection.
	return true;
}

int32 UMaterialParameterCollection::GetScalarParameterIndexByName(FName ParameterName) const
{
	// loop over all the available scalar parameters and look for a name match
	for (int32 ParameterIndex = 0; ParameterIndex < ScalarParameters.Num(); ParameterIndex++)
	{
		if(ScalarParameters[ParameterIndex].ParameterName == ParameterName)
		{
			return ParameterIndex;
		}
	}
	// if not found, return -1
	return -1;
}

int32 UMaterialParameterCollection::GetVectorParameterIndexByName(FName ParameterName) const
{
	// loop over all the available vector parameters and look for a name match
	for (int32 ParameterIndex = 0; ParameterIndex < VectorParameters.Num(); ParameterIndex++)
	{
		if(VectorParameters[ParameterIndex].ParameterName == ParameterName)
		{
			return ParameterIndex;
		}
	}
	// if not found, return -1
	return -1;
}

TArray<FName> UMaterialParameterCollection::GetScalarParameterNames() const
{
	TArray<FName> Names;
	GetParameterNames(Names, false);
	return Names;
}

TArray<FName> UMaterialParameterCollection::GetVectorParameterNames() const
{
	TArray<FName> Names;
	GetParameterNames(Names, true);
	return Names;
}

float UMaterialParameterCollection::GetScalarParameterDefaultValue(FName ParameterName, bool& bParameterFound) const
{
	for (const UMaterialParameterCollection* BaseCollection = this; BaseCollection; BaseCollection = BaseCollection->Base)
	{
		// Search each base collection's scalar parameters for the named parameter.
		for (int32 ParameterIndex = 0; ParameterIndex < BaseCollection->ScalarParameters.Num(); ++ParameterIndex)
		{
			const FCollectionScalarParameter& CollectionParameter = BaseCollection->ScalarParameters[ParameterIndex];
			if (CollectionParameter.ParameterName == ParameterName)
			{
				bParameterFound = true;

				// Search each derived collection's overrides for the parameter's id.
				for (const UMaterialParameterCollection* OverrideCollection = this; OverrideCollection != BaseCollection; OverrideCollection = OverrideCollection->Base)
				{
					if (const float* OverrideValue = OverrideCollection->ScalarParameterBaseOverrides.Find(CollectionParameter.Id))
					{
						// Use the overridden value.
						return *OverrideValue;
					}
				}

				// Use the default value.
				return CollectionParameter.DefaultValue;
			}
		}
	}

	bParameterFound = false;
	return 0.f;
}

FLinearColor UMaterialParameterCollection::GetVectorParameterDefaultValue(FName ParameterName, bool& bParameterFound) const
{
	for (const UMaterialParameterCollection* BaseCollection = this; BaseCollection; BaseCollection = BaseCollection->Base)
	{
		// Search each base collection's vector parameters for the named parameter.
		for (int32 ParameterIndex = 0; ParameterIndex < BaseCollection->VectorParameters.Num(); ++ParameterIndex)
		{
			const FCollectionVectorParameter& CollectionParameter = BaseCollection->VectorParameters[ParameterIndex];
			if (CollectionParameter.ParameterName == ParameterName)
			{
				bParameterFound = true;

				// Search each derived collection's overrides for the parameter's id.
				for (const UMaterialParameterCollection* OverrideCollection = this; OverrideCollection != BaseCollection; OverrideCollection = OverrideCollection->Base)
				{
					if (const FLinearColor* OverrideValue = OverrideCollection->VectorParameterBaseOverrides.Find(CollectionParameter.Id))
					{
						// Use the overridden value.
						return *OverrideValue;
					}
				}

				// Use the default value.
				return CollectionParameter.DefaultValue;
			}
		}
	}

	bParameterFound = false;
	return FLinearColor::Black;
}

UMaterialParameterCollection* UMaterialParameterCollection::GetBaseParameterCollection() const
{
	return Base;
}

FName UMaterialParameterCollection::GetParameterName(const FGuid& Id) const
{
	for (const UMaterialParameterCollection* Collection = this; Collection; Collection = Collection->Base)
	{
		// Search each base collection's scalar parameters for the parameter's id.
		for (int32 ParameterIndex = 0; ParameterIndex < Collection->ScalarParameters.Num(); ++ParameterIndex)
		{
			const FCollectionScalarParameter& CollectionParameter = Collection->ScalarParameters[ParameterIndex];
			if (CollectionParameter.Id == Id)
			{
				return CollectionParameter.ParameterName;
			}
		}

		// Search each base collection's vector parameters for the parameter's id.
		for (int32 ParameterIndex = 0; ParameterIndex < Collection->VectorParameters.Num(); ++ParameterIndex)
		{
			const FCollectionVectorParameter& CollectionParameter = Collection->VectorParameters[ParameterIndex];
			if (CollectionParameter.Id == Id)
			{
				return CollectionParameter.ParameterName;
			}
		}
	}

	return NAME_None;
}

FGuid UMaterialParameterCollection::GetParameterId(FName ParameterName) const
{
	for (const UMaterialParameterCollection* Collection = this; Collection; Collection = Collection->Base)
	{
		// Search each base collection's scalar parameters for the named parameter.
		for (int32 ParameterIndex = 0; ParameterIndex < Collection->ScalarParameters.Num(); ++ParameterIndex)
		{
			const FCollectionScalarParameter& CollectionParameter = Collection->ScalarParameters[ParameterIndex];
			if (CollectionParameter.ParameterName == ParameterName)
			{
				return CollectionParameter.Id;
			}
		}

		// Search each base collection's vector parameters for the named parameter.
		for (int32 ParameterIndex = 0; ParameterIndex < Collection->VectorParameters.Num(); ++ParameterIndex)
		{
			const FCollectionVectorParameter& CollectionParameter = Collection->VectorParameters[ParameterIndex];
			if (CollectionParameter.ParameterName == ParameterName)
			{
				return CollectionParameter.Id;
			}
		}
	}

	return FGuid();
}

void UMaterialParameterCollection::GetParameterIndex(const FGuid& Id, int32& OutIndex, int32& OutComponentIndex) const
{
	OutIndex = -1;
	OutComponentIndex = -1;

	int32 ScalarParameterBase = GetTotalVectorStorage();
	for (const UMaterialParameterCollection* Collection = this; Collection; Collection = Collection->Base)
	{
		// Find this collection's scalar and vector parameter offsets into the vector storage.
		int32 VectorParameterBase = ScalarParameterBase - Collection->VectorParameters.Num();
		ScalarParameterBase = VectorParameterBase - FMath::DivideAndRoundUp(Collection->ScalarParameters.Num(), 4);

		// Search the scalar parameters for the parameter id.
		for (int32 ParameterIndex = 0; ParameterIndex < Collection->ScalarParameters.Num(); ++ParameterIndex)
		{
			const FCollectionScalarParameter& CollectionParameter = Collection->ScalarParameters[ParameterIndex];
			if (CollectionParameter.Id == Id)
			{
				// Scalar parameters are packed into float4's, so derive the indices accordingly.
				OutIndex = ScalarParameterBase + ParameterIndex / 4;
				OutComponentIndex = ParameterIndex % 4;
				return;
			}
		}

		// Search the vector parameters for the parameter id.
		for (int32 ParameterIndex = 0; ParameterIndex < Collection->VectorParameters.Num(); ++ParameterIndex)
		{
			const FCollectionVectorParameter& CollectionParameter = Collection->VectorParameters[ParameterIndex];
			if (CollectionParameter.Id == Id)
			{
				// Vector parameters don't use the component index.
				OutIndex = VectorParameterBase + ParameterIndex;
				return;
			}
		}
	}
}

int32 UMaterialParameterCollection::GetTotalVectorStorage() const
{
	// Sum the vector-aligned storage required for each collection's scalar and vector parameters.
	int32 NumVectors = FMath::DivideAndRoundUp(ScalarParameters.Num(), 4) + VectorParameters.Num();
	for (const UMaterialParameterCollection* Collection = Base; Collection; Collection = Collection->Base)
	{
		NumVectors += FMath::DivideAndRoundUp(Collection->ScalarParameters.Num(), 4) + Collection->VectorParameters.Num();
	}
	UE_CLOGF(NumVectors > GMaterialParameterCollectionMaxVectorStorage, LogMaterial, Warning,
		"'%ls' requires more than the maximum configured number of vectors of storage (%u) specified by the 'r.MPC.MaxVectorStorage' cvar.",
		*GetPathName(), GMaterialParameterCollectionMaxVectorStorage);
	return NumVectors;
}

int32 UMaterialParameterCollection::GetMaxVectorStorage()
{
	return GMaterialParameterCollectionMaxVectorStorage;
}

void UMaterialParameterCollection::GetParameterNames(TArray<FName>& OutParameterNames, bool bVectorParameters) const
{
	if (Base)
	{
		// Add base collection parameter names.
		Base->GetParameterNames(OutParameterNames, bVectorParameters);
	}

	if (bVectorParameters)
	{
		// Add each vector parameter name.
		for (int32 ParameterIndex = 0; ParameterIndex < VectorParameters.Num(); ++ParameterIndex)
		{
			const FCollectionVectorParameter& Parameter = VectorParameters[ParameterIndex];
			OutParameterNames.Add(Parameter.ParameterName);
		}
	}
	else
	{
		// Add each scalar parameter name.
		for (int32 ParameterIndex = 0; ParameterIndex < ScalarParameters.Num(); ++ParameterIndex)
		{
			const FCollectionScalarParameter& Parameter = ScalarParameters[ParameterIndex];
			OutParameterNames.Add(Parameter.ParameterName);
		}
	}
}

const FCollectionScalarParameter* UMaterialParameterCollection::GetScalarParameterByName(FName ParameterName) const
{
	// Search each collection's scalar parameters for the named parameter.
	for (const UMaterialParameterCollection* Collection = this; Collection; Collection = Collection->Base)
	{
		for (int32 ParameterIndex = 0; ParameterIndex < Collection->ScalarParameters.Num(); ++ParameterIndex)
		{
			const FCollectionScalarParameter& CollectionParameter = Collection->ScalarParameters[ParameterIndex];
			if (CollectionParameter.ParameterName == ParameterName)
			{
				return &CollectionParameter;
			}
		}
	}

	return nullptr;
}

const FCollectionVectorParameter* UMaterialParameterCollection::GetVectorParameterByName(FName ParameterName) const
{
	// Search each collection's vector parameters for the named parameter.
	for (const UMaterialParameterCollection* Collection = this; Collection; Collection = Collection->Base)
	{
		for (int32 ParameterIndex = 0; ParameterIndex < Collection->VectorParameters.Num(); ++ParameterIndex)
		{
			const FCollectionVectorParameter& CollectionParameter = Collection->VectorParameters[ParameterIndex];
			if (CollectionParameter.ParameterName == ParameterName)
			{
				return &CollectionParameter;
			}
		}
	}

	return nullptr;
}

void UMaterialParameterCollection::CreateBufferStruct()
{
	if (UNLIKELY(!FApp::CanEverRenderOrProduceRenderData()))
	{
		return;
	}

	TArray<FShaderParametersMetadata::FMember> Members;
	uint32 NextMemberOffset = 0;

	const uint32 NumVectors = GetTotalVectorStorage();
	new(Members) FShaderParametersMetadata::FMember(TEXT("Vectors"),TEXT(""),__LINE__,NextMemberOffset,UBMT_FLOAT32,EShaderPrecisionModifier::Half,1,4,NumVectors, nullptr);
	const uint32 VectorArraySize = NumVectors * sizeof(FVector4f);
	NextMemberOffset += VectorArraySize;
	const uint32 StructSize = Align(NextMemberOffset, SHADER_PARAMETER_STRUCT_ALIGNMENT);

	// If Collections ever get non-numeric resources (eg Textures), OutEnvironment.ResourceTableMap has a map by name
	// and the N ParameterCollection Uniform Buffers ALL are named "MaterialCollection" with different hashes!
	// (and the hlsl cbuffers are named MaterialCollection0, etc, so the names don't match the layout)
	UniformBufferStruct = MakeUnique<FShaderParametersMetadata>(
		FShaderParametersMetadata::EUseCase::DataDrivenUniformBuffer,
		EUniformBufferBindingFlags::Shader,
		TEXT("MaterialCollection"),
		TEXT("MaterialCollection"),
		TEXT("MaterialCollection"),
		nullptr,
		__FILE__,
		__LINE__,
		StructSize,
		Members
		);
}

void UMaterialParameterCollection::GetDefaultParameterData(TArray<FVector4f>& ParameterData) const
{
	GetParameterData(ParameterData, nullptr, nullptr);
}

void UMaterialParameterCollection::GetParameterData(TArray<FVector4f>& ParameterData, const TMap<FName, float>* ScalarParameterInstanceOverrides, const TMap<FName, FLinearColor>* VectorParameterInstanceOverrides) const
{
	// The memory layout created here must match the index assignment in UMaterialParameterCollection::GetParameterIndex

	// Allocate the vector storage.
	ParameterData.SetNum(GetTotalVectorStorage());

	int32 ScalarParameterBase = ParameterData.Num();
	for (const UMaterialParameterCollection* BaseCollection = this; BaseCollection; BaseCollection = BaseCollection->Base)
	{
		// Find this collection's scalar and vector parameter offsets into the vector storage.
		int32 VectorParameterBase = ScalarParameterBase - BaseCollection->VectorParameters.Num();
		ScalarParameterBase = VectorParameterBase - FMath::DivideAndRoundUp(BaseCollection->ScalarParameters.Num(), 4);

		// Set the value of each scalar parameter in this collection.
		for (int32 ParameterIndex = 0; ParameterIndex < BaseCollection->ScalarParameters.Num(); ++ParameterIndex)
		{
			const FCollectionScalarParameter& CollectionParameter = BaseCollection->ScalarParameters[ParameterIndex];
			FVector4f& CurrentVector = ParameterData[ScalarParameterBase + ParameterIndex / 4];

			// Pack into the appropriate component of this packed vector
			float& CurrentValue = CurrentVector[ParameterIndex % 4];

			// Determine if scalar instance parameters are available.
			if (ScalarParameterInstanceOverrides)
			{
				// Search the instance's scalar parameters for the named parameter.
				if (const float* OverrideValue = ScalarParameterInstanceOverrides->Find(CollectionParameter.ParameterName))
				{
					// Use the instance's parameter value.
					CurrentValue = *OverrideValue;
					continue;
				}
			}

			// Speculatively set the parameter value to the default.
			CurrentValue = CollectionParameter.DefaultValue;

			// Search the derived collections' scalar parameter overrides for the parameter id.
			for (const UMaterialParameterCollection* OverrideCollection = this; OverrideCollection != BaseCollection; OverrideCollection = OverrideCollection->Base)
			{
				if (const float* OverrideValue = OverrideCollection->ScalarParameterBaseOverrides.Find(CollectionParameter.Id))
				{
					// Use the overridden parameter value.
					CurrentValue = *OverrideValue;
					break;
				}
			}
		}

		// Set the value of each vector parameter in this collection.
		for (int32 ParameterIndex = 0; ParameterIndex < BaseCollection->VectorParameters.Num(); ++ParameterIndex)
		{
			const FCollectionVectorParameter& CollectionParameter = BaseCollection->VectorParameters[ParameterIndex];

			FVector4f& CurrentValue = ParameterData[VectorParameterBase + ParameterIndex];

			// Determine if vector instance parameters are available.
			if (VectorParameterInstanceOverrides)
			{
				// Search the instance's vector parameters for the named parameter.
				if (const FLinearColor* OverrideValue = VectorParameterInstanceOverrides->Find(CollectionParameter.ParameterName))
				{
					// Use the instance's parameter value.
					CurrentValue = *OverrideValue;
					continue;
				}
			}

			// Speculatively set the parameter value to the default.
			CurrentValue = CollectionParameter.DefaultValue;

			// Search the derived collections' vector parameter overrides for the parameter id.
			for (const UMaterialParameterCollection* OverrideCollection = this; OverrideCollection != BaseCollection; OverrideCollection = OverrideCollection->Base)
			{
				if (const FLinearColor* OverrideValue = OverrideCollection->VectorParameterBaseOverrides.Find(CollectionParameter.Id))
				{
					// Use the overridden parameter value.
					CurrentValue = *OverrideValue;
					break;
				}
			}
		}
	}
}

bool UMaterialParameterCollection::IsInstanceOf(const FGuid& CollectionStateId) const
{
	for (const UMaterialParameterCollection* BaseCollection = this; BaseCollection; BaseCollection = BaseCollection->Base)
	{
		if (BaseCollection->StateId == CollectionStateId)
		{
			return true;
		}
	}

	return false;
}

#if WITH_EDITOR
UE::RenderCore::FOnRenderingAvailableRegistration UMaterialParameterCollection::RenderingAvailableRegistration(ERenderingAvailablePhase::Resources, &UMaterialParameterCollection::HandleRenderingAvailable);

void UMaterialParameterCollection::HandleRenderingAvailable()
{
	UE::RenderCore::RedoForAllObjects<UMaterialParameterCollection>([](UMaterialParameterCollection& Collection)
	{
		// A cooked process that could not render skipped the uniform buffer struct in PostLoad too.
		if (!Collection.HasValidUniformBufferStruct())
		{
			Collection.CreateBufferStruct();
		}
		if (!Collection.DefaultResource)
		{
			// Belongs to no scene, so it is filled now.
			Collection.DefaultResource = UE::Materials::GetParameterCollectionHost().CreateDefaultResource();
			Collection.UpdateDefaultResource(/*bCreating*/ true);
		}
	});
}
#endif // WITH_EDITOR

void UMaterialParameterCollection::UpdateDefaultResource(bool bCreating)
{
	if (UNLIKELY(!FApp::CanEverRender()) || !DefaultResource)
	{
		return;
	}

	// Propagate the new values to the rendering thread.  The default resource belongs to no scene.
	TArray<FVector4f> ParameterData;
	GetDefaultParameterData(ParameterData);
	UE::Materials::GetParameterCollectionHost().UpdateDefaultResource(*DefaultResource, StateId, ParameterData, GetFName(), bCreating);
}
