// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "DNA3Asset.h"
#include "DNA3AssetTestSeam.h"
#include "DNA3Image.h"
#include "DNA3Module.h"
#include "DNA3VendoredRevisions.h"
#include "RL5AnimInstance.h"
#include "RL5AuthoredRig.h"
#include "RL5ImageExtension.h"
#include "RL5Module.h"
#include "RL5PreviewUserData.h"
#include "RL5Residency.h"
#include "RL5Result.h"
#include "RL5Settings.h"
#include "RL5SharedRig.h"
#include "RL5StoredAsset.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Engine/Engine.h"
#include "HAL/IConsoleManager.h"
#include "Interfaces/IPluginManager.h"
#include "Logging/MessageLog.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/OutputDevice.h"
#include "Misc/Paths.h"
#include "ModuleDescriptor.h"
#include "Modules/ModuleManager.h"
#include "PluginDescriptor.h"
#include "PluginReferenceDescriptor.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"
#include "UObject/UObjectGlobals.h"

#include <riglogic5/types/Status.h>

namespace UE::RL5Module::ModuleTests
{
	using namespace UE::RL5Module::Tests;

	// The enumerators of rl5::Status in the vendored header of the plugin's source, in their order; none where the
	// plugin holds no source. Found from the plugin's directory: a build may compile through a virtual root.
	static TArray<FString> EnumeratorsOfTheLibrarysStatus()
	{
		TArray<FString> Lines;
		TArray<FString> Enumerators;
		const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("RigLogic5"));
		if (!Plugin.IsValid())
		{
			return Enumerators;
		}
		const FString Header = FPaths::ConvertRelativePathToFull(FPaths::Combine(Plugin->GetBaseDir(), TEXT("Source/RL5Lib/Public/riglogic5/types/Status.h")));
		if (!FFileHelper::LoadFileToStringArray(Lines, *Header))
		{
			return Enumerators;
		}
		bool bInside = false;
		for (const FString& Line : Lines)
		{
			const int32 Comment = Line.Find(TEXT("//"));
			const FString Code = (Comment == INDEX_NONE ? Line : Line.Left(Comment)).TrimStartAndEnd();
			if (!bInside)
			{
				bInside = Code.StartsWith(TEXT("enum class Status"));
				continue;
			}
			if (Code.StartsWith(TEXT("}")))
			{
				break;
			}
			TArray<FString> Parts;
			Code.ParseIntoArray(Parts, TEXT(","));
			for (const FString& Part : Parts)
			{
				const int32 Value = Part.Find(TEXT("="));
				const FString Name = (Value == INDEX_NONE ? Part : Part.Left(Value)).TrimStartAndEnd();
				if (!Name.IsEmpty())
				{
					Enumerators.Add(Name);
				}
			}
		}
		return Enumerators;
	}
}

