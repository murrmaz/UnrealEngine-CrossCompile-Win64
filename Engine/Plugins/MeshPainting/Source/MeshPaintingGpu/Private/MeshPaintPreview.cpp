// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPaintPreview.h"

#include "Components/MeshComponent.h"
#include "Components/RuntimeVirtualTextureComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Containers/Set.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Editor.h"
#include "Engine/World.h"
#include "IMeshPaintComponentAdapter.h"
#include "MaterialShared.h"
#include "Math/Box.h"
#include "Math/Box2D.h"
#include "Math/BoxSphereBounds.h"
#include "MeshPaintGpuSubsystem.h"
#include "MeshPaintGpuUtils.h"
#include "MeshPaintPositionSource.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialUpdateContext.h"
#include "Misc/Optional.h"
#include "Misc/ScopeExit.h"
#include "ObjectCacheContext.h"
#include "RHIGlobals.h"
#include "UObject/Package.h"
#include "UObject/UObjectIterator.h"
#include "VT/VirtualTextureAdapter.h"
#include "VT/VirtualTextureBuildSettings.h"
#include "RenderCooker/TextureBuildData.h"

namespace UE::MeshPaintingGpu
{
	namespace Private
	{
		/** Shows a preview texture on one component, through its mesh paint texture override. */
		class FMeshPaintComponentBinding final : public IMeshPaintPreviewBinding
		{
		public:
			explicit FMeshPaintComponentBinding(UMeshComponent* InComponent)
				: Component(InComponent)
			{
			}

			virtual void Apply(UTexture* InPreviewTexture) override
			{
				if (UMeshComponent* MeshComponent = Component.Get())
				{
					MeshComponent->SetMeshPaintTextureOverride(InPreviewTexture);
					AppliedTexture = InPreviewTexture;
				}
			}

			virtual void Remove() override
			{
				// Only take down what this binding put up. Another tool may have set its own override since.
				// A destroyed component is cleaned too: it is not collected yet, and an undo of its deletion brings it back
				// as it is, with nothing left to remove the override.
				UStaticMeshComponent* StaticMeshComponent = Cast<UStaticMeshComponent>(Component.Get(/*bEvenIfGarbage*/ true));
				if (StaticMeshComponent != nullptr && StaticMeshComponent->MeshPaintTextureOverride == AppliedTexture.Get())
				{
					StaticMeshComponent->SetMeshPaintTextureOverride(nullptr);
				}
				AppliedTexture.Reset();
			}

			virtual bool IsStillValid(UTexture const* InPaintTexture) const override
			{
				UMeshComponent const* MeshComponent = Component.Get();
				return MeshComponent != nullptr && MeshComponent->GetMeshPaintTexture() == InPaintTexture;
			}

			virtual bool NeedsReapply(UTexture const* InPreviewTexture) const override
			{
				UStaticMeshComponent const* StaticMeshComponent = Cast<UStaticMeshComponent>(Component.Get());
				return StaticMeshComponent != nullptr && StaticMeshComponent->MeshPaintTextureOverride != InPreviewTexture;
			}

			virtual bool BindsObject(UObject const* InObject) const override
			{
				return Component.Get() == InObject;
			}

		private:
			TWeakObjectPtr<UMeshComponent> Component;
			TWeakObjectPtr<UTexture> AppliedTexture;
		};

		/** Shows a preview texture on every material that samples the paint texture, through the global texture override. */
		class FMeshPaintMaterialBinding final : public IMeshPaintPreviewBinding
		{
		public:
			/** @param InSession  The session of the preview, which outlives it. Its first live component gives the feature level at each Apply. */
			/** @param bInUseEditorWorld  The texture is painted without components, the editor world gives the feature level. */
			FMeshPaintMaterialBinding(UTexture* InPaintTexture, UE::MeshPaintingCore::FMeshPaintSession const& InSession, const bool bInUseEditorWorld)
				: PaintTexture(InPaintTexture)
				, Session(InSession)
				, bUseEditorWorld(bInUseEditorWorld)
			{
				Override.Emplace();
			}

