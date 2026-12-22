// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ToolsetRegistry/ToolsetRegistry.h"

#include "Algo/Compare.h"
#include "Containers/Array.h"
#include "Containers/ContainerAllocationPolicies.h"
#include "Containers/Set.h"
#include "Containers/StringView.h"
#include "Containers/Ticker.h"
#include "Containers/UnrealString.h"
#include "CoreGlobals.h"
#include "Delegates/IDelegateInstance.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#if WITH_EDITOR
#include "Editor.h"
#include "Editor/EditorEngine.h"
#include "Editor/EditorEngineDelegates.h"
#include "PlayInEditorDataTypes.h"
#include "Settings/LevelEditorPlaySettings.h"
#include "UObject/WeakObjectPtrTemplates.h"
#endif
#include "HAL/PlatformTime.h"
#include "Logging/LogVerbosity.h"
#include "Misc/Char.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Optional.h"
#include "Misc/Variant.h"
#include "Modules/ModuleManager.h"
#include "Templates/Casts.h"
#include "Templates/SharedPointer.h"
#include "UObject/Class.h"
#include "UObject/GarbageCollection.h"
#include "UObject/Reload.h"
#include "UObject/UObjectGlobals.h"

#include "ToolsetCore/ToolsetProvider.h"
#include "ToolsetRegistry/AssetPathConverter.h"
#include "ToolsetRegistry/ColorConverter.h"
#include "ToolsetRegistry/ToolCallRecorder.h"
#include "ToolsetRegistry/EnumConverter.h"
#include "ToolsetRegistry/FunctionLibraryToolset.h"
#include "ToolsetRegistry/GuidConverter.h"
#include "ToolsetRegistry/Module.h"
#include "ToolsetRegistry/NamePatternFilter.h"
#include "ToolsetRegistry/ObjectAccess.h"
#include "ToolsetRegistry/ReferenceConverter.h"
#include "ToolsetRegistry/RotatorConverter.h"
#include "ToolsetRegistry/RunOnMainThread.h"
#include "ToolsetRegistry/SpatialConverter.h"
#include "ToolsetRegistry/ToolAccessMode.h"
#include "ToolsetRegistry/ToolsetErrorReporting.h"
#include "ToolsetRegistry/ToolsetRegistryAnalyticsPrivate.h"
#include "ToolsetRegistry/ToolsetRegistryManifest.h"
#include "ToolsetRegistry/ToolsetRegistrySettings.h"
#include "ToolsetRegistry/TransformConverter.h"
#include "ToolsetRegistry/Toolset.h"
#include "ToolsetRegistry/VectorConverter.h"

namespace UE::ToolsetRegistry::Internal
{
	static bool HasUniqueLocalToolNames(const FToolset& Toolset)
	{
		if (Toolset.AllowsCaseDistinctToolNames())
		{
			return true;
		}
		TSet<FString, FCaseInsensitiveToolNameKeyFuncs> RegisteredNames;
		for (const FString& ToolName : Toolset.ListToolNames())
		{
			if (const FString* ExistingName = RegisteredNames.Find(ToolName))
			{
				UE_LOGF(LogToolsetRegistry, Error, "Toolset '%ls': tool names '%ls' and '%ls' conflict. Local tool names must be unique ignoring case.", *Toolset.GetToolsetName(), **ExistingName, *ToolName);
				return false;
			}
			RegisteredNames.Add(ToolName);
		}
		return true;
	}

	static bool AreNamePatternsEqual(const FString& FirstPattern, const FString& SecondPattern)
	{
		return IsRegexNamePattern(FirstPattern) ? FCaseSensitiveToolNameKeyFuncs::Matches(FirstPattern, SecondPattern) : FCaseInsensitiveToolNameKeyFuncs::Matches(FirstPattern, SecondPattern);
	}

#if WITH_EDITOR
	static void RemoveCPUThrottlingOptOut(const FDelegateHandle ThrottleOptOutHandle)
	{
		if (ThrottleOptOutHandle.IsValid() && GEditor)
		{
			const int32 Index = GEditor->ShouldDisableCPUThrottlingDelegates.IndexOfByPredicate(
				[ThrottleOptOutHandle](const UEditorEngine::FShouldDisableCPUThrottling& Delegate)
				{
					return Delegate.GetHandle() == ThrottleOptOutHandle;
				});
			if (ensure(Index != INDEX_NONE))
			{
				GEditor->ShouldDisableCPUThrottlingDelegates.RemoveAtSwap(Index);
			}
		}
	}

	// A module-wide throttling opt-out, taken when a tool call starts or queues a play session and kept
	// until no session is in progress, so the session keeps running at full rate after the call returns.
	// Ending, canceling or failing to start a session checks on the next tick, because a restart ends the
	// old session before it starts the new one. A failed start that reports none of these leaves it
	// registered but inactive until the next session ends. A failed start that leaves the engine reporting
	// a session in progress keeps it until that state clears.
	static FDelegateHandle PlaySessionThrottleOptOutHandle;
	static FDelegateHandle PlaySessionCancelHandle;
	static FDelegateHandle PlaySessionStartupFailedHandle;
	static FTSTicker::FDelegateHandle PlaySessionEndCheckHandle;

	static void ReleasePlaySessionThrottleOptOut()
	{
		UE::Editor::PIE::OnCancel.Remove(PlaySessionCancelHandle);
		UE::Editor::PIE::OnStartupFailed.Remove(PlaySessionStartupFailedHandle);
		PlaySessionCancelHandle.Reset();
		PlaySessionStartupFailedHandle.Reset();
		RemoveCPUThrottlingOptOut(PlaySessionThrottleOptOutHandle);
		PlaySessionThrottleOptOutHandle.Reset();
	}

	static bool ReleasePlaySessionThrottleOptOutIfEnded(float /*DeltaTime*/)
	{
		PlaySessionEndCheckHandle.Reset();
		if (!GEditor || !GEditor->IsPlaySessionInProgress())
		{
			ReleasePlaySessionThrottleOptOut();
		}
		return false;
	}

