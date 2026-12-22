// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "DNA3Asset.h"
#include "DNA3AssetDetails.h"
#include "DNA3AssetFactory.h"
#include "DNA3AssetTestSeam.h"
#include "DNA3EditorTestSupport.h"
#include "DNA3Image.h"
#include "DNA3ImageBulkData.h"
#include "DNA3ImageExtension.h"
#include "DNA3LegacyDNAConverter.h"
#include "DNA3Module.h"
#include "DNA3RigLODs.h"
#include "RL5AnimNodeFixture.h"
#include "RL5AuthoredRig.h"
#include "RL5Configuration.h"
#include "RL5ImageExtension.h"
#include "RL5MeshMapping.h"
#include "RL5ResidencyPairForms.h"
#include "RL5Result.h"
#include "RL5RigLogic.h"
#include "RL5Settings.h"
#include "RL5SharedRig.h"
#include "RL5SharedRigsTestSeam.h"
#include "RL5StoredAsset.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Engine/Engine.h"
#include "HAL/PlatformProperties.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Misc/Guid.h"
#include "PlatformInfo.h"
#include "Misc/AutomationTest.h"
#include "Misc/DataValidation.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "UObject/Class.h"
#include "UObject/Package.h"

#include <dna3/DNA.h>
#include <dna3/Filters.h>
#include <dna3/Fragment.h>
#include <n2io/Filter.h>
#include <n2io/Unit.h>

namespace UE::RL5Module::LODLimitTests
{
	using namespace UE::RL5Module::Tests;

	// What every cook here states on every platform: the set the cooking machine runs, which the dump lays, and Float; so a
	// cook for any platform dumps the same compiled units and carries the same configuration.
	struct FOneDumpOnEveryPlatform
	{
		FOneDumpOnEveryPlatform()
			: LayoutWas(GetMutableDefault<URL5Settings>()->JointsLayout)
			, TypeWas(GetMutableDefault<URL5Settings>()->FloatingPointType)
		{
			URL5Settings* Settings = GetMutableDefault<URL5Settings>();
			Settings->JointsLayout = FPerPlatformRL5JointsLayout();
			Settings->JointsLayout.Default = static_cast<int32>(ERL5CookedJointsLayout::FollowTheCookingMachine);
			Settings->FloatingPointType = FPerPlatformRL5FloatingPointType();
			Settings->FloatingPointType.Default = static_cast<int32>(ERL5CookedFloatingPointType::Float);
		}

		~FOneDumpOnEveryPlatform()
		{
			URL5Settings* Settings = GetMutableDefault<URL5Settings>();
			Settings->JointsLayout = LayoutWas;
			Settings->FloatingPointType = TypeWas;
		}

		FOneDumpOnEveryPlatform(const FOneDumpOnEveryPlatform&) = delete;
		FOneDumpOnEveryPlatform& operator=(const FOneDumpOnEveryPlatform&) = delete;

		const FPerPlatformRL5JointsLayout LayoutWas;
		const FPerPlatformRL5FloatingPointType TypeWas;
	};

	// An asset of Image under Composition, Eager, under MinLOD and MaxLOD as their defaults.
	UDNA3Asset* ImportEager(const TSharedRef<FDNA3Image>& Image, int32 Min, int32 Max, n2io::PersistentId Composition = n2io::PersistentId())
	{
		UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
		if (!Asset->Import(Image, Composition))
		{
			Asset->MarkAsGarbage();
			return nullptr;
		}
		Asset->bOverrideResidency = true;
		Asset->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::Eager);
		Asset->bOverrideLODLimit = true;
		Asset->MinLOD.Default = Min;
		Asset->MaxLOD.Default = Max;
		return Asset;
	}

	// An asset of Rig's image as an import leaves it: both switches off, its own values the class defaults.
	UDNA3Asset* ImportUnderTheProject(const FAuthoredRig& Rig)
	{
		UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
		if (!Asset->Import(Rig.Image.ToSharedRef()))
		{
			Asset->MarkAsGarbage();
			return nullptr;
		}
		return Asset;
	}

	// The project's LOD limit and residency pair as Project, its default for every platform, for the guard's life.
	struct FProjectSettings
	{
		explicit FProjectSettings(const FDNA3AssetSettings& Project)
			: MinWas(GetMutableDefault<URL5Settings>()->MinLOD)
			, MaxWas(GetMutableDefault<URL5Settings>()->MaxLOD)
			, ResidencyWas(GetMutableDefault<URL5Settings>()->ResidencyPolicy)
			, EvictionWas(GetMutableDefault<URL5Settings>()->EvictionPolicy)
			, ReadAheadWas(GetMutableDefault<URL5Settings>()->ReadAheadPolicy)
		{
			URL5Settings* Settings = GetMutableDefault<URL5Settings>();
			Settings->MinLOD = FPerPlatformInt(Project.MinLOD);
			Settings->MaxLOD = FPerPlatformInt(Project.MaxLOD);
			Settings->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(Project.ResidencyPolicy);
			Settings->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(Project.EvictionPolicy);
			Settings->ReadAheadPolicy = FPerPlatformDNA3ReadAheadPolicy(Project.ReadAheadPolicy);
		}

		~FProjectSettings()
		{
			URL5Settings* Settings = GetMutableDefault<URL5Settings>();
			Settings->MinLOD = MinWas;
			Settings->MaxLOD = MaxWas;
			Settings->ResidencyPolicy = ResidencyWas;
			Settings->EvictionPolicy = EvictionWas;
			Settings->ReadAheadPolicy = ReadAheadWas;
		}

		FProjectSettings(const FProjectSettings&) = delete;
		FProjectSettings& operator=(const FProjectSettings&) = delete;

		const FPerPlatformInt MinWas;
		const FPerPlatformInt MaxWas;
		const FPerPlatformDNA3ResidencyPolicy ResidencyWas;
		const FPerPlatformDNA3EvictionPolicy EvictionWas;
		const FPerPlatformDNA3ReadAheadPolicy ReadAheadWas;
	};

	// The project's values every test of the switches sets: the LOD limit and the residency policy not the class defaults
	// (Eager keeps Never).
	FDNA3AssetSettings ProjectPair()
	{
		FDNA3AssetSettings Project;
		Project.MinLOD = 1;
		Project.MaxLOD = 2;
		Project.ResidencyPolicy = EDNA3ResidencyPolicy::Eager;
		Project.EvictionPolicy = EDNA3EvictionPolicy::Never;
		return Project;
	}

	bool IsLimit(const FDNA3LODLimit& Limit, uint32 Min, uint32 Max)
	{
		return Limit.Min == Min && Limit.Max == Max;
	}

	// The platform the editor runs, which a run-time read resolves for.
	FName RunningPlatform()
	{
		return FName(FPlatformProperties::IniPlatformName());
	}

	// A platform no editor runs, whose group holds no entry of any test here.
	FName OtherPlatform()
	{
		return FName(TEXT("Android"));
	}

	// Whether a residency pair resolves to Residency and Eviction on Platform.
	bool IsPairOn(const FPerPlatformInt& ResidencyPolicy, const FPerPlatformInt& EvictionPolicy, FName Platform, EDNA3ResidencyPolicy Residency, EDNA3EvictionPolicy Eviction)
	{
		const FDNA3AssetSettings Resolved(FPerPlatformInt(), FPerPlatformInt(), ResidencyPolicy, EvictionPolicy, FPerPlatformInt(), Platform);
		return Resolved.ResidencyPolicy == Residency && Resolved.EvictionPolicy == Eviction;
	}

	// Whether Residency was made with Policy and Eviction.
	bool HasPolicies(const TSharedPtr<FRL5Residency>& Residency, EDNA3ResidencyPolicy Policy, EDNA3EvictionPolicy Eviction)
	{
		return Residency.IsValid() && FRL5SharedRigsTestSeam::GetPolicy(*Residency) == Policy && FRL5SharedRigsTestSeam::GetEviction(*Residency) == Eviction;
	}

	// The details panel's rows under a group, "name: value", in order; a row whose group is not the limit's on Platform,
	// or whose tooltip is not that group's, stands as its group's name.
	TArray<FString> LODLimitRowsOf(const UDNA3Asset& Asset, const FString& Platform)
	{
		const FString Group = FString::Printf(TEXT("LOD Limit on %s"), *Platform);
		const FString ToolTip = FString::Printf(TEXT("The rig LOD the rig evaluates at for each LOD a mesh asks for, under this asset's Minimum LOD and Maximum LOD for %s."), *Platform);
		TArray<FString> Rows;
		for (const FDNA3AssetDetailsRow& Row : FDNA3AssetDetails::MakeRows(Asset))
		{
			if (!Row.Group.IsEmpty())
			{
				Rows.Add(Row.Group.ToString() == Group && Row.ToolTip.ToString() == ToolTip ? Row.Name.ToString() + TEXT(": ") + Row.Value.ToString() : Row.Group.ToString());
			}
		}
		return Rows;
	}

	// Asset cooked for Target and read back as a game reads it, its rig taken; none where either refuses. ReadLanded (optional) is handed the locked image the first use's ended task hands back,
	// ahead of the take: behind it the units but the inline ones are unloaded, so what the fetch brought is read there.
	TSharedPtr<FRL5SharedRig> CookedRigOf(UDNA3Asset& Asset, const ITargetPlatform* Target, UDNA3Asset*& OutInAGame, TFunction<void(const FDNA3LockedImage& Landed)> ReadLanded = nullptr)
	{
		OutInAGame = nullptr;
		URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
		TArray<uint8> Cooked;
		if (Rigs == nullptr || !CookSave(Asset, Cooked, Target))
		{
			return nullptr;
		}
		const FStreamInEditor AsAGame;
		OutInAGame = LoadFrom(Cooked, true);
		const TSharedPtr<FRL5Residency> Residency = Rigs->GetResidency(*OutInAGame);
		if (!Residency.IsValid())
		{
			return nullptr;
		}
		Residency->KeepAlive(FRL5MeshLOD{0});
		const double Now = FPlatformTime::Seconds();
		// A streamed image's Advance launches the first use's task behind its fetch; the next one takes it.
		Residency->Advance(Now, Now);
		Residency->WaitForTask();
		if (ReadLanded && Residency->IsTaskComplete())
		{
			ReadLanded(FRL5SharedRigsTestSeam::GetLockedOfTheEndedTask(*Residency));
		}
		FFrameEndPump Pump;
		while (Pump.GoesOn(Residency->Advance(Now, Now)))
		{
			Residency->WaitForTask();
		}
		return Residency->TakeRig().Rig;
	}

	// A rig of three LODs that LOD 1 evaluates: its objects at chunk 1, whose standard set is LODs 0 and 1, and units no
	// window of LOD 1 holds at chunk 0, which states LOD 0 alone: a joint under the root and its symmetry, beside it in its
	// owner's unit. AuthorMore (optional) authors more into the fragment ahead of the image.
	FAuthoredRig AuthorRigEvaluatedAtLOD1(FAutomationTestBase& Test, TFunction<void(dna3::Fragment&, const FAuthoredRig&)> AuthorMore = nullptr)
	{
		FAuthoredRig Rig;
		auto Fragment = AuthorRigFragment(Rig, 1u, 0u, 3u, 1u, TEXT(""));
		const n2io::PersistentId Fine[] = {AuthorJointUnderTheRoot(*Fragment, Rig, 0u, TEXT("lod0_only"))};
		const dna3::SymmetrySide Center[] = {dna3::SymmetrySide::Center};
		auto Symmetries = Fragment->jointSymmetries(0u);
		SetList(Symmetries.jointIds(), Fine);
		SetList(Symmetries.mirrorJointIds(), Fine);
		SetList(Symmetries.sides(), Center);
		if (AuthorMore)
		{
			AuthorMore(*Fragment, Rig);
		}
		Rig.Image = ToImage(Test, MoveTemp(Fragment));
		return Rig;
	}

	// The bytes BulkData holds: its inline data and every payload.
	int64 NumHeld(const FDNA3ImageBulkData& BulkData)
	{
		int64 Held = BulkData.GetInlineData().Num();
		for (int32 Payload = 0; Payload < BulkData.GetNumPayloads(); ++Payload)
		{
			Held += BulkData.GetPayload(Payload).GetBulkDataSize();
		}
		return Held;
	}

	// The image bytes BulkData's ranges with no bytes span.
	int64 NumLeftOut(const FDNA3ImageBulkData& BulkData)
	{
		const TConstArrayView<FDNA3StoredRange> Ranges = BulkData.GetRanges();
		int64 LeftOut = 0;
		for (int32 Index = 0; Index < Ranges.Num(); ++Index)
		{
			const uint64 End = Index + 1 < Ranges.Num() ? Ranges[Index + 1].ImageOffset : static_cast<uint64>(BulkData.GetImageSize());
			LeftOut += Ranges[Index].Payload == FDNA3StoredRange::NoBytes ? static_cast<int64>(End - Ranges[Index].ImageOffset) : 0;
		}
		return LeftOut;
	}

	// The Num bytes BulkData holds from image byte Offset on, inside one range; none where that range holds no bytes.
	TOptional<TArray<uint8>> HeldBytesOf(const FDNA3ImageBulkData& BulkData, uint64 Offset, uint64 Num)
	{
		const TOptional<FDNA3FoundRange> Found = BulkData.FindRange(Offset);
		if (!Found.IsSet() || Found->Size < Num || Found->Range->Payload == FDNA3StoredRange::NoBytes)
		{
			return {};
		}
		const uint64 From = Found->Range->PayloadOffset + (Offset - Found->Range->ImageOffset);
		TArray<uint8> Bytes;
		if (Found->Range->Payload == INDEX_NONE)
		{
			Bytes.Append(BulkData.GetInlineData().GetData() + From, static_cast<int32>(Num));
			return Bytes;
		}
		const FByteBulkData& Payload = BulkData.GetPayload(Found->Range->Payload);
		Bytes.Append(static_cast<const uint8*>(Payload.LockReadOnly()) + From, static_cast<int32>(Num));
		Payload.Unlock();
		return Bytes;
	}

	// Each level with the name a test's words give it, in the order each keeps all the one before keeps.
	struct FNamedLevel
	{
		EDNA3CookedContent Level;
		const TCHAR* Name;
	};

	// The rigs of two cooked packages read as a game reads them evaluate every LOD of NumLODs bit for bit alike; the
	// packages' assets are handed out to OutInAGame, for the caller to drop.
	bool RigsEvaluateAlike(TArray<uint8>& First, TArray<uint8>& Second, uint32 NumLODs, TArray<UDNA3Asset*>& OutInAGame)
	{
		URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
		if (Rigs == nullptr)
		{
			return false;
		}
		const FStreamInEditor AsAGame;
		UDNA3Asset* FirstInAGame = LoadFrom(First, true);
		UDNA3Asset* SecondInAGame = LoadFrom(Second, true);
		OutInAGame.Add(FirstInAGame);
		OutInAGame.Add(SecondInAGame);
		const TSharedPtr<FRL5SharedRig> FirstRig = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *FirstInAGame).Rig;
		const TSharedPtr<FRL5SharedRig> SecondRig = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *SecondInAGame).Rig;
		bool bEqual = FirstRig.IsValid() && SecondRig.IsValid();
		for (uint32 LOD = 0; bEqual && LOD < NumLODs; ++LOD)
		{
			const TArray<float> Values = EvaluatedAt(FirstRig->GetRigLogic(), LOD);
			bEqual = !Values.IsEmpty() && Values == EvaluatedAt(SecondRig->GetRigLogic(), LOD);
		}
		return bEqual;
	}

	// Whether every Ready unit of Fragment is inline or one Window keeps, and some unit of it lies outside Window.
	struct FHeldToTheSpan final : public n2io::Enumerator
	{
		FHeldToTheSpan(const dna3::Fragment& InFragment, const n2io::ImageFilter& InWindow)
			: Fragment(InFragment)
			, Window(InWindow)
		{
		}

		virtual bool visit(n2io::Unit Unit) override
		{
			const n2io::UnitRangeQuery Bare(Unit.type(), n2io::VersionType(), n2io::UnitId(), n2io::UnitId(), n2io::AssetId(), n2io::FragmentId());
			const n2io::UnitRangeQuery Query(Unit.type(), Unit.version(), Unit.id(), Unit.id(), Fragment.assetId(), Fragment.fragmentId());
			const bool bInSpan = FDNA3Module::Get().GetInlineUnits().isUnitRangeNeeded(Bare, nullptr)
				|| dna3::filters::evaluate(&Window, &Fragment, Query) == dna3::filters::Outcome::Kept;
			bReadyOutside = bReadyOutside || (!bInSpan && Unit.status() == n2io::UnitStatus::Ready);
			bOutside = bOutside || !bInSpan;
			return true;
		}

		const dna3::Fragment& Fragment;
		const n2io::ImageFilter& Window;
		bool bReadyOutside = false;
		bool bOutside = false;
	};
}

// A rig under MinLOD 1 and MaxLOD 1 of three LODs evaluates every asked LOD, finer, in, or past the span, at LOD 1,
// equal bit for bit, object by object, to its twin cooked with no limit evaluated at that LOD: a rig made from a window
// holds slots of its window's objects alone. Eager makes it whole from LOD 1, and the first use's fetch, read ahead of the
// take that unloads it, brings no unit outside the span, which the image holds.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5LODLimitARigUnderALimitEvaluatesAsItsTwinAtTheLODTheLimitMapsTo,
	"RigLogic5.RL5.LODLimit.ARigUnderALimitEvaluatesEachAskedLODAsItsTwinAtTheLODTheLimitMapsItToAndFetchesNothingOutsideIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5LODLimitARigUnderALimitEvaluatesAsItsTwinAtTheLODTheLimitMapsTo::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigEvaluatedAtLOD1(*this);
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	UDNA3Asset* Twin = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	UDNA3Asset* Limited = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 1, 1) : nullptr;
	if (!TestNotNull(TEXT("the running platform's target"), Running))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the twin asset taking the image"), Twin))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the limited asset taking the image"), Limited))
	{
		return false;
	}
	UDNA3Asset* TwinInAGame = nullptr;
	UDNA3Asset* LimitedInAGame = nullptr;
	const TSharedPtr<FRL5SharedRig> TwinRig = CookedRigOf(*Twin, Running, TwinInAGame);
	// What the first use's fetch brought, read ahead of the take.
	bool bLanded = false;
	bool bReadyOutside = false;
	bool bOutside = false;
	const TSharedPtr<FRL5SharedRig> LimitedRig = CookedRigOf(*Limited, Running, LimitedInAGame, [&](const FDNA3LockedImage& Landed)
	{
		bLanded = true;
		const dna3::filters::LODFilter Window(1u, 1u);
		for (const dna3::Fragment* Fragment : bLanded ? Landed.GetDNA().fragments() : av::ArrayView<const dna3::Fragment* const>())
		{
			FHeldToTheSpan Walk(*Fragment, Window);
			Fragment->enumerate(&Walk);
			bReadyOutside = bReadyOutside || Walk.bReadyOutside;
			bOutside = bOutside || Walk.bOutside;
		}
	});
	if (TestTrue(TEXT("each cooked asset makes its rig in a game, the limited one carrying its limit"), TwinRig.IsValid() && LimitedRig.IsValid()
		&& LimitedInAGame->GetLODLimit().Min == 1u && LimitedInAGame->GetLODLimit().Max == 1u))
	{
		const FDNA3LODLimit& Held = LimitedRig->GetLODLimit();
		TestTrue(TEXT("held to the rig, LODs 1 to 1, unmarked; Eager makes it whole from LOD 1"), Held.Min == 1u && Held.Max == 1u && !Held.bHeldToTheRig && LimitedRig->GetFirstLOD().Value == 1u);
		for (int32 Asked = 0; Asked <= 3; ++Asked)
		{
			const FRL5RigLOD Evaluated = ToRigLOD(FRL5MeshLOD{Asked}, Held);
			const TArray<float> Values = OutputsByIdAt(LimitedRig->GetRigLogic(), Rig, Evaluated.Value);
			const TArray<float> TwinValues = OutputsByIdAt(TwinRig->GetRigLogic(), Rig, Evaluated.Value);
			int32 FirstDiffering = INDEX_NONE;
			for (int32 Index = 0; FirstDiffering == INDEX_NONE && Index < FMath::Min(Values.Num(), TwinValues.Num()); ++Index)
			{
				FirstDiffering = FMemory::Memcmp(&Values[Index], &TwinValues[Index], sizeof(float)) != 0 ? Index : INDEX_NONE;
			}
			// The objects LOD 1 holds: the authored rig's joints, channels and animated map; the joint of chunk 0 is none.
			const int32 NumObjects = FAuthoredRig::NumJoints + FAuthoredRig::NumControls + 1;
			TestTrue(*FString::Printf(TEXT("asked LOD %d evaluates at LOD 1, bit for bit by object id its twin's there (at LOD %u; %d objects; %d and %d outputs; first differing %d: %.9g and %.9g)"),
				Asked, Evaluated.Value, NumObjects, Values.Num(), TwinValues.Num(), FirstDiffering,
				FirstDiffering != INDEX_NONE ? Values[FirstDiffering] : 0.0f, FirstDiffering != INDEX_NONE ? TwinValues[FirstDiffering] : 0.0f),
				Evaluated.Value == 1u && Values.Num() > 0 && AreTheSameValues(Values, TwinValues));
		}
		if (TestTrue(TEXT("the first use's task ended, its locked image read ahead of the take"), bLanded))
		{
			TestTrue(TEXT("no unit outside LODs 1 to 1 is fetched, and the image holds units outside them"), !bReadyOutside && bOutside);
		}
	}
	for (UDNA3Asset* Each : {Twin, Limited, TwinInAGame, LimitedInAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

// A joint whose id table lies at the chunk that states no LOD (chunk 3 of three LODs in the standard sets) is held by the
// rig a game makes of the cooked asset under MinLOD 1 and MaxLOD 1, as by the rig of the whole image: the
// library's rig units filter keeps that table whatever LODs it selects, and the residency's window narrows LODs alone.
// Every joint of the whole rig, that one among them, evaluates at LOD 1 bit for bit by object id as the whole rig's; every
// unit Ready behind the first use's fetch, ahead of the take, is inline or one the library's filter keeps at LOD 1, the
// no-LOD table among them, and chunk 0's is not.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5LODLimitARigUnderALimitHoldsAnIdTableAtTheChunkThatStatesNoLOD,
	"RigLogic5.RL5.LODLimit.ARigUnderALimitHoldsEveryJointOfTheWholeRigAnIdTableAtTheChunkThatStatesNoLODAmongThemAndFetchesWhatTheLibrarysFilterNames",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5LODLimitARigUnderALimitHoldsAnIdTableAtTheChunkThatStatesNoLOD::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	n2io::PersistentId NoLODJoint;
	const FAuthoredRig Rig = AuthorRigEvaluatedAtLOD1(*this, [&NoLODJoint](dna3::Fragment& Fragment, const FAuthoredRig& Authored)
	{
		NoLODJoint = AuthorJointUnderTheRoot(Fragment, Authored, 3u, TEXT("no_lod"));
	});
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	UDNA3Asset* Whole = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	UDNA3Asset* Limited = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 1, 1) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the running platform's target"), Running))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the whole asset taking the image"), Whole))
	{
		return false;
	}
	if (!TestNotNull(TEXT("the limited asset taking the image"), Limited))
	{
		return false;
	}
	// An editor asset hands its image out whole: the rig of the whole file.
	const TSharedPtr<FRL5SharedRig> WholeRig = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Whole).Rig;
	UDNA3Asset* LimitedInAGame = nullptr;
	// What the first use's fetch brought, read ahead of the take.
	bool bLanded = false;
	bool bReadyOutside = false;
	bool bOutside = false;
	bool bNoLODTableReady = false;
	bool bChunk0TableReady = false;
	const TSharedPtr<FRL5SharedRig> LimitedRig = CookedRigOf(*Limited, Running, LimitedInAGame, [&](const FDNA3LockedImage& Landed)
	{
		const TOptional<FRL5Configuration> Configuration = FRL5Configuration::OfAsset(*LimitedInAGame, nullptr);
		bLanded = Configuration.IsSet();
		if (!bLanded)
		{
			return;
		}
		const rl5::RigUnitsFilter Named = FRL5RigLogic::MakeUnitsFilter(Landed, Configuration.GetValue(), dna3::LODRange{1u, 1u}, rl5::UnitRepresentation::Compiled);
		for (const dna3::Fragment* Fragment : Landed.GetDNA().fragments())
		{
			FHeldToTheSpan Walk(*Fragment, Named);
			Fragment->enumerate(&Walk);
			bReadyOutside = bReadyOutside || Walk.bReadyOutside;
			bOutside = bOutside || Walk.bOutside;
			const n2io::Unit NoLODTable = Fragment->unit(dna3::units::jointIdTable, 3u);
			const n2io::Unit Chunk0Table = Fragment->unit(dna3::units::jointIdTable, 0u);
			bNoLODTableReady = bNoLODTableReady || (NoLODTable && NoLODTable.status() == n2io::UnitStatus::Ready);
			bChunk0TableReady = bChunk0TableReady || (Chunk0Table && Chunk0Table.status() == n2io::UnitStatus::Ready);
		}
	});
	if (TestTrue(TEXT("the whole rig and the limited rig a game makes"), WholeRig.IsValid() && LimitedRig.IsValid() && LimitedRig->GetFirstLOD().Value == 1u))
	{
		// The root's place taken by the no-LOD joint: the root is compared in the first.
		FAuthoredRig WithTheNoLODJoint = Rig;
		WithTheNoLODJoint.JointIds[0] = NoLODJoint;
		const FAuthoredRig* const Compared[] = {&Rig, &WithTheNoLODJoint};
		for (const FAuthoredRig* Each : Compared)
		{
			const TArray<float> Values = OutputsByIdAt(LimitedRig->GetRigLogic(), *Each, 1u);
			const TArray<float> WholeValues = OutputsByIdAt(WholeRig->GetRigLogic(), *Each, 1u);
			TestTrue(*FString::Printf(TEXT("every joint the whole rig holds%s, bit for bit by object id at LOD 1 (%d and %d outputs)"),
				Each == &Rig ? TEXT("") : TEXT(", the no-LOD one"), Values.Num(), WholeValues.Num()),
				Values.Num() > 0 && AreTheSameValues(Values, WholeValues));
		}
		if (TestTrue(TEXT("the first use's task ended, its locked image read ahead of the take, and the configuration the game's asset carries"), bLanded))
		{
			TestTrue(TEXT("no unit the library's filter does not name at LOD 1 is fetched, and the image holds one"), !bReadyOutside && bOutside);
			TestTrue(*FString::Printf(TEXT("the joint table at the chunk that states no LOD is fetched (%s), chunk 0's is not (%s)"),
				bNoLODTableReady ? TEXT("fetched") : TEXT("not fetched"), bChunk0TableReady ? TEXT("fetched") : TEXT("not fetched")),
				bNoLODTableReady && !bChunk0TableReady);
		}
	}
	for (UDNA3Asset* Each : {Whole, Limited, LimitedInAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

// The one map, differential: on a rig of four LODs, every limit MinLOD <= MaxLOD and every asked LOD 0 to 5
// against the clamp spelled here; held to the rig, a MaxLOD past it is its last, marked, the default unmarked; a
// MinLOD coarser than the MaxLOD is held to it, marked.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5LODLimitTheOneMapIsTheClampToTheLimit,
	"RigLogic5.RL5.LODLimit.EveryAskedLODMapsToTheNearestLODOfTheLimitHeldToTheRig",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5LODLimitTheOneMapIsTheClampToTheLimit::RunTest(const FString& Parameters)
{
	bool bEvery = true;
	for (uint32 Min = 0; Min < 4u; ++Min)
	{
		for (uint32 Max = Min; Max < 4u; ++Max)
		{
			FDNA3LODLimit Limit;
			Limit.Min = Min;
			Limit.Max = Max;
			const FDNA3LODLimit Held = Limit.HeldTo(4u);
			for (int32 Asked = -1; Asked <= 5; ++Asked)
			{
				const uint32 Expected = Asked <= static_cast<int32>(Min) ? Min : Asked >= static_cast<int32>(Max) ? Max : static_cast<uint32>(Asked);
				bEvery = bEvery && !Held.bHeldToTheRig && ToRigLOD(FRL5MeshLOD{Asked}, Held).Value == Expected;
			}
		}
	}
	TestTrue(TEXT("every limit within the rig maps every asked LOD to the nearest of its span, unmarked"), bEvery);
	const FDNA3LODLimit Every = FDNA3LODLimit().HeldTo(4u);
	TestTrue(TEXT("the default is every LOD of the rig, unmarked"), Every.Min == 0u && Every.Max == 3u && !Every.bHeldToTheRig);
	FDNA3LODLimit Past;
	Past.Max = 6u;
	const FDNA3LODLimit PastHeld = Past.HeldTo(4u);
	TestTrue(TEXT("a MaxLOD past the rig is its last, marked"), PastHeld.Max == 3u && PastHeld.bHeldToTheRig);
	FDNA3LODLimit Crossed;
	Crossed.Min = 2u;
	Crossed.Max = 1u;
	const FDNA3LODLimit CrossedHeld = Crossed.HeldTo(4u);
	TestTrue(TEXT("a MinLOD coarser than the MaxLOD is held to it, marked"), CrossedHeld.Min == 1u && CrossedHeld.Max == 1u && CrossedHeld.bHeldToTheRig);
	return true;
}

// A MinLOD coarser than the MaxLOD for the cook's target fails its cook in words naming the asset and the
// platform; the editor's validation of the asset says the same of it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5LODLimitAMinLODCoarserThanTheMaxLODIsAnError,
	"RigLogic5.RL5.LODLimit.AMinLODCoarserThanTheMaxLODFailsTheCookAndTheValidationInWords",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5LODLimitAMinLODCoarserThanTheMaxLODIsAnError::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	UDNA3Asset* Crossed = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 2, 1) : nullptr;
	if (!TestNotNull(TEXT("the running platform's target"), Running) || !TestNotNull(TEXT("an asset takes the image"), Crossed))
	{
		return false;
	}
	AddExpectedErrorPlain(FString::Printf(TEXT("%s: the image is not cooked: its Minimum LOD for %s, 2, is coarser than its Maximum LOD, 1"), *Crossed->GetPathName(), *Running->IniPlatformName()),
		EAutomationExpectedErrorFlags::Contains, 1);
	TArray<uint8> Cooked;
	TestFalse(TEXT("the cook's save fails"), CookSave(*Crossed, Cooked, Running));
	FDataValidationContext Context;
	TestTrue(TEXT("the editor's validation refuses the asset"), Crossed->IsDataValid(Context) == EDataValidationResult::Invalid && Context.GetNumErrors() == 1);
	Crossed->MarkAsGarbage();
	return true;
}

