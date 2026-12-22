// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "DNA3Asset.h"
#include "DNA3PerPlatformEnumCustomization.h"
#include "RL5Settings.h"

#include "CoreMinimal.h"
#include "ISinglePropertyView.h"
#include "Misc/AutomationTest.h"
#include "Modules/ModuleManager.h"
#include "PropertyEditorModule.h"
#include "PropertyHandle.h"
#include "UObject/Class.h"
#include "UObject/Package.h"
#include "UObject/PerPlatformProperties.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

namespace UE::DNA3Editor::PerPlatformEnumTests
{
	// The value of Default a default-constructed Struct, derived from FPerPlatformInt, holds.
	int32 DefaultOf(const UScriptStruct& Struct)
	{
		TArray<uint8> Memory;
		Memory.SetNumZeroed(Struct.GetStructureSize());
		Struct.InitializeStruct(Memory.GetData());
		const int32 Default = reinterpret_cast<const FPerPlatformInt*>(Memory.GetData())->Default;
		Struct.DestroyStruct(Memory.GetData());
		return Default;
	}

	// The per-platform structs of Class's properties other than FPerPlatformInt itself, which holds a number.
	TArray<const UScriptStruct*> PerPlatformStructsOf(const UClass& Class)
	{
		TArray<const UScriptStruct*> Structs;
		for (TFieldIterator<FStructProperty> Property(&Class); Property; ++Property)
		{
			const UScriptStruct* Struct = Property->Struct;
			if (Struct != FPerPlatformInt::StaticStruct() && Struct->IsChildOf(FPerPlatformInt::StaticStruct()))
			{
				Structs.AddUnique(Struct);
			}
		}
		return Structs;
	}

	// The choice the table fixes for the eviction policy's dropdowns.
	TOptional<FDNA3PerPlatformFixedChoice> EvictionFixedChoice()
	{
		const TArray<FDNA3PerPlatformEnum> Table = UE::DNA3Editor::PerPlatformEnums();
		const FDNA3PerPlatformEnum* Entry = Table.FindByPredicate([](const FDNA3PerPlatformEnum& Setting) { return Setting.Struct == FPerPlatformDNA3EvictionPolicy::StaticStruct(); });
		return Entry != nullptr ? Entry->FixedChoice : TOptional<FDNA3PerPlatformFixedChoice>();
	}

	// A property view of Object's EvictionPolicy: its handle is the one the dropdowns are made over.
	TSharedPtr<ISinglePropertyView> EvictionViewOf(UObject* Object)
	{
		FPropertyEditorModule& PropertyModule = FModuleManager::LoadModuleChecked<FPropertyEditorModule>("PropertyEditor");
		return PropertyModule.CreateSingleProperty(Object, GET_MEMBER_NAME_CHECKED(UDNA3Asset, EvictionPolicy), FSinglePropertyParams());
	}

	// The handle of View's property; null where it gives none.
	TSharedPtr<IPropertyHandle> HandleOf(const TSharedPtr<ISinglePropertyView>& View)
	{
		const TSharedPtr<IPropertyHandle> Handle = View.IsValid() ? View->GetPropertyHandle() : nullptr;
		return Handle.IsValid() && Handle->IsValidHandle() ? Handle : nullptr;
	}

	// A platform no other test or setting names.
	FName FixedChoiceTestPlatform()
	{
		return FName(TEXT("RL5FixedChoiceTestPlatform"));
	}
}

