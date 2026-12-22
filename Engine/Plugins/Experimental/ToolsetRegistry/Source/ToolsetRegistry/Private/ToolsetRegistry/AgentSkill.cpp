// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ToolsetRegistry/AgentSkill.h"

#if WITH_EDITOR
#include "AssetToolsModule.h"
#include "Containers/ArrayView.h"
#include "EditorAssetLibrary.h"
#include "Factories/BlueprintFactory.h"
#endif
#include "Internationalization/Regex.h"
#include "Misc/NamePermissionList.h"

#include "ToolsetRegistry/ClassDiscovery.h"
#include "ToolsetRegistry/Module.h"
#include "ToolsetRegistry/NamePatternFilter.h"
#include "ToolsetRegistry/RaiseScriptError.h"
#include "ToolsetRegistry/SoftObjectPathSafe.h"
#include "ToolsetRegistry/SoftObjectPathSafePrivate.h"
#include "ToolsetRegistry/ToolsetRegistrySettings.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(AgentSkill)

FAgentSkillDetails UAgentSkill::GetDetails() const
{
	FAgentSkillDetails SkillDetails;
	SkillDetails.Instructions = GeneratePrompt(Instructions);
	return SkillDetails;
}

namespace UE::ToolsetRegistry
{
	namespace Private
	{
		TOptional<TArray<FAgentSkillSnapshot>> SkillSnapshot;

		TFunction<void()> PublishSkillSnapshotNow;

		FAgentSkillFileWriter SkillFileWriter;

		/** The view is invalidated by any publication or removal, so it must not be held across code that can cause either. */
		TConstArrayView<FAgentSkillSnapshot> GetPublishedSnapshots()
		{
			check(IsInGameThread());
			// A request that arrives before the first publication waits for it instead of reporting no skills.
			if (!SkillSnapshot.IsSet() && PublishSkillSnapshotNow)
			{
				PublishSkillSnapshotNow();
			}

			if (!SkillSnapshot.IsSet())
			{
				return {};
			}

			return SkillSnapshot.GetValue();
		}
	}

	void ReplaceAgentSkillSnapshot(TArray<FAgentSkillSnapshot> Records)
	{
		check(IsInGameThread());
		Records.RemoveAll([](const FAgentSkillSnapshot& Record)
		{
			return !Record.Id.StartsWith(TEXT("skill://"), ESearchCase::CaseSensitive) || Record.Description.IsEmpty();
		});

		// The reflected result maps ignore key case, so they cannot hold case variants of one ID.
		TMap<FString, int32> IdCounts;
		for (const FAgentSkillSnapshot& Record : Records)
		{
			++IdCounts.FindOrAdd(Record.Id);
		}

		Records.RemoveAll([&IdCounts](const FAgentSkillSnapshot& Record) { return IdCounts.FindChecked(Record.Id) > 1; });
		Private::SkillSnapshot = MoveTemp(Records);
	}

	void RemoveAgentSkillSnapshotRecords(FStringView IdPrefix)
	{
		check(IsInGameThread());
		if (Private::SkillSnapshot.IsSet())
		{
			Private::SkillSnapshot->RemoveAll([IdPrefix](const FAgentSkillSnapshot& Record) { return FStringView(Record.Id).StartsWith(IdPrefix, ESearchCase::CaseSensitive); });
		}
	}

	void RemoveAgentSkillSnapshot()
	{
		check(IsInGameThread());
		Private::SkillSnapshot.Reset();
	}

	void SetAgentSkillSnapshotPublisher(TFunction<void()> PublishNow)
	{
		check(IsInGameThread());
		Private::PublishSkillSnapshotNow = MoveTemp(PublishNow);
	}

	void PublishAgentSkillSnapshotNow()
	{
		check(IsInGameThread());
		if (Private::PublishSkillSnapshotNow)
		{
			Private::PublishSkillSnapshotNow();
		}
	}

	void SetAgentSkillFileWriter(FAgentSkillFileWriter Writer)
	{
		check(IsInGameThread());
		Private::SkillFileWriter = MoveTemp(Writer);
	}

#if WITH_DEV_AUTOMATION_TESTS
	// The publisher is set aside so a read inside the scope cannot pull in the real published set.
	FScopedAgentSkillSnapshotRestore::FScopedAgentSkillSnapshotRestore()
		: Records(Private::SkillSnapshot)
		, Publisher(MoveTemp(Private::PublishSkillSnapshotNow))
	{
		check(IsInGameThread());
		Private::PublishSkillSnapshotNow = nullptr;
	}