			/**
			 * While the session has no live component the materials show the paint texture, and NeedsReapply stays true, so a later
			 * tick tries again. Instances that hold the paint texture as a parameter value are skipped, they show the stroke once it
			 * is committed.
			 */
			virtual void Apply(UTexture* InPreviewTexture) override
			{
				// The old override comes down first, whatever follows. The materials hold it as a raw pointer, and the old preview
				// texture is not kept alive once it is replaced. The global override state also counts each registration, and an
				// override registered twice by one requester outlives its destructor.
				Remove();
				// A null override would clear the mesh paint texture override of the component as well.
				if (InPreviewTexture == nullptr)
				{
					return;
				}
				UTexture* Texture = PaintTexture.Get();
				UWorld* World = FindWorld();
				if (Texture == nullptr || World == nullptr)
				{
					return;
				}
				{
					// The override swaps a texture, the static permutations stay as they are. Recaching them recompiles the shader
					// maps of every instance that samples the texture, seconds on a world channel mask that hundreds of them sample.
					FMaterialUpdateContext MaterialUpdateContext(FMaterialUpdateContext::EOptions::Default | FMaterialUpdateContext::EOptions::SkipRecacheStaticPermutations);
					// A texture asset is never the mesh paint texture of a component, so the materials are all there is to override.
					// Instances with their own static permutation get a transient-only override, so no material needs skipping.
					constexpr UE::MeshPaintingToolset::FDefaultTextureOverride::EMaterialFilter Filter = UE::MeshPaintingToolset::FDefaultTextureOverride::EMaterialFilter::All;
					Override->ApplyOrRemoveTextureOverride(*World, Texture, InPreviewTexture, MaterialUpdateContext, Filter);
				}
				AppliedTexture = InPreviewTexture;

				if (!bCheckedShown)
				{
					bCheckedShown = true;
					if (!IsShownOnAnyMaterial(Texture, InPreviewTexture, World->GetFeatureLevel()))
					{
						UE_LOGF(LogMeshPaintGpu, Warning, "The stroke on %ls shows when it is committed: its materials take the texture from a material instance parameter, which the live preview can't replace yet.", *GetPathNameSafe(Texture));
					}
				}
			}

			virtual void Remove() override
			{
				// The destructor of the override takes down exactly what it registered. Applying a null override instead would
				// also clear the mesh paint texture override of the component, which a mesh paint texture preview may own.
				Override.Reset();
				Override.Emplace();
				AppliedTexture.Reset();
			}

			virtual bool IsStillValid(UTexture const* InPaintTexture) const override
			{
				return PaintTexture.IsValid();
			}

			virtual bool NeedsReapply(UTexture const* InPreviewTexture) const override
			{
				return AppliedTexture.Get() != InPreviewTexture;
			}

			virtual bool BindsObject(UObject const* InObject) const override
			{
				return PaintTexture.Get() == InObject;
			}

		private:
			/** The world of the first session component in one, else the editor world when painting without components. */
			UWorld* FindWorld() const
			{
				for (UMeshComponent* Component : Session.GetComponents())
				{
					if (UWorld* World = Component->GetWorld())
					{
						return World;
					}
				}
				return (bUseEditorWorld && GEditor != nullptr) ? GEditor->GetEditorWorldContext().World() : nullptr;
			}

