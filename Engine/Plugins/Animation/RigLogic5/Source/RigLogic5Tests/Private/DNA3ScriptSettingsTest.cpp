// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "DNA3Asset.h"
#include "DNA3AssetFactory.h"
#include "DNA3AssetUserData.h"
#include "DNA3ConversionTestFixture.h"
#include "DNA3EditorSubsystem.h"
#include "DNA3Image.h"
#include "DNA3ImageExtension.h"
#include "DNA3ImportDialogModel.h"
#include "DNA3ImportOptions.h"
#include "DNA3LegacyConversionSubsystem.h"
#include "DNA3Module.h"
#include "DNA3PerPlatformEnumCustomization.h"
#include "RL5AuthoredRig.h"
#include "RL5ResidencyStats.h"
#include "RL5ScriptResult.h"
#include "RL5Settings.h"
#include "RL5SharedRig.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Async/Async.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProperties.h"
#include "Interfaces/ITargetPlatform.h"
#include "ISinglePropertyView.h"
#include "Misc/AutomationTest.h"
#include "Misc/DataDrivenPlatformInfoRegistry.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "PropertyEditorModule.h"
#include "PropertyHandle.h"
#include "UObject/Class.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"

namespace UE::DNA3Editor::ScriptSettingsTests
{
	using namespace UE::RL5Module::Tests;

	UDNA3EditorSubsystem* Subsystem()
	{
		return GEditor != nullptr ? GEditor->GetEditorSubsystem<UDNA3EditorSubsystem>() : nullptr;
	}

	// An asset in a package of its own, named for this run, transactional, the package clean; holding Rig's image where
	// one is given.
	UDNA3Asset* PackagedAsset(const FAuthoredRig* Rig, const TCHAR* Name)
	{
		const FName PackageName = MakeUniqueObjectName(nullptr, UPackage::StaticClass(), FName(*FString::Printf(TEXT("/Temp/RigLogic5Tests/Script/%s"), Name)));
		UPackage* Package = CreatePackage(*PackageName.ToString());
		UDNA3Asset* Asset = NewObject<UDNA3Asset>(Package, Name, RF_Public | RF_Standalone | RF_Transactional);
		if (Rig != nullptr && (!Rig->Image.IsValid() || !Asset->Import(Rig->Image.ToSharedRef())))
		{
			return nullptr;
		}
		Package->SetDirtyFlag(false);
		return Asset;
	}

	void Discard(UDNA3Asset* Asset)
	{
		if (Asset != nullptr)
		{
			Asset->ClearFlags(RF_Public | RF_Standalone);
			Asset->MarkAsGarbage();
		}
	}

	// The members the details panel's per-platform rows and switches edit.
	TArray<FName> PanelMembers()
	{
		return {GET_MEMBER_NAME_CHECKED(UDNA3Asset, bOverrideResidency), GET_MEMBER_NAME_CHECKED(UDNA3Asset, ResidencyPolicy), GET_MEMBER_NAME_CHECKED(UDNA3Asset, EvictionPolicy),
			GET_MEMBER_NAME_CHECKED(UDNA3Asset, ReadAheadPolicy), GET_MEMBER_NAME_CHECKED(UDNA3Asset, bOverrideLODLimit), GET_MEMBER_NAME_CHECKED(UDNA3Asset, MinLOD), GET_MEMBER_NAME_CHECKED(UDNA3Asset, MaxLOD),
			GET_MEMBER_NAME_CHECKED(UDNA3Asset, CookedContent)};
	}

	// Whether A and B hold the same value of every panel member.
	bool HoldSameValues(const UDNA3Asset& A, const UDNA3Asset& B)
	{
		for (const FName Name : PanelMembers())
		{
			const FProperty* Property = FindFProperty<FProperty>(UDNA3Asset::StaticClass(), Name);
			if (Property == nullptr || !Property->Identical(Property->ContainerPtrToValuePtr<void>(&A), Property->ContainerPtrToValuePtr<void>(&B), PPF_None))
			{
				return false;
			}
		}
		return true;
	}

	// HoldSameValues, and the same dirty flag of their packages.
	bool StandAlike(const UDNA3Asset& A, const UDNA3Asset& B)
	{
		return HoldSameValues(A, B) && A.GetPackage()->IsDirty() == B.GetPackage()->IsDirty();
	}

	// The handle the details panel edits Object's member through, and its view, which it stands on.
	struct FPanelRow
	{
		FPanelRow(UObject& Object, FName Member)
			: View(FModuleManager::LoadModuleChecked<FPropertyEditorModule>("PropertyEditor").CreateSingleProperty(&Object, Member, FSinglePropertyParams()))
			, Handle(View.IsValid() ? View->GetPropertyHandle() : nullptr)
		{
		}

		// A person's choice of Value for Platform in the row: Add Platform Override where none stands, then the dropdown.
		bool Choose(FName Platform, int32 Value) const
		{
			const TSharedRef<IPropertyHandle> Struct = Handle.ToSharedRef();
			if (!UE::DNA3Editor::FindPerPlatformValue(Struct, Platform).IsValid() && !UE::DNA3Editor::AddPlatformOverride(Struct, Platform))
			{
				return false;
			}
			const TSharedPtr<IPropertyHandle> Entry = UE::DNA3Editor::FindPerPlatformValue(Struct, Platform);
			return Entry.IsValid() && Entry->SetValue(Value) == FPropertyAccess::Success;
		}

		TSharedPtr<ISinglePropertyView> View;
		TSharedPtr<IPropertyHandle> Handle;
	};

	bool Tick(UObject& Object, FName Switch, bool bValue)
	{
		const FPanelRow Row(Object, Switch);
		return Row.Handle.IsValid() && Row.Handle->SetValue(bValue) == FPropertyAccess::Success;
	}

	// The running platform's ini name, and a true platform of the registry outside its group.
	FName RunningPlatform()
	{
		return FName(FPlatformProperties::IniPlatformName());
	}

	FName RunningGroup()
	{
		for (const FDataDrivenPlatformInfo* Info : FDataDrivenPlatformInfoRegistry::GetSortedPlatformInfos(EPlatformInfoType::TruePlatformsOnly))
		{
			if (Info->IniPlatformName == RunningPlatform())
			{
				return Info->PlatformGroupName;
			}
		}
		return NAME_None;
	}