	FScopedAgentSkillSnapshotRestore::~FScopedAgentSkillSnapshotRestore()
	{
		check(IsInGameThread());
		Private::SkillSnapshot = MoveTemp(Records);
		Private::PublishSkillSnapshotNow = MoveTemp(Publisher);
	}

	void FScopedAgentSkillSnapshotRestore::Clear()
	{
		check(IsInGameThread());
		Private::SkillSnapshot.Reset();
	}
#endif
}

FPathPermissionList UAgentSkillToolset::SkillPathPermissions;
FPathPermissionList UAgentSkillToolset::SkillWritePathPermissions;

const FPathPermissionList& UAgentSkillToolset::GetSkillPathPermissionList()
{
	return SkillPathPermissions;
}

FPathPermissionList& UAgentSkillToolset::SetSkillPathPermissionList()
{
	return SkillPathPermissions;
}

const FPathPermissionList& UAgentSkillToolset::GetSkillWritePathPermissionList()
{
	return SkillWritePathPermissions;
}

FPathPermissionList& UAgentSkillToolset::SetSkillWritePathPermissionList()
{
	return SkillWritePathPermissions;
}

TMap<FString, FString> UAgentSkillToolset::ListSkills()
{
	const UToolsetRegistrySettings* Settings = GetDefault<UToolsetRegistrySettings>();
	const TArray<FRegexPattern> BlockPatterns =
		UE::ToolsetRegistry::Internal::CompilePatterns(Settings->AgentSkillBlockedNames);
	const TArray<FRegexPattern> AllowPatterns =
		UE::ToolsetRegistry::Internal::CompilePatterns(Settings->AgentSkillAllowedNames);

	TMap<FString, FString> Summaries;
	TArray<FSoftClassPath> DerivedClasses = UE::ToolsetRegistry::GetDerivedClasses(UAgentSkill::StaticClass());

	for (const auto& DerivedClass : DerivedClasses)
	{
		// Filtered before loading, so a skill the filters hide neither loads nor fails the listing during a save.
		if (!SkillPathPermissions.PassesStartsWithFilter(DerivedClass.ToString())
			|| !UE::ToolsetRegistry::Internal::IsNameAllowed(DerivedClass.ToString(), BlockPatterns, AllowPatterns))
		{
			continue;
		}
		TValueOrError<UObject*, FString> Resolved = UE::ToolsetRegistry::TryLoadSafe(DerivedClass);
		if (Resolved.HasError())
		{
			UE::ToolsetRegistry::RaiseScriptError(Resolved.StealError());
			return TMap<FString, FString>();
		}
		UClass* AgentSkillClass = Cast<UClass>(Resolved.GetValue());
		if (!AgentSkillClass || !AgentSkillClass->IsChildOf<UAgentSkill>())
		{
			UE_LOGF(LogToolsetRegistry, Warning,
				"Unable to load agent skill: %ls", *DerivedClass.ToString());
			continue;
		}
		const FString SkillPath = AgentSkillClass->GetPathName();
		if (!SkillPathPermissions.PassesStartsWithFilter(SkillPath)
			|| !UE::ToolsetRegistry::Internal::IsNameAllowed(SkillPath, BlockPatterns, AllowPatterns))
		{
			continue;
		}
		UAgentSkill* AgentSkill = Cast<UAgentSkill>(AgentSkillClass->GetDefaultObject());
		if (AgentSkill && !AgentSkill->Description.IsEmpty())
		{
			Summaries.Add(SkillPath, AgentSkill->Description);
		}
	}

	for (const UE::ToolsetRegistry::FAgentSkillSnapshot& Snapshot : UE::ToolsetRegistry::Private::GetPublishedSnapshots())
	{
		if (SkillPathPermissions.PassesStartsWithFilter(Snapshot.Id)
			&& UE::ToolsetRegistry::Internal::IsNameAllowed(Snapshot.Id, BlockPatterns, AllowPatterns))
		{
			Summaries.Add(Snapshot.Id, Snapshot.Description);
		}
	}

	return Summaries;
}

