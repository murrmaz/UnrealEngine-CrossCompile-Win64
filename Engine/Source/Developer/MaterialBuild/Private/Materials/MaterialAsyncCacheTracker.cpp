// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MaterialAsyncCacheTracker.h"

#if WITH_EDITOR

#include "Algo/StableSort.h"
#include "HAL/PlatformTime.h"
#include "MaterialCachedData.h"
#include "MaterialShared.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialFunctionInterfaceEditorOnlyData.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialInterfaceEditorOnlyData.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/Translation/MaterialTranslatorDDC.h"
#include "Misc/App.h"
#include "Misc/ScopeRWLock.h"
#include "RenderingThread.h"
#include "UObject/UObjectGlobals.h"

DEFINE_LOG_CATEGORY_STATIC(LogMaterialAsyncCache, Log, All);

// The material or material function whose graph Object is part of when Object is an expression: its function, else the material
// it names, else the material it is in. Null for anything else. An edit of an expression is an edit of that graph.
static const UObject* FindGraphOwner(const UObject& Object)
{
	const UMaterialExpression* Expression = Cast<UMaterialExpression>(&Object);
	if (!Expression)
	{
		return nullptr;
	}
	if (const UMaterialFunctionInterface* Function = Expression->GetTypedOuter<UMaterialFunctionInterface>())
	{
		return Function;
	}
	return Expression->Material ? Expression->Material.Get() : Expression->GetTypedOuter<UMaterial>();
}

FMaterialAsyncCacheTracker& FMaterialAsyncCacheTracker::Get()
{
	static FMaterialAsyncCacheTracker Tracker;
	return Tracker;
}

FMaterialAsyncCacheTracker::FAllowPendingScope::FAllowPendingScope()
	: bActive(FMaterialAsyncCacheTracker::Get().EnterAllowPendingScope())
{
}

FMaterialAsyncCacheTracker::FAllowPendingScope::~FAllowPendingScope()
{
	FMaterialAsyncCacheTracker::Get().LeaveAllowPendingScope(bActive);
}

FMaterialAsyncCacheTracker::FResourceCacheScope::FResourceCacheScope(const UMaterialInterface& InOwner)
	: Owner(InOwner)
	, bAddedOwner(FMaterialAsyncCacheTracker::Get().EnterResourceCacheScope(InOwner))
{
}

FMaterialAsyncCacheTracker::FResourceCacheScope::~FResourceCacheScope()
{
	FMaterialAsyncCacheTracker::Get().LeaveResourceCacheScope(Owner, bAddedOwner);
}

bool FMaterialAsyncCacheTracker::EnterAllowPendingScope()
{
	const bool bActive = IsInGameThread();
	if (bActive)
	{
		++AllowPendingDepth;
	}
	return bActive;
}

void FMaterialAsyncCacheTracker::LeaveAllowPendingScope(bool bActive)
{
	if (bActive)
	{
		--AllowPendingDepth;
	}
}

bool FMaterialAsyncCacheTracker::EnterResourceCacheScope(const UMaterialInterface& Owner)
{
	if (IsInGameThread() && !bShutDown
		&& (HasPendingDependency(Owner) || HasCancelledDependency(Owner) || IsDerivedDataDeferred(Owner)))
	{
		bool bAlreadyRecaching = false;
		RecachingOwners.Add(&Owner, &bAlreadyRecaching);
		return !bAlreadyRecaching;
	}
	return false;
}

void FMaterialAsyncCacheTracker::LeaveResourceCacheScope(const UMaterialInterface& Owner, bool bAddedOwner)
{
	if (bAddedOwner)
	{
		RecachingOwners.Remove(&Owner);
		bPendingRemoved = true;
	}
}

FMaterialAsyncCacheTracker::FFinishScope::FFinishScope(const FMaterial& InMaterial)
	: Material(InMaterial)
	, bWasPending(FMaterialAsyncCacheTracker::Get().BeginFinish(InMaterial))
{
	if (IsInGameThread())
	{
		++FMaterialAsyncCacheTracker::Get().FinishDepth;
	}
}

FMaterialAsyncCacheTracker::FFinishScope::~FFinishScope()
{
	FMaterialAsyncCacheTracker& Tracker = FMaterialAsyncCacheTracker::Get();
	Tracker.EndFinish(Material, bWasPending);
	if (IsInGameThread())
	{
		--Tracker.FinishDepth;
	}
}

bool FMaterialAsyncCacheTracker::IsPendingAllowed() const
{
	return IsInGameThread() && AllowPendingDepth > 0 && !bShutDown;
}