	FName PlatformOutsideTheRunningGroup()
	{
		for (const FDataDrivenPlatformInfo* Info : FDataDrivenPlatformInfoRegistry::GetSortedPlatformInfos(EPlatformInfoType::TruePlatformsOnly))
		{
			if (Info->PlatformGroupName != RunningGroup())
			{
				return Info->IniPlatformName;
			}
		}
		return NAME_None;
	}

	// The project's five per-platform members as text, the form the default config file holds them in.
	FString ProjectSettingsText()
	{
		const URL5Settings* Settings = GetDefault<URL5Settings>();
		FString Text;
		for (const FName Name : {GET_MEMBER_NAME_CHECKED(URL5Settings, ResidencyPolicy), GET_MEMBER_NAME_CHECKED(URL5Settings, EvictionPolicy), GET_MEMBER_NAME_CHECKED(URL5Settings, ReadAheadPolicy), GET_MEMBER_NAME_CHECKED(URL5Settings, MinLOD), GET_MEMBER_NAME_CHECKED(URL5Settings, MaxLOD)})
		{
			FindFProperty<FProperty>(URL5Settings::StaticClass(), Name)->ExportText_InContainer(0, Text, Settings, Settings, nullptr, PPF_None);
			Text += TEXT("\n");
		}
		return Text;
	}

	// A struct a call returned: its status, and whether every member beside the status and its message holds its default.
	struct FCallOutcome
	{
		FDNA3ScriptResult Result;
		bool bValueDefault = false;
	};

	FCallOutcome OutcomeOf(const FDNA3ScriptResult& Result)
	{
		FCallOutcome Outcome;
		Outcome.Result = Result;
		FDNA3ScriptResult Value = Result;
		Value.Status = EDNA3ScriptStatus::Ok;
		Value.Message.Reset();
		const FDNA3ScriptResult Defaults = FDNA3ScriptResult();
		Outcome.bValueDefault = FDNA3ScriptResult::StaticStruct()->CompareScriptStruct(&Value, &Defaults, PPF_None);
		return Outcome;
	}

	template <typename FValue>
	FCallOutcome OutcomeOf(FValue Value)
	{
		FCallOutcome Outcome = OutcomeOf(Value.Result);
		Value.Result = FDNA3ScriptResult();
		const FValue Defaults = FValue();
		Outcome.bValueDefault = Outcome.bValueDefault && FValue::StaticStruct()->CompareScriptStruct(&Value, &Defaults, PPF_None);
		return Outcome;
	}

	// Call's outcome, the call made on a thread of its own.
	FCallOutcome OutcomeOffTheGameThread(const TFunction<FCallOutcome()>& Call)
	{
		return Async(EAsyncExecution::Thread, [&Call]() { return Call(); }).Get();
	}

	// The authored rig's image written as a .dna3 file under the automation's transient folder.
	FString WriteRigFile(const FAuthoredRig& Rig, const TCHAR* Name)
	{
		const FString Filename = FPaths::ConvertRelativePathToFull(FPaths::AutomationTransientDir() / FString::Printf(TEXT("%s.dna3"), Name));
		const TConstArrayView<uint8> Bytes = Rig.Image.IsValid() ? Rig.Image->GetBytes() : TConstArrayView<uint8>();
		return FFileHelper::SaveArrayToFile(Bytes, *Filename) ? Filename : FString();
	}
}

// set_residency for a platform is the details panel's edit of the same rows: Override Residency ticked, the platform's
// override added to both policies and each chosen; the two assets then hold the same values and dirty flags, and one undo
// hands the scripted asset back as it stood.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptSetResidencyIsThePanelsEdit,
	"RigLogic5.DNA3.Script.SetResidencyLeavesTheAssetAsThePanelsEditOfThePlatformsPairAndUndoesInOneStep",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptSetResidencyIsThePanelsEdit::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptSettingsTests;

	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	UDNA3Asset* Scripted = PackagedAsset(&Rig, TEXT("ResidencyScripted"));
	UDNA3Asset* Edited = PackagedAsset(&Rig, TEXT("ResidencyEdited"));
	UDNA3Asset* Pristine = PackagedAsset(&Rig, TEXT("ResidencyPristine"));
	UDNA3EditorSubsystem* Calls = Subsystem();
	if (TestNotNull(TEXT("the editor subsystem"), Calls) && TestNotNull(TEXT("three assets of the rig"), Scripted) && TestNotNull(TEXT("three assets of the rig"), Edited) && TestNotNull(TEXT("three assets of the rig"), Pristine))
	{
		const FName Platform = RunningPlatform();
		const bool bEdited = Tick(*Edited, GET_MEMBER_NAME_CHECKED(UDNA3Asset, bOverrideResidency), true)
			&& FPanelRow(*Edited, GET_MEMBER_NAME_CHECKED(UDNA3Asset, ResidencyPolicy)).Choose(Platform, static_cast<int32>(EDNA3ResidencyPolicy::OnDemand))
			&& FPanelRow(*Edited, GET_MEMBER_NAME_CHECKED(UDNA3Asset, EvictionPolicy)).Choose(Platform, static_cast<int32>(EDNA3EvictionPolicy::Never))
			&& FPanelRow(*Edited, GET_MEMBER_NAME_CHECKED(UDNA3Asset, ReadAheadPolicy)).Choose(Platform, static_cast<int32>(EDNA3ReadAheadPolicy::WhenMeshStreams));
		// The scripted call last: the undo below undoes its transaction.
		const FDNA3ScriptResult Written = Calls->SetResidency(Scripted, Platform, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::WhenMeshStreams);
		const FDNA3SettingsResult Applied = Calls->GetSettings(Scripted, Platform);
		TestTrue(TEXT("the panel's edit is made"), bEdited);
		TestTrue(TEXT("the call is Ok and names the asset"), Written.Status == EDNA3ScriptStatus::Ok && Written.Assets.Num() == 1 && Written.Assets[0] == Scripted);
		TestTrue(TEXT("the scripted asset stands as the edited one, its package dirty"), StandAlike(*Scripted, *Edited) && Scripted->GetPackage()->IsDirty());
		TestTrue(TEXT("get_settings reads the effective policies the asset resolves"), Applied.Result.Status == EDNA3ScriptStatus::Ok
			&& Applied.Settings.ResidencyPolicy == EDNA3ResidencyPolicy::OnDemand && Applied.Settings.EvictionPolicy == EDNA3EvictionPolicy::Never
			&& Applied.Settings.ReadAheadPolicy == EDNA3ReadAheadPolicy::WhenMeshStreams
			&& Applied.Settings.MinLOD == Scripted->SettingsOf(Platform).MinLOD && Applied.Settings.MaxLOD == Scripted->SettingsOf(Platform).MaxLOD);
		TestTrue(TEXT("one undo hands back the asset as it stood"), GEditor->UndoTransaction() && HoldSameValues(*Scripted, *Pristine));
	}
	Discard(Scripted);
	Discard(Edited);
	Discard(Pristine);
	return true;
}