// A MaxLOD past the rig's LODs is held to its last with one warning naming the asset and the platform, and the
// rig evaluates every LOD; the details panel's group of the limit on the running platform says which LOD each span of
// asked ones evaluates at.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5LODLimitAValuePastTheRigIsHeldWithAWarning,
	"RigLogic5.RL5.LODLimit.AValuePastTheRigIsHeldToItWithOneWarningAndThePanelSaysWhatEachAskedLODEvaluatesAt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5LODLimitAValuePastTheRigIsHeldWithAWarning::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	UDNA3Asset* Past = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 1, 5) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs subsystem"), Rigs) || !TestNotNull(TEXT("an asset takes the image"), Past))
	{
		return false;
	}
	const FString On = FPlatformProperties::IniPlatformName();
	TestTrue(TEXT("the panel: asked LOD 0 evaluates at LOD 1, 1 and 2 at their own, on the running platform"), LODLimitRowsOf(*Past, On) == TArray<FString>({
		TEXT("LOD 0: evaluates at LOD 1 (Minimum LOD)"), TEXT("LOD 1 to 2: each evaluates at its own LOD")}));
	AddExpectedMessagePlain(FString::Printf(TEXT("%s: its Minimum LOD and Maximum LOD for %s name no LODs of its rig's 0 to 2 in order: LODs 1 to 2 are evaluated"), *Past->GetPathName(), *On),
		ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
	const FRL5RigResult Taken = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Past);
	TestTrue(TEXT("the rig evaluates LODs 1 to 2, marked held"), Taken.Rig.IsValid() && Taken.Rig->GetLODLimit().Min == 1u && Taken.Rig->GetLODLimit().Max == 2u && Taken.Rig->GetLODLimit().bHeldToTheRig);
	Past->MarkAsGarbage();
	return true;
}

// The details panel's group of the limit states only what the limit changes: under the default span one row, every LOD
// at its own; under a span inside the rig one row a span of LODs the limit treats alike, those below the Minimum LOD,
// those at their own LOD and those above the Maximum LOD.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5LODLimitThePanelStatesWhatTheLimitChanges,
	"RigLogic5.RL5.LODLimit.ThePanelsGroupOfTheLimitHasOneRowASpanOfLODsTheLimitTreatsAlike",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5LODLimitThePanelStatesWhatTheLimitChanges::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FAuthoredRig Rig = AuthorRig(*this, 6u);
	UDNA3Asset* Every = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	UDNA3Asset* Clamped = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 2, 3) : nullptr;
	if (!TestNotNull(TEXT("an asset takes the image under the default span"), Every) || !TestNotNull(TEXT("and under a span inside the rig"), Clamped))
	{
		return false;
	}
	const FString On = FPlatformProperties::IniPlatformName();
	TestTrue(TEXT("the default span: one row, every LOD at its own"), LODLimitRowsOf(*Every, On) == TArray<FString>({TEXT("LOD 0 to 5: each evaluates at its own LOD")}));
	TestTrue(TEXT("LODs 2 to 3: those below at 2, those at their own, those above at 3"), LODLimitRowsOf(*Clamped, On) == TArray<FString>({
		TEXT("LOD 0 to 1: evaluates at LOD 2 (Minimum LOD)"), TEXT("LOD 2 to 3: each evaluates at its own LOD"), TEXT("LOD 4 to 5: evaluates at LOD 3 (Maximum LOD)")}));
	Every->MarkAsGarbage();
	Clamped->MarkAsGarbage();
	return true;
}

// A cook for a game at each CookedContent level holds every unit the level keeps byte for byte as the editor image, the
// twin cooked for the editor's target, and lays every other in a range with no bytes, holding exactly those ranges' bytes
// fewer: Runtime leaves the mesh geometry and the joint symmetry out alike, Everything neither. The default is Runtime. The game target's cook key is one at every level: the cooked image the derived data
// cache holds does not depend on it. Read as a game reads it, the package's rig evaluates every LOD bit for bit as the
// twin's at every level.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CookedContentEachLevelKeepsItsUnitsAsTheEditorImage,
	"RigLogic5.DNA3.Cook.EachCookedContentLevelHoldsTheUnitsItKeepsAsTheEditorImageLeavesTheRestWithNoBytesAndItsRigEqualsItsTwins",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CookedContentEachLevelKeepsItsUnitsAsTheEditorImage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("the running platform's target"), Running) || !TestNotNull(TEXT("a game's target of the running platform"), Game)
		|| !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	TestTrue(TEXT("a new asset keeps what the rig reads on every platform"),
		Source->CookedContent.Default == static_cast<int32>(EDNA3CookedContent::Runtime) && Source->CookedContent.PerPlatform.IsEmpty());
	const FString GameKey = FDNA3AssetTestSeam::GetCookKey(FDNA3AssetTestSeam::GetCookKeyInputs(*Source, Game));
	TArray<uint8> TwinCooked;
	TArray<uint8> DefaultCooked;
	const bool bCooked = CookSave(*Source, TwinCooked, Running) && CookSave(*Source, DefaultCooked, Game);
	const TSharedPtr<const FDNA3ImageBulkData> TwinLayout = bCooked ? FDNA3AssetTestSeam::GetCookedLayout(*Source, Running) : nullptr;
	const TSharedPtr<const FDNA3ImageBulkData> DefaultLayout = bCooked ? FDNA3AssetTestSeam::GetCookedLayout(*Source, Game) : nullptr;
	const TOptional<TArray<uint8>> Whole = TwinLayout.IsValid() ? FDNA3AssetTestSeam::ReadWhole(TwinLayout.ToSharedRef()) : TOptional<TArray<uint8>>();
	if (!TestTrue(TEXT("the twin cooked for the editor's target holds every byte, and the default cooks for the game target"),
		Whole.IsSet() && TwinLayout->HoldsEveryByte() && DefaultLayout.IsValid()))
	{
		Source->MarkAsGarbage();
		return false;
	}
	const FNamedLevel Levels[] = {
		{EDNA3CookedContent::Runtime, TEXT("Runtime")},
		{EDNA3CookedContent::Everything, TEXT("Everything")},
	};
	TArray<UDNA3Asset*> InAGame;
	for (const FNamedLevel& Each : Levels)
	{
		Source->CookedContent.PerPlatform.Add(FName(*Game->IniPlatformName()), static_cast<int32>(Each.Level));
		TestTrue(FString::Printf(TEXT("%s: the game target's cook key is the default's"), Each.Name),
			FDNA3AssetTestSeam::GetCookKey(FDNA3AssetTestSeam::GetCookKeyInputs(*Source, Game)) == GameKey);
		TArray<uint8> GameCooked;
		const TSharedPtr<const FDNA3ImageBulkData> GameLayout = CookSave(*Source, GameCooked, Game) ? FDNA3AssetTestSeam::GetCookedLayout(*Source, Game) : nullptr;
		if (!TestTrue(FString::Printf(TEXT("%s: the cook for the game target saves its layout"), Each.Name), GameLayout.IsValid()))
		{
			continue;
		}
		bool bEachAsTheLevelSays = GameLayout->GetImageSize() == TwinLayout->GetImageSize();
		bool bGeometryKept = false;
		bool bSymmetryKept = false;
		int32 NumSeen = 0;
		for (const FUnitExtent& Extent : ExtentsOf(*Whole))
		{
			const bool bKept = IsKeptAt(Each.Level, Extent.Entry);
			const TOptional<FDNA3FoundRange> Found = GameLayout->FindRange(Extent.Offset);
			const TOptional<TArray<uint8>> Held = HeldBytesOf(*GameLayout, Extent.Offset, Extent.Entry.size);
			const TConstArrayView<uint8> Edited = TConstArrayView<uint8>(*Whole).Mid(static_cast<int32>(Extent.Offset), static_cast<int32>(Extent.Entry.size));
			bEachAsTheLevelSays = bEachAsTheLevelSays && Found.IsSet()
				&& (bKept ? Held.IsSet() && HoldSameBytes(*Held, Edited) : Found->Range->Payload == FDNA3StoredRange::NoBytes);
			const bool bGeometry = Extent.Entry.type == dna3::units::meshGeometry;
			const bool bSymmetry = Extent.Entry.type == dna3::units::jointSymmetry;
			NumSeen += (bGeometry ? 1 : 0) + (bSymmetry ? 1 : 0);
			bGeometryKept = bGeometryKept || (bGeometry && bKept && Held.IsSet());
			bSymmetryKept = bSymmetryKept || (bSymmetry && bKept && Held.IsSet());
		}
		TestTrue(FString::Printf(TEXT("%s: every unit the level keeps is held as the editor image's bytes, every other lies in a range with no bytes"), Each.Name), bEachAsTheLevelSays);
		TestTrue(FString::Printf(TEXT("%s: the mesh geometry and the joint symmetry are held at Everything alone"), Each.Name),
			NumSeen == 2 && bGeometryKept == (Each.Level == EDNA3CookedContent::Everything) && bSymmetryKept == (Each.Level == EDNA3CookedContent::Everything));
		TestTrue(FString::Printf(TEXT("%s: the layout holds the image's bytes but its ranges with no bytes, and every byte at Everything alone"), Each.Name),
			NumHeld(*GameLayout) == GameLayout->GetImageSize() - NumLeftOut(*GameLayout) && GameLayout->HoldsEveryByte() == (Each.Level == EDNA3CookedContent::Everything));
		if (Each.Level == EDNA3CookedContent::Runtime)
		{
			const TConstArrayView<FDNA3StoredRange> Ranges = GameLayout->GetRanges();
			const TConstArrayView<FDNA3StoredRange> ByDefault = DefaultLayout->GetRanges();
			bool bAsTheDefault = Ranges.Num() == ByDefault.Num() && NumHeld(*GameLayout) == NumHeld(*DefaultLayout);
			for (int32 Index = 0; bAsTheDefault && Index < Ranges.Num(); ++Index)
			{
				bAsTheDefault = Ranges[Index].ImageOffset == ByDefault[Index].ImageOffset && Ranges[Index].PayloadOffset == ByDefault[Index].PayloadOffset
					&& Ranges[Index].Payload == ByDefault[Index].Payload;
			}
			TestTrue(TEXT("Runtime: the layout is the default's"), bAsTheDefault);
		}
		TestTrue(FString::Printf(TEXT("%s: read as a game reads it, the package's rig evaluates every LOD bit for bit as its twin's"), Each.Name),
			RigsEvaluateAlike(TwinCooked, GameCooked, 2u, InAGame));
	}
	InAGame.Add(Source);
	for (UDNA3Asset* Each : InAGame)
	{
		Each->MarkAsGarbage();
	}
	return true;
}

// A cook for a game on a platform whose CookedContent keeps everything holds the geometry's units: a game's own fetch by the
// library's geometry filter, through the image the asset hands out, makes every geometry unit resident; nothing of the
// plugin's fetches one. The package's rig evaluates every LOD bit for bit as the twin's cooked for the editor's target.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CookedContentAGameFetchesTheGeometryItKeeps,
	"RigLogic5.DNA3.Cook.AGameFetchesTheGeometryItsPlatformsCookedContentKeepsThroughTheImageTheAssetHandsOut",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CookedContentAGameFetchesTheGeometryItKeeps::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("the running platform's target"), Running) || !TestNotNull(TEXT("a game's target of the running platform"), Game)
		|| !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	Source->CookedContent.PerPlatform.Add(FName(*Game->IniPlatformName()), static_cast<int32>(EDNA3CookedContent::Everything));
	TArray<uint8> TwinCooked;
	TArray<uint8> GameCooked;
	if (!TestTrue(TEXT("the two cooks save"), CookSave(*Source, TwinCooked, Running) && CookSave(*Source, GameCooked, Game)))
	{
		Source->MarkAsGarbage();
		return false;
	}
	bool bFetchedByAGame = false;
	UDNA3Asset* Fetching = nullptr;
	{
		const FStreamInEditor AsAGame;
		Fetching = LoadFrom(GameCooked, true);
		const TSharedPtr<FDNA3Image> Image = Fetching->GetImage();
		if (Image.IsValid() && Image->IsStreamed())
		{
			const n2io::UnitTypeFilter Geometry(dna3::filters::presets::geometry());
			FDNA3ImageLock<UE::DNA3Module::FMutableResidency> Locked = Image->TryLockToFetch();
			const UE::Tasks::FTaskEvent Fetched(UE_SOURCE_LOCATION);
			Locked.ExpectFetch(Fetched).Fetch(&Geometry, Fetched);
			bFetchedByAGame = Fetched.IsCompleted() && Locked.Commit() == n2io::ReadResult::Status::Done;
			bool bTheMeshGeometry = false;
			for (const FUnitState& Unit : UnitsOf(Locked))
			{
				const bool bGeometry = Geometry.holdsType(Unit.Type);
				bTheMeshGeometry = bTheMeshGeometry || Unit.Type == dna3::units::meshGeometry;
				bFetchedByAGame = bFetchedByAGame && (!bGeometry || Unit.Status == n2io::UnitStatus::Ready);
			}
			bFetchedByAGame = bFetchedByAGame && bTheMeshGeometry;
		}
	}
	TestTrue(TEXT("read as a game reads it, a fetch by the library's geometry filter through the image the asset hands out makes every geometry unit resident, the mesh geometry among them"), bFetchedByAGame);
	TArray<UDNA3Asset*> InAGame;
	TestTrue(TEXT("read as a game reads it, the package's rig evaluates every LOD bit for bit as its twin's"), RigsEvaluateAlike(TwinCooked, GameCooked, 2u, InAGame));
	InAGame.Add(Source);
	InAGame.Add(Fetching);
	for (UDNA3Asset* Each : InAGame)
	{
		Each->MarkAsGarbage();
	}
	return true;
}

// Two game platforms of one asset at two levels, the running one at the default Runtime and the other at Everything,
// cook packages that differ by the left-out ranges alone: the same image length and carried configuration, every unit
// at bytes in the one keeping everything, and in the other every unit Runtime keeps at the same bytes, every other in a
// range with no bytes, holding exactly those ranges' bytes fewer; their rigs evaluate every LOD bit for bit alike.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CookedContentTwoPlatformsAtTwoLevelsDifferByTheLeftOutRangesAlone,
	"RigLogic5.DNA3.Cook.TwoGamePlatformsAtTwoCookedContentLevelsCookPackagesThatDifferByTheLeftOutRangesAlone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CookedContentTwoPlatformsAtTwoLevelsDifferByTheLeftOutRangesAlone::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const ITargetPlatform* Game = GameTarget();
	if (!TestNotNull(TEXT("a game's target of the running platform"), Game))
	{
		return false;
	}
	ITargetPlatform* const* Other = GetTargetPlatformManagerRef().GetTargetPlatforms().FindByPredicate([Game](const ITargetPlatform* Target)
	{
		return !UE::DNA3Module::ReadsWhatAnEditorReads(Target->RequiresCookedData(), Target->AllowsEditorObjects()) && Target->IniPlatformName() != Game->IniPlatformName();
	});
	if (Other == nullptr)
	{
		AddWarning(TEXT("skipped: the editor knows no game target of a second platform"));
		return true;
	}
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	Source->CookedContent.PerPlatform.Add(FName(*(*Other)->IniPlatformName()), static_cast<int32>(EDNA3CookedContent::Everything));
	TArray<uint8> RuntimeCooked;
	TArray<uint8> EverythingCooked;
	const bool bCooked = CookSave(*Source, RuntimeCooked, Game) && CookSave(*Source, EverythingCooked, *Other);
	const TSharedPtr<const FDNA3ImageBulkData> RuntimeLayout = bCooked ? FDNA3AssetTestSeam::GetCookedLayout(*Source, Game) : nullptr;
	const TSharedPtr<const FDNA3ImageBulkData> EverythingLayout = bCooked ? FDNA3AssetTestSeam::GetCookedLayout(*Source, *Other) : nullptr;
	if (!TestTrue(TEXT("the two cooks save, each its layout"), RuntimeLayout.IsValid() && EverythingLayout.IsValid()))
	{
		Source->MarkAsGarbage();
		return false;
	}
	const TOptional<TArray<uint8>> Whole = FDNA3AssetTestSeam::ReadWhole(EverythingLayout.ToSharedRef());
	bool bEachAsTheLevelsSay = Whole.IsSet() && EverythingLayout->HoldsEveryByte() && !RuntimeLayout->HoldsEveryByte()
		&& RuntimeLayout->GetImageSize() == EverythingLayout->GetImageSize();
	for (const FUnitExtent& Extent : Whole.IsSet() ? ExtentsOf(*Whole) : TArray<FUnitExtent>())
	{
		const TOptional<TArray<uint8>> InEverything = HeldBytesOf(*EverythingLayout, Extent.Offset, Extent.Entry.size);
		const TOptional<TArray<uint8>> InRuntime = HeldBytesOf(*RuntimeLayout, Extent.Offset, Extent.Entry.size);
		const TOptional<FDNA3FoundRange> Found = RuntimeLayout->FindRange(Extent.Offset);
		bEachAsTheLevelsSay = bEachAsTheLevelsSay && InEverything.IsSet() && Found.IsSet()
			&& (IsKeptAt(EDNA3CookedContent::Runtime, Extent.Entry) ? InRuntime.IsSet() && *InRuntime == *InEverything : Found->Range->Payload == FDNA3StoredRange::NoBytes);
	}
	TestTrue(TEXT("every unit lies at bytes in the package keeping everything; in the other, every unit Runtime keeps at the same bytes and every other in a range with no bytes"), bEachAsTheLevelsSay);
	TestTrue(TEXT("the package keeping everything holds every byte; the other exactly its left-out ranges' bytes fewer"),
		NumHeld(*EverythingLayout) == EverythingLayout->GetImageSize() && NumHeld(*RuntimeLayout) == RuntimeLayout->GetImageSize() - NumLeftOut(*RuntimeLayout)
		&& NumLeftOut(*RuntimeLayout) > 0);
	TArray<UDNA3Asset*> InAGame;
	const bool bEqual = RigsEvaluateAlike(RuntimeCooked, EverythingCooked, 2u, InAGame);
	TestTrue(TEXT("read as a game reads them, the two carry one configuration and their rigs evaluate every LOD bit for bit alike"),
		bEqual && !InAGame[0]->GetCookedConfiguration().IsEmpty() && InAGame[0]->GetCookedConfiguration() == InAGame[1]->GetCookedConfiguration());
	InAGame.Add(Source);
	for (UDNA3Asset* Each : InAGame)
	{
		Each->MarkAsGarbage();
	}
	return true;
}

