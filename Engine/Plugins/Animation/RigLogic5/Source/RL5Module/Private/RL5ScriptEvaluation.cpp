// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RL5ScriptEvaluation.h"

#include "Containers/Ticker.h"
#include "DNA3Asset.h"
#include "DNA3Image.h"
#include "DNA3Module.h"
#include "DNA3RigLODs.h"
#include "Engine/Engine.h"
#include "Kismet/KismetSystemLibrary.h"
#include "RL5KeptAlive.h"
#include "RL5MeshMapping.h"
#include "RL5Residency.h"
#include "RL5ResidencyStats.h"
#include "RL5Result.h"
#include "RL5RigInstance.h"
#include "RL5RigLogic.h"
#include "RL5SharedRig.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/WeakObjectPtr.h"

#include <n2io/PersistentId.h>
#include <pma/ScopedPtr.h>
#include <riglogic5/riglogic/RigInstance.h>
#include <riglogic5/riglogic/RigLogic.h>
#include <riglogic5/riglogic/Stats.h>
#include <riglogic5/types/AddressSpace.h>

namespace UE::RL5Module::Private
{
	static FDNA3ScriptResult Refusal(EDNA3ScriptStatus Status, const FString& Message)
	{
		FDNA3ScriptResult Result;
		Result.Status = Status;
		Result.Message = Message;
		return Result;
	}

	static FRL5EvaluationValue RefusedValue(EDNA3ScriptStatus Status, const FString& Message)
	{
		FRL5EvaluationValue Value;
		Value.Result = Refusal(Status, Message);
		return Value;
	}

	// The library's enumerator of the space.
	static FName NameOf(rl5::AddressSpace AddressSpace)
	{
		switch (AddressSpace)
		{
		case rl5::AddressSpace::Transform:
			return TEXT("Transform");
		case rl5::AddressSpace::BlendShapeWeight:
			return TEXT("BlendShapeWeight");
		case rl5::AddressSpace::AnimatedMap:
			return TEXT("AnimatedMap");
		default:
			return NAME_None;
		}
	}

	// Whether the rig evaluates LOD: below its LOD count and inside the LOD limit held to it.
	static bool IsEvaluated(const FRL5SharedRig& Rig, uint32 LOD)
	{
		return LOD <= Rig.GetRigLogic().GetLibraryRig().lods().last && Rig.GetLODLimit().EvaluatedLODOf(LOD) == LOD;
	}

	// Of the evaluated instance, the objects that hold NumValuesPerName slots of the space each, in the names' order.
	struct FOutputsReader
	{
		FOutputsReader(const FRL5SharedRig& InRig, const FRL5RigInstance& InInstance, pma::MemoryResource* Scratch)
			: Rig(InRig)
			, Library(InRig.GetRigLogic().GetLibraryRig())
			, Instance(InInstance)
			, Binding(pma::makeScoped<rl5::Binding>(Scratch))
			, LaneStride(InInstance.GetLibraryInstance().laneStride())
		{
		}

		// Appends Name's values where every slot binds inside the instance's view of the space.
		bool Append(FRL5EvaluationOutputs& Outputs, rl5::AddressSpace AddressSpace, FName Name, TConstArrayView<n2io::PersistentId> Ids, const rl5::JointAttribute* Attributes)
		{
			const rl5::ConstArrayView<n2io::PersistentId> Objects(Ids.GetData(), static_cast<std::size_t>(Ids.Num()));
			const bool bBound = Attributes != nullptr
				? static_cast<bool>(Library.bind(Binding.get(), AddressSpace, Objects, rl5::ConstArrayView<rl5::JointAttribute>(Attributes, static_cast<std::size_t>(Ids.Num()))))
				: static_cast<bool>(Library.bind(Binding.get(), AddressSpace, Objects));
			const TConstArrayView<float> Values = Instance.GetValues(AddressSpace);
			if (!bBound || Binding->slots().size() != static_cast<std::size_t>(Ids.Num()))
			{
				return false;
			}
			const rl5::ConstArrayView<rl5::Slot> Slots = Binding->slots();
			for (std::size_t Index = 0; Index < Slots.size(); ++Index)
			{
				if (Slots[Index] == rl5::kInvalidSlot || rl5::address(Slots[Index], 0u, LaneStride) >= static_cast<std::size_t>(Values.Num()))
				{
					return false;
				}
			}
			Outputs.Names.Add(Name);
			for (std::size_t Index = 0; Index < Slots.size(); ++Index)
			{
				Outputs.Values.Add(Values[static_cast<int32>(rl5::address(Slots[Index], 0u, LaneStride))]);
			}
			return true;
		}