	static void CheckPlaySessionEndedNextTick()
	{
		if (!PlaySessionEndCheckHandle.IsValid())
		{
			PlaySessionEndCheckHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateStatic(&ReleasePlaySessionThrottleOptOutIfEnded));
		}
	}

	static void HoldThrottleOptOutForPlaySession()
	{
		if (PlaySessionThrottleOptOutHandle.IsValid() || !GEditor)
		{
			return;
		}
		// Some failed starts report neither event, so the opt-out only applies while a session is in progress.
		PlaySessionThrottleOptOutHandle = GEditor->ShouldDisableCPUThrottlingDelegates.Add_GetRef(
			UEditorEngine::FShouldDisableCPUThrottling::CreateLambda([]() { return GEditor && GEditor->IsPlaySessionInProgress(); }))
			.GetHandle();
		PlaySessionCancelHandle = UE::Editor::PIE::OnCancel.AddStatic(&CheckPlaySessionEndedNextTick);
		PlaySessionStartupFailedHandle = UE::Editor::PIE::OnStartupFailed.AddLambda([](const FText& /*FailureReason*/) { CheckPlaySessionEndedNextTick(); });
	}
#endif

	// Editor state held for one tool call. Release() must run on the game thread when the tool
	// completes: the last shared reference can drop on any thread.
	class FEditorStateGuard
	{
	public:
		FEditorStateGuard()
		{
			check(IsInGameThread());

			// Suppress modal popups for the duration of the call.
			UnattendedScriptScope.Emplace();

#if WITH_EDITOR
			// Opt the editor out of "Use Less CPU when in Background" throttling so a backgrounded
			// editor keeps ticking at full rate. Each in-flight tool owns its own delegate entry;
			// with no tools running the list is empty and normal throttling resumes. The user's
			// bThrottleCPUWhenNotForeground setting is untouched.
			if (GEditor)
			{
				ThrottleOptOutHandle = GEditor->ShouldDisableCPUThrottlingDelegates.Add_GetRef(
					UEditorEngine::FShouldDisableCPUThrottling::CreateLambda([]() { return true; }))
					.GetHandle();
				PlayingSessionSettingsAtStart = GetPlayingSessionSettings();
				QueuedPlaySettingsAtStart = GetQueuedPlaySettings();
			}
#endif
		}

		~FEditorStateGuard()
		{
			checkf(bReleased, TEXT("FEditorStateGuard::Release() was never called."));
		}

		// Must be called exactly once, on the game thread.
		void Release()
		{
			check(IsInGameThread());
			checkf(!bReleased, TEXT("FEditorStateGuard::Release() must only be called once."));
			bReleased = true;

#if WITH_EDITOR
			// A play session that was queued or started during the call, such as by StartPIE or a Python
			// request, outlives the call. Each request duplicates its play settings and the session keeps
			// them, so the settings identify a session from its request on, before its world exists, and
			// a restart counts too.
			if (ThrottleOptOutHandle.IsValid() && GEditor)
			{
				if (IsNewPlaySession(GetQueuedPlaySettings()) || IsNewPlaySession(GetPlayingSessionSettings()))
				{
					HoldThrottleOptOutForPlaySession();
				}
			}
			RemoveCPUThrottlingOptOut(ThrottleOptOutHandle);
#endif

			UnattendedScriptScope.Reset();
		}

	private:
#if WITH_EDITOR
		static ULevelEditorPlaySettings* GetQueuedPlaySettings()
		{
			if (!GEditor->IsPlaySessionRequestQueued())
			{
				return nullptr;
			}
			const TOptional<FRequestPlaySessionParams> Request = GEditor->GetPlaySessionRequest();
			return Request.IsSet() ? Request->EditorPlaySettings.Get() : nullptr;
		}

		static ULevelEditorPlaySettings* GetPlayingSessionSettings()
		{
			if (!GEditor->IsPlayingSessionInEditor())
			{
				return nullptr;
			}
			const TOptional<FPlayInEditorSessionInfo> Session = GEditor->GetPlayInEditorSessionInfo();
			return Session.IsSet() ? Session->OriginalRequestParams.EditorPlaySettings.Get() : nullptr;
		}

		bool IsNewPlaySession(const ULevelEditorPlaySettings* PlaySettings) const
		{
			return PlaySettings && PlaySettings != PlayingSessionSettingsAtStart.Get() && PlaySettings != QueuedPlaySettingsAtStart.Get();
		}

		FDelegateHandle ThrottleOptOutHandle;
		TWeakObjectPtr<ULevelEditorPlaySettings> PlayingSessionSettingsAtStart;
		TWeakObjectPtr<ULevelEditorPlaySettings> QueuedPlaySettingsAtStart;
#endif
		bool bReleased = false;
		TOptional<UE::FUnattendedScriptScope> UnattendedScriptScope;
	};
}

namespace UE::ToolsetRegistry
{
	FToolsetRegistry::FToolsetRegistry()
	{
		if (const UToolsetRegistrySettings* Settings = GetDefault<UToolsetRegistrySettings>())
		{
			BlockedNames = Settings->BlockedNames;
			AllowedNames = Settings->AllowedNames;
		}

		TSharedPtr<FToolsetColorConverter> ColorConverter = MakeShared<FToolsetColorConverter>();
		RegisterConverter(ColorConverter);

		TSharedPtr<FToolsetReferenceConverter> ReferenceConverter = MakeShared<FToolsetReferenceConverter>();
		RegisterConverter(ReferenceConverter, UObject::StaticClass());

		TSharedPtr<FToolsetTransformConverter> TransformConverter = MakeShared<FToolsetTransformConverter>();
		RegisterConverter(TransformConverter);

		TSharedPtr<FToolsetVectorConverter> VectorConverter = MakeShared<FToolsetVectorConverter>();
		RegisterConverter(VectorConverter);

		TSharedPtr<FToolsetRotatorConverter> RotatorConverter = MakeShared<FToolsetRotatorConverter>();
		RegisterConverter(RotatorConverter);

		TSharedPtr<FToolsetGuidConverter> GuidConverter = MakeShared<FToolsetGuidConverter>();
		RegisterConverter(GuidConverter);

		TSharedPtr<FToolsetAssetPathConverter> AssetPathConverter = MakeShared<FToolsetAssetPathConverter>();
		RegisterConverter(AssetPathConverter);

		TSharedPtr<FToolsetEnumConverter> EnumConverter = MakeShared<FToolsetEnumConverter>();
		RegisterConverter(EnumConverter);

		OnGatherInstructionsDelegate.AddStatic(&FSpatialConverter::GatherInstructions);

		FCoreDelegates::CleanupUnloadingObjects.AddRaw(this, &FToolsetRegistry::OnCleanupUnloadingObjects);
		FCoreUObjectDelegates::ReloadReinstancingCompleteDelegate.AddRaw(
			this, &FToolsetRegistry::OnReloadReinstancingComplete);
	}

