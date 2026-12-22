// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "DNA3EditorSubsystem.h"

#include "DNA3Asset.h"
#include "DNA3AssetFactory.h"
#include "DNA3Image.h"
#include "DNA3ImageExtension.h"
#include "DNA3ImportDialogModel.h"
#include "DNA3ImportOptions.h"
#include "DNA3ImportSteps.h"
#include "DNA3Module.h"
#include "DNA3PerPlatformEnumCustomization.h"
#include "DNA3RigLODs.h"
#include "DNA3ScriptCalls.h"
#include "RL5Settings.h"

#include "EditorReimportHandler.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "ISinglePropertyView.h"
#include "Misc/CoreMisc.h"
#include "Misc/DataDrivenPlatformInfoRegistry.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "PropertyEditorModule.h"
#include "PropertyHandle.h"
#include "SSettingsEditorCheckoutNotice.h"
#include "ScopedTransaction.h"
#include "UObject/Class.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

#define LOCTEXT_NAMESPACE "DNA3EditorSubsystemSettingsAndCook"

namespace UE::DNA3Editor::Private
{
	FDNA3ScriptResult VerdictOf(const FDNA3ImportSource& Source, const FDNA3ImportDialogModel& Model)
	{
		FDNA3ScriptResult Result;
		Result.Report = Source.Report;
		if (!Source.Image.IsValid())
		{
			Result.Status = Source.Report.Refusal == EDNA3ImportRefusal::None ? EDNA3ScriptStatus::FileNotRead : EDNA3ScriptStatus::ValidationRefused;
			Result.Message = Source.Refusal;
		}
		else if (!Model.CanImport())
		{
			Result.Status = Model.IsRefusedForTheCoordinateSystem() ? EDNA3ScriptStatus::CoordinateSystemRefused : EDNA3ScriptStatus::NothingSelected;
			Result.Message = Model.GetRefusal().ToString();
		}
		return Result;
	}
}

namespace UE::DNA3Editor::SettingsCalls
{
	using namespace UE::DNA3Editor::Private;

	// The names the details panel offers a platform override for (FPerPlatformPropertyCustomNodeBuilder's menu): each
	// platform's and each platform group's of the registry's true platforms; NAME_None, the default, besides.
	static bool IsKnownPlatform(FName Platform)
	{
		if (Platform == NAME_None)
		{
			return true;
		}
		for (const FDataDrivenPlatformInfo* Info : FDataDrivenPlatformInfoRegistry::GetSortedPlatformInfos(EPlatformInfoType::TruePlatformsOnly))
		{
			if (Info->IniPlatformName == Platform || Info->PlatformGroupName == Platform)
			{
				return true;
			}
		}
		return false;
	}

	// The handle the details panel edits Object's property through: a property view's, as the panel's rows are made over.
	static TSharedPtr<IPropertyHandle> PanelHandleOf(UObject& Object, FName Property, TSharedPtr<ISinglePropertyView>& OutView)
	{
		FPropertyEditorModule& PropertyModule = FModuleManager::LoadModuleChecked<FPropertyEditorModule>("PropertyEditor");
		OutView = PropertyModule.CreateSingleProperty(&Object, Property, FSinglePropertyParams());
		const TSharedPtr<IPropertyHandle> Handle = OutView.IsValid() ? OutView->GetPropertyHandle() : nullptr;
		return Handle.IsValid() && Handle->IsValidHandle() ? Handle : nullptr;
	}

	// The panel's tick of an override switch.
	static bool WriteSwitch(UObject& Object, FName Property, bool bValue)
	{
		TSharedPtr<ISinglePropertyView> View;
		const TSharedPtr<IPropertyHandle> Handle = PanelHandleOf(Object, Property, View);
		return Handle.IsValid() && Handle->SetValue(bValue) == FPropertyAccess::Success;
	}