bool FMaterialAsyncCacheTracker::BeginTranslationLookup(FMaterial& Material, const FMaterialShaderMapId& ShaderMapId)
{
	check(IsInGameThread());

	// A resource being finished stays tracked until FinishCacheShaders returns, which would then drop a new pending cache.
	const FEntry* Existing = Entries.Find(&Material);
	if (bShutDown || (Existing && Existing->bFinishing))
	{
		return false;
	}

	// A resource has at most one pending cache, a new one makes the previous token stale and cancels its work.
	Remove(Material);

	const uint64 Token = NextToken++;
	TSharedPtr<FMaterialTranslationAsyncLookup> Lookup = MaterialTranslation::BeginMaterialTranslationAsyncLookup(Material, ShaderMapId, [Token]()
	{
		FMaterialAsyncCacheTracker::Get().MarkReady(Token);
	});
	if (!Lookup)
	{
		return false;
	}

	if (!ObjectModifiedHandle.IsValid())
	{
		RegisterEditDelegates();
	}

	UMaterialInterface* Owner = Material.GetMaterialInterface();
	FEntry& Entry = Entries.Add(&Material);
	Entry.Token = Token;
	Entry.Owner = Owner;
	Entry.TranslationLookup = MoveTemp(Lookup);
	Entry.ReferencedFunctions = ShaderMapId.ReferencedFunctions;
	Entry.ReferencedParameterCollections = ShaderMapId.ReferencedParameterCollections;
	// The shader map id only has the referenced collection itself, but an edit to one of its bases changes its layout and values too.
	for (const FMaterialParameterCollectionInfo& CollectionInfo : Material.GetCachedExpressionData().ParameterCollectionInfos)
	{
		TArray<const UMaterialParameterCollection*, TInlineAllocator<4>> Visited;
		for (const UMaterialParameterCollection* Collection = CollectionInfo.ParameterCollection; Collection && !Visited.Contains(Collection); Collection = Collection->GetBaseParameterCollection())
		{
			Visited.Add(Collection);
			Entry.ReferencedParameterCollections.AddUnique(Collection->StateId);
		}
	}
	Entry.BaseMaterial = Owner ? Owner->GetMaterial() : nullptr;
	Entry.BaseMaterialId = ShaderMapId.BaseMaterialId;

	// Count it before it is findable: HasPendingDependency skips the owner lookup while the count is zero.
	NumPending.fetch_add(1, std::memory_order_relaxed);
	NumOutstanding.fetch_add(1, std::memory_order_relaxed);
	PendingByToken.Add(Token, &Material);
	{
		FWriteScopeLock WriteLock(PendingByOwnerLock);
		PendingByOwner.Add(Entry.Owner, &Material);
	}
	return true;
}

bool FMaterialAsyncCacheTracker::IsPending(const FMaterial& Material) const
{
	if (!IsInGameThread() || Entries.IsEmpty())
	{
		return false;
	}

	const FEntry* Entry = Entries.Find(&Material);
	return Entry && !Entry->bFinishing;
}

bool FMaterialAsyncCacheTracker::HasPendingDependency(const UMaterialInterface& Interface) const
{
	// A zero count bypasses the owner lock, so it must acquire the shader-map publication from the last completion.
	if (!(IsInGameThread() || IsInParallelGameThread()) || NumPending.load(std::memory_order_acquire) == 0)
	{
		return false;
	}

	TArray<const UMaterialInterface*, TInlineAllocator<4>> Owners;
	GatherResourceOwners(Interface, Owners);

	// The game thread runs the completions, so whatever it asks while one runs must see that resource as done.
	const bool bIncludeFinishing = !IsInGameThread();

	FReadScopeLock ReadLock(PendingByOwnerLock);
	for (const UMaterialInterface* Owner : Owners)
	{
		if (PendingByOwner.Contains(Owner) || (bIncludeFinishing && FinishingByOwner.Contains(Owner)))
		{
			return true;
		}
	}
	return false;
}

void FMaterialAsyncCacheTracker::GatherResourceOwners(const UMaterialInterface& Interface, TArray<const UMaterialInterface*, TInlineAllocator<4>>& OutOwners)
{
	// Mirrors UMaterialInstance::GetMaterialResource: an instance renders with its own resources when it has a static
	// permutation, otherwise with those of its parent.
	for (const UMaterialInterface* Current = &Interface; Current && !OutOwners.Contains(Current); )
	{
		OutOwners.Add(Current);
		const UMaterialInstance* Instance = Cast<UMaterialInstance>(Current);
		Current = (Instance && !Instance->bHasStaticPermutationResource) ? Instance->Parent.Get() : nullptr;
	}
}

bool FMaterialAsyncCacheTracker::IsAsyncWorkComplete(const FMaterial& Material) const
{
	if (!IsPending(Material))
	{
		return true;
	}

	const FEntry& Entry = Entries.FindChecked(&Material);
	return !Entry.TranslationLookup || MaterialTranslation::IsMaterialTranslationAsyncLookupComplete(*Entry.TranslationLookup);
}

bool FMaterialAsyncCacheTracker::BeginFinish(const FMaterial& Material)
{
	if (!IsInGameThread() || Entries.IsEmpty())
	{
		return false;
	}

	FEntry* Entry = Entries.Find(&Material);
	if (!Entry || Entry->bFinishing)
	{
		return false;
	}

	RemovePending(Material, *Entry, true);
	Entry->bFinishing = true;
	return true;
}

void FMaterialAsyncCacheTracker::EndFinish(const FMaterial& Material, bool bWasPending)
{
	// Only the FinishCacheShaders that began the finish ends it. A nested one (e.g. from the completion) must not drop the entry,
	// which still guards against a new pending cache and holds the lookup the outer translation can be using.
	if (!bWasPending || !IsInGameThread())
	{
		return;
	}

	// Use the captured owner even if the source was reparented while finishing. A rejection is not a successful publication.
	const FEntry* Entry = Entries.Find(&Material);
	UMaterialInterface* Owner = Entry ? const_cast<UMaterialInterface*>(Entry->Owner) : Material.GetMaterialInterface();
	const bool bRejected = Entry && Entry->bRejected;
	// Drops the lookup when the translation did not consume it, e.g. because a shader map was found after all.
	Entries.Remove(&Material);
	{
		FWriteScopeLock WriteLock(PendingByOwnerLock);
		FinishingByOwner.RemoveSingle(Owner, &Material);
	}

	// The resource stops being counted in NumOutstanding only if its owner was already queued, otherwise the owner takes its place.
	bool bAlreadyQueued = true;
	if (Owner && !bRejected)
	{
		FinishedOwners.Add(Owner, &bAlreadyQueued);
	}
	// Derived data skipped while this resource was finishing can now be updated.
	bPendingRemoved = true;
	if (bAlreadyQueued)
	{
		NumOutstanding.fetch_sub(1, std::memory_order_release);
	}
	NumPending.fetch_sub(1, std::memory_order_release);
}