			/**
			 * True if a material that samples the paint texture shows the preview texture, as the game thread evaluates its texture
			 * parameters with their transient overrides. The global override matches a material's texture slots by their default
			 * texture, so a material that takes the texture from an instance parameter shows none.
			 */
			static bool IsShownOnAnyMaterial(UTexture* InPaintTexture, UTexture const* InPreviewTexture, const ERHIFeatureLevel::Type InFeatureLevel)
			{
				const EShaderPlatform ShaderPlatform = GetFeatureLevelShaderPlatform_Checked(InFeatureLevel);
				FObjectCacheContextScope ObjectCacheScope;
				for (UMaterialInterface* Material : ObjectCacheScope.GetContext().GetMaterialsAffectedByTexture(InPaintTexture))
				{
					FMaterialResource const* Resource = Material->GetMaterialResource(ShaderPlatform);
					if (Resource == nullptr)
					{
						continue;
					}
					const FMaterialUniformView UniformExpressions = Resource->GetUniforms();
					for (int32 TypeIndex = 0; TypeIndex < NumMaterialTextureParameterTypes; ++TypeIndex)
					{
						const EMaterialTextureParameterType Type = (EMaterialTextureParameterType)TypeIndex;
						const int32 NumParameters = Resource->GetUniformTextureExpressions(Type).Num();
						for (int32 ParameterIndex = 0; ParameterIndex < NumParameters; ++ParameterIndex)
						{
							UTexture* Value = nullptr;
							UniformExpressions.GetGameThreadTextureValue(Type, ParameterIndex, Material, *Resource, Value, /*bAllowOverride*/ true);
							if (Value == InPreviewTexture)
							{
								return true;
							}
						}
					}
				}
				return false;
			}

			TWeakObjectPtr<UTexture> PaintTexture;
			UE::MeshPaintingCore::FMeshPaintSession const& Session;
			bool bUseEditorWorld = false;
			TWeakObjectPtr<UTexture> AppliedTexture;
			/** The check that the preview shows anywhere runs once, at the first Apply that registers. */
			bool bCheckedShown = false;
			/** Its address is its identity in the global override state, so it is never moved, only reset and emplaced again. */
			TOptional<UE::MeshPaintingToolset::FDefaultTextureOverride> Override;
		};
	}

	const FName FMeshPaintPreviewState::StateName(TEXT("MeshPaintGpuPreview"));

	FMeshPaintPreviewState& FMeshPaintPreviewState::FindOrAdd(UE::MeshPaintingCore::FMeshPaintSession& InOutSession)
	{
		if (UE::MeshPaintingCore::IMeshPaintSessionState* State = InOutSession.FindState(StateName))
		{
			return static_cast<FMeshPaintPreviewState&>(*State);
		}
		return static_cast<FMeshPaintPreviewState&>(InOutSession.AddState(StateName, MakeUnique<FMeshPaintPreviewState>(InOutSession)));
	}

	FMeshPaintPreviewState::FMeshPaintPreviewState(UE::MeshPaintingCore::FMeshPaintSession& InSession)
		: Session(InSession)
	{
	}

	FMeshPaintPreviewState::~FMeshPaintPreviewState()
	{
		while (!Previews.IsEmpty())
		{
			RemovePreview(Previews.Num() - 1);
		}
	}

	FMeshPaintPreviewState::FPreview* FMeshPaintPreviewState::FindPreview(UTexture const* InPaintTexture)
	{
		return Previews.FindByPredicate([InPaintTexture](FPreview const& InPreview)
		{
			return InPreview.PaintTexture.Get() == InPaintTexture;
		});
	}

	UTexture* FMeshPaintPreviewState::FindPreviewTexture(UTexture const* InPaintTexture) const
	{
		FPreview const* Preview = Previews.FindByPredicate([InPaintTexture](FPreview const& InPreview)
		{
			return InPreview.PaintTexture.Get() == InPaintTexture;
		});
		// The render target, also where the components are shown a virtual texture adapter over it.
		return (Preview != nullptr && Preview->WorkingTexture != nullptr) ? Preview->WorkingTexture->RenderTarget.Get() : nullptr;
	}

	UTexture* FMeshPaintPreviewState::GetPreviewTexture(FPreview const& InPreview) const
	{
		if (InPreview.WorkingTexture->PreviewAdapter != nullptr)
		{
			return InPreview.WorkingTexture->PreviewAdapter;
		}
		return InPreview.WorkingTexture->RenderTarget.Get();
	}