	// The panel's write of Platform's value of a per-platform member: its override added, holding the default's value,
	// where it holds none (Add Platform Override), then the value chosen in its dropdown.
	static bool WritePerPlatform(UObject& Object, FName Property, FName Platform, int32 Value)
	{
		TSharedPtr<ISinglePropertyView> View;
		const TSharedPtr<IPropertyHandle> Handle = PanelHandleOf(Object, Property, View);
		if (!Handle.IsValid())
		{
			return false;
		}
		const TSharedRef<IPropertyHandle> StructHandle = Handle.ToSharedRef();
		if (!UE::DNA3Editor::FindPerPlatformValue(StructHandle, Platform).IsValid() && !UE::DNA3Editor::AddPlatformOverride(StructHandle, Platform))
		{
			return false;
		}
		const TSharedPtr<IPropertyHandle> Entry = UE::DNA3Editor::FindPerPlatformValue(StructHandle, Platform);
		return Entry.IsValid() && Entry->SetValue(Value) == FPropertyAccess::Success;
	}

	// The panel's Remove Platform Override where Platform's value stands; true where none stands.
	static bool RemovePerPlatform(UObject& Object, FName Property, FName Platform)
	{
		TSharedPtr<ISinglePropertyView> View;
		const TSharedPtr<IPropertyHandle> Handle = PanelHandleOf(Object, Property, View);
		return Handle.IsValid() && (!UE::DNA3Editor::FindPerPlatformValue(Handle.ToSharedRef(), Platform).IsValid() || UE::DNA3Editor::RemovePlatformOverride(Handle.ToSharedRef(), Platform));
	}

	static bool HoldsEntry(const FPerPlatformInt& Value, FName Platform)
	{
		return Value.PerPlatform.Contains(Platform);
	}

	// Ok where a script may write Asset, which needs no image: loaded and inside the writable folders. Every refusal is
	// raised.
	static FDNA3ScriptResult WritableOf(const UDNA3Asset* Asset)
	{
		const FDNA3ScriptResult Ready = ReadinessOf(Asset, false);
		if (Ready.Status == EDNA3ScriptStatus::AssetNotLoaded)
		{
			return Refuse(Ready.Status, Ready.Message, true);
		}
		if (Ready.Status != EDNA3ScriptStatus::Ok && Ready.Status != EDNA3ScriptStatus::NoImage)
		{
			return Ready;
		}
		if (!IsWritable(*Asset))
		{
			return Refuse(EDNA3ScriptStatus::NotPermitted, FString::Printf(TEXT("%s is outside the writable folders"), *VirtualPathOf(Asset->GetPathName())), true);
		}
		return FDNA3ScriptResult();
	}

	// Ok, naming Asset, the object a write changed.
	static FDNA3ScriptResult WrittenOf(UDNA3Asset& Asset)
	{
		FDNA3ScriptResult Result;
		Result.Assets.Add(&Asset);
		return Result;
	}

	static FDNA3ScriptResult PlatformRefusalOf(FName Platform)
	{
		return IsKnownPlatform(Platform) ? FDNA3ScriptResult()
			: Refuse(EDNA3ScriptStatus::UnknownPlatform, FString::Printf(TEXT("%s is no platform or platform group the platform registry holds; None names the defaults"), *Platform.ToString()), true);
	}

	static FDNA3ScriptResult ResidencyRefusalOf(EDNA3ResidencyPolicy ResidencyPolicy, EDNA3EvictionPolicy EvictionPolicy, EDNA3ReadAheadPolicy ReadAheadPolicy)
	{
		if (!StaticEnum<EDNA3ResidencyPolicy>()->IsValidEnumValue(static_cast<int64>(ResidencyPolicy)) || !StaticEnum<EDNA3EvictionPolicy>()->IsValidEnumValue(static_cast<int64>(EvictionPolicy))
			|| !StaticEnum<EDNA3ReadAheadPolicy>()->IsValidEnumValue(static_cast<int64>(ReadAheadPolicy)))
		{
			return Refuse(EDNA3ScriptStatus::InvalidArgument, TEXT("the residency, eviction or read-ahead policy is no enumerator"), true);
		}
		if (UE::DNA3Module::EvictionPolicyUnder(ResidencyPolicy, EvictionPolicy) != EvictionPolicy)
		{
			return Refuse(EDNA3ScriptStatus::EagerEvictsNever, TEXT("an Eager residency evicts Never: ask Never, or OnDemand with WhenUnused"), true);
		}
		return FDNA3ScriptResult();
	}