// A setting is its console variable's value at the project setting's priority: a value a higher setter gives stands
// over it while set, and the setting comes back behind it. The representation policy is read through its variable.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResidencyASettingIsTheDefaultAndItsConsoleVariableOverridesIt,
	"RigLogic5.RL5.Residency.ASettingIsTheDefaultAndItsConsoleVariableOverridesIt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResidencyASettingIsTheDefaultAndItsConsoleVariableOverridesIt::RunTest(const FString& Parameters)
{
	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	IConsoleVariable* Delay = IConsoleManager::Get().FindConsoleVariable(TEXT("a.RigLogic5.ResidencyEvictionDelay"));
	if (!TestNotNull(TEXT("the console variable a.RigLogic5.ResidencyEvictionDelay"), Delay))
	{
		return false;
	}
	const float DelayWas = Settings->ResidencyEvictionDelay;
	const ERL5RepresentationPolicy PolicyWas = Settings->RepresentationPolicy;
	Settings->ResidencyEvictionDelay = 7.5f;
	Settings->RepresentationPolicy = ERL5RepresentationPolicy::Source;
	Settings->SetConsoleVariableDefaults();
	TestEqual(TEXT("the setting is the variable's value"), Delay->GetFloat(), 7.5f);
	TestTrue(TEXT("the representation policy's reader gives the setting"), UE::RL5Module::Private::RepresentationPolicy() == rl5::UnitRepresentation::Source);
	Delay->Set(1.25f, ECVF_SetByCode);
	Settings->ResidencyEvictionDelay = 3.0f;
	// The engine warns once that the lower priority's value waits behind the code's; it keeps it for the Unset.
	AddExpectedMessagePlain(TEXT("Setting the console variable 'a.RigLogic5.ResidencyEvictionDelay' with 'SetByProjectSetting' was ignored as it is lower priority than the previous 'SetByCode'"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
	Settings->SetConsoleVariableDefaults();
	TestEqual(TEXT("a value set by code stands over a setting given after it"), Delay->GetFloat(), 1.25f);
	Delay->Unset(ECVF_SetByCode);
	TestEqual(TEXT("behind it the setting comes back"), Delay->GetFloat(), 3.0f);
	Settings->ResidencyEvictionDelay = DelayWas;
	Settings->RepresentationPolicy = PolicyWas;
	Settings->SetConsoleVariableDefaults();
	return true;
}

// rl5::statusName names every enumerator of the vendored library's rl5::Status, in its order, and none past them. A
// result is described by its status' name.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ResultEveryStatusOfTheLibraryHasItsName,
	"RigLogic5.RL5.Result.EveryStatusOfTheLibraryHasItsName",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ResultEveryStatusOfTheLibraryHasItsName::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ModuleTests;
	using namespace UE::RL5Module::Private;

	const TArray<FString> Enumerators = EnumeratorsOfTheLibrarysStatus();
	if (Enumerators.IsEmpty())
	{
		AddWarning(TEXT("skipped: the plugin's source holds no vendored riglogic5/types/Status.h"));
		return true;
	}
	const auto NameOf = [](int32 Index) { return FString(UTF8_TO_TCHAR(rl5::statusName(static_cast<rl5::Status>(Index)).data())); };
	bool bNamed = NameOf(Enumerators.Num()) == TEXT("Unknown");
	for (int32 Index = 0; bNamed && Index < Enumerators.Num(); ++Index)
	{
		bNamed = Enumerators[Index] == NameOf(Index);
	}
	TestTrue(*FString::Printf(TEXT("the library names its %d enumerators in order"), Enumerators.Num()), bNamed);
	return TestEqual(TEXT("a result reads by its status' name"), DescribeResult(rl5::Result(rl5::Status::InvalidConfiguration, 3u)), FString(TEXT("InvalidConfiguration, data 3")));
}

// A stored image its load refuses is said once in the log and once in the editor's load errors.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3AssetARefusedLoadWritesOneLoadErrorsMessage,
	"RigLogic5.DNA3.Asset.ARefusedLoadWritesOneMessageToTheLoadErrorsLog",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3AssetARefusedLoadWritesOneLoadErrorsMessage::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ModuleTests;

	const FAuthoredRig Rig = AuthorRig(*this, 1u);
	if (!Rig.Image.IsValid())
	{
		return false;
	}
	const TArray<uint8> Bytes(Rig.Image->GetBytes());
	const int32 NumBefore = FMessageLog(TEXT("LoadErrors")).NumMessages(EMessageSeverity::Error);
	FStoredAsset Broken;
	AddExpectedErrorPlain(TEXT("LoadMessage: the stored image fails the load gates (Header, IndexTable): InvalidHeader"), EAutomationExpectedErrorFlags::Contains, 1);
	if (!Broken.Store(*this, TEXT("LoadMessage"), Bytes, [](UDNA3Asset&) {}, BreakTheHeader))
	{
		return false;
	}
	return TestEqual(TEXT("one more error in the load errors"), FMessageLog(TEXT("LoadErrors")).NumMessages(EMessageSeverity::Error), NumBefore + 1);
}

// a.RigLogic5.ListResidencies prints one line a residency, naming its asset.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ModuleTheResidencyListPrintsOneLineAResidency,
	"RigLogic5.RL5.Module.TheResidencyListPrintsOneLineAResidency",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ModuleTheResidencyListPrintsOneLineAResidency::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ModuleTests;

	static constexpr int32 NumAssets = 2;
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	const FAuthoredRig Authored = AuthorRig(*this, 1u);
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !Authored.Image.IsValid())
	{
		return false;
	}
	TStrongObjectPtr<UDNA3Asset> Assets[NumAssets];
	TSharedPtr<FRL5Residency> Residencies[NumAssets];
	for (int32 Index = 0; Index < NumAssets; ++Index)
	{
		Assets[Index].Reset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
		if (!TestTrue(*FString::Printf(TEXT("asset %d takes the authored image"), Index), Assets[Index]->Import(Authored.Image.ToSharedRef())))
		{
			return false;
		}
		Residencies[Index] = Rigs->GetResidency(*Assets[Index]);
	}
	FPrintedLines Printed;
	TestTrue(TEXT("the command runs"), IConsoleManager::Get().ProcessUserConsoleInput(TEXT("a.RigLogic5.ListResidencies"), Printed, nullptr));
	for (int32 Index = 0; Index < NumAssets; ++Index)
	{
		const FString Path = Assets[Index]->GetPathName();
		const int32 NumLines = Printed.Lines.FilterByPredicate([&Path](const FString& Line) { return Line.Contains(Path); }).Num();
		TestEqual(*FString::Printf(TEXT("asset %d's residency has one line"), Index), NumLines, 1);
	}
	return true;
}

