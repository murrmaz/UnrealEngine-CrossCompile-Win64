// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPaintSelection.h"

#include "Algo/Copy.h"
#include "ComponentReregisterContext.h"
#include "Components/MeshComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "ContextObjectStore.h"
#include "IMeshPaintComponentAdapter.h"
#include "InteractiveToolManager.h"
#include "Materials/MaterialInterface.h"
#include "MeshPaintAdapterRegistry.h"
#include "MeshPaintComponentAdapterFactory.h"
#include "MeshPaintStrokeUtils.h"
#include "MeshPaintVertexColors.h"
#include "MeshPaintingToolsetTypes.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MeshPaintSelection)

namespace UE::MeshPaintingToolset
{
	namespace Private
	{
		static FMeshPaintSelection* GActiveSelection = nullptr;

		/** The forced LOD of a component as its own setting has it: 0 for none, else the LOD index plus one. */
		static int32 GetComponentForcedLODSetting(UMeshComponent const* InComponent)
		{
			if (UStaticMeshComponent const* StaticMeshComponent = Cast<UStaticMeshComponent>(InComponent))
			{
				return StaticMeshComponent->ForcedLodModel;
			}
			if (USkeletalMeshComponent const* SkeletalMeshComponent = Cast<USkeletalMeshComponent>(InComponent))
			{
				return SkeletalMeshComponent->GetForcedLOD();
			}
			return 0;
		}

		static void SetComponentForcedLODSetting(UMeshComponent* InComponent, const int32 InForcedLOD)
		{
			if (UStaticMeshComponent* StaticMeshComponent = Cast<UStaticMeshComponent>(InComponent))
			{
				StaticMeshComponent->SetForcedLodModel(InForcedLOD);
			}
			else if (USkeletalMeshComponent* SkeletalMeshComponent = Cast<USkeletalMeshComponent>(InComponent))
			{
				SkeletalMeshComponent->SetForcedLOD(InForcedLOD);
			}
		}

		/** The paintable textures of every material of the component. */
		static void RetrieveTexturesForComponent(UMeshComponent const& InComponent, IMeshPaintComponentAdapter& InAdapter, int32& OutDefaultIndex, TArray<FPaintableTexture>& OutTextures)
		{
			OutDefaultIndex = INDEX_NONE;
			TArray<UMaterialInterface*> UsedMaterials;
			InComponent.GetUsedMaterials(UsedMaterials);
			for (int32 MaterialIndex = 0; MaterialIndex < UsedMaterials.Num(); ++MaterialIndex)
			{
				int32 DefaultIndexForMaterial = INDEX_NONE;
				InAdapter.QueryPaintableTextures(MaterialIndex, DefaultIndexForMaterial, OutTextures);
				// Only one default texture across the materials.
				if (OutDefaultIndex == INDEX_NONE && DefaultIndexForMaterial != INDEX_NONE)
				{
					OutDefaultIndex = DefaultIndexForMaterial;
				}
			}
		}

		static TArray<UMeshComponent*> GetLiveComponents(TConstArrayView<TWeakObjectPtr<UMeshComponent>> InComponents)
		{
			TArray<UMeshComponent*> Result;
			Result.Reserve(InComponents.Num());
			for (TWeakObjectPtr<UMeshComponent> const& Component : InComponents)
			{
				if (Component.IsValid())
				{
					Result.Add(Component.Get());
				}
			}
			return Result;
		}
	}

	FMeshPaintSelection::FMeshPaintSelection()
	{
		check(IsInGameThread());
	}

	FMeshPaintSelection::~FMeshPaintSelection()
	{
		check(IsInGameThread());
		if (Private::GActiveSelection == this)
		{
			Private::GActiveSelection = nullptr;
		}
		RestoreForcedLODs();
		RemoveAdapters();
	}

	FMeshPaintSelection* FMeshPaintSelection::GetActive()
	{
		return Private::GActiveSelection;
	}

	void FMeshPaintSelection::SetActive(FMeshPaintSelection* InSelection)
	{
		check(IsInGameThread());
		Private::GActiveSelection = InSelection;
	}

	TArray<UMeshComponent*> FMeshPaintSelection::GetSelectedComponents() const
	{
		return Private::GetLiveComponents(SelectedComponents);
	}

	void FMeshPaintSelection::AddSelectedComponents(TConstArrayView<UMeshComponent*> InComponents)
	{
		SelectedComponents.Reserve(SelectedComponents.Num() + InComponents.Num());
		Algo::Copy(InComponents, SelectedComponents);
	}

	void FMeshPaintSelection::ClearSelectedComponents()
	{
		SelectedComponents.Empty();
	}