// set_lod_limit for a platform group is the panel's edit of Override LOD Limit, Minimum LOD and Maximum LOD for it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptSetLODLimitIsThePanelsEdit,
	"RigLogic5.DNA3.Script.SetLODLimitLeavesTheAssetAsThePanelsEditOfTheGroupsPair",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptSetLODLimitIsThePanelsEdit::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptSettingsTests;

	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	UDNA3Asset* Scripted = PackagedAsset(&Rig, TEXT("LODLimitScripted"));
	UDNA3Asset* Edited = PackagedAsset(&Rig, TEXT("LODLimitEdited"));
	UDNA3EditorSubsystem* Calls = Subsystem();
	const FName Group = RunningGroup();
	if (TestNotNull(TEXT("the editor subsystem"), Calls) && TestNotNull(TEXT("two assets of the rig"), Scripted) && TestNotNull(TEXT("two assets of the rig"), Edited)
		&& TestNotEqual(TEXT("the running platform's group"), Group, FName(NAME_None)))
	{
		const FDNA3ScriptResult Written = Calls->SetLODLimit(Scripted, Group, 1, 2);
		const FDNA3SettingsResult Applied = Calls->GetSettings(Scripted, Group);
		const FDNA3SettingsResult InGroup = Calls->GetSettings(Scripted, RunningPlatform());
		const bool bEdited = Tick(*Edited, GET_MEMBER_NAME_CHECKED(UDNA3Asset, bOverrideLODLimit), true)
			&& FPanelRow(*Edited, GET_MEMBER_NAME_CHECKED(UDNA3Asset, MinLOD)).Choose(Group, 1)
			&& FPanelRow(*Edited, GET_MEMBER_NAME_CHECKED(UDNA3Asset, MaxLOD)).Choose(Group, 2);
		TestTrue(TEXT("the panel's edit is made"), bEdited);
		TestTrue(TEXT("the scripted asset stands as the edited one, its package dirty"), StandAlike(*Scripted, *Edited) && Scripted->GetPackage()->IsDirty());
		TestTrue(TEXT("the call is Ok and names the asset"), Written.Status == EDNA3ScriptStatus::Ok && Written.Assets.Num() == 1 && Written.Assets[0] == Scripted);
		TestTrue(TEXT("the group's pair is read and resolves for its platform"), Applied.Result.Status == EDNA3ScriptStatus::Ok && Applied.Settings.MinLOD == 1 && Applied.Settings.MaxLOD == 2
			&& InGroup.Result.Status == EDNA3ScriptStatus::Ok && InGroup.Settings.MinLOD == 1 && InGroup.Settings.MaxLOD == 2);
	}
	Discard(Scripted);
	Discard(Edited);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptSetCookedContentIsThePanelsEdit,
	"RigLogic5.DNA3.Script.SetCookedContentLeavesTheAssetAsThePanelsEditOfThePlatformsValue",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptSetCookedContentIsThePanelsEdit::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptSettingsTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	UDNA3Asset* Scripted = PackagedAsset(&Rig, TEXT("CookedContentScripted"));
	UDNA3Asset* Edited = PackagedAsset(&Rig, TEXT("CookedContentEdited"));
	UDNA3EditorSubsystem* Calls = Subsystem();
	if (TestNotNull(TEXT("the editor subsystem"), Calls) && TestNotNull(TEXT("two assets of the rig"), Scripted) && TestNotNull(TEXT("two assets of the rig"), Edited))
	{
		Calls->SetCookedContent(Scripted, RunningPlatform(), EDNA3CookedContent::Everything);
		TestTrue(TEXT("the panel's edit is made"), FPanelRow(*Edited, GET_MEMBER_NAME_CHECKED(UDNA3Asset, CookedContent)).Choose(RunningPlatform(), static_cast<int32>(EDNA3CookedContent::Everything)));
		TestTrue(TEXT("the scripted asset stands as the edited one, its package dirty"), StandAlike(*Scripted, *Edited) && Scripted->GetPackage()->IsDirty());
	}
	Discard(Scripted);
	Discard(Edited);
	return true;
}

// clear_residency and clear_lod_limit: for a platform the panel's Remove Platform Override of the pair, for None the
// switch unticked; each leaves the asset as the panel's edit does.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptClearIsThePanelsRemovalAndUntick,
	"RigLogic5.DNA3.Script.ClearRemovesAPlatformsPairOrUnticksTheSwitchAsThePanelDoes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptClearIsThePanelsRemovalAndUntick::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptSettingsTests;

	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	UDNA3Asset* Scripted = PackagedAsset(&Rig, TEXT("ClearScripted"));
	UDNA3Asset* Edited = PackagedAsset(&Rig, TEXT("ClearEdited"));
	UDNA3EditorSubsystem* Calls = Subsystem();
	const FName Platform = RunningPlatform();
	if (TestNotNull(TEXT("the editor subsystem"), Calls) && TestNotNull(TEXT("two assets of the rig"), Scripted) && TestNotNull(TEXT("two assets of the rig"), Edited))
	{
		for (UDNA3Asset* Asset : {Scripted, Edited})
		{
			Calls->SetResidency(Asset, Platform, EDNA3ResidencyPolicy::Eager, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never);
			Calls->SetLODLimit(Asset, Platform, 0, 1);
		}
		Calls->ClearResidency(Scripted, Platform);
		Calls->ClearLODLimit(Scripted, Platform);
		const auto Remove = [Edited, Platform](FName Member)
		{
			const FPanelRow Row(*Edited, Member);
			return Row.Handle.IsValid() && UE::DNA3Editor::RemovePlatformOverride(Row.Handle.ToSharedRef(), Platform);
		};
		TestTrue(TEXT("the panel removes the platform's overrides"), Remove(GET_MEMBER_NAME_CHECKED(UDNA3Asset, ResidencyPolicy)) && Remove(GET_MEMBER_NAME_CHECKED(UDNA3Asset, EvictionPolicy))
			&& Remove(GET_MEMBER_NAME_CHECKED(UDNA3Asset, ReadAheadPolicy))
			&& Remove(GET_MEMBER_NAME_CHECKED(UDNA3Asset, MinLOD)) && Remove(GET_MEMBER_NAME_CHECKED(UDNA3Asset, MaxLOD)));
		TestTrue(TEXT("a platform's clear stands as the panel's removal, the switches left on"), StandAlike(*Scripted, *Edited) && Scripted->bOverrideResidency && Scripted->bOverrideLODLimit);
		Calls->ClearResidency(Scripted, NAME_None);
		Calls->ClearLODLimit(Scripted, NAME_None);
		TestTrue(TEXT("the panel unticks both switches"), Tick(*Edited, GET_MEMBER_NAME_CHECKED(UDNA3Asset, bOverrideResidency), false) && Tick(*Edited, GET_MEMBER_NAME_CHECKED(UDNA3Asset, bOverrideLODLimit), false));
		TestTrue(TEXT("None's clear stands as the untick"), StandAlike(*Scripted, *Edited) && !Scripted->bOverrideResidency && !Scripted->bOverrideLODLimit);
	}
	Discard(Scripted);
	Discard(Edited);
	return true;
}