	// Each of the pair one of Choices; LODLimitReversed where MinLOD is coarser than MaxLOD.
	static FDNA3ScriptResult LODLimitRefusalOf(int32 MinLOD, int32 MaxLOD, const TArray<FDNA3PerPlatformChoice>& Choices)
	{
		for (const int32 LOD : {MinLOD, MaxLOD})
		{
			if (!Choices.ContainsByPredicate([LOD](const FDNA3PerPlatformChoice& Choice) { return Choice.Value == LOD; }))
			{
				return Refuse(EDNA3ScriptStatus::InvalidArgument, FString::Printf(TEXT("LOD %d is past the rig's LODs: %d to %d, and 255 for the last, pass"), LOD,
					Choices[0].Value, Choices.Num() > 1 ? Choices[Choices.Num() - 2].Value : Choices[0].Value), true);
			}
		}
		if (MinLOD > MaxLOD)
		{
			return Refuse(EDNA3ScriptStatus::LODLimitReversed, FString::Printf(TEXT("min_lod %d is coarser than max_lod %d"), MinLOD, MaxLOD), true);
		}
		return FDNA3ScriptResult();
	}

	// What the Project Settings panel does once it has edited a member of the settings object: the default config file
	// checked out or made writable, then the member written to it.
	static void SaveToDefaultConfig(URL5Settings& Settings, std::initializer_list<FName> Members)
	{
		const FString Filename = FPaths::ConvertRelativePathToFull(Settings.GetDefaultConfigFilename());
		if (!SettingsHelpers::CheckOutOrAddFile(Filename, false, false))
		{
			SettingsHelpers::MakeWritable(Filename, false);
		}
		for (const FName Member : Members)
		{
			Settings.UpdateSinglePropertyInConfigFile(FindFProperty<FProperty>(URL5Settings::StaticClass(), Member), Settings.GetDefaultConfigFilename());
		}
	}

	static FDNA3AssetSettings ProjectSettingsOf(FName Platform)
	{
		const IDNA3ImageExtension* ImageExtension = FDNA3Module::Get().GetImageExtension();
		return ImageExtension != nullptr ? ImageExtension->GetProjectSettings(Platform) : FDNA3AssetSettings();
	}
}

FDNA3SettingsResult UDNA3EditorSubsystem::GetSettings(const UDNA3Asset* Asset, FName Platform)
{
	using namespace UE::DNA3Editor::SettingsCalls;

	FDNA3SettingsResult Read;
	if (!IsInGameThread())
	{
		Read.Result = OffTheGameThread();
		return Read;
	}
	Read.Result = PermittedOf(Asset);
	if (Read.Result.Status != EDNA3ScriptStatus::Ok)
	{
		return Read;
	}
	Read.Result = PlatformRefusalOf(Platform);
	if (Read.Result.Status == EDNA3ScriptStatus::Ok)
	{
		Read.Settings = Asset->SettingsOf(Platform);
	}
	return Read;
}

