// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "DNA3Asset.h"
#include "DNA3Image.h"
#include "DNA3ImageTestSeam.h"
#include "DNA3Module.h"
#include "RL5AuthoredRig.h"
#include "RL5MeshMapping.h"
#include "RL5Residency.h"
#include "RL5ResidencyStats.h"
#include "RL5RigInstance.h"
#include "RL5RigLogic.h"
#include "RL5ScriptResult.h"
#include "RL5SharedRig.h"
#include "RL5SharedRigsTestSeam.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Async/Async.h"
#include "Containers/Ticker.h"
#include "Engine/Engine.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/AutomationTest.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

#include <n2io/PersistentId.h>
#include <pma/ScopedPtr.h>
#include <riglogic5/riglogic/RigInstance.h>
#include <riglogic5/riglogic/RigLogic.h>
#include <riglogic5/types/AddressSpace.h>

#include <limits>

namespace UE::RL5Module::ScriptEvaluationTests
{
	using namespace UE::RL5Module::Tests;

	using FOutputsByName = TMap<FName, TArray<float>>;

	// The authored rig's raw controls by the curves a script names them by, and their values: the second past the range,
	// which the call clamps.
	TArray<float> AskedValues()
	{
		return {0.25f, 1.5f};
	}

	TArray<float> ClampedValues()
	{
		return {0.25f, 1.0f};
	}

	TArray<FName> ControlCurves()
	{
		return TArray<FName>(FAuthoredRig::ControlCurves());
	}

	// A transient asset of Rig's whole image, its residency on demand.
	UDNA3Asset* ImportWhole(const FAuthoredRig& Rig)
	{
		UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
		if (!Asset->Import(Rig.Image.ToSharedRef()))
		{
			Asset->MarkAsGarbage();
			return nullptr;
		}
		return Asset;
	}

	// The outputs of an instance of Rig made here, at LOD with Authored's raw controls at Values, read by object id
	// through the library's own getters: each joint's ten attributes, each channel's weight, the animated map's, by the
	// names the authored rig gives them. Empty where a step is refused.
	FOutputsByName OutputsOfTheInstance(const FRL5SharedRig& Rig, const FAuthoredRig& Authored, TConstArrayView<float> Values, uint32 LOD)
	{
		FOutputsByName Outputs;
		const TUniquePtr<FRL5RigInstance> Instance = FRL5RigInstance::Create(Rig.GetRigLogic(), 1u);
		if (!Instance.IsValid() || !Instance->GetLibraryInstance().setLOD(0u, LOD))
		{
			return Outputs;
		}
		rl5::RigInstance& Library = Instance->GetLibraryInstance();
		for (int32 Control = 0; Control < FAuthoredRig::NumControls; ++Control)
		{
			if (!Library.setControl(0u, Authored.ControlIds[Control], Values[Control]))
			{
				return Outputs;
			}
		}
		if (!Rig.GetRigLogic().Evaluate(*Instance))
		{
			return Outputs;
		}
		for (int32 Joint = 0; Joint < FAuthoredRig::NumJoints; ++Joint)
		{
			TArray<float>& Of = Outputs.Add(FName(FAuthoredRig::Joints()[Joint].Name));
			for (const rl5::JointAttribute Attribute : UE::RL5Module::JointAttributes)
			{
				Of.Add(Library.transform(0u, Authored.JointIds[Joint], Attribute));
			}
		}
		const rl5::RigLogic& LibraryRig = Rig.GetRigLogic().GetLibraryRig();
		const pma::ScopedPtr<rl5::Binding> Binding = pma::makeScoped<rl5::Binding>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
		const auto ReadBound = [&](rl5::AddressSpace Space, n2io::PersistentId Id, FName Name)
		{
			float Value = 0.0f;
			if (LibraryRig.bind(Binding.get(), Space, rl5::ConstArrayView<n2io::PersistentId>(&Id, 1)) && Library.bound(0u, *Binding, rl5::ArrayView<float>(&Value, 1)))
			{
				Outputs.Add(Name, {Value});
			}
		};
		for (int32 Channel = 0; Channel < FAuthoredRig::NumControls; ++Channel)
		{
			ReadBound(rl5::AddressSpace::BlendShapeWeight, Authored.ChannelIds[Channel], FAuthoredRig::MorphTargetCurves()[Channel]);
		}
		ReadBound(rl5::AddressSpace::AnimatedMap, Authored.AnimatedMapId, FAuthoredRig::AnimatedMapCurve());
		return Outputs;
	}

