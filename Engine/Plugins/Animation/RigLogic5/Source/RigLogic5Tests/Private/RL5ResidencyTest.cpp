// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "RL5Residency.h"

#include "DNA3Asset.h"
#include "DNA3AssetUserData.h"
#include "DNA3BulkByteSource.h"
#include "DNA3Image.h"
#include "DNA3Module.h"
#include "RL5AnimNodeFixture.h"
#include "RL5AuthoredRig.h"
#include "RL5EvaluationOracle.h"
#include "RL5ImageExtension.h"
#include "RL5MeshMapping.h"
#include "RL5Module.h"
#include "RL5Result.h"
#include "RL5RigInstance.h"
#include "RL5Settings.h"
#include "RL5SharedRig.h"
#include "RL5StoredAsset.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "AssetCompilingManager.h"
#include "Async/Async.h"
#include "Async/Fundamental/Scheduler.h"
#include "Async/Future.h"
#include "Async/TaskGraphInterfaces.h"
#include "Containers/ArrayView.h"
#include "Engine/Engine.h"
#include "HAL/Event.h"
#include "HAL/IConsoleManager.h"
#include "HAL/LowLevelMemTracker.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "IAssetCompilingManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManager.h"
#include "Tasks/Task.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

#include <dna3/Filters.h>
#include <dna3/Fragment.h>
#include <dna3/LODSets.h>
#include <dna3/Types.h>
#include <n2io/Image.h>
#include <n2io/PersistentId.h>
#include <n2io/Streaming.h>
#include <n2io/Unit.h>
#include <n2io/Utils.h>
#include <pma/ScopedPtr.h>
#include <riglogic5/modules/GUIToRaw.h>
#include <riglogic5/modules/Joints.h>
#include <riglogic5/riglogic/CompiledUnits.h>
#include <riglogic5/riglogic/Filters.h>
#include <riglogic5/riglogic/RigLogic.h>
#include <riglogic5/types/AddressSpace.h>
#include <riglogic5/types/Status.h>

#include <utility>

namespace UE::RL5Module::ResidencyTests
{
	using namespace UE::RL5Module::Tests;
	using EStatus = n2io::ReadResult::Status;

	// The eviction delay as the console variable states it.
	inline double EvictionDelayInSeconds()
	{
		const IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(TEXT("a.RigLogic5.ResidencyEvictionDelay"));
		return Variable != nullptr ? Variable->GetFloat() : 0.0;
	}

	// A residency, named "held", over an image - the authored rig's, where none is given - streamed from
	// a byte source that holds its reads back, and the two delays as the console variables state them. The image is
	// as its asset hands it out, its inline units resident, and the source's record starts behind them - unless
	// !bTheInlineUnits, a state no asset hands out.
	struct FHeldResidency
	{
		bool Build(FAutomationTestBase& Test, TSharedPtr<FDNA3Image> Whole = nullptr, n2io::PersistentId Composition = n2io::PersistentId(), const TSharedPtr<FDNA3MemoryResources>& MemoryResources = nullptr, bool bTheInlineUnits = true)
		{
			if (!Whole.IsValid())
			{
				Whole = AuthorRig(Test, 1u).Image;
			}
			if (!Whole.IsValid())
			{
				return false;
			}
			const TArray<uint8> Bytes(Whole->GetBytes());
			Held = new FHeldByteSource(Bytes);
			const TConstArrayView<uint8> Manifest = TConstArrayView<uint8>(Bytes).Left(ManifestLength(Bytes));
			Image = FDNA3ImageTestSeam::Load(Manifest, TUniquePtr<FDNA3ByteSource>(Held), MemoryResources).Image;
			if (!Test.TestTrue(TEXT("the authored rig's manifest loads streamed"), Image.IsValid()) || (bTheInlineUnits && !FetchTheInlineUnits(Test)))
			{
				Held = nullptr;
				return false;
			}
			Held->StartTheRecord();
			Residency = FRL5Residency::Create(Image.ToSharedRef(), FRL5Configuration(Composition, nullptr), Policy, Eviction, EDNA3ReadAheadPolicy::Never, Representation, TEXT("held"));
			const IConsoleVariable* Retry = IConsoleManager::Get().FindConsoleVariable(TEXT("a.RigLogic5.ResidencyRetryDelay"));
			EvictionDelay = EvictionDelayInSeconds();
			RetryDelay = Retry != nullptr ? Retry->GetFloat() : 0.0;
			return Test.TestTrue(TEXT("the eviction delay and the retry delay are longer than a second"), EvictionDelay > 1.0 && RetryDelay > 1.0);
		}

		// A task behind reads the source holds ends once the test lands them: they are landed Cancelled ahead of the
		// residency's end, which hands its task to the game thread.
		~FHeldResidency()
		{
			if (Held != nullptr && Held->NumHeld() > 0)
			{
				Held->Release([](int32) { return EStatus::Cancelled; });
			}
		}

		// The ends of engine frames at NowSeconds under FrameEnd (null: none) as far as they go with no read to wait for, a
		// task waited for, behind its issue, but one behind reads the source holds.
		void EndFrames(double NowSeconds, const FRL5FrameEnd* FrameEnd = nullptr)
		{
			FFrameEndPump Pump;
			do
			{
				FRL5SharedRigsTestSeam::WaitForTheIssue(*Residency);
				if (Held == nullptr || Held->NumHeld() == 0)
				{
					Residency->WaitForTask();
				}
			}
			while (Pump.GoesOn(FRL5SharedRigsTestSeam::EndFrame(*Residency, NowSeconds, FrameEnd)));
		}

		FRL5RigResult GetRig() const
		{
			return Residency->GetRig();
		}

		int32 NumReady() const
		{
			return NumWithStatus(UnitsOf(Image->TryLock()), n2io::UnitStatus::Ready);
		}

		bool FetchTheInlineUnits(FAutomationTestBase& Test)
		{
			FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Locked = Image->TryLockToFetch();
			return Test.TestTrue(TEXT("the image's inline units arrive ahead of any report, as its asset hands it out"), UE::RL5Module::Tests::FetchTheInlineUnits(Locked, Held));
		}

		// The residency's task waited for by polling alone - a wait may run it on the game thread -; whether it ended.
		bool TaskEnds() const
		{
			FRL5Residency& Waited = *Residency;
			return WaitUntil([&Waited]() { return Waited.IsTaskComplete(); });
		}

		TSharedPtr<FDNA3Image> Image;
		// The image's.
		FHeldByteSource* Held = nullptr;
		TSharedPtr<FRL5Residency> Residency;
		double EvictionDelay = 0.0;
		double RetryDelay = 0.0;
		// Set ahead of Build.
		EDNA3ResidencyPolicy Policy = EDNA3ResidencyPolicy::OnDemand;
		EDNA3EvictionPolicy Eviction = EDNA3EvictionPolicy::Never;
		rl5::UnitRepresentation Representation = rl5::UnitRepresentation::Compiled;
	};
}

// The queue of a streamed image, its reads held by the test. The frame's end behind the first report issues
// the one fetch of every unit and launches the task behind it; while it is in flight a report that arrives issues no
// second request and no unit is read: the task not run, no rig, Pending. The reads' landing runs the task, with no
// frame's end; a report arriving behind it issues nothing, and what the task made is every node's: the rig, every
// unit landed and unloaded by the task its take launches, the inline units counted, and no later frame's end moves or
// fetches again. Units in flight under a fetch whose locked image ended are not fetched again: the queue waits for
// them to land, and makes the rig once they have, their answers the next locked image's. From its launch to its take
// the task holds the image: no other locked image, so no other fetch, is to be had meanwhile.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyOneFetchServesEveryClaim,
	"RigLogic5.RL5.Residency.OneFetchServesEveryClaimAndNoUnitIsReadWhileItIsInFlight",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyOneFetchServesEveryClaim::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	{
		FHeldResidency Fixture;
		if (!Fixture.Build(*this))
		{
			return false;
		}
		FRL5Residency& Residency = *Fixture.Residency;
		FHeldByteSource& Held = *Fixture.Held;
		TestTrue(TEXT("with nothing reported a frame's end issues nothing"), !FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && Held.NumFlushes == 0);
		// Counted ahead of the launch: from it to the take the task holds the image.
		const int32 NumUnits = UnitsOf(Fixture.Image->TryLock()).Num();
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		TestTrue(TEXT("the frame's end behind the first report issues the one fetch of every unit and launches the task behind it"),
			FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && Residency.HasTaskInFlight() && Held.NumFlushes == 1 && Held.NumHeld() > 0);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		bool bWaits = true;
		for (int32 Frame = 0; Frame < 3; ++Frame)
		{
			bWaits = bWaits && !FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && Residency.HasTaskInFlight() && !Residency.IsTaskComplete() && Held.NumFlushes == 1;
		}
		TestTrue(TEXT("a report arriving while the fetch is in flight issues no second request, and no unit is read: the task not run, no rig, Pending"),
			bWaits && !Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Pending);

		Held.Release([](int32) { return EStatus::Done; });
		const bool bRan = Fixture.TaskEnds();
		const int32 NumLanded = bRan ? NumWithStatus(UnitsOf(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency)), n2io::UnitStatus::Ready) : 0;
		TestTrue(TEXT("the reads' landing runs the task, no frame's end between, and its commit makes every unit resident"), bRan && Held.NumFlushes == 1);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		TestTrue(TEXT("a report arriving behind the task's end issues nothing and takes what the task made, waiting for nothing: the rig, Resident, no task in flight"),
			!Residency.HasTaskInFlight() && Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Resident && Held.NumFlushes == 1 && Held.NumHeld() == 0
			&& FRL5SharedRigsTestSeam::GetNumTaskWaitsOnTheGameThread(Residency) == 0u);
		TestTrue(TEXT("the frame's end behind the take launches the task that unloads alone"),
			FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && Residency.HasTaskInFlight() && Held.NumFlushes == 1 && Held.NumHeld() == 0);
		Residency.WaitForTask();
		const bool bUnloadTaken = FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && !Residency.HasTaskInFlight();
		const TSharedPtr<FRL5SharedRig> Rig = Residency.GetRig().Rig;
		TestTrue(TEXT("what the task made is taken: the rig, every unit validated, Resident, and the frame's end behind the take takes the unload"),
			Rig.IsValid() && static_cast<bool>(Residency.GetRig().Result) && Residency.GetRig().Fetch == ERL5ImageFetch::Resident && bUnloadTaken);
		const uint64 ResidentSize = ResidentSizeOf(Fixture.Image->TryLock());
		TestTrue(TEXT("every unit landed, and the task the take launched unloaded them: the inline units alone are resident, and counted"),
			NumLanded == NumUnits && HoldsTheInlineUnitsAlone(Fixture.Image->TryLock()) && Residency.GetResidentSize() > 0 && Residency.GetResidentSize() == ResidentSize);
		TestTrue(TEXT("the frame's end behind the take moves nothing and fetches nothing"), !FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && Held.NumFlushes == 1);
		TestTrue(TEXT("no later frame's end fetches or reads again: the LODs reported lapsed, the rig held"),
			!FRL5SharedRigsTestSeam::EndFrame(Residency, Now + 1000.0) && Held.NumFlushes == 1 && Fixture.GetRig().Rig == Rig);
	}
	{
		FHeldResidency Fixture;
		if (!Fixture.Build(*this))
		{
			return false;
		}
		FRL5Residency& Residency = *Fixture.Residency;
		const UE::Tasks::FTaskEvent OfAnother(UE_SOURCE_LOCATION);
		Fixture.Image->TryLockToFetch().ExpectFetch(OfAnother).Fetch(nullptr, OfAnother);
		const int32 NumFlushes = Fixture.Held->NumFlushes;
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		const bool bInFlight = !OfAnother.IsCompleted();
		const bool bFirstEndMovesNothing = !FRL5SharedRigsTestSeam::EndFrame(Residency, Now);
		const bool bSecondEndMovesNothing = !FRL5SharedRigsTestSeam::EndFrame(Residency, Now);
		TestTrue(TEXT("units in flight under a fetch whose locked image ended are not fetched again: nothing is issued, nothing read"),
			bInFlight && bFirstEndMovesNothing && bSecondEndMovesNothing && Fixture.Held->NumFlushes == NumFlushes
			&& !Residency.HasTaskInFlight() && !Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Pending);
		Fixture.Held->Release([](int32) { return EStatus::Done; });
		Fixture.EndFrames(Now);
		TestTrue(TEXT("once it has landed the rig is made, no read issued for a unit it brought"),
			OfAnother.IsCompleted() && Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Resident && Fixture.Held->NumHeld() == 0 && Fixture.Held->NumFlushes == NumFlushes + 1);
	}
	{
		FHeldResidency Fixture;
		if (!Fixture.Build(*this))
		{
			return false;
		}
		FRL5Residency& Residency = *Fixture.Residency;
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		Fixture.EndFrames(Now);
		const bool bLockedWhileHeld = Fixture.Image->IsLocked() && !Fixture.Image->TryLock().IsValid();
		Fixture.Held->Release([](int32) { return EStatus::Done; });
		const bool bLockedToTheTake = Fixture.TaskEnds() && Fixture.Image->IsLocked() && !Fixture.Image->TryLock().IsValid() && !Fixture.Image->HasFetchInFlight();
		Fixture.EndFrames(Now);
		TestTrue(TEXT("from its launch to its take the task behind the fetch holds the image, landed or not: no other locked image is to be had; behind the takes the rig is made"),
			bLockedWhileHeld && bLockedToTheTake && Residency.GetRig().Rig.IsValid() && Residency.GetRig().Fetch == ERL5ImageFetch::Resident && !Residency.HasTaskInFlight());
	}
	return true;
}

// A fetch whose reads fail leaves no rig and Failed, the image's verdict Ok, one warning logged. It is not
// issued again ahead of the retry delay; behind it, under the LOD reported, it is, once, and Failed stands while
// it is in flight; failing again it logs no second warning and waits the delay again; a later one that
// brings every unit makes the rig. With the retry delay at 0 a failed fetch is never issued again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAFailedFetchIsTriedAgain,
	"RigLogic5.RL5.Residency.AFetchThatFailsIsIssuedAgainBehindTheRetryDelay",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAFailedFetchIsTriedAgain::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 2);
	{
		FHeldResidency Fixture;
		if (!Fixture.Build(*this))
		{
			return false;
		}
		FRL5Residency& Residency = *Fixture.Residency;
		FHeldByteSource& Held = *Fixture.Held;
		const double Retry = Fixture.RetryDelay;
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		Fixture.EndFrames(Now);
		Held.Release([](int32) { return EStatus::Failed; });
		Fixture.EndFrames(Now);
		TestTrue(TEXT("a fetch whose reads fail: no rig, Failed, no task"),
			!Residency.GetRig().Rig.IsValid() && Residency.GetRig().Fetch == ERL5ImageFetch::Failed && !Residency.HasTaskInFlight() && Held.NumFlushes == 1);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		TestTrue(TEXT("ahead of the retry delay it is not issued again, the LOD reported again"), !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + Retry - 0.5) && Held.NumFlushes == 1 && Held.NumHeld() == 0);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		TestTrue(TEXT("behind it, under the LOD reported again, it is, once, and Failed stands while it is in flight"),
			FRL5SharedRigsTestSeam::EndFrame(Residency, Now + Retry) && !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + Retry) && Held.NumFlushes == 2 && Held.NumHeld() > 0 && !Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Failed);
		Held.Release([](int32) { return EStatus::Failed; });
		Fixture.EndFrames(Now + Retry);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		TestTrue(TEXT("failing again it waits the delay again"),
			!FRL5SharedRigsTestSeam::EndFrame(Residency, Now + 2.0 * Retry - 0.5) && Held.NumFlushes == 2 && !Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Failed);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		Fixture.EndFrames(Now + 2.0 * Retry);
		Held.Release([](int32) { return EStatus::Done; });
		Fixture.EndFrames(Now + 2.0 * Retry);
		TestTrue(TEXT("a later fetch that brings every unit makes the rig"), Held.NumFlushes == 3 && Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Resident);
	}
	{
		FHeldResidency Fixture;
		IConsoleVariable* Retry = IConsoleManager::Get().FindConsoleVariable(TEXT("a.RigLogic5.ResidencyRetryDelay"));
		if (!Fixture.Build(*this) || Retry == nullptr)
		{
			return false;
		}
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		Fixture.EndFrames(Now);
		Fixture.Held->Release([](int32) { return EStatus::Failed; });
		Fixture.EndFrames(Now);
		Retry->Set(0.0f, ECVF_SetByCode);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		const bool bNever = !FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, Now + 1000.0 * Fixture.RetryDelay) && Fixture.Held->NumFlushes == 1;
		Retry->Unset(ECVF_SetByCode);
		TestTrue(TEXT("with the retry delay at 0 it is never issued again"), bNever);
	}
	return true;
}

// A fetch whose source answers half of its reads Cancelled - the others landed - leaves no rig, Failed, one warning,
// and no task; the units that arrived stay. The fetch behind the retry delay issues the reads of the others alone, and
// the rig is made behind it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyACancelledFetchLeavesNoRig,
	"RigLogic5.RL5.Residency.ACancelledFetchLeavesNoRigAndALaterOneBringsTheRestAlone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyACancelledFetchLeavesNoRig::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	FHeldResidency Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *Fixture.Residency;
	FHeldByteSource& Held = *Fixture.Held;
	AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of its units was cancelled"), EAutomationExpectedErrorFlags::Contains, 1);
	const int32 NumUnits = UnitsOf(Fixture.Image->TryLock()).Num();
	Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
	Fixture.EndFrames(Now);
	const int32 NumReads = Held.NumHeld();
	if (!TestTrue(TEXT("the fetch of every unit issues more than one read"), NumReads > 1))
	{
		return false;
	}
	Held.Release([NumReads](int32 Read) { return Read < NumReads / 2 ? EStatus::Done : EStatus::Cancelled; });
	Fixture.EndFrames(Now);
	const int32 NumArrived = Fixture.NumReady();
	TestTrue(TEXT("a cancelled fetch: no rig, Failed, no task, the units that arrived resident and the others not"),
		!Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Failed && !Residency.HasTaskInFlight() && NumArrived > 0 && NumArrived < NumUnits);
	Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
	Fixture.EndFrames(Now + Fixture.RetryDelay);
	TestTrue(TEXT("the fetch behind the retry delay, the LOD reported again, issues the reads of the units that did not arrive, alone"), Held.NumFlushes == 2 && Held.NumHeld() == NumReads - NumReads / 2);
	Held.Release([](int32) { return EStatus::Done; });
	Fixture.EndFrames(Now + Fixture.RetryDelay);
	TestTrue(TEXT("and the rig is made behind it, its units unloaded behind the rig"), Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Resident && HoldsTheInlineUnitsAlone(Fixture.Image->TryLock()));
	return true;
}

// A rig no report holds stands for the eviction delay: not released ahead of it, kept by a LOD reported
// between two frames' ends, and released behind it - the rig evicted, the image holding its inline data
// alone as it has since the unload behind the rig. The next report is a first use: one fetch, of as many
// reads as the first, none of the inline data, and a rig again, its units unloaded behind it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyARigNoClaimHoldsIsReleased,
	"RigLogic5.RL5.Residency.ARigNoClaimHoldsIsReleasedBehindTheEvictionDelay",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyARigNoClaimHoldsIsReleased::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	{
		FHeldResidency Fixture;
		if (!Fixture.Build(*this))
		{
			return false;
		}
		FRL5Residency& Residency = *Fixture.Residency;
		FHeldByteSource& Held = *Fixture.Held;
		const double DelaySeconds = Fixture.EvictionDelay;
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		Fixture.EndFrames(Now);
		const int32 NumReads = Held.NumHeld();
		Held.Release([](int32) { return EStatus::Done; });
		Fixture.EndFrames(Now);
		const TWeakPtr<FRL5SharedRig> Rig = Fixture.GetRig().Rig;
		const uint64 InlineSize = Residency.GetResidentSize();
		if (!TestTrue(TEXT("the rig is made, its units unloaded behind it"), Rig.IsValid() && InlineSize > 0 && HoldsTheInlineUnitsAlone(Fixture.Image->TryLock())))
		{
			return false;
		}
		TestTrue(TEXT("with nothing reported, ahead of the eviction delay, the rig stands"), !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + DelaySeconds - 0.5) && Rig.IsValid() && Fixture.GetRig().Rig.IsValid());
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		TestTrue(TEXT("a LOD reported between two frames' ends keeps it for the delay behind the frame's end that follows"),
			!FRL5SharedRigsTestSeam::EndFrame(Residency, Now + DelaySeconds - 0.25) && !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + DelaySeconds + 0.5) && Rig.IsValid());
		const bool bReleased = FRL5SharedRigsTestSeam::EndFrame(Residency, Now + 2.0 * DelaySeconds);
		FRL5Residency::WaitForReleases();
		TestTrue(TEXT("behind the delay the rig is released, and ends on the release's worker"),
			bReleased && !Rig.IsValid() && !Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Pending && Held.NumFlushes == 1);
		const bool bInlineUnitsAlone = HoldsTheInlineUnitsAlone(Fixture.Image->TryLock());
		const uint64 ResidentSize = ResidentSizeOf(Fixture.Image->TryLock());
		TestTrue(TEXT("the inline units are resident still, alone and counted"),
			bInlineUnitsAlone && Residency.GetResidentSize() == InlineSize && InlineSize == ResidentSize);
		TestTrue(TEXT("with nothing reported nothing is fetched again"), !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + 1000.0 * DelaySeconds) && Held.NumFlushes == 1);

		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		Fixture.EndFrames(Now + 1000.0 * DelaySeconds);
		TestTrue(TEXT("the next report is a first use: one fetch, with no read of a unit of the inline data"), Held.NumFlushes == 2 && Held.NumHeld() > 0 && Held.NumHeld() == NumReads);
		Held.Release([](int32) { return EStatus::Done; });
		Fixture.EndFrames(Now + 1000.0 * DelaySeconds);
		TestTrue(TEXT("and a rig again, its units unloaded behind it as the first time"),
			Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Resident && HoldsTheInlineUnitsAlone(Fixture.Image->TryLock()) && Residency.GetResidentSize() == InlineSize);
	}
	return true;
}

// An eviction forgets neither a miss nor a refusal. A fetch that failed, its node gone: behind the
// eviction delay a task that unloads alone unloads the units it brought on its worker, the locked image inside it
// until the frame's end behind it takes it, and a LOD reported again ahead of the retry delay issues
// nothing, and behind it, reported again, the fetch is issued and the rig made. A rig the library refuses
// over a streamed image is compiled once, its error logged once: behind the unload that follows the
// refusal a LOD reported again issues no fetch and has the same refusal.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAMissAndARefusalOutlastTheEviction,
	"RigLogic5.RL5.Residency.AMissAndARefusedRigOutlastTheEviction",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAMissAndARefusalOutlastTheEviction::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	{
		FHeldResidency Fixture;
		if (!Fixture.Build(*this) || !TestTrue(TEXT("the retry delay is longer than the eviction delay by more than a second"), Fixture.RetryDelay > Fixture.EvictionDelay + 1.0))
		{
			return false;
		}
		FRL5Residency& Residency = *Fixture.Residency;
		FHeldByteSource& Held = *Fixture.Held;
		const double DelaySeconds = Fixture.EvictionDelay;
		const double Retry = Fixture.RetryDelay;
		AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 1);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		Fixture.EndFrames(Now);
		const int32 NumReads = Held.NumHeld();
		Held.Release([NumReads](int32 Read) { return Read + 1 == NumReads ? EStatus::Failed : EStatus::Done; });
		Fixture.EndFrames(Now);
		{
			const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Fixture.Image->TryLock();
			TestTrue(TEXT("a fetch whose last read failed: the units the reads ahead of it brought are resident past the inline data"), NumReads > 1 && Locked.IsValid() && !HoldsTheInlineUnitsAlone(Locked));
		}
		const uint32 NumUnloadsOnTheGameThread = FDNA3ImageTestSeam::GetNumUnloadsOnTheGameThread(*Fixture.Image);
		const bool bLaunched = FRL5SharedRigsTestSeam::EndFrame(Residency, Now + DelaySeconds + 0.25) && Residency.HasTaskInFlight() && !Fixture.Image->TryLock().IsValid();
		TestTrue(TEXT("no LOD reported since: past the eviction delay the frame's end launches a task that unloads alone, the locked image inside it"), bLaunched);
		const bool bTaken = bLaunched && WaitUntil([&Residency]() { return Residency.IsTaskComplete(); }) && FRL5SharedRigsTestSeam::EndFrame(Residency, Now + DelaySeconds + 0.25) && !Residency.HasTaskInFlight();
		{
			const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Behind = Fixture.Image->TryLock();
			TestTrue(TEXT("the frame's end behind the task takes it: those units unloaded, the resident bytes recounted"),
				bTaken && HoldsTheInlineUnitsAlone(Behind) && Residency.GetResidentSize() == ResidentSizeOf(Behind));
		}
		TestNoneOnTheGameThread(*this, TEXT("the expiry's unload is made on the task's worker, none on the game thread"), FDNA3ImageTestSeam::GetNumUnloadsOnTheGameThread(*Fixture.Image), NumUnloadsOnTheGameThread);
		TestTrue(TEXT("and fetches nothing"), !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + DelaySeconds + 0.25) && Held.NumFlushes == 1);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		const bool bWaits = !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + DelaySeconds + 0.5);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		TestTrue(TEXT("a LOD reported again ahead of the retry delay issues nothing: Failed stands"),
			bWaits && !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + Retry - 0.5) && Held.NumFlushes == 1 && !Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Failed);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		TestTrue(TEXT("behind the retry delay the fetch is issued for the LOD reported again"), FRL5SharedRigsTestSeam::EndFrame(Residency, Now + Retry) && Held.NumFlushes == 2 && Held.NumHeld() > 0);
		Held.Release([](int32) { return EStatus::Done; });
		Fixture.EndFrames(Now + Retry);
		TestTrue(TEXT("and the rig is made behind it"), Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Resident);
	}
	{
		auto Fragment = pma::makeScoped<dna3::Fragment>(n2io::DatabaseId{0u}, n2io::AssetId{1u}, n2io::FragmentId{0u}, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		verify(dna3algo::setLODRanges(Fragment.get(), 1u).status == dna3algo::Status::Ok);
		AuthorMoreControlsThanSlots(*Fragment);
		FHeldResidency Fixture;
		// Asked in Source: the refusal stands at its first take.
		Fixture.Representation = rl5::UnitRepresentation::Source;
		if (!Fixture.Build(*this, ToImage(*this, std::move(Fragment))))
		{
			return false;
		}
		FRL5Residency& Residency = *Fixture.Residency;
		FHeldByteSource& Held = *Fixture.Held;
		AddExpectedError(TEXT("the rig was refused"), EAutomationExpectedErrorFlags::Contains, 1);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		Fixture.EndFrames(Now);
		Held.Release([](int32) { return EStatus::Done; });
		Fixture.EndFrames(Now);
		const rl5::Result Refusal = Residency.GetRig().Result;
		TestTrue(TEXT("a rig the library refuses: no rig, its refusal, every unit validated"),
			!Residency.GetRig().Rig.IsValid() && !Refusal && Residency.GetRig().Fetch == ERL5ImageFetch::Resident && Held.NumFlushes == 1);
		TestTrue(TEXT("its node gone: the task the refusal's take launched unloaded the units past the inline data, and the eviction delay moves nothing"),
			!FRL5SharedRigsTestSeam::EndFrame(Residency, Now + Fixture.EvictionDelay) && HoldsTheInlineUnitsAlone(Fixture.Image->TryLock()));
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		TestTrue(TEXT("a LOD reported again issues no fetch and has the same refusal"),
			!FRL5SharedRigsTestSeam::EndFrame(Residency, Now + 1000.0 * Fixture.EvictionDelay) && Held.NumFlushes == 1 && !Residency.GetRig().Rig.IsValid() && Residency.GetRig().Result == Refusal && Residency.GetRig().Fetch == ERL5ImageFetch::Resident);
	}
	return true;
}

// A residency that ends with its task's fetch in flight returns at once: it cancels no read and waits for nothing - the
// reads, held, are landed by another thread only behind its return -, the task's locked image standing; the reads'
// landing runs the task and nothing ends there: the game thread ends the locked image at its next pump, the image
// unlocked, and where the task holds the image's last reference the image ends there, every read answered. No leg runs
// with no task worker: that is a process-wide mode a test cannot enter, and the scheduler's raw stop and start asserts
// on a launch another thread makes while it starts (WaitingQueue.cpp CheckStandbyState).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyEndsWhatIsInFlight,
	"RigLogic5.RL5.Residency.AResidencyThatEndsWithItsFetchInFlightWaitsForNothingAndItsTaskEndsOnTheGameThread",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyEndsWhatIsInFlight::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	for (const bool bImageHeldByTheTaskAlone : {false, true})
	{
		FTaskGraphInterface& TaskGraph = FTaskGraphInterface::Get();
		FHeldResidency Fixture;
		if (!Fixture.Build(*this))
		{
			return false;
		}
		FHeldByteSource* Held = Fixture.Held;
		const TSharedRef<FHeldByteSource::FEnd> End = Held->End;
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		const bool bFetching = FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, Now) && Fixture.Residency->HasTaskInFlight() && Held->NumHeld() > 0;
		if (bImageHeldByTheTaskAlone)
		{
			Fixture.Held = nullptr;
			Fixture.Image.Reset();
		}
		// Another thread lands the reads once the residency's end has returned, or, where that end waits for them, behind a
		// bound: its answer says which. The test's game thread touches the source no more until that thread has returned.
		UE::Tasks::FTaskEvent Returned(UE_SOURCE_LOCATION);
		const TFuture<bool> Lander = Async(EAsyncExecution::Thread, [Held, Returned]()
		{
			const bool bBehindTheReturn = Returned.Wait(FTimespan::FromSeconds(5.0));
			Held->Release([](int32) { return EStatus::Cancelled; });
			return bBehindTheReturn;
		});
		Fixture.Residency.Reset();
		const bool bLockedAtTheReturn = !bImageHeldByTheTaskAlone && Fixture.Image->IsLocked();
		Returned.Trigger();
		const bool bReturnedFirst = Lander.Get();
		// The game thread has not been pumped: whenever the task runs, nothing it hands back has ended.
		const bool bNothingEndedBehindTheLanding = End->Num == 0 && (bImageHeldByTheTaskAlone || Fixture.Image->IsLocked());
		const bool bEnded = WaitUntil([&]()
		{
			TaskGraph.ProcessThreadUntilIdle(ENamedThreads::GameThread);
			return bImageHeldByTheTaskAlone ? End->Num == 1 : !Fixture.Image->IsLocked();
		});
		FRL5Residency::WaitForReleases();
		if (bImageHeldByTheTaskAlone)
		{
			TestTrue(TEXT("a residency that ends with its fetch in flight, its task holding the image alone, waits for nothing; nothing ends behind the landing, and the image ends on the game thread at its next pump, every read answered"),
				bFetching && bReturnedFirst && bNothingEndedBehindTheLanding && bEnded && End->Num == 1 && End->bOnTheGameThread && End->NumUnanswered == 0);
		}
		else
		{
			TestTrue(TEXT("a residency that ends with its fetch in flight cancels no read and waits for nothing, the task's locked image standing; behind the landing the game thread ends it at its next pump, the image unlocked"),
				bFetching && bReturnedFirst && bLockedAtTheReturn && bNothingEndedBehindTheLanding && bEnded && Held->NumHeld() == 0 && Fixture.Image->TryLock().IsValid() && End->Num == 0);
		}
	}
	return true;
}

// A composed character streamed. The residency of a composed character's image brings the units of the
// rig's set of both DNA3 assets by ONE fetch - their part units, outside it, stay unfetched - and holds no
// rig, at any LOD of the character, until the last read of it is answered: Pending while a read is held -
// also once every unit of the set of the composing asset is resident and only units of the member's are
// missing. Behind the last read its task creates the rig under the composition,
// with the composing asset's LODs, and the rig evaluates at each, bit for bit, as the library's own rig
// under the composition over the whole image; the task the take launches unloads those units, and the
// frame's end behind its take moves nothing. With nothing reported, behind the eviction delay, the rig is let
// go; the next report, paired by the composition's table, an inline unit, brings the units by one fetch again and the rig
// evaluates as the first. A fetch
// whose last read fails - a unit of the member's - leaves no rig and
// Failed, the composing asset's units of the set resident.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAComposedCharactersRigStandsBehindEveryUnit,
	"RigLogic5.RL5.Residency.AComposedCharactersRigStandsBehindTheArrivalOfEveryUnitOfTheSetOfBothAssets",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAComposedCharactersRigStandsBehindEveryUnit::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	ERL5ImageFetch Fetch = ERL5ImageFetch::Resident;
	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
	if (!Whole.Image.IsValid())
	{
		return false;
	}
	// Whether every unit of the rig's set of the composing asset is resident and one of the member's is not.
	const auto AreOnlyTheMembersMissing = [](const FDNA3LockedImage& LockedImage)
	{
		bool bAMembersIsMissing = false;
		bool bTheComposingAssetIsWhole = true;
		for (const FUnitState& Unit : UnitsOf(LockedImage))
		{
			if (!IsOfTheRigsSet(Unit))
			{
				continue;
			}
			const bool bOfTheMember = static_cast<uint32>(Unit.AssetId) == 2u;
			bAMembersIsMissing |= bOfTheMember && Unit.Status != n2io::UnitStatus::Ready;
			bTheComposingAssetIsWhole &= bOfTheMember || Unit.Status == n2io::UnitStatus::Ready;
		}
		return bAMembersIsMissing && bTheComposingAssetIsWhole;
	};
	{
		FHeldResidency Fixture;
		if (!Fixture.Build(*this, Whole.Image, Whole.Composition))
		{
			return false;
		}
		FRL5Residency& Residency = *Fixture.Residency;
		FHeldByteSource& Held = *Fixture.Held;
		bool bPartsOutsideTheSet = false;
		for (const FUnitState& Unit : UnitsOf(Fixture.Image->TryLock()))
		{
			bPartsOutsideTheSet |= Unit.Type == dna3::units::partMembers && !IsOfTheRigsSet(Unit);
		}
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		Fixture.EndFrames(Now);
		const int32 NumReads = Held.NumHeld();
		if (!TestTrue(TEXT("the one fetch asks for the units of the set of both assets in several reads; the image holds part units outside the set"), NumReads > 1 && Held.NumFlushes == 1 && bPartsOutsideTheSet))
		{
			return false;
		}
		bool bNoRigAheadOfTheLastRead = true;
		bool bNoLockedImageWhileAReadIsHeld = true;
		for (int32 Read = 0; Read + 1 < NumReads; ++Read)
		{
			Held.Release([](int32) { return EStatus::Done; }, 1);
			Fixture.EndFrames(Now);
			bNoRigAheadOfTheLastRead &= !Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Pending && Held.NumFlushes == 1 && Held.NumHeld() == NumReads - Read - 1;
			bNoLockedImageWhileAReadIsHeld &= !Fixture.Image->TryLock().IsValid();
		}
		TestTrue(TEXT("while a read of the fetch is held no rig stands, the fetch Pending and none issued beside it"), bNoRigAheadOfTheLastRead);
		TestTrue(TEXT("no locked image is to be had of the image while a read of the fetch is held"), bNoLockedImageWhileAReadIsHeld);
		Held.Release([](int32) { return EStatus::Done; });
		const bool bRan = Fixture.TaskEnds();
		const bool bTheSetLanded = bRan && HoldsTheRigsUnitsAlone(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency));
		const uint64 WholeSize = bRan ? ResidentSizeOf(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency)) : 0u;
		const bool bUnloadLaunched = FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && Residency.HasTaskInFlight();
		TArray<TArray<float>> Evaluated;
		{
			Fetch = Fixture.GetRig().Fetch;
			const TSharedPtr<FRL5SharedRig> Rig = Fixture.GetRig().Rig;
			if (!TestTrue(TEXT("behind the last read every unit of the set of both assets is resident and no other past the inline data, and the rig is made from them"), bTheSetLanded && Rig.IsValid() && Fetch == ERL5ImageFetch::Resident))
			{
				return false;
			}
			TestEqual(TEXT("under the composition: it has the composing asset's LODs"), static_cast<uint32>(Rig->GetRigLogic().GetLibraryRig().lods().length()), FComposedRig::NumLODs);
			Evaluated = EvaluatedAtEachLOD(Rig->GetRigLogic());
			const pma::ScopedPtr<rl5::RigLogic> LibraryRig = CreateLibraryRig(Whole.Image->TryLock(), Whole.Composition, Rig->GetRigLogic());
			TestTrue(TEXT("it evaluates at each LOD, bit for bit, as the library's own rig under the composition over the whole image"),
				LibraryRig && AreTheSameAtEachLOD(Evaluated, EvaluatedAtEachLOD(*LibraryRig, Rig->GetRigLogic().GetLibraryRig().controls(rl5::ControlType::Raw))));
		}
		Residency.WaitForTask();
		const bool bUnloadTaken = bUnloadLaunched && FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && !Residency.HasTaskInFlight();
		bool bUnloaded = false;
		{
			const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Behind = Fixture.Image->TryLock();
			bUnloaded = HoldsTheInlineUnitsAlone(Behind) && Residency.GetResidentSize() < WholeSize && Residency.GetResidentSize() == ResidentSizeOf(Behind);
		}
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		const bool bStill = !FRL5SharedRigsTestSeam::EndFrame(Residency, Now);
		{
			Fetch = Fixture.GetRig().Fetch;
			const TSharedPtr<FRL5SharedRig> Rig = Fixture.GetRig().Rig;
			TestTrue(TEXT("the take launched the task that unloads alone, and the frame's end behind it finds every unit of the set of both assets unloaded, the resident bytes fewer and recounted, the one behind that moves nothing, and the rig evaluates at each LOD as at the take"),
				bUnloadTaken && bUnloaded && bStill && Rig.IsValid() && Fetch == ERL5ImageFetch::Resident && AreTheSameAtEachLOD(EvaluatedAtEachLOD(Rig->GetRigLogic()), Evaluated));
		}

		const double Released = Now + 2.0 * Fixture.EvictionDelay;
		TestTrue(TEXT("with nothing reported, behind the eviction delay, the rig is evicted"), FRL5SharedRigsTestSeam::EndFrame(Residency, Released) && !Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Pending);
		TestTrue(TEXT("the image holds its inline data alone still"), HoldsTheInlineUnitsAlone(Fixture.Image->TryLock()) && Residency.GetResidentSize() < WholeSize);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		Fixture.EndFrames(Released);
		TestTrue(TEXT("the next report brings them by one fetch"), Held.NumFlushes == 2 && Held.NumHeld() > 0);
		Held.Release([](int32) { return EStatus::Done; });
		Fixture.EndFrames(Released);
		Fetch = Fixture.GetRig().Fetch;
		const TSharedPtr<FRL5SharedRig> Again = Fixture.GetRig().Rig;
		TestTrue(TEXT("and the rig stands again, its units unloaded behind it, evaluating at each LOD, bit for bit, as the first, by that one fetch"),
			Again.IsValid() && Fetch == ERL5ImageFetch::Resident && HoldsTheInlineUnitsAlone(Fixture.Image->TryLock()) && AreTheSameAtEachLOD(EvaluatedAtEachLOD(Again->GetRigLogic()), Evaluated) && Held.NumFlushes == 2);
	}
	{
		FHeldResidency Fixture;
		if (!Fixture.Build(*this, Whole.Image, Whole.Composition))
		{
			return false;
		}
		AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 1);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		Fixture.EndFrames(Now);
		const int32 NumReads = Fixture.Held->NumHeld();
		Fixture.Held->Release([NumReads](int32 Read) { return Read + 1 == NumReads ? EStatus::Failed : EStatus::Done; });
		Fixture.EndFrames(Now);
		TestTrue(TEXT("a fetch whose last read fails, a unit of the member's, leaves no rig and Failed, the composing asset's units of the set resident"),
			NumReads > 1 && !Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Failed && AreOnlyTheMembersMissing(Fixture.Image->TryLock()));
	}
	return true;
}

// The units leave behind the rig. Every unit landed, the frame's end that takes what the task made has the rig and
// launches the task that unloads every unit past the image's inline data, holding the locked image; the frame's end behind
// it finds them unloaded, recounted, and the rig stands: Resident, evaluating at each LOD bit for bit as the
// library's own rig over the whole image, and the frame's end behind that moves nothing. Nothing is fetched on the
// evicted residency: not for its LOD reported again, not for a second node's report, which has the rig at once, and
// not for one reported in a frame. A rig the library refuses has its units unloaded behind its take as well. Behind a miss whose LOD lapsed the task
// that unloads alone is launched with no fetch of the image in flight: the frame's end behind that fetch launches it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheUnitsAreUnloadedBehindTheRig,
	"RigLogic5.RL5.Residency.TheUnitsAreUnloadedBehindTheRigWhichStandsAndEvaluatesAsBefore",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheUnitsAreUnloadedBehindTheRig::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	ERL5ImageFetch Fetch = ERL5ImageFetch::Pending;
	{
		const TSharedPtr<FDNA3Image> WholeImage = AuthorRig(*this, 1u).Image;
		FHeldResidency Fixture;
		if (!Fixture.Build(*this, WholeImage))
		{
			return false;
		}
		FRL5Residency& Residency = *Fixture.Residency;
		FHeldByteSource& Held = *Fixture.Held;
		const int32 NumUnits = UnitsOf(Fixture.Image->TryLock()).Num();
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		const bool bIssued = FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && Held.NumFlushes == 1 && Residency.HasTaskInFlight();
		Held.Release([](int32) { return EStatus::Done; });
		const bool bLaunched = Fixture.TaskEnds();
		const bool bLanded = bLaunched && NumWithStatus(UnitsOf(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency)), n2io::UnitStatus::Ready) == NumUnits;
		const uint64 Whole = bLaunched ? ResidentSizeOf(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency)) : 0u;
		const bool bTaken = FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && Residency.HasTaskInFlight() && !Fixture.Image->TryLock().IsValid();
		Fetch = Fixture.GetRig().Fetch;
		const TSharedPtr<FRL5SharedRig> Rig = Fixture.GetRig().Rig;
		if (!TestTrue(TEXT("every unit landed and the task behind the fetch ended with no frame's end, and the frame's end that takes what it made has the rig, Resident, and launches the task that unloads alone, the locked image inside it"),
			bIssued && bLanded && bLaunched && bTaken && Rig.IsValid() && Fetch == ERL5ImageFetch::Resident))
		{
			return false;
		}
		Residency.WaitForTask();
		const bool bUnloadTaken = FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && !Residency.HasTaskInFlight();
		const bool bInlineUnitsAlone = HoldsTheInlineUnitsAlone(Fixture.Image->TryLock());
		const uint64 ResidentSize = ResidentSizeOf(Fixture.Image->TryLock());
		TestTrue(TEXT("the frame's end behind it takes the unload: every unit past the inline data unloaded, recounted, and nothing else"),
			bUnloadTaken && bInlineUnitsAlone && Residency.GetResidentSize() < Whole && Residency.GetResidentSize() == ResidentSize && Held.NumFlushes == 1);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		TestTrue(TEXT("the frame's end behind the unload's take moves nothing: the rig stands, the one that was made, Resident still"),
			!FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && Fixture.GetRig().Rig == Rig && Fixture.GetRig().Fetch == ERL5ImageFetch::Resident);
		const pma::ScopedPtr<rl5::RigLogic> LibraryRig = CreateLibraryRig(WholeImage->TryLock(), n2io::PersistentId(), Rig->GetRigLogic());
		TestTrue(TEXT("and evaluates at each LOD, bit for bit, as the library's own rig over the whole image"),
			LibraryRig && AreTheSameAtEachLOD(EvaluatedAtEachLOD(Rig->GetRigLogic()), EvaluatedAtEachLOD(*LibraryRig, Rig->GetRigLogic().GetLibraryRig().controls(rl5::ControlType::Raw))));
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		TestTrue(TEXT("a LOD reported again on the evicted residency fetches nothing, and nothing moves"),
			!FRL5SharedRigsTestSeam::EndFrame(Residency, Now + 0.5) && Held.NumFlushes == 1 && Fixture.GetRig().Rig == Rig && Fixture.GetRig().Fetch == ERL5ImageFetch::Resident);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		const bool bAtOnce = Fixture.GetRig().Rig == Rig && Fixture.GetRig().Fetch == ERL5ImageFetch::Resident;
		TestTrue(TEXT("a second node's report has the rig at once, Resident, and its frame's end fetches nothing"),
			bAtOnce && !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + 1.0) && Held.NumFlushes == 1 && HoldsTheInlineUnitsAlone(Fixture.Image->TryLock()));
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		TestTrue(TEXT("nor does one made and let go in a frame, where a rig stands"), !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + 1.5) && Held.NumFlushes == 1 && Fixture.GetRig().Rig == Rig);
	}
	{
		auto Fragment = pma::makeScoped<dna3::Fragment>(n2io::DatabaseId{0u}, n2io::AssetId{1u}, n2io::FragmentId{0u}, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		verify(dna3algo::setLODRanges(Fragment.get(), 1u).status == dna3algo::Status::Ok);
		AuthorMoreControlsThanSlots(*Fragment);
		FHeldResidency Fixture;
		// Asked in Source: the refusal stands at its first take.
		Fixture.Representation = rl5::UnitRepresentation::Source;
		if (!Fixture.Build(*this, ToImage(*this, std::move(Fragment))))
		{
			return false;
		}
		FRL5Residency& Residency = *Fixture.Residency;
		AddExpectedError(TEXT("the rig was refused"), EAutomationExpectedErrorFlags::Contains, 1);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		const int32 NumUnits = UnitsOf(Fixture.Image->TryLock()).Num();
		FRL5SharedRigsTestSeam::EndFrame(Residency, Now);
		Fixture.Held->Release([](int32) { return EStatus::Done; });
		const bool bLanded = Fixture.TaskEnds() && NumWithStatus(UnitsOf(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency)), n2io::UnitStatus::Ready) == NumUnits;
		const bool bRefusalTaken = FRL5SharedRigsTestSeam::EndFrame(Residency, Now);
		const rl5::Result Refusal = bRefusalTaken ? Residency.GetRig().Result : rl5::Result();
		const bool bRefused = bRefusalTaken && !Residency.GetRig().Rig.IsValid() && !Refusal && Residency.GetRig().Fetch == ERL5ImageFetch::Resident && Residency.HasTaskInFlight();
		Residency.WaitForTask();
		const bool bUnloadTaken = FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && !Residency.HasTaskInFlight();
		TestTrue(TEXT("a rig the library refuses, every unit landed: the take of the refusal launches the task that unloads them, and the frame's end behind it finds the inline units alone"),
			bLanded && bRefused && bUnloadTaken && HoldsTheInlineUnitsAlone(Fixture.Image->TryLock()));
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		TestTrue(TEXT("the frame's end behind the unload's take moves nothing, the refusal kept and Resident, and nothing is fetched for the LOD reported again"),
			!FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && !Residency.GetRig().Rig.IsValid() && Residency.GetRig().Result == Refusal
			&& Residency.GetRig().Fetch == ERL5ImageFetch::Resident && Fixture.Held->NumFlushes == 1);
	}
	{
		FHeldResidency Fixture;
		if (!Fixture.Build(*this))
		{
			return false;
		}
		FRL5Residency& Residency = *Fixture.Residency;
		FHeldByteSource& Held = *Fixture.Held;
		AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 1);
		const int32 NumUnits = UnitsOf(Fixture.Image->TryLock()).Num();
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		Fixture.EndFrames(Now);
		const int32 NumReads = Held.NumHeld();
		Held.Release([NumReads](int32 Read) { return Read + 1 == NumReads ? EStatus::Failed : EStatus::Done; });
		Fixture.EndFrames(Now);
		const UE::Tasks::FTaskEvent OfAnother(UE_SOURCE_LOCATION);
		Fixture.Image->TryLockToFetch().ExpectFetch(OfAnother).Fetch(nullptr, OfAnother);
		const double Expired = Now + Fixture.EvictionDelay + 0.25;
		const bool bInFlight = !OfAnother.IsCompleted();
		const bool bFirstEndMovesNothing = !FRL5SharedRigsTestSeam::EndFrame(Residency, Expired);
		const bool bSecondEndMovesNothing = !FRL5SharedRigsTestSeam::EndFrame(Residency, Expired);
		TestTrue(TEXT("behind a miss whose LOD lapsed, with a fetch whose locked image ended in flight on the image, the frames' ends launch no unload"),
			NumReads > 1 && bInFlight && bFirstEndMovesNothing && bSecondEndMovesNothing && !Residency.HasTaskInFlight());
		Held.Release([](int32) { return EStatus::Done; });
		const bool bWholeAgain = OfAnother.IsCompleted() && NumWithStatus(UnitsOf(Fixture.Image->TryLockToFetch()), n2io::UnitStatus::Ready) == NumUnits;
		const bool bLaunched = bWholeAgain && FRL5SharedRigsTestSeam::EndFrame(Residency, Expired) && Residency.HasTaskInFlight();
		TestTrue(TEXT("every read released, the fetch of the ended locked image completes and the next fetch lock finds every unit resident"), bWholeAgain);
		TestTrue(TEXT("and the next frame's end launches a task"), bLaunched);
		const bool bUnloaded = bLaunched && WaitUntil([&Residency]() { return Residency.IsTaskComplete(); }) && FRL5SharedRigsTestSeam::EndFrame(Residency, Expired) && HoldsTheInlineUnitsAlone(Fixture.Image->TryLock());
		TestTrue(TEXT("once it has settled, every unit resident again, the next frame's end launches the task that unloads alone, and its take finds the units past the inline data unloaded"), bUnloaded);
	}
	return true;
}

// A LOD reported is in use for the eviction delay behind the frame's end that stamps it, the delay itself included, and
// lapses past it. Reported once and never again, it keeps the rig at the delay; past it the rig, held by nothing, taken by
// no Bind and asked for by no component, is evicted at that frame's end. What it asks for ends with it: behind a fetch
// that failed, the retry that is due is issued at the delay behind the LOD's last report, with no report in that
// frame, and not past it. A lapsed LOD issues no retry however late; reported again it issues the fetch, no rig standing.
// Lapsed again behind the second miss nothing is issued; reported again it is a first arrival - one fetch, with no read of
// the inline data, the task and a rig, its units unloaded behind it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAClaimExpires,
	"RigLogic5.RL5.Residency.ALODNotReportedForTheEvictionDelayLapsesAndItsRigIsEvicted",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAClaimExpires::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	const double Late = Now + 1000.0;
	{
		FHeldResidency Fixture;
		if (!Fixture.Build(*this))
		{
			return false;
		}
		FRL5Residency& Residency = *Fixture.Residency;
		const double DelaySeconds = Fixture.EvictionDelay;
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		Fixture.EndFrames(Now);
		Fixture.Held->Release([](int32) { return EStatus::Done; });
		Fixture.EndFrames(Now);
		const TWeakPtr<FRL5SharedRig> Rig = Fixture.GetRig().Rig;
		if (!TestTrue(TEXT("the rig of the LOD reported is made and its units unloaded behind it"), Rig.IsValid() && HoldsTheInlineUnitsAlone(Fixture.Image->TryLock())))
		{
			return false;
		}
		const bool bAtTheDelay = !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + DelaySeconds) && Rig.IsValid();
		const bool bResident = Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Resident;
		TestTrue(TEXT("reported once and never again, at the delay behind its frame's end the LOD is in use: the rig stands, held by nothing, Resident, nothing fetched"),
			bAtTheDelay && bResident && !Residency.IsRigHeld() && Fixture.Held->NumFlushes == 1);
		const bool bRigEvicted = FRL5SharedRigsTestSeam::EndFrame(Residency, Now + DelaySeconds + 0.25);
		FRL5Residency::WaitForReleases();
		TestTrue(TEXT("past the delay the LOD lapses: the rig, held by nothing, taken by no Bind and asked for by no component, is evicted at that frame's end"),
			bRigEvicted && !Rig.IsValid() && !FRL5SharedRigsTestSeam::EndFrame(Residency, Late) && Fixture.Held->NumFlushes == 1);
	}

	AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 3);
	// Whether the retry of a fetch that failed, due by the retry delay, is issued at the frame's end Idle
	// seconds behind the one the LOD was last reported in, with no report in it.
	const auto IsRetryIssued = [this, Now](double Idle)
	{
		FHeldResidency Fixture;
		if (!Fixture.Build(*this) || !TestTrue(TEXT("the retry delay is 5 seconds and the eviction delay 2"), Fixture.RetryDelay == 5.0 && Fixture.EvictionDelay == 2.0))
		{
			return false;
		}
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		Fixture.EndFrames(Now);
		Fixture.Held->Release([](int32) { return EStatus::Failed; });
		Fixture.EndFrames(Now);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		const bool bAhead = !FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, Now + 4.0) && Fixture.Held->NumFlushes == 1;
		FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, Now + 4.0 + Idle);
		const bool bIssued = Fixture.Held->NumFlushes == 2;
		Fixture.Held->Release([](int32) { return EStatus::Done; });
		Fixture.EndFrames(Now + 4.0 + Idle);
		return bAhead && bIssued;
	};
	TestTrue(TEXT("at the delay behind its last report the LOD is in use: the retry that is due is issued, with no report in that frame"), IsRetryIssued(2.0));
	TestFalse(TEXT("past the delay it has lapsed: the retry that is due is not issued"), IsRetryIssued(2.25));

	FHeldResidency Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *Fixture.Residency;
	FHeldByteSource& Held = *Fixture.Held;
	const double Retry = Fixture.RetryDelay;
	Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
	Fixture.EndFrames(Now);
	const int32 NumReads = Held.NumHeld();
	Held.Release([](int32) { return EStatus::Failed; });
	Fixture.EndFrames(Now);
	Fixture.EndFrames(Late);
	TestTrue(TEXT("a lapsed LOD issues no retry, however late"), !FRL5SharedRigsTestSeam::EndFrame(Residency, Late) && Held.NumFlushes == 1 && !Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Failed);
	Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
	TestTrue(TEXT("reported again it issues the fetch, no rig standing"), FRL5SharedRigsTestSeam::EndFrame(Residency, Late) && Held.NumFlushes == 2);
	Held.Release([](int32) { return EStatus::Failed; });
	Fixture.EndFrames(Late);
	const double Later = Late + Retry + Fixture.EvictionDelay;
	Fixture.EndFrames(Later);
	TestTrue(TEXT("lapsed again behind the second miss, nothing is issued"), !FRL5SharedRigsTestSeam::EndFrame(Residency, Later) && Held.NumFlushes == 2);
	Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
	TestTrue(TEXT("reported again it is a first arrival: the frame's end issues one fetch, with no read of a unit of the inline data"),
		FRL5SharedRigsTestSeam::EndFrame(Residency, Later) && Held.NumFlushes == 3 && Held.NumHeld() > 0 && Held.NumHeld() <= NumReads);
	Held.Release([](int32) { return EStatus::Done; });
	Fixture.EndFrames(Later);
	TestTrue(TEXT("and behind it the rig stands, its units unloaded"), Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Resident && HoldsTheInlineUnitsAlone(Fixture.Image->TryLock()));
	return true;
}

// The rig is evicted only where nothing else holds it. With nothing reported for the delay and the rig held
// - as a node, a copy of a node or a caller holds it - the residency keeps it, Resident, at every frame's
// end however late; at the first one behind the holder's let-go it evicts the rig.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyARigIsReleasedOnlyWhereNothingElseHoldsIt,
	"RigLogic5.RL5.Residency.ARigIsReleasedOnlyWhereNothingElseHoldsIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyARigIsReleasedOnlyWhereNothingElseHoldsIt::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	const double Late = Now + 1000.0;
	FHeldResidency Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *Fixture.Residency;
	TestFalse(TEXT("no rig is held by nothing"), Residency.IsRigHeld());
	Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
	Fixture.EndFrames(Now);
	Fixture.Held->Release([](int32) { return EStatus::Done; });
	Fixture.EndFrames(Now);
	TestFalse(TEXT("the rig as the task left it is the residency's alone"), Residency.IsRigHeld());
	TSharedPtr<FRL5SharedRig> Holder = Fixture.GetRig().Rig;
	const TWeakPtr<FRL5SharedRig> Rig = Holder;
	if (!TestTrue(TEXT("the rig is made, and held once it is handed out"), Holder.IsValid() && Residency.IsRigHeld()))
	{
		return false;
	}
	TestTrue(TEXT("with nothing reported for the delay and the rig held, the residency keeps it, Resident, at every frame's end"),
		!FRL5SharedRigsTestSeam::EndFrame(Residency, Late) && !FRL5SharedRigsTestSeam::EndFrame(Residency, Late + 1.0) && Fixture.GetRig().Rig == Holder && Fixture.GetRig().Fetch == ERL5ImageFetch::Resident);
	Holder.Reset();
	TestTrue(TEXT("held by nothing else, the residency's reference is the last"), !Residency.IsRigHeld() && Rig.IsValid());
	const bool bRigEvicted = FRL5SharedRigsTestSeam::EndFrame(Residency, Late + 2.0);
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("and the first frame's end behind the holder's let-go evicts the rig: Pending, nothing fetched"),
		bRigEvicted && !Rig.IsValid() && !Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Pending && Fixture.Held->NumFlushes == 1);

	FHeldResidency Slow;
	if (!Slow.Build(*this))
	{
		return false;
	}
	Slow.Residency->KeepAlive(FRL5MeshLOD{0});
	FRL5SharedRigsTestSeam::EndFrame(*Slow.Residency, Now);
	Slow.Held->Release([](int32) { return EStatus::Done; });
	Slow.Residency->WaitForTask();
	FRL5SharedRigsTestSeam::EndFrame(*Slow.Residency, Now);
	const TWeakPtr<FRL5SharedRig> Taken = Slow.GetRig().Rig;
	Slow.Residency->WaitForTask();
	const bool bUnloadTaken = FRL5SharedRigsTestSeam::EndFrame(*Slow.Residency, Now) && !Slow.Residency->HasTaskInFlight();
	const bool bUnloaded = bUnloadTaken && Taken.IsValid() && HoldsTheInlineUnitsAlone(Slow.Image->TryLock());
	const bool bSlowRigEvicted = bUnloaded && FRL5SharedRigsTestSeam::EndFrame(*Slow.Residency, Late);
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("a rig taken with nothing reported, its units unloaded by the task its take launched, taken at the frame's end behind it: past the delay the first frame's end evicts the rig"),
		bSlowRigEvicted && !Taken.IsValid());
	return true;
}

// A LOD reported between a residency's Advance and the frame end's own step - a Bind in the post-evaluation a move's join
// runs - is in use at the next frame end and lapses only past the eviction delay behind the frame end it was reported in, the
// delay itself included; a residency added during the frame end's walk, ended with no Advance, keeps its first report.
// Fails on a stamp taken at Advance: the report, cleared unstamped, lapses at the next frame end.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyALODReportedBetweenAnAdvanceAndItsFrameEndIsInUse,
	"RigLogic5.RL5.Residency.ALODReportedBetweenAnAdvanceAndItsFrameEndIsInUseUntilTheEvictionDelayBehindThatFrameEnd",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyALODReportedBetweenAnAdvanceAndItsFrameEndIsInUse::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	const double At = Now + 1.0;
	{
		FHeldResidency Fixture;
		if (!Fixture.Build(*this))
		{
			return false;
		}
		FRL5Residency& Residency = *Fixture.Residency;
		const double DelaySeconds = Fixture.EvictionDelay;
		Residency.KeepAlive(FRL5MeshLOD{3});
		FRL5SharedRigsTestSeam::EndFrame(Residency, Now);
		Residency.Advance(At, At);
		const bool bStampedAhead = FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency) == 3;
		// LOD 3 reported again behind its old stamp, LOD 1 reported for the first time.
		Residency.KeepAlive(FRL5MeshLOD{3});
		Residency.KeepAlive(FRL5MeshLOD{1});
		FRL5SharedRigsTestSeam::OnEndFrame(Residency, At);
		FRL5SharedRigsTestSeam::EndFrame(Residency, At + DelaySeconds);
		const int32 AtTheDelay = FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency);
		FRL5SharedRigsTestSeam::EndFrame(Residency, At + DelaySeconds + 0.25);
		const int32 PastIt = FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency);
		TestTrue(*FString::Printf(TEXT("reported between the Advance and the frame end's step: at the delay behind that frame end LOD 1 is the finest in use (%d), past it none is (%d)"), AtTheDelay, PastIt),
			bStampedAhead && AtTheDelay == 1 && PastIt == INDEX_NONE);
	}
	{
		FHeldResidency Added;
		if (!Added.Build(*this))
		{
			return false;
		}
		FRL5Residency& Residency = *Added.Residency;
		const double DelaySeconds = Added.EvictionDelay;
		Residency.KeepAlive(FRL5MeshLOD{2});
		FRL5SharedRigsTestSeam::OnEndFrame(Residency, At);
		FRL5SharedRigsTestSeam::EndFrame(Residency, At + DelaySeconds);
		const int32 AtTheDelay = FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency);
		FRL5SharedRigsTestSeam::EndFrame(Residency, At + DelaySeconds + 0.25);
		const int32 PastIt = FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency);
		TestTrue(*FString::Printf(TEXT("a residency added during the walk, its frame ended with no Advance: at the delay its first report is in use (%d), past it none is (%d)"), AtTheDelay, PastIt),
			AtTheDelay == 2 && PastIt == INDEX_NONE);
	}
	return true;
}

// The delay at 0 and negative is no grace: a LOD is in use only at the frames' ends at the time of the one that
// stamped its report, and a rig nobody took, with no component asking, is evicted at the first frame's end that finds
// none in use. One history under each leaves the same at every frame's end: a frame not reported in evicts the rig behind
// its take, though its unload is out; reported again, the first use is fetched again; behind a fetch that failed, the retry
// that is due is not issued at a frame not reported in and is at the frame reported.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyNoGrace,
	"RigLogic5.RL5.Residency.AnEvictionDelayOfZeroOrLessIsNoGrace",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyNoGrace::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	// What each frame's end left: whether it moved, a rig, the fetch state, the fetches issued.
	const auto History = [this](int32 Delay)
	{
		TArray<FString> Trace;
		FHeldResidency Fixture;
		if (!Fixture.Build(*this))
		{
			return Trace;
		}
		const FSetByCode EvictionDelay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), Delay);
		const auto EndFrame = [&Fixture, &Trace](double NowSeconds)
		{
			ERL5ImageFetch Fetch = ERL5ImageFetch::Resident;
			const bool bMoved = FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, NowSeconds);
			Fetch = Fixture.GetRig().Fetch;
			const bool bRig = Fixture.GetRig().Rig.IsValid();
			Trace.Add(FString::Printf(TEXT("%s %s %d %d"), bMoved ? TEXT("moved") : TEXT("still"), bRig ? TEXT("rig") : TEXT("none"), static_cast<int32>(Fetch), Fixture.Held->NumFlushes));
		};
		const double Now = 100.0;
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		EndFrame(Now);
		Fixture.Held->Release([](int32) { return EStatus::Done; });
		Fixture.Residency->WaitForTask();
		EndFrame(Now + 2.0);
		Fixture.Residency->WaitForTask();
		EndFrame(Now + 3.0);
		EndFrame(Now + 4.0);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		EndFrame(Now + 4.0);
		EndFrame(Now + 4.0);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		EndFrame(Now + 5.0);
		Fixture.Held->Release([](int32) { return EStatus::Failed; });
		Fixture.Residency->WaitForTask();
		EndFrame(Now + 6.0);
		Fixture.Residency->WaitForTask();
		EndFrame(Now + 20.0);
		EndFrame(Now + 20.0);
		Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
		EndFrame(Now + 20.0);
		Fixture.Held->Release([](int32) { return EStatus::Done; });
		return Trace;
	};
	AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 2);
	const TArray<FString> AtZero = History(0);
	const TArray<FString> Negative = History(-1);
	// The fetch with its task launched, the take that launches the task unloading its units; the frame not reported in
	// that evicts the rig, that task in flight, and that task's take; reported again: the first use fetched again, its
	// reads held through two frames' ends; the take of the miss that launches the task unloading the units of the
	// miss, that task's take; the retry not issued, then issued.
	const TCHAR* const Expected[] = {
		TEXT("moved none 1 1"),
		TEXT("moved rig 0 1"),
		TEXT("moved none 1 1"),
		TEXT("moved none 1 1"),
		TEXT("moved none 1 2"),
		TEXT("still none 1 2"),
		TEXT("still none 1 2"),
		TEXT("moved none 2 2"),
		TEXT("moved none 2 2"),
		TEXT("still none 2 2"),
		TEXT("moved none 2 3"),
	};
	if (TestEqual(TEXT("the history at 0: its frames' ends"), AtZero.Num(), static_cast<int32>(UE_ARRAY_COUNT(Expected))))
	{
		for (int32 Frame = 0; Frame < AtZero.Num(); ++Frame)
		{
			TestEqualSensitive(*FString::Printf(TEXT("the history at 0: frame's end %d"), Frame), AtZero[Frame], FString(Expected[Frame]));
		}
	}
	TestTrue(TEXT("the history at -1 is the history at 0"), Negative == AtZero);

	// A task that unloads alone holds no rig: the first frame's end not reported in evicts the rig while that task is in
	// flight, its take left to a later frame's end.
	FHeldResidency Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	const FSetByCode EvictionDelay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
	const double Now = 100.0;
	Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
	FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, Now);
	Fixture.Held->Release([](int32) { return EStatus::Done; });
	Fixture.Residency->WaitForTask();
	const bool bTaken = FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, Now + 2.0) && Fixture.GetRig().Rig.IsValid() && Fixture.Residency->HasTaskInFlight();
	const bool bRigEvicted = FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, Now + 3.0);
	TestTrue(TEXT("behind the take that launches the task unloading its units, nothing reported since: the next frame's end evicts the rig, that task still untaken"),
		bTaken && bRigEvicted && !Fixture.GetRig().Rig.IsValid() && Fixture.Residency->HasTaskInFlight());
	Fixture.Residency->WaitForTask();
	TestTrue(TEXT("and the frame's end behind it takes that task"), FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, Now + 4.0) && !Fixture.Residency->HasTaskInFlight());
	FRL5Residency::WaitForReleases();
	return true;
}

// A LOD a node stops reporting keeps the rig the eviction delay behind the last frame's end that stamped it, wherever in
// the frame the last report lands - ahead of that frame's end or behind it, both on the game thread: the rig stands at
// that frame's end, at the next and within the delay, and goes behind it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAClaimLetGoAliveKeepsTheRig,
	"RigLogic5.RL5.Residency.ALODReportedLastKeepsTheRigForTheDelayWhereverInItsFrameTheReportLands",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAClaimLetGoAliveKeepsTheRig::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	for (const bool bAhead : {true, false})
	{
		const TCHAR* const Name = bAhead ? TEXT("reported ahead of the frame's end") : TEXT("reported behind the frame's end");
		FHeldResidency Fixture;
		if (!Fixture.Build(*this))
		{
			return false;
		}
		const FSetByCode EvictionDelay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 2);
		FRL5Residency& Residency = *Fixture.Residency;
		Residency.KeepAlive(FRL5MeshLOD{0});
		FRL5SharedRigsTestSeam::EndFrame(Residency, 100.0);
		Fixture.Held->Release([](int32) { return EStatus::Done; });
		Residency.WaitForTask();
		// Reported at each frame up to the last.
		for (const double Seconds : {102.0, 103.0, 110.0})
		{
			Residency.KeepAlive(FRL5MeshLOD{0});
			FRL5SharedRigsTestSeam::EndFrame(Residency, Seconds);
		}
		if (!TestTrue(*FString::Printf(TEXT("%s: a LOD reported at every frame keeps the rig"), Name), Fixture.GetRig().Rig.IsValid()))
		{
			continue;
		}
		if (bAhead)
		{
			Residency.KeepAlive(FRL5MeshLOD{0});
		}
		FRL5SharedRigsTestSeam::EndFrame(Residency, 111.0);
		if (!bAhead)
		{
			Residency.KeepAlive(FRL5MeshLOD{0});
		}
		const bool bAtThatEnd = Fixture.GetRig().Rig.IsValid();
		FRL5SharedRigsTestSeam::EndFrame(Residency, 111.5);
		const bool bAtTheNext = Fixture.GetRig().Rig.IsValid();
		FRL5SharedRigsTestSeam::EndFrame(Residency, 112.4);
		const bool bWithinTheDelay = Fixture.GetRig().Rig.IsValid();
		FRL5SharedRigsTestSeam::EndFrame(Residency, 114.0);
		TestTrue(*FString::Printf(TEXT("%s: the rig stands at that frame's end, at the next and within the delay, and goes behind it"), Name),
			bAtThatEnd && bAtTheNext && bWithinTheDelay && !Fixture.GetRig().Rig.IsValid());
	}
	return true;
}

// The LOD a caller reports (URL5SharedRigs::Get) stands for its call and its frame, whatever the eviction delay: the call's
// Advances at one time find it in use. A call that finds a fetch whose locked image ended in flight issues nothing and
// waits for no read. With no grace the call behind its landing issues the fetch of what is not resident, waits for the
// task behind it, takes the rig - and the task that unloads the units, launched by that take, waited for and taken - and
// hands it out. At the frame's end behind the call the rig stays while the caller holds it, and is evicted at the first
// frame's end behind the caller's let-go.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyACallersClaimStandsForItsCall,
	"RigLogic5.RL5.Residency.ACallersLODStandsForItsCallAndItsFrame",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyACallersClaimStandsForItsCall::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Authored.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Authored.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Authored.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Asset.IsValid()))
	{
		return false;
	}
	const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
	ERL5ImageFetch Fetch = ERL5ImageFetch::Resident;
	// A call waits for the reads its fetch issues, which the held source lands at the test's word alone: every unit is
	// in flight ahead of it, under a fetch whose locked image ended.
	const UE::Tasks::FTaskEvent OfAnother(UE_SOURCE_LOCATION);
	Asset->GetImage()->TryLockToFetch().ExpectFetch(OfAnother).Fetch(nullptr, OfAnother);
	const FRL5RigResult Pending = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset);
	TestTrue(TEXT("the first call, a fetch whose locked image ended in flight, issues nothing and waits for no read: no rig, Pending"),
		!Pending.Rig.IsValid() && Pending.Fetch == ERL5ImageFetch::Pending && !OfAnother.IsCompleted() && Held->NumFlushes == 1);
	Held->Release([](int32) { return EStatus::Done; });
	FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset);
	TSharedPtr<FRL5SharedRig> Rig = MoveTemp(Taken.Rig);
	Fetch = Taken.Fetch;
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	if (!TestTrue(TEXT("with no grace the call behind the landing issues one fetch, which reads nothing, and hands out the rig, Resident, its units unloaded in the call"),
		Rig.IsValid() && Fetch == ERL5ImageFetch::Resident && Residency.IsValid() && HoldsTheInlineUnitsAlone(Residency->GetImage()->TryLock()) && Held->NumFlushes == 2 && Held->NumHeld() == 0))
	{
		return false;
	}
	const TWeakPtr<FRL5SharedRig> Made = Rig;
	// The engine's frame ends: the subsystem's Advance takes the frame's report with it at the frame's end alone.
	const double Behind = FPlatformTime::Seconds();
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Behind);
	TestTrue(TEXT("at the frame's end behind the call the rig stays while the caller holds it"), Residency->GetRig().Rig == Rig && Residency->GetRig().Fetch == ERL5ImageFetch::Resident);
	Rig.Reset();
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Behind + 1.0);
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("and is evicted at the first frame's end behind the caller's let-go"), !Made.IsValid() && !Residency->GetRig().Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Pending);
	return true;
}

// URL5SharedRigs::Get, a residency's WaitForTask and FinishAllCompilation, each called with the reads of the residency's
// own fetch in flight, wait for them on the game thread: another thread lands them half a second on, which the test's
// game thread touches no more until that thread has returned, and the call returns behind the task they run - Get and
// FinishAllCompilation with the rig made and its units unloaded, WaitForTask with the task ended and untaken. Reads the
// engine answers Failed or Cancelled (a container unmounted under them) end the call the same way, with no rig, the
// fetch Failed, no second fetch inside the call and the one line of the image that did not arrive.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyCallsAcrossReadsInFlight,
	"RigLogic5.RL5.Residency.AGetAWaitForTaskAndAFinishMadeAcrossReadsInFlightReturnBehindTheirLanding",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyCallsAcrossReadsInFlight::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Authored.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Authored.Image->GetBytes());
	enum class ECall : uint8
	{
		Get,
		WaitForTask,
		Finish,
	};
	const TCHAR* const Calls[] = {TEXT("Get"), TEXT("WaitForTask"), TEXT("FinishAllCompilation")};
	AddExpectedErrorPlain(TEXT(": the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 3);
	AddExpectedErrorPlain(TEXT(": the DNA3 asset's image did not arrive: the fetch of its units was cancelled"), EAutomationExpectedErrorFlags::Contains, 3);
	for (const EStatus Landing : {EStatus::Done, EStatus::Failed, EStatus::Cancelled})
	{
		for (const ECall Call : {ECall::Get, ECall::WaitForTask, ECall::Finish})
		{
			const bool bLands = Landing == EStatus::Done;
			const FString Name = FString::Printf(TEXT("%s, the reads landed %s"), Calls[static_cast<int32>(Call)],
				bLands ? TEXT("Done") : Landing == EStatus::Failed ? TEXT("Failed") : TEXT("Cancelled"));
			FHeldByteSource* Held = nullptr;
			const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Authored.Image.ToSharedRef(), Bytes, Held));
			const TSharedPtr<FRL5Residency> Residency = Asset.IsValid() ? Rigs->GetResidency(*Asset) : nullptr;
			if (!TestTrue(*FString::Printf(TEXT("%s: an asset streamed from the held source, and its residency"), *Name), Residency.IsValid()))
			{
				return false;
			}
			Residency->KeepAlive(FRL5MeshLOD{0});
			FRL5SharedRigsTestSeam::Advance(*Rigs, FPlatformTime::Seconds());
			const bool bInFlight = Residency->HasTaskInFlight() && !Residency->IsTaskComplete() && Held->NumHeld() > 0 && Held->NumFlushes == 1;
			if (!TestTrue(*FString::Printf(TEXT("%s: the frame's end behind the LOD reported issues the fetch, its reads held"), *Name), bInFlight))
			{
				Held->Release([](int32) { return EStatus::Done; });
				return false;
			}
			const TFuture<void> Lander = Async(EAsyncExecution::Thread, [Held, Landing]()
			{
				FPlatformProcess::Sleep(0.5f);
				Held->Release([Landing](int32) { return Landing; });
			});
			bool bReturned = false;
			FRL5RigResult Taken;
			switch (Call)
			{
			case ECall::Get:
				Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset);
				bReturned = Taken.Rig.IsValid() == bLands && Taken.Fetch == (bLands ? ERL5ImageFetch::Resident : ERL5ImageFetch::Failed) && !Residency->HasTaskInFlight();
				break;
			case ECall::WaitForTask:
				Residency->WaitForTask();
				bReturned = Residency->IsTaskComplete() && !Residency->GetRig().Rig.IsValid();
				break;
			case ECall::Finish:
				FAssetCompilingManager::Get().FinishAllCompilation();
				bReturned = Residency->GetRig().Rig.IsValid() == bLands && Residency->GetRig().Fetch == (bLands ? ERL5ImageFetch::Resident : ERL5ImageFetch::Failed)
					&& !Residency->HasTaskInFlight();
				break;
			}
			const int32 NumFlushesInTheCall = Held->NumFlushes;
			Lander.Wait();
			FRL5SharedRigsTestSeam::Advance(*Rigs, FPlatformTime::Seconds());
			Residency->WaitForTask();
			FRL5SharedRigsTestSeam::Advance(*Rigs, FPlatformTime::Seconds());
			if (bLands)
			{
				TestTrue(*FString::Printf(TEXT("%s: the call returns behind the landing and the task the reads ran, one fetch issued, every read landed"), *Name),
					bReturned && Held->NumFlushes == 1 && Held->NumHeld() == 0 && Residency->GetRig().Rig.IsValid() && HoldsTheInlineUnitsAlone(Residency->GetImage()->TryLock()));
			}
			else
			{
				TestTrue(*FString::Printf(TEXT("%s: the call returns behind the landing with no rig, one fetch issued inside it and none behind it, no read held, the fetch Failed"), *Name),
					bReturned && NumFlushesInTheCall == 1 && Held->NumFlushes == 1 && Held->NumHeld() == 0 && !Residency->GetRig().Rig.IsValid()
					&& Residency->GetRig().Fetch == ERL5ImageFetch::Failed);
			}
		}
	}
	return true;
}

// Calls of URL5SharedRigs::Get further apart than the eviction delay start over: the rig the first call's
// fetch brought stands for the delay behind the end of that call's frame, held by nothing, and is evicted at a frame's
// end past it - no rig, Pending -; the next
// call is a first use again - one more fetch, whose task it waits for - and has a rig of its own.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SharedRigCallsFurtherApartStartOver,
	"RigLogic5.RL5.SharedRig.CallsOfGetFurtherApartThanTheEvictionDelayStartOver",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SharedRigCallsFurtherApartStartOver::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const IConsoleVariable* EvictionDelay = IConsoleManager::Get().FindConsoleVariable(TEXT("a.RigLogic5.ResidencyEvictionDelay"));
	const double Delay = EvictionDelay != nullptr ? EvictionDelay->GetFloat() : 0.0;
	if (!Authored.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs) || !TestTrue(TEXT("an eviction delay"), Delay > 0.0))
	{
		return false;
	}
	const TArray<uint8> Bytes(Authored.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Authored.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Asset.IsValid()))
	{
		return false;
	}
	ERL5ImageFetch Fetch = ERL5ImageFetch::Resident;
	// A call waits for the reads its fetch issues, which the held source lands at the test's word alone: ahead of each
	// call every unit is made resident through the test's own locked image, and the call's fetch reads none.
	const TSharedPtr<FDNA3Image> Image = Asset->GetImage();
	const auto LandEveryUnit = [&Image, Held]()
	{
		FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Locked = Image->TryLockToFetch();
		const UE::Tasks::FTaskEvent Landed(UE_SOURCE_LOCATION);
		Locked.ExpectFetch(Landed).Fetch(nullptr, Landed);
		Held->Release([](int32) { return EStatus::Done; });
		return Landed.IsCompleted() && Locked.Commit() == EStatus::Done;
	};
	const bool bLanded = LandEveryUnit();
	const int32 FlushesAheadOfTheFirst = Held->NumFlushes;
	TWeakPtr<FRL5SharedRig> First;
	{
		const FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset);
		First = Taken.Rig;
		Fetch = Taken.Fetch;
	}
	const bool bIssued = First.IsValid() && Fetch == ERL5ImageFetch::Resident && Held->NumFlushes == FlushesAheadOfTheFirst + 1 && Held->NumHeld() == 0;
	const double Now = FPlatformTime::Seconds();
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	const bool bStands = Residency.IsValid() && Residency->GetRig().Rig.IsValid();
	if (!TestTrue(TEXT("the first call issues one fetch, waits for its task and has the rig, held by nothing behind the call"), bLanded && bIssued && bStands && !Residency->IsRigHeld()))
	{
		return false;
	}
	// The end of the call's frame stamps the LOD it reported; the frame's end past the delay finds it lapsed.
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now);
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Now + Delay + 1.0);
	const bool bRigEvicted = !Residency->GetRig().Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Pending;
	const bool bLandedAgain = LandEveryUnit();
	const int32 FlushesAheadOfTheNext = Held->NumFlushes;
	FRL5RigResult TakenNext = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset);
	const TSharedPtr<FRL5SharedRig> Next = MoveTemp(TakenNext.Rig);
	Fetch = TakenNext.Fetch;
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("a call further behind the first than the eviction delay starts over: the rig evicted, Pending, then one more fetch, a first use, and a rig of its own, Resident"),
		bRigEvicted && bLandedAgain && Next.IsValid() && Fetch == ERL5ImageFetch::Resident && !First.IsValid() && Held->NumFlushes == FlushesAheadOfTheNext + 1 && Held->NumHeld() == 0);
	return true;
}

// The rig reads no unit and no image: made from every unit, which the fetch landed, with its residency and its
// image ended, the image's memory given back, it evaluates at each LOD, bit for bit, as it did with its image
// standing and as the library's own rig over the whole image.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheRigOutlivesItsImage,
	"RigLogic5.RL5.Residency.TheRigEvaluatesAsBeforeWithItsImageEnded",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheRigOutlivesItsImage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	const TSharedPtr<FDNA3Image> WholeImage = AuthorRig(*this, 1u).Image;
	FHeldResidency Fixture;
	if (!Fixture.Build(*this, WholeImage))
	{
		return false;
	}
	const TSharedRef<FHeldByteSource::FEnd> End = Fixture.Held->End;
	const int32 NumUnits = UnitsOf(Fixture.Image->TryLock()).Num();
	Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
	FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, Now);
	Fixture.Held->Release([](int32) { return EStatus::Done; });
	const bool bLanded = Fixture.TaskEnds() && NumUnits > 0 && NumWithStatus(UnitsOf(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(*Fixture.Residency)), n2io::UnitStatus::Ready) == NumUnits;
	FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, Now);
	Fixture.Residency->WaitForTask();
	FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, Now);
	const TSharedPtr<FRL5SharedRig> Rig = Fixture.GetRig().Rig;
	if (!TestTrue(TEXT("every unit landed, and the rig is made from them"), bLanded && Rig.IsValid()))
	{
		return false;
	}
	const TArray<TArray<float>> Evaluated = EvaluatedAtEachLOD(Rig->GetRigLogic());
	Fixture.Held = nullptr;
	Fixture.Residency.Reset();
	Fixture.Image.Reset();
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("the residency and its image have ended, the rig the test's alone"), End->Num == 1 && Rig.IsUnique());
	const TArray<TArray<float>> Ended = EvaluatedAtEachLOD(Rig->GetRigLogic());
	const pma::ScopedPtr<rl5::RigLogic> LibraryRig = CreateLibraryRig(WholeImage->TryLock(), n2io::PersistentId(), Rig->GetRigLogic());
	TestTrue(TEXT("and the rig evaluates at each LOD, bit for bit, as with its image standing and as the library's own rig over the whole image"),
		AreTheSameAtEachLOD(Ended, Evaluated) && LibraryRig && AreTheSameAtEachLOD(Ended, EvaluatedAtEachLOD(*LibraryRig, Rig->GetRigLogic().GetLibraryRig().controls(rl5::ControlType::Raw))));
	return true;
}

#if STATS
namespace UE::RL5Module::ResidencyTests
{
	// A held residency over Whole (null: the authored rig's image), its image made with resources of its own, so that
	// no other test's or asset's allocation is counted, from its load to the take of the task that unloads its units,
	// which the first use's take launched, and to its own end and the end of what it let go.
	struct FCountedUnload
	{
		FCountedUnload(FAutomationTestBase& Test, const TSharedPtr<FDNA3Image>& Whole)
		{
			const double Now = 100.0;
			const TSharedRef<FDNA3MemoryResources> Counting = MakeShared<FDNA3MemoryResources>();
			const auto LiveBytesOf = [&Counting](EDNA3MemoryCategory Category)
			{
				return static_cast<int64>(Counting->Get(Category)->GetCount().LiveBytes);
			};
			{
				FHeldResidency Fixture;
				if (!Fixture.Build(Test, Whole, n2io::PersistentId(), Counting))
				{
					return;
				}
				Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
				FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, Now);
				Fixture.Held->Release([](int32) { return EStatus::Done; });
				// Counted through the locked image the ended task hands back, ahead of its take: from the launch to the take
				// the task holds it.
				int32 NumReadyAtTheLanding = 0;
				if (Fixture.TaskEnds())
				{
					const FDNA3LockedImage& Landed = FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(*Fixture.Residency);
					NumReadyAtTheLanding = NumWithStatus(UnitsOf(Landed), n2io::UnitStatus::Ready);
					bLandedWithTheRigsUnits = NumReadyAtTheLanding > 0 && HoldsTheRigsUnitsAlone(Landed);
					NumResidentAtTheLanding = static_cast<int64>(ResidentSizeOf(Landed));
				}
				NumAllocatedAtTheLanding = LiveBytesOf(EDNA3MemoryCategory::Image);
				const bool bUnloadLaunched = FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, Now) && Fixture.Residency->HasTaskInFlight();
				Fixture.Residency->WaitForTask();
				const uint64 Start = FPlatformTime::Cycles64();
				const bool bTaken = bUnloadLaunched && FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, Now) && !Fixture.Residency->HasTaskInFlight();
				TakeMicroseconds = FPlatformTime::ToMilliseconds64(FPlatformTime::Cycles64() - Start) * 1000.0;
				NumResidentBehindTheRig = static_cast<int64>(Fixture.Residency->GetResidentSize());
				NumBytesUnloadedRecorded = static_cast<int64>(FRL5SharedRigsTestSeam::GetStepRecord(*Fixture.Residency).NumBytesUnloaded);
				{
					const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Behind = Fixture.Image->TryLock();
					bUnloaded = bTaken && Fixture.GetRig().Rig.IsValid() && HoldsTheInlineUnitsAlone(Behind)
						&& NumResidentBehindTheRig == static_cast<int64>(ResidentSizeOf(Behind));
				}
				NumAllocatedBehindTheRig = LiveBytesOf(EDNA3MemoryCategory::Image);
				NumRigBytesBehindTheRig = LiveBytesOf(EDNA3MemoryCategory::Rig);
				NumRigPeakBehindTheRig = static_cast<int64>(Counting->Get(EDNA3MemoryCategory::Rig)->GetCount().PeakBytes);
				{
					TUniquePtr<FRL5RigInstance> Instance;
					if (const TSharedPtr<FRL5SharedRig> Shared = Fixture.GetRig().Rig)
					{
						Instance = FRL5RigInstance::Create(Shared->GetRigLogic(), 1u);
					}
					NumInstanceBytesWhileItStands = Instance.IsValid() ? LiveBytesOf(EDNA3MemoryCategory::Instance) : -1;
					Instance.Reset();
					NumInstanceBytesBehindIt = LiveBytesOf(EDNA3MemoryCategory::Instance);
				}
				NumUnitsUnloaded = NumReadyAtTheLanding - Fixture.NumReady();
			}
			// The image ends with the fixture, on the game thread; the rig the residency evicted, on the release's worker.
			NumAllocatedAtTheEnd = LiveBytesOf(EDNA3MemoryCategory::Image);
			bAllGivenBack = WaitUntil([&LiveBytesOf]()
			{
				return LiveBytesOf(EDNA3MemoryCategory::Image) == 0 && LiveBytesOf(EDNA3MemoryCategory::Rig) == 0 && LiveBytesOf(EDNA3MemoryCategory::Instance) == 0 && LiveBytesOf(EDNA3MemoryCategory::Scratch) == 0;
			});
			if (!bAllGivenBack)
			{
				Test.AddError(TEXT("half a minute behind the residency's end its resources still hold bytes"));
				FRL5Residency::WaitForReleases();
			}
			NumRigBytesAtTheEnd = LiveBytesOf(EDNA3MemoryCategory::Rig);
			NumRigPeakAtTheEnd = static_cast<int64>(Counting->Get(EDNA3MemoryCategory::Rig)->GetCount().PeakBytes);
			Counting->Get(EDNA3MemoryCategory::Rig)->ResetPeak();
			NumRigPeakAfterTheReset = static_cast<int64>(Counting->Get(EDNA3MemoryCategory::Rig)->GetCount().PeakBytes);
		}

		bool bLandedWithTheRigsUnits = false;
		bool bUnloaded = false;
		bool bAllGivenBack = false;
		int64 NumAllocatedAtTheLanding = 0;
		int64 NumAllocatedBehindTheRig = 0;
		int64 NumAllocatedAtTheEnd = -1;
		int64 NumRigBytesBehindTheRig = 0;
		int64 NumRigPeakBehindTheRig = 0;
		int64 NumRigPeakAtTheEnd = 0;
		int64 NumRigPeakAfterTheReset = -1;
		int64 NumRigBytesAtTheEnd = -1;
		// An instance of the rig made and ended behind the unload.
		int64 NumInstanceBytesWhileItStands = -1;
		int64 NumInstanceBytesBehindIt = -1;
		int64 NumResidentAtTheLanding = 0;
		int64 NumResidentBehindTheRig = 0;
		// The step record's, behind the unload's take.
		int64 NumBytesUnloadedRecorded = -1;
		int32 NumUnitsUnloaded = 0;
		// The frame's end that takes the task that unloaded: the recount of the resident bytes and the log line. The unload
		// is the task's, on its worker, and no frame's end times it.
		double TakeMicroseconds = 0.0;
	};
}

// The unload behind the rig gives the units' memory back: the bytes the image's DNA has allocated, counted
// by its memory resource, fall from the fetch's landing to the take of the task that unloads, launched by the first
// use's take, by at least the bytes the count of its resident units falls by.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheUnloadGivesTheUnitsMemoryBack,
	"RigLogic5.RL5.Residency.TheUnloadBehindTheRigGivesTheUnitsMemoryBack",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheUnloadGivesTheUnitsMemoryBack::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FCountedUnload Counted(*this, nullptr);
	if (TestTrue(TEXT("the units of the rig's set land and no other, its image's DNA allocating from the counting resource, and the task the first use's take launches unloads them"),
		Counted.bLandedWithTheRigsUnits && Counted.bUnloaded && Counted.NumAllocatedAtTheLanding > 0 && Counted.NumResidentBehindTheRig < Counted.NumResidentAtTheLanding))
	{
		const FString Figures = FString::Printf(TEXT("the unload gives the units' memory back: allocated %lld at the landing, %lld behind the rig; counted resident %lld, %lld"),
			Counted.NumAllocatedAtTheLanding, Counted.NumAllocatedBehindTheRig, Counted.NumResidentAtTheLanding, Counted.NumResidentBehindTheRig);
		AddInfo(Figures);
		TestTrue(*Figures, Counted.NumAllocatedAtTheLanding - Counted.NumAllocatedBehindTheRig >= Counted.NumResidentAtTheLanding - Counted.NumResidentBehindTheRig);
		TestEqual(TEXT("the step record's bytes unloaded, counted on the task, are the resident bytes the landing held and the unload's take no longer holds"),
			Counted.NumBytesUnloadedRecorded, Counted.NumResidentAtTheLanding - Counted.NumResidentBehindTheRig);
	}
	TestEqual(TEXT("with the image ended its DNA has given back every byte"), Counted.NumAllocatedAtTheEnd, static_cast<int64>(0));
	return true;
}

// A rig made from a locked image allocates from the image's resources, Rig category, and gives every byte back once
// the residency that evicted it and the release that ended it are done; an instance of it allocates from their Instance
// category: what a category counts is what it is for.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheRigIsCountedAndGivesEveryByteBack,
	"RigLogic5.RL5.Residency.TheRigIsCountedInItsImagesResourcesAndGivesEveryByteBack",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheRigIsCountedAndGivesEveryByteBack::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FCountedUnload Counted(*this, nullptr);
	TestTrue(TEXT("the rig stands behind the unload, its blocks counted in the image's Rig category, the peak at least the live bytes"),
		Counted.bUnloaded && Counted.NumRigBytesBehindTheRig > 0 && Counted.NumRigPeakBehindTheRig >= Counted.NumRigBytesBehindTheRig);
	TestTrue(TEXT("with the residency and its release done every category has given back every byte, and the peak stands"),
		Counted.bAllGivenBack && Counted.NumRigPeakAtTheEnd >= Counted.NumRigPeakBehindTheRig);
	TestTrue(TEXT("a reset peak restarts from the live bytes"), Counted.NumRigBytesAtTheEnd == 0 && Counted.NumRigPeakAfterTheReset == 0);
	TestTrue(TEXT("an instance of the rig allocates from the image's Instance category and gives every byte back at its end"),
		Counted.NumInstanceBytesWhileItStands > 0 && Counted.NumInstanceBytesBehindIt == 0);
	return true;
}

// A resource's peak is the most its live bytes reached, and a reset restarts it from the live bytes, not from zero.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAResourcesPeakIsItsMostLiveBytes,
	"RigLogic5.RL5.Residency.AResourcesPeakIsItsMostLiveBytesAndAResetRestartsItFromTheLiveBytes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAResourcesPeakIsItsMostLiveBytes::RunTest(const FString& Parameters)
{
	FDNA3MemoryResource Resource;
	void* const First = Resource.allocate(64u, 8u);
	void* const Second = Resource.allocate(32u, 8u);
	Resource.deallocate(Second, 32u, 8u);
	void* const Third = Resource.allocate(8u, 8u);
	const FDNA3MemoryResource::FCount Counted = Resource.GetCount();
	Resource.ResetPeak();
	const FDNA3MemoryResource::FCount Reset = Resource.GetCount();
	Resource.deallocate(Third, 8u, 8u);
	Resource.deallocate(First, 64u, 8u);
	TestTrue(TEXT("live 72 and peak 96 behind 64 + 32 - 32 + 8"), Counted.LiveBytes == 72u && Counted.PeakBytes == 96u);
	TestTrue(TEXT("the reset peak is the live bytes, 72"), Reset.LiveBytes == 72u && Reset.PeakBytes == 72u);
	TestEqual(TEXT("every byte given back"), Resource.GetCount().LiveBytes, static_cast<uint64>(0));
	return true;
}

#if ENABLE_LOW_LEVEL_MEM_TRACKER
// With the memory tracker on (-LLM), a resource's block is the tag "Animation/RigLogic5"'s from its allocation to its
// free, the free made on another thread.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAResourcesBlockIsTheTrackerTags,
	"RigLogic5.RL5.Residency.AResourcesBlockIsTheMemoryTrackerTagsFromItsAllocationToItsFreeOnAnotherThread",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAResourcesBlockIsTheTrackerTags::RunTest(const FString& Parameters)
{
	if (!FLowLevelMemTracker::IsEnabled())
	{
		AddWarning(TEXT("skipped: the memory tracker is off: run with -LLM to check the tag"));
		return true;
	}
	FLowLevelMemTracker& Tracker = FLowLevelMemTracker::Get();
	const FName Tag(TEXT("Animation/RigLogic5"));
	const auto TagBytes = [&Tracker, &Tag]()
	{
		Tracker.UpdateStatsPerFrame();
		return Tracker.GetTagAmountForTracker(ELLMTracker::Default, Tag, ELLMTagSet::None);
	};
	const std::size_t Size = 1u << 20;
	FDNA3MemoryResource Resource;
	const int64 Before = TagBytes();
	void* const Block = Resource.allocate(Size, 16u);
	const int64 Allocated = TagBytes();
	UE::Tasks::Launch(UE_SOURCE_LOCATION, [&Resource, Block, Size]() { Resource.deallocate(Block, Size, 16u); }).Wait();
	const int64 Freed = TagBytes();
	TestTrue(TEXT("the tag holds the block from its allocation and gives it back at its free on a worker"),
		Allocated - Before >= static_cast<int64>(Size) && Allocated - Freed >= static_cast<int64>(Size));
	return true;
}
#endif

// The same unload over the image of a file, five times from a fresh streamed load: the bytes its DNA has
// allocated at the landing and behind the rig, and the time of the frame's end that takes the task that unloaded.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5TimingTheUnloadBehindTheRigOfAnImageFile,
	"RigLogic5.RL5.Timing.TheUnloadBehindTheRigIsTimedOnAnImageFile",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5TimingTheUnloadBehindTheRigOfAnImageFile::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FString File = FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_EVICTION_IMAGE"));
	TArray<uint8> ImageBytes;
	const TSharedPtr<FDNA3Image> Whole = !File.IsEmpty() && FFileHelper::LoadFileToArray(ImageBytes, *File) ? FDNA3ImageTestSeam::Load(MoveTemp(ImageBytes)).Image : nullptr;
	if (!Whole.IsValid())
	{
		AddWarning(TEXT("skipped: RL5_TEST_EVICTION_IMAGE names the file of a DNA3 image to unload behind its rig"));
		return true;
	}
	const int32 NumRuns = 5;
	TArray<double> Microseconds;
	for (int32 Run = 0; Run < NumRuns; ++Run)
	{
		const FCountedUnload Counted(*this, Whole);
		if (!TestTrue(*FString::Printf(TEXT("run %d: the units of the rig's set land and no other, the task the take launches unloads them, and the ended image has given back every byte"), Run),
			Counted.bLandedWithTheRigsUnits && Counted.bUnloaded && Counted.NumAllocatedAtTheEnd == 0))
		{
			return false;
		}
		Microseconds.Add(Counted.TakeMicroseconds);
		if (Run + 1 == NumRuns)
		{
			Microseconds.Sort();
			AddInfo(FString::Printf(TEXT("timing | unload | image bytes %d | units unloaded %d | allocated at the landing %lld | allocated behind the rig %lld | counted resident at the landing %lld | counted resident behind the rig %lld | the frame's end that takes the task (recount, log line; the unload is the task's) microseconds median %.1f | lowest %.1f | highest %.1f | runs %d"),
				Whole->GetBytes().Num(), Counted.NumUnitsUnloaded, Counted.NumAllocatedAtTheLanding, Counted.NumAllocatedBehindTheRig, Counted.NumResidentAtTheLanding, Counted.NumResidentBehindTheRig,
				Microseconds[NumRuns / 2], Microseconds[0], Microseconds.Last(), NumRuns));
		}
	}
	return true;
}
#endif

// The units of a rig's set, over an image holding a geometry unit beside them whose layout is broken. The
// first report's fetch reads the units of the set not resident - DNA3's runtime preset and the names' one unit
// type, the inline units among them - and no byte of the geometry unit, and the rig stands at the second frame's end
// (the issue with its task launched, the take), evaluating at each LOD, bit for bit, as the library's own rig over the
// whole image: the unit layout gate validated the units fetched alone. Where the fetch lands the image holds its inline
// units and that set, no other; the bytes held fall against a fetch of every unit of a twin image, which is what first
// use held before. The task the rig's take launches unloads exactly that set, and over an image holding a unit the
// test fetched itself ahead of the first use's fetch - the geometry - unloads it too: the unload keeps the inline units alone.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAFetchBringsTheRigsSetAlone,
	"RigLogic5.RL5.Residency.AFetchBringsTheUnitsOfTheRigsSetAndNoOther",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAFetchBringsTheRigsSetAlone::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	const FAuthoredRig Authored = AuthorRig(*this, 1u, [](dna3::Fragment& Fragment)
	{
		const n2io::PersistentId Mesh = Fragment.meshes(0u).ids()[0];
		auto Geometries = Fragment.meshGeometries(0u).geometries();
		Geometries.resize(1u);
		Geometries[0].meshId() = Mesh;
	});
	if (!Authored.Image.IsValid())
	{
		return false;
	}
	const TArray<uint8> Bytes(Authored.Image->GetBytes());
	const TArray<FUnitExtent> Extents = ExtentsOf(Bytes);
	const FUnitExtent* Geometry = Extents.FindByPredicate([](const FUnitExtent& Extent) { return Extent.Entry.type == dna3::units::meshGeometry; });
	if (!TestNotNull(TEXT("the authored rig holds a geometry unit beside the rig's"), Geometry))
	{
		return false;
	}
	const uint64 GeometryOffset = Geometry->Offset;
	const uint64 GeometrySize = static_cast<uint64>(Geometry->Entry.size);
	TSharedPtr<FDNA3Image> Broken;
	for (uint64 Offset = GeometryOffset; !Broken.IsValid() && Offset + 8 <= GeometryOffset + GeometrySize; Offset += 8)
	{
		TArray<uint8> Patched(Bytes);
		FMemory::Memset(Patched.GetData() + Offset, 0xFF, 8);
		const TSharedPtr<FDNA3Image> Loaded = FDNA3ImageTestSeam::Load(MoveTemp(Patched)).Image;
		if (Loaded.IsValid() && Loaded->TryLock()->GetDNA().validate(dna3::ValidationTier::UnitLayout).status == dna3::Status::CorruptUnit)
		{
			Broken = Loaded;
		}
	}
	if (!TestTrue(TEXT("a word of the geometry unit overwritten leaves an image the load gates take and the unit layout gate refuses"), Broken.IsValid()))
	{
		return false;
	}

	FHeldResidency Fixture;
	if (!Fixture.Build(*this, Broken))
	{
		return false;
	}
	FRL5Residency& Residency = *Fixture.Residency;
	FHeldByteSource& Held = *Fixture.Held;
	Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
	const bool bIssued = FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && Residency.HasTaskInFlight() && Held.NumFlushes == 1 && Held.NumHeld() > 0 && !Held.HoldsAReadInto(GeometryOffset, GeometrySize);
	Held.Release([](int32) { return EStatus::Done; });
	// Read through the locked image the ended task hands back, ahead of its take.
	const bool bLaunched = Fixture.TaskEnds();
	const TArray<FUnitState> AtTheLanding = bLaunched ? UnitsOf(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency)) : TArray<FUnitState>();
	bool bNoGeometry = true;
	bool bTheMeshChannels = false;
	int32 NumOfTheSet = 0;
	for (const FUnitState& Unit : AtTheLanding)
	{
		NumOfTheSet += IsOfTheRigsSet(Unit) ? 1 : 0;
		bNoGeometry &= Unit.Type != dna3::units::meshGeometry || Unit.Status == n2io::UnitStatus::Unfetched;
		bTheMeshChannels |= Unit.Type == dna3::units::meshBlendShapeChannelMapping && Unit.Status == n2io::UnitStatus::Ready;
	}
	const bool bTheSetAlone = bLaunched && HoldsTheRigsUnitsAlone(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency));
	TestTrue(TEXT("where the fetch lands the image holds its inline units and those of the rig's set - the names' mesh channels among them - and no other, no geometry unit"),
		NumOfTheSet > 0 && bTheSetAlone && bNoGeometry && bTheMeshChannels);
	const uint64 HeldAtTheLanding = bLaunched ? ResidentSizeOf(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency)) : 0u;

	const bool bTaken = FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && Residency.HasTaskInFlight();
	ERL5ImageFetch Fetch = ERL5ImageFetch::Pending;
	Fetch = Fixture.GetRig().Fetch;
	const TSharedPtr<FRL5SharedRig> Rig = Fixture.GetRig().Rig;
	if (!TestTrue(TEXT("the rig stands at the second frame's end behind the first report - the fetch issued with no read of the geometry unit and its task launched behind it, then its rig taken and the task that unloads alone launched - the broken geometry unit not validated"),
		bIssued && bLaunched && bTaken && Rig.IsValid() && Fetch == ERL5ImageFetch::Resident))
	{
		return false;
	}
	Residency.WaitForTask();
	const bool bUnloadTaken = FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && !Residency.HasTaskInFlight();
	const pma::ScopedPtr<rl5::RigLogic> LibraryRig = CreateLibraryRig(Authored.Image->TryLock(), n2io::PersistentId(), Rig->GetRigLogic());
	TestTrue(TEXT("it evaluates at each LOD, bit for bit, as the library's own rig over the whole image"),
		LibraryRig && AreTheSameAtEachLOD(EvaluatedAtEachLOD(Rig->GetRigLogic()), EvaluatedAtEachLOD(*LibraryRig, Rig->GetRigLogic().GetLibraryRig().controls(rl5::ControlType::Raw))));

	const TArray<FUnitState> Behind = UnitsOf(Fixture.Image->TryLock());
	bool bTheInlineUnitsStay = true;
	bool bTheSetLeaves = true;
	for (const FUnitState& Unit : Behind)
	{
		bTheInlineUnitsStay &= !FDNA3ImageTestSeam::IsInlineUnit(Unit.Type) || Unit.Status == n2io::UnitStatus::Ready;
		bTheSetLeaves &= !IsOfTheRigsSet(Unit) || Unit.Status == n2io::UnitStatus::Unfetched;
	}
	TestTrue(TEXT("the third frame's end takes the task the second launched, which unloaded the units of the rig's set"), bUnloadTaken && bTheSetLeaves);
	TestTrue(TEXT("the inline units stay: the residency's unload names them, and DNA3 drops no Required unit"), bTheInlineUnitsStay);
	TestEqual(TEXT("the units unloaded are exactly those of the set"), NumWithStatus(AtTheLanding, n2io::UnitStatus::Ready) - NumWithStatus(Behind, n2io::UnitStatus::Ready), NumOfTheSet);

	uint64 HeldByAFetchOfEveryUnit = 0;
	{
		FHeldResidency Twin;
		if (!Twin.Build(*this, Broken))
		{
			return false;
		}
		FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Locked = Twin.Image->TryLockToFetch();
		const UE::Tasks::FTaskEvent OfEveryUnit(UE_SOURCE_LOCATION);
		Locked.ExpectFetch(OfEveryUnit).Fetch(nullptr, OfEveryUnit);
		Twin.Held->Release([](int32) { return EStatus::Done; });
		if (OfEveryUnit.IsCompleted() && Locked.Commit() == EStatus::Done)
		{
			HeldByAFetchOfEveryUnit = ResidentSizeOf(Locked);
		}
	}
	TestTrue(*FString::Printf(TEXT("the bytes held at first use fall against a fetch of every unit, what first use held before (bytes, lower is better): %llu against %llu"), HeldAtTheLanding, HeldByAFetchOfEveryUnit),
		HeldAtTheLanding > 0 && HeldAtTheLanding < HeldByAFetchOfEveryUnit);

	// Over the intact image: the geometry the test fetches ahead of the first use's fetch arrives, and the unload the
	// rig's take launches drops it with the set: what an unload keeps is the inline units, whoever fetched the rest.
	static const n2io::UnitType GeometryType[] = {dna3::units::meshGeometry};
	const n2io::UnitTypeFilter OnlyGeometry(GeometryType, 1);
	bool bTheGeometryLeaves = false;
	{
		FHeldResidency Intact;
		if (!Intact.Build(*this, Authored.Image))
		{
			return false;
		}
		bool bGeometryArrived = false;
		{
			FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Locked = Intact.Image->TryLockToFetch();
			const UE::Tasks::FTaskEvent OfTheGeometry(UE_SOURCE_LOCATION);
			Locked.ExpectFetch(OfTheGeometry).Fetch(&OnlyGeometry, OfTheGeometry);
			Intact.Held->Release([](int32) { return EStatus::Done; });
			bGeometryArrived = OfTheGeometry.IsCompleted() && Locked.Commit() == EStatus::Done;
		}
		Intact.Residency->KeepAlive(FRL5MeshLOD{0});
		FRL5SharedRigsTestSeam::EndFrame(*Intact.Residency, Now);
		Intact.Held->Release([](int32) { return EStatus::Done; });
		Intact.EndFrames(Now);
		bool bGeometryLeaves = true;
		bool bIntactSetLeaves = true;
		bool bIntactInlineStay = true;
		for (const FUnitState& Unit : UnitsOf(Intact.Image->TryLock()))
		{
			bGeometryLeaves &= Unit.Type != dna3::units::meshGeometry || Unit.Status == n2io::UnitStatus::Unfetched;
			bIntactSetLeaves &= !IsOfTheRigsSet(Unit) || Unit.Status == n2io::UnitStatus::Unfetched;
			bIntactInlineStay &= !FDNA3ImageTestSeam::IsInlineUnit(Unit.Type) || Unit.Status == n2io::UnitStatus::Ready;
		}
		bTheGeometryLeaves = bGeometryArrived && bGeometryLeaves && bIntactSetLeaves && bIntactInlineStay && Intact.GetRig().Rig.IsValid();
	}
	TestTrue(TEXT("behind the take, in one count, the rig's set has left and so has the geometry unit the test fetched itself ahead of the first use's fetch; the inline units stay"), bTheGeometryLeaves);
	return true;
}

// A streamed image handed to a residency with no unit resident, its inline units included - a state no asset hands
// out: the report's frame end issues one fetch, which the library refuses, as a LOD filter over a descriptor not
// resident is: no read is issued, the fetch settles Failed once, inside its Flush, and its task's take leaves no rig and
// no task in flight. Ahead of the retry delay nothing is issued; behind it, the LOD reported again, the fetch is issued
// once more and refused again, Failed standing, no read ever issued.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAFetchOverNoInlineUnitsIsRefused,
	"RigLogic5.RL5.Residency.AFetchOverAnImageWithNoInlineUnitsSettlesFailedOnceReadsNothingAndIsRefusedAgainBehindTheRetryDelay",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAFetchOverNoInlineUnitsIsRefused::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 0);
	FHeldResidency Fixture;
	if (!Fixture.Build(*this, nullptr, n2io::PersistentId(), nullptr, false))
	{
		return false;
	}
	FRL5Residency& Residency = *Fixture.Residency;
	FHeldByteSource& Held = *Fixture.Held;
	const double Retry = Fixture.RetryDelay;
	if (!TestTrue(TEXT("the authored rig's manifest loads streamed, no unit resident"), Fixture.NumReady() == 0))
	{
		return false;
	}
	Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
	const bool bIssued = FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && Held.NumFlushes == 1 && Held.NumHeld() == 0;
	// No read is held: the task is not behind one, and ends.
	const bool bEnded = bIssued && Fixture.TaskEnds();
	Fixture.EndFrames(Now);
	TestTrue(TEXT("the report's frame end issues one fetch, refused: no read issued, its task ends with none landed, and its take leaves no rig, Failed, no task in flight"),
		bEnded && !Residency.GetRig().Rig.IsValid() && Residency.GetRig().Fetch == ERL5ImageFetch::Failed && !Residency.HasTaskInFlight()
		&& Held.NumFlushes == 1 && Held.NumHeld() == 0 && Held.NumReadsInto(0u, MAX_uint64) == 0 && Fixture.NumReady() == 0);
	Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
	TestTrue(TEXT("ahead of the retry delay nothing is issued again, the LOD reported again"), !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + Retry - 0.5) && Held.NumFlushes == 1);
	Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
	Fixture.EndFrames(Now + Retry);
	TestTrue(TEXT("behind it, the LOD reported again, the fetch is issued once more and refused again: Failed, no rig, no task in flight, no read ever issued"),
		Held.NumFlushes == 2 && Held.NumReadsInto(0u, MAX_uint64) == 0 && !Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Fetch == ERL5ImageFetch::Failed && !Residency.HasTaskInFlight());
	return true;
}

// A whole image's rig is made on the residency's task: its first report returns with no rig, Pending, the task in
// flight; the task ends while the test only polls; the frame's end takes the rig, which evaluates at each LOD
// bit for bit as the library's own over the image; a second report launches nothing; with nothing reported the rig is
// unloaded behind the eviction delay, and a report launches the task again. It pins by state that the report
// launched the task and waited for nothing. It cannot see a create
// that a later Wait retracts onto the game thread: FRL5Residency::WaitForTask may, and URL5SharedRigs::Get and
// the compiling manager's FinishAllCompilation call it by contract.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAWholeImagesRigIsMadeOnTheTask,
	"RigLogic5.RL5.Residency.AWholeImagesRigIsMadeOnTheTaskBehindItsFirstClaim",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAWholeImagesRigIsMadeOnTheTask::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	if (!Authored.Image.IsValid())
	{
		return false;
	}
	const TSharedRef<FRL5Residency> Residency = FRL5Residency::Create(Authored.Image.ToSharedRef(), FRL5Configuration(n2io::PersistentId(), nullptr), EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never, rl5::UnitRepresentation::Compiled, TEXT("whole"));
	TestTrue(TEXT("a whole image with nothing reported: no rig"), !Residency->GetRig().Rig.IsValid());
	Residency->KeepAlive(FRL5MeshLOD{0});
	const bool bNoRig = !Residency->GetRig().Rig.IsValid();
	TestTrue(TEXT("the first report returns with no rig, Pending, its task in flight and no fetch"),
		bNoRig && Residency->GetRig().Fetch == ERL5ImageFetch::Pending && Residency->HasTaskInFlight() && !Authored.Image->HasFetchInFlight());
	TestTrue(TEXT("the task ends while the game thread only polls"), WaitUntil([&Residency]() { return Residency->IsTaskComplete(); }));
	TestTrue(TEXT("no rig stands before an Advance takes it"), !Residency->GetRig().Rig.IsValid());

	const bool bTaken = FRL5SharedRigsTestSeam::EndFrame(*Residency, Now) && !Residency->HasTaskInFlight();
	TWeakPtr<FRL5SharedRig> Rig;
	{
		const TSharedPtr<FRL5SharedRig> Taken = Residency->GetRig().Rig;
		if (!TestTrue(TEXT("the frame's end takes the rig, Resident, no refusal"), bTaken && Taken.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Resident && static_cast<bool>(Residency->GetRig().Result)))
		{
			return false;
		}
		const pma::ScopedPtr<rl5::RigLogic> LibraryRig = CreateLibraryRig(Authored.Image->TryLock(), n2io::PersistentId(), Taken->GetRigLogic());
		TestTrue(TEXT("it evaluates at each LOD, bit for bit, as the library's own rig over the image"),
			LibraryRig && AreTheSameAtEachLOD(EvaluatedAtEachLOD(Taken->GetRigLogic()), EvaluatedAtEachLOD(*LibraryRig, Taken->GetRigLogic().GetLibraryRig().controls(rl5::ControlType::Raw))));
		Rig = Taken;
	}
	Residency->KeepAlive(FRL5MeshLOD{0});
	TestTrue(TEXT("a second report launches nothing"), !Residency->HasTaskInFlight() && Residency->GetRig().Rig == Rig.Pin());
	TestTrue(TEXT("with nothing reported the rig stands at the frame's end the LODs were reported behind"), !FRL5SharedRigsTestSeam::EndFrame(*Residency, Now) && Rig.IsValid() && Residency->GetRig().Rig == Rig.Pin());
	const bool bReleased = FRL5SharedRigsTestSeam::EndFrame(*Residency, Now + 1000.0);
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("and is evicted behind it, Pending, no task launched"),
		bReleased && !Rig.IsValid() && !Residency->GetRig().Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Pending && !Residency->HasTaskInFlight());
	Residency->KeepAlive(FRL5MeshLOD{0});
	TestTrue(TEXT("a report behind it launches the task again"), Residency->HasTaskInFlight());
	return true;
}

// A first use that makes its rig is said in one Verbose line naming the asset, the rig LODs the rig holds, its
// representation and whether it was fetched: a whole image's names every LOD of its rig and no fetch.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAFirstUsesTakeIsOneVerboseLine,
	"RigLogic5.RL5.Residency.AFirstUseThatMakesItsRigIsOneVerboseLineNamingTheRigsLODsItsRepresentationAndItsFetch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAFirstUsesTakeIsOneVerboseLine::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	if (!Authored.Image.IsValid())
	{
		return false;
	}
	const FLoggedLines Taken(TEXT(": a first use made its rig: "));
	const TSharedRef<FRL5Residency> Residency = FRL5Residency::Create(Authored.Image.ToSharedRef(), FRL5Configuration(n2io::PersistentId(), nullptr), EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never, rl5::UnitRepresentation::Compiled, TEXT("whole"));
	Residency->KeepAlive(FRL5MeshLOD{0});
	const bool bTaken = WaitUntil([&Residency]() { return Residency->IsTaskComplete(); }) && FRL5SharedRigsTestSeam::EndFrame(*Residency, Now) && Residency->GetRig().Rig.IsValid();
	if (!TestTrue(TEXT("the frame's end takes the first use's rig"), bTaken))
	{
		return false;
	}
	const uint32 NumRigLODs = static_cast<uint32>(Residency->GetRig().Rig->GetRigLogic().GetLibraryRig().lods().length());
	FRL5SharedRigsTestSeam::EndFrame(*Residency, Now);
	if (TestEqual(TEXT("one line for the one first use, behind two frame ends"), Taken.Lines.Num(), 1))
	{
		const FString Said = FString::Printf(TEXT("whole: a first use made its rig: rig LODs 0 to %u, representation Compiled, over the whole image, no fetch"), NumRigLODs - 1u);
		TestTrue(*FString::Printf(TEXT("Verbose, naming every rig LOD, the representation and no fetch: %s"), *Taken.Lines[0]),
			Taken.Verbosities[0] == ELogVerbosity::Verbose && Taken.Lines[0].Contains(Said));
	}
	return true;
}

// A first use whose rig the library refuses says no Verbose line of a first use: the line follows the take's outcome, and
// the refusal its own Error.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyARefusedFirstUseSaysNoRigMade,
	"RigLogic5.RL5.Residency.AFirstUseWhoseRigIsRefusedSaysNoVerboseLineOfAFirstUse",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyARefusedFirstUseSaysNoRigMade::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 1u, [](dna3::Fragment& Fragment) { AuthorMoreControlsThanSlots(Fragment); });
	if (!TestTrue(TEXT("the authored image is whole"), Authored.Image.IsValid() && !Authored.Image->IsStreamed()))
	{
		return false;
	}
	const FLoggedLines FirstUses(TEXT(": a first use "));
	AddExpectedError(TEXT("the rig was refused"), EAutomationExpectedErrorFlags::Contains, 1);
	const TSharedRef<FRL5Residency> Residency = FRL5Residency::Create(Authored.Image.ToSharedRef(), FRL5Configuration(n2io::PersistentId(), nullptr).Resolved(), EDNA3ResidencyPolicy::OnDemand,
		EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never, rl5::UnitRepresentation::Compiled, TEXT("refused"));
	Residency->KeepAlive(FRL5MeshLOD{0});
	const bool bTaken = WaitUntil([&Residency]() { return Residency->IsTaskComplete(); }) && FRL5SharedRigsTestSeam::EndFrame(*Residency, 100.0);
	TestTrue(TEXT("the frame's end takes the first use: no rig, the library's refusal, no task behind it"),
		bTaken && !Residency->GetRig().Rig.IsValid() && !Residency->GetRig().Result && !Residency->HasTaskInFlight());
	TestEqual(TEXT("and no line of a first use"), FirstUses.Lines.Num(), 0);
	return true;
}

// A steady residency's Advance reads nothing of its image, and the same residency one transition later is visited: a whole
// image's rig standing at the LOD reported frame after frame makes no Advance past IsSteady; behind the eviction delay with
// nothing reported, the next Advance is one, and it evicts the rig.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyASteadyAdvanceReadsNoImage,
	"RigLogic5.RL5.Residency.ASteadyResidencysAdvanceReadsNothingOfItsImageAndOneTransitionLaterItIsVisited",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyASteadyAdvanceReadsNoImage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	if (!Authored.Image.IsValid())
	{
		return false;
	}
	const TSharedRef<FRL5Residency> Residency = FRL5Residency::Create(Authored.Image.ToSharedRef(), FRL5Configuration(n2io::PersistentId(), nullptr), EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never, rl5::UnitRepresentation::Compiled, TEXT("steady"));
	Residency->KeepAlive(FRL5MeshLOD{0});
	const bool bTaken = WaitUntil([&Residency]() { return Residency->IsTaskComplete(); }) && FRL5SharedRigsTestSeam::EndFrame(*Residency, Now) && Residency->GetRig().Rig.IsValid();
	if (!TestTrue(TEXT("the frame's end takes the first use's rig"), bTaken))
	{
		return false;
	}
	const uint32 AtTheTake = FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumUnsteadyAdvances;
	for (int32 Frame = 1; Frame <= 8; ++Frame)
	{
		Residency->KeepAlive(FRL5MeshLOD{0});
		FRL5SharedRigsTestSeam::EndFrame(*Residency, Now + Frame / 64.0);
	}
	TestEqual(TEXT("eight steady frames: no Advance reads the image"), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumUnsteadyAdvances, AtTheTake);
	const TWeakPtr<FRL5SharedRig> Rig = Residency->GetRig().Rig;
	const bool bEvicted = FRL5SharedRigsTestSeam::EndFrame(*Residency, Now + 1000.0);
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("behind the eviction delay with nothing reported: one Advance reads the image, and it evicts the rig"),
		FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumUnsteadyAdvances == AtTheTake + 1u && bEvicted && !Rig.IsValid());
	return true;
}

namespace UE::RL5Module::ResidencyTests
{
	// The shared rigs' manager as the engine's asset compiling manager holds it; null where none is registered.
	inline IAssetCompilingManager* FindRigCompilingManager()
	{
		for (IAssetCompilingManager* Each : FAssetCompilingManager::Get().GetRegisteredManagers())
		{
			if (Each->GetAssetTypeName() == FName(TEXT("RigLogic5-Rig")))
			{
				return Each;
			}
		}
		return nullptr;
	}
}

// The engine's asset compiling manager counts the rig a whole image's task makes, and its FinishAllCompilation
// leaves the rig standing, taken, no rig counted as being made.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheAssetCompilingManagerFinishesTheRigs,
	"RigLogic5.RL5.Residency.TheAssetCompilingManagerCountsAndFinishesTheRigsBeingMade",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheAssetCompilingManagerFinishesTheRigs::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	IAssetCompilingManager* Manager = FindRigCompilingManager();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestNotNull(TEXT("the rigs' compiling manager is registered with the engine's"), Manager))
	{
		return false;
	}
	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	const TStrongObjectPtr<UDNA3Asset> Asset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	if (!Authored.Image.IsValid() || !TestTrue(TEXT("an asset takes the authored image"), Asset->Import(Authored.Image.ToSharedRef())))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	const int32 NumAhead = Manager->GetNumRemainingAssets();
	Residency->KeepAlive(FRL5MeshLOD{0});
	TestEqual(TEXT("the report's task is counted as one rig being made"), Manager->GetNumRemainingAssets(), NumAhead + 1);
	Manager->FinishAllCompilation();
	TestTrue(TEXT("FinishAllCompilation leaves the rig standing, taken, Resident, no task in flight"),
		!Residency->HasTaskInFlight() && Residency->GetRig().Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Resident);
	TestEqual(TEXT("and no rig counted as being made"), Manager->GetNumRemainingAssets(), 0);
	return true;
}

// The engine's idiom of a process with no frame's end - pump the asset compiling manager until nothing
// remains - ends with a whole image's rig standing: each pump takes every task that has ended. The pumps are
// bounded by number and by time, so a pump that takes nothing fails the assertion and hangs nothing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheAssetCompilingManagersPumpTakesTheRigs,
	"RigLogic5.RL5.Residency.TheAssetCompilingManagersPumpTakesARigWithNoFrameEnd",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheAssetCompilingManagersPumpTakesTheRigs::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	IAssetCompilingManager* Manager = FindRigCompilingManager();
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestNotNull(TEXT("the rigs' compiling manager is registered with the engine's"), Manager))
	{
		return false;
	}
	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	const TStrongObjectPtr<UDNA3Asset> Asset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	if (!Authored.Image.IsValid() || !TestTrue(TEXT("an asset takes the authored image"), Asset->Import(Authored.Image.ToSharedRef())))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	Residency->KeepAlive(FRL5MeshLOD{0});
	if (!TestTrue(TEXT("the report launches the task"), Residency->HasTaskInFlight()))
	{
		return false;
	}
	const int32 MaxPumps = 30000;
	const double Deadline = FPlatformTime::Seconds() + 30.0;
	int32 NumPumps = 0;
	while (Manager->GetNumRemainingAssets() > 0 && NumPumps < MaxPumps && FPlatformTime::Seconds() < Deadline)
	{
		FAssetCompilingManager::Get().ProcessAsyncTasks(true);
		++NumPumps;
		if (Manager->GetNumRemainingAssets() > 0)
		{
			FPlatformProcess::Sleep(0.001f);
		}
	}
	TestEqual(TEXT("the engine's pump, with no frame's end and no Advance, brings the rigs being made to none within its bound"), Manager->GetNumRemainingAssets(), 0);
	TestTrue(TEXT("and leaves the rig standing, taken, Resident, no task in flight"),
		!Residency->HasTaskInFlight() && Residency->GetRig().Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Resident);
	return true;
}

// The engine's asset compiling manager counts a streamed image's first use as one rig being made, and not the task
// that unloads alone the Advance of its take launches: that task makes no rig.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheAssetCompilingManagerCountsNoUnload,
	"RigLogic5.RL5.Residency.TheAssetCompilingManagerCountsAFirstUseAndNotTheTaskThatUnloadsAlone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheAssetCompilingManagerCountsNoUnload::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	IAssetCompilingManager* Manager = FindRigCompilingManager();
	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestNotNull(TEXT("the rigs' compiling manager is registered with the engine's"), Manager) || !Authored.Image.IsValid())
	{
		return false;
	}
	const TArray<uint8> Bytes(Authored.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Authored.Image.ToSharedRef(), Bytes, Held));
	const TSharedPtr<FRL5Residency> Residency = Asset.IsValid() ? Rigs->GetResidency(*Asset) : nullptr;
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source, and its residency"), Residency.IsValid()))
	{
		return false;
	}
	const int32 NumAhead = Manager->GetNumRemainingAssets();
	Residency->KeepAlive(FRL5MeshLOD{0});
	const double Now = FPlatformTime::Seconds();
	const bool bLaunched = FRL5SharedRigsTestSeam::EndFrame(*Residency, Now) && Residency->HasTaskInFlight() && Held->NumHeld() > 0;
	const int32 NumWithTheFirstUse = Manager->GetNumRemainingAssets();
	// Reported while the reads are held, ahead of the task's end: the frame's end takes the first use.
	Residency->KeepAlive(FRL5MeshLOD{0});
	Held->Release([](int32) { return EStatus::Done; });
	const bool bUnloadLaunched = bLaunched && WaitUntil([&Residency]() { return Residency->IsTaskComplete(); }) && FRL5SharedRigsTestSeam::EndFrame(*Residency, Now) && Residency->HasTaskInFlight()
		&& Residency->GetRig().Rig.IsValid();
	const int32 NumWithTheUnload = Manager->GetNumRemainingAssets();
	TestTrue(TEXT("the first use's task, launched with its fetch, is counted as one rig being made, and the task that unloads alone, launched by the Advance of its take, is not"),
		bUnloadLaunched && NumWithTheFirstUse == NumAhead + 1 && NumWithTheUnload == NumAhead);
	Residency->WaitForTask();
	FRL5SharedRigsTestSeam::EndFrame(*Residency, Now);
	return true;
}

// The pump of the engine's asset compiling manager takes a streamed image's ended task and leaves the frame's report
// standing: with no eviction delay, a LOD reported in a frame whose pump took the task's miss - its fetch's reads failed -
// still counts at that frame's end, which issues the fetch again behind the retry delay. A pump that took the frame's
// report with it, as the frame's end does, would leave that end finding the LOD lapsed: it would unload what the miss
// left, and fetch nothing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheAssetCompilingManagersPumpLeavesTheClaimsToTheFrameEnd,
	"RigLogic5.RL5.Residency.TheAssetCompilingManagersPumpLeavesTheFramesReportToTheFrameEnd",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheAssetCompilingManagersPumpLeavesTheClaimsToTheFrameEnd::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Authored.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Authored.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Authored.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Asset.IsValid()))
	{
		return false;
	}
	const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
	const int32 RetryDelay = 5;
	const FSetByCode Retry(TEXT("a.RigLogic5.ResidencyRetryDelay"), RetryDelay);
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	Residency->KeepAlive(FRL5MeshLOD{0});
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, FPlatformTime::Seconds());
	TestTrue(TEXT("the frame's end behind the LOD reported issues the fetch and launches the task behind it"), Residency->HasTaskInFlight() && Held->NumHeld() > 0 && Held->NumFlushes == 1);
	// The frame's report, ahead of the task's end, so the pump takes the miss and no KeepAlive does.
	Residency->KeepAlive(FRL5MeshLOD{0});
	// The miss: reads the source answers Failed, which the task commits.
	Held->Release([](int32) { return EStatus::Failed; });
	TestTrue(TEXT("its reads failed, the task ends on its worker"), WaitUntil([&Residency]() { return Residency->IsTaskComplete(); }));

	AddExpectedErrorPlain(Asset->GetPathName() + TEXT(": the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	FAssetCompilingManager::Get().ProcessAsyncTasks(true);
	const double BehindThePump = FPlatformTime::Seconds();
	TestTrue(TEXT("the frame's pump takes the task's miss: no rig, Failed, nothing in flight"),
		!Residency->HasTaskInFlight() && !Residency->GetImage()->HasFetchInFlight() && !Residency->GetRig().Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Failed && Held->NumFlushes == 1);
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, BehindThePump + RetryDelay + 1.0);
	TestTrue(TEXT("the frame's end behind the retry delay counts the LOD reported in the frame and issues the fetch again"),
		Residency->HasTaskInFlight() && Held->NumHeld() > 0 && Held->NumFlushes == 2);
	Held->Release([](int32) { return EStatus::Done; });
	return true;
}

// A LOD reported is in use at the LOD reported, a negative one at 0 and CoarsestLOD as a key like any other; the finest in
// use is the smallest key reported within the eviction delay, a LOD not reported since lapsing past it alone.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAClaimsKeptAliveIsItsLODs,
	"RigLogic5.RL5.Residency.TheFinestLODInUseIsTheFinestReportedWithinTheEvictionDelay",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAClaimsKeptAliveIsItsLODs::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	FHeldResidency Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *Fixture.Residency;
	const double Past = Fixture.EvictionDelay + 0.25;
	Residency.KeepAlive(FRL5MeshLOD{3});
	const bool bIssued = FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && Residency.HasTaskInFlight() && Fixture.Held->NumHeld() > 0;
	TestTrue(TEXT("LOD 3 reported is in use at 3, and the frame's end issues the fetch"), bIssued && FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency) == 3);
	TestTrue(TEXT("not reported since, within the delay it is in use still"), !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + 1.0) && FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency) == 3);
	Residency.KeepAlive(FRL5MeshLOD{1});
	Residency.KeepAlive(FRL5MeshLOD{3});
	TestTrue(TEXT("LOD 1 reported beside it: the finest in use is 1"), !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + 1.0) && FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency) == 1);
	Residency.KeepAlive(FRL5MeshLOD{3});
	TestTrue(TEXT("LOD 1 not reported past the delay and 3 reported: 3"), !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + 1.0 + Past) && FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency) == 3);
	TestTrue(TEXT("nothing reported past the delay: none in use"), !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + 1.0 + 2.0 * Past) && FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency) == INDEX_NONE);
	Residency.KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	TestTrue(TEXT("the coarsest LOD is a key like any other"), !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + 1.0 + 2.0 * Past) && FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency) == FRL5Residency::CoarsestLOD);
	Residency.KeepAlive(FRL5MeshLOD{-2});
	TestTrue(TEXT("a negative LOD is reported as 0"), !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + 1.0 + 2.0 * Past) && FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency) == 0);
	TestTrue(TEXT("one fetch issued, held still"), Fixture.Held->NumFlushes == 1 && Residency.HasTaskInFlight() && !Residency.IsTaskComplete() && Fixture.Held->NumHeld() > 0);
	return true;
}

// A whole image's asset loaded, its package's load broadcast again, launches no task and makes no rig: its first report
// launches the task, whose rig a frame's end takes.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAWholeImagesLoadLaunchesNoTask,
	"RigLogic5.RL5.Residency.AWholeImagesLoadLaunchesNoTaskItsFirstClaimDoes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAWholeImagesLoadLaunchesNoTask::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	FStoredAsset Stored;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Authored.Image.IsValid()
		|| !Stored.Store(*this, TEXT("LoadLaunchesNothing"), Authored.Image->GetBytes(), [](UDNA3Asset&) {}, [](TArrayView<uint8>) {}))
	{
		return false;
	}
	FCoreUObjectDelegates::OnAssetLoaded.Broadcast(Stored.Asset);
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Stored.Asset);
	if (!TestTrue(TEXT("the load launched no task and made no rig, nothing reported"), Residency.IsValid() && !Residency->GetImage()->IsStreamed()
		&& !Residency->HasTaskInFlight() && !Residency->GetRig().Rig.IsValid()))
	{
		return false;
	}
	Residency->KeepAlive(FRL5MeshLOD{0});
	if (!TestTrue(TEXT("the first report launches the whole image's task"), Residency->HasTaskInFlight()))
	{
		return false;
	}
	Residency->WaitForTask();
	TestTrue(TEXT("and a frame's end takes its rig"), FRL5SharedRigsTestSeam::EndFrame(*Residency, Now) && Residency->GetRig().Rig.IsValid());
	return true;
}

// Assets whose whole image loads and no node binds cost no task. A report's task makes each rig, the tasks' summed wall time
// printed; a rig stands within the eviction delay behind the frame's end that takes it, its node gone, and is evicted behind it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnAssetNoNodeBindsCostsNoTask,
	"RigLogic5.RL5.Residency.AnAssetNoNodeBindsCostsNoTaskAndAClaimsRigIsEvicted",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnAssetNoNodeBindsCostsNoTask::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	static constexpr int32 NumAssets = 3;
	const double Now = 100.0;
	const double EvictionDelay = EvictionDelayInSeconds();
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Authored.Image.IsValid() || !TestTrue(TEXT("the eviction delay is longer than a second"), EvictionDelay > 1.0))
	{
		return false;
	}
	FStoredAsset Stored[NumAssets];
	TSharedPtr<FRL5Residency> Residencies[NumAssets];
	for (int32 Index = 0; Index < NumAssets; ++Index)
	{
		if (!Stored[Index].Store(*this, *FString::Printf(TEXT("NoNodeBinds%d"), Index), Authored.Image->GetBytes(), [](UDNA3Asset&) {}, [](TArrayView<uint8>) {}))
		{
			return false;
		}
		Residencies[Index] = Rigs->GetResidency(*Stored[Index].Asset);
		if (!TestTrue(*FString::Printf(TEXT("asset %d: its load launched no task"), Index), Residencies[Index].IsValid() && !Residencies[Index]->HasTaskInFlight()))
		{
			return false;
		}
	}
	double TaskSeconds = 0.0;
	for (int32 Index = 0; Index < NumAssets; ++Index)
	{
		FRL5Residency& Residency = *Residencies[Index];
		// The task a report launches, timed from its launch to its end.
		const double Launched = FPlatformTime::Seconds();
		Residencies[Index]->KeepAlive(FRL5MeshLOD{0});
		TestTrue(*FString::Printf(TEXT("asset %d: a report launches the task, which ends"), Index), Residency.HasTaskInFlight() && WaitUntil([&Residency]() { return Residency.IsTaskComplete(); }));
		TaskSeconds += FPlatformTime::Seconds() - Launched;
		TestTrue(*FString::Printf(TEXT("asset %d: the frame's end takes its rig"), Index), FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && Residency.GetRig().Rig.IsValid());
		TestTrue(*FString::Printf(TEXT("asset %d: the rig stands within the eviction delay"), Index), !FRL5SharedRigsTestSeam::EndFrame(Residency, Now + EvictionDelay * 0.5) && Residency.GetRig().Rig.IsValid());
		const bool bReleased = FRL5SharedRigsTestSeam::EndFrame(Residency, Now + EvictionDelay + 1.0);
		TestTrue(*FString::Printf(TEXT("asset %d: behind it no rig stands, Pending, no task launched"), Index),
			bReleased && !Residency.GetRig().Rig.IsValid() && Residency.GetRig().Fetch == ERL5ImageFetch::Pending && !Residency.HasTaskInFlight());
	}
	AddInfo(FString::Printf(TEXT("%d whole assets no node binds: %.3f ms of the tasks their first reports launch, launch to end in 1 ms polls, summed (lower is better)"), NumAssets, TaskSeconds * 1000.0));
	return true;
}

namespace UE::RL5Module::ResidencyTests
{
	// Whether Unit is of a type the rig's names are read from: the id tables of the objects they name and the mesh channels.
	// Spelled apart from the residency's list, as its oracle.
	inline bool IsReadByTheNames(const FUnitState& Unit)
	{
		return Unit.Type == dna3::units::jointIdTable || Unit.Type == dna3::units::meshIdTable || Unit.Type == dna3::units::blendShapeChannelIdTable
			|| Unit.Type == dna3::units::animatedMapIdTable || Unit.Type == dna3::units::rawControlIdTable || Unit.Type == dna3::units::meshRegionIdTable
			|| Unit.Type == dna3::units::meshBlendShapeChannelMapping;
	}

	// The chunks of the fragments of AssetId whose ids Arrival names (null: none), ascending, each once.
	inline TArray<n2io::UnitId> NamedChunksOf(const FRL5ResidencyUpdate* Arrival, uint32 AssetId)
	{
		TArray<n2io::UnitId> Chunks;
		if (Arrival == nullptr)
		{
			return Chunks;
		}
		for (const FRL5Reserving& Each : Arrival->Reservations)
		{
			for (const rl5::CompilationId& Id : Each.Ids)
			{
				if (static_cast<uint32>(Id.assetId) == AssetId)
				{
					Chunks.AddUnique(Id.unitId);
				}
			}
		}
		Chunks.Sort();
		return Chunks;
	}

	// Whether a window holds Unit: an inline unit, or one of the rig's set DNA3's LOD filter keeps over its fragment's own
	// LODs from FirstLOD to its last, or an id table the rig assigns slots from at a chunk its fragment states no LOD at,
	// which a rig lays out at its coarsest LOD, so every window keeps it. MAX_uint32: its Singletons and those id tables.
	// HeldFirstLOD set: an arrival into a rig holding the same window from that LOD, unloaded behind its take: of those, the
	// Partitioned units that window does not keep and the units the names are read from, no Singleton's. Unset: a first
	// use, or an arrival behind a take that held the unload off.
	inline bool IsHeldByTheWindow(const FDNA3LockedImage& LockedImage, const FUnitState& Unit, uint32 FirstLOD, TOptional<uint32> HeldFirstLOD)
	{
		pma::MemoryResource* Scratch = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
		const dna3::Fragment* Fragment = LockedImage.GetDNA().find(Unit.AssetId, Unit.FragmentId);
		const n2io::UnitRangeQuery Query(Unit.Type, Unit.Version, Unit.Id, Unit.Id, Unit.AssetId, Unit.FragmentId);
		const dna3::filters::LODFilter Window(FirstLOD, MAX_uint32, nullptr, Scratch);
		const dna3::filters::LODFilter HeldWindow(HeldFirstLOD.Get(MAX_uint32), MAX_uint32, nullptr, Scratch);
		const dna3::LODSets Sets = Fragment != nullptr ? dna3::LODSets(Fragment->descriptor()) : dna3::LODSets();
		dna3::LODSet Set{};
		Sets.setOf(Unit.Id, &Set);
		// RigLogic 5's id tables: the twelve its rig assigns slots from.
		const bool bIdTable = Unit.Type == dna3::units::rawControlIdTable || Unit.Type == dna3::units::guiControlIdTable || Unit.Type == dna3::units::psdControlIdTable
			|| Unit.Type == dna3::units::mlControlIdTable || Unit.Type == dna3::units::rbfControlIdTable || Unit.Type == dna3::units::extensionControlIdTable
			|| Unit.Type == dna3::units::jointIdTable || Unit.Type == dna3::units::blendShapeChannelIdTable || Unit.Type == dna3::units::animatedMapIdTable
			|| Unit.Type == dna3::units::meshRegionIdTable || Unit.Type == dna3::units::meshIdTable || Unit.Type == dna3::units::mlOperationIdTable;
		const bool bAtTheCoarsest = bIdTable && static_cast<std::size_t>(Unit.Id) < Sets.numChunks() && Set.span.first > Set.span.last;
		const auto Keeps = [Fragment, &Query, bAtTheCoarsest](const dna3::filters::LODFilter& Filter)
		{
			return bAtTheCoarsest || dna3::filters::evaluate(&Filter, Fragment, Query) == dna3::filters::Outcome::Kept;
		};
		// Of the image's stored entry, apart from the declaration the residency's filter is asked under.
		const n2io::Unit Stored = Fragment != nullptr ? Fragment->unit(Unit.Type, Unit.Id) : n2io::Unit();
		const bool bSingleton = Stored && (Stored.flags() & n2io::flags::Partitioned) == 0u;
		const bool bArrives = !HeldFirstLOD.IsSet() || IsReadByTheNames(Unit) || (!bSingleton && !Keeps(HeldWindow));
		return FDNA3ImageTestSeam::IsInlineUnit(Unit.Type) || (IsOfTheRigsSet(Unit) && Keeps(Window) && bArrives);
	}

	// Whether the locked image holds the units the window of each fragment holds, by FirstLODOf and HeldFirstLODOf of its
	// asset and fragment, and no other.
	template <typename TLocked>
	bool HoldsTheWindowAlone(const TLocked& Locked, TFunctionRef<uint32(uint32 AssetId, uint32 FragmentId)> FirstLODOf, TFunctionRef<TOptional<uint32>(uint32 AssetId, uint32 FragmentId)> HeldFirstLODOf)
	{
		const FDNA3LockedImage* LockedImage = LockedImageOf(Locked);
		if (LockedImage == nullptr)
		{
			return false;
		}
		bool bAlone = true;
		for (const FUnitState& Unit : UnitsOf(Locked))
		{
			const uint32 AssetId = static_cast<uint32>(Unit.AssetId);
			const uint32 FragmentId = static_cast<uint32>(Unit.FragmentId);
			const bool bHeld = IsHeldByTheWindow(*LockedImage, Unit, FirstLODOf(AssetId, FragmentId), HeldFirstLODOf(AssetId, FragmentId));
			bAlone &= Unit.Status == (bHeld ? n2io::UnitStatus::Ready : n2io::UnitStatus::Unfetched);
		}
		return bAlone;
	}

	// Of each fragment of the locked image, as "fragment F from L": the first of its own LODs 0 to MaxLOD whose window, a
	// first use's, holds its units alone; "from none" where none does. The figures a failed window expectation states.
	template <typename TLocked>
	FString DescribeTheWindowsHeld(const TLocked& Locked, uint32 MaxLOD)
	{
		const FDNA3LockedImage* LockedImage = LockedImageOf(Locked);
		if (LockedImage == nullptr)
		{
			return TEXT("no locked image");
		}
		const TArray<FUnitState> Units = UnitsOf(Locked);
		TArray<uint32> FragmentIds;
		for (const FUnitState& Unit : Units)
		{
			FragmentIds.AddUnique(static_cast<uint32>(Unit.FragmentId));
		}
		FragmentIds.Sort();
		FString Described;
		for (const uint32 FragmentId : FragmentIds)
		{
			FString From(TEXT("none"));
			for (uint32 LOD = 0; LOD <= MaxLOD; ++LOD)
			{
				bool bAlone = true;
				for (const FUnitState& Unit : Units)
				{
					if (static_cast<uint32>(Unit.FragmentId) == FragmentId)
					{
						bAlone &= Unit.Status == (IsHeldByTheWindow(*LockedImage, Unit, LOD, TOptional<uint32>()) ? n2io::UnitStatus::Ready : n2io::UnitStatus::Unfetched);
					}
				}
				if (bAlone)
				{
					From = FString::Printf(TEXT("%u"), LOD);
					break;
				}
			}
			Described += FString::Printf(TEXT("%sfragment %u from %s"), Described.IsEmpty() ? TEXT("") : TEXT(", "), FragmentId, *From);
		}
		return Described;
	}

	// Whether a read Held holds reaches a unit of the rig's set the window from FirstLOD holds, Bytes the image Held serves:
	// read while a fetch is in flight, which no locked image may be taken under, so asked under the LOD sets of a whole
	// image of Bytes.
	inline bool ReadsTheWindow(const FHeldByteSource& Held, TConstArrayView<uint8> Bytes, uint32 FirstLOD)
	{
		const dna3::filters::LODFilter Window(FirstLOD, MAX_uint32, nullptr, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		const TSharedPtr<FDNA3Image> Whole = FDNA3ImageTestSeam::Load(TArray<uint8>(Bytes)).Image;
		if (!Whole.IsValid())
		{
			return false;
		}
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedWhole = Whole->TryLock();
		bool bReads = false;
		for (const FUnitExtent& Extent : ExtentsOf(Bytes))
		{
			FUnitState Unit;
			Unit.Type = Extent.Entry.type;
			bReads |= IsOfTheRigsSet(Unit) && dna3::filters::evaluate(&Window, LockedWhole->GetDNA().find(Extent.Entry.assetId, Extent.Entry.fragmentId), n2io::UnitRangeQuery(Extent.Entry.type, Extent.Entry.version, Extent.Entry.id, Extent.Entry.id, Extent.Entry.assetId, Extent.Entry.fragmentId)) == dna3::filters::Outcome::Kept
				&& Held.HoldsAReadInto(Extent.Offset, static_cast<uint64>(Extent.Entry.size));
		}
		return bReads;
	}

	// How many reads Held's record holds into each of Extents.
	inline TArray<int32> ReadsIntoEachOf(const FHeldByteSource& Held, TConstArrayView<FUnitExtent> Extents)
	{
		TArray<int32> Reads;
		for (const FUnitExtent& Extent : Extents)
		{
			Reads.Add(Held.NumReadsInto(Extent.Offset, static_cast<uint64>(Extent.Entry.size)));
		}
		return Reads;
	}

	// Whether a read Held holds reaches each of Extents: the unit set of the fetch in flight.
	inline TArray<bool> UnitsHeldBy(const FHeldByteSource& Held, TConstArrayView<FUnitExtent> Extents)
	{
		TArray<bool> Units;
		for (const FUnitExtent& Extent : Extents)
		{
			Units.Add(Held.HoldsAReadInto(Extent.Offset, static_cast<uint64>(Extent.Entry.size)));
		}
		return Units;
	}

	// The bytes of the units of the rig's set past the inline data the locked image holds, and of all of them.
	inline TPair<uint64, uint64> RigsSetBytes(const FDNA3LockedImage& LockedImage)
	{
		TPair<uint64, uint64> Bytes(0u, 0u);
		for (const FUnitState& Unit : UnitsOf(LockedImage))
		{
			if (IsOfTheRigsSet(Unit))
			{
				Bytes.Key += Unit.Status == n2io::UnitStatus::Ready ? Unit.Size : 0u;
				Bytes.Value += Unit.Size;
			}
		}
		return Bytes;
	}

	// A residency over the authored rig of NumLODs - every object at LOD 0, a LOD past it holding none - streamed from a
	// byte source that holds its reads back, its rig made at the coarsest LOD: its node not yet rendered.
	// bFinerLODBeforeTheTake: the node reports LOD 0 behind the first use's launch and ahead of its
	// take, which it holds the unload off at: the take's Advance issues its arrival's fetch, the residency Reading at the
	// report that turned the node finer. bIssuesOnAWorker: every fetch of the residency issued on a worker, as in a cooked
	// game, and waited for wherever the test reads what the byte source recorded.
	struct FCoarseRig
	{
		bool Build(FAutomationTestBase& Test, TSharedPtr<FDNA3Image> Whole = nullptr, bool bFinerLODBeforeTheTake = false, uint32 NumLODs = 2u, const TSharedPtr<FDNA3MemoryResources>& MemoryResources = nullptr, bool bIssuesOnAWorker = false)
		{
			Authored = AuthorRig(Test, NumLODs);
			Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
			if (!Test.TestNotNull(TEXT("the shared rigs"), Rigs) || !Authored.Image.IsValid() || !Fixture.Build(Test, Whole.IsValid() ? Whole : Authored.Image, n2io::PersistentId(), MemoryResources))
			{
				return false;
			}
			FrameEnd = FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs);
			if (!Test.TestTrue(TEXT("outside every world's tick a frame end is made"), FrameEnd.IsSet()))
			{
				return false;
			}
			FRL5Residency& Residency = *Fixture.Residency;
			if (bIssuesOnAWorker)
			{
				FRL5SharedRigsTestSeam::IssueOnAWorker(Residency);
			}
			KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
			const bool bAdvanced = FRL5SharedRigsTestSeam::EndFrame(Residency, Now, FrameEnd.GetPtrOrNull());
			FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
			const bool bIssued = bAdvanced && Residency.HasTaskInFlight() && Fixture.Held->NumHeld() > 0;
			// Reported while the task is out: a report behind its end would take it there, at no frame's end.
			if (bFinerLODBeforeTheTake)
			{
				KeepTheFinestLODAlive();
			}
			Fixture.Held->Release([](int32) { return EStatus::Done; });
			// The first use's task, launched behind its fetch, runs at the reads' landing, then is taken, each task polled
			// alone: a wait may run it, and its unload, on the game thread.
			const auto Ended = [&Residency]() { return Residency.IsTaskComplete(); };
			const bool bTheCoarsestWindow = WaitUntil(Ended) && HoldsTheWindowAlone(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency), [NumLODs](uint32, uint32) { return NumLODs - 1u; }, [](uint32, uint32) { return TOptional<uint32>(); });
			FRL5SharedRigsTestSeam::EndFrame(Residency, Now, FrameEnd.GetPtrOrNull());
			FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
			Shared = Fixture.GetRig().Rig;
			// The take launches the task that unloads alone, holding the locked image, and the frame's end behind it takes it;
			// where a finer LOD holds the unload off, the take's Advance issues the arrival's fetch and launches its gate
			// behind it, which reads what LOD 0 adds and no unit of the coarsest window: its reads held, an unload reads none.
			const bool bUnloadLaunched = Residency.HasTaskInFlight() && Fixture.Held->NumHeld() == 0;
			const bool bUnloadTaken = bUnloadLaunched && WaitUntil(Ended) && FRL5SharedRigsTestSeam::EndFrame(Residency, Now, FrameEnd.GetPtrOrNull()) && !Residency.HasTaskInFlight();
			const bool bBehindTheTake = bFinerLODBeforeTheTake
				? Residency.HasTaskInFlight() && !Residency.IsTaskComplete() && Fixture.Held->NumHeld() > 0 && ReadsTheWindow(*Fixture.Held, Authored.Image->GetBytes(), 0u) && !ReadsTheWindow(*Fixture.Held, Authored.Image->GetBytes(), NumLODs - 1u)
				: bUnloadTaken && HoldsTheInlineUnitsAlone(Fixture.Image->TryLock());
			return Test.TestTrue(TEXT("the coarsest LOD reported fetches the units of the last LOD and the Singletons alone, the rig is made whole from it, and the take launches the task that unloads them unless a finer LOD in use at the take holds them, the take's frame end issuing that claim's arrival's fetch"),
				bIssued && bTheCoarsestWindow && Shared.IsValid() && Shared->GetFirstLOD().Value == NumLODs - 1u && bBehindTheTake);
		}

		// The node at LOD 0, reported for the frame's end.
		void KeepTheFinestLODAlive()
		{
			KeepAlive(FRL5MeshLOD{0});
			FRL5SharedRigsTestSeam::WaitForTheIssue(*Fixture.Residency);
		}

		// The node's report at MeshLOD, as its Bind makes it at an update.
		void KeepAlive(FRL5MeshLOD MeshLOD)
		{
			NodeLOD = MeshLOD.Value;
			KeepAlive();
		}

		// The node's report of its LOD in this frame; none once it is gone.
		void KeepAlive()
		{
			if (NodeLOD != INDEX_NONE)
			{
				Fixture.Residency->KeepAlive(FRL5MeshLOD{NodeLOD});
			}
		}

		// The ends of engine frames at NowSeconds, as far as they go with no read to wait for: a task behind reads the
		// source holds is not waited for.
		void EndFrames(double NowSeconds)
		{
			Fixture.EndFrames(NowSeconds, FrameEnd.GetPtrOrNull());
		}

		// EndFrames with each task waited for by polling alone: a wait may run the task on the waiting thread.
		void EndFramesPolling(double NowSeconds)
		{
			FRL5Residency& Residency = *Fixture.Residency;
			FFrameEndPump Pump;
			do
			{
				WaitForTheTask();
			}
			while (Pump.GoesOn(FRL5SharedRigsTestSeam::EndFrame(Residency, NowSeconds, FrameEnd.GetPtrOrNull())));
		}

		// The end of frame Frame, FrameSeconds behind Now each, its task waited for by polling alone; whether it moved.
		bool EndFrameAt(int32 Frame)
		{
			WaitForTheTask();
			return FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, Now + Frame * FrameSeconds, FrameEnd.GetPtrOrNull());
		}

		// The task in flight polled to its end, but one behind reads the source holds.
		void WaitForTheTask()
		{
			FRL5Residency& Residency = *Fixture.Residency;
			FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
			if (Fixture.Held->NumHeld() == 0)
			{
				WaitUntil([&Residency]() { return !Residency.HasTaskInFlight() || Residency.IsTaskComplete(); });
			}
		}

		// The finest LOD reported - its window's fetch issued and its gate launched behind it at its report, no
		// frame's end waited for -, landed, and its arrival driven by the one frame's end that takes the gate to its plan
		// linked on the task, the task ended and not yet taken: the next frame's end schedules it.
		bool LinkTheFinestLOD(FAutomationTestBase& Test)
		{
			FRL5Residency& Residency = *Fixture.Residency;
			KeepTheFinestLODAlive();
			const bool bIssued = Residency.HasTaskInFlight() && Fixture.Held->NumHeld() > 0;
			Fixture.Held->Release([](int32) { return EStatus::Done; });
			const auto Ended = [&Residency]() { return Residency.IsTaskComplete(); };
			const bool bGated = bIssued && WaitUntil(Ended);
			// The task the first use's take launched unloaded the coarser LOD's units and the Singletons: no finer LOD
			// was in use at that take, and the rig holds them from LOD 1.
			const bool bTheWindow = bGated && HoldsTheWindowAlone(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency), [](uint32, uint32) { return 0u; }, [](uint32, uint32) { return TOptional<uint32>(1u); });
			const bool bLinked = bGated && FRL5SharedRigsTestSeam::EndFrame(Residency, Now, FrameEnd.GetPtrOrNull()) && WaitUntil(Ended);
			return Test.TestTrue(TEXT("the finer LOD's window from LOD 0 fetches at its report what LOD 0 adds and the units the names are read from, gated behind its landing and reserved at one frame's end, and its plan linked on the task"), bTheWindow && bLinked && Shared->GetFirstLOD().Value == 1u);
		}

		const double Now = 100.0;
		// A power of two: every frame end's time is exact, and sixteen of them stay within the eviction delay.
		const double FrameSeconds = 1.0 / 64.0;
		FAuthoredRig Authored;
		URL5SharedRigs* Rigs = nullptr;
		FHeldResidency Fixture;
		TOptional<FRL5FrameEnd> FrameEnd;
		// The LOD the fixture's node reports, INDEX_NONE once the node is gone.
		int32 NodeLOD = INDEX_NONE;
		TSharedPtr<FRL5SharedRig> Shared;
	};

	// The rig of a whole image as the residency's task creates it from every unit, under Composition.
	inline TSharedPtr<FRL5RigLogic> CreateWholeRig(const FDNA3Image& Image, n2io::PersistentId Composition = n2io::PersistentId())
	{
		FRL5Configuration Configuration;
		Configuration.FloatingPointType = FRL5Configuration(n2io::PersistentId(), nullptr).FloatingPointType;
		Configuration.Composition = Composition;
		return ValueOrNull(FRL5RigLogic::Create(Image.TryLock(), Configuration));
	}

	// The running platform's configuration under Composition as this machine runs it: a dump states a set, never Any.
	inline FRL5Configuration RunningConfiguration(n2io::PersistentId Composition = n2io::PersistentId())
	{
		return FRL5Configuration(Composition, nullptr).Resolved();
	}

	// The image a cook writes of Source under Configuration, its compiled units dumped; null, with the refusal added, where
	// the dump writes none.
	inline TSharedPtr<FDNA3Image> DumpedImage(FAutomationTestBase& Test, const FDNA3Image& Source, const FRL5Configuration& Configuration)
	{
		FDNA3CookedImage Cooked = FRL5RigLogic::DumpCompiledUnits(Source.GetBytes(), Configuration, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		if (Cooked.Bytes.IsEmpty())
		{
			Test.AddError(FString::Printf(TEXT("the dump of compiled units writes none: %s"), *Cooked.Message));
			return nullptr;
		}
		const TSharedPtr<FDNA3Image> Dumped = FDNA3ImageTestSeam::Load(MoveTemp(Cooked.Bytes)).Image;
		Test.TestTrue(TEXT("the dumped image passes the load gates"), Dumped.IsValid());
		return Dumped;
	}

	// A residency over the composed character - its member paired with MemberLODs and, where they are given, with
	// SecondMemberLODs under a second composition - streamed from a byte source that holds its reads back, the image
	// as its asset's load hands it out, the composition's table among its inline units, its rig made at the coarsest
	// LOD by one fetch: the composing asset's units from LOD 1 and the member's window from the LOD the composition
	// pairs with the character's last.
	struct FComposedCoarseRig
	{
		bool Build(FAutomationTestBase& Test, TConstArrayView<n2io::UnitId> MemberLODs = FComposedRig::MemberLODs, TConstArrayView<n2io::UnitId> SecondMemberLODs = TConstArrayView<n2io::UnitId>())
		{
			Whole = AuthorComposedRig(Test, FComposedRig::Composing | FComposedRig::Member, FComposedRig::MemberUnit, MemberLODs, nullptr, SecondMemberLODs);
			Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
			if (!Test.TestNotNull(TEXT("the shared rigs"), Rigs) || !Whole.Image.IsValid() || !Fixture.Build(Test, Whole.Image, Whole.Composition))
			{
				return false;
			}
			FrameEnd = FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs);
			if (!Test.TestTrue(TEXT("outside every world's tick a frame end is made"), FrameEnd.IsSet()))
			{
				return false;
			}
			const uint32 MemberFirstLOD = MemberLODs[FComposedRig::NumLODs - 1];
			FRL5Residency& Residency = *Fixture.Residency;
			FHeldByteSource& Held = *Fixture.Held;
			const int32 NumFlushes = Held.NumFlushes;
			KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
			const bool bIssued = FRL5SharedRigsTestSeam::EndFrame(Residency, Now, FrameEnd.GetPtrOrNull()) && Residency.HasTaskInFlight() && Fixture.Image->HasFetchInFlight() && Held.NumFlushes == NumFlushes + 1;
			Held.Release([](int32) { return EStatus::Done; });
			// The window read through the locked image its ended task hands back, ahead of the take.
			const bool bTheWindow = bIssued && Fixture.TaskEnds()
				&& HoldsTheWindowAlone(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency), [MemberFirstLOD](uint32 Asset, uint32) { return Asset == 1u ? 1u : MemberFirstLOD; }, [](uint32, uint32) { return TOptional<uint32>(); });
			if (bTheWindow)
			{
				Fetched = RigsSetBytes(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency));
			}
			// Taken: no finer LOD is in use at the take, which launches the task that unloads alone, taken at the frame's
			// end behind it.
			FRL5SharedRigsTestSeam::EndFrame(Residency, Now, FrameEnd.GetPtrOrNull());
			Shared = Fixture.GetRig().Rig;
			const bool bUnloadLaunched = Residency.HasTaskInFlight();
			Residency.WaitForTask();
			const bool bUnloadTaken = bUnloadLaunched && FRL5SharedRigsTestSeam::EndFrame(Residency, Now, FrameEnd.GetPtrOrNull()) && !Residency.HasTaskInFlight();
			const rl5::Result RigResult = Residency.GetRig().Result;
			const ERL5ImageFetch Fetch = Residency.GetRig().Fetch;
			// Each step its own verdict, so a refusal names the first frame's end the history leaves.
			Test.TestTrue(TEXT("the coarsest LOD's frame end issues one fetch and launches its task behind it"), bIssued);
			Test.TestTrue(TEXT("its landing holds the composing asset's units from LOD 1 and the member's window from the LOD the composition pairs with the last alone"), bTheWindow);
			Test.TestTrue(*FString::Printf(TEXT("the take behind it makes the rig whole from LOD 1 by that one fetch (the rig's result: %s; the fetch state: %d; fetches: %d)"), *UE::RL5Module::Private::DescribeResult(RigResult), static_cast<int32>(Fetch), Held.NumFlushes - NumFlushes),
				Shared.IsValid() && Shared->GetFirstLOD().Value == 1u && Held.NumFlushes == NumFlushes + 1);
			Test.TestTrue(TEXT("that take launches the task that unloads, taken at the frame's end behind it"), bUnloadTaken);
			return Test.TestTrue(TEXT("the coarsest LOD reported of a composed character fetches, once, the composing asset's units from LOD 1 and the member's units from the LOD the composition pairs with the last; the rig is made whole from LOD 1, and the take launches the task that unloads them"),
				bIssued && bTheWindow && Shared.IsValid() && Shared->GetFirstLOD().Value == 1u && Held.NumFlushes == NumFlushes + 1
				&& bUnloadTaken && HoldsTheInlineUnitsAlone(Fixture.Image->TryLock()));
		}

		// The node at LOD 0, reported for the frame's end.
		void KeepTheFinestLODAlive()
		{
			KeepAlive(FRL5MeshLOD{0});
			FRL5SharedRigsTestSeam::WaitForTheIssue(*Fixture.Residency);
		}

		// The node's report at MeshLOD, as its Bind makes it at an update.
		void KeepAlive(FRL5MeshLOD MeshLOD)
		{
			NodeLOD = MeshLOD.Value;
			KeepAlive();
		}

		// The node's report of its LOD in this frame; none once it is gone.
		void KeepAlive()
		{
			if (NodeLOD != INDEX_NONE)
			{
				Fixture.Residency->KeepAlive(FRL5MeshLOD{NodeLOD});
			}
		}

		// The ends of engine frames at NowSeconds, as far as they go with no read to wait for: a task behind reads the
		// source holds is not waited for.
		void EndFrames(double NowSeconds)
		{
			Fixture.EndFrames(NowSeconds, FrameEnd.GetPtrOrNull());
		}

		const double Now = 100.0;
		FComposedRig Whole;
		URL5SharedRigs* Rigs = nullptr;
		FHeldResidency Fixture;
		TOptional<FRL5FrameEnd> FrameEnd;
		// The LOD the fixture's node reports, INDEX_NONE once the node is gone.
		int32 NodeLOD = INDEX_NONE;
		TSharedPtr<FRL5SharedRig> Shared;
		// The bytes of the rig's set the window fetched, and of all of it.
		TPair<uint64, uint64> Fetched;
	};
}

// A LOD in use finer than the rig's first LOD fetches what the window from that LOD adds to the rig's - its units and
// the units the names are read from, no Singleton's - and nothing else, issues one fetch at the report that
// turns it finer whatever the reports behind it, and its units arrive into THE SAME rig: behind the gate the landing runs
// and the frame ends of the reserve, the compile, amends and mappings, the schedule and publish, the rig is whole from
// LOD 0 and evaluates each object at each LOD as a rig created from every unit does.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAFinerClaimAddsItsLODsToTheSameRig,
	"RigLogic5.RL5.Residency.AFinerClaimAddsItsLODsToTheSameRig",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAFinerClaimAddsItsLODsToTheSameRig::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	const rl5::RigLogic* Library = &On.Shared->GetRigLogic().GetLibraryRig();
	// A rig whose configuration names no GUI mapping holds no GUIToRaw module, and its reserve refuses that unit type.
	const pma::ScopedPtr<rl5::Modules> Builtins{rl5::Modules::builtins(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch))};
	const TConstArrayView<rl5::UnitType> UnitTypes = On.Shared->GetRigLogic().GetUnitTypes();
	TestTrue(TEXT("the rig names no GUI mapping"), Library->configuration().guiMapping == n2io::PersistentId());
	TestTrue(TEXT("its arrival names every built-in's unit type but GUIToRaw's"),
		UnitTypes.Num() + 1 == static_cast<int32>(Builtins->length()) && !UnitTypes.Contains(rl5::modules::GUIToRaw::unitType()));
	{
		FRL5RigLogic* const Changed = FRL5SharedRigsTestSeam::GetRigLogic(Residency, On.FrameEnd.GetValue());
		const pma::ScopedPtr<rl5::Reservation> Reservation = pma::makeScoped<rl5::Reservation>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedAuthored = On.Authored.Image->TryLock();
		const dna3::Fragment& Fragment = *LockedAuthored->GetDNA().fragments()[0];
		const rl5::CompilationId GUIToRawId{Fragment.assetId(), Fragment.fragmentId(), 0u, rl5::modules::GUIToRaw::unitType()};
		TestTrue(TEXT("a reserve naming GUIToRaw's unit type is refused UnknownUnitType, assigning nothing"),
			Changed != nullptr && Changed->Reserve(Fragment, TConstArrayView<rl5::CompilationId>(&GUIToRawId, 1), Reservation.get()).status == rl5::Status::UnknownUnitType);
	}
	const int32 NumFlushes = Held.NumFlushes;

	On.KeepTheFinestLODAlive();
	const bool bIssued = Residency.HasTaskInFlight() && !Residency.IsTaskComplete() && Held.NumFlushes == NumFlushes + 1;
	On.Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
	On.Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
	TestTrue(TEXT("the report that turns a node finer issues one fetch, and the frame's end behind it with two more reports issues none"),
		bIssued && !FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()) && Held.NumFlushes == NumFlushes + 1);
	Held.Release([](int32) { return EStatus::Done; });
	TestTrue(TEXT("behind the arrival's fetch, counted through the locked image its ended gate hands back, what the window from LOD 0 adds to the rig's from LOD 1 is resident - LOD 0's units and the units the names are read from over the whole window - and no other past the inline data: not the coarser LOD's, nor the Singletons' the task the first use's take launched unloaded"),
		On.Fixture.TaskEnds() && HoldsTheWindowAlone(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency), [](uint32, uint32) { return 0u; }, [](uint32, uint32) { return TOptional<uint32>(1u); }));
	On.EndFrames(On.Now);

	const TSharedPtr<FRL5SharedRig> Arrived = On.Fixture.GetRig().Rig;
	if (!TestTrue(TEXT("behind the arrival's frame ends THE SAME rig stands, whole from LOD 0 by the library's own answer"),
		Arrived == On.Shared && &Arrived->GetRigLogic().GetLibraryRig() == Library && Arrived->GetFirstLOD().Value == 0u && Library->resident(0u)))
	{
		return false;
	}
	const TSharedPtr<FRL5RigLogic> Whole = CreateWholeRig(*On.Authored.Image);
	if (!TestTrue(TEXT("a rig created from every unit"), Whole.IsValid()))
	{
		return false;
	}
	for (uint32 LOD = 0; LOD < 2u; ++LOD)
	{
		TestTrue(*FString::Printf(TEXT("at LOD %u every object's outputs are, bit for bit, the whole rig's"), LOD),
			AreTheSameValues(OutputsByIdAt(Arrived->GetRigLogic(), On.Authored, LOD), OutputsByIdAt(*Whole, On.Authored, LOD)));
	}
	TestTrue(TEXT("behind the publish the units past the inline data are unloaded"), HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock()));
	return true;
}

// A rig streamed coarsest first fetches each finer LOD's arrival by chunk: over a rig of three LODs whose objects stand at
// chunk 2 and one joint each at chunks 1 and 0, the arrival of LOD 1 and then of LOD 0, each behind a take that unloaded,
// read, counted by the byte source, exactly the units of the rig's set at the chunks the window from its LOD adds to the
// rig's and the units the names are read from over that window - no Singleton's: the rig keeps what a compile reads of
// them; fewer units and fewer bytes than the window from its LOD, which an arrival re-reading every coarser chunk reads -,
// and from the first use on no unit is read twice but one the names are read from. Behind the last the rig's names - each table, the root joints, the mesh channels and the active
// meshes of each LOD - are those of the whole image, and its values at each LOD by object id are, bit for bit, those of a
// rig created from every unit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnArrivalFetchesItsOwnChunks,
	"RigLogic5.RL5.Residency.AnArrivalFetchesItsOwnChunksAndTheNamesUnitsAndTheRigIsTheWholeLoads",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnArrivalFetchesItsOwnChunks::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	constexpr uint32 NumLODs = 3u;
	FAuthoredRig Authored;
	n2io::PersistentId FineJoints[2];
	{
		auto Fragment = AuthorRigFragment(Authored, 1u, 0u, NumLODs, 2u, TEXT(""));
		FineJoints[1] = AuthorJointUnderTheRoot(*Fragment, Authored, 1u, TEXT("lod1_joint"));
		FineJoints[0] = AuthorJointUnderTheRoot(*Fragment, Authored, 0u, TEXT("lod0_joint"));
		Authored.Image = ToImage(*this, MoveTemp(Fragment));
	}
	FCoarseRig On;
	if (!Authored.Image.IsValid() || !On.Build(*this, Authored.Image, false, NumLODs))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	// Of each unit of the image: of the rig's set, read by the names, a Singleton's (its stored entry's), kept by the window
	// from each LOD; read ahead of none.
	const TArray<FUnitExtent> Extents = ExtentsOf(Authored.Image->GetBytes());
	TArray<bool> OfTheSet;
	TArray<bool> ReadByTheNames;
	TArray<bool> OfASingleton;
	TArray<TArray<bool>> KeptFrom;
	{
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedWhole = Authored.Image->TryLock();
		for (const FUnitExtent& Extent : Extents)
		{
			FUnitState Unit;
			Unit.Type = Extent.Entry.type;
			OfTheSet.Add(IsOfTheRigsSet(Unit));
			ReadByTheNames.Add(IsReadByTheNames(Unit));
			OfASingleton.Add((Extent.Entry.flags & n2io::flags::Partitioned) == 0u);
			TArray<bool>& Kept = KeptFrom.AddDefaulted_GetRef();
			for (uint32 LOD = 0; LOD < NumLODs; ++LOD)
			{
				const dna3::filters::LODFilter Window(LOD, MAX_uint32, nullptr, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
				Kept.Add(dna3::filters::evaluate(&Window, LockedWhole->GetDNA().find(Extent.Entry.assetId, Extent.Entry.fragmentId), n2io::UnitRangeQuery(Extent.Entry.type, Extent.Entry.version, Extent.Entry.id, Extent.Entry.id, Extent.Entry.assetId, Extent.Entry.fragmentId)) == dna3::filters::Outcome::Kept);
			}
		}
	}
	const auto ReadsIntoEachUnit = [&Extents, &Held]()
	{
		return ReadsIntoEachOf(Held, Extents);
	};
	// The mesh LOD reported, of FRL5MeshLOD's type; unlimited, it is the rig LOD it arrives at.
	for (int32 LOD = static_cast<int32>(NumLODs) - 1; LOD-- > 0;)
	{
		const TArray<int32> Ahead = ReadsIntoEachUnit();
		const FRL5Residency::FStepRecord RecordAhead = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
		On.KeepAlive(FRL5MeshLOD{LOD});
		FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
		Held.Release([](int32) { return EStatus::Done; });
		On.EndFramesPolling(On.Now);
		const TArray<int32> Behind = ReadsIntoEachUnit();
		// The arrival's units and bytes as its fetch counted them, the one figure; the reads counted by the byte source are
		// the oracle it is held to.
		const FRL5Residency::FStepRecord& RecordBehind = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
		const uint32 NumUnits = RecordBehind.NumUnitsFetched - RecordAhead.NumUnitsFetched;
		const uint64 NumBytes = RecordBehind.NumBytesFetched - RecordAhead.NumBytesFetched;
		bool bTheChunksAndTheNamesUnits = true;
		bool bNoSingletonRead = true;
		uint32 NumUnitsRead = 0;
		uint64 NumBytesRead = 0;
		uint32 NumWindowUnits = 0;
		uint64 NumWindowBytes = 0;
		for (int32 Index = 0; Index < Extents.Num(); ++Index)
		{
			const bool bInTheWindow = OfTheSet[Index] && KeptFrom[Index][LOD];
			const bool bArrives = bInTheWindow && (ReadByTheNames[Index] || (!OfASingleton[Index] && !KeptFrom[Index][LOD + 1]));
			bTheChunksAndTheNamesUnits &= Behind[Index] - Ahead[Index] == (bArrives ? 1 : 0);
			bNoSingletonRead &= !OfASingleton[Index] || Behind[Index] == Ahead[Index];
			NumUnitsRead += Behind[Index] > Ahead[Index] ? 1u : 0u;
			NumBytesRead += Behind[Index] > Ahead[Index] ? static_cast<uint64>(Extents[Index].Entry.size) : 0u;
			NumWindowUnits += bInTheWindow ? 1u : 0u;
			NumWindowBytes += bInTheWindow ? static_cast<uint64>(Extents[Index].Entry.size) : 0u;
		}
		AddInfo(FString::Printf(TEXT("the arrival of LOD %d reads %u units, %llu bytes; re-reading every coarser chunk, the window from LOD %d, %u units, %llu bytes (lower is better)"), LOD, NumUnits, NumBytes, LOD, NumWindowUnits, NumWindowBytes));
		TestTrue(*FString::Printf(TEXT("the arrival of LOD %d stands in the same rig, whole from LOD %d"), LOD, LOD),
			On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == static_cast<uint32>(LOD) && HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock()));
		TestTrue(*FString::Printf(TEXT("the arrival of LOD %d reads, once each, the units of the rig's set at the chunks its window adds and the units the names are read from over that window, and no other"), LOD),
			bTheChunksAndTheNamesUnits && NumUnits > 0u);
		TestTrue(*FString::Printf(TEXT("the arrival of LOD %d reads no Singleton's unit"), LOD), bNoSingletonRead);
		TestTrue(*FString::Printf(TEXT("the arrival of LOD %d records the units and bytes the byte source read (%u units, %llu bytes)"), LOD, NumUnitsRead, NumBytesRead),
			NumUnits == NumUnitsRead && NumBytes == NumBytesRead);
		TestTrue(*FString::Printf(TEXT("the arrival of LOD %d reads fewer units and fewer bytes than the window from its LOD"), LOD),
			NumUnits < NumWindowUnits && NumBytes < NumWindowBytes);
	}
	const TArray<int32> Reads = ReadsIntoEachUnit();
	bool bNoneReadTwiceButTheNamesUnits = true;
	for (int32 Index = 0; Index < Extents.Num(); ++Index)
	{
		bNoneReadTwiceButTheNamesUnits &= Reads[Index] <= 1 || ReadByTheNames[Index];
	}
	TestTrue(TEXT("from the first use on no unit is read twice but one the names are read from"), bNoneReadTwiceButTheNamesUnits);

	const FRL5RigNames WholeNames = FRL5RigNames::Read(Authored.Image->TryLock(), NumLODs, n2io::PersistentId());
	const FRL5RigNames* ReadNames = On.Shared->GetNames();
	if (!TestNotNull(TEXT("the rig read its names"), ReadNames))
	{
		return false;
	}
	const FRL5RigNames& Names = *ReadNames;
	const auto AreTheSameObjects = [](const FRL5RigNames::FObjects& A, const FRL5RigNames::FObjects& B)
	{
		return A.Ids == B.Ids && A.Names == B.Names;
	};
	bool bTheSameMeshChannels = Names.MeshChannels.Num() == WholeNames.MeshChannels.Num() && Names.MeshChannels.Num() > 0;
	for (int32 Index = 0; bTheSameMeshChannels && Index < Names.MeshChannels.Num(); ++Index)
	{
		const FRL5RigNames::FMeshChannel& A = Names.MeshChannels[Index];
		const FRL5RigNames::FMeshChannel& B = WholeNames.MeshChannels[Index];
		bTheSameMeshChannels = A.Mesh == B.Mesh && A.Channel == B.Channel && A.MorphTarget == B.MorphTarget;
	}
	TestTrue(TEXT("behind the last arrival the rig's joints, with the two at the finer chunks, and its root joints are the whole image's"),
		AreTheSameObjects(Names.Joints, WholeNames.Joints) && Names.Joints.Ids.Contains(FineJoints[0]) && Names.Joints.Ids.Contains(FineJoints[1]) && Names.RootJoints == WholeNames.RootJoints);
	TestTrue(TEXT("its animated maps, raw controls and mesh regions are the whole image's"),
		AreTheSameObjects(Names.AnimatedMaps, WholeNames.AnimatedMaps) && AreTheSameObjects(Names.RawControls, WholeNames.RawControls) && AreTheSameObjects(Names.MeshRegions, WholeNames.MeshRegions));
	TestTrue(TEXT("its mesh channels, by mesh, channel and the morph target of their names, are the whole image's"), bTheSameMeshChannels);
	TestTrue(TEXT("its active meshes at each LOD are the whole image's, the mesh at chunk 2 active at every LOD"),
		Names.ActiveMeshes == WholeNames.ActiveMeshes && Names.ActiveMeshes.Num() == static_cast<int32>(NumLODs) && Names.ActiveMeshes[0].Contains(Authored.MeshId));

	const TSharedPtr<FRL5RigLogic> Whole = CreateWholeRig(*Authored.Image);
	if (!TestTrue(TEXT("a rig created from every unit"), Whole.IsValid()))
	{
		return false;
	}
	for (uint32 LOD = 0; LOD < NumLODs; ++LOD)
	{
		TestTrue(*FString::Printf(TEXT("at LOD %u every object at chunk 2 evaluates, bit for bit, as in the whole rig"), LOD),
			AreTheSameOutputsByIdAt(On.Shared->GetRigLogic(), *Whole, TConstArrayView<FAuthoredRig>(&Authored, 1), LOD));
	}
	// Each finer joint in the root's place, at the LODs whose chunks list it.
	for (uint32 Chunk = 0; Chunk < 2u; ++Chunk)
	{
		FAuthoredRig Fine = Authored;
		Fine.JointIds[0] = FineJoints[Chunk];
		for (uint32 LOD = 0; LOD <= Chunk; ++LOD)
		{
			TestTrue(*FString::Printf(TEXT("at LOD %u the joint at chunk %u evaluates, bit for bit, as in the whole rig"), LOD, Chunk),
				AreTheSameOutputsByIdAt(On.Shared->GetRigLogic(), *Whole, TConstArrayView<FAuthoredRig>(&Fine, 1), LOD));
		}
	}
	return true;
}

// A node that turns finer between the first use's launch and its take holds the unload off at the take: the take finds
// the coarsest window resident and launches no unload, its Advance issues the arrival's fetch, which reads no unit of it -
// nor does the fetch the report that turns the node finer issues behind a take that unloaded: an arrival fetches what
// its LODs add and the units the names are read from, no Singleton's, and the authored rig's names lie at LOD 0 alone -
// and the take of the publish behind it launches the unload. Counted by the byte source's reads, no unit is read twice
// from the first use's fetch to the publish in either, the two rigs evaluate at each LOD bit for bit alike, and no unload
// of either is made on the game thread, every task polled alone.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAClaimTurnedFinerAheadOfTheFirstUsesTakeHoldsItsUnloadOff,
	"RigLogic5.RL5.Residency.AClaimTurnedFinerAheadOfTheFirstUsesTakeHoldsItsUnloadOffAndNoUnitIsReadTwice",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAClaimTurnedFinerAheadOfTheFirstUsesTakeHoldsItsUnloadOff::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig HeldOff;
	FCoarseRig Unloaded;
	if (!HeldOff.Build(*this, nullptr, true) || !Unloaded.Build(*this))
	{
		return false;
	}
	const TArray<uint8> Bytes(HeldOff.Authored.Image->GetBytes());
	// The most reads Held issued into one unit of the image, from its first fetch on.
	const auto MostReadsIntoAUnit = [&Bytes](const FHeldByteSource& Held)
	{
		int32 Most = 0;
		for (const FUnitExtent& Extent : ExtentsOf(Bytes))
		{
			Most = FMath::Max(Most, Held.NumReadsInto(Extent.Offset, static_cast<uint64>(Extent.Entry.size)));
		}
		return Most;
	};
	// The held-off take's Advance issued its arrival's fetch: the frame's end behind it, the finer LOD reported, moves nothing.
	HeldOff.KeepTheFinestLODAlive();
	const bool bHeldOffIssued = !FRL5SharedRigsTestSeam::EndFrame(*HeldOff.Fixture.Residency, HeldOff.Now, HeldOff.FrameEnd.GetPtrOrNull()) && HeldOff.Fixture.Residency->HasTaskInFlight()
		&& HeldOff.Fixture.Held->NumHeld() > 0;
	// Behind the take that unloaded, the report that turns the node finer issues it.
	Unloaded.KeepTheFinestLODAlive();
	const bool bUnloadedIssued = Unloaded.Fixture.Residency->HasTaskInFlight() && Unloaded.Fixture.Held->NumHeld() > 0;
	TestTrue(TEXT("the arrival's fetch the held-off take's frame end issued reads no unit of the coarsest window, nor does the one the report issued behind the take that unloaded: no Singleton's"),
		bHeldOffIssued && bUnloadedIssued && !ReadsTheWindow(*HeldOff.Fixture.Held, Bytes, 1u) && !ReadsTheWindow(*Unloaded.Fixture.Held, Bytes, 1u));
	HeldOff.Fixture.Held->Release([](int32) { return EStatus::Done; });
	Unloaded.Fixture.Held->Release([](int32) { return EStatus::Done; });
	TestTrue(TEXT("behind the fetch the window from LOD 0 is resident, read through the locked image the ended gate hands back"),
		HeldOff.Fixture.TaskEnds() && HoldsTheWindowAlone(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(*HeldOff.Fixture.Residency), [](uint32, uint32) { return 0u; }, [](uint32, uint32) { return TOptional<uint32>(); }));
	HeldOff.EndFramesPolling(HeldOff.Now);
	Unloaded.EndFramesPolling(Unloaded.Now);
	TestTrue(TEXT("the arrival is published into the same rig, whole from LOD 0, and the units past the inline data are unloaded behind it"),
		HeldOff.Fixture.GetRig().Rig == HeldOff.Shared && HeldOff.Shared->GetFirstLOD().Value == 0u && HoldsTheInlineUnitsAlone(HeldOff.Fixture.Image->TryLock()));
	TestTrue(TEXT("from the first use's fetch to the publish no unit is read twice, behind the held-off unload and behind the take that unloaded alike"),
		Unloaded.Shared->GetFirstLOD().Value == 0u && MostReadsIntoAUnit(*HeldOff.Fixture.Held) == 1 && MostReadsIntoAUnit(*Unloaded.Fixture.Held) == 1);
	bool bTheSameValues = true;
	for (uint32 LOD = 0; LOD < 2u; ++LOD)
	{
		bTheSameValues &= AreTheSameValues(OutputsByIdAt(Unloaded.Shared->GetRigLogic(), Unloaded.Authored, LOD), OutputsByIdAt(HeldOff.Shared->GetRigLogic(), HeldOff.Authored, LOD));
	}
	TestTrue(TEXT("the rig arrived behind the take that unloaded evaluates at each LOD, bit for bit by object id, as its twin arrived with no unload between"), bTheSameValues);
	TestNoneOnTheGameThread(*this, TEXT("no unload of either residency was made on the game thread"), FDNA3ImageTestSeam::GetNumUnloadsOnTheGameThread(*HeldOff.Fixture.Image) + FDNA3ImageTestSeam::GetNumUnloadsOnTheGameThread(*Unloaded.Fixture.Image), 0u);
	return true;
}

// An arrival amends its units into its plan and links it on the residency's task: from the report to the publish no
// amend and no link is made on the game thread, the task waited for by polling alone; a link made there is counted.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnArrivalsPlanIsBuiltOnItsTask,
	"RigLogic5.RL5.Residency.AnArrivalAmendsAndLinksItsPlanOnTheTaskAndNeverOnTheGameThread",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnArrivalsPlanIsBuiltOnItsTask::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	const uint32 OnTheGameThread = FRL5SharedRigsTestSeam::GetNumPlanCallsOnTheGameThread(On.Shared->GetRigLogic());
	const bool bLinked = On.LinkTheFinestLOD(*this);
	On.EndFramesPolling(On.Now);
	TestTrue(TEXT("the arrival stands: the same rig, whole from LOD 0"), bLinked && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u);
	TestNoneOnTheGameThread(*this, TEXT("no amend and no link of the arrival was made on the game thread"), FRL5SharedRigsTestSeam::GetNumPlanCallsOnTheGameThread(On.Shared->GetRigLogic()), OnTheGameThread);
	const pma::ScopedPtr<rl5::EvaluationPlan> Plan = pma::makeScoped<rl5::EvaluationPlan>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
	const uint32 AheadOfTheLink = FRL5SharedRigsTestSeam::GetNumPlanCallsOnTheGameThread(On.Shared->GetRigLogic());
	TestTrue(TEXT("a link made on the game thread is counted"),
		static_cast<bool>(On.Shared->GetRigLogic().Link(Plan.get())) && FRL5SharedRigsTestSeam::GetNumPlanCallsOnTheGameThread(On.Shared->GetRigLogic()) == AheadOfTheLink + 1u);
	return true;
}

#if STATS
// An arrival's units are the rig's: behind its publish the image's Rig category has grown by them and its Scratch
// category holds no byte, and every category gives every byte back once the residency and its release are done.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnArrivalsUnitsAreCountedInTheRigCategory,
	"RigLogic5.RL5.Residency.AnArrivalsUnitsAreCountedInTheRigCategoryAndNoScratchByteOutlivesItsPublish",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnArrivalsUnitsAreCountedInTheRigCategory::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const TSharedRef<FDNA3MemoryResources> Counting = MakeShared<FDNA3MemoryResources>();
	const auto LiveBytesOf = [&Counting](EDNA3MemoryCategory Category)
	{
		return Counting->Get(Category)->GetCount().LiveBytes;
	};
	{
		FCoarseRig On;
		if (On.Build(*this, nullptr, false, 2u, Counting))
		{
			const uint64 RigAheadOfTheArrival = LiveBytesOf(EDNA3MemoryCategory::Rig);
			const bool bLinked = On.LinkTheFinestLOD(*this);
			On.EndFramesPolling(On.Now);
			TestTrue(TEXT("the arrival stands: the same rig, whole from LOD 0"), bLinked && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u);
			TestTrue(TEXT("behind the publish the Rig category has grown by the arrival"), LiveBytesOf(EDNA3MemoryCategory::Rig) > RigAheadOfTheArrival);
			TestEqual(TEXT("behind the publish the Scratch category holds no byte"), LiveBytesOf(EDNA3MemoryCategory::Scratch), static_cast<uint64>(0));
		}
	}
	const bool bAllGivenBack = WaitUntil([&LiveBytesOf]()
	{
		return LiveBytesOf(EDNA3MemoryCategory::Image) == 0 && LiveBytesOf(EDNA3MemoryCategory::Rig) == 0 && LiveBytesOf(EDNA3MemoryCategory::Instance) == 0 && LiveBytesOf(EDNA3MemoryCategory::Scratch) == 0;
	});
	if (!bAllGivenBack)
	{
		AddError(TEXT("half a minute behind the residency's end its resources still hold bytes"));
	}
	return true;
}

// The resources an image is loaded with are held by the image and by the rig made from it: let go by everyone else, they
// stand while either does - each allocating through them and giving every Scratch, Image and Instance byte back - and
// end with the last of the two.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnImageAndItsRigHoldTheirMemoryResources,
	"RigLogic5.RL5.Residency.AnImageAndItsRigHoldTheirMemoryResourcesWhichEndWithTheLastOfTheTwo",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnImageAndItsRigHoldTheirMemoryResources::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	if (!Authored.Image.IsValid())
	{
		return false;
	}
	TSharedPtr<FDNA3MemoryResources> Counting = MakeShared<FDNA3MemoryResources>();
	FDNA3MemoryResources* const Resources = Counting.Get();
	const TWeakPtr<FDNA3MemoryResources> Held = Counting;
	TSharedPtr<FDNA3Image> Image = FDNA3ImageTestSeam::Load(TArray<uint8>(Authored.Image->GetBytes()), Counting).Image;
	TSharedPtr<FRL5RigLogic> Rig;
	if (Image.IsValid())
	{
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Image->TryLock();
		Rig = ValueOrNull(FRL5RigLogic::Create(Locked, FRL5Configuration()));
	}
	if (!TestTrue(TEXT("the image loads with the test's resources and its rig is made"), Image.IsValid() && Rig.IsValid()))
	{
		return false;
	}
	// Asked while the test holds them, so a failure ends the image and the rig with the resources standing.
	if (!TestEqual(TEXT("the test, the image and the rig each hold the resources"), Counting.GetSharedReferenceCount(), 3))
	{
		return false;
	}
	Counting.Reset();
	// Read through Resources from here on: the test holds no reference while the image and the rig allocate.
	if (!TestTrue(TEXT("let go by the test, the resources stand: the image and the rig hold them"), Held.IsValid()))
	{
		return false;
	}
	const auto LiveBytesOf = [Resources](EDNA3MemoryCategory Category)
	{
		return Resources->Get(Category)->GetCount().LiveBytes;
	};
	const auto PeakBytesOf = [Resources](EDNA3MemoryCategory Category)
	{
		return Resources->Get(Category)->GetCount().PeakBytes;
	};

	Resources->Get(EDNA3MemoryCategory::Scratch)->ResetPeak();
	const bool bValidated = static_cast<bool>(FRL5RigLogic::Validate(Image->TryLock(), FRL5Configuration()));
	TestTrue(TEXT("the locked image allocates and gives back its scratch through them"),
		bValidated && PeakBytesOf(EDNA3MemoryCategory::Scratch) > 0u && LiveBytesOf(EDNA3MemoryCategory::Scratch) == 0u);

	Image.Reset();
	if (!TestTrue(TEXT("with the image ended, the rig holds the resources alone"), Held.IsValid()))
	{
		return false;
	}
	TestEqual(TEXT("the image ended gives back every byte of its own"), LiveBytesOf(EDNA3MemoryCategory::Image), static_cast<uint64>(0));
	Resources->Get(EDNA3MemoryCategory::Instance)->ResetPeak();
	{
		const TUniquePtr<FRL5RigInstance> Instance = FRL5RigInstance::Create(*Rig, 1u);
		TestTrue(TEXT("an instance of the rig allocates through them"), Instance.IsValid() && LiveBytesOf(EDNA3MemoryCategory::Instance) > 0u);
	}
	TestTrue(TEXT("and gives every byte back at its end"), PeakBytesOf(EDNA3MemoryCategory::Instance) > 0u && LiveBytesOf(EDNA3MemoryCategory::Instance) == 0u);
	TestTrue(TEXT("the rig standing alone holds Rig bytes and no other"),
		LiveBytesOf(EDNA3MemoryCategory::Rig) > 0u && LiveBytesOf(EDNA3MemoryCategory::Image) == 0u && LiveBytesOf(EDNA3MemoryCategory::Scratch) == 0u);

	Rig.Reset();
	TestFalse(TEXT("the resources end with the last of the image and the rig"), Held.IsValid());
	return true;
}

// A residency's step record counts each fetch issued and each task taken by its kind, stamps the frame ends that took a
// first use and a publish, and times each task by what it did, its wait for a worker - or, behind a fetch, for the
// fetch's issue and reads -, the issues, counted at the take behind each, and the game thread's moves around them - the
// publish among them: a first use and its unload, then an arrival - its fetch, gate, reserve, compile and
// mappings, schedule and publish - and the unload behind it, each frame's end at a time of its own. A composed
// character's window is one fetch.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheStepRecordCountsAndTimesEachMove,
	"RigLogic5.RL5.Residency.TheStepRecordCountsEachFetchAndTaskTakenAndTimesEachTaskByWhatItDid",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheStepRecordCountsAndTimesEachMove::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	const FRL5Residency::FStepRecord FirstUse = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	TestTrue(TEXT("behind the first use: one fetch, one first use and one unload taken, no publish"),
		FirstUse.NumFetches == 1u && FirstUse.NumFirstUses == 1u && FirstUse.NumUnloads == 1u && FirstUse.NumPublishes == 0u);
	TestTrue(TEXT("the first use taken at the fixture's frame end, nothing published, and the wait of its task's start for its fetch's reads timed"),
		FirstUse.FirstUseTakenSeconds == On.Now && FirstUse.PublishTakenSeconds == 0.0 && FirstUse.FetchSeconds > 0.0);
	TestTrue(TEXT("the first use and its unload are timed and the unload dropped bytes; no pass of an arrival, reserve or schedule ran"),
		FirstUse.FirstUseSeconds > 0.0 && FirstUse.UnloadSeconds > 0.0 && FirstUse.NumBytesUnloaded > 0u
		&& FirstUse.GateSeconds == 0.0 && FirstUse.CompileSeconds == 0.0 && FirstUse.LinkSeconds == 0.0 && FirstUse.MapSeconds == 0.0
		&& FirstUse.ReserveSeconds == 0.0 && FirstUse.ScheduleSeconds == 0.0 && FirstUse.PublishSeconds == 0.0);
	TestTrue(TEXT("the Advances are timed, the longest within their sum"),
		FirstUse.AdvanceSeconds > 0.0 && FirstUse.LongestAdvanceSeconds > 0.0 && FirstUse.LongestAdvanceSeconds <= FirstUse.AdvanceSeconds);
	TestTrue(TEXT("the fetch's issue is timed on its task - inline inside the Advances, on the game thread, in the editor -, and the waits of the tasks for a worker, the longest within their sum"),
		FirstUse.IssueSeconds > 0.0 && FirstUse.IssueSeconds <= FirstUse.AdvanceSeconds && FirstUse.NumIssuesOffTheGameThread == 0u && FirstUse.TaskStartSeconds >= 0.0
		&& FirstUse.LongestTaskStartSeconds <= FirstUse.TaskStartSeconds);

	const double Reserved = On.Now + 0.25;
	const double Published = On.Now + 0.5;
	On.KeepTheFinestLODAlive();
	const FRL5Residency::FStepRecord AtTheAsk = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	const bool bIssued = Residency.HasTaskInFlight() && On.Fixture.Held->NumHeld() > 0;
	TestTrue(TEXT("the arrival's fetch is issued at its report, with no Advance: counted, its issue's time counted at its gate's take"),
		bIssued && AtTheAsk.NumFetches == 2u && AtTheAsk.IssueSeconds == FirstUse.IssueSeconds && AtTheAsk.AdvanceSeconds == FirstUse.AdvanceSeconds);
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	const bool bGated = On.Fixture.TaskEnds();
	const uint64 ResidentAtTheLanding = bGated ? ResidentSizeOf(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency)) : 0u;
	const bool bReserved = bGated && FRL5SharedRigsTestSeam::EndFrame(Residency, Reserved, On.FrameEnd.GetPtrOrNull()) && Residency.HasTaskInFlight();
	const FRL5Residency::FStepRecord AtTheReserve = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	// The difference of two sums: within a rounding of the one Advance's time.
	const double ReservingAdvance = AtTheReserve.AdvanceSeconds - AtTheAsk.AdvanceSeconds;
	On.EndFramesPolling(Published);
	const FRL5Residency::FStepRecord Arrival = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	if (!TestTrue(TEXT("the arrival stands behind its frame ends: the same rig, whole from LOD 0, the units unloaded behind it"),
		bIssued && bReserved && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u && HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock())))
	{
		return false;
	}
	TestTrue(TEXT("behind the arrival: two fetches, the one first use, one publish, two unloads taken"),
		Arrival.NumFetches == 2u && Arrival.NumFirstUses == 1u && Arrival.NumPublishes == 1u && Arrival.NumUnloads == 2u);
	TestTrue(TEXT("the frame's end behind the landing takes the gate and reserves, the one behind it publishes, the first use's take as it was"),
		AtTheReserve.ReserveSeconds > 0.0 && AtTheReserve.NumPublishes == 0u && Arrival.PublishTakenSeconds == Published && Arrival.FirstUseTakenSeconds == On.Now);
	TestTrue(TEXT("its gate and compile are timed on the task, the compile's pass mapping the holders: no pass Map, no stale plan's link, and the first use's time is as it was"),
		Arrival.GateSeconds > 0.0 && Arrival.CompileSeconds > 0.0 && Arrival.MapSeconds == 0.0 && Arrival.LinkSeconds == 0.0 && Arrival.FirstUseSeconds == FirstUse.FirstUseSeconds);
	// The schedule is a swap, which may take less than one tick of the clock: only its bound is pinned.
	TestTrue(TEXT("its reserve and its publish are timed, with its schedule inside the Advances behind the first use, and its issue's time counted at its gate's take, issued on the game thread"),
		Arrival.ReserveSeconds > 0.0 && Arrival.PublishSeconds > 0.0 && Arrival.IssueSeconds > AtTheAsk.IssueSeconds && Arrival.NumIssuesOffTheGameThread == 0u
		&& Arrival.ReserveSeconds + Arrival.ScheduleSeconds + Arrival.PublishSeconds <= Arrival.AdvanceSeconds - FirstUse.AdvanceSeconds);
	TestTrue(TEXT("the waits of its tasks for a worker add to the first use's, the longest within their sum, and its gate's wait for the fetch's reads to the first use's"),
		Arrival.TaskStartSeconds > FirstUse.TaskStartSeconds && Arrival.LongestTaskStartSeconds >= FirstUse.LongestTaskStartSeconds
		&& Arrival.LongestTaskStartSeconds <= Arrival.TaskStartSeconds && Arrival.FetchSeconds > FirstUse.FetchSeconds);
	TestTrue(TEXT("the unload behind the publish is timed, and dropped the resident bytes the landing held and the residency no longer counts"),
		Arrival.UnloadSeconds > FirstUse.UnloadSeconds && Arrival.NumBytesUnloaded - FirstUse.NumBytesUnloaded == ResidentAtTheLanding - Residency.GetResidentSize());
	const bool bMoved = FRL5SharedRigsTestSeam::EndFrame(Residency, Published, On.FrameEnd.GetPtrOrNull());
	const FRL5Residency::FStepRecord Rested = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	TestTrue(TEXT("an Advance that moves nothing adds its time alone, which may be less than a tick, and the longest Advance is the most any took, not the last one's"),
		!bMoved && Rested.AdvanceSeconds >= Arrival.AdvanceSeconds && Rested.LongestAdvanceSeconds >= ReservingAdvance - 1.0e-9
		&& Rested.LongestAdvanceSeconds >= Arrival.LongestAdvanceSeconds && Rested.NumFetches == Arrival.NumFetches && Rested.NumUnloads == Arrival.NumUnloads);

	FComposedCoarseRig Composed;
	Composed.Build(*this);
	// Counted apart from the history's own verdicts, which a hop more refuses with no count named.
	if (Composed.FrameEnd.IsSet())
	{
		FRL5Residency& ComposedResidency = *Composed.Fixture.Residency;
		const FRL5Residency::FStepRecord ComposedRecord = FRL5SharedRigsTestSeam::GetStepRecord(ComposedResidency);
		TestTrue(TEXT("a composed character's window is one fetch: the frame ends behind the report take its task, the first use and its unload, and one more moves nothing"),
			ComposedRecord.NumFetches == 1u && ComposedRecord.NumFirstUses == 1u && ComposedRecord.NumUnloads == 1u
			&& !FRL5SharedRigsTestSeam::EndFrame(ComposedResidency, Composed.Now, Composed.FrameEnd.GetPtrOrNull()));
	}
	return true;
}

// An arrival whose window lands whole is published at the frame's end that schedules it: the step record finds two
// frame ends from the ask - its report, which issues the fetch and launches the gate behind it - to the publish:
// the reserve's and the schedule's, and no pass Map ran, the holders mapped on the task of pass Compile. Each frame's end
// at a time of its own, its task polled alone.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnArrivalIsPublishedAtTheFrameEndThatSchedulesIt,
	"RigLogic5.RL5.Residency.AnArrivalLandedWholeIsPublishedAtTheFrameEndThatSchedulesItTwoFrameEndsBehindItsAsk",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnArrivalIsPublishedAtTheFrameEndThatSchedulesIt::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	const FRL5Residency::FStepRecord AheadOfTheArrival = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	On.KeepTheFinestLODAlive();
	const bool bIssued = Residency.HasTaskInFlight() && On.Fixture.Held->NumHeld() > 0;
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	for (int32 Frame = 1; Frame <= 16 && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes == AheadOfTheArrival.NumPublishes; ++Frame)
	{
		On.EndFrameAt(Frame);
	}
	const FRL5Residency::FStepRecord Arrival = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	TestTrue(TEXT("the arrival is published once into the same rig, whole from LOD 0"),
		bIssued && Arrival.NumPublishes == AheadOfTheArrival.NumPublishes + 1u && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u);
	TestTrue(TEXT("the first frame's end behind the ask takes the gate and reserves, and the second behind it publishes"),
		Arrival.ReserveSeconds > AheadOfTheArrival.ReserveSeconds && Arrival.PublishTakenSeconds == On.Now + 2.0 * On.FrameSeconds);
	TestTrue(TEXT("no pass Map ran: the compile's pass mapped the holders"), Arrival.CompileSeconds > AheadOfTheArrival.CompileSeconds && Arrival.MapSeconds == AheadOfTheArrival.MapSeconds);
	return true;
}

// A take that leaves the residency Idle falls through to the next move in its frame's end, counted in frame ends by the
// step record: over a rig of three LODs standing from LOD 2, the node at LOD 1 asked ahead of frame end 0, its fetch
// issued at the ask, is published at frame end 1, and the node moved to LOD 0 behind its gate, the residency Reading
// then, has its fetch issued at that same frame end, is published at frame end 3 with the unload launched, and the unload
// is taken at frame end 4. Each frame's end at a time of its own, its task polled alone.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyATakeFallsThroughToTheNextMoveInItsFrameEnd,
	"RigLogic5.RL5.Residency.ATakeFallsThroughToTheNextMoveInItsFrameEndCountedByTheStepRecord",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyATakeFallsThroughToTheNextMoveInItsFrameEnd::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this, nullptr, false, 3u))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	const FRL5Residency::FStepRecord AheadOfTheStep = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	const auto FrameEndAt = [&On](double Seconds) { return FMath::RoundToInt32((Seconds - On.Now) / On.FrameSeconds); };
	int32 Frame = 0;
	On.KeepAlive(FRL5MeshLOD{1});
	On.KeepAlive();
	// The window from LOD 1 adds no unit of a chunk to the rig's from LOD 2 - the authored rig lists none at LOD 1 or 2 - and
	// asks no Singleton: its fetch reads nothing.
	const bool bIssued = Residency.HasTaskInFlight() && On.Fixture.Held->NumHeld() == 0 && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumFetches == AheadOfTheStep.NumFetches + 1u;
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	On.EndFrameAt(Frame++);
	On.KeepTheFinestLODAlive();
	const bool bReadingAtTheMove = Residency.HasTaskInFlight() && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumFetches == AheadOfTheStep.NumFetches + 1u;
	On.EndFrameAt(Frame++);
	const FRL5Residency::FStepRecord AtThePublish = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	TestTrue(TEXT("the arrival from LOD 1 is published at frame end 1, and that frame's end issues the fetch of the arrival from LOD 0, its gate launched behind it"),
		bIssued && bReadingAtTheMove && AtThePublish.NumPublishes == AheadOfTheStep.NumPublishes + 1u && AtThePublish.NumFetches == AheadOfTheStep.NumFetches + 2u
		&& FrameEndAt(AtThePublish.PublishTakenSeconds) == 1 && On.Shared->GetFirstLOD().Value == 1u && Residency.HasTaskInFlight() && On.Fixture.Held->NumHeld() > 0);
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	while (Frame <= 16 && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumUnloads == AheadOfTheStep.NumUnloads)
	{
		On.EndFrameAt(Frame++);
	}
	const FRL5Residency::FStepRecord Taken = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	TestTrue(TEXT("the arrival from LOD 0 is published into the same rig at frame end 3, two behind its issue, and the unload behind it is taken at frame end 4"),
		Taken.NumPublishes == AheadOfTheStep.NumPublishes + 2u && Taken.NumFetches == AheadOfTheStep.NumFetches + 2u && Taken.NumUnloads == AheadOfTheStep.NumUnloads + 1u
		&& FrameEndAt(Taken.PublishTakenSeconds) == 3 && Frame - 1 == 4
		&& On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u && HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock()));
	return true;
}

// A LOD step takes two frames' ends from its ask: its report that turns it finer issues the window's fetch and
// launches the gate behind it, inside the tick, the reads' landing runs the gate with no frame's end, the first frame's
// end reserves and the second publishes - each of the two moving, none waiting on the fetch. The step record counts the
// one fetch, the gate's task and the wait of its start for the reads, and no fetch issue inside an Advance; behind the
// publish no frame's end lists a holder.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAStepIsPublishedTwoFrameEndsBehindItsAsk,
	"RigLogic5.RL5.Residency.AStepIsPublishedAtTheSecondFrameEndBehindTheUpdateThatAsksIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAStepIsPublishedTwoFrameEndsBehindItsAsk::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	const FRL5Residency::FStepRecord AheadOfTheAsk = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	const int32 NumFlushes = Held.NumFlushes;
	On.KeepTheFinestLODAlive();
	const bool bIssuedAtTheAsk = Residency.HasTaskInFlight() && !Residency.IsTaskComplete() && Held.NumFlushes == NumFlushes + 1
		&& ReadsTheWindow(Held, On.Authored.Image->GetBytes(), 0u);
	Held.Release([](int32) { return EStatus::Done; });
	const bool bGatedWithNoFrameEnd = On.Fixture.TaskEnds();
	int32 PublishedAt = INDEX_NONE;
	bool bEachMoved = true;
	for (int32 Frame = 1; Frame <= 8 && PublishedAt == INDEX_NONE; ++Frame)
	{
		On.KeepAlive();
		bEachMoved &= On.EndFrameAt(Frame);
		PublishedAt = On.Shared->GetFirstLOD().Value == 0u ? Frame : INDEX_NONE;
	}
	TestTrue(TEXT("the ask issues the window's fetch with no frame's end, the landing runs the gate, and the second frame's end behind the ask publishes, each frame's end moving"),
		bIssuedAtTheAsk && bGatedWithNoFrameEnd && PublishedAt == 2 && bEachMoved && On.Fixture.GetRig().Rig == On.Shared && Held.NumFlushes == NumFlushes + 1);
	const FRL5Residency::FStepRecord AtThePublish = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	TestTrue(TEXT("counted: one fetch, issued with no Advance, one publish at the second frame's end, the gate's task and its start's wait for the reads"),
		AtThePublish.NumFetches == AheadOfTheAsk.NumFetches + 1u && AtThePublish.NumPublishes == AheadOfTheAsk.NumPublishes + 1u
		&& AtThePublish.PublishTakenSeconds == On.Now + 2.0 * On.FrameSeconds && AtThePublish.GateSeconds > AheadOfTheAsk.GateSeconds
		&& AtThePublish.FetchSeconds > AheadOfTheAsk.FetchSeconds && AtThePublish.IssueSeconds > AheadOfTheAsk.IssueSeconds);
	// Behind the publish the frames' ends take its unload and are idle: no holder was added with no mapping, so none lists one.
	for (int32 Frame = PublishedAt + 1; Frame <= PublishedAt + 8; ++Frame)
	{
		On.KeepAlive();
		On.EndFrameAt(Frame);
	}
	TestTrue(TEXT("the frames' ends behind the publish, its unload's take and idle ones, list and pin no holder"),
		PublishedAt != INDEX_NONE && !Residency.HasTaskInFlight() && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumListings == AtThePublish.NumListings);
	return true;
}

// A fetch issued on a worker, as a cooked game issues it, makes the history one issued on the game thread makes, as the
// editor issues it: a first use and its unload, an arrival from LOD 0 published and its unload - every unit read as often,
// the same units resident behind it, the same rig and the same counts; the step record counts the worker's two issues
// off the game thread and the editor's none, whose reads stand held as its report returns.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAFetchIssuedOnAWorkerMakesTheSameHistory,
	"RigLogic5.RL5.Residency.AFetchIssuedOnAWorkerMakesTheHistoryOfOneIssuedOnTheGameThread",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAFetchIssuedOnAWorkerMakesTheSameHistory::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	struct FHistory
	{
		TArray<int32> Reads;
		int32 NumFlushes = 0;
		uint32 NumFetches = 0;
		uint32 NumFirstUses = 0;
		uint32 NumPublishes = 0;
		uint32 NumUnloads = 0;
		uint32 NumIssuesOffTheGameThread = 0;
		uint64 NumBytesUnloaded = 0;
		uint64 ResidentSize = 0;
		bool bHeldAtTheUpdate = false;
		bool bPublished = false;
	};
	const auto Run = [this](bool bOnAWorker, FHistory& Out)
	{
		FCoarseRig On;
		if (!On.Build(*this, nullptr, false, 2u, nullptr, bOnAWorker))
		{
			return false;
		}
		FRL5Residency& Residency = *On.Fixture.Residency;
		On.KeepAlive(FRL5MeshLOD{0});
		On.KeepAlive();
		// Read with no wait where the issue ran inside the report: a worker's is waited for ahead of any read of the source.
		Out.bHeldAtTheUpdate = bOnAWorker || On.Fixture.Held->NumHeld() > 0;
		FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
		Out.bHeldAtTheUpdate &= Residency.HasTaskInFlight() && On.Fixture.Held->NumHeld() > 0;
		On.Fixture.Held->Release([](int32) { return EStatus::Done; });
		On.EndFramesPolling(On.Now + 0.5);
		for (const FUnitExtent& Extent : ExtentsOf(On.Authored.Image->GetBytes()))
		{
			Out.Reads.Add(On.Fixture.Held->NumReadsInto(Extent.Offset, static_cast<uint64>(Extent.Entry.size)));
		}
		const FRL5Residency::FStepRecord Record = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
		Out.NumFlushes = On.Fixture.Held->NumFlushes;
		Out.NumFetches = Record.NumFetches;
		Out.NumFirstUses = Record.NumFirstUses;
		Out.NumPublishes = Record.NumPublishes;
		Out.NumUnloads = Record.NumUnloads;
		Out.NumIssuesOffTheGameThread = Record.NumIssuesOffTheGameThread;
		Out.NumBytesUnloaded = Record.NumBytesUnloaded;
		Out.ResidentSize = Residency.GetResidentSize();
		Out.bPublished = !Residency.HasTaskInFlight() && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u && HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock());
		return true;
	};
	FHistory OnTheGameThread;
	FHistory OnAWorker;
	if (!Run(false, OnTheGameThread) || !Run(true, OnAWorker))
	{
		return false;
	}
	TestTrue(TEXT("the editor issues on the game thread: its reads stand held as its report returns, and no issue is counted off it"),
		OnTheGameThread.bHeldAtTheUpdate && OnTheGameThread.NumIssuesOffTheGameThread == 0u);
	TestTrue(TEXT("on a worker the two fetches are issued off the game thread"), OnAWorker.bHeldAtTheUpdate && OnAWorker.NumIssuesOffTheGameThread == 2u);
	TestTrue(TEXT("each history publishes the arrival into its rig, whole from LOD 0, the units unloaded behind it"), OnTheGameThread.bPublished && OnAWorker.bPublished);
	TestTrue(TEXT("the twins read every unit as often, issue as many flushes and fetches, take as many tasks of each kind and unload the same bytes"),
		OnAWorker.Reads == OnTheGameThread.Reads && OnAWorker.NumFlushes == OnTheGameThread.NumFlushes && OnAWorker.NumFetches == OnTheGameThread.NumFetches
		&& OnAWorker.NumFirstUses == OnTheGameThread.NumFirstUses && OnAWorker.NumPublishes == OnTheGameThread.NumPublishes && OnAWorker.NumUnloads == OnTheGameThread.NumUnloads
		&& OnAWorker.NumBytesUnloaded == OnTheGameThread.NumBytesUnloaded && OnAWorker.ResidentSize == OnTheGameThread.ResidentSize);
	return true;
}

// The task behind a fetch starts once the task that issues the fetch has ended, not once the fetch's OnFetched completes:
// the issue held off its worker and the OnFetched triggered ahead of it, the task does not start; the issue released,
// it finds its OnFetched completed and issues nothing, and the task behind it ends. Its arrival, a failed fetch, is
// taken at a frame's end ahead of the residency's end, as the subsystem takes one.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheTaskBehindAFetchStartsBehindItsIssue,
	"RigLogic5.RL5.Residency.TheTaskBehindAFetchStartsOnlyOnceTheTaskIssuingItHasEnded",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheTaskBehindAFetchStartsBehindItsIssue::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this, nullptr, false, 2u, nullptr, true))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	const int32 NumFlushes = On.Fixture.Held->NumFlushes;
	UE::Tasks::FTaskEvent Hold(UE_SOURCE_LOCATION);
	FRL5SharedRigsTestSeam::HoldTheNextLaunch(Residency, Hold);
	On.KeepAlive(FRL5MeshLOD{0});
	On.KeepAlive();
	const bool bLaunched = Residency.HasTaskInFlight() && FDNA3ImageTestSeam::TriggerTheLastFetch(*On.Fixture.Image);
	// Ample for a task with its prerequisites completed to start and end on a worker.
	FPlatformProcess::Sleep(0.1f);
	const bool bWaitsForTheIssue = bLaunched && !Residency.IsTaskComplete() && On.Fixture.Held->NumFlushes == NumFlushes;
	Hold.Trigger();
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	TestTrue(TEXT("with its OnFetched completed and its issue held the task does not start; the issue released issues nothing, and the task ends behind it"),
		bWaitsForTheIssue && On.Fixture.TaskEnds() && On.Fixture.Held->NumFlushes == NumFlushes && On.Fixture.Held->NumHeld() == 0);
	AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of a finer LOD's units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	TestTrue(TEXT("a frame's end takes the arrival's result ahead of the residency's end"), On.EndFrameAt(1) && !Residency.HasTaskInFlight());
	return true;
}

#endif

// A gated arrival is published whatever is in use at the frame's end that takes it: its node gone while its fetch is in
// flight and its report lapsed at the take, the take reserves, the arrival is published into the same rig and the unload
// behind it drops what the fetch brought; reported again behind it nothing is fetched. A finer LOD reported while an arrival that
// adds no unit, and so reads none, is out is published behind it, each unit the finer window reads read once.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAGatedArrivalIsPublishedWithNoLODInUse,
	"RigLogic5.RL5.Residency.AGatedArrivalIsPublishedAtItsTakeWithNoLODInUseAndNothingIsFetchedTwice",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAGatedArrivalIsPublishedWithNoLODInUse::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	{
		const TSharedRef<FDNA3MemoryResources> Counting = MakeShared<FDNA3MemoryResources>();
		FCoarseRig On;
		if (!On.Build(*this, nullptr, false, 2u, Counting))
		{
			return false;
		}
		FRL5Residency& Residency = *On.Fixture.Residency;
		FHeldByteSource& Held = *On.Fixture.Held;
		FRL5Residency::WaitForReleases();
#if STATS
		const auto LiveBytesOf = [&Counting](EDNA3MemoryCategory Category)
		{
			return static_cast<int64>(Counting->Get(Category)->GetCount().LiveBytes);
		};
		const int64 RigBytesAtTheAsk = LiveBytesOf(EDNA3MemoryCategory::Rig);
		const int64 ImageBytesAtTheAsk = LiveBytesOf(EDNA3MemoryCategory::Image);
#endif
		const TArray<FUnitExtent> Extents = ExtentsOf(On.Authored.Image->GetBytes());
		TArray<int32> ReadsAheadOfTheAsk;
		for (const FUnitExtent& Extent : Extents)
		{
			ReadsAheadOfTheAsk.Add(Held.NumReadsInto(Extent.Offset, static_cast<uint64>(Extent.Entry.size)));
		}
		const int32 NumFlushes = Held.NumFlushes;
		const uint32 NumRebindsAsked = FRL5SharedRigsTestSeam::GetNumRebindsAsked(Residency);
		On.KeepTheFinestLODAlive();
		const bool bIssued = Residency.HasTaskInFlight() && Held.NumHeld() > 0;
		// The ask's frame ends with its reads held, stamping the report at Now; the node is gone behind it.
		const bool bHeldAtTheAsk = !FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()) && Residency.HasTaskInFlight();
		On.NodeLOD = INDEX_NONE;
		Held.Release([](int32) { return EStatus::Done; });
		const double Expired = On.Now + 2.0 * On.Fixture.EvictionDelay;
		const bool bReserved = On.Fixture.TaskEnds() && FRL5SharedRigsTestSeam::EndFrame(Residency, Expired, On.FrameEnd.GetPtrOrNull())
			&& FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency) == INDEX_NONE && Residency.HasTaskInFlight() && Held.NumHeld() == 0;
		On.EndFramesPolling(Expired);
		FRL5Residency::WaitForReleases();
		TestTrue(TEXT("no LOD in use at the take of the gated arrival: the take reserves, the arrival is published into the same rig, whole from LOD 0, and the unload behind it drops what the fetch brought"),
			bIssued && bHeldAtTheAsk && bReserved && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u
			&& FRL5SharedRigsTestSeam::GetNumRebindsAsked(Residency) != NumRebindsAsked && HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock()));
		TestTrue(TEXT("reserved, its units the rig's: the Rig category has grown by them and the Image category holds what it held at the ask"),
			FRL5SharedRigsTestSeam::GetStepRecord(Residency).ReserveSeconds > 0.0 && LiveBytesOf(EDNA3MemoryCategory::Rig) > RigBytesAtTheAsk && LiveBytesOf(EDNA3MemoryCategory::Image) == ImageBytesAtTheAsk);
		On.KeepAlive(FRL5MeshLOD{0});
		const bool bNothingIssued = !FRL5SharedRigsTestSeam::EndFrame(Residency, Expired + 1.0, On.FrameEnd.GetPtrOrNull()) && !Residency.HasTaskInFlight() && Held.NumHeld() == 0;
		bool bNoneReadTwice = true;
		for (int32 Index = 0; Index < Extents.Num(); ++Index)
		{
			bNoneReadTwice &= Held.NumReadsInto(Extents[Index].Offset, static_cast<uint64>(Extents[Index].Entry.size)) <= ReadsAheadOfTheAsk[Index] + 1;
		}
		TestTrue(TEXT("reported again behind the publish: the frame's end issues nothing; one fetch from the ask, no unit read twice"),
			bNothingIssued && Held.NumFlushes == NumFlushes + 1 && bNoneReadTwice && On.Shared->GetFirstLOD().Value == 0u && On.Fixture.GetRig().Rig == On.Shared);
	}
	{
		FCoarseRig On;
		if (!On.Build(*this, nullptr, false, 3u))
		{
			return false;
		}
		FRL5Residency& Residency = *On.Fixture.Residency;
		FHeldByteSource& Held = *On.Fixture.Held;
		const TArray<FUnitExtent> Extents = ExtentsOf(On.Authored.Image->GetBytes());
		TArray<int32> ReadsAheadOfTheAsk;
		for (const FUnitExtent& Extent : Extents)
		{
			ReadsAheadOfTheAsk.Add(Held.NumReadsInto(Extent.Offset, static_cast<uint64>(Extent.Entry.size)));
		}
		On.KeepAlive(FRL5MeshLOD{1});
		On.KeepAlive();
		// The window from LOD 1 adds no unit of a chunk to the rig's from LOD 2 - the authored rig lists none at LOD 1 or 2 -
		// and asks no Singleton: its fetch reads nothing.
		const bool bCoarserIssued = Residency.HasTaskInFlight() && Held.NumHeld() == 0;
		TArray<bool> bReadByTheFirst;
		for (const FUnitExtent& Extent : Extents)
		{
			bReadByTheFirst.Add(Held.HoldsAReadInto(Extent.Offset, static_cast<uint64>(Extent.Entry.size)));
		}
		On.KeepTheFinestLODAlive();
		Held.Release([](int32) { return EStatus::Done; });
		const bool bReserved = On.Fixture.TaskEnds() && On.EndFrameAt(1) && Residency.HasTaskInFlight() && Held.NumHeld() == 0 && On.Shared->GetFirstLOD().Value == 2u;
		On.KeepAlive();
		const bool bPublishedAndFinerIssued = On.EndFrameAt(2) && On.Shared->GetFirstLOD().Value == 1u && Residency.HasTaskInFlight() && Held.NumHeld() > 0;
		// Every read since the ask is one the finer fetch holds, one a unit: the coarser fetch read none.
		bool bNothingReadTwice = !bReadByTheFirst.Contains(true);
		for (int32 Index = 0; Index < Extents.Num(); ++Index)
		{
			const int32 NumReads = Held.NumReadsInto(Extents[Index].Offset, static_cast<uint64>(Extents[Index].Entry.size));
			const bool bReadByTheFiner = Held.HoldsAReadInto(Extents[Index].Offset, static_cast<uint64>(Extents[Index].Entry.size));
			bNothingReadTwice &= !(bReadByTheFirst[Index] && bReadByTheFiner) && NumReads == ReadsAheadOfTheAsk[Index] + (bReadByTheFirst[Index] ? 1 : 0) + (bReadByTheFiner ? 1 : 0);
		}
		Held.Release([](int32) { return EStatus::Done; });
		for (int32 Frame = 3; Frame <= 8 && On.Shared->GetFirstLOD().Value != 0u; ++Frame)
		{
			On.KeepAlive();
			On.EndFrameAt(Frame);
		}
		TestTrue(TEXT("a finer LOD reported while the coarser arrival, whose fetch reads nothing, is out: the coarser arrival is reserved and published, the publish's frame's end issues the finer window, every read since the ask one a unit, and it is published"),
			bCoarserIssued && bReserved && bPublishedAndFinerIssued && bNothingReadTwice && On.Shared->GetFirstLOD().Value == 0u && On.Fixture.GetRig().Rig == On.Shared);
	}
	return true;
}

// Two LODs reported on one residency, LOD 0 at the ask alone and LOD 3 at every frame, under an eviction delay of 0 and of -1:
// the frame's end that takes the gate of LOD 0's arrival, LOD 0 lapsed by then, reserves, the next publishes - an arrival
// issued publishes - and the unload behind the publish drops what was compiled: one fetch from the ask, no unit read twice.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTwoClaimsUnderNoGrace,
	"RigLogic5.RL5.Residency.UnderNoGraceTheFinerOfTwoStandingClaimsNotEvaluatedAtItsArrivalsTakeHasItPublishedAndNothingReadTwice",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTwoClaimsUnderNoGrace::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	for (const int32 Delay : {0, -1})
	{
		FCoarseRig On;
		if (!On.Build(*this, nullptr, false, 4u))
		{
			return false;
		}
		const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), Delay);
		FRL5Residency& Residency = *On.Fixture.Residency;
		FHeldByteSource& Held = *On.Fixture.Held;
		const TArray<FUnitExtent> Extents = ExtentsOf(On.Authored.Image->GetBytes());
		TArray<int32> ReadsAheadOfTheAsk;
		for (const FUnitExtent& Extent : Extents)
		{
			ReadsAheadOfTheAsk.Add(Held.NumReadsInto(Extent.Offset, static_cast<uint64>(Extent.Entry.size)));
		}
		const int32 NumFlushes = Held.NumFlushes;
		On.Fixture.Residency->KeepAlive(FRL5MeshLOD{3});
		On.KeepTheFinestLODAlive();
		const bool bIssued = Residency.HasTaskInFlight() && Held.NumHeld() > 0;
		On.Fixture.Residency->KeepAlive(FRL5MeshLOD{3});
		const bool bHeldAtTheFirst = !On.EndFrameAt(1) && Residency.HasTaskInFlight();
		Held.Release([](int32) { return EStatus::Done; });
		const bool bGated = bIssued && On.Fixture.TaskEnds();
		int32 PublishedAt = INDEX_NONE;
		for (int32 Frame = 2; Frame <= 8; ++Frame)
		{
			On.Fixture.Residency->KeepAlive(FRL5MeshLOD{3});
			On.EndFrameAt(Frame);
			PublishedAt = PublishedAt == INDEX_NONE && On.Shared->GetFirstLOD().Value == 0u ? Frame : PublishedAt;
		}
		bool bNoneReadTwice = true;
		for (int32 Index = 0; Index < Extents.Num(); ++Index)
		{
			bNoneReadTwice &= Held.NumReadsInto(Extents[Index].Offset, static_cast<uint64>(Extents[Index].Entry.size)) <= ReadsAheadOfTheAsk[Index] + 1;
		}
		TestTrue(*FString::Printf(TEXT("delay %d: LOD 0 reported at the ask alone and LOD 3 at every frame, the arrival is reserved at the take's frame's end and published at the next, its units unloaded behind it: one fetch, no unit read twice"), Delay),
			bIssued && bHeldAtTheFirst && bGated && PublishedAt == 3 && Held.NumFlushes == NumFlushes + 1 && bNoneReadTwice && Held.NumHeld() == 0
			&& On.Fixture.GetRig().Rig == On.Shared && HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock()));
	}
	return true;
}

// The finer of two LODs reported, its node gone while its arrival's fetch is in flight and its report lapsed at the take, the
// coarser reported at every frame: the take reserves and the arrival is published into the same rig, whole from LOD 0, the
// coarser LOD the finest in use and the units unloaded behind it; reported again, nothing is fetched.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheFinerOfTwoLODsLapsedInFlightIsPublished,
	"RigLogic5.RL5.Residency.TheFinerOfTwoLODsLapsedWhileItsArrivalIsInFlightHasItPublishedIntoTheSameRig",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheFinerOfTwoLODsLapsedInFlightIsPublished::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const TSharedRef<FDNA3MemoryResources> Counting = MakeShared<FDNA3MemoryResources>();
	FCoarseRig On;
	if (!On.Build(*this, nullptr, false, 4u, Counting))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	On.Fixture.Residency->KeepAlive(FRL5MeshLOD{3});
	FRL5Residency::WaitForReleases();
#if STATS
	const auto LiveBytesOf = [&Counting](EDNA3MemoryCategory Category)
	{
		return static_cast<int64>(Counting->Get(Category)->GetCount().LiveBytes);
	};
	const int64 RigBytesAtTheAsk = LiveBytesOf(EDNA3MemoryCategory::Rig);
	const int64 ImageBytesAtTheAsk = LiveBytesOf(EDNA3MemoryCategory::Image);
#endif
	const TArray<FUnitExtent> Extents = ExtentsOf(On.Authored.Image->GetBytes());
	TArray<int32> ReadsAheadOfTheAsk;
	for (const FUnitExtent& Extent : Extents)
	{
		ReadsAheadOfTheAsk.Add(Held.NumReadsInto(Extent.Offset, static_cast<uint64>(Extent.Entry.size)));
	}
	const int32 NumFlushes = Held.NumFlushes;
	const uint32 NumRebindsAsked = FRL5SharedRigsTestSeam::GetNumRebindsAsked(Residency);
	On.KeepTheFinestLODAlive();
	const bool bIssued = Residency.HasTaskInFlight() && Held.NumHeld() > 0;
	// The ask's frame ends with its reads held, stamping both reports at Now; the finer node is gone behind it.
	const bool bHeldAtTheAsk = !FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()) && Residency.HasTaskInFlight();
	On.NodeLOD = INDEX_NONE;
	Held.Release([](int32) { return EStatus::Done; });
	const double Expired = On.Now + 2.0 * On.Fixture.EvictionDelay;
	On.Fixture.Residency->KeepAlive(FRL5MeshLOD{3});
	const bool bReserved = On.Fixture.TaskEnds() && FRL5SharedRigsTestSeam::EndFrame(Residency, Expired, On.FrameEnd.GetPtrOrNull()) && Residency.HasTaskInFlight() && Held.NumHeld() == 0
		&& FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency) == 3 && On.Shared->GetFirstLOD().Value == 3u;
	On.Fixture.Residency->KeepAlive(FRL5MeshLOD{3});
	On.EndFramesPolling(Expired);
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("the finer LOD lapsed at the take of its gated arrival: the take reserves, the arrival is published into the same rig, whole from LOD 0, the coarser LOD the finest in use and the units unloaded behind it"),
		bIssued && bHeldAtTheAsk && bReserved && On.Shared->GetFirstLOD().Value == 0u && On.Fixture.GetRig().Rig == On.Shared && FRL5SharedRigsTestSeam::GetNumRebindsAsked(Residency) != NumRebindsAsked
		&& FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency) == 3 && HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock()));
	TestTrue(TEXT("reserved, its units the rig's: the Rig category has grown by them and the Image category holds what it held at the ask"),
		FRL5SharedRigsTestSeam::GetStepRecord(Residency).ReserveSeconds > 0.0 && LiveBytesOf(EDNA3MemoryCategory::Rig) > RigBytesAtTheAsk && LiveBytesOf(EDNA3MemoryCategory::Image) == ImageBytesAtTheAsk);
	On.KeepAlive(FRL5MeshLOD{0});
	On.Fixture.Residency->KeepAlive(FRL5MeshLOD{3});
	const bool bNothingIssued = !FRL5SharedRigsTestSeam::EndFrame(Residency, Expired + 1.0, On.FrameEnd.GetPtrOrNull()) && !Residency.HasTaskInFlight() && Held.NumHeld() == 0;
	bool bNoneReadTwice = true;
	for (int32 Index = 0; Index < Extents.Num(); ++Index)
	{
		bNoneReadTwice &= Held.NumReadsInto(Extents[Index].Offset, static_cast<uint64>(Extents[Index].Entry.size)) <= ReadsAheadOfTheAsk[Index] + 1;
	}
	TestTrue(TEXT("reported again behind the publish: the frame's end issues nothing; one fetch from the ask, no unit read twice"),
		bNothingIssued && Held.NumFlushes == NumFlushes + 1 && bNoneReadTwice && On.Shared->GetFirstLOD().Value == 0u && On.Fixture.GetRig().Rig == On.Shared);
	return true;
}

// A node reporting coarser, from LOD 0 to LOD 2, while its arrival's fetch is in flight: LOD 0, reported within the eviction delay,
// is still the finest in use at the frame's end that takes the gate, which reserves the window from LOD 0, and it is
// published - an arrival issued publishes - with nothing issued behind it and no unit read twice.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyALODReportedCoarserInFlightHasItsArrivalPublished,
	"RigLogic5.RL5.Residency.ANodeReportingCoarserWhileItsArrivalIsInFlightHasTheArrivalPublishedAndNothingIssuedBehindIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyALODReportedCoarserInFlightHasItsArrivalPublished::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this, nullptr, false, 4u))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	const TArray<FUnitExtent> Extents = ExtentsOf(On.Authored.Image->GetBytes());
	TArray<int32> ReadsAheadOfTheAsk;
	for (const FUnitExtent& Extent : Extents)
	{
		ReadsAheadOfTheAsk.Add(Held.NumReadsInto(Extent.Offset, static_cast<uint64>(Extent.Entry.size)));
	}
	On.KeepTheFinestLODAlive();
	const bool bIssued = Residency.HasTaskInFlight() && Held.NumHeld() > 0 && ReadsTheWindow(Held, On.Authored.Image->GetBytes(), 0u);
	On.KeepAlive(FRL5MeshLOD{2});
	On.KeepAlive();
	Held.Release([](int32) { return EStatus::Done; });
	const int32 NumFlushes = Held.NumFlushes;
	const bool bReserved = On.Fixture.TaskEnds() && On.EndFrameAt(1) && Residency.HasTaskInFlight() && Held.NumHeld() == 0
		&& FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency) == 0 && On.Shared->GetFirstLOD().Value == 3u;
	for (int32 Frame = 2; Frame <= 8; ++Frame)
	{
		On.KeepAlive();
		On.EndFrameAt(Frame);
	}
	bool bNoneReadTwice = true;
	for (int32 Index = 0; Index < Extents.Num(); ++Index)
	{
		bNoneReadTwice &= Held.NumReadsInto(Extents[Index].Offset, static_cast<uint64>(Extents[Index].Entry.size)) <= ReadsAheadOfTheAsk[Index] + 1;
	}
	TestTrue(TEXT("the node reporting coarser in flight: the take reserves the window from LOD 0, still in use, it is published whole from LOD 0, and nothing is issued behind it"),
		bIssued && bReserved && bNoneReadTwice && Held.NumFlushes == NumFlushes && On.Shared->GetFirstLOD().Value == 0u && On.Fixture.GetRig().Rig == On.Shared && !Residency.HasTaskInFlight());
	return true;
}

// The finest LOD in use follows the nodes' reports through every way a node moves or ends, each frame's end past the
// eviction delay behind the last, so a LOD in use is one reported in that frame alone: a report at another LOD moves it, a
// node gone reports nothing, a crowd's twenty reports at one LOD are one, and the coarsest key is a LOD like any other;
// with nothing reported the rig, held by nothing, is evicted and every unit fetched for it stays unloaded.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheFinestLODInUseFollowsEveryReport,
	"RigLogic5.RL5.Residency.TheFinestLODInUseFollowsEveryReportMoveAndEndBackToNone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheFinestLODInUseFollowsEveryReport::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this, nullptr, false, 4u))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	const double Spacing = On.Fixture.EvictionDelay + 0.25;
	int32 Frame = 0;
	// LODs 3 and coarser, which the rig from LOD 3 evaluates: no arrival is due. The fixture's node reports at every frame.
	const auto Sampled = [&On, &Residency, &Frame, Spacing]()
	{
		On.KeepAlive();
		FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now + ++Frame * Spacing, On.FrameEnd.GetPtrOrNull());
		return FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency);
	};
	TArray<int32> Samples;
	Residency.KeepAlive(FRL5MeshLOD{6});
	Residency.KeepAlive(FRL5MeshLOD{5});
	Samples.Add(Sampled());
	Residency.KeepAlive(FRL5MeshLOD{6});
	Residency.KeepAlive(FRL5MeshLOD{7});
	Samples.Add(Sampled());
	Residency.KeepAlive(FRL5MeshLOD{6});
	Residency.KeepAlive(FRL5MeshLOD{4});
	Samples.Add(Sampled());
	Residency.KeepAlive(FRL5MeshLOD{6});
	Samples.Add(Sampled());
	Residency.KeepAlive(FRL5MeshLOD{6});
	Residency.KeepAlive(FRL5MeshLOD{3});
	Samples.Add(Sampled());
	Residency.KeepAlive(FRL5MeshLOD{6});
	Samples.Add(Sampled());
	Samples.Add(Sampled());
	for (int32 Node = 0; Node < 20; ++Node)
	{
		Residency.KeepAlive(FRL5MeshLOD{4});
	}
	Samples.Add(Sampled());
	Samples.Add(Sampled());
	On.NodeLOD = INDEX_NONE;
	Samples.Add(Sampled());
	Residency.KeepAlive(FRL5MeshLOD{5});
	Samples.Add(Sampled());
	Samples.Add(Sampled());
	const TArray<int32> Expected = {5, 6, 4, 6, 3, 6, FRL5Residency::CoarsestLOD, 4, FRL5Residency::CoarsestLOD, INDEX_NONE, 5, INDEX_NONE};
	TestTrue(*FString::Printf(TEXT("the finest LOD in use at each frame's end - moved off 5 to 7 and to 4, each node gone taken back, a crowd at 4 one report, the coarsest key the fixture node's: %s"),
		*FString::JoinBy(Samples, TEXT(" "), [](int32 Each) { return FString::FromInt(Each); })), Samples == Expected);
	On.Shared.Reset();
	const bool bRigEvicted = FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now + (Frame + 1) * Spacing, On.FrameEnd.GetPtrOrNull()) && !On.Fixture.GetRig().Rig.IsValid() && On.Fixture.GetRig().Fetch == ERL5ImageFetch::Pending;
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("nothing reported: nothing asked, the rig evicted and every unit fetched for it unloaded"),
		bRigEvicted && !Residency.HasTaskInFlight() && HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock()));
	return true;
}

// A crowd at one LOD, of any size, gone while the arrival it asked for is in flight leaves what one node leaves: its
// reports make one entry, lapsed at the take, which finds the fixture's node's coarsest LOD alone in use, reserves, and
// the arrival is published once into the same rig - an arrival issued publishes - its unload dropping what the fetch
// brought and nothing fetched behind it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyACrowdAtOneLODGoneInFlightLeavesWhatOneNodeLeaves,
	"RigLogic5.RL5.Residency.ACrowdAtOneLODGoneWhileItsArrivalIsInFlightHasItPublishedAsOneNodeDoesWhateverItsSize",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyACrowdAtOneLODGoneInFlightLeavesWhatOneNodeLeaves::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	for (const int32 NumNodes : {1, 9, 16, 100})
	{
		FCoarseRig On;
		if (!On.Build(*this, nullptr, false, 2u))
		{
			return false;
		}
		FRL5Residency& Residency = *On.Fixture.Residency;
		FHeldByteSource& Held = *On.Fixture.Held;
		const uint32 NumRebindsAsked = FRL5SharedRigsTestSeam::GetNumRebindsAsked(Residency);
		const FRL5Residency::FStepRecord AheadOfTheCrowd = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
		for (int32 Node = 0; Node < NumNodes; ++Node)
		{
			Residency.KeepAlive(FRL5MeshLOD{0});
		}
		const bool bIssued = Residency.HasTaskInFlight() && Held.NumHeld() > 0;
		// The crowd's frame ends with its reads held, stamping its report at Now; the crowd is gone behind it.
		const bool bHeldAtTheAsk = !FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()) && Residency.HasTaskInFlight();
		const int32 NumFlushes = Held.NumFlushes;
		Held.Release([](int32) { return EStatus::Done; });
		const double Expired = On.Now + 2.0 * On.Fixture.EvictionDelay;
		On.KeepAlive();
		const bool bReserved = On.Fixture.TaskEnds() && FRL5SharedRigsTestSeam::EndFrame(Residency, Expired, On.FrameEnd.GetPtrOrNull()) && Residency.HasTaskInFlight() && Held.NumHeld() == 0;
		const int32 FinestAtTheTake = FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency);
		On.KeepAlive();
		On.EndFramesPolling(Expired);
		On.KeepAlive();
		On.EndFramesPolling(Expired + On.FrameSeconds);
		FRL5Residency::WaitForReleases();
		bool bOnePublishOfOneFetch = true;
		const FRL5Residency::FStepRecord Behind = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
		bOnePublishOfOneFetch = Behind.NumPublishes == AheadOfTheCrowd.NumPublishes + 1u && Behind.NumFetches == AheadOfTheCrowd.NumFetches + 1u;
		TestTrue(*FString::Printf(TEXT("%d nodes at LOD 0 gone in flight: the take finds the fixture's node's coarsest LOD alone in use (%d), reserves, and the arrival of the one fetch is published once into the same rig, whole from LOD 0; nothing is fetched behind it and its unload drops what the fetch brought"), NumNodes, FinestAtTheTake),
			bIssued && bHeldAtTheAsk && bReserved && bOnePublishOfOneFetch && FinestAtTheTake == FRL5Residency::CoarsestLOD && Held.NumFlushes == NumFlushes
			&& On.Shared->GetFirstLOD().Value == 0u && On.Fixture.GetRig().Rig == On.Shared && FRL5SharedRigsTestSeam::GetNumRebindsAsked(Residency) != NumRebindsAsked && HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock()));
	}
	return true;
}

// Under an eviction delay of 0 and of -1 an arrival issued publishes, its LOD reported at the ask alone: the frame's end that
// takes its gate with that LOD lapsed - reported in no frame behind the ask - reserves, the next publishes, the unload behind
// the publish drops what was compiled, and a frame's end behind it with the LOD reported again issues nothing: one fetch from
// the ask, no unit read twice.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAStandingClaimNotEvaluatedAtItsTakeUnderNoGrace,
	"RigLogic5.RL5.Residency.UnderNoGraceAStandingClaimWhoseNodeIsNotEvaluatedAtItsArrivalsTakeHasItPublishedAndNothingReadTwice",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAStandingClaimNotEvaluatedAtItsTakeUnderNoGrace::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	for (const int32 Delay : {0, -1})
	{
		FCoarseRig On;
		if (!On.Build(*this))
		{
			return false;
		}
		const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), Delay);
		FRL5Residency& Residency = *On.Fixture.Residency;
		FHeldByteSource& Held = *On.Fixture.Held;
		const TArray<FUnitExtent> Extents = ExtentsOf(On.Authored.Image->GetBytes());
		TArray<int32> ReadsAheadOfTheAsk;
		for (const FUnitExtent& Extent : Extents)
		{
			ReadsAheadOfTheAsk.Add(Held.NumReadsInto(Extent.Offset, static_cast<uint64>(Extent.Entry.size)));
		}
		const int32 NumFlushes = Held.NumFlushes;
		On.KeepTheFinestLODAlive();
		const bool bIssued = Residency.HasTaskInFlight() && Held.NumHeld() > 0;
		// The frame's end of the ask's frame, its reads held: it stamps the report and takes nothing.
		const bool bHeldAtTheFirst = !On.EndFrameAt(1) && Residency.HasTaskInFlight();
		Held.Release([](int32) { return EStatus::Done; });
		const bool bGated = bIssued && On.Fixture.TaskEnds();
		int32 PublishedAt = INDEX_NONE;
		for (int32 Frame = 2; Frame <= 8; ++Frame)
		{
			On.EndFrameAt(Frame);
			PublishedAt = PublishedAt == INDEX_NONE && On.Shared->GetFirstLOD().Value == 0u ? Frame : PublishedAt;
		}
		On.KeepAlive();
		const bool bNothingIssued = !On.EndFrameAt(9) && !Residency.HasTaskInFlight() && Held.NumHeld() == 0;
		bool bNoneReadTwice = true;
		for (int32 Index = 0; Index < Extents.Num(); ++Index)
		{
			bNoneReadTwice &= Held.NumReadsInto(Extents[Index].Offset, static_cast<uint64>(Extents[Index].Entry.size)) <= ReadsAheadOfTheAsk[Index] + 1;
		}
		TestTrue(*FString::Printf(TEXT("delay %d: the LOD reported at the ask alone, the arrival is reserved at the take's frame's end and published at the next, its units unloaded behind it, and the frame's end with the LOD reported again issues nothing: one fetch, no unit read twice"), Delay),
			bIssued && bHeldAtTheFirst && bGated && PublishedAt == 3 && bNothingIssued && Held.NumFlushes == NumFlushes + 1 && bNoneReadTwice
			&& On.Fixture.GetRig().Rig == On.Shared && HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock()));
	}
	return true;
}

// Two Advances with no report between them, under an eviction delay of 0: the subsystem's Advance with no FrameEnd finds
// the LOD reported finer in use and takes nothing of its arrival, and FinishAllCompilation's Advances behind it - the frame's report
// left standing by both, so the LOD is still in use at their time - take the gate, reserve, schedule and publish: the LOD
// reported stands when it returns, one fetch issued for it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyFinishUnderNoGracePublishesWithNoEvaluation,
	"RigLogic5.RL5.Residency.UnderNoGraceFinishAllCompilationBringsAClaimedLODInWithNoEvaluationBetweenItsAdvances",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyFinishUnderNoGracePublishesWithNoEvaluation::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	IAssetCompilingManager* Manager = FindRigCompilingManager();
	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestNotNull(TEXT("the rigs' compiling manager"), Manager) || !Authored.Image.IsValid())
	{
		return false;
	}
	const FStreamInEditor Streams;
	FStreamedAsset Stored;
	if (!Stored.Store(*this, TEXT("FinishUnderNoGrace"), Authored.Image->GetBytes()))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Stored.Asset);
	if (!TestTrue(TEXT("the asset's residency, over a streamed image"), Residency.IsValid() && Residency->GetImage()->IsStreamed()))
	{
		return false;
	}
	Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	Manager->FinishAllCompilation();
	const TSharedPtr<FRL5SharedRig> Shared = Residency->GetRig().Rig;
	if (!TestTrue(TEXT("FinishAllCompilation makes the rig of the coarsest LOD reported"), Shared.IsValid() && Shared->GetFirstLOD().Value == 1u))
	{
		return false;
	}
	Residency->KeepAlive(FRL5MeshLOD{0});
	const bool bIssued = Residency->HasTaskInFlight();
	const FSetByCode NoGrace(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 0);
	FRL5SharedRigsTestSeam::Advance(*Rigs, FPlatformTime::Seconds());
	const bool bTakesNothing = Residency->HasTaskInFlight() && Shared->GetFirstLOD().Value == 1u;
	const uint32 NumFetches = FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFetches;
	Manager->FinishAllCompilation();
	TestTrue(TEXT("the report issues the arrival, an Advance with no FrameEnd takes none of it, and FinishAllCompilation, nothing reported between its Advances, brings the LOD reported into the same rig, nothing left in flight"),
		bIssued && bTakesNothing && Residency->GetRig().Rig == Shared && Shared->GetFirstLOD().Value == 0u && !Residency->HasTaskInFlight() && !Residency->GetImage()->HasFetchInFlight());
	TestEqual(TEXT("no fetch is issued behind the report's"), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFetches, NumFetches);
	return true;
}

// The failed read of an arrival's fetch ends the step at the next frame's end, nothing published: the rig at the LODs it
// had, its verdict the miss's - one warning, the retry delay - and the residency Idle behind the take, the image unlocked.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAFailedReadOfAnArrivalEndsItsStep,
	"RigLogic5.RL5.Residency.AFailedReadOfAnArrivalEndsTheStepAtTheNextFrameEndPublishingNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAFailedReadOfAnArrivalEndsItsStep::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of a finer LOD's units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	FRL5Residency& Residency = *On.Fixture.Residency;
	const uint32 NumRebindsAsked = FRL5SharedRigsTestSeam::GetNumRebindsAsked(Residency);
	On.KeepTheFinestLODAlive();
	const int32 NumReads = On.Fixture.Held->NumHeld();
	On.Fixture.Held->Release([NumReads](int32 Read) { return Read + 1 == NumReads ? EStatus::Failed : EStatus::Done; });
	const bool bEnded = On.Fixture.TaskEnds();
	const bool bWaitsForTheFrameEnd = !FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, nullptr) && Residency.HasTaskInFlight();
	On.KeepAlive();
	const bool bTaken = On.EndFrameAt(1) && !Residency.HasTaskInFlight() && !On.Fixture.Image->IsLocked();
	On.KeepAlive();
	const bool bRetryWaits = !On.EndFrameAt(2) && On.Fixture.Held->NumHeld() == 0;
	TestTrue(TEXT("the failed read lands, its task ends, its result waits for a frame's end, which takes it: nothing published - the miss alone moved what a Bind finds -, the rig at LOD 1, Resident, and the retry delay holds the next fetch off"),
		NumReads > 1 && bEnded && bWaitsForTheFrameEnd && bTaken && bRetryWaits && FRL5SharedRigsTestSeam::GetNumRebindsAsked(Residency) == NumRebindsAsked + 1u
		&& On.Shared->GetFirstLOD().Value == 1u && On.Fixture.GetRig().Rig == On.Shared && On.Fixture.GetRig().Fetch == ERL5ImageFetch::Resident);
	return true;
}

// What a publish lets go ends in the release's task, never in the publish: over a rig standing from LOD 1 with one holder
// mapped there and nothing else holding its mapping, the arrival from LOD 0, published once, swaps the holder's mapping
// and the rig's names for its own, and once the release is waited for the former mapping has ended and the release counted
// one mapping and one set of names; the mapping published stands. Four nodes' caches of it, behind a pass Map's publish
// over it and that publish's release, cost one node release, which ends and counts it. The counts are the release's
// task's wherever it runs: with no worker, on the thread that launches it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAPublishEndsWhatItLetsGoOnTheReleasesWorker,
	"RigLogic5.RL5.Residency.TheMappingAndTheNamesAPublishLetsGoEndOnTheReleasesWorker",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAPublishEndsWhatItLetsGoOnTheReleasesWorker::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const TCHAR* const Unprefixed[] = {TEXT("")};
	FCoarseRig On;
	FAnimNodeFixture Meshes;
	if (!On.Build(*this))
	{
		return false;
	}
	Meshes.BuildSkeletalMesh(Unprefixed);
	FRL5Residency& Residency = *On.Fixture.Residency;
	On.Shared->GetMapping(*Meshes.Mesh, ERL5NameCheck::Skip);
	On.EndFramesPolling(On.Now);
	FRL5Residency::WaitForReleases();
	const TWeakPtr<const FRL5MeshMapping> Former = HeldMappingOf(*On.Shared, *Meshes.Mesh);
	if (!TestTrue(TEXT("the holder is mapped at the rig's first LOD by the pass the frame's end launches"), HeldMappingOf(*On.Shared, *Meshes.Mesh).IsValid() && HeldMappingOf(*On.Shared, *Meshes.Mesh)->GetFirstLOD().Value == 1u))
	{
		return false;
	}
	const FRL5ReleaseCounts Ahead = *FRL5SharedRigsTestSeam::GetTestRecord(*On.Shared);
	const uint32 PublishesAhead = FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes;
	On.KeepTheFinestLODAlive();
	const bool bIssued = Residency.HasTaskInFlight() && On.Fixture.Held->NumHeld() > 0;
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	int32 Frame = 1;
	for (; Frame <= 16 && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes == PublishesAhead; ++Frame)
	{
		On.EndFrameAt(Frame);
	}
	FRL5Residency::WaitForReleases();
	const FRL5ReleaseCounts Published = *FRL5SharedRigsTestSeam::GetTestRecord(*On.Shared);
	TestTrue(TEXT("the arrival is published once into the same rig, the holder's mapping whole from LOD 0"),
		bIssued && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes == PublishesAhead + 1u && On.Shared->GetFirstLOD().Value == 0u && HeldMappingOf(*On.Shared, *Meshes.Mesh).IsValid() && HeldMappingOf(*On.Shared, *Meshes.Mesh)->GetFirstLOD().Value == 0u);
	TestFalse(TEXT("the mapping the holder held has ended"), Former.IsValid());
	TestEqual(TEXT("the release ended and counted the one mapping the publish let go"), Published.NumMappingsDestroyed, Ahead.NumMappingsDestroyed + 1u);
	TestEqual(TEXT("and the rig's former names"), Published.NumRigNamesDestroyed, Ahead.NumRigNamesDestroyed + 1u);

	// The caches of four nodes on the mesh that evaluated the mapping published, which a pass Map publishes over.
	TSharedPtr<const FRL5MeshMapping> Cached[4];
	for (TSharedPtr<const FRL5MeshMapping>& Each : Cached)
	{
		Each = HeldMappingOf(*On.Shared, *Meshes.Mesh);
	}
	const TWeakPtr<const FRL5MeshMapping> Evaluated = HeldMappingOf(*On.Shared, *Meshes.Mesh);
	for (; Frame <= 32 && Residency.HasTaskInFlight(); ++Frame)
	{
		On.EndFrameAt(Frame);
	}
	const bool bLaunched = FRL5SharedRigsTestSeam::LaunchMapPass(Residency, 0u);
	for (; Frame <= 32 && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes == PublishesAhead + 1u; ++Frame)
	{
		On.EndFrameAt(Frame);
	}
	FRL5Residency::WaitForReleases();
	const FRL5ReleaseCounts Republished = *FRL5SharedRigsTestSeam::GetTestRecord(*On.Shared);
	if (!TestTrue(TEXT("a pass Map published behind it lets that mapping go, which stands behind the release for the caches, and the release counted none of it"),
		bLaunched && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes == PublishesAhead + 2u && Evaluated.IsValid() && HeldMappingOf(*On.Shared, *Meshes.Mesh).Get() != Cached[0].Get()
		&& Republished.NumMappingsDestroyed == Published.NumMappingsDestroyed && Republished.NumNodeReleases == Published.NumNodeReleases))
	{
		return false;
	}
	for (TSharedPtr<const FRL5MeshMapping>& Each : Cached)
	{
		FRL5SharedRigsTestSeam::LetGo(*On.Shared, nullptr, MoveTemp(Each));
	}
	FRL5SharedRigsTestSeam::LetGo(*On.Shared, On.Shared->GetMapping(*Meshes.Mesh, ERL5NameCheck::Skip).Mesh, nullptr);
	FRL5Residency::WaitForReleases();
	const FRL5ReleaseCounts LetGo = *FRL5SharedRigsTestSeam::GetTestRecord(*On.Shared);
	TestTrue(TEXT("the four caches let go cost one node release, which ended and counted that mapping; a capture the holder holds as well, none"),
		!Evaluated.IsValid() && HeldMappingOf(*On.Shared, *Meshes.Mesh).IsValid() && LetGo.NumNodeReleases == Republished.NumNodeReleases + 1u
		&& LetGo.NumMappingsDestroyed == Republished.NumMappingsDestroyed + 1u);
	return true;
}

// The holder of a collected mesh is mapped by no pass: the purge drops it, handing the release nothing while a node
// holds its capture; the frame's end launches no task and asks no rebind; where STATS is compiled, nothing is
// published and the node's let-go of the capture ends it in one node release.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheHolderOfACollectedMeshIsMappedByNoPass,
	"RigLogic5.RL5.Residency.TheHolderOfACollectedMeshIsMappedByNoPass",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheHolderOfACollectedMeshIsMappedByNoPass::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const TCHAR* const Unprefixed[] = {TEXT("")};
	FCoarseRig On;
	FAnimNodeFixture Meshes;
	if (!On.Build(*this))
	{
		return false;
	}
	Meshes.BuildSkeletalMesh(Unprefixed);
	FRL5Residency& Residency = *On.Fixture.Residency;
	// The capture a node bound to the unmapped holder holds.
	TSharedPtr<const FRL5MeshCapture> Held = On.Shared->GetMapping(*Meshes.Mesh, ERL5NameCheck::Skip).Mesh;
	const TWeakPtr<const FRL5MeshCapture> Capture = Held;
	const TWeakObjectPtr<USkeletalMesh> Mesh = Meshes.Mesh.Get();
	Meshes.Mesh.Reset();
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	FRL5Residency::WaitForReleases();
	const FRL5ReleaseCounts AheadOfThePurge = *FRL5SharedRigsTestSeam::GetTestRecord(*On.Shared);
	Residency.Purge();
	FRL5Residency::WaitForReleases();
	const FRL5ReleaseCounts Ahead = *FRL5SharedRigsTestSeam::GetTestRecord(*On.Shared);
	if (!TestTrue(TEXT("the mesh is collected, its holder dropped, its unmapped capture held by the node alone, the release ended nothing"),
		!Mesh.IsValid() && FRL5SharedRigsTestSeam::GetNumLiveHolders(*On.Shared) == 0 && Held.IsUnique() && Ahead.NumNodeReleases == AheadOfThePurge.NumNodeReleases))
	{
		return false;
	}
	const FRL5Residency::FStepRecord RecordAhead = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	const uint32 RebindsAskedAhead = FRL5SharedRigsTestSeam::GetNumRebindsAsked(Residency);
	FRL5SharedRigsTestSeam::LetGo(*On.Shared, MoveTemp(Held), nullptr);
	On.EndFrameAt(1);
	TestTrue(TEXT("the frame's end launches no pass and asks no rebind"),
		!Residency.HasTaskInFlight() && FRL5SharedRigsTestSeam::GetNumRebindsAsked(Residency) == RebindsAskedAhead);
	TestTrue(TEXT("and publishes nothing"),
		FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes == RecordAhead.NumPublishes && FRL5SharedRigsTestSeam::GetStepRecord(Residency).MapSeconds == RecordAhead.MapSeconds);
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("the capture the node held ends in one node release"),
		!Capture.IsValid() && FRL5SharedRigsTestSeam::GetTestRecord(*On.Shared)->NumNodeReleases == Ahead.NumNodeReleases + 1u);
	return true;
}

// A pass holds none of the holders it maps: a holder its collected mesh's purge drops while its pass is out leaves the
// rig no holder behind the publish; where STATS is compiled, neither the purge nor the node's let-go of the capture
// launches anything, as the pass holds the capture, and the mapping the pass made for it ends in the publish's release,
// counted.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAHolderDroppedWhileItsPassIsOutIsPublishedNothing,
	"RigLogic5.RL5.Residency.AHolderDroppedWhileItsPassIsOutIsPublishedNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAHolderDroppedWhileItsPassIsOutIsPublishedNothing::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const TCHAR* const Unprefixed[] = {TEXT("")};
	FCoarseRig On;
	FAnimNodeFixture Meshes;
	if (!On.Build(*this))
	{
		return false;
	}
	Meshes.BuildSkeletalMesh(Unprefixed);
	FRL5Residency& Residency = *On.Fixture.Residency;
	TSharedPtr<const FRL5MeshCapture> Held = On.Shared->GetMapping(*Meshes.Mesh, ERL5NameCheck::Skip).Mesh;
	const TWeakObjectPtr<USkeletalMesh> Mesh = Meshes.Mesh.Get();
	FRL5Residency::WaitForReleases();
	const FRL5ReleaseCounts Ahead = *FRL5SharedRigsTestSeam::GetTestRecord(*On.Shared);
	const uint32 PublishesAhead = FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes;
	const bool bLaunched = FRL5SharedRigsTestSeam::LaunchMapPass(Residency, On.Shared->GetFirstLOD().Value);
	Meshes.Mesh.Reset();
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	Residency.Purge();
	const bool bDropped = !Mesh.IsValid() && FRL5SharedRigsTestSeam::GetNumLiveHolders(*On.Shared) == 0;
	const bool bSharedWithThePass = !Held.IsUnique();
	FRL5SharedRigsTestSeam::LetGo(*On.Shared, MoveTemp(Held), nullptr);
	if (!TestTrue(TEXT("behind the pass's launch the mesh is collected and its holder dropped; the pass holds the capture the node lets go"), bLaunched && bDropped && bSharedWithThePass))
	{
		return false;
	}
	// The publish is a pass Map's take's one rebind asked.
	const uint32 RebindsAskedAhead = FRL5SharedRigsTestSeam::GetNumRebindsAsked(Residency);
	for (int32 Frame = 1; Frame <= 16 && FRL5SharedRigsTestSeam::GetNumRebindsAsked(Residency) == RebindsAskedAhead; ++Frame)
	{
		On.EndFrameAt(Frame);
	}
	TestTrue(TEXT("the pass is published and the rig lists no holder"),
		FRL5SharedRigsTestSeam::GetNumRebindsAsked(Residency) == RebindsAskedAhead + 1u && FRL5SharedRigsTestSeam::GetNumLiveHolders(*On.Shared) == 0);
	FRL5Residency::WaitForReleases();
	const FRL5ReleaseCounts Behind = *FRL5SharedRigsTestSeam::GetTestRecord(*On.Shared);
	TestTrue(TEXT("published once, and the mapping made for it ends in the publish's release, counted; the purge and the let-go launched nothing"),
		FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes == PublishesAhead + 1u && Behind.NumMappingsDestroyed == Ahead.NumMappingsDestroyed + 1u
		&& Behind.NumNodeReleases == Ahead.NumNodeReleases);
	return true;
}

// The game thread waits for no task of an arrival: from the finer report to the publish, each frame's end behind the
// task it takes ending, no wait for a task is made on the game thread; one made there for a task in flight is counted.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheGameThreadWaitsForNoTaskOfAnArrival,
	"RigLogic5.RL5.Residency.TheGameThreadWaitsForNoTaskOfAnArrivalFromItsClaimToItsPublish",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheGameThreadWaitsForNoTaskOfAnArrival::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	const auto Ended = [&Residency]() { return !Residency.HasTaskInFlight() || Residency.IsTaskComplete(); };
	const uint32 NumWaits = FRL5SharedRigsTestSeam::GetNumTaskWaitsOnTheGameThread(Residency);
	const bool bLinked = On.LinkTheFinestLOD(*this);
	bool bEnded = true;
	for (int32 Frame = 0; Frame < 16 && bEnded && FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()); ++Frame)
	{
		bEnded = WaitUntil(Ended);
	}
	TestTrue(TEXT("each task of the arrival ended within half a minute of the frame end that launched it, polled for"), bEnded);
	TestTrue(TEXT("the arrival stands: the same rig, whole from LOD 0"), bLinked && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u);
	TestEqual(TEXT("from the report to the publish no wait for a task was made on the game thread"), FRL5SharedRigsTestSeam::GetNumTaskWaitsOnTheGameThread(Residency), NumWaits);

	if (!TestTrue(TEXT("a pass Map of the live holders is launched"), FRL5SharedRigsTestSeam::LaunchMapPass(Residency, 0u)))
	{
		return false;
	}
	if (!TestTrue(TEXT("the pass Map ended within half a minute, polled for"), WaitUntil(Ended)))
	{
		return false;
	}
	Residency.WaitForTask();
	TestEqual(TEXT("a wait made on the game thread for a task in flight, ended and not taken, is counted"), FRL5SharedRigsTestSeam::GetNumTaskWaitsOnTheGameThread(Residency), NumWaits + 1u);
	TestTrue(TEXT("the frame's end behind it takes the pass"), FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()));
	return true;
}

// Every unload of a residency is a task's, on its worker: from ahead of the first use's fetch to the publish of a finer
// LOD's arrival, the tasks waited for by polling alone, no unload is made on the game thread, and behind the publish
// the units are unloaded.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyNoUnloadIsMadeOnTheGameThread,
	"RigLogic5.RL5.Residency.NoUnloadIsMadeOnTheGameThreadFromTheFirstUseToThePublish",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyNoUnloadIsMadeOnTheGameThread::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	const bool bLinked = On.LinkTheFinestLOD(*this);
	On.EndFramesPolling(On.Now);
	TestTrue(TEXT("the arrival stands - the same rig, whole from LOD 0 - and behind its publish the image holds the inline units alone"),
		bLinked && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u && HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock()));
	TestNoneOnTheGameThread(*this, TEXT("no unload launched by the first use's take or by the publish's was made on the game thread"), FDNA3ImageTestSeam::GetNumUnloadsOnTheGameThread(*On.Fixture.Image), 0u);
	bool bCounted = false;
	{
		FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Locked = On.Fixture.Image->TryLockToFetch();
		if (Locked.IsValid())
		{
			const uint32 AheadOfTheUnload = FDNA3ImageTestSeam::GetNumUnloadsOnTheGameThread(*On.Fixture.Image);
			static_cast<void>(Locked.Unload(nullptr));
			bCounted = FDNA3ImageTestSeam::GetNumUnloadsOnTheGameThread(*On.Fixture.Image) == AheadOfTheUnload + 1u;
		}
	}
	TestTrue(TEXT("an unload made on the game thread is counted"), bCounted);
	return true;
}

// A node that turns finer while an arrival is out holds that arrival's unload off at its publish: over a rig of three
// LODs standing from LOD 2, a node at LOD 1 issues at its report the fetch of what the window from LOD 1 adds - nothing:
// the authored rig lists no unit at LOD 1 or 2 and an arrival asks no Singleton -, and the node moved to LOD 0
// behind its gate is alive where the frame's end takes pass Compile, so its publish moves the rig to LOD 1 and launches
// no unload, and that frame's end issues the arrival from LOD 0, which finds the window from LOD 1 resident; the take of
// its own publish launches the unload.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAFinerClaimAtThePublishHoldsItsUnloadOff,
	"RigLogic5.RL5.Residency.AClaimTurnedFinerWhileAnArrivalIsOutHoldsThatArrivalsUnloadOffAtItsPublish",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAFinerClaimAtThePublishHoldsItsUnloadOff::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this, nullptr, false, 3u))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	const auto Ended = [&Residency]() { return Residency.IsTaskComplete(); };
	On.KeepAlive(FRL5MeshLOD{1});
	On.KeepAlive();
	// The window from LOD 1 adds no unit of a chunk to the rig's from LOD 2 - the authored rig lists none at LOD 1 or 2 -
	// and asks no Singleton: its fetch reads nothing.
	const bool bIssued = Residency.HasTaskInFlight() && On.Fixture.Held->NumHeld() == 0;
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	const bool bGated = bIssued && WaitUntil(Ended);
	const bool bTheWindow = bGated && HoldsTheWindowAlone(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency), [](uint32, uint32) { return 1u; }, [](uint32, uint32) { return TOptional<uint32>(2u); });
	const bool bLinked = bTheWindow && FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()) && WaitUntil(Ended);
	On.KeepTheFinestLODAlive();
	// The task launched behind the publish holds reads: it is the gate behind the next fetch, never an unload, which reads none.
	const bool bPublished = bLinked && FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()) && Residency.HasTaskInFlight() && !Residency.IsTaskComplete() && On.Fixture.Held->NumHeld() > 0;
	TestTrue(TEXT("the arrival from LOD 1 is published into the same rig, its take launched no unload and the same frame's end issued the arrival from LOD 0, which reads what LOD 0 adds and no unit of the window from LOD 1"),
		bPublished && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 1u && ReadsTheWindow(*On.Fixture.Held, On.Authored.Image->GetBytes(), 0u)
		&& !ReadsTheWindow(*On.Fixture.Held, On.Authored.Image->GetBytes(), 1u));
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	On.EndFramesPolling(On.Now);
	TestTrue(TEXT("the arrival from LOD 0 behind it stands in the same rig, and the take of its publish launches the unload of the rig's set"),
		On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u && HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock()));
	return true;
}

// A rig the residency evicts ends on the release's worker, never on the game thread: behind the eviction delay the
// frame's end lets the rig no LOD in use holds go, and once the release is waited for it has ended with its own record
// counting no end on the game thread; a rig whose last reference ends on the game thread is counted in its record.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnEvictedRigEndsOnTheReleasesWorker,
	"RigLogic5.RL5.Residency.ARigTheResidencyEvictsEndsOnTheReleasesWorkerAndNeverOnTheGameThread",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnEvictedRigEndsOnTheReleasesWorker::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	const TSharedRef<const FRL5ReleaseCounts> Record = FRL5SharedRigsTestSeam::GetTestRecord(*On.Shared);
	const TWeakPtr<FRL5SharedRig> Made = On.Shared;
	On.Shared.Reset();
	On.NodeLOD = INDEX_NONE;
	const bool bRigEvicted = FRL5SharedRigsTestSeam::EndFrame(*On.Fixture.Residency, On.Now + 1000.0, On.FrameEnd.GetPtrOrNull());
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("behind the eviction delay the frame's end evicts the rig, and the release ends it"), bRigEvicted && !Made.IsValid() && !On.Fixture.GetRig().Rig.IsValid());
	TestNoneOnTheGameThread(*this, TEXT("no rig ended on the game thread"), Record->NumRigsDestroyedOnTheGameThread, 0u);
	FRL5Configuration Configuration;
	Configuration.FloatingPointType = FRL5Configuration(n2io::PersistentId(), nullptr).FloatingPointType;
	TSharedPtr<FRL5SharedRig> EndedHere = ValueOrNull(FRL5SharedRig::Create(On.Authored.Image->TryLock(), Configuration, FRL5RigLOD()));
	const bool bMade = EndedHere.IsValid();
	const TSharedPtr<const FRL5ReleaseCounts> EndedHereRecord = bMade ? TSharedPtr<const FRL5ReleaseCounts>(FRL5SharedRigsTestSeam::GetTestRecord(*EndedHere)) : nullptr;
	EndedHere.Reset();
	TestTrue(TEXT("a rig whose last reference ends on the game thread is counted"), bMade && EndedHereRecord->NumRigsDestroyedOnTheGameThread == 1u);
	return true;
}

// From an arrival's gate, launched with its fetch, to its schedule a task holds the locked image - from the issue and
// at every frame's end - so no unload reaches the units a pass compiles; the take of the schedule publishes and launches
// the task that unloads alone, and the frame's end behind it finds the rig's set unloaded and every other unit as it
// stood where the fetch landed.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyATaskHoldsTheLockedImageFromTheGateToTheSchedule,
	"RigLogic5.RL5.Residency.ATaskHoldsTheLockedImageFromAnArrivalsGateToItsScheduleAndThePublishsUnloadTakesTheSetAlone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyATaskHoldsTheLockedImageFromTheGateToTheSchedule::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	const rl5::RigLogic& Library = On.Shared->GetRigLogic().GetLibraryRig();
	On.KeepTheFinestLODAlive();
	const bool bIssued = Residency.HasTaskInFlight() && On.Fixture.Held->NumHeld() > 0 && !On.Fixture.Image->TryLock().IsValid();
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	const TArray<FUnitState> Landed = On.Fixture.TaskEnds() ? UnitsOf(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency)) : TArray<FUnitState>();
	// The frame's end that schedules is the first behind which LOD 0 is resident in the library's rig.
	bool bScheduled = false;
	bool bATaskHoldsTheLockedImage = true;
	for (int32 Frame = 0; !bScheduled && Frame < 8; ++Frame)
	{
		WaitUntil([&Residency]() { return !Residency.HasTaskInFlight() || Residency.IsTaskComplete(); });
		const bool bMoved = FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull());
		bATaskHoldsTheLockedImage &= bMoved && Residency.HasTaskInFlight() && !On.Fixture.Image->TryLock().IsValid();
		bScheduled = static_cast<bool>(Library.resident(0u));
	}
	if (!TestTrue(TEXT("from the gate to the schedule a task holds the locked image, from the issue and at every frame's end, the residency moving at each, and the frame's end that schedules publishes and launches the task that unloads alone, which takes it again"),
		bIssued && Landed.Num() > 0 && bScheduled && bATaskHoldsTheLockedImage && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u))
	{
		return false;
	}
	const auto Ended = [&Residency]() { return Residency.IsTaskComplete(); };
	const bool bUnloadTaken = WaitUntil(Ended) && FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()) && !Residency.HasTaskInFlight();
	const TArray<FUnitState> Behind = UnitsOf(On.Fixture.Image->TryLock());
	bool bTheSetUnloaded = Behind.Num() == Landed.Num();
	for (int32 Index = 0; bTheSetUnloaded && Index < Behind.Num(); ++Index)
	{
		FUnitState Expected = Landed[Index];
		if (IsOfTheRigsSet(Expected))
		{
			Expected.Status = n2io::UnitStatus::Unfetched;
		}
		bTheSetUnloaded &= Behind[Index] == Expected;
	}
	TestTrue(TEXT("the take of the publish launches the task that unloads alone, and the frame's end behind it finds the rig's set unloaded, every other unit as it stood where the fetch landed"),
		bUnloadTaken && bTheSetUnloaded && HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock()));
	return true;
}

// Two arrivals in flight for one rig: the residency's plan linked on its task, another arrival's reserve, link and
// schedule land ahead of its schedule. That schedule answers StalePlan and changes nothing - the generation, the
// first LOD, LOD 0 with no plan, every object at LOD 1 as the other's schedule left it -, the plan keeps its units
// and is linked again on the task, nothing fetched again, and the frame's end behind that link schedules it: the rig
// whole from LOD 0, every object bit for bit a whole rig's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAStalePlanIsLinkedAgainOnTheTask,
	"RigLogic5.RL5.Residency.OfTwoArrivalsInFlightForOneRigTheLaterScheduleIsLinkedAgainOnTheTaskAndScheduledBehindIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAStalePlanIsLinkedAgainOnTheTask::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	// The other arrival: every unit type the rig has a module for, at the one LOD of a fragment of the same asset the rig
	// is not made of; a unit type left unreserved there would leave that LOD and every finer one without a plan.
	const TSharedPtr<FDNA3Image> Other = FDNA3ImageTestSeam::Load(AuthorLODImageBytes(*this, 0u, 2u)).Image;
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedOther = Other.IsValid() ? Other->TryLock() : FDNA3ImageLock<UE::DNA3Module::FFixedResidency>();
	if (!TestTrue(TEXT("an image of two fragments the rig is not made of"), Other.IsValid() && LockedOther->GetDNA().fragments().size() == 2u) || !On.LinkTheFinestLOD(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	const int32 NumFlushes = On.Fixture.Held->NumFlushes;
	FRL5RigLogic& Rig = FRL5SharedRigsTestSeam::GetRigLogicOf(Residency, On.FrameEnd.GetValue());
	const dna3::Fragment& Arriving = *LockedOther->GetDNA().fragments()[1];
	TArray<rl5::CompilationId> Ids;
	for (const rl5::UnitType UnitType : Rig.GetUnitTypes())
	{
		Ids.Add(rl5::CompilationId{Arriving.assetId(), Arriving.fragmentId(), 0u, UnitType});
	}
	const pma::ScopedPtr<rl5::Reservation> Reservation = pma::makeScoped<rl5::Reservation>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Rig));
	const pma::ScopedPtr<rl5::EvaluationPlan> OtherPlan = pma::makeScoped<rl5::EvaluationPlan>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Rig));
	rl5::Result OtherLinked = Rig.Reserve(Arriving, Ids, Reservation.get());
	if (OtherLinked)
	{
		const FRL5RigLogic& Linking = Rig;
		// Waited for whole: it reads the test's locals. An id whose compile finds no unit is still amended.
		UE::Tasks::Launch(UE_SOURCE_LOCATION, [&Linking, &Arriving, &Reservation, &OtherPlan, &Ids, &OtherLinked]()
		{
			const pma::ScopedPtr<rl5::Compilation> Compilation = pma::makeScoped<rl5::Compilation>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Rig));
			OtherLinked = Linking.GetLibraryRig().compile(Arriving, *Reservation, rl5::ConstArrayView<rl5::CompilationId>(Ids.GetData(), static_cast<std::size_t>(Ids.Num())), Compilation.get());
			OtherLinked = OtherLinked ? Linking.Amend(Compilation.get(), OtherPlan.get()) : OtherLinked;
			OtherLinked = OtherLinked ? Linking.Link(OtherPlan.get()) : OtherLinked;
		}).Wait();
		// Every compile over it returned: closed ahead of the schedule, as the residency closes its own.
		const rl5::Result Discarded = Rig.Discard(Reservation.get());
		OtherLinked = OtherLinked ? Discarded : OtherLinked;
	}
	const bool bOtherScheduled = OtherLinked && Rig.Schedule(OtherPlan.get());
	if (!TestTrue(TEXT("the other arrival is reserved and scheduled at the frame's end, compiled, amended and linked on a task"), bOtherScheduled))
	{
		return false;
	}
	const uint64 Generation = Rig.GetLibraryRig().generation();
	// LOD 0, its units reserved and not scheduled, has no plan: an evaluation there runs nothing.
	const auto IsNotResidentAtTheFinest = [&On]()
	{
		const TUniquePtr<FRL5RigInstance> Instance = FRL5RigInstance::Create(On.Shared->GetRigLogic(), 1u);
		return Instance.IsValid() && Instance->GetLibraryInstance().setLOD(0u, 0u) && On.Shared->GetRigLogic().Evaluate(*Instance).status == rl5::Status::NotResident;
	};
	const bool bNotResidentAhead = IsNotResidentAtTheFinest();
	const TArray<float> AtTheCoarsest = OutputsByIdAt(On.Shared->GetRigLogic(), On.Authored, 1u);
	const bool bLinkedAgain = FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()) && Residency.HasTaskInFlight();
	const double Compiled = FRL5SharedRigsTestSeam::GetStepRecord(Residency).CompileSeconds;
	TestTrue(TEXT("the take of pass Compile times its link as its compile, and no link of a stale plan is taken yet"), Compiled > 0.0 && FRL5SharedRigsTestSeam::GetStepRecord(Residency).LinkSeconds == 0.0);
	TestTrue(TEXT("the residency's schedule behind it changes nothing - the generation, the first LOD, LOD 0 not resident and evaluating nothing, every object at LOD 1 - and its plan is linked again on the task"),
		bLinkedAgain && Rig.GetLibraryRig().generation() == Generation && On.Shared->GetFirstLOD().Value == 1u && !Rig.GetLibraryRig().resident(0u)
		&& bNotResidentAhead && IsNotResidentAtTheFinest()
		&& AtTheCoarsest.Num() > 0 && AreTheSameValues(OutputsByIdAt(On.Shared->GetRigLogic(), On.Authored, 1u), AtTheCoarsest));
	On.EndFramesPolling(On.Now);
	TestTrue(TEXT("the frame's end behind the new link schedules it: the same rig, whole from LOD 0, nothing fetched again"),
		On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u && Rig.GetLibraryRig().resident(0u) && On.Fixture.Held->NumFlushes == NumFlushes);
	TestTrue(TEXT("the stale plan's link is timed as a link, the compile's time as it was"),
		FRL5SharedRigsTestSeam::GetStepRecord(Residency).LinkSeconds > 0.0 && FRL5SharedRigsTestSeam::GetStepRecord(Residency).CompileSeconds == Compiled);
	const TSharedPtr<FRL5RigLogic> Whole = CreateWholeRig(*On.Authored.Image);
	for (uint32 LOD = 0; Whole.IsValid() && LOD < 2u; ++LOD)
	{
		TestTrue(*FString::Printf(TEXT("at LOD %u every object's outputs are, bit for bit, the whole rig's"), LOD),
			AreTheSameValues(OutputsByIdAt(On.Shared->GetRigLogic(), On.Authored, LOD), OutputsByIdAt(*Whole, On.Authored, LOD)));
	}
	return TestTrue(TEXT("a rig created from every unit"), Whole.IsValid());
}

// A retire of an id of an arrival between its amend and its schedule takes the id's listing alone: the schedule behind
// it answers StalePlan and changes nothing, the plan keeps its unit, and the schedule of the link the task makes again
// publishes it, listing it again - the rig whole from LOD 0 and bit for bit a whole rig, nothing fetched again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyARetireBetweenAnAmendAndItsSchedule,
	"RigLogic5.RL5.Residency.ARetireBetweenAnArrivalsAmendAndItsScheduleLeavesThePlansUnitForTheNextLinkToPublish",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyARetireBetweenAnAmendAndItsSchedule::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this) || !On.LinkTheFinestLOD(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	const int32 NumFlushes = On.Fixture.Held->NumFlushes;
	FRL5RigLogic& Rig = FRL5SharedRigsTestSeam::GetRigLogicOf(Residency, On.FrameEnd.GetValue());
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedAuthored = On.Authored.Image->TryLock();
	const dna3::Fragment& Fragment = *LockedAuthored->GetDNA().fragments()[0];
	const rl5::CompilationId JointsAtTheFinest{Fragment.assetId(), Fragment.fragmentId(), 0u, rl5::modules::Joints::unitType()};
	const uint64 Generation = Rig.GetLibraryRig().generation();
	const bool bRetired = static_cast<bool>(Rig.Retire(JointsAtTheFinest));
	const bool bLinkedAgain = FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()) && Residency.HasTaskInFlight();
	TestTrue(TEXT("the schedule behind the retire changes nothing - the generation, the first LOD, LOD 0 not resident - and the plan is linked again on the task"),
		bRetired && bLinkedAgain && Rig.GetLibraryRig().generation() == Generation && On.Shared->GetFirstLOD().Value == 1u && !Rig.GetLibraryRig().resident(0u));
	On.EndFramesPolling(On.Now);
	TestTrue(TEXT("the schedule of the new link publishes the plan's units, the retired id's among them: the same rig, whole from LOD 0, nothing fetched again"),
		On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u && Rig.GetLibraryRig().resident(0u) && On.Fixture.Held->NumFlushes == NumFlushes);
	const TSharedPtr<FRL5RigLogic> Whole = CreateWholeRig(*On.Authored.Image);
	for (uint32 LOD = 0; Whole.IsValid() && LOD < 2u; ++LOD)
	{
		TestTrue(*FString::Printf(TEXT("at LOD %u every object's outputs are, bit for bit, the whole rig's"), LOD),
			AreTheSameValues(OutputsByIdAt(On.Shared->GetRigLogic(), On.Authored, LOD), OutputsByIdAt(*Whole, On.Authored, LOD)));
	}
	return TestTrue(TEXT("a rig created from every unit"), Whole.IsValid());
}

// A holder's mapping is the same whichever pass makes it: over a rig standing from LOD 1, the mapping pass Compile makes
// from the arrival's linked plan - or, behind a retire that leaves its schedule stale, pass Link from the plan linked
// again, which lists a holder made while pass Compile was out and publishes to it at the same frame's end - maps joints
// at LOD 0, which no step of the rig's own plan ahead of the schedule reaches, and is, table for table, the one
// FRL5MeshMapping::Create and pass Map make from the rig's own plan behind the publish.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAHoldersMappingIsTheSameByEveryPass,
	"RigLogic5.RL5.Residency.AHoldersMappingFromAnArrivalsLinkedPlanIsTheOnePassMapMakesFromTheRigsPlanTableForTable",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAHoldersMappingIsTheSameByEveryPass::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const TCHAR* const Unprefixed[] = {TEXT("")};
	for (int32 Run = 0; Run < 2; ++Run)
	{
		const bool bStale = Run == 1;
		const TCHAR* const By = bStale ? TEXT("pass Link") : TEXT("pass Compile");
		FCoarseRig On;
		FAnimNodeFixture Meshes;
		FAnimNodeFixture Others;
		if (!On.Build(*this))
		{
			return false;
		}
		Meshes.BuildSkeletalMesh(Unprefixed);
		Others.BuildSkeletalMesh(Unprefixed);
		FRL5Residency& Residency = *On.Fixture.Residency;
		const auto Ended = [&Residency]() { return Residency.IsTaskComplete(); };
		On.Shared->GetMapping(*Meshes.Mesh, ERL5NameCheck::Skip);
		On.EndFramesPolling(On.Now);
		if (!TestTrue(TEXT("the holder is mapped at the rig's first LOD by the pass the frame's end launches"), HeldMappingOf(*On.Shared, *Meshes.Mesh).IsValid() && HeldMappingOf(*On.Shared, *Meshes.Mesh)->GetFirstLOD().Value == 1u)
			|| !On.LinkTheFinestLOD(*this))
		{
			return false;
		}
		// Behind the retire, a holder made while pass Compile is out is listed by pass Link alone.
		if (bStale)
		{
			const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedAuthored = On.Authored.Image->TryLock();
			const dna3::Fragment& Fragment = *LockedAuthored->GetDNA().fragments()[0];
			const rl5::CompilationId JointsAtTheFinest{Fragment.assetId(), Fragment.fragmentId(), 0u, rl5::modules::Joints::unitType()};
			On.Shared->GetMapping(*Others.Mesh, ERL5NameCheck::Skip);
			const bool bRetired = static_cast<bool>(FRL5SharedRigsTestSeam::GetRigLogicOf(Residency, On.FrameEnd.GetValue()).Retire(JointsAtTheFinest));
			if (!TestTrue(TEXT("a holder made while pass Compile is out; behind a retire the schedule is stale, and the plan is linked again on the task"),
				bRetired && FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()) && Residency.HasTaskInFlight() && WaitUntil(Ended) && On.Shared->GetFirstLOD().Value == 1u && !HeldMappingOf(*On.Shared, *Others.Mesh).IsValid()))
			{
				return false;
			}
		}
		const bool bPublished = FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()) && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u;
		const TSharedPtr<const FRL5MeshMapping> FromTheLinkedPlan = HeldMappingOf(*On.Shared, *Meshes.Mesh);
		if (!TestTrue(*FString::Printf(TEXT("the frame's end that schedules publishes the mapping %s made, whole from LOD 0, joints mapped at LOD 0"), By),
			bPublished && FromTheLinkedPlan.IsValid() && FromTheLinkedPlan->GetFirstLOD().Value == 0u && FromTheLinkedPlan->GetLOD(FRL5RigLOD()).Joints.Num() > 0))
		{
			return false;
		}
		TestTrue(*FString::Printf(TEXT("the mapping %s made is FRL5MeshMapping::Create's from the rig's own plan behind the publish, table for table"), By), IsTheTwinOfCreate(*On.Shared, On.Shared->GetMapping(*Meshes.Mesh, ERL5NameCheck::Skip)));
		if (bStale)
		{
			TestTrue(TEXT("the same frame's end publishes to the holder pass Link listed, table for table the other's"),
				HeldMappingOf(*On.Shared, *Others.Mesh).IsValid() && SameTables(*HeldMappingOf(*On.Shared, *Others.Mesh), *FromTheLinkedPlan));
		}
		On.EndFramesPolling(On.Now);
		const bool bMapped = FRL5SharedRigsTestSeam::LaunchMapPass(Residency, 0u) && WaitUntil(Ended) && FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()) && !Residency.HasTaskInFlight();
		const TSharedPtr<const FRL5MeshMapping> FromTheRigsPlan = HeldMappingOf(*On.Shared, *Meshes.Mesh);
		TestTrue(*FString::Printf(TEXT("pass Map over the same holder publishes a mapping of its own from the rig's plan, table for table the one %s made"), By),
			bMapped && FromTheRigsPlan.IsValid() && FromTheRigsPlan != FromTheLinkedPlan && SameTables(*FromTheLinkedPlan, *FromTheRigsPlan));
	}
	return true;
}

// A holder made while pass Compile is out is not among the holders it maps: counted from the ask, whose report issues
// the fetch and launches pass Gate behind it, the frame's end that takes the gate reserves and launches pass Compile
// (1), the holder is made, the next schedules and publishes to the listed holder and launches pass Map for the other
// ahead of the unload (2), and the next publishes to it (3); its mapping is, table for table, the listed holder's, and
// the take of that pass launches the unload.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAHolderMadeWhilePassCompileIsOutIsMappedBehindThePublish,
	"RigLogic5.RL5.Residency.AHolderMadeWhilePassCompileIsOutIsPublishedToAtTheFrameEndBehindTheSchedulesAheadOfTheUnload",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAHolderMadeWhilePassCompileIsOutIsMappedBehindThePublish::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const TCHAR* const Unprefixed[] = {TEXT("")};
	FCoarseRig On;
	FAnimNodeFixture Listed;
	FAnimNodeFixture Late;
	if (!On.Build(*this))
	{
		return false;
	}
	Listed.BuildSkeletalMesh(Unprefixed);
	Late.BuildSkeletalMesh(Unprefixed);
	FRL5Residency& Residency = *On.Fixture.Residency;
	On.Shared->GetMapping(*Listed.Mesh, ERL5NameCheck::Skip);
	On.EndFramesPolling(On.Now);
	const FRL5MeshMapping* const Coarse = HeldMappingOf(*On.Shared, *Listed.Mesh).Get();
	const FRL5Residency::FStepRecord AheadOfTheArrival = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	On.KeepTheFinestLODAlive();
	const bool bIssued = Coarse != nullptr && Residency.HasTaskInFlight() && On.Fixture.Held->NumHeld() > 0;
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	bool bLateAsked = false;
	bool bCompileOut = false;
	int32 ListedAt = INDEX_NONE;
	int32 LateAt = INDEX_NONE;
	for (int32 Frame = 1; Frame <= 8 && LateAt == INDEX_NONE; ++Frame)
	{
		WaitUntil([&Residency]() { return !Residency.HasTaskInFlight() || Residency.IsTaskComplete(); });
		FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull());
		if (Frame == 1)
		{
			bCompileOut = Residency.HasTaskInFlight() && On.Shared->GetFirstLOD().Value == 1u && HeldMappingOf(*On.Shared, *Listed.Mesh).Get() == Coarse;
			On.Shared->GetMapping(*Late.Mesh, ERL5NameCheck::Skip);
			bLateAsked = true;
		}
		if (ListedAt == INDEX_NONE && HeldMappingOf(*On.Shared, *Listed.Mesh).Get() != Coarse)
		{
			ListedAt = Frame;
		}
		if (bLateAsked && HeldMappingOf(*On.Shared, *Late.Mesh).IsValid())
		{
			LateAt = Frame;
		}
	}
	TestTrue(TEXT("the first frame's end behind the ask leaves pass Compile out, the holder made then has no mapping"), bIssued && bCompileOut);
	TestEqual(TEXT("the second publishes to the listed holder"), ListedAt, 2);
	TestEqual(TEXT("the third to the holder made while pass Compile was out"), LateAt, 3);
	TestTrue(TEXT("each mapping whole from LOD 0, the late one table for table the listed one's"),
		LateAt != INDEX_NONE && On.Shared->GetFirstLOD().Value == 0u && HeldMappingOf(*On.Shared, *Listed.Mesh)->GetFirstLOD().Value == 0u && SameTables(*HeldMappingOf(*On.Shared, *Late.Mesh), *HeldMappingOf(*On.Shared, *Listed.Mesh)));
	TestTrue(TEXT("two publishes are taken, the second pass Map's, whose time is a map's"),
		FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes == AheadOfTheArrival.NumPublishes + 2u && FRL5SharedRigsTestSeam::GetStepRecord(Residency).MapSeconds > AheadOfTheArrival.MapSeconds);
	On.EndFramesPolling(On.Now);
	TestTrue(TEXT("the take of pass Map launches the unload: behind it the image holds the inline units alone"), HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock()));
	return true;
}

// The LODs reported for a rig lapse while its arrival's plan is on the task: nothing is unloaded under it - the frame's end
// behind it schedules and publishes it -, that take launches the task that unloads alone, the locked image inside it,
// the frame's end behind it finding the units unloaded, and the one behind that moves
// nothing, nothing fetched again. A residency ended as the subsystem ends one, an arrival's plan linked and not
// scheduled and the task's result taken at a frame's end first, ends the plan, its units with it, while the rig a
// node holds stands as it was.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnUnloadBehindAnArrivalsPlanOnItsTask,
	"RigLogic5.RL5.Residency.AnUnloadWaitsForAnArrivalsPlanOnItsTaskAndAResidencyEndedWithOneLeavesTheRigAsItWas",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnUnloadBehindAnArrivalsPlanOnItsTask::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this) || !On.LinkTheFinestLOD(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	const int32 NumFlushes = On.Fixture.Held->NumFlushes;
	On.NodeLOD = INDEX_NONE;
	const double Expired = On.Now + On.Fixture.EvictionDelay + 1.0;
	const uint32 NumUnloadsOnTheGameThread = FDNA3ImageTestSeam::GetNumUnloadsOnTheGameThread(*On.Fixture.Image);
	const bool bScheduled = FRL5SharedRigsTestSeam::EndFrame(Residency, Expired, On.FrameEnd.GetPtrOrNull()) && Residency.HasTaskInFlight() && !On.Fixture.Image->TryLock().IsValid()
		&& On.Shared->GetRigLogic().GetLibraryRig().resident(0u);
	TestTrue(TEXT("the LODs reported lapsed, the frame's end schedules and publishes the plan and launches the task that unloads alone, the locked image inside it"),
		bScheduled && On.Shared->GetFirstLOD().Value == 0u);
	const auto TaskEnded = [&Residency]() { return Residency.IsTaskComplete(); };
	const bool bUnloadTaken = bScheduled && WaitUntil(TaskEnded) && FRL5SharedRigsTestSeam::EndFrame(Residency, Expired, On.FrameEnd.GetPtrOrNull()) && !Residency.HasTaskInFlight();
	TestTrue(TEXT("the arrival is published - the same rig, whole from LOD 0 - its take launches the task that unloads alone, and the frame's end behind it finds the units unloaded"),
		bUnloadTaken && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u && HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock()));
	TestNoneOnTheGameThread(*this, TEXT("the unload behind the publish is made on the task's worker, none on the game thread"), FDNA3ImageTestSeam::GetNumUnloadsOnTheGameThread(*On.Fixture.Image), NumUnloadsOnTheGameThread);
	TestTrue(TEXT("the frame's end behind the unload's take moves nothing, nothing fetched again"),
		!FRL5SharedRigsTestSeam::EndFrame(Residency, Expired, On.FrameEnd.GetPtrOrNull()) && On.Fixture.GetRig().Rig == On.Shared && On.Fixture.Held->NumFlushes == NumFlushes);

	FCoarseRig Ended;
	if (!Ended.Build(*this) || !Ended.LinkTheFinestLOD(*this))
	{
		return false;
	}
	const TSharedPtr<FRL5SharedRig> Held = Ended.Shared;
	const uint64 Generation = Held->GetRigLogic().GetLibraryRig().generation();
	const TArray<float> AtTheCoarsest = OutputsByIdAt(Held->GetRigLogic(), Ended.Authored, 1u);
	// As URL5SharedRigs ends one: its task's result taken at a frame's end, which discards the arrival's reservations,
	// ahead of the residency's end.
	FRL5SharedRigsTestSeam::ReleaseCompletedTask(*Ended.Fixture.Residency, Ended.FrameEnd.GetPtrOrNull());
	const bool bTaken = !Ended.Fixture.Residency->HasTaskInFlight();
	Ended.Fixture.Residency.Reset();
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("the residency ended with the plan out, its result taken at a frame's end, leaves the rig a node holds as it was: its first LOD, its generation, every object at LOD 1"),
		bTaken && Held->GetFirstLOD().Value == 1u && Held->GetRigLogic().GetLibraryRig().generation() == Generation && AtTheCoarsest.Num() > 0 && AreTheSameValues(OutputsByIdAt(Held->GetRigLogic(), Ended.Authored, 1u), AtTheCoarsest));
	return true;
}

// The fetch of a finer LOD that fails - issued at its report, its gate's task committing the failed reads -
// keeps the rig at the LODs it had at the frame's end that takes that task, waits the retry delay and is issued again;
// the fetch behind it brings the LOD into the same rig.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAFailedArrivalKeepsTheRigAndIsIssuedAgain,
	"RigLogic5.RL5.Residency.AFailedFetchOfAFinerLODKeepsTheRigAndIsIssuedAgain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAFailedArrivalKeepsTheRigAndIsIssuedAgain::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of a finer LOD's units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	On.KeepTheFinestLODAlive();
	const bool bIssued = Residency.HasTaskInFlight() && Held.NumHeld() > 0;
	Held.Release([](int32) { return EStatus::Failed; });
	const bool bMissed = bIssued && On.Fixture.TaskEnds() && FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()) && !On.Fixture.Image->HasFetchInFlight() && !Residency.HasTaskInFlight();
	TestTrue(TEXT("a failed fetch of a finer LOD keeps the rig at the LODs it had, Resident"),
		bMissed && Residency.GetRig().Rig == On.Shared && Residency.GetRig().Fetch == ERL5ImageFetch::Resident && On.Shared->GetFirstLOD().Value == 1u);
	const int32 NumFlushes = Held.NumFlushes;
	const int32 NumReady = On.Fixture.NumReady();
	On.KeepAlive();
	TestTrue(TEXT("within the retry delay nothing is issued and nothing unloaded: the arrival's compile reads the units that stand"),
		!FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now + 1.0, On.FrameEnd.GetPtrOrNull()) && Held.NumFlushes == NumFlushes && On.Fixture.NumReady() == NumReady);
	const double Retry = On.Now + On.Fixture.RetryDelay + 1.0;
	On.KeepAlive();
	const bool bIssuedAgain = FRL5SharedRigsTestSeam::EndFrame(Residency, Retry, On.FrameEnd.GetPtrOrNull()) && Held.NumFlushes == NumFlushes + 1;
	Held.Release([](int32) { return EStatus::Done; });
	On.EndFrames(Retry);
	TestTrue(TEXT("behind the retry delay it is issued again, and the LOD arrives into the same rig"),
		bIssuedAgain && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u);
	return true;
}

// An arrival whose units the unit layout gate refuses changes nothing of the rig - its generation, its first LOD - and
// its LODs are not fetched again, one error line logged.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyARefusedArrivalKeepsTheRig,
	"RigLogic5.RL5.Residency.ARefusedArrivalKeepsTheRigAndFetchesNothingFinerAgain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyARefusedArrivalKeepsTheRig::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	// A word of a unit of LOD 0 of the rig's set overwritten: an image the load gates take and the unit layout gate refuses.
	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	if (!Authored.Image.IsValid())
	{
		return false;
	}
	const TArray<uint8> Bytes(Authored.Image->GetBytes());
	const dna3::filters::LODFilter Coarsest(1u, MAX_uint32, nullptr, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
	TSharedPtr<FDNA3Image> Broken;
	for (const FUnitExtent& Extent : ExtentsOf(Bytes))
	{
		FUnitState Unit;
		Unit.Type = Extent.Entry.type;
		if (!IsOfTheRigsSet(Unit) || dna3::filters::evaluate(&Coarsest, Authored.Image->TryLock()->GetDNA().find(Extent.Entry.assetId, Extent.Entry.fragmentId), n2io::UnitRangeQuery(Extent.Entry.type, Extent.Entry.version, Extent.Entry.id, Extent.Entry.id, Extent.Entry.assetId, Extent.Entry.fragmentId)) == dna3::filters::Outcome::Kept)
		{
			continue;
		}
		for (uint64 Offset = Extent.Offset; !Broken.IsValid() && Offset + 8 <= Extent.Offset + static_cast<uint64>(Extent.Entry.size); Offset += 8)
		{
			TArray<uint8> Patched(Bytes);
			FMemory::Memset(Patched.GetData() + Offset, 0xFF, 8);
			const TSharedPtr<FDNA3Image> Loaded = FDNA3ImageTestSeam::Load(MoveTemp(Patched)).Image;
			if (Loaded.IsValid() && Loaded->TryLock()->GetDNA().validate(dna3::ValidationTier::UnitLayout).status == dna3::Status::CorruptUnit)
			{
				Broken = Loaded;
			}
		}
	}
	FCoarseRig On;
	if (!TestTrue(TEXT("a word of a unit of LOD 0 overwritten leaves an image the load gates take and the unit layout gate refuses"), Broken.IsValid()) || !On.Build(*this, Broken))
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT("held: the rig's LODs finer than 1 are not fetched again: its units fail the unit layout gate: CorruptUnit"), EAutomationExpectedErrorFlags::Contains, 1);
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	const uint64 Generation = On.Shared->GetRigLogic().GetLibraryRig().generation();
	const FRL5Residency::FStepRecord AheadOfTheArrival = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	On.KeepTheFinestLODAlive();
	const bool bIssued = Residency.HasTaskInFlight() && Held.NumHeld() > 0;
	Held.Release([](int32) { return EStatus::Done; });
	On.EndFrames(On.Now);
	TestTrue(TEXT("the refused arrival leaves the same rig, its generation and its first LOD as they were"),
		bIssued && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetRigLogic().GetLibraryRig().generation() == Generation && On.Shared->GetFirstLOD().Value == 1u);
	const FRL5Residency::FStepRecord Refused = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	TestTrue(TEXT("the step record times the gate that refused it and counts no reserve, compile, map or publish"),
		Refused.GateSeconds > AheadOfTheArrival.GateSeconds && Refused.ReserveSeconds == AheadOfTheArrival.ReserveSeconds && Refused.CompileSeconds == AheadOfTheArrival.CompileSeconds
		&& Refused.MapSeconds == AheadOfTheArrival.MapSeconds && Refused.NumPublishes == AheadOfTheArrival.NumPublishes && Refused.PublishTakenSeconds == AheadOfTheArrival.PublishTakenSeconds);
	const int32 NumFlushes = Held.NumFlushes;
	const double Later = On.Now + On.Fixture.RetryDelay + 1.0;
	On.KeepAlive();
	On.EndFrames(Later);
	TestEqual(TEXT("behind the retry delay, the finer LOD reported, nothing is fetched again"), Held.NumFlushes, NumFlushes);
	return true;
}

// A read of an arrival the source answers Done whose bytes the storage delivered short - the unit's block past them as
// it was - is refused by the unit layout gate of the arrival's task: nothing reserved, compiled or published, the rig as
// it was, one error line logged.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAShortReadOfAnArrival,
	"RigLogic5.RL5.Residency.AShortReadOfAnArrivalAnsweredDoneIsRefusedByTheUnitLayoutGate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAShortReadOfAnArrival::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	// A unit of LOD 0 of the rig's set whose bytes past its first half, 0xFF, leave an image the unit layout gate refuses.
	const TArray<uint8> Bytes(On.Authored.Image->GetBytes());
	const dna3::filters::LODFilter Coarsest(1u, MAX_uint32, nullptr, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
	TPair<uint64, uint64> ShortRead(MAX_uint64, 0u);
	for (const FUnitExtent& Extent : ExtentsOf(Bytes))
	{
		FUnitState Unit;
		Unit.Type = Extent.Entry.type;
		const uint64 Size = static_cast<uint64>(Extent.Entry.size);
		if (ShortRead.Key != MAX_uint64 || !IsOfTheRigsSet(Unit) || dna3::filters::evaluate(&Coarsest, On.Authored.Image->TryLock()->GetDNA().find(Extent.Entry.assetId, Extent.Entry.fragmentId), n2io::UnitRangeQuery(Extent.Entry.type, Extent.Entry.version, Extent.Entry.id, Extent.Entry.id, Extent.Entry.assetId, Extent.Entry.fragmentId)) == dna3::filters::Outcome::Kept)
		{
			continue;
		}
		TArray<uint8> Patched(Bytes);
		FMemory::Memset(Patched.GetData() + Extent.Offset + Size / 2u, 0xFF, Size - Size / 2u);
		const TSharedPtr<FDNA3Image> Loaded = FDNA3ImageTestSeam::Load(MoveTemp(Patched)).Image;
		if (Loaded.IsValid() && Loaded->TryLock()->GetDNA().validate(dna3::ValidationTier::UnitLayout).status == dna3::Status::CorruptUnit)
		{
			ShortRead = TPair<uint64, uint64>(Extent.Offset, Size / 2u);
		}
	}
	if (!TestTrue(TEXT("a unit of LOD 0 whose second half is 0xFF leaves an image the unit layout gate refuses"), ShortRead.Key != MAX_uint64))
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT("held: the rig's LODs finer than 1 are not fetched again: its units fail the unit layout gate: CorruptUnit"), EAutomationExpectedErrorFlags::Contains, 1);
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	const uint64 Generation = On.Shared->GetRigLogic().GetLibraryRig().generation();
	const FRL5Residency::FStepRecord AheadOfTheArrival = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	Held.ShortRead = ShortRead;
	On.KeepTheFinestLODAlive();
	const bool bReadsTheUnit = Residency.HasTaskInFlight() && Held.HoldsAReadInto(ShortRead.Key, 1u);
	Held.Release([](int32) { return EStatus::Done; });
	On.EndFrames(On.Now);
	TestTrue(TEXT("the short read answered Done: the gate refuses the units, and the rig, its generation and its first LOD stand as they were"),
		bReadsTheUnit && !Residency.HasTaskInFlight() && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetRigLogic().GetLibraryRig().generation() == Generation && On.Shared->GetFirstLOD().Value == 1u);
	const FRL5Residency::FStepRecord Refused = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	TestTrue(TEXT("the step record times the gate that refused it and counts no reserve, compile, map or publish"),
		Refused.GateSeconds > AheadOfTheArrival.GateSeconds && Refused.ReserveSeconds == AheadOfTheArrival.ReserveSeconds && Refused.CompileSeconds == AheadOfTheArrival.CompileSeconds
		&& Refused.MapSeconds == AheadOfTheArrival.MapSeconds && Refused.NumPublishes == AheadOfTheArrival.NumPublishes && Refused.PublishTakenSeconds == AheadOfTheArrival.PublishTakenSeconds);
	return true;
}

// Every reservation a reserve makes is discarded at a frame's end on the game thread, through EndReservations, never
// on a task, its memory handed to the release's worker: ahead of the schedule of an arrival that publishes, which
// answers ReservationOpen for a fragment one is open for, its LOD in use at its take or lapsed; and the result
// of a pass Compile discarded unseen - as a residency's release and destruction discard it - ends its reservations at
// the frame end it is released under, and waits for one where none is at hand.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyReservationsEndOnTheGameThread,
	"RigLogic5.RL5.Residency.EveryReservationIsDiscardedAtAFrameEndAheadOfItsScheduleOrAtTheDiscardOfItsResult",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyReservationsEndOnTheGameThread::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	{
		FCoarseRig On;
		if (!On.Build(*this))
		{
			return false;
		}
		FRL5Residency& Residency = *On.Fixture.Residency;
		const FRL5Residency::FStepRecord Ahead = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
		On.KeepTheFinestLODAlive();
		On.Fixture.Held->Release([](int32) { return EStatus::Done; });
		On.EndFramesPolling(On.Now);
		const FRL5Residency::FStepRecord Behind = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
		TestTrue(TEXT("an arrival that publishes: each reservation it made was discarded at the frame end that schedules it, ahead of the schedule, on the game thread"),
			On.Shared->GetFirstLOD().Value == 0u && Behind.NumPublishes == Ahead.NumPublishes + 1u && Behind.NumReservations > Ahead.NumReservations
			&& Behind.NumReservationsEnded - Ahead.NumReservationsEnded == Behind.NumReservations - Ahead.NumReservations);
	}
	{
		FCoarseRig On;
		if (!On.Build(*this))
		{
			return false;
		}
		FRL5Residency& Residency = *On.Fixture.Residency;
		const FRL5Residency::FStepRecord Ahead = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
		On.KeepTheFinestLODAlive();
		// The ask's frame ends with its reads held, stamping the report at Now; the node is gone behind it.
		FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull());
		On.NodeLOD = INDEX_NONE;
		On.Fixture.Held->Release([](int32) { return EStatus::Done; });
		const bool bGated = On.Fixture.TaskEnds();
		On.EndFramesPolling(On.Now + 2.0 * On.Fixture.EvictionDelay);
		const FRL5Residency::FStepRecord Behind = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
		TestTrue(TEXT("an arrival whose LOD lapsed ahead of its take publishes, and each reservation it made was discarded at the frame end that schedules it, ahead of the schedule, on the game thread"),
			bGated && On.Shared->GetFirstLOD().Value == 0u && Behind.NumPublishes == Ahead.NumPublishes + 1u && Behind.NumReservations > Ahead.NumReservations
			&& Behind.NumReservationsEnded - Ahead.NumReservationsEnded == Behind.NumReservations - Ahead.NumReservations);
	}
	{
		FCoarseRig On;
		if (!On.Build(*this) || !On.LinkTheFinestLOD(*this))
		{
			return false;
		}
		FRL5Residency& Residency = *On.Fixture.Residency;
		const FRL5Residency::FStepRecord Linked = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
		// With no frame end at hand the result waits: its reservations are open on a rig that may evaluate.
		FRL5SharedRigsTestSeam::ReleaseCompletedTask(Residency, nullptr);
		const FRL5Residency::FStepRecord Waiting = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
		TestTrue(TEXT("the result of a pass Compile released with no frame end waits for one: the task's result stands, none of its reservations ended"),
			Residency.HasTaskInFlight() && Residency.IsTaskComplete() && Waiting.NumReservationsEnded == Linked.NumReservationsEnded);
		FRL5SharedRigsTestSeam::ReleaseCompletedTask(Residency, On.FrameEnd.GetPtrOrNull());
		FRL5Residency::WaitForReleases();
		const FRL5Residency::FStepRecord Discarded = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
		TestTrue(TEXT("the result of a pass Compile discarded unseen: its reservations, open, end there, on the game thread, and nothing is published"),
			Linked.NumReservations > Linked.NumReservationsEnded && Discarded.NumReservationsEnded == Discarded.NumReservations
			&& !Residency.HasTaskInFlight() && On.Shared->GetFirstLOD().Value == 1u && Discarded.NumPublishes == Linked.NumPublishes);
	}
	return true;
}

// A residency that ends with pass Compile in flight hands the task to the game thread and waits for nothing; the
// arrival, its reservations open, dies whole on the release's worker behind the residency's own reference, its
// reservations ahead of the rig, whose last reference it holds: the rig ends behind them, none open at its end.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyEndedWithPassCompileInFlightEndsItsReservationsAheadOfItsRig,
	"RigLogic5.RL5.Residency.AResidencyThatEndsWithPassCompileInFlightEndsItsOpenReservationsAheadOfItsRig",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyEndedWithPassCompileInFlightEndsItsReservationsAheadOfItsRig::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	On.KeepTheFinestLODAlive();
	const bool bIssued = Residency.HasTaskInFlight() && On.Fixture.Held->NumHeld() > 0;
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	const bool bGated = bIssued && On.Fixture.TaskEnds();
	UE::Tasks::FTaskEvent Hold(UE_SOURCE_LOCATION);
	FRL5SharedRigsTestSeam::HoldTheNextLaunch(Residency, Hold);
	const bool bTaken = bGated && FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull());
	// Ample for a task with no prerequisite held to start and end on a worker.
	FPlatformProcess::Sleep(0.1f);
	const FRL5Residency::FStepRecord Reserved = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	const bool bCompileHeld = bTaken && Residency.HasTaskInFlight() && !Residency.IsTaskComplete() && Reserved.NumReservations > Reserved.NumReservationsEnded;
	const TWeakPtr<FRL5SharedRig> Weak = On.Shared;
	On.Shared.Reset();
	On.Fixture.Residency.Reset();
	const bool bStandsBehindTheEnd = Weak.IsValid();
	Hold.Trigger();
	FTaskGraphInterface& TaskGraph = FTaskGraphInterface::Get();
	const bool bEnded = WaitUntil([&TaskGraph, &Weak]()
	{
		TaskGraph.ProcessThreadUntilIdle(ENamedThreads::GameThread);
		return !Weak.IsValid();
	});
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("a residency that ends with pass Compile held in flight, its reservations open, waits for nothing: the arrival keeps the rig until it has run, then the rig ends behind its reservations on the release's worker"),
		bCompileHeld && bStandsBehindTheEnd && bEnded && !Weak.IsValid());
	return true;
}

// Fragments of one asset of unequal LOD counts and one of no LOD count, the coarsest LOD reported: each is fetched
// from the own LOD the rig's last LOD evaluates it at - held to its last - and the one of no LOD count, evaluated at
// no LOD, whole: its joint id table, at the chunk it states no LOD at, which a rig lays out at its coarsest LOD; the
// rig is made whole from its last LOD by the library's own answer.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyUnequalLODCountsAreEachFetchedFromTheirOwnLOD,
	"RigLogic5.RL5.Residency.FragmentsOfUnequalLODCountsAreEachFetchedFromTheirOwnLODAndOneOfNoLODCountWhole",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyUnequalLODCountsAreEachFetchedFromTheirOwnLOD::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const TSharedPtr<FDNA3Image> Whole = FDNA3ImageTestSeam::Load(AuthorLODImageBytes(*this, 2u, 3u, true)).Image;
	FHeldResidency Fixture;
	if (!TestTrue(TEXT("an image of one asset's three fragments: of no LOD count, of 3 LODs and of 4"), Whole.IsValid()) || !Fixture.Build(*this, Whole))
	{
		return false;
	}
	Fixture.Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	const bool bIssued = FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, 100.0) && Fixture.Residency->HasTaskInFlight() && Fixture.Held->NumHeld() > 0;
	Fixture.Held->Release([](int32) { return EStatus::Done; });
	const bool bEnded = bIssued && Fixture.TaskEnds();
	const FString Found = bEnded ? DescribeTheWindowsHeld(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(*Fixture.Residency), 3u) : FString(TEXT("no fetch ended"));
	TestTrue(*FString::Printf(TEXT("the coarsest LOD reported fetches the fragment of no LOD count whole, the one of 3 LODs from its last, 2, and the one of 4 from 3 (found: %s)"), *Found),
		bEnded
		&& HoldsTheWindowAlone(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(*Fixture.Residency), [](uint32, uint32 Fragment) { return Fragment == 0u ? 0u : (Fragment == 1u ? 2u : 3u); }, [](uint32, uint32) { return TOptional<uint32>(); }));
	TestTrue(TEXT("of the fragment of no LOD count the fetch holds the joint id table at its chunk of no LOD"),
		bEnded && UnitsOf(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(*Fixture.Residency)).ContainsByPredicate([](const FUnitState& Unit)
		{
			return static_cast<uint32>(Unit.FragmentId) == 0u && Unit.Type == dna3::units::jointIdTable && Unit.Id == 0u && Unit.Status == n2io::UnitStatus::Ready;
		}));
	Fixture.EndFrames(100.0);
	const TSharedPtr<FRL5SharedRig> Rig = Fixture.GetRig().Rig;
	TestTrue(TEXT("the rig is made whole from its last LOD, 3, by the library's own answer"),
		Rig.IsValid() && Rig->GetRigLogic().GetLibraryRig().lods().length() == 4u && Rig->GetFirstLOD().Value == 3u && Rig->GetRigLogic().GetLibraryRig().resident(3u));
	return true;
}

// A composed character with its coarsest LOD reported, the composition's table among its inline units, as its load leaves it:
// one fetch brings the composing asset from LOD 1 and the member from the LOD its composition pairs with the last - the
// map's - and from nothing finer; the member's objects evaluate at LOD 1, bit for bit, as in a
// rig of every unit under the composition. The bytes of the rig's set fetched are printed.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAComposedCharacterAtItsCoarsestLOD,
	"RigLogic5.RL5.Residency.AComposedCharacterClaimedAtItsCoarsestLODFetchesEachAssetFromTheLODItsCompositionPairs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAComposedCharacterAtItsCoarsestLOD::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	// The character's last LOD pairs the member's LOD 3, where its objects are stored.
	const n2io::UnitId MemberLODs[FComposedRig::NumLODs] = {0u, 3u};
	FComposedCoarseRig On;
	if (!On.Build(*this, MemberLODs))
	{
		return false;
	}
	const TSharedPtr<FRL5RigLogic> Whole = CreateWholeRig(*On.Whole.Image, On.Whole.Composition);
	TestTrue(TEXT("at LOD 1 the member's objects' outputs are, bit for bit, those of a rig of every unit under the composition"),
		Whole.IsValid() && AreTheSameOutputsByIdAt(On.Shared->GetRigLogic(), *Whole, TConstArrayView<FAuthoredRig>(&On.Whole.Rigs[1], 1), 1u));
	AddInfo(FString::Printf(TEXT("a composed character with its coarsest LOD reported: %llu of the %llu bytes of the rig's set past the inline data fetched (lower is better)"), On.Fetched.Key, On.Fetched.Value));
	return true;
}

// A finer LOD on a composed character reserves each asset at the OWN LODs the finer LOD adds - the member at the LOD
// its composition pairs, not at the character's - in one fetch, the composition's table among the inline units:
// the units arrive into the same rig, whole from LOD 0 by the library's own answer, and every object of both assets
// evaluates at each LOD as in a rig of every unit under the composition.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAFinerClaimOnAComposedCharacter,
	"RigLogic5.RL5.Residency.AFinerClaimOnAComposedCharacterReservesEachAssetAtItsOwnLODs",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAFinerClaimOnAComposedCharacter::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FComposedCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	const rl5::RigLogic* Library = &On.Shared->GetRigLogic().GetLibraryRig();
	const int32 NumFlushes = Held.NumFlushes;
	On.KeepTheFinestLODAlive();
	const bool bIssued = Residency.HasTaskInFlight() && Held.NumHeld() > 0 && Held.NumFlushes == NumFlushes + 1;
	Held.Release([](int32) { return EStatus::Done; });
	TestTrue(TEXT("the report that turns the node finer issues one fetch: of the composing asset's units from LOD 0 and the member's from the LOD its composition pairs with LOD 0, what the rig's from LOD 1 and from the LOD paired with it do not hold, and the units the names are read from"),
		bIssued && On.Fixture.TaskEnds()
		&& HoldsTheWindowAlone(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency), [](uint32 Asset, uint32) { return Asset == 1u ? 0u : static_cast<uint32>(FComposedRig::MemberLODs[0]); },
			[](uint32 Asset, uint32) { return TOptional<uint32>(Asset == 1u ? 1u : static_cast<uint32>(FComposedRig::MemberLODs[FComposedRig::NumLODs - 1])); }));
	On.EndFrames(On.Now);
	const TSharedPtr<FRL5SharedRig> Arrived = On.Fixture.GetRig().Rig;
	if (!TestTrue(TEXT("behind the arrival's frame ends THE SAME rig stands, whole from LOD 0 by the library's own answer, nothing fetched again"),
		Arrived == On.Shared && &Arrived->GetRigLogic().GetLibraryRig() == Library && Arrived->GetFirstLOD().Value == 0u && Library->resident(0u) && Held.NumFlushes == NumFlushes + 1))
	{
		return false;
	}
	const TSharedPtr<FRL5RigLogic> Whole = CreateWholeRig(*On.Whole.Image, On.Whole.Composition);
	for (uint32 LOD = 0; LOD < FComposedRig::NumLODs; ++LOD)
	{
		TestTrue(*FString::Printf(TEXT("at LOD %u every object's outputs are, bit for bit, those of a rig of every unit under the composition"), LOD),
			Whole.IsValid() && AreTheSameOutputsByIdAt(Arrived->GetRigLogic(), *Whole, TConstArrayView<FAuthoredRig>(On.Whole.Rigs, 2), LOD));
	}
	return true;
}

// A member two compositions of one image pair differently, a residency under each with the coarsest LOD reported: the
// second, the composition's table among the inline units, fetches once, the member from the LOD ITS
// composition pairs, and its rig evaluates the member's objects there as a rig of every unit under the second
// composition does.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAMemberTwoCompositionsPairDifferently,
	"RigLogic5.RL5.Residency.AMemberTwoCompositionsPairDifferentlyIsFetchedForEachFromItsOwnPairing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAMemberTwoCompositionsPairDifferently::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const n2io::UnitId SecondMemberLODs[FComposedRig::NumLODs] = {0u, 3u};
	FComposedCoarseRig On;
	if (!On.Build(*this, FComposedRig::MemberLODs, SecondMemberLODs))
	{
		return false;
	}
	FHeldByteSource& Held = *On.Fixture.Held;
	const TSharedRef<FRL5Residency> Second = FRL5Residency::Create(On.Fixture.Image.ToSharedRef(), FRL5Configuration(On.Whole.SecondComposition, nullptr), EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never, rl5::UnitRepresentation::Compiled, TEXT("second"));
	Second->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	const int32 NumFlushes = Held.NumFlushes;
	const bool bIssued = FRL5SharedRigsTestSeam::EndFrame(*Second, On.Now) && Second->HasTaskInFlight() && Held.NumHeld() > 0 && Held.NumFlushes == NumFlushes + 1;
	Held.Release([](int32) { return EStatus::Done; });
	TestTrue(TEXT("the second residency's report issues one fetch, and the image holds the composing asset's units from LOD 1 and the member's from 3, the second composition's pairing"),
		bIssued && WaitUntil([&Second]() { return Second->IsTaskComplete(); })
		&& HoldsTheWindowAlone(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(*Second), [](uint32 Asset, uint32) { return Asset == 1u ? 1u : 3u; }, [](uint32, uint32) { return TOptional<uint32>(); }));
	FRL5SharedRigsTestSeam::EndFrame(*Second, On.Now);
	const TSharedPtr<FRL5SharedRig> Shared = Second->GetRig().Rig;
	const TSharedPtr<FRL5RigLogic> Whole = CreateWholeRig(*On.Whole.Image, On.Whole.SecondComposition);
	TestTrue(TEXT("its rig is made whole from LOD 1 and the member's objects evaluate there as a rig of every unit under the second composition does"),
		Shared.IsValid() && Shared->GetFirstLOD().Value == 1u && Whole.IsValid()
		&& AreTheSameOutputsByIdAt(Shared->GetRigLogic(), *Whole, TConstArrayView<FAuthoredRig>(&On.Whole.Rigs[1], 1), 1u));
	return true;
}

// A composed character of 8 LODs whose member declares 4, the composition pairing the character's LODs with the member's
// {0, 0, 1, 1, 2, 2, 3, 3}: each asset's objects at the chunk stating its every LOD, one joint under its root at each finer
// chunk, its compiled units dumped as a cook dumps them, streamed under Compiled. Its coarsest LOD reported, one fetch reads
// the composing asset's chunk 7 and the member's chunk 3, the LOD paired with 7, and the rig stands at LOD 7 restoring
// every unit it holds. Each finer LOD reported in turn reads, in one fetch, the composing asset's chunk of that LOD and the
// member's chunk of the LOD the pairing steps to - no unit of the member it had not read where two LODs of the character
// pair one of its, the LOD standing nevertheless. At each step every object evaluates at each resident LOD, bit for bit, as
// in the character created whole, which the rig behind LOD 0 holds as many units and restored units as.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAMemberOfFewerLODsArrivesAtItsPairedLODs,
	"RigLogic5.RL5.Residency.AComposedCharacterWhoseMemberHasFewerLODsFetchesTheMemberAtTheLODEachOfItsLODsPairsFromTheCoarsestToTheFinest",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAMemberOfFewerLODsArrivesAtItsPairedLODs::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	constexpr uint32 NumLODs = 8u;
	constexpr uint32 NumMemberLODs = 4u;
	const n2io::UnitId MemberLODs[NumLODs] = {0u, 0u, 1u, 1u, 2u, 2u, 3u, 3u};
	// By step - the first use at LOD 7, then the arrival of each LOD from 6 to 0 -, the chunks of the composing asset and of
	// the member whose Partitioned units the step reads first. The chunk stating a single LOD lists no unit.
	const TArray<n2io::UnitId> ComposingChunks[NumLODs] = {{7u}, {6u}, {5u}, {4u}, {3u}, {2u}, {1u}, {0u}};
	const TArray<n2io::UnitId> MemberChunks[NumLODs] = {{3u}, {}, {2u}, {}, {1u}, {}, {0u}, {}};
	const FNoPruning NoPruning;
	// By asset, composing then member, the joint under the root at each finer chunk.
	n2io::PersistentId FineJoints[2][NumLODs - 1u];
	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member, NumMemberLODs - 1u, MemberLODs, nullptr,
		TConstArrayView<n2io::UnitId>(), [&FineJoints](dna3::Fragment& Fragment, uint32 Unit)
		{
			const int32 Asset = static_cast<uint32>(Fragment.assetId()) == 1u ? 0 : 1;
			FAuthoredRig Root;
			Root.JointIds[0] = Fragment.joints(Unit).ids()[0];
			for (uint32 Chunk = 0; Chunk < Unit; ++Chunk)
			{
				FineJoints[Asset][Chunk] = AuthorJointUnderTheRoot(Fragment, Root, Chunk, *FString::Printf(TEXT("%slod%u_joint"), Asset == 0 ? TEXT("") : TEXT("body_"), Chunk));
			}
		}, NumLODs, NumMemberLODs, NumLODs - 1u);
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const TSharedPtr<FDNA3Image> Dumped = Whole.Image.IsValid() ? DumpedImage(*this, *Whole.Image, RunningConfiguration(Whole.Composition)) : nullptr;
	FHeldResidency Fixture;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Dumped.IsValid() || !Fixture.Build(*this, Dumped, Whole.Composition))
	{
		return false;
	}
	const TOptional<FRL5FrameEnd> FrameEnd = FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs);
	const TSharedPtr<FRL5RigLogic> Twin = CreateWholeRig(*Dumped, Whole.Composition);
	const rl5::Stats TwinUnits = Twin.IsValid() ? Twin->GetStats() : rl5::Stats{};
	if (!TestTrue(TEXT("outside every world's tick a frame end is made, and the character created whole from every unit restores some"),
		FrameEnd.IsSet() && Twin.IsValid() && Twin->GetLibraryRig().lods().length() == NumLODs && TwinUnits.numRestoredUnits > 0u))
	{
		return false;
	}
	FRL5Residency& Residency = *Fixture.Residency;
	FHeldByteSource& Held = *Fixture.Held;
	const TArray<FUnitExtent> Extents = ExtentsOf(Dumped->GetBytes());
	const double Now = 100.0;
	TSharedPtr<FRL5SharedRig> Shared;
	for (uint32 Step = 0; Step < NumLODs; ++Step)
	{
		const uint32 LOD = NumLODs - 1u - Step;
		const TArray<int32> Ahead = ReadsIntoEachOf(Held, Extents);
		const int32 NumFlushes = Held.NumFlushes;
		Residency.KeepAlive(FRL5MeshLOD{Step == 0u ? FRL5Residency::CoarsestLOD : static_cast<int32>(LOD)});
		// The first use is issued at the frame's end, an arrival at its report.
		if (Step == 0u)
		{
			FRL5SharedRigsTestSeam::EndFrame(Residency, Now, FrameEnd.GetPtrOrNull());
		}
		FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
		const bool bIssued = Residency.HasTaskInFlight() && Held.NumHeld() > 0 && Held.NumFlushes == NumFlushes + 1;
		Held.Release([](int32) { return EStatus::Done; });
		Fixture.EndFrames(Now, FrameEnd.GetPtrOrNull());
		const TArray<int32> Behind = ReadsIntoEachOf(Held, Extents);
		TArray<n2io::UnitId> FirstRead[2];
		bool bReadAgainAreTheNamesUnits = true;
		bool bEachReadOnce = true;
		bool bNoSingletonAtAnArrival = true;
		for (int32 Index = 0; Index < Extents.Num(); ++Index)
		{
			if (Behind[Index] == Ahead[Index])
			{
				continue;
			}
			const n2io::Index& Entry = Extents[Index].Entry;
			const bool bPartitioned = (Entry.flags & n2io::flags::Partitioned) != 0u;
			FUnitState Unit;
			Unit.Type = Entry.type;
			bReadAgainAreTheNamesUnits &= Ahead[Index] == 0 || IsReadByTheNames(Unit);
			bEachReadOnce &= Behind[Index] == Ahead[Index] + 1;
			bNoSingletonAtAnArrival &= Step == 0u || bPartitioned;
			if (bPartitioned && Ahead[Index] == 0)
			{
				FirstRead[static_cast<uint32>(Entry.assetId) == 1u ? 0 : 1].AddUnique(Entry.id);
			}
		}
		FirstRead[0].Sort();
		FirstRead[1].Sort();
		const TCHAR* const Reported = Step == 0u ? TEXT("the coarsest LOD") : TEXT("a finer LOD");
		const TSharedPtr<FRL5SharedRig> Previous = Shared;
		Shared = Fixture.GetRig().Rig;
		TestTrue(*FString::Printf(TEXT("%s, %u, reported: one fetch, whose reads are the composing asset's chunk %u and the member's chunks {%s} it had not read (the member's chunks read: {%s}); what it reads again is units the names are read from, each unit it reads read once%s"),
			Reported, LOD, LOD, *FString::JoinBy(MemberChunks[Step], TEXT(", "), [](n2io::UnitId Id) { return FString::FromInt(static_cast<int32>(Id)); }),
			*FString::JoinBy(FirstRead[1], TEXT(", "), [](n2io::UnitId Id) { return FString::FromInt(static_cast<int32>(Id)); }), Step == 0u ? TEXT("") : TEXT(", no Singleton's")),
			bIssued && FirstRead[0] == ComposingChunks[Step] && FirstRead[1] == MemberChunks[Step] && bReadAgainAreTheNamesUnits && bEachReadOnce && bNoSingletonAtAnArrival);
		const rl5::Stats Units = Shared.IsValid() ? Shared->GetRigLogic().GetStats() : rl5::Stats{};
		if (!TestTrue(*FString::Printf(TEXT("behind it the same rig stands at LOD %u by the library's own answer, no fallback to Source"), LOD),
			Shared.IsValid() && Shared->GetFirstLOD().Value == LOD && Shared->GetRigLogic().GetLibraryRig().resident(LOD) && (Step == 0u || Shared == Previous)
			&& FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumSourceFallbacks == 0u && FRL5SharedRigsTestSeam::GetRepresentation(Residency) == rl5::UnitRepresentation::Compiled))
		{
			return false;
		}
		if (Step == 0u)
		{
			TestTrue(*FString::Printf(TEXT("the first use restores every unit its rig holds, none refused: of %u units %u restored"), Units.numUnits, Units.numRestoredUnits),
				Units.numUnits > 0u && Units.numRestoredUnits == Units.numUnits && Units.numRefusedUnits == 0u);
		}
		// Each object at each resident LOD, a finer joint in its root's place where its chunk is evaluated: the composing
		// asset's at chunk c from the character's LOD c, the member's at chunk c from the LODs the composition pairs with c or finer.
		for (uint32 Resident = LOD; Resident < NumLODs; ++Resident)
		{
			TArray<FAuthoredRig> Objects{Whole.Rigs[0], Whole.Rigs[1]};
			for (uint32 Chunk = 0; Chunk < NumLODs - 1u; ++Chunk)
			{
				if (Resident <= Chunk)
				{
					FAuthoredRig& Fine = Objects.Add_GetRef(Whole.Rigs[0]);
					Fine.JointIds[0] = FineJoints[0][Chunk];
				}
			}
			for (uint32 Chunk = 0; Chunk < NumMemberLODs - 1u; ++Chunk)
			{
				if (MemberLODs[Resident] <= Chunk)
				{
					FAuthoredRig& Fine = Objects.Add_GetRef(Whole.Rigs[1]);
					Fine.JointIds[0] = FineJoints[1][Chunk];
				}
			}
			TestTrue(*FString::Printf(TEXT("behind LOD %u's step, at LOD %u each of %d objects' outputs are, bit for bit, the character's created whole"), LOD, Resident, Objects.Num()),
				AreTheSameOutputsByIdAt(Shared->GetRigLogic(), *Twin, Objects, Resident));
		}
	}
	const rl5::Stats Units = Shared->GetRigLogic().GetStats();
	TestTrue(*FString::Printf(TEXT("behind LOD 0 the rig holds the units and the restored units of the character created whole: %u units, %u restored, %u refused; the twin's %u, %u"),
		Units.numUnits, Units.numRestoredUnits, Units.numRefusedUnits, TwinUnits.numUnits, TwinUnits.numRestoredUnits),
		Units.numUnits == TwinUnits.numUnits && Units.numRestoredUnits == TwinUnits.numRestoredUnits && Units.numRefusedUnits == 0u);
	return true;
}

// A composed character of 4 LODs whose member declares 8, the composition pairing the character's LODs with the member's
// {0, 2, 4, 6}: a map that skips the member's odd LODs. Each asset holds a joint under its root at every chunk but the one
// of its objects and the one stating no LOD, those stating one LOD alone among them. Its coarsest LOD reported, then each finer
// LOD in turn, every arrival names, of the member, exactly the chunks of the standard layout whose set holds the own LOD
// its window's LOD pairs and none a coarser LOD of the character pairs - never one of an odd LOD, which no LOD of the
// character pairs - and the fetch of its window brought the joint table of each chunk it names; the same rig stands at that
// LOD behind it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAMemberOfMoreLODsArrivesAtItsPairedLODsAlone,
	"RigLogic5.RL5.Residency.AComposedCharacterWhoseMemberHasMoreLODsNamesAtEachArrivalTheChunksOfTheLODsItsMapPairsAlone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAMemberOfMoreLODsArrivesAtItsPairedLODsAlone::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	constexpr uint32 NumLODs = 4u;
	constexpr uint32 NumMemberLODs = 8u;
	const n2io::UnitId MemberLODs[NumLODs] = {0u, 2u, 4u, 6u};
	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member, NumMemberLODs - 1u, MemberLODs, nullptr,
		TConstArrayView<n2io::UnitId>(), [](dna3::Fragment& Fragment, uint32 Unit)
		{
			// Each asset's objects stand at the chunk stating its every LOD, its LOD count's last.
			const uint32 NumOwnLODs = Unit + 1u;
			const TCHAR* Prefix = static_cast<uint32>(Fragment.assetId()) == 1u ? TEXT("") : TEXT("body_");
			FAuthoredRig Root;
			Root.JointIds[0] = Fragment.joints(Unit).ids()[0];
			for (uint32 Chunk = 0; Chunk < 2u * NumOwnLODs; ++Chunk)
			{
				if (Chunk != Unit && Chunk != NumOwnLODs)
				{
					AuthorJointUnderTheRoot(Fragment, Root, Chunk, *FString::Printf(TEXT("%schunk%u_joint"), Prefix, Chunk));
				}
			}
		}, NumLODs, NumMemberLODs, NumLODs - 1u);
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	FHeldResidency Fixture;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Whole.Image.IsValid() || !Fixture.Build(*this, Whole.Image, Whole.Composition))
	{
		return false;
	}
	const TOptional<FRL5FrameEnd> FrameEnd = FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs);
	if (!TestTrue(TEXT("outside every world's tick a frame end is made"), FrameEnd.IsSet()))
	{
		return false;
	}
	FRL5Residency& Residency = *Fixture.Residency;
	const double Now = 100.0;
	TSharedPtr<FRL5SharedRig> Shared;
	for (uint32 Step = 0; Step < NumLODs; ++Step)
	{
		const uint32 LOD = NumLODs - 1u - Step;
		Residency.KeepAlive(FRL5MeshLOD{Step == 0u ? FRL5Residency::CoarsestLOD : static_cast<int32>(LOD)});
		// The first use is issued at the frame's end, an arrival at its report.
		if (Step == 0u)
		{
			FRL5SharedRigsTestSeam::EndFrame(Residency, Now, FrameEnd.GetPtrOrNull());
		}
		FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
		Fixture.Held->Release([](int32) { return EStatus::Done; });
		if (Step > 0u)
		{
			const bool bEnded = Fixture.TaskEnds();
			const FRL5ResidencyUpdate* Arrival = bEnded ? FRL5SharedRigsTestSeam::GetArrivalOfTheEndedTask(Residency) : nullptr;
			const TArray<n2io::UnitId> Named = NamedChunksOf(Arrival, 2u);
			TArray<n2io::UnitId> Expected;
			for (n2io::UnitId Chunk = 0; Chunk < 2u * NumMemberLODs; ++Chunk)
			{
				const dna3::LODRange Span = dna3algo::standardSpanOf(NumMemberLODs, Chunk);
				const auto Holds = [&Span](n2io::UnitId OwnLOD) { return Span.first <= OwnLOD && OwnLOD <= Span.last; };
				bool bKept = false;
				for (uint32 Coarser = LOD + 1u; Coarser < NumLODs; ++Coarser)
				{
					bKept |= Holds(MemberLODs[Coarser]);
				}
				if (Holds(MemberLODs[LOD]) && !bKept)
				{
					Expected.Add(Chunk);
				}
			}
			bool bEachNamedFetched = bEnded && !Named.IsEmpty();
			for (const FUnitState& Unit : bEnded ? UnitsOf(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(Residency)) : TArray<FUnitState>())
			{
				if (static_cast<uint32>(Unit.AssetId) == 2u && Unit.Type == dna3::units::jointIdTable && Named.Contains(Unit.Id))
				{
					bEachNamedFetched &= Unit.Status == n2io::UnitStatus::Ready;
				}
			}
			const auto Listed = [](const TArray<n2io::UnitId>& Chunks) { return FString::JoinBy(Chunks, TEXT(", "), [](n2io::UnitId Id) { return FString::FromInt(static_cast<int32>(Id)); }); };
			TestTrue(*FString::Printf(TEXT("the arrival of LOD %u names, of the member, the chunks {%s} of its own LOD %u alone: named {%s}"), LOD, *Listed(Expected),
				static_cast<uint32>(MemberLODs[LOD]), *Listed(Named)), Arrival != nullptr && Named == Expected);
			TestTrue(*FString::Printf(TEXT("the fetch of the window of LOD %u brought the joint table of each chunk of the member it names"), LOD), bEachNamedFetched);
		}
		Fixture.EndFrames(Now, FrameEnd.GetPtrOrNull());
		const TSharedPtr<FRL5SharedRig> Previous = Shared;
		Shared = Fixture.GetRig().Rig;
		if (!TestTrue(*FString::Printf(TEXT("behind LOD %u's step the same rig stands at LOD %u by the library's own answer"), LOD, LOD),
			Shared.IsValid() && Shared->GetFirstLOD().Value == LOD && Shared->GetRigLogic().GetLibraryRig().resident(LOD) && (Step == 0u || Shared == Previous)))
		{
			return false;
		}
	}
	return true;
}

// An image holding, beside a composed character, a fragment of a third asset of two LODs the composition does not name.
// Read under the composition, the names hold no mesh of it active: at each LOD of the character the active meshes are the
// character's alone, those the library's own rig under the composition evaluates there. A residency of the image, its
// coarsest LOD and then LOD 0 reported, names at the arrival no unit of that fragment, and the same rig stands at LOD 0 behind it,
// every object of the character evaluating at each LOD, bit for bit, as in the library's rig of every unit of the image.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAFragmentTheCompositionDoesNotNameIsNotTheRigs,
	"RigLogic5.RL5.Residency.AFragmentOfAnAssetTheCompositionDoesNotNameHasNoMeshActiveAndNoUnitNamedAtAnArrival",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAFragmentTheCompositionDoesNotNameIsNotTheRigs::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FComposedRig WithUnnamed = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member | FComposedRig::Unnamed, FComposedRig::MemberUnit,
		FComposedRig::MemberLODs, nullptr, TConstArrayView<n2io::UnitId>(), nullptr, FComposedRig::NumLODs, FComposedRig::NumMemberLODs, 0u, 2u);
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !WithUnnamed.Image.IsValid())
	{
		return false;
	}
	{
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedWhole = WithUnnamed.Image->TryLock();
		FRL5Configuration UnderTheComposition;
		UnderTheComposition.Composition = WithUnnamed.Composition;
		const TSharedPtr<FRL5RigLogic> Composed = ValueOrNull(FRL5RigLogic::Create(LockedWhole, UnderTheComposition));
		if (!TestTrue(TEXT("the image compiles under its composition"), Composed.IsValid()))
		{
			return false;
		}
		const pma::ScopedPtr<rl5::RigLogic> LibraryRig = CreateLibraryRig(LockedWhole, WithUnnamed.Composition, *Composed);
		if (!TestTrue(TEXT("the library's own rig under the composition is created"), static_cast<bool>(LibraryRig)))
		{
			return false;
		}
		const FRL5RigNames Names = FRL5RigNames::Read(LockedWhole, FComposedRig::NumLODs, WithUnnamed.Composition);
		TestTrue(TEXT("the active meshes are, at every LOD of the character and mesh for mesh, those the library's own rig under the composition evaluates there"),
			Names.ActiveMeshes == EvaluatedMeshes(*LibraryRig, LockedWhole->GetDNA()));
		TestTrue(TEXT("the character's two meshes are active at its LOD 0, none at its LOD 1, and the unnamed asset's at neither"),
			Names.ActiveMeshes.Num() == 2 && Names.ActiveMeshes[0] == TArray<n2io::PersistentId>({WithUnnamed.Rigs[0].MeshId, WithUnnamed.Rigs[1].MeshId}) && Names.ActiveMeshes[1].IsEmpty());
	}

	FHeldResidency Fixture;
	if (!Fixture.Build(*this, WithUnnamed.Image, WithUnnamed.Composition))
	{
		return false;
	}
	const TOptional<FRL5FrameEnd> FrameEnd = FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs);
	if (!TestTrue(TEXT("outside every world's tick a frame end is made"), FrameEnd.IsSet()))
	{
		return false;
	}
	FRL5Residency& Residency = *Fixture.Residency;
	const double Now = 100.0;
	Residency.KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	FRL5SharedRigsTestSeam::EndFrame(Residency, Now, FrameEnd.GetPtrOrNull());
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	Fixture.Held->Release([](int32) { return EStatus::Done; });
	Fixture.EndFrames(Now, FrameEnd.GetPtrOrNull());
	const TSharedPtr<FRL5SharedRig> AtTheCoarsest = Fixture.GetRig().Rig;
	if (!TestTrue(TEXT("its coarsest LOD reported, the rig stands at LOD 1"), AtTheCoarsest.IsValid() && AtTheCoarsest->GetFirstLOD().Value == 1u))
	{
		return false;
	}
	Residency.KeepAlive(FRL5MeshLOD{0});
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	Fixture.Held->Release([](int32) { return EStatus::Done; });
	const FRL5ResidencyUpdate* Arrival = Fixture.TaskEnds() ? FRL5SharedRigsTestSeam::GetArrivalOfTheEndedTask(Residency) : nullptr;
	const TArray<n2io::UnitId> NamedOfTheUnnamed = NamedChunksOf(Arrival, 3u);
	TestTrue(*FString::Printf(TEXT("the arrival of LOD 0 names units of the character and none of the unnamed asset: named of it {%s}"),
		*FString::JoinBy(NamedOfTheUnnamed, TEXT(", "), [](n2io::UnitId Id) { return FString::FromInt(static_cast<int32>(Id)); })),
		Arrival != nullptr && !NamedChunksOf(Arrival, 1u).IsEmpty() && NamedOfTheUnnamed.IsEmpty());
	Fixture.EndFrames(Now, FrameEnd.GetPtrOrNull());
	const TSharedPtr<FRL5SharedRig> Arrived = Fixture.GetRig().Rig;
	if (!TestTrue(TEXT("behind the arrival the same rig stands at LOD 0 by the library's own answer"),
		Arrived == AtTheCoarsest && Arrived->GetFirstLOD().Value == 0u && Arrived->GetRigLogic().GetLibraryRig().resident(0u)))
	{
		return false;
	}
	const TSharedPtr<FRL5RigLogic> Whole = CreateWholeRig(*WithUnnamed.Image, WithUnnamed.Composition);
	for (uint32 LOD = 0; LOD < FComposedRig::NumLODs; ++LOD)
	{
		TestTrue(*FString::Printf(TEXT("at LOD %u every object of the character evaluates, bit for bit, as in a rig of every unit of the image under the composition"), LOD),
			Whole.IsValid() && AreTheSameOutputsByIdAt(Arrived->GetRigLogic(), *Whole, TConstArrayView<FAuthoredRig>(WithUnnamed.Rigs, 2), LOD));
	}
	return true;
}

// A composed asset's load fetches nothing past its inline units, a single rig's as a composed one's. The first use of the
// composed character, its coarsest LOD reported, fetches once, the window the composition's table - an inline unit -
// pairs; every unit is read once - the fetch's reads are the units it made resident - and the game thread waits for
// none: each Advance returns with the reads held, whether they land ahead of the next frame's end or several frame ends
// behind it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAComposedFirstUseFetchesItsWindowOnce,
	"RigLogic5.RL5.Residency.AComposedFirstUseFetchesTheWindowItsInlineTablePairsOnceEachUnitOnceAndTheGameThreadWaitsForNone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAComposedFirstUseFetchesItsWindowOnce::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
	const FAuthoredRig Single = AuthorRig(*this, 2u);
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Whole.Image.IsValid() || !Single.Image.IsValid())
	{
		return false;
	}
	{
		const FStreamInEditor AsAGame;
		FStreamedAsset Stored;
		FStreamedAsset StoredSingle;
		if (!Stored.Store(*this, TEXT("ComposedLoadFetchesNothing"), Whole.Image->GetBytes(), nullptr, TConstArrayView<uint8>(), Whole.Composition)
			|| !StoredSingle.Store(*this, TEXT("SingleLoadFetchesNothing"), Single.Image->GetBytes()))
		{
			return false;
		}
		for (const FStreamedAsset* Each : {&Stored, &StoredSingle})
		{
			const TSharedPtr<const FDNA3Image> Loaded = Each->Asset->GetImage();
			TestTrue(*FString::Printf(TEXT("%s: its load leaves no fetch in flight and holds its inline units alone"), *Each->Asset->GetName()),
				Loaded.IsValid() && Loaded->IsStreamed() && !Loaded->HasFetchInFlight() && HoldsTheInlineUnitsAlone(Loaded->TryLock()));
		}
	}

	// The character's last LOD pairs the member's LOD 3, where its objects are stored: its window reads it.
	const n2io::UnitId MemberLODs[FComposedRig::NumLODs] = {0u, 3u};
	const FComposedRig Paired = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member, FComposedRig::MemberUnit, MemberLODs);
	if (!Paired.Image.IsValid())
	{
		return false;
	}
	for (const int32 FramesHeld : {0, 3})
	{
		// The image as the asset's load leaves it: its inline units alone resident.
		FHeldResidency Fixture;
		if (!Fixture.Build(*this, Paired.Image, Paired.Composition))
		{
			return false;
		}
		const TSharedPtr<FRL5Residency>& Residency = Fixture.Residency;
		FHeldByteSource* Held = Fixture.Held;
		const int32 FlushesAhead = Held->NumFlushes;
		const int32 ReadyAhead = NumWithStatus(UnitsOf(Fixture.Image->TryLock()), n2io::UnitStatus::Ready);
		const double Now = FPlatformTime::Seconds();
		Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
		// Each Advance behind a launch returns with every read of the fetch held: the game thread waits for none.
		const auto ReturnsWithTheReadsHeld = [&Residency, Held, Now, FramesHeld](int32 NumFlushes)
		{
			bool bReturned = Held->NumFlushes == NumFlushes && Held->NumHeld() > 0 && Residency->HasTaskInFlight() && !Residency->IsTaskComplete();
			for (int32 Frame = 0; Frame < FramesHeld; ++Frame)
			{
				Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
				bReturned &= !FRL5SharedRigsTestSeam::EndFrame(*Residency, Now) && Held->NumFlushes == NumFlushes && Held->NumHeld() > 0 && !Residency->IsTaskComplete();
			}
			return bReturned;
		};
		const bool bIssued = FRL5SharedRigsTestSeam::EndFrame(*Residency, Now) && ReturnsWithTheReadsHeld(FlushesAhead + 1);
		const int32 NumReads = Held->NumHeld();
		// The frame's report ahead of the landing: the frame's end takes the first use.
		Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
		Held->Release([](int32) { return EStatus::Done; });
		bool bEachUnitOnce = false;
		if (WaitUntil([&Residency]() { return Residency->IsTaskComplete(); }))
		{
			bEachUnitOnce = NumWithStatus(UnitsOf(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(*Residency)), n2io::UnitStatus::Ready) == ReadyAhead + NumReads;
		}
		const bool bTaken = FRL5SharedRigsTestSeam::EndFrame(*Residency, Now);
		const TSharedPtr<FRL5SharedRig> Shared = Residency->GetRig().Rig;
		TestTrue(*FString::Printf(TEXT("held %d frame ends: the first use fetches the window its inline table pairs, the game thread waiting for none of its reads"), FramesHeld), bIssued && NumReads > 0);
		TestTrue(*FString::Printf(TEXT("held %d frame ends: every unit is read once, and the take behind the landing makes the rig whole from LOD 1 with no second fetch"), FramesHeld),
			bEachUnitOnce && bTaken && Shared.IsValid() && Shared->GetFirstLOD().Value == 1u && Held->NumFlushes == FlushesAhead + 1);
		TestEqual(*FString::Printf(TEXT("held %d frame ends: one window handed to an issue"), FramesHeld), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFetches, 1u);
		Residency->WaitForTask();
	}
	return true;
}

// The engine's asset compiling manager counts no pass of an arrival, and its FinishAllCompilation brings a LOD reported
// in, blocking, where no world is inside its tick: inside one it changes no rig that stands and waits for no arrival.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyFinishAllCompilationBringsAClaimedLODIn,
	"RigLogic5.RL5.Residency.FinishAllCompilationBringsAClaimedLODInWhereNoWorldTicks",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyFinishAllCompilationBringsAClaimedLODIn::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	IAssetCompilingManager* Manager = FindRigCompilingManager();
	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestNotNull(TEXT("the rigs' compiling manager"), Manager) || !Authored.Image.IsValid())
	{
		return false;
	}
	const FStreamInEditor Streams;
	FStreamedAsset Stored;
	if (!Stored.Store(*this, TEXT("FinishBringsTheLODIn"), Authored.Image->GetBytes()))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Stored.Asset);
	if (!TestTrue(TEXT("the asset's residency, over a streamed image"), Residency.IsValid() && Residency->GetImage()->IsStreamed()))
	{
		return false;
	}
	Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	Manager->FinishAllCompilation();
	const TSharedPtr<FRL5SharedRig> Shared = Residency->GetRig().Rig;
	if (!TestTrue(TEXT("FinishAllCompilation fetches, validates and makes the rig of the coarsest LOD reported, blocking"), Shared.IsValid() && Shared->GetFirstLOD().Value == 1u))
	{
		return false;
	}
	const uint64 Generation = Shared->GetRigLogic().GetLibraryRig().generation();

	Residency->KeepAlive(FRL5MeshLOD{0});
	Residency->KeepAlive(FRL5MeshLOD{0});
	const bool bIssued = Residency->HasTaskInFlight();
	bool bInTick = true;
	FRL5SharedRigsTestSeam::OnWorldTickStart(*Rigs);
	ON_SCOPE_EXIT
	{
		if (bInTick)
		{
			FRL5SharedRigsTestSeam::OnWorldTickEnd(*Rigs);
		}
	};
	Manager->FinishAllCompilation();
	TestTrue(TEXT("inside a world's tick it takes none of the arrival its report issued and waits for none of it: generation and first LOD as they were"),
		bIssued && Residency->HasTaskInFlight() && Shared->GetRigLogic().GetLibraryRig().generation() == Generation && Shared->GetFirstLOD().Value == 1u);
	TestEqual(TEXT("the arrival's pass is not counted"), Manager->GetNumRemainingAssets(), 0);
	bInTick = false;
	FRL5SharedRigsTestSeam::OnWorldTickEnd(*Rigs);

	Residency->KeepAlive(FRL5MeshLOD{0});
	Manager->FinishAllCompilation();
	TestTrue(TEXT("outside every world's tick it brings the LOD reported into the same rig, nothing left in flight"),
		Residency->GetRig().Rig == Shared && Shared->GetFirstLOD().Value == 0u && !Residency->HasTaskInFlight() && !Residency->GetImage()->HasFetchInFlight());
	return true;
}

// Eager, beside Never, the one eviction an Eager residency takes: the coarsest LOD reported makes the rig whole from LOD 0;
// reported there for longer than twice the eviction delay nothing is retired, and the node reporting LOD 0 fetches nothing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyEagerMakesTheRigFromTheFinestLOD,
	"RigLogic5.RL5.Residency.UnderEagerTheFirstUseMakesTheRigFromLOD0AndNoArrivalFollows",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyEagerMakesTheRigFromTheFinestLOD::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	FHeldResidency Fixture;
	Fixture.Policy = EDNA3ResidencyPolicy::Eager;
	Fixture.Eviction = EDNA3EvictionPolicy::Never;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Authored.Image.IsValid() || !Fixture.Build(*this, Authored.Image))
	{
		return false;
	}
	const TOptional<FRL5FrameEnd> FrameEnd = FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs);
	if (!TestTrue(TEXT("outside every world's tick a frame end is made"), FrameEnd.IsSet()))
	{
		return false;
	}
	FRL5Residency& Residency = *Fixture.Residency;
	FHeldByteSource* Held = Fixture.Held;
	// Frame ends at At, as far as they go, every read landed whole and each task polled to its end.
	const auto EndFrames = [&Residency, Held, &FrameEnd](double At)
	{
		FFrameEndPump Pump;
		do
		{
			FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
			Held->Release([](int32) { return EStatus::Done; });
			WaitUntil([&Residency]() { return !Residency.HasTaskInFlight() || Residency.IsTaskComplete(); });
		}
		while (Pump.GoesOn(FRL5SharedRigsTestSeam::EndFrame(Residency, At, FrameEnd.GetPtrOrNull())));
	};
	const double Now = 100.0;
	const double FrameSeconds = 1.0 / 64.0;
	Fixture.Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	Fixture.Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	EndFrames(Now);
	const TSharedPtr<FRL5SharedRig> Shared = Fixture.GetRig().Rig;
	if (!TestTrue(TEXT("the coarsest LOD reported makes the rig whole from LOD 0"), Shared.IsValid() && Shared->GetFirstLOD().Value == 0u && Shared->GetRigLogic().GetLibraryRig().resident(0u)))
	{
		return false;
	}
	const int32 ReadsAhead = Held->NumReadsInto(0u, MAX_uint64);
	const int32 NumFrames = static_cast<int32>(2.0 * Fixture.EvictionDelay / FrameSeconds) + 1;
	bool bStood = true;
	for (int32 Frame = 1; Frame <= NumFrames; ++Frame)
	{
		Fixture.Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
		EndFrames(Now + Frame * FrameSeconds);
		bStood = bStood && Shared->GetFirstLOD().Value == 0u && Shared->GetRigLogic().GetLibraryRig().resident(0u);
	}
	TestTrue(TEXT("the coarsest LOD reported past twice the eviction delay, the rig stands from LOD 0"), bStood && Fixture.GetRig().Rig == Shared);
	Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
	Fixture.Residency->KeepAlive(FRL5MeshLOD{0});
	EndFrames(Now + (NumFrames + 1) * FrameSeconds);
	TestTrue(TEXT("the node reporting LOD 0 fetches nothing and launches no arrival"),
		Held->NumReadsInto(0u, MAX_uint64) == ReadsAhead && Fixture.GetRig().Rig == Shared && Shared->GetFirstLOD().Value == 0u && !Residency.HasTaskInFlight());
	return true;
}

// A residency made Eager beside WhenUnused, a pair the shared rigs never hand it: the residency's ensure reports it, as
// an error of the test, and the residency is Eager and evicts Never.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyEagerAskedWhenUnusedEvictsNever,
	"RigLogic5.RL5.Residency.AnEagerResidencyAskedToEvictWhenUnusedReportsTheDefectAndEvictsNever",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyEagerAskedWhenUnusedEvictsNever::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	FHeldResidency Fixture;
	Fixture.Policy = EDNA3ResidencyPolicy::Eager;
	Fixture.Eviction = EDNA3EvictionPolicy::WhenUnused;
	ExpectEnsure(*this, TEXT("InPolicy != EDNA3ResidencyPolicy::Eager || InEviction == EDNA3EvictionPolicy::Never"), TEXT("held: an Eager residency is asked to evict WhenUnused; it evicts Never"));
	if (!Authored.Image.IsValid() || !Fixture.Build(*this, Authored.Image))
	{
		return false;
	}
	TestTrue(TEXT("the residency is Eager and evicts Never"),
		FRL5SharedRigsTestSeam::GetPolicy(*Fixture.Residency) == EDNA3ResidencyPolicy::Eager && FRL5SharedRigsTestSeam::GetEviction(*Fixture.Residency) == EDNA3EvictionPolicy::Never);
	return true;
}

// WhenUnused: the rig whole from LOD 0 by a node reporting LOD 0 that then reports the coarsest LOD. LOD 0's units stand through
// the eviction delay behind its last report at LOD 0, the frame's end at the delay itself included, and the frame's end
// past the delay retires them: the rig stands from LOD 1, every object there bit for bit a whole rig's; LOD 0 reported again
// brings them back by an arrival.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyWhenUnusedRetiresTheFinerLODs,
	"RigLogic5.RL5.Residency.UnderWhenUnusedTheUnitsOfALODNotReportedAreRetiredPastTheEvictionDelayAndNotBefore",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyWhenUnusedRetiresTheFinerLODs::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	On.Fixture.Eviction = EDNA3EvictionPolicy::WhenUnused;
	if (!On.Build(*this) || !On.LinkTheFinestLOD(*this))
	{
		return false;
	}
	On.EndFramesPolling(On.Now);
	if (!TestTrue(TEXT("the arrival makes the rig whole from LOD 0"), On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u && On.Shared->GetRigLogic().GetLibraryRig().resident(0u)))
	{
		return false;
	}
	const FRL5RigLogic& Rig = On.Shared->GetRigLogic();
	On.KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	// The last frame at or within the delay behind LOD 0's last report, at Now.
	const int32 LastFrameInUse = static_cast<int32>(On.Fixture.EvictionDelay / On.FrameSeconds);
	bool bStood = true;
	for (int32 Frame = 1; Frame <= LastFrameInUse; ++Frame)
	{
		On.KeepAlive();
		On.EndFramesPolling(On.Now + Frame * On.FrameSeconds);
		bStood = bStood && On.Shared->GetFirstLOD().Value == 0u && Rig.GetLibraryRig().resident(0u);
	}
	TestTrue(TEXT("within the eviction delay behind LOD 0's last report, the frame's end at the delay included, nothing is retired"), bStood && !On.Fixture.Residency->HasTaskInFlight());
	const double Retired = On.Now + On.Fixture.EvictionDelay + 0.25;
	On.KeepAlive();
	On.EndFramesPolling(Retired);
	TestTrue(TEXT("the frame's end past the eviction delay retires LOD 0's units: the same rig, standing from LOD 1"),
		On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 1u && !Rig.GetLibraryRig().resident(0u) && !On.Fixture.Residency->HasTaskInFlight());
	const TSharedPtr<FRL5RigLogic> Whole = CreateWholeRig(*On.Authored.Image);
	TestTrue(TEXT("at LOD 1 every object's outputs are, bit for bit, the whole rig's"),
		Whole.IsValid() && AreTheSameValues(OutputsByIdAt(On.Shared->GetRigLogic(), On.Authored, 1u), OutputsByIdAt(*Whole, On.Authored, 1u)));
	if (!On.LinkTheFinestLOD(*this))
	{
		return false;
	}
	On.KeepAlive();
	On.EndFramesPolling(Retired);
	return TestTrue(TEXT("the arrival behind the retire is scheduled: the same rig, whole from LOD 0 again, LOD 0's outputs bit for bit a whole rig's"),
		On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u && Rig.GetLibraryRig().resident(0u) && Whole.IsValid()
			&& AreTheSameValues(OutputsByIdAt(On.Shared->GetRigLogic(), On.Authored, 0u), OutputsByIdAt(*Whole, On.Authored, 0u)));
}

// WhenUnused over a rig of three LODs standing from LOD 1: the arrival of LOD 0 fails, the node reports the coarsest LOD
// and the frame's end past the eviction delay retires LOD 1, at which the authored rig lists no unit: the rig stands
// from LOD 2, the library's plan of LOD 1 its empty one. The retire's take brings nothing, so the miss stands behind
// it: LOD 0 reported within the retry delay issues nothing, and behind the retry delay LOD 0 arrives into the same rig.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyARetireKeepsTheMiss,
	"RigLogic5.RL5.Residency.ARetireBehindAMissedArrivalKeepsTheMissAndItsRetryDelay",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyARetireKeepsTheMiss::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	On.Fixture.Eviction = EDNA3EvictionPolicy::WhenUnused;
	if (!On.Build(*this, nullptr, false, 3u) || !TestTrue(TEXT("the retry delay is longer than the eviction delay by more than a second"), On.Fixture.RetryDelay > On.Fixture.EvictionDelay + 1.0))
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of a finer LOD's units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	On.KeepAlive(FRL5MeshLOD{1});
	On.KeepAlive();
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	Held.Release([](int32) { return EStatus::Done; });
	On.EndFramesPolling(On.Now);
	if (!TestTrue(TEXT("the arrival makes the rig stand from LOD 1"), On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 1u && On.Shared->GetRigLogic().GetLibraryRig().resident(1u)))
	{
		return false;
	}
	const FRL5RigLogic& Rig = On.Shared->GetRigLogic();
	On.KeepTheFinestLODAlive();
	const bool bIssued = Residency.HasTaskInFlight() && Held.NumHeld() > 0;
	Held.Release([](int32) { return EStatus::Failed; });
	const bool bMissed = bIssued && On.Fixture.TaskEnds() && FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()) && !Residency.HasTaskInFlight();
	On.KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	On.KeepAlive();
	On.EndFramesPolling(On.Now + On.FrameSeconds);
	const double Retired = On.Now + On.Fixture.EvictionDelay + 0.25;
	On.KeepAlive();
	On.EndFramesPolling(Retired);
	TestTrue(TEXT("the arrival of LOD 0 is issued and its failed fetch taken: the miss stands"), bMissed);
	TestTrue(TEXT("behind the missed arrival of LOD 0 the frame's end past the eviction delay keeps the same rig"), On.Fixture.GetRig().Rig == On.Shared);
	TestTrue(TEXT("behind the missed arrival of LOD 0 the frame's end past the eviction delay has the rig stand from LOD 2"), On.Shared->GetFirstLOD().Value == 2u);
	TestTrue(TEXT("behind the missed arrival of LOD 0 the frame's end past the eviction delay leaves LOD 0 without a plan, and LOD 1, at which the authored rig lists no unit, with its empty one"), !Rig.GetLibraryRig().resident(0u) && Rig.GetLibraryRig().resident(1u));
	TestTrue(TEXT("behind the missed arrival of LOD 0 the frames' ends past the eviction delay take every task they launch"), !Residency.HasTaskInFlight());
	const int32 NumFlushes = Held.NumFlushes;
	On.KeepTheFinestLODAlive();
	TestTrue(TEXT("within the retry delay LOD 0 reported behind the retire issues nothing: the miss stands"),
		!Residency.HasTaskInFlight() && !FRL5SharedRigsTestSeam::EndFrame(Residency, Retired + On.FrameSeconds, On.FrameEnd.GetPtrOrNull()) && Held.NumFlushes == NumFlushes);
	const double Retry = On.Now + On.Fixture.RetryDelay + 1.0;
	On.KeepAlive();
	const bool bIssuedAgain = FRL5SharedRigsTestSeam::EndFrame(Residency, Retry, On.FrameEnd.GetPtrOrNull()) && Held.NumFlushes == NumFlushes + 1;
	Held.Release([](int32) { return EStatus::Done; });
	On.EndFrames(Retry);
	return TestTrue(TEXT("behind the retry delay it is issued again, and LOD 0 arrives into the same rig"),
		bIssuedAgain && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u && Rig.GetLibraryRig().resident(0u));
}

// WhenUnused: a node moving between LOD 0 and the coarsest LOD every frame, for longer than twice the eviction delay, keeps
// LOD 0 alive: nothing is retired, nothing fetched, no task launched.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyALODBoundaryLaunchesNothing,
	"RigLogic5.RL5.Residency.UnderWhenUnusedAClaimOnALODBoundaryCausesNoArrivalAndNoRetire",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyALODBoundaryLaunchesNothing::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	On.Fixture.Eviction = EDNA3EvictionPolicy::WhenUnused;
	if (!On.Build(*this) || !On.LinkTheFinestLOD(*this))
	{
		return false;
	}
	On.EndFramesPolling(On.Now);
	FRL5Residency& Residency = *On.Fixture.Residency;
	const int32 ReadsAhead = On.Fixture.Held->NumReadsInto(0u, MAX_uint64);
	const int32 NumFrames = static_cast<int32>(2.0 * On.Fixture.EvictionDelay / On.FrameSeconds) + 1;
	bool bQuiet = On.Shared->GetFirstLOD().Value == 0u;
	for (int32 Frame = 1; Frame <= NumFrames; ++Frame)
	{
		On.KeepAlive(FRL5MeshLOD{(Frame & 1) != 0 ? FRL5Residency::CoarsestLOD : 0});
		On.KeepAlive();
		FRL5SharedRigsTestSeam::EndFrame(*On.Fixture.Residency, On.Now + Frame * On.FrameSeconds, On.FrameEnd.GetPtrOrNull());
		bQuiet = bQuiet && !Residency.HasTaskInFlight() && On.Shared->GetFirstLOD().Value == 0u;
	}
	return TestTrue(TEXT("past twice the eviction delay no frame launched a task, nothing was fetched, the rig stands from LOD 0"),
		bQuiet && On.Fixture.Held->NumReadsInto(0u, MAX_uint64) == ReadsAhead && On.Fixture.GetRig().Rig == On.Shared);
}

// WhenUnused: LOD 0 reported once and never again, beside the coarsest LOD reported at every frame, lapses by itself: its units
// stand through the eviction delay behind its report, the frame's end at the delay included, the first frame's end past
// it retires them - the same rig standing from LOD 1 - and no frame's end behind the retire moves.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyALODReportedOnceLapsesAndIsRetired,
	"RigLogic5.RL5.Residency.UnderWhenUnusedALODReportedOnceFinerThanEveryLODReportedLapsesAndIsRetiredPastTheEvictionDelay",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyALODReportedOnceLapsesAndIsRetired::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	On.Fixture.Eviction = EDNA3EvictionPolicy::WhenUnused;
	if (!On.Build(*this) || !On.LinkTheFinestLOD(*this))
	{
		return false;
	}
	On.EndFramesPolling(On.Now);
	if (!TestTrue(TEXT("the arrival makes the rig whole from LOD 0"), On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u && On.Shared->GetRigLogic().GetLibraryRig().resident(0u)))
	{
		return false;
	}
	const FRL5RigLogic& Rig = On.Shared->GetRigLogic();
	// LOD 0 was last reported ahead of the frame's end at Now.
	const int32 FirstFramePastTheDelay = static_cast<int32>(On.Fixture.EvictionDelay / On.FrameSeconds) + 1;
	const int32 NumFrames = static_cast<int32>(2.0 * On.Fixture.EvictionDelay / On.FrameSeconds) + 1;
	bool bKeptWithin = true;
	bool bStillBehind = true;
	int32 RetiredAt = INDEX_NONE;
	for (int32 Frame = 1; Frame <= NumFrames; ++Frame)
	{
		On.Fixture.Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
		On.EndFramesPolling(On.Now + Frame * On.FrameSeconds);
		const bool bFromLOD0 = On.Shared->GetFirstLOD().Value == 0u && Rig.GetLibraryRig().resident(0u);
		bKeptWithin = bKeptWithin && (Frame >= FirstFramePastTheDelay || bFromLOD0);
		RetiredAt = RetiredAt == INDEX_NONE && On.Shared->GetFirstLOD().Value == 1u ? Frame : RetiredAt;
		bStillBehind = bStillBehind && (RetiredAt == INDEX_NONE || (On.Shared->GetFirstLOD().Value == 1u && !On.Fixture.Residency->HasTaskInFlight()));
	}
	TestTrue(TEXT("within the eviction delay behind LOD 0's report, the frame's end at the delay included, LOD 0's units stand"), bKeptWithin);
	return TestTrue(*FString::Printf(TEXT("the first frame's end past the delay retires them (retired at frame %d of %d): the same rig, from LOD 1, LOD 0 without a plan, and no frame's end behind it launches a task"), RetiredAt, FirstFramePastTheDelay),
		RetiredAt == FirstFramePastTheDelay && bStillBehind && On.Fixture.GetRig().Rig == On.Shared && !Rig.GetLibraryRig().resident(0u) && Rig.GetLibraryRig().resident(1u));
}

// Evaluated and not updated under WhenUnused, beside the coarsest LOD reported at every frame: a node bound at mesh LOD 0 of
// a streamed rig of two LODs, its LOD 0 reported last at its last update, is evaluated with no update at every frame's end
// through twice the eviction delay. The first frame's end past the delay retires LOD 0, and behind it every evaluation finds
// its LOD retired, goes to LOD 1, the first the rig holds resident, which writes nothing: the pose is the source pose -
// the reference pose here - bit for bit at every frame behind the retire, and no ensure fires. Engine assumptions it
// fails on: behind PostUpdateAnimation, PerformAnimationProcessing evaluates the graph with no update ahead of it, so
// nothing is stamped or reported;
// HandleExistingParallelEvaluationTask(true, true) answers false at once for a component with no task, so the retire's
// join lets it go on; an ensure inside an automation test is reported as an error.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyANodeEvaluatedNotUpdatedBehindARetireGivesTheSourcePose,
	"RigLogic5.RL5.Residency.UnderWhenUnusedANodeEvaluatedAndNotUpdatedPastTheEvictionDelayGivesTheSourcePoseBehindTheRetireWithNoEnsure",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyANodeEvaluatedNotUpdatedBehindARetireGivesTheSourcePose::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const FStreamInEditor AsAGame;
	FAnimNodeFixture Fixture;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestNotNull(TEXT("the console variable a.RigLogic5.StreamInEditor"), AsAGame.Variable) || !Fixture.BuildMesh(*this, false, 2u))
	{
		return false;
	}
	FStreamedAsset Stored;
	if (!Stored.Store(*this, TEXT("EvaluatedNotUpdated"), Fixture.Rig.Image->GetBytes()))
	{
		return false;
	}
	Stored.Asset->bOverrideResidency = true;
	Stored.Asset->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::OnDemand);
	Stored.Asset->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(EDNA3EvictionPolicy::WhenUnused);
	Fixture.AttachAsset(*this, Stored.Asset);
	Fixture.BuildComponent(URL5AnimInstance::StaticClass());
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Stored.Asset);
	const TSharedPtr<const FDNA3Image> Streamed = Stored.Asset->GetImage();
	if (!TestTrue(TEXT("the asset's residency, over a streamed image, retires WhenUnused"),
		Residency.IsValid() && Streamed.IsValid() && Streamed->IsStreamed() && FRL5SharedRigsTestSeam::GetEviction(*Residency) == EDNA3EvictionPolicy::WhenUnused))
	{
		return false;
	}
	// The node's updates report LOD 0: the frames' ends behind them fetch, make and take the rig whole from LOD 0, the
	// last of them stamping LOD 0 at Now.
	const double Now = FApp::GetCurrentTime();
	Fixture.Tick();
	EndFrames(*Stored.Asset, Now);
	const bool bLanded = WaitUntil([&Streamed]() { return !Streamed->HasFetchInFlight(); });
	EndFrames(*Stored.Asset, Now);
	Fixture.Tick();
	EndFrames(*Stored.Asset, Now);
	const TSharedPtr<FRL5SharedRig> Shared = Residency->GetRig().Rig;
	if (!TestTrue(TEXT("the node's updates make the rig whole from LOD 0 and its bind takes it"),
		bLanded && Shared.IsValid() && Shared->GetFirstLOD().Value == 0u && Fixture.Native()->GetRigInstance() != nullptr && FRL5SharedRigsTestSeam::IsRigTaken(*Residency)))
	{
		return false;
	}
	// The engine's game-thread completion of the last update (USkeletalMeshComponent::PostAnimEvaluation) ends the anim
	// instance's need of one: the animation processing behind it evaluates and runs no update of the graph.
	Fixture.AnimInstance->PostUpdateAnimation();
	const FAnimNode_RL5& Node = FNativeHost::NodeOf(*Fixture.Native());
	const TOptional<double> LastUpdated = FRL5SharedRigsTestSeam::GetLastUpdatedSeconds(Node);
	TArray<FTransform> SourcePose = Fixture.Mesh->GetRefSkeleton().GetRefBonePose();
	for (FTransform& Each : SourcePose)
	{
		Each.NormalizeRotation();
	}
	const double Step = 0.25;
	const double Delay = EvictionDelayInSeconds();
	const int32 FirstFramePastTheDelay = static_cast<int32>(Delay / Step) + 1;
	const int32 NumFrames = static_cast<int32>(2.0 * Delay / Step) + 1;
	int32 RetiredAt = INDEX_NONE;
	int32 NumSourcePoses = 0;
	bool bNotUpdated = true;
	bool bMarkedOutOfUse = false;
	for (int32 Frame = 1; Frame <= NumFrames; ++Frame)
	{
		const double At = Now + Frame * Step;
		// The frame's application time, the one an update would stamp.
		const FSetCurrentTime AtTheFrame(At);
		// The frame's end and those behind it at the same time, as far as the residency moves: the retire's pass taken.
		Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, At);
		for (int32 Hop = 0; Hop < 8 && Residency->HasTaskInFlight(); ++Hop)
		{
			const FRL5Residency& Waited = *Residency;
			WaitUntil([&Waited]() { return Waited.IsTaskComplete(); });
			Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, At);
		}
		Fixture.Evaluate();
		// The stamp stands until the frame end that finds the LOD out of use marks it below 0 (FRL5BoundNode::MarkOutOfUse),
		// and stays there: an update would stamp At.
		const TOptional<double> Stamped = FRL5SharedRigsTestSeam::GetLastUpdatedSeconds(Node);
		bMarkedOutOfUse = bMarkedOutOfUse || (Stamped.IsSet() && Stamped.GetValue() < 0.0);
		bNotUpdated = bNotUpdated && LastUpdated.IsSet() && Stamped.IsSet() && (bMarkedOutOfUse ? Stamped.GetValue() < 0.0 : Stamped == LastUpdated);
		RetiredAt = RetiredAt == INDEX_NONE && Shared->GetFirstLOD().Value == 1u ? Frame : RetiredAt;
		if (RetiredAt == INDEX_NONE)
		{
			continue;
		}
		bool bSourcePose = Fixture.BoneSpace.Num() == SourcePose.Num();
		for (int32 Bone = 0; bSourcePose && Bone < SourcePose.Num(); ++Bone)
		{
			const FTransform& Actual = Fixture.BoneSpace[Bone];
			bSourcePose = Actual.GetTranslation() == SourcePose[Bone].GetTranslation() && Actual.GetRotation() == SourcePose[Bone].GetRotation() && Actual.GetScale3D() == SourcePose[Bone].GetScale3D();
		}
		NumSourcePoses += bSourcePose ? 1 : 0;
	}
	TestTrue(*FString::Printf(TEXT("the first frame's end past the eviction delay behind LOD 0's last report retires it (at frame %d of %d): the same rig, from LOD 1"), RetiredAt, FirstFramePastTheDelay),
		RetiredAt == FirstFramePastTheDelay && Residency->GetRig().Rig == Shared && !Shared->GetRigLogic().GetLibraryRig().resident(0u) && !Residency->HasTaskInFlight());
	TestEqual(TEXT("every evaluation behind the retire gives the source pose, bit for bit"), NumSourcePoses, NumFrames - FirstFramePastTheDelay + 1);
	TestTrue(TEXT("no evaluation ran an update of the node: its stamp stands"), bNotUpdated && bMarkedOutOfUse);
	return true;
}

// a.RigLogic5.ResidencyPolicy, a.RigLogic5.EvictionPolicy and a.RigLogic5.ReadAheadPolicy, read where a residency is made:
// one made under an enumerator's name takes that value whatever its asset says, one made before keeps its own, and the
// empty name is the asset's own.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheConsoleVariablesOverrideThePolicies,
	"RigLogic5.RL5.Residency.TheConsoleVariablesOverrideTheAssetsPoliciesOfAResidencyMadeUnderThem",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheConsoleVariablesOverrideThePolicies::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	static constexpr int32 NumAssets = 8;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Authored.Image.IsValid())
	{
		return false;
	}
	// Never loaded: a residency made for one launches nothing.
	TStrongObjectPtr<UDNA3Asset> Assets[NumAssets];
	for (int32 Index = 0; Index < NumAssets; ++Index)
	{
		Assets[Index].Reset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
		if (!TestTrue(*FString::Printf(TEXT("asset %d takes the authored image"), Index), Assets[Index]->Import(Authored.Image.ToSharedRef())))
		{
			return false;
		}
		Assets[Index]->bOverrideResidency = true;
		Assets[Index]->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::OnDemand);
		Assets[Index]->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(EDNA3EvictionPolicy::WhenUnused);
		Assets[Index]->ReadAheadPolicy = FPerPlatformDNA3ReadAheadPolicy(EDNA3ReadAheadPolicy::Never);
	}
	// Asset 5 holds Eager beside WhenUnused: Eager evicts Never; made OnDemand it evicts by its own WhenUnused.
	Assets[3]->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::Eager);
	Assets[3]->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(EDNA3EvictionPolicy::Never);
	Assets[5]->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::Eager);
	Assets[6]->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(EDNA3EvictionPolicy::Never);
	Assets[4]->ReadAheadPolicy = FPerPlatformDNA3ReadAheadPolicy(EDNA3ReadAheadPolicy::WhenMeshStreams);
	const auto HasPolicies = [](const TSharedPtr<FRL5Residency>& Residency, EDNA3ResidencyPolicy Policy, EDNA3EvictionPolicy Eviction)
	{
		return Residency.IsValid() && FRL5SharedRigsTestSeam::GetPolicy(*Residency) == Policy && FRL5SharedRigsTestSeam::GetEviction(*Residency) == Eviction;
	};
	const TSharedPtr<FRL5Residency> Before = Rigs->GetResidency(*Assets[0]);
	TestTrue(TEXT("unset, a residency takes its asset's own policies"), HasPolicies(Before, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::WhenUnused));
	{
		const FSetByCode EagerByCode(TEXT("a.RigLogic5.ResidencyPolicy"), TEXT("Eager"));
		TestTrue(TEXT("a residency made under ResidencyPolicy 1 is Eager over an OnDemand asset, its eviction Never"),
			HasPolicies(Rigs->GetResidency(*Assets[1]), EDNA3ResidencyPolicy::Eager, EDNA3EvictionPolicy::Never));
		TestTrue(TEXT("under ResidencyPolicy 1 one made before keeps its own"),
			Rigs->GetResidency(*Assets[0]) == Before && HasPolicies(Before, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::WhenUnused));
	}
	{
		const FSetByCode NeverByCode(TEXT("a.RigLogic5.EvictionPolicy"), TEXT("Never"));
		TestTrue(TEXT("a residency made under EvictionPolicy 0 evicts Never over a WhenUnused asset"),
			HasPolicies(Rigs->GetResidency(*Assets[2]), EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never));
		TestTrue(TEXT("under EvictionPolicy 0 the ones made before keep theirs"),
			Rigs->GetResidency(*Assets[0]) == Before && HasPolicies(Before, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::WhenUnused)
				&& HasPolicies(Rigs->GetResidency(*Assets[1]), EDNA3ResidencyPolicy::Eager, EDNA3EvictionPolicy::Never));
	}
	{
		const FSetByCode OnDemandByCode(TEXT("a.RigLogic5.ResidencyPolicy"), TEXT("OnDemand"));
		TestTrue(TEXT("a residency made under ResidencyPolicy 0 is OnDemand over an Eager asset, its eviction the asset's own"),
			HasPolicies(Rigs->GetResidency(*Assets[5]), EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::WhenUnused));
	}
	{
		const FSetByCode WhenUnusedByCode(TEXT("a.RigLogic5.EvictionPolicy"), TEXT("WhenUnused"));
		TestTrue(TEXT("a residency made under EvictionPolicy 1 evicts WhenUnused over a Never asset"),
			HasPolicies(Rigs->GetResidency(*Assets[6]), EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::WhenUnused));
	}
	{
		const FSetByCode WhenMeshStreamsByCode(TEXT("a.RigLogic5.ReadAheadPolicy"), TEXT("WhenMeshStreams"));
		const TSharedPtr<FRL5Residency> ReadingAhead = Rigs->GetResidency(*Assets[7]);
		TestTrue(TEXT("a residency made under ReadAheadPolicy WhenMeshStreams reads ahead over a Never asset, its other policies the asset's own"),
			HasPolicies(ReadingAhead, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::WhenUnused) && FRL5SharedRigsTestSeam::GetReadAhead(*ReadingAhead) == EDNA3ReadAheadPolicy::WhenMeshStreams);
		TestTrue(TEXT("under ReadAheadPolicy WhenMeshStreams one made before keeps its own Never"),
			Before.IsValid() && Rigs->GetResidency(*Assets[0]) == Before && FRL5SharedRigsTestSeam::GetReadAhead(*Before) == EDNA3ReadAheadPolicy::Never);
	}
	{
		const FSetByCode OwnResidency(TEXT("a.RigLogic5.ResidencyPolicy"), TEXT(""));
		const FSetByCode OwnEviction(TEXT("a.RigLogic5.EvictionPolicy"), TEXT(""));
		const FSetByCode OwnReadAhead(TEXT("a.RigLogic5.ReadAheadPolicy"), TEXT(""));
		TestTrue(TEXT("under the empty name a residency over an Eager asset is Eager, its eviction Never"),
			HasPolicies(Rigs->GetResidency(*Assets[3]), EDNA3ResidencyPolicy::Eager, EDNA3EvictionPolicy::Never));
		const TSharedPtr<FRL5Residency> Own = Rigs->GetResidency(*Assets[4]);
		TestTrue(TEXT("under the empty name a residency over an OnDemand, WhenUnused, WhenMeshStreams asset takes all three"),
			HasPolicies(Own, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::WhenUnused) && FRL5SharedRigsTestSeam::GetReadAhead(*Own) == EDNA3ReadAheadPolicy::WhenMeshStreams);
	}
	return true;
}

namespace UE::RL5Module::ResidencyTests
{
	// The units of Dumped of a type Source holds none of: the compiled-metadata unit - the inline units keep it, DNA3's
	// Required ones do not - and the compiled units.
	struct FCompiledUnits
	{
		FCompiledUnits(const FDNA3LockedImage& Source, const FDNA3LockedImage& Dumped)
		{
			const TArray<FUnitState> SourceUnits = UnitsOf(Source);
			const rl5::InlineUnitsFilter InlineUnits;
			const n2io::UnitTypeFilter Required = dna3::filters::presets::required();
			for (const FUnitState& Unit : UnitsOf(Dumped))
			{
				if (SourceUnits.ContainsByPredicate([&Unit](const FUnitState& Of) { return Of.Type == Unit.Type; }))
				{
					continue;
				}
				const n2io::UnitRangeQuery Key(Unit.Type, Unit.Version, Unit.Id, Unit.Id, Unit.AssetId, Unit.FragmentId);
				const bool bMetadata = InlineUnits.isUnitRangeNeeded(Key, nullptr) && !Required.isUnitRangeNeeded(Key, nullptr);
				(bMetadata ? Metadata : Units).Add(Unit);
			}
		}

		bool IsCompiledUnit(const n2io::Index& Entry) const
		{
			return Units.ContainsByPredicate([&Entry](const FUnitState& Unit) { return Unit.Type == Entry.type && Unit.Id == Entry.id && Unit.AssetId == Entry.assetId && Unit.FragmentId == Entry.fragmentId; });
		}

		bool IsMetadata(const n2io::Index& Entry) const
		{
			return Metadata.ContainsByPredicate([&Entry](const FUnitState& Unit) { return Unit.Type == Entry.type && Unit.AssetId == Entry.assetId && Unit.FragmentId == Entry.fragmentId; });
		}

		// Dumped's bytes, each compiled unit's - at chunk AtChunk alone where set, a Singleton compiled unit at no chunk -
		// overwritten with 0xFF; the number overwritten in OutNumDamaged.
		TArray<uint8> Damaged(TConstArrayView<uint8> Dumped, TOptional<uint32> AtChunk, int32& OutNumDamaged) const
		{
			TArray<uint8> Bytes(Dumped);
			OutNumDamaged = 0;
			for (const FUnitExtent& Extent : ExtentsOf(Dumped))
			{
				if (IsCompiledUnit(Extent.Entry) && (!AtChunk.IsSet() || (Extent.Entry.id == AtChunk.GetValue() && !IsCompiledSingletonUnitType(Extent.Entry.type))))
				{
					FMemory::Memset(Bytes.GetData() + Extent.Offset, 0xFF, static_cast<SIZE_T>(Extent.Entry.size));
					++OutNumDamaged;
				}
			}
			return Bytes;
		}

		// How many of Of's units stand in Locked with Status.
		static int32 NumOf(TConstArrayView<FUnitState> Of, const FDNA3LockedImage& Locked, n2io::UnitStatus Status)
		{
			int32 Num = 0;
			for (const FUnitState& Unit : UnitsOf(Locked))
			{
				Num += Unit.Status == Status && Of.ContainsByPredicate([&Unit](const FUnitState& Listed) { return Listed.Type == Unit.Type && Listed.Id == Unit.Id && Listed.AssetId == Unit.AssetId && Listed.FragmentId == Unit.FragmentId; }) ? 1 : 0;
			}
			return Num;
		}

		TArray<FUnitState> Metadata;
		TArray<FUnitState> Units;
	};

	// A residency over Whole asked in Representation under Policy, LOD 1 reported to it at its first NumFramesAtLOD1 frames and LOD 0
	// at every frame behind them, its frames ended - every read the source holds landed Done - until its rig stands from
	// LOD 0 and the frame ends move nothing more.
	struct FRepresentedRig
	{
		bool Run(FAutomationTestBase& Test, const TSharedPtr<FDNA3Image>& Whole, rl5::UnitRepresentation Representation, EDNA3ResidencyPolicy Policy)
		{
			Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
			Fixture.Representation = Representation;
			Fixture.Policy = Policy;
			if (!Test.TestNotNull(TEXT("the shared rigs"), Rigs) || !Fixture.Build(Test, Whole))
			{
				return false;
			}
			FrameEnd = FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs);
			if (!Test.TestTrue(TEXT("outside every world's tick a frame end is made"), FrameEnd.IsSet()))
			{
				return false;
			}
			FRL5Residency& Residency = *Fixture.Residency;
			bool bMoved = true;
			for (int32 Frame = 0; Frame < MaxFrames && (bMoved || !Stands()); ++Frame)
			{
				Residency.KeepAlive(FRL5MeshLOD{Frame < NumFramesAtLOD1 ? 1 : 0});
				FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
				if (Fixture.Held->NumHeld() > 0)
				{
					Fixture.Held->Release([](int32) { return EStatus::Done; });
				}
				WaitUntil([&Residency]() { return !Residency.HasTaskInFlight() || Residency.IsTaskComplete(); });
				bMoved = FRL5SharedRigsTestSeam::EndFrame(Residency, Now + Frame * FrameSeconds, FrameEnd.GetPtrOrNull());
			}
			Shared = Fixture.GetRig().Rig;
			return Test.TestTrue(TEXT("the rig stands from LOD 0 and the frame ends move nothing more"), Stands() && !bMoved);
		}

		bool Stands() const
		{
			const TSharedPtr<FRL5SharedRig> Rig = Fixture.GetRig().Rig;
			return Rig.IsValid() && Rig->GetFirstLOD().Value == 0u && !Fixture.Residency->HasTaskInFlight();
		}

		static constexpr int32 MaxFrames = 32;
		int32 NumFramesAtLOD1 = 0;
		// A power of two: every frame end's time is exact, and MaxFrames of them stay within the eviction delay.
		const double Now = 100.0;
		const double FrameSeconds = 1.0 / 64.0;
		URL5SharedRigs* Rigs = nullptr;
		FHeldResidency Fixture;
		TOptional<FRL5FrameEnd> FrameEnd;
		TSharedPtr<FRL5SharedRig> Shared;
	};

	// Every LogRL5 line of a fallback to Source, whatever its verbosity: a line an AddExpectedError matches reaches the output
	// devices at Verbose.
	struct FFallbackLines final : public FOutputDevice
	{
		virtual void Serialize(const TCHAR* Text, ELogVerbosity::Type, const FName& Category) override
		{
			if (Category == FName(TEXT("LogRL5")) && FCString::Strstr(Text, TEXT("a compiled unit was refused")) != nullptr)
			{
				Lines.Add(Text);
			}
		}

		TArray<FString> Lines;
	};

	// Rigs[0]'s and Rigs[1]'s authored fragments, of one asset, as one whole image, and Asked, a configuration whose GUI
	// mapping names Rigs[0]'s first raw control: the library refuses a GUI mapping that names another object than a GUI,
	// under either representation, and the Metadata check refuses under Asked a form dumped under no GUI mapping.
	struct FTwoFragments
	{
		bool Build(FAutomationTestBase& Test)
		{
			auto DNA = pma::makeScoped<dna3::DNA>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
			if (!Test.TestTrue(TEXT("the two authored fragments attach"), DNA->attach(AuthorRigFragment(Rigs[0], 1u, 0u, 1u, 0u, TEXT("")))
				&& DNA->attach(AuthorRigFragment(Rigs[1], 1u, 1u, 1u, 0u, TEXT("b_")))))
			{
				return false;
			}
			Image = ToImage(Test, *DNA);
			Asked.GUIMapping = Rigs[0].ControlIds[0];
			return Image.IsValid();
		}

		FAuthoredRig Rigs[2];
		TSharedPtr<FDNA3Image> Image;
		FRL5Configuration Asked = FRL5Configuration(n2io::PersistentId(), nullptr);
	};
}

// DNA3's layout gate, the one the plugin runs over every window, passes over an image holding compiled units with no
// extension attached: it bounds the base schema's units and leaves a type no attached schema declares as it is.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsTheLayoutGatePassesWithNoExtensionAttached,
	"RigLogic5.RL5.CompiledUnits.TheLayoutGatePassesOverAnImageHoldingCompiledUnitsWithNoExtensionAttached",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsTheLayoutGatePassesWithNoExtensionAttached::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	const TSharedPtr<FDNA3Image> Dumped = Authored.Image.IsValid() ? DumpedImage(*this, *Authored.Image, RunningConfiguration()) : nullptr;
	if (!Dumped.IsValid())
	{
		return false;
	}
	const FCompiledUnits Compiled(Authored.Image->TryLock(), Dumped->TryLock());
	TestTrue(TEXT("the dump adds one compiled-metadata unit and compiled units"), Compiled.Metadata.Num() == 1 && Compiled.Units.Num() > 0);
	const dna3::Result Gated = Dumped->TryLock()->GetDNA().validate(dna3::ValidationTier::UnitLayout);
	return TestTrue(*FString::Printf(TEXT("the layout gate over every unit passes: %hs"), dna3::statusName(Gated.status)), static_cast<bool>(Gated));
}

// Twin residencies - one asked in Compiled over the dumped image, one in Source over the authored image - make rigs whose
// outputs are equal bit for bit at every LOD, on demand and eager.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsARigEvaluatesAsTheRigFromSource,
	"RigLogic5.RL5.CompiledUnits.ARigAskedInCompiledEvaluatesBitForBitAsTheRigFromSourceAtEveryLODOnDemandAndEager",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsARigEvaluatesAsTheRigFromSource::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	const TSharedPtr<FDNA3Image> Dumped = Authored.Image.IsValid() ? DumpedImage(*this, *Authored.Image, RunningConfiguration()) : nullptr;
	if (!Dumped.IsValid())
	{
		return false;
	}
	for (const EDNA3ResidencyPolicy Policy : {EDNA3ResidencyPolicy::OnDemand, EDNA3ResidencyPolicy::Eager})
	{
		FRepresentedRig Compiled;
		FRepresentedRig Source;
		if (!Compiled.Run(*this, Dumped, rl5::UnitRepresentation::Compiled, Policy) || !Source.Run(*this, Authored.Image, rl5::UnitRepresentation::Source, Policy))
		{
			return false;
		}
		TestTrue(*FString::Printf(TEXT("%s: the rigs' outputs are equal bit for bit at every LOD"), Policy == EDNA3ResidencyPolicy::Eager ? TEXT("eager") : TEXT("on demand")),
			AreTheSameAtEachLOD(EvaluatedAtEachLOD(Compiled.Shared->GetRigLogic()), EvaluatedAtEachLOD(Source.Shared->GetRigLogic())));
	}
	return true;
}

// The fetches of a window asked in Compiled against its twin asked in Source over the same image, eager and on demand:
// the twin's, and no fallback to Source. An image dumped under another floating point type is fetched as its twin is: its
// joints and ML compiled units, the Joints Singleton unit among them, are adapted in the storage type the rig runs, half
// floats widened and floats narrowed, every unit restored; behind the rig's unloads no compiled unit stays resident.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsTheFetchCounts,
	"RigLogic5.RL5.CompiledUnits.AWindowAskedInCompiledFetchesAsItsTwinFromSourceAndNeverFallsBackToSource",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsTheFetchCounts::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	const TSharedPtr<FDNA3Image> Dumped = Authored.Image.IsValid() ? DumpedImage(*this, *Authored.Image, RunningConfiguration()) : nullptr;
	if (!Dumped.IsValid())
	{
		return false;
	}
	for (const EDNA3ResidencyPolicy Policy : {EDNA3ResidencyPolicy::OnDemand, EDNA3ResidencyPolicy::Eager})
	{
		FRepresentedRig Compiled;
		FRepresentedRig Source;
		if (!Compiled.Run(*this, Dumped, rl5::UnitRepresentation::Compiled, Policy) || !Source.Run(*this, Dumped, rl5::UnitRepresentation::Source, Policy))
		{
			return false;
		}
		const FRL5Residency::FStepRecord& Asked = FRL5SharedRigsTestSeam::GetStepRecord(*Compiled.Fixture.Residency);
		const FRL5Residency::FStepRecord& Twin = FRL5SharedRigsTestSeam::GetStepRecord(*Source.Fixture.Residency);
		if (Policy == EDNA3ResidencyPolicy::Eager)
		{
			TestTrue(TEXT("eager: one fetch each, no fallback to Source"), Asked.NumFetches == 1u && Twin.NumFetches == 1u && Asked.NumSourceFallbacks == 0u);
		}
		else
		{
			// The units filter keeps the source of a chunk no dump reached: no compile waits for it.
			TestTrue(TEXT("on demand: the twin's fetches, no fallback to Source"), Asked.NumFetches == Twin.NumFetches && Asked.NumSourceFallbacks == 0u && Twin.NumSourceFallbacks == 0u);
		}
	}
	FRL5Configuration Other = RunningConfiguration();
	Other.FloatingPointType = Other.FloatingPointType == ERL5FloatingPointType::Float ? ERL5FloatingPointType::HalfFloat : ERL5FloatingPointType::Float;
	const TSharedPtr<FDNA3Image> OtherDumped = DumpedImage(*this, *Authored.Image, Other);
	FRepresentedRig Compiled;
	FRepresentedRig Source;
	if (!OtherDumped.IsValid() || !Compiled.Run(*this, OtherDumped, rl5::UnitRepresentation::Compiled, EDNA3ResidencyPolicy::Eager)
		|| !Source.Run(*this, OtherDumped, rl5::UnitRepresentation::Source, EDNA3ResidencyPolicy::Eager))
	{
		return false;
	}
	const FCompiledUnits OtherUnits(Authored.Image->TryLock(), OtherDumped->TryLock());
	const n2io::UnitType TypedTypes[] = {CompiledJointsUnitType(), CompiledJointsSingletonUnitType(), CompiledMLUnitType()};
	TArray<FUnitState> Typed;
	TArray<FUnitState> Untyped;
	for (const FUnitState& Unit : OtherUnits.Units)
	{
		(TConstArrayView<n2io::UnitType>(TypedTypes).Contains(Unit.Type) ? Typed : Untyped).Add(Unit);
	}
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Compiled.Fixture.Image->TryLock();
	const rl5::Stats Units = Compiled.Shared->GetRigLogic().GetStats();
	const FRL5Residency::FStepRecord& Asked = FRL5SharedRigsTestSeam::GetStepRecord(*Compiled.Fixture.Residency);
	TestEqual(TEXT("dumped under another floating point type: the twin's fetches"), Asked.NumFetches, FRL5SharedRigsTestSeam::GetStepRecord(*Source.Fixture.Residency).NumFetches);
	TestEqual(TEXT("dumped under another floating point type: no fallback to Source"), Asked.NumSourceFallbacks, 0u);
	TestTrue(TEXT("the dump holds joints or ML compiled units"), Typed.Num() > 0);
	TestTrue(TEXT("the dump holds compiled units of other modules"), Untyped.Num() > 0);
	TestTrue(*FString::Printf(TEXT("%s: every joints and ML compiled unit is restored adapted, none refused: %u adapted of %d, %u restored of %d, %u refused"),
		Other.FloatingPointType == ERL5FloatingPointType::HalfFloat ? TEXT("half floats under floats") : TEXT("floats under half floats"), Units.numAdaptedUnits, Typed.Num(),
		Units.numRestoredUnits, Typed.Num() + Untyped.Num(), Units.numRefusedUnits),
		Units.numAdaptedUnits == static_cast<uint32>(Typed.Num()) && Units.numRefusedUnits == 0u && Units.numRestoredUnits == static_cast<uint32>(Typed.Num() + Untyped.Num()));
	// A rig that stands has unloaded every compiled unit it restored.
	return TestEqual(TEXT("behind the unloads, no compiled unit is resident"), FCompiledUnits::NumOf(OtherUnits.Units, Locked, n2io::UnitStatus::Ready), 0);
}

// An image dumped in Scalar's layout, asked in Compiled on demand by a machine running another set, LOD 1 at its first
// use and LOD 0 arriving behind it: the twin's fetches over the same image asked in Source, no fallback to Source; the rig
// standing from LOD 0 restores every unit, none refused, its Joints units adapted, exactly the image's compiled Joints
// units, the arrival's among them, and evaluates at each LOD bit for bit as the authored image's rig compiled under the
// running configuration. Not run on a machine running Scalar.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsAnArrivalOfAnotherLayoutIsAdapted,
	"RigLogic5.RL5.CompiledUnits.AFinerLODArrivingInAnotherSetsLayoutRestoresAdaptedAsItsTwinFromSource",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsAnArrivalOfAnotherLayoutIsAdapted::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	if (RunningConfiguration().InstructionSet == ERL5InstructionSet::Scalar)
	{
		AddInfo(TEXT("this machine runs Scalar, whose layout the image is dumped in: the case is not run"));
		return true;
	}
	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	FRL5Configuration InScalar = RunningConfiguration();
	InScalar.InstructionSet = ERL5InstructionSet::Scalar;
	const TSharedPtr<FDNA3Image> Dumped = Authored.Image.IsValid() ? DumpedImage(*this, *Authored.Image, InScalar) : nullptr;
	if (!Dumped.IsValid())
	{
		return false;
	}
	FRepresentedRig Compiled;
	FRepresentedRig Source;
	Compiled.NumFramesAtLOD1 = 4;
	Source.NumFramesAtLOD1 = 4;
	if (!Compiled.Run(*this, Dumped, rl5::UnitRepresentation::Compiled, EDNA3ResidencyPolicy::OnDemand)
		|| !Source.Run(*this, Dumped, rl5::UnitRepresentation::Source, EDNA3ResidencyPolicy::OnDemand))
	{
		return false;
	}
	const FRL5Residency::FStepRecord& Asked = FRL5SharedRigsTestSeam::GetStepRecord(*Compiled.Fixture.Residency);
	TestTrue(TEXT("the twin's fetches, more than the first use's, and no fallback to Source"), Asked.NumFetches > 1u
		&& Asked.NumFetches == FRL5SharedRigsTestSeam::GetStepRecord(*Source.Fixture.Residency).NumFetches && Asked.NumSourceFallbacks == 0u);
	const rl5::Stats Units = Compiled.Shared->GetRigLogic().GetStats();
	const uint32 NumJointsUnits = NumUnitsOf(Dumped->TryLock(), {CompiledJointsUnitType(), CompiledJointsSingletonUnitType()});
	TestTrue(*FString::Printf(TEXT("of %u units %u restored, %u adapted of %u Joints units, %u refused"), Units.numUnits, Units.numRestoredUnits, Units.numAdaptedUnits, NumJointsUnits,
		Units.numRefusedUnits), Units.numUnits > 0u && Units.numRestoredUnits == Units.numUnits && Units.numRefusedUnits == 0u && NumJointsUnits > 1u
		&& Units.numAdaptedUnits == NumJointsUnits && Asked.NumAdaptedUnits == Units.numAdaptedUnits);
	const TSharedPtr<FRL5RigLogic> Twin = ValueOrNull(FRL5RigLogic::Create(Authored.Image->TryLock(), RunningConfiguration()));
	return TestTrue(TEXT("at each LOD, bit for bit, as the authored image's rig compiled under the running configuration"), Twin.IsValid()
		&& AreTheSameAtEachLOD(EvaluatedAtEachLOD(Compiled.Shared->GetRigLogic()), EvaluatedAtEachLOD(*Twin)));
}

// A whole dumped image, every compiled unit resident: its rig created at Compiled restores every unit; created at Source
// it restores none of as many units, and evaluates at each LOD bit for bit as the authored image's rig.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsARigCreatedAtSourceRestoresNone,
	"RigLogic5.RL5.CompiledUnits.ARigCreatedAtSourceOverAWholeDumpedImageRestoresNoneAndEvaluatesAsItsTwinFromSource",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsARigCreatedAtSourceRestoresNone::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	const TSharedPtr<FDNA3Image> Dumped = Authored.Image.IsValid() ? DumpedImage(*this, *Authored.Image, RunningConfiguration()) : nullptr;
	if (!Dumped.IsValid())
	{
		return false;
	}
	const TSharedPtr<FRL5RigLogic> AtCompiled = ValueOrNull(FRL5RigLogic::Create(Dumped->TryLock(), RunningConfiguration(), rl5::UnitRepresentation::Compiled));
	const TSharedPtr<FRL5RigLogic> AtSource = ValueOrNull(FRL5RigLogic::Create(Dumped->TryLock(), RunningConfiguration(), rl5::UnitRepresentation::Source));
	const TSharedPtr<FRL5RigLogic> Twin = ValueOrNull(FRL5RigLogic::Create(Authored.Image->TryLock(), RunningConfiguration()));
	if (!TestTrue(TEXT("the dumped image's rig at each representation and its twin are made"), AtCompiled.IsValid() && AtSource.IsValid() && Twin.IsValid()))
	{
		return false;
	}
	const rl5::Stats Restored = AtCompiled->GetStats();
	const rl5::Stats FromSource = AtSource->GetStats();
	const rl5::Stats OfTwin = Twin->GetStats();
	TestTrue(*FString::Printf(TEXT("at Compiled every unit restores: of %u units %u restored"), Restored.numUnits, Restored.numRestoredUnits),
		Restored.numUnits > 0u && Restored.numRestoredUnits == Restored.numUnits);
	TestTrue(*FString::Printf(TEXT("at Source none restores, of the twin's units: of %u units %u restored, the twin's %u"), FromSource.numUnits, FromSource.numRestoredUnits, OfTwin.numUnits),
		FromSource.numRestoredUnits == 0u && FromSource.numUnits == OfTwin.numUnits);
	return TestTrue(TEXT("at Source, at each LOD, bit for bit as the authored image's rig"), AreTheSameAtEachLOD(EvaluatedAtEachLOD(*AtSource), EvaluatedAtEachLOD(*Twin)));
}

// A whole authored image, no compiled unit listed, whose rig the library refuses under Compiled: its create restored
// nothing, so its residency creates once, never falls back and logs no fallback; the refusal, Validate's, stands Resident.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsAWholeImageOfNoCompiledUnitRefusedNeverFallsBack,
	"RigLogic5.RL5.CompiledUnits.AWholeImageListingNoCompiledUnitWhoseCreateIsRefusedCreatesOnceAndNeverFallsBack",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsAWholeImageOfNoCompiledUnitRefusedNeverFallsBack::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 1u, [](dna3::Fragment& Fragment) { AuthorMoreControlsThanSlots(Fragment); });
	if (!TestTrue(TEXT("the authored image is whole"), Authored.Image.IsValid() && !Authored.Image->IsStreamed()))
	{
		return false;
	}
	const rl5::Result Refusal = FRL5RigLogic::Validate(Authored.Image->TryLock(), RunningConfiguration(), rl5::UnitRepresentation::Compiled);
	const rl5::Result Listed = UE::RL5Module::Private::ValidateCompiledUnits(Authored.Image->TryLock(), RunningConfiguration(), rl5::CompiledUnitCheck::Metadata);
	if (!TestTrue(TEXT("the library refuses its rig under Compiled, and the Metadata check finds no compiled unit listed"), !Refusal && Listed.status == rl5::Status::Ok && Listed.data == 0u))
	{
		return false;
	}
	AddExpectedError(TEXT("the rig was refused"), EAutomationExpectedErrorFlags::Contains, 1);
	const TSharedRef<FRL5Residency> Residency = FRL5Residency::Create(Authored.Image.ToSharedRef(), RunningConfiguration(), EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never,
		rl5::UnitRepresentation::Compiled, TEXT("uncooked"));
	FFallbackLines Fallbacks;
	GLog->AddOutputDevice(&Fallbacks);
	for (int32 Frame = 0; Frame < 8 && (Residency->GetRig().Fetch != ERL5ImageFetch::Resident || Residency->HasTaskInFlight()); ++Frame)
	{
		Residency->KeepAlive(FRL5MeshLOD{0});
		WaitUntil([&Residency]() { return !Residency->HasTaskInFlight() || Residency->IsTaskComplete(); });
		FRL5SharedRigsTestSeam::EndFrame(*Residency, 100.0 + Frame / 64.0);
	}
	GLog->RemoveOutputDevice(&Fallbacks);
	const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Residency);
	return TestTrue(*FString::Printf(TEXT("no rig, the library's refusal Resident; one first use, %u, %u fallbacks, %d fallback lines, the residency on Compiled"),
		Record.NumFirstUses, Record.NumSourceFallbacks, Fallbacks.Lines.Num()),
		!Residency->GetRig().Rig.IsValid() && Residency->GetRig().Result == Refusal && Residency->GetRig().Fetch == ERL5ImageFetch::Resident
		&& Record.NumFirstUses == 1u && Record.NumSourceFallbacks == 0u && Fallbacks.Lines.IsEmpty()
		&& FRL5SharedRigsTestSeam::GetRepresentation(*Residency) == rl5::UnitRepresentation::Compiled);
}

// Whole images of one fragment and of two dumped under no GUI mapping, each asked under Compiled with a GUI mapping that
// names no GUI: the Metadata check refuses the first fragment's form and the library refuses the rig under either
// representation. Of one fragment nothing restored: one first use, no fallback. Of two the check reads the first fragment's
// form alone and the create each fragment's: one fallback to Source and one first use more, where the refusal stands.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsAWholeImageOfTwoFragmentsWhoseFirstFormIsRefusedIsAskedAgainUnderSource,
	"RigLogic5.RL5.CompiledUnits.AWholeImageOfTwoFragmentsWhoseFirstCompiledFormTheMetadataCheckRefusesAsksItsRefusedRigOnceMoreUnderSource",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsAWholeImageOfTwoFragmentsWhoseFirstFormIsRefusedIsAskedAgainUnderSource::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	pma::MemoryResource* const Scratch = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
	FTwoFragments Two;
	if (!Two.Build(*this))
	{
		return false;
	}
	const FAuthoredRig One = AuthorRig(*this, 1u);
	const TSharedPtr<FDNA3Image> Authored[2] = {One.Image, Two.Image};
	const FRL5Configuration Dumped = FRL5Configuration(n2io::PersistentId(), nullptr);
	const FRL5Configuration& Asked = Two.Asked;
	AddExpectedError(TEXT("the rig was refused"), EAutomationExpectedErrorFlags::Contains, 2);
	AddExpectedError(TEXT("a compiled unit was refused"), EAutomationExpectedErrorFlags::Contains, 1);
	for (int32 Each = 0; Each < 2; ++Each)
	{
		const int32 NumFragments = Each + 1;
		const FDNA3CookedImage Cooked = Authored[Each].IsValid() ? FRL5RigLogic::DumpCompiledUnits(Authored[Each]->GetBytes(), Dumped.Resolved(), Scratch) : FDNA3CookedImage();
		const TSharedPtr<FDNA3Image> Image = Cooked.Bytes.IsEmpty() ? nullptr : FDNA3ImageTestSeam::Load(TArray<uint8>(Cooked.Bytes)).Image;
		if (!TestTrue(*FString::Printf(TEXT("%d fragment(s): the dump loads, a whole image of that many fragments"), NumFragments),
			Image.IsValid() && !Image->IsStreamed() && Image->TryLock()->GetDNA().fragments().size() == static_cast<std::size_t>(NumFragments)))
		{
			return false;
		}
		const rl5::UnitRepresentation Last = Each == 0 ? rl5::UnitRepresentation::Compiled : rl5::UnitRepresentation::Source;
		const rl5::Result Listed = UE::RL5Module::Private::ValidateCompiledUnits(Image->TryLock(), Asked, rl5::CompiledUnitCheck::Metadata);
		const rl5::Result Refusal = FRL5RigLogic::Validate(Image->TryLock(), Asked, Last);
		if (!TestTrue(*FString::Printf(TEXT("%d fragment(s): the Metadata check refuses the form (%s) and the library the rig (%s)"), NumFragments,
			*UE::RL5Module::Private::DescribeResult(Listed), *UE::RL5Module::Private::DescribeResult(Refusal)), Listed.status != rl5::Status::Ok && !Refusal))
		{
			return false;
		}
		const TSharedRef<FRL5Residency> Residency = FRL5Residency::Create(Image.ToSharedRef(), Asked, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never,
			rl5::UnitRepresentation::Compiled, TEXT("cooked"));
		for (int32 Frame = 0; Frame < 8 && (Residency->GetRig().Fetch != ERL5ImageFetch::Resident || Residency->HasTaskInFlight()); ++Frame)
		{
			Residency->KeepAlive(FRL5MeshLOD{0});
			WaitUntil([&Residency]() { return !Residency->HasTaskInFlight() || Residency->IsTaskComplete(); });
			FRL5SharedRigsTestSeam::EndFrame(*Residency, 100.0 + Frame / 64.0);
		}
		const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Residency);
		const uint32 NumFallbacks = Each == 0 ? 0u : 1u;
		TestTrue(*FString::Printf(TEXT("%d fragment(s): no rig, the refusal Resident; %u first uses, %u fallbacks, the residency on %s"), NumFragments, Record.NumFirstUses,
			Record.NumSourceFallbacks, FRL5SharedRigsTestSeam::GetRepresentation(*Residency) == rl5::UnitRepresentation::Source ? TEXT("Source") : TEXT("Compiled")),
			!Residency->GetRig().Rig.IsValid() && Residency->GetRig().Result == Refusal && Residency->GetRig().Fetch == ERL5ImageFetch::Resident
			&& Record.NumFirstUses == 1u + NumFallbacks && Record.NumSourceFallbacks == NumFallbacks && FRL5SharedRigsTestSeam::GetRepresentation(*Residency) == Last);
	}
	return true;
}

// A compiled unit whose bytes the restore refuses, met at the first use (eager) or at the arrival of LOD 0 behind a
// first use at LOD 1 (on demand: the compile answers NotResident with the restore's status not Ok, waiting for its
// module's source): the rig is made from source after one fetch more and one fallback to Source, its error naming that
// status at the arrival, equal bit for bit to its twin from source; the residency stays on Source. The undamaged image
// met at the same arrival does not fall back.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsARefusedUnitFallsBack,
	"RigLogic5.RL5.CompiledUnits.ACompiledUnitTheRestoreRefusesMakesTheResidencyFallBackToSourceForOneFetchMore",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsARefusedUnitFallsBack::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	const TSharedPtr<FDNA3Image> Dumped = Authored.Image.IsValid() ? DumpedImage(*this, *Authored.Image, RunningConfiguration()) : nullptr;
	if (!Dumped.IsValid())
	{
		return false;
	}
	const FCompiledUnits Compiled(Authored.Image->TryLock(), Dumped->TryLock());
	int32 NumDamaged = 0;
	const TSharedPtr<FDNA3Image> Damaged = FDNA3ImageTestSeam::Load(Compiled.Damaged(Dumped->GetBytes(), TOptional<uint32>(), NumDamaged)).Image;
	if (!TestTrue(TEXT("every compiled unit's bytes are overwritten and the image passes the load gates"), NumDamaged > 0 && Damaged.IsValid()))
	{
		return false;
	}
	// One at the eager first use, one at the arrival on demand. The count is of warnings and errors alone.
	AddExpectedError(TEXT("a compiled unit was refused"), EAutomationExpectedErrorFlags::Contains, 2);
	FRepresentedRig Asked;
	FRepresentedRig Twin;
	if (!Asked.Run(*this, Damaged, rl5::UnitRepresentation::Compiled, EDNA3ResidencyPolicy::Eager) || !Twin.Run(*this, Authored.Image, rl5::UnitRepresentation::Source, EDNA3ResidencyPolicy::Eager))
	{
		return false;
	}
	const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Asked.Fixture.Residency);
	TestTrue(*FString::Printf(TEXT("one fetch more than the twin's, one fallback to Source: %u fetches against the twin's %u, %u fallbacks"), Record.NumFetches, FRL5SharedRigsTestSeam::GetStepRecord(*Twin.Fixture.Residency).NumFetches, Record.NumSourceFallbacks), Record.NumFetches == FRL5SharedRigsTestSeam::GetStepRecord(*Twin.Fixture.Residency).NumFetches + 1u && Record.NumSourceFallbacks == 1u);
	TestTrue(TEXT("the residency stays on Source"), FRL5SharedRigsTestSeam::GetRepresentation(*Asked.Fixture.Residency) == rl5::UnitRepresentation::Source);
	TestTrue(TEXT("the rig's outputs equal the twin's bit for bit at every LOD"), AreTheSameAtEachLOD(EvaluatedAtEachLOD(Asked.Shared->GetRigLogic()), EvaluatedAtEachLOD(Twin.Shared->GetRigLogic())));

	// The authored rig's objects are at its chunk 0, which states LOD 0 alone: LOD 1's first use restores nothing.
	int32 NumDamagedAtLOD0 = 0;
	const TSharedPtr<FDNA3Image> DamagedAtLOD0 = FDNA3ImageTestSeam::Load(Compiled.Damaged(Dumped->GetBytes(), TOptional<uint32>(0u), NumDamagedAtLOD0)).Image;
	if (!TestTrue(TEXT("the compiled units of chunk 0 are overwritten and the image passes the load gates"), NumDamagedAtLOD0 > 0 && DamagedAtLOD0.IsValid()))
	{
		return false;
	}
	FFallbackLines Fallbacks;
	FRepresentedRig Arriving;
	FRepresentedRig ArrivingTwin;
	FRepresentedRig Undamaged;
	Arriving.NumFramesAtLOD1 = 4;
	ArrivingTwin.NumFramesAtLOD1 = 4;
	Undamaged.NumFramesAtLOD1 = 4;
	GLog->AddOutputDevice(&Fallbacks);
	const bool bArrived = Arriving.Run(*this, DamagedAtLOD0, rl5::UnitRepresentation::Compiled, EDNA3ResidencyPolicy::OnDemand);
	GLog->RemoveOutputDevice(&Fallbacks);
	// In words: the sentence of a status the forged bytes can meet, never its number.
	bool bInWords = false;
	for (const rl5::CompilationStatus Status : {rl5::CompilationStatus::Build, rl5::CompilationStatus::Configuration, rl5::CompilationStatus::BlockLayout,
		rl5::CompilationStatus::Source, rl5::CompilationStatus::Damaged, rl5::CompilationStatus::Content})
	{
		bInWords = bInWords || (Fallbacks.Lines.Num() == 1 && Fallbacks.Lines[0].Contains(FString::Printf(TEXT("its compiled form refused: %s"), *UE::RL5Module::Private::DescribeCompilationStatus(Status))));
	}
	TestTrue(TEXT("on demand, the fallback at the arrival is one error naming the restore's status in words"), bInWords);
	if (!bArrived
		|| !ArrivingTwin.Run(*this, Authored.Image, rl5::UnitRepresentation::Source, EDNA3ResidencyPolicy::OnDemand)
		|| !Undamaged.Run(*this, Dumped, rl5::UnitRepresentation::Compiled, EDNA3ResidencyPolicy::OnDemand))
	{
		return false;
	}
	const FRL5Residency::FStepRecord& AtTheArrival = FRL5SharedRigsTestSeam::GetStepRecord(*Arriving.Fixture.Residency);
	const uint32 NumTwinFetches = FRL5SharedRigsTestSeam::GetStepRecord(*ArrivingTwin.Fixture.Residency).NumFetches;
	TestTrue(*FString::Printf(TEXT("on demand, at the arrival of LOD 0: one fetch more than the twin's, one fallback to Source: %u fetches against the twin's %u, %u fallbacks"), AtTheArrival.NumFetches, NumTwinFetches, AtTheArrival.NumSourceFallbacks),
		AtTheArrival.NumFetches == NumTwinFetches + 1u && AtTheArrival.NumSourceFallbacks == 1u && FRL5SharedRigsTestSeam::GetRepresentation(*Arriving.Fixture.Residency) == rl5::UnitRepresentation::Source);
	TestTrue(TEXT("on demand, the rig that fell back at the arrival equals its twin's bit for bit at every LOD"), AreTheSameAtEachLOD(EvaluatedAtEachLOD(Arriving.Shared->GetRigLogic()), EvaluatedAtEachLOD(ArrivingTwin.Shared->GetRigLogic())));
	return TestTrue(TEXT("on demand, the undamaged image's arrival of LOD 0 does not fall back: its residency stays on Compiled"),
		FRL5SharedRigsTestSeam::GetStepRecord(*Undamaged.Fixture.Residency).NumSourceFallbacks == 0u && FRL5SharedRigsTestSeam::GetRepresentation(*Undamaged.Fixture.Residency) == rl5::UnitRepresentation::Compiled);
}

// The chunk stating every declared LOD lists a deltaBlocks unit of its own whose rows form no group (one block of no row):
// it lays no group, the delta group table is kept by the fragment's Joints Singleton unit, the cook dumps that unit, and a
// first use at LOD 1, whose fetch brings no source unit the compiled form covers, restores every unit. Red on RigLogic5
// 63e78e3f (variant 96): the restore refused the chunk's unit and compiled it from the deltaBlocks unit no fetch brought,
// so the residency fell back to Source with a warning.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsACoarsestChunkOfNoGroupRestores,
	"RigLogic5.RL5.CompiledUnits.ACoarsestChunkOverItsOwnDeltaBlocksOfNoGroupRestoresWithNoFallBackToSource",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsACoarsestChunkOfNoGroupRestores::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 2u, [](dna3::Fragment& Fragment)
	{
		const n2io::PersistentId Group = Fragment.deltaGroups().ids()[0];
		auto Blocks = Fragment.deltaBlocks(1u).blocks();
		Blocks.resize(1u);
		Blocks[0].deltaGroupId() = Group;
	});
	const TSharedPtr<FDNA3Image> Dumped = Authored.Image.IsValid() ? DumpedImage(*this, *Authored.Image, RunningConfiguration()) : nullptr;
	if (!Dumped.IsValid())
	{
		return false;
	}
	const FCompiledUnits Compiled(Authored.Image->TryLock(), Dumped->TryLock());
	const bool bOwnBlocks = UnitsOf(Authored.Image->TryLock()).ContainsByPredicate([](const FUnitState& Unit) { return Unit.Type == dna3::units::deltaBlock && Unit.Id == 1u; });
	const bool bSingletonDumped = Compiled.Units.ContainsByPredicate([](const FUnitState& Unit) { return Unit.Type == CompiledJointsSingletonUnitType(); });
	if (!TestTrue(TEXT("chunk 1 lists its own deltaBlocks unit and the dump writes the Joints Singleton unit"), bOwnBlocks && bSingletonDumped))
	{
		return false;
	}
	for (const EDNA3ResidencyPolicy Policy : {EDNA3ResidencyPolicy::OnDemand, EDNA3ResidencyPolicy::Eager})
	{
		const TCHAR* const Named = Policy == EDNA3ResidencyPolicy::Eager ? TEXT("eager") : TEXT("on demand");
		FRepresentedRig Asked;
		FRepresentedRig Twin;
		Asked.NumFramesAtLOD1 = 4;
		Twin.NumFramesAtLOD1 = 4;
		FFallbackLines Fallbacks;
		GLog->AddOutputDevice(&Fallbacks);
		const bool bStands = Asked.Run(*this, Dumped, rl5::UnitRepresentation::Compiled, Policy);
		GLog->RemoveOutputDevice(&Fallbacks);
		if (!bStands || !Twin.Run(*this, Authored.Image, rl5::UnitRepresentation::Source, Policy))
		{
			return false;
		}
		const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Asked.Fixture.Residency);
		TestTrue(*FString::Printf(TEXT("%s: the compiled form is held: %u fallbacks to Source, %d fallback lines, the residency on Compiled"), Named, Record.NumSourceFallbacks, Fallbacks.Lines.Num()),
			Record.NumSourceFallbacks == 0u && Fallbacks.Lines.IsEmpty() && FRL5SharedRigsTestSeam::GetRepresentation(*Asked.Fixture.Residency) == rl5::UnitRepresentation::Compiled);
		TestTrue(*FString::Printf(TEXT("%s: the rig's outputs equal the twin's bit for bit at every LOD"), Named),
			AreTheSameAtEachLOD(EvaluatedAtEachLOD(Asked.Shared->GetRigLogic()), EvaluatedAtEachLOD(Twin.Shared->GetRigLogic())));
	}
	return true;
}

// A streamed rig the library refuses for a status other than NotResident, asked in Compiled: one fallback to Source and one
// first use more than its twin asked in Source, whose refusal it ends with, its error logged once a residency; a LOD
// reported again asks nothing more.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsARefusedRigIsAskedOnceMoreFromSource,
	"RigLogic5.RL5.CompiledUnits.ARigTheLibraryRefusesUnderCompiledIsAskedOnceMoreUnderSourceWhereItsRefusalStands",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsARefusedRigIsAskedOnceMoreFromSource::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	const double FrameSeconds = 1.0 / 64.0;
	AddExpectedError(TEXT("a compiled unit was refused"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedError(TEXT("the rig was refused"), EAutomationExpectedErrorFlags::Contains, 2);
	FHeldResidency Fixtures[2];
	const rl5::UnitRepresentation Representations[2] = {rl5::UnitRepresentation::Compiled, rl5::UnitRepresentation::Source};
	for (int32 Ask = 0; Ask < 2; ++Ask)
	{
		auto Fragment = pma::makeScoped<dna3::Fragment>(n2io::DatabaseId{0u}, n2io::AssetId{1u}, n2io::FragmentId{0u}, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		verify(dna3algo::setLODRanges(Fragment.get(), 1u).status == dna3algo::Status::Ok);
		AuthorMoreControlsThanSlots(*Fragment);
		FHeldResidency& Fixture = Fixtures[Ask];
		Fixture.Representation = Representations[Ask];
		if (!Fixture.Build(*this, ToImage(*this, std::move(Fragment))))
		{
			return false;
		}
		FRL5Residency& Residency = *Fixture.Residency;
		bool bMoved = true;
		for (int32 Frame = 0; Frame < 32 && bMoved; ++Frame)
		{
			Residency.KeepAlive(FRL5MeshLOD{0});
			FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
			if (Fixture.Held->NumHeld() > 0)
			{
				Fixture.Held->Release([](int32) { return EStatus::Done; });
			}
			WaitUntil([&Residency]() { return !Residency.HasTaskInFlight() || Residency.IsTaskComplete(); });
			bMoved = FRL5SharedRigsTestSeam::EndFrame(Residency, Now + Frame * FrameSeconds);
		}
		if (!TestFalse(TEXT("the frame ends move nothing more"), bMoved))
		{
			return false;
		}
	}
	const FRL5RigResult Asked = Fixtures[0].GetRig();
	const FRL5RigResult Twin = Fixtures[1].GetRig();
	TestTrue(*FString::Printf(TEXT("no rig, and the refusal of the twin from source: %s against %s"), *UE::RL5Module::Private::DescribeResult(Asked.Result), *UE::RL5Module::Private::DescribeResult(Twin.Result)),
		!Asked.Rig.IsValid() && !Twin.Rig.IsValid() && Asked.Result.status == rl5::Status::SlotCeilingExceeded && Asked.Result == Twin.Result && Asked.Fetch == Twin.Fetch);
	const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Fixtures[0].Residency);
	const FRL5Residency::FStepRecord& TwinRecord = FRL5SharedRigsTestSeam::GetStepRecord(*Fixtures[1].Residency);
	TestTrue(*FString::Printf(TEXT("one fallback to Source and one first use more than the twin's: %u fallbacks, %u first uses against the twin's %u"), Record.NumSourceFallbacks, Record.NumFirstUses, TwinRecord.NumFirstUses),
		Record.NumSourceFallbacks == 1u && TwinRecord.NumSourceFallbacks == 0u && Record.NumFirstUses == TwinRecord.NumFirstUses + 1u);
	TestTrue(TEXT("the residency stays on Source"), FRL5SharedRigsTestSeam::GetRepresentation(*Fixtures[0].Residency) == rl5::UnitRepresentation::Source);
	const uint32 NumFirstUses = Record.NumFirstUses;
	Fixtures[0].Residency->KeepAlive(FRL5MeshLOD{0});
	return TestTrue(TEXT("a LOD reported again asks nothing more and has the same refusal"),
		!FRL5SharedRigsTestSeam::EndFrame(*Fixtures[0].Residency, Now + 1.0) && Record.NumFirstUses == NumFirstUses && Record.NumSourceFallbacks == 1u && Fixtures[0].GetRig().Result == Asked.Result);
}

// Behind the unloads of a rig asked in Compiled, the compiled-metadata unit stays Ready and no compiled unit does.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsTheMetadataSurvivesTheUnload,
	"RigLogic5.RL5.CompiledUnits.TheCompiledMetadataUnitStaysReadyBehindEveryUnloadAndNoCompiledUnitDoes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsTheMetadataSurvivesTheUnload::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	const TSharedPtr<FDNA3Image> Dumped = Authored.Image.IsValid() ? DumpedImage(*this, *Authored.Image, RunningConfiguration()) : nullptr;
	if (!Dumped.IsValid())
	{
		return false;
	}
	const FCompiledUnits Compiled(Authored.Image->TryLock(), Dumped->TryLock());
	for (const EDNA3ResidencyPolicy Policy : {EDNA3ResidencyPolicy::OnDemand, EDNA3ResidencyPolicy::Eager})
	{
		FRepresentedRig Asked;
		if (!Asked.Run(*this, Dumped, rl5::UnitRepresentation::Compiled, Policy))
		{
			return false;
		}
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Asked.Fixture.Image->TryLock();
		TestTrue(*FString::Printf(TEXT("%s: the compiled-metadata unit Ready, no compiled unit"), Policy == EDNA3ResidencyPolicy::Eager ? TEXT("eager") : TEXT("on demand")),
			Compiled.Metadata.Num() == 1 && FCompiledUnits::NumOf(Compiled.Metadata, Locked, n2io::UnitStatus::Ready) == 1 && FCompiledUnits::NumOf(Compiled.Units, Locked, n2io::UnitStatus::Ready) == 0);
	}
	return true;
}

// A cook's dump is the same bytes each time and differs by Configuration; its stored layout, under RigLogic 5's image
// extension, holds the compiled-metadata unit in the inline data and every compiled unit in a payload.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsTheCooksBytesAndLayout,
	"RigLogic5.RL5.CompiledUnits.ADumpIsTheSameBytesEachTimeAndItsLayoutHoldsTheMetadataInlineAndTheCompiledUnitsInPayloads",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsTheCooksBytesAndLayout::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	if (!Authored.Image.IsValid())
	{
		return false;
	}
	FRL5Configuration Other = RunningConfiguration();
	Other.FloatingPointType = Other.FloatingPointType == ERL5FloatingPointType::Float ? ERL5FloatingPointType::HalfFloat : ERL5FloatingPointType::Float;
	const TSharedPtr<FDNA3Image> Dumped = DumpedImage(*this, *Authored.Image, RunningConfiguration());
	const TSharedPtr<FDNA3Image> Again = DumpedImage(*this, *Authored.Image, RunningConfiguration());
	const TSharedPtr<FDNA3Image> OtherDumped = DumpedImage(*this, *Authored.Image, Other);
	if (!Dumped.IsValid() || !Again.IsValid() || !OtherDumped.IsValid())
	{
		return false;
	}
	TestTrue(TEXT("two dumps of one image are the same bytes"), HoldSameBytes(Dumped->GetBytes(), Again->GetBytes()));
	TestFalse(TEXT("a dump under another floating point type is other bytes"), HoldSameBytes(Dumped->GetBytes(), OtherDumped->GetBytes()));
	const TSharedPtr<FDNA3ImageBulkData> Layout = FDNA3ImageBulkData::Create(*Dumped);
	if (!TestTrue(TEXT("the dumped image has a stored layout"), Layout.IsValid()))
	{
		return false;
	}
	const FCompiledUnits Compiled(Authored.Image->TryLock(), Dumped->TryLock());
	int32 NumInline = 0;
	int32 NumInPayloads = 0;
	for (const FUnitExtent& Extent : ExtentsOf(Dumped->GetBytes()))
	{
		const TOptional<FDNA3FoundRange> Found = Layout->FindRange(Extent.Offset);
		const FDNA3StoredRange* Range = Found.IsSet() ? Found->Range : nullptr;
		const bool bInline = Range != nullptr && Range->Payload == INDEX_NONE;
		NumInline += Compiled.IsMetadata(Extent.Entry) && bInline ? 1 : 0;
		NumInPayloads += Compiled.IsCompiledUnit(Extent.Entry) && Range != nullptr && !bInline ? 1 : 0;
	}
	return TestTrue(TEXT("the compiled-metadata unit lies in the inline data, every compiled unit in a payload"),
		Compiled.Metadata.Num() == 1 && NumInline == 1 && Compiled.Units.Num() > 0 && NumInPayloads == Compiled.Units.Num());
}

// The cook and the runtime choose one Configuration: the running platform's target is the running platform's own.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsTheCookAndTheRuntimeChooseAlike,
	"RigLogic5.RL5.CompiledUnits.TheConfigurationOfTheRunningPlatformsTargetIsTheRunningPlatformsOwn",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsTheCookAndTheRuntimeChooseAlike::RunTest(const FString& Parameters)
{
	// Through the module's interface alone: the module is an include path of this one, not a link.
	const ITargetPlatform* Running = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	if (!TestNotNull(TEXT("the running platform's target"), Running))
	{
		return false;
	}
	const FRL5Configuration OfRunning = FRL5Configuration(n2io::PersistentId(), Running);
	const FRL5Configuration OfNone = FRL5Configuration(n2io::PersistentId(), nullptr);
	return TestTrue(TEXT("the same floating point type, model and instruction set"), OfRunning.ToCookedConfiguration() == OfNone.ToCookedConfiguration());
}

// A cook for the running platform in the 16-row and in the 8-row joints block layout: each image is, byte for byte, the
// dump under the layout's instruction set stated, AVX and SSE; the dump stated NEON is the dump stated SSE; the two layouts
// differ in the compiled-metadata unit, which records the layout, and in compiled joints units alone. Not run where this
// machine runs no AVX.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsEachCookedJointsLayoutIsTheDumpUnderItsSet,
	"RigLogic5.RL5.CompiledUnits.EachCookedJointsLayoutIsTheDumpUnderItsInstructionSetAndTheTwoDifferInTheJointsUnitsAlone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsEachCookedJointsLayoutIsTheDumpUnderItsSet::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	const ITargetPlatform* Running = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	if (!Authored.Image.IsValid() || !TestNotNull(TEXT("the running platform's target"), Running))
	{
		return false;
	}
	FRL5Configuration UnderAVX;
	UnderAVX.InstructionSet = ERL5InstructionSet::AVX;
	if (UnderAVX.Resolved().InstructionSet != ERL5InstructionSet::AVX)
	{
		AddInfo(TEXT("this machine does not run AVX, which lays 16 rows: the case is not run"));
		return true;
	}
	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	const FPerPlatformRL5JointsLayout LayoutWas = Settings->JointsLayout;
	const FRL5ImageExtension Extension;
	const auto CookedIn = [&Authored, Running, Settings, &Extension](ERL5CookedJointsLayout Layout)
	{
		Settings->JointsLayout = FPerPlatformRL5JointsLayout();
		Settings->JointsLayout.PerPlatform.Add(FName(*Running->IniPlatformName()), static_cast<int32>(Layout));
		return Extension.CookImage(*Authored.Image, n2io::PersistentId(), Running).Bytes;
	};
	const TArray<uint8> Sixteen = CookedIn(ERL5CookedJointsLayout::SixteenRows);
	const TArray<uint8> Eight = CookedIn(ERL5CookedJointsLayout::EightRows);
	Settings->JointsLayout = LayoutWas;
	const auto DumpedUnder = [&Authored, Running](ERL5InstructionSet Set)
	{
		FRL5Configuration Named = FRL5Configuration(n2io::PersistentId());
		Named.FloatingPointType = FRL5Configuration(n2io::PersistentId(), Running).FloatingPointType;
		Named.InstructionSet = Set;
		return FRL5RigLogic::DumpCompiledUnits(Authored.Image->GetBytes(), Named, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch)).Bytes;
	};
	TestTrue(TEXT("16 rows: the dump under AVX, byte for byte"), Sixteen.Num() > 0 && HoldSameBytes(Sixteen, DumpedUnder(ERL5InstructionSet::AVX)));
	TestTrue(TEXT("8 rows: the dump under SSE, byte for byte"), Eight.Num() > 0 && HoldSameBytes(Eight, DumpedUnder(ERL5InstructionSet::SSE)));
	const TArray<uint8> StatedNEON = DumpedUnder(ERL5InstructionSet::NEON);
	TestTrue(TEXT("the dump stated NEON is the dump stated SSE, byte for byte"), StatedNEON.Num() > 0 && HoldSameBytes(StatedNEON, DumpedUnder(ERL5InstructionSet::SSE)));
	const TSharedPtr<FDNA3Image> SixteenImage = FDNA3ImageTestSeam::Load(TArray<uint8>(Sixteen)).Image;
	if (!TestTrue(TEXT("the 16-row image passes the load gates"), SixteenImage.IsValid()))
	{
		return false;
	}
	const FCompiledUnits Compiled(Authored.Image->TryLock(), SixteenImage->TryLock());
	const n2io::UnitType CompiledJoints = CompiledJointsUnitType();
	const TArray<FUnitExtent> SixteenUnits = ExtentsOf(Sixteen);
	const TArray<FUnitExtent> EightUnits = ExtentsOf(Eight);
	bool bSameUnits = SixteenUnits.Num() == EightUnits.Num();
	bool bMetadataDiffers = false;
	bool bJointsAndMetadataAlone = true;
	for (int32 Index = 0; bSameUnits && Index < SixteenUnits.Num(); ++Index)
	{
		const n2io::Index& A = SixteenUnits[Index].Entry;
		const n2io::Index& B = EightUnits[Index].Entry;
		bSameUnits = A.type == B.type && A.id == B.id && A.assetId == B.assetId && A.fragmentId == B.fragmentId;
		const bool bSameBytes = bSameUnits && A.size == B.size
			&& FMemory::Memcmp(Sixteen.GetData() + SixteenUnits[Index].Offset, Eight.GetData() + EightUnits[Index].Offset, static_cast<SIZE_T>(A.size)) == 0;
		if (!bSameBytes)
		{
			bMetadataDiffers |= Compiled.IsMetadata(A);
			bJointsAndMetadataAlone &= Compiled.IsMetadata(A) || A.type == CompiledJoints;
		}
	}
	TestTrue(TEXT("the two cooks hold the same units"), bSameUnits);
	return TestTrue(TEXT("they differ in the compiled-metadata unit and in compiled joints units alone"), bSameUnits && bMetadataDiffers && bJointsAndMetadataAlone);
}

// A whole image dumped under the residency's configuration: its first use under Compiled stands, Resident, every unit
// restored, and reports no unit from source. The same rig dumped under a GUI mapping the residency does not name, whose
// compiled form the Metadata check refuses: the first use stands, every unit compiled from source, reported in one Warning
// naming the check's finding. No Error on either.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsAFirstUseReportsTheMetadataChecksFindingOnceAndOverASoundFormNothing,
	"RigLogic5.RL5.CompiledUnits.AFirstUseOverAFormTheMetadataCheckRefusesReportsItsFindingInOneWarningAndOverASoundFormNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsAFirstUseReportsTheMetadataChecksFindingOnceAndOverASoundFormNothing::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	struct FFirstUse
	{
		bool bResident = false;
		rl5::Stats Units{};
		rl5::Result Finding;
	};
	const double Now = 100.0;
	n2io::PersistentId GUIMapping;
	const FAuthoredRig Authored = AuthorRig(*this, 2u, [&GUIMapping](dna3::Fragment& Fragment) { GUIMapping = AuthorGUIMapping(Fragment); });
	if (!Authored.Image.IsValid())
	{
		return false;
	}
	const FRL5Configuration Asked = FRL5Configuration(n2io::PersistentId(), nullptr);
	FRL5Configuration Other = Asked;
	Other.GUIMapping = GUIMapping;
	pma::MemoryResource* const Scratch = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
	const auto FirstUseOf = [this, &Authored, &Asked, Scratch, Now](const FRL5Configuration& Dumped, const TCHAR* Name)
	{
		FFirstUse Made;
		const FDNA3CookedImage Cooked = FRL5RigLogic::DumpCompiledUnits(Authored.Image->GetBytes(), Dumped.Resolved(), Scratch);
		const TSharedPtr<FDNA3Image> Image = Cooked.Bytes.IsEmpty() ? nullptr : FDNA3ImageTestSeam::Load(TArray<uint8>(Cooked.Bytes)).Image;
		if (!TestTrue(*FString::Printf(TEXT("%s: the dump loads, an image holding every rig unit"), Name), Image.IsValid() && Image->HoldsEveryRigUnit()))
		{
			return Made;
		}
		Made.Finding = UE::RL5Module::Private::ValidateCompiledUnits(Image->TryLock(), Asked, rl5::CompiledUnitCheck::Metadata);
		const TSharedRef<FRL5Residency> Residency = FRL5Residency::Create(Image.ToSharedRef(), Asked, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never, rl5::UnitRepresentation::Compiled, Name);
		Residency->KeepAlive(FRL5MeshLOD{0});
		const bool bEnded = WaitUntil([&Residency]() { return Residency->IsTaskComplete(); }) && FRL5SharedRigsTestSeam::EndFrame(*Residency, Now);
		const TSharedPtr<FRL5SharedRig> Rig = Residency->GetRig().Rig;
		Made.bResident = bEnded && Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Resident && static_cast<bool>(Residency->GetRig().Result);
		if (Rig.IsValid())
		{
			Made.Units = Rig->GetRigLogic().GetStats();
		}
		return Made;
	};
	const FLoggedLines FromSource(TEXT(" units compile from source: "));
	const FFirstUse Sound = FirstUseOf(Asked, TEXT("sound"));
	TestTrue(*FString::Printf(TEXT("a sound form: the Metadata check accepts it, the rig stands Resident, every unit restored (%u of %u), no unit reported from source (%d lines)"),
		Sound.Units.numRestoredUnits, Sound.Units.numUnits, FromSource.Lines.Num()),
		Sound.Finding.status == rl5::Status::Ok && Sound.Finding.data > 0u && Sound.bResident && Sound.Units.numUnits > 0u
		&& Sound.Units.numRestoredUnits == Sound.Units.numUnits && FromSource.Lines.IsEmpty());
	AddExpectedMessagePlain(TEXT(" units compile from source: "), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
	const FFirstUse Refused = FirstUseOf(Other, TEXT("refused"));
	const FString Line = FString::Printf(TEXT("refused: %u of its %u units compile from source: %s"), Refused.Units.numUnits, Refused.Units.numUnits,
		*UE::RL5Module::Private::DescribeResult(Refused.Finding));
	TestTrue(*FString::Printf(TEXT("a form of another GUI mapping: the Metadata check refuses it (%s), the rig stands Resident, no unit restored (%u of %u), one Warning naming the finding (%d lines)"),
		*UE::RL5Module::Private::DescribeResult(Refused.Finding), Refused.Units.numRestoredUnits, Refused.Units.numUnits, FromSource.Lines.Num()),
		Refused.Finding.status == rl5::Status::CompiledUnitRefused && Refused.Finding.data == static_cast<std::size_t>(rl5::CompilationStatus::Configuration)
		&& Refused.bResident && Refused.Units.numUnits > 0u && Refused.Units.numRestoredUnits == 0u && FromSource.Lines.Num() == 1 && FromSource.Lines[0].Contains(Line)
		&& FromSource.Verbosities[0] == ELogVerbosity::Warning);
	return true;
}

// a.RigLogic5.RepresentationPolicy, read where a residency is made and where a cook dumps: 0, the default, asks Compiled
// and the cook dumps; 1 asks Source and the cook dumps nothing, refusing nothing; one made before keeps its own.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledUnitsTheRepresentationPolicy,
	"RigLogic5.RL5.CompiledUnits.TheRepresentationPolicyIsReadWhereAResidencyIsMadeAndWhereACookDumps",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledUnitsTheRepresentationPolicy::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	static constexpr int32 NumAssets = 2;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Authored.Image.IsValid())
	{
		return false;
	}
	TStrongObjectPtr<UDNA3Asset> Assets[NumAssets];
	for (int32 Index = 0; Index < NumAssets; ++Index)
	{
		Assets[Index].Reset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
		if (!TestTrue(*FString::Printf(TEXT("asset %d takes the authored image"), Index), Assets[Index]->Import(Authored.Image.ToSharedRef())))
		{
			return false;
		}
	}
	const FRL5ImageExtension Extension;
	const TSharedPtr<FRL5Residency> Before = Rigs->GetResidency(*Assets[0]);
	TestTrue(TEXT("unset, a residency asks Compiled and the cook dumps"), Before.IsValid()
		&& FRL5SharedRigsTestSeam::GetRepresentation(*Before) == rl5::UnitRepresentation::Compiled
		&& Extension.CookImage(*Authored.Image, n2io::PersistentId(), nullptr).Bytes.Num() > 0);
	{
		const FSetByCode SourceByCode(TEXT("a.RigLogic5.RepresentationPolicy"), TEXT("Source"));
		const TSharedPtr<FRL5Residency> Made = Rigs->GetResidency(*Assets[1]);
		TestTrue(TEXT("a residency made under 1 asks Source; one made before keeps Compiled"),
			Made.IsValid() && FRL5SharedRigsTestSeam::GetRepresentation(*Made) == rl5::UnitRepresentation::Source
				&& FRL5SharedRigsTestSeam::GetRepresentation(*Before) == rl5::UnitRepresentation::Compiled);
		const FDNA3CookedImage UnderSource = Extension.CookImage(*Authored.Image, n2io::PersistentId(), nullptr);
		TestTrue(TEXT("under 1 the cook dumps nothing and refuses nothing"), UnderSource.Bytes.IsEmpty() && UnderSource.Message.IsEmpty());
	}
	return true;
}

// GetRig reads: a rig read and not taken stays nobody's, so its askers' deaths alone still evict it; TakeRig hands the
// same rig and takes it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyARigReadAndNotTakenIsStillNobodys,
	"RigLogic5.RL5.Residency.ARigReadAndNotTakenIsStillNobodys",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyARigReadAndNotTakenIsStillNobodys::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	FHeldResidency Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *Fixture.Residency;
	Residency.KeepAlive(FRL5MeshLOD{0});
	Fixture.EndFrames(Now);
	Fixture.Held->Release([](int32) { return EStatus::Done; });
	Fixture.EndFrames(Now);
	const FRL5RigResult Read = Residency.GetRig();
	if (!TestTrue(TEXT("the rig is made, Resident, Ok"), Read.Rig.IsValid() && Read.Fetch == ERL5ImageFetch::Resident && static_cast<bool>(Read.Result)))
	{
		return false;
	}
	TestFalse(TEXT("a rig read and not taken is nobody's"), FRL5SharedRigsTestSeam::IsRigTaken(Residency));
	const FRL5RigResult Taken = Residency.TakeRig();
	TestTrue(TEXT("TakeRig hands the same rig, and takes it"), Taken.Rig == Read.Rig && Taken.Fetch == Read.Fetch && FRL5SharedRigsTestSeam::IsRigTaken(Residency));
	return true;
}

// A collection that prunes no holder of the rig changes nothing a Bind finds: the purge behind it leaves the bind
// generation, so no node takes Bind's slow path for it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyACollectionThatPrunesNothingAsksNoRebind,
	"RigLogic5.RL5.Residency.ACollectionThatPrunesNothingAsksNoRebind",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyACollectionThatPrunesNothingAsksNoRebind::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const TCHAR* const Unprefixed[] = {TEXT("")};
	FCoarseRig On;
	FAnimNodeFixture Meshes;
	if (!On.Build(*this))
	{
		return false;
	}
	Meshes.BuildSkeletalMesh(Unprefixed);
	FRL5Residency& Residency = *On.Fixture.Residency;
	On.Shared->GetMapping(*Meshes.Mesh, ERL5NameCheck::Skip);
	const uint32 RebindsAskedAhead = FRL5SharedRigsTestSeam::GetNumRebindsAsked(Residency);
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	Residency.Purge();
	TestTrue(TEXT("the mesh lives and its holder stands: the purge asks no rebind"),
		Meshes.Mesh.IsValid() && FRL5SharedRigsTestSeam::GetNumLiveHolders(*On.Shared) == 1 && FRL5SharedRigsTestSeam::GetNumRebindsAsked(Residency) == RebindsAskedAhead);
	return true;
}

// A collection that prunes a holder of the rig - its mesh collected - asks a rebind at the purge behind it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyACollectionThatPrunesAHolderAsksARebind,
	"RigLogic5.RL5.Residency.ACollectionThatPrunesAHolderAsksARebind",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyACollectionThatPrunesAHolderAsksARebind::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const TCHAR* const Unprefixed[] = {TEXT("")};
	FCoarseRig On;
	FAnimNodeFixture Meshes;
	if (!On.Build(*this))
	{
		return false;
	}
	Meshes.BuildSkeletalMesh(Unprefixed);
	FRL5Residency& Residency = *On.Fixture.Residency;
	On.Shared->GetMapping(*Meshes.Mesh, ERL5NameCheck::Skip);
	const TWeakObjectPtr<USkeletalMesh> Mesh = Meshes.Mesh.Get();
	Meshes.Mesh.Reset();
	const uint32 RebindsAskedAhead = FRL5SharedRigsTestSeam::GetNumRebindsAsked(Residency);
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	Residency.Purge();
	TestTrue(TEXT("the mesh is collected: the purge prunes its holder and asks a rebind"),
		!Mesh.IsValid() && FRL5SharedRigsTestSeam::GetNumRebindsAsked(Residency) != RebindsAskedAhead);
	return true;
}

// The frame end's walk over the residencies, over a copy it keeps from frame to frame, holds none of them behind it: a
// residency's references behind the frame end are those ahead of it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAFrameEndsWalkHoldsNoResidencyBehindIt,
	"RigLogic5.RL5.Residency.AFrameEndsWalkHoldsNoResidencyBehindIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAFrameEndsWalkHoldsNoResidencyBehindIt::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	const TStrongObjectPtr<UDNA3Asset> Asset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Authored.Image.IsValid() || !TestTrue(TEXT("an asset takes the authored image"), Asset->Import(Authored.Image.ToSharedRef())))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	const int32 NumReferencesAhead = Residency.GetSharedReferenceCount();
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, FPlatformTime::Seconds());
	TestEqual(TEXT("behind the frame end the residency's references are those ahead of it"), Residency.GetSharedReferenceCount(), NumReferencesAhead);
	return true;
}

// The asset's stats are the residency's state, unset where the asset has none, and a.RigLogic5.ListResidencies prints
// the same finest LOD in use.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheStatsAreWhatTheCommandPrints,
	"RigLogic5.RL5.Residency.TheStatsAreWhatTheCommandPrints",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheStatsAreWhatTheCommandPrints::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	const TStrongObjectPtr<UDNA3Asset> Asset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Authored.Image.IsValid() || !TestTrue(TEXT("an asset takes the authored image"), Asset->Import(Authored.Image.ToSharedRef())))
	{
		return false;
	}
	TestFalse(TEXT("an asset with no residency has no stats"), UE::RL5Module::GetResidencyStats(*Asset).IsSet());
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	Residency->KeepAlive(FRL5MeshLOD{0});
	Residency->Finish(FPlatformTime::Seconds(), FPlatformTime::Seconds(), nullptr);
	const TOptional<FRL5ResidencyStats> Stats = UE::RL5Module::GetResidencyStats(*Asset);
	const TSharedPtr<FRL5SharedRig> Rig = Residency->GetRig().Rig;
	if (!TestTrue(TEXT("the stats of the asset with a rig"), Stats.IsSet() && Rig.IsValid()))
	{
		return false;
	}
	TestTrue(TEXT("the stats are the residency's state: the LOD reported in use, the rig's LODs, nothing in flight"),
		Stats->MinMeshLODInUse == 0 && Stats->FirstResidentRigLOD == static_cast<int32>(Rig->GetFirstLOD().Value) && Stats->NumRigLODs == static_cast<int32>(Rig->GetRigLogic().GetLibraryRig().lods().length())
		&& !Stats->bTaskInFlight && !Stats->bFetchInFlight);
	FPrintedLines Printed;
	IConsoleManager::Get().ProcessUserConsoleInput(TEXT("a.RigLogic5.ListResidencies"), Printed, nullptr);
	const FString Listing = FString::Join(Printed.Lines, TEXT("\n"));
	TestTrue(TEXT("the command prints the asset's line with the stats' finest LOD in use"),
		Listing.Contains(FString::Printf(TEXT("%s: "), *Asset->GetPathName())) && Listing.Contains(FString::Printf(TEXT("finest LOD in use %d"), Stats->MinMeshLODInUse)));
	return true;
}


// An ended pass of an arrival changes a standing rig, so no report takes it: behind each pass's end the node's report
// leaves the task in flight, the rig's first LOD and the number of publishes as they stand; the frames' ends take the
// passes, and the publish moves both.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyNoReportTakesAnEndedArrivalPass,
	"RigLogic5.RL5.Residency.NoReportTakesAnEndedArrivalPassTheFrameEndsTakeItsPublish",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyNoReportTakesAnEndedArrivalPass::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	const uint32 NumPublishesAhead = FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes;
	On.KeepAlive(FRL5MeshLOD{0});
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	bool bNoReportTook = true;
	int32 NumReportsBehindAnEnd = 0;
	for (int32 Frame = 1; Frame < 32 && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes == NumPublishesAhead; ++Frame)
	{
		On.WaitForTheTask();
		const bool bEnded = Residency.HasTaskInFlight() && Residency.IsTaskComplete();
		On.KeepAlive();
		if (bEnded)
		{
			++NumReportsBehindAnEnd;
			bNoReportTook &= Residency.HasTaskInFlight() && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes == NumPublishesAhead
				&& Residency.GetRig().Rig.IsValid() && Residency.GetRig().Rig->GetFirstLOD().Value == 1u;
		}
		On.EndFrameAt(Frame);
	}
	TestTrue(TEXT("behind every pass's end the report takes nothing: the task in flight, the rig's first LOD 1, no publish"), bNoReportTook && NumReportsBehindAnEnd > 0);
	TestTrue(TEXT("the frames' ends take the passes: one publish, the rig's first LOD 0"),
		FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes == NumPublishesAhead + 1u && Residency.GetRig().Rig.IsValid() && Residency.GetRig().Rig->GetFirstLOD().Value == 0u);
	return true;
}

// Twin histories of a first use whose fetch fails, and of one whose fetch is cancelled: taken by the report behind the
// task's end and taken by the frame's end leave the same numbers in the step record, the same warning line, the same
// resident units, Failed with no rig, and the same retry: nothing fetched within the retry delay, the one fetch again
// behind it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAMissTakenByAReportIsTheFrameEndsTwin,
	"RigLogic5.RL5.Residency.AFailedOrCancelledFirstUseTakenByAReportLeavesWhatTheFrameEndsTakeLeaves",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAMissTakenByAReportIsTheFrameEndsTwin::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const auto SameNumbers = [](const FRL5Residency::FStepRecord& A, const FRL5Residency::FStepRecord& B)
	{
		return A.NumIssuesOffTheGameThread == B.NumIssuesOffTheGameThread && A.NumBytesUnloaded == B.NumBytesUnloaded && A.NumUnitsFetched == B.NumUnitsFetched
			&& A.NumBytesFetched == B.NumBytesFetched && A.NumFetches == B.NumFetches && A.NumFirstUses == B.NumFirstUses && A.NumPublishes == B.NumPublishes
			&& A.NumUnloads == B.NumUnloads && A.NumListings == B.NumListings && A.NumReservations == B.NumReservations && A.NumReservationsEnded == B.NumReservationsEnded
			&& A.NumSourceFallbacks == B.NumSourceFallbacks && A.NumComponentsJoined == B.NumComponentsJoined && A.NumRestoredUnits == B.NumRestoredUnits
			&& A.NumRefusedUnits == B.NumRefusedUnits && A.NumAdaptedUnits == B.NumAdaptedUnits && (A.FirstUseTakenSeconds > 0.0) == (B.FirstUseTakenSeconds > 0.0);
	};
	for (const EStatus Status : {EStatus::Failed, EStatus::Cancelled})
	{
		const TCHAR* Why = Status == EStatus::Failed ? TEXT("failed") : TEXT("was cancelled");
		AddExpectedErrorPlain(FString::Printf(TEXT("held: the DNA3 asset's image did not arrive: the fetch of its units %s"), Why), EAutomationExpectedErrorFlags::Contains, 2);
		FHeldResidency AtAReport;
		FHeldResidency AtAFrameEnd;
		if (!AtAReport.Build(*this) || !AtAFrameEnd.Build(*this))
		{
			return false;
		}
		const double Now = FPlatformTime::Seconds();
		for (FHeldResidency* Each : {&AtAReport, &AtAFrameEnd})
		{
			Each->Residency->KeepAlive(FRL5MeshLOD{0});
			FRL5SharedRigsTestSeam::EndFrame(*Each->Residency, Now);
		}
		const bool bLaunched = AtAReport.Residency->HasTaskInFlight() && AtAFrameEnd.Residency->HasTaskInFlight() && AtAReport.Held->NumHeld() > 0 && AtAFrameEnd.Held->NumHeld() > 0;
		// The frame end's twin: reported ahead of the task's end, taken by the frame's end.
		AtAFrameEnd.Residency->KeepAlive(FRL5MeshLOD{0});
		AtAFrameEnd.Held->Release([Status](int32) { return Status; });
		const bool bFrameEndTook = AtAFrameEnd.TaskEnds() && FRL5SharedRigsTestSeam::EndFrame(*AtAFrameEnd.Residency, Now) && !AtAFrameEnd.Residency->HasTaskInFlight();
		// The report's twin: reported behind the task's end, which takes it.
		AtAReport.Held->Release([Status](int32) { return Status; });
		const bool bEnded = AtAReport.TaskEnds();
		AtAReport.Residency->KeepAlive(FRL5MeshLOD{0});
		const bool bReportTook = bEnded && !AtAReport.Residency->HasTaskInFlight();
		FRL5SharedRigsTestSeam::EndFrame(*AtAReport.Residency, Now);
		TestTrue(*FString::Printf(TEXT("a fetch that %s: the report behind the task's end takes the miss, the frame's end takes its twin's"), Why), bLaunched && bReportTook && bFrameEndTook);
		TestTrue(*FString::Printf(TEXT("a fetch that %s: both Failed with no rig, the same numbers in the step record, the same resident units"), Why),
			AtAReport.GetRig().Fetch == ERL5ImageFetch::Failed && AtAFrameEnd.GetRig().Fetch == ERL5ImageFetch::Failed && !AtAReport.GetRig().Rig.IsValid() && !AtAFrameEnd.GetRig().Rig.IsValid()
			&& SameNumbers(FRL5SharedRigsTestSeam::GetStepRecord(*AtAReport.Residency), FRL5SharedRigsTestSeam::GetStepRecord(*AtAFrameEnd.Residency)) && AtAReport.NumReady() == AtAFrameEnd.NumReady());
		bool bRetries = true;
		for (FHeldResidency* Each : {&AtAReport, &AtAFrameEnd})
		{
			Each->Residency->KeepAlive(FRL5MeshLOD{0});
			FRL5SharedRigsTestSeam::EndFrame(*Each->Residency, Now + 0.5 * Each->RetryDelay);
			bRetries &= Each->Held->NumFlushes == 1;
			Each->Residency->KeepAlive(FRL5MeshLOD{0});
			FRL5SharedRigsTestSeam::EndFrame(*Each->Residency, Now + Each->RetryDelay + 1.0);
			bRetries &= Each->Held->NumFlushes == 2 && Each->Residency->HasTaskInFlight();
			Each->Held->Release([](int32) { return EStatus::Done; });
			Each->EndFrames(Now + Each->RetryDelay + 1.0);
		}
		TestTrue(*FString::Printf(TEXT("a fetch that %s: in both twins nothing is fetched within the retry delay, and the one fetch again behind it"), Why), bRetries);
	}
	return true;
}

// On demand, two LODs reported in one frame issue nothing at the reports: the frame's end issues ONE fetch and launches the
// first use behind it, and the rig it makes is the finer LOD's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTwoLODsReportedInAFrameFetchOnceAtItsEnd,
	"RigLogic5.RL5.Residency.TwoLODsReportedInOneFrameAreOneFetchAtTheFramesEndTheFinerLODsWindow",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTwoLODsReportedInAFrameFetchOnceAtItsEnd::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const double Now = 100.0;
	FHeldResidency Fixture;
	if (!Fixture.Build(*this, AuthorRig(*this, 3u).Image))
	{
		return false;
	}
	FRL5Residency& Residency = *Fixture.Residency;
	Residency.KeepAlive(FRL5MeshLOD{2});
	Residency.KeepAlive(FRL5MeshLOD{1});
	const bool bNothingAtTheReports = Fixture.Held->NumFlushes == 0 && !Residency.HasTaskInFlight();
	FRL5SharedRigsTestSeam::EndFrame(Residency, Now);
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	TestTrue(TEXT("the reports issue nothing; the frame's end issues one fetch and launches the first use behind it"),
		bNothingAtTheReports && Residency.HasTaskInFlight() && Fixture.Held->NumFlushes == 1 && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumFetches == 1u);
	Fixture.Held->Release([](int32) { return EStatus::Done; });
	const bool bEnded = Fixture.TaskEnds();
	FRL5SharedRigsTestSeam::EndFrame(Residency, Now);
	const TSharedPtr<FRL5SharedRig> Shared = Fixture.GetRig().Rig;
	TestTrue(TEXT("the first use makes the rig of the finer LOD's window, from that one fetch"),
		bEnded && Shared.IsValid() && Shared->GetFirstLOD().Value == 1u && Fixture.Held->NumFlushes == 1 && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumFetches == 1u);
	return true;
}

// The step record splits a first use's task: its commit, its unit layout gate, the library's create, the names and its
// mappings are parts of FirstUseSeconds, none below 0 and their sum no more than the whole, the units filter of its fetch
// a part of IssueSeconds; an arrival behind it writes none of the first use's members and adds to its own. A duration is
// no fact of the code, so no part is pinned above 0: a part of a small rig can take less than the clock's step.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheStepRecordSplitsAFirstUse,
	"RigLogic5.RL5.Residency.TheStepRecordSplitsAFirstUsesTaskAndAnArrivalLeavesItsParts",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheStepRecordSplitsAFirstUse::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	const FRL5Residency::FStepRecord FirstUse = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	TestTrue(TEXT("one first use taken; its commit, unit layout gate, create, names, mappings and units filter are none below 0"),
		FirstUse.NumFirstUses == 1u && FirstUse.CommitSeconds >= 0.0 && FirstUse.UnitLayoutSeconds >= 0.0 && FirstUse.CreateSeconds >= 0.0 && FirstUse.NamesSeconds >= 0.0
		&& FirstUse.MappingsSeconds >= 0.0 && FirstUse.FilterSeconds >= 0.0);
	TestTrue(TEXT("its parts sum to no more than FirstUseSeconds, and the filter to no more than IssueSeconds"),
		FirstUse.CommitSeconds + FirstUse.UnitLayoutSeconds + FirstUse.CreateSeconds + FirstUse.NamesSeconds + FirstUse.MappingsSeconds <= FirstUse.FirstUseSeconds
		&& FirstUse.FilterSeconds <= FirstUse.IssueSeconds);
	On.KeepAlive(FRL5MeshLOD{0});
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	On.EndFrames(On.Now);
	const FRL5Residency::FStepRecord Behind = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	TestTrue(TEXT("an arrival behind it publishes, and leaves the first use's whole and parts as they stand"),
		Behind.NumPublishes == FirstUse.NumPublishes + 1u && Behind.FirstUseSeconds == FirstUse.FirstUseSeconds && Behind.CommitSeconds == FirstUse.CommitSeconds
		&& Behind.UnitLayoutSeconds == FirstUse.UnitLayoutSeconds && Behind.CreateSeconds == FirstUse.CreateSeconds && Behind.MappingsSeconds == FirstUse.MappingsSeconds);
	TestTrue(TEXT("and adds to its own members, taking from none: the gate, the compile, the names, the units filter"),
		Behind.GateSeconds >= FirstUse.GateSeconds && Behind.CompileSeconds >= FirstUse.CompileSeconds && Behind.NamesSeconds >= FirstUse.NamesSeconds
		&& Behind.FilterSeconds >= FirstUse.FilterSeconds && Behind.FilterSeconds <= Behind.IssueSeconds && Behind.NumFirstUses == 1u);
	return true;
}

// The record counts a whole read of the rig's names once a first use, behind the rig it made, and once an arrival,
// behind pass Compile; the arrival's pass Gate and a pass Map add none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheNamesAreReadOnceAFirstUseAndOnceACompile,
	"RigLogic5.RL5.Residency.TheNamesAreReadWholeOnceAFirstUseAndOnceAnArrivalsCompileAndAMapPassAddsNone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheNamesAreReadOnceAFirstUseAndOnceACompile::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	const FRL5Residency::FStepRecord FirstUse = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	TestTrue(TEXT("one first use, one whole read of the names"), FirstUse.NumFirstUses == 1u && FirstUse.NumNamesReads == 1u);
	On.KeepAlive(FRL5MeshLOD{0});
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	On.EndFrames(On.Now);
	const FRL5Residency::FStepRecord Behind = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	TestTrue(TEXT("an arrival through its gate and its compile publishes, and adds one read"), Behind.NumPublishes == FirstUse.NumPublishes + 1u && Behind.NumNamesReads == 2u);
	const bool bMapped = FRL5SharedRigsTestSeam::LaunchMapPass(Residency, 0u) && WaitUntil([&Residency]() { return Residency.IsTaskComplete(); })
		&& FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()) && !Residency.HasTaskInFlight();
	TestTrue(TEXT("a pass Map runs and adds no read"), bMapped && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumNamesReads == 2u);
	return true;
}

// A test's end answers Failed every read a held byte source still holds: a first use a test left in flight behind reads
// nobody answered ends, and the FinishAllCompilation of the next save returns, the residency Failed.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyATestsEndAnswersTheReadsItLeftHeld,
	"RigLogic5.RL5.Residency.ATestsEndAnswersTheReadsItLeftHeldSoTheNextFinishAllCompilationEnds",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyATestsEndAnswersTheReadsItLeftHeld::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs) || !Authored.Image.IsValid())
	{
		return false;
	}
	const TArray<uint8> Bytes(Authored.Image->GetBytes());
	FHeldByteSource* Held = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Asset(MakeHeldAsset(Authored.Image.ToSharedRef(), Bytes, Held));
	if (!TestTrue(TEXT("an asset hands out the image streamed from the held source"), Asset.IsValid()))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Asset);
	if (!TestTrue(TEXT("the asset's residency"), Residency.IsValid()))
	{
		return false;
	}
	Residency->KeepAlive(FRL5MeshLOD{0});
	FRL5SharedRigsTestSeam::Advance(*Rigs, FPlatformTime::Seconds());
	if (!TestTrue(TEXT("the frame's end launches the first use behind reads the source holds"), Residency->HasFirstUseInFlight() && Held->NumHeld() > 0))
	{
		return false;
	}
	AddExpectedErrorPlain(Asset->GetPathName() + TEXT(": the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	FModuleManager::GetModuleChecked<FRigLogic5TestsModule>(TEXT("RigLogic5Tests")).AnswerTheHeldReads(this);
	TestEqual(TEXT("the test's end answers every read held"), Held->NumHeld(), 0);
	FAssetCompilingManager::Get().FinishAllCompilation();
	TestTrue(TEXT("the FinishAllCompilation behind it returns: no task in flight, the fetch Failed, no rig"),
		!Residency->HasTaskInFlight() && Residency->GetRig().Fetch == ERL5ImageFetch::Failed && !Residency->GetRig().Rig.IsValid());
	return true;
}
// Evaluated and not updated under WhenUnused, a node bound at mesh LOD 0 of a streamed rig of two LODs: the frame's end
// that retires LOD 0 publishes the mapping from LOD 1 and binds the node to it; the first evaluation behind takes it and
// evaluates at LOD 1, the first the rig holds resident - ONE evaluation in the record, the mapping swapped once, its
// instance rebound once and its pose cached once, LOD 1's written joints written, the source pose bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnEvaluationAtTheNextResidentLODIsOneEvaluation,
	"RigLogic5.RL5.Residency.AnEvaluationBehindTheFrameEndThatRetiresItsLODTakesTheMappingPublishedThereAndEvaluatesAtTheNextResidentLODInOneEvaluation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnEvaluationAtTheNextResidentLODIsOneEvaluation::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const FStreamInEditor AsAGame;
	FAnimNodeFixture Fixture;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestNotNull(TEXT("the console variable a.RigLogic5.StreamInEditor"), AsAGame.Variable) || !Fixture.BuildMesh(*this, false, 2u))
	{
		return false;
	}
	FStreamedAsset Stored;
	if (!Stored.Store(*this, TEXT("RetiredUnderAnEvaluation"), Fixture.Rig.Image->GetBytes()))
	{
		return false;
	}
	Stored.Asset->bOverrideResidency = true;
	Stored.Asset->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::OnDemand);
	Stored.Asset->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(EDNA3EvictionPolicy::WhenUnused);
	Fixture.AttachAsset(*this, Stored.Asset);
	Fixture.BuildComponent(URL5AnimInstance::StaticClass());
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Stored.Asset);
	const TSharedPtr<const FDNA3Image> Streamed = Stored.Asset->GetImage();
	if (!TestTrue(TEXT("the asset's residency, over a streamed image, retires WhenUnused"),
		Residency.IsValid() && Streamed.IsValid() && Streamed->IsStreamed() && FRL5SharedRigsTestSeam::GetEviction(*Residency) == EDNA3EvictionPolicy::WhenUnused))
	{
		return false;
	}
	const double Now = FApp::GetCurrentTime();
	Fixture.Tick();
	EndFrames(*Stored.Asset, Now);
	const bool bLanded = WaitUntil([&Streamed]() { return !Streamed->HasFetchInFlight(); });
	EndFrames(*Stored.Asset, Now);
	Fixture.Tick();
	EndFrames(*Stored.Asset, Now);
	const TSharedPtr<FRL5SharedRig> Shared = Residency->GetRig().Rig;
	const FAnimNode_RL5& Node = FNativeHost::NodeOf(*Fixture.Native());
	if (!TestTrue(TEXT("the node's updates make the rig whole from LOD 0 and its evaluation runs at rig LOD 0"),
		bLanded && Shared.IsValid() && Shared->GetFirstLOD().Value == 0u && Fixture.Native()->GetRigInstance() != nullptr && Node.GetRigLOD() == 0))
	{
		return false;
	}
	const TSharedPtr<const FRL5MeshMapping> Mapping = Shared->GetMapping(*Fixture.Mesh, ERL5NameCheck::Skip).Mapping;
	if (!TestTrue(TEXT("the mesh's mapping, with a LOD 1"), Mapping.IsValid() && Mapping->GetNumLODs() == 2u))
	{
		return false;
	}
	uint64 NumWrittenAtLOD1 = 0;
	for (const FRL5JointMapping& Joint : Mapping->GetLOD(FRL5RigLOD{1u}).Joints)
	{
		NumWrittenAtLOD1 += Joint.Written != 0 ? 1u : 0u;
	}
	TArray<FTransform> SourcePose = Fixture.Mesh->GetRefSkeleton().GetRefBonePose();
	for (FTransform& Each : SourcePose)
	{
		Each.NormalizeRotation();
	}
	// The frames' ends with no update, LOD 0 reported no more, until one retires it: no evaluation runs between them.
	const double Step = 0.25;
	const int32 NumFrames = static_cast<int32>(2.0 * EvictionDelayInSeconds() / Step) + 1;
	bool bRetired = false;
	for (int32 Frame = 1; !bRetired && Frame <= NumFrames; ++Frame)
	{
		const double At = Now + Frame * Step;
		Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
		FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, At);
		for (int32 Hop = 0; Hop < 8 && Residency->HasTaskInFlight(); ++Hop)
		{
			const FRL5Residency& Waited = *Residency;
			WaitUntil([&Waited]() { return Waited.IsTaskComplete(); });
			Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, At);
		}
		bRetired = Shared->GetFirstLOD().Value == 1u && !Shared->GetRigLogic().GetLibraryRig().resident(0u) && Shared->GetRigLogic().GetLibraryRig().resident(1u);
	}
	if (!TestTrue(TEXT("a frame's end past the eviction delay retires LOD 0: the same rig, LOD 1 resident"), bRetired && Residency->GetRig().Rig == Shared))
	{
		return false;
	}
	const auto Ahead = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
	Fixture.Evaluate();
	const auto Behind = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
	// The retire's schedule swapped LOD 0's plan out and advanced the generation, and its publish, bound by that frame end,
	// mapped the mesh from LOD 1: the evaluation takes that mapping, rebinds and caches the pose at LOD 1 alone.
	TestEqual(TEXT("the evaluation went to rig LOD 1"), Node.GetRigLOD(), 1);
	TestEqual(TEXT("it took the mapping the retire's frame end bound, once"), Behind.NumSwaps, Ahead.NumSwaps + 1u);
	TestEqual(TEXT("it rebound the instance once, behind the retire's advance of the generation"), Behind.NumRebinds, Ahead.NumRebinds + 1u);
	TestEqual(TEXT("it cached the pose once, at the next resident LOD"), Behind.NumCachePoses, Ahead.NumCachePoses + 1u);
	TestEqual(TEXT("the retry is one evaluation"), Behind.NumEvaluations, Ahead.NumEvaluations + 1u);
	TestEqual(TEXT("it wrote LOD 1's written joints once"), Behind.NumWrittenJoints - Ahead.NumWrittenJoints, NumWrittenAtLOD1);
	TestTrue(TEXT("its fill and call add into the one evaluation's stages"), Behind.ReadInputsSeconds >= Ahead.ReadInputsSeconds && Behind.EvaluateRigSeconds >= Ahead.EvaluateRigSeconds);
	bool bSourcePose = Fixture.BoneSpace.Num() == SourcePose.Num();
	for (int32 Bone = 0; bSourcePose && Bone < SourcePose.Num(); ++Bone)
	{
		const FTransform& Actual = Fixture.BoneSpace[Bone];
		bSourcePose = Actual.GetTranslation() == SourcePose[Bone].GetTranslation() && Actual.GetRotation() == SourcePose[Bone].GetRotation() && Actual.GetScale3D() == SourcePose[Bone].GetScale3D();
	}
	TestTrue(TEXT("LOD 1 writes nothing of this rig: the source pose, bit for bit"), bSourcePose);
	return true;
}

// The evaluation's retry at the next resident LOD, reached by a node past its threshold within the eviction delay, which
// keeps the mapping it holds: under WhenUnused, a streamed rig of two LODs whole from LOD 0, the node at mesh LOD 1 under
// LODThreshold 1 and LOD 0 reported no more, the node past the threshold at LODThreshold 0. The frame ends past LOD 0's delay
// and within the node's retire LOD 0 and publish the mapping from LOD 1, whose bind the node's bound node waits out past its
// threshold. Back within it at mesh LOD 0 ahead of any frame end, the node's evaluation caches the pose at rig LOD 0 of
// the mapping it holds, finds it retired and evaluates at LOD 1 - one evaluation, the pose cached twice, no mapping
// swapped, the instance rebound once, LOD 1's written joints written.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyANodeBackWithinItsThresholdRetriesAtTheNextResidentLOD,
	"RigLogic5.RL5.Residency.ANodeBackWithinItsThresholdAheadOfTheBindOfARetiresPublishEvaluatesAtTheNextResidentLODInOneEvaluation",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyANodeBackWithinItsThresholdRetriesAtTheNextResidentLOD::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const FStreamInEditor AsAGame;
	const FSetByCode Delay(TEXT("a.RigLogic5.ResidencyEvictionDelay"), 2);
	FAnimNodeFixture Fixture;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestNotNull(TEXT("the console variable a.RigLogic5.StreamInEditor"), AsAGame.Variable) || !Fixture.BuildMesh(*this, false, 2u))
	{
		return false;
	}
	FStreamedAsset Stored;
	if (!Stored.Store(*this, TEXT("RetiredPastTheThreshold"), Fixture.Rig.Image->GetBytes()))
	{
		return false;
	}
	Stored.Asset->bOverrideResidency = true;
	Stored.Asset->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::OnDemand);
	Stored.Asset->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(EDNA3EvictionPolicy::WhenUnused);
	Fixture.AttachAsset(*this, Stored.Asset);
	Fixture.BuildComponent(URL5AnimInstance::StaticClass());
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Stored.Asset);
	const TSharedPtr<const FDNA3Image> Streamed = Stored.Asset->GetImage();
	if (!TestTrue(TEXT("the asset's residency, over a streamed image, retires WhenUnused"),
		Residency.IsValid() && Streamed.IsValid() && Streamed->IsStreamed() && FRL5SharedRigsTestSeam::GetEviction(*Residency) == EDNA3EvictionPolicy::WhenUnused))
	{
		return false;
	}
	FAnimNode_RL5& Node = FNativeHost::NodeOf(*Fixture.Native());
	Node.LODThreshold = 1;
	const double Now = FApp::GetCurrentTime();
	Fixture.Tick();
	EndFrames(*Stored.Asset, Now);
	const bool bLanded = WaitUntil([&Streamed]() { return !Streamed->HasFetchInFlight(); });
	EndFrames(*Stored.Asset, Now);
	Fixture.Tick();
	EndFrames(*Stored.Asset, Now);
	const TSharedPtr<FRL5SharedRig> Shared = Residency->GetRig().Rig;
	if (!TestTrue(TEXT("premise: the rig whole from LOD 0, the node evaluating rig LOD 0"),
		bLanded && Shared.IsValid() && Shared->GetFirstLOD().Value == 0u && Fixture.Native()->GetRigInstance() != nullptr && Node.GetRigLOD() == 0))
	{
		return false;
	}
	const TSharedPtr<const FRL5MeshMapping> Mapping = Shared->GetMapping(*Fixture.Mesh, ERL5NameCheck::Skip).Mapping;
	if (!TestTrue(TEXT("the mesh's mapping, with a LOD 1"), Mapping.IsValid() && Mapping->GetNumLODs() == 2u))
	{
		return false;
	}
	uint64 NumWrittenAtLOD1 = 0;
	for (const FRL5JointMapping& Joint : Mapping->GetLOD(FRL5RigLOD{1u}).Joints)
	{
		NumWrittenAtLOD1 += Joint.Written != 0 ? 1u : 0u;
	}
	// Mesh LOD 1, reported by the frame end behind: LOD 0 stays in use to the delay behind the update at Now.
	Fixture.SetMeshLOD(1);
	Fixture.Tick();
	EndFrames(*Stored.Asset, Now);
	// Updated within the threshold again later, then past it: LOD 1 stays in use to the delay behind this update.
	const double Updated = Now + 1.2;
	const double Retired = Now + 2.4;
	{
		const UE::RL5Module::Tests::FSetCurrentTime At(Updated);
		Fixture.Tick();
		Node.LODThreshold = 0;
		Fixture.Tick();
	}
	bool bRetired = false;
	{
		const UE::RL5Module::Tests::FSetCurrentTime At(Retired);
		for (int32 Hop = 0; !bRetired && Hop < 8; ++Hop)
		{
			FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, Retired);
			const FRL5Residency& Waited = *Residency;
			WaitUntil([&Waited]() { return !Waited.HasTaskInFlight() || Waited.IsTaskComplete(); });
			bRetired = Shared->GetFirstLOD().Value == 1u && !Shared->GetRigLogic().GetLibraryRig().resident(0u) && Shared->GetRigLogic().GetLibraryRig().resident(1u);
		}
		if (!TestTrue(TEXT("the frame ends past LOD 0's delay and within the node's retire LOD 0 and publish: the same rig, LOD 1 resident, the node bound"),
			bRetired && Residency->GetRig().Rig == Shared && Node.IsBound()))
		{
			return false;
		}
		const auto Ahead = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
		Node.LODThreshold = 1;
		Fixture.SetMeshLOD(0);
		Fixture.Tick();
		const auto Behind = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
		TestEqual(TEXT("back within the threshold at mesh LOD 0, the evaluation went to rig LOD 1"), Node.GetRigLOD(), 1);
		TestEqual(TEXT("it swapped no mapping: the bind behind the publish waited past the threshold"), Behind.NumSwaps, Ahead.NumSwaps);
		TestEqual(TEXT("it rebound the instance once, behind the retire's advance of the generation"), Behind.NumRebinds, Ahead.NumRebinds + 1u);
		TestEqual(TEXT("it cached the pose twice: at LOD 0, found retired, and at LOD 1"), Behind.NumCachePoses, Ahead.NumCachePoses + 2u);
		TestEqual(TEXT("the retry is one evaluation"), Behind.NumEvaluations, Ahead.NumEvaluations + 1u);
		TestEqual(TEXT("it wrote LOD 1's written joints once"), Behind.NumWrittenJoints - Ahead.NumWrittenJoints, NumWrittenAtLOD1);
	}
	return true;
}

namespace UE::RL5Module::ResidencyTests
{
	// The rig of NumLODs at chunk NumLODs - 1 and one joint under its root at chunk NumLODs + 1, which states LOD 1 alone
	// (dna3algo::setLODRanges); the joint's id in *Joint.
	inline FAuthoredRig AuthorAJointAtTheChunkOfLOD1Alone(FAutomationTestBase& Test, uint32 NumLODs, n2io::PersistentId* Joint)
	{
		FAuthoredRig Authored;
		auto Fragment = AuthorRigFragment(Authored, 1u, 0u, NumLODs, NumLODs - 1u, TEXT(""));
		*Joint = AuthorJointUnderTheRoot(*Fragment, Authored, NumLODs + 1u, TEXT("lod1_alone_joint"));
		Authored.Image = ToImage(Test, MoveTemp(Fragment));
		return Authored;
	}

	// Whether at LOD every object of Authored and Joint evaluate, bit for bit, as in Whole.
	inline bool EvaluatesAsTheWholeRig(const FRL5RigLogic& Rig, const FRL5RigLogic& Whole, const FAuthoredRig& Authored, n2io::PersistentId Joint, uint32 LOD)
	{
		FAuthoredRig Alone = Authored;
		Alone.JointIds[0] = Joint;
		return AreTheSameOutputsByIdAt(Rig, Whole, TConstArrayView<FAuthoredRig>(&Authored, 1), LOD) && AreTheSameOutputsByIdAt(Rig, Whole, TConstArrayView<FAuthoredRig>(&Alone, 1), LOD);
	}
}

// An arrival compiles every chunk whose set holds a LOD it adds, the one that states that LOD alone among them: over a rig
// of three LODs at chunk 2 and one joint at chunk 4, which states LOD 1 alone, the arrival of LOD 1 into the rig made at
// LOD 2 gives LOD 1 its plan by the library's own answer, and the joint evaluates there, bit for bit, as in a rig created
// from every unit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnArrivalCompilesTheChunkThatStatesItsLODAlone,
	"RigLogic5.RL5.Residency.AnArrivalCompilesTheChunkThatStatesItsLODAlone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnArrivalCompilesTheChunkThatStatesItsLODAlone::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	constexpr uint32 NumLODs = 3u;
	n2io::PersistentId Joint;
	const FAuthoredRig Authored = AuthorAJointAtTheChunkOfLOD1Alone(*this, NumLODs, &Joint);
	FCoarseRig On;
	if (!Authored.Image.IsValid() || !On.Build(*this, Authored.Image, false, NumLODs))
	{
		return false;
	}
	const rl5::RigLogic* Library = &On.Shared->GetRigLogic().GetLibraryRig();
	On.KeepAlive(FRL5MeshLOD{1});
	FRL5SharedRigsTestSeam::WaitForTheIssue(*On.Fixture.Residency);
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	On.EndFramesPolling(On.Now);
	if (!TestTrue(TEXT("behind the arrival of LOD 1 the same rig stands, whole from LOD 1 by the library's own answer"),
		On.Fixture.GetRig().Rig == On.Shared && &On.Shared->GetRigLogic().GetLibraryRig() == Library && On.Shared->GetFirstLOD().Value == 1u && Library->resident(1u)))
	{
		return false;
	}
	const TSharedPtr<FRL5RigLogic> Whole = CreateWholeRig(*Authored.Image);
	return TestTrue(TEXT("at LOD 1 every object, the joint at the chunk stating LOD 1 alone among them, evaluates bit for bit as in a rig created from every unit"),
		Whole.IsValid() && EvaluatesAsTheWholeRig(On.Shared->GetRigLogic(), *Whole, Authored, Joint, 1u));
}

// An arrival across two LODs compiles the chunk that states the LOD between alone: over the same rig, the arrival of LOD 0
// into the rig made at LOD 2 gives LOD 1 and LOD 0 their plans, and at each LOD every object evaluates bit for bit as in a
// rig created from every unit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnArrivalAcrossTwoLODsCompilesTheChunkThatStatesTheLODBetweenAlone,
	"RigLogic5.RL5.Residency.AnArrivalAcrossTwoLODsCompilesTheChunkThatStatesTheLODBetweenAlone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnArrivalAcrossTwoLODsCompilesTheChunkThatStatesTheLODBetweenAlone::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	constexpr uint32 NumLODs = 3u;
	n2io::PersistentId Joint;
	const FAuthoredRig Authored = AuthorAJointAtTheChunkOfLOD1Alone(*this, NumLODs, &Joint);
	FCoarseRig On;
	if (!Authored.Image.IsValid() || !On.Build(*this, Authored.Image, false, NumLODs))
	{
		return false;
	}
	const rl5::RigLogic* Library = &On.Shared->GetRigLogic().GetLibraryRig();
	On.KeepTheFinestLODAlive();
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	On.EndFramesPolling(On.Now);
	if (!TestTrue(TEXT("behind the arrival of LOD 0 the same rig stands, whole from LOD 0, LOD 1 and LOD 0 with their plans by the library's own answer"),
		On.Fixture.GetRig().Rig == On.Shared && &On.Shared->GetRigLogic().GetLibraryRig() == Library && On.Shared->GetFirstLOD().Value == 0u && Library->resident(1u) && Library->resident(0u)))
	{
		return false;
	}
	const TSharedPtr<FRL5RigLogic> Whole = CreateWholeRig(*Authored.Image);
	if (!TestTrue(TEXT("a rig created from every unit"), Whole.IsValid()))
	{
		return false;
	}
	for (uint32 LOD = 0; LOD < NumLODs; ++LOD)
	{
		TestTrue(*FString::Printf(TEXT("at LOD %u every object, the joint at the chunk stating LOD 1 alone among them, evaluates bit for bit as in the whole rig"), LOD),
			EvaluatesAsTheWholeRig(On.Shared->GetRigLogic(), *Whole, Authored, Joint, LOD));
	}
	return true;
}

// Under WhenUnused the retire of a LOD retires the chunk that states it alone, and the arrival behind it compiles that
// chunk again: over the same rig, standing from LOD 1 by an arrival, the coarsest LOD reported past the eviction delay leaves
// LOD 1 without a plan - the joint's unit retired, the chunk 2 units that serve LOD 1 standing - and LOD 1 reported again
// gives it its plan, every object there bit for bit a whole rig's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyARetireRetiresTheChunkThatStatesItsLODAlone,
	"RigLogic5.RL5.Residency.ARetireRetiresTheChunkThatStatesItsLODAloneAndTheArrivalBehindItCompilesItAgain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyARetireRetiresTheChunkThatStatesItsLODAlone::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	constexpr uint32 NumLODs = 3u;
	n2io::PersistentId Joint;
	const FAuthoredRig Authored = AuthorAJointAtTheChunkOfLOD1Alone(*this, NumLODs, &Joint);
	FCoarseRig On;
	On.Fixture.Eviction = EDNA3EvictionPolicy::WhenUnused;
	if (!Authored.Image.IsValid() || !On.Build(*this, Authored.Image, false, NumLODs))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	const rl5::RigLogic* Library = &On.Shared->GetRigLogic().GetLibraryRig();
	On.KeepAlive(FRL5MeshLOD{1});
	On.KeepAlive();
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	On.EndFramesPolling(On.Now);
	if (!TestTrue(TEXT("the arrival makes the rig stand from LOD 1"), On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 1u && Library->resident(1u)))
	{
		return false;
	}
	On.KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	On.KeepAlive();
	On.EndFramesPolling(On.Now + On.FrameSeconds);
	const double Retired = On.Now + On.Fixture.EvictionDelay + 0.25;
	On.KeepAlive();
	On.EndFramesPolling(Retired);
	TestTrue(TEXT("the frame's end past the eviction delay retires LOD 1's units, the joint's at the chunk stating it alone among them: the same rig, standing from LOD 2, LOD 1 without a plan"),
		On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 2u && !Library->resident(1u) && Library->resident(2u) && !Residency.HasTaskInFlight());
	On.KeepAlive(FRL5MeshLOD{1});
	On.KeepAlive();
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	On.EndFramesPolling(Retired);
	const TSharedPtr<FRL5RigLogic> Whole = CreateWholeRig(*Authored.Image);
	return TestTrue(TEXT("the arrival behind the retire gives LOD 1 its plan again in the same rig, every object there, the joint among them, bit for bit a whole rig's"),
		On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 1u && Library->resident(1u) && Whole.IsValid()
			&& EvaluatesAsTheWholeRig(On.Shared->GetRigLogic(), *Whole, Authored, Joint, 1u));
}

// A first use compiles the chunk that states its LOD alone: over a rig of two LODs at chunk 1 and one joint at chunk 3,
// which states LOD 1 alone, the rig made at LOD 1 has its plan there by the library's own answer, every object there,
// the joint among them, bit for bit a whole rig's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAFirstUseCompilesTheChunkThatStatesItsLODAlone,
	"RigLogic5.RL5.Residency.AFirstUseCompilesTheChunkThatStatesItsLODAlone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAFirstUseCompilesTheChunkThatStatesItsLODAlone::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	constexpr uint32 NumLODs = 2u;
	n2io::PersistentId Joint;
	const FAuthoredRig Authored = AuthorAJointAtTheChunkOfLOD1Alone(*this, NumLODs, &Joint);
	FCoarseRig On;
	if (!Authored.Image.IsValid() || !On.Build(*this, Authored.Image, false, NumLODs))
	{
		return false;
	}
	const TSharedPtr<FRL5RigLogic> Whole = CreateWholeRig(*Authored.Image);
	return TestTrue(TEXT("the rig made at LOD 1 has its plan there, every object, the joint at the chunk stating LOD 1 alone among them, bit for bit a whole rig's"),
		On.Shared->GetFirstLOD().Value == 1u && On.Shared->GetRigLogic().GetLibraryRig().resident(1u) && Whole.IsValid()
			&& EvaluatesAsTheWholeRig(On.Shared->GetRigLogic(), *Whole, Authored, Joint, 1u));
}

namespace UE::RL5Module::ResidencyTests
{
	// The reads Held's record holds into the units of Bytes: each read is into one unit, so their number and the units'
	// bytes they read (Key, Value), a unit read twice counted twice. Spelled apart from the byte source's own record, as its oracle.
	inline TPair<uint32, uint64> ReadsOfTheRecord(const FHeldByteSource& Held, TConstArrayView<uint8> Bytes)
	{
		TPair<uint32, uint64> Reads(0u, 0u);
		for (const FUnitExtent& Extent : ExtentsOf(Bytes))
		{
			const int32 NumReads = Held.NumReadsInto(Extent.Offset, static_cast<uint64>(Extent.Entry.size));
			Reads.Key += static_cast<uint32>(NumReads);
			Reads.Value += static_cast<uint64>(NumReads) * static_cast<uint64>(Extent.Entry.size);
		}
		return Reads;
	}
}

// The step record's units and bytes fetched are the reads the byte source was asked for, for a first use, for each
// arrival behind it, and for a composed character's first use. Holds over the walk of the filter at the issue and over
// the reads FDNA3ImageLock::Fetch hands back alike: the oracle is the held source's own list of reads.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheRecordedFetchIsWhatTheSourceWasAsked,
	"RigLogic5.RL5.Residency.TheUnitsAndBytesRecordedForEachFetchAreTheReadsItsByteSourceWasAskedFor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheRecordedFetchIsWhatTheSourceWasAsked::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	constexpr uint32 NumLODs = 3u;
	// A joint at LOD 1 and one at LOD 0: each arrival reads a chunk of its own.
	FAuthoredRig Authored;
	{
		auto Fragment = AuthorRigFragment(Authored, 1u, 0u, NumLODs, 2u, TEXT(""));
		AuthorJointUnderTheRoot(*Fragment, Authored, 1u, TEXT("lod1_joint"));
		AuthorJointUnderTheRoot(*Fragment, Authored, 0u, TEXT("lod0_joint"));
		Authored.Image = ToImage(*this, MoveTemp(Fragment));
	}
	if (!Authored.Image.IsValid())
	{
		return false;
	}
	const TConstArrayView<uint8> Bytes = Authored.Image->GetBytes();
	{
		FCoarseRig On;
		if (!On.Build(*this, Authored.Image, false, NumLODs))
		{
			return false;
		}
		FRL5Residency& Residency = *On.Fixture.Residency;
		FHeldByteSource& Held = *On.Fixture.Held;
		const FRL5Residency::FStepRecord AtTheFirstUse = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
		const TPair<uint32, uint64> FirstUseReads = ReadsOfTheRecord(Held, Bytes);
		TestTrue(*FString::Printf(TEXT("the first use records the reads its byte source was asked for (%u units, %llu bytes)"), FirstUseReads.Key, FirstUseReads.Value),
			FirstUseReads.Key > 0u && AtTheFirstUse.NumUnitsFetched == FirstUseReads.Key && AtTheFirstUse.NumBytesFetched == FirstUseReads.Value);
		for (int32 LOD = static_cast<int32>(NumLODs) - 1; LOD-- > 0;)
		{
			const FRL5Residency::FStepRecord Ahead = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
			const TPair<uint32, uint64> ReadsAhead = ReadsOfTheRecord(Held, Bytes);
			On.KeepAlive(FRL5MeshLOD{LOD});
			FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
			Held.Release([](int32) { return EStatus::Done; });
			On.EndFramesPolling(On.Now);
			const FRL5Residency::FStepRecord& Behind = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
			const TPair<uint32, uint64> ReadsBehind = ReadsOfTheRecord(Held, Bytes);
			const uint32 NumUnitsRead = ReadsBehind.Key - ReadsAhead.Key;
			const uint64 NumBytesRead = ReadsBehind.Value - ReadsAhead.Value;
			TestTrue(*FString::Printf(TEXT("the arrival of LOD %d records the reads its byte source was asked for (%u units, %llu bytes)"), LOD, NumUnitsRead, NumBytesRead),
				NumUnitsRead > 0u && On.Shared->GetFirstLOD().Value == static_cast<uint32>(LOD)
				&& Behind.NumUnitsFetched - Ahead.NumUnitsFetched == NumUnitsRead && Behind.NumBytesFetched - Ahead.NumBytesFetched == NumBytesRead);
		}
	}
	FComposedCoarseRig Composed;
	if (!Composed.Build(*this))
	{
		return false;
	}
	const FRL5Residency::FStepRecord AtTheComposedFirstUse = FRL5SharedRigsTestSeam::GetStepRecord(*Composed.Fixture.Residency);
	const TPair<uint32, uint64> ComposedReads = ReadsOfTheRecord(*Composed.Fixture.Held, Composed.Whole.Image->GetBytes());
	TestTrue(*FString::Printf(TEXT("a composed character's first use records the reads its byte source was asked for (%u units, %llu bytes)"), ComposedReads.Key, ComposedReads.Value),
		ComposedReads.Key > 0u && AtTheComposedFirstUse.NumUnitsFetched == ComposedReads.Key && AtTheComposedFirstUse.NumBytesFetched == ComposedReads.Value);
	return true;
}

namespace UE::RL5Module::ResidencyTests
{
	// Whether each unit of Bytes, in the index's order, is a Singleton's of the rig's set past the inline data, by its
	// stored entry: spelled apart from the residency's filter, as its oracle.
	inline TArray<bool> SingletonsOfTheRigsSet(TConstArrayView<uint8> Bytes)
	{
		TArray<bool> Singletons;
		for (const FUnitExtent& Extent : ExtentsOf(Bytes))
		{
			FUnitState Unit;
			Unit.Type = Extent.Entry.type;
			Singletons.Add(IsOfTheRigsSet(Unit) && (Extent.Entry.flags & n2io::flags::Partitioned) == 0u);
		}
		return Singletons;
	}

	// How many of those Singletons' units of Bytes a read Held holds reaches, and how many there are (Key, Value).
	inline TPair<int32, int32> SingletonsHeld(const FHeldByteSource& Held, TConstArrayView<uint8> Bytes)
	{
		const TArray<FUnitExtent> Extents = ExtentsOf(Bytes);
		const TArray<bool> Singletons = SingletonsOfTheRigsSet(Bytes);
		TPair<int32, int32> Counted(0, 0);
		for (int32 Index = 0; Index < Extents.Num(); ++Index)
		{
			if (Singletons[Index])
			{
				Counted.Key += Held.HoldsAReadInto(Extents[Index].Offset, static_cast<uint64>(Extents[Index].Entry.size)) ? 1 : 0;
				++Counted.Value;
			}
		}
		return Counted;
	}

	// The coarse rig over the authored rig of AuthorGapLayoutRig, under Source, the arrival of LOD 0 issued: its fetch reads
	// no Singleton. Gap holds the authored rig.
	inline bool IssueTheGapLayoutsArrival(FAutomationTestBase& Test, FCoarseRig& On, FAuthoredRig& Gap, FRL5Residency::FStepRecord& AheadOfTheAsk)
	{
		On.Fixture.Representation = rl5::UnitRepresentation::Source;
		Gap = AuthorGapLayoutRig(Test);
		if (!Gap.Image.IsValid() || !On.Build(Test, Gap.Image, false, 2u))
		{
			return false;
		}
		FRL5Residency& Residency = *On.Fixture.Residency;
		FHeldByteSource& Held = *On.Fixture.Held;
		AheadOfTheAsk = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
		On.KeepTheFinestLODAlive();
		return Test.TestTrue(TEXT("the arrival of LOD 0 into the gap layout's rig is issued and fetches no Singleton"),
			Residency.HasTaskInFlight() && Held.NumHeld() > 0 && SingletonsHeld(Held, Gap.Image->GetBytes()).Key == 0);
	}

	// Whether LOD 0 reported past three retry delays from FromSeconds, each frame's end under FrameEnd, issues nothing, Shared
	// standing from LOD 1, NumFetches fetches in all.
	inline bool IsNothingFetchedAgain(FHeldResidency& Fixture, const FRL5FrameEnd* FrameEnd, const TSharedPtr<FRL5SharedRig>& Shared, double FromSeconds, uint32 NumFetches)
	{
		FRL5Residency& Residency = *Fixture.Residency;
		bool bNothingIssued = true;
		for (int32 Delay = 1; Delay <= 3; ++Delay)
		{
			Residency.KeepAlive(FRL5MeshLOD{0});
			FRL5SharedRigsTestSeam::EndFrame(Residency, FromSeconds + Delay * (Fixture.RetryDelay + 1.0), FrameEnd);
			bNothingIssued &= !Residency.HasTaskInFlight() && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumFetches == NumFetches;
		}
		return bNothingIssued && Fixture.GetRig().Rig == Shared && Shared->GetFirstLOD().Value == 1u;
	}
}

// An arrival asks no Singleton. A fragment stating no chunk that holds every declared LOD reads its delta group table, a
// DNA3 Singleton unit, through the Joints Singleton unit the first use compiled: the arrival's compile reads nothing its
// fetch did not bring, is asked once, every reservation reserved and ended once, and the arrival publishes behind its one
// fetch, the same rig standing from LOD 0.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAGapLayoutsArrivalStands,
	"RigLogic5.RL5.Residency.AnArrivalWhoseCompileReadsASingletonThroughItsFragmentsSingletonUnitPublishesBehindItsOneFetch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAGapLayoutsArrivalStands::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	FAuthoredRig Gap;
	FRL5Residency::FStepRecord AheadOfTheAsk;
	if (!IssueTheGapLayoutsArrival(*this, On, Gap, AheadOfTheAsk))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	On.EndFramesPolling(On.Now);
	const FRL5Residency::FStepRecord& Behind = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	TestTrue(TEXT("the arrival publishes behind its one fetch, nothing issued, the same rig standing from LOD 0"),
		!Residency.HasTaskInFlight() && Behind.NumFetches == AheadOfTheAsk.NumFetches + 1u && Behind.NumPublishes > AheadOfTheAsk.NumPublishes
		&& On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u);
	const uint32 NumReserved = Behind.NumReservations - AheadOfTheAsk.NumReservations;
	const uint32 NumEnded = Behind.NumReservationsEnded - AheadOfTheAsk.NumReservationsEnded;
	return TestTrue(*FString::Printf(TEXT("its compile is asked once: every reservation reserved and ended once (%u reserves, %u ended)"), NumReserved, NumEnded),
		NumEnded > 0u && NumReserved == NumEnded);
}

// The same arrival whose fetch fails keeps the miss path of a failed fetch: one Error, nothing issued within the retry
// delay, the arrival issued again behind it, fetching no Singleton; that fetch landed, the arrival publishes, the same rig
// standing from LOD 0.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAGapLayoutsFailedFetchIsAMiss,
	"RigLogic5.RL5.Residency.AnArrivalWhoseFetchFailsIsAMissIssuedAgainBehindTheRetryDelayAndPublishesBehindTheLandedFetch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAGapLayoutsFailedFetchIsAMiss::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	FAuthoredRig Gap;
	FRL5Residency::FStepRecord AheadOfTheAsk;
	if (!IssueTheGapLayoutsArrival(*this, On, Gap, AheadOfTheAsk))
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of a finer LOD's units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	Held.Release([](int32) { return EStatus::Failed; });
	On.EndFramesPolling(On.Now);
	On.KeepAlive();
	const bool bWaits = !FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now + On.FrameSeconds, On.FrameEnd.GetPtrOrNull()) && !Residency.HasTaskInFlight()
		&& FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumFetches == AheadOfTheAsk.NumFetches + 1u && On.Shared->GetFirstLOD().Value == 1u;
	TestTrue(TEXT("the failed fetch is a miss: within the retry delay nothing is issued, the rig standing from LOD 1"), bWaits);
	const double Retry = On.Now + On.Fixture.RetryDelay + 1.0;
	On.KeepAlive();
	const bool bIssuedAgain = FRL5SharedRigsTestSeam::EndFrame(Residency, Retry, On.FrameEnd.GetPtrOrNull()) && Residency.HasTaskInFlight()
		&& FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumFetches == AheadOfTheAsk.NumFetches + 2u && SingletonsHeld(Held, Gap.Image->GetBytes()).Key == 0;
	TestTrue(TEXT("behind the retry delay it is issued again, fetching no Singleton"), bIssuedAgain);
	Held.Release([](int32) { return EStatus::Done; });
	On.EndFramesPolling(Retry);
	const FRL5Residency::FStepRecord& Behind = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	return TestTrue(TEXT("that fetch landed, the arrival publishes, nothing issued, the same rig standing from LOD 0"),
		!Residency.HasTaskInFlight() && Behind.NumFetches == AheadOfTheAsk.NumFetches + 2u && Behind.NumPublishes > AheadOfTheAsk.NumPublishes
		&& On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u);
}

// The gap layout's rig dumped as a cook dumps it, chunk 0's compiled units overwritten, its Singleton units whole, asked in
// Compiled from LOD 1: the first use restores the Joints Singleton unit; the arrival of LOD 0 meets the refused restore and
// waits for its module's source, which makes the residency fall back to Source in one Error; asked again under Source, the restore is
// refused again and chunk 0 compiles from source over the restored Singleton unit: the arrival publishes, the same rig
// standing from LOD 0, the residency on Source.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyADamagedArrivalPublishesUnderSource,
	"RigLogic5.RL5.Residency.AnArrivalWhoseRestoreIsRefusedFallsBackToSourceOnceAndPublishesOverItsFragmentsRestoredSingletonUnit",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyADamagedArrivalPublishesUnderSource::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FAuthoredRig Gap = AuthorGapLayoutRig(*this);
	const TSharedPtr<FDNA3Image> Dumped = Gap.Image.IsValid() ? DumpedImage(*this, *Gap.Image, RunningConfiguration()) : nullptr;
	if (!Dumped.IsValid())
	{
		return false;
	}
	const FCompiledUnits Compiled(Gap.Image->TryLock(), Dumped->TryLock());
	int32 NumDamaged = 0;
	const TSharedPtr<FDNA3Image> Damaged = FDNA3ImageTestSeam::Load(Compiled.Damaged(Dumped->GetBytes(), TOptional<uint32>(0u), NumDamaged)).Image;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	FHeldResidency Fixture;
	if (!TestTrue(TEXT("chunk 0's compiled units are overwritten and the image passes the load gates"), NumDamaged > 0 && Damaged.IsValid())
		|| !TestNotNull(TEXT("the shared rigs"), Rigs) || !Fixture.Build(*this, Damaged))
	{
		return false;
	}
	const TOptional<FRL5FrameEnd> FrameEnd = FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs);
	FRL5Residency& Residency = *Fixture.Residency;
	const double Now = 100.0;
	const double FrameSeconds = 1.0 / 64.0;
	int32 Frame = 0;
	// LOD reported at each frame's end, every read landed Done and each task waited for by polling, until one moves nothing.
	const auto EndFramesAt = [&Residency, &Fixture, &FrameEnd, &Frame, Now, FrameSeconds](int32 LOD)
	{
		bool bMoved = true;
		for (int32 Each = 0; Each < 32 && bMoved; ++Each, ++Frame)
		{
			Residency.KeepAlive(FRL5MeshLOD{LOD});
			FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
			if (Fixture.Held->NumHeld() > 0)
			{
				Fixture.Held->Release([](int32) { return EStatus::Done; });
			}
			WaitUntil([&Residency]() { return !Residency.HasTaskInFlight() || Residency.IsTaskComplete(); });
			bMoved = FRL5SharedRigsTestSeam::EndFrame(Residency, Now + Frame * FrameSeconds, FrameEnd.GetPtrOrNull());
		}
		return !bMoved;
	};
	const bool bFirstUsed = EndFramesAt(1);
	const TSharedPtr<FRL5SharedRig> AtLOD1 = Fixture.GetRig().Rig;
	const rl5::Stats AtTheFirstUse = AtLOD1.IsValid() ? AtLOD1->GetRigLogic().GetStats() : rl5::Stats();
	if (!TestTrue(*FString::Printf(TEXT("LOD 1 reported, the rig stands from LOD 1, asked in Compiled, every unit restored: of %u units %u restored"), AtTheFirstUse.numUnits,
		AtTheFirstUse.numRestoredUnits), bFirstUsed && AtLOD1.IsValid() && AtLOD1->GetFirstLOD().Value == 1u
		&& FRL5SharedRigsTestSeam::GetRepresentation(Residency) == rl5::UnitRepresentation::Compiled && AtTheFirstUse.numUnits > 0u
		&& AtTheFirstUse.numRestoredUnits == AtTheFirstUse.numUnits))
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT("held: a compiled unit was refused (a unit a finer LOD's compile reads was not resident, its compiled form refused: "), EAutomationExpectedErrorFlags::Contains, 1);
	const uint32 NumPublishesAhead = FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes;
	const bool bEnded = EndFramesAt(0);
	const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	return TestTrue(*FString::Printf(TEXT("LOD 0 reported, one fallback to Source and the arrival published behind it: the same rig standing from LOD 0, the residency on Source (%u fallbacks, %u fetches, %u publishes)"),
		Record.NumSourceFallbacks, Record.NumFetches, Record.NumPublishes),
		bEnded && Record.NumSourceFallbacks == 1u && Record.NumPublishes > NumPublishesAhead && Fixture.GetRig().Rig == AtLOD1 && AtLOD1->GetFirstLOD().Value == 0u
		&& FRL5SharedRigsTestSeam::GetRepresentation(Residency) == rl5::UnitRepresentation::Source);
}

namespace UE::RL5Module::ResidencyTests
{
	// Where the second fragment of AuthorCrossFragmentRig's asset, the one that lists the control, stands.
	enum class EControlFragment : uint8
	{
		ListedBehind,
		ListedAhead,
		InNoImage,
	};

	struct FCrossFragmentRig
	{
		// The rig's fragment: the authored rig of two LODs, its objects at chunk 1.
		FAuthoredRig Rig;
		// The same objects but the animated map, the one at chunk 0, and every raw control, the second fragment's.
		FAuthoredRig AtChunkZero;
	};

	// Asset 1 of two fragments over two LODs: the authored rig, and a second fragment listing one raw control at chunk 0,
	// which an animated map of the rig's fragment at chunk 0 follows. The fragment ids put the fragments in Control's order;
	// in no image, the second fragment is attached to none and the semantic gate reports the one reference into it.
	inline FCrossFragmentRig AuthorCrossFragmentRig(FAutomationTestBase& Test, EControlFragment Control)
	{
		pma::MemoryResource* MemRes = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
		const uint32 RigFragmentId = Control == EControlFragment::ListedAhead ? 1u : 0u;
		FCrossFragmentRig Made;
		auto Fragment = AuthorRigFragment(Made.Rig, 1u, RigFragmentId, 2u, 1u, TEXT(""));
		auto Holder = pma::makeScoped<dna3::Fragment>(n2io::DatabaseId{0u}, static_cast<n2io::AssetId>(1u), static_cast<n2io::FragmentId>(1u - RigFragmentId), MemRes);
		verify(dna3algo::setLODRanges(Holder.get(), 2u).status == dna3algo::Status::Ok);
		n2io::PersistentId HeldControl;
		{
			auto Controls = Holder->rawControls(0u);
			Controls.ids().resize(1u);
			HeldControl = Controls.ids()[0];
			SetText(Controls.names()[0], TEXT("CTRL_holder.control"));
		}
		Made.AtChunkZero = Made.Rig;
		{
			auto Maps = Fragment->animatedMaps(0u);
			Maps.ids().resize(1u);
			Made.AtChunkZero.AnimatedMapId = Maps.ids()[0];
			SetText(Maps.names()[0], TEXT("head_wm.holder"));
			auto Mappings = Fragment->animatedMapMappings(0u).mappings();
			Mappings.resize(1u);
			Mappings[0] = dna3::AnimatedMapMapping{HeldControl, Made.AtChunkZero.AnimatedMapId, 0.0f, 1.0f, 1.0f, 0.0f};
		}
		for (n2io::PersistentId& Each : Made.AtChunkZero.ControlIds)
		{
			Each = HeldControl;
		}
		auto DNA = pma::makeScoped<dna3::DNA>(MemRes);
		const bool bAttached = (Control != EControlFragment::ListedAhead || DNA->attach(MoveTemp(Holder))) && DNA->attach(MoveTemp(Fragment))
			&& (Control != EControlFragment::ListedBehind || DNA->attach(MoveTemp(Holder)));
		if (!Test.TestTrue(TEXT("the authored fragments attach"), bAttached))
		{
			return Made;
		}
		const FKnownIssue IntoNoFragment = {dna3algo::IssueCode::DanglingReference, "controlId"};
		Made.Rig.Image = ToImage(Test, *DNA, Control == EControlFragment::InNoImage ? &IntoNoFragment : nullptr);
		Made.AtChunkZero.Image = Made.Rig.Image;
		return Made;
	}

	// The reserves and the reservations ended behind Ahead, Key and Value.
	inline TPair<uint32, uint32> ReservesBehind(FHeldResidency& Fixture, const FRL5Residency::FStepRecord& Ahead)
	{
		const FRL5Residency::FStepRecord& Behind = FRL5SharedRigsTestSeam::GetStepRecord(*Fixture.Residency);
		return TPair<uint32, uint32>(Behind.NumReservations - Ahead.NumReservations, Behind.NumReservationsEnded - Ahead.NumReservationsEnded);
	}

	// The rig of Made streamed and made at LOD 1, then LOD 0 reported, its fetch landed and every frame's end it takes ended.
	inline bool ArriveAtLODZero(FAutomationTestBase& Test, FCoarseRig& On, const FCrossFragmentRig& Made, FRL5Residency::FStepRecord& AheadOfTheAsk)
	{
		if (!Made.Rig.Image.IsValid() || !On.Build(Test, Made.Rig.Image, false, 2u))
		{
			return false;
		}
		FRL5Residency& Residency = *On.Fixture.Residency;
		AheadOfTheAsk = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
		On.KeepTheFinestLODAlive();
		const bool bIssued = Residency.HasTaskInFlight() && On.Fixture.Held->NumHeld() > 0;
		On.Fixture.Held->Release([](int32) { return EStatus::Done; });
		On.EndFramesPolling(On.Now);
		return Test.TestTrue(TEXT("LOD 0 reported issues its arrival's fetch"), bIssued);
	}

	// Whether the rig of Made, standing from LOD 0, evaluates at each LOD by object id, bit for bit, as a rig of every unit.
	inline bool IsTheWholeRig(FAutomationTestBase& Test, const FCoarseRig& On, const FCrossFragmentRig& Made)
	{
		const TSharedPtr<FRL5RigLogic> Whole = CreateWholeRig(*Made.Rig.Image);
		if (!Test.TestTrue(TEXT("a rig created from every unit"), Whole.IsValid()))
		{
			return false;
		}
		const FRL5RigLogic& Arrived = On.Shared->GetRigLogic();
		return AreTheSameOutputsByIdAt(Arrived, *Whole, TConstArrayView<FAuthoredRig>(&Made.Rig, 1), 0u) && AreTheSameOutputsByIdAt(Arrived, *Whole, TConstArrayView<FAuthoredRig>(&Made.Rig, 1), 1u)
			&& AreTheSameOutputsByIdAt(Arrived, *Whole, TConstArrayView<FAuthoredRig>(&Made.AtChunkZero, 1), 0u);
	}
}

// One arrival reserves its fragments in the DNA's order, and a reserve's picture of the rig is frozen at it: the rig's
// fragment, listed first, compiles an animated map at chunk 0 following a control the fragment listed behind it brings in
// the same arrival, and its compile answers NotResident. It is asked once more over every fragment reserved again: the
// rig stands from LOD 0 in the same rig, no Error logged, every reservation reserved twice and ended once, and at each LOD
// its objects, the animated map at chunk 0 among them, evaluate by id, bit for bit, as a rig of every unit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnArrivalNamingAnObjectOfAFragmentReservedBehindItArrives,
	"RigLogic5.RL5.Residency.AnArrivalWhoseFirstFragmentNamesAnObjectItsSecondBringsReservesEveryFragmentAgainOnceAndArrives",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnArrivalNamingAnObjectOfAFragmentReservedBehindItArrives::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FCrossFragmentRig Made = AuthorCrossFragmentRig(*this, EControlFragment::ListedBehind);
	FCoarseRig On;
	FRL5Residency::FStepRecord AheadOfTheAsk;
	if (!ArriveAtLODZero(*this, On, Made, AheadOfTheAsk))
	{
		return false;
	}
	const TPair<uint32, uint32> Reserves = ReservesBehind(On.Fixture, AheadOfTheAsk);
	if (!TestTrue(*FString::Printf(TEXT("the arrival stands in the same rig, whole from LOD 0, each of the two reservations reserved twice and ended once (%u reserves, %u ended)"), Reserves.Key, Reserves.Value),
		On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u && Reserves.Value == 2u && Reserves.Key == 4u))
	{
		return false;
	}
	TestTrue(TEXT("at each LOD its objects, the animated map at chunk 0 among them, evaluate by id, bit for bit, as a rig of every unit"), IsTheWholeRig(*this, On, Made));
	return true;
}

// The same rig with the control's fragment listed ahead of the rig's: the arrival's compile finds the control reserved
// and the arrival stands on its first reserve, each reservation reserved and ended once, as a rig of every unit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnArrivalNamingAnObjectOfAFragmentReservedAheadOfItArrivesOnItsFirstReserve,
	"RigLogic5.RL5.Residency.AnArrivalWhoseFragmentNamesAnObjectOfAFragmentListedAheadOfItArrivesOnItsFirstReserve",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnArrivalNamingAnObjectOfAFragmentReservedAheadOfItArrivesOnItsFirstReserve::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FCrossFragmentRig Made = AuthorCrossFragmentRig(*this, EControlFragment::ListedAhead);
	FCoarseRig On;
	FRL5Residency::FStepRecord AheadOfTheAsk;
	if (!ArriveAtLODZero(*this, On, Made, AheadOfTheAsk))
	{
		return false;
	}
	const TPair<uint32, uint32> Reserves = ReservesBehind(On.Fixture, AheadOfTheAsk);
	if (!TestTrue(*FString::Printf(TEXT("the arrival stands in the same rig, whole from LOD 0, each of the two reservations reserved and ended once (%u reserves, %u ended)"), Reserves.Key, Reserves.Value),
		On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u && Reserves.Value == 2u && Reserves.Key == 2u))
	{
		return false;
	}
	TestTrue(TEXT("at each LOD its objects, the animated map at chunk 0 among them, evaluate by id, bit for bit, as a rig of every unit"), IsTheWholeRig(*this, On, Made));
	return true;
}

// The same rig whose control's fragment is in no image, under Source: the arrival's compile names an object of a
// fragment the rig was never shown, which the library answers UnknownObject, not NotResident. It is not asked again: its
// one reservation reserved and ended once, one Error, the rig standing from LOD 1, and LOD 0 reported past three retry delays
// fetches nothing again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnArrivalNamingAnObjectOfNoFragmentIsNotReservedAgain,
	"RigLogic5.RL5.Residency.AnArrivalWhoseCompileNamesAnObjectOfAFragmentInNoImageIsRefusedOnceAndNotReservedAgain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnArrivalNamingAnObjectOfNoFragmentIsNotReservedAgain::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FCrossFragmentRig Made = AuthorCrossFragmentRig(*this, EControlFragment::InNoImage);
	FCoarseRig On;
	On.Fixture.Representation = rl5::UnitRepresentation::Source;
	AddExpectedErrorPlain(TEXT("held: the rig's LODs finer than 1 are not fetched again: a compile was refused: "), EAutomationExpectedErrorFlags::Contains, 1);
	FRL5Residency::FStepRecord AheadOfTheAsk;
	if (!ArriveAtLODZero(*this, On, Made, AheadOfTheAsk))
	{
		return false;
	}
	const TPair<uint32, uint32> Reserves = ReservesBehind(On.Fixture, AheadOfTheAsk);
	const FRL5Residency::FStepRecord& Behind = FRL5SharedRigsTestSeam::GetStepRecord(*On.Fixture.Residency);
	TestTrue(*FString::Printf(TEXT("the arrival is refused behind its one fetch, its one reservation reserved and ended once: nothing published, the same rig standing from LOD 1 (%u reserves, %u ended)"), Reserves.Key, Reserves.Value),
		Reserves.Key == 1u && Reserves.Value == 1u && Behind.NumFetches == AheadOfTheAsk.NumFetches + 1u && Behind.NumPublishes == AheadOfTheAsk.NumPublishes
		&& On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 1u);
	TestTrue(TEXT("LOD 0 reported past three retry delays fetches nothing again"), IsNothingFetchedAgain(On.Fixture, On.FrameEnd.GetPtrOrNull(), On.Shared, On.Now, AheadOfTheAsk.NumFetches + 1u));
	return true;
}

// Behind a composed character's rig standing from LOD 1 - its member stored finer than the LOD its composition pairs,
// at a chunk the first use's window does not hold - the unload drops every unit past the inline data, each asset's
// Singletons among them, the member's delta group table too: the first use kept what a compile reads of them in the
// unit of the member's chunk stating every declared LOD. The arrival of LOD 0, which fetches no Singleton, publishes
// into the same rig, whole from LOD 0, reading no Singleton from the source, and evaluates at each LOD as a rig of every
// unit under the composition.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAComposedUnloadDropsEachAssetsSingletons,
	"RigLogic5.RL5.Residency.TheUnloadBehindAComposedRigShortOfLOD0DropsEachAssetsSingletonsAndTheMembersArrivalPublishes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAComposedUnloadDropsEachAssetsSingletons::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FComposedCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	const TArray<FUnitState> Units = UnitsOf(On.Fixture.Image->TryLock());
	const bool bTheMembersGroupsUnloaded = Units.ContainsByPredicate([](const FUnitState& Unit)
	{
		return Unit.AssetId == static_cast<n2io::AssetId>(2u) && Unit.Type == dna3::units::deltaGroupIdTable && Unit.Status == n2io::UnitStatus::Unfetched;
	});
	TestTrue(TEXT("behind the first use's unload the inline units alone are resident, the member's delta group table unloaded"),
		HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock()) && bTheMembersGroupsUnloaded);
	const TConstArrayView<uint8> Bytes = On.Whole.Image->GetBytes();
	const TArray<FUnitExtent> Extents = ExtentsOf(Bytes);
	const TArray<bool> Singletons = SingletonsOfTheRigsSet(Bytes);
	const TArray<int32> Ahead = ReadsIntoEachOf(Held, Extents);
	const uint32 PublishesAhead = FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes;
	On.KeepTheFinestLODAlive();
	Held.Release([](int32) { return EStatus::Done; });
	On.EndFrames(On.Now);
	const TArray<int32> Behind = ReadsIntoEachOf(Held, Extents);
	bool bNoSingletonRead = true;
	for (int32 Index = 0; Index < Extents.Num(); ++Index)
	{
		bNoSingletonRead &= !Singletons[Index] || Behind[Index] == Ahead[Index];
	}
	TestTrue(TEXT("the arrival of LOD 0 publishes into the same rig, whole from LOD 0, reading no Singleton from the source, and the unload behind it leaves the inline units alone"),
		FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes == PublishesAhead + 1u && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u
		&& bNoSingletonRead && HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock()));
	const TSharedPtr<FRL5RigLogic> Whole = CreateWholeRig(*On.Whole.Image, On.Whole.Composition);
	for (uint32 LOD = 0; LOD < FComposedRig::NumLODs; ++LOD)
	{
		TestTrue(*FString::Printf(TEXT("at LOD %u every object's outputs are, bit for bit, those of a rig of every unit under the composition"), LOD),
			Whole.IsValid() && AreTheSameOutputsByIdAt(On.Shared->GetRigLogic(), *Whole, TConstArrayView<FAuthoredRig>(On.Whole.Rigs, 2), LOD));
	}
	return true;
}

// Under WhenUnused a composed character whose member is stored finer than the LOD its composition pairs keeps no
// Singleton behind the publish from LOD 0: LOD 0 retired past the eviction delay and reported again, its arrival publishes
// into the same rig, reads no Singleton from the source, and evaluates at each LOD as a rig of every unit under the
// composition.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyUnderWhenUnusedAComposedArrivalBehindARetirePublishes,
	"RigLogic5.RL5.Residency.UnderWhenUnusedAComposedCharactersArrivalBehindARetirePublishesWithItsSingletonsUnloaded",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyUnderWhenUnusedAComposedArrivalBehindARetirePublishes::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FComposedCoarseRig On;
	On.Fixture.Eviction = EDNA3EvictionPolicy::WhenUnused;
	if (!On.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	const TConstArrayView<uint8> Bytes = On.Whole.Image->GetBytes();
	const TArray<FUnitExtent> Extents = ExtentsOf(Bytes);
	const TArray<bool> Singletons = SingletonsOfTheRigsSet(Bytes);
	On.KeepTheFinestLODAlive();
	Held.Release([](int32) { return EStatus::Done; });
	On.EndFrames(On.Now);
	TestTrue(TEXT("the arrival of LOD 0 publishes into the same rig, whole from LOD 0, and the unload behind it leaves the inline units alone, each asset's Singletons unloaded"),
		On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u && HoldsTheInlineUnitsAlone(On.Fixture.Image->TryLock()));
	const double Retired = On.Now + On.Fixture.EvictionDelay + 0.25;
	On.KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	On.EndFrames(Retired);
	const rl5::RigLogic& Library = On.Shared->GetRigLogic().GetLibraryRig();
	TestTrue(TEXT("the coarsest LOD reported past the eviction delay, LOD 0 is retired: the same rig, standing from LOD 1"),
		On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 1u && !Library.resident(0u) && !Residency.HasTaskInFlight());
	const TArray<int32> Ahead = ReadsIntoEachOf(Held, Extents);
	const uint32 PublishesAhead = FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes;
	On.KeepTheFinestLODAlive();
	Held.Release([](int32) { return EStatus::Done; });
	On.EndFrames(Retired);
	const TArray<int32> Behind = ReadsIntoEachOf(Held, Extents);
	bool bNoSingletonRead = true;
	for (int32 Index = 0; Index < Extents.Num(); ++Index)
	{
		bNoSingletonRead &= !Singletons[Index] || Behind[Index] == Ahead[Index];
	}
	TestTrue(TEXT("LOD 0 reported again behind the retire arrives into the same rig, whole from LOD 0 by the library's own answer, reading no Singleton from the source"),
		FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumPublishes == PublishesAhead + 1u && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u
		&& Library.resident(0u) && bNoSingletonRead);
	const TSharedPtr<FRL5RigLogic> Whole = CreateWholeRig(*On.Whole.Image, On.Whole.Composition);
	for (uint32 LOD = 0; LOD < FComposedRig::NumLODs; ++LOD)
	{
		TestTrue(*FString::Printf(TEXT("at LOD %u every object's outputs are, bit for bit, those of a rig of every unit under the composition"), LOD),
			Whole.IsValid() && AreTheSameOutputsByIdAt(On.Shared->GetRigLogic(), *Whole, TConstArrayView<FAuthoredRig>(On.Whole.Rigs, 2), LOD));
	}
	return true;
}

namespace UE::RL5Module::ResidencyTests
{
	// Whole streamed from the stored layout of a cook of compiled units whose filter, the rig's units under Configuration
	// and Source with no names read, leaves the pairs out, by the bulk source over it, its inline units landed. Null,
	// errors added, where the layout holds bytes of a mesh channels unit, the image none, or the inline units do not land.
	inline TSharedPtr<FDNA3Image> StreamedWithNoMeshChannelsBytes(FAutomationTestBase& Test, const FDNA3Image& Whole, const FRL5Configuration& Configuration)
	{
		TSharedPtr<FDNA3ImageBulkData> Layout;
		{
			const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> LockedWhole = Whole.TryLock();
			const TUniquePtr<const n2io::ImageFilter> NoPairs = FRL5ResidencyTask::MakeRigUnits(FDNA3Module::Get().GetImageExtension(), LockedWhole, Configuration, rl5::UnitRepresentation::Source, false);
			Layout = FDNA3ImageBulkData::Create(Whole, EDNA3CookedContent::Compiled, NoPairs.Get());
		}
		bool bNoPairBytes = Layout.IsValid();
		int32 NumPairs = 0;
		for (const FUnitExtent& Extent : ExtentsOf(Whole.GetBytes()))
		{
			const TOptional<FDNA3FoundRange> Found = Extent.Entry.type == dna3::units::meshBlendShapeChannelMapping && Layout.IsValid() ? Layout->FindRange(Extent.Offset) : TOptional<FDNA3FoundRange>();
			bNoPairBytes &= Extent.Entry.type != dna3::units::meshBlendShapeChannelMapping || (Found.IsSet() && Found->Range->Payload == FDNA3StoredRange::NoBytes);
			NumPairs += Extent.Entry.type == dna3::units::meshBlendShapeChannelMapping ? 1 : 0;
		}
		if (!Test.TestTrue(TEXT("the layout holds no bytes of the mesh channels units, of which the image has some"), bNoPairBytes && NumPairs > 0))
		{
			return nullptr;
		}
		const TSharedPtr<FDNA3Image> Image = FDNA3ImageTestSeam::Load(Layout->GetFirstInlineRange(), MakeUnique<FDNA3BulkByteSource>(Layout.ToSharedRef())).Image;
		FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Inline = Image.IsValid() ? Image->TryLockToFetch() : FDNA3ImageLock<UE::DNA3Module::FMutableResidency>();
		const bool bTheInlineUnits = FetchTheInlineUnits(Inline);
		Inline = FDNA3ImageLock<UE::DNA3Module::FMutableResidency>();
		return Test.TestTrue(TEXT("the layout streams and its inline units land"), bTheInlineUnits) ? Image : nullptr;
	}

	// How many of Extents of the mesh channels' type a read of Reads reached.
	inline int32 NumMeshChannelsUnitsRead(TConstArrayView<FUnitExtent> Extents, TConstArrayView<int32> Reads)
	{
		int32 Num = 0;
		for (int32 Index = 0; Index < Extents.Num(); ++Index)
		{
			Num += Extents[Index].Entry.type == dna3::units::meshBlendShapeChannelMapping && Reads[Index] > 0 ? 1 : 0;
		}
		return Num;
	}

	// A residency, named "held", over the authored rig of NumLODs - every object active at every LOD - or over Composed's character
	// under its composition, streamed from a byte source that holds its reads back, in the representation set on Fixture
	// ahead of Build, and the mesh of that rig - of the composing and the member rigs, by their prefixes -, the one mesh
	// claimed at the first use's report. Under Compiled the residency streams the image a cook writes of it, its compiled
	// units dumped; the mesh's asset holds the authored one. The mesh carries no cooked names record until a test gives it one.
	struct FClaimedMeshRig
	{
		bool Build(FAutomationTestBase& Test, uint32 NumLODs = 2u, const FComposedRig* Composed = nullptr)
		{
			if (!BuildMesh(Test, NumLODs, Composed))
			{
				return false;
			}
			return Stream(Test, Served(Test, Composed != nullptr ? Composed->Image : Mesh.Rig.Image));
		}

		// The image the residency streams of Authored in the fixture's representation: under Compiled the one a cook writes,
		// its compiled units dumped; under Source Authored itself.
		TSharedPtr<FDNA3Image> Served(FAutomationTestBase& Test, const TSharedPtr<FDNA3Image>& Authored) const
		{
			const bool bDumps = Fixture.Representation == rl5::UnitRepresentation::Compiled && Authored.IsValid();
			return bDumps ? DumpedImage(Test, *Authored, RunningConfiguration(Composition)) : Authored;
		}

		// The mesh and its asset, attached, ahead of the residency.
		bool BuildMesh(FAutomationTestBase& Test, uint32 NumLODs = 2u, const FComposedRig* Composed = nullptr)
		{
			Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
			if (!Test.TestNotNull(TEXT("the shared rigs"), Rigs))
			{
				return false;
			}
			if (Composed == nullptr)
			{
				// Stored at the chunk stating every LOD: the window of the coarsest LOD holds the names' units.
				return Mesh.BuildMesh(Test, true, NumLODs, NumLODs - 1u);
			}
			const TCHAR* const Prefixes[] = {TEXT(""), TEXT("body_")};
			Mesh.BuildSkeletalMesh(Prefixes);
			Composition = Composed->Composition;
			return Mesh.BuildAsset(Test, Composed->Image, Composition, true);
		}

		// The residency over Served, streamed: the mesh's image, or one of the same index.
		bool Stream(FAutomationTestBase& Test, const TSharedPtr<FDNA3Image>& Served)
		{
			if (!Served.IsValid() || !Fixture.Build(Test, Served, Composition))
			{
				return false;
			}
			Extents = ExtentsOf(Served->GetBytes());
			FrameEnd = FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs);
			return Test.TestTrue(TEXT("outside every world's tick a frame end is made"), FrameEnd.IsSet());
		}

		// The coarsest LOD reported with the mesh claimed, the first use's fetch landed Done and the frame ends behind it: the
		// take and the unload behind it. Whether a rig stands.
		bool FirstUse()
		{
			FRL5Residency& Residency = *Fixture.Residency;
			Residency.KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD}, nullptr, Mesh.Mesh.Get());
			FRL5SharedRigsTestSeam::EndFrame(Residency, Now, FrameEnd.GetPtrOrNull());
			FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
			Fixture.Held->Release([](int32) { return EStatus::Done; });
			EndFrames();
			Shared = Fixture.GetRig().Rig;
			return Shared.IsValid();
		}

		// LOD reported, its arrival's fetch landed Done, and the frame ends behind it.
		void Arrive(int32 LOD)
		{
			Fixture.Residency->KeepAlive(FRL5MeshLOD{LOD});
			FRL5SharedRigsTestSeam::WaitForTheIssue(*Fixture.Residency);
			Fixture.Held->Release([](int32) { return EStatus::Done; });
			EndFrames();
		}

		void EndFrames()
		{
			Fixture.EndFrames(Now, FrameEnd.GetPtrOrNull());
		}

		// A copy of the mesh's holder on the rig.
		FRL5PublishedMapping Holder() const
		{
			return Shared->GetMapping(*Mesh.Mesh, ERL5NameCheck::Skip);
		}

		// Whether the rig was made as the fixture's representation asks: under Compiled every unit restored, none refused, no
		// fallback to Source; under Source none restored.
		bool IsMadeAsAsked() const
		{
			const rl5::Stats Units = Shared.IsValid() ? Shared->GetRigLogic().GetStats() : rl5::Stats{};
			if (Fixture.Representation == rl5::UnitRepresentation::Source)
			{
				return Units.numUnits > 0u && Units.numRestoredUnits == 0u;
			}
			return Units.numUnits > 0u && Units.numRestoredUnits == Units.numUnits && Units.numRefusedUnits == 0u
				&& FRL5SharedRigsTestSeam::GetStepRecord(*Fixture.Residency).NumSourceFallbacks == 0u
				&& FRL5SharedRigsTestSeam::GetRepresentation(*Fixture.Residency) == rl5::UnitRepresentation::Compiled;
		}

		TArray<int32> Reads() const
		{
			return ReadsIntoEachOf(*Fixture.Held, Extents);
		}

		// Whether the reads issued behind Ahead, a Reads taken earlier, reach units the names are read from alone, a mesh
		// channels unit among them: a read counts whatever its answer, so a unit read again is read behind Ahead.
		bool ReadsTheNamesUnitsAloneSince(TConstArrayView<int32> Ahead) const
		{
			const TArray<int32> Behind = Reads();
			bool bTheNamesUnitsAlone = true;
			bool bAMeshChannelsUnit = false;
			for (int32 Index = 0; Index < Extents.Num(); ++Index)
			{
				FUnitState Unit;
				Unit.Type = Extents[Index].Entry.type;
				const bool bRead = Behind[Index] > Ahead[Index];
				bTheNamesUnitsAlone &= !bRead || IsReadByTheNames(Unit);
				bAMeshChannelsUnit |= bRead && Unit.Type == dna3::units::meshBlendShapeChannelMapping;
			}
			return bTheNamesUnitsAlone && bAMeshChannelsUnit;
		}

		const double Now = 100.0;
		FAnimNodeFixture Mesh;
		// The composed character's; none for the authored rig.
		n2io::PersistentId Composition;
		URL5SharedRigs* Rigs = nullptr;
		FHeldResidency Fixture;
		TOptional<FRL5FrameEnd> FrameEnd;
		TSharedPtr<FRL5SharedRig> Shared;
		// Of the rig's image, in the index's order.
		TArray<FUnitExtent> Extents;
	};

	// Over On, built, its mesh given its record, Second - a mesh of the same skeleton on another asset of On's image - given
	// its record through Tamper with its last Cut bytes dropped, and On's first use made from the first record alone,
	// reading no names. Whether each step held, each a test of What.
	inline bool MakeTheRigBesideARefusedRecord(FAutomationTestBase& Test, const FString& What, FClaimedMeshRig& On, FAnimNodeFixture& Second, TFunctionRef<void(TArrayView<uint8>)> Tamper, int32 Cut = 0)
	{
		const TCHAR* const Unprefixed[] = {TEXT("")};
		Second.BuildSkeletalMesh(Unprefixed);
		const bool bRecords = Second.BuildAsset(Test, On.Mesh.Rig.Image, n2io::PersistentId(), true) && GiveTheMeshItsCookedRecord(*On.Mesh.Mesh, [](TArrayView<uint8>) {})
			&& GiveTheMeshItsCookedRecord(*Second.Mesh, Tamper, Cut);
		return Test.TestTrue(*FString::Printf(TEXT("%s: the first mesh carries its record and the second the refused one"), *What), bRecords)
			&& Test.TestTrue(*FString::Printf(TEXT("%s: the first use makes its rig from the record, reading no names, as its representation asks"), *What),
				On.FirstUse() && FRL5SharedRigsTestSeam::GetNames(*On.Shared) == nullptr && On.IsMadeAsAsked());
	}

	// Second's holder asked for on On's rig and the frame ends behind it: the pass that parses its record, then the one
	// fetch of the names' units, held. Whether that one fetch is out.
	inline bool AskTheHolderOfARefusedRecord(FClaimedMeshRig& On, const USkeletalMesh& Second)
	{
		FRL5Residency& Residency = *On.Fixture.Residency;
		const uint32 NumFetches = FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumFetches;
		On.Shared->GetMapping(Second, ERL5NameCheck::Skip);
		On.EndFrames();
		return Residency.HasTaskInFlight() && On.Fixture.Held->NumHeld() > 0 && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumFetches == NumFetches + 1u;
	}

	// The record of another form.
	inline void ChangeTheForm(TArrayView<uint8> Record)
	{
		Record[0] = static_cast<uint8>(FRL5MeshNames::CookedForm + 1);
	}
}

// A first use whose one claimed mesh carries its cooked names record, and the arrival of LOD 0 behind it, read no names
// and no read reaches a unit of the mesh channels, under Source and under Compiled: the first use fetches the units of its
// twin - the same history over the mesh carrying no record, which reads the names once and those units with them - less
// those units, the arrival reads no unit the walk read before, and the holder is mapped by its record. The same over a
// composed character under its LOD map, the mesh of its composing and member rigs.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAMeshsRecordReadsNoNames,
	"RigLogic5.RL5.Residency.AFirstUseAndAnArrivalOfAMeshCarryingItsRecordReadNoNamesAndNoMeshChannelsUnit",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAMeshsRecordReadsNoNames::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	// The member's objects at its chunk stating every LOD: the window of the coarsest LOD holds its names' units.
	const FComposedRig Composed = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member, FComposedRig::NumMemberLODs - 1u);
	if (!Composed.Image.IsValid())
	{
		return false;
	}
	const FComposedRig* const Characters[] = {nullptr, &Composed};
	for (int32 Case = 0; Case < 4; ++Case)
	{
		const FComposedRig* const Of = Characters[Case / 2];
		const rl5::UnitRepresentation Representation = Case % 2 == 0 ? rl5::UnitRepresentation::Source : rl5::UnitRepresentation::Compiled;
		const FString Under = FString::Printf(TEXT("%s, %s"), Of != nullptr ? TEXT("composed") : TEXT("one rig"), Representation == rl5::UnitRepresentation::Source ? TEXT("Source") : TEXT("Compiled"));
		FClaimedMeshRig Twin;
		FClaimedMeshRig Recorded;
		Twin.Fixture.Representation = Representation;
		Recorded.Fixture.Representation = Representation;
		if (!Twin.Build(*this, 2u, Of) || !Recorded.Build(*this, 2u, Of)
			|| !TestTrue(*FString::Printf(TEXT("%s: the mesh carries its cooked record"), *Under), GiveTheMeshItsCookedRecord(*Recorded.Mesh.Mesh, [](TArrayView<uint8>) {})))
		{
			return false;
		}
		const bool bMade = Twin.FirstUse() && Recorded.FirstUse();
		const FRL5Residency::FStepRecord TwinFirstUse = FRL5SharedRigsTestSeam::GetStepRecord(*Twin.Fixture.Residency);
		const FRL5Residency::FStepRecord FirstUse = FRL5SharedRigsTestSeam::GetStepRecord(*Recorded.Fixture.Residency);
		const int32 NumTwinPairs = NumMeshChannelsUnitsRead(Twin.Extents, Twin.Reads());
		const FRL5PublishedMapping Holder = bMade ? Recorded.Holder() : FRL5PublishedMapping();
		TestTrue(*FString::Printf(TEXT("%s: both first uses make their rigs; the twin reads the names once, the record's first use none, in no time"), *Under),
			bMade && TwinFirstUse.NumNamesReads == 1u && FirstUse.NumFirstUses == 1u && FirstUse.NumNamesReads == 0u && FirstUse.NamesSeconds == 0.0);
		TestTrue(*FString::Printf(TEXT("%s: no read reaches a mesh channels unit; the twin reads some, and the first use fetches the twin's units less those"), *Under),
			NumMeshChannelsUnitsRead(Recorded.Extents, Recorded.Reads()) == 0 && NumTwinPairs > 0 && FirstUse.NumUnitsFetched + static_cast<uint32>(NumTwinPairs) == TwinFirstUse.NumUnitsFetched);
		TestTrue(*FString::Printf(TEXT("%s: the holder is mapped by its accepted record"), *Under),
			bMade && Holder.Mapping.IsValid() && Holder.Record.IsSet() && Holder.Record->HasValue() && !Holder.bNoNames && IsTheTwinOfCreate(*Recorded.Shared, Holder));
		TestTrue(*FString::Printf(TEXT("%s: both rigs are made as asked: under Compiled every unit restored, none refused, no fallback to Source; under Source none restored"), *Under),
			bMade && Twin.IsMadeAsAsked() && Recorded.IsMadeAsAsked());
		if (!bMade)
		{
			continue;
		}
		const TArray<int32> Ahead = Recorded.Reads();
		Recorded.Arrive(0);
		const TArray<int32> Behind = Recorded.Reads();
		bool bNoUnitReadAgain = true;
		for (int32 Index = 0; Index < Behind.Num(); ++Index)
		{
			bNoUnitReadAgain &= Behind[Index] <= 1 && (Ahead[Index] == 0 || Behind[Index] == Ahead[Index]);
		}
		const FRL5Residency::FStepRecord Arrived = FRL5SharedRigsTestSeam::GetStepRecord(*Recorded.Fixture.Residency);
		TestTrue(*FString::Printf(TEXT("%s: the arrival of LOD 0 publishes into the same rig, reading no names, in no time"), *Under),
			Arrived.NumPublishes == FirstUse.NumPublishes + 1u && Recorded.Fixture.GetRig().Rig == Recorded.Shared && Recorded.Shared->GetFirstLOD().Value == 0u
			&& Arrived.NumNamesReads == 0u && Arrived.NamesSeconds == 0.0);
		TestTrue(*FString::Printf(TEXT("%s: over the walk no unit is read twice, and no read reaches a mesh channels unit"), *Under),
			bNoUnitReadAgain && NumMeshChannelsUnitsRead(Recorded.Extents, Behind) == 0);
		TestTrue(*FString::Printf(TEXT("%s: behind the arrival the holder is mapped anew by its record"), *Under), IsTheTwinOfCreate(*Recorded.Shared, Recorded.Holder()));
		TestTrue(*FString::Printf(TEXT("%s: behind the arrival the rig is made as asked"), *Under), Recorded.IsMadeAsAsked());
	}
	return true;
}

// The fetch a residency issues again behind the retry delay asks the units the failed fetch asked, unit for unit, with
// nothing reported between them but what the failed one was issued for: a first use under Compiled of a mesh carrying its
// cooked names record reads no mesh channels unit in either fetch, the names its record maps not read.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAFirstUseFetchIssuedAgainAsksWhatTheFailedOneAsked,
	"RigLogic5.RL5.Residency.AFirstUsesFetchIssuedAgainBehindTheRetryDelayAsksTheUnitsTheFailedOneAskedAndNoNamesARecordMaps",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAFirstUseFetchIssuedAgainAsksWhatTheFailedOneAsked::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FClaimedMeshRig On;
	On.Fixture.Representation = rl5::UnitRepresentation::Compiled;
	if (!On.Build(*this, 2u) || !TestTrue(TEXT("the mesh carries its cooked record"), GiveTheMeshItsCookedRecord(*On.Mesh.Mesh, [](TArrayView<uint8>) {})))
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	const auto ReportTheCoarsestLOD = [&On, &Residency](double NowSeconds)
	{
		Residency.KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD}, nullptr, On.Mesh.Mesh.Get());
		FRL5SharedRigsTestSeam::EndFrame(Residency, NowSeconds, On.FrameEnd.GetPtrOrNull());
		FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	};
	ReportTheCoarsestLOD(On.Now);
	const TArray<bool> Failed = UnitsHeldBy(Held, On.Extents);
	Held.Release([](int32) { return EStatus::Failed; });
	On.Fixture.EndFrames(On.Now, On.FrameEnd.GetPtrOrNull());
	TestTrue(TEXT("the first use's fetch fails: no rig"), Failed.Contains(true) && !Residency.GetRig().Rig.IsValid() && !Residency.HasTaskInFlight());
	const double Retry = On.Now + On.Fixture.RetryDelay;
	ReportTheCoarsestLOD(Retry);
	const TArray<bool> Again = UnitsHeldBy(Held, On.Extents);
	Held.Release([](int32) { return EStatus::Done; });
	On.Fixture.EndFrames(Retry, On.FrameEnd.GetPtrOrNull());
	bool bNoMeshChannelsUnit = true;
	int32 NumMeshChannelsUnits = 0;
	for (int32 Index = 0; Index < On.Extents.Num(); ++Index)
	{
		const bool bMeshChannels = On.Extents[Index].Entry.type == dna3::units::meshBlendShapeChannelMapping;
		bNoMeshChannelsUnit &= !bMeshChannels || (!Failed[Index] && !Again[Index]);
		NumMeshChannelsUnits += bMeshChannels ? 1 : 0;
	}
	TestTrue(TEXT("behind the retry delay the fetch issued again asks the units the failed one asked, unit for unit, and neither asks a mesh channels unit, of which the image holds some"),
		Again == Failed && bNoMeshChannelsUnit && NumMeshChannelsUnits > 0);
	On.Shared = Residency.GetRig().Rig;
	TestTrue(TEXT("landed, it makes the rig, reading no names, every unit restored"),
		On.Shared.IsValid() && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumNamesReads == 0u && On.IsMadeAsAsked());
	return true;
}

// The fetch of a finer LOD a residency issues again behind the retry delay asks the units the failed fetch asked, unit
// for unit, no Singleton among them.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnArrivalFetchIssuedAgainAsksWhatTheFailedOneAsked,
	"RigLogic5.RL5.Residency.AnArrivalsFetchIssuedAgainBehindTheRetryDelayAsksTheUnitsTheFailedOneAskedAndNoSingleton",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnArrivalFetchIssuedAgainAsksWhatTheFailedOneAsked::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FCoarseRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of a finer LOD's units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	const TConstArrayView<uint8> Bytes = On.Authored.Image->GetBytes();
	const TArray<FUnitExtent> Extents = ExtentsOf(Bytes);
	const TArray<bool> Singletons = SingletonsOfTheRigsSet(Bytes);
	On.KeepTheFinestLODAlive();
	const TArray<bool> Failed = UnitsHeldBy(Held, Extents);
	Held.Release([](int32) { return EStatus::Failed; });
	const bool bMissed = Residency.HasTaskInFlight() && On.Fixture.TaskEnds() && FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull()) && !Residency.HasTaskInFlight();
	TestTrue(TEXT("the arrival's fetch fails: the rig stands from LOD 1"), bMissed && Failed.Contains(true) && On.Shared->GetFirstLOD().Value == 1u);
	const double Retry = On.Now + On.Fixture.RetryDelay + 1.0;
	On.KeepAlive();
	const bool bIssuedAgain = FRL5SharedRigsTestSeam::EndFrame(Residency, Retry, On.FrameEnd.GetPtrOrNull());
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	const TArray<bool> Again = UnitsHeldBy(Held, Extents);
	Held.Release([](int32) { return EStatus::Done; });
	On.EndFrames(Retry);
	bool bNoSingleton = true;
	for (int32 Index = 0; Index < Extents.Num(); ++Index)
	{
		bNoSingleton &= !Singletons[Index] || (!Failed[Index] && !Again[Index]);
	}
	TestTrue(TEXT("behind the retry delay the fetch issued again asks the units the failed one asked, unit for unit, and neither asks a Singleton"),
		bIssuedAgain && Again == Failed && bNoSingleton);
	TestTrue(TEXT("landed, LOD 0 arrives into the same rig"), On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u);
	return true;
}

// The fetch of a finer LOD a residency issues again behind the retry delay, under Compiled, over a rig made from the cooked
// names record of its one mesh, asks the units the failed fetch asked, unit for unit, and neither asks a mesh channels unit:
// the names the record maps are not read.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnArrivalFetchIssuedAgainReadsNoNamesARecordMaps,
	"RigLogic5.RL5.Residency.AnArrivalsFetchIssuedAgainOverARigARecordMapsAsksTheUnitsTheFailedOneAskedAndNoNames",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnArrivalFetchIssuedAgainReadsNoNamesARecordMaps::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FClaimedMeshRig On;
	On.Fixture.Representation = rl5::UnitRepresentation::Compiled;
	On.Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	// Every object stored at LOD 0, the coarsest LOD holding none: the arrival has units of its own to fetch.
	if (!TestNotNull(TEXT("the shared rigs"), On.Rigs) || !On.Mesh.BuildMesh(*this, true, 2u, 0u) || !On.Stream(*this, On.Served(*this, On.Mesh.Rig.Image))
		|| !TestTrue(TEXT("the mesh carries its cooked record"), GiveTheMeshItsCookedRecord(*On.Mesh.Mesh, [](TArrayView<uint8>) {}))
		|| !TestTrue(TEXT("the first use makes the rig at LOD 1 from the record, reading no names"), On.FirstUse() && On.Shared->GetFirstLOD().Value == 1u && FRL5SharedRigsTestSeam::GetNames(*On.Shared) == nullptr))
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of a finer LOD's units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	Residency.KeepAlive(FRL5MeshLOD{0});
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	const TArray<bool> Failed = UnitsHeldBy(Held, On.Extents);
	// A fetch that asks nothing fails nothing: the pin stands on a fetch that asked.
	if (!TestTrue(TEXT("the arrival's fetch asks a unit"), Failed.Contains(true)))
	{
		return false;
	}
	Held.Release([](int32) { return EStatus::Failed; });
	On.EndFrames();
	TestTrue(TEXT("the arrival's fetch fails: the rig stands from LOD 1"), Failed.Contains(true) && !Residency.HasTaskInFlight() && On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 1u);
	const double Retry = On.Now + On.Fixture.RetryDelay + 1.0;
	Residency.KeepAlive(FRL5MeshLOD{0});
	const bool bIssuedAgain = FRL5SharedRigsTestSeam::EndFrame(Residency, Retry, On.FrameEnd.GetPtrOrNull());
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	const TArray<bool> Again = UnitsHeldBy(Held, On.Extents);
	Held.Release([](int32) { return EStatus::Done; });
	On.Fixture.EndFrames(Retry, On.FrameEnd.GetPtrOrNull());
	bool bNoMeshChannelsUnit = true;
	int32 NumMeshChannelsUnits = 0;
	for (int32 Index = 0; Index < On.Extents.Num(); ++Index)
	{
		const bool bMeshChannels = On.Extents[Index].Entry.type == dna3::units::meshBlendShapeChannelMapping;
		bNoMeshChannelsUnit &= !bMeshChannels || (!Failed[Index] && !Again[Index]);
		NumMeshChannelsUnits += bMeshChannels ? 1 : 0;
	}
	TestTrue(TEXT("behind the retry delay the fetch issued again asks the units the failed one asked, unit for unit, and neither asks a mesh channels unit, of which the image holds some"),
		bIssuedAgain && Again == Failed && bNoMeshChannelsUnit && NumMeshChannelsUnits > 0);
	const FRL5PublishedMapping Recorded = On.Holder();
	TestTrue(TEXT("landed, LOD 0 arrives into the same rig, reading no names, every unit restored, the holder mapped anew by its record"),
		On.Fixture.GetRig().Rig == On.Shared && On.Shared->GetFirstLOD().Value == 0u && FRL5SharedRigsTestSeam::GetNames(*On.Shared) == nullptr
		&& FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumNamesReads == 0u && On.IsMadeAsAsked()
		&& Recorded.Record.IsSet() && Recorded.Record->HasValue() && IsTheTwinOfCreate(*On.Shared, Recorded));
	return true;
}

// The fetch of the names' units a pass Map issues again behind the retry delay, under Compiled, for a mesh bound behind
// the first use whose record is refused, beside the mesh the rig was made for, mapped by its record, asks the units the
// failed fetch asked, unit for unit, every one of them a unit the names are read from. A pass Map whose holders' records
// all map them reads no names and fetches nothing, so it has no fetch to issue again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAMapPassFetchIssuedAgainAsksWhatTheFailedOneAsked,
	"RigLogic5.RL5.Residency.AMapPassesNamesFetchIssuedAgainAsksTheUnitsTheFailedOneAskedAndTheMeshARecordMapsKeepsIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAMapPassFetchIssuedAgainAsksWhatTheFailedOneAsked::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FClaimedMeshRig On;
	On.Fixture.Representation = rl5::UnitRepresentation::Compiled;
	FAnimNodeFixture Second;
	if (!On.Build(*this) || !MakeTheRigBesideARefusedRecord(*this, TEXT("another form"), On, Second, ChangeTheForm)
		|| !TestTrue(TEXT("the second mesh's holder issues one fetch"), AskTheHolderOfARefusedRecord(On, *Second.Mesh)))
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of the rig's names' units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	const TArray<bool> Failed = UnitsHeldBy(Held, On.Extents);
	Held.Release([](int32) { return EStatus::Failed; });
	On.EndFrames();
	TestTrue(TEXT("the pass's fetch fails: no names read"), Failed.Contains(true) && !Residency.HasTaskInFlight() && FRL5SharedRigsTestSeam::GetNames(*On.Shared) == nullptr);
	const double Retry = On.Now + On.Fixture.RetryDelay + 1.0;
	Residency.KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	On.Fixture.EndFrames(Retry, On.FrameEnd.GetPtrOrNull());
	const bool bIssuedAgain = Residency.HasTaskInFlight() && Held.NumHeld() > 0;
	const TArray<bool> Again = UnitsHeldBy(Held, On.Extents);
	Held.Release([](int32) { return EStatus::Done; });
	On.Fixture.EndFrames(Retry, On.FrameEnd.GetPtrOrNull());
	bool bTheNamesUnitsAlone = true;
	bool bAMeshChannelsUnit = false;
	for (int32 Index = 0; Index < On.Extents.Num(); ++Index)
	{
		FUnitState Unit;
		Unit.Type = On.Extents[Index].Entry.type;
		bTheNamesUnitsAlone &= !Failed[Index] || IsReadByTheNames(Unit);
		bAMeshChannelsUnit |= Failed[Index] && Unit.Type == dna3::units::meshBlendShapeChannelMapping;
	}
	TestTrue(TEXT("behind the retry delay the fetch issued again asks the units the failed one asked, unit for unit, units the names are read from alone, a mesh channels unit among them"),
		bIssuedAgain && Again == Failed && bTheNamesUnitsAlone && bAMeshChannelsUnit);
	const FRL5PublishedMapping Refused = On.Shared->GetMapping(*Second.Mesh, ERL5NameCheck::Skip);
	const FRL5PublishedMapping Recorded = On.Holder();
	TestTrue(TEXT("landed, the names map the second mesh, its refusal kept, and the first mesh stays mapped by its record"),
		FRL5SharedRigsTestSeam::GetNames(*On.Shared) != nullptr && Refused.Record.IsSet() && Refused.Record->HasError() && IsTheTwinOfCreate(*On.Shared, Refused)
		&& Recorded.Record.IsSet() && Recorded.Record->HasValue() && IsTheTwinOfCreate(*On.Shared, Recorded));
	return true;
}

// The names fetch a pass Map issued for a mesh whose record is refused misses, and the mesh is collected ahead of the
// retry; the mesh the rig was made for keeps the coarsest LOD in use. The frame ends past the retry delay find no holder
// unmapped and fetch nothing; behind them the residency is quiet and lists no retry, the miss standing with nothing to
// fetch again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyANamesMissWhoseMeshIsCollectedRests,
	"RigLogic5.RL5.Residency.AMissedNamesFetchWhoseMeshIsCollectedListsNoRetryAndItsResidencyRestsPastTheRetryDelay",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyANamesMissWhoseMeshIsCollectedRests::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FClaimedMeshRig On;
	On.Fixture.Representation = rl5::UnitRepresentation::Compiled;
	FAnimNodeFixture Second;
	if (!On.Build(*this) || !MakeTheRigBesideARefusedRecord(*this, TEXT("another form"), On, Second, ChangeTheForm)
		|| !TestTrue(TEXT("the second mesh's holder issues one fetch"), AskTheHolderOfARefusedRecord(On, *Second.Mesh)))
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of the rig's names' units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	FRL5Residency& Residency = *On.Fixture.Residency;
	FHeldByteSource& Held = *On.Fixture.Held;
	Held.Release([](int32) { return EStatus::Failed; });
	On.EndFrames();
	if (!TestTrue(TEXT("premise: the pass's fetch fails, no names read, nothing in flight"), !Residency.HasTaskInFlight() && FRL5SharedRigsTestSeam::GetNames(*On.Shared) == nullptr))
	{
		return false;
	}
	Second.Mesh.Reset();
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	// As the subsystem's purge behind a collection runs it.
	Residency.Purge();
	if (!TestEqual(TEXT("premise: the second mesh's holder is purged, the first's stands"), FRL5SharedRigsTestSeam::GetNumLiveHolders(*On.Shared), 1))
	{
		return false;
	}
	const double Retry = On.Now + On.Fixture.RetryDelay + 1.0;
	const int32 NumFlushes = Held.NumFlushes;
	Residency.KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	On.Fixture.EndFrames(Retry, On.FrameEnd.GetPtrOrNull());
	TestTrue(TEXT("the frame ends past the retry delay, the coarsest LOD in use, find no holder unmapped and fetch nothing"),
		Held.NumFlushes == NumFlushes && !Residency.HasTaskInFlight() && FRL5SharedRigsTestSeam::GetFinestLODAlive(Residency) == FRL5Residency::CoarsestLOD);
	TestTrue(TEXT("behind them the residency is quiet and its miss lists no retry: no frame end lists it"),
		FRL5SharedRigsTestSeam::IsQuiet(Residency, Retry) && FRL5SharedRigsTestSeam::GetNextRetrySeconds(Residency) == TNumericLimits<double>::Max());
	return true;
}

// The mapping a residency publishes from a mesh's cooked record is, table for table, the one Create makes on the same rig
// from Resolve over the names of the whole image, at the first use's LOD and behind the arrival of LOD 0; the same over a
// composed character under its LOD map, the names read under its composition.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyARecordsMappingIsResolves,
	"RigLogic5.RL5.Residency.TheMappingPublishedFromAMeshsRecordIsTheMappingResolveMakesOfTheImagesNames",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyARecordsMappingIsResolves::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	const FComposedRig Composed = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
	if (!Composed.Image.IsValid())
	{
		return false;
	}
	for (const FComposedRig* const Of : {static_cast<const FComposedRig*>(nullptr), &Composed})
	{
		const TCHAR* const What = Of != nullptr ? TEXT("composed") : TEXT("one rig");
		FClaimedMeshRig On;
		if (!On.Build(*this, 2u, Of) || !TestTrue(*FString::Printf(TEXT("%s: the mesh carries its cooked record"), What), GiveTheMeshItsCookedRecord(*On.Mesh.Mesh, [](TArrayView<uint8>) {}))
			|| !TestTrue(*FString::Printf(TEXT("%s: the first use makes its rig, every unit restored"), What), On.FirstUse() && On.IsMadeAsAsked()))
		{
			return false;
		}
		const uint32 NumLODs = static_cast<uint32>(On.Shared->GetRigLogic().GetLibraryRig().lods().length());
		const FDNA3Image& Whole = *(Of != nullptr ? Of->Image : On.Mesh.Rig.Image);
		const auto IsResolves = [&On, &Whole]()
		{
			const FRL5PublishedMapping Holder = On.Holder();
			return Holder.Record.IsSet() && Holder.Record->HasValue() && FRL5SharedRigsTestSeam::GetNames(*On.Shared) == nullptr
				&& IsMappedAsResolveMapsTheWholeImage(*On.Shared, Whole, On.Composition, *On.Mesh.Mesh);
		};
		TestTrue(*FString::Printf(TEXT("%s: from the first use's LOD: the record's mapping, the rig holding no names, is Resolve's"), What), On.Shared->GetFirstLOD().Value == NumLODs - 1u && IsResolves());
		On.Arrive(0);
		TestTrue(*FString::Printf(TEXT("%s: behind the arrival of LOD 0: the record's mapping is Resolve's"), What), On.Shared->GetFirstLOD().Value == 0u && IsResolves());
	}
	return true;
}

// Over a rig made from an accepted record alone, so holding no names, a second mesh of the rig whose record is refused -
// another form, another rig key, another mesh key, cut short - is mapped by the image's names, under Source and Compiled:
// the pass that parses the record logs one line naming the refusal, the pass behind it issues one fetch reading the
// names' units alone, reads the names once and maps the mesh, table for table, as Create from Resolve over the whole
// image's names maps it, the holder keeping the exact refusal.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyARefusedRecordFallsBackToTheNames,
	"RigLogic5.RL5.Residency.AMeshWhoseRecordIsRefusedIsMappedByTheNamesOneFetchOfTheirUnitsBehindOneLineNamingTheRefusal",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyARefusedRecordFallsBackToTheNames::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	struct FRefused
	{
		ERL5RecordRefusal Refusal;
		// Into the record: the form byte, a byte of the rig key, a byte of the mesh key.
		int32 Byte;
		int32 Cut;
	};
	const FRefused Refusals[] = {{ERL5RecordRefusal::Form, 0, 0}, {ERL5RecordRefusal::RigKey, 1, 0}, {ERL5RecordRefusal::MeshKey, 9, 0}, {ERL5RecordRefusal::Malformed, INDEX_NONE, 1}};
	for (const rl5::UnitRepresentation Representation : {rl5::UnitRepresentation::Source, rl5::UnitRepresentation::Compiled})
	{
		for (const FRefused& Refused : Refusals)
		{
			const FString What = FString::Printf(TEXT("%s, %s"), Representation == rl5::UnitRepresentation::Source ? TEXT("Source") : TEXT("Compiled"), UE::RL5Module::Private::DescribeRecordRefusal(Refused.Refusal));
			FClaimedMeshRig On;
			On.Fixture.Representation = Representation;
			FAnimNodeFixture Second;
			const int32 Byte = Refused.Byte;
			const auto Tamper = [Byte](TArrayView<uint8> Record)
			{
				if (Byte == 0)
				{
					ChangeTheForm(Record);
				}
				else if (Byte != INDEX_NONE)
				{
					Record[Byte] = static_cast<uint8>(Record[Byte] ^ 1u);
				}
			};
			if (!On.Build(*this) || !MakeTheRigBesideARefusedRecord(*this, What, On, Second, Tamper, Refused.Cut))
			{
				return false;
			}
			FRL5Residency& Residency = *On.Fixture.Residency;
			const FRL5Residency::FStepRecord Ahead = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
			const TArray<int32> ReadsAhead = On.Reads();
			FLoggedLines Logged(TEXT(" on held: "));
			const bool bIssued = AskTheHolderOfARefusedRecord(On, *Second.Mesh);
			TestTrue(*FString::Printf(TEXT("%s: one fetch is issued, reading the names' units alone, a mesh channels unit among them"), *What),
				bIssued && On.ReadsTheNamesUnitsAloneSince(ReadsAhead));
			On.Fixture.Held->Release([](int32) { return EStatus::Done; });
			On.EndFrames();
			const FString Line = FString::Printf(TEXT("%s on held: %s: the rig's names map the mesh"), *Second.Mesh->GetPathName(), UE::RL5Module::Private::DescribeRecordRefusal(Refused.Refusal));
			TestTrue(*FString::Printf(TEXT("%s: one line names the mesh and the refusal"), *What), Logged.Lines.Num() == 1 && Logged.Lines[0] == Line);
			const FRL5PublishedMapping Holder = On.Shared->GetMapping(*Second.Mesh, ERL5NameCheck::Skip);
			const FRL5Residency::FStepRecord Behind = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
			TestTrue(*FString::Printf(TEXT("%s: the holder keeps the exact refusal, the rig reads its names once and no other fetch is issued"), *What),
				Holder.Record.IsSet() && Holder.Record->HasError() && Holder.Record->GetError() == Refused.Refusal && !Holder.bNoNames
				&& FRL5SharedRigsTestSeam::GetNames(*On.Shared) != nullptr && Behind.NumNamesReads == Ahead.NumNamesReads + 1u && Behind.NumFetches == Ahead.NumFetches + 1u);
			TestTrue(*FString::Printf(TEXT("%s: the mesh is mapped, table for table, as Create from Resolve over the whole image's names maps it"), *What),
				IsMappedAsResolveMapsTheWholeImage(*On.Shared, *On.Mesh.Rig.Image, n2io::PersistentId(), *Second.Mesh));
		}
	}
	return true;
}

// A residency over an image that holds no bytes of the mesh channels units - the stored layout of a cook of compiled units
// whose filter leaves the pairs out, streamed from it -, a mesh carrying no record claimed at its first use: the rig reads
// no names, the holder is not driven, one Error names the mesh and why, and the arrival of LOD 0 behind it publishes,
// reading no names and leaving the holder undriven.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnImageHoldingNoNamesDrivesNoMeshWithoutARecord,
	"RigLogic5.RL5.Residency.OverAnImageHoldingNoMeshChannelsUnitAMeshWithNoRecordIsNotDrivenInOneErrorAndNoNamesAreRead",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnImageHoldingNoNamesDrivesNoMeshWithoutARecord::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FAnimNodeFixture Mesh;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Mesh.BuildMesh(*this, true, 2u))
	{
		return false;
	}
	const FRL5Configuration Configuration = FRL5Configuration(n2io::PersistentId(), nullptr);
	const TSharedPtr<FDNA3Image> Image = StreamedWithNoMeshChannelsBytes(*this, *Mesh.Rig.Image, Configuration);
	const TOptional<FRL5FrameEnd> FrameEnd = FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs);
	if (!Image.IsValid() || !TestTrue(TEXT("a frame end is made"), FrameEnd.IsSet()))
	{
		return false;
	}
	const TSharedRef<FRL5Residency> Residency = FRL5Residency::Create(Image.ToSharedRef(), Configuration, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never, rl5::UnitRepresentation::Source, TEXT("held"));
	const FString Line = FString::Printf(TEXT("%s on held: the mesh is not driven, the nodes on it pass the pose through: %s, and the image does not hold every unit the names are read from"),
		*Mesh.Mesh->GetPathName(), UE::RL5Module::Private::DescribeRecordRefusal(ERL5RecordRefusal::NoRecord));
	AddExpectedErrorPlain(Line, EAutomationExpectedErrorFlags::Contains, 1);
	const double Now = 100.0;
	const auto EndFrames = [&Residency, &FrameEnd](double NowSeconds)
	{
		FFrameEndPump Pump;
		do
		{
			Residency->WaitForTask();
		}
		while (Pump.GoesOn(FRL5SharedRigsTestSeam::EndFrame(*Residency, NowSeconds, FrameEnd.GetPtrOrNull())));
	};
	Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD}, nullptr, Mesh.Mesh.Get());
	EndFrames(Now);
	const TSharedPtr<FRL5SharedRig> Shared = Residency->GetRig().Rig;
	const FRL5PublishedMapping Holder = Shared.IsValid() ? Shared->GetMapping(*Mesh.Mesh, ERL5NameCheck::Skip) : FRL5PublishedMapping();
	const FRL5Residency::FStepRecord FirstUse = FRL5SharedRigsTestSeam::GetStepRecord(*Residency);
	TestTrue(TEXT("the rig stands, holding no names, none read"), Shared.IsValid() && FRL5SharedRigsTestSeam::GetNames(*Shared) == nullptr && FirstUse.NumNamesReads == 0u);
	TestTrue(TEXT("the holder is not driven: no mapping, NoRecord kept"), Shared.IsValid() && Holder.bNoNames && !Holder.Mapping.IsValid() && Holder.Record.IsSet() && Holder.Record->HasError()
		&& Holder.Record->GetError() == ERL5RecordRefusal::NoRecord);
	Residency->KeepAlive(FRL5MeshLOD{0});
	EndFrames(Now);
	TestTrue(TEXT("the arrival of LOD 0 publishes, its fetch landed whole: the same rig stands from LOD 0, no names read, the holder still not driven"),
		Shared.IsValid() && Residency->GetRig().Rig == Shared && Shared->GetFirstLOD().Value == 0u && FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumNamesReads == 0u
		&& Shared->GetMapping(*Mesh.Mesh, ERL5NameCheck::Skip).bNoNames && !Shared->GetMapping(*Mesh.Mesh, ERL5NameCheck::Skip).Mapping.IsValid());
	return true;
}

// The same image, its fetches issued on a worker as a cooked game's are: each first use's issue walks the names' units
// and the residency takes its verdict with the rig, so the mesh is not driven, in one Error, at the first use, behind the
// arrival of LOD 0, and at the second first use behind the rig's eviction, in a second Error; one walk a first use, each
// on its issue, and every issue off the game thread.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyTheNamesVerdictIsEachFirstUsesIssues,
	"RigLogic5.RL5.Residency.OverAnImageHoldingNoMeshChannelsUnitEachFirstUsesIssueOnAWorkerWalksTheNamesUnitsAndItsRigTakesTheVerdict",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyTheNamesVerdictIsEachFirstUsesIssues::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	if (LowLevelTasks::FScheduler::Get().GetNumWorkers() == 0u)
	{
		AddWarning(TEXT("skipped: the task scheduler has no worker, so an issue launched for a worker runs on the thread that launches it"));
		return true;
	}
	FAnimNodeFixture Mesh;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Mesh.BuildMesh(*this, true, 2u))
	{
		return false;
	}
	const FRL5Configuration Configuration = FRL5Configuration(n2io::PersistentId(), nullptr);
	const TSharedPtr<FDNA3Image> Image = StreamedWithNoMeshChannelsBytes(*this, *Mesh.Rig.Image, Configuration);
	const TOptional<FRL5FrameEnd> FrameEnd = FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs);
	if (!Image.IsValid() || !TestTrue(TEXT("a frame end is made"), FrameEnd.IsSet()))
	{
		return false;
	}
	const TSharedRef<FRL5Residency> Residency = FRL5Residency::Create(Image.ToSharedRef(), Configuration, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never, rl5::UnitRepresentation::Source, TEXT("held"));
	FRL5SharedRigsTestSeam::IssueOnAWorker(*Residency);
	const FString Line = FString::Printf(TEXT("%s on held: the mesh is not driven, the nodes on it pass the pose through: %s, and the image does not hold every unit the names are read from"),
		*Mesh.Mesh->GetPathName(), UE::RL5Module::Private::DescribeRecordRefusal(ERL5RecordRefusal::NoRecord));
	AddExpectedErrorPlain(Line, EAutomationExpectedErrorFlags::Contains, 2);
	// The issue polled for ahead of the wait for the task, which may run a task not started on the game thread.
	const auto EndFrames = [&Residency, &FrameEnd](double NowSeconds)
	{
		FFrameEndPump Pump;
		do
		{
			FRL5SharedRigsTestSeam::WaitForTheIssue(*Residency);
			Residency->WaitForTask();
		}
		while (Pump.GoesOn(FRL5SharedRigsTestSeam::EndFrame(*Residency, NowSeconds, FrameEnd.GetPtrOrNull())));
	};
	const auto IsNotDriven = [&Residency, &Mesh]()
	{
		const TSharedPtr<FRL5SharedRig> Shared = Residency->GetRig().Rig;
		const FRL5PublishedMapping Holder = Shared.IsValid() ? Shared->GetMapping(*Mesh.Mesh, ERL5NameCheck::Skip) : FRL5PublishedMapping();
		return Shared.IsValid() && FRL5SharedRigsTestSeam::GetNames(*Shared) == nullptr && Holder.bNoNames && !Holder.Mapping.IsValid() && Holder.Record.IsSet()
			&& Holder.Record->HasError() && Holder.Record->GetError() == ERL5RecordRefusal::NoRecord;
	};
	const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Residency);
	const auto EveryIssueWalkedOffTheGameThread = [&Record](uint32 NumFirstUses)
	{
		return Record.NumFirstUses == NumFirstUses && Record.NumNamesWalks == NumFirstUses && Record.NumIssuesOffTheGameThread == Record.NumFetches;
	};
	const double Now = 100.0;
	const double Lapsed = static_cast<double>(FMath::Max(FRL5Residency::GetEvictionDelaySeconds(), 0.0f)) + 1.0;
	Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD}, nullptr, Mesh.Mesh.Get());
	EndFrames(Now);
	TestTrue(*FString::Printf(TEXT("the first use: the holder is not driven; %u first uses, %u walks, %u of %u issues off the game thread"), Record.NumFirstUses, Record.NumNamesWalks,
		Record.NumIssuesOffTheGameThread, Record.NumFetches), IsNotDriven() && EveryIssueWalkedOffTheGameThread(1u));
	Residency->KeepAlive(FRL5MeshLOD{0});
	EndFrames(Now);
	TestTrue(TEXT("behind the arrival of LOD 0, published, the holder is still not driven and no walk is added"),
		Residency->GetRig().Rig.IsValid() && Residency->GetRig().Rig->GetFirstLOD().Value == 0u && IsNotDriven() && EveryIssueWalkedOffTheGameThread(1u));
	EndFrames(Now + Lapsed);
	const bool bEvicted = !Residency->GetRig().Rig.IsValid();
	Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD}, nullptr, Mesh.Mesh.Get());
	EndFrames(Now + 2.0 * Lapsed);
	return TestTrue(*FString::Printf(TEXT("evicted (%s), the second first use walks again and its holder is not driven; %u first uses, %u walks, %u of %u issues off the game thread"),
		bEvicted ? TEXT("yes") : TEXT("no"), Record.NumFirstUses, Record.NumNamesWalks, Record.NumIssuesOffTheGameThread, Record.NumFetches),
		bEvicted && IsNotDriven() && EveryIssueWalkedOffTheGameThread(2u));
}

// A mesh reported again while its first use's task is out is claimed again beside the task's claim, which the take maps: the
// claim reported last holds the last reference to its capture, which ends on the release's worker, never inside the take.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAClaimNoHolderTakesEndsOnTheReleasesWorker,
	"RigLogic5.RL5.Residency.AMeshReportedAgainWhileItsFirstUseIsOutHasItsSecondCaptureEndedOnTheReleasesWorker",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAClaimNoHolderTakesEndsOnTheReleasesWorker::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	if (LowLevelTasks::FScheduler::Get().GetNumWorkers() == 0u)
	{
		AddWarning(TEXT("skipped: the task scheduler has no worker, so the release's pipe runs the test's hold and every release inline on the thread that launches it"));
		return true;
	}
	FClaimedMeshRig On;
	if (!On.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	Residency.KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD}, nullptr, On.Mesh.Mesh.Get());
	FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull());
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	Residency.KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD}, nullptr, On.Mesh.Mesh.Get());
	const TArray<TWeakPtr<const FRL5MeshCapture>> Claimed = FRL5SharedRigsTestSeam::GetClaimedCaptures(Residency);
	if (!TestTrue(TEXT("the mesh reported again while its first use's task is out is claimed again"), Residency.HasFirstUseInFlight() && Claimed.Num() == 1 && Claimed[0].IsValid()))
	{
		return false;
	}
	// The release's pipe held by a launch of the test's: whatever the take hands it ends behind the hold.
	const TSharedRef<FEventRef> Hold = MakeShared<FEventRef>(EEventMode::ManualReset);
	FRL5Module::GetReleasePipe().Launch(UE_SOURCE_LOCATION, [Hold]() { (*Hold)->Wait(30000u); }, UE::Tasks::ETaskPriority::BackgroundHigh);
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	On.EndFrames();
	const bool bRigMade = On.Fixture.GetRig().Rig.IsValid();
	const bool bEndedInTheTake = !Claimed[0].IsValid();
	const int32 NumClaimedBehind = FRL5SharedRigsTestSeam::GetClaimedCaptures(Residency).Num();
	(*Hold)->Trigger();
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("the take makes the rig and keeps no claim"), bRigMade && NumClaimedBehind == 0);
	TestFalse(TEXT("the second claim's capture does not end inside the take, on the game thread"), bEndedInTheTake);
	TestFalse(TEXT("it ends on the release's worker"), Claimed[0].IsValid());
	return true;
}

// The fetch of the names' units a refused record turns to that fails is a miss, not a refusal: one warning, the holder
// neither mapped nor refused, no names read, nothing issued within the retry delay; behind it the fetch is issued again,
// reading the names' units alone, and landed it maps the mesh as Create maps it from Resolve over the whole image's names,
// the names read once. The landing ends the miss: a finer LOD reported launches its arrival inside the report, and that
// arrival's failed fetch logs its own warning.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAFailedNamesFetchIsAMiss,
	"RigLogic5.RL5.Residency.AFailedFetchOfTheNamesUnitsIsAMissIssuedAgainBehindTheRetryDelayWhoseLandingMapsTheMesh",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAFailedNamesFetchIsAMiss::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FClaimedMeshRig On;
	FAnimNodeFixture Second;
	if (!On.Build(*this) || !MakeTheRigBesideARefusedRecord(*this, TEXT("another form"), On, Second, ChangeTheForm))
	{
		return false;
	}
	const TArray<int32> ReadsAtTheFirstUse = On.Reads();
	if (!TestTrue(TEXT("the second mesh's holder issues one fetch, reading the names' units alone"), AskTheHolderOfARefusedRecord(On, *Second.Mesh) && On.ReadsTheNamesUnitsAloneSince(ReadsAtTheFirstUse)))
	{
		return false;
	}
	AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of the rig's names' units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	FRL5Residency& Residency = *On.Fixture.Residency;
	const FRL5Residency::FStepRecord Ahead = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	On.Fixture.Held->Release([](int32) { return EStatus::Failed; });
	On.EndFrames();
	const FRL5PublishedMapping Missed = On.Shared->GetMapping(*Second.Mesh, ERL5NameCheck::Skip);
	TestTrue(TEXT("the failed fetch is a miss: the holder neither mapped nor refused, keeping its refusal, and no names read"),
		!Missed.Mapping.IsValid() && !Missed.bNoNames && Missed.Record.IsSet() && Missed.Record->HasError() && Missed.Record->GetError() == ERL5RecordRefusal::Form
		&& FRL5SharedRigsTestSeam::GetNames(*On.Shared) == nullptr && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumNamesReads == Ahead.NumNamesReads);
	// The coarsest LOD reported, as the nodes on both meshes report it, and the frame ends at NowSeconds; whether a fetch is out.
	const auto IssuesAt = [&On, &Residency](double NowSeconds)
	{
		Residency.KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
		On.Fixture.EndFrames(NowSeconds, On.FrameEnd.GetPtrOrNull());
		return Residency.HasTaskInFlight() && On.Fixture.Held->NumHeld() > 0;
	};
	TestTrue(TEXT("within the retry delay nothing is issued"), !IssuesAt(On.Now + 1.0) && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumFetches == Ahead.NumFetches);
	const double Retry = On.Now + On.Fixture.RetryDelay + 1.0;
	const TArray<int32> ReadsAhead = On.Reads();
	TestTrue(TEXT("behind the retry delay one fetch is issued again, reading the names' units alone"),
		IssuesAt(Retry) && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumFetches == Ahead.NumFetches + 1u && On.ReadsTheNamesUnitsAloneSince(ReadsAhead));
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	On.Fixture.EndFrames(Retry, On.FrameEnd.GetPtrOrNull());
	const FRL5PublishedMapping Holder = On.Shared->GetMapping(*Second.Mesh, ERL5NameCheck::Skip);
	TestTrue(TEXT("landed, the names are read once and the mesh is mapped as Create maps it from Resolve over the whole image's names, its refusal kept"),
		FRL5SharedRigsTestSeam::GetNames(*On.Shared) != nullptr && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumNamesReads == Ahead.NumNamesReads + 1u
		&& Holder.Record.IsSet() && Holder.Record->HasError() && Holder.Record->GetError() == ERL5RecordRefusal::Form && !Holder.bNoNames
		&& IsMappedAsResolveMapsTheWholeImage(*On.Shared, *On.Mesh.Rig.Image, n2io::PersistentId(), *Second.Mesh));
	const uint32 FetchesBehind = FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumFetches;
	Residency.KeepAlive(FRL5MeshLOD{0});
	TestTrue(TEXT("the landing ended the miss: LOD 0 reported launches its arrival inside the report"),
		Residency.HasTaskInFlight() && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumFetches == FetchesBehind + 1u);
	AddExpectedErrorPlain(TEXT("held: the DNA3 asset's image did not arrive: the fetch of a finer LOD's units failed"), EAutomationExpectedErrorFlags::Contains, 1);
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	On.Fixture.Held->Release([](int32) { return EStatus::Failed; });
	On.Fixture.EndFrames(Retry, On.FrameEnd.GetPtrOrNull());
	return true;
}

// A fetch of the names' units that lands bytes the unit layout gate refuses - a word of a mesh channels unit overwritten
// in the image the residency streams - refuses the rig's fetches: one Error naming the gate's status, no names read, and
// the holder the names were to map is not driven, bNoNames, one Error naming the mesh, its refusal and why; LOD 0 reported
// past three retry delays fetches nothing again.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyARefusedNamesGateDrivesNoMesh,
	"RigLogic5.RL5.Residency.ANamesFetchTheUnitLayoutGateRefusesRefusesTheRigsFetchesAndTheMeshTheNamesWereToMapIsNotDriven",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyARefusedNamesGateDrivesNoMesh::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FClaimedMeshRig On;
	const TSharedPtr<FDNA3Image> Served = On.BuildMesh(*this) ? On.Served(*this, On.Mesh.Rig.Image) : nullptr;
	if (!Served.IsValid())
	{
		return false;
	}
	const FDNA3Image& Whole = *Served;
	const TArray<FUnitExtent> Extents = ExtentsOf(Whole.GetBytes());
	const FUnitExtent* Pairs = Extents.FindByPredicate([](const FUnitExtent& Extent) { return Extent.Entry.type == dna3::units::meshBlendShapeChannelMapping; });
	const int32 Word = Pairs != nullptr ? FindUnitLayoutBreakingWord(*this, Whole, static_cast<int32>(Pairs->Offset), static_cast<int32>(Pairs->Offset + Pairs->Entry.size)) : INDEX_NONE;
	if (!TestTrue(TEXT("a word of a mesh channels unit overwritten leaves bytes the load gates take and the unit layout gate refuses"), Word != INDEX_NONE))
	{
		return false;
	}
	TArray<uint8> Bytes(Whole.GetBytes());
	FMemory::Memset(Bytes.GetData() + Word, 0xFF, 8);
	FAnimNodeFixture Second;
	if (!On.Stream(*this, FDNA3ImageTestSeam::Load(MoveTemp(Bytes)).Image) || !MakeTheRigBesideARefusedRecord(*this, TEXT("another form"), On, Second, ChangeTheForm)
		|| !TestTrue(TEXT("the second mesh's holder issues one fetch of the names' units"), AskTheHolderOfARefusedRecord(On, *Second.Mesh)))
	{
		return false;
	}
	FRL5Residency& Residency = *On.Fixture.Residency;
	AddExpectedErrorPlain(FString::Printf(TEXT("held: the rig's LODs finer than %u are not fetched again: the rig's names' units fail the unit layout gate: %hs"), On.Shared->GetFirstLOD().Value, dna3::statusName(dna3::Status::CorruptUnit)),
		EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(FString::Printf(TEXT("%s on held: the mesh is not driven, the nodes on it pass the pose through: %s, and the rig fetches none of its units again, its names' units among them"),
		*Second.Mesh->GetPathName(), UE::RL5Module::Private::DescribeRecordRefusal(ERL5RecordRefusal::Form)), EAutomationExpectedErrorFlags::Contains, 1);
	const FRL5Residency::FStepRecord Ahead = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	On.Fixture.Held->Release([](int32) { return EStatus::Done; });
	On.EndFrames();
	const FRL5PublishedMapping Holder = On.Shared->GetMapping(*Second.Mesh, ERL5NameCheck::Skip);
	TestTrue(TEXT("the holder is not driven: no mapping, bNoNames, its refusal kept; the rig reads no names and stands as it stood"),
		!Holder.Mapping.IsValid() && Holder.bNoNames && Holder.Record.IsSet() && Holder.Record->HasError() && Holder.Record->GetError() == ERL5RecordRefusal::Form
		&& FRL5SharedRigsTestSeam::GetNames(*On.Shared) == nullptr && FRL5SharedRigsTestSeam::GetStepRecord(Residency).NumNamesReads == Ahead.NumNamesReads
		&& On.Fixture.GetRig().Rig == On.Shared && IsTheTwinOfCreate(*On.Shared, On.Holder()));
	TestTrue(TEXT("LOD 0 reported past three retry delays fetches nothing again, the rig standing from its first use's LOD"),
		IsNothingFetchedAgain(On.Fixture, On.FrameEnd.GetPtrOrNull(), On.Shared, On.Now, Ahead.NumFetches));
	return true;
}

namespace UE::RL5Module::ResidencyTests
{
	// Mesh's component ticked with its asset's frame ends behind each tick, until its node holds a rig instance, at most
	// eight times; whether it does.
	inline bool TickUntilBound(FAnimNodeFixture& Mesh, double NowSeconds)
	{
		const FAnimNode_RL5& Node = FNativeHost::NodeOf(*Mesh.Native());
		for (int32 Frame = 0; Frame < 8 && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr; ++Frame)
		{
			Mesh.Tick();
			EndFrames(*Mesh.Asset, NowSeconds);
		}
		return FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr;
	}
}

// The evaluation twin: two meshes of one skeleton on two assets of one whole image of two LODs, one carrying its cooked
// names record, each claimed by the node of its component at its first bind: the record's rig holds no names and maps the
// mesh by the record, the twin's reads its names and maps by them, and over the walk of the mesh LODs, frame by frame
// under the evaluation oracle's control values, the two components' bone-space poses and curves are equal bit for bit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyARecordsNodeEvaluatesAsTheNamesNode,
	"RigLogic5.RL5.Residency.ANodeOnAMeshMappedByItsRecordEvaluatesEachLODBitForBitAsTheNodeOnItsTwinMappedByTheNames",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyARecordsNodeEvaluatesAsTheNamesNode::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	FAnimNodeFixture Twin;
	FAnimNodeFixture Recorded;
	const TCHAR* const Unprefixed[] = {TEXT("")};
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Twin.BuildMesh(*this, false, 2u))
	{
		return false;
	}
	Recorded.BuildSkeletalMesh(Unprefixed);
	if (!Recorded.BuildAsset(*this, Twin.Rig.Image, n2io::PersistentId(), false))
	{
		return false;
	}
	// The user data names its asset with no rig taken ahead: the node's first bind claims the mesh.
	for (FAnimNodeFixture* Each : {&Twin, &Recorded})
	{
		Each->AttachAsset(*this, nullptr);
		Each->Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Each->Asset.Get();
	}
	if (!TestTrue(TEXT("the mesh carries its cooked record"), GiveTheMeshItsCookedRecord(*Recorded.Mesh, [](TArrayView<uint8>) {})))
	{
		return false;
	}
	const double Now = FApp::GetCurrentTime();
	Twin.BuildComponent(URL5AnimInstance::StaticClass());
	Recorded.BuildComponent(URL5AnimInstance::StaticClass());
	if (!TestTrue(TEXT("both nodes bind"), TickUntilBound(Twin, Now) && TickUntilBound(Recorded, Now)))
	{
		return false;
	}
	const TSharedPtr<FRL5Residency> TwinResidency = Rigs->GetResidency(*Twin.Asset);
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Recorded.Asset);
	const TSharedPtr<FRL5SharedRig> TwinRig = TwinResidency.IsValid() ? TwinResidency->GetRig().Rig : nullptr;
	const TSharedPtr<FRL5SharedRig> Rig = Residency.IsValid() ? Residency->GetRig().Rig : nullptr;
	const FRL5PublishedMapping Holder = Rig.IsValid() ? Rig->GetMapping(*Recorded.Mesh, ERL5NameCheck::Skip) : FRL5PublishedMapping();
	TestTrue(TEXT("the record's rig holds no names, none read, its mesh mapped by the record; the twin's holds its names"),
		Rig.IsValid() && TwinRig.IsValid() && FRL5SharedRigsTestSeam::GetNames(*Rig) == nullptr && FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumNamesReads == 0u
		&& Holder.Record.IsSet() && Holder.Record->HasValue() && FRL5SharedRigsTestSeam::GetNames(*TwinRig) != nullptr);
	TArray<float> Controls;
	Controls.SetNum(FAuthoredRig::NumControls);
	for (int32 MeshLOD = 0; MeshLOD < 2; ++MeshLOD)
	{
		Twin.SetMeshLOD(MeshLOD);
		Recorded.SetMeshLOD(MeshLOD);
		for (uint32 Frame = 0; Frame < rl5oracle::kFrameCount; ++Frame)
		{
			for (int32 Control = 0; Control < Controls.Num(); ++Control)
			{
				Controls[Control] = rl5oracle::controlValue(Frame, static_cast<uint32>(Control));
			}
			Twin.SetControls(Controls);
			Recorded.SetControls(Controls);
			bool bBoundAtTheLOD = true;
			for (FAnimNodeFixture* Each : {&Twin, &Recorded})
			{
				Each->Tick();
				const FRL5RigInstance* Evaluated = Each->Native()->GetRigInstance();
				bBoundAtTheLOD &= Evaluated != nullptr && Evaluated->GetLibraryInstance().lod(0u) == static_cast<uint32>(MeshLOD);
			}
			// Written by an evaluation alone: the rig's first morph target curve at LOD 0, where its mesh is active.
			const bool bEvaluated = MeshLOD != 0 || Twin.FindCurve(FAuthoredRig::MorphTargetCurve(TEXT(""), 0)) != nullptr;
			int32 NumCurves = 0;
			const bool bTheTwins = Recorded.HoldsThePoseAndCurvesOf(Twin, NumCurves);
			TestTrue(*FString::Printf(TEXT("mesh LOD %d, frame %u: both nodes are bound and evaluate at that LOD, and the pose and the curves are the twin's bit for bit (%d curves)"), MeshLOD, Frame, NumCurves),
				bTheTwins && bBoundAtTheLOD && bEvaluated && NumCurves > 0);
		}
	}
	return true;
}

// The node on a mesh with no record over an image holding no bytes of the mesh channels units - its asset handing out
// that image streamed - passes the pose through for NoNames: unbound, no rig instance, the debug line stating the reason,
// behind the one Error naming the mesh.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyANodeOverAnImageHoldingNoNamesPassesThePoseThrough,
	"RigLogic5.RL5.Residency.TheNodeOnAMeshWithNoRecordOverAnImageHoldingNoMeshChannelsUnitPassesThePoseThroughForNoNames",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyANodeOverAnImageHoldingNoNamesPassesThePoseThrough::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FAnimNodeFixture Mesh;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Mesh.BuildMesh(*this, false, 2u))
	{
		return false;
	}
	const TSharedPtr<FDNA3Image> Image = StreamedWithNoMeshChannelsBytes(*this, *Mesh.Rig.Image, FRL5Configuration(n2io::PersistentId(), nullptr));
	if (!Image.IsValid())
	{
		return false;
	}
	FDNA3AssetTestSeam::HandOut(*Mesh.Asset, Image.ToSharedRef());
	Mesh.AttachAsset(*this, nullptr);
	Mesh.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Mesh.Asset.Get();
	AddExpectedErrorPlain(FString::Printf(TEXT("%s on %s: the mesh is not driven, the nodes on it pass the pose through: %s, and the image does not hold every unit the names are read from"),
		*Mesh.Mesh->GetPathName(), *Mesh.Asset->GetPathName(), UE::RL5Module::Private::DescribeRecordRefusal(ERL5RecordRefusal::NoRecord)), EAutomationExpectedErrorFlags::Contains, 1);
	Mesh.BuildComponent(URL5AnimInstance::StaticClass());
	FAnimNode_RL5& Node = FNativeHost::NodeOf(*Mesh.Native());
	const double Now = FApp::GetCurrentTime();
	const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Mesh.Asset);
	bool bNoNames = false;
	for (int32 Frame = 0; Frame < 8 && !bNoNames && Residency.IsValid(); ++Frame)
	{
		Mesh.Tick();
		WaitUntil([&Residency]() { return !Residency->GetImage()->HasFetchInFlight(); });
		EndFrames(*Mesh.Asset, Now);
		const TSharedPtr<FRL5SharedRig> Shared = Residency->GetRig().Rig;
		bNoNames = Shared.IsValid() && Shared->GetMapping(*Mesh.Mesh, ERL5NameCheck::Skip).bNoNames;
	}
	Mesh.Tick();
	Mesh.Tick();
	TestTrue(TEXT("the rig stands, the mesh's holder not driven"), bNoNames);
	TestTrue(TEXT("the node is not bound and holds no rig instance"), !Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr);
	TestEqualSensitive(TEXT("the debug line states the reason"), DebugLineOf(Node, Mesh.AnimInstance.Get()),
		FString(TEXT("(passing the source pose through: no names map the mesh: the image holds none and the mesh no cooked names record that fits; the log's error line on the mesh says why)")));
	return true;
}

// A first use issued on a worker, launched under a frame end's gate: its issue does not run, so no fetch is flushed,
// until the gate is triggered; then it issues the one fetch and the rig is made behind its reads.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAGatedFirstUseIssuesBehindTheTrigger,
	"RigLogic5.RL5.Residency.AFirstUseLaunchedUnderTheFrameEndsGateIssuesItsFetchOnlyOnceTheGateIsTriggered",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAGatedFirstUseIssuesBehindTheTrigger::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	if (LowLevelTasks::FScheduler::Get().GetNumWorkers() == 0u)
	{
		AddWarning(TEXT("skipped: the task scheduler has no worker, so an issue launched for a worker runs on the thread that launches it"));
		return true;
	}
	FHeldResidency Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *Fixture.Residency;
	FRL5SharedRigsTestSeam::IssueOnAWorker(Residency);
	const double Now = 100.0;
	TOptional<UE::Tasks::FTaskEvent> Gate;
	Residency.KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	const bool bLaunched = FRL5SharedRigsTestSeam::EndFrame(Residency, Now, nullptr, &Gate) && Residency.HasTaskInFlight() && Gate.IsSet();
	// Ample for a task with its prerequisites completed to start and end on a worker.
	FPlatformProcess::Sleep(0.1f);
	if (!TestTrue(TEXT("launched under the gate, the first use's issue has not run: the gate untriggered, no fetch flushed"),
		bLaunched && !Gate->IsCompleted() && Fixture.Held->NumFlushes == 0))
	{
		if (Gate.IsSet())
		{
			Gate->Trigger();
		}
		return false;
	}
	Gate->Trigger();
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	TestTrue(TEXT("the gate triggered, the issue runs and flushes the one fetch, its reads held"), Fixture.Held->NumFlushes == 1 && Fixture.Held->NumHeld() > 0);
	Fixture.Held->Release([](int32) { return EStatus::Done; });
	const bool bMade = Fixture.TaskEnds() && FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && Fixture.GetRig().Rig.IsValid();
	const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	TestTrue(*FString::Printf(TEXT("the reads landed, the rig is made; %u fetches, %u issued off the game thread"), Record.NumFetches, Record.NumIssuesOffTheGameThread),
		bMade && Record.NumFetches == 1u && Record.NumIssuesOffTheGameThread == 1u);
	Fixture.EndFrames(Now);
	return true;
}

// The editor's issue, run inline, takes no gate: launched under one, it makes none and flushes its fetch inside the launch
// on the game thread, as with none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnInlineIssueTakesNoGate,
	"RigLogic5.RL5.Residency.AFirstUseIssuedInlineTakesNoGateAndIssuesOnTheGameThreadInsideItsLaunch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnInlineIssueTakesNoGate::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	FHeldResidency Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *Fixture.Residency;
	const double Now = 100.0;
	TOptional<UE::Tasks::FTaskEvent> Gate;
	Residency.KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	const bool bLaunched = FRL5SharedRigsTestSeam::EndFrame(Residency, Now, nullptr, &Gate) && Residency.HasTaskInFlight();
	if (!TestTrue(TEXT("launched under a gate, the inline issue makes no gate and flushes its fetch inside the launch, its reads held"),
		bLaunched && !Gate.IsSet() && Fixture.Held->NumFlushes == 1 && Fixture.Held->NumHeld() > 0))
	{
		// Behind a gate taken, triggered so no wait at the residency's end holds the run.
		if (Gate.IsSet())
		{
			Gate->Trigger();
		}
		return false;
	}
	Fixture.Held->Release([](int32) { return EStatus::Done; });
	const bool bMade = Fixture.TaskEnds() && FRL5SharedRigsTestSeam::EndFrame(Residency, Now) && Fixture.GetRig().Rig.IsValid();
	const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(Residency);
	TestTrue(*FString::Printf(TEXT("the rig is made; %u fetches, %u issued off the game thread"), Record.NumFetches, Record.NumIssuesOffTheGameThread),
		bMade && Record.NumFetches == 1u && Record.NumIssuesOffTheGameThread == 0u);
	Fixture.EndFrames(Now);
	return true;
}

// A hundred residencies of the subsystem, each issuing on a worker as a cooked game's, their coarsest LOD reported: the one
// walk that launches their hundred first uses triggers one gate, and every issue runs behind it, the game thread waiting
// for none; their reads landed, the walk that takes them launches the hundred unloads behind one more gate, and the
// walks behind leave every rig made.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAHundredFirstUsesWaitBehindOneGate,
	"RigLogic5.RL5.Residency.AHundredFirstUsesLaunchedInOneWalkWaitBehindOneGateOneTaskTriggers",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAHundredFirstUsesWaitBehindOneGate::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	if (LowLevelTasks::FScheduler::Get().GetNumWorkers() == 0u)
	{
		AddWarning(TEXT("skipped: the task scheduler has no worker, so an issue launched for a worker runs on the thread that launches it"));
		return true;
	}
	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!Authored.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	struct FHeldRig
	{
		TStrongObjectPtr<UDNA3Asset> Asset;
		FHeldByteSource* Held = nullptr;
		TSharedPtr<FRL5Residency> Residency;
	};
	const TArray<uint8> Bytes(Authored.Image->GetBytes());
	TArray<FHeldRig> Crowd;
	Crowd.SetNum(100);
	for (FHeldRig& Each : Crowd)
	{
		Each.Asset.Reset(MakeHeldAsset(Authored.Image.ToSharedRef(), Bytes, Each.Held));
		Each.Residency = Each.Asset.IsValid() ? Rigs->GetResidency(*Each.Asset) : nullptr;
		if (!TestTrue(TEXT("an asset hands out the image streamed from its held source, and its residency stands"), Each.Residency.IsValid()))
		{
			return false;
		}
		FRL5SharedRigsTestSeam::IssueOnAWorker(*Each.Residency);
		Each.Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	}
	const uint32 NumGatesAhead = FRL5SharedRigsTestSeam::GetNumGatesTriggered(*Rigs);
	const double Now = FPlatformTime::Seconds();
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	TestTrue(TEXT("the walk launches every first use"), !Crowd.ContainsByPredicate([](const FHeldRig& Each) { return !Each.Residency->HasFirstUseInFlight(); }));
	TestEqual(TEXT("the walk that launches a hundred first uses triggers one gate"), FRL5SharedRigsTestSeam::GetNumGatesTriggered(*Rigs) - NumGatesAhead, 1u);
	// Each issue polled for, the first that does not end stopping the poll: the game thread waits for no task here.
	bool bEveryIssueRan = true;
	for (const FHeldRig& Each : Crowd)
	{
		if (bEveryIssueRan)
		{
			FRL5SharedRigsTestSeam::WaitForTheIssue(*Each.Residency);
			bEveryIssueRan = Each.Held->NumFlushes == 1;
		}
	}
	TestTrue(TEXT("behind the walk every issue runs and flushes its one fetch, no call of the game thread between"), bEveryIssueRan);
	for (const FHeldRig& Each : Crowd)
	{
		Each.Held->Release([](int32) { return EStatus::Done; });
	}
	const auto AnyRunning = [&Crowd]()
	{
		return Crowd.ContainsByPredicate([](const FHeldRig& Each) { return Each.Residency->HasTaskInFlight() && !Each.Residency->IsTaskComplete(); });
	};
	WaitUntil([&AnyRunning]() { return !AnyRunning(); });
	const uint32 NumGatesAtTheTakes = FRL5SharedRigsTestSeam::GetNumGatesTriggered(*Rigs);
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	TestTrue(TEXT("the walk that takes the first uses launches an unload behind each, all behind one gate"),
		FRL5SharedRigsTestSeam::GetNumGatesTriggered(*Rigs) - NumGatesAtTheTakes == 1u
		&& !Crowd.ContainsByPredicate([](const FHeldRig& Each) { return !Each.Residency->HasTaskInFlight() || Each.Residency->HasFirstUseInFlight() || !Each.Residency->GetRig().Rig.IsValid(); }));
	for (int32 Walk = 0; Walk < 8 && Crowd.ContainsByPredicate([](const FHeldRig& Each) { return Each.Residency->HasTaskInFlight(); }); ++Walk)
	{
		WaitUntil([&AnyRunning]() { return !AnyRunning(); });
		FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	}
	TestTrue(TEXT("their reads landed, the walks behind make every rig and leave no task in flight"),
		!Crowd.ContainsByPredicate([](const FHeldRig& Each) { return Each.Residency->HasTaskInFlight() || !Each.Residency->GetRig().Rig.IsValid(); }));
	return true;
}

// A residency destroyed in the frame end that launched its first use under the gate, ahead of the trigger, waits for
// nothing: the image stays locked by the task it handed to the game thread, which runs behind the trigger - its fetch
// landed ahead of the issue, so the issue reads nothing - and hands the image back.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyDestroyedAheadOfTheTriggerWaitsForNothing,
	"RigLogic5.RL5.Residency.AResidencyDestroyedAheadOfItsGatesTriggerWaitsForNothingAndItsFirstUseEndsBehindTheTrigger",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyDestroyedAheadOfTheTriggerWaitsForNothing::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	if (LowLevelTasks::FScheduler::Get().GetNumWorkers() == 0u)
	{
		AddWarning(TEXT("skipped: the task scheduler has no worker, so an issue launched for a worker runs on the thread that launches it"));
		return true;
	}
	FHeldResidency Fixture;
	if (!Fixture.Build(*this))
	{
		return false;
	}
	FRL5SharedRigsTestSeam::IssueOnAWorker(*Fixture.Residency);
	TOptional<UE::Tasks::FTaskEvent> Gate;
	Fixture.Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	const bool bLaunched = FRL5SharedRigsTestSeam::EndFrame(*Fixture.Residency, 100.0, nullptr, &Gate) && Fixture.Residency->HasTaskInFlight() && Gate.IsSet()
		&& FDNA3ImageTestSeam::TriggerTheLastFetch(*Fixture.Image);
	if (!TestTrue(TEXT("the first use is launched under the gate and its fetch landed ahead of its issue"), bLaunched))
	{
		if (Gate.IsSet())
		{
			Gate->Trigger();
		}
		return false;
	}
	Fixture.Residency.Reset();
	const bool bLockedBehindTheEnd = !Gate->IsCompleted() && !Fixture.Image->TryLock().IsValid();
	Gate->Trigger();
	FTaskGraphInterface& TaskGraph = FTaskGraphInterface::Get();
	const TSharedPtr<FDNA3Image> Image = Fixture.Image;
	const bool bHandedBack = WaitUntil([&TaskGraph, &Image]()
	{
		TaskGraph.ProcessThreadUntilIdle(ENamedThreads::GameThread);
		return Image->TryLock().IsValid();
	});
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("destroyed ahead of the trigger, the residency waits for nothing: its task holds the image locked"), bLockedBehindTheEnd);
	TestTrue(TEXT("behind the trigger the task runs, reads nothing, and the game thread's task it was handed to hands the image back"),
		bHandedBack && Fixture.Held->NumFlushes == 0);
	return true;
}

// Two residencies of the subsystem issuing on a worker, their first uses launched in one walk: the one taken out of the
// subsystem in that frame end, its gate's trigger not waited for, ends at a walk behind its task; the other, finished
// as the editor's FinishAllCompilation finishes it behind the walk, makes its rig. Each wait finds the trigger launched.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyReleasedOrFinishedBehindTheWalk,
	"RigLogic5.RL5.Residency.AResidencyReleasedOrFinishedInTheFrameEndThatLaunchedItsGatedFirstUseEndsOrMakesItsRig",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyReleasedOrFinishedBehindTheWalk::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	if (LowLevelTasks::FScheduler::Get().GetNumWorkers() == 0u)
	{
		AddWarning(TEXT("skipped: the task scheduler has no worker, so an issue launched for a worker runs on the thread that launches it"));
		return true;
	}
	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!Authored.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Authored.Image->GetBytes());
	FHeldByteSource* ReleasedHeld = nullptr;
	FHeldByteSource* FinishedHeld = nullptr;
	FHeldByteSource* SpareHeld = nullptr;
	const TStrongObjectPtr<UDNA3Asset> Released(MakeHeldAsset(Authored.Image.ToSharedRef(), Bytes, ReleasedHeld));
	const TStrongObjectPtr<UDNA3Asset> Finished(MakeHeldAsset(Authored.Image.ToSharedRef(), Bytes, FinishedHeld));
	const TStrongObjectPtr<UDNA3Asset> Spare(MakeHeldAsset(Authored.Image.ToSharedRef(), Bytes, SpareHeld));
	TSharedPtr<FRL5Residency> ToRelease = Released.IsValid() ? Rigs->GetResidency(*Released) : nullptr;
	const TSharedPtr<FRL5Residency> ToFinish = Finished.IsValid() ? Rigs->GetResidency(*Finished) : nullptr;
	if (!TestTrue(TEXT("three assets hand out images streamed from held sources, two residencies stand"), ToRelease.IsValid() && ToFinish.IsValid() && Spare.IsValid()))
	{
		return false;
	}
	for (FRL5Residency* Each : {ToRelease.Get(), ToFinish.Get()})
	{
		FRL5SharedRigsTestSeam::IssueOnAWorker(*Each);
		Each->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	}
	const double Now = FPlatformTime::Seconds();
	FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	const bool bLaunched = ToRelease->HasFirstUseInFlight() && ToFinish->HasFirstUseInFlight();
	// Taken out of the subsystem in the same frame end: the asset hands out another image.
	FDNA3AssetTestSeam::HandOut(*Released, Spare->GetImage().ToSharedRef());
	const TSharedPtr<FRL5Residency> Replacing = Rigs->GetResidency(*Released);
	const bool bReplaced = Replacing.IsValid() && Replacing != ToRelease;
	const TWeakPtr<FRL5Residency> Pending = ToRelease;
	FRL5SharedRigsTestSeam::WaitForTheIssue(*ToRelease);
	FRL5SharedRigsTestSeam::WaitForTheIssue(*ToFinish);
	ToRelease.Reset();
	const bool bIssued = ReleasedHeld->NumFlushes == 1 && FinishedHeld->NumFlushes == 1;
	ReleasedHeld->Release([](int32) { return EStatus::Done; });
	FinishedHeld->Release([](int32) { return EStatus::Done; });
	// Behind an issue that did not run the walk left its gate untriggered: Finish would wait for it.
	if (!TestTrue(TEXT("one walk launches both first uses, and each issue runs behind it"), bLaunched && bIssued && bReplaced))
	{
		return false;
	}
	const TOptional<FRL5FrameEnd> FrameEnd = FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs);
	ToFinish->Finish(Now, Now, FrameEnd.GetPtrOrNull());
	const bool bMade = !ToFinish->HasTaskInFlight() && ToFinish->GetRig().Rig.IsValid();
	for (int32 Walk = 0; Walk < 8 && Pending.IsValid(); ++Walk)
	{
		WaitUntil([&Pending]()
		{
			const TSharedPtr<FRL5Residency> Standing = Pending.Pin();
			return !Standing.IsValid() || !Standing->HasTaskInFlight() || Standing->IsTaskComplete();
		});
		FRL5SharedRigsTestSeam::Advance(*Rigs, Now);
	}
	FRL5Residency::WaitForReleases();
	TestTrue(TEXT("the residency finished behind the walk makes its rig"), bMade);
	TestFalse(TEXT("the residency taken out in the frame end of its launch ends at a walk behind its task"), Pending.IsValid());
	return true;
}

// One walk's gate over two residencies issuing on a worker: the first launches its first use under it; the second, under
// WhenUnused past the eviction delay behind LOD 0's last report, reaches the join ahead of its LOD retire - no component
// of it evaluates, so the join waits for none. The join finds the first use's gate triggered - its issue runs with no
// trigger from the test - and the retire launched behind the join waits behind a new gate until that one is triggered.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAJoinInsideTheWalkFindsTheGateTriggered,
	"RigLogic5.RL5.Residency.AJoinInsideAWalkFindsTheGateOfTheLaunchesAheadOfItTriggeredAndALaunchBehindItWaitsBehindANewGate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAJoinInsideTheWalkFindsTheGateTriggered::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	if (LowLevelTasks::FScheduler::Get().GetNumWorkers() == 0u)
	{
		AddWarning(TEXT("skipped: the task scheduler has no worker, so an issue launched for a worker runs on the thread that launches it"));
		return true;
	}
	FCoarseRig Joined;
	Joined.Fixture.Eviction = EDNA3EvictionPolicy::WhenUnused;
	if (!Joined.Build(*this, nullptr, false, 2u, nullptr, true) || !Joined.LinkTheFinestLOD(*this))
	{
		return false;
	}
	Joined.EndFramesPolling(Joined.Now);
	FHeldResidency Launched;
	if (!TestTrue(TEXT("the arrival makes the rig whole from LOD 0"), Joined.Shared->GetFirstLOD().Value == 0u) || !Launched.Build(*this))
	{
		return false;
	}
	FRL5SharedRigsTestSeam::IssueOnAWorker(*Launched.Residency);
	Launched.Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	Joined.KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	const double Retired = Joined.Now + Joined.Fixture.EvictionDelay + 0.25;
	TOptional<UE::Tasks::FTaskEvent> Gate;
	const bool bFirstUseGated = FRL5SharedRigsTestSeam::EndFrame(*Launched.Residency, Joined.Now, nullptr, &Gate) && Launched.Residency->HasFirstUseInFlight() && Gate.IsSet();
	FRL5Residency& Residency = *Joined.Fixture.Residency;
	const bool bRetireLaunched = bFirstUseGated && FRL5SharedRigsTestSeam::EndFrame(Residency, Retired, Joined.FrameEnd.GetPtrOrNull(), &Gate) && Residency.HasTaskInFlight();
	FRL5SharedRigsTestSeam::WaitForTheIssue(*Launched.Residency);
	const bool bIssued = Launched.Held->NumFlushes == 1;
	// Ample for a task with its prerequisites completed to start and end on a worker.
	FPlatformProcess::Sleep(0.1f);
	const bool bRetireHeld = bRetireLaunched && Gate.IsSet() && !Gate->IsCompleted() && !Residency.IsTaskComplete();
	if (Gate.IsSet())
	{
		Gate->Trigger();
	}
	TestTrue(TEXT("the first use is launched under the walk's gate, and the retire behind the join"), bFirstUseGated && bRetireLaunched);
	TestTrue(TEXT("the join finds the first use's gate triggered: its issue runs and flushes its one fetch, the test triggering nothing"), bIssued);
	TestTrue(TEXT("the retire launched behind the join waits behind a new gate, untriggered"), bRetireHeld);
	const bool bRetireEnded = Joined.Fixture.TaskEnds();
	Joined.EndFramesPolling(Retired);
	TestTrue(TEXT("the new gate triggered, the retire runs and its take has the rig stand from LOD 1"), bRetireEnded && Joined.Shared->GetFirstLOD().Value == 1u);
	Launched.Held->Release([](int32) { return EStatus::Done; });
	Launched.EndFrames(Joined.Now);
	return true;
}

// One walk's gate over two residencies issuing on a worker: the first launches its first use under it; the second's
// arrival, its plan linked on its task and the task ended, is taken in the same walk behind its join - no component of it
// evaluates. The take's join finds the first use's gate triggered: its issue runs with no trigger from the test.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyATakeOfAnArrivalInsideTheWalkJoinsBehindTheGateTriggered,
	"RigLogic5.RL5.Residency.TheTakeOfAnArrivalInsideAWalkJoinsBehindTheTriggerOfTheGateOfTheLaunchesAheadOfIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyATakeOfAnArrivalInsideTheWalkJoinsBehindTheGateTriggered::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	if (LowLevelTasks::FScheduler::Get().GetNumWorkers() == 0u)
	{
		AddWarning(TEXT("skipped: the task scheduler has no worker, so an issue launched for a worker runs on the thread that launches it"));
		return true;
	}
	FCoarseRig Joined;
	FHeldResidency Launched;
	if (!Joined.Build(*this, nullptr, false, 2u, nullptr, true) || !Joined.LinkTheFinestLOD(*this) || !Launched.Build(*this))
	{
		return false;
	}
	FRL5Residency& Residency = *Joined.Fixture.Residency;
	const bool bArrivalEnded = Residency.HasTaskInFlight() && Residency.IsTaskComplete() && !Residency.HasFirstUseInFlight();
	FRL5SharedRigsTestSeam::IssueOnAWorker(*Launched.Residency);
	Launched.Residency->KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	TOptional<UE::Tasks::FTaskEvent> Gate;
	const bool bFirstUseGated = bArrivalEnded && FRL5SharedRigsTestSeam::EndFrame(*Launched.Residency, Joined.Now, nullptr, &Gate) && Launched.Residency->HasFirstUseInFlight() && Gate.IsSet();
	const bool bTaken = bFirstUseGated && FRL5SharedRigsTestSeam::EndFrame(Residency, Joined.Now, Joined.FrameEnd.GetPtrOrNull(), &Gate);
	FRL5SharedRigsTestSeam::WaitForTheIssue(*Launched.Residency);
	const bool bIssued = Launched.Held->NumFlushes == 1;
	// Behind the defect the gate is the first use's still: triggered here, so nothing waits for it at the end.
	if (Gate.IsSet())
	{
		Gate->Trigger();
	}
	TestTrue(TEXT("the arrival's task ended untaken, the first use is launched under the walk's gate, and the frame's end takes the arrival"), bFirstUseGated && bTaken);
	TestTrue(TEXT("the take's join finds the first use's gate triggered: its issue runs and flushes its one fetch, the test triggering nothing"), bIssued);
	Joined.EndFramesPolling(Joined.Now);
	Launched.Held->Release([](int32) { return EStatus::Done; });
	Launched.EndFrames(Joined.Now);
	return true;
}

// A rig made at the coarsest LOD, LOD 0 reported while its first use's task is out: the frame's end that takes the first use
// launches the arrival from its Advance under the walk's gate, and the arrival's issue runs once the gate is triggered.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAnArrivalOfTheWalkWaitsBehindItsGate,
	"RigLogic5.RL5.Residency.AnArrivalTheFrameEndsAdvanceLaunchesIssuesItsFetchOnlyOnceTheWalksGateIsTriggered",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAnArrivalOfTheWalkWaitsBehindItsGate::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	if (LowLevelTasks::FScheduler::Get().GetNumWorkers() == 0u)
	{
		AddWarning(TEXT("skipped: the task scheduler has no worker, so an issue launched for a worker runs on the thread that launches it"));
		return true;
	}
	const FAuthoredRig Authored = AuthorRig(*this, 2u);
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	FHeldResidency Fixture;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Authored.Image.IsValid() || !Fixture.Build(*this, Authored.Image))
	{
		return false;
	}
	const TOptional<FRL5FrameEnd> FrameEnd = FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs);
	if (!TestTrue(TEXT("outside every world's tick a frame end is made"), FrameEnd.IsSet()))
	{
		return false;
	}
	FRL5Residency& Residency = *Fixture.Residency;
	FRL5SharedRigsTestSeam::IssueOnAWorker(Residency);
	const double Now = 100.0;
	Residency.KeepAlive(FRL5MeshLOD{FRL5Residency::CoarsestLOD});
	const bool bAdvanced = FRL5SharedRigsTestSeam::EndFrame(Residency, Now, FrameEnd.GetPtrOrNull());
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	const bool bIssued = bAdvanced && Residency.HasFirstUseInFlight() && Fixture.Held->NumHeld() > 0;
	// Reported while the task is out: the report launches no arrival.
	Residency.KeepAlive(FRL5MeshLOD{0});
	Fixture.Held->Release([](int32) { return EStatus::Done; });
	const bool bEnded = bIssued && Fixture.TaskEnds();
	const int32 NumFlushes = Fixture.Held->NumFlushes;
	TOptional<UE::Tasks::FTaskEvent> Gate;
	const bool bLaunched = bEnded && FRL5SharedRigsTestSeam::EndFrame(Residency, Now, FrameEnd.GetPtrOrNull(), &Gate) && Fixture.GetRig().Rig.IsValid()
		&& Residency.HasTaskInFlight() && !Residency.HasFirstUseInFlight() && Gate.IsSet();
	// Ample for a task with its prerequisites completed to start and end on a worker.
	FPlatformProcess::Sleep(0.1f);
	if (!TestTrue(TEXT("the take's Advance launches the arrival under the gate, its issue not run: the gate untriggered, no fetch flushed"),
		bLaunched && !Gate->IsCompleted() && Fixture.Held->NumFlushes == NumFlushes))
	{
		if (Gate.IsSet())
		{
			Gate->Trigger();
		}
		return false;
	}
	Gate->Trigger();
	FRL5SharedRigsTestSeam::WaitForTheIssue(Residency);
	TestTrue(TEXT("the gate triggered, the arrival's issue runs and flushes its fetch, its reads held"), Fixture.Held->NumFlushes == NumFlushes + 1 && Fixture.Held->NumHeld() > 0);
	Fixture.Held->Release([](int32) { return EStatus::Done; });
	Fixture.EndFrames(Now, FrameEnd.GetPtrOrNull());
	TestTrue(TEXT("its reads landed, the arrival makes the rig whole from LOD 0"), Fixture.GetRig().Rig.IsValid() && Fixture.GetRig().Rig->GetFirstLOD().Value == 0u);
	return true;
}

// A rig standing at the coarsest LOD, its residency issuing on a worker, a holder added with no mapping: the frame end's
// Advance launches the pass Map that maps it under the walk's gate, and the pass, which fetches nothing, runs only once
// the gate is triggered.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAPassMapOfTheWalkWaitsBehindItsGate,
	"RigLogic5.RL5.Residency.APassMapTheFrameEndsAdvanceLaunchesForAHolderAddedUnmappedRunsOnlyOnceTheWalksGateIsTriggered",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAPassMapOfTheWalkWaitsBehindItsGate::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	if (LowLevelTasks::FScheduler::Get().GetNumWorkers() == 0u)
	{
		AddWarning(TEXT("skipped: the task scheduler has no worker, so an issue launched for a worker runs on the thread that launches it"));
		return true;
	}
	const TCHAR* const Unprefixed[] = {TEXT("")};
	FCoarseRig On;
	FAnimNodeFixture Meshes;
	if (!On.Build(*this, nullptr, false, 2u, nullptr, true))
	{
		return false;
	}
	Meshes.BuildSkeletalMesh(Unprefixed);
	FRL5Residency& Residency = *On.Fixture.Residency;
	On.Shared->GetMapping(*Meshes.Mesh, ERL5NameCheck::Skip);
	TOptional<UE::Tasks::FTaskEvent> Gate;
	const bool bLaunched = FRL5SharedRigsTestSeam::EndFrame(Residency, On.Now, On.FrameEnd.GetPtrOrNull(), &Gate) && Residency.HasTaskInFlight() && !Residency.HasFirstUseInFlight()
		&& Gate.IsSet() && On.Fixture.Held->NumHeld() == 0;
	FPlatformProcess::Sleep(0.1f);
	const bool bHeld = bLaunched && !Gate->IsCompleted() && !Residency.IsTaskComplete() && !HeldMappingOf(*On.Shared, *Meshes.Mesh).IsValid();
	if (Gate.IsSet())
	{
		Gate->Trigger();
	}
	TestTrue(TEXT("the frame end's Advance launches the pass Map under the walk's gate, no read held"), bLaunched);
	TestTrue(TEXT("the pass waits behind the gate, untriggered: its task not ended, the holder not mapped"), bHeld);
	On.EndFramesPolling(On.Now);
	const TSharedPtr<const FRL5MeshMapping> Mapped = HeldMappingOf(*On.Shared, *Meshes.Mesh);
	TestTrue(TEXT("the gate triggered, the pass runs and its take maps the holder at the rig's first LOD"),
		!Residency.HasTaskInFlight() && Mapped.IsValid() && Mapped->GetFirstLOD().Value == 1u);
	return true;
}

// A whole image whose first use under Compiled the library refuses: the frame end's Advance that takes it makes the
// residency fall back to Source and launches the first use under Source under the walk's gate, and that task runs only once the
// gate is triggered. Reported once, ahead of the first task's end: a report behind it would take it at no frame's end.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyAWholeImagesFirstUseOfTheWalkWaitsBehindItsGate,
	"RigLogic5.RL5.Residency.AWholeImagesFirstUseUnderSourceTheFrameEndsAdvanceLaunchesRunsOnlyOnceTheWalksGateIsTriggered",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyAWholeImagesFirstUseOfTheWalkWaitsBehindItsGate::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ResidencyTests;

	if (LowLevelTasks::FScheduler::Get().GetNumWorkers() == 0u)
	{
		AddWarning(TEXT("skipped: the task scheduler has no worker, so an issue launched for a worker runs on the thread that launches it"));
		return true;
	}
	FTwoFragments Two;
	const TSharedPtr<FDNA3Image> Image = Two.Build(*this) ? DumpedImage(*this, *Two.Image, RunningConfiguration()) : nullptr;
	if (!TestTrue(TEXT("the dump loads, a whole image"), Image.IsValid() && !Image->IsStreamed()))
	{
		return false;
	}
	const rl5::Result Listed = UE::RL5Module::Private::ValidateCompiledUnits(Image->TryLock(), Two.Asked, rl5::CompiledUnitCheck::Metadata);
	if (!TestTrue(TEXT("the Metadata check refuses the form and the library the rig under Compiled"),
		Listed.status != rl5::Status::Ok && !FRL5RigLogic::Validate(Image->TryLock(), Two.Asked, rl5::UnitRepresentation::Compiled)))
	{
		return false;
	}
	AddExpectedError(TEXT("a compiled unit was refused"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedError(TEXT("the rig was refused"), EAutomationExpectedErrorFlags::Contains, 1);
	const TSharedRef<FRL5Residency> Residency = FRL5Residency::Create(Image.ToSharedRef(), Two.Asked, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never,
		rl5::UnitRepresentation::Compiled, TEXT("cooked"));
	FRL5SharedRigsTestSeam::IssueOnAWorker(*Residency);
	const double Now = 100.0;
	Residency->KeepAlive(FRL5MeshLOD{0});
	const bool bEnded = Residency->HasFirstUseInFlight() && WaitUntil([&Residency]() { return Residency->IsTaskComplete(); });
	TOptional<UE::Tasks::FTaskEvent> Gate;
	const bool bLaunched = bEnded && FRL5SharedRigsTestSeam::EndFrame(*Residency, Now, nullptr, &Gate) && Residency->HasFirstUseInFlight()
		&& FRL5SharedRigsTestSeam::GetRepresentation(*Residency) == rl5::UnitRepresentation::Source && Gate.IsSet();
	FPlatformProcess::Sleep(0.1f);
	const bool bHeld = bLaunched && !Gate->IsCompleted() && !Residency->IsTaskComplete();
	if (Gate.IsSet())
	{
		Gate->Trigger();
	}
	TestTrue(TEXT("the take of the refused first use falls back to Source, and its Advance launches the first use under Source under the walk's gate"), bLaunched);
	TestTrue(TEXT("the first use under Source waits behind the gate, untriggered"), bHeld);
	const bool bTaken = WaitUntil([&Residency]() { return !Residency->HasTaskInFlight() || Residency->IsTaskComplete(); }) && FRL5SharedRigsTestSeam::EndFrame(*Residency, Now);
	const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Residency);
	TestTrue(*FString::Printf(TEXT("the gate triggered, the first use under Source runs and its take leaves the refusal Resident: %u first uses, %u fallbacks"), Record.NumFirstUses, Record.NumSourceFallbacks),
		bTaken && !Residency->HasTaskInFlight() && !Residency->GetRig().Rig.IsValid() && Residency->GetRig().Fetch == ERL5ImageFetch::Resident
		&& Record.NumFirstUses == 2u && Record.NumSourceFallbacks == 1u);
	return true;
}

#endif