		// Names: the rig's, which EvaluateOnce found read.
		void Read(TArray<FRL5EvaluationOutputs>& Outputs)
		{
			const rl5::Stats Stats = Rig.GetRigLogic().GetStats();
			const FRL5RigNames& Names = *Rig.GetNames();
			if (Stats.numTransformSlots > 0u)
			{
				FRL5EvaluationOutputs& Joints = Outputs.AddDefaulted_GetRef();
				Joints.AddressSpace = NameOf(rl5::AddressSpace::Transform);
				Joints.NumValuesPerName = FRL5JointMapping::NumAttributes;
				for (int32 Index = 0; Index < Names.Joints.Ids.Num(); ++Index)
				{
					n2io::PersistentId Ids[FRL5JointMapping::NumAttributes];
					for (n2io::PersistentId& Id : Ids)
					{
						Id = Names.Joints.Ids[Index];
					}
					Append(Joints, rl5::AddressSpace::Transform, Names.Joints.Names[Index], Ids, UE::RL5Module::JointAttributes);
				}
			}
			if (Stats.numBlendShapeWeightSlots > 0u)
			{
				FRL5EvaluationOutputs& Channels = Outputs.AddDefaulted_GetRef();
				Channels.AddressSpace = NameOf(rl5::AddressSpace::BlendShapeWeight);
				for (const FRL5RigNames::FMeshChannel& Pair : Names.MeshChannels)
				{
					Append(Channels, rl5::AddressSpace::BlendShapeWeight, Pair.MorphTarget, MakeArrayView(&Pair.Channel, 1), nullptr);
				}
			}
			if (Stats.numAnimatedMapSlots > 0u)
			{
				FRL5EvaluationOutputs& AnimatedMaps = Outputs.AddDefaulted_GetRef();
				AnimatedMaps.AddressSpace = NameOf(rl5::AddressSpace::AnimatedMap);
				for (int32 Index = 0; Index < Names.AnimatedMaps.Ids.Num(); ++Index)
				{
					Append(AnimatedMaps, rl5::AddressSpace::AnimatedMap, Names.AnimatedMaps.Names[Index], MakeArrayView(&Names.AnimatedMaps.Ids[Index], 1), nullptr);
				}
			}
		}

		const FRL5SharedRig& Rig;
		const rl5::RigLogic& Library;
		const FRL5RigInstance& Instance;
		const pma::ScopedPtr<rl5::Binding> Binding;
		const rl5::Lane LaneStride;
	};

	FRL5EvaluationValue EvaluateOnce(const FRL5SharedRig& Rig, pma::MemoryResource* Scratch, TConstArrayView<FName> ControlNames, TConstArrayView<float> ControlValues, uint32 LOD)
	{
		check(IsInGameThread());
		if (!IsEvaluated(Rig, LOD))
		{
			return RefusedValue(EDNA3ScriptStatus::InvalidArgument, FString::Printf(TEXT("lod %u is not a LOD the rig evaluates: its %u LODs under its LOD limit"), LOD, static_cast<uint32>(Rig.GetRigLogic().GetLibraryRig().lods().length())));
		}
		// A rig every holder of which maps by its cooked record has read no names to evaluate by.
		if (Rig.GetNames() == nullptr)
		{
			return RefusedValue(EDNA3ScriptStatus::RigRefused, TEXT("the rig read no names: every mesh it drives maps by its cooked names record"));
		}
		const FRL5RigNames::FObjects& RawControls = Rig.GetNames()->RawControls;
		TArray<n2io::PersistentId, TInlineAllocator<32>> Controls;
		for (const FName Name : ControlNames)
		{
			const int32 Index = Name.IsNone() ? INDEX_NONE : RawControls.Names.IndexOfByKey(Name);
			if (Index == INDEX_NONE)
			{
				return RefusedValue(EDNA3ScriptStatus::InvalidArgument, FString::Printf(TEXT("the rig holds no raw control on the curve %s"), *Name.ToString()));
			}
			Controls.Add(RawControls.Ids[Index]);
		}
		const FRL5RigLogic& RigLogic = Rig.GetRigLogic();
		const TUniquePtr<FRL5RigInstance> Instance = FRL5RigInstance::Create(RigLogic, 1u);
		if (!Instance.IsValid())
		{
			return RefusedValue(EDNA3ScriptStatus::RigRefused, TEXT("the rig makes no instance of one lane"));
		}
		rl5::RigInstance& Library = Instance->GetLibraryInstance();
		// Behind setLOD, which resets the lane's module-written slots.
		rl5::Result Set = Library.setLOD(0u, LOD);
		for (int32 Index = 0; static_cast<bool>(Set) && Index < Controls.Num(); ++Index)
		{
			Set = Library.setControl(0u, Controls[Index], FMath::Clamp(ControlValues[Index], 0.0f, 1.0f));
		}
		const rl5::Result Evaluated = static_cast<bool>(Set) ? RigLogic.Evaluate(*Instance) : Set;
		if (!static_cast<bool>(Evaluated))
		{
			return RefusedValue(EDNA3ScriptStatus::RigRefused, TEXT("the rig refused the evaluation: ") + DescribeResult(Evaluated));
		}
		FRL5EvaluationValue Value;
		FOutputsReader(Rig, *Instance, Scratch).Read(Value.Outputs);
		return Value;
	}