void FMaterialAsyncCacheTracker::QueueForPublish(UMaterialInterface& Owner)
{
	bool bAlreadyQueued = false;
	FinishedOwners.Add(&Owner, &bAlreadyQueued);
	if (!bAlreadyQueued)
	{
		NumOutstanding.fetch_add(1, std::memory_order_relaxed);
	}
}

void FMaterialAsyncCacheTracker::Remove(const FMaterial& Material)
{
	if (!IsInGameThread() || Entries.IsEmpty())
	{
		return;
	}

	FEntry Entry;
	if (Entries.RemoveAndCopyValue(&Material, Entry) && !Entry.bFinishing)
	{
		RemovePending(Material, Entry, false);
	}
	// Entry goes out of scope here, which cancels its asynchronous work.
}

void FMaterialAsyncCacheTracker::QueueRejectedCacheAttempt(const FMaterial& Material, UMaterialInterface* Owner, UMaterial* BaseMaterial, const FGuid& BaseMaterialId)
{
	if (!IsInGameThread() || bShutDown)
	{
		return;
	}

	if (FEntry* Entry = Entries.Find(&Material))
	{
		Entry->bRejected = true;
	}

	// Only live rendering resources can be replaced automatically. Cook, stats and custom resources fail without recaching.
	if (!GIsEditor || IsRunningCommandlet() || !FApp::CanEverRender() || !IsValid(Owner)
		|| Owner->HasAnyFlags(RF_BeginDestroyed | RF_FinishDestroyed) || Material.IsUsedForMaterialStats())
	{
		return;
	}
	const UMaterialInstance* Instance = Cast<UMaterialInstance>(Owner);
	if ((!Cast<UMaterial>(Owner) && !Instance) || (Instance && !Instance->bHasStaticPermutationResource)
		|| Owner->GetMaterialResource(Material.GetShaderPlatform(), Material.GetQualityLevel()) != &Material)
	{
		return;
	}

	// An untracked full-map attempt may be the first entry; keep subsequent edits visible until its safe recovery.
	if (!ObjectModifiedHandle.IsValid())
	{
		RegisterEditDelegates();
	}

	FCancelledOwner* CancelledOwner = CancelledOwners.Find(Owner);
	if (!CancelledOwner)
	{
		CancelledOwner = &CancelledOwners.Add(Owner);
		// Before Remove/EndFinish relinquishes the resource's outstanding count.
		NumOutstanding.fetch_add(1, std::memory_order_relaxed);
	}
	CancelledOwner->Resources.Add({ BaseMaterial, BaseMaterialId });
	CancelledOwner->bSourceMayHaveChanged = true;
	bCheckCancelledOwners = true;
}

void FMaterialAsyncCacheTracker::RemovePending(const FMaterial& Material, const FEntry& Entry, bool bFinishing)
{
	PendingByToken.Remove(Entry.Token);
	{
		FWriteScopeLock WriteLock(PendingByOwnerLock);
		PendingByOwner.RemoveSingle(Entry.Owner, const_cast<FMaterial*>(&Material));
		if (bFinishing)
		{
			FinishingByOwner.Add(Entry.Owner, &Material);
		}
	}
	if (!bFinishing)
	{
		NumPending.fetch_sub(1, std::memory_order_release);
		NumOutstanding.fetch_sub(1, std::memory_order_release);
	}
	bPendingRemoved = true;
}

FMaterialTranslationAsyncLookup* FMaterialAsyncCacheTracker::FindTranslationLookup(const FMaterial& Material) const
{
	if (!IsInGameThread() || Entries.IsEmpty())
	{
		return nullptr;
	}

	const FEntry* Entry = Entries.Find(&Material);
	return Entry ? Entry->TranslationLookup.Get() : nullptr;
}

TSharedPtr<FMaterialTranslationAsyncLookup> FMaterialAsyncCacheTracker::TakeTranslationLookup(const FMaterial& Material)
{
	if (!IsInGameThread() || Entries.IsEmpty())
	{
		return nullptr;
	}

	FEntry* Entry = Entries.Find(&Material);
	return Entry ? MoveTemp(Entry->TranslationLookup) : nullptr;
}

void FMaterialAsyncCacheTracker::MarkReady(uint64 Token)
{
	ReadyTokens.Enqueue(Token);
}

bool FMaterialAsyncCacheTracker::DeferShaderMapDerivedData(UMaterialInterface& Interface)
{
	if (!IsInGameThread() || (!HasPendingDependency(Interface) && !HasCancelledDependency(Interface) && !HasRecachingDependency(Interface)))
	{
		return false;
	}

	bool bAlreadyDeferred = false;
	DeferredDerivedData.Add(&Interface, &bAlreadyDeferred);
	if (!bAlreadyDeferred)
	{
		NumOutstanding.fetch_add(1, std::memory_order_relaxed);
	}

	// The textures are not known until the shader maps are done, UpdateShaderMapDerivedData caches them then.
	Interface.CacheEmptyTexturesSamplingInfo();
	return true;
}

bool FMaterialAsyncCacheTracker::IsDerivedDataDeferred(const UMaterialInterface& Interface) const
{
	if (!IsInGameThread() || DeferredDerivedData.IsEmpty())
	{
		return false;
	}

	return DeferredDerivedData.Contains(const_cast<UMaterialInterface*>(&Interface));
}