	FToolsetRegistry::~FToolsetRegistry()
	{
		FCoreDelegates::CleanupUnloadingObjects.RemoveAll(this);
		FCoreUObjectDelegates::ReloadReinstancingCompleteDelegate.RemoveAll(this);
		for (const TWeakInterfacePtr<IToolsetPermissionProvider>& Provider : PermissionProviders)
		{
			UnbindPermissionProvider(Provider);
		}
	}

	FToolsetRegistry* FToolsetRegistry::Get()
	{
		// Module-owned for predictable shutdown path. Returns null when the
		// module is not loaded; callers must null-check.
		if (FToolsetRegistryModule* Module =
				FModuleManager::GetModulePtr<FToolsetRegistryModule>(TEXT("ToolsetRegistry")))
		{
			return Module->GetRegistry();
		}
		return nullptr;
	}

	TSharedRef<FToolsetRegistry> FToolsetRegistry::Create(EToolsetManifestBaking ManifestBaking)
	{
		const TSharedRef<FToolsetRegistry> Registry = MakeShareable(new FToolsetRegistry());
		if (ManifestBaking == EToolsetManifestBaking::Baked)
		{
			if (FToolsetRegistryModule* Module =
					FModuleManager::GetModulePtr<FToolsetRegistryModule>(TEXT("ToolsetRegistry")))
			{
				Registry->ManifestBaking = ManifestBaking;
				Module->AddRegistryToBake(Registry);
			}
		}
		return Registry;
	}

	FString FToolDescriptor::MakeQualifiedName(FStringView ToolsetName, FStringView ToolName)
	{
		if (ToolsetName.IsEmpty())
		{
			return FString(ToolName);
		}
		return FString::Printf(TEXT("%.*s.%.*s"), ToolsetName.Len(), ToolsetName.GetData(), ToolName.Len(), ToolName.GetData());
	}

	TValueOrError<FToolDescriptor, FString> FToolDescriptor::FromString(
		const FString& ToolsetAndToolName, bool LogErrors)
	{
		FToolDescriptor Descriptor;
		if (!ToolsetAndToolName.Split(
			TEXT("."), &Descriptor.ToolsetName, &Descriptor.ToolName,
			ESearchCase::IgnoreCase, ESearchDir::FromEnd) ||
			Descriptor.ToolsetName.IsEmpty() || Descriptor.ToolName.IsEmpty())
		{
			FString Message = FString::Printf(
				TEXT("Invalid tool name format. Expected format: ToolsetName.ToolName, got %s"),
				*ToolsetAndToolName);
			if (LogErrors)
			{
				UE_LOGF(LogToolsetRegistry, Error, "%ls", *Message);
			}
			return MakeError(Message);
		}
		return MakeValue(Descriptor);
	}

	void FToolsetRegistry::ApplyFiltersToAllToolsets()
	{
		TArray<FString> ToolsetNames;
		ToolsetNames.Reserve(ToolsetHandlers.Num());
		for (const auto& [ToolsetName, Toolset] : ToolsetHandlers)
		{
			if (Internal::HasUniqueLocalToolNames(*Toolset))
			{
				Toolset->SetNameFilters(BlockedNames, AllowedNames);
			}
			else
			{
				Toolset->SetEnabled(false);
			}
			ToolsetNames.Add(ToolsetName);
		}
		OnToolsetRegistryChangedDelegate.Broadcast(EToolsetRegistryChange::ToolsChanged, ToolsetNames);
	}

	void FToolsetRegistry::RefreshToolset(const TSharedRef<FToolset>& Toolset)
	{
		const FSetElementId ToolsetId = ToolsetHandlers.FindId(Toolset->GetToolsetName());
		if (!ToolsetId.IsValidId() || ToolsetHandlers.Get(ToolsetId).Value.Get() != &Toolset.Get())
		{
			return;
		}
		const FString ToolsetName = ToolsetHandlers.Get(ToolsetId).Key;
		if (Internal::HasUniqueLocalToolNames(*Toolset))
		{
			Toolset->SetNameFilters(BlockedNames, AllowedNames);
		}
		else
		{
			Toolset->SetEnabled(false);
		}
		OnToolsetRegistryChangedDelegate.Broadcast(EToolsetRegistryChange::ToolsChanged, MakeArrayView(&ToolsetName, 1));
	}

	void FToolsetRegistry::AddBlockedName(const FString& Name)
	{
		if (Name.IsEmpty() || BlockedNames.ContainsByPredicate([&Name](const FString& Pattern) { return Internal::AreNamePatternsEqual(Pattern, Name); }))
		{
			return;
		}
		BlockedNames.Add(Name);
		ApplyFiltersToAllToolsets();
	}

	void FToolsetRegistry::RemoveBlockedName(const FString& Name)
	{
		if (BlockedNames.RemoveAll([&Name](const FString& Pattern) { return Internal::AreNamePatternsEqual(Pattern, Name); }) == 0)
		{
			return;
		}
		ApplyFiltersToAllToolsets();
	}

	const TArray<FString>& FToolsetRegistry::GetBlockedNames() const
	{
		return BlockedNames;
	}

	void FToolsetRegistry::AddAllowedName(const FString& Name)
	{
		if (Name.IsEmpty() || AllowedNames.ContainsByPredicate([&Name](const FString& Pattern) { return Internal::AreNamePatternsEqual(Pattern, Name); }))
		{
			return;
		}
		AllowedNames.Add(Name);
		ApplyFiltersToAllToolsets();
	}

