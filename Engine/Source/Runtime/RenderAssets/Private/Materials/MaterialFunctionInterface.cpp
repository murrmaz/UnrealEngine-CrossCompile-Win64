// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialFunctionInterface.h"

#include "HAL/IConsoleManager.h"
#include "MaterialShared.h"
#include "Materials/IMaterialBuildHost.h"
#include "Materials/IMaterialEditorOnlyDataHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialCookDeterminism.h"
#include "Materials/MaterialInterface.h"
#include "Serialization/ObjectReader.h"
#include "Serialization/ObjectWriter.h"
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/Package.h"
#include "UObject/UObjectPartials.h"

#if WITH_EDITOR
#include "Misc/DataValidation.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialFunctionInterface)

///////////////////////////////////////////////////////////////////////////////
// UMaterialFunctionInterface
///////////////////////////////////////////////////////////////////////////////
void UMaterialFunctionInterface::PostInitProperties()
{
	Super::PostInitProperties();

	// Initialize StateId to something unique, in case this is a new function
	if (!IsTemplate())
	{
		StateId = CookDeterminism::NewGuid(GetPathName(), CookDeterminism::ESeed::InterfaceInit);
	}
}

void UMaterialFunctionInterface::PostDuplicate(bool bDuplicateForPIE)
{
	Super::PostDuplicate(bDuplicateForPIE);

	static const auto CVarDuplicateVerbatim = IConsoleManager::Get().FindTConsoleVariableDataBool(TEXT("r.MaterialsDuplicateVerbatim"));
	const bool bKeepStateId = StateId.IsValid() && HasAnyFlags(RF_WasLoaded) && CVarDuplicateVerbatim->GetValueOnAnyThread();
	if (!bKeepStateId)
	{
		// Initialize StateId to something unique, in case this is a new function
		StateId = CookDeterminism::NewGuid(GetPathName(), CookDeterminism::ESeed::InterfaceDuplicate);
	}
}

void UMaterialFunctionInterface::PostLoad()
{
	Super::PostLoad();

#if WITH_EDITORONLY_DATA
	UObject* EditorOnlyData = UE::Materials::GetMaterialEditorOnlyDataHost().GetEditorOnlyDataObject(*this);
	if (EditorOnlyData && !GetPackage()->HasAnyPackageFlags(PKG_Cooked))
	{
		// Test for badly named EditorOnlyData objects
		const FString EditorOnlyDataName = UE::Materials::GetEditorOnlyDataName(*GetName());
		if (EditorOnlyData->GetName() != EditorOnlyDataName)
		{
			UObject* CorrectEditorOnlyDataObj = StaticFindObject(EditorOnlyData->GetClass(), EditorOnlyData->GetOuter(), *EditorOnlyDataName, EFindObjectFlags::ExactClass);
			if (CorrectEditorOnlyDataObj)
			{
				// Copy data to correct EditorOnlyObject
				TArray<uint8> Data;
				FObjectWriter Ar(EditorOnlyData, Data);
				FObjectReader(CorrectEditorOnlyDataObj, Data);

				// Point EditorOnlyData to the right object
				UE::Materials::GetMaterialEditorOnlyDataHost().SetEditorOnlyDataObject(*this, CorrectEditorOnlyDataObj);
			}
		}
	}
#endif

	if (!StateId.IsValid())
	{
		StateId = CookDeterminism::NewGuid(GetPathName(), CookDeterminism::ESeed::InterfacePostLoad);
	}
}

#if WITH_EDITORONLY_DATA
void UMaterialFunctionInterface::DeclareConstructClasses(TArray<FTopLevelAssetPath>& OutConstructClasses, const UClass* SpecificSubclass)
{
	Super::DeclareConstructClasses(OutConstructClasses, SpecificSubclass);
	if (const UClass* EditorOnlyDataClass = UE::Materials::GetMaterialEditorOnlyDataHost().GetEditorOnlyDataClass(*GetDefault<UMaterialFunctionInterface>()))
	{
		OutConstructClasses.Add(FTopLevelAssetPath(EditorOnlyDataClass));
	}
}
#endif

void UMaterialFunctionInterface::GetAssetRegistryTags(FAssetRegistryTagsContext Context) const
{
	Super::GetAssetRegistryTags(Context);

#if WITH_EDITORONLY_DATA
	for (FName TagName : { GET_MEMBER_NAME_CHECKED(UMaterialFunctionInterface, CombinedInputTypes),
		GET_MEMBER_NAME_CHECKED(UMaterialFunctionInterface, CombinedOutputTypes) })
	{
		// Hide the combined input/output types as they are only needed in code
		if (FAssetRegistryTag* AssetTag = Context.FindTag(TagName); AssetTag)
		{
			AssetTag->Type = UObject::FAssetRegistryTag::TT_Hidden;
		}
	}
#endif
#if WITH_EDITOR
	UE::CoreUObject::Partials::GetAssetRegistryTags(*StaticClass(), *this, Context);
#endif
}