FDNA3ScriptResult UDNA3EditorSubsystem::SetResidency(UDNA3Asset* Asset, FName Platform, EDNA3ResidencyPolicy ResidencyPolicy, EDNA3EvictionPolicy EvictionPolicy, EDNA3ReadAheadPolicy ReadAheadPolicy)
{
	using namespace UE::DNA3Editor::SettingsCalls;

	if (!IsInGameThread())
	{
		return OffTheGameThread();
	}
	FDNA3ScriptResult Refused = WritableOf(Asset);
	if (Refused.Status == EDNA3ScriptStatus::Ok)
	{
		Refused = PlatformRefusalOf(Platform);
	}
	if (Refused.Status == EDNA3ScriptStatus::Ok)
	{
		Refused = ResidencyRefusalOf(ResidencyPolicy, EvictionPolicy, ReadAheadPolicy);
	}
	if (Refused.Status != EDNA3ScriptStatus::Ok)
	{
		return Refused;
	}
	const FScopedTransaction Transaction(LOCTEXT("SetResidency", "Set Residency"));
	if ((!Asset->bOverrideResidency && !WriteSwitch(*Asset, GET_MEMBER_NAME_CHECKED(UDNA3Asset, bOverrideResidency), true))
		|| !WritePerPlatform(*Asset, GET_MEMBER_NAME_CHECKED(UDNA3Asset, ResidencyPolicy), Platform, static_cast<int32>(ResidencyPolicy))
		|| !WritePerPlatform(*Asset, GET_MEMBER_NAME_CHECKED(UDNA3Asset, EvictionPolicy), Platform, static_cast<int32>(EvictionPolicy))
		|| !WritePerPlatform(*Asset, GET_MEMBER_NAME_CHECKED(UDNA3Asset, ReadAheadPolicy), Platform, static_cast<int32>(ReadAheadPolicy)))
	{
		return Refuse(EDNA3ScriptStatus::InvalidArgument, FString::Printf(TEXT("%s: the details panel's handle refused the write"), *VirtualPathOf(Asset->GetPathName())), true);
	}
	return WrittenOf(*Asset);
}

FDNA3ScriptResult UDNA3EditorSubsystem::ClearResidency(UDNA3Asset* Asset, FName Platform)
{
	using namespace UE::DNA3Editor::SettingsCalls;

	if (!IsInGameThread())
	{
		return OffTheGameThread();
	}
	FDNA3ScriptResult Refused = WritableOf(Asset);
	if (Refused.Status != EDNA3ScriptStatus::Ok)
	{
		return Refused;
	}
	const bool bHeld = HoldsEntry(Asset->ResidencyPolicy, Platform) || HoldsEntry(Asset->EvictionPolicy, Platform) || HoldsEntry(Asset->ReadAheadPolicy, Platform);
	if (Platform != NAME_None && !bHeld)
	{
		Refused = PlatformRefusalOf(Platform);
		if (Refused.Status != EDNA3ScriptStatus::Ok)
		{
			return Refused;
		}
	}
	if (Platform == NAME_None ? !Asset->bOverrideResidency : !bHeld)
	{
		return FDNA3ScriptResult();
	}
	if (Platform != NAME_None && !Asset->bOverrideResidency)
	{
		return Refuse(EDNA3ScriptStatus::InvalidArgument, FString::Printf(TEXT("%s: Override Residency is off, so the panel edits none of its platforms: set_residency first"), *VirtualPathOf(Asset->GetPathName())), true);
	}
	const FScopedTransaction Transaction(LOCTEXT("ClearResidency", "Clear Residency"));
	const bool bCleared = Platform == NAME_None ? WriteSwitch(*Asset, GET_MEMBER_NAME_CHECKED(UDNA3Asset, bOverrideResidency), false)
		: RemovePerPlatform(*Asset, GET_MEMBER_NAME_CHECKED(UDNA3Asset, ResidencyPolicy), Platform) && RemovePerPlatform(*Asset, GET_MEMBER_NAME_CHECKED(UDNA3Asset, EvictionPolicy), Platform)
			&& RemovePerPlatform(*Asset, GET_MEMBER_NAME_CHECKED(UDNA3Asset, ReadAheadPolicy), Platform);
	if (!bCleared)
	{
		return Refuse(EDNA3ScriptStatus::InvalidArgument, FString::Printf(TEXT("%s: the details panel's handle refused the write"), *VirtualPathOf(Asset->GetPathName())), true);
	}
	return WrittenOf(*Asset);
}

