// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "PlayCheckDriveToolset.h"
#include "PlayCheckCameraDirectorSubsystem.h"
#include "PlayCheckModule.h"
#include "PlayCheckToolsetErrors.h"
#include "Animation/AnimInstance.h"
#include "Animation/AnimMontage.h"
#include "AsyncFunctionResult/AsyncFunctionResultFloat.h"
#include "Camera/CameraActor.h"
#include "Camera/CameraComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "EngineUtils.h"
#include "GameFramework/Character.h"
#include "GameFramework/PlayerController.h"
#include "InputAction.h"
#include "Kismet/GameplayStatics.h"
#include "Kismet/KismetSystemLibrary.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/StrongObjectPtr.h"
#include "Algo/AnyOf.h"
#include "Algo/Count.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(PlayCheckDriveToolset)

namespace UE::PlayCheckToolset
{
// File-local. A unity build compiles several toolset files as one translation unit, where an anonymous
// namespace no longer keeps them apart: a name here must not repeat one in another toolset file, and a
// helper two files need lives in PlayCheckToolsetErrors.
namespace
{
	constexpr float MinTimeDilation = 0.01f;
	constexpr float MaxTimeDilation = 10.0f;
	constexpr float MaxBlendSeconds = 10.0f;

	// The exact names UAnimInstance::DisplayDebug gates on, and whether each is on when nothing has been
	// toggled. FDebugDisplayInfo::IsCategoryToggledOn is `ToggledCategories.Contains(Category) !=
	// bDefaultsToOn`, so a toggle FLIPS the default: six of the seven default to on, FullGraph to off.
	struct FAnimationDebugSubCategory
	{
		const TCHAR* Name;
		bool bDefaultsOn;
	};
	constexpr FAnimationDebugSubCategory AnimationDebugSubCategories[] = {
		{ TEXT("SyncGroups"), true },
		{ TEXT("Montages"), true },
		{ TEXT("Graph"), true },
		{ TEXT("Curves"), true },
		{ TEXT("Notifies"), true },
		{ TEXT("FullGraph"), false },
		{ TEXT("FullBlendspaceDisplay"), true },
	};

	// The controller the player's window views from, never a remote client's: player index 0 in a
	// dedicated-server PIE world can be one, and a dedicated server has no local controller at all.
	APlayerController* RequirePlayerController(const FPlayCheckPlayer& Player)
	{
		APlayerController* const Controller = Player.Controller.Get();
		if (Controller == nullptr)
		{
			RaiseToolError(Player.Role == EPlayCheckPlayerRole::DedicatedServer
				? FString::Printf(TEXT("player %d is the dedicated server, which has no local player controller to drive."), Player.Number)
				: FString::Printf(TEXT("player %d (%s) has no local player controller to drive yet."), Player.Number, *GetPlayerWorld(Player).GetName()));
		}
		return Controller;
	}

	APawn* RequirePawn(const FPlayCheckPlayer& Player, APlayerController& Controller)
	{
		APawn* const Pawn = Controller.GetPawn();
		if (Pawn == nullptr)
		{
			RaiseToolError(FString::Printf(TEXT("player %d's %s possesses no pawn to drive."), Player.Number, *Controller.GetName()));
		}
		return Pawn;
	}

	// A one-player async tool reports failure through its result rather than a raised error.
	bool ResolveOnePlayerForWait(const TOptional<TArray<int32>>& Players, const TCHAR* const ToolName, FPlayCheckPlayer& OutPlayer, FString& OutError)
	{
		if (UE::PlayCheckToolset::NamesSeveralPlayers(Players))
		{
			OutError = FString::Printf(TEXT("%s reports one player's facts -- call it once per player."), ToolName);
			return false;
		}
		TArray<FPlayCheckPlayer> Resolved;
		if (!UE::PlayCheck::ResolvePlayers(Players.IsSet() ? TConstArrayView<int32>(Players.GetValue()) : TConstArrayView<int32>(), Resolved, OutError))
		{
			return false;
		}
		if (Resolved.IsEmpty())
		{
			OutError = TEXT("Nothing is playing -- start Play In Editor or a -game session first.");
			return false;
		}
		OutPlayer = Resolved[0];
		return true;
	}

	struct FResolvedInput
	{
		// Exactly one of Action and Key.
		const UInputAction* Action = nullptr;
		FKey Key;
		FVector Value = FVector::ZeroVector;
		// The role, name or path the agent passed, as the input record labels the action.
		FString AskedName;

		bool IsBoolean() const { return Action != nullptr ? Action->ValueType == EInputActionValueType::Boolean : !Key.IsAxis1D(); }
		FString GetInputName() const { return Action != nullptr ? Action->GetName() : Key.GetFName().ToString(); }
	};

	// Where input no Enhanced Input action carries can still be driven: through the keys of the player's legacy mappings or
	// input-component key bindings. Empty when the player has neither, and for an ambiguity, which naming one of the actions
	// settles.
	FString DescribeKeyRoute(const APlayerController& Controller, const FString& ResolveError)
	{
		if (ResolveError.Contains(TEXT("is ambiguous")))
		{
			return FString();
		}
		const TArray<FPlayCheckLegacyMapping> LegacyMappings = FPlayCheckDriveManager::GetLegacyMappings(Controller);
		const int32 BoundMappingCount = static_cast<int32>(Algo::CountIf(LegacyMappings, [](const FPlayCheckLegacyMapping& Mapping) { return Mapping.bBound; }));
		const int32 BoundKeyCount = FPlayCheckDriveManager::GetBoundKeys(Controller).Num();
		if (BoundMappingCount > 0 || BoundKeyCount > 0)
		{
			return FString::Printf(TEXT(". If the input is bound through a legacy mapping or straight to a key (the player's input binds %d legacy ")
				TEXT("mapping(s) and %d key(s), which ListInputActions lists), drive its keys with HoldKey or a key input"), BoundMappingCount, BoundKeyCount);
		}
		if (!LegacyMappings.IsEmpty())
		{
			return FString::Printf(TEXT(". The player has %d legacy mapping(s), none bound by its input (ListInputActions with LegacyFilter * ")
				TEXT("lists them); if the game reads one another way, drive its keys with HoldKey or a key input"), LegacyMappings.Num());
		}
		return FString();
	}

	void RaiseResolveError(const FPlayCheckPlayer& Player, const APlayerController& Controller, const FString& Error)
	{
		RaiseToolError(FString::Printf(TEXT("player %d: %s%s"), Player.Number, *Error, *DescribeKeyRoute(Controller, Error)));
	}

	// Resolves each input against the player's own live mappings and validates its value. Returns false,
	// having raised the tool error, on the first failure.
	bool ResolveInputs(const FPlayCheckPlayer& Player, const APlayerController& Controller, const TArray<FPlayCheckDriveInput>& Inputs,
		TArray<FResolvedInput>& OutResolved)
	{
		const TArray<FPlayCheckInputAction> Actions = FPlayCheckDriveManager::GetActiveInputActions(Controller);
		for (const FPlayCheckDriveInput& Input : Inputs)
		{
			FString Error;
			if (Input.Action.IsEmpty() == Input.Key.IsEmpty())
			{
				RaiseToolError(FString::Printf(TEXT("player %d: each input sets exactly one of action and key, e.g. {action: move, value: {x:0, y:1, z:0}} ")
					TEXT("or {key: MouseX, value: {x:2, y:0, z:0}}"), Player.Number));
				return false;
			}
			FResolvedInput Resolved;
			if (!Input.Key.IsEmpty())
			{
				Resolved.AskedName = Input.Key;
				if (!FPlayCheckDriveManager::ResolveKey(Input.Key, Resolved.Key, Error))
				{
					RaiseToolError(FString::Printf(TEXT("player %d: %s"), Player.Number, *Error));
					return false;
				}
				// A button at zero is left unpressed, as a Boolean action is.
				const bool bLeftUnpressed = !Resolved.Key.IsAxis1D() && Input.Value.IsZero();
				if (!bLeftUnpressed && !FPlayCheckDriveManager::KeyValueFromComponents(Resolved.Key, Input.Value, Resolved.Value, Error))
				{
					RaiseToolError(FString::Printf(TEXT("player %d: %s"), Player.Number, *Error));
					return false;
				}
				OutResolved.Add(MoveTemp(Resolved));
				continue;
			}
			Resolved.Action = FPlayCheckDriveManager::ResolveAction(Input.Action, Actions, Error);
			if (Resolved.Action == nullptr)
			{
				RaiseResolveError(Player, Controller, Error);
				return false;
			}
			Resolved.AskedName = Input.Action;
			// A Boolean at zero is a deliberate "leave it unpressed", which DriveInputs composes on.
			const bool bLeftUnpressed = Resolved.Action->ValueType == EInputActionValueType::Boolean && Input.Value.IsZero();
			if (!bLeftUnpressed && !FPlayCheckDriveManager::ValueFromComponents(*Resolved.Action, Input.Value, Resolved.Value, Error))
			{
				RaiseToolError(FString::Printf(TEXT("player %d: %s"), Player.Number, *Error));
				return false;
			}
			OutResolved.Add(MoveTemp(Resolved));
		}
		return true;
	}

	// DriveInputs' requests for one player's resolved inputs: axis values held for the budget, a Boolean
	// pressed for one frame, a Boolean at zero left out. False, having raised the tool error, on a bad input.
	bool BuildDriveRequests(const FPlayCheckPlayer& Player, const TArray<FResolvedInput>& Resolved, const float Seconds, const int32 Frames,
		TArray<FPlayCheckDriveManager::FInjectionRequest>& OutRequests, TArray<FString>& OutDescribed)
	{
		TSet<const UInputAction*> NamedActions;
		TSet<FKey> NamedKeys;
		for (const FResolvedInput& Input : Resolved)
		{
			bool bAlreadyNamed = false;
			if (Input.Action != nullptr)
			{
				NamedActions.Add(Input.Action, &bAlreadyNamed);
			}
			else
			{
				NamedKeys.Add(Input.Key, &bAlreadyNamed);
			}
			if (bAlreadyNamed)
			{
				RaiseToolError(FString::Printf(TEXT("DriveInputs: %s is named more than once for player %d; name each action and key once."), *Input.GetInputName(), Player.Number));
				return false;
			}
			OutDescribed.Add(FString::Printf(TEXT("%s=%s"), *Input.GetInputName(), *Input.Value.ToCompactString()));
			if (Input.IsBoolean())
			{
				if (Input.Value.IsZero())
				{
					UE_LOGF(LogPlayCheckToolset, Log, "DriveInputs: %ls is left unpressed on player %d", *Input.GetInputName(), Player.Number);
					continue;
				}
				FPlayCheckDriveManager::FInjectionRequest& Request = OutRequests.AddDefaulted_GetRef();
				Request.Action = Input.Action;
				Request.Key = Input.Key;
				Request.Value = Input.Value;
				Request.Frames = 1;
				Request.AskedName = Input.AskedName;
				continue;
			}
			// A named budget was checked before any player resolved; this catches an axis input given none at all.
			FString Error;
			if (!FPlayCheckDriveManager::ValidateBudget(TEXT("DriveInputs"), Seconds, Frames, Error))
			{
				RaiseToolError(FString::Printf(TEXT("player %d: %s"), Player.Number, *Error));
				return false;
			}
			FPlayCheckDriveManager::FInjectionRequest& Request = OutRequests.AddDefaulted_GetRef();
			Request.Action = Input.Action;
			Request.Key = Input.Key;
			Request.Value = Input.Value;
			Request.Seconds = Seconds;
			Request.Frames = Frames;
			Request.AskedName = Input.AskedName;
		}
		if (OutRequests.IsEmpty())
		{
			RaiseToolError(FString::Printf(TEXT("DriveInputs: every input for player %d is a Boolean action or a button left at 0, so there is nothing to drive."), Player.Number));
			return false;
		}
		return true;
	}