void FMaterialAsyncCacheTracker::FinishPendingFor(const UMaterialInterface& Interface)
{
	if (!IsInGameThread() || (PendingByOwner.IsEmpty() && DeferredDerivedData.IsEmpty() && CancelledOwners.IsEmpty()))
	{
		return;
	}

	TRACE_CPUPROFILER_EVENT_SCOPE(FMaterialAsyncCacheTracker::FinishPendingFor);

	if (HasRecachingDependency(Interface))
	{
		return;
	}

	// One owner-level retry after rejection. Recovery can replace every resource, so always gather fresh owners and tokens.
	for (int32 Attempt = 0; Attempt < 2; ++Attempt)
	{
		if (HasCancelledDependency(Interface))
		{
			RecacheCancelledOwners(&Interface);
		}

		TArray<const UMaterialInterface*, TInlineAllocator<4>> Owners;
		GatherResourceOwners(Interface, Owners);
		TArray<FMaterial*, TInlineAllocator<4>> MaterialsToFinish;
		for (const UMaterialInterface* Owner : Owners)
		{
			PendingByOwner.MultiFind(Owner, MaterialsToFinish);
		}

		// Tokens survive another completion cancelling or destroying a resource; raw resource pointers do not.
		TArray<uint64, TInlineAllocator<4>> TokensToFinish;
		for (const FMaterial* Material : MaterialsToFinish)
		{
			TokensToFinish.Add(Entries.FindChecked(Material).Token);
		}
		FinishMaterials(TokensToFinish);
		if (!HasCancelledDependency(Interface) || FinishDepth > 0)
		{
			break;
		}
	}

	// Getters can read the derived data (e.g. Lightmass texture GUIDs), so update it now instead of on the next publish.
	TArray<const UMaterialInterface*, TInlineAllocator<4>> Owners;
	GatherResourceOwners(Interface, Owners);
	for (const UMaterialInterface* Owner : Owners)
	{
		UMaterialInterface* MutableOwner = const_cast<UMaterialInterface*>(Owner);
		if (DeferredDerivedData.Contains(MutableOwner) && !HasPendingDependency(*Owner) && !HasFinishingDependency(*Owner)
			&& !HasCancelledDependency(*Owner) && !HasRecachingDependency(*Owner))
		{
			DeferredDerivedData.Remove(MutableOwner);
			MutableOwner->UpdateShaderMapDerivedData();
			NumOutstanding.fetch_sub(1, std::memory_order_release);
		}
	}

	// A completion defers recovery on purpose; anywhere else, leftover work means a cancel or recache path lost track of a resource.
	if (FinishDepth == 0)
	{
		CheckFinished(Interface, TEXT("FinishPendingShaderMaps"));
	}
}

const TCHAR* FMaterialAsyncCacheTracker::FindUnfinishedState(const UMaterialInterface& Interface) const
{
	if (HasPendingDependency(Interface))
	{
		return TEXT("a pending shader cache");
	}
	if (HasCancelledDependency(Interface))
	{
		return TEXT("a cancelled shader cache that was not cached again");
	}
	if (HasRecachingDependency(Interface))
	{
		return TEXT("a shader cache being recached");
	}
	if (IsDerivedDataDeferred(Interface))
	{
		return TEXT("deferred shader map derived data");
	}
	return nullptr;
}

void FMaterialAsyncCacheTracker::CheckFinished(const UMaterialInterface& Interface, const TCHAR* Context) const
{
	const TCHAR* State = FindUnfinishedState(Interface);
	checkf(!State, TEXT("%s: %s is not finished, it still has %s."), Context, *Interface.GetPathName(), State);
}

void FMaterialAsyncCacheTracker::ProcessReady(float TimeSlice)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FMaterialAsyncCacheTracker::ProcessReady);
	check(IsInGameThread());

	// Finishing translates on a lookup miss, so a large batch can take seconds. With a time slice, the tokens not reached stay
	// queued for the next call. At least one resource is finished per call; stale tokens cost nothing and do not count.
	const double EndTime = TimeSlice > 0.0f ? FPlatformTime::Seconds() + TimeSlice : 0.0;
	bool bFinishedAny = false;
	uint64 Token = 0;
	while (!(EndTime > 0.0 && bFinishedAny && FPlatformTime::Seconds() >= EndTime) && ReadyTokens.Dequeue(Token))
	{
		// Resolve each token right before finishing it: finishing an earlier resource can cancel or destroy a later one, which
		// makes its token stale. FinishCacheShaders stops tracking the resource and queues its owner for publishing.
		if (FMaterial* const* Material = PendingByToken.Find(Token))
		{
			(*Material)->FinishCacheShaders();
			bFinishedAny = true;
		}
	}

	// Before publishing, so the deferred derived data waiting on them is updated with their shader maps.
	if (bCheckCancelledOwners)
	{
		RecacheCancelledOwners();
	}

	Publish();
}

void FMaterialAsyncCacheTracker::FinishAll()
{
	check(IsInGameThread());

	// A rejected attempt can queue recovery during this drain, not just before it. Bound retries if replacement source keeps changing.
	int32 RecoveryPasses = 0;
	do
	{
		if (bCheckCancelledOwners && RecoveryPasses < 2 && FinishDepth == 0)
		{
			++RecoveryPasses;
			RecacheCancelledOwners();
		}

		while (!PendingByToken.IsEmpty())
		{
			TArray<uint64> Tokens;
			PendingByToken.GenerateKeyArray(Tokens);
			FinishMaterials(Tokens);
		}

		// A forced drain must also revisit deferred derived data after synchronous replacement caches.
		bPendingRemoved = true;
		Publish();
	}
	while (!PendingByToken.IsEmpty() || !FinishedOwners.IsEmpty()
		|| (bCheckCancelledOwners && RecoveryPasses < 2 && FinishDepth == 0));
	// Owners that still reject remain counted and queued for the next safe tick, rather than spinning or reporting success.

	// Every token still queued belongs to a resource that is no longer pending.
	uint64 Token = 0;
	while (ReadyTokens.Dequeue(Token))
	{
	}
}