	// Whether Value holds the three output spaces, every object of Expected once, each run of values bit for bit
	// Expected's.
	bool IsTheInstancesOutputs(const FRL5EvaluationValue& Value, const FOutputsByName& Expected)
	{
		const FName Spaces[] = {TEXT("Transform"), TEXT("BlendShapeWeight"), TEXT("AnimatedMap")};
		bool bSame = Value.Outputs.Num() == UE_ARRAY_COUNT(Spaces) && Expected.Num() == FAuthoredRig::NumJoints + FAuthoredRig::NumControls + 1;
		int32 NumNames = 0;
		for (int32 Space = 0; bSame && Space < Value.Outputs.Num(); ++Space)
		{
			const FRL5EvaluationOutputs& Outputs = Value.Outputs[Space];
			const int32 Run = Outputs.NumValuesPerName;
			bSame = Outputs.AddressSpace == Spaces[Space] && Outputs.Values.Num() == Outputs.Names.Num() * Run;
			for (int32 Index = 0; bSame && Index < Outputs.Names.Num(); ++Index)
			{
				const TArray<float>* Of = Expected.Find(Outputs.Names[Index]);
				bSame = Of != nullptr && Of->Num() == Run && FMemory::Memcmp(Of->GetData(), Outputs.Values.GetData() + Index * Run, Run * sizeof(float)) == 0;
				++NumNames;
			}
		}
		return bSame && NumNames == Expected.Num();
	}

	bool AnyNotZero(const FOutputsByName& Outputs)
	{
		for (const TPair<FName, TArray<float>>& Each : Outputs)
		{
			if (Each.Value.ContainsByPredicate([](float Value) { return Value != 0.0f; }))
			{
				return true;
			}
		}
		return false;
	}

	// What a refusal must leave as it stood: the residency, its rig and the rig's authored values, and what GetStats and
	// the seam read of the residency.
	struct FStanding
	{
		explicit FStanding(URL5SharedRigs& Rigs, UDNA3Asset& Asset)
		{
			Holder = Rigs.GetResidency(Asset);
			Residency = Holder.Get();
			if (Residency == nullptr)
			{
				return;
			}
			const FRL5ResidencyStats Stats = Residency->GetStats();
			Figures = {Stats.MinMeshLODInUse, Stats.FirstResidentRigLOD, Stats.NumRigLODs, Stats.bTaskInFlight ? 1 : 0, Stats.bFetchInFlight ? 1 : 0,
				static_cast<int32>(FRL5SharedRigsTestSeam::GetNumRebindsAsked(*Residency)), FRL5SharedRigsTestSeam::GetFinestLODAlive(*Residency),
				FRL5SharedRigsTestSeam::IsRigTaken(*Residency) ? 1 : 0};
			Rig = Residency->GetRig().Rig.Get();
			if (Rig != nullptr)
			{
				for (const rl5::AddressSpace Space : {rl5::AddressSpace::Control, rl5::AddressSpace::Transform, rl5::AddressSpace::BlendShapeWeight, rl5::AddressSpace::AnimatedMap, rl5::AddressSpace::Mask})
				{
					Authored.Append(Rig->GetRigLogic().GetValues(Space));
				}
			}
		}

		bool operator==(const FStanding& Other) const
		{
			return Residency == Other.Residency && Rig == Other.Rig && Figures == Other.Figures && Authored.Num() == Other.Authored.Num()
				&& FMemory::Memcmp(Authored.GetData(), Other.Authored.GetData(), Authored.Num() * sizeof(float)) == 0;
		}