// DNACalib2, GeneSplicer and the legacy DNA's conversion are the Win64 editor's alone; the import of .dna3 files is every
// editor's, and RigLogic every target's.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ModuleTheLegacyLibrariesAreTheWin64EditorsAlone,
	"RigLogic5.RL5.Module.TheLegacyLibrariesAreTheWin64EditorsAlone",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ModuleTheLegacyLibrariesAreTheWin64EditorsAlone::RunTest(const FString& Parameters)
{
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("RigLogic5"));
	if (!TestTrue(TEXT("the plugin is found"), Plugin.IsValid()))
	{
		return false;
	}
	const FPluginDescriptor& Descriptor = Plugin->GetDescriptor();
	const auto IsWin64Alone = [](const TArray<FString>& Platforms)
	{
		return Platforms.Num() == 1 && Platforms[0] == TEXT("Win64");
	};
	const auto FindPlugin = [&Descriptor](const TCHAR* Name)
	{
		return Descriptor.Plugins.FindByPredicate([Name](const FPluginReferenceDescriptor& Each) { return Each.Name == Name; });
	};
	const auto FindModule = [&Descriptor](const TCHAR* Name)
	{
		return Descriptor.Modules.FindByPredicate([Name](const FModuleDescriptor& Each) { return Each.Name == FName(Name); });
	};
	for (const TCHAR* Name : {TEXT("DNACalib2"), TEXT("GeneSplicer")})
	{
		const FPluginReferenceDescriptor* Reference = FindPlugin(Name);
		TestTrue(*FString::Printf(TEXT("%s is enabled for the Win64 editor alone"), Name), Reference != nullptr && Reference->bEnabled && IsWin64Alone(Reference->GetPlatformAllowList()) && Reference->GetTargetAllowList().Num() == 1 && Reference->GetTargetAllowList()[0] == EBuildTargetType::Editor);
	}
	const FPluginReferenceDescriptor* RigLogic = FindPlugin(TEXT("RigLogic"));
	TestTrue(TEXT("RigLogic is enabled for every target"), RigLogic != nullptr && RigLogic->bEnabled && RigLogic->GetPlatformAllowList().IsEmpty() && RigLogic->GetTargetAllowList().IsEmpty());
	const FModuleDescriptor* Converter = FindModule(TEXT("DNA3Converter"));
	TestTrue(TEXT("the converter's module is the Win64 editor's"), Converter != nullptr && Converter->Type == EHostType::Editor && IsWin64Alone(Converter->PlatformAllowList));
	const FModuleDescriptor* Editor = FindModule(TEXT("DNA3Editor"));
	TestTrue(TEXT("the editor module is every editor's"), Editor != nullptr && Editor->Type == EHostType::Editor && Editor->PlatformAllowList.IsEmpty());
	return true;
}

// The descriptor's VersionName is the plugin's version; the libraries' revisions are DNA3VendoredRevisions.h's alone.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ModuleTheVersionNameHoldsNoLibraryRevision,
	"RigLogic5.RL5.Module.TheVersionNameHoldsNoLibraryRevision",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ModuleTheVersionNameHoldsNoLibraryRevision::RunTest(const FString& Parameters)
{
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("RigLogic5"));
	if (!TestTrue(TEXT("the plugin is found"), Plugin.IsValid()))
	{
		return false;
	}
	const FString& VersionName = Plugin->GetDescriptor().VersionName;
	TestFalse(TEXT("no RigLogic 5 revision in the VersionName"), VersionName.Contains(FString(TEXT(DNA3LIB_RIGLOGIC5_REVISION)).Left(8)));
	return TestEqual(TEXT("the VersionName"), VersionName, FString(TEXT("1.0.0")));
}