// Each refusal of an asset's setter, reached once: the asset stands as its untouched twin and its package stays clean;
// the same calls with the refused argument mended write.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptAnAssetSettersRefusalWritesNothing,
	"RigLogic5.DNA3.Script.EveryRefusalOfAnAssetsSetterLeavesTheAssetAndItsPackageUntouched",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptAnAssetSettersRefusalWritesNothing::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptSettingsTests;

	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	UDNA3Asset* Refused = PackagedAsset(&Rig, TEXT("RefusedScripted"));
	UDNA3Asset* Twin = PackagedAsset(&Rig, TEXT("RefusedTwin"));
	UDNA3Asset* Imageless = PackagedAsset(nullptr, TEXT("RefusedImageless"));
	UDNA3Asset* ImagelessTwin = PackagedAsset(nullptr, TEXT("RefusedImagelessTwin"));
	UDNA3EditorSubsystem* Calls = Subsystem();
	if (!TestNotNull(TEXT("the editor subsystem"), Calls) || !TestNotNull(TEXT("the assets"), Refused) || !TestNotNull(TEXT("the assets"), Twin) || !TestNotNull(TEXT("the assets"), Imageless) || !TestNotNull(TEXT("the assets"), ImagelessTwin))
	{
		return false;
	}
	const FName Platform = RunningPlatform();
	const FName Unknown(TEXT("RL5NoSuchPlatform"));
	TestEqual(TEXT("Eager beside WhenUnused is EagerEvictsNever"), Calls->SetResidency(Refused, Platform, EDNA3ResidencyPolicy::Eager, EDNA3EvictionPolicy::WhenUnused, EDNA3ReadAheadPolicy::Never).Status, EDNA3ScriptStatus::EagerEvictsNever);
	TestTrue(TEXT("EagerEvictsNever: Eager beside WhenUnused"), StandAlike(*Refused, *Twin));
	TestEqual(TEXT("set_residency of an unknown name is UnknownPlatform"), Calls->SetResidency(Refused, Unknown, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never).Status, EDNA3ScriptStatus::UnknownPlatform);
	TestEqual(TEXT("set_cooked_content of an unknown name is UnknownPlatform"), Calls->SetCookedContent(Refused, Unknown, EDNA3CookedContent::Everything).Status, EDNA3ScriptStatus::UnknownPlatform);
	TestEqual(TEXT("clear_residency of an unknown name is UnknownPlatform"), Calls->ClearResidency(Refused, Unknown).Status, EDNA3ScriptStatus::UnknownPlatform);
	TestTrue(TEXT("UnknownPlatform: a name the registry does not hold"), StandAlike(*Refused, *Twin));
	TestEqual(TEXT("a reversed pair is LODLimitReversed"), Calls->SetLODLimit(Refused, Platform, 2, 1).Status, EDNA3ScriptStatus::LODLimitReversed);
	TestTrue(TEXT("LODLimitReversed: Minimum LOD coarser than Maximum LOD"), StandAlike(*Refused, *Twin));
	TestEqual(TEXT("a LOD past the rig's three is InvalidArgument"), Calls->SetLODLimit(Refused, Platform, 0, 3).Status, EDNA3ScriptStatus::InvalidArgument);
	TestEqual(TEXT("a LOD below 0 is InvalidArgument"), Calls->SetLODLimit(Refused, Platform, -1, 255).Status, EDNA3ScriptStatus::InvalidArgument);
	TestTrue(TEXT("InvalidArgument: a LOD past the rig's three, and one below 0"), StandAlike(*Refused, *Twin));
	TestEqual(TEXT("a residency policy no enumerator holds is InvalidArgument"), Calls->SetResidency(Refused, Platform, static_cast<EDNA3ResidencyPolicy>(7), EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never).Status, EDNA3ScriptStatus::InvalidArgument);
	TestEqual(TEXT("a read-ahead policy no enumerator holds is InvalidArgument"), Calls->SetResidency(Refused, Platform, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, static_cast<EDNA3ReadAheadPolicy>(7)).Status, EDNA3ScriptStatus::InvalidArgument);
	TestEqual(TEXT("a cooked content no enumerator holds is InvalidArgument"), Calls->SetCookedContent(Refused, Platform, static_cast<EDNA3CookedContent>(7)).Status, EDNA3ScriptStatus::InvalidArgument);
	TestTrue(TEXT("InvalidArgument: a value no enumerator holds"), StandAlike(*Refused, *Twin));
	TestEqual(TEXT("an asset holding no image is NoImage"), Calls->SetLODLimit(Imageless, Platform, 0, 255).Status, EDNA3ScriptStatus::NoImage);
	TestTrue(TEXT("NoImage: the rig's LODs are not known"), StandAlike(*Imageless, *ImagelessTwin));
	TestEqual(TEXT("InvalidArgument: no asset"), Calls->SetResidency(nullptr, Platform, EDNA3ResidencyPolicy::Eager, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never).Status, EDNA3ScriptStatus::InvalidArgument);
	// The refusals are the arguments' alone: the same calls with the refused argument mended write.
	Calls->SetResidency(Refused, Platform, EDNA3ResidencyPolicy::Eager, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never);
	TestTrue(TEXT("Eager beside Never on a known platform is written"), !StandAlike(*Refused, *Twin) && Refused->SettingsOf(Platform).ResidencyPolicy == EDNA3ResidencyPolicy::Eager);
	Calls->SetLODLimit(Refused, Platform, 1, 255);
	TestTrue(TEXT("a pair of the rig's LODs in order is written"), Refused->SettingsOf(Platform).MinLOD == 1 && Refused->SettingsOf(Platform).MaxLOD == 255);
	Discard(Refused);
	Discard(Twin);
	Discard(Imageless);
	Discard(ImagelessTwin);
	return true;
}