void FMaterialAsyncCacheTracker::Shutdown()
{
	check(IsInGameThread());

	bShutDown = true;

	if (ObjectModifiedHandle.IsValid())
	{
		FCoreUObjectDelegates::OnPreObjectPropertyChanged.Remove(PreEditChangeHandle);
		FCoreUObjectDelegates::OnObjectModified.Remove(ObjectModifiedHandle);
		PreEditChangeHandle.Reset();
		ObjectModifiedHandle.Reset();
	}

	// Destroying the entries cancels their lookups, which waits for their callbacks.
	Entries.Empty();
	PendingByToken.Empty();
	{
		FWriteScopeLock WriteLock(PendingByOwnerLock);
		PendingByOwner.Empty();
		FinishingByOwner.Empty();
	}
	NumPending.store(0, std::memory_order_release);

	uint64 Token = 0;
	while (ReadyTokens.Dequeue(Token))
	{
	}
	FinishedOwners.Empty();
	DeferredDerivedData.Empty();
	CancelledOwners.Empty();
	RecachingOwners.Empty();
	NumOutstanding.store(0, std::memory_order_release);
	bPendingRemoved = false;
	bCheckCancelledOwners = false;
}

void FMaterialAsyncCacheTracker::FinishMaterials(TConstArrayView<uint64> Tokens)
{
	if (Tokens.IsEmpty())
	{
		return;
	}

	TRACE_CPUPROFILER_EVENT_SCOPE(FMaterialAsyncCacheTracker::FinishMaterials);

	for (const uint64 Token : Tokens)
	{
		// Resolve each token right before finishing it: finishing an earlier resource can cancel or destroy a later one,
		// which makes its token stale. FinishCacheShaders stops tracking the resource and queues its owner for publishing.
		if (FMaterial* const* Material = PendingByToken.Find(Token))
		{
			(*Material)->FinishCacheShaders();
		}
	}
}

void FMaterialAsyncCacheTracker::Publish()
{
	if (FinishedOwners.IsEmpty() && (DeferredDerivedData.IsEmpty() || !bPendingRemoved))
	{
		return;
	}

	TRACE_CPUPROFILER_EVENT_SCOPE(FMaterialAsyncCacheTracker::Publish);

	// Publishing can finish more pending resources (e.g. through getters), which queue their owners for the next publish.
	TSet<TWeakObjectPtr<UMaterialInterface>> Owners = MoveTemp(FinishedOwners);
	FinishedOwners.Reset();

	// Before the primitives are updated below, so they register with the streamer using the rebuilt texture sampling info.
	// Deferred derived data can only have become ready if a resource stopped being pending since the last scan.
	if (bPendingRemoved)
	{
		bPendingRemoved = false;

		TArray<UMaterialInterface*> ReadyDerivedData;
		for (TSet<TWeakObjectPtr<UMaterialInterface>>::TIterator It = DeferredDerivedData.CreateIterator(); It; ++It)
		{
			UMaterialInterface* Interface = It->Get();
			if (!Interface)
			{
				It.RemoveCurrent();
				NumOutstanding.fetch_sub(1, std::memory_order_release);
			}
			else if (!HasPendingDependency(*Interface) && !HasFinishingDependency(*Interface) && !HasCancelledDependency(*Interface)
				&& !HasRecachingDependency(*Interface))
			{
				ReadyDerivedData.Add(Interface);
				It.RemoveCurrent();
			}
		}

		for (UMaterialInterface* Interface : ReadyDerivedData)
		{
			Interface->UpdateShaderMapDerivedData();
			NumOutstanding.fetch_sub(1, std::memory_order_release);
		}
	}

	TArray<UMaterialInterface*> UpdatedMaterials;
	UpdatedMaterials.Reserve(Owners.Num());
	for (const TWeakObjectPtr<UMaterialInterface>& WeakOwner : Owners)
	{
		if (UMaterialInterface* Owner = WeakOwner.Get())
		{
			UpdatedMaterials.Add(Owner);
		}
	}

	// The owners' uniform expressions, and the state of primitives created while their resources were pending, were captured
	// without the shader maps.
	const bool bPublishToRenderState = !UpdatedMaterials.IsEmpty() && FApp::CanEverRender();
	if (bPublishToRenderState)
	{
		UE::MaterialBuild::GetEngineHost().PublishToRenderState(UpdatedMaterials);
	}

	// Only now that their primitives are updated, so GetNumPending does not report zero before. Before the redraw, whose
	// listeners can check GetNumPending (e.g. through IsCompiling).
	NumOutstanding.fetch_sub(Owners.Num(), std::memory_order_release);

	if (bPublishToRenderState)
	{
		UE::MaterialBuild::GetEngineHost().RedrawViewports();
	}
}

bool FMaterialAsyncCacheTracker::InheritsFrom(const UMaterialInterface& Owner, const UMaterialInterface& Interface)
{
	// Stops at a parent cycle, in case SetParentInternal did not prevent one.
	TArray<const UMaterialInterface*, TInlineAllocator<16>> Visited;
	for (const UMaterialInterface* Current = &Owner; Current && !Visited.Contains(Current); )
	{
		if (Current == &Interface)
		{
			return true;
		}
		Visited.Add(Current);
		const UMaterialInstance* Instance = Cast<UMaterialInstance>(Current);
		Current = Instance ? Instance->Parent.Get() : nullptr;
	}
	return false;
}

void FMaterialAsyncCacheTracker::RegisterEditDelegates()
{
	PreEditChangeHandle = FCoreUObjectDelegates::OnPreObjectPropertyChanged.AddRaw(this, &FMaterialAsyncCacheTracker::HandlePreEditChange);
	ObjectModifiedHandle = FCoreUObjectDelegates::OnObjectModified.AddRaw(this, &FMaterialAsyncCacheTracker::HandleObjectModified);
}