FDNA3ScriptResult UDNA3EditorSubsystem::SetLODLimit(UDNA3Asset* Asset, FName Platform, int32 MinLOD, int32 MaxLOD)
{
	using namespace UE::DNA3Editor::SettingsCalls;

	if (!IsInGameThread())
	{
		return OffTheGameThread();
	}
	FDNA3ScriptResult Refused = WritableOf(Asset);
	if (Refused.Status == EDNA3ScriptStatus::Ok)
	{
		Refused = PlatformRefusalOf(Platform);
	}
	// The rig's LODs, as the panel's dropdowns name them.
	if (Refused.Status == EDNA3ScriptStatus::Ok)
	{
		Refused = ReadinessOf(Asset, true);
	}
	if (Refused.Status != EDNA3ScriptStatus::Ok)
	{
		return Refused;
	}
	const FDNA3ImageLock<UE::DNA3Module::FFixedResidency> Locked = Asset->GetImage()->TryLock();
	if (!Locked.IsValid())
	{
		return Refuse(EDNA3ScriptStatus::ImageLocked, TEXT("a fetch or another holder has the image locked: call again"), true);
	}
	const TArray<FDNA3PerPlatformChoice> Choices = UE::DNA3Editor::LODChoicesOf(UE::DNA3Module::NumRigLODsOf(Locked->GetDNA(), Asset->GetComposition()));
	Refused = LODLimitRefusalOf(MinLOD, MaxLOD, Choices);
	if (Refused.Status != EDNA3ScriptStatus::Ok)
	{
		return Refused;
	}
	const FScopedTransaction Transaction(LOCTEXT("SetLODLimit", "Set LOD Limit"));
	if ((!Asset->bOverrideLODLimit && !WriteSwitch(*Asset, GET_MEMBER_NAME_CHECKED(UDNA3Asset, bOverrideLODLimit), true))
		|| !WritePerPlatform(*Asset, GET_MEMBER_NAME_CHECKED(UDNA3Asset, MinLOD), Platform, MinLOD)
		|| !WritePerPlatform(*Asset, GET_MEMBER_NAME_CHECKED(UDNA3Asset, MaxLOD), Platform, MaxLOD))
	{
		return Refuse(EDNA3ScriptStatus::InvalidArgument, FString::Printf(TEXT("%s: the details panel's handle refused the write"), *VirtualPathOf(Asset->GetPathName())), true);
	}
	return WrittenOf(*Asset);
}

FDNA3ScriptResult UDNA3EditorSubsystem::ClearLODLimit(UDNA3Asset* Asset, FName Platform)
{
	using namespace UE::DNA3Editor::SettingsCalls;

	if (!IsInGameThread())
	{
		return OffTheGameThread();
	}
	FDNA3ScriptResult Refused = WritableOf(Asset);
	if (Refused.Status != EDNA3ScriptStatus::Ok)
	{
		return Refused;
	}
	const bool bHeld = HoldsEntry(Asset->MinLOD, Platform) || HoldsEntry(Asset->MaxLOD, Platform);
	if (Platform != NAME_None && !bHeld)
	{
		Refused = PlatformRefusalOf(Platform);
		if (Refused.Status != EDNA3ScriptStatus::Ok)
		{
			return Refused;
		}
	}
	if (Platform == NAME_None ? !Asset->bOverrideLODLimit : !bHeld)
	{
		return FDNA3ScriptResult();
	}
	if (Platform != NAME_None && !Asset->bOverrideLODLimit)
	{
		return Refuse(EDNA3ScriptStatus::InvalidArgument, FString::Printf(TEXT("%s: Override LOD Limit is off, so the panel edits none of its platforms: set_lod_limit first"), *VirtualPathOf(Asset->GetPathName())), true);
	}
	const FScopedTransaction Transaction(LOCTEXT("ClearLODLimit", "Clear LOD Limit"));
	const bool bCleared = Platform == NAME_None ? WriteSwitch(*Asset, GET_MEMBER_NAME_CHECKED(UDNA3Asset, bOverrideLODLimit), false)
		: RemovePerPlatform(*Asset, GET_MEMBER_NAME_CHECKED(UDNA3Asset, MinLOD), Platform) && RemovePerPlatform(*Asset, GET_MEMBER_NAME_CHECKED(UDNA3Asset, MaxLOD), Platform);
	if (!bCleared)
	{
		return Refuse(EDNA3ScriptStatus::InvalidArgument, FString::Printf(TEXT("%s: the details panel's handle refused the write"), *VirtualPathOf(Asset->GetPathName())), true);
	}
	return WrittenOf(*Asset);
}