// Every per-platform property of the plugin's settings and of a DNA3 asset whose struct names an enum is edited as that
// enum's dropdown: its struct is in the table the editor module registers the dropdown for, and its default is an
// enumerator the dropdown shows. A new such property with no dropdown fails here.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3EditorEveryPerPlatformEnumIsADropdown,
	"RigLogic5.DNA3.Editor.EveryPerPlatformSettingHoldingAnEnumIsEditedAsThatEnumsDropdown",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3EditorEveryPerPlatformEnumIsADropdown::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::PerPlatformEnumTests;

	const TArray<FDNA3PerPlatformEnum> Table = UE::DNA3Editor::PerPlatformEnums();
	TArray<const UScriptStruct*> Declared = PerPlatformStructsOf(*URL5Settings::StaticClass());
	// The three residency policies' structs are the project's and the asset's alike.
	for (const UScriptStruct* Struct : PerPlatformStructsOf(*UDNA3Asset::StaticClass()))
	{
		Declared.AddUnique(Struct);
	}
	TestEqual(TEXT("the eight per-platform enum settings are declared"), Declared.Num(), 8);
	for (const UScriptStruct* Struct : Declared)
	{
		TestTrue(*FString::Printf(TEXT("%s has its dropdown"), *Struct->GetName()),
			Table.ContainsByPredicate([Struct](const FDNA3PerPlatformEnum& Entry) { return Entry.Struct == Struct; }));
	}
	TestEqual(TEXT("the table holds the declared structs alone"), Table.Num(), Declared.Num());
	for (const FDNA3PerPlatformEnum& Entry : Table)
	{
		const int32 Default = DefaultOf(*Entry.Struct);
		if (!TestNotNull(*FString::Printf(TEXT("%s: the enum of its dropdown"), *Entry.Struct->GetName()), Entry.Enum))
		{
			continue;
		}
		const int32 Index = Entry.Enum->GetIndexByValue(Default);
		TestTrue(*FString::Printf(TEXT("%s: its default %d is an enumerator the dropdown shows"), *Entry.Struct->GetName(), Default),
			Index != INDEX_NONE && !Entry.Enum->HasMetaData(TEXT("Hidden"), Index));
	}
	return true;
}

// Through the handle a property view gives a DNA3 asset's CookedContent, the dropdown's reads and writes: a platform's
// override is added holding the default's value, each enumerator chosen for it is stored as its value unchanged and read
// back, the default keeps its own, and the override is removed again. A details view gives the property no row of its
// own: the dropdown's header is empty, so its per-platform rows stand in the property's place, none holding a handle.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3EditorAPerPlatformDropdownStoresTheEnumeratorsValue,
	"RigLogic5.DNA3.Editor.APerPlatformDropdownStoresEachEnumeratorsValueUnchangedAndReadsItBack",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3EditorAPerPlatformDropdownStoresTheEnumeratorsValue::RunTest(const FString& Parameters)
{
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	FPropertyEditorModule& PropertyModule = FModuleManager::LoadModuleChecked<FPropertyEditorModule>("PropertyEditor");
	const TSharedPtr<ISinglePropertyView> View = PropertyModule.CreateSingleProperty(Asset, GET_MEMBER_NAME_CHECKED(UDNA3Asset, CookedContent), FSinglePropertyParams());
	const TSharedPtr<IPropertyHandle> Handle = View.IsValid() ? View->GetPropertyHandle() : nullptr;
	if (!TestTrue(TEXT("a property view gives CookedContent its handle"), Handle.IsValid() && Handle->IsValidHandle()))
	{
		Asset->MarkAsGarbage();
		return false;
	}
	const TSharedRef<IPropertyHandle> StructHandle = Handle.ToSharedRef();
	const FName Platform(TEXT("RL5DropdownTestPlatform"));
	TestTrue(TEXT("an override is added for the platform"), UE::DNA3Editor::AddPlatformOverride(StructHandle, Platform));
	const int32* Added = Asset->CookedContent.PerPlatform.Find(Platform);
	TestTrue(TEXT("holding the default's value"), Added != nullptr && *Added == Asset->CookedContent.Default);
	const UEnum* Enum = StaticEnum<EDNA3CookedContent>();
	for (int32 Index = 0; Index < Enum->NumEnums() - 1; ++Index)
	{
		const int32 Chosen = static_cast<int32>(Enum->GetValueByIndex(Index));
		const TSharedPtr<IPropertyHandle> Value = UE::DNA3Editor::FindPerPlatformValue(StructHandle, Platform);
		int32 ReadBack = INDEX_NONE;
		const bool bWritten = Value.IsValid() && Value->SetValue(Chosen) == FPropertyAccess::Success && Value->GetValue(ReadBack) == FPropertyAccess::Success;
		const int32* Stored = Asset->CookedContent.PerPlatform.Find(Platform);
		TestTrue(*FString::Printf(TEXT("%s: stored as its value %d and read back"), *Enum->GetNameStringByIndex(Index), Chosen),
			bWritten && ReadBack == Chosen && Stored != nullptr && *Stored == Chosen);
	}
	int32 Default = INDEX_NONE;
	const TSharedPtr<IPropertyHandle> DefaultValue = UE::DNA3Editor::FindPerPlatformValue(StructHandle, NAME_None);
	TestTrue(TEXT("the default keeps its own value"), DefaultValue.IsValid() && DefaultValue->GetValue(Default) == FPropertyAccess::Success
		&& Default == static_cast<int32>(EDNA3CookedContent::Runtime) && Asset->CookedContent.Default == Default);
	TestTrue(TEXT("the override is removed"), UE::DNA3Editor::RemovePlatformOverride(StructHandle, Platform) && !Asset->CookedContent.PerPlatform.Contains(Platform));
	TestFalse(TEXT("a platform with no override has no value to edit"), UE::DNA3Editor::FindPerPlatformValue(StructHandle, Platform).IsValid());
	Asset->MarkAsGarbage();
	return true;
}