	// One player's drive, resolved, checked and built, waiting to be started with the others of its call.
	struct FPendingDrive
	{
		FPlayCheckPlayer Player;
		TArray<FString> Inputs;
		FPlayCheckDriveManager::FPreparedDrive Prepared;
	};

	// Prepared inside the same tool call that resolved the world and controller, so neither can go before it starts.
	bool PrepareInjection(const TCHAR* const ToolName, const FPlayCheckPlayer& Player, APlayerController& Controller,
		const TArray<FPlayCheckDriveManager::FInjectionRequest>& Requests, const FString& Description, TArray<FPendingDrive>& OutPendingDrives)
	{
		FPendingDrive Pending;
		Pending.Player = Player;
		for (const FPlayCheckDriveManager::FInjectionRequest& Request : Requests)
		{
			Pending.Inputs.Add(Request.GetInputName());
		}
		FString Error;
		if (!FPlayCheckModule::GetDriveManager().PrepareInjection(GetPlayerWorld(Player), Controller, Requests, Description, Pending.Prepared, Error))
		{
			RaiseToolError(FString::Printf(TEXT("%s: %s -- no player was driven."), ToolName, *Error));
			return false;
		}
		OutPendingDrives.Add(MoveTemp(Pending));
		return true;
	}

	// Starts every pending drive in one batch inside this one call, so every drive shares GFrameCounter. The
	// batch checks every drive before it applies any input, so a call drives every player it names or none.
	FPlayCheckDriveStarted StartDrives(const TCHAR* const ToolName, TArray<FPendingDrive>& PendingDrives)
	{
		check(!PendingDrives.IsEmpty());
		TArray<FPlayCheckDriveManager::FPreparedDrive> Batch;
		for (FPendingDrive& Pending : PendingDrives)
		{
			Batch.Add(MoveTemp(Pending.Prepared));
		}
		FString Error;
		const TArray<int32> DriveIds = FPlayCheckModule::GetDriveManager().BeginBatch(MoveTemp(Batch), Error);
		if (DriveIds.IsEmpty())
		{
			RaiseToolError(FString::Printf(TEXT("%s: %s -- no player was driven."), ToolName, *Error));
			return FPlayCheckDriveStarted();
		}
		check(DriveIds.Num() == PendingDrives.Num());
		FPlayCheckDriveStarted Started;
		TArray<FPlayCheckPlayer> DrivenPlayers;
		for (int32 PendingIndex = 0; PendingIndex < PendingDrives.Num(); ++PendingIndex)
		{
			const FPendingDrive& Pending = PendingDrives[PendingIndex];
			FPlayCheckPlayerDrive& Drive = Started.Drives.AddDefaulted_GetRef();
			Drive.Player = UE::PlayCheck::MakePlayerRef(Pending.Player);
			Drive.DriveId = DriveIds[PendingIndex];
			Drive.Inputs = Pending.Inputs;
			Drive.StartFrame = static_cast<int64>(GFrameCounter);
			Drive.Notes = FPlayCheckModule::GetDriveManager().GetStartNotes(Drive.DriveId);
			DrivenPlayers.Add(Pending.Player);
		}
		Started.DriveId = Started.Drives[0].DriveId;
		Started.Inputs = Started.Drives[0].Inputs;
		Started.StartFrame = Started.Drives[0].StartFrame;
		Started.Player = Started.Drives[0].Player;
		Started.Notes = Started.Drives[0].Notes;
		Started.OtherPlayers = ListOtherPlayers(DrivenPlayers);
		if (Started.Drives.Num() > 1)
		{
			UE_LOGF(LogPlayCheckToolset, Log, "%ls started %d drives on frame %lld, one per player: %ls", ToolName, Started.Drives.Num(), Started.StartFrame,
				*FString::JoinBy(Started.Drives, TEXT(", "), [](const FPlayCheckPlayerDrive& Drive) { return FString::Printf(TEXT("player %d drive %d"), Drive.Player.Number, Drive.DriveId); }));
		}
		return Started;
	}

	// The actor FrameActor and AimAt name: by object name, which FString compares case-insensitively.
	AActor* FindActorNamed(UWorld& World, const FString& ActorName)
	{
		for (TActorIterator<AActor> Iterator(&World); Iterator; ++Iterator)
		{
			if (Iterator->GetName() == ActorName)
			{
				return *Iterator;
			}
		}
		return nullptr;
	}

	// Whether the player's input reads both mouse axes the legacy way, through an axis mapping its input binds or a key binding.
	bool ReadsLegacyMouseLook(const APlayerController& Controller)
	{
		const TArray<FPlayCheckLegacyMapping> Mappings = FPlayCheckDriveManager::GetLegacyMappings(Controller);
		const TArray<FKey> BoundKeys = FPlayCheckDriveManager::GetBoundKeys(Controller);
		const auto IsRead = [&Mappings, &BoundKeys](const FKey& Key)
		{
			return BoundKeys.Contains(Key) || Mappings.ContainsByPredicate([&Key](const FPlayCheckLegacyMapping& Mapping)
			{
				return Mapping.bAxis && Mapping.bBound
					&& Mapping.Keys.ContainsByPredicate([&Key](const FPlayCheckLegacyKeyMapping& KeyMapping) { return KeyMapping.Key == Key; });
			});
		};
		return IsRead(EKeys::MouseX) && IsRead(EKeys::MouseY);
	}

	// The look an aim steers for the player: Action when named, else the look role; with no look action at all, the mouse keys a
	// legacy look reads (LookAction left null). False, having raised the tool error, when there is neither or the role is ambiguous.
	bool ResolveAimLook(const FPlayCheckPlayer& Player, const APlayerController& Controller, const FString& Action,
		FPlayCheckDriveManager::FAimRequest& OutRequest)
	{
		const FString Role = Action.IsEmpty() ? FString(TEXT("look")) : Action;
		FString Error;
		OutRequest.LookAction = FPlayCheckDriveManager::ResolveAction(Role, FPlayCheckDriveManager::GetActiveInputActions(Controller), Error);
		OutRequest.AskedName = Role;
		if (OutRequest.LookAction != nullptr)
		{
			return true;
		}
		if (!Action.IsEmpty() || Error.Contains(TEXT("is ambiguous")))
		{
			RaiseToolError(FString::Printf(TEXT("AimAt: player %d: %s -- no player was driven."), Player.Number, *Error));
			return false;
		}
		if (ReadsLegacyMouseLook(Controller))
		{
			UE_LOGF(LogPlayCheckToolset, Log, "AimAt: player %d has no look action (%ls), but its input reads MouseX and MouseY the legacy way, so the aim steers those keys",
				Player.Number, *Error);
			return true;
		}
		RaiseToolError(FString::Printf(TEXT("AimAt: player %d: %s; and no legacy axis mapping or key binding its input binds reads both MouseX and MouseY, so ")
			TEXT("there is no look to steer -- turn the view with HoldKey on the keys its look reads (ListInputActions lists them) -- no player was driven."),
			Player.Number, *Error));
		return false;
	}

	// The move a route walks with: the action Options names, else the move role. False, having raised the tool error, when none resolves.
	bool ResolveRouteMove(const FPlayCheckPlayer& Player, const APlayerController& Controller, const FString& Action, FPlayCheckDriveManager::FRouteRequest& OutRequest)
	{
		const FString Role = Action.IsEmpty() ? FString(TEXT("move")) : Action;
		FString Error;
		OutRequest.MoveAction = FPlayCheckDriveManager::ResolveAction(Role, FPlayCheckDriveManager::GetActiveInputActions(Controller), Error);
		OutRequest.MoveAskedName = Role;
		if (OutRequest.MoveAction != nullptr)
		{
			return true;
		}
		RaiseToolError(FString::Printf(TEXT("DriveAlongPath: player %d: %s -- a route walks through the player's 2D move action (ListInputActions lists the ")
			TEXT("actions; name it in options.moveAction when the move role is ambiguous) -- no player was driven."), Player.Number, *Error));
		return false;
	}

	// The look a route's Travel or Target turns: the action Options names, else the look role; with no look action at all, the mouse keys a
	// legacy look reads (LookAction left null). False, having raised the tool error, when there is neither or the role is ambiguous.
	bool ResolveRouteLookAction(const FPlayCheckPlayer& Player, const APlayerController& Controller, const FString& Action, FPlayCheckDriveManager::FRouteRequest& OutRequest)
	{
		const FString Role = Action.IsEmpty() ? FString(TEXT("look")) : Action;
		FString Error;
		OutRequest.LookAction = FPlayCheckDriveManager::ResolveAction(Role, FPlayCheckDriveManager::GetActiveInputActions(Controller), Error);
		OutRequest.LookAskedName = Role;
		if (OutRequest.LookAction != nullptr)
		{
			return true;
		}
		if (!Action.IsEmpty() || Error.Contains(TEXT("is ambiguous")))
		{
			RaiseToolError(FString::Printf(TEXT("DriveAlongPath: player %d: %s -- name the look action in options.lookAction, or pass options.look Keep to leave ")
				TEXT("the view alone -- no player was driven."), Player.Number, *Error));
			return false;
		}
		if (ReadsLegacyMouseLook(Controller))
		{
			UE_LOGF(LogPlayCheckToolset, Log, "DriveAlongPath: player %d has no look action (%ls), but its input reads MouseX and MouseY the legacy way, so the route's "
				"look steers those keys", Player.Number, *Error);
			return true;
		}
		RaiseToolError(FString::Printf(TEXT("DriveAlongPath: player %d: %s; and no legacy axis mapping or key binding its input binds reads both MouseX and ")
			TEXT("MouseY, so the route has no look to turn -- pass options.look Keep to walk sending no look input -- no player was driven."), Player.Number, *Error));
		return false;
	}