void FMaterialAsyncCacheTracker::HandlePreEditChange(UObject* Object, const FEditPropertyChain& PropertyChain)
{
	if (Object)
	{
		CancelForEdit(*Object);
	}
}

void FMaterialAsyncCacheTracker::HandleObjectModified(UObject* Object)
{
	if (Object)
	{
		CancelForEdit(*Object);
	}
}

uint64 FMaterialAsyncCacheTracker::GetEditGeneration() const
{
	return ObjectModifiedHandle.IsValid() ? EditGeneration : 0;
}

void FMaterialAsyncCacheTracker::CancelForEdit(const UObject& Object)
{
	if (IsInGameThread())
	{
		++EditGeneration;
	}
	if (!IsInGameThread() || (PendingByToken.IsEmpty() && CancelledOwners.IsEmpty()))
	{
		return;
	}

	if (const UMaterialInterface* Interface = Cast<UMaterialInterface>(&Object))
	{
		if (const UMaterial* Material = Cast<UMaterial>(Interface))
		{
			InvalidateCancelledSources(Material);
		}
		CancelPendingForEdit([Interface](const FEntry& Entry)
		{
			return Entry.Owner && InheritsFrom(*Entry.Owner, *Interface);
		}, Cast<UMaterialInstance>(Interface));
	}
	else if (Object.IsA<UMaterialInterfaceEditorOnlyData>() || Object.IsA<UMaterialFunctionInterfaceEditorOnlyData>())
	{
		// The editor-only data of a material, instance or function is an edit of its outer.
		const UObject* Outer = Object.GetOuter();
		if (Outer && (Outer->IsA<UMaterialInterface>() || Outer->IsA<UMaterialFunctionInterface>()))
		{
			CancelForEdit(*Outer);
		}
	}
	else if (const UObject* GraphOwner = FindGraphOwner(Object))
	{
		CancelForEdit(*GraphOwner);
	}
	else if (const UMaterialFunctionInterface* Function = Cast<UMaterialFunctionInterface>(&Object))
	{
		// Cancelled entries no longer have live dependency lookups, so conservatively invalidate their sources.
		InvalidateCancelledSources();
		const FGuid StateId = Function->StateId;
		CancelPendingForEdit([&StateId](const FEntry& Entry)
		{
			return Entry.ReferencedFunctions.Contains(StateId);
		});
	}
	else if (const UMaterialParameterCollection* Collection = Cast<UMaterialParameterCollection>(&Object))
	{
		InvalidateCancelledSources();
		const FGuid StateId = Collection->StateId;
		CancelPendingForEdit([&StateId](const FEntry& Entry)
		{
			return Entry.ReferencedParameterCollections.Contains(StateId);
		});
	}
}

void FMaterialAsyncCacheTracker::InvalidateCancelledSources(const UMaterial* EditedBase)
{
	for (TPair<TWeakObjectPtr<UMaterialInterface>, FCancelledOwner>& Cancelled : CancelledOwners)
	{
		UMaterialInterface* Owner = Cancelled.Key.Get();
		UMaterial* CurrentBase = Owner ? Owner->GetMaterial() : nullptr;
		if (EditedBase && CurrentBase != EditedBase && !Cancelled.Value.Resources.ContainsByPredicate([EditedBase](const FCancelledResource& Resource)
		{
			return Resource.BaseMaterial.Get() == EditedBase;
		}))
		{
			continue;
		}

		// Another owner may already have renewed this base since cancellation. A subsequent edit invalidates that newer identity too.
		auto RecordSourceIdentity = [&Cancelled](UMaterial* Base)
		{
			if (Base && !Cancelled.Value.Resources.ContainsByPredicate([Base](const FCancelledResource& Resource)
			{
				return Resource.BaseMaterial.Get() == Base && Resource.BaseMaterialId == Base->StateId;
			}))
			{
				Cancelled.Value.Resources.Add({ Base, Base->StateId });
			}
		};
		if (EditedBase)
		{
			RecordSourceIdentity(const_cast<UMaterial*>(EditedBase));
		}
		else
		{
			const int32 NumResources = Cancelled.Value.Resources.Num();
			for (int32 Index = 0; Index < NumResources; ++Index)
			{
				RecordSourceIdentity(Cancelled.Value.Resources[Index].BaseMaterial.Get());
			}
			RecordSourceIdentity(CurrentBase);
		}
		Cancelled.Value.bSourceMayHaveChanged = true;
	}
}

void FMaterialAsyncCacheTracker::CancelPendingForEdit(TFunctionRef<bool(const FEntry&)> Predicate, const UMaterialInterface* EditedInstance)
{
	TArray<FMaterial*, TInlineAllocator<4>> MaterialsToCancel;
	for (const TPair<uint64, FMaterial*>& Pending : PendingByToken)
	{
		if (Predicate(Entries.FindChecked(Pending.Value)))
		{
			MaterialsToCancel.Add(Pending.Value);
		}
	}

	for (FMaterial* Material : MaterialsToCancel)
	{
		const FEntry& Entry = Entries.FindChecked(Material);
		if (UMaterialInterface* Owner = const_cast<UMaterialInterface*>(Entry.Owner))
		{
			FCancelledOwner* CancelledOwner = CancelledOwners.Find(Owner);
			if (!CancelledOwner)
			{
				// Counted until it caches again, so GetNumPending does not report zero meanwhile. Before the cancel below stops
				// counting the resource.
				CancelledOwner = &CancelledOwners.Add(Owner);
				NumOutstanding.fetch_add(1, std::memory_order_relaxed);
			}
			CancelledOwner->Resources.Add({ Entry.BaseMaterial, Entry.BaseMaterialId });
			CancelledOwner->bSourceMayHaveChanged |= EditedInstance == nullptr;
			UE_LOGF(LogMaterialAsyncCache, Log, "Cancelled the pending shader cache of %ls for an edit.", *Owner->GetPathName());
		}

		// Stops tracking it, which cancels its lookup.
		Material->CancelSupersededPendingCache();
	}

	if (!MaterialsToCancel.IsEmpty())
	{
		// For edits that do not end in a PostEditChangeProperty that caches them again, e.g. a Modify without an actual change.
		bCheckCancelledOwners = true;
	}
}