// A cooked value is made by the vendored N2IO, DNA3 and RigLogic 5 code, whose compiled units' layout steps no format
// number: the cook's key names each of their revisions, the RigLogic 5 module's image extension the last, so a value
// cached under another revision is under another key.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ModuleTheCookKeyNamesEveryVendoredRevision,
	"RigLogic5.RL5.Module.TheCookKeyNamesTheRevisionOfEveryLibraryACookedValueIsMadeBy",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ModuleTheCookKeyNamesEveryVendoredRevision::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::ModuleTests;

	const FAuthoredRig Rig = AuthorRig(*this, 2u);
	UDNA3Asset* Asset = NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient);
	if (!TestTrue(TEXT("an asset takes the authored image"), Rig.Image.IsValid() && Asset->Import(Rig.Image.ToSharedRef())))
	{
		Asset->MarkAsGarbage();
		return false;
	}
	const TArray<FString> Inputs = FDNA3AssetTestSeam::GetCookKeyInputs(*Asset, GetRunningTargetPlatform());
	TestTrue(TEXT("the inputs name the vendored N2IO and DNA3 revisions, and the extension's the vendored RigLogic 5 revision"),
		Inputs.Contains(FString(TEXT("N2IO=")) + TEXT(DNA3LIB_N2IO_REVISION)) && Inputs.Contains(FString(TEXT("DNA3=")) + TEXT(DNA3LIB_DNA3_REVISION))
		&& Inputs.ContainsByPredicate([](const FString& Input) { return Input.StartsWith(FString(TEXT("Extension=RigLogic5=")) + TEXT(DNA3LIB_RIGLOGIC5_REVISION) + TEXT(" "), ESearchCase::CaseSensitive); }));
	Asset->MarkAsGarbage();
	return true;
}

// The pipe a residency hands its releases to is a member of the loaded module: it ends with the module, not its binary.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ModuleTheReleasePipeIsAMemberOfTheLoadedModule,
	"RigLogic5.RL5.Module.TheReleasePipeIsAMemberOfTheLoadedModule",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ModuleTheReleasePipeIsAMemberOfTheLoadedModule::RunTest(const FString& Parameters)
{
	const FRL5Module* Module = FModuleManager::GetModulePtr<FRL5Module>(TEXT("RL5Module"));
	if (!TestNotNull(TEXT("the loaded module"), Module))
	{
		return false;
	}
	const uint8* const First = reinterpret_cast<const uint8*>(Module);
	const uint8* const Pipe = reinterpret_cast<const uint8*>(&FRL5Module::GetReleasePipe());
	TestTrue(TEXT("the pipe lies inside the module object"), Pipe >= First && Pipe < First + sizeof(FRL5Module));
	const UE::Tasks::FPipe* AtTheFirstCall = &FRL5Module::GetReleasePipe();
	const UE::Tasks::FPipe* AtTheSecondCall = &FRL5Module::GetReleasePipe();
	return TestTrue(TEXT("one pipe at every call"), AtTheFirstCall == AtTheSecondCall);
}

// GetIfLoaded finds the module Get finds, and neither caller names it.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDNA3ModuleTheLoadedModuleIsFoundWithoutItsName,
	"RigLogic5.DNA3.Module.TheLoadedModuleIsFoundWithoutItsName",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDNA3ModuleTheLoadedModuleIsFoundWithoutItsName::RunTest(const FString& Parameters)
{
	return TestTrue(TEXT("GetIfLoaded is the module Get is"), FDNA3Module::GetIfLoaded() == &FDNA3Module::Get());
}

// The test host's control values are set through SetControl alone: no details panel edits them.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5AnimInstanceTheControlsAreNotEditable,
	"RigLogic5.RL5.AnimInstance.TheControlsAreNotEditable",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5AnimInstanceTheControlsAreNotEditable::RunTest(const FString& Parameters)
{
	const FProperty* Controls = FindFProperty<FProperty>(URL5AnimInstance::StaticClass(), TEXT("Controls"));
	return TestTrue(TEXT("the controls are a property with no edit flag"), Controls != nullptr && !Controls->HasAnyPropertyFlags(CPF_Edit));
}

// The anim instance with no graph and its preview user data are the test module's: no cooked build holds them.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5ModuleThePreviewHostIsTheTestModules,
	"RigLogic5.RL5.Module.ThePreviewHostIsTheTestModules",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5ModuleThePreviewHostIsTheTestModules::RunTest(const FString& Parameters)
{
	const FString TestModule(TEXT("/Script/RigLogic5Tests"));
	TestEqual(TEXT("the anim instance's module"), URL5AnimInstance::StaticClass()->GetOutermost()->GetName(), TestModule);
	return TestEqual(TEXT("the preview user data's module"), URL5PreviewUserData::StaticClass()->GetOutermost()->GetName(), TestModule);
}

#endif