	// The actor a route's Target holds the view on: Options' LookTarget in the player's own world, unless it is empty and LookLocation is
	// used. False, having raised the tool error, for an actor that does not exist or turns with the player's own view.
	bool ResolveRouteLookTarget(const FPlayCheckPlayer& Player, const APlayerController& Controller, const FString& ActorName,
		FPlayCheckDriveManager::FRouteRequest& OutRequest)
	{
		if (ActorName.IsEmpty())
		{
			return true;
		}
		const AActor* const TargetActor = FindActorNamed(GetPlayerWorld(Player), ActorName);
		if (TargetActor == nullptr)
		{
			RaiseToolError(FString::Printf(TEXT("DriveAlongPath: no actor named %s exists in player %d's world (options.lookTarget) -- no player was driven."), *ActorName,
				Player.Number));
			return false;
		}
		const APawn* const OwnPawn = Controller.GetPawn();
		if (TargetActor == OwnPawn || TargetActor == Controller.GetViewTarget() || (OwnPawn != nullptr && TargetActor->IsAttachedTo(OwnPawn)))
		{
			RaiseToolError(FString::Printf(TEXT("DriveAlongPath: %s moves with player %d's view (it is the player's own pawn, something attached to it, or its ")
				TEXT("view target), so no view holds on it -- name another actor in options.lookTarget, or a location -- no player was driven."), *ActorName, Player.Number));
			return false;
		}
		OutRequest.LookActor = TargetActor;
		return true;
	}

	// To the viewing controller by name: with no player given, the engine picks the world's first, which in
	// a dedicated-server PIE world can be a remote client's with no HUD to draw the overlay.
	void ExecuteConsoleCommand(APlayerController& Controller, const FString& Command)
	{
		UE_LOGF(LogPlayCheckToolset, Log, "console (%ls): %ls", *Controller.GetName(), *Command);
		UKismetSystemLibrary::ExecuteConsoleCommand(&Controller, Command, &Controller);
	}

	void ResetAnimationDebug(APlayerController& Controller)
	{
		ExecuteConsoleCommand(Controller, TEXT("ShowDebug Reset"));
		ExecuteConsoleCommand(Controller, TEXT("ShowDebugToggleSubCategory Reset"));
	}

	// Every named player's controller, validated before anything is changed on any of them.
	bool RequirePlayerControllers(const TOptional<TArray<int32>>& Players, TArray<APlayerController*>& OutControllers)
	{
		TArray<FPlayCheckPlayer> Targets;
		if (!RequirePlayers(Players, Targets))
		{
			return false;
		}
		for (const FPlayCheckPlayer& Player : Targets)
		{
			APlayerController* const Controller = RequirePlayerController(Player);
			if (Controller == nullptr)
			{
				return false;
			}
			OutControllers.Add(Controller);
		}
		return true;
	}

	// GAreScreenMessagesEnabled is process-global, one flag for every client: without this, a play session
	// that hides the messages leaves them hidden in the editor after it ends.
	struct FScreenMessagesBaseline
	{
		bool bEnabled = true;
		// What SetScreenMessages last wrote. The baseline goes back only while the global still holds it,
		// so a change someone else made since (a console command, the user) is kept.
		bool bApplied = true;
		FDelegateHandle TeardownHandle;
	};
	TOptional<FScreenMessagesBaseline> ScreenMessagesBaseline;

	bool IsPlayWorld(const UWorld* const World)
	{
		return World != nullptr && (World->WorldType == EWorldType::PIE || World->WorldType == EWorldType::Game);
	}
}
	void RestoreScreenMessages()
	{
		if (!ScreenMessagesBaseline.IsSet())
		{
			return;
		}
		FWorldDelegates::OnWorldBeginTearDown.Remove(ScreenMessagesBaseline->TeardownHandle);
		if (GAreScreenMessagesEnabled == ScreenMessagesBaseline->bApplied)
		{
			GAreScreenMessagesEnabled = ScreenMessagesBaseline->bEnabled;
			UE_LOGF(LogPlayCheckToolset, Log, "on-screen debug messages restored to %ls", GAreScreenMessagesEnabled ? TEXT("enabled") : TEXT("disabled"));
		}
		else
		{
			UE_LOGF(LogPlayCheckToolset, Log, "on-screen debug messages were changed since PlayCheck set them -- left %ls",
				GAreScreenMessagesEnabled ? TEXT("enabled") : TEXT("disabled"));
		}
		ScreenMessagesBaseline.Reset();
	}

namespace
{
	// One process-wide baseline: recorded on the first call while play runs, restored once the last play world
	// begins tearing down. Later calls only note the value about to be applied.
	void RecordScreenMessagesBaseline(const bool bApplied)
	{
		if (ScreenMessagesBaseline.IsSet())
		{
			ScreenMessagesBaseline->bApplied = bApplied;
			return;
		}
		FScreenMessagesBaseline& Baseline = ScreenMessagesBaseline.Emplace();
		Baseline.bEnabled = GAreScreenMessagesEnabled;
		Baseline.bApplied = bApplied;
		Baseline.TeardownHandle = FWorldDelegates::OnWorldBeginTearDown.AddLambda([](UWorld* const TearingDown)
		{
			if (!ScreenMessagesBaseline.IsSet() || !IsPlayWorld(TearingDown))
			{
				return;
			}
			// The world contexts directly, not the player resolver: this runs inside a world's teardown.
			check(GEngine);
			const bool bAnotherPlayWorldLives = Algo::AnyOf(GEngine->GetWorldContexts(), [TearingDown](const FWorldContext& WorldContext)
			{
				const UWorld* const LiveWorld = WorldContext.World();
				return IsPlayWorld(LiveWorld) && LiveWorld != TearingDown && !LiveWorld->bIsTearingDown;
			});
			if (!bAnotherPlayWorldLives)
			{
				RestoreScreenMessages();
			}
		});
		UE_LOGF(LogPlayCheckToolset, Log, "on-screen debug messages baseline recorded as %ls; it comes back when the last play world goes",
			Baseline.bEnabled ? TEXT("enabled") : TEXT("disabled"));
	}
}
}

FPlayCheckInputActions UPlayCheckDriveToolset::ListInputActions(const TOptional<TArray<int32>>& Players, const FString& LegacyFilter)
{
	FPlayCheckInputActions Result;
	FPlayCheckPlayer Player;
	if (!UE::PlayCheckToolset::RequireOnePlayer(Players, TEXT("ListInputActions"), Player))
	{
		return Result;
	}
	const APlayerController* const Controller = UE::PlayCheckToolset::RequirePlayerController(Player);
	if (Controller == nullptr)
	{
		return Result;
	}
	Result.Player = UE::PlayCheck::MakePlayerRef(Player);
	const TArray<FPlayCheckInputAction> Actions = FPlayCheckDriveManager::GetActiveInputActions(*Controller);
	for (const FPlayCheckInputAction& Action : Actions)
	{
		FPlayCheckInputActionInfo& Info = Result.Actions.AddDefaulted_GetRef();
		Info.Name = Action.Action->GetName();
		Info.Path = Action.Action->GetPathName();
		Info.ValueType = Action.Action->ValueType;
		Info.bBound = Action.bBound;
		for (const FKey& Key : Action.Keys)
		{
			Info.Keys.Add(Key.GetFName().ToString());
		}
	}
	// The ones the player's input binds first, which are the ones it reads; a project that still ships its legacy defaults
	// can map hundreds it no longer binds.
	TArray<FPlayCheckLegacyMapping> LegacyMappings = FPlayCheckDriveManager::GetLegacyMappings(*Controller);
	LegacyMappings.StableSort([](const FPlayCheckLegacyMapping& First, const FPlayCheckLegacyMapping& Second) { return First.bBound && !Second.bBound; });
	for (const FPlayCheckLegacyMapping& Mapping : LegacyMappings)
	{
		const bool bListed = LegacyFilter.IsEmpty() ? Mapping.bBound : (LegacyFilter == TEXT("*") || Mapping.Name.ToString().Contains(LegacyFilter));
		if (!bListed)
		{
			++Result.UnlistedLegacyMappings;
			continue;
		}
		FPlayCheckLegacyMappingInfo& Info = Result.LegacyMappings.AddDefaulted_GetRef();
		Info.Name = Mapping.Name.ToString();
		Info.bAxis = Mapping.bAxis;
		Info.bBound = Mapping.bBound;
		Info.bEngineDefined = Mapping.bEngineDefined;
		Info.bInverted = Mapping.bInverted;
		for (const FPlayCheckLegacyKeyMapping& KeyMapping : Mapping.Keys)
		{
			FPlayCheckLegacyKeyInfo& KeyInfo = Info.Keys.AddDefaulted_GetRef();
			KeyInfo.Key = KeyMapping.Key.GetFName().ToString();
			KeyInfo.Scale = KeyMapping.Scale;
			for (const FKey& Modifier : KeyMapping.Modifiers)
			{
				KeyInfo.Modifiers.Add(Modifier.GetFName().ToString());
			}
		}
	}
	for (const FKey& Key : FPlayCheckDriveManager::GetBoundKeys(*Controller))
	{
		Result.BoundKeys.Add(Key.GetFName().ToString());
	}
	for (const FPlayCheckDebugBinding& Binding : FPlayCheckDriveManager::GetDebugBindings(*Controller))
	{
		FPlayCheckDebugBindingInfo& Info = Result.DebugBindings.AddDefaulted_GetRef();
		Info.Key = Binding.Key.GetFName().ToString();
		Info.Command = Binding.Command;
		for (const FKey& Modifier : Binding.Modifiers)
		{
			Info.Modifiers.Add(Modifier.GetFName().ToString());
		}
	}
	for (const TCHAR* const Role : { TEXT("move"), TEXT("look"), TEXT("jump") })
	{
		FString Error;
		const UInputAction* const Resolved = FPlayCheckDriveManager::ResolveAction(Role, Actions, Error);
		if (Resolved != nullptr)
		{
			Result.Roles.Add(Role, Resolved->GetName());
			continue;
		}
		// A role legacy mappings or bound keys still carry, such as a look on Turn/LookUp axes, is driven through their keys.
		Result.Roles.Add(Role, FString::Printf(TEXT("unresolved: %s%s"), *Error, *UE::PlayCheckToolset::DescribeKeyRoute(*Controller, Error)));
	}
	UE_LOGF(LogPlayCheckToolset, Log, "ListInputActions: player %d has %d action(s), %d legacy mapping(s) listed (%d left out by the filter '%ls'), %d bound key(s), %d debug binding(s)",
		Player.Number, Result.Actions.Num(), Result.LegacyMappings.Num(), Result.UnlistedLegacyMappings, *LegacyFilter, Result.BoundKeys.Num(), Result.DebugBindings.Num());
	return Result;
}