	void FMeshPaintPreviewState::CreatePreviewTexture(FPreview& InOutPreview)
	{
		UTexture* PaintTexture = InOutPreview.PaintTexture.Get();
		InOutPreview.RenderTarget = InOutPreview.WorkingTexture->RenderTarget.Get();
		InOutPreview.WorkingTexture->PreviewAdapter = nullptr;

		if (PaintTexture != nullptr)
		{
			// Whether the texture is virtual textured, and in which format, is only known once it is built.
			PaintTexture->BlockOnAnyAsyncBuild();
		}

		if (PaintTexture != nullptr && PaintTexture->IsCurrentlyVirtualTextured())
		{
			// A material that samples a virtual texture can't sample a render target. The adapter presents the render target
			// as a virtual texture with the layout of the paint texture, so it lands in the same virtual texture space.
			FVirtualTextureBuildSettings BuildSettings;
			PaintTexture->GetVirtualTextureBuildSettings(BuildSettings);

			UVirtualTextureAdapter* Adapter = NewObject<UVirtualTextureAdapter>(GetTransientPackage(), NAME_None, RF_Transient);
			Adapter->Texture = InOutPreview.WorkingTexture->RenderTarget.Get();
			Adapter->OverrideWithTextureFormat = Cast<UTexture2D>(PaintTexture);
			Adapter->bUseDefaultTileSizes = false;
			Adapter->TileSize = BuildSettings.TileSize;
			Adapter->TileBorderSize = BuildSettings.TileBorderSize;
			Adapter->UpdateResource();
			InOutPreview.WorkingTexture->PreviewAdapter = Adapter;

			// The flush acquires the adapter's virtual texture. It has to happen before a component uses the adapter, or the
			// first use would allocate it from the render thread and take over the shared mesh paint page table.
			FlushAll(InOutPreview);
		}

		UE_LOGF(LogMeshPaintGpu, Verbose, "Preview of %ls through %ls.", *GetPathNameSafe(PaintTexture), (InOutPreview.WorkingTexture->PreviewAdapter != nullptr) ? TEXT("a virtual texture adapter") : TEXT("its render target"));
	}

	void FMeshPaintPreviewState::UpdateBindings(FPreview& InOutPreview)
	{
		UTexture* PaintTexture = InOutPreview.PaintTexture.Get();
		UTexture* PreviewTexture = GetPreviewTexture(InOutPreview);

		// The override of a texture asset is global, so one binding shows it on every material, in the session or not.
		if (InOutPreview.bTextureAsset)
		{
			if (!InOutPreview.Bindings.IsEmpty() || PaintTexture == nullptr || (Session.GetComponents().IsEmpty() && !InOutPreview.bWithoutComponents))
			{
				return;
			}
			TUniquePtr<IMeshPaintPreviewBinding>& Binding = InOutPreview.Bindings.Emplace_GetRef(MakeUnique<Private::FMeshPaintMaterialBinding>(PaintTexture, Session, InOutPreview.bWithoutComponents));
			Binding->Apply(PreviewTexture);
			return;
		}

		// Every component of the session that shows the texture, not only the ones a dab reached: a shared texture would
		// otherwise look painted on some components and not on others until the stroke ends.
		for (UMeshComponent* Component : Session.GetComponents())
		{
			if (Component->GetMeshPaintTexture() != PaintTexture)
			{
				continue;
			}
			const bool bAlreadyBound = InOutPreview.Bindings.ContainsByPredicate([Component](TUniquePtr<IMeshPaintPreviewBinding> const& InBinding)
			{
				return InBinding->BindsObject(Component);
			});
			if (bAlreadyBound)
			{
				continue;
			}

			TUniquePtr<IMeshPaintPreviewBinding>& Binding = InOutPreview.Bindings.Emplace_GetRef(MakeUnique<Private::FMeshPaintComponentBinding>(Component));
			Binding->Apply(PreviewTexture);
		}
	}