// The project's setters refuse ahead of any write: the settings object and its resolution unchanged.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptAProjectSettersRefusalWritesNothing,
	"RigLogic5.DNA3.Script.EveryRefusalOfAProjectSetterLeavesTheProjectsSettingsUntouched",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptAProjectSettersRefusalWritesNothing::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptSettingsTests;

	UDNA3EditorSubsystem* Calls = Subsystem();
	if (!TestNotNull(TEXT("the editor subsystem"), Calls))
	{
		return false;
	}
	const FString Before = ProjectSettingsText();
	const auto Unchanged = [&Before]()
	{
		return ProjectSettingsText() == Before;
	};
	const FName Platform = RunningPlatform();
	TestEqual(TEXT("Eager beside WhenUnused is EagerEvictsNever"), Calls->SetProjectResidency(Platform, EDNA3ResidencyPolicy::Eager, EDNA3EvictionPolicy::WhenUnused, EDNA3ReadAheadPolicy::Never).Status, EDNA3ScriptStatus::EagerEvictsNever);
	TestTrue(TEXT("EagerEvictsNever"), Unchanged());
	TestEqual(TEXT("an unknown name is UnknownPlatform"), Calls->SetProjectResidency(FName(TEXT("RL5NoSuchPlatform")), EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never).Status, EDNA3ScriptStatus::UnknownPlatform);
	TestTrue(TEXT("UnknownPlatform"), Unchanged());
	TestEqual(TEXT("a reversed pair is LODLimitReversed"), Calls->SetProjectLODLimit(Platform, 3, 2).Status, EDNA3ScriptStatus::LODLimitReversed);
	TestTrue(TEXT("LODLimitReversed"), Unchanged());
	TestEqual(TEXT("256 is InvalidArgument"), Calls->SetProjectLODLimit(Platform, 0, 256).Status, EDNA3ScriptStatus::InvalidArgument);
	TestTrue(TEXT("InvalidArgument: past every rig's last LOD"), Unchanged());
	return true;
}

// get_settings through a platform's fallback: a platform holding no entry reads the asset's default, its group's entry
// reaches a platform of the group, and the project's settings stand where the switch is off; each equal to the asset's
// and the image extension's own resolution.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptGetSettingsFallsBackAsTheResolverDoes,
	"RigLogic5.DNA3.Script.GetSettingsReadsAPlatformWithNoEntryAsTheDefaultAndAGroupsEntryForItsPlatforms",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptGetSettingsFallsBackAsTheResolverDoes::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptSettingsTests;

	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	UDNA3Asset* Asset = PackagedAsset(&Rig, TEXT("Fallback"));
	UDNA3EditorSubsystem* Calls = Subsystem();
	const FName Outside = PlatformOutsideTheRunningGroup();
	const IDNA3ImageExtension* ImageExtension = FDNA3Module::Get().GetImageExtension();
	if (!TestNotNull(TEXT("the editor subsystem"), Calls) || !TestNotNull(TEXT("an asset of the rig"), Asset) || !TestNotEqual(TEXT("a platform outside the running group"), Outside, FName(NAME_None))
		|| !TestNotEqual(TEXT("the running platform's group"), RunningGroup(), FName(NAME_None)))
	{
		Discard(Asset);
		return false;
	}
	const FDNA3SettingsResult ProjectRead = Calls->GetProjectSettings(Outside);
	const FDNA3SettingsResult ResolvedRead = Calls->GetSettings(Asset, Outside);
	TestTrue(TEXT("both reads are Ok"), ProjectRead.Result.Status == EDNA3ScriptStatus::Ok && ResolvedRead.Result.Status == EDNA3ScriptStatus::Ok);
	const FDNA3AssetSettings& Project = ProjectRead.Settings;
	const FDNA3AssetSettings& Resolved = ResolvedRead.Settings;
	TestTrue(TEXT("switches off: the project's settings, as the image extension resolves them"), Resolved.MinLOD == Project.MinLOD && Resolved.MaxLOD == Project.MaxLOD
		&& Resolved.ResidencyPolicy == Project.ResidencyPolicy && Resolved.EvictionPolicy == Project.EvictionPolicy
		&& (ImageExtension == nullptr || ImageExtension->GetProjectSettings(Outside).MaxLOD == Project.MaxLOD));
	Calls->SetLODLimit(Asset, NAME_None, 0, 2);
	Calls->SetLODLimit(Asset, RunningGroup(), 1, 1);
	const FDNA3AssetSettings Default = Calls->GetSettings(Asset, Outside).Settings;
	const FDNA3AssetSettings InGroup = Calls->GetSettings(Asset, RunningPlatform()).Settings;
	TestTrue(TEXT("a platform with no entry reads the asset's default"), Default.MinLOD == 0 && Default.MaxLOD == 2);
	TestTrue(TEXT("a platform of the group reads the group's entry"), InGroup.MinLOD == 1 && InGroup.MaxLOD == 1);
	TestTrue(TEXT("each equals SettingsOf"), Default.MaxLOD == Asset->SettingsOf(Outside).MaxLOD && InGroup.MinLOD == Asset->SettingsOf(RunningPlatform()).MinLOD);
	Discard(Asset);
	return true;
}