FPlayCheckDriveStarted UPlayCheckDriveToolset::HoldKey(const FString& Key, const float Value, const float Seconds, const int32 Frames,
	const TOptional<TArray<int32>>& Players)
{
	FString Error;
	if (!FPlayCheckDriveManager::ValidateBudget(TEXT("HoldKey"), Seconds, Frames, Error))
	{
		UE::PlayCheckToolset::RaiseToolError(Error);
		return FPlayCheckDriveStarted();
	}
	FPlayCheckDriveManager::FInjectionRequest Request;
	if (!FPlayCheckDriveManager::ResolveKey(Key, Request.Key, Error)
		|| !FPlayCheckDriveManager::KeyValueFromComponents(Request.Key, FVector(Value, 0.0, 0.0), Request.Value, Error))
	{
		UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("HoldKey: %s"), *Error));
		return FPlayCheckDriveStarted();
	}
	Request.Seconds = Seconds;
	Request.Frames = Frames;
	Request.AskedName = Key;
	TArray<FPlayCheckPlayer> Targets;
	if (!UE::PlayCheckToolset::RequirePlayers(Players, Targets))
	{
		return FPlayCheckDriveStarted();
	}
	TArray<UE::PlayCheckToolset::FPendingDrive> PendingDrives;
	for (const FPlayCheckPlayer& Player : Targets)
	{
		APlayerController* const Controller = UE::PlayCheckToolset::RequirePlayerController(Player);
		if (Controller == nullptr || !UE::PlayCheckToolset::PrepareInjection(TEXT("HoldKey"), Player, *Controller, { Request },
			FString::Printf(TEXT("hold key %s=%g"), *Request.Key.GetFName().ToString(), Request.Value.X), PendingDrives))
		{
			return FPlayCheckDriveStarted();
		}
	}
	return UE::PlayCheckToolset::StartDrives(TEXT("HoldKey"), PendingDrives);
}

FPlayCheckDriveStarted UPlayCheckDriveToolset::HoldInput(const FString& Action, const FVector Value, const float Seconds, const int32 Frames,
	const TOptional<TArray<int32>>& Players)
{
	FString Error;
	if (!FPlayCheckDriveManager::ValidateBudget(TEXT("HoldInput"), Seconds, Frames, Error))
	{
		UE::PlayCheckToolset::RaiseToolError(Error);
		return FPlayCheckDriveStarted();
	}
	TArray<FPlayCheckPlayer> Targets;
	if (!UE::PlayCheckToolset::RequirePlayers(Players, Targets))
	{
		return FPlayCheckDriveStarted();
	}
	TArray<UE::PlayCheckToolset::FPendingDrive> PendingDrives;
	for (const FPlayCheckPlayer& Player : Targets)
	{
		APlayerController* const Controller = UE::PlayCheckToolset::RequirePlayerController(Player);
		if (Controller == nullptr)
		{
			return FPlayCheckDriveStarted();
		}
		const TArray<FPlayCheckInputAction> Actions = FPlayCheckDriveManager::GetActiveInputActions(*Controller);
		const UInputAction* const Resolved = FPlayCheckDriveManager::ResolveAction(Action, Actions, Error);
		if (Resolved == nullptr)
		{
			UE::PlayCheckToolset::RaiseResolveError(Player, *Controller, Error);
			return FPlayCheckDriveStarted();
		}
		FPlayCheckDriveManager::FInjectionRequest Request;
		if (!FPlayCheckDriveManager::ValueFromComponents(*Resolved, Value, Request.Value, Error))
		{
			UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("player %d: %s"), Player.Number, *Error));
			return FPlayCheckDriveStarted();
		}
		Request.Action = Resolved;
		Request.Seconds = Seconds;
		Request.Frames = Frames;
		Request.AskedName = Action;
		if (!UE::PlayCheckToolset::PrepareInjection(TEXT("HoldInput"), Player, *Controller, { Request },
			FString::Printf(TEXT("hold %s=%s"), *Resolved->GetName(), *Request.Value.ToCompactString()), PendingDrives))
		{
			return FPlayCheckDriveStarted();
		}
	}
	return UE::PlayCheckToolset::StartDrives(TEXT("HoldInput"), PendingDrives);
}

FPlayCheckDriveStarted UPlayCheckDriveToolset::PressInput(const FString& Action, const float Seconds, const int32 Frames, const TOptional<TArray<int32>>& Players)
{
	const int32 PressFrames = (Seconds == 0.0f && Frames == 0) ? 1 : Frames;
	FString Error;
	if (!FPlayCheckDriveManager::ValidateBudget(TEXT("PressInput"), Seconds, PressFrames, Error))
	{
		UE::PlayCheckToolset::RaiseToolError(Error);
		return FPlayCheckDriveStarted();
	}
	TArray<FPlayCheckPlayer> Targets;
	if (!UE::PlayCheckToolset::RequirePlayers(Players, Targets))
	{
		return FPlayCheckDriveStarted();
	}
	TArray<UE::PlayCheckToolset::FPendingDrive> PendingDrives;
	for (const FPlayCheckPlayer& Player : Targets)
	{
		APlayerController* const Controller = UE::PlayCheckToolset::RequirePlayerController(Player);
		if (Controller == nullptr)
		{
			return FPlayCheckDriveStarted();
		}
		const TArray<FPlayCheckInputAction> Actions = FPlayCheckDriveManager::GetActiveInputActions(*Controller);
		const UInputAction* const Resolved = FPlayCheckDriveManager::ResolveAction(Action, Actions, Error);
		if (Resolved == nullptr)
		{
			UE::PlayCheckToolset::RaiseResolveError(Player, *Controller, Error);
			return FPlayCheckDriveStarted();
		}
		if (Resolved->ValueType != EInputActionValueType::Boolean)
		{
			UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("player %d: %s is an %s action; PressInput presses Boolean actions -- use HoldInput"),
				Player.Number, *Resolved->GetName(), FPlayCheckDriveManager::GetValueTypeName(*Resolved)));
			return FPlayCheckDriveStarted();
		}
		FPlayCheckDriveManager::FInjectionRequest Request;
		Request.Action = Resolved;
		Request.Value = FVector(1.0, 0.0, 0.0);
		Request.Seconds = Seconds;
		Request.Frames = PressFrames;
		Request.AskedName = Action;
		if (!UE::PlayCheckToolset::PrepareInjection(TEXT("PressInput"), Player, *Controller, { Request }, FString::Printf(TEXT("press %s"), *Resolved->GetName()),
			PendingDrives))
		{
			return FPlayCheckDriveStarted();
		}
	}
	return UE::PlayCheckToolset::StartDrives(TEXT("PressInput"), PendingDrives);
}

FPlayCheckDriveStarted UPlayCheckDriveToolset::DriveInputs(const TOptional<TArray<FPlayCheckDriveInput>>& Inputs, const float Seconds, const int32 Frames,
	const TOptional<TArray<int32>>& Players, const TOptional<TArray<FPlayCheckPlayerInputs>>& PlayerInputs)
{
	if (Inputs.IsSet() && PlayerInputs.IsSet())
	{
		UE::PlayCheckToolset::RaiseToolError(TEXT("DriveInputs: pass Inputs or PlayerInputs, not both -- Inputs drives every player in Players with the same inputs, PlayerInputs gives each player its own."));
		return FPlayCheckDriveStarted();
	}
	if (!Inputs.IsSet() && !PlayerInputs.IsSet())
	{
		UE::PlayCheckToolset::RaiseToolError(TEXT("DriveInputs: pass Inputs, e.g. [{action: move, value: {x:0, y:1, z:0}}], or PlayerInputs, e.g. [{player: 2, inputs: [...]}, {player: 3, inputs: [...]}]."));
		return FPlayCheckDriveStarted();
	}
	if (PlayerInputs.IsSet() && Players.IsSet() && !Players->IsEmpty())
	{
		UE::PlayCheckToolset::RaiseToolError(TEXT("DriveInputs: Players goes with Inputs; PlayerInputs names its own players."));
		return FPlayCheckDriveStarted();
	}
	// Only an axis input needs a budget, so a press-only call may leave both at 0; but a budget that was
	// named is checked whatever the inputs are, as every other drive entry point checks it.
	FString BudgetError;
	if ((Seconds != 0.0f || Frames != 0) && !FPlayCheckDriveManager::ValidateBudget(TEXT("DriveInputs"), Seconds, Frames, BudgetError))
	{
		UE::PlayCheckToolset::RaiseToolError(BudgetError);
		return FPlayCheckDriveStarted();
	}

	// Each target player with the inputs it is driven with, in the order the caller named them.
	TArray<TPair<FPlayCheckPlayer, const TArray<FPlayCheckDriveInput>*>> Targets;
	if (Inputs.IsSet())
	{
		if (Inputs->IsEmpty())
		{
			UE::PlayCheckToolset::RaiseToolError(TEXT("DriveInputs: name at least one input, e.g. [{action: move, value: {x:0, y:1, z:0}}]."));
			return FPlayCheckDriveStarted();
		}
		TArray<FPlayCheckPlayer> Resolved;
		if (!UE::PlayCheckToolset::RequirePlayers(Players, Resolved))
		{
			return FPlayCheckDriveStarted();
		}
		for (const FPlayCheckPlayer& Player : Resolved)
		{
			Targets.Emplace(Player, &Inputs.GetValue());
		}
	}
	else
	{
		if (PlayerInputs->IsEmpty())
		{
			UE::PlayCheckToolset::RaiseToolError(TEXT("DriveInputs: PlayerInputs names no player."));
			return FPlayCheckDriveStarted();
		}
		TArray<int32> Numbers;
		for (const FPlayCheckPlayerInputs& Entry : PlayerInputs.GetValue())
		{
			if (Numbers.Contains(Entry.Player))
			{
				UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("DriveInputs: player %d is named more than once in PlayerInputs; give each player one entry."), Entry.Player));
				return FPlayCheckDriveStarted();
			}
			if (Entry.Inputs.IsEmpty())
			{
				UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("DriveInputs: player %d's entry in PlayerInputs names no input."), Entry.Player));
				return FPlayCheckDriveStarted();
			}
			Numbers.Add(Entry.Player);
		}
		TArray<FPlayCheckPlayer> Resolved;
		if (!UE::PlayCheckToolset::RequirePlayers(TOptional<TArray<int32>>(Numbers), Resolved))
		{
			return FPlayCheckDriveStarted();
		}
		for (const FPlayCheckPlayerInputs& Entry : PlayerInputs.GetValue())
		{
			const FPlayCheckPlayer* const Player = Resolved.FindByPredicate([&Entry](const FPlayCheckPlayer& Candidate) { return Candidate.Number == Entry.Player; });
			check(Player);
			Targets.Emplace(*Player, &Entry.Inputs);
		}
	}

	// Every player's controller, actions and values are resolved against its own mappings before any drive starts.
	TArray<UE::PlayCheckToolset::FPendingDrive> PendingDrives;
	for (const TPair<FPlayCheckPlayer, const TArray<FPlayCheckDriveInput>*>& Target : Targets)
	{
		const FPlayCheckPlayer& Player = Target.Key;
		APlayerController* const Controller = UE::PlayCheckToolset::RequirePlayerController(Player);
		TArray<UE::PlayCheckToolset::FResolvedInput> Resolved;
		if (Controller == nullptr || !UE::PlayCheckToolset::ResolveInputs(Player, *Controller, *Target.Value, Resolved))
		{
			return FPlayCheckDriveStarted();
		}
		TArray<FPlayCheckDriveManager::FInjectionRequest> Requests;
		TArray<FString> Described;
		if (!UE::PlayCheckToolset::BuildDriveRequests(Player, Resolved, Seconds, Frames, Requests, Described))
		{
			return FPlayCheckDriveStarted();
		}
		if (!UE::PlayCheckToolset::PrepareInjection(TEXT("DriveInputs"), Player, *Controller, Requests, FString::Printf(TEXT("drive %s"), *FString::Join(Described, TEXT(", "))),
			PendingDrives))
		{
			return FPlayCheckDriveStarted();
		}
	}
	return UE::PlayCheckToolset::StartDrives(TEXT("DriveInputs"), PendingDrives);
}