	void FMeshPaintPreviewState::RemovePreview(const int32 InPreviewIndex)
	{
		FPreview& Preview = Previews[InPreviewIndex];
		for (TUniquePtr<IMeshPaintPreviewBinding> const& Binding : Preview.Bindings)
		{
			Binding->Remove();
		}
		// Without the subsystem the editor is shutting down, and the working texture went with it.
		if (UMeshPaintGpuSubsystem::Get() != nullptr && --Preview.WorkingTexture->HoldCount == 0)
		{
			Preview.WorkingTexture->PreviewAdapter = nullptr;
			// The atlases were only held for the preview, and the bounds only gathered for it.
			Preview.WorkingTexture->HeldAtlases.Reset();
			Preview.WorkingTexture->HeldSampleLists.Reset();
			Preview.WorkingTexture->PreviewWorldBounds = FBox(ForceInit);
		}
		Previews.RemoveAt(InPreviewIndex);
		UpdatePlaceholderTexture();
	}

	void FMeshPaintPreviewState::FlushPages(FPreview const& InPreview, TBitArray<> const& InPages) const
	{
		if (InPreview.WorkingTexture->PreviewAdapter == nullptr)
		{
			return;
		}

		const FIntPoint Size = InPreview.WorkingTexture->Size;
		// The pages of the adapter, as its render resource clamps and aligns the size it was given.
		const int32 PageSize = FVirtualTextureBuildSettings::ClampAndAlignTileSize(InPreview.WorkingTexture->PreviewAdapter->TileSize);
		// The virtual texture system grows each resident page by its border, at the page's mip, before testing it against the
		// flushed rectangle, and evicts pages of every mip. A page whose border reaches a painted tile is flushed without
		// growing the rectangle here.
		constexpr int32 BorderTexels = 0;
		TArray<FIntRect> Rects;
		BuildPageFlushRects(InPages, Size, InPreview.WorkingTexture->PageSize, PageSize, BorderTexels, Rects);
		if (Rects.IsEmpty())
		{
			return;
		}

		// On a layout of many small islands the painted tiles are scattered, and a single rectangle around them would re-produce
		// nearly every page of the texture on each update.
		const FVector2f InvSize(1.0f / (float)Size.X, 1.0f / (float)Size.Y);
		for (FIntRect const& Rect : Rects)
		{
			InPreview.WorkingTexture->PreviewAdapter->Flush(FBox2f(FVector2f(Rect.Min) * InvSize, FVector2f(Rect.Max) * InvSize));
		}

		if (UE_LOG_ACTIVE(LogMeshPaintGpu, Verbose))
		{
			const int32 PageBorder = FVirtualTextureBuildSettings::ClampAndAlignTileBorderSize(InPreview.WorkingTexture->PreviewAdapter->TileBorderSize);
			// The floor of the pages re-produced: the pages that hold a painted tile. The rest is the cost of the page borders
			// and of merging.
			const int32 NumPagesPerRow = FMath::DivideAndRoundUp(Size.X, PageSize);
			TSet<int32> PaintedPages;
			for (TConstSetBitIterator<> PageIt(InPages); PageIt; ++PageIt)
			{
				const FIntRect PaintRect = GetAtlasPageRect(PageIt.GetIndex(), Size, InPreview.WorkingTexture->PageSize);
				for (int32 PageY = PaintRect.Min.Y / PageSize; PageY <= (PaintRect.Max.Y - 1) / PageSize; ++PageY)
				{
					for (int32 PageX = PaintRect.Min.X / PageSize; PageX <= (PaintRect.Max.X - 1) / PageSize; ++PageX)
					{
						PaintedPages.Add(PageX + PageY * NumPagesPerRow);
					}
				}
			}
			UE_LOGF(LogMeshPaintGpu, Verbose, "Preview of %ls: %d flushes re-produce %d pages at mip 0, %d pages hold painted tiles, of its %d pages.", *GetPathNameSafe(InPreview.PaintTexture.Get()), Rects.Num(),
				CountPagesReproducedByFlush(Rects, Size, PageSize, PageBorder), PaintedPages.Num(), FMath::DivideAndRoundUp(Size.X, PageSize) * FMath::DivideAndRoundUp(Size.Y, PageSize));
		}
	}