FDNA3ScriptResult UDNA3EditorSubsystem::SetCookedContent(UDNA3Asset* Asset, FName Platform, EDNA3CookedContent CookedContent)
{
	using namespace UE::DNA3Editor::SettingsCalls;

	if (!IsInGameThread())
	{
		return OffTheGameThread();
	}
	FDNA3ScriptResult Refused = WritableOf(Asset);
	if (Refused.Status == EDNA3ScriptStatus::Ok)
	{
		Refused = PlatformRefusalOf(Platform);
	}
	if (Refused.Status != EDNA3ScriptStatus::Ok)
	{
		return Refused;
	}
	if (!StaticEnum<EDNA3CookedContent>()->IsValidEnumValue(static_cast<int64>(CookedContent)))
	{
		return Refuse(EDNA3ScriptStatus::InvalidArgument, TEXT("the cooked content is no enumerator"), true);
	}
	const FScopedTransaction Transaction(LOCTEXT("SetCookedContent", "Set Cooked Content"));
	if (!WritePerPlatform(*Asset, GET_MEMBER_NAME_CHECKED(UDNA3Asset, CookedContent), Platform, static_cast<int32>(CookedContent)))
	{
		return Refuse(EDNA3ScriptStatus::InvalidArgument, FString::Printf(TEXT("%s: the details panel's handle refused the write"), *VirtualPathOf(Asset->GetPathName())), true);
	}
	return WrittenOf(*Asset);
}

FDNA3SettingsResult UDNA3EditorSubsystem::GetProjectSettings(FName Platform)
{
	using namespace UE::DNA3Editor::SettingsCalls;

	FDNA3SettingsResult Read;
	if (!IsInGameThread())
	{
		Read.Result = OffTheGameThread();
		return Read;
	}
	Read.Result = PlatformRefusalOf(Platform);
	if (Read.Result.Status == EDNA3ScriptStatus::Ok)
	{
		Read.Settings = ProjectSettingsOf(Platform);
	}
	return Read;
}

FDNA3ScriptResult UDNA3EditorSubsystem::SetProjectResidency(FName Platform, EDNA3ResidencyPolicy ResidencyPolicy, EDNA3EvictionPolicy EvictionPolicy, EDNA3ReadAheadPolicy ReadAheadPolicy)
{
	using namespace UE::DNA3Editor::SettingsCalls;

	if (!IsInGameThread())
	{
		return OffTheGameThread();
	}
	FDNA3ScriptResult Refused = PlatformRefusalOf(Platform);
	if (Refused.Status == EDNA3ScriptStatus::Ok)
	{
		Refused = ResidencyRefusalOf(ResidencyPolicy, EvictionPolicy, ReadAheadPolicy);
	}
	if (Refused.Status != EDNA3ScriptStatus::Ok)
	{
		return Refused;
	}
	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	const FScopedTransaction Transaction(LOCTEXT("SetProjectResidency", "Set Project Residency"));
	if (!WritePerPlatform(*Settings, GET_MEMBER_NAME_CHECKED(URL5Settings, ResidencyPolicy), Platform, static_cast<int32>(ResidencyPolicy))
		|| !WritePerPlatform(*Settings, GET_MEMBER_NAME_CHECKED(URL5Settings, EvictionPolicy), Platform, static_cast<int32>(EvictionPolicy))
		|| !WritePerPlatform(*Settings, GET_MEMBER_NAME_CHECKED(URL5Settings, ReadAheadPolicy), Platform, static_cast<int32>(ReadAheadPolicy)))
	{
		return Refuse(EDNA3ScriptStatus::InvalidArgument, TEXT("the Project Settings panel's handle refused the write"), true);
	}
	SaveToDefaultConfig(*Settings, {GET_MEMBER_NAME_CHECKED(URL5Settings, ResidencyPolicy), GET_MEMBER_NAME_CHECKED(URL5Settings, EvictionPolicy), GET_MEMBER_NAME_CHECKED(URL5Settings, ReadAheadPolicy)});
	return FDNA3ScriptResult();
}

