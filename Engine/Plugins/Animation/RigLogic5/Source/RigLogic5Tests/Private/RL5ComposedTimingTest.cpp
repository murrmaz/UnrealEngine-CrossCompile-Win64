// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "DNA3Asset.h"
#include "DNA3AssetUserData.h"
#include "DNA3Image.h"
#include "RL5AnimInstance.h"
#include "RL5AnimNodeFixture.h"
#include "RL5AuthoredRig.h"
#include "RL5Residency.h"
#include "RL5RigInstance.h"
#include "RL5RigLogic.h"
#include "RL5SharedRig.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Containers/ArrayView.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformTime.h"
#include "Misc/AutomationTest.h"
#include "Templates/UniquePtr.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

#include <n2io/PersistentId.h>
#include <n2io/Streaming.h>
#include <riglogic5/riglogic/Stats.h>
#include <riglogic5/types/AddressSpace.h>

namespace UE::RL5Module::ComposedTimingTests
{
	using namespace UE::RL5Module::Tests;

	// One component of the character: its mesh, the streamed asset its node evaluates, the source that
	// holds the asset's reads back, and the mesh LOD it runs at for each LOD of the character.
	struct FTimedComponent
	{
		FAnimNodeFixture Fixture;
		TStrongObjectPtr<UDNA3Asset> Asset;
		FHeldByteSource* Held = nullptr;
		int32 MeshLODs[FComposedRig::NumLODs] = {0, 1};
	};

	// What a component is built of.
	struct FTimedPart
	{
		const TCHAR* Prefixes[2];
		int32 NumPrefixes;
		TSharedPtr<FDNA3Image> Image;
		n2io::PersistentId Composition;
		int32 MeshLODs[FComposedRig::NumLODs];
	};

	// The fastest and the median of Seconds, in microseconds.
	struct FMicroseconds
	{
		double Fastest = 0.0;
		double Median = 0.0;
	};

	static FMicroseconds MicrosecondsOf(TArray<double>& Seconds)
	{
		Seconds.Sort();
		FMicroseconds Timing;
		if (Seconds.Num() > 0)
		{
			Timing.Fastest = Seconds[0] * 1.0e6;
			Timing.Median = Seconds[Seconds.Num() / 2] * 1.0e6;
		}
		return Timing;
	}

	static double SecondsSince(uint64 Cycles)
	{
		return FPlatformTime::ToSeconds64(FPlatformTime::Cycles64() - Cycles);
	}
}