	void FMeshPaintPreviewState::FlushAll(FPreview const& InPreview) const
	{
		if (InPreview.WorkingTexture->PreviewAdapter != nullptr)
		{
			InPreview.WorkingTexture->PreviewAdapter->Flush(FBox2f(FVector2f(0.0f, 0.0f), FVector2f(1.0f, 1.0f)));
		}
	}

	void FMeshPaintPreviewState::UpdatePlaceholderTexture()
	{
		// Only a mesh paint texture is sampled through the shared mesh paint virtual texture space.
		const bool bNeedsPlaceholder = Previews.ContainsByPredicate([](FPreview const& InPreview)
		{
			return !InPreview.bTextureAsset;
		});
		if (bNeedsPlaceholder == bHoldsPlaceholder)
		{
			return;
		}
		bHoldsPlaceholder = bNeedsPlaceholder;

		UMeshPaintGpuSubsystem* GpuSubsystem = UMeshPaintGpuSubsystem::Get();
		if (GpuSubsystem == nullptr)
		{
			return;
		}
		if (bNeedsPlaceholder)
		{
			GpuSubsystem->AcquirePlaceholderTexture();
		}
		else
		{
			GpuSubsystem->ReleasePlaceholderTexture();
		}
	}

	void FMeshPaintPreviewState::Show(FGpuWorkingTexture& InOutWorkingTexture, TBitArray<> const& InPages)
	{
		ShowPreview(InOutWorkingTexture, InPages, false);
	}

	void FMeshPaintPreviewState::ShowPreview(FGpuWorkingTexture& InOutWorkingTexture, TBitArray<> const& InPages, const bool bInWithoutComponents)
	{
		UTexture* PaintTexture = InOutWorkingTexture.Texture.Get();
		if (PaintTexture == nullptr)
		{
			return;
		}

		FPreview* Preview = FindPreview(PaintTexture);
		if (Preview == nullptr)
		{
			Preview = &Previews.AddDefaulted_GetRef();
			Preview->PaintTexture = PaintTexture;
			Preview->WorkingTexture = &InOutWorkingTexture;
			Preview->bTextureAsset = InOutWorkingTexture.bTextureAsset;
			Preview->bWithoutComponents = bInWithoutComponents;
			++InOutWorkingTexture.HoldCount;
			UpdatePlaceholderTexture();
			CreatePreviewTexture(*Preview);
			Preview->ShownSourceId = InOutWorkingTexture.SourceId;
		}

		Preview->bWithoutComponents |= bInWithoutComponents;

		// Materials may have changed since the last stroke, as the legacy tools found at the start of each stroke.
		if (!Preview->bShownInStroke)
		{
			Preview->bShownInStroke = true;
			UpdateWritesToRuntimeVirtualTexture(*Preview);
		}

		UpdateBindings(*Preview);
		FlushPages(*Preview, InPages);
		InvalidateRuntimeVirtualTextures(*Preview);
	}

	void FMeshPaintPreviewState::ShowWithoutComponents(FGpuWorkingTexture& InOutWorkingTexture, TBitArray<> const& InPages)
	{
		ShowPreview(InOutWorkingTexture, InPages, true);
	}

	void FMeshPaintPreviewState::Refresh(FGpuWorkingTexture const& InWorkingTexture, TBitArray<> const& InPages)
	{
		if (FPreview* Preview = FindPreview(InWorkingTexture.Texture.Get()))
		{
			FlushPages(*Preview, InPages);
			InvalidateRuntimeVirtualTextures(*Preview);
			// Called when a stroke ends, the next Show starts another one.
			Preview->bShownInStroke = false;
			// A commit gives the texture a new source id, and these tiles are all that changed with it.
			Preview->ShownSourceId = InWorkingTexture.SourceId;
		}
	}

