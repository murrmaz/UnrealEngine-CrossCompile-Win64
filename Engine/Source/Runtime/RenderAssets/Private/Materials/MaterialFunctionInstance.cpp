// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialFunctionInstance.h"

#include "Curves/CurveLinearColor.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "Engine/Font.h"
#include "Engine/Texture.h"
#include "Engine/TextureCollection.h"
#include "Engine/ToonProfile.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"
#include "Materials/MaterialFunctionInterfaceExtension.h"
#include "RenderAssetsLogs.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "VT/RuntimeVirtualTexture.h"

#if WITH_EDITOR
#include "Misc/TransactionObjectEvent.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialFunctionInstance)

UMaterialFunctionInstance::UMaterialFunctionInstance(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
}

void UMaterialFunctionInstance::SetParent(UMaterialFunctionInterface* NewParent)
{
	Parent = NewParent;
	MaterialFunctionUsage = NewParent->GetMaterialFunctionUsage();
	Base = GetBaseFunction();

#if WITH_EDITOR
	// The new chain can add or remove a final ancestor, for this instance and the ones below it
	FMaterialFunctionInterfaceEditorFunctions& EditorFunctions = GetPartial<FMaterialFunctionInterfaceEditorFunctions>();
	EditorFunctions.EnforceFinal();
	if (GIsEditor && IsInGameThread())
	{
		EditorFunctions.EnforceFinalOnDescendants();
	}
#endif
}

EMaterialFunctionUsage UMaterialFunctionInstance::GetMaterialFunctionUsage()
{
	UMaterialFunctionInterface* BaseFunction = GetBaseFunction();
	return BaseFunction ? BaseFunction->GetMaterialFunctionUsage() : EMaterialFunctionUsage::Default;
}

UMaterialFunction* UMaterialFunctionInstance::GetBaseFunction(FMFRecursionGuard RecursionGuard)
{
	if (!Parent || RecursionGuard.Contains(this))
	{
		return nullptr;
	}

	RecursionGuard.Set(this);
	return Parent->GetBaseFunction(RecursionGuard);
}

const UMaterialFunction* UMaterialFunctionInstance::GetBaseFunction(FMFRecursionGuard RecursionGuard) const
{
	if (!Parent || RecursionGuard.Contains(this))
	{
		return nullptr;
	}

	RecursionGuard.Set(this);
	return Parent->GetBaseFunction(RecursionGuard);
}

UMaterialFunctionInterface* UMaterialFunctionInstance::GetBaseFunctionInterface()
{
	return GetBaseFunction();
}

const UMaterialFunctionInterface* UMaterialFunctionInstance::GetBaseFunctionInterface() const
{
	return GetBaseFunction();
}

#if WITH_EDITOR
void UMaterialFunctionInstance::PostTransacted(const FTransactionObjectEvent& TransactionEvent)
{
	Super::PostTransacted(TransactionEvent);

	// PostEditUndo gets no property change event naming bFinal or Parent, the transaction event does
	if (TransactionEvent.GetEventType() == ETransactionObjectEventType::UndoRedo
		&& (TransactionEvent.GetChangedProperties().Contains(GET_MEMBER_NAME_CHECKED(UMaterialFunctionInstance, bFinal))
			|| TransactionEvent.GetChangedProperties().Contains(GET_MEMBER_NAME_CHECKED(UMaterialFunctionInstance, Parent))))
	{
		GetPartial<FMaterialFunctionInterfaceEditorFunctions>().RecompileAfterFinalChange();
	}
}
#endif // WITH_EDITOR

#if WITH_EDITORONLY_DATA
void UMaterialFunctionInstance::Serialize(FArchive& Ar)
{
	FGuid OldStateId;
	// catch assets saved without proper StateId
	if (Ar.IsLoading() && Ar.IsPersistent())
	{
		OldStateId = StateId;
		StateId.Invalidate();
	}

	Super::Serialize(Ar);

	if (Ar.IsLoading() && Ar.IsPersistent())
	{
		if (!StateId.IsValid())
		{
			UE_LOGF(LogMaterial, Warning, "%ls was saved without a valid StateId (old asset?). This will cause all materials using it to recompile their shaders on each load - please resave to fix.", *GetName());
			StateId = OldStateId;
		}
	}
}
#endif

void UMaterialFunctionInstance::PostLoad()
{
	Super::PostLoad();

	if (Parent)
	{
		Parent->ConditionalPostLoad();
	}

#if WITH_EDITORONLY_DATA
	for (const FScalarParameterValue& Param : ScalarParameterValues)
	{
		if (UCurveLinearColor* Curve = Cast<UCurveLinearColor>(Param.AtlasData.Curve.Get()))
		{
			Curve->ConditionalPostLoad();
		}

		if (UCurveLinearColorAtlas* Atlas = Cast<UCurveLinearColorAtlas>(Param.AtlasData.Atlas.Get()))
		{
			Atlas->ConditionalPostLoad();
		}
	}
#endif // WITH_EDITORONLY_DATA

	for (const FTextureParameterValue& Param : TextureParameterValues)
	{
		if (UTexture* Texture = Param.ParameterValue)
		{
			Texture->ConditionalPostLoad();
		}
	}

	for (const FTextureCollectionParameterValue& Param : TextureCollectionParameterValues)
	{
		if (UTextureCollection* TextureCollection = Param.ParameterValue)
		{
			TextureCollection->ConditionalPostLoad();
		}
	}

	for (const FFontParameterValue& Param : FontParameterValues)
	{
		if (UFont* Font = Param.FontValue)
		{
			Font->ConditionalPostLoad();
		}
	}

	for (const FRuntimeVirtualTextureParameterValue& Param : RuntimeVirtualTextureParameterValues)
	{
		if (URuntimeVirtualTexture* Texture = Param.ParameterValue)
		{
			Texture->ConditionalPostLoad();
		}
	}

	for (const FSparseVolumeTextureParameterValue& Param : SparseVolumeTextureParameterValues)
	{
		if (USparseVolumeTexture* Texture = Param.ParameterValue)
		{
			Texture->ConditionalPostLoad();
		}
	}

	for (const FToonProfileParameterValue& Param : ToonProfileParameterValues)
	{
		if (UToonProfile* ToonProfile = Param.ParameterValue)
		{
			ToonProfile->ConditionalPostLoad();
		}
	}

#if WITH_EDITORONLY_DATA
	GetPartial<FMaterialFunctionInterfaceEditorFunctions>().PostLoadEditorOnly();
#endif // WITH_EDITORONLY_DATA
}

#if WITH_EDITOR
UMaterialInterface* UMaterialFunctionInstance::GetPreviewMaterial()
{
	return GetPartial<FMaterialFunctionInterfaceExtension>().GetPreviewMaterial();
}
#endif // WITH_EDITOR