	FDNA3ScriptResult DescribeNoRig(const FRL5RigResult& Got)
	{
		switch (Got.Fetch)
		{
		case ERL5ImageFetch::Pending:
			return Refusal(EDNA3ScriptStatus::RigPending, TEXT("the DNA3 asset's rig is being made"));
		case ERL5ImageFetch::Failed:
			return Refusal(EDNA3ScriptStatus::RigRefused, TEXT("the DNA3 asset's image did not arrive"));
		default:
			// No rig behind a fetch that brought every unit: the gate refused them.
			return Refusal(EDNA3ScriptStatus::RigRefused, static_cast<bool>(Got.Result)
				? FString(TEXT("the DNA3 asset's image did not pass its gates: the log's error line on the asset says why"))
				: TEXT("the rig was refused: ") + DescribeResult(Got.Result));
		}
	}

	TOptional<FRL5EvaluationValue> TryEvaluateOnce(FRL5Residency& Residency, TConstArrayView<FName> ControlNames, TConstArrayView<float> ControlValues, uint32 LOD, bool bJudgeShort)
	{
		const auto Answers = [LOD](const FRL5RigResult& Got)
		{
			return Got.Rig.IsValid() && (!IsEvaluated(*Got.Rig, LOD) || Got.Rig->GetRigLogic().GetLibraryRig().resident(LOD));
		};
		FRL5RigResult Got = Residency.GetRig();
		if (!Answers(Got))
		{
			// Reported as a node reports its mesh LOD: it may take an ended first use or launch what brings LOD.
			Residency.KeepAlive(FRL5MeshLOD{static_cast<int32>(LOD)});
			Got = Residency.GetRig();
		}
		pma::MemoryResource* const Scratch = FDNA3Module::Get().GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
		if (Answers(Got))
		{
			return EvaluateOnce(*Got.Rig, Scratch, ControlNames, ControlValues, LOD);
		}
		if (!Got.Rig.IsValid())
		{
			FRL5EvaluationValue NoRig;
			NoRig.Result = DescribeNoRig(Got);
			return NoRig.Result.Status == EDNA3ScriptStatus::RigPending ? TOptional<FRL5EvaluationValue>() : TOptional<FRL5EvaluationValue>(MoveTemp(NoRig));
		}
		const FRL5ResidencyStats Stats = Residency.GetStats();
		if (bJudgeShort && !Stats.bTaskInFlight && !Stats.bFetchInFlight)
		{
			return RefusedValue(EDNA3ScriptStatus::RigRefused, FString::Printf(TEXT("the rig stands from LOD %u and nothing in flight brings LOD %u"), Got.Rig->GetFirstLOD().Value, LOD));
		}
		return {};
	}

#if WITH_EDITOR
	// The figures of a standing rig, or the refusal; Rig set alone with Ok.
	static FDNA3ScriptResult StandingRigOf(const URL5SharedRigs& Rigs, const UDNA3Asset* Asset, TSharedPtr<FRL5SharedRig>& OutRig, const FRL5Residency*& OutResidency)
	{
		if (!IsInGameThread())
		{
			// RaiseScriptError is game thread only.
			return Refusal(EDNA3ScriptStatus::NotOnGameThread, TEXT("the call runs on the game thread alone"));
		}
		if (Asset == nullptr)
		{
			const FDNA3ScriptResult Refused = Refusal(EDNA3ScriptStatus::InvalidArgument, TEXT("asset is None; a DNA3Asset passes"));
			UKismetSystemLibrary::RaiseScriptError(UE::DNA3Module::DescribeScriptResult(Refused));
			return Refused;
		}
		OutResidency = Rigs.FindResidency(*Asset);
		if (OutResidency == nullptr)
		{
			return Refusal(EDNA3ScriptStatus::NoResidency, FString::Printf(TEXT("no residency of %s stands: a node bound to it or evaluate_once makes one"), *Asset->GetPathName()));
		}
		const FRL5RigResult Got = OutResidency->GetRig();
		if (!Got.Rig.IsValid())
		{
			return DescribeNoRig(Got);
		}
		OutRig = Got.Rig;
		return FDNA3ScriptResult();
	}
#endif
}