// What a composed character costs under one node against the same two rigs as two assets under two nodes,
// each a streamed asset on a component of its own mesh: the one mesh of both assets' joints for the composed
// asset, a mesh an asset for the two. Timed on the game thread, lower is better: the components' evaluation
// at the character's two LODs - the member's component of the two at the mesh LOD the composition pairs -
// and the library's evaluate alone on instances of the same rigs; the arrival of a rig - the residency's move that
// issues its fetch and launches the task behind it, and, from the landing of its reads to a bound node, its move that
// takes what the task made and the update that binds the node, mapping and instance made in it - with the test's own
// wait for the task beside it, which may run the task on the waiting thread and which no thread makes in an engine frame,
// and the task that unloads alone, launched by the take, untimed; counted, the resident bytes of the image where the fetch lands and
// behind the rig; and, in nanoseconds, the end of a frame for a residency whose rig stands, by
// the nodes that report a LOD to it. The library's evaluate is the rig's, every raw control at 1. RL5_TEST_TIMING is the number of samples per
// measurement, a sample the mean of a batch of evaluations; an arrival is the median of fifteen.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AComposedCharacterIsTimed,
	"RigLogic5.RL5.Timing.AComposedCharacterIsTimedUnderOneNodeAndAsItsTwoAssetsUnderTwo",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AComposedCharacterIsTimed::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ComposedTimingTests;
	using EStatus = n2io::ReadResult::Status;

	const int32 NumEvaluations = FCString::Atoi(*FPlatformMisc::GetEnvironmentVariable(TEXT("RL5_TEST_TIMING")));
	if (NumEvaluations <= 0)
	{
		AddWarning(TEXT("skipped: RL5_TEST_TIMING is the number of samples to time"));
		return true;
	}
	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member);
	const FComposedRig ComposingAlone = AuthorComposedRig(*this, FComposedRig::Composing);
	const FComposedRig MemberAlone = AuthorComposedRig(*this, FComposedRig::Member);
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	if (!Whole.Image.IsValid() || !ComposingAlone.Image.IsValid() || !MemberAlone.Image.IsValid() || !TestNotNull(TEXT("the shared rigs are there"), Rigs))
	{
		return false;
	}
	const FTimedPart Composed[] = {{{TEXT(""), TEXT("body_")}, 2, Whole.Image, Whole.Composition, {0, 1}}};
	const FTimedPart Apart[] = {
		{{TEXT(""), nullptr}, 1, ComposingAlone.Image, n2io::PersistentId(), {0, 1}},
		{{TEXT("body_"), nullptr}, 1, MemberAlone.Image, n2io::PersistentId(), {static_cast<int32>(FComposedRig::MemberLODs[0]), static_cast<int32>(FComposedRig::MemberLODs[1])}}};
	// The first control of a rig, then its second: of the composing asset, then of the member.
	const float ControlValues[] = {1.0f, 0.5f, 0.75f, 0.25f};
	constexpr int32 NumArrivals = 15;
	const double Now = FPlatformTime::Seconds();

	for (int32 Setup = 0; Setup < 2; ++Setup)
	{
		const TCHAR* Name = Setup == 0 ? TEXT("one composed asset under one node") : TEXT("its two assets under two nodes");
		const TConstArrayView<FTimedPart> Parts = Setup == 0 ? TConstArrayView<FTimedPart>(Composed) : TConstArrayView<FTimedPart>(Apart);
		TArray<double> Launches;
		TArray<double> Takes;
		TArray<double> Binds;
		TArray<double> FirstEvaluations;
		TArray<double> Tasks;
		for (int32 Arrival = 0; Arrival < NumArrivals; ++Arrival)
		{
			TArray<TUniquePtr<FTimedComponent>> Components;
			int32 FirstControl = 0;
			double Launch = 0.0;
			bool bBound = true;
			// A task behind held reads is waited for by its residency's end: a refusal lands them first.
			const auto LandTheHeldReads = [&Components]()
			{
				for (const TUniquePtr<FTimedComponent>& Component : Components)
				{
					if (Component->Held != nullptr)
					{
						Component->Held->Release([](int32) { return EStatus::Cancelled; });
					}
				}
			};
			for (const FTimedPart& Part : Parts)
			{
				FTimedComponent& Component = *Components.Add_GetRef(MakeUnique<FTimedComponent>());
				Component.Fixture.BuildSkeletalMesh(TConstArrayView<const TCHAR*>(Part.Prefixes, Part.NumPrefixes));
				const TArray<uint8> Bytes(Part.Image->GetBytes());
				Component.Asset.Reset(MakeHeldAsset(Part.Image.ToSharedRef(), Bytes, Component.Held, Part.Composition));
				if (!TestTrue(*FString::Printf(TEXT("%s: an asset hands out the image streamed from a held source"), Name), Component.Asset.IsValid()))
				{
					LandTheHeldReads();
					return false;
				}
				UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Component.Fixture.Mesh.Get(), NAME_None, RF_Transient);
				UserData->DNA3Asset = Component.Asset.Get();
				Component.Fixture.Mesh->AddAssetUserData(UserData);
				Component.Fixture.BuildComponent(URL5AnimInstance::StaticClass());
				Component.Fixture.SetControls(TConstArrayView<float>(ControlValues + FirstControl, Part.NumPrefixes * FAuthoredRig::NumControls));
				FirstControl += Part.NumPrefixes * FAuthoredRig::NumControls;
				Component.MeshLODs[0] = Part.MeshLODs[0];
				Component.MeshLODs[1] = Part.MeshLODs[1];
				// The LOD the node's bind reports and the frame's end that issues the fetch and launches the task behind it.
				Component.Fixture.Tick();
				const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Component.Asset);
				if (!TestTrue(*FString::Printf(TEXT("%s: the asset has its residency"), Name), Residency.IsValid()))
				{
					LandTheHeldReads();
					return false;
				}
				const uint64 Start = FPlatformTime::Cycles64();
				const bool bLaunched = Residency->Advance(Now, Now);
				Launch += SecondsSince(Start);
				bBound &= bLaunched && Residency->HasTaskInFlight() && Component.Held->NumHeld() > 0;
			}
			// Every read landed once every fetch is issued.
			for (const TUniquePtr<FTimedComponent>& Component : Components)
			{
				Component->Held->Release([](int32) { return EStatus::Done; });
			}

			double Take = 0.0;
			double Bind = 0.0;
			double FirstEvaluation = 0.0;
			double Task = 0.0;
			uint64 NumBytesAtTheLanding = 0;
			for (const TUniquePtr<FTimedComponent>& Component : Components)
			{
				const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Component->Asset);
				uint64 Start = FPlatformTime::Cycles64();
				Residency->WaitForTask();
				Task += SecondsSince(Start);
				// Counted through the locked image the ended task hands back: from the launch to the take the task holds it.
				NumBytesAtTheLanding += Residency->IsTaskComplete() ? ResidentSizeOf(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(*Residency)) : 0u;
				Start = FPlatformTime::Cycles64();
				const bool bTaken = Residency->Advance(Now, Now);
				Take += SecondsSince(Start);
				Start = FPlatformTime::Cycles64();
				Component->Fixture.AnimInstance->UpdateAnimation(1.0f / 30.0f, false);
				Bind += SecondsSince(Start);
				// The take's Advance launched the task that unloads alone, untimed: the frame's end behind it takes it.
				Residency->WaitForTask();
				const bool bUnloadTaken = Residency->Advance(Now, Now) && !Residency->HasTaskInFlight();
				const bool bStill = !Residency->Advance(Now, Now);
				// The bind made no rig instance: the evaluation behind it makes it, on the thread that evaluates.
				Start = FPlatformTime::Cycles64();
				Component->Fixture.Evaluate();
				FirstEvaluation += SecondsSince(Start);
				bBound &= bTaken && bUnloadTaken && bStill && Component->Fixture.Native()->GetRigInstance() != nullptr;
			}
			if (!TestTrue(*FString::Printf(TEXT("%s: behind the move that launches the task with its fetch, the take and the update every node is bound, the unload its take launched is taken behind them, and the frame's end behind that moves nothing"), Name), bBound))
			{
				return false;
			}
			Launches.Add(Launch);
			Takes.Add(Take);
			Binds.Add(Bind);
			FirstEvaluations.Add(FirstEvaluation);
			Tasks.Add(Task);
			if (Arrival != 0)
			{
				continue;
			}

			uint64 NumResidentBytes = 0;
			// The assets keep no stored pieces beside their streamed images: the images' own length.
			int64 NumImageBytes = 0;
			for (const FTimedPart& Part : Parts)
			{
				NumImageBytes += Part.Image->GetBytes().Num();
			}
			uint32 NumUnits = 0;
			uint32 NumSteps = 0;
			TArray<TSharedPtr<FRL5SharedRig>> Shared;
			for (const TUniquePtr<FTimedComponent>& Component : Components)
			{
				const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Component->Asset);
				Shared.Add(Residency->GetRig().Rig);
				NumResidentBytes += Residency->GetResidentSize();
				const rl5::Stats Stats = Shared.Last()->GetRigLogic().GetStats();
				NumUnits += Stats.numUnits;
				NumSteps += Stats.numSteps;
			}
			AddInfo(FString::Printf(TEXT("timing | %s | bytes | resident at the landing %llu | resident behind the rig %llu | stored image %lld | rig units %u | plan steps %u"),
				Name, NumBytesAtTheLanding, NumResidentBytes, NumImageBytes, NumUnits, NumSteps));

			// The end of a frame for one residency whose rig stands, by the nodes that report a LOD to it beside its node: the
			// move alone, and with each node reporting LOD 0 ahead of it. Nanoseconds.
			if (Setup == 0)
			{
				const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*Components[0]->Asset);
				constexpr int32 FrameBatch = 32;
				for (const int32 NumNodes : {1, 10, 100})
				{
					TArray<double> Ends;
					TArray<double> Frames;
					Ends.Reserve(NumEvaluations);
					Frames.Reserve(NumEvaluations);
					bool bStill = true;
					for (int32 Index = -NumEvaluations / 10; Index < NumEvaluations; ++Index)
					{
						uint64 Start = FPlatformTime::Cycles64();
						for (int32 Repeat = 0; Repeat < FrameBatch; ++Repeat)
						{
							bStill &= !FRL5SharedRigsTestSeam::EndFrame(*Residency, Now);
						}
						const double End = SecondsSince(Start) / FrameBatch;
						Start = FPlatformTime::Cycles64();
						for (int32 Repeat = 0; Repeat < FrameBatch; ++Repeat)
						{
							for (int32 Node = 0; Node < NumNodes; ++Node)
							{
								Residency->KeepAlive(FRL5MeshLOD{0});
							}
							bStill &= !FRL5SharedRigsTestSeam::EndFrame(*Residency, Now);
						}
						const double Frame = SecondsSince(Start) / FrameBatch;
						if (Index >= 0)
						{
							Ends.Add(End);
							Frames.Add(Frame);
						}
					}
					TestTrue(*FString::Printf(TEXT("%s: no frame's end moved the residency whose rig stands"), Name), bStill);
					const FMicroseconds End = MicrosecondsOf(Ends);
					const FMicroseconds Frame = MicrosecondsOf(Frames);
					AddInfo(FString::Printf(TEXT("timing | %d nodes | frame's end ns | the move alone median %.1f | each node reporting its LOD and the move median %.1f | samples %d"),
						NumNodes, End.Median * 1000.0, Frame.Median * 1000.0, NumEvaluations));
				}
			}

			// Bind's cost a node: a steady frame end's binds, which bind nothing, at 100 and 200 nodes, and the bind an
			// initialization runs, which compares the mesh's names; with the instance's creation the record holds.
			// Microseconds.
			if (Setup == 0)
			{
				const FRL5AnimInstanceProxy& Proxy = FNativeHost::ProxyOf(*Components[0]->Fixture.Native());
				FAnimNode_RL5& Node = FNativeHost::NodeOf(*Components[0]->Fixture.Native());
				const UAnimInstance* AnimInstance = Components[0]->Fixture.AnimInstance.Get();
				for (const int32 NumNodes : {100, 200})
				{
					TArray<double> NodeBinds;
					TArray<double> Initializations;
					NodeBinds.Reserve(NumEvaluations);
					Initializations.Reserve(NumEvaluations);
					for (int32 Index = -NumEvaluations / 10; Index < NumEvaluations; ++Index)
					{
						uint64 Start = FPlatformTime::Cycles64();
						for (int32 Each = 0; Each < NumNodes; ++Each)
						{
							FRL5SharedRigsTestSeam::BindAtFrameEnd();
						}
						const double Steady = SecondsSince(Start) / NumNodes;
						Start = FPlatformTime::Cycles64();
						Node.OnInitializeAnimInstance(&Proxy, AnimInstance);
						const double Initialized = SecondsSince(Start);
						if (Index >= 0)
						{
							NodeBinds.Add(Steady);
							Initializations.Add(Initialized);
						}
					}
					const FMicroseconds Steady = MicrosecondsOf(NodeBinds);
					const FMicroseconds Initialized = MicrosecondsOf(Initializations);
					const auto Record = FRL5SharedRigsTestSeam::GetEvaluationRecord(Node);
					AddInfo(FString::Printf(TEXT("timing | %d nodes | bind us a node | steady median %.3f fastest %.3f | the initialization's bind median %.2f | instance creation mean %.2f | samples %d"),
						NumNodes, Steady.Median, Steady.Fastest, Initialized.Median, Record.NumCreates > 0 ? Record.CreateSeconds / Record.NumCreates * 1.0e6 : -1.0, NumEvaluations));
				}
			}

			for (int32 LOD = 0; LOD < static_cast<int32>(FComposedRig::NumLODs); ++LOD)
			{
				TArray<TUniquePtr<FRL5RigInstance>> Instances;
				bool bAtTheLOD = true;
				for (int32 Index = 0; Index < Components.Num(); ++Index)
				{
					FTimedComponent& Component = *Components[Index];
					Component.Fixture.SetMeshLOD(Component.MeshLODs[LOD]);
					Component.Fixture.Tick();
					const FRL5RigInstance* Evaluated = Component.Fixture.Native()->GetRigInstance();
					bAtTheLOD &= Evaluated != nullptr && Evaluated->GetLibraryInstance().lod(0u) == static_cast<uint32>(Component.MeshLODs[LOD]);
					TUniquePtr<FRL5RigInstance>& Instance = Instances.Add_GetRef(FRL5RigInstance::Create(Shared[Index]->GetRigLogic(), 1));
					bAtTheLOD &= Instance.IsValid() && Instance->GetLibraryInstance().setLOD(0u, static_cast<uint32>(Component.MeshLODs[LOD]));
					if (Instance.IsValid())
					{
						for (const n2io::PersistentId Control : Shared[Index]->GetRigLogic().GetLibraryRig().controls(rl5::ControlType::Raw))
						{
							Instance->GetLibraryInstance().setControl(0u, Control, 1.0f);
						}
					}
				}
				if (!TestTrue(*FString::Printf(TEXT("%s: every node evaluates at the LOD the character's LOD %d asks of it"), Name, LOD), bAtTheLOD))
				{
					return false;
				}
				TArray<double> Evaluations;
				TArray<double> LibraryEvaluations;
				Evaluations.Reserve(NumEvaluations);
				LibraryEvaluations.Reserve(NumEvaluations);
				// A timed sample is a batch, its time divided by the batch: one evaluation is a few ticks of the clock.
				// A tenth more samples first, untimed.
				constexpr int32 Batch = 32;
				for (int32 Index = -NumEvaluations / 10; Index < NumEvaluations; ++Index)
				{
					uint64 Start = FPlatformTime::Cycles64();
					for (int32 Repeat = 0; Repeat < Batch; ++Repeat)
					{
						for (const TUniquePtr<FTimedComponent>& Component : Components)
						{
							Component->Fixture.Evaluate();
						}
					}
					const double Evaluation = SecondsSince(Start) / Batch;
					Start = FPlatformTime::Cycles64();
					for (int32 Repeat = 0; Repeat < Batch; ++Repeat)
					{
						for (int32 Rig = 0; Rig < Instances.Num(); ++Rig)
						{
							Shared[Rig]->GetRigLogic().Evaluate(*Instances[Rig]);
						}
					}
					const double LibraryEvaluation = SecondsSince(Start) / Batch;
					if (Index >= 0)
					{
						Evaluations.Add(Evaluation);
						LibraryEvaluations.Add(LibraryEvaluation);
					}
				}
				const FMicroseconds Node = MicrosecondsOf(Evaluations);
				const FMicroseconds Library = MicrosecondsOf(LibraryEvaluations);
				AddInfo(FString::Printf(TEXT("timing | %s | character LOD %d | node evaluation fastest %.3f | node evaluation median %.3f | library evaluate alone fastest %.4f | library evaluate alone median %.4f | samples %d"),
					Name, LOD, Node.Fastest, Node.Median, Library.Fastest, Library.Median, NumEvaluations));
			}
		}
		const FMicroseconds Launch = MicrosecondsOf(Launches);
		const FMicroseconds Take = MicrosecondsOf(Takes);
		const FMicroseconds Bind = MicrosecondsOf(Binds);
		const FMicroseconds FirstEvaluation = MicrosecondsOf(FirstEvaluations);
		const FMicroseconds Task = MicrosecondsOf(Tasks);
		AddInfo(FString::Printf(TEXT("timing | %s | arrival | launch median %.2f | take median %.2f | bind median %.2f | game thread median sum %.2f | wait for the task median %.2f | first evaluation behind the bind, making the rig instance, median %.2f | arrivals %d"),
			Name, Launch.Median, Take.Median, Bind.Median, Launch.Median + Take.Median + Bind.Median, Task.Median, FirstEvaluation.Median, NumArrivals));
	}
	return true;
}

#endif