TMap<FString, FAgentSkillDetails> UAgentSkillToolset::GetSkills(const TArray<FString>& SkillPaths)
{
	const UToolsetRegistrySettings* Settings = GetDefault<UToolsetRegistrySettings>();
	const TArray<FRegexPattern> BlockPatterns =
		UE::ToolsetRegistry::Internal::CompilePatterns(Settings->AgentSkillBlockedNames);
	const TArray<FRegexPattern> AllowPatterns =
		UE::ToolsetRegistry::Internal::CompilePatterns(Settings->AgentSkillAllowedNames);

	TMap<FString, FAgentSkillDetails> Skills;
	TArray<const FString*> PublishedPaths;

	for (const auto& SkillPath : SkillPaths)
	{
		if (!SkillPathPermissions.PassesStartsWithFilter(SkillPath)
			|| !UE::ToolsetRegistry::Internal::IsNameAllowed(SkillPath, BlockPatterns, AllowPatterns))
		{
			continue;
		}
		// Unknown URIs must never reach class loading, including malformed/case-variant requests.
		if (SkillPath.Contains(TEXT("://")))
		{
			PublishedPaths.Add(&SkillPath);
			continue;
		}
		TValueOrError<UObject*, FString> Resolved = UE::ToolsetRegistry::TryLoadSafe(SkillPath);
		if (Resolved.HasError())
		{
			UE::ToolsetRegistry::RaiseScriptError(Resolved.StealError());
			return TMap<FString, FAgentSkillDetails>();
		}
		UClass* AgentSkillClass = Cast<UClass>(Resolved.GetValue());
		if (AgentSkillClass)
		{
			// Redirectors and short names must not bypass permissions on the resolved class.
			const FString ResolvedPath = AgentSkillClass->GetPathName();
			if (!SkillPathPermissions.PassesStartsWithFilter(ResolvedPath)
				|| !UE::ToolsetRegistry::Internal::IsNameAllowed(ResolvedPath, BlockPatterns, AllowPatterns))
			{
				continue;
			}
			UAgentSkill* AgentSkill = Cast<UAgentSkill>(AgentSkillClass->GetDefaultObject());
			if (AgentSkill)
			{
				Skills.Add(SkillPath, AgentSkill->GetDetails());
			}
		}
	}

	// Published skills are read last: the prompt code of a class-backed skill above can withdraw published records.
	if (!PublishedPaths.IsEmpty())
	{
		const TConstArrayView<UE::ToolsetRegistry::FAgentSkillSnapshot> Snapshots = UE::ToolsetRegistry::Private::GetPublishedSnapshots();
		for (const FString* SkillPath : PublishedPaths)
		{
			if (const UE::ToolsetRegistry::FAgentSkillSnapshot* Snapshot = Snapshots.FindByPredicate(
				[SkillPath](const UE::ToolsetRegistry::FAgentSkillSnapshot& Record) { return Record.Id.Equals(*SkillPath, ESearchCase::CaseSensitive); }))
			{
				FAgentSkillDetails Details;
				Details.Instructions = Snapshot->Instructions;
				Skills.Add(*SkillPath, MoveTemp(Details));
			}
		}
	}

	return Skills;
}