FPlayCheckDriveStarted UPlayCheckDriveToolset::DriveDirect(const float MoveRight, const float MoveForward, const float YawPerSecond,
	const float PitchPerSecond, const bool bJump, const float Seconds, const int32 Frames, const TOptional<TArray<int32>>& Players)
{
	TArray<FPlayCheckPlayer> Targets;
	if (!UE::PlayCheckToolset::RequirePlayers(Players, Targets))
	{
		return FPlayCheckDriveStarted();
	}
	TArray<FString> Inputs;
	if (MoveRight != 0.0f || MoveForward != 0.0f || YawPerSecond != 0.0f || PitchPerSecond != 0.0f)
	{
		Inputs.Add(TEXT("direct motion"));
	}
	if (bJump)
	{
		Inputs.Add(TEXT("direct jump"));
	}
	TArray<UE::PlayCheckToolset::FPendingDrive> PendingDrives;
	for (const FPlayCheckPlayer& Player : Targets)
	{
		APlayerController* const Controller = UE::PlayCheckToolset::RequirePlayerController(Player);
		APawn* const Pawn = Controller != nullptr ? UE::PlayCheckToolset::RequirePawn(Player, *Controller) : nullptr;
		if (Pawn == nullptr)
		{
			return FPlayCheckDriveStarted();
		}
		UE::PlayCheckToolset::FPendingDrive Pending;
		Pending.Player = Player;
		Pending.Inputs = Inputs;
		FString Error;
		if (!FPlayCheckModule::GetDriveManager().PrepareDirect(UE::PlayCheckToolset::GetPlayerWorld(Player), *Controller, *Pawn, FVector2D(MoveRight, MoveForward),
			FVector2D(YawPerSecond, PitchPerSecond), bJump, Seconds, Frames, Pending.Prepared, Error))
		{
			UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("DriveDirect: %s -- no player was driven."), *Error));
			return FPlayCheckDriveStarted();
		}
		PendingDrives.Add(MoveTemp(Pending));
	}
	return UE::PlayCheckToolset::StartDrives(TEXT("DriveDirect"), PendingDrives);
}

FPlayCheckDriveStarted UPlayCheckDriveToolset::AimAt(const FString& Actor, const TOptional<FVector>& Location, const float Tolerance, const int32 Frames,
	const FString& Action, const TOptional<TArray<int32>>& Players)
{
	if (Actor.IsEmpty() != Location.IsSet())
	{
		UE::PlayCheckToolset::RaiseToolError(TEXT("AimAt: set exactly one of Actor (an actor's object name in the player's world) and Location (a world location, e.g. {x: 0, y: 0, z: 100})."));
		return FPlayCheckDriveStarted();
	}
	if (Location.IsSet() && Location->ContainsNaN())
	{
		UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("AimAt: Location must be finite, got %s."), *Location->ToString()));
		return FPlayCheckDriveStarted();
	}
	FString Error;
	if (!FPlayCheckDriveManager::ValidateAimTolerance(Tolerance, Error))
	{
		UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("AimAt: %s."), *Error));
		return FPlayCheckDriveStarted();
	}
	if (Frames < 1 || Frames > FPlayCheckDriveManager::MaxDriveFrames)
	{
		UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("AimAt: Frames must be 1..%d, got %d."), FPlayCheckDriveManager::MaxDriveFrames, Frames));
		return FPlayCheckDriveStarted();
	}
	TArray<FPlayCheckPlayer> Targets;
	if (!UE::PlayCheckToolset::RequirePlayers(Players, Targets))
	{
		return FPlayCheckDriveStarted();
	}
	// Every player's target and look are resolved in its own world before any drive starts.
	TArray<UE::PlayCheckToolset::FPendingDrive> PendingDrives;
	for (const FPlayCheckPlayer& Player : Targets)
	{
		APlayerController* const Controller = UE::PlayCheckToolset::RequirePlayerController(Player);
		if (Controller == nullptr)
		{
			return FPlayCheckDriveStarted();
		}
		FPlayCheckDriveManager::FAimRequest Request;
		Request.ToleranceDegrees = Tolerance;
		Request.Frames = Frames;
		if (Location.IsSet())
		{
			Request.Location = Location.GetValue();
		}
		else
		{
			const AActor* const TargetActor = UE::PlayCheckToolset::FindActorNamed(UE::PlayCheckToolset::GetPlayerWorld(Player), Actor);
			if (TargetActor == nullptr)
			{
				UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("AimAt: no actor named %s exists in player %d's world -- no player was driven."), *Actor, Player.Number));
				return FPlayCheckDriveStarted();
			}
			// The view can never turn onto what turns with it.
			const APawn* const OwnPawn = Controller->GetPawn();
			if (TargetActor == OwnPawn || TargetActor == Controller->GetViewTarget() || (OwnPawn != nullptr && TargetActor->IsAttachedTo(OwnPawn)))
			{
				UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("AimAt: %s moves with player %d's view (it is the player's own pawn, something attached to ")
					TEXT("it, or its view target) -- aim at another actor or a location."), *Actor, Player.Number));
				return FPlayCheckDriveStarted();
			}
			Request.Actor = TargetActor;
		}
		if (!UE::PlayCheckToolset::ResolveAimLook(Player, *Controller, Action, Request))
		{
			return FPlayCheckDriveStarted();
		}
		UE::PlayCheckToolset::FPendingDrive Pending;
		Pending.Player = Player;
		if (Request.LookAction != nullptr)
		{
			Pending.Inputs.Add(Request.LookAction->GetName());
		}
		else
		{
			Pending.Inputs = { EKeys::MouseX.GetFName().ToString(), EKeys::MouseY.GetFName().ToString() };
		}
		const FString Description = FString::Printf(TEXT("aim at %s within %g degrees"), Location.IsSet() ? *Location->ToCompactString() : *Request.Actor->GetName(),
			Tolerance);
		if (!FPlayCheckModule::GetDriveManager().PrepareAim(UE::PlayCheckToolset::GetPlayerWorld(Player), *Controller, Request, Description, Pending.Prepared, Error))
		{
			UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("AimAt: %s -- no player was driven."), *Error));
			return FPlayCheckDriveStarted();
		}
		PendingDrives.Add(MoveTemp(Pending));
	}
	return UE::PlayCheckToolset::StartDrives(TEXT("AimAt"), PendingDrives);
}