// The dropdown of every per-platform enum setting lists that enum's shown enumerators alone, each once, by its display
// name and stored as its value, its default among them; a Hidden enumerator and the generated _MAX are not listed.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3EditorAnEnumsChoicesAreItsShownEnumerators,
	"RigLogic5.DNA3.Editor.AnEnumsDropdownListsItsShownEnumeratorsAloneByTheirValues",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3EditorAnEnumsChoicesAreItsShownEnumerators::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::PerPlatformEnumTests;

	for (const FDNA3PerPlatformEnum& Entry : UE::DNA3Editor::PerPlatformEnums())
	{
		if (!TestNotNull(*FString::Printf(TEXT("%s: the enum of its dropdown"), *Entry.Struct->GetName()), Entry.Enum))
		{
			continue;
		}
		const UEnum& Enum = *Entry.Enum;
		const TArray<FDNA3PerPlatformChoice> Choices = UE::DNA3Editor::ChoicesOf(Enum);
		int32 NumShown = 0;
		for (int32 Index = 0; Index < Enum.NumEnums() - 1; ++Index)
		{
			const int32 Value = static_cast<int32>(Enum.GetValueByIndex(Index));
			const bool bShown = !Enum.HasMetaData(TEXT("Hidden"), Index);
			NumShown += bShown ? 1 : 0;
			const int32 NumListed = Choices.FilterByPredicate([Value](const FDNA3PerPlatformChoice& Choice) { return Choice.Value == Value; }).Num();
			TestEqual(*FString::Printf(TEXT("%s: listed %s"), *Enum.GetName(), bShown ? TEXT("once") : TEXT("never (Hidden)")), NumListed, bShown ? 1 : 0);
		}
		TestEqual(*FString::Printf(TEXT("%s: the shown enumerators alone"), *Enum.GetName()), Choices.Num(), NumShown);
		const int32 MaxValue = static_cast<int32>(Enum.GetValueByIndex(Enum.NumEnums() - 1));
		TestFalse(*FString::Printf(TEXT("%s: _MAX is not listed"), *Enum.GetName()),
			Choices.ContainsByPredicate([MaxValue](const FDNA3PerPlatformChoice& Choice) { return Choice.Value == MaxValue; }));
		for (const FDNA3PerPlatformChoice& Choice : Choices)
		{
			TestTrue(*FString::Printf(TEXT("%s: %d named by its display name"), *Enum.GetName(), Choice.Value), Choice.Name.EqualTo(Enum.GetDisplayNameTextByValue(Choice.Value)));
		}
		const int32 Default = DefaultOf(*Entry.Struct);
		TestTrue(*FString::Printf(TEXT("%s: its default %d is listed"), *Enum.GetName(), Default),
			Choices.ContainsByPredicate([Default](const FDNA3PerPlatformChoice& Choice) { return Choice.Value == Default; }));
	}
	return true;
}