FString UAgentSkillToolset::CreateSkill(
	const FString& FolderPath, const FString& AssetName, const FString& Description,
	const FAgentSkillDetails& Details)
{
#if WITH_EDITOR
	if (AssetName.IsEmpty())
	{
		UE::ToolsetRegistry::RaiseScriptError(
			FString(TEXT("Cannot create a skill with no name.")));
		return FString();
	}

	if (FolderPath.Contains(TEXT("://")))
	{
		FString Error = FString::Printf(TEXT("%s cannot be written: no writer of file-backed skills is registered."), *FolderPath);
		FString SkillId;
		if (UE::ToolsetRegistry::Private::SkillFileWriter.Create)
		{
			SkillId = UE::ToolsetRegistry::Private::SkillFileWriter.Create(FolderPath, AssetName, Description, Details.Instructions, Error);
		}

		if (SkillId.IsEmpty())
		{
			UE::ToolsetRegistry::RaiseScriptError(Error);
		}

		return SkillId;
	}

	if (FolderPath.IsEmpty() || FolderPath[0] != '/')
	{
		UE::ToolsetRegistry::RaiseScriptError(
			FString::Printf(TEXT("%s is not a valid folder path."), *FolderPath));
		return FString();
	}
	
	UBlueprintFactory* BlueprintFactory = NewObject<UBlueprintFactory>();
	BlueprintFactory->ParentClass = UAgentSkill::StaticClass();

	IAssetTools& AssetTools = FAssetToolsModule::GetModule().Get();
	UBlueprint* SkillBlueprint = Cast<UBlueprint>(AssetTools.CreateAsset(
		AssetName, FolderPath, UBlueprint::StaticClass(), BlueprintFactory));

	if (!SkillBlueprint)
	{
		UE::ToolsetRegistry::RaiseScriptError(
			FString::Printf(TEXT("Unable to create AgentSkill Blueprint %s in %s."),
				*AssetName, *FolderPath));
		return FString();
	}

	UClass* AgentSkillClass = SkillBlueprint->GeneratedClass;
	FString AgentClassPath = AgentSkillClass->GetPathName();
	if (!UpdateSkill(AgentClassPath, Description, Details))
	{
		UEditorAssetLibrary::DeleteLoadedAssets({ SkillBlueprint });
		// No need for an error as it will be populated by UpdateSkill.
		return FString();
	}

	return AgentClassPath;
#else
	ensureMsgf(false, TEXT("CreateSkill is editor-only; cooked builds load pre-baked skills."));
	return FString();
#endif
}

bool UAgentSkillToolset::UpdateSkill(
	const FString& SkillPath, TOptional<FString> Description, TOptional<FAgentSkillDetails> Details)
{
#if WITH_EDITOR
	// As in GetSkills, a URI must never reach class loading.
	if (SkillPath.Contains(TEXT("://")))
	{
		FString Error = FString::Printf(TEXT("%s cannot be written: no writer of file-backed skills is registered."), *SkillPath);
		TOptional<FString> Instructions;
		if (Details.IsSet())
		{
			Instructions = Details->Instructions;
		}

		const bool bUpdated = UE::ToolsetRegistry::Private::SkillFileWriter.Update
			&& UE::ToolsetRegistry::Private::SkillFileWriter.Update(SkillPath, Description, Instructions, Error);
		if (!bUpdated)
		{
			UE::ToolsetRegistry::RaiseScriptError(Error);
		}

		return bUpdated;
	}

	UClass* AgentSkillClass = LoadObject<UClass>(nullptr, SkillPath);
	if (!AgentSkillClass)
	{
		UE::ToolsetRegistry::RaiseScriptError(
			FString::Printf(TEXT("%s is not an AgentSkill asset."), *SkillPath));
		return false;
	}

	UAgentSkill* AgentSkill = Cast<UAgentSkill>(AgentSkillClass->GetDefaultObject());
	if (!AgentSkill)
	{
		UE::ToolsetRegistry::RaiseScriptError(
			FString::Printf(TEXT("%s is not an AgentSkill asset."), *SkillPath));
		return false;
	}

	// Native C++ classes and transient classes (e.g. Python-generated UClasses) have no
	// saveable asset backing. Mutating the CDO would appear to succeed but the change would
	// be lost the next time the source module is reloaded or the editor restarts. Only
	// Blueprint-asset-backed skills can be edited through this tool.
	if (AgentSkillClass->HasAnyClassFlags(CLASS_Native)
		|| AgentSkillClass->HasAnyFlags(RF_Transient))
	{
		UE::ToolsetRegistry::RaiseScriptError(
			FString::Printf(TEXT("%s cannot be updated through this tool because it is not backed by a saveable asset. Edit the source script or code that defines it."), *SkillPath));
		return false;
	}

	AgentSkill->Modify();
	if (Description.IsSet())
	{
		AgentSkill->Description = Description.GetValue();
	}
	if (Details.IsSet())
	{
		AgentSkill->Instructions = Details->Instructions;
	}
	AgentSkillClass->GetPackage()->MarkPackageDirty();
	return true;
#else
	ensureMsgf(false, TEXT("UpdateSkill is editor-only; cooked builds load pre-baked skills."));
	return false;
#endif
}