FPlayCheckDriveStarted UPlayCheckDriveToolset::DriveAlongPath(const TOptional<TArray<FPlayCheckRoutePoint>>& Points, const TOptional<FPlayCheckRouteOptions>& Options,
	const TOptional<TArray<int32>>& Players, const TOptional<TArray<FPlayCheckPlayerRoute>>& PlayerRoutes)
{
	if (Points.IsSet() == PlayerRoutes.IsSet())
	{
		UE::PlayCheckToolset::RaiseToolError(Points.IsSet()
			? TEXT("DriveAlongPath: pass Points or PlayerRoutes, not both -- Points walks every player in Players along one route, PlayerRoutes gives each player its own.")
			: TEXT("DriveAlongPath: pass Points, e.g. [{location: {x: 1200, y: 0, z: 0}}], or PlayerRoutes, e.g. [{player: 1, points: [...]}, {player: 2, points: [...]}]."));
		return FPlayCheckDriveStarted();
	}
	if (PlayerRoutes.IsSet() && Players.IsSet() && !Players->IsEmpty())
	{
		UE::PlayCheckToolset::RaiseToolError(TEXT("DriveAlongPath: Players goes with Points; PlayerRoutes names its own players."));
		return FPlayCheckDriveStarted();
	}
	const FPlayCheckRouteOptions RouteOptions = Options.Get(FPlayCheckRouteOptions());
	FString Error;
	if (!FPlayCheckDriveManager::ValidateRouteOptions(RouteOptions, Error))
	{
		UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("DriveAlongPath: options: %s."), *Error));
		return FPlayCheckDriveStarted();
	}

	// Each target player with the points it walks, in the order the caller named them, every route checked before any player resolves.
	TArray<TPair<FPlayCheckPlayer, const TArray<FPlayCheckRoutePoint>*>> Targets;
	if (Points.IsSet())
	{
		if (!FPlayCheckDriveManager::ValidateRoutePoints(Points.GetValue(), Error))
		{
			UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("DriveAlongPath: %s."), *Error));
			return FPlayCheckDriveStarted();
		}
		TArray<FPlayCheckPlayer> Resolved;
		if (!UE::PlayCheckToolset::RequirePlayers(Players, Resolved))
		{
			return FPlayCheckDriveStarted();
		}
		for (const FPlayCheckPlayer& Player : Resolved)
		{
			Targets.Emplace(Player, &Points.GetValue());
		}
	}
	else
	{
		if (PlayerRoutes->IsEmpty())
		{
			UE::PlayCheckToolset::RaiseToolError(TEXT("DriveAlongPath: PlayerRoutes names no player."));
			return FPlayCheckDriveStarted();
		}
		TArray<int32> Numbers;
		for (const FPlayCheckPlayerRoute& Entry : PlayerRoutes.GetValue())
		{
			if (Numbers.Contains(Entry.Player))
			{
				UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("DriveAlongPath: player %d is named more than once in PlayerRoutes; give each player one route."), Entry.Player));
				return FPlayCheckDriveStarted();
			}
			if (!FPlayCheckDriveManager::ValidateRoutePoints(Entry.Points, Error))
			{
				UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("DriveAlongPath: player %d's route: %s."), Entry.Player, *Error));
				return FPlayCheckDriveStarted();
			}
			Numbers.Add(Entry.Player);
		}
		TArray<FPlayCheckPlayer> Resolved;
		if (!UE::PlayCheckToolset::RequirePlayers(TOptional<TArray<int32>>(Numbers), Resolved))
		{
			return FPlayCheckDriveStarted();
		}
		for (const FPlayCheckPlayerRoute& Entry : PlayerRoutes.GetValue())
		{
			const FPlayCheckPlayer* const Player = Resolved.FindByPredicate([&Entry](const FPlayCheckPlayer& Candidate) { return Candidate.Number == Entry.Player; });
			check(Player);
			Targets.Emplace(*Player, &Entry.Points);
		}
	}

	// Every player's pawn, move and look are resolved in its own world before any drive starts.
	TArray<UE::PlayCheckToolset::FPendingDrive> PendingDrives;
	for (const TPair<FPlayCheckPlayer, const TArray<FPlayCheckRoutePoint>*>& Target : Targets)
	{
		const FPlayCheckPlayer& Player = Target.Key;
		APlayerController* const Controller = UE::PlayCheckToolset::RequirePlayerController(Player);
		if (Controller == nullptr || UE::PlayCheckToolset::RequirePawn(Player, *Controller) == nullptr)
		{
			return FPlayCheckDriveStarted();
		}
		FPlayCheckDriveManager::FRouteRequest Request;
		Request.Points = *Target.Value;
		Request.Options = RouteOptions;
		if (!UE::PlayCheckToolset::ResolveRouteMove(Player, *Controller, RouteOptions.MoveAction, Request))
		{
			return FPlayCheckDriveStarted();
		}
		UE::PlayCheckToolset::FPendingDrive Pending;
		Pending.Player = Player;
		Pending.Inputs.Add(Request.MoveAction->GetName());
		const EPlayCheckRouteLook LookMode = FPlayCheckDriveManager::ResolveRouteLook(RouteOptions.Look, Controller->IsPlayerController());
		if (LookMode == EPlayCheckRouteLook::Target && !UE::PlayCheckToolset::ResolveRouteLookTarget(Player, *Controller, RouteOptions.LookTarget, Request))
		{
			return FPlayCheckDriveStarted();
		}
		if (LookMode != EPlayCheckRouteLook::Keep)
		{
			if (!UE::PlayCheckToolset::ResolveRouteLookAction(Player, *Controller, RouteOptions.LookAction, Request))
			{
				return FPlayCheckDriveStarted();
			}
			if (Request.LookAction != nullptr)
			{
				Pending.Inputs.Add(Request.LookAction->GetName());
			}
			else
			{
				Pending.Inputs.Append({ EKeys::MouseX.GetFName().ToString(), EKeys::MouseY.GetFName().ToString() });
			}
		}
		const FString Description = FString::Printf(TEXT("walk %d point(s) to %s"), Request.Points.Num(), *Request.Points.Last().Location->ToCompactString());
		if (!FPlayCheckModule::GetDriveManager().PrepareRoute(UE::PlayCheckToolset::GetPlayerWorld(Player), *Controller, Request, Description, Pending.Prepared, Error))
		{
			UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("DriveAlongPath: %s -- no player was driven."), *Error));
			return FPlayCheckDriveStarted();
		}
		PendingDrives.Add(MoveTemp(Pending));
	}
	return UE::PlayCheckToolset::StartDrives(TEXT("DriveAlongPath"), PendingDrives);
}

bool UPlayCheckDriveToolset::UpdateRoute(const int32 DriveId, const TArray<FPlayCheckRoutePoint>& Points)
{
	FString Error;
	if (!FPlayCheckModule::GetDriveManager().UpdateRoute(DriveId, Points, Error))
	{
		UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("UpdateRoute: %s."), *Error));
		return false;
	}
	return true;
}

FPlayCheckRouteStatus UPlayCheckDriveToolset::GetRouteStatus(const int32 DriveId)
{
	FPlayCheckRouteStatus Status;
	FString Error;
	if (!FPlayCheckModule::GetDriveManager().GetRouteStatus(DriveId, Status, Error))
	{
		UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("GetRouteStatus: %s."), *Error));
	}
	return Status;
}

UPlayCheckDriveAsyncResult* UPlayCheckDriveToolset::WaitForDrive(const int32 DriveId)
{
	UPlayCheckDriveAsyncResult* const Result = NewObject<UPlayCheckDriveAsyncResult>();
	const bool bWatched = FPlayCheckModule::GetDriveManager().WatchDrive(DriveId,
		[StrongResult = TStrongObjectPtr<UPlayCheckDriveAsyncResult>(Result)](const FPlayCheckDriveResult& DriveResult, const FString& Error)
		{
			if (Error.IsEmpty())
			{
				StrongResult->SetValue(DriveResult);
			}
			else
			{
				StrongResult->SetError(Error);
			}
		});
	if (!bWatched)
	{
		Result->SetError(FString::Printf(TEXT("No running or recently finished drive has id %d."), DriveId));
	}
	return Result;
}

int32 UPlayCheckDriveToolset::ReleaseInputs(const TOptional<TArray<int32>>& Players)
{
	if (!Players.IsSet() || Players->IsEmpty())
	{
		return FPlayCheckModule::GetDriveManager().ReleaseAll();
	}
	TArray<FPlayCheckPlayer> Targets;
	if (!UE::PlayCheckToolset::RequirePlayers(Players, Targets))
	{
		return 0;
	}
	TArray<int32> Numbers;
	for (const FPlayCheckPlayer& Player : Targets)
	{
		Numbers.Add(Player.Number);
	}
	return FPlayCheckModule::GetDriveManager().Release(Numbers);
}

FPlayCheckDriveStatus UPlayCheckDriveToolset::GetDriveStatus(const TOptional<TArray<int32>>& Players)
{
	FPlayCheckDriveStatus Status;
	Status.bHasPlayWorld = !UE::PlayCheck::ListLivePlayers().IsEmpty();
	TArray<int32> Numbers;
	if (Players.IsSet() && !Players->IsEmpty())
	{
		TArray<FPlayCheckPlayer> Targets;
		if (!UE::PlayCheckToolset::RequirePlayers(Players, Targets))
		{
			return Status;
		}
		for (const FPlayCheckPlayer& Player : Targets)
		{
			Numbers.Add(Player.Number);
		}
	}
	for (const FPlayCheckActiveDriveInfo& Drive : FPlayCheckModule::GetDriveManager().GetActiveDrives())
	{
		if (!Numbers.IsEmpty() && !Numbers.Contains(Drive.Player.Number))
		{
			continue;
		}
		FPlayCheckActiveDrive& Active = Status.Drives.AddDefaulted_GetRef();
		Active.DriveId = Drive.DriveId;
		Active.Description = Drive.Description;
		Active.Player = Drive.Player;
		Active.Inputs = Drive.Inputs;
		Active.PlayerBlockedFrames = Drive.PlayerBlockedFrames;
	}
	return Status;
}

UPlayCheckFrameAsyncResult* UPlayCheckDriveToolset::WaitFrames(const int32 Frames, const TOptional<TArray<int32>>& Players)
{
	UPlayCheckFrameAsyncResult* const Result = NewObject<UPlayCheckFrameAsyncResult>();
	if (Frames < 1 || Frames > FPlayCheckDriveManager::MaxDriveFrames)
	{
		Result->SetError(FString::Printf(TEXT("Frames must be in 1..%d, got %d."), FPlayCheckDriveManager::MaxDriveFrames, Frames));
		return Result;
	}
	FPlayCheckPlayer Player;
	FString Error;
	if (!UE::PlayCheckToolset::ResolveOnePlayerForWait(Players, TEXT("WaitFrames"), Player, Error))
	{
		Result->SetError(Error);
		return Result;
	}
	FPlayCheckModule::GetDriveManager().WaitFrames(UE::PlayCheckToolset::GetPlayerWorld(Player), Frames,
		[StrongResult = TStrongObjectPtr<UPlayCheckFrameAsyncResult>(Result), PlayerNumber = Player.Number](const int64 FrameReached, double, const FString& WaitError)
		{
			if (WaitError.IsEmpty())
			{
				StrongResult->SetValue(FrameReached);
			}
			else
			{
				StrongResult->SetError(FString::Printf(TEXT("player %d: %s"), PlayerNumber, *WaitError));
			}
		});
	return Result;
}

UAsyncFunctionResultFloat* UPlayCheckDriveToolset::WaitWorldSeconds(const float Seconds, const TOptional<TArray<int32>>& Players)
{
	UAsyncFunctionResultFloat* const Result = NewObject<UAsyncFunctionResultFloat>();
	if (!FMath::IsFinite(Seconds) || Seconds <= 0.0f || Seconds > FPlayCheckDriveManager::MaxDriveSeconds)
	{
		Result->SetError(FString::Printf(TEXT("Seconds must be in (0, %g], got %g."), FPlayCheckDriveManager::MaxDriveSeconds, Seconds));
		return Result;
	}
	FPlayCheckPlayer Player;
	FString Error;
	if (!UE::PlayCheckToolset::ResolveOnePlayerForWait(Players, TEXT("WaitWorldSeconds"), Player, Error))
	{
		Result->SetError(Error);
		return Result;
	}
	FPlayCheckModule::GetDriveManager().WaitWorldSeconds(UE::PlayCheckToolset::GetPlayerWorld(Player), Seconds,
		[StrongResult = TStrongObjectPtr<UAsyncFunctionResultFloat>(Result), PlayerNumber = Player.Number](int64, const double WorldSecondsElapsed, const FString& WaitError)
		{
			if (WaitError.IsEmpty())
			{
				StrongResult->SetValue(WorldSecondsElapsed);
			}
			else
			{
				StrongResult->SetError(FString::Printf(TEXT("player %d: %s"), PlayerNumber, *WaitError));
			}
		});
	return Result;
}