// A LOD limit's dropdown lists the rig's LODs by number, then 255 as "Last LOD": a rig of no LODs lists that alone, one of
// 255 LODs or more stops at LOD 254, so no value is listed twice.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3EditorALODLimitsChoicesAreTheRigsLODs,
	"RigLogic5.DNA3.Editor.ALODLimitsDropdownListsTheRigsLODsThenLastLOD",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3EditorALODLimitsChoicesAreTheRigsLODs::RunTest(const FString& Parameters)
{
	const TArray<FDNA3PerPlatformChoice> Four = UE::DNA3Editor::LODChoicesOf(4u);
	if (TestEqual(TEXT("a rig of 4 LODs: 5 choices"), Four.Num(), 5))
	{
		for (int32 LOD = 0; LOD < 4; ++LOD)
		{
			TestTrue(*FString::Printf(TEXT("choice %d is LOD %d"), LOD, LOD), Four[LOD].Value == LOD && Four[LOD].Name.ToString() == FString::Printf(TEXT("LOD %d"), LOD));
		}
		TestTrue(TEXT("the last choice is 255, Last LOD"), Four[4].Value == 255 && Four[4].Name.ToString() == TEXT("Last LOD"));
	}
	const TArray<FDNA3PerPlatformChoice> None = UE::DNA3Editor::LODChoicesOf(0u);
	TestTrue(TEXT("a rig of no LODs: Last LOD alone"), None.Num() == 1 && None[0].Value == 255);
	for (const uint32 NumRigLODs : {255u, 300u})
	{
		const TArray<FDNA3PerPlatformChoice> Many = UE::DNA3Editor::LODChoicesOf(NumRigLODs);
		TSet<int32> Values;
		for (const FDNA3PerPlatformChoice& Choice : Many)
		{
			Values.Add(Choice.Value);
		}
		TestTrue(*FString::Printf(TEXT("a rig of %u LODs: LOD 0 to 254, then Last LOD, each once"), NumRigLODs),
			Many.Num() == 256 && Values.Num() == 256 && Many[254].Value == 254 && Many.Last().Value == 255 && Many.Last().Name.ToString() == TEXT("Last LOD"));
	}
	return true;
}

// An asset whose residency default is Eager: its eviction default's dropdown is fixed at Never, its stored When Unused
// left as it is.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3EditorAnEagerResidencyDefaultFixesTheEvictionDefault,
	"RigLogic5.DNA3.Editor.AnEagerResidencyDefaultFixesTheEvictionDefaultDropdownAtNeverAndKeepsItsStoredValue",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3EditorAnEagerResidencyDefaultFixesTheEvictionDefault::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::PerPlatformEnumTests;

	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	Asset->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::Eager);
	Asset->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(EDNA3EvictionPolicy::WhenUnused);
	const TOptional<FDNA3PerPlatformFixedChoice> Fixed = EvictionFixedChoice();
	const TSharedPtr<ISinglePropertyView> View = EvictionViewOf(Asset);
	const TSharedPtr<IPropertyHandle> Handle = HandleOf(View);
	if (TestTrue(TEXT("the eviction policy's entry fixes a choice"), Fixed.IsSet()) && TestTrue(TEXT("a property view gives EvictionPolicy its handle"), Handle.IsValid()))
	{
		const TOptional<int32> Shown = UE::DNA3Editor::FixedChoiceOf(Fixed, Handle.ToSharedRef(), NAME_None);
		TestTrue(TEXT("the default's dropdown is fixed at Never"), Shown.IsSet() && *Shown == static_cast<int32>(EDNA3EvictionPolicy::Never));
		TestTrue(TEXT("the stored default stays When Unused, no entry added"),
			Asset->EvictionPolicy.Default == static_cast<int32>(EDNA3EvictionPolicy::WhenUnused) && Asset->EvictionPolicy.PerPlatform.IsEmpty());
	}
	Asset->MarkAsGarbage();
	return true;
}

// An asset whose residency default is On Demand: its eviction default's dropdown is not fixed.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3EditorAnOnDemandResidencyDefaultLeavesTheEvictionDefault,
	"RigLogic5.DNA3.Editor.AnOnDemandResidencyDefaultLeavesTheEvictionDefaultDropdownToChoose",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3EditorAnOnDemandResidencyDefaultLeavesTheEvictionDefault::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::PerPlatformEnumTests;

	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	Asset->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::OnDemand);
	Asset->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(EDNA3EvictionPolicy::WhenUnused);
	const TOptional<FDNA3PerPlatformFixedChoice> Fixed = EvictionFixedChoice();
	const TSharedPtr<ISinglePropertyView> View = EvictionViewOf(Asset);
	const TSharedPtr<IPropertyHandle> Handle = HandleOf(View);
	if (TestTrue(TEXT("the eviction policy's entry fixes a choice"), Fixed.IsSet()) && TestTrue(TEXT("a property view gives EvictionPolicy its handle"), Handle.IsValid()))
	{
		TestFalse(TEXT("the default's dropdown is not fixed"), UE::DNA3Editor::FixedChoiceOf(Fixed, Handle.ToSharedRef(), NAME_None).IsSet());
	}
	Asset->MarkAsGarbage();
	return true;
}