#if WITH_EDITOR

URL5EvaluationResult* URL5SharedRigs::EvaluateOnce(UDNA3Asset* Asset, const TArray<FName>& ControlNames, const TArray<float>& ControlValues, int32 LOD)
{
	using namespace UE::RL5Module::Private;

	if (!IsInGameThread())
	{
		return nullptr;
	}
	URL5EvaluationResult* Evaluation = NewObject<URL5EvaluationResult>();
	const auto Refuse = [Evaluation](const FString& Message)
	{
		Evaluation->Complete(RefusedValue(EDNA3ScriptStatus::InvalidArgument, Message));
		return Evaluation;
	};
	if (Asset == nullptr)
	{
		return Refuse(TEXT("asset is None; a DNA3Asset passes"));
	}
	if (LOD < 0)
	{
		return Refuse(FString::Printf(TEXT("lod is %d; 0 or more passes"), LOD));
	}
	if (ControlNames.Num() != ControlValues.Num())
	{
		return Refuse(FString::Printf(TEXT("%d control names and %d control values; one value a name passes"), ControlNames.Num(), ControlValues.Num()));
	}
	const int32 NotFinite = ControlValues.IndexOfByPredicate([](float Value) { return !FMath::IsFinite(Value); });
	if (NotFinite != INDEX_NONE)
	{
		return Refuse(FString::Printf(TEXT("the value of %s is not finite"), *ControlNames[NotFinite].ToString()));
	}
	const TSharedPtr<FRL5Residency> Residency = GetResidency(*Asset);
	if (!Residency.IsValid())
	{
		Evaluation->Complete(RefusedValue(EDNA3ScriptStatus::NoResidency, FString::Printf(TEXT("%s hands out no image, or no configuration for this platform: the log says which"), *Asset->GetPathName())));
		return Evaluation;
	}
	const uint32 RigLOD = static_cast<uint32>(LOD);
	TOptional<FRL5EvaluationValue> Answered = TryEvaluateOnce(*Residency, ControlNames, ControlValues, RigLOD, false);
	if (Answered.IsSet())
	{
		Evaluation->Complete(MoveTemp(Answered.GetValue()));
		return Evaluation;
	}
	// The one call that spans ticks: the residency is asked again at each, never held across them.
	FTSTicker::GetCoreTicker().AddTicker(TEXT("RigLogic5.EvaluateOnce"), 0.0f,
		[WeakEvaluation = TWeakObjectPtr<URL5EvaluationResult>(Evaluation), WeakAsset = TWeakObjectPtr<UDNA3Asset>(Asset), ControlNames, ControlValues, RigLOD](float)
		{
			URL5EvaluationResult* Pending = WeakEvaluation.Get();
			if (Pending == nullptr)
			{
				return false;
			}
			UDNA3Asset* Asked = WeakAsset.Get();
			URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
			const TSharedPtr<FRL5Residency> Now = Asked != nullptr && Rigs != nullptr ? Rigs->GetResidency(*Asked) : TSharedPtr<FRL5Residency>();
			if (!Now.IsValid())
			{
				Pending->Complete(RefusedValue(EDNA3ScriptStatus::NoResidency, TEXT("the asset's residency ended while its rig was being made")));
				return false;
			}
			TOptional<FRL5EvaluationValue> Done = TryEvaluateOnce(*Now, ControlNames, ControlValues, RigLOD, true);
			if (!Done.IsSet())
			{
				return true;
			}
			Pending->Complete(MoveTemp(Done.GetValue()));
			return false;
		});
	return Evaluation;
}