	void FToolsetRegistry::RemoveAllowedName(const FString& Name)
	{
		if (AllowedNames.RemoveAll([&Name](const FString& Pattern) { return Internal::AreNamePatternsEqual(Pattern, Name); }) == 0)
		{
			return;
		}
		ApplyFiltersToAllToolsets();
	}

	const TArray<FString>& FToolsetRegistry::GetAllowedNames() const
	{
		return AllowedNames;
	}

	void FToolsetRegistry::OnCleanupUnloadingObjects(TArrayView<UObject*> UnloadingObjects)
	{
		TSet<FString, DefaultKeyFuncs<FString>, TInlineSetAllocator<8>> RemovedToolsetNames;
		for (UObject* UnloadingObject : UnloadingObjects)
		{
			const UClass* ToolsetClass = Cast<UClass>(UnloadingObject);
			// Providers share no base, so the interface is the only thing every toolset class has.
			if (ToolsetClass && ToolsetClass->ImplementsInterface(UToolsetProvider::StaticClass()))
			{
				const FSetElementId ToolsetId = ToolsetHandlers.FindId(FFunctionLibraryToolset::GetToolsetClassName(ToolsetClass));
				if (ToolsetId.IsValidId())
				{
					FString ToolsetName = ToolsetHandlers.Get(ToolsetId).Key;
					UE_LOGF(LogToolsetRegistry, Display, "Unregistering Toolset %ls because its class is unloading", *ToolsetName);
					ToolsetHandlers.Remove(ToolsetId);
					RemovedToolsetNames.Add(MoveTemp(ToolsetName));
				}
			}
		}

		if (RemovedToolsetNames.IsEmpty())
		{
			return;
		}

		for (TMap<FName, TArray<FString>>::TIterator It = PluginToRegisteredToolsets.CreateIterator(); It; ++It)
		{
			It.Value().RemoveAllSwap([&RemovedToolsetNames](const FString& ToolsetName)
			{
				return RemovedToolsetNames.Contains(ToolsetName);
			});
			if (It.Value().IsEmpty())
			{
				It.RemoveCurrent();
			}
		}

		OnToolsetRegistryChangedDelegate.Broadcast(EToolsetRegistryChange::Unregistered, RemovedToolsetNames.Array());
	}

	void FToolsetRegistry::OnReloadReinstancingComplete()
	{
		if (IReload* Reload = GetActiveReloadInterface())
		{
			ReplaceReinstancedToolsets(Reload->GetReinstancedClasses());
		}
	}

	void FToolsetRegistry::ReplaceReinstancedToolsets(const TMap<UClass*, UClass*>& ReinstancedClasses)
	{
		for (const TPair<UClass*, UClass*>& OldAndNew : ReinstancedClasses)
		{
			// No new class means the layout was unchanged and the class was kept; only its default
			// object was rebuilt, which the toolset rebinds to on its next call.
			UClass* NewClass = OldAndNew.Value;
			if (!NewClass)
			{
				continue;
			}

			// The old class is renamed out of the way, so the replacement carries the name the
			// toolset was registered under.
			const FString ToolsetName = FFunctionLibraryToolset::GetToolsetClassName(NewClass);
			const TSharedPtr<FToolset>* ExistingToolsetHandler = ToolsetHandlers.Find(ToolsetName);
			if (!ExistingToolsetHandler || (*ExistingToolsetHandler)->IsValid())
			{
				continue;
			}

			// Rebuilt rather than repointed: the tool bindings hold the old class's UFunctions, and
			// the tools themselves may have changed.
			TSharedPtr<FFunctionLibraryToolset> Replacement = FFunctionLibraryToolset::CreateForClass(NewClass);
			if (Replacement && RegisterToolset(Replacement))
			{
				UE_LOGF(LogToolsetRegistry, Display,
					"Re-registered Toolset %ls after its class was reinstanced", *ToolsetName);
#if WITH_EDITOR
				if (ManifestBaking == EToolsetManifestBaking::Baked)
				{
					Private::ReportIfRuntimeToolset(NewClass);
				}
#endif
			}
			else
			{
				UE_LOGF(LogToolsetRegistry, Warning,
					"Toolset %ls could not be rebuilt after its class was reinstanced and stays "
					"unavailable until it is registered again", *ToolsetName);
				// Still registered, but invalid now, so it exposes nothing.
				const FSetElementId ToolsetId = ToolsetHandlers.FindId(ToolsetName);
				if (ToolsetId.IsValidId())
				{
					const FString RegisteredToolsetName = ToolsetHandlers.Get(ToolsetId).Key;
					OnToolsetRegistryChangedDelegate.Broadcast(EToolsetRegistryChange::ToolsChanged, MakeArrayView(&RegisteredToolsetName, 1));
				}
			}
		}
	}

	bool FToolsetRegistry::RegisterToolset(TSharedPtr<FToolset> ToolsetHandler)
	{
		if (!ToolsetHandler.IsValid())
		{
			UE_LOGF(LogToolsetRegistry, Warning, "Toolset must not be null");
			return false;
		}
		if (!ToolsetHandler->IsValid())
		{
			UE_LOGF(LogToolsetRegistry, Warning, "Cannot register invalid toolset '%ls'", *ToolsetHandler->GetToolsetName());
			return false;
		}

		FString ToolsetName = ToolsetHandler->GetToolsetName();
		if (!Internal::HasUniqueLocalToolNames(*ToolsetHandler))
		{
			return false;
		}
		const FSetElementId ExistingToolsetId = ToolsetHandlers.FindId(ToolsetName);
		if (ExistingToolsetId.IsValidId())
		{
			const TSharedPtr<FToolset>& ExistingToolsetHandler = ToolsetHandlers.Get(ExistingToolsetId).Value;
			if (ExistingToolsetHandler->IsValid())
			{
				if (!Algo::Compare(MakeStringView(ExistingToolsetHandler->GetToolsetName()), MakeStringView(ToolsetName)))
				{
					UE_LOGF(LogToolsetRegistry, Error, "Cannot register toolset '%ls': its name differs only by case from registered toolset '%ls'.", *ToolsetName, *ExistingToolsetHandler->GetToolsetName());
					return false;
				}
				UE_LOGF(
					LogToolsetRegistry, Warning, "Toolset '%ls' already registered.",
					*ToolsetName);
				return false;
			}

			// Listeners see the old toolset gone before the replacement arrives.
			const FString RemovedToolsetName = ToolsetHandlers.Get(ExistingToolsetId).Key;
			ToolsetHandlers.Remove(ExistingToolsetId);
			OnToolsetRegistryChangedDelegate.Broadcast(EToolsetRegistryChange::Unregistered, MakeArrayView(&RemovedToolsetName, 1));
			if (!ensureAlwaysMsgf(!ToolsetHandlers.Contains(ToolsetName), TEXT("Toolset '%s' was registered by a listener while the toolset it replaces was unregistered."), *ToolsetName))
			{
				return false;
			}
		}
		ToolsetHandlers.Add(ToolsetName, ToolsetHandler);

		ToolsetHandler->SetNameFilters(BlockedNames, AllowedNames);

		OnToolsetRegistryChangedDelegate.Broadcast(EToolsetRegistryChange::Registered, MakeArrayView(&ToolsetName, 1));
		return true;
	}