// An asset whose switches are off takes the project's LOD limit and residency pair, equal to a twin holding the same
// values as its own with its switches on, whatever values of its own it holds.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsASwitchOffTakesTheProjects,
	"RigLogic5.RL5.Settings.AnAssetWhoseSwitchesAreOffTakesTheProjectsLODLimitAndResidencyAsATwinHoldingThemAsItsOwn",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsASwitchOffTakesTheProjects::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FDNA3AssetSettings Project = ProjectPair();
	const FProjectSettings Settings(Project);
	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	UDNA3Asset* Off = Rig.Image.IsValid() ? ImportUnderTheProject(Rig) : nullptr;
	UDNA3Asset* Twin = Rig.Image.IsValid() ? ImportUnderTheProject(Rig) : nullptr;
	if (!TestNotNull(TEXT("an asset takes the image"), Off) || !TestNotNull(TEXT("its twin takes the image"), Twin))
	{
		return false;
	}
	Off->MinLOD.Default = 2;
	Off->MaxLOD.Default = 2;
	Off->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(EDNA3EvictionPolicy::WhenUnused);
	Twin->bOverrideLODLimit = true;
	Twin->MinLOD.Default = Project.MinLOD;
	Twin->MaxLOD.Default = Project.MaxLOD;
	Twin->bOverrideResidency = true;
	Twin->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(Project.ResidencyPolicy);
	Twin->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(Project.EvictionPolicy);
	TestTrue(TEXT("both switches are off by default"), !Off->bOverrideLODLimit && !Off->bOverrideResidency);
	TestTrue(TEXT("the LOD limit is the project's, the twin's"), IsLimit(Off->GetLODLimit(), 1u, 2u) && IsLimit(Twin->GetLODLimit(), 1u, 2u));
	TestTrue(TEXT("the residency pair is the project's, the twin's"), Off->GetResidencyPolicy() == EDNA3ResidencyPolicy::Eager
		&& Off->GetEvictionPolicy() == EDNA3EvictionPolicy::Never && Twin->GetResidencyPolicy() == Off->GetResidencyPolicy()
		&& Twin->GetEvictionPolicy() == Off->GetEvictionPolicy());
	Off->MarkAsGarbage();
	Twin->MarkAsGarbage();
	return true;
}

// An asset whose switch is on takes its own pair, not the project's; the same asset with the switch turned off takes the
// project's: each switch selects its own pair alone.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsASwitchOnTakesTheAssetsOwn,
	"RigLogic5.RL5.Settings.AnAssetWhoseSwitchIsOnTakesItsOwnPairAndTheOtherSwitchsPairStaysTheProjects",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsASwitchOnTakesTheAssetsOwn::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FProjectSettings Settings(ProjectPair());
	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	UDNA3Asset* Own = Rig.Image.IsValid() ? ImportUnderTheProject(Rig) : nullptr;
	if (!TestNotNull(TEXT("an asset takes the image"), Own))
	{
		return false;
	}
	Own->MinLOD.Default = 2;
	Own->MaxLOD.Default = 2;
	Own->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(EDNA3EvictionPolicy::WhenUnused);
	Own->bOverrideLODLimit = true;
	TestTrue(TEXT("the LOD limit switch on: its own limit"), IsLimit(Own->GetLODLimit(), 2u, 2u));
	TestTrue(TEXT("the residency switch off: the project's pair"), Own->GetResidencyPolicy() == EDNA3ResidencyPolicy::Eager
		&& Own->GetEvictionPolicy() == EDNA3EvictionPolicy::Never);
	Own->bOverrideLODLimit = false;
	Own->bOverrideResidency = true;
	TestTrue(TEXT("the LOD limit switch off: the project's limit"), IsLimit(Own->GetLODLimit(), 1u, 2u));
	TestTrue(TEXT("the residency switch on: its own pair"), Own->GetResidencyPolicy() == EDNA3ResidencyPolicy::OnDemand
		&& Own->GetEvictionPolicy() == EDNA3EvictionPolicy::WhenUnused);
	Own->MarkAsGarbage();
	return true;
}

// A cook writes the values it resolved for its target: an asset whose switches are off carries the project's, the
// target's own Minimum LOD over the default's; one whose switches are on carries its own; a game loading either holds
// them as its own, both switches on.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsACookCarriesTheResolvedValues,
	"RigLogic5.RL5.Settings.ACookedPackageCarriesTheValuesResolvedForItsTargetAndAGameTakesThemAsTheAssetsOwn",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsACookCarriesTheResolvedValues::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform OneDump;
	const FProjectSettings Settings(ProjectPair());
	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	UDNA3Asset* Off = Rig.Image.IsValid() ? ImportUnderTheProject(Rig) : nullptr;
	UDNA3Asset* On = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 1) : nullptr;
	if (!TestNotNull(TEXT("the running platform's target"), Running) || !TestNotNull(TEXT("an asset takes the image"), Off)
		|| !TestNotNull(TEXT("a second takes the image"), On))
	{
		return false;
	}
	GetMutableDefault<URL5Settings>()->MinLOD.PerPlatform.Add(FName(*Running->IniPlatformName()), 2);
	Off->MinLOD.Default = 0;
	Off->MaxLOD.Default = 0;
	TArray<uint8> OffCooked;
	TArray<uint8> OnCooked;
	if (!TestTrue(TEXT("both cooks save"), CookSave(*Off, OffCooked, Running) && CookSave(*On, OnCooked, Running)))
	{
		return false;
	}
	UDNA3Asset* OffInAGame = LoadFrom(OffCooked, true);
	UDNA3Asset* OnInAGame = LoadFrom(OnCooked, true);
	TestTrue(TEXT("a game holds the values as its own"), OffInAGame->bOverrideLODLimit && OffInAGame->bOverrideResidency
		&& OnInAGame->bOverrideLODLimit && OnInAGame->bOverrideResidency);
	TestTrue(TEXT("switches off: the project's limit for the target"), IsLimit(OffInAGame->GetLODLimit(), 2u, 2u));
	TestTrue(TEXT("switches off: the project's residency pair"), OffInAGame->GetResidencyPolicy() == EDNA3ResidencyPolicy::Eager
		&& OffInAGame->GetEvictionPolicy() == EDNA3EvictionPolicy::Never);
	TestTrue(TEXT("switches on: its own limit"), IsLimit(OnInAGame->GetLODLimit(), 0u, 1u));
	for (UDNA3Asset* Each : {Off, On, OffInAGame, OnInAGame})
	{
		Each->MarkAsGarbage();
	}
	return true;
}

// A project's Minimum LOD coarser than its Maximum LOD for the cook's target fails the cook of an asset whose LOD limit
// switch is off, in the words an asset's own reversed pair gets; the editor's validation reads the asset's own pair
// alone, and passes it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsAReversedProjectLimitFailsTheCook,
	"RigLogic5.RL5.Settings.AProjectMinimumLODCoarserThanItsMaximumFailsTheCookOfAnAssetWhoseSwitchIsOff",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsAReversedProjectLimitFailsTheCook::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform OneDump;
	FDNA3AssetSettings Reversed = ProjectPair();
	Reversed.MinLOD = 2;
	Reversed.MaxLOD = 1;
	const FProjectSettings Settings(Reversed);
	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	UDNA3Asset* Off = Rig.Image.IsValid() ? ImportUnderTheProject(Rig) : nullptr;
	if (!TestNotNull(TEXT("the running platform's target"), Running) || !TestNotNull(TEXT("an asset takes the image"), Off))
	{
		return false;
	}
	AddExpectedErrorPlain(FString::Printf(TEXT("%s: the image is not cooked: its Minimum LOD for %s, 2, is coarser than its Maximum LOD, 1"), *Off->GetPathName(), *Running->IniPlatformName()),
		EAutomationExpectedErrorFlags::Contains, 1);
	TArray<uint8> Cooked;
	TestFalse(TEXT("the cook's save fails"), CookSave(*Off, Cooked, Running));
	FDataValidationContext Context;
	TestTrue(TEXT("the editor's validation passes the asset's own pair"), Off->IsDataValid(Context) != EDataValidationResult::Invalid && Context.GetNumErrors() == 0);
	Off->MarkAsGarbage();
	return true;
}

// The residency pair's default, as its structs and an asset just made hold it, resolves to On Demand and When Unused on the
// running platform, on another and on the default's, with no platform entry.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsTheResidencyPairsDefaultHoldsOnEveryPlatform,
	"RigLogic5.RL5.Settings.TheResidencyPairsDefaultIsOnDemandAndWhenUnusedOnEveryPlatform",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsTheResidencyPairsDefaultHoldsOnEveryPlatform::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	const FPerPlatformDNA3ResidencyPolicy& Residency = Asset->ResidencyPolicy;
	const FPerPlatformDNA3EvictionPolicy& Eviction = Asset->EvictionPolicy;
	TestTrue(TEXT("the structs' default is the asset's"), Residency.Default == FPerPlatformDNA3ResidencyPolicy().Default && Eviction.Default == FPerPlatformDNA3EvictionPolicy().Default);
	TestTrue(TEXT("no platform entry"), Residency.PerPlatform.IsEmpty() && Eviction.PerPlatform.IsEmpty());
	TestTrue(TEXT("the running platform: On Demand, When Unused"), IsPairOn(Residency, Eviction, RunningPlatform(), EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::WhenUnused));
	TestTrue(TEXT("another platform: On Demand, When Unused"), IsPairOn(Residency, Eviction, OtherPlatform(), EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::WhenUnused));
	TestTrue(TEXT("the default's: On Demand, When Unused"), IsPairOn(Residency, Eviction, NAME_None, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::WhenUnused));
	Asset->MarkAsGarbage();
	return true;
}

// A project residency policy set for the running platform alone is what an asset whose switch is off reads there; another
// platform reads the project's default.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsAProjectResidencyPolicyForOnePlatformIsReadThere,
	"RigLogic5.RL5.Settings.AProjectResidencyPolicyForOnePlatformIsReadOnItAndAnotherPlatformReadsTheDefault",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsAProjectResidencyPolicyForOnePlatformIsReadThere::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FProjectSettings Settings{FDNA3AssetSettings()};
	const IDNA3ImageExtension* Extension = FDNA3Module::Get().GetImageExtension();
	if (!TestNotNull(TEXT("the image extension"), Extension))
	{
		return false;
	}
	GetMutableDefault<URL5Settings>()->ResidencyPolicy.PerPlatform.Add(RunningPlatform(), static_cast<int32>(EDNA3ResidencyPolicy::Eager));
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	TestTrue(TEXT("the running platform: the project's Eager for it"), Asset->GetResidencyPolicy() == EDNA3ResidencyPolicy::Eager);
	TestTrue(TEXT("another platform: the project's default, On Demand"), Extension->GetProjectSettings(OtherPlatform()).ResidencyPolicy == EDNA3ResidencyPolicy::OnDemand);
	Asset->MarkAsGarbage();
	return true;
}

// An asset's own residency policy, Eager on the running platform alone beside When Unused on every platform, makes a
// residency that is Eager and evicts Never, with no ensure.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsAnAssetsEagerPlatformEvictsNever,
	"RigLogic5.RL5.Settings.AnAssetsOwnEagerForThePlatformBesideWhenUnusedMakesAResidencyThatEvictsNever",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsAnAssetsEagerPlatformEvictsNever::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	UDNA3Asset* Asset = Rig.Image.IsValid() ? ImportUnderTheProject(Rig) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestNotNull(TEXT("an asset takes the image"), Asset))
	{
		return false;
	}
	Asset->bOverrideResidency = true;
	Asset->ResidencyPolicy.PerPlatform.Add(RunningPlatform(), static_cast<int32>(EDNA3ResidencyPolicy::Eager));
	Asset->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(EDNA3EvictionPolicy::WhenUnused);
	TestTrue(TEXT("Eager, evicting Never"), HasPolicies(Rigs->GetResidency(*Asset), EDNA3ResidencyPolicy::Eager, EDNA3EvictionPolicy::Never));
	Asset->MarkAsGarbage();
	return true;
}

// The project's residency policy, Eager on the running platform alone beside When Unused on every platform, makes the
// residency of an asset whose switch is off Eager and evicting Never, with no ensure.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsAProjectsEagerPlatformEvictsNever,
	"RigLogic5.RL5.Settings.TheProjectsEagerForThePlatformBesideWhenUnusedMakesAResidencyThatEvictsNever",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsAProjectsEagerPlatformEvictsNever::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FProjectSettings Settings{FDNA3AssetSettings()};
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	UDNA3Asset* Asset = Rig.Image.IsValid() ? ImportUnderTheProject(Rig) : nullptr;
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !TestNotNull(TEXT("an asset takes the image"), Asset))
	{
		return false;
	}
	URL5Settings* Project = GetMutableDefault<URL5Settings>();
	Project->ResidencyPolicy.PerPlatform.Add(RunningPlatform(), static_cast<int32>(EDNA3ResidencyPolicy::Eager));
	Project->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(EDNA3EvictionPolicy::WhenUnused);
	TestTrue(TEXT("Eager, evicting Never"), HasPolicies(Rigs->GetResidency(*Asset), EDNA3ResidencyPolicy::Eager, EDNA3EvictionPolicy::Never));
	Asset->MarkAsGarbage();
	return true;
}

// An asset whose Override Residency is on reads its own residency policy for the running platform there, over the
// project's On Demand, and its own default on another platform.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsAnAssetsOwnPerPlatformPolicyAppliesUnderItsSwitch,
	"RigLogic5.RL5.Settings.AnAssetsOwnResidencyPolicyForOnePlatformAppliesThereUnderItsSwitchAndAnotherReadsItsDefault",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsAnAssetsOwnPerPlatformPolicyAppliesUnderItsSwitch::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FProjectSettings Settings{FDNA3AssetSettings()};
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	Asset->bOverrideResidency = true;
	Asset->ResidencyPolicy.PerPlatform.Add(RunningPlatform(), static_cast<int32>(EDNA3ResidencyPolicy::Eager));
	TestTrue(TEXT("the running platform: its own Eager"), Asset->GetResidencyPolicy() == EDNA3ResidencyPolicy::Eager);
	TestTrue(TEXT("another platform: its own default, On Demand"),
		IsPairOn(Asset->ResidencyPolicy, Asset->EvictionPolicy, OtherPlatform(), EDNA3ResidencyPolicy::OnDemand, FDNA3AssetSettings().EvictionPolicy));
	Asset->MarkAsGarbage();
	return true;
}

// An asset whose Override Residency is off reads the project's pair on the running platform, whatever per-platform pair
// of its own it holds.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsAnAssetsOwnPerPlatformPolicyIsIgnoredWithItsSwitchOff,
	"RigLogic5.RL5.Settings.AnAssetsOwnPerPlatformResidencyPairIsIgnoredWithItsSwitchOff",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsAnAssetsOwnPerPlatformPolicyIsIgnoredWithItsSwitchOff::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FProjectSettings Settings{FDNA3AssetSettings()};
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	Asset->ResidencyPolicy.PerPlatform.Add(RunningPlatform(), static_cast<int32>(EDNA3ResidencyPolicy::Eager));
	Asset->EvictionPolicy.PerPlatform.Add(RunningPlatform(), static_cast<int32>(EDNA3EvictionPolicy::Never));
	TestTrue(TEXT("the switch is off"), !Asset->bOverrideResidency);
	TestTrue(TEXT("the project's On Demand, When Unused"), Asset->GetResidencyPolicy() == EDNA3ResidencyPolicy::OnDemand && Asset->GetEvictionPolicy() == EDNA3EvictionPolicy::WhenUnused);
	Asset->MarkAsGarbage();
	return true;
}