// preflight_cook against the cook's own verdict on the same asset: a reversed pair is CookRefused with the very refusal
// the cook's save then logs, and fails; the twin under a pair in order is Ok and its save stores the image.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptPreflightCookIsTheCooksVerdict,
	"RigLogic5.DNA3.Script.PreflightCookRefusesWhatTheCooksSaveRefusesInItsWordsAndPassesWhatItStores",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptPreflightCookIsTheCooksVerdict::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptSettingsTests;

	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	UDNA3Asset* Crossed = PackagedAsset(&Rig, TEXT("PreflightCrossed"));
	UDNA3Asset* InOrder = PackagedAsset(&Rig, TEXT("PreflightInOrder"));
	UDNA3EditorSubsystem* Calls = Subsystem();
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	if (!TestNotNull(TEXT("the editor subsystem"), Calls) || !TestNotNull(TEXT("the running target"), Running) || !TestNotNull(TEXT("two assets of the rig"), Crossed) || !TestNotNull(TEXT("two assets of the rig"), InOrder))
	{
		Discard(Crossed);
		Discard(InOrder);
		return false;
	}
	// The panel stores what a script is refused: a crossed pair is the cook's to refuse.
	Crossed->bOverrideLODLimit = true;
	Crossed->MinLOD.Default = 2;
	Crossed->MaxLOD.Default = 1;
	const FName Target(*Running->PlatformName());
	const FDNA3ScriptResult Refused = Calls->PreflightCook(Crossed, Target);
	TestTrue(TEXT("the crossed pair is CookRefused"), Refused.Status == EDNA3ScriptStatus::CookRefused && !Refused.Message.IsEmpty());
	AddExpectedErrorPlain(FString::Printf(TEXT("%s: the image is not cooked: %s"), *Crossed->GetPathName(), *Refused.Message), EAutomationExpectedErrorFlags::Contains, 1);
	TArray<uint8> Saved;
	TestFalse(TEXT("the cook's save fails, logging the preflight's refusal"), CookSave(*Crossed, Saved, Running));
	const FDNA3ScriptResult Passed = Calls->PreflightCook(InOrder, Target);
	TArray<uint8> Stored;
	TestTrue(TEXT("the pair in order is Ok and the cook's save stores it"), Passed.Status == EDNA3ScriptStatus::Ok && Passed.Message.IsEmpty() && CookSave(*InOrder, Stored, Running));
	TestEqual(TEXT("a name no target platform holds is UnknownPlatform"), Calls->PreflightCook(InOrder, FName(TEXT("RL5NoSuchTarget"))).Status, EDNA3ScriptStatus::UnknownPlatform);
	Discard(Crossed);
	Discard(InOrder);
	return true;
}

// read_file lists what the import dialog's model lists over the same source, member for member; an absent file is
// FileNotRead and three bytes are ValidationRefused at the load gates.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptReadFileIsTheDialogsLists,
	"RigLogic5.DNA3.Script.ReadFileListsWhatTheImportDialogListsOfTheFileAndRefusesAnAbsentOrTruncatedOne",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptReadFileIsTheDialogsLists::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptSettingsTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	const FString Filename = WriteRigFile(Rig, TEXT("ReadFile"));
	UDNA3EditorSubsystem* Calls = Subsystem();
	if (!TestNotNull(TEXT("the editor subsystem"), Calls) || !TestFalse(TEXT("the rig's file is written"), Filename.IsEmpty()))
	{
		return false;
	}
	const FDNA3SourceMetadata Read = Calls->ReadFile(Filename, nullptr);
	const FDNA3ImportSource Source = UDNA3AssetFactory::ReadSource(Filename);
	const FDNA3ImportDialogModel Model(Source, *GetDefault<UDNA3ImportOptions>());
	TestEqual(TEXT("Ok"), Read.Result.Status, EDNA3ScriptStatus::Ok);
	bool bListed = Read.Assets.Num() == Model.GetAssets().Num() && Read.Compositions.Num() == Model.GetCompositions().Num() && Read.RotationSequence == Model.GetRotationSequence();
	for (int32 AssetIndex = 0; bListed && AssetIndex < Read.Assets.Num(); ++AssetIndex)
	{
		const FDNA3SourceAsset& Asset = Read.Assets[AssetIndex];
		const FDNA3ImportDialogAsset& Listed = Model.GetAssets()[AssetIndex];
		bListed = Asset.AssetId == Listed.AssetId && Asset.DatabaseId == Listed.DatabaseId && Asset.Name == Listed.Name && Asset.Fragments.Num() == Listed.Fragments.Num();
		for (int32 FragmentIndex = 0; bListed && FragmentIndex < Asset.Fragments.Num(); ++FragmentIndex)
		{
			const FDNA3SourceFragment& Fragment = Asset.Fragments[FragmentIndex];
			const FDNA3ImportDialogFragment& ListedFragment = Listed.Fragments[FragmentIndex];
			bListed = Fragment.FragmentId == ListedFragment.FragmentId && Fragment.NumLODs == ListedFragment.NumLODs && Fragment.ObjectTypes.Num() == ListedFragment.ObjectTypes.Num();
			for (int32 TypeIndex = 0; bListed && TypeIndex < Fragment.ObjectTypes.Num(); ++TypeIndex)
			{
				bListed = Fragment.ObjectTypes[TypeIndex].Label == ListedFragment.ObjectTypes[TypeIndex].Label && Fragment.ObjectTypes[TypeIndex].Num == ListedFragment.ObjectTypes[TypeIndex].Num;
			}
		}
	}
	TestTrue(TEXT("every asset, fragment and object type the model lists, member for member"), bListed && !Read.Assets.IsEmpty());
	// A refused read logs as the import dialog's read of the same file logs: the engine's warning of the absent file, then
	// the factory's Error line of each refusal.
	AddExpectedErrorPlain(TEXT("Failed to read file"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT("RL5Absent.dna3: the file could not be read"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT("RL5Truncated.dna3: the image failed the load gates: InvalidHeader"), EAutomationExpectedErrorFlags::Contains, 1);
	TestEqual(TEXT("an absent file is FileNotRead"), Calls->ReadFile(FPaths::AutomationTransientDir() / TEXT("RL5Absent.dna3"), nullptr).Result.Status, EDNA3ScriptStatus::FileNotRead);
	const FString Truncated = FPaths::ConvertRelativePathToFull(FPaths::AutomationTransientDir() / TEXT("RL5Truncated.dna3"));
	const TArray<uint8> ThreeBytes = {1, 2, 3};
	if (TestTrue(TEXT("three bytes are written"), FFileHelper::SaveArrayToFile(ThreeBytes, *Truncated)))
	{
		const FDNA3SourceMetadata Refused = Calls->ReadFile(Truncated, nullptr);
		TestTrue(TEXT("three bytes are ValidationRefused at the load gates"), Refused.Result.Status == EDNA3ScriptStatus::ValidationRefused && Refused.Result.Report.Refusal == EDNA3ImportRefusal::Load && Refused.Assets.IsEmpty());
	}
	IFileManager::Get().Delete(*Filename);
	IFileManager::Get().Delete(*Truncated);
	return true;
}

// reimport of an asset imported from a file: the image's bytes after equal the file's, the result complete and Ok; an
// asset recording no file and one whose file is gone are refused, the image left as it was.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptReimportReadsTheRecordedFile,
	"RigLogic5.DNA3.Script.ReimportReadsTheRecordedFileAgainAndRefusesAnAssetWhoseFileIsGone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptReimportReadsTheRecordedFile::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptSettingsTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	const FString Filename = WriteRigFile(Rig, TEXT("Reimport"));
	UDNA3EditorSubsystem* Calls = Subsystem();
	if (!TestNotNull(TEXT("the editor subsystem"), Calls) || !TestFalse(TEXT("the rig's file is written"), Filename.IsEmpty()))
	{
		return false;
	}
	const UE::DNA3Editor::Tests::FConvertProjectFixture Destination(*this, TEXT("ScriptReimport"));
	const UDNA3AsyncResult* Imported = Calls->ImportFile(Filename, Destination.Root.LeftChop(1), TEXT("Reimported"), nullptr);
	UDNA3Asset* Asset = Imported != nullptr && !Imported->Value.Assets.IsEmpty() ? Cast<UDNA3Asset>(Imported->Value.Assets[0]) : nullptr;
	if (!TestNotNull(TEXT("the file is imported"), Asset))
	{
		return false;
	}
	const TArray<uint8> ImportedBytes = Asset->GetImage().IsValid() ? TArray<uint8>(Asset->GetImage()->GetBytes()) : TArray<uint8>();
	const UDNA3AsyncResult* Again = Calls->Reimport(Asset);
	TestTrue(TEXT("the reimport is complete and Ok, naming the asset"), Again != nullptr && Again->bIsComplete && Again->Value.Status == EDNA3ScriptStatus::Ok
		&& Again->Value.Assets.Num() == 1 && Again->Value.Assets[0] == Asset);
	TestTrue(TEXT("the image holds the bytes the import of the file made"), !ImportedBytes.IsEmpty() && Asset->GetImage().IsValid() && HoldSameBytes(Asset->GetImage()->GetBytes(), ImportedBytes));
	const TSharedPtr<const FDNA3Image> Held = Asset->GetImage();
	IFileManager::Get().Delete(*Filename);
	TestEqual(TEXT("its file gone: FileNotRead"), Calls->Reimport(Asset)->Value.Status, EDNA3ScriptStatus::FileNotRead);
	TestTrue(TEXT("the image left as it was"), Asset->GetImage() == Held);
	UDNA3Asset* Unrecorded = PackagedAsset(&Rig, TEXT("ReimportUnrecorded"));
	TestTrue(TEXT("an asset recording no file: InvalidArgument"), Unrecorded != nullptr && Calls->Reimport(Unrecorded)->Value.Status == EDNA3ScriptStatus::InvalidArgument);
	Discard(Asset);
	Discard(Unrecorded);
	return true;
}