	void FMeshPaintPreviewState::Tick()
	{
		UMeshPaintGpuSubsystem* GpuSubsystem = UMeshPaintGpuSubsystem::Get();
		if (GpuSubsystem == nullptr)
		{
			return;
		}
		UMeshPaintGpuSubsystem& GpuSession = *GpuSubsystem;
		for (int32 PreviewIndex = Previews.Num() - 1; PreviewIndex >= 0; --PreviewIndex)
		{
			FPreview& Preview = Previews[PreviewIndex];
			UTexture* PaintTexture = Preview.PaintTexture.Get();
			if (PaintTexture == nullptr)
			{
				RemovePreview(PreviewIndex);
				continue;
			}

			// While a stroke paints the texture, the working copy is the stroke's. It is brought in line when the stroke ends.
			const bool bInUseByStroke = Preview.WorkingTexture->UseCount > 0;
			if (!bInUseByStroke)
			{
				Preview.bShownInStroke = false;
			}

			// The paint texture changed behind the session's back: an undo, a paste, another tool.
			if (!bInUseByStroke && (Preview.WorkingTexture->bStale || PaintTexture->GetPartial<FTextureBuildData>().Source.GetId() != Preview.WorkingTexture->SourceId))
			{
				if (FGpuWorkingTexture* Refreshed = GpuSession.AcquireWorkingTexture(PaintTexture))
				{
					GpuSession.ReleaseWorkingTexture(Refreshed);
				}
				else
				{
					// It can't be decoded any more, there is nothing to show.
					RemovePreview(PreviewIndex);
					continue;
				}
			}

			// The working copy changed without this preview drawing it: the refresh above, or a stroke made without the
			// session, such as a scripted one.
			if (!bInUseByStroke && Preview.WorkingTexture->SourceId != Preview.ShownSourceId)
			{
				FlushAll(Preview);
				InvalidateRuntimeVirtualTextures(Preview);
				Preview.ShownSourceId = Preview.WorkingTexture->SourceId;
			}

			// The render target was made again, for a new size or format. The adapter reads the old one.
			if (Preview.RenderTarget.Get() != Preview.WorkingTexture->RenderTarget.Get())
			{
				CreatePreviewTexture(Preview);
				for (TUniquePtr<IMeshPaintPreviewBinding> const& Binding : Preview.Bindings)
				{
					Binding->Apply(GetPreviewTexture(Preview));
				}
			}

			UTexture* PreviewTexture = GetPreviewTexture(Preview);
			for (int32 BindingIndex = Preview.Bindings.Num() - 1; BindingIndex >= 0; --BindingIndex)
			{
				IMeshPaintPreviewBinding& Binding = *Preview.Bindings[BindingIndex];
				if (!Binding.IsStillValid(PaintTexture))
				{
					Binding.Remove();
					Preview.Bindings.RemoveAt(BindingIndex);
				}
				else if (Binding.NeedsReapply(PreviewTexture))
				{
					Binding.Apply(PreviewTexture);
				}
			}
			UpdateBindings(Preview);
		}
	}

	void FMeshPaintPreviewState::OnPaintTextureReleased(UTexture const* InTexture)
	{
		// A null texture would match the previews whose texture is gone.
		if (InTexture == nullptr)
		{
			return;
		}
		const int32 PreviewIndex = Previews.IndexOfByPredicate([InTexture](FPreview const& InPreview)
		{
			return InPreview.PaintTexture.Get() == InTexture;
		});
		if (PreviewIndex == INDEX_NONE)
		{
			return;
		}
		// A stroke still paints the texture and shows through the preview until it ends.
		if (Previews[PreviewIndex].WorkingTexture->UseCount > 0)
		{
			return;
		}
		RemovePreview(PreviewIndex);
	}