FDNA3ScriptResult UDNA3EditorSubsystem::SetProjectLODLimit(FName Platform, int32 MinLOD, int32 MaxLOD)
{
	using namespace UE::DNA3Editor::SettingsCalls;

	if (!IsInGameThread())
	{
		return OffTheGameThread();
	}
	FDNA3ScriptResult Refused = PlatformRefusalOf(Platform);
	// No rig: every LOD a rig can have; LODChoicesOf names 0 to 254 and 255 for a rig of the most LODs.
	if (Refused.Status == EDNA3ScriptStatus::Ok)
	{
		Refused = LODLimitRefusalOf(MinLOD, MaxLOD, UE::DNA3Editor::LODChoicesOf(FDNA3LODLimit().Max + 1u));
	}
	if (Refused.Status != EDNA3ScriptStatus::Ok)
	{
		return Refused;
	}
	URL5Settings* Settings = GetMutableDefault<URL5Settings>();
	const FScopedTransaction Transaction(LOCTEXT("SetProjectLODLimit", "Set Project LOD Limit"));
	if (!WritePerPlatform(*Settings, GET_MEMBER_NAME_CHECKED(URL5Settings, MinLOD), Platform, MinLOD)
		|| !WritePerPlatform(*Settings, GET_MEMBER_NAME_CHECKED(URL5Settings, MaxLOD), Platform, MaxLOD))
	{
		return Refuse(EDNA3ScriptStatus::InvalidArgument, TEXT("the Project Settings panel's handle refused the write"), true);
	}
	SaveToDefaultConfig(*Settings, {GET_MEMBER_NAME_CHECKED(URL5Settings, MinLOD), GET_MEMBER_NAME_CHECKED(URL5Settings, MaxLOD)});
	return FDNA3ScriptResult();
}

FDNA3SourceMetadata UDNA3EditorSubsystem::ReadFile(const FString& Filename, const UDNA3ImportOptions* Options)
{
	using namespace UE::DNA3Editor::SettingsCalls;

	FDNA3SourceMetadata Metadata;
	if (!IsInGameThread())
	{
		Metadata.Result = OffTheGameThread();
		return Metadata;
	}
	FCapturedLines Captured;
	const FDNA3ImportSource Source = UDNA3AssetFactory::ReadSource(Filename, &Captured);
	const FDNA3ImportDialogModel Model(Source, Options != nullptr ? *Options : *GetDefault<UDNA3ImportOptions>());
	Metadata.Result = VerdictOf(Source, Model);
	Metadata.ReadSeconds = Source.ReadSeconds;
	Metadata.ValidationSeconds = Source.ValidationSeconds;
	Metadata.RotationSequence = Model.GetRotationSequence();
	for (const FDNA3ImportDialogAsset& Listed : Model.GetAssets())
	{
		FDNA3SourceAsset& Asset = Metadata.Assets.AddDefaulted_GetRef();
		Asset.DatabaseId = Listed.DatabaseId;
		Asset.AssetId = Listed.AssetId;
		Asset.DatabaseName = Listed.DatabaseName;
		Asset.Name = Listed.Name;
		for (const FDNA3ImportDialogFragment& ListedFragment : Listed.Fragments)
		{
			FDNA3SourceFragment& Fragment = Asset.Fragments.AddDefaulted_GetRef();
			Fragment.FragmentId = ListedFragment.FragmentId;
			Fragment.Name = ListedFragment.Name;
			Fragment.NumLODs = ListedFragment.NumLODs;
			for (const FDNA3ImportDialogObjectType& ListedType : ListedFragment.ObjectTypes)
			{
				FDNA3SourceObjectType& ObjectType = Fragment.ObjectTypes.AddDefaulted_GetRef();
				ObjectType.Label = ListedType.Label;
				ObjectType.Num = ListedType.Num;
			}
		}
	}
	for (const FDNA3ImportDialogComposition& Listed : Model.GetCompositions())
	{
		FDNA3SourceComposition& Composition = Metadata.Compositions.AddDefaulted_GetRef();
		Composition.Id = FDNA3PersistentId(Listed.Id);
		Composition.Name = Listed.Name;
		for (const uint32 AssetId : Listed.AssetIds)
		{
			Composition.AssetIds.Add(AssetId);
		}
	}
	return Metadata;
}