		TSharedPtr<FRL5Residency> Holder;
		const FRL5Residency* Residency = nullptr;
		const FRL5SharedRig* Rig = nullptr;
		TArray<int32> Figures;
		TArray<float> Authored;
	};

	// Frame ends and core ticks, as the engine loop makes them, until Evaluation completes: half a minute at most.
	bool TickUntilComplete(URL5SharedRigs& Rigs, const URL5EvaluationResult& Evaluation)
	{
		return WaitUntil([&Rigs, &Evaluation]()
		{
			FRL5SharedRigsTestSeam::Advance(Rigs, FPlatformTime::Seconds());
			FTSTicker::GetCoreTicker().Tick(0.0f);
			return Evaluation.bIsComplete;
		});
	}

	bool BeginsWith(const URL5EvaluationResult& Evaluation, const TCHAR* StatusName)
	{
		return Evaluation.bIsComplete && Evaluation.Error.StartsWith(FString(StatusName) + TEXT(":"));
	}
}

// evaluate_once over a rig that stands gives, at LOD 0 and LOD 1, every output space the rig has by name, bit for bit
// what an instance of the same rig made here gives for the same controls read by id through the library's getters; a
// value past [0, 1] is clamped as a node reads it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ScriptEvaluationIsTheRigInstancesEvaluation,
	"RigLogic5.RL5.ScriptEvaluation.EvaluateOnceGivesWhatTheRigsOwnInstanceGivesAtEachLODInEveryOutputSpace",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ScriptEvaluationIsTheRigInstancesEvaluation::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ScriptEvaluationTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	UDNA3Asset* Asset = Rig.Image.IsValid() ? ImportWhole(Rig) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs) || !TestNotNull(TEXT("an asset takes the image"), Asset))
	{
		return false;
	}
	const FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset);
	if (!TestTrue(TEXT("the rig stands"), Taken.Rig.IsValid()))
	{
		Asset->MarkAsGarbage();
		return false;
	}
	for (const uint32 LOD : {0u, 1u})
	{
		const TStrongObjectPtr<URL5EvaluationResult> Evaluation(Rigs->EvaluateOnce(Asset, ControlCurves(), AskedValues(), static_cast<int32>(LOD)));
		const FOutputsByName Expected = OutputsOfTheInstance(*Taken.Rig, Rig, ClampedValues(), LOD);
		TestTrue(*FString::Printf(TEXT("LOD %u: complete inside the call, Ok, no error"), LOD),
			Evaluation->bIsComplete && Evaluation->Error.IsEmpty() && Evaluation->Value.Result.Status == EDNA3ScriptStatus::Ok);
		TestTrue(*FString::Printf(TEXT("LOD %u: every output space by name, bit for bit the instance's"), LOD), IsTheInstancesOutputs(Evaluation->Value, Expected));
		if (LOD == 0u)
		{
			TestTrue(TEXT("LOD 0: the controls move outputs: the pin is not of zeros"), AnyNotZero(Expected));
			TestFalse(TEXT("LOD 0: the clamp is the instance's at 1, not at 1.5"), IsTheInstancesOutputs(Evaluation->Value, OutputsOfTheInstance(*Taken.Rig, Rig, AskedValues(), LOD)));
		}
	}
	Asset->MarkAsGarbage();
	return true;
}