	void FMeshPaintPreviewState::InvalidateRuntimeVirtualTextures(FPreview const& InPreview)
	{
		FBox& PreviewWorldBounds = InPreview.WorkingTexture->PreviewWorldBounds;
		ON_SCOPE_EXIT
		{
			PreviewWorldBounds = FBox(ForceInit);
		};
		if (!InPreview.bWritesToRuntimeVirtualTexture)
		{
			return;
		}

		// Without bounds from the backend, as for a commit or a change made behind the session's back, the whole session is redrawn.
		FBox Bounds = PreviewWorldBounds;
		if (!Bounds.IsValid)
		{
			for (UMeshComponent const* Component : Session.GetComponents())
			{
				Bounds += Component->Bounds.GetBox();
			}
		}
		if (!Bounds.IsValid)
		{
			return;
		}

		// Runtime virtual textures of other worlds, such as a play in editor world, don't show the painted components.
		TSet<UWorld const*, DefaultKeyFuncs<UWorld const*>, TInlineSetAllocator<2>> Worlds;
		for (UMeshComponent const* Component : Session.GetComponents())
		{
			Worlds.Add(Component->GetWorld());
		}
		// A texture painted without components, such as a world channel, shows in the editor world.
		if (InPreview.bWithoutComponents && GEditor != nullptr)
		{
			Worlds.Add(GEditor->GetEditorWorldContext().World());
		}

		LastRuntimeVirtualTextureUpdate.WorldBounds = Bounds;
		LastRuntimeVirtualTextureUpdate.Components.Reset();
		for (TObjectIterator<URuntimeVirtualTextureComponent> It(RF_ClassDefaultObject, EInternalObjectFlags::Garbage); It; ++It)
		{
			if (Worlds.Contains(It->GetWorld()))
			{
				// The scene proxy dirties the square around the bounding sphere of the bounds, projected along the volume's Z axis.
				FBox VolumeBounds = Bounds;
				if (FMath::Abs(It->GetComponentTransform().GetUnitAxis(EAxis::Z).Z) > 1.0 - UE_KINDA_SMALL_NUMBER)
				{
					VolumeBounds.Min.Z = It->Bounds.Origin.Z;
					VolumeBounds.Max.Z = It->Bounds.Origin.Z;
				}
				It->Invalidate(FBoxSphereBounds(VolumeBounds), EVTInvalidatePriority::High);
				LastRuntimeVirtualTextureUpdate.Components.Add(*It);
			}
		}
		++NumRuntimeVirtualTextureUpdates;
	}

	void FMeshPaintPreviewState::UpdateWritesToRuntimeVirtualTexture(FPreview& InOutPreview)
	{
		InOutPreview.bWritesToRuntimeVirtualTexture = false;
		UTexture* PaintTexture = InOutPreview.PaintTexture.Get();
		if (!InOutPreview.bTextureAsset || PaintTexture == nullptr)
		{
			return;
		}
		FObjectCacheContextScope ObjectCacheScope;
		for (UMaterialInterface* Material : ObjectCacheScope.GetContext().GetMaterialsAffectedByTexture(PaintTexture))
		{
			if (Material->WritesToRuntimeVirtualTexture())
			{
				InOutPreview.bWritesToRuntimeVirtualTexture = true;
				return;
			}
		}
	}

	int32 FMeshPaintPreviewState::GetNumPreviews() const
	{
		return Previews.Num();
	}

	int32 FMeshPaintPreviewState::GetNumRuntimeVirtualTextureUpdates() const
	{
		return NumRuntimeVirtualTextureUpdates;
	}

	FMeshPaintPreviewState::FRuntimeVirtualTextureUpdate const& FMeshPaintPreviewState::GetLastRuntimeVirtualTextureUpdate() const
	{
		return LastRuntimeVirtualTextureUpdate;
	}

	UTexture* FMeshPaintPreviewState::GetPlaceholderTexture() const
	{
		UMeshPaintGpuSubsystem const* GpuSubsystem = UMeshPaintGpuSubsystem::Get();
		return (bHoldsPlaceholder && GpuSubsystem != nullptr) ? GpuSubsystem->GetPlaceholderTexture() : nullptr;
	}
}