FRL5RigStats URL5SharedRigs::GetRigStats(UDNA3Asset* Asset)
{
	FRL5RigStats Stats;
	TSharedPtr<FRL5SharedRig> Rig;
	const FRL5Residency* Residency = nullptr;
	Stats.Result = UE::RL5Module::Private::StandingRigOf(*this, Asset, Rig, Residency);
	if (!Rig.IsValid())
	{
		return Stats;
	}
	// What a.RigLogic5.ListResidencies reads of the rig.
	const rl5::Stats Of = Rig->GetRigLogic().GetStats();
	const rl5::RigLogic& Library = Rig->GetRigLogic().GetLibraryRig();
	const rl5::ActiveFeatures Active = Library.configuration().active();
	Stats.InstructionSet = static_cast<ERL5InstructionSet>(Active.instructionSet);
	Stats.FloatingPointType = static_cast<ERL5FloatingPointType>(Active.floatingPointType);
	Stats.FloatingPointModel = static_cast<ERL5FloatingPointModel>(Active.floatingPointModel);
	Stats.NumLODs = static_cast<int64>(Library.lods().length());
	Stats.NumUnits = Of.numUnits;
	Stats.NumSteps = Of.numSteps;
	Stats.NumOrderedLODs = Of.numOrderedLODs;
	Stats.NumControlSlots = Of.numControlSlots;
	Stats.NumTransformSlots = Of.numTransformSlots;
	Stats.NumBlendShapeWeightSlots = Of.numBlendShapeWeightSlots;
	Stats.NumAnimatedMapSlots = Of.numAnimatedMapSlots;
	Stats.NumMaskSlots = Of.numMaskSlots;
	Stats.NumIntermediateSlots = Of.numIntermediateSlots;
	Stats.NumRestoredUnits = Of.numRestoredUnits;
	Stats.NumRefusedUnits = Of.numRefusedUnits;
	Stats.NumDamagedUnits = Of.numDamagedUnits;
	Stats.NumAdaptedUnits = Of.numAdaptedUnits;
	Stats.NumBlockLayoutUnits = Of.numBlockLayoutUnits;
	return Stats;
}

FRL5CompiledUnitsStatus URL5SharedRigs::GetCompiledUnitsStatus(UDNA3Asset* Asset)
{
	FRL5CompiledUnitsStatus Status;
	TSharedPtr<FRL5SharedRig> Rig;
	const FRL5Residency* Residency = nullptr;
	Status.Result = UE::RL5Module::Private::StandingRigOf(*this, Asset, Rig, Residency);
	Status.bHasResidency = Residency != nullptr;
	if (Residency != nullptr)
	{
		Status.Representation = Residency->GetRepresentation() == rl5::UnitRepresentation::Compiled ? ERL5UnitRepresentation::Compiled : ERL5UnitRepresentation::Source;
	}
	if (!Rig.IsValid())
	{
		return Status;
	}
	// The library's counts of the units the rig holds, as the residency's first use reads them; the residency keeps no
	// verdict of the compiled units' validation, so a refusal is named by its count.
	const rl5::Stats Units = Rig->GetRigLogic().GetStats();
	const uint32 NumFromSource = Units.numUnits - Units.numRestoredUnits;
	Status.Status = NumFromSource == 0u ? FString(TEXT("Ok"))
		: FString::Printf(TEXT("%u of its %u units compile from source: %u behind a refused restore, %u whose compiled units are laid at a block layout %s does not lay again, %u with no compiled unit restored under the residency's representation %s"),
			NumFromSource, Units.numUnits, Units.numRefusedUnits, Units.numBlockLayoutUnits,
			*StaticEnum<ERL5InstructionSet>()->GetNameStringByValue(static_cast<int64>(Rig->GetRigLogic().GetLibraryRig().configuration().active().instructionSet)),
			NumFromSource - Units.numRefusedUnits - Units.numBlockLayoutUnits,
			Status.Representation == ERL5UnitRepresentation::Compiled ? TEXT("Compiled") : TEXT("Source"));
	return Status;
}
#endif