// evaluate_once over a streamed asset whose fetch the test holds is not complete inside the call; behind the reads'
// landing the core ticker completes it, Ok, bit for bit the instance's outputs. Behind reads that fail it completes
// RigRefused, saying the image did not arrive.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ScriptEvaluationCompletesFromTheTicker,
	"RigLogic5.RL5.ScriptEvaluation.APendingRigsEvaluationCompletesFromTheTickerOnceTheRigStandsOrIsRefused",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ScriptEvaluationCompletesFromTheTicker::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ScriptEvaluationTests;
	using EStatus = n2io::ReadResult::Status;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	if (!Rig.Image.IsValid() || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	for (const bool bLands : {true, false})
	{
		FHeldByteSource* Held = nullptr;
		UDNA3Asset* Asset = MakeHeldAsset(Rig.Image.ToSharedRef(), Bytes, Held);
		if (!TestNotNull(TEXT("an asset hands out the image streamed from the held source"), Asset))
		{
			return false;
		}
		const TCHAR* What = bLands ? TEXT("reads that land") : TEXT("reads that fail");
		if (!bLands)
		{
			AddExpectedErrorPlain(Asset->GetPathName() + TEXT(": the DNA3 asset's image did not arrive: the fetch of its units failed"), EAutomationExpectedErrorFlags::Contains, 1);
		}
		const TStrongObjectPtr<URL5EvaluationResult> Evaluation(Rigs->EvaluateOnce(Asset, ControlCurves(), AskedValues(), 0));
		FRL5SharedRigsTestSeam::Advance(*Rigs, FPlatformTime::Seconds());
		FTSTicker::GetCoreTicker().Tick(0.0f);
		TestTrue(*FString::Printf(TEXT("%s: not complete while the reads are held, its fetch issued"), What), !Evaluation->bIsComplete && Held->NumHeld() > 0);
		Held->Release([bLands](int32) { return bLands ? EStatus::Done : EStatus::Failed; });
		TestTrue(*FString::Printf(TEXT("%s: the ticker completes it"), What), TickUntilComplete(*Rigs, *Evaluation));
		if (bLands)
		{
			const FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset);
			TestTrue(TEXT("reads that land: Ok, bit for bit the instance's outputs"), Evaluation->Error.IsEmpty() && Evaluation->Value.Result.Status == EDNA3ScriptStatus::Ok
				&& Taken.Rig.IsValid() && IsTheInstancesOutputs(Evaluation->Value, OutputsOfTheInstance(*Taken.Rig, Rig, ClampedValues(), 0u)));
		}
		else
		{
			TestTrue(TEXT("reads that fail: RigRefused, the image did not arrive, no outputs"), BeginsWith(*Evaluation, TEXT("RigRefused"))
				&& Evaluation->Value.Result.Status == EDNA3ScriptStatus::RigRefused && Evaluation->Value.Result.Message.Contains(TEXT("did not arrive")) && Evaluation->Value.Outputs.IsEmpty());
		}
		Asset->MarkAsGarbage();
	}
	return true;
}

// Each refusal of evaluate_once completes inside the call with its status first in the error, the value's result
// beside it, and leaves the residency, its rig and the rig's authored values as they stood: a null asset, a negative
// LOD, unequal lengths, a value not finite, the control's DNA name in place of its curve, a LOD past the rig's; an asset
// with no image is NoResidency and makes none.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ScriptEvaluationRefusalsChangeNothing,
	"RigLogic5.RL5.ScriptEvaluation.EachRefusalOfEvaluateOnceNamesItsStatusAndChangesNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ScriptEvaluationRefusalsChangeNothing::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ScriptEvaluationTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	UDNA3Asset* Asset = Rig.Image.IsValid() ? ImportWhole(Rig) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs) || !TestNotNull(TEXT("an asset takes the image"), Asset)
		|| !TestTrue(TEXT("the rig stands"), FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset).Rig.IsValid()))
	{
		return false;
	}
	struct FCase
	{
		const TCHAR* What;
		UDNA3Asset* Asset;
		TArray<FName> Names;
		TArray<float> Values;
		int32 LOD;
		const TCHAR* Named;
	};
	const TArray<FCase> Cases = {
		{TEXT("a null asset"), nullptr, ControlCurves(), AskedValues(), 0, TEXT("None")},
		{TEXT("a negative LOD"), Asset, ControlCurves(), AskedValues(), -1, TEXT("-1")},
		{TEXT("unequal lengths"), Asset, ControlCurves(), {0.5f}, 0, TEXT("2 control names and 1 control values")},
		{TEXT("a value not finite"), Asset, ControlCurves(), {0.5f, std::numeric_limits<float>::quiet_NaN()}, 0, TEXT("CTRL_expressions_browUp")},
		{TEXT("the control's DNA name"), Asset, {FName(FAuthoredRig::ControlNames()[0])}, {0.5f}, 0, FAuthoredRig::ControlNames()[0]},
		{TEXT("a LOD past the rig's"), Asset, ControlCurves(), AskedValues(), 2, TEXT("lod 2")},
	};
	for (const FCase& Case : Cases)
	{
		const FStanding Before(*Rigs, *Asset);
		const TStrongObjectPtr<URL5EvaluationResult> Evaluation(Rigs->EvaluateOnce(Case.Asset, Case.Names, Case.Values, Case.LOD));
		TestTrue(*FString::Printf(TEXT("%s: InvalidArgument inside the call, naming %s"), Case.What, Case.Named), BeginsWith(*Evaluation, TEXT("InvalidArgument"))
			&& Evaluation->Value.Result.Status == EDNA3ScriptStatus::InvalidArgument && Evaluation->Error.Contains(Case.Named) && Evaluation->Value.Outputs.IsEmpty());
		TestTrue(*FString::Printf(TEXT("%s: the residency, its rig and the rig's authored values stand as they stood"), Case.What), Before.Residency != nullptr && FStanding(*Rigs, *Asset) == Before);
	}
	UDNA3Asset* NoImage = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	const TStrongObjectPtr<URL5EvaluationResult> Evaluation(Rigs->EvaluateOnce(NoImage, ControlCurves(), AskedValues(), 0));
	TestTrue(TEXT("an asset with no image: NoResidency inside the call, none made"), BeginsWith(*Evaluation, TEXT("NoResidency"))
		&& Evaluation->Value.Result.Status == EDNA3ScriptStatus::NoResidency && !UE::RL5Module::GetResidencyStats(*NoImage).IsSet());
	NoImage->MarkAsGarbage();
	Asset->MarkAsGarbage();
	return true;
}