// A package whose tags hold the residency pair as enum properties and the LOD limit under the names FinestLOD and
// CoarsestLOD loads: the engine's tagged property load skips each such tag by its size, a warning for each pair member,
// and the asset hands out its image with its settings the class defaults, both switches off.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsTagsTheAssetHasNoPropertyForAreSkipped,
	"RigLogic5.RL5.Settings.APackagesTagsOfThePairAsEnumsAndOfTheLimitUnderOtherNamesAreSkippedAndItsAssetLoadsWithTheDefaults",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsTagsTheAssetHasNoPropertyForAreSkipped::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportUnderTheProject(Rig) : nullptr;
	if (!TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	FRL5UnreadAssetSettings Unread;
	Unread.FinestLOD = FPerPlatformInt(1);
	Unread.CoarsestLOD = FPerPlatformInt(2);
	Unread.ResidencyPolicy = EDNA3ResidencyPolicy::Eager;
	Unread.EvictionPolicy = EDNA3EvictionPolicy::WhenUnused;
	TArray<uint8> Tags;
	TArray<uint8> End;
	{
		FMemoryWriter Writer(Tags, true);
		FObjectAndNameAsStringProxyArchive Saving(Writer, false);
		FRL5UnreadAssetSettings::StaticStruct()->SerializeTaggedProperties(Saving, reinterpret_cast<uint8*>(&Unread), FRL5UnreadAssetSettings::StaticStruct(), nullptr);
		FMemoryWriter EndWriter(End, true);
		FObjectAndNameAsStringProxyArchive EndSaving(EndWriter, false);
		FName Terminator;
		FArchive& EndArchive = EndSaving;
		EndArchive << Terminator;
	}
	if (!TestTrue(TEXT("the tags end with the name that ends a tag list"), Tags.Num() > End.Num()
		&& FMemory::Memcmp(Tags.GetData() + Tags.Num() - End.Num(), End.GetData(), End.Num()) == 0))
	{
		return false;
	}
	// A class's tag list opens with one byte of serialization control extensions, a struct's with its first tag: the
	// tags go behind that byte, ahead of the asset's own.
	TArray<uint8> Package = SerializedState(*Source);
	if (!TestTrue(TEXT("the asset's state opens with no serialization control extension"), Package.Num() > 0 && Package[0] == 0))
	{
		return false;
	}
	Package.Insert(Tags.GetData(), Tags.Num() - End.Num(), 1);
	AddExpectedMessagePlain(TEXT("Type mismatch in ResidencyPolicy of DNA3Asset - Previous (EnumProperty) Current(StructProperty)"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
	AddExpectedMessagePlain(TEXT("Type mismatch in EvictionPolicy of DNA3Asset - Previous (EnumProperty) Current(StructProperty)"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
	UDNA3Asset* Loaded = LoadFrom(Package, false);
	const UDNA3Asset* Defaults = GetDefault<UDNA3Asset>();
	TestTrue(TEXT("the asset hands out its image"), Loaded->GetImage().IsValid() && TArray<uint8>(Loaded->GetImage()->GetBytes()) == TArray<uint8>(Rig.Image->GetBytes()));
	TestTrue(TEXT("both switches off"), !Loaded->bOverrideLODLimit && !Loaded->bOverrideResidency);
	TestTrue(TEXT("the LOD limit is the class default"), Loaded->MinLOD.Default == Defaults->MinLOD.Default && Loaded->MaxLOD.Default == Defaults->MaxLOD.Default
		&& Loaded->MinLOD.PerPlatform.IsEmpty() && Loaded->MaxLOD.PerPlatform.IsEmpty());
	TestTrue(TEXT("the residency pair is the class default"), Loaded->ResidencyPolicy.Default == Defaults->ResidencyPolicy.Default && Loaded->EvictionPolicy.Default == Defaults->EvictionPolicy.Default
		&& Loaded->ResidencyPolicy.PerPlatform.IsEmpty() && Loaded->EvictionPolicy.PerPlatform.IsEmpty());
	Source->MarkAsGarbage();
	Loaded->MarkAsGarbage();
	return true;
}

// A cook writes the residency policy of its target platform: the project's value set for the target alone, not the
// project's default.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsACookCarriesTheTargetsResidencyPolicy,
	"RigLogic5.RL5.Settings.ACookCarriesTheProjectsResidencyPolicyForItsTargetPlatform",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsACookCarriesTheTargetsResidencyPolicy::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform OneDump;
	const FProjectSettings Settings{FDNA3AssetSettings()};
	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	UDNA3Asset* Asset = Rig.Image.IsValid() ? ImportUnderTheProject(Rig) : nullptr;
	if (!TestNotNull(TEXT("the running platform's target"), Running) || !TestNotNull(TEXT("an asset takes the image"), Asset))
	{
		return false;
	}
	GetMutableDefault<URL5Settings>()->ResidencyPolicy.PerPlatform.Add(FName(*Running->IniPlatformName()), static_cast<int32>(EDNA3ResidencyPolicy::Eager));
	TArray<uint8> Cooked;
	if (!TestTrue(TEXT("the cook saves"), CookSave(*Asset, Cooked, Running)))
	{
		return false;
	}
	UDNA3Asset* InAGame = LoadFrom(Cooked, true);
	TestTrue(TEXT("the game holds the target's Eager"), InAGame->GetResidencyPolicy() == EDNA3ResidencyPolicy::Eager);
	Asset->MarkAsGarbage();
	InAGame->MarkAsGarbage();
	return true;
}

// A project read-ahead policy of When Mesh Streams set for the running platform alone is what an asset whose switch is
// off reads there; another platform reads the project's default, Never, every asset's and the project's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsAProjectReadAheadPolicyForOnePlatformIsReadThere,
	"RigLogic5.RL5.Settings.AProjectReadAheadPolicyForOnePlatformIsReadOnItAndAnotherPlatformReadsTheDefaultNever",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsAProjectReadAheadPolicyForOnePlatformIsReadThere::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FProjectSettings Settings{FDNA3AssetSettings()};
	const IDNA3ImageExtension* Extension = FDNA3Module::Get().GetImageExtension();
	if (!TestNotNull(TEXT("the image extension"), Extension))
	{
		return false;
	}
	TestTrue(TEXT("the default: Never"), FDNA3AssetSettings().ReadAheadPolicy == EDNA3ReadAheadPolicy::Never
		&& FPerPlatformDNA3ReadAheadPolicy().Default == static_cast<int32>(EDNA3ReadAheadPolicy::Never));
	GetMutableDefault<URL5Settings>()->ReadAheadPolicy.PerPlatform.Add(RunningPlatform(), static_cast<int32>(EDNA3ReadAheadPolicy::WhenMeshStreams));
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	TestTrue(TEXT("the running platform: the project's When Mesh Streams for it"), Asset->GetReadAheadPolicy() == EDNA3ReadAheadPolicy::WhenMeshStreams);
	TestTrue(TEXT("another platform: the project's default, Never"), Extension->GetProjectSettings(OtherPlatform()).ReadAheadPolicy == EDNA3ReadAheadPolicy::Never);
	Asset->MarkAsGarbage();
	return true;
}

// A cook writes the read-ahead policy of its target platform: the project's When Mesh Streams set for the target alone,
// not the project's default.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SettingsACookCarriesTheTargetsReadAheadPolicy,
	"RigLogic5.RL5.Settings.ACookCarriesTheProjectsReadAheadPolicyForItsTargetPlatform",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SettingsACookCarriesTheTargetsReadAheadPolicy::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform OneDump;
	const FProjectSettings Settings{FDNA3AssetSettings()};
	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	UDNA3Asset* Asset = Rig.Image.IsValid() ? ImportUnderTheProject(Rig) : nullptr;
	if (!TestNotNull(TEXT("the running platform's target"), Running) || !TestNotNull(TEXT("an asset takes the image"), Asset))
	{
		return false;
	}
	GetMutableDefault<URL5Settings>()->ReadAheadPolicy.PerPlatform.Add(FName(*Running->IniPlatformName()), static_cast<int32>(EDNA3ReadAheadPolicy::WhenMeshStreams));
	TArray<uint8> Cooked;
	if (!TestTrue(TEXT("the cook saves"), CookSave(*Asset, Cooked, Running)))
	{
		return false;
	}
	UDNA3Asset* InAGame = LoadFrom(Cooked, true);
	TestTrue(TEXT("the game holds the target's When Mesh Streams"), InAGame->GetReadAheadPolicy() == EDNA3ReadAheadPolicy::WhenMeshStreams);
	TestTrue(TEXT("and the residency pair beside it, the project's"), InAGame->GetResidencyPolicy() == EDNA3ResidencyPolicy::OnDemand && InAGame->GetEvictionPolicy() == EDNA3EvictionPolicy::WhenUnused);
	Asset->MarkAsGarbage();
	InAGame->MarkAsGarbage();
	return true;
}

namespace UE::RL5Module::LODLimitTests
{
	// A byte of the configuration a cooked asset carries, by its index, and the value carried there in place of the cook's.
	using FCarriedByte = TPair<int32, uint8>;

	// RigLogic 5's image extension, registered while it stands and the one registered before standing again behind it, its
	// cooks counted in NumCookBuilds and its key new to the derived data cache at each construction.
	// CarriedByte: what a game reads its rig's configuration from differs from what the dump was made under there.
	class FCompiledCookExtension final : public IDNA3ImageExtension
	{
	public:
		FCompiledCookExtension(int32& InNumCookBuilds, TOptional<FCarriedByte> InCarriedByte = TOptional<FCarriedByte>())
			: Before(FDNA3Module::Get().GetImageExtension())
			, NumCookBuilds(InNumCookBuilds)
			, CarriedByte(InCarriedByte)
		{
			FDNA3Module::Get().UnregisterImageExtension(Before);
			FDNA3Module::Get().RegisterImageExtension(this);
		}

		virtual ~FCompiledCookExtension() override
		{
			FDNA3Module::Get().UnregisterImageExtension(this);
			FDNA3Module::Get().RegisterImageExtension(Before);
		}

		FCompiledCookExtension(const FCompiledCookExtension&) = delete;
		FCompiledCookExtension& operator=(const FCompiledCookExtension&) = delete;

		virtual const n2io::ImageFilter* GetInlineUnits() const override
		{
			return Standing.GetInlineUnits();
		}

		virtual bool HoldsUnitType(n2io::UnitType Type) const override
		{
			return (!LeftOut.IsSet() || Type != LeftOut.GetValue()) && Standing.HoldsUnitType(Type);
		}

		virtual void OnImageReplaced(const UDNA3Asset& Asset) const override
		{
			Standing.OnImageReplaced(Asset);
		}

		virtual FDNA3AssetSettings GetProjectSettings(FName PlatformName) const override
		{
			return Standing.GetProjectSettings(PlatformName);
		}

		virtual FDNA3CookedImage CookImage(const FDNA3Image& SourceImage, n2io::PersistentId Composition, const ITargetPlatform* Target) const override
		{
			++NumCookBuilds;
			return Dumped.IsSet() ? FRL5RigLogic::DumpCompiledUnits(SourceImage.GetBytes(), Dumped.GetValue(), FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch))
				: Standing.CookImage(SourceImage, Composition, Target);
		}

		virtual FString ValidateCookedImage(const FDNA3Image& Cooked, n2io::PersistentId Composition, const ITargetPlatform* Target) const override
		{
			return Standing.ValidateCookedImage(Cooked, Composition, Target);
		}

		virtual TUniquePtr<const n2io::ImageFilter> MakeCompiledRigUnits(const FDNA3LockedImage& Cooked, n2io::PersistentId Composition, const ITargetPlatform* Target) const override
		{
			return Standing.MakeCompiledRigUnits(Cooked, Composition, Target);
		}

		virtual FString GetCookKey(const ITargetPlatform*) const override
		{
			return Key;
		}

		virtual TArray<uint8> GetCookedConfiguration(const ITargetPlatform* Target) const override
		{
			TArray<uint8> Carried = Standing.GetCookedConfiguration(Target);
			if (CarriedByte.IsSet() && Carried.IsValidIndex(CarriedByte->Key))
			{
				Carried[CarriedByte->Key] = CarriedByte->Value;
			}
			return Carried;
		}

		virtual TUniquePtr<const IDNA3MeshDataInputs> ReadMeshDataInputs(const USkeletalMesh& Mesh, const UDNA3Asset& Asset) const override
		{
			return Standing.ReadMeshDataInputs(Mesh, Asset);
		}

		virtual TArray<uint8> CookMeshData(const IDNA3MeshDataInputs& Inputs) const override
		{
			return Standing.CookMeshData(Inputs);
		}

		virtual FString GetMeshDataCookKey(const IDNA3MeshDataInputs& Inputs) const override
		{
			return Standing.GetMeshDataCookKey(Inputs);
		}

		virtual FString ValidateCookedMeshData(TConstArrayView<uint8> Cooked, const IDNA3MeshDataInputs& Inputs) const override
		{
			return Standing.ValidateCookedMeshData(Cooked, Inputs);
		}

		virtual void OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext, EDNA3CookOutput Output) const override
		{
			Standing.OnCookEvent(CookEvent, CookContext, Output);
		}

		const FRL5ImageExtension Standing;
		// Where set, the cook dumps under it in place of the standing extension's configuration.
		TOptional<FRL5Configuration> Dumped;
		// Where set, a unit type the cook holds no bytes of below Everything, though the standing extension holds it.
		TOptional<n2io::UnitType> LeftOut;

	private:
		const IDNA3ImageExtension* const Before;
		const FString Key = FGuid::NewGuid().ToString();
		int32& NumCookBuilds;
		const TOptional<FCarriedByte> CarriedByte;
	};

	// An asset, Eager, of the legacy DNA the tests author, as DNA3Tools' converter makes its image, which holds units of
	// DNA3Tools' own types, under every gate an import judges the image as stored by (the conversion's image as read is
	// judged without the semantic validation, so no asset takes it); null where the conversion or a gate refused.
	UDNA3Asset* ImportConverted(FAutomationTestBase& Test)
	{
		const FDNA3ImportSource Converted = FDNA3LegacyDNAConverter().ConvertSource(TEXT("authored"), UE::DNA3Editor::TestSupport::AuthorLegacyDNA(Test));
		if (!Converted.Image.IsValid())
		{
			return nullptr;
		}
		const TSharedPtr<FDNA3Image> Stored = ImportImage(Test, TArray<uint8>(Converted.Image->GetBytes()));
		return Stored.IsValid() ? ImportEager(Stored.ToSharedRef(), 0, 255) : nullptr;
	}

	// Whether Type is declared neither by DNA3 nor by the registered image extension: the tests' own statement of the
	// types no rig reads, independent of the cook's rule.
	bool IsOfNeitherDeclaration(n2io::UnitType Type)
	{
		const n2io::UnitTypeFilter DNA3Types(dna3::filters::presets::dna());
		const IDNA3ImageExtension* Extension = FDNA3Module::Get().GetImageExtension();
		return !DNA3Types.holdsType(Type) && (Extension == nullptr || !Extension->HoldsUnitType(Type));
	}

	// The keys of the units an enumerate visits.
	class FCompiledRigKeys final : public n2io::Enumerator
	{
	public:
		virtual bool visit(n2io::Unit Unit) override
		{
			Keys.Add(n2io::UnitKey{Unit.type(), Unit.version(), Unit.id()});
			return true;
		}

		TArray<n2io::UnitKey> Keys;
	};

	// Source cooked for Target at Level: the saved package, and its layout; none where the save failed.
	TSharedPtr<const FDNA3ImageBulkData> CookedAt(UDNA3Asset& Source, const ITargetPlatform* Target, EDNA3CookedContent Level, TArray<uint8>& OutCooked)
	{
		Source.CookedContent.PerPlatform.Add(FName(*Target->IniPlatformName()), static_cast<int32>(Level));
		return CookSave(Source, OutCooked, Target) ? FDNA3AssetTestSeam::GetCookedLayout(Source, Target) : nullptr;
	}

	// Residency advanced at Now, MeshLOD reported in use ahead of each move and the task out waited for ahead of the move and
	// behind it, until a move moves nothing; under FrameEnd (null: none), which a move that changes a standing rig waits
	// for. A report of a LOD finer than the rig's launches its arrival itself: the move behind it takes it. Claimed (null:
	// none) is the mesh each report names.
	void AdvanceAt(FRL5Residency& Residency, FRL5MeshLOD MeshLOD, double Now, const FRL5FrameEnd* FrameEnd = nullptr, const USkeletalMesh* Claimed = nullptr)
	{
		FFrameEndPump Pump;
		bool bMoved = true;
		while (bMoved)
		{
			Residency.KeepAlive(MeshLOD, nullptr, Claimed);
			Residency.WaitForTask();
			bMoved = Pump.GoesOn(Residency.Advance(Now, Now, FrameEnd));
			Residency.WaitForTask();
		}
	}

	// A cooked package read as a game reads it: its residency as a node's bind asks it, null where none is made.
	TSharedPtr<FRL5Residency> ResidencyInAGame(TArray<uint8>& Cooked, UDNA3Asset*& OutInAGame)
	{
		URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
		const FStreamInEditor AsAGame;
		OutInAGame = LoadFrom(Cooked, true);
		return Rigs != nullptr && OutInAGame != nullptr ? Rigs->GetResidency(*OutInAGame) : nullptr;
	}

	// ResidencyInAGame, its first use at MeshLOD run to its end.
	TSharedPtr<FRL5Residency> FirstUseInAGame(TArray<uint8>& Cooked, UDNA3Asset*& OutInAGame, FRL5MeshLOD MeshLOD = FRL5MeshLOD{0})
	{
		const TSharedPtr<FRL5Residency> Residency = ResidencyInAGame(Cooked, OutInAGame);
		if (Residency.IsValid())
		{
			AdvanceAt(*Residency, MeshLOD, FPlatformTime::Seconds());
		}
		return Residency;
	}

	// An asset of Rig cooked for the game target at Compiled units only, the configuration it carries changed at CarriedByte where set: the package; empty where the save failed.
	TArray<uint8> CompiledPackageOf(UDNA3Asset& Source, const ITargetPlatform* Game, TOptional<FCarriedByte> CarriedByte = TOptional<FCarriedByte>())
	{
		int32 NumCookBuilds = 0;
		const FCompiledCookExtension Extension(NumCookBuilds, CarriedByte);
		TArray<uint8> Cooked;
		return CookedAt(Source, Game, EDNA3CookedContent::Compiled, Cooked).IsValid() ? Cooked : TArray<uint8>();
	}

	// Cooked with the bytes of each compiled unit Layout holds out of its inline data, the compiled-metadata unit apart,
	// overwritten with 0xFF where they stand once in the package: the restore refuses each, and the units filter, which
	// reads the metadata, keeps what it kept. AtChunk: those of that chunk alone, a Singleton compiled unit at no chunk; OfType:
	// the units of that type alone, compiled or source, a source unit's bytes failing the unit layout gate. The number
	// overwritten.
	int32 DamageTheUnits(TArray<uint8>& Cooked, const FDNA3ImageBulkData& Layout, TOptional<uint32> AtChunk = TOptional<uint32>(),
		TOptional<n2io::UnitType> OfType = TOptional<n2io::UnitType>())
	{
		int32 NumDamaged = 0;
		for (const FUnitExtent& Extent : ExtentsOf(Layout.GetFirstInlineRange()))
		{
			const bool bOfTheType = OfType.IsSet() ? Extent.Entry.type == OfType.GetValue() : IsCompiledUnitType(Extent.Entry.type) && Extent.Entry.type != n2io::sid4("rlcm");
			const bool bDamaged = bOfTheType && !FDNA3ImageTestSeam::IsInlineUnit(Extent.Entry.type)
				&& (!AtChunk.IsSet() || (Extent.Entry.id == AtChunk.GetValue() && !IsCompiledSingletonUnitType(Extent.Entry.type)));
			const TOptional<TArray<uint8>> Held = bDamaged ? HeldBytesOf(Layout, Extent.Offset, Extent.Entry.size) : TOptional<TArray<uint8>>();
			int32 Found = INDEX_NONE;
			int32 NumFound = 0;
			for (int32 Index = 0; Held.IsSet() && !Held->IsEmpty() && Index + Held->Num() <= Cooked.Num(); ++Index)
			{
				if (FMemory::Memcmp(Cooked.GetData() + Index, Held->GetData(), Held->Num()) == 0)
				{
					Found = Index;
					++NumFound;
				}
			}
			if (NumFound == 1)
			{
				FMemory::Memset(Cooked.GetData() + Found, 0xFF, static_cast<SIZE_T>(Held->Num()));
				++NumDamaged;
			}
		}
		return NumDamaged;
	}

	// InAGame's residency asked as three nodes' binds ask it: one residency stands at every ask, its rig refused as
	// Expected in the one shared line, written once; nothing fetched, nothing asked again behind the retry delay.
	void TestRefusedOnceAtEveryBind(FAutomationTestBase& Test, URL5SharedRigs& Rigs, UDNA3Asset& InAGame, rl5::CompilationStatus Expected)
	{
		Test.AddExpectedErrorPlain(TEXT("the asset holds compiled units only, so no rig is compiled from source"), EAutomationExpectedErrorFlags::Contains, 1);
		const TSharedPtr<FRL5Residency> First = Rigs.GetResidency(InAGame);
		bool bOneResidency = First.IsValid();
		for (int32 Bind = 1; Bind < 3; ++Bind)
		{
			bOneResidency = Rigs.GetResidency(InAGame) == First && bOneResidency;
		}
		if (!Test.TestTrue(TEXT("one residency stands at every bind"), bOneResidency))
		{
			return;
		}
		const FRL5RigResult Taken = First->TakeRig();
		Test.TestTrue(*FString::Printf(TEXT("no rig, refused with the compilation status %d"), static_cast<int32>(Expected)), !Taken.Rig.IsValid()
			&& Taken.Fetch == ERL5ImageFetch::Resident && Taken.Result.status == rl5::Status::CompiledUnitRefused && Taken.Result.data == static_cast<std::size_t>(Expected));
		First->KeepAlive(FRL5MeshLOD{0});
		First->Advance(FPlatformTime::Seconds() + 60.0, FPlatformTime::Seconds() + 60.0);
		First->WaitForTask();
		const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*First);
		Test.TestTrue(TEXT("nothing fetched, no fallback to Source, nothing asked again behind the retry delay"), Record.NumFetches == 0u && Record.NumSourceFallbacks == 0u);
	}

	// Whether a rig of Rig asked half floats for Game runs half floats on this machine: false with an Info line where it
	// resolves to Float, false with an Error where the create refuses the rig.
	bool RunsHalfFloats(FAutomationTestBase& Test, const FAuthoredRig& Rig, const ITargetPlatform* Game)
	{
		FRL5Configuration UnderHalfFloat = FRL5Configuration(n2io::PersistentId(), Game);
		UnderHalfFloat.FloatingPointType = ERL5FloatingPointType::HalfFloat;
		const TValueOrError<TSharedRef<FRL5RigLogic>, rl5::Result> Made = FRL5RigLogic::Create(Rig.Image->TryLock(), UnderHalfFloat);
		if (Made.HasError())
		{
			Test.AddError(FString::Printf(TEXT("a rig asked half floats for the game's target is refused: status %d"), static_cast<int32>(Made.GetError().status)));
			return false;
		}
		if (static_cast<ERL5FloatingPointType>(Made.GetValue()->GetLibraryRig().configuration().active().floatingPointType) == ERL5FloatingPointType::Float)
		{
			Test.AddInfo(TEXT("this machine does not run half floats: the case is not run"));
			return false;
		}
		return true;
	}

	// An asset cooked for the game target at Compiled units only in 16 rows, its games stated to run Games, and where
	// bHalfFloatCook its units dumped in half floats and its package carrying Float: the save passes the Restore check
	// under the cook's own configuration with no module adapted, the image built once, and the game's rig, run under
	// Games in Float over the image of compiled units only, restores every unit, none refused, none from source, no fallback to source: adapted, reported in one Log line, exactly the
	// package's compiled Joints units where Games lays another layout than AVX's, and its compiled Joints and ML units
	// where the cook is in half floats. At each LOD it evaluates bit for bit as the uncooked image's rig compiled under
	// Games in the floating point type the units were dumped in, the restored ML network's output among the values. Not run
	// where this machine runs no AVX, which lays 16 rows, nor, for a half float cook, where it runs no half floats.
	void TestCompiledCookRestoredAdapted(FAutomationTestBase& Test, ERL5InstructionSet Games, bool bHalfFloatCook)
	{
		const FOneDumpOnEveryPlatform Settings;
		// A Linear group of seven rows, which AVX lays at 16 rows: what Games lays at 8 is adapted from 16. An ML network,
		// whose compiled unit lays no rows: adapted where its weights are dumped in the other floating point type.
		const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(Test, 2u, [](dna3::Fragment& Fragment)
		{
			AuthorTallLinearGroup(Fragment, 0u);
			AuthorMLNetwork(Fragment, 0u);
		});
		const ITargetPlatform* Game = GameTarget();
		UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
		if (!Test.TestNotNull(TEXT("a game's target"), Game) || !Test.TestNotNull(TEXT("an asset takes the image"), Source))
		{
			return;
		}
		FRL5Configuration UnderAVX = FRL5Configuration(n2io::PersistentId(), Game);
		UnderAVX.InstructionSet = ERL5InstructionSet::AVX;
		if (UnderAVX.Resolved().InstructionSet != ERL5InstructionSet::AVX)
		{
			Test.AddInfo(TEXT("this machine does not run AVX: the case is not run"));
			Source->MarkAsGarbage();
			return;
		}
		if (bHalfFloatCook && !RunsHalfFloats(Test, Rig, Game))
		{
			Source->MarkAsGarbage();
			return;
		}
		URL5Settings* RL5Settings = GetMutableDefault<URL5Settings>();
		const FPerPlatformRL5InstructionSet SetWas = RL5Settings->InstructionSet;
		const FPerPlatformRL5FloatingPointType TypeWas = RL5Settings->FloatingPointType;
		const FName Platform(*Game->IniPlatformName());
		const FString Set = StaticEnum<ERL5InstructionSet>()->GetNameStringByValue(static_cast<int64>(Games));
		RL5Settings->JointsLayout.PerPlatform.Add(Platform, static_cast<int32>(ERL5CookedJointsLayout::SixteenRows));
		RL5Settings->InstructionSet = FPerPlatformRL5InstructionSet();
		RL5Settings->InstructionSet.PerPlatform.Add(Platform, static_cast<int32>(Games));
		RL5Settings->FloatingPointType = FPerPlatformRL5FloatingPointType();
		RL5Settings->FloatingPointType.PerPlatform.Add(Platform, static_cast<int32>(bHalfFloatCook ? ERL5CookedFloatingPointType::HalfFloat : ERL5CookedFloatingPointType::Float));
		TArray<uint8> Cooked;
		{
			int32 NumCookBuilds = 0;
			// The configuration's bytes are the form, the floating point type, the model, the instruction set.
			const FCompiledCookExtension Extension(NumCookBuilds, bHalfFloatCook ? TOptional<FCarriedByte>(FCarriedByte(1, static_cast<uint8>(ERL5FloatingPointType::Float))) : TOptional<FCarriedByte>());
			Test.TestTrue(TEXT("the cook's save passes the Restore check, and the image is built once"),
				CookedAt(*Source, Game, EDNA3CookedContent::Compiled, Cooked).IsValid() && NumCookBuilds == 1);
		}
		RL5Settings->InstructionSet = SetWas;
		RL5Settings->FloatingPointType = TypeWas;
		const FLoggedLines Adapted(*FString::Printf(TEXT(" of its restored units are adapted to %s in Float"), *Set));
		const FLoggedLines FromSource(TEXT(" units compile from source: "));
		UDNA3Asset* InAGame = nullptr;
		const TSharedPtr<FRL5Residency> Residency = Cooked.IsEmpty() ? nullptr : FirstUseInAGame(Cooked, InAGame);
		if (!Test.TestNotNull(TEXT("the package loads as a game loads it"), InAGame))
		{
			Source->MarkAsGarbage();
			return;
		}
		const TSharedPtr<FRL5SharedRig> Made = Residency.IsValid() ? Residency->TakeRig().Rig : nullptr;
		const TOptional<FRL5Configuration> Carried = FRL5Configuration::OfAsset(*InAGame, nullptr);
		if (Test.TestTrue(*FString::Printf(TEXT("the game's rig stands over the image of compiled units only, its package carrying %s and Float"), *Set), Made.IsValid()
			&& Carried.IsSet() && Carried->InstructionSet == Games && Carried->FloatingPointType == ERL5FloatingPointType::Float && !InAGame->GetImage()->HoldsEveryRigUnit()))
		{
			const rl5::Stats Units = Made->GetRigLogic().GetStats();
			const rl5::ActiveFeatures Active = Made->GetRigLogic().GetLibraryRig().configuration().active();
			const n2io::UnitType Typed[] = {CompiledJointsUnitType(), CompiledJointsSingletonUnitType(), CompiledMLUnitType()};
			const uint32 NumAdapted = NumUnitsOf(InAGame->GetImage()->TryLock(), TConstArrayView<n2io::UnitType>(Typed, bHalfFloatCook ? 3 : 2));
			Test.TestTrue(*FString::Printf(TEXT("run under %s in Float: of %u units %u restored, %u adapted of %u, %u refused, %u at a layout it does not lay again; %d Log line(s) of adapted units, %d warning line(s) of units from source"),
				*Set, Units.numUnits, Units.numRestoredUnits, Units.numAdaptedUnits, NumAdapted, Units.numRefusedUnits, Units.numBlockLayoutUnits, Adapted.Lines.Num(), FromSource.Lines.Num()),
				Active.instructionSet == static_cast<rl5::InstructionSet>(Games) && Active.floatingPointType == rl5::FloatingPointType::Float && Units.numUnits > 0u
				&& Units.numRestoredUnits == Units.numUnits && NumAdapted > 0u && Units.numAdaptedUnits == NumAdapted && Units.numRefusedUnits == 0u
				&& Units.numBlockLayoutUnits == 0u && Adapted.Lines.Num() == 1 && FromSource.Lines.IsEmpty());
			Test.TestEqual(TEXT("no fallback to Source"), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumSourceFallbacks, 0u);
			const n2io::UnitType MLTyped[] = {CompiledMLUnitType()};
			const uint32 NumMLUnits = NumUnitsOf(InAGame->GetImage()->TryLock(), MLTyped);
			Test.TestTrue(*FString::Printf(TEXT("the package holds %u compiled ML unit(s), and the restored network writes the driver joint at LOD 0"), NumMLUnits),
				NumMLUnits > 0u && HoldsTheMLNetworkRowAt(Made->GetRigLogic(), Rig, 0u));
			FRL5Configuration AsDumped = Carried.GetValue();
			AsDumped.FloatingPointType = bHalfFloatCook ? ERL5FloatingPointType::HalfFloat : ERL5FloatingPointType::Float;
			const TSharedPtr<FRL5RigLogic> Uncooked = ValueOrNull(FRL5RigLogic::Create(Rig.Image->TryLock(), AsDumped));
			Test.TestTrue(*FString::Printf(TEXT("at each LOD, bit for bit, as the uncooked image's rig under %s in %s"), *Set, bHalfFloatCook ? TEXT("HalfFloat") : TEXT("Float")),
				Uncooked.IsValid() && AreTheSameAtEachLOD(EvaluatedAtEachLOD(Made->GetRigLogic()), EvaluatedAtEachLOD(*Uncooked)));
		}
		for (UDNA3Asset* Each : {Source, InAGame})
		{
			if (Each != nullptr)
			{
				Each->MarkAsGarbage();
			}
		}
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledLevelKeepsEveryManifestEntry,
	"RigLogic5.DNA3.Cook.TheCompiledLevelKeepsEveryManifestEntryAndLeavesTheUnitsTheCompiledRigFilterDoesNotKeepWithNoBytes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledLevelKeepsEveryManifestEntry::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("the running platform's target"), Running) || !TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	int32 NumCookBuilds = 0;
	const FCompiledCookExtension Extension(NumCookBuilds);
	TArray<uint8> TwinCooked;
	TArray<uint8> RuntimeCooked;
	TArray<uint8> CompiledCooked;
	const TSharedPtr<const FDNA3ImageBulkData> Twin = CookedAt(*Source, Running, EDNA3CookedContent::Everything, TwinCooked);
	const TSharedPtr<const FDNA3ImageBulkData> Runtime = CookedAt(*Source, Game, EDNA3CookedContent::Runtime, RuntimeCooked);
	const TSharedPtr<const FDNA3ImageBulkData> Compiled = CookedAt(*Source, Game, EDNA3CookedContent::Compiled, CompiledCooked);
	TOptional<TArray<uint8>> Whole = Twin.IsValid() ? FDNA3AssetTestSeam::ReadWhole(Twin.ToSharedRef()) : TOptional<TArray<uint8>>();
	const FDNA3ImageTestSeam::FImageResult Loaded = Whole.IsSet() ? FDNA3ImageTestSeam::Load(TArray<uint8>(*Whole)) : FDNA3ImageTestSeam::FImageResult();
	if (!TestTrue(TEXT("the three cooks save their layouts, the twin's whole"), Runtime.IsValid() && Compiled.IsValid() && Loaded.Image.IsValid()))
	{
		Source->MarkAsGarbage();
		return false;
	}
	// The filter's keys, fragment by fragment, made over the whole cooked image as the cook makes them.
	TArray<TPair<const dna3::Fragment*, TArray<n2io::UnitKey>>> Kept;
	{
		const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Loaded.Image->TryLock();
		const TUniquePtr<const n2io::ImageFilter> Filter = Extension.MakeCompiledRigUnits(Locked, Source->GetComposition(), Game);
		for (const dna3::Fragment* Fragment : Locked->GetDNA().fragments())
		{
			FCompiledRigKeys Keys;
			if (Filter.IsValid() && Fragment->enumerate(&Keys, Filter.Get()))
			{
				Kept.Add({Fragment, MoveTemp(Keys.Keys)});
			}
		}
	}
	const auto IsKeptByTheFilter = [&Kept](const n2io::Index& Entry)
	{
		const n2io::UnitKey Key{Entry.type, Entry.version, Entry.id};
		return Kept.ContainsByPredicate([&Entry, &Key](const TPair<const dna3::Fragment*, TArray<n2io::UnitKey>>& Each)
		{
			return Each.Key->assetId() == Entry.assetId && Each.Key->fragmentId() == Entry.fragmentId && Each.Value.Contains(Key);
		});
	};
	bool bAsTheFilterSays = !Kept.IsEmpty() && Compiled->GetImageSize() == Runtime->GetImageSize()
		&& TArray<uint8>(Compiled->GetFirstInlineRange()) == TArray<uint8>(Runtime->GetFirstInlineRange());
	int32 NumDropped = 0;
	for (const FUnitExtent& Extent : ExtentsOf(*Whole))
	{
		const bool bInline = FDNA3ImageTestSeam::IsInlineUnit(Extent.Entry.type);
		const bool bKept = bInline || (IsKeptAt(EDNA3CookedContent::Compiled, Extent.Entry) && IsKeptByTheFilter(Extent.Entry));
		const TOptional<TArray<uint8>> InCompiled = HeldBytesOf(*Compiled, Extent.Offset, Extent.Entry.size);
		const TOptional<TArray<uint8>> InRuntime = HeldBytesOf(*Runtime, Extent.Offset, Extent.Entry.size);
		const TOptional<FDNA3FoundRange> Found = Compiled->FindRange(Extent.Offset);
		bAsTheFilterSays = bAsTheFilterSays && Found.IsSet()
			&& (bKept ? InCompiled.IsSet() && InRuntime.IsSet() && *InCompiled == *InRuntime : Found->Range->Payload == FDNA3StoredRange::NoBytes);
		NumDropped += !bKept && InRuntime.IsSet() ? 1 : 0;
	}
	TestTrue(TEXT("every entry stays; a unit the filter keeps is held at the Runtime twin's bytes, every other lies in a range with no bytes"), bAsTheFilterSays);
	TestTrue(TEXT("Compiled leaves out units Runtime holds"), NumDropped > 0 && NumHeld(*Compiled) == Compiled->GetImageSize() - NumLeftOut(*Compiled));
	Source->MarkAsGarbage();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledRigRestoresEveryUnitAsItsRuntimeTwin,
	"RigLogic5.DNA3.Cook.ARigOverACompiledAssetRestoresEveryUnitInTheStepsAndValuesOfItsRuntimeTwin",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledRigRestoresEveryUnitAsItsRuntimeTwin::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	int32 NumCookBuilds = 0;
	const FCompiledCookExtension Extension(NumCookBuilds);
	TArray<uint8> RuntimeCooked;
	TArray<uint8> CompiledCooked;
	const bool bCooked = CookedAt(*Source, Game, EDNA3CookedContent::Runtime, RuntimeCooked).IsValid() && CookedAt(*Source, Game, EDNA3CookedContent::Compiled, CompiledCooked).IsValid();
	UDNA3Asset* RuntimeInAGame = nullptr;
	UDNA3Asset* CompiledInAGame = nullptr;
	const TSharedPtr<FRL5Residency> RuntimeResidency = bCooked ? FirstUseInAGame(RuntimeCooked, RuntimeInAGame) : nullptr;
	const TSharedPtr<FRL5Residency> CompiledResidency = bCooked ? FirstUseInAGame(CompiledCooked, CompiledInAGame) : nullptr;
	const TSharedPtr<FRL5SharedRig> RuntimeRig = RuntimeResidency.IsValid() ? RuntimeResidency->TakeRig().Rig : nullptr;
	const TSharedPtr<FRL5SharedRig> CompiledRig = CompiledResidency.IsValid() ? CompiledResidency->TakeRig().Rig : nullptr;
	if (TestTrue(TEXT("both packages make their rigs in a game, the compiled one over an image that holds compiled units only"),
		RuntimeRig.IsValid() && CompiledRig.IsValid() && !CompiledInAGame->GetImage()->HoldsEveryRigUnit() && RuntimeInAGame->GetImage()->HoldsEveryRigUnit()))
	{
		const rl5::Stats Twin = RuntimeRig->GetRigLogic().GetStats();
		const rl5::Stats Stats = CompiledRig->GetRigLogic().GetStats();
		TestTrue(TEXT("every unit restored, in the twin's steps"), Stats.numRestoredUnits == Stats.numUnits && Stats.numUnits == Twin.numUnits && Stats.numSteps == Twin.numSteps);
		bool bEqual = true;
		for (uint32 LOD = 0; LOD < 2u; ++LOD)
		{
			const TArray<float> Values = EvaluatedAt(CompiledRig->GetRigLogic(), LOD);
			bEqual = bEqual && !Values.IsEmpty() && Values == EvaluatedAt(RuntimeRig->GetRigLogic(), LOD);
		}
		TestTrue(TEXT("every LOD evaluates bit for bit as the twin's"), bEqual);
		TestTrue(TEXT("no fallback to Source"), FRL5SharedRigsTestSeam::GetStepRecord(*CompiledResidency).NumSourceFallbacks == 0u);
	}
	for (UDNA3Asset* Each : {Source, RuntimeInAGame, CompiledInAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5RuntimeLevelLeavesOutTheUnitsOfNeitherDeclaration,
	"RigLogic5.DNA3.Cook.ARuntimeLayoutDiffersFromTheOneBeforeByTheUnitsNeitherDNA3NorTheExtensionDeclaresAlone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5RuntimeLevelLeavesOutTheUnitsOfNeitherDeclaration::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = ImportConverted(*this);
	if (!TestNotNull(TEXT("the running platform's target"), Running) || !TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the converted image"), Source))
	{
		return false;
	}
	TArray<uint8> TwinCooked;
	TArray<uint8> RuntimeCooked;
	const TSharedPtr<const FDNA3ImageBulkData> Twin = CookedAt(*Source, Running, EDNA3CookedContent::Everything, TwinCooked);
	const TSharedPtr<const FDNA3ImageBulkData> Runtime = CookedAt(*Source, Game, EDNA3CookedContent::Runtime, RuntimeCooked);
	const TOptional<TArray<uint8>> Whole = Twin.IsValid() ? FDNA3AssetTestSeam::ReadWhole(Twin.ToSharedRef()) : TOptional<TArray<uint8>>();
	if (!TestTrue(TEXT("both cooks save their layouts, the twin's whole"), Runtime.IsValid() && Whole.IsSet()))
	{
		Source->MarkAsGarbage();
		return false;
	}
	// The rule before, the oracle: below Everything a unit was left out where DNA3 declares its type and neither the
	// runtime preset nor the mesh-to-channel pairs hold it; a type DNA3 does not declare was kept whatever it was.
	const n2io::UnitTypeFilter DNA3Types(dna3::filters::presets::dna());
	const n2io::UnitTypeFilter RuntimeTypes(dna3::filters::presets::runtime());
	bool bAsTheRulesSay = true;
	int32 NumOfNeither = 0;
	for (const FUnitExtent& Extent : ExtentsOf(*Whole))
	{
		const n2io::UnitType Type = Extent.Entry.type;
		const bool bKeptBefore = FDNA3ImageTestSeam::IsInlineUnit(Type) || !DNA3Types.holdsType(Type) || RuntimeTypes.holdsType(Type) || Type == UE::DNA3Module::MeshChannelsUnitType;
		const bool bOfNeither = IsOfNeitherDeclaration(Type);
		bAsTheRulesSay = bAsTheRulesSay && HeldBytesOf(*Runtime, Extent.Offset, Extent.Entry.size).IsSet() == (bKeptBefore && !bOfNeither);
		NumOfNeither += bOfNeither ? 1 : 0;
	}
	TestTrue(TEXT("the converted image holds units of types neither DNA3 nor the extension declares"), NumOfNeither > 0);
	TestTrue(TEXT("the Runtime layout holds what the rule before kept, those units apart, which lie in ranges with no bytes"), bAsTheRulesSay);
	Source->MarkAsGarbage();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AGameAsksForNoUnitOfNeitherDeclaration,
	"RigLogic5.DNA3.Cook.AGameAsksForNoUnitOfATypeNeitherDNA3NorTheExtensionDeclares",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AGameAsksForNoUnitOfNeitherDeclaration::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = ImportConverted(*this);
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the converted image"), Source))
	{
		return false;
	}
	TArray<uint8> Cooked;
	const TSharedPtr<const FDNA3ImageBulkData> Runtime = CookedAt(*Source, Game, EDNA3CookedContent::Runtime, Cooked);
	int32 NumLeftOut = 0;
	for (const FUnitExtent& Extent : Runtime.IsValid() ? ExtentsOf(Runtime->GetFirstInlineRange()) : TArray<FUnitExtent>())
	{
		NumLeftOut += IsOfNeitherDeclaration(Extent.Entry.type) && !HeldBytesOf(*Runtime, Extent.Offset, Extent.Entry.size).IsSet() ? 1 : 0;
	}
	if (!TestTrue(TEXT("the Runtime cook saves, leaving out units of types neither DNA3 nor the extension declares"), NumLeftOut > 0))
	{
		Source->MarkAsGarbage();
		return false;
	}
	// A read of a range with no bytes answers Failed: a fetch asking one would land no rig.
	UDNA3Asset* InAGame = nullptr;
	const TSharedPtr<FRL5Residency> Residency = FirstUseInAGame(Cooked, InAGame);
	const FRL5RigResult Taken = Residency.IsValid() ? Residency->TakeRig() : FRL5RigResult();
	TestTrue(TEXT("the one fetch lands and the rig stands"), Taken.Rig.IsValid() && Taken.Fetch == ERL5ImageFetch::Resident
		&& FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFetches == 1u);
	for (UDNA3Asset* Each : {Source, InAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledLevelLeavesOutTheUnitsOfNeitherDeclaration,
	"RigLogic5.DNA3.Cook.ACompiledLayoutOnAGameHoldsTheBytesOfNoUnitNeitherDNA3NorTheExtensionDeclares",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledLevelLeavesOutTheUnitsOfNeitherDeclaration::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = ImportConverted(*this);
	if (!TestNotNull(TEXT("the running platform's target"), Running) || !TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the converted image"), Source))
	{
		return false;
	}
	int32 NumCookBuilds = 0;
	const FCompiledCookExtension Extension(NumCookBuilds);
	TArray<uint8> TwinCooked;
	TArray<uint8> CompiledCooked;
	const TSharedPtr<const FDNA3ImageBulkData> Twin = CookedAt(*Source, Running, EDNA3CookedContent::Everything, TwinCooked);
	const TSharedPtr<const FDNA3ImageBulkData> Compiled = CookedAt(*Source, Game, EDNA3CookedContent::Compiled, CompiledCooked);
	const TOptional<TArray<uint8>> Whole = Twin.IsValid() ? FDNA3AssetTestSeam::ReadWhole(Twin.ToSharedRef()) : TOptional<TArray<uint8>>();
	if (!TestTrue(TEXT("both cooks save their layouts, the twin's whole"), Compiled.IsValid() && Whole.IsSet()))
	{
		Source->MarkAsGarbage();
		return false;
	}
	int32 NumOfNeither = 0;
	int32 NumHeld = 0;
	for (const FUnitExtent& Extent : ExtentsOf(*Whole))
	{
		if (IsOfNeitherDeclaration(Extent.Entry.type))
		{
			++NumOfNeither;
			NumHeld += HeldBytesOf(*Compiled, Extent.Offset, Extent.Entry.size).IsSet() ? 1 : 0;
		}
	}
	TestTrue(TEXT("the converted image holds units of types neither DNA3 nor the extension declares"), NumOfNeither > 0);
	TestTrue(*FString::Printf(TEXT("the Compiled layout holds the bytes of none of them: %d of %d held"), NumHeld, NumOfNeither), NumHeld == 0);
	Source->MarkAsGarbage();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledLevelOnAnEditorPlatformKeepsEverything,
	"RigLogic5.DNA3.Cook.AnEditorPlatformsCookKeepsEverythingWhereItsCookedContentNamesCompiled",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledLevelOnAnEditorPlatformKeepsEverything::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("the running platform's target"), Running) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	int32 NumCookBuilds = 0;
	const FCompiledCookExtension Extension(NumCookBuilds);
	TArray<uint8> Cooked;
	const TSharedPtr<const FDNA3ImageBulkData> Layout = CookedAt(*Source, Running, EDNA3CookedContent::Compiled, Cooked);
	TestTrue(TEXT("the editor's cook saves a layout that holds every byte"),
		!Running->RequiresCookedData() && Layout.IsValid() && Layout->HoldsEveryByte());
	Source->MarkAsGarbage();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ACookedEditorsCookKeepsEverything,
	"RigLogic5.DNA3.Cook.ACookedEditorsCookKeepsEverythingWhateverItsCookedContentNames",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ACookedEditorsCookKeepsEverything::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	TestTrue(TEXT("a cooked editor's target, requiring cooked data and allowing editor objects, reads what an editor reads"), UE::DNA3Module::ReadsWhatAnEditorReads(true, true));
	TestTrue(TEXT("an editor platform's target reads what an editor reads"), UE::DNA3Module::ReadsWhatAnEditorReads(false, true));
	TestFalse(TEXT("a game's target, requiring cooked data and allowing no editor objects, does not"), UE::DNA3Module::ReadsWhatAnEditorReads(true, false));
	// The cook itself runs where the project registers a cooked editor's target ([CookedEditorSettings] bSupportCookedEditor).
	ITargetPlatform* const* CookedEditor = GetTargetPlatformManagerRef().GetTargetPlatforms().FindByPredicate([](const ITargetPlatform* Target)
	{
		return Target->RequiresCookedData() && Target->AllowsEditorObjects();
	});
	if (CookedEditor == nullptr)
	{
		AddWarning(TEXT("skipped: the editor registers no cooked editor's target, so its cook is not run"));
		return true;
	}
	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	int32 NumCookBuilds = 0;
	const FCompiledCookExtension Extension(NumCookBuilds);
	for (const EDNA3CookedContent Level : {EDNA3CookedContent::Runtime, EDNA3CookedContent::Everything, EDNA3CookedContent::Compiled})
	{
		TArray<uint8> Cooked;
		const TSharedPtr<const FDNA3ImageBulkData> Layout = CookedAt(*Source, *CookedEditor, Level, Cooked);
		TestTrue(*FString::Printf(TEXT("%s's cook, its platform's Cooked Content %s, saves a layout that holds every byte"), *(*CookedEditor)->PlatformName(),
			*StaticEnum<EDNA3CookedContent>()->GetNameStringByValue(static_cast<int64>(Level))), Layout.IsValid() && Layout->HoldsEveryByte());
	}
	Source->MarkAsGarbage();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ImageExtensionHoldsEveryCompiledUnitType,
	"RigLogic5.RL5.CompiledUnits.TheImageExtensionHoldsTheCompiledUnitTypeOfEveryBuiltInModule",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ImageExtensionHoldsEveryCompiledUnitType::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	// A built-in left out of the extension's table would lose its compiled units in every cook below Everything, silently.
	const FRL5ImageExtension Extension;
	for (const n2io::UnitType Type : CompiledUnitTypes())
	{
		TestTrue(*FString::Printf(TEXT("the extension holds the compiled unit type %u"), Type), Extension.HoldsUnitType(Type));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledCookWithNoCompiledUnitsFails,
	"RigLogic5.RL5.CompiledUnits.ACompiledCookWithNoCompiledUnitsFailsTheSaveInOneErrorAndStoresNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledCookWithNoCompiledUnitsFails::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	const FSetByCode SourceUnits(TEXT("a.RigLogic5.RepresentationPolicy"), TEXT("Source"));
	int32 NumCookBuilds = 0;
	const FCompiledCookExtension Extension(NumCookBuilds);
	AddExpectedErrorPlain(FString::Printf(TEXT("%s: the image is not cooked: its Cooked Content is Compiled units only and the image extension adds no compiled unit"), *Source->GetPathName()),
		EAutomationExpectedErrorFlags::Contains, 1);
	TArray<uint8> Cooked;
	TestFalse(TEXT("the cook's save fails"), CookedAt(*Source, Game, EDNA3CookedContent::Compiled, Cooked).IsValid());
	TestTrue(TEXT("no layout is stored for the target"), !FDNA3AssetTestSeam::GetCookedLayout(*Source, Game).IsValid() && NumCookBuilds == 1);
	Source->MarkAsGarbage();
	return true;
}

// A desktop x86 platform's Compiled-only cook under the project's rules, its Joints Layout Automatic: AVX stated and laid,
// the cook saved with its layout, the image built once. Not run where this machine runs no AVX,
// which lays 16 rows.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledCookForADesktopX86PlatformIsAccepted,
	"RigLogic5.RL5.CompiledUnits.ACompiledCookForADesktopX86PlatformIsAcceptedAndLaidForAVX",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledCookForADesktopX86PlatformIsAccepted::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	URL5Settings* RL5Settings = GetMutableDefault<URL5Settings>();
	const FPerPlatformRL5JointsLayout LayoutWas = RL5Settings->JointsLayout;
	const FPerPlatformRL5InstructionSet SetWas = RL5Settings->InstructionSet;
	const ITargetPlatform* Game = GameTarget();
	if (!TestNotNull(TEXT("a game's target"), Game))
	{
		return false;
	}
	const FString Platform = Game->IniPlatformName();
	if (Game->GetPlatformInfo().PlatformGroupName != FName(TEXT("Desktop")) || URL5Settings::OfTargetBuild(FName(*Platform)).bArm)
	{
		AddWarning(TEXT("skipped: the running platform's game target is no desktop x86 platform"));
		return true;
	}
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	FRL5Configuration UnderAVX = FRL5Configuration(n2io::PersistentId(), Game);
	UnderAVX.InstructionSet = ERL5InstructionSet::AVX;
	if (UnderAVX.Resolved().InstructionSet != ERL5InstructionSet::AVX)
	{
		AddInfo(TEXT("this machine does not run AVX: the case is not run"));
		Source->MarkAsGarbage();
		return true;
	}
	RL5Settings->JointsLayout = FPerPlatformRL5JointsLayout();
	RL5Settings->InstructionSet = FPerPlatformRL5InstructionSet();
	int32 NumCookBuilds = 0;
	const FCompiledCookExtension Extension(NumCookBuilds);
	TestTrue(*FString::Printf(TEXT("%s: AVX stated"), *Platform), Extension.Standing.GetDumpConfiguration(Source->GetComposition(), Game).InstructionSet == ERL5InstructionSet::AVX);
	TArray<uint8> Cooked;
	const TSharedPtr<const FDNA3ImageBulkData> Layout = CookedAt(*Source, Game, EDNA3CookedContent::Compiled, Cooked);
	TestTrue(TEXT("the cook saves its layout, the image built once"), Layout.IsValid() && !Cooked.IsEmpty() && NumCookBuilds == 1);
	RL5Settings->JointsLayout = LayoutWas;
	RL5Settings->InstructionSet = SetWas;
	Source->MarkAsGarbage();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledCookWhoseRigDoesNotRestoreWholeFails,
	"RigLogic5.RL5.CompiledUnits.ACompiledCookWhoseRigDoesNotRestoreWholeFailsTheSaveAndIsNotBuiltAgain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledCookWhoseRigDoesNotRestoreWholeFails::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	n2io::PersistentId GUIMapping;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u, [&GUIMapping](dna3::Fragment& Fragment) { GUIMapping = AuthorGUIMapping(Fragment); });
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	int32 NumCookBuilds = 0;
	FCompiledCookExtension Extension(NumCookBuilds);
	// Dumped under a GUI mapping the cook's check does not name: the library's Restore check refuses the compiled-metadata
	// unit, and a rig would compile every unit from source units the level leaves out. The storage types agree.
	FRL5Configuration Dumped = Extension.Standing.GetDumpConfiguration(Source->GetComposition(), Game);
	Dumped.GUIMapping = GUIMapping;
	Extension.Dumped = Dumped;
	AddExpectedErrorPlain(TEXT("its Cooked Content is Compiled units only and the cooked image is refused: the Restore check refused: ")
		+ UE::RL5Module::Private::DescribeResult(rl5::Result(rl5::Status::CompiledUnitRefused, static_cast<std::size_t>(rl5::CompilationStatus::Configuration))),
		EAutomationExpectedErrorFlags::Contains, 1);
	TArray<uint8> Cooked;
	TestFalse(TEXT("the cook's save fails"), CookedAt(*Source, Game, EDNA3CookedContent::Compiled, Cooked).IsValid());
	TestTrue(TEXT("no layout is stored for the target, and the image is built once"), !FDNA3AssetTestSeam::GetCookedLayout(*Source, Game).IsValid() && NumCookBuilds == 1);
	Source->MarkAsGarbage();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledCookWhoseGamesRunSSEOverSixteenRowsRestoresAdapted,
	"RigLogic5.RL5.CompiledUnits.ACompiledCookInSixteenRowsWhoseGamesRunSSESavesAndItsGameRestoresEveryJointsUnitAdapted",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledCookWhoseGamesRunSSEOverSixteenRowsRestoresAdapted::RunTest(const FString& Parameters)
{
	UE::RL5Module::LODLimitTests::TestCompiledCookRestoredAdapted(*this, ERL5InstructionSet::SSE, false);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledCookWhoseGamesRunScalarOverSixteenRowsRestoresAdapted,
	"RigLogic5.RL5.CompiledUnits.ACompiledCookInSixteenRowsWhoseGamesRunScalarSavesAndItsGameRestoresEveryJointsUnitAdapted",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledCookWhoseGamesRunScalarOverSixteenRowsRestoresAdapted::RunTest(const FString& Parameters)
{
	UE::RL5Module::LODLimitTests::TestCompiledCookRestoredAdapted(*this, ERL5InstructionSet::Scalar, false);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledHalfFloatCookWhoseGamesRunFloatRestoresAdapted,
	"RigLogic5.RL5.CompiledUnits.ACompiledCookInHalfFloatsWhoseGamesRunFloatSavesAndItsGameRestoresEveryJointsAndMLUnitWidened",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledHalfFloatCookWhoseGamesRunFloatRestoresAdapted::RunTest(const FString& Parameters)
{
	UE::RL5Module::LODLimitTests::TestCompiledCookRestoredAdapted(*this, ERL5InstructionSet::AVX, true);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledHalfFloatCookInSixteenRowsWhoseGamesRunSSEInFloatRestoresAdapted,
	"RigLogic5.RL5.CompiledUnits.ACompiledCookInSixteenRowsAndHalfFloatsWhoseGamesRunSSEInFloatSavesAndItsGameRestoresEveryJointsAndMLUnitLaidAgainAndWidened",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledHalfFloatCookInSixteenRowsWhoseGamesRunSSEInFloatRestoresAdapted::RunTest(const FString& Parameters)
{
	UE::RL5Module::LODLimitTests::TestCompiledCookRestoredAdapted(*this, ERL5InstructionSet::SSE, true);
	return true;
}

// An asset cooked twice for a game's target at Compiled units only, each cook under an extension cook key of its own and
// each image built: the two packages are byte for byte one, so no byte of the cook key reaches the package.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledCookUnderAnotherCookKeyWritesTheSameBytes,
	"RigLogic5.DNA3.Cook.ACompiledCookUnderAnotherCookKeyWritesThePackageByteForByteAsTheFirst",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledCookUnderAnotherCookKeyWritesTheSameBytes::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	TArray<uint8> First;
	FString FirstKey;
	int32 NumFirstBuilds = 0;
	{
		const FCompiledCookExtension Extension(NumFirstBuilds);
		FirstKey = FDNA3AssetTestSeam::GetCookKey(FDNA3AssetTestSeam::GetCookKeyInputs(*Source, Game));
		CookedAt(*Source, Game, EDNA3CookedContent::Compiled, First);
	}
	TArray<uint8> Second;
	FString SecondKey;
	int32 NumSecondBuilds = 0;
	{
		const FCompiledCookExtension Extension(NumSecondBuilds);
		SecondKey = FDNA3AssetTestSeam::GetCookKey(FDNA3AssetTestSeam::GetCookKeyInputs(*Source, Game));
		CookedAt(*Source, Game, EDNA3CookedContent::Compiled, Second);
	}
	TestTrue(TEXT("the two cooks save under two cook keys, each building its image"), !First.IsEmpty() && !Second.IsEmpty() && FirstKey != SecondKey
		&& NumFirstBuilds == 1 && NumSecondBuilds == 1);
	TestTrue(*FString::Printf(TEXT("the two packages are byte for byte one: %d bytes against %d"), First.Num(), Second.Num()), HoldSameBytes(First, Second));
	Source->MarkAsGarbage();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledOnlyRigUnderTheSourcePolicyIsRefused,
	"RigLogic5.RL5.CompiledUnits.ACompiledOnlyRigUnderTheSourcePolicyIsRefusedOnceAndNeverAskedAgain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledOnlyRigUnderTheSourcePolicyIsRefused::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	TArray<uint8> Cooked = CompiledPackageOf(*Source, Game);
	if (!TestFalse(TEXT("the compiled cook saves"), Cooked.IsEmpty()))
	{
		Source->MarkAsGarbage();
		return false;
	}
	const FSetByCode SourceUnits(TEXT("a.RigLogic5.RepresentationPolicy"), TEXT("Source"));
	const FStreamInEditor AsAGame;
	UDNA3Asset* InAGame = LoadFrom(Cooked, true);
	if (!TestNotNull(TEXT("the package loads"), InAGame))
	{
		Source->MarkAsGarbage();
		return false;
	}
	if (TestTrue(TEXT("the package loads as an image of compiled units only"), InAGame->GetImage().IsValid() && !InAGame->GetImage()->HoldsEveryRigUnit()))
	{
		TestRefusedOnceAtEveryBind(*this, *Rigs, *InAGame, rl5::CompilationStatus::Configuration);
	}
	for (UDNA3Asset* Each : {Source, InAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

// A restore takes a compiled unit as it was cooked: a pruning threshold moved since the cook compares nothing and refuses
// nothing, and the rig evaluates bit for bit as its twin made at the cook's thresholds.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledOnlyRigWhosePruningMovedRestoresAsCooked,
	"RigLogic5.RL5.CompiledUnits.ACompiledOnlyRigWhosePruningThresholdMovedSinceTheCookRestoresEveryUnitAsCooked",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledOnlyRigWhosePruningMovedRestoresAsCooked::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FNoPruning NoPruning;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	TArray<uint8> Cooked = CompiledPackageOf(*Source, Game);
	if (!TestFalse(TEXT("the compiled cook saves"), Cooked.IsEmpty()))
	{
		Source->MarkAsGarbage();
		return false;
	}
	UDNA3Asset* TwinInAGame = nullptr;
	const TSharedPtr<FRL5Residency> Twin = FirstUseInAGame(Cooked, TwinInAGame);
	const TSharedPtr<FRL5SharedRig> TwinRig = Twin.IsValid() ? Twin->TakeRig().Rig : nullptr;
	// What a patched ini of a shipped game does: the rig is made under another threshold than its compiled units hold.
	// 0.5 above the cook's prunes every translation delta of a compile from source.
	URL5Settings* RL5Settings = GetMutableDefault<URL5Settings>();
	const float Was = RL5Settings->TranslationPruningThreshold;
	RL5Settings->TranslationPruningThreshold = Was + 0.5f;
	UDNA3Asset* InAGame = nullptr;
	const TSharedPtr<FRL5Residency> Residency = FirstUseInAGame(Cooked, InAGame);
	const TSharedPtr<FRL5SharedRig> Made = Residency.IsValid() ? Residency->TakeRig().Rig : nullptr;
	const TOptional<FRL5Configuration> Moved = InAGame != nullptr ? FRL5Configuration::OfAsset(*InAGame, nullptr) : TOptional<FRL5Configuration>();
	RL5Settings->TranslationPruningThreshold = Was;
	if (TestTrue(TEXT("the twin at the cook's thresholds and the rig at the moved one stand"), TwinRig.IsValid() && Made.IsValid() && Moved.IsSet()
		&& Moved->TranslationPruningThreshold == Was + 0.5f))
	{
		const rl5::Stats Units = Made->GetRigLogic().GetStats();
		const rl5::Stats TwinUnits = TwinRig->GetRigLogic().GetStats();
		TestTrue(*FString::Printf(TEXT("every unit restored, none refused: of %u units %u restored, %u refused; the twin's %u"), Units.numUnits, Units.numRestoredUnits,
			Units.numRefusedUnits, TwinUnits.numUnits), Units.numUnits > 0u && Units.numRestoredUnits == Units.numUnits && Units.numRefusedUnits == 0u
			&& Units.numUnits == TwinUnits.numUnits);
		TestEqual(TEXT("no fallback to Source"), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumSourceFallbacks, 0u);
		TestTrue(TEXT("at each LOD, bit for bit, as the twin at the cook's thresholds"),
			AreTheSameAtEachLOD(EvaluatedAtEachLOD(Made->GetRigLogic()), EvaluatedAtEachLOD(TwinRig->GetRigLogic())));
		FRL5Configuration AtTheCooks = Moved.GetValue();
		AtTheCooks.TranslationPruningThreshold = Was;
		const TSharedPtr<FRL5RigLogic> FromSourceMoved = ValueOrNull(FRL5RigLogic::Create(Rig.Image->TryLock(), Moved.GetValue()));
		const TSharedPtr<FRL5RigLogic> FromSourceAtTheCooks = ValueOrNull(FRL5RigLogic::Create(Rig.Image->TryLock(), AtTheCooks));
		const TArray<TArray<float>> Pruned = FromSourceMoved.IsValid() ? EvaluatedAtEachLOD(*FromSourceMoved) : TArray<TArray<float>>();
		const TArray<TArray<float>> Kept = FromSourceAtTheCooks.IsValid() ? EvaluatedAtEachLOD(*FromSourceAtTheCooks) : TArray<TArray<float>>();
		// AreTheSameAtEachLOD of an evaluation with itself: values at every LOD, so the difference is not an empty one.
		TestTrue(TEXT("compiled from source, each rig evaluates at each LOD and the moved threshold prunes what the cook's keeps"),
			AreTheSameAtEachLOD(Pruned, Pruned) && AreTheSameAtEachLOD(Kept, Kept) && Pruned.Num() == Kept.Num() && !AreTheSameAtEachLOD(Pruned, Kept));
	}
	for (UDNA3Asset* Each : {Source, TwinInAGame, InAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledOnlyRigRefusedAheadOfItsFetchReleasesItsClaimedMeshes,
	"RigLogic5.RL5.CompiledUnits.ACompiledOnlyRigRefusedAheadOfItsFetchReleasesTheMeshesClaimedForItsFirstUse",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledOnlyRigRefusedAheadOfItsFetchReleasesItsClaimedMeshes::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	// A cook that holds no bytes of the Twists units its compiled form lists: the first use's units filter keeps a unit the
	// layout holds no bytes of, the preflight's refusal, behind a Bind's claim of its mesh.
	TArray<uint8> Cooked;
	{
		int32 NumCookBuilds = 0;
		FCompiledCookExtension Extension(NumCookBuilds);
		Extension.LeftOut = n2io::sid4("rltw");
		if (!TestTrue(TEXT("the compiled cook saves"), CookedAt(*Source, Game, EDNA3CookedContent::Compiled, Cooked).IsValid()))
		{
			Source->MarkAsGarbage();
			return false;
		}
	}
	FAnimNodeFixture Fixture;
	const TCHAR* const Unprefixed[] = {TEXT("")};
	Fixture.BuildSkeletalMesh(Unprefixed);
	AddExpectedErrorPlain(TEXT("the asset holds compiled units only, so no rig is compiled from source"), EAutomationExpectedErrorFlags::Contains, 1);
	UDNA3Asset* InAGame = nullptr;
	const TSharedPtr<FRL5Residency> Residency = ResidencyInAGame(Cooked, InAGame);
	if (TestTrue(TEXT("a residency stands"), Residency.IsValid()))
	{
		FRL5SharedRigsTestSeam::IssueOnAWorker(*Residency);
		Residency->KeepAlive(FRL5MeshLOD{0}, nullptr, Fixture.Mesh.Get());
		const int32 NumClaimed = FRL5SharedRigsTestSeam::GetClaimedCaptures(*Residency).Num();
		// The launch, then its issue polled for: a wait may run the issue on the game thread.
		const double Now = FPlatformTime::Seconds();
		Residency->Advance(Now, Now);
		FRL5SharedRigsTestSeam::WaitForTheIssue(*Residency);
		AdvanceAt(*Residency, FRL5MeshLOD{0}, Now);
		const FRL5RigResult Taken = Residency->TakeRig();
		const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Residency);
		TestEqual(TEXT("the mesh reported ahead of the first use is claimed for it"), NumClaimed, 1);
		TestTrue(TEXT("the rig is refused at its one issue, ahead of the fetch: nothing read"), !Taken.Rig.IsValid() && Taken.Result.status == rl5::Status::CompiledUnitRefused
			&& Record.NumFetches == 1u && Record.NumUnitsFetched == 0u && Record.NumBytesFetched == 0u);
		TestTrue(TEXT("the launch on the game thread builds no rig units filter: the walk of the names' units and the refusal are the issue's, run on a worker"),
			Record.NumIssuesOffTheGameThread == 1u && Record.NumNamesWalks == 1u);
		TestEqual(TEXT("the refusal holds no claimed mesh, nor its capture"), FRL5SharedRigsTestSeam::GetClaimedCaptures(*Residency).Num(), 0);
		Residency->KeepAlive(FRL5MeshLOD{0}, nullptr, Fixture.Mesh.Get());
		TestEqual(TEXT("a mesh reported behind the refusal is not claimed"), FRL5SharedRigsTestSeam::GetClaimedCaptures(*Residency).Num(), 0);
	}
	for (UDNA3Asset* Each : {Source, InAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

// A game's rig run in half floats over an image of compiled units only dumped in floats: its Joints units, the Singleton
// unit among them, and its ML units restore narrowed, every other unit as dumped, none refused, no fallback to Source;
// at each LOD it evaluates bit for bit as the uncooked image's rig compiled in half floats.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledOnlyRigOfAnotherFloatingPointTypeRestoresNarrowed,
	"RigLogic5.RL5.CompiledUnits.ACompiledOnlyRigOfAnotherFloatingPointTypeRestoresEveryJointsAndMLUnitNarrowed",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledOnlyRigOfAnotherFloatingPointTypeRestoresNarrowed::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	if (!RunsHalfFloats(*this, Rig, Game))
	{
		Source->MarkAsGarbage();
		return true;
	}
	// The configuration's bytes are the form, the floating point type, the model, the instruction set.
	TArray<uint8> Cooked = CompiledPackageOf(*Source, Game, FCarriedByte(1, static_cast<uint8>(ERL5FloatingPointType::HalfFloat)));
	UDNA3Asset* InAGame = nullptr;
	const TSharedPtr<FRL5Residency> Residency = TestFalse(TEXT("the compiled cook saves"), Cooked.IsEmpty()) ? FirstUseInAGame(Cooked, InAGame) : nullptr;
	const FRL5RigResult Taken = Residency.IsValid() ? Residency->TakeRig() : FRL5RigResult();
	if (TestNotNull(TEXT("the game loads the cooked asset"), InAGame) && TestTrue(TEXT("the game's rig stands from LOD 0 over the image of compiled units only"),
		Taken.Rig.IsValid() && Taken.Rig->GetFirstLOD().Value == 0u && !InAGame->GetImage()->HoldsEveryRigUnit()))
	{
		const rl5::Stats Units = Taken.Rig->GetRigLogic().GetStats();
		const n2io::UnitType Typed[] = {CompiledJointsUnitType(), CompiledJointsSingletonUnitType(), CompiledMLUnitType()};
		const uint32 NumNarrowed = NumUnitsOf(InAGame->GetImage()->TryLock(), Typed);
		TestTrue(*FString::Printf(TEXT("run in half floats: of %u units %u restored, %u adapted of %u Joints and ML units, %u refused; %u fallbacks to Source"), Units.numUnits,
			Units.numRestoredUnits, Units.numAdaptedUnits, NumNarrowed, Units.numRefusedUnits, FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumSourceFallbacks),
			Taken.Rig->GetRigLogic().GetLibraryRig().configuration().active().floatingPointType == rl5::FloatingPointType::HalfFloat && Units.numUnits > 0u && Units.numRestoredUnits == Units.numUnits && NumNarrowed > 0u
			&& Units.numAdaptedUnits == NumNarrowed && Units.numRefusedUnits == 0u && FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumSourceFallbacks == 0u);
		TOptional<FRL5Configuration> InHalfFloats = FRL5Configuration::OfAsset(*InAGame, nullptr);
		if (InHalfFloats.IsSet())
		{
			InHalfFloats->FloatingPointType = ERL5FloatingPointType::HalfFloat;
		}
		const TSharedPtr<FRL5RigLogic> Uncooked = InHalfFloats.IsSet() ? ValueOrNull(FRL5RigLogic::Create(Rig.Image->TryLock(), InHalfFloats.GetValue())) : nullptr;
		TestTrue(TEXT("at each LOD, bit for bit, as the uncooked image's rig in HalfFloat"),
			Uncooked.IsValid() && AreTheSameAtEachLOD(EvaluatedAtEachLOD(Taken.Rig->GetRigLogic()), EvaluatedAtEachLOD(*Uncooked)));
	}
	for (UDNA3Asset* Each : {Source, InAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledOnlyFirstUseOfEveryCompiledUnitDamaged,
	"RigLogic5.RL5.CompiledUnits.ACompiledOnlyFirstUseWhoseEveryCompiledUnitTheRestoreRefusesCompilesWhatTheAssetHoldsTheSourceOfAndKeepsTheCoarserRigInOneErrorForEachFact",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledOnlyFirstUseOfEveryCompiledUnitDamaged::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	TArray<uint8> Cooked = CompiledPackageOf(*Source, Game);
	const TSharedPtr<const FDNA3ImageBulkData> Layout = FDNA3AssetTestSeam::GetCookedLayout(*Source, Game);
	TArray<uint8> Damaged = Cooked;
	if (!TestTrue(TEXT("the compiled cook saves, and compiled units out of its inline data are overwritten in the package"), !Cooked.IsEmpty() && Layout.IsValid()
		&& DamageTheUnits(Damaged, *Layout) > 0))
	{
		Source->MarkAsGarbage();
		return false;
	}
	UDNA3Asset* TwinInAGame = nullptr;
	const TSharedPtr<FRL5Residency> Twin = FirstUseInAGame(Cooked, TwinInAGame);
	const TSharedPtr<FRL5SharedRig> TwinRig = Twin.IsValid() ? Twin->TakeRig().Rig : nullptr;
	const rl5::Stats TwinUnits = TwinRig.IsValid() ? TwinRig->GetRigLogic().GetStats() : rl5::Stats();
	// Every compiled unit overwritten, asked at LOD 0: those whose source the cook keeps (the id tables) compile from it,
	// and chunk 0's Joints unit, whose deltaBlocks source the cook drops, leaves LOD 0 out. Two facts, one Error each; the
	// first counts every unit of the rig, each restore refused over its damaged bytes.
	AddExpectedErrorPlain(TEXT("a compiled unit was refused (3 of its 3 units do not restore, 3 of them damaged): they compile from the source the asset holds"),
		EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT("the rig's LODs finer than 1 are not fetched again: a unit a first use's window reads was not resident"), EAutomationExpectedErrorFlags::Contains, 1);
	UDNA3Asset* InAGame = nullptr;
	const TSharedPtr<FRL5Residency> Residency = FirstUseInAGame(Damaged, InAGame);
	if (TestTrue(TEXT("the undamaged twin makes its rig from LOD 0, and a residency stands over the damaged package"), TwinRig.IsValid() && TwinRig->GetFirstLOD().Value == 0u
		&& Residency.IsValid()))
	{
		const uint32 NumTwinFetches = FRL5SharedRigsTestSeam::GetStepRecord(*Twin).NumFetches;
		const FRL5RigResult Taken = Residency->TakeRig();
		const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Residency);
		const rl5::Stats Units = Taken.Rig.IsValid() ? Taken.Rig->GetRigLogic().GetStats() : rl5::Stats();
		TestTrue(*FString::Printf(TEXT("the coarser rig is kept, from LOD 1, each of its 3 units compiled from source behind its refused restore: from LOD %d, of %u units (the twin's %u) %u restored, %u refused"),
			Taken.Rig.IsValid() ? static_cast<int32>(Taken.Rig->GetFirstLOD().Value) : INDEX_NONE, Units.numUnits, TwinUnits.numUnits, Units.numRestoredUnits, Units.numRefusedUnits),
			Taken.Rig.IsValid() && Taken.Result.status == rl5::Status::Ok && Taken.Rig->GetFirstLOD().Value == 1u && Units.numUnits == 3u && Units.numRestoredUnits == 0u
			&& Units.numRefusedUnits == 3u);
		TestTrue(*FString::Printf(TEXT("the twin's fetches, no fallback to Source: %u fetches against the twin's %u, %u fallbacks"), Record.NumFetches, NumTwinFetches, Record.NumSourceFallbacks),
			Record.NumFetches == NumTwinFetches && Record.NumSourceFallbacks == 0u);
		const TArray<float> AtLOD1 = Taken.Rig.IsValid() ? OutputsByIdAt(Taken.Rig->GetRigLogic(), Rig, 1u) : TArray<float>();
		const TArray<float> TwinAtLOD1 = OutputsByIdAt(TwinRig->GetRigLogic(), Rig, 1u);
		TestTrue(*FString::Printf(TEXT("at LOD 1 the rig's outputs are, bit for bit by object id, the undamaged twin's: %d outputs against its %d"), AtLOD1.Num(), TwinAtLOD1.Num()),
			AreTheSameValues(AtLOD1, TwinAtLOD1));
		AdvanceAt(*Residency, FRL5MeshLOD{0}, FPlatformTime::Seconds() + 60.0);
		TestTrue(TEXT("nothing is asked again behind the retry delay, the same rig standing from LOD 1"), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFetches == NumTwinFetches
			&& Residency->GetRig().Rig == Taken.Rig && Taken.Rig.IsValid() && Taken.Rig->GetFirstLOD().Value == 1u);
	}
	for (UDNA3Asset* Each : {Source, TwinInAGame, InAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledOnlyArrivalThatDoesNotStandIsRefused,
	"RigLogic5.RL5.CompiledUnits.ACompiledOnlyArrivalThatDoesNotAllComeToStandIsRefusedAndNothingFinerIsFetchedAgain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledOnlyArrivalThatDoesNotStandIsRefused::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	const TOptional<FRL5FrameEnd> FrameEnd = Rigs != nullptr ? FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs) : TOptional<FRL5FrameEnd>();
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source) || !TestTrue(TEXT("outside every world's tick a frame end is made"), FrameEnd.IsSet()))
	{
		return false;
	}
	// On demand, LOD 1 first: the authored rig's objects are at chunk 0, which states LOD 0 alone, so the first use reads
	// none of its compiled units and LOD 0's arrival reads them.
	Source->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::OnDemand);
	TArray<uint8> Cooked = CompiledPackageOf(*Source, Game);
	const TSharedPtr<const FDNA3ImageBulkData> Layout = FDNA3AssetTestSeam::GetCookedLayout(*Source, Game);
	if (!TestTrue(TEXT("the compiled cook saves, and chunk 0's compiled units are overwritten in the package"), !Cooked.IsEmpty() && Layout.IsValid()
		&& DamageTheUnits(Cooked, *Layout, TOptional<uint32>(0u)) > 0))
	{
		Source->MarkAsGarbage();
		return false;
	}
	UDNA3Asset* InAGame = nullptr;
	const TSharedPtr<FRL5Residency> Residency = FirstUseInAGame(Cooked, InAGame, FRL5MeshLOD{1});
	const TSharedPtr<FRL5SharedRig> AtLOD1 = Residency.IsValid() ? Residency->TakeRig().Rig : nullptr;
	if (TestTrue(TEXT("the first use makes the rig from LOD 1"), AtLOD1.IsValid() && AtLOD1->GetFirstLOD().Value == 1u))
	{
		AddExpectedErrorPlain(TEXT("the asset holds compiled units only, so no rig is compiled from source"), EAutomationExpectedErrorFlags::Contains, 1);
		const double Now = FPlatformTime::Seconds();
		AdvanceAt(*Residency, FRL5MeshLOD{0}, Now, FrameEnd.GetPtrOrNull());
		const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Residency);
		const uint32 NumFetches = Record.NumFetches;
		TestTrue(TEXT("the arrival is refused in one Error: the rig keeps LOD 1 alone, no fallback to Source"), Residency->GetRig().Rig == AtLOD1
			&& AtLOD1->GetFirstLOD().Value == 1u && Record.NumSourceFallbacks == 0u && NumFetches > 1u);
		AdvanceAt(*Residency, FRL5MeshLOD{0}, Now + 60.0, FrameEnd.GetPtrOrNull());
		TestTrue(TEXT("nothing finer is fetched again behind the retry delay"), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFetches == NumFetches
			&& AtLOD1->GetFirstLOD().Value == 1u);
	}
	for (UDNA3Asset* Each : {Source, InAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledOnlyFirstUseAtTheDamagedLODKeepsTheWholeRig,
	"RigLogic5.RL5.CompiledUnits.ACompiledOnlyFirstUseAtALODWhoseCompiledUnitTheRestoreRefusesCompilesItFromTheSourceTheAssetHoldsAndKeepsTheWholeRigInOneError",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledOnlyFirstUseAtTheDamagedLODKeepsTheWholeRig::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	// Chunk 0's Twists unit alone overwritten: its source, the twist id table, is one the cook keeps, and the first use at
	// LOD 0 fetches it beside the compiled unit.
	Source->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::OnDemand);
	TArray<uint8> Undamaged = CompiledPackageOf(*Source, Game);
	const TSharedPtr<const FDNA3ImageBulkData> Layout = FDNA3AssetTestSeam::GetCookedLayout(*Source, Game);
	TArray<uint8> Damaged = Undamaged;
	if (!TestTrue(TEXT("the compiled cook saves, and chunk 0's Twists unit is overwritten in the package"), !Undamaged.IsEmpty() && Layout.IsValid()
		&& DamageTheUnits(Damaged, *Layout, TOptional<uint32>(0u), TOptional<n2io::UnitType>(n2io::sid4("rltw"))) > 0))
	{
		Source->MarkAsGarbage();
		return false;
	}
	UDNA3Asset* TwinInAGame = nullptr;
	const TSharedPtr<FRL5Residency> Twin = FirstUseInAGame(Undamaged, TwinInAGame);
	const TSharedPtr<FRL5SharedRig> TwinRig = Twin.IsValid() ? Twin->TakeRig().Rig : nullptr;
	const rl5::Stats TwinUnits = TwinRig.IsValid() ? TwinRig->GetRigLogic().GetStats() : rl5::Stats();
	AddExpectedErrorPlain(FString::Printf(TEXT("a compiled unit was refused (1 of its %u units do not restore, 1 of them damaged): they compile from the source the asset holds"), TwinUnits.numUnits),
		EAutomationExpectedErrorFlags::Contains, 1);
	UDNA3Asset* InAGame = nullptr;
	const TSharedPtr<FRL5Residency> Residency = FirstUseInAGame(Damaged, InAGame);
	if (TestTrue(TEXT("the undamaged twin makes its rig from LOD 0, every unit restored, and a residency stands over the damaged package"), TwinRig.IsValid()
		&& TwinRig->GetFirstLOD().Value == 0u && TwinUnits.numUnits > 0u && TwinUnits.numRestoredUnits == TwinUnits.numUnits && Residency.IsValid()))
	{
		const uint32 NumTwinFetches = FRL5SharedRigsTestSeam::GetStepRecord(*Twin).NumFetches;
		const FRL5RigResult Taken = Residency->TakeRig();
		const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Residency);
		const rl5::Stats Units = Taken.Rig.IsValid() ? Taken.Rig->GetRigLogic().GetStats() : rl5::Stats();
		TestTrue(*FString::Printf(TEXT("the whole rig is kept, from LOD 0, the one unit not restored compiled from source behind its refused restore: of %u units (the twin's %u) %u restored, %u refused"),
			Units.numUnits, TwinUnits.numUnits, Units.numRestoredUnits, Units.numRefusedUnits),
			Taken.Rig.IsValid() && Taken.Result.status == rl5::Status::Ok && Taken.Rig->GetFirstLOD().Value == 0u && Units.numUnits == TwinUnits.numUnits
			&& Units.numRestoredUnits + 1u == Units.numUnits && Units.numRefusedUnits == 1u);
		TestTrue(*FString::Printf(TEXT("the twin's fetches, no fallback to Source: %u fetches against the twin's %u, %u fallbacks"), Record.NumFetches, NumTwinFetches, Record.NumSourceFallbacks),
			Record.NumFetches == NumTwinFetches && Record.NumSourceFallbacks == 0u);
		const uint32 NumLODs = static_cast<uint32>(TwinRig->GetRigLogic().GetLibraryRig().lods().length());
		bool bSameValues = Taken.Rig.IsValid() && NumLODs > 1u && Taken.Rig->GetRigLogic().GetLibraryRig().lods().length() == NumLODs;
		for (uint32 LOD = 0u; bSameValues && LOD < NumLODs; ++LOD)
		{
			bSameValues = AreTheSameValues(EvaluatedAt(Taken.Rig->GetRigLogic(), LOD), EvaluatedAt(TwinRig->GetRigLogic(), LOD));
		}
		TestTrue(TEXT("at every LOD the rig's values are, bit for bit, the undamaged twin's"), bSameValues);
		AdvanceAt(*Residency, FRL5MeshLOD{0}, FPlatformTime::Seconds() + 60.0);
		TestTrue(TEXT("nothing is asked again behind the retry delay, the same rig standing"), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFetches == NumTwinFetches
			&& Residency->GetRig().Rig == Taken.Rig);
	}
	for (UDNA3Asset* Each : {Source, TwinInAGame, InAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledOnlyArrivalCompilingFromSourceKeepsTheRig,
	"RigLogic5.RL5.CompiledUnits.ACompiledOnlyArrivalWhoseCompiledUnitTheRestoreRefusesCompilesItFromTheSourceTheAssetHoldsAndPublishesInOneError",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledOnlyArrivalCompilingFromSourceKeepsTheRig::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	const TOptional<FRL5FrameEnd> FrameEnd = Rigs != nullptr ? FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs) : TOptional<FRL5FrameEnd>();
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source) || !TestTrue(TEXT("outside every world's tick a frame end is made"), FrameEnd.IsSet()))
	{
		return false;
	}
	// Chunk 0's Twists unit alone overwritten, its source the twist id table the cook keeps: the first use at LOD 1 reads
	// neither, LOD 0's arrival fetches both.
	Source->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::OnDemand);
	TArray<uint8> Undamaged = CompiledPackageOf(*Source, Game);
	const TSharedPtr<const FDNA3ImageBulkData> Layout = FDNA3AssetTestSeam::GetCookedLayout(*Source, Game);
	TArray<uint8> Damaged = Undamaged;
	if (!TestTrue(TEXT("the compiled cook saves, and chunk 0's Twists unit is overwritten in the package"), !Undamaged.IsEmpty() && Layout.IsValid()
		&& DamageTheUnits(Damaged, *Layout, TOptional<uint32>(0u), TOptional<n2io::UnitType>(n2io::sid4("rltw"))) > 0))
	{
		Source->MarkAsGarbage();
		return false;
	}
	const double Now = FPlatformTime::Seconds();
	UDNA3Asset* TwinInAGame = nullptr;
	const TSharedPtr<FRL5Residency> Twin = FirstUseInAGame(Undamaged, TwinInAGame, FRL5MeshLOD{1});
	if (Twin.IsValid())
	{
		AdvanceAt(*Twin, FRL5MeshLOD{0}, Now, FrameEnd.GetPtrOrNull());
	}
	const TSharedPtr<FRL5SharedRig> TwinRig = Twin.IsValid() ? Twin->TakeRig().Rig : nullptr;
	const rl5::Stats TwinUnits = TwinRig.IsValid() ? TwinRig->GetRigLogic().GetStats() : rl5::Stats();
	UDNA3Asset* InAGame = nullptr;
	const TSharedPtr<FRL5Residency> Residency = FirstUseInAGame(Damaged, InAGame, FRL5MeshLOD{1});
	const TSharedPtr<FRL5SharedRig> AtLOD1 = Residency.IsValid() ? Residency->TakeRig().Rig : nullptr;
	if (TestTrue(*FString::Printf(TEXT("the undamaged twin stands from LOD 0, every unit restored, and the damaged package's first use from LOD 1: the twin from LOD %d, of %u units %u restored; the damaged from LOD %d"),
		TwinRig.IsValid() ? static_cast<int32>(TwinRig->GetFirstLOD().Value) : INDEX_NONE, TwinUnits.numUnits, TwinUnits.numRestoredUnits,
		AtLOD1.IsValid() ? static_cast<int32>(AtLOD1->GetFirstLOD().Value) : INDEX_NONE), TwinRig.IsValid()
		&& TwinRig->GetFirstLOD().Value == 0u && TwinUnits.numUnits > 0u && TwinUnits.numRestoredUnits == TwinUnits.numUnits && AtLOD1.IsValid() && AtLOD1->GetFirstLOD().Value == 1u))
	{
		AddExpectedErrorPlain(FString::Printf(TEXT("a compiled unit was refused (1 of its %u units do not restore, 1 of them damaged): they compile from the source the asset holds"), TwinUnits.numUnits),
			EAutomationExpectedErrorFlags::Contains, 1);
		AdvanceAt(*Residency, FRL5MeshLOD{0}, Now, FrameEnd.GetPtrOrNull());
		const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Residency);
		const uint32 NumTwinFetches = FRL5SharedRigsTestSeam::GetStepRecord(*Twin).NumFetches;
		const rl5::Stats Units = AtLOD1->GetRigLogic().GetStats();
		TestTrue(*FString::Printf(TEXT("LOD 0 arrives into the same rig, the one unit not restored compiled from source behind its refused restore, no fallback to Source: from LOD %u, of %u units (the twin's %u) %u restored, %u refused; %u fetches against the twin's %u, %u fallbacks"),
			AtLOD1->GetFirstLOD().Value, Units.numUnits, TwinUnits.numUnits, Units.numRestoredUnits, Units.numRefusedUnits, Record.NumFetches, NumTwinFetches, Record.NumSourceFallbacks),
			Residency->GetRig().Rig == AtLOD1 && AtLOD1->GetFirstLOD().Value == 0u && Units.numUnits == TwinUnits.numUnits && Units.numRestoredUnits + 1u == Units.numUnits
			&& Units.numRefusedUnits == 1u && Record.NumSourceFallbacks == 0u && Record.NumFetches == NumTwinFetches);
		bool bSameValues = TwinRig->GetRigLogic().GetLibraryRig().lods().length() == AtLOD1->GetRigLogic().GetLibraryRig().lods().length();
		for (uint32 LOD = 0u; bSameValues && LOD <= TwinRig->GetRigLogic().GetLibraryRig().lods().last; ++LOD)
		{
			bSameValues = AreTheSameValues(EvaluatedAt(AtLOD1->GetRigLogic(), LOD), EvaluatedAt(TwinRig->GetRigLogic(), LOD));
		}
		TestTrue(TEXT("at every LOD the rig's values are, bit for bit, the undamaged twin's"), bSameValues);
		AdvanceAt(*Residency, FRL5MeshLOD{0}, Now + 60.0, FrameEnd.GetPtrOrNull());
		TestTrue(TEXT("nothing is fetched again behind the retry delay"), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFetches == NumTwinFetches
			&& Residency->GetRig().Rig == AtLOD1);
	}
	for (UDNA3Asset* Each : {Source, TwinInAGame, InAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledOnlyFirstUseOfAJointsAndATwistsUnitDamaged,
	"RigLogic5.RL5.CompiledUnits.ACompiledOnlyFirstUseWhoseJointsUnitHasNoSourceAndWhoseTwistsUnitHasOneKeepsTheCoarserRigInOneErrorForEachFact",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledOnlyFirstUseOfAJointsAndATwistsUnitDamaged::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	// Chunk 0's Joints unit, whose source, the deltaBlocks unit, the cook drops, and its Twists unit, whose source, the
	// twist id table, the cook keeps, both overwritten; asked at LOD 0 first.
	Source->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::OnDemand);
	TArray<uint8> Undamaged = CompiledPackageOf(*Source, Game);
	const TSharedPtr<const FDNA3ImageBulkData> Layout = FDNA3AssetTestSeam::GetCookedLayout(*Source, Game);
	TArray<uint8> Damaged = Undamaged;
	if (!TestTrue(TEXT("the compiled cook saves, and chunk 0's Joints and Twists units are overwritten in the package"), !Undamaged.IsEmpty() && Layout.IsValid()
		&& DamageTheUnits(Damaged, *Layout, TOptional<uint32>(0u), TOptional<n2io::UnitType>(n2io::sid4("rljt"))) > 0
		&& DamageTheUnits(Damaged, *Layout, TOptional<uint32>(0u), TOptional<n2io::UnitType>(n2io::sid4("rltw"))) > 0))
	{
		Source->MarkAsGarbage();
		return false;
	}
	// Two facts, one Error each: a unit that did not restore and compiled from source, and a LOD whose unit has no source.
	AddExpectedErrorPlain(TEXT("units do not restore, 1 of them damaged): they compile from the source the asset holds"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT("the rig's LODs finer than 1 are not fetched again: a unit a first use's window reads was not resident"), EAutomationExpectedErrorFlags::Contains, 1);
	UDNA3Asset* TwinInAGame = nullptr;
	UDNA3Asset* InAGame = nullptr;
	const TSharedPtr<FRL5Residency> Twin = FirstUseInAGame(Undamaged, TwinInAGame);
	const TSharedPtr<FRL5SharedRig> TwinRig = Twin.IsValid() ? Twin->TakeRig().Rig : nullptr;
	const TSharedPtr<FRL5Residency> Residency = FirstUseInAGame(Damaged, InAGame);
	const FRL5RigResult Taken = Residency.IsValid() ? Residency->TakeRig() : FRL5RigResult();
	if (TestTrue(TEXT("the undamaged twin stands from LOD 0, and the damaged package's rig is kept"), TwinRig.IsValid() && TwinRig->GetFirstLOD().Value == 0u && Taken.Rig.IsValid()))
	{
		const rl5::Stats Units = Taken.Rig->GetRigLogic().GetStats();
		const uint32 NumTwinFetches = FRL5SharedRigsTestSeam::GetStepRecord(*Twin).NumFetches;
		const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Residency);
		const uint32 NumTwinUnits = TwinRig->GetRigLogic().GetStats().numUnits;
		TestTrue(*FString::Printf(TEXT("the rig stands from LOD 1, the Twists unit compiled from source behind its refused restore, the Joints unit left out: from LOD %u, of %u units (the twin's %u) %u restored, %u refused; %u fetches against the twin's %u, %u fallbacks"),
			Taken.Rig->GetFirstLOD().Value, Units.numUnits, NumTwinUnits, Units.numRestoredUnits, Units.numRefusedUnits, Record.NumFetches, NumTwinFetches, Record.NumSourceFallbacks),
			Taken.Rig->GetFirstLOD().Value == 1u && Units.numUnits + 1u == NumTwinUnits && Units.numRestoredUnits + 1u == Units.numUnits && Units.numRefusedUnits == 1u && Record.NumSourceFallbacks == 0u
			&& Record.NumFetches == NumTwinFetches);
		TestTrue(TEXT("at LOD 1 the rig's values are, bit for bit, the undamaged twin's"),
			AreTheSameValues(EvaluatedAt(Taken.Rig->GetRigLogic(), 1u), EvaluatedAt(TwinRig->GetRigLogic(), 1u)));
		AdvanceAt(*Residency, FRL5MeshLOD{0}, FPlatformTime::Seconds() + 60.0);
		TestTrue(TEXT("nothing is fetched again behind the retry delay, the same rig standing from LOD 1"), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFetches == NumTwinFetches
			&& Residency->GetRig().Rig == Taken.Rig && Taken.Rig->GetFirstLOD().Value == 1u);
	}
	for (UDNA3Asset* Each : {Source, TwinInAGame, InAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledOnlyUnitWhoseSourceFailsToo,
	"RigLogic5.RL5.CompiledUnits.ACompiledOnlyUnitWhoseRestoreAndSourceBothFailKeepsTheCoarserRigFarFirstAndLeavesNoRigCloseFirstInOneErrorEach",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledOnlyUnitWhoseSourceFailsToo::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	const TOptional<FRL5FrameEnd> FrameEnd = Rigs != nullptr ? FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs) : TOptional<FRL5FrameEnd>();
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source) || !TestTrue(TEXT("outside every world's tick a frame end is made"), FrameEnd.IsSet()))
	{
		return false;
	}
	// Chunk 0's Twists unit overwritten, and its source, the twist id table the cook keeps, overwritten so that it fails
	// the unit layout gate. Read in both orders.
	Source->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::OnDemand);
	TArray<uint8> FarFirst = CompiledPackageOf(*Source, Game);
	const TSharedPtr<const FDNA3ImageBulkData> Layout = FDNA3AssetTestSeam::GetCookedLayout(*Source, Game);
	if (!TestTrue(TEXT("the compiled cook saves, and chunk 0's Twists unit and twist id table are overwritten in the package"), !FarFirst.IsEmpty() && Layout.IsValid()
		&& DamageTheUnits(FarFirst, *Layout, TOptional<uint32>(0u), TOptional<n2io::UnitType>(n2io::sid4("rltw"))) > 0
		&& DamageTheUnits(FarFirst, *Layout, TOptional<uint32>(0u), TOptional<n2io::UnitType>(dna3::units::twistIdTable)) > 0))
	{
		Source->MarkAsGarbage();
		return false;
	}
	TArray<uint8> CloseFirst = FarFirst;
	AddExpectedErrorPlain(TEXT("the rig's LODs finer than 1 are not fetched again: its units fail the unit layout gate"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT("the DNA3 asset's image fails the unit layout gate behind its fetch"), EAutomationExpectedErrorFlags::Contains, 1);
	UDNA3Asset* FarInAGame = nullptr;
	UDNA3Asset* CloseInAGame = nullptr;
	const double Now = FPlatformTime::Seconds();
	const TSharedPtr<FRL5Residency> Far = FirstUseInAGame(FarFirst, FarInAGame, FRL5MeshLOD{1});
	const TSharedPtr<FRL5SharedRig> AtLOD1 = Far.IsValid() ? Far->TakeRig().Rig : nullptr;
	if (TestTrue(TEXT("far first, the rig stands from LOD 1"), AtLOD1.IsValid() && AtLOD1->GetFirstLOD().Value == 1u))
	{
		AdvanceAt(*Far, FRL5MeshLOD{0}, Now, FrameEnd.GetPtrOrNull());
		const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Far);
		const uint32 NumFetches = Record.NumFetches;
		TestTrue(TEXT("then LOD 0's arrival is refused at its gate: the same rig from LOD 1, no fallback to Source"), Far->GetRig().Rig == AtLOD1
			&& AtLOD1->GetFirstLOD().Value == 1u && Record.NumSourceFallbacks == 0u && NumFetches > 1u);
		AdvanceAt(*Far, FRL5MeshLOD{0}, Now + 60.0, FrameEnd.GetPtrOrNull());
		TestTrue(TEXT("nothing finer is fetched again behind the retry delay"), FRL5SharedRigsTestSeam::GetStepRecord(*Far).NumFetches == NumFetches
			&& Far->GetRig().Rig == AtLOD1 && AtLOD1->GetFirstLOD().Value == 1u);
	}
	const TSharedPtr<FRL5Residency> Close = FirstUseInAGame(CloseFirst, CloseInAGame);
	if (TestTrue(TEXT("close first, a residency stands"), Close.IsValid()))
	{
		const FRL5RigResult Taken = Close->TakeRig();
		const uint32 NumFetches = FRL5SharedRigsTestSeam::GetStepRecord(*Close).NumFetches;
		// No coarser rig stands in this order to keep: none is built.
		TestTrue(TEXT("close first, the first use's gate refuses the image: no rig"), !Taken.Rig.IsValid() && NumFetches > 0u);
		AdvanceAt(*Close, FRL5MeshLOD{0}, Now + 60.0, FrameEnd.GetPtrOrNull());
		TestTrue(TEXT("nothing is asked again behind the retry delay"), FRL5SharedRigsTestSeam::GetStepRecord(*Close).NumFetches == NumFetches && !Close->GetRig().Rig.IsValid());
	}
	for (UDNA3Asset* Each : {Source, FarInAGame, CloseInAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledOnlyFirstUseShortOfItsWindowRefusesTheFinerLODs,
	"RigLogic5.RL5.CompiledUnits.ACompiledOnlyFirstUseThatDoesNotAllComeToStandKeepsItsCoarserLODsAndRefusesTheFinerOnesAtOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledOnlyFirstUseShortOfItsWindowRefusesTheFinerLODs::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	const TOptional<FRL5FrameEnd> FrameEnd = Rigs != nullptr ? FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs) : TOptional<FRL5FrameEnd>();
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source) || !TestTrue(TEXT("outside every world's tick a frame end is made"), FrameEnd.IsSet()))
	{
		return false;
	}
	// Chunk 0's Joints unit alone overwritten: the cook drops its source, the deltaBlocks unit, so the unit is left out of
	// the rig, where the twists' and the channels' units compile from the id tables the cook keeps. Read in both orders,
	// beside its undamaged twin.
	Source->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::OnDemand);
	TArray<uint8> Undamaged = CompiledPackageOf(*Source, Game);
	const TSharedPtr<const FDNA3ImageBulkData> Layout = FDNA3AssetTestSeam::GetCookedLayout(*Source, Game);
	bool bSourceDropped = false;
	for (const FUnitExtent& Extent : Layout.IsValid() ? ExtentsOf(Layout->GetFirstInlineRange()) : TArray<FUnitExtent>())
	{
		bSourceDropped |= Extent.Entry.type == dna3::units::deltaBlock && Extent.Entry.id == 0u && !HeldBytesOf(*Layout, Extent.Offset, Extent.Entry.size).IsSet();
	}
	TArray<uint8> LOD0First = Undamaged;
	if (!TestTrue(TEXT("the compiled cook saves, leaves chunk 0's deltaBlocks unit with no bytes, and chunk 0's Joints unit is overwritten in the package"), !Undamaged.IsEmpty()
		&& bSourceDropped && DamageTheUnits(LOD0First, *Layout, TOptional<uint32>(0u), TOptional<n2io::UnitType>(n2io::sid4("rljt"))) > 0))
	{
		Source->MarkAsGarbage();
		return false;
	}
	TArray<uint8> LOD1First = LOD0First;
	// One Error each order: the first use's, naming the window; the arrival's, naming a finer LOD.
	AddExpectedErrorPlain(FString::Printf(TEXT("the rig's LODs finer than 1 are not fetched again: a unit a first use's window reads was not resident: %s"),
		*UE::RL5Module::Private::DescribeCompiledOnlyRefusal(rl5::Result(rl5::Status::NotResident))), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT(" a finer LOD"), EAutomationExpectedErrorFlags::Contains, 1);
	UDNA3Asset* WholeInAGame = nullptr;
	UDNA3Asset* ArrivedInAGame = nullptr;
	UDNA3Asset* InAGame = nullptr;
	const TSharedPtr<FRL5Residency> Whole = FirstUseInAGame(Undamaged, WholeInAGame);
	const TSharedPtr<FRL5Residency> Arrived = FirstUseInAGame(LOD1First, ArrivedInAGame, FRL5MeshLOD{1});
	const double Now = FPlatformTime::Seconds();
	if (Arrived.IsValid())
	{
		AdvanceAt(*Arrived, FRL5MeshLOD{0}, Now, FrameEnd.GetPtrOrNull());
	}
	const TSharedPtr<FRL5Residency> Residency = FirstUseInAGame(LOD0First, InAGame);
	const TSharedPtr<FRL5SharedRig> WholeRig = Whole.IsValid() ? Whole->TakeRig().Rig : nullptr;
	const FRL5RigResult ArrivedTaken = Arrived.IsValid() ? Arrived->TakeRig() : FRL5RigResult();
	const TSharedPtr<FRL5SharedRig>& ArrivedRig = ArrivedTaken.Rig;
	const FRL5RigResult Taken = Residency.IsValid() ? Residency->TakeRig() : FRL5RigResult();
	if (TestTrue(TEXT("the undamaged twin stands from LOD 0, the LOD-1-first order keeps LOD 1 alone, and the LOD-0-first order makes a rig"), WholeRig.IsValid()
		&& WholeRig->GetFirstLOD().Value == 0u && ArrivedRig.IsValid() && ArrivedRig->GetFirstLOD().Value == 1u && Taken.Rig.IsValid()))
	{
		const uint32 NumWholeFetches = FRL5SharedRigsTestSeam::GetStepRecord(*Whole).NumFetches;
		const FRL5Residency::FStepRecord& Record = FRL5SharedRigsTestSeam::GetStepRecord(*Residency);
		const FRL5Residency::FStepRecord& ArrivedRecord = FRL5SharedRigsTestSeam::GetStepRecord(*Arrived);
		const rl5::Stats Units = Taken.Rig->GetRigLogic().GetStats();
		TestTrue(*FString::Printf(TEXT("the LOD-1-first order's end state: the rig keeps LOD 1 alone, every unit it holds restored, its result the other order's, no fallback to Source; the first use's fetch alone, %u fetches against the undamaged twin's %u"),
			Record.NumFetches, NumWholeFetches), Taken.Rig->GetFirstLOD().Value == 1u && Units.numUnits > 0u && Units.numRestoredUnits == Units.numUnits
			&& Taken.Result.status == ArrivedTaken.Result.status && Taken.Fetch == ArrivedTaken.Fetch && Record.NumSourceFallbacks == 0u && ArrivedRecord.NumSourceFallbacks == 0u
			&& Record.NumFetches == NumWholeFetches);
		// By object id: the LOD-1-first rig was made from a window of LOD 1, whose slots are not laid as a rig's made from LOD 0.
		const uint32 NumLODs = static_cast<uint32>(WholeRig->GetRigLogic().GetLibraryRig().lods().length());
		for (uint32 LOD = 1u; LOD < NumLODs; ++LOD)
		{
			const TArray<float> Expected = OutputsByIdAt(WholeRig->GetRigLogic(), Rig, LOD);
			const TArray<float> LOD0FirstOutputs = OutputsByIdAt(Taken.Rig->GetRigLogic(), Rig, LOD);
			const TArray<float> LOD1FirstOutputs = OutputsByIdAt(ArrivedRig->GetRigLogic(), Rig, LOD);
			TestTrue(*FString::Printf(TEXT("at LOD %u both orders' rigs have, bit for bit by object id, the undamaged twin's outputs: %d and %d outputs against its %d"),
				LOD, LOD0FirstOutputs.Num(), LOD1FirstOutputs.Num(), Expected.Num()), AreTheSameValues(LOD0FirstOutputs, Expected) && AreTheSameValues(LOD1FirstOutputs, Expected));
		}
		TestTrue(*FString::Printf(TEXT("every order's rig holds the undamaged twin's %u LODs"), NumLODs), NumLODs > 1u && Taken.Rig->GetRigLogic().GetLibraryRig().lods().length() == NumLODs
			&& ArrivedRig->GetRigLogic().GetLibraryRig().lods().length() == NumLODs);
		AdvanceAt(*Residency, FRL5MeshLOD{0}, Now + 60.0, FrameEnd.GetPtrOrNull());
		TestTrue(TEXT("nothing finer is fetched again behind the retry delay, as in the LOD-1-first order"), FRL5SharedRigsTestSeam::GetStepRecord(*Residency).NumFetches == NumWholeFetches
			&& Residency->GetRig().Rig == Taken.Rig && Taken.Rig->GetFirstLOD().Value == 1u);
	}
	for (UDNA3Asset* Each : {Source, WholeInAGame, ArrivedInAGame, InAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledOnlyFirstUseAtACoarseLODStands,
	"RigLogic5.RL5.CompiledUnits.ACompiledOnlyFirstUseAtACoarseLODRestoresEveryUnitItsRigHoldsAndStands",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledOnlyFirstUseAtACoarseLODStands::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	// The cook judges the rig over the whole image; the refusal behind every first use judges the rig of the window it
	// was made from, here LOD 1's alone.
	Source->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::OnDemand);
	TArray<uint8> Cooked = CompiledPackageOf(*Source, Game);
	if (!TestFalse(TEXT("the compiled cook saves"), Cooked.IsEmpty()))
	{
		Source->MarkAsGarbage();
		return false;
	}
	UDNA3Asset* InAGame = nullptr;
	const TSharedPtr<FRL5Residency> Residency = FirstUseInAGame(Cooked, InAGame, FRL5MeshLOD{1});
	const FRL5RigResult Taken = Residency.IsValid() ? Residency->TakeRig() : FRL5RigResult();
	const rl5::Stats Units = Taken.Rig.IsValid() ? Taken.Rig->GetRigLogic().GetStats() : rl5::Stats();
	TestTrue(TEXT("the rig stands from LOD 1, every unit it holds restored, nothing refused"), Taken.Rig.IsValid() && Taken.Rig->GetFirstLOD().Value == 1u
		&& Taken.Result.status == rl5::Status::Ok && Units.numUnits > 0u && Units.numRestoredUnits == Units.numUnits && InAGame->GetImage().IsValid()
		&& !InAGame->GetImage()->HoldsEveryRigUnit());
	for (UDNA3Asset* Each : {Source, InAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledOnlyAssetOfOtherDeclarationsIsRefused,
	"RigLogic5.RL5.CompiledUnits.ACompiledOnlyAssetCookedUnderOtherDeclarationsIsRefusedOnce",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledOnlyAssetOfOtherDeclarationsIsRefused::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("the shared rigs subsystem"), Rigs) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	TArray<uint8> Cooked = CompiledPackageOf(*Source, Game);
	const int32 Offset = SchemaFingerprintOffset(Cooked);
	if (!TestTrue(TEXT("the compiled cook saves, naming this build's fingerprint once"), Offset != INDEX_NONE))
	{
		Source->MarkAsGarbage();
		return false;
	}
	// Its compiled units are not restored under other declarations, and it holds no source to compile from.
	const uint64 Other = FDNA3Module::Get().SchemaFingerprint() ^ 1ull;
	FMemory::Memcpy(Cooked.GetData() + Offset, &Other, sizeof(Other));
	const FStreamInEditor AsAGame;
	UDNA3Asset* InAGame = LoadFrom(Cooked, true);
	if (!TestNotNull(TEXT("the package loads"), InAGame))
	{
		Source->MarkAsGarbage();
		return false;
	}
	if (TestTrue(TEXT("the package loads as an image of compiled units only, under the other declarations"), InAGame->GetSchemaFingerprint() == TOptional<uint64>(Other)
		&& InAGame->GetImage().IsValid() && !InAGame->GetImage()->HoldsEveryRigUnit()))
	{
		TestRefusedOnceAtEveryBind(*this, *Rigs, *InAGame, rl5::CompilationStatus::Build);
	}
	for (UDNA3Asset* Each : {Source, InAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5RuntimeAssetStillFallsBackToSource,
	"RigLogic5.RL5.CompiledUnits.ARuntimeAssetStillFallsBackToSourceWhereACompiledUnitIsRefused",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5RuntimeAssetStillFallsBackToSource::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	// Chunk 0's Twists unit alone overwritten, as in the compiled-only twin: its source, the twist id table, is one the
	// first use under Compiled fetches beside the compiled unit, so the rig stands whole and that unit compiles from it.
	TArray<uint8> Cooked;
	const TSharedPtr<const FDNA3ImageBulkData> Layout = CookedAt(*Source, Game, EDNA3CookedContent::Runtime, Cooked);
	if (!TestTrue(TEXT("the Runtime cook saves, and chunk 0's Twists unit is overwritten in the package"), Layout.IsValid()
		&& DamageTheUnits(Cooked, *Layout, TOptional<uint32>(0u), TOptional<n2io::UnitType>(n2io::sid4("rltw"))) > 0))
	{
		Source->MarkAsGarbage();
		return false;
	}
	// The first rig under Compiled reports, once, the units it compiles from source.
	AddExpectedMessagePlain(TEXT(" units compile from source: "), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
	UDNA3Asset* InAGame = nullptr;
	const TSharedPtr<FRL5Residency> Residency = FirstUseInAGame(Cooked, InAGame);
	const TSharedPtr<FRL5SharedRig> Made = Residency.IsValid() ? Residency->TakeRig().Rig : nullptr;
	TestTrue(TEXT("a rig over an image holding every rig unit stands, compiled from source"), Made.IsValid() && InAGame->GetImage()->HoldsEveryRigUnit()
		&& Made->GetRigLogic().GetStats().numRestoredUnits < Made->GetRigLogic().GetStats().numUnits);
	for (UDNA3Asset* Each : {Source, InAGame})
	{
		if (Each != nullptr)
		{
			Each->MarkAsGarbage();
		}
	}
	return true;
}

// A cook of compiled units only for a game's target passes its Restore check and holds the bytes of every mesh channels
// unit, out of line, each the bytes the cooked image holds there.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CompiledLevelKeepsTheMeshChannelsUnits,
	"RigLogic5.DNA3.Cook.TheCompiledLevelPassesItsRestoreCheckAndHoldsEveryMeshChannelsUnitsBytes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CompiledLevelKeepsTheMeshChannelsUnits::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("the running platform's target"), Running) || !TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	int32 NumCookBuilds = 0;
	const FCompiledCookExtension Extension(NumCookBuilds);
	TArray<uint8> TwinCooked;
	TArray<uint8> CompiledCooked;
	const TSharedPtr<const FDNA3ImageBulkData> Twin = CookedAt(*Source, Running, EDNA3CookedContent::Everything, TwinCooked);
	const TSharedPtr<const FDNA3ImageBulkData> Compiled = CookedAt(*Source, Game, EDNA3CookedContent::Compiled, CompiledCooked);
	const TOptional<TArray<uint8>> Whole = Twin.IsValid() ? FDNA3AssetTestSeam::ReadWhole(Twin.ToSharedRef()) : TOptional<TArray<uint8>>();
	if (!TestTrue(TEXT("the Compiled cook saves its layout, its Restore check passed, and the twin's is whole"), Compiled.IsValid() && Whole.IsSet()))
	{
		Source->MarkAsGarbage();
		return false;
	}
	int32 NumPairs = 0;
	bool bEveryPairHeld = true;
	for (const FUnitExtent& Extent : ExtentsOf(*Whole))
	{
		if (Extent.Entry.type == dna3::units::meshBlendShapeChannelMapping)
		{
			const TOptional<TArray<uint8>> Held = HeldBytesOf(*Compiled, Extent.Offset, Extent.Entry.size);
			const TOptional<FDNA3FoundRange> Found = Compiled->FindRange(Extent.Offset);
			bEveryPairHeld &= Held.IsSet() && Found.IsSet() && Found->Range->Payload != FDNA3StoredRange::NoBytes && Found->Range->Payload != INDEX_NONE
				&& HoldSameBytes(*Held, TConstArrayView<uint8>(*Whole).Mid(static_cast<int32>(Extent.Offset), static_cast<int32>(Extent.Entry.size)));
			++NumPairs;
		}
	}
	TestTrue(TEXT("every mesh channels unit of the image is held out of line, at the cooked image's bytes"), NumPairs > 0 && bEveryPairHeld);
	Source->MarkAsGarbage();
	return true;
}

namespace UE::RL5Module::LODLimitTests
{
	// A mesh of the authored rig's skeleton and morph targets whose DNA3 user data names Source and, where bRecorded,
	// carries the names record its cook writes against Source; Cooked, Source's package, read as a game reads it, the user
	// data then naming the game's asset, and its first use at MeshLOD claiming the mesh, run to its end.
	struct FClaimedInAGame
	{
		FClaimedInAGame() = default;
		FClaimedInAGame(const FClaimedInAGame&) = delete;
		FClaimedInAGame& operator=(const FClaimedInAGame&) = delete;

		~FClaimedInAGame()
		{
			if (InAGame != nullptr)
			{
				InAGame->MarkAsGarbage();
			}
		}

		// Whether the game's rig stands.
		bool Make(FAutomationTestBase& Test, UDNA3Asset& Source, TArray<uint8>& Cooked, bool bRecorded, FRL5MeshLOD MeshLOD = FRL5MeshLOD{0})
		{
			const TCHAR* const Unprefixed[] = {TEXT("")};
			Mesh.BuildSkeletalMesh(Unprefixed);
			Mesh.AttachAsset(Test, nullptr);
			Mesh.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = &Source;
			if (bRecorded && !Test.TestTrue(TEXT("the mesh carries its cooked record"), GiveTheMeshItsCookedRecord(*Mesh.Mesh, [](TArrayView<uint8>) {})))
			{
				return false;
			}
			Residency = ResidencyInAGame(Cooked, InAGame);
			if (!Test.TestTrue(TEXT("a game reads the cooked package and makes its residency"), Residency.IsValid()))
			{
				return false;
			}
			Mesh.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = InAGame;
			AdvanceAt(*Residency, MeshLOD, FPlatformTime::Seconds(), nullptr, Mesh.Mesh.Get());
			Shared = Residency->TakeRig().Rig;
			return Test.TestTrue(TEXT("the game's rig stands"), Shared.IsValid());
		}

		FRL5PublishedMapping Holder() const
		{
			return Shared->GetMapping(*Mesh.Mesh, ERL5NameCheck::Skip);
		}

		const FRL5Residency::FStepRecord& Steps() const
		{
			return FRL5SharedRigsTestSeam::GetStepRecord(*Residency);
		}

		FAnimNodeFixture Mesh;
		UDNA3Asset* InAGame = nullptr;
		TSharedPtr<FRL5Residency> Residency;
		TSharedPtr<FRL5SharedRig> Shared;
	};

	// The cooked content levels a game's rig is made from.
	const FNamedLevel GameLevels[] = {{EDNA3CookedContent::Runtime, TEXT("RigLogic only")}, {EDNA3CookedContent::Compiled, TEXT("Compiled units only")}};
}

// A mesh carrying its cooked names record, claimed at the first use of a game's rig of three LODs under MinLOD 1 and
// MaxLOD 1, is mapped by its record with no names read: the record is parsed under the image's LOD count, which the
// limit does not change, and its mapping from the limit's LOD is, table for table, Create's on the same rig from Resolve
// over the whole image's names.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5LODLimitAMeshOnARigUnderALimitIsMappedByItsRecord,
	"RigLogic5.RL5.LODLimit.AMeshCarryingItsRecordOnARigUnderALimitIsMappedByTheRecordWithNoNamesReadAsResolveMapsTheImagesNames",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5LODLimitAMeshOnARigUnderALimitIsMappedByItsRecord::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigEvaluatedAtLOD1(*this);
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	UDNA3Asset* Limited = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 1, 1) : nullptr;
	if (!TestNotNull(TEXT("the running platform's target"), Running) || !TestNotNull(TEXT("the limited asset taking the image"), Limited))
	{
		return false;
	}
	TArray<uint8> Cooked;
	FClaimedInAGame Claimed;
	if (TestTrue(TEXT("the limited asset's cook saves"), CookSave(*Limited, Cooked, Running)) && Claimed.Make(*this, *Limited, Cooked, true))
	{
		const FDNA3LODLimit& Held = Claimed.Shared->GetLODLimit();
		const FRL5Residency::FStepRecord& Steps = Claimed.Steps();
		TestTrue(TEXT("the rig stands from LOD 1 under LODs 1 to 1, holding no names, none read, in no time"), Held.Min == 1u && Held.Max == 1u && Claimed.Shared->GetFirstLOD().Value == 1u
			&& FRL5SharedRigsTestSeam::GetNames(*Claimed.Shared) == nullptr && Steps.NumNamesReads == 0u && Steps.NamesSeconds == 0.0);
		const FRL5PublishedMapping Holder = Claimed.Holder();
		TestTrue(TEXT("the holder is mapped by its accepted record as Create maps it from Resolve over the whole image's names"),
			Holder.Record.IsSet() && Holder.Record->HasValue() && !Holder.bNoNames && IsMappedAsResolveMapsTheWholeImage(*Claimed.Shared, *Rig.Image, n2io::PersistentId(), *Claimed.Mesh.Mesh));
	}
	Limited->MarkAsGarbage();
	return true;
}

// At each level a game's rig is made from, cooked for a game's target, a mesh carrying its cooked names record and
// claimed at the first use is mapped by its record and the first use reads no names: it fetches the units of its twin -
// the same package and mesh with no record, which reads the names once and maps by them - less the image's mesh channels
// units; the holder is mapped as Create maps it from Resolve over the whole image's names, the twin's by the rig's names.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CookedContentAMeshsRecordReadsNoNamesAtEveryLevel,
	"RigLogic5.DNA3.Cook.AtEveryLevelAGamesFirstUseOfAMeshCarryingItsRecordReadsNoNamesAndFetchesItsTwinsUnitsLessTheMeshChannelsUnits",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CookedContentAMeshsRecordReadsNoNamesAtEveryLevel::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	for (const FNamedLevel& Each : GameLevels)
	{
		TArray<uint8> Cooked;
		TSharedPtr<const FDNA3ImageBulkData> Layout;
		{
			int32 NumCookBuilds = 0;
			const FCompiledCookExtension Extension(NumCookBuilds);
			Layout = CookedAt(*Source, Game, Each.Level, Cooked);
		}
		int32 NumPairs = 0;
		for (const FUnitExtent& Extent : Layout.IsValid() ? ExtentsOf(Layout->GetFirstInlineRange()) : TArray<FUnitExtent>())
		{
			NumPairs += Extent.Entry.type == dna3::units::meshBlendShapeChannelMapping ? 1 : 0;
		}
		FClaimedInAGame Twin;
		FClaimedInAGame Recorded;
		if (!TestTrue(*FString::Printf(TEXT("%s: the cook saves, its image holding mesh channels units"), Each.Name), Layout.IsValid() && NumPairs > 0)
			|| !Twin.Make(*this, *Source, Cooked, false) || !Recorded.Make(*this, *Source, Cooked, true))
		{
			Source->MarkAsGarbage();
			return false;
		}
		const FRL5Residency::FStepRecord& TwinSteps = Twin.Steps();
		const FRL5Residency::FStepRecord& Steps = Recorded.Steps();
		TestTrue(*FString::Printf(TEXT("%s: the twin reads the names once, the record's first use none, in no time, its rig holding none"), Each.Name),
			TwinSteps.NumNamesReads == 1u && Steps.NumFirstUses == 1u && Steps.NumNamesReads == 0u && Steps.NamesSeconds == 0.0 && FRL5SharedRigsTestSeam::GetNames(*Recorded.Shared) == nullptr);
		TestTrue(*FString::Printf(TEXT("%s: the first use fetches the twin's units less the %d mesh channels units"), Each.Name, NumPairs),
			Steps.NumUnitsFetched + static_cast<uint32>(NumPairs) == TwinSteps.NumUnitsFetched);
		const FRL5PublishedMapping Holder = Recorded.Holder();
		const FRL5PublishedMapping TwinHolder = Twin.Holder();
		TestTrue(*FString::Printf(TEXT("%s: the holder is mapped by its accepted record as Create maps it from Resolve over the whole image's names, the twin's by the rig's names"), Each.Name),
			Holder.Record.IsSet() && Holder.Record->HasValue() && IsMappedAsResolveMapsTheWholeImage(*Recorded.Shared, *Rig.Image, n2io::PersistentId(), *Recorded.Mesh.Mesh)
			&& TwinHolder.Record.IsSet() && TwinHolder.Record->HasError() && TwinHolder.Record->GetError() == ERL5RecordRefusal::NoRecord && IsTheTwinOfCreate(*Twin.Shared, TwinHolder));
	}
	Source->MarkAsGarbage();
	return true;
}

// At each level a game's rig is made from, cooked for a game's target, over a rig made from an accepted record alone, a
// second mesh whose record is refused - another form - is mapped by the image's names, which every level keeps: one Log
// line names the mesh and the refusal, the rig reads its names once, and the mesh is mapped, table for table, as Create
// maps it from Resolve over the whole image's names, the holder keeping the refusal.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CookedContentARefusedRecordFallsBackToTheNamesAtEveryLevel,
	"RigLogic5.DNA3.Cook.AtEveryLevelAMeshWhoseRecordIsRefusedIsMappedByTheImagesNamesBehindOneLineNamingTheRefusal",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CookedContentARefusedRecordFallsBackToTheNamesAtEveryLevel::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FAuthoredRig Rig = AuthorRigBeyondWhatItReads(*this, 2u);
	const ITargetPlatform* Game = GameTarget();
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const TOptional<FRL5FrameEnd> FrameEnd = Rigs != nullptr ? FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs) : TOptional<FRL5FrameEnd>();
	UDNA3Asset* Source = Rig.Image.IsValid() ? ImportEager(Rig.Image.ToSharedRef(), 0, 255) : nullptr;
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestTrue(TEXT("outside every world's tick a frame end is made"), FrameEnd.IsSet()) || !TestNotNull(TEXT("an asset takes the image"), Source))
	{
		return false;
	}
	for (const FNamedLevel& Each : GameLevels)
	{
		TArray<uint8> Cooked;
		{
			int32 NumCookBuilds = 0;
			const FCompiledCookExtension Extension(NumCookBuilds);
			CookedAt(*Source, Game, Each.Level, Cooked);
		}
		FClaimedInAGame Recorded;
		if (!TestFalse(*FString::Printf(TEXT("%s: the cook saves"), Each.Name), Cooked.IsEmpty()) || !Recorded.Make(*this, *Source, Cooked, true))
		{
			Source->MarkAsGarbage();
			return false;
		}
		FAnimNodeFixture Second;
		const TCHAR* const Unprefixed[] = {TEXT("")};
		Second.BuildSkeletalMesh(Unprefixed);
		Second.AttachAsset(*this, nullptr);
		Second.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Source;
		const bool bRefused = GiveTheMeshItsCookedRecord(*Second.Mesh, [](TArrayView<uint8> Record) { Record[0] = static_cast<uint8>(FRL5MeshNames::CookedForm + 1); });
		Second.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Recorded.InAGame;
		if (!TestTrue(*FString::Printf(TEXT("%s: the second mesh carries a record of another form, and the rig holds no names"), Each.Name), bRefused && FRL5SharedRigsTestSeam::GetNames(*Recorded.Shared) == nullptr))
		{
			Source->MarkAsGarbage();
			return false;
		}
		const uint32 NamesReadsAhead = Recorded.Steps().NumNamesReads;
		FLoggedLines Logged(TEXT(": the rig's names map the mesh"));
		Recorded.Shared->GetMapping(*Second.Mesh, ERL5NameCheck::Skip);
		AdvanceAt(*Recorded.Residency, FRL5MeshLOD{0}, FPlatformTime::Seconds(), FrameEnd.GetPtrOrNull());
		const FString Line = FString::Printf(TEXT("%s on %s: %s: the rig's names map the mesh"), *Second.Mesh->GetPathName(), *Recorded.InAGame->GetPathName(), UE::RL5Module::Private::DescribeRecordRefusal(ERL5RecordRefusal::Form));
		TestTrue(*FString::Printf(TEXT("%s: one line names the mesh and the refusal"), Each.Name), Logged.Lines.Num() == 1 && Logged.Lines[0] == Line);
		const FRL5PublishedMapping Holder = Recorded.Shared->GetMapping(*Second.Mesh, ERL5NameCheck::Skip);
		TestTrue(*FString::Printf(TEXT("%s: the holder keeps the refusal, the rig reads its names once"), Each.Name),
			Holder.Record.IsSet() && Holder.Record->HasError() && Holder.Record->GetError() == ERL5RecordRefusal::Form && !Holder.bNoNames
			&& FRL5SharedRigsTestSeam::GetNames(*Recorded.Shared) != nullptr && Recorded.Steps().NumNamesReads == NamesReadsAhead + 1u);
		TestTrue(*FString::Printf(TEXT("%s: the mesh is mapped as Create maps it from Resolve over the whole image's names"), Each.Name), IsMappedAsResolveMapsTheWholeImage(*Recorded.Shared, *Rig.Image, n2io::PersistentId(), *Second.Mesh));
	}
	Source->MarkAsGarbage();
	return true;
}

// A composed character cooked Compiled only for a game's target, the member's objects stored at its unit 0, a chunk of
// the member's LOD 0, which the composition pairs with no LOD of the character: the cook keeps no bytes of the names units
// there, and the image holds every names unit the rig evaluates. Over a rig made from an accepted record alone, a second
// mesh whose record is refused - another form - is mapped by the rig's names: the holder keeps the refusal, the rig reads
// its names once, and the mesh is mapped, table for table, as Create maps it from Resolve over the rig's names. Not over
// the whole image's: those count the member's objects at the chunk no LOD of the character pairs, whose names units the
// cook holds no bytes of, so a mapping's count of defined names differs by them while every table is the same.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5CookedContentARefusedRecordOverACompiledCompositionFallsBackToTheNames,
	"RigLogic5.DNA3.Cook.CompiledAMeshWhoseRecordIsRefusedIsMappedByTheNamesOfACompositionPairingAMembersChunkWithNoLOD",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5CookedContentARefusedRecordOverACompiledCompositionFallsBackToTheNames::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::LODLimitTests;

	const FOneDumpOnEveryPlatform Settings;
	const FComposedRig Whole = AuthorComposedRig(*this, FComposedRig::Composing | FComposedRig::Member, 0u);
	const ITargetPlatform* Game = GameTarget();
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const TOptional<FRL5FrameEnd> FrameEnd = Rigs != nullptr ? FRL5SharedRigsTestSeam::MakeFrameEnd(*Rigs) : TOptional<FRL5FrameEnd>();
	UDNA3Asset* Source = Whole.Image.IsValid() ? ImportEager(Whole.Image.ToSharedRef(), 0, 255, Whole.Composition) : nullptr;
	if (!TestNotNull(TEXT("a game's target"), Game) || !TestTrue(TEXT("outside every world's tick a frame end is made"), FrameEnd.IsSet()) || !TestNotNull(TEXT("an asset takes the image under its composition"), Source))
	{
		return false;
	}
	TArray<uint8> Cooked;
	TSharedPtr<const FDNA3ImageBulkData> Layout;
	{
		int32 NumCookBuilds = 0;
		const FCompiledCookExtension Extension(NumCookBuilds);
		Layout = CookedAt(*Source, Game, EDNA3CookedContent::Compiled, Cooked);
	}
	FClaimedInAGame Recorded;
	if (!TestFalse(TEXT("the Compiled cook saves"), Cooked.IsEmpty()) || !TestTrue(TEXT("the Compiled cook saves its layout"), Layout.IsValid()) || !Recorded.Make(*this, *Source, Cooked, true))
	{
		Source->MarkAsGarbage();
		return false;
	}
	int32 NumMembersNamesUnits = 0;
	int32 NumHeld = 0;
	// The cooked image's index lies in its first inline range.
	for (const FUnitExtent& Extent : ExtentsOf(Layout->GetFirstInlineRange()))
	{
		if (Extent.Entry.assetId == static_cast<n2io::AssetId>(2u) && Extent.Entry.id == static_cast<n2io::UnitId>(0u)
			&& MakeArrayView(UE::RL5Module::Private::RigNamesUnitTypes).Contains(Extent.Entry.type))
		{
			++NumMembersNamesUnits;
			NumHeld += HeldBytesOf(*Layout, Extent.Offset, Extent.Entry.size).IsSet() ? 1 : 0;
		}
	}
	TestTrue(*FString::Printf(TEXT("the cook holds the bytes of none of the member's names units at its unit 0: %d of %d held"), NumHeld, NumMembersNamesUnits),
		NumMembersNamesUnits > 0 && NumHeld == 0);
	FAnimNodeFixture Second;
	const TCHAR* const Unprefixed[] = {TEXT("")};
	Second.BuildSkeletalMesh(Unprefixed);
	Second.AttachAsset(*this, nullptr);
	Second.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Source;
	const bool bRefused = GiveTheMeshItsCookedRecord(*Second.Mesh, [](TArrayView<uint8> Record) { Record[0] = static_cast<uint8>(FRL5MeshNames::CookedForm + 1); });
	Second.Mesh->GetAssetUserData<UDNA3AssetUserData>()->DNA3Asset = Recorded.InAGame;
	if (!TestTrue(TEXT("the second mesh carries a record of another form, and the rig holds no names"), bRefused && FRL5SharedRigsTestSeam::GetNames(*Recorded.Shared) == nullptr))
	{
		Source->MarkAsGarbage();
		return false;
	}
	const uint32 NamesReadsAhead = Recorded.Steps().NumNamesReads;
	Recorded.Shared->GetMapping(*Second.Mesh, ERL5NameCheck::Skip);
	AdvanceAt(*Recorded.Residency, FRL5MeshLOD{0}, FPlatformTime::Seconds(), FrameEnd.GetPtrOrNull());
	const FRL5PublishedMapping Holder = Recorded.Shared->GetMapping(*Second.Mesh, ERL5NameCheck::Skip);
	TestTrue(TEXT("the holder keeps the refusal and is mapped by names, the rig reading its names once"),
		Holder.Record.IsSet() && Holder.Record->HasError() && Holder.Record->GetError() == ERL5RecordRefusal::Form && !Holder.bNoNames
		&& FRL5SharedRigsTestSeam::GetNames(*Recorded.Shared) != nullptr && Recorded.Steps().NumNamesReads == NamesReadsAhead + 1u);
	TestTrue(TEXT("the mesh is mapped as Create maps it from Resolve over the rig's names"), IsTheTwinOfCreate(*Recorded.Shared, Holder));
	Source->MarkAsGarbage();
	return true;
}

#endif