bool UMaterialFunctionInterface::Rename(const TCHAR* NewName, UObject* NewOuter, ERenameFlags Flags)
{
	bool bRenamed = Super::Rename(NewName, NewOuter, Flags);
#if WITH_EDITORONLY_DATA
	// if we have EditorOnlyData, also rename it if we are changing the material's name
	UObject* EditorOnlyData = UE::Materials::GetMaterialEditorOnlyDataHost().GetEditorOnlyDataObject(*this);
	if (bRenamed && NewName && EditorOnlyData)
	{
		FString EditorOnlyDataName = UE::Materials::GetEditorOnlyDataName(NewName);
		bRenamed = EditorOnlyData->Rename(*EditorOnlyDataName, nullptr, Flags);
	}
#endif
	return bRenamed;
}

UMaterialFunctionInterface* UMaterialFunctionInterface::GetBaseFunctionInterface()
{
	return nullptr;
}

const UMaterialFunctionInterface* UMaterialFunctionInterface::GetBaseFunctionInterface() const
{
	return nullptr;
}

#if WITH_EDITORONLY_DATA

TConstArrayView<TObjectPtr<UMaterialExpression>> UMaterialFunctionInterface::GetExpressions() const
{
	const UMaterialFunctionInterface* BaseFunction = GetBaseFunctionInterface();
	if (BaseFunction && BaseFunction != this)
	{
		return BaseFunction->GetExpressions();
	}
	return TConstArrayView<TObjectPtr<UMaterialExpression>>();
}

#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR

const FString& UMaterialFunctionInterface::GetDescription() const
{
	return GetDescriptionText().ToString();
}

const FText& UMaterialFunctionInterface::GetDescriptionText() const
{
	const UMaterialFunctionInterface* BaseFunction = GetBaseFunctionInterface();
	return (BaseFunction && BaseFunction != this) ? BaseFunction->GetDescriptionText() : FText::GetEmpty();
}

bool UMaterialFunctionInterface::GetReentrantFlag() const
{
	const UMaterialFunctionInterface* BaseFunction = GetBaseFunctionInterface();
	if (BaseFunction && BaseFunction != this)
	{
		return BaseFunction->GetReentrantFlag();
	}
	return false;
}

void UMaterialFunctionInterface::SetReentrantFlag(bool bIsReentrant)
{
	UMaterialFunctionInterface* BaseFunction = GetBaseFunctionInterface();
	if (BaseFunction && BaseFunction != this)
	{
		BaseFunction->SetReentrantFlag(bIsReentrant);
	}
}

void UMaterialFunctionInterface::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	#if 0 // temporary to unblock people, tracked as UE-109810
	{
		FMaterialUpdateContext UpdateContext;
		ForceRecompileForRendering(UpdateContext, nullptr);
	}
	#endif
	Super::PostEditChangeProperty(PropertyChangedEvent);
	UE::CoreUObject::Partials::PostEditChangeProperty(*StaticClass(), *this, PropertyChangedEvent);
}

EDataValidationResult UMaterialFunctionInterface::IsDataValid(FDataValidationContext& Context) const
{
	return CombineDataValidationResults(Super::IsDataValid(Context), UE::CoreUObject::Partials::IsDataValid(*StaticClass(), *this, Context));
}

void UMaterialFunctionInterface::PreEditChange(FProperty* PropertyAboutToChange)
{
	// On every call: an undo or a direct call reaches the tracker only through the notification of a modified object, which is
	// sent once per object per frame.
	UE::Materials::GetMaterialBuildHost().AsyncCache_CancelForEdit(*this);

	Super::PreEditChange(PropertyAboutToChange);
}

bool UMaterialFunctionInterface::Modify(bool bAlwaysMarkDirty)
{
	// The expression collection lives on the editor-only data, so it must be recorded for undo along with the function.
	if (UObject* EditorOnlyData = UE::Materials::GetMaterialEditorOnlyDataHost().GetEditorOnlyDataObject(*this))
	{
		EditorOnlyData->Modify(bAlwaysMarkDirty);
	}
	return Super::Modify(bAlwaysMarkDirty);
}

void UMaterialFunctionInterface::ForceRecompileForRendering(FMaterialUpdateContext& UpdateContext, UMaterial* InPreviewMaterial)
{
	UE::Materials::GetMaterialBuildHost().MaterialFunctionInterface_ForceRecompileForRendering(*this, UpdateContext, InPreviewMaterial);
}

#endif // WITH_EDITOR

#if WITH_EDITORONLY_DATA
UMaterialFunctionInterfaceEditorOnlyData* UMaterialFunctionInterface::GetEditorOnlyData()
{
	return UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialFunctionInterfaceEditorOnlyData(*this);
}

const UMaterialFunctionInterfaceEditorOnlyData* UMaterialFunctionInterface::GetEditorOnlyData() const
{
	return UE::Materials::GetMaterialEditorOnlyDataHost().GetMaterialFunctionInterfaceEditorOnlyData(*this);
}
#endif // WITH_EDITORONLY_DATA