// evaluate_once called off the game thread makes no object, returns null and makes no residency.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ScriptEvaluationOffTheGameThread,
	"RigLogic5.RL5.ScriptEvaluation.EvaluateOnceOffTheGameThreadMakesNoObjectAndNoResidency",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ScriptEvaluationOffTheGameThread::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ScriptEvaluationTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	UDNA3Asset* Asset = Rig.Image.IsValid() ? ImportWhole(Rig) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs) || !TestNotNull(TEXT("an asset takes the image"), Asset))
	{
		return false;
	}
	const TArray<FName> Names = ControlCurves();
	bool bOffThread = false;
	bool bMadeAnObject = true;
	// A thread of its own: a task waited for on the game thread may run on it.
	Async(EAsyncExecution::Thread, [Rigs, Asset, &Names, &bOffThread, &bMadeAnObject]()
	{
		bOffThread = !IsInGameThread();
		bMadeAnObject = Rigs->EvaluateOnce(Asset, Names, AskedValues(), 0) != nullptr;
	}).Wait();
	TestTrue(TEXT("premise: the call ran off the game thread"), bOffThread);
	TestFalse(TEXT("no object is made: null"), bMadeAnObject);
	TestTrue(TEXT("no residency is made"), !UE::RL5Module::GetResidencyStats(*Asset).IsSet());
	Asset->MarkAsGarbage();
	return true;
}