// An asset whose residency is Eager for one platform over an On Demand default: that platform's eviction dropdown is fixed
// at Never, the default's is not.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3EditorAPlatformsEagerResidencyFixesItsEvictionDropdownAlone,
	"RigLogic5.DNA3.Editor.APlatformsEagerResidencyFixesThatPlatformsEvictionDropdownAtNeverAndNotTheDefaults",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3EditorAPlatformsEagerResidencyFixesItsEvictionDropdownAlone::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::PerPlatformEnumTests;

	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	Asset->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::OnDemand);
	Asset->ResidencyPolicy.PerPlatform.Add(FixedChoiceTestPlatform(), static_cast<int32>(EDNA3ResidencyPolicy::Eager));
	Asset->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(EDNA3EvictionPolicy::WhenUnused);
	Asset->EvictionPolicy.PerPlatform.Add(FixedChoiceTestPlatform(), static_cast<int32>(EDNA3EvictionPolicy::WhenUnused));
	const TOptional<FDNA3PerPlatformFixedChoice> Fixed = EvictionFixedChoice();
	const TSharedPtr<ISinglePropertyView> View = EvictionViewOf(Asset);
	const TSharedPtr<IPropertyHandle> Handle = HandleOf(View);
	if (TestTrue(TEXT("the eviction policy's entry fixes a choice"), Fixed.IsSet()) && TestTrue(TEXT("a property view gives EvictionPolicy its handle"), Handle.IsValid()))
	{
		const TOptional<int32> Shown = UE::DNA3Editor::FixedChoiceOf(Fixed, Handle.ToSharedRef(), FixedChoiceTestPlatform());
		TestTrue(TEXT("the platform's dropdown is fixed at Never"), Shown.IsSet() && *Shown == static_cast<int32>(EDNA3EvictionPolicy::Never));
		TestFalse(TEXT("the default's dropdown is not fixed"), UE::DNA3Editor::FixedChoiceOf(Fixed, Handle.ToSharedRef(), NAME_None).IsSet());
	}
	Asset->MarkAsGarbage();
	return true;
}

// The project's settings, whose residency default is Eager: their eviction default's dropdown is fixed at Never, as an
// asset's is (the two name their residency policy alike).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3EditorTheProjectsEagerResidencyDefaultFixesItsEvictionDefault,
	"RigLogic5.DNA3.Editor.TheProjectsEagerResidencyDefaultFixesItsEvictionDefaultDropdownAtNever",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3EditorTheProjectsEagerResidencyDefaultFixesItsEvictionDefault::RunTest(const FString& Parameters)
{
	using namespace UE::DNA3Editor::PerPlatformEnumTests;

	URL5Settings* Settings = NewObject<URL5Settings>(GetTransientPackage(), NAME_None, RF_Transient);
	Settings->ResidencyPolicy = FPerPlatformDNA3ResidencyPolicy(EDNA3ResidencyPolicy::Eager);
	Settings->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(EDNA3EvictionPolicy::WhenUnused);
	const TOptional<FDNA3PerPlatformFixedChoice> Fixed = EvictionFixedChoice();
	const TSharedPtr<ISinglePropertyView> View = EvictionViewOf(Settings);
	const TSharedPtr<IPropertyHandle> Handle = HandleOf(View);
	if (TestTrue(TEXT("the eviction policy's entry fixes a choice"), Fixed.IsSet()) && TestTrue(TEXT("a property view gives EvictionPolicy its handle"), Handle.IsValid()))
	{
		const TOptional<int32> Shown = UE::DNA3Editor::FixedChoiceOf(Fixed, Handle.ToSharedRef(), NAME_None);
		TestTrue(TEXT("the default's dropdown is fixed at Never"), Shown.IsSet() && *Shown == static_cast<int32>(EDNA3EvictionPolicy::Never));
	}
	Settings->MarkAsGarbage();
	return true;
}

#endif