double UPlayCheckDriveToolset::MeasureClearRun(const double DirectionX, const double DirectionY, const double MaxDistance, const TOptional<TArray<int32>>& Players)
{
	FPlayCheckPlayer Player;
	if (!UE::PlayCheckToolset::RequireOnePlayer(Players, TEXT("MeasureClearRun"), Player))
	{
		return -1.0;
	}
	APlayerController* const Controller = UE::PlayCheckToolset::RequirePlayerController(Player);
	const APawn* const Pawn = Controller != nullptr ? UE::PlayCheckToolset::RequirePawn(Player, *Controller) : nullptr;
	if (Pawn == nullptr)
	{
		return -1.0;
	}
	FString Error;
	const double Clear = FPlayCheckDriveManager::MeasureClearRun(*Pawn, FVector2D(DirectionX, DirectionY), MaxDistance, Error);
	if (Clear < 0.0)
	{
		UE::PlayCheckToolset::RaiseToolError(Error);
	}
	return Clear;
}

UPlayCheckPlaceAsyncResult* UPlayCheckDriveToolset::PlacePlayer(const FVector Location, const TOptional<FRotator>& Rotation, const int32 MaxFrames,
	const TOptional<TArray<int32>>& Players)
{
	UPlayCheckPlaceAsyncResult* const Result = NewObject<UPlayCheckPlaceAsyncResult>();
	if (UE::PlayCheckToolset::NamesSeveralPlayers(Players))
	{
		Result->SetError(TEXT("PlacePlayer places one player -- call it once per player."));
		return Result;
	}
	FPlayCheckPlayer Player;
	FString Error;
	if (!UE::PlayCheckToolset::ResolveOnePlayerForWait(Players, TEXT("PlacePlayer"), Player, Error))
	{
		Result->SetError(Error);
		return Result;
	}
	UE::PlayCheck::PlacePlayer(Player, Location, Rotation, MaxFrames,
		[StrongResult = TStrongObjectPtr<UPlayCheckPlaceAsyncResult>(Result)](const FPlayCheckPlacedPlayer& Placed, const FString& PlaceError)
		{
			if (PlaceError.IsEmpty())
			{
				StrongResult->SetValue(Placed);
			}
			else
			{
				StrongResult->SetError(PlaceError);
			}
		});
	return Result;
}

bool UPlayCheckDriveToolset::FrameActor(const FString& ActorName, const float BlendTime, const TOptional<TArray<int32>>& Players)
{
	if (ActorName.IsEmpty())
	{
		UE::PlayCheckToolset::RaiseToolError(TEXT("ActorName must not be empty."));
		return false;
	}
	if (!FMath::IsFinite(BlendTime) || BlendTime < 0.0f || BlendTime > UE::PlayCheckToolset::MaxBlendSeconds)
	{
		UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("BlendTime must be in 0..%g, got %g."), UE::PlayCheckToolset::MaxBlendSeconds, BlendTime));
		return false;
	}
	TArray<FPlayCheckPlayer> Targets;
	if (!UE::PlayCheckToolset::RequirePlayers(Players, Targets))
	{
		return false;
	}
	// Every player's actor is found in its own world before any view target changes.
	TArray<TPair<APlayerController*, AActor*>> Framings;
	for (const FPlayCheckPlayer& Player : Targets)
	{
		APlayerController* const Controller = UE::PlayCheckToolset::RequirePlayerController(Player);
		if (Controller == nullptr)
		{
			return false;
		}
		AActor* const TargetActor = UE::PlayCheckToolset::FindActorNamed(UE::PlayCheckToolset::GetPlayerWorld(Player), ActorName);
		if (TargetActor == nullptr)
		{
			UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("No actor named %s exists in player %d's world."), *ActorName, Player.Number));
			return false;
		}
		// Framing ends a staged shot, which destroys its camera.
		if (TargetActor->GetName().StartsWith(UPlayCheckCameraDirectorSubsystem::StagedCameraNamePrefix))
		{
			UE::PlayCheckToolset::RaiseToolError(FString::Printf(
				TEXT("%s is PlayCheck's staged camera, which the staged shot already films from; frame another actor, or end the shot with StopShot."), *ActorName));
			return false;
		}
		if (TargetActor == Controller->GetPawn())
		{
			UE_LOGF(LogPlayCheckToolset, Warning,
				"framing %ls, player %d's possessed pawn, gives the view FROM its camera rather than a view OF it; look at a frame before trusting it", *ActorName, Player.Number);
		}
		// The old view target's owner-only primitives stay drawn only while the new one is in their owner chain.
		const AActor* const PriorViewTarget = Controller->GetViewTarget();
		const FPlayCheckViewTargetPrimitives Primitives = UPlayCheckCameraDirectorSubsystem::CollectViewTargetPrimitives(*PriorViewTarget, *TargetActor);
		if (Primitives.LosesFirstPersonView())
		{
			UE_LOGF(LogPlayCheckToolset, Warning,
				"FrameActor: player %d's view moves from %ls to %ls, so it is no longer %ls's first-person view: %ls",
				Player.Number, *PriorViewTarget->GetName(), *ActorName, *PriorViewTarget->GetName(), *Primitives.Describe());
		}
		Framings.Emplace(Controller, TargetActor);
	}
	for (const TPair<APlayerController*, AActor*>& Framing : Framings)
	{
		// A staged shot draws the viewport from its camera whatever the view target is, so it ends first and the framed actor shows.
		UPlayCheckCameraDirectorSubsystem* const CameraDirector = Framing.Key->GetWorld()->GetSubsystem<UPlayCheckCameraDirectorSubsystem>();
		if (CameraDirector != nullptr && CameraDirector->GetStagedCameraFor(*Framing.Key) != nullptr)
		{
			UE_LOGF(LogPlayCheckToolset, Log, "FrameActor: ending %ls's staged shot so the framed actor shows", *Framing.Key->GetName());
			// The camera manager never left the view target, so there is no transition to blend from the staged view.
			if (BlendTime > 0.0f && Framing.Key->GetViewTarget() == Framing.Value)
			{
				UE_LOGF(LogPlayCheckToolset, Warning, "FrameActor: %ls is already %ls's view target, so the view cuts to it from the staged shot rather than blending",
					*Framing.Value->GetName(), *Framing.Key->GetName());
			}
			CameraDirector->StopShot();
		}
		Framing.Key->SetViewTargetWithBlend(Framing.Value, BlendTime);
	}
	return true;
}

FPlayCheckViewTarget UPlayCheckDriveToolset::DescribeViewTarget(const TOptional<TArray<int32>>& Players)
{
	FPlayCheckViewTarget Facts;
	if (UE::PlayCheckToolset::NamesSeveralPlayers(Players))
	{
		UE::PlayCheckToolset::RaiseToolError(TEXT("DescribeViewTarget reports one player's facts -- call it once per player."));
		return Facts;
	}
	TArray<FPlayCheckPlayer> Resolved;
	FString Error;
	if (!UE::PlayCheck::ResolvePlayers(Players.IsSet() ? TConstArrayView<int32>(Players.GetValue()) : TConstArrayView<int32>(), Resolved, Error))
	{
		UE::PlayCheckToolset::RaiseToolError(Error);
		return Facts;
	}
	// Nothing playing is a fact to report, not an error.
	if (Resolved.IsEmpty())
	{
		return Facts;
	}
	const FPlayCheckPlayer& Player = Resolved[0];
	Facts.bHasPlayWorld = true;
	Facts.Player = UE::PlayCheck::MakePlayerRef(Player);
	const APlayerController* const Controller = Player.Controller.Get();
	if (Controller == nullptr)
	{
		return Facts;
	}
	const APawn* const Pawn = Controller->GetPawn();
	const AActor* const ViewTarget = Controller->GetViewTarget();
	const UCameraComponent* const PawnCamera = Pawn != nullptr ? Pawn->FindComponentByClass<UCameraComponent>() : nullptr;
	Facts.ViewTarget = GetNameSafe(ViewTarget);
	Facts.Pawn = GetNameSafe(Pawn);
	Facts.bViewTargetIsPawn = Pawn != nullptr && ViewTarget == Pawn;
	Facts.bPawnOwnsCamera = PawnCamera != nullptr;
	Facts.PawnCameraOffsetFromActor = PawnCamera != nullptr ? FVector::Distance(PawnCamera->GetComponentLocation(), Pawn->GetActorLocation()) : -1.0;
	// A staged shot draws the viewport from its camera and leaves the view target alone.
	const UPlayCheckCameraDirectorSubsystem* const CameraDirector = Controller->GetWorld()->GetSubsystem<UPlayCheckCameraDirectorSubsystem>();
	const ACameraActor* const StagedCamera = CameraDirector != nullptr ? CameraDirector->GetStagedCameraFor(*Controller) : nullptr;
	Facts.bViewIsStaged = StagedCamera != nullptr;
	Facts.StagedCamera = StagedCamera != nullptr ? StagedCamera->GetName() : FString();
	const double ControlYawRadians = FMath::DegreesToRadians(Controller->GetControlRotation().Yaw);
	Facts.ControlForward = FVector2D(FMath::Cos(ControlYawRadians), FMath::Sin(ControlYawRadians));
	return Facts;
}