	TArray<UMeshComponent*> FMeshPaintSelection::GetPaintableComponents() const
	{
		return Private::GetLiveComponents(PaintableComponents);
	}

	void FMeshPaintSelection::AddPaintableComponent(UMeshComponent* InComponent)
	{
		PaintableComponents.Add(InComponent);
	}

	void FMeshPaintSelection::ClearPaintableComponents()
	{
		// CacheSelectionData forces the LOD of the components it finds paintable again.
		RestoreForcedLODs();
		PaintableComponents.Empty();
	}

	void FMeshPaintSelection::CacheSelectionData(const int32 InPaintLODIndex)
	{
		// The adapters of the last cache give back what OnAdded changed before new ones take their place, otherwise a new
		// adapter would save the state the old one left (a geometry collection's hidden bone colors).
		RemoveAddedAdapters();

		// Every recache builds fresh adapters, into the session the tools paint with.
		Session.InvalidateGeometry();

		bContainsPerLODColors = false;
		for (UMeshComponent* MeshComponent : GetSelectedComponents())
		{
			// Don't create an adapter for transient components, as it doesn't make sense to edit them if they will not be saved.
			// (An example is the procedurally generated foliage meshes)
			if (MeshComponent->HasAnyFlags(RF_Transient))
			{
				continue;
			}

			TSharedPtr<IMeshPaintComponentAdapter> MeshAdapter = Session.GetAdapterCache().FindOrCreate(MeshComponent, InPaintLODIndex);
			if (!MeshComponent->IsVisible() || !MeshAdapter.IsValid())
			{
				continue;
			}

			AddPaintableComponent(MeshComponent);
			AddAdapter(MeshComponent, MeshAdapter);
			AddedAdapters.Add(MeshAdapter);
			MeshAdapter->OnAdded();
			ForceRenderMeshLOD(MeshComponent, InPaintLODIndex);
			FComponentReregisterContext ComponentReregisterContext(MeshComponent);
			bContainsPerLODColors |= UE::MeshPaintingCore::DoesMeshComponentContainPerLODColors(*MeshComponent);
		}
		bNeedsRecache = false;
	}

	void FMeshPaintSelection::UpdatePaintSupportState()
	{
		bSupportsVertexPaint = false;
		bSupportsTextureColorPaint = false;
		bSupportsTextureAssetPaint = false;

		TArray<FPaintableTexture> CommonPaintableTextures;
		bool bCommonPaintableTexturesInitialized = false;

		for (UMeshComponent* MeshComponent : GetSelectedComponents())
		{
			TSharedPtr<IMeshPaintComponentAdapter> MeshAdapter = GetAdapterForComponent(MeshComponent);
			if (!MeshAdapter.IsValid() || !MeshAdapter->IsValid())
			{
				// Always a fresh adapter, as the session cache may hold a failure or an adapter that just went invalid.
				MeshAdapter = UE::MeshPaintingCore::CreateAdapterForMesh(MeshComponent, 0);
				if (MeshAdapter)
				{
					AddAdapter(MeshComponent, MeshAdapter);
				}
			}

			if (!MeshAdapter)
			{
				continue;
			}

			bSupportsVertexPaint |= MeshAdapter->SupportsVertexPaint();

			const bool bSupportsTextureColorPaintOnComponent = MeshAdapter->SupportsTextureColorPaint();
			const bool bSupportsTextureAssetPaintOnComponent = MeshAdapter->SupportsTexturePaint();
			if (!bSupportsTextureColorPaintOnComponent && !bSupportsTextureAssetPaintOnComponent)
			{
				continue;
			}

			// Collect PaintableTextures. This if for both TextureColor painting (MeshPaintTextures on components) and TextureAsset painting (Textures ref'd in materials).
			int32 DummyDefaultIndex = INDEX_NONE;
			TArray<FPaintableTexture> PaintableTextures;
			Private::RetrieveTexturesForComponent(*MeshComponent, *MeshAdapter, DummyDefaultIndex, PaintableTextures);

			for (FPaintableTexture const& PaintableTexture : PaintableTextures)
			{
				// The bIsMeshTexture tells us which mode the paintable texture works with.
				bSupportsTextureColorPaint |= bSupportsTextureColorPaintOnComponent && PaintableTexture.bIsMeshTexture;
				bSupportsTextureAssetPaint |= bSupportsTextureAssetPaintOnComponent && !PaintableTexture.bIsMeshTexture;
			}

			if (!bSupportsTextureAssetPaintOnComponent)
			{
				continue;
			}

			// Fill CommonPaintableTextures array with textures that are in present in ALL components.
			if (!bCommonPaintableTexturesInitialized)
			{
				CommonPaintableTextures = MoveTemp(PaintableTextures);
				bCommonPaintableTexturesInitialized = true;
			}
			else
			{
				TArray<FPaintableTexture> NewCommonPaintableTextures;
				for (FPaintableTexture const& PaintableTexture : PaintableTextures)
				{
					if (CommonPaintableTextures.Contains(PaintableTexture))
					{
						NewCommonPaintableTextures.Add(PaintableTexture);
					}
				}
				CommonPaintableTextures = MoveTemp(NewCommonPaintableTextures);
			}
		}

		// Texture Asset painting requires some texture that is common to all selected components.
		CommonPaintableTextures.RemoveAll([](FPaintableTexture const& PaintableTexture) { return PaintableTexture.bIsMeshTexture; });
		bSupportsTextureAssetPaint &= CommonPaintableTextures.Num() > 0;
	}