	bool FToolsetRegistry::UnregisterToolset(TSharedPtr<FToolset> ToolsetHandler)
	{
		if (!ToolsetHandler.IsValid())
		{
			UE_LOGF(LogToolsetRegistry, Warning, "Toolset must not be null");
			return false;
		}
		const FString ToolsetName = ToolsetHandler->GetToolsetName();
		const FSetElementId ToolsetId = ToolsetHandlers.FindId(ToolsetName);
		if (!ToolsetId.IsValidId())
		{
			UE_LOGF(
				LogToolsetRegistry, Warning, "Toolset '%ls' not registered",
				*ToolsetName);
			return false;
		}
		const FString RemovedToolsetName = ToolsetHandlers.Get(ToolsetId).Key;
		ToolsetHandlers.Remove(ToolsetId);
		OnToolsetRegistryChangedDelegate.Broadcast(EToolsetRegistryChange::Unregistered, MakeArrayView(&RemovedToolsetName, 1));
		return true;
	}

	bool FToolsetRegistry::RegisterToolsetClass(TNotNull<UClass*> ToolsetClass)
	{
		const TSharedPtr<FFunctionLibraryToolset> Toolset = FFunctionLibraryToolset::CreateForClass(ToolsetClass);
		if (!Toolset)
		{
			return false;
		}

		const FString ToolsetName = Toolset->GetToolsetName();
		if (!RegisterToolset(Toolset))
		{
			UE_LOGF(LogToolsetRegistry, Warning, "Unable to register Toolset %ls", *ToolsetName);
			return false;
		}

		UE_LOGF(LogToolsetRegistry, Display, "Registering Toolset %ls", *ToolsetName);
#if WITH_EDITOR
		if (ManifestBaking == EToolsetManifestBaking::Baked)
		{
			Private::ReportIfRuntimeToolset(ToolsetClass);
		}
#endif
		return true;
	}

	bool FToolsetRegistry::UnregisterToolsetClass(TNotNull<UClass*> ToolsetClass)
	{
		if (!UObjectInitialized())
		{
			return false;
		}

		// Deliberately not gated on IsToolsetClass: a class that registered and later stopped
		// satisfying it, as happens while a class is torn down, would otherwise be stuck in the
		// registry with no way out. An unrecognised name simply finds nothing below.
		const FString ToolsetName = FFunctionLibraryToolset::GetToolsetClassName(ToolsetClass);
		const TSharedPtr<FToolset> Toolset = Find(ToolsetName);
		if (!Toolset)
		{
			return false;
		}

		UE_LOGF(LogToolsetRegistry, Display, "Unregistering Toolset %ls", *ToolsetName);
		return UnregisterToolset(Toolset);
	}

	bool FToolsetRegistry::RegisterToolsetForPlugin(
		FName PluginName, TSharedPtr<FToolset> ToolsetHandler)
	{
		if (!ToolsetHandler.IsValid())
		{
			UE_LOGF(LogToolsetRegistry, Warning, "Toolset must not be null");
			return false;
		}
		const FString ToolsetName = ToolsetHandler->GetToolsetName();
		if (!RegisterToolset(ToolsetHandler))
		{
			return false;
		}
		PluginToRegisteredToolsets.FindOrAdd(PluginName).Add(ToolsetName);
		return true;
	}

	void FToolsetRegistry::UnregisterToolsetsForPlugin(FName PluginName)
	{
		TArray<FString> ToolsetNames;
		if (!PluginToRegisteredToolsets.RemoveAndCopyValue(PluginName, ToolsetNames))
		{
			return;
		}
		for (const FString& ToolsetName : ToolsetNames)
		{
			if (TSharedPtr<FToolset>* Handler = ToolsetHandlers.Find(ToolsetName))
			{
				UnregisterToolset(*Handler);
			}
		}
	}

	namespace
	{
		FString DescribeToolsetNotFound(const FString& ToolsetName, const TMap<FString, TSharedPtr<FToolset>>& ToolsetHandlers)
		{
			TArray<FString> Names;

			// Matches what Find treats as present, so the toolset just asked for is never suggested back.
			for (const TPair<FString, TSharedPtr<FToolset>>& Pair : ToolsetHandlers)
			{
				if (Pair.Value.IsValid() && Pair.Value->IsValid() && Pair.Value->IsEnabled())
				{
					Names.Add(Pair.Key);
				}
			}

			if (Names.IsEmpty())
			{
				return FString::Printf(TEXT("Toolset '%s' not found"), *ToolsetName);
			}

			// A bare name is an exact suffix of its qualified form, which edit distance ranks below any short name.
			const TArray<FString> Containing = Names.FilterByPredicate([&ToolsetName](const FString& Name)
				{
					return Name.Contains(ToolsetName, ESearchCase::IgnoreCase);
				});

			const Internal::FStringSimilaritySummarizer Summarizer(ToolsetName);
			const FString Closest = Summarizer.Summarize(Containing.IsEmpty() ? Names : Containing, TEXT("list the registered toolsets to see them all"), 3, 3);

			return FString::Printf(TEXT("Toolset '%s' not found. Closest registered toolsets: %s"), *ToolsetName, *Closest);
		}
	}