bool UPlayCheckDriveToolset::SetTimeDilation(const float Dilation, const TOptional<TArray<int32>>& Players)
{
	if (!FMath::IsFinite(Dilation) || Dilation < UE::PlayCheckToolset::MinTimeDilation || Dilation > UE::PlayCheckToolset::MaxTimeDilation)
	{
		UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("Dilation must be in %g..%g, got %g."),
			UE::PlayCheckToolset::MinTimeDilation, UE::PlayCheckToolset::MaxTimeDilation, Dilation));
		return false;
	}
	TArray<FPlayCheckPlayer> Targets;
	if (!UE::PlayCheckToolset::RequirePlayers(Players, Targets))
	{
		return false;
	}
	// The world whose clock governs each named player: a network client's replicated clock is its in-process
	// server's, so setting the client's own would be overwritten; each standalone world is its own.
	TArray<UWorld*> GoverningWorlds;
	for (const FPlayCheckPlayer& Player : Targets)
	{
		UWorld* const GoverningWorld = UE::PlayCheck::ResolveTimeDilationWorld(&UE::PlayCheckToolset::GetPlayerWorld(Player));
		check(GoverningWorld);
		if (GoverningWorld != &UE::PlayCheckToolset::GetPlayerWorld(Player))
		{
			UE_LOGF(LogPlayCheckToolset, Log, "SetTimeDilation: player %d is a network client; its clock is %ls's, which is set instead",
				Player.Number, *GoverningWorld->GetName());
		}
		GoverningWorlds.AddUnique(GoverningWorld);
	}
	TArray<TPair<UWorld*, float>> PreviousDilations;
	for (UWorld* const World : GoverningWorlds)
	{
		const float PreviousDilation = UGameplayStatics::GetGlobalTimeDilation(World);
		UGameplayStatics::SetGlobalTimeDilation(World, Dilation);
		PreviousDilations.Emplace(World, PreviousDilation);
		// Read back: the world clamps to its own Min/MaxGlobalTimeDilation, and a clock rate the agent did
		// not get would mislead every timing judgement it makes next.
		const float AppliedDilation = UGameplayStatics::GetGlobalTimeDilation(World);
		if (!FMath::IsNearlyEqual(AppliedDilation, Dilation))
		{
			// Put every world already set back, so a refused call changes nothing.
			for (const TPair<UWorld*, float>& Previous : PreviousDilations)
			{
				UGameplayStatics::SetGlobalTimeDilation(Previous.Key, Previous.Value);
			}
			UE_LOGF(LogPlayCheckToolset, Log, "global time dilation %g refused: %ls clamps it to %g; left at %g",
				Dilation, *World->GetName(), AppliedDilation, PreviousDilation);
			UE::PlayCheckToolset::RaiseToolError(FString::Printf(
				TEXT("World %s clamps the dilation to %g (its world settings' Min/MaxGlobalTimeDilation), not %g; every clock was left as it was."),
				*World->GetName(), AppliedDilation, Dilation));
			return false;
		}
		UE_LOGF(LogPlayCheckToolset, Log, "global time dilation %g -> %g on %ls", PreviousDilation, AppliedDilation, *World->GetName());
	}
	return true;
}

bool UPlayCheckDriveToolset::SetScreenMessages(const bool bEnabled)
{
	if (UE::PlayCheck::ListLivePlayers().IsEmpty())
	{
		UE::PlayCheckToolset::RaiseToolError(TEXT("Nothing is playing -- start Play In Editor or a -game session first."));
		return false;
	}
	UE::PlayCheckToolset::RecordScreenMessagesBaseline(bEnabled);
	GAreScreenMessagesEnabled = bEnabled;
	UE_LOGF(LogPlayCheckToolset, Log, "on-screen debug messages %ls (process-wide: every client)", bEnabled ? TEXT("enabled") : TEXT("disabled"));
	return true;
}

bool UPlayCheckDriveToolset::SetInputDisplay(const bool bEnabled)
{
	IConsoleVariable* const InputDisplayVariable = IConsoleManager::Get().FindConsoleVariable(TEXT("capture.InputDisplay"));
	check(InputDisplayVariable);
	const int32 Wanted = bEnabled ? 1 : 0;
	InputDisplayVariable->Set(Wanted, ECVF_SetByCode);
	// A value typed in the console (or a temporary override) outranks code, and the set is then ignored.
	if (InputDisplayVariable->GetInt() != Wanted)
	{
		UE_LOGF(LogPlayCheckToolset, Warning, "SetInputDisplay(%ls): capture.InputDisplay stays %d, set at a higher priority than a tool's",
			bEnabled ? TEXT("true") : TEXT("false"), InputDisplayVariable->GetInt());
		UE::PlayCheckToolset::RaiseToolError(FString::Printf(
			TEXT("SetInputDisplay: capture.InputDisplay stays %d -- it was set from the console, which outranks a tool; type 'capture.InputDisplay %d' in the console instead."),
			InputDisplayVariable->GetInt(), Wanted));
		return false;
	}
	UE_LOGF(LogPlayCheckToolset, Log, "live input display %ls (capture.InputDisplay %d, process-wide: every driven player)",
		bEnabled ? TEXT("enabled") : TEXT("disabled"), InputDisplayVariable->GetInt());
	return true;
}

float UPlayCheckDriveToolset::PlayMontage(UAnimMontage* const Montage, const float PlayRate, const TOptional<TArray<int32>>& Players)
{
	if (Montage == nullptr)
	{
		UE::PlayCheckToolset::RaiseToolError(TEXT("Montage must name an AnimMontage asset."));
		return 0.0f;
	}
	if (!FMath::IsFinite(PlayRate) || PlayRate <= 0.0f)
	{
		UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("PlayRate must be greater than 0, got %g."), PlayRate));
		return 0.0f;
	}
	// The refusals Montage_Play would make for the montage itself, made before any player plays it.
	if (Montage->GetPlayLength() <= 0.0f || Montage->GetSkeleton() == nullptr)
	{
		UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("%s cannot play: it has %s."), *Montage->GetPathName(),
			Montage->GetSkeleton() == nullptr ? TEXT("no skeleton") : TEXT("no length")));
		return 0.0f;
	}
	TArray<FPlayCheckPlayer> Targets;
	if (!UE::PlayCheckToolset::RequirePlayers(Players, Targets))
	{
		return 0.0f;
	}
	// Every player's character and anim instance are found before any montage plays.
	TArray<TPair<int32, UAnimInstance*>> AnimInstances;
	for (const FPlayCheckPlayer& Player : Targets)
	{
		APlayerController* const Controller = UE::PlayCheckToolset::RequirePlayerController(Player);
		APawn* const Pawn = Controller != nullptr ? UE::PlayCheckToolset::RequirePawn(Player, *Controller) : nullptr;
		if (Pawn == nullptr)
		{
			return 0.0f;
		}
		const ACharacter* const Character = Cast<ACharacter>(Pawn);
		if (Character == nullptr)
		{
			UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("Player %d's possessed pawn is a %s, not a Character."), Player.Number, *Pawn->GetClass()->GetName()));
			return 0.0f;
		}
		UAnimInstance* const AnimInstance = Character->GetMesh() != nullptr ? Character->GetMesh()->GetAnimInstance() : nullptr;
		if (AnimInstance == nullptr)
		{
			UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("%s has no anim instance; its mesh has no animation blueprint."), *Character->GetName()));
			return 0.0f;
		}
		const USkeletalMesh* const SkeletalMesh = Character->GetMesh()->GetSkeletalMeshAsset();
		if (SkeletalMesh == nullptr || SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton() == nullptr)
		{
			UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("%s's mesh has no skeleton, so no montage can play on player %d."), *Character->GetName(), Player.Number));
			return 0.0f;
		}
		AnimInstances.Emplace(Player.Number, AnimInstance);
	}
	float FirstLength = 0.0f;
	for (int32 EntryIndex = 0; EntryIndex < AnimInstances.Num(); ++EntryIndex)
	{
		const TPair<int32, UAnimInstance*>& Entry = AnimInstances[EntryIndex];
		// Duration, not the default MontageLength: the authored length ignores PlayRate, and a caller waits on this.
		const float Length = Entry.Value->Montage_Play(Montage, PlayRate, EMontagePlayReturnType::Duration);
		UE_LOGF(LogPlayCheckToolset, Log, "montage %ls played on player %d at rate %g for %g seconds", *Montage->GetPathName(), Entry.Key, PlayRate, Length);
		if (Length == 0.0f)
		{
			// Some of Montage_Play's refusals (its slot setup, the anim instance's own skeleton) cannot be checked from here,
			// so the players it already started on are stopped: the call plays on every player or on none.
			for (int32 StartedIndex = 0; StartedIndex < EntryIndex; ++StartedIndex)
			{
				AnimInstances[StartedIndex].Value->Montage_Stop(0.0f, Montage);
				UE_LOGF(LogPlayCheckToolset, Log, "montage %ls stopped on player %d: player %d could not play it", *Montage->GetPathName(),
					AnimInstances[StartedIndex].Key, Entry.Key);
			}
			UE::PlayCheckToolset::RaiseToolError(FString::Printf(TEXT("Montage_Play returned 0 for %s on player %d, the engine's failed-to-play signal; ")
				TEXT("no player plays it."), *Montage->GetPathName(), Entry.Key));
			return 0.0f;
		}
		if (FirstLength == 0.0f)
		{
			FirstLength = Length;
		}
	}
	return FirstLength;
}

bool UPlayCheckDriveToolset::ArmAnimationDebug(const TArray<FString>& SubCategories, const TOptional<TArray<int32>>& Players)
{
	if (SubCategories.IsEmpty())
	{
		UE::PlayCheckToolset::RaiseToolError(TEXT("SubCategories must name at least one of SyncGroups, Montages, Graph, Curves, Notifies, FullGraph, FullBlendspaceDisplay."));
		return false;
	}
	// Validate every name before issuing anything: a half-armed display looks armed in the footage.
	for (const FString& SubCategory : SubCategories)
	{
		const bool bKnown = Algo::AnyOf(UE::PlayCheckToolset::AnimationDebugSubCategories,
			[&SubCategory](const UE::PlayCheckToolset::FAnimationDebugSubCategory& Known) { return SubCategory == Known.Name; });
		if (!bKnown)
		{
			UE::PlayCheckToolset::RaiseToolError(FString::Printf(
				TEXT("%s is not an animation debug sub-category; valid names are SyncGroups, Montages, Graph, Curves, Notifies, FullGraph, FullBlendspaceDisplay."), *SubCategory));
			return false;
		}
	}
	TArray<APlayerController*> Controllers;
	if (!UE::PlayCheckToolset::RequirePlayerControllers(Players, Controllers))
	{
		return false;
	}
	for (APlayerController* const Controller : Controllers)
	{
		UE::PlayCheckToolset::ResetAnimationDebug(*Controller);
		UE::PlayCheckToolset::ExecuteConsoleCommand(*Controller, TEXT("ShowDebug Animation"));
		for (const UE::PlayCheckToolset::FAnimationDebugSubCategory& Known : UE::PlayCheckToolset::AnimationDebugSubCategories)
		{
			const bool bWantedOn = SubCategories.Contains(Known.Name);
			if (bWantedOn != Known.bDefaultsOn)
			{
				UE::PlayCheckToolset::ExecuteConsoleCommand(*Controller, FString::Printf(TEXT("ShowDebugToggleSubCategory %s"), Known.Name));
			}
		}
	}
	return true;
}

bool UPlayCheckDriveToolset::ClearAnimationDebug(const TOptional<TArray<int32>>& Players)
{
	TArray<APlayerController*> Controllers;
	if (!UE::PlayCheckToolset::RequirePlayerControllers(Players, Controllers))
	{
		return false;
	}
	for (APlayerController* const Controller : Controllers)
	{
		UE::PlayCheckToolset::ResetAnimationDebug(*Controller);
	}
	return true;
}