UDNA3AsyncResult* UDNA3EditorSubsystem::Reimport(UDNA3Asset* Asset)
{
	using namespace UE::DNA3Editor::SettingsCalls;

	if (!IsInGameThread())
	{
		return nullptr;
	}
	UDNA3AsyncResult* Pending = NewObject<UDNA3AsyncResult>();
	FDNA3ScriptResult Writable = WritableOf(Asset);
	if (Writable.Status != EDNA3ScriptStatus::Ok)
	{
		Pending->Complete(MoveTemp(Writable));
		return Pending;
	}
	TArray<FString> Filenames;
	if (!GetMutableDefault<UDNA3AssetFactory>()->CanReimport(Asset, Filenames) || Filenames.IsEmpty())
	{
		Pending->Complete(Refuse(EDNA3ScriptStatus::InvalidArgument, FString::Printf(TEXT("%s records no .dna3 file it was imported from"), *VirtualPathOf(Asset->GetPathName())), true));
		return Pending;
	}
	if (!FPaths::FileExists(Filenames[0]))
	{
		Pending->Complete(Refuse(EDNA3ScriptStatus::FileNotRead, FString::Printf(TEXT("%s, the file %s records, is absent"), *Filenames[0], *VirtualPathOf(Asset->GetPathName())), false));
		return Pending;
	}
	if (Asset->GetImage().IsValid() && Asset->GetImage()->IsLocked())
	{
		Pending->Complete(Refuse(EDNA3ScriptStatus::ImageLocked, FString::Printf(TEXT("%s has its image locked: call again"), *VirtualPathOf(Asset->GetPathName())), false));
		return Pending;
	}
	FDNA3ScriptResult Result;
	// The Content Browser's reimport, automated: no file asked for, no notification, no dialog.
	if (FReimportManager::Instance()->Reimport(Asset, false, false, FString(), nullptr, INDEX_NONE, false, true))
	{
		Result.Assets.Add(Asset);
	}
	else
	{
		Result.Status = EDNA3ScriptStatus::ValidationRefused;
		Result.Message = FString::Printf(TEXT("the reimport of %s from %s was refused, its lines logged; validate_file names the findings"), *VirtualPathOf(Asset->GetPathName()), *Filenames[0]);
	}
	Pending->Complete(MoveTemp(Result));
	return Pending;
}

FDNA3ScriptResult UDNA3EditorSubsystem::PreflightCook(UDNA3Asset* Asset, FName Platform)
{
	using namespace UE::DNA3Editor::SettingsCalls;

	if (!IsInGameThread())
	{
		return OffTheGameThread();
	}
	FDNA3ScriptResult Ready = ReadinessOf(Asset, false);
	if (Ready.Status != EDNA3ScriptStatus::Ok)
	{
		return Ready;
	}
	const ITargetPlatform* Target = GetTargetPlatformManagerRef().FindTargetPlatform(Platform);
	if (Target == nullptr)
	{
		return Refuse(EDNA3ScriptStatus::UnknownPlatform, FString::Printf(TEXT("%s is no target platform the editor holds"), *Platform.ToString()), true);
	}
	FDNA3ScriptResult Result;
	Result.Message = Asset->PreflightCook(Target);
	Result.Status = Result.Message.IsEmpty() ? EDNA3ScriptStatus::Ok : EDNA3ScriptStatus::CookRefused;
	return Result;
}

#undef LOCTEXT_NAMESPACE