void FMaterialAsyncCacheTracker::RecacheCancelledFor(const UMaterialInterface& Interface)
{
	if (!IsInGameThread() || CancelledOwners.IsEmpty())
	{
		return;
	}

	// A non-shader PostEdit can follow an earlier graph edit, so it must use the same source-identity check as tick recovery.
	RecacheCancelledOwners(&Interface, true);
}

void FMaterialAsyncCacheTracker::NotifyResourcesCached(const UMaterialInterface& Interface)
{
	if (IsInGameThread() && !CancelledOwners.IsEmpty() && CancelledOwners.Remove(const_cast<UMaterialInterface*>(&Interface)) > 0)
	{
		NumOutstanding.fetch_sub(1, std::memory_order_release);
		bPendingRemoved = true;
		UE_LOGF(LogMaterialAsyncCache, Log, "%ls cached its shaders again after an edit cancelled its pending shader cache.", *Interface.GetPathName());
	}
}

bool FMaterialAsyncCacheTracker::HasCancelledDependency(const UMaterialInterface& Interface) const
{
	if (!IsInGameThread() || CancelledOwners.IsEmpty())
	{
		return false;
	}

	TArray<const UMaterialInterface*, TInlineAllocator<4>> Owners;
	GatherResourceOwners(Interface, Owners);
	for (const UMaterialInterface* Owner : Owners)
	{
		if (CancelledOwners.Contains(const_cast<UMaterialInterface*>(Owner)))
		{
			return true;
		}
	}
	return false;
}

bool FMaterialAsyncCacheTracker::HasRecachingDependency(const UMaterialInterface& Interface) const
{
	if (!IsInGameThread() || RecachingOwners.IsEmpty())
	{
		return false;
	}

	TArray<const UMaterialInterface*, TInlineAllocator<4>> Owners;
	GatherResourceOwners(Interface, Owners);
	for (const UMaterialInterface* Owner : Owners)
	{
		if (RecachingOwners.Contains(Owner))
		{
			return true;
		}
	}
	return false;
}

bool FMaterialAsyncCacheTracker::HasFinishingDependency(const UMaterialInterface& Interface) const
{
	// Only the game thread writes FinishingByOwner, so it can read it without the lock.
	if (!IsInGameThread() || FinishingByOwner.IsEmpty())
	{
		return false;
	}

	TArray<const UMaterialInterface*, TInlineAllocator<4>> Owners;
	GatherResourceOwners(Interface, Owners);
	for (const UMaterialInterface* Owner : Owners)
	{
		if (FinishingByOwner.Contains(Owner))
		{
			return true;
		}
	}
	return false;
}

void FMaterialAsyncCacheTracker::GatherMaterialsToRenew(const FCancelledOwner& CancelledOwner, TArray<UMaterial*, TInlineAllocator<4>>& OutMaterials)
{
	if (!CancelledOwner.bSourceMayHaveChanged)
	{
		return;
	}

	for (const FCancelledResource& Cancelled : CancelledOwner.Resources)
	{
		UMaterial* BaseMaterial = Cancelled.BaseMaterial.Get();
		if (BaseMaterial && !BaseMaterial->IsDefaultMaterial() && BaseMaterial->StateId == Cancelled.BaseMaterialId)
		{
			OutMaterials.AddUnique(BaseMaterial);
		}
	}
}

bool FMaterialAsyncCacheTracker::PrepareForResourceCache(UMaterialInterface& Interface, bool bCanRegenerateBaseId)
{
	if (!IsInGameThread() || CancelledOwners.IsEmpty())
	{
		return false;
	}

	UMaterial* BaseMaterial = Interface.GetMaterial();
	TArray<UMaterial*, TInlineAllocator<4>> MaterialsToRenew;
	for (const TPair<TWeakObjectPtr<UMaterialInterface>, FCancelledOwner>& Cancelled : CancelledOwners)
	{
		// A base can be cached directly even when only an instance had a pending resource when its graph was edited.
		const bool bUsesBaseMaterial = Cancelled.Value.Resources.ContainsByPredicate([BaseMaterial](const FCancelledResource& Resource)
		{
			return Resource.BaseMaterial.Get() == BaseMaterial;
		});
		if (Cancelled.Key.Get() == &Interface || bUsesBaseMaterial)
		{
			GatherMaterialsToRenew(Cancelled.Value, MaterialsToRenew);
		}
	}

	if (bCanRegenerateBaseId)
	{
		check(Cast<UMaterial>(&Interface) == BaseMaterial);
		// Only decide this base's renewal here. Recaching another captured base before this id changes could recurse back into us.
		if (!MaterialsToRenew.Contains(BaseMaterial))
		{
			return false;
		}
		// The caller renews its id, which also invalidates its instances' pending caches; cancelled with the old id, so they are not
		// renewed again.
		CancelForEdit(*BaseMaterial);
		return true;
	}
	if (!MaterialsToRenew.IsEmpty())
	{
		RecacheOwners({}, MaterialsToRenew);
		if (UMaterialInstance* Instance = Cast<UMaterialInstance>(&Interface))
		{
			Instance->UpdateCachedData();
		}
	}
	return false;
}