// get_rig_stats of a standing rig is, member for member, the rl5::Stats the console listing reads of it;
// get_compiled_units_status says the residency's representation and, for a rig compiled from source, how many of its
// units compile from source. An asset with no residency is NoResidency for both and none is made.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ScriptEvaluationRigStats,
	"RigLogic5.RL5.ScriptEvaluation.TheRigStatsAreTheListingsAndTheCompiledUnitsStatusCountsTheUnitsFromSource",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ScriptEvaluationRigStats::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ScriptEvaluationTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	UDNA3Asset* Asset = Rig.Image.IsValid() ? ImportWhole(Rig) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs) || !TestNotNull(TEXT("an asset takes the image"), Asset))
	{
		return false;
	}
	const FRL5RigStats Before = Rigs->GetRigStats(Asset);
	const FRL5CompiledUnitsStatus UnitsBefore = Rigs->GetCompiledUnitsStatus(Asset);
	TestTrue(TEXT("no residency: NoResidency for both, and none is made"), Before.Result.Status == EDNA3ScriptStatus::NoResidency
		&& UnitsBefore.Result.Status == EDNA3ScriptStatus::NoResidency && !UnitsBefore.bHasResidency && !UE::RL5Module::GetResidencyStats(*Asset).IsSet());
	TestTrue(TEXT("a null asset: InvalidArgument"), Rigs->GetRigStats(nullptr).Result.Status == EDNA3ScriptStatus::InvalidArgument
		&& Rigs->GetCompiledUnitsStatus(nullptr).Result.Status == EDNA3ScriptStatus::InvalidArgument);
	const FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset);
	if (!TestTrue(TEXT("the rig stands"), Taken.Rig.IsValid()))
	{
		Asset->MarkAsGarbage();
		return false;
	}
	const rl5::Stats Of = Taken.Rig->GetRigLogic().GetStats();
	const rl5::ActiveFeatures Active = Taken.Rig->GetRigLogic().GetLibraryRig().configuration().active();
	const FRL5RigStats Stats = Rigs->GetRigStats(Asset);
	TestTrue(TEXT("Ok, the rig's rl5::Stats, the kernels its configuration runs and its LOD count, no lanes"), Stats.Result.Status == EDNA3ScriptStatus::Ok
		&& static_cast<uint8>(Stats.InstructionSet) == static_cast<uint8>(Active.instructionSet) && static_cast<uint8>(Stats.FloatingPointType) == static_cast<uint8>(Active.floatingPointType)
		&& static_cast<uint8>(Stats.FloatingPointModel) == static_cast<uint8>(Active.floatingPointModel)
		&& Stats.NumLODs == static_cast<int64>(Taken.Rig->GetRigLogic().GetLibraryRig().lods().length()) && Stats.NumUnits == Of.numUnits && Stats.NumSteps == Of.numSteps && Stats.NumOrderedLODs == Of.numOrderedLODs
		&& Stats.NumControlSlots == Of.numControlSlots && Stats.NumTransformSlots == Of.numTransformSlots && Stats.NumBlendShapeWeightSlots == Of.numBlendShapeWeightSlots
		&& Stats.NumAnimatedMapSlots == Of.numAnimatedMapSlots && Stats.NumMaskSlots == Of.numMaskSlots && Stats.NumIntermediateSlots == Of.numIntermediateSlots
		&& Stats.NumLanes == 0 && Stats.NumRestoredUnits == Of.numRestoredUnits && Stats.NumRefusedUnits == Of.numRefusedUnits
		&& Stats.NumDamagedUnits == Of.numDamagedUnits && Stats.NumAdaptedUnits == Of.numAdaptedUnits && Stats.NumBlockLayoutUnits == Of.numBlockLayoutUnits);
	TestTrue(TEXT("the authored rig is not a rig of nothing: two LODs, units, slots"), Stats.NumLODs == 2 && Stats.NumUnits > 0 && Stats.NumTransformSlots > 0);
	const FRL5CompiledUnitsStatus Units = Rigs->GetCompiledUnitsStatus(Asset);
	const uint32 NumFromSource = Of.numUnits - Of.numRestoredUnits;
	const ERL5UnitRepresentation Representation = FRL5SharedRigsTestSeam::GetRepresentation(*Rigs->GetResidency(*Asset)) == rl5::UnitRepresentation::Compiled
		? ERL5UnitRepresentation::Compiled : ERL5UnitRepresentation::Source;
	TestTrue(TEXT("the compiled units' status: Ok, the residency's representation, and Ok or the count from source"), Units.Result.Status == EDNA3ScriptStatus::Ok
		&& Units.bHasResidency && Units.Representation == Representation
		&& (NumFromSource == 0u ? Units.Status == TEXT("Ok") : Units.Status.StartsWith(FString::Printf(TEXT("%u of its %u units compile from source"), NumFromSource, Of.numUnits))));
	Asset->MarkAsGarbage();
	return true;
}

#endif