// Off the game thread a call does nothing and says NotOnGameThread; reimport, an awaitable call, makes no object and
// returns null.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptSettingsCallsRefuseOffTheGameThread,
	"RigLogic5.DNA3.Script.ThePreflightAndTheSettersRefuseOffTheGameThreadAndWriteNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptSettingsCallsRefuseOffTheGameThread::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptSettingsTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	UDNA3Asset* Asset = PackagedAsset(&Rig, TEXT("OffTheGameThread"));
	UDNA3Asset* Twin = PackagedAsset(&Rig, TEXT("OffTheGameThreadTwin"));
	UDNA3EditorSubsystem* Calls = Subsystem();
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	if (!TestNotNull(TEXT("the editor subsystem"), Calls) || !TestNotNull(TEXT("the running target"), Running) || !TestNotNull(TEXT("two assets of the rig"), Asset) || !TestNotNull(TEXT("two assets of the rig"), Twin))
	{
		Discard(Asset);
		Discard(Twin);
		return false;
	}
	const FName Target(*Running->PlatformName());
	bool bReimportMadeAnObject = true;
	const EDNA3ScriptStatus Status = Async(EAsyncExecution::Thread, [Calls, Asset, Target, &bReimportMadeAnObject]()
	{
		Calls->SetResidency(Asset, NAME_None, EDNA3ResidencyPolicy::Eager, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never);
		bReimportMadeAnObject = Calls->Reimport(Asset) != nullptr;
		return Calls->PreflightCook(Asset, Target).Status;
	}).Get();
	TestEqual(TEXT("the preflight says NotOnGameThread"), Status, EDNA3ScriptStatus::NotOnGameThread);
	TestFalse(TEXT("reimport makes no object and returns null"), bReimportMadeAnObject);
	TestTrue(TEXT("the setter wrote nothing"), StandAlike(*Asset, *Twin));
	Discard(Asset);
	Discard(Twin);
	return true;
}