	TSharedPtr<IMeshPaintComponentAdapter> FMeshPaintSelection::GetAdapterForComponent(UMeshComponent const* InComponent) const
	{
		return InComponent ? Adapters.FindRef(InComponent->GetPathName()) : TSharedPtr<IMeshPaintComponentAdapter>{};
	}

	void FMeshPaintSelection::AddAdapter(UMeshComponent const* InComponent, const TSharedPtr<IMeshPaintComponentAdapter> InAdapter)
	{
		if (!InAdapter || !InComponent)
		{
			return;
		}
		Adapters.Add(InComponent->GetPathName(), InAdapter);
	}

	void FMeshPaintSelection::ForceRenderMeshLOD(UMeshComponent* InComponent, const int32 InLODIndex)
	{
		if (InComponent == nullptr)
		{
			return;
		}

		// The setting is saved with the component, so what it was is kept and given back: when a caller stops forcing, and
		// in RestoreForcedLODs when the component is no longer painted. Still dangerous if the actor is saved while it is forced.
		const TWeakObjectPtr<UMeshComponent> WeakComponent(InComponent);
		if (InLODIndex < 0)
		{
			if (int32 const* PreviousSetting = ForcedLODSettings.Find(WeakComponent))
			{
				Private::SetComponentForcedLODSetting(InComponent, *PreviousSetting);
				ForcedLODSettings.Remove(WeakComponent);
			}
			return;
		}

		if (!ForcedLODSettings.Contains(WeakComponent))
		{
			ForcedLODSettings.Add(WeakComponent, Private::GetComponentForcedLODSetting(InComponent));
		}
		Private::SetComponentForcedLODSetting(InComponent, InLODIndex + 1);
	}

	void FMeshPaintSelection::Refresh()
	{
		RestoreForcedLODs();
		// Ensure that we call OnRemoved while adapter/components are still valid
		PaintableComponents.Empty();
		RemoveAdapters();

		bNeedsRecache = true;
	}

	void FMeshPaintSelection::Reset()
	{
		RestoreForcedLODs();
		PaintableComponents.Empty();
		SelectedComponents.Empty();
	}

	void FMeshPaintSelection::RestoreForcedLODs()
	{
		for (TPair<TWeakObjectPtr<UMeshComponent>, int32> const& ForcedLODSetting : ForcedLODSettings)
		{
			UMeshComponent* Component = ForcedLODSetting.Key.Get();
			if (Component != nullptr && Private::GetComponentForcedLODSetting(Component) != ForcedLODSetting.Value)
			{
				Private::SetComponentForcedLODSetting(Component, ForcedLODSetting.Value);
			}
		}
		ForcedLODSettings.Reset();
	}

	void FMeshPaintSelection::RemoveAddedAdapters()
	{
		// Emptied first, so an OnRemoved that leads back into the selection finds nothing left to remove.
		const TArray<TSharedPtr<IMeshPaintComponentAdapter>> Removed = MoveTemp(AddedAdapters);
		for (TSharedPtr<IMeshPaintComponentAdapter> const& Adapter : Removed)
		{
			Adapter->OnRemoved();
		}
	}

	void FMeshPaintSelection::RemoveAdapters()
	{
		RemoveAddedAdapters();
		Adapters.Empty();
		UE::MeshPaintingCore::CleanupAdapterGlobals();
		Session.InvalidateGeometry();
	}

	FMeshPaintSelection* FindSelection(UInteractiveToolManager const* InToolManager)
	{
		UContextObjectStore const* ContextObjectStore = (InToolManager != nullptr) ? InToolManager->GetContextObjectStore() : nullptr;
		UMeshPaintSelectionContext* Context = (ContextObjectStore != nullptr) ? ContextObjectStore->FindContext<UMeshPaintSelectionContext>() : nullptr;
		return (Context != nullptr) ? Context->Selection.Get() : nullptr;
	}
}