	TSharedPtr<FToolset> FToolsetRegistry::Find(
		const FString& ToolsetName, bool LogErrors, FString* ErrorMessage)
	{
		const TSharedPtr<FToolset> FoundToolsetHandler = FindRegistered(ToolsetName);
		if (FoundToolsetHandler.IsValid() && FoundToolsetHandler->IsEnabled())
		{
			return FoundToolsetHandler;
		}

		if (LogErrors || ErrorMessage)
		{
			FString Message = DescribeToolsetNotFound(ToolsetName, ToolsetHandlers);
			if (LogErrors)
			{
				UE_LOGF(LogToolsetRegistry, Error, "%ls", *Message);
			}
			if (ErrorMessage != nullptr)
			{
				*ErrorMessage = Message;
			}
		}
		return nullptr;
	}

	TSharedPtr<FToolset> FToolsetRegistry::FindRegistered(const FString& ToolsetName) const
	{
		const TSharedPtr<FToolset>* FoundToolsetHandler = ToolsetHandlers.Find(ToolsetName);
		return FoundToolsetHandler && FoundToolsetHandler->IsValid() && (*FoundToolsetHandler)->IsValid() ? *FoundToolsetHandler : nullptr;
	}

	namespace Private
	{
		/** The annotations Toolset publishes for RegisteredToolName, a name within that toolset as it registered it. */
		static TSharedPtr<const FJsonObject> FindToolAnnotationsInToolset(const FToolset& Toolset, const FString& RegisteredToolName)
		{
			const FString ToolsetPrefix = Toolset.GetToolsetName() + TEXT(".");

			// Held by value: the schema owns the objects the reads below go through.
			const FToolsetJsonSchema Schema = Toolset.GetJsonSchema();
			const TSharedPtr<FJsonObject>& SchemaObject = Schema.GetJsonObject();
			const TArray<TSharedPtr<FJsonValue>>* Tools = nullptr;
			if (!SchemaObject.IsValid() || !SchemaObject->TryGetArrayField(TEXT("tools"), Tools))
			{
				return nullptr;
			}
			for (const TSharedPtr<FJsonValue>& ToolValue : *Tools)
			{
				TOptional<FString> SchemaToolName = FToolsetJsonSchema::TryGetToolName(ToolValue);
				if (!SchemaToolName.IsSet())
				{
					continue;
				}
				if (Toolset.AllowsCaseDistinctToolNames())
				{
					if (Algo::Compare(MakeStringView(SchemaToolName.GetValue()).Left(ToolsetPrefix.Len()), MakeStringView(ToolsetPrefix)))
					{
						SchemaToolName->RightChopInline(ToolsetPrefix.Len());
					}
				}
				else
				{
					SchemaToolName->RemoveFromStart(ToolsetPrefix, ESearchCase::IgnoreCase);
				}
				if (!Algo::Compare(MakeStringView(SchemaToolName.GetValue()), MakeStringView(RegisteredToolName)))
				{
					continue;
				}
				const TSharedPtr<FJsonObject>* Annotations = nullptr;
				if (ToolValue->AsObject()->TryGetObjectField(TEXT("annotations"), Annotations))
				{
					return *Annotations;
				}
				return nullptr;
			}
			return nullptr;
		}

		/** The accessMode in Annotations; Execute when it is missing or not recognized. */
		static EToolAccessMode GetAccessMode(const TSharedPtr<const FJsonObject>& Annotations)
		{
			FString AccessMode;
			if (!Annotations.IsValid()
				|| !Annotations->TryGetStringField(TEXT("accessMode"), AccessMode))
			{
				return EToolAccessMode::Execute;
			}
			return ParseAccessMode(AccessMode).Get(EToolAccessMode::Execute);
		}
	}

	TSharedPtr<const FJsonObject> FToolsetRegistry::FindToolAnnotations(const FString& ToolName)
	{
		const TValueOrError<FToolDescriptor, FString> Descriptor =
			FToolDescriptor::FromString(ToolName);
		if (Descriptor.HasError())
		{
			return nullptr;
		}
		const TSharedPtr<FToolset> Toolset = Find(Descriptor.GetValue().ToolsetName);
		if (!Toolset.IsValid() || (Toolset->AllowsCaseDistinctToolNames() && !Algo::Compare(MakeStringView(Toolset->GetToolsetName()), MakeStringView(Descriptor.GetValue().ToolsetName))))
		{
			return nullptr;
		}
		return Private::FindToolAnnotationsInToolset(*Toolset, Toolset->ResolveRegisteredToolName(Descriptor.GetValue().ToolName));
	}

	EToolAccessMode FToolsetRegistry::FindToolAccessMode(const FString& ToolName)
	{
		return Private::GetAccessMode(FindToolAnnotations(ToolName));
	}

	TFuture<TValueOrError<FString, FString>> FToolsetRegistry::ExecuteTool(
		const FString& ToolsetAndToolName, const FString& JsonInput, FToolCallContext Context)
	{
		// Split the tool name to get the toolset name and the actual tool name.
		TValueOrError<FToolDescriptor, FString> ToolDescriptor =
			FToolDescriptor::FromString(ToolsetAndToolName);
		if (ToolDescriptor.HasError())
		{
			return MakeFulfilledPromise<TValueOrError<FString, FString>>(
				MakeError(ToolDescriptor.StealError())).GetFuture();
		}

		// Execute the tool.
		return ExecuteTool(ToolDescriptor.StealValue(), JsonInput, MoveTemp(Context));
	}