void FMaterialAsyncCacheTracker::RecacheCancelledOwners(const UMaterialInterface* Interface, bool bIncludeDescendants)
{
	if (FinishDepth > 0)
	{
		bCheckCancelledOwners = true;
		return;
	}

	TArray<const UMaterialInterface*, TInlineAllocator<4>> DependencyOwners;
	if (Interface)
	{
		GatherResourceOwners(*Interface, DependencyOwners);
	}
	else
	{
		bCheckCancelledOwners = false;
	}

	TArray<UMaterialInterface*> OwnersToRecache;
	TArray<UMaterial*, TInlineAllocator<4>> MaterialsToRenew;
	int32 NumRemoved = 0;
	for (TMap<TWeakObjectPtr<UMaterialInterface>, FCancelledOwner>::TIterator It = CancelledOwners.CreateIterator(); It; ++It)
	{
		UMaterialInterface* Owner = It.Key().Get();
		if (!Owner)
		{
			It.RemoveCurrent();
			++NumRemoved;
			continue;
		}

		if (RecachingOwners.Contains(Owner))
		{
			bCheckCancelledOwners = true;
			continue;
		}

		if (Interface && !(bIncludeDescendants ? InheritsFrom(*Owner, *Interface) : DependencyOwners.Contains(Owner)))
		{
			continue;
		}

		GatherMaterialsToRenew(It.Value(), MaterialsToRenew);

		OwnersToRecache.Add(Owner);
		It.RemoveCurrent();
		++NumRemoved;
	}

	RecacheOwners(OwnersToRecache, MaterialsToRenew);

	// After the recaches counted them again, so GetNumPending does not drop to zero in between.
	NumOutstanding.fetch_sub(NumRemoved, std::memory_order_release);
}

void FMaterialAsyncCacheTracker::RecacheOwners(TConstArrayView<UMaterialInterface*> Owners, TConstArrayView<UMaterial*> MaterialsToRenew)
{
	check(IsInGameThread());

	// An instance's UpdateCachedData can re-enter texture getters before its replacement cache starts. Protect the whole batch,
	// including base-material renewals, until all replacement caches have been started or completed.
	TArray<const UMaterialInterface*, TInlineAllocator<4>> MarkedOwners;
	auto MarkRecaching = [this, &MarkedOwners](const UMaterialInterface* Owner)
	{
		bool bAlreadyRecaching = false;
		RecachingOwners.Add(Owner, &bAlreadyRecaching);
		if (!bAlreadyRecaching)
		{
			MarkedOwners.Add(Owner);
		}
	};
	for (UMaterialInterface* Owner : Owners)
	{
		MarkRecaching(Owner);
	}
	for (UMaterial* Material : MaterialsToRenew)
	{
		MarkRecaching(Material);
	}

	if (!Owners.IsEmpty() || !MaterialsToRenew.IsEmpty())
	{
		// Recovery can replace base or instance resource arrays read by the render thread. Match PostEdit's synchronization,
		// after marking the batch so reentrant getters cannot consume its deferred derived data during the flush.
		FlushRenderingCommands();
	}

	// A new state id gives the base material and its instances new DDC keys, as a PostEditChangeProperty that affects shaders does.
	for (UMaterial* Material : MaterialsToRenew)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(FMaterialAsyncCacheTracker::RenewStateId);
		UE_LOGF(LogMaterialAsyncCache, Log, "Caching %ls with a new state id after an edit cancelled a pending shader cache without renewing its base material identity.", *Material->GetPathName());

		// The new id also invalidates its instances' pending caches; cancelled with the old id, so they are not renewed again.
		CancelForEdit(*Material);
		Material->UpdateCachedExpressionData();
		Material->CacheResourceShadersForRendering(true, EMaterialShaderPrecompileMode::None);
		QueueForPublish(*Material);
		bPendingRemoved = true;
	}

	// Parents first: an instance's recache reads the base properties its parent cached.
	auto GetParentDepth = [](const UMaterialInterface* Interface)
	{
		TArray<const UMaterialInterface*, TInlineAllocator<16>> Visited;
		for (const UMaterialInstance* Instance = Cast<UMaterialInstance>(Interface); Instance && !Visited.Contains(Instance); Instance = Cast<UMaterialInstance>(Instance->Parent))
		{
			Visited.Add(Instance);
		}
		return Visited.Num();
	};
	TArray<TPair<int32, UMaterialInterface*>, TInlineAllocator<8>> OrderedOwners;
	OrderedOwners.Reserve(Owners.Num());
	for (UMaterialInterface* Owner : Owners)
	{
		OrderedOwners.Emplace(GetParentDepth(Owner), Owner);
	}
	Algo::StableSortBy(OrderedOwners, [](const TPair<int32, UMaterialInterface*>& Pair) { return Pair.Key; });

	for (const TPair<int32, UMaterialInterface*>& Pair : OrderedOwners)
	{
		if (!MaterialsToRenew.Contains(Pair.Value))
		{
			Recache(*Pair.Value);
		}
	}

	for (const UMaterialInterface* Owner : MarkedOwners)
	{
		RecachingOwners.Remove(Owner);
	}
	// A nested publish may have skipped these owners while their recovery marks were present.
	bPendingRemoved = true;
}

void FMaterialAsyncCacheTracker::Recache(UMaterialInterface& Owner)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FMaterialAsyncCacheTracker::Recache);
	UE_LOGF(LogMaterialAsyncCache, Log, "Caching %ls again after an edit cancelled its pending shader cache.", *Owner.GetPathName());

	Owner.ForceRecompileForRendering(EMaterialShaderPrecompileMode::None);

	// Its primitives and uniform expressions were set up while it had no shader maps for the cancelled resources, and deferred derived
	// data waiting on it can be updated now.
	QueueForPublish(Owner);
	bPendingRemoved = true;
}

#endif // WITH_EDITOR