// Each script-facing call that returns a struct made off the game thread, with arguments it writes or reads on it:
// NotOnGameThread and every other member its default, the asset standing as its twin, the mesh carrying no DNA3 user
// data, no file written and the project's settings as they stood.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ScriptEveryStructReturningCallRefusesOffTheGameThread,
	"RigLogic5.DNA3.Script.EveryStructReturningCallOffTheGameThreadSaysNotOnGameThreadReturnsTheDefaultsAndWritesNothing",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ScriptEveryStructReturningCallRefusesOffTheGameThread::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::ScriptSettingsTests;

	const FAuthoredRig Rig = AuthorRig(*this, 3u);
	UDNA3Asset* Asset = PackagedAsset(&Rig, TEXT("EveryCallOffTheGameThread"));
	UDNA3Asset* Twin = PackagedAsset(&Rig, TEXT("EveryCallOffTheGameThreadTwin"));
	UDNA3EditorSubsystem* Calls = Subsystem();
	UDNA3LegacyConversionSubsystem* Conversions = GEditor != nullptr ? GEditor->GetEditorSubsystem<UDNA3LegacyConversionSubsystem>() : nullptr;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const ITargetPlatform* Running = GetRunningTargetPlatform();
	const FString Filename = WriteRigFile(Rig, TEXT("EveryCallOffTheGameThread"));
	const FString ExportFilename = FPaths::ConvertRelativePathToFull(FPaths::AutomationTransientDir() / TEXT("EveryCallOffTheGameThreadExport.dna3"));
	IFileManager::Get().Delete(*ExportFilename);
	USkeletalMesh* Mesh = NewObject<USkeletalMesh>(GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), USkeletalMesh::StaticClass(), TEXT("EveryCallOffTheGameThreadMesh")));
	if (!TestNotNull(TEXT("the editor subsystem"), Calls) || !TestNotNull(TEXT("the conversion subsystem"), Conversions) || !TestNotNull(TEXT("the shared rigs"), Rigs)
		|| !TestNotNull(TEXT("the running target"), Running) || !TestFalse(TEXT("the rig's file"), Filename.IsEmpty())
		|| !TestNotNull(TEXT("two assets of the rig"), Asset) || !TestNotNull(TEXT("two assets of the rig"), Twin))
	{
		Discard(Asset);
		Discard(Twin);
		return false;
	}
	const FName Platform = RunningPlatform();
	const FName Target(*Running->PlatformName());
	// Both switches on and a pair for the platform: the clears below would write on the game thread.
	for (UDNA3Asset* Each : {Asset, Twin})
	{
		Calls->SetResidency(Each, Platform, EDNA3ResidencyPolicy::Eager, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never);
		Calls->SetLODLimit(Each, Platform, 0, 1);
	}
	const FString ProjectBefore = ProjectSettingsText();
	struct FMadeCall
	{
		const TCHAR* Name;
		TFunction<FCallOutcome()> Call;
	};
	const FMadeCall Made[] = {
		{TEXT("validate_file"), [Calls, Filename]() { return OutcomeOf(Calls->ValidateFile(Filename, {}, 1000)); }},
		{TEXT("validate_asset"), [Calls, Asset]() { return OutcomeOf(Calls->ValidateAsset(Asset, {}, 1000)); }},
		{TEXT("get_metadata"), [Calls, Asset]() { return OutcomeOf(Calls->GetMetadata(Asset)); }},
		{TEXT("export_image"), [Calls, Asset, ExportFilename]() { return OutcomeOf(Calls->ExportImage(Asset, ExportFilename)); }},
		{TEXT("get_residency_stats"), [Calls, Asset]() { return OutcomeOf(Calls->GetResidencyStats(Asset)); }},
		{TEXT("list_residency_stats"), [Calls]() { return OutcomeOf(Calls->ListResidencyStats()); }},
		{TEXT("attach_to_skeletal_mesh"), [Calls, Asset, Mesh]() { return OutcomeOf(Calls->AttachToSkeletalMesh(Asset, Mesh)); }},
		{TEXT("detach_from_skeletal_mesh"), [Calls, Mesh]() { return OutcomeOf(Calls->DetachFromSkeletalMesh(Mesh)); }},
		{TEXT("get_attached_asset"), [Calls, Mesh]() { return OutcomeOf(Calls->GetAttachedAsset(Mesh)); }},
		{TEXT("get_settings"), [Calls, Asset, Platform]() { return OutcomeOf(Calls->GetSettings(Asset, Platform)); }},
		{TEXT("set_residency"), [Calls, Asset, Platform]() { return OutcomeOf(Calls->SetResidency(Asset, Platform, EDNA3ResidencyPolicy::OnDemand, EDNA3EvictionPolicy::WhenUnused, EDNA3ReadAheadPolicy::Never)); }},
		{TEXT("clear_residency"), [Calls, Asset, Platform]() { return OutcomeOf(Calls->ClearResidency(Asset, Platform)); }},
		{TEXT("set_lod_limit"), [Calls, Asset, Platform]() { return OutcomeOf(Calls->SetLODLimit(Asset, Platform, 1, 2)); }},
		{TEXT("clear_lod_limit"), [Calls, Asset]() { return OutcomeOf(Calls->ClearLODLimit(Asset, NAME_None)); }},
		{TEXT("set_cooked_content"), [Calls, Asset, Platform]() { return OutcomeOf(Calls->SetCookedContent(Asset, Platform, EDNA3CookedContent::Everything)); }},
		{TEXT("get_project_settings"), [Calls, Platform]() { return OutcomeOf(Calls->GetProjectSettings(Platform)); }},
		{TEXT("set_project_residency"), [Calls, Platform]() { return OutcomeOf(Calls->SetProjectResidency(Platform, EDNA3ResidencyPolicy::Eager, EDNA3EvictionPolicy::Never, EDNA3ReadAheadPolicy::Never)); }},
		{TEXT("set_project_lod_limit"), [Calls, Platform]() { return OutcomeOf(Calls->SetProjectLODLimit(Platform, 1, 2)); }},
		{TEXT("read_file"), [Calls, Filename]() { return OutcomeOf(Calls->ReadFile(Filename, nullptr)); }},
		{TEXT("preflight_cook"), [Calls, Asset, Target]() { return OutcomeOf(Calls->PreflightCook(Asset, Target)); }},
		{TEXT("preflight_legacy_dna"), [Conversions, Mesh]() { return OutcomeOf(Conversions->PreflightLegacyDNA(Mesh)); }},
		{TEXT("get_rig_stats"), [Rigs, Asset]() { return OutcomeOf(Rigs->GetRigStats(Asset)); }},
		{TEXT("get_compiled_units_status"), [Rigs, Asset]() { return OutcomeOf(Rigs->GetCompiledUnitsStatus(Asset)); }},
	};
	TestEqual(TEXT("every script-facing call that returns a struct"), static_cast<int32>(UE_ARRAY_COUNT(Made)), 23);
	for (const FMadeCall& Each : Made)
	{
		const FCallOutcome Outcome = OutcomeOffTheGameThread(Each.Call);
		TestEqual(FString::Printf(TEXT("%s says NotOnGameThread"), Each.Name), Outcome.Result.Status, EDNA3ScriptStatus::NotOnGameThread);
		TestTrue(FString::Printf(TEXT("%s returns every other member at its default and names no asset"), Each.Name), Outcome.bValueDefault && Outcome.Result.Assets.IsEmpty());
	}
	TestTrue(TEXT("the asset stands as its twin"), StandAlike(*Asset, *Twin));
	TestNull(TEXT("the mesh carries no DNA3 user data"), Mesh->GetAssetUserData<UDNA3AssetUserData>());
	TestFalse(TEXT("no file was exported"), IFileManager::Get().FileExists(*ExportFilename));
	TestFalse(TEXT("no residency was made"), UE::RL5Module::GetResidencyStats(*Asset).IsSet());
	TestEqual(TEXT("the project's settings stand as they stood"), ProjectSettingsText(), ProjectBefore);
	IFileManager::Get().Delete(*Filename);
	Mesh->MarkAsGarbage();
	Discard(Asset);
	Discard(Twin);
	return true;
}

#endif