	TFuture<TValueOrError<FString, FString>> FToolsetRegistry::ExecuteTool(
		const FToolDescriptor& ToolDescriptor, const FString& JsonInput, FToolCallContext Context)
	{
		// FEditorStateGuard is game-thread only; every known caller already runs there.
		checkf(IsInGameThread(), TEXT("FToolsetRegistry::ExecuteTool must be called from the game thread."));

		if (ToolDescriptor.ToolsetName.IsEmpty() || ToolDescriptor.ToolName.IsEmpty())
		{
			return MakeFulfilledPromise<TValueOrError<FString, FString>>(MakeError(FString(TEXT("Invalid tool descriptor. Expected non-empty toolset and tool names.")))).GetFuture();
		}

		TSharedPtr<FToolset>* FoundToolsetHandler = ToolsetHandlers.Find(ToolDescriptor.ToolsetName);
		if (!FoundToolsetHandler || !(*FoundToolsetHandler)->IsValid() || ((*FoundToolsetHandler)->AllowsCaseDistinctToolNames() && !Algo::Compare(MakeStringView((*FoundToolsetHandler)->GetToolsetName()), MakeStringView(ToolDescriptor.ToolsetName))))
		{
			FString Message = DescribeToolsetNotFound(ToolDescriptor.ToolsetName, ToolsetHandlers);
			UE_LOGF(LogToolsetRegistry, Error, "%ls", *Message);
			return MakeFulfilledPromise<TValueOrError<FString, FString>>(
				MakeError(Message)).GetFuture();
		}

		// Only read tools resolve objects safely while a package is saving or garbage collection holds the object hash
		// lock. Callers outside the MCP server's modal-loop filter, such as Python and Blueprint, reach here too.
		if (UE::IsSavingPackage(nullptr) || IsGarbageCollectingAndLockingUObjectHashTables())
		{
			// Look up the tool dispatch runs: rejoining the names and splitting at the last dot can find another
			// toolset's tool when the tool name contains a dot.
			const FString FullToolName = ToolDescriptor.ToolsetName + TEXT(".") + ToolDescriptor.ToolName;
			const EToolAccessMode AccessMode = Private::GetAccessMode(
				Private::FindToolAnnotationsInToolset(**FoundToolsetHandler, (*FoundToolsetHandler)->ResolveRegisteredToolName(ToolDescriptor.ToolName)));
			if (AccessMode != EToolAccessMode::Read)
			{
				return MakeFulfilledPromise<TValueOrError<FString, FString>>(MakeError(MakeUnsafeReadError(
					FString::Printf(TEXT("Tool '%s', whose access mode is '%s',"), *FullToolName, ToAccessModeString(AccessMode)),
					TEXT("run")))).GetFuture();
			}
		}

		// Editor state adjusted for the duration of the call (CPU throttle opt-out, modal
		// suppression); explicitly released on the game thread once the tool completes, even if
		// that happens on another thread. RunOnMainThread runs inline when already on the game thread.
		TSharedRef<Internal::FEditorStateGuard> EditorStateGuard = MakeShared<Internal::FEditorStateGuard>();

		FString ToolsetName = (*FoundToolsetHandler)->GetToolsetName();
		const bool bRecordAnalytics = Analytics::CanRecordToolCall(ToolsetName);
		// Only native toolsets normalize names because external providers can distinguish their spelling.
		FString ToolName =
			(*FoundToolsetHandler)->ResolveRegisteredToolName(ToolDescriptor.ToolName);
		TOptional<FCallAttribution> Attribution;
		double StartSeconds = 0.0;
		if (bRecordAnalytics)
		{
			Attribution = Context.Attribution;
			StartSeconds = FPlatformTime::Seconds();
		}

		// Execute the tool.
		return (*FoundToolsetHandler)->ExecuteTool(ToolName, JsonInput, MoveTemp(Context))
			.Then([EditorStateGuard, bRecordAnalytics, ToolsetName = MoveTemp(ToolsetName), ToolName = MoveTemp(ToolName), Attribution = MoveTemp(Attribution), StartSeconds](TFuture<TValueOrError<FString, FString>> Future) mutable
			{
				const double DurationSeconds = bRecordAnalytics ? FPlatformTime::Seconds() - StartSeconds : 0.0;
				TValueOrError<FString, FString> Result = Future.Consume();
				// Release() performs the actual game-thread-only mutations explicitly, rather
				// than relying on which thread ends up destroying the last shared reference to
				// EditorStateGuard.
				Internal::RunOnMainThread([EditorStateGuard]() { EditorStateGuard->Release(); });
				if (bRecordAnalytics)
				{
					Analytics::QueueToolCall(MoveTemp(ToolsetName), MoveTemp(ToolName), MoveTemp(Attribution), DurationSeconds, Result.HasValue());
				}
				return Result;
			});
	}

	void FToolsetRegistry::ForEachToolset(
		TFunctionRef<void(const FString& Name, const FToolset& Toolset)> Callback) const
	{
		// Toolsets still registered at exit can reference objects that the exit purge has freed.
		if (!ensureMsgf(UObjectInitialized(), TEXT("The toolset registry was walked after UObjects were shut down.")))
		{
			return;
		}
		for (const TPair<FString, TSharedPtr<FToolset>>& Pair : ToolsetHandlers)
		{
			if (Pair.Value.IsValid() && Pair.Value->IsValid() && Pair.Value->IsEnabled())
			{
				Callback(Pair.Key, *Pair.Value);
			}
		}
	}

	TArray<FToolsetJsonSchema> FToolsetRegistry::GetToolsetJsonSchemas() const
	{
		if (!ensureMsgf(UObjectInitialized(), TEXT("The toolset registry was walked after UObjects were shut down.")))
		{
			return {};
		}
		TArray<FToolsetJsonSchema> Schemas;
		Schemas.Reserve(ToolsetHandlers.Num());
		for (const TPair<FString, TSharedPtr<FToolset>>& Pair : ToolsetHandlers)
		{
			if (!Pair.Value->IsValid())
			{
				continue;
			}
			// An empty schema means the toolset has nothing to advertise.
			FToolsetJsonSchema Schema = Pair.Value->GetJsonSchema();
			if (!Schema.IsEmpty())
			{
				Schemas.Add(MoveTemp(Schema));
			}
		}
		return Schemas;
	}

	TArray<FString> FToolsetRegistry::GatherInstructions() const
	{
		TArray<FString> Instructions;
		OnGatherInstructionsDelegate.Broadcast(Instructions);
		return Instructions;
	}

	bool FToolsetRegistry::RegisterConverter(TSharedPtr<FToolsetJsonConverter> JsonConverter, const UClass* AcceptedObjectClass)
	{
		verify(JsonConverter.IsValid());
		verify(IndexOfConverter(JsonConverter->GetName()) == INDEX_NONE);
		JsonConverters.Add(FRegisteredConverter{JsonConverter, AcceptedObjectClass});
		return true;
	}

	bool FToolsetRegistry::UnregisterConverter(TSharedPtr<FToolsetJsonConverter> JsonConverter)
	{
		if (!JsonConverter.IsValid())
		{
			UE_LOGF(LogToolsetRegistry, Warning, "Converter must not be null");
			return false;
		}
		const int32 Index = IndexOfConverter(JsonConverter->GetName());
		if (Index == INDEX_NONE)
		{
			UE_LOGF(
				LogToolsetRegistry, Warning, "Converter '%ls' not registered",
				*JsonConverter->GetName());
			return false;
		}
		JsonConverters.RemoveAt(Index);
		return true;
	}

	int32 FToolsetRegistry::IndexOfConverter(const FString& Name) const
	{
		return JsonConverters.IndexOfByPredicate([&Name](const FRegisteredConverter& Entry) { return Entry.Converter->GetName() == Name; });
	}

	TSharedPtr<FToolsetJsonConverter> FToolsetRegistry::GetConverterForProperty(
		TNotNull<const FProperty*> Property)
	{
		const FRegisteredConverter* Found = nullptr;
		for (const FRegisteredConverter& Candidate : JsonConverters)
		{
			if (!Candidate.Converter->CanConvertProperty(Property))
			{
				continue;
			}
			const UClass* AcceptedClass = Candidate.AcceptedObjectClass.Get();
			const UClass* FoundClass = Found ? Found->AcceptedObjectClass.Get() : nullptr;
			const bool bCloserMatch = AcceptedClass && (!FoundClass || (AcceptedClass != FoundClass && AcceptedClass->IsChildOf(FoundClass)));
			if (!Found || bCloserMatch)
			{
				Found = &Candidate;
			}
		}
		return Found ? Found->Converter : nullptr;
	}

	bool FToolsetRegistry::RegisterToolsetPermissionProvider(const TScriptInterface<IToolsetPermissionProvider>& Provider)
	{
		if (Provider.GetInterface() == nullptr)
		{
			UE_LOGF(LogToolsetRegistry, Warning, "Permission provider is null; not registered");
			return false;
		}

		const bool bCollectedProviders = CleanupGarbageCollectedPermissionProviders();

		const TWeakInterfacePtr<IToolsetPermissionProvider> WeakProvider(Provider);
		const bool bAdded = !PermissionProviders.Contains(WeakProvider);
		if (bAdded)
		{
			PermissionProviders.Add(WeakProvider);
			Provider->OnPermissionsChanged.AddRaw(this, &FToolsetRegistry::ApplyFiltersToAllToolsets);
		}
		else
		{
			UE_LOGF(LogToolsetRegistry, Warning, "Permission provider already registered");
		}

		if (bAdded || bCollectedProviders)
		{
			ApplyFiltersToAllToolsets();
		}
		return bAdded;
	}

	bool FToolsetRegistry::UnregisterToolsetPermissionProvider(const TScriptInterface<IToolsetPermissionProvider>& Provider)
	{
		// Modules unregister from ShutdownModule, after PurgeAllUObjectsOnExit has freed the providers. Same guard as UnregisterToolsetClass.
		if (!UObjectInitialized())
		{
			return false;
		}

		const bool bCollectedProviders = CleanupGarbageCollectedPermissionProviders();

		const bool bRemoved = Provider.GetInterface() != nullptr
			&& PermissionProviders.RemoveSingle(TWeakInterfacePtr<IToolsetPermissionProvider>(Provider)) > 0;
		if (bRemoved)
		{
			Provider->OnPermissionsChanged.RemoveAll(this);
		}
		else
		{
			UE_LOGF(LogToolsetRegistry, Warning, "Permission provider not registered");
		}

		if (bRemoved || bCollectedProviders)
		{
			ApplyFiltersToAllToolsets();
		}
		return bRemoved;
	}

	TArray<TScriptInterface<IToolsetPermissionProvider>> FToolsetRegistry::GetToolsetPermissionProviders() const
	{
		TArray<TScriptInterface<IToolsetPermissionProvider>> Providers;
		Providers.Reserve(PermissionProviders.Num());
		for (const TWeakInterfacePtr<IToolsetPermissionProvider>& Provider : PermissionProviders)
		{
			if (Provider.IsValid())
			{
				Providers.Emplace(Provider.GetObject());
			}
		}
		return Providers;
	}

	void FToolsetRegistry::SetToolCallRecorder(TSharedPtr<IToolCallRecorder> Recorder)
	{
		ToolCallRecorder = MoveTemp(Recorder);
	}

	TSharedPtr<IToolCallRecorder> FToolsetRegistry::GetToolCallRecorder() const
	{
		return ToolCallRecorder;
	}

	bool FToolsetRegistry::CleanupGarbageCollectedPermissionProviders()
	{
		const int32 CollectedCount = PermissionProviders.RemoveAll(
			[this](const TWeakInterfacePtr<IToolsetPermissionProvider>& RegisteredProvider)
			{
				if (RegisteredProvider.IsValid())
				{
					return false;
				}
				UnbindPermissionProvider(RegisteredProvider);
				return true;
			});
		UE_CLOGF(
			CollectedCount > 0, LogToolsetRegistry, Warning,
			"Dropped %d permission provider(s) collected without unregistering; their restrictions no longer apply",
			CollectedCount);
		return CollectedCount > 0;
	}

	void FToolsetRegistry::UnbindPermissionProvider(const TWeakInterfacePtr<IToolsetPermissionProvider>& Provider)
	{
		if (UObjectInitialized())
		{
			UObject* ProviderObject = Provider.GetWeakObjectPtr().Get(/*bEvenIfPendingKill=*/true);
			if (IToolsetPermissionProvider* ProviderInterface = Cast<IToolsetPermissionProvider>(ProviderObject))
			{
				ProviderInterface->OnPermissionsChanged.RemoveAll(this);
			}
		}
	}
}
