// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "GameplayCueToolset.h"

#include "AbilitySystemGlobals.h"
#include "AssetRegistry/ARFilter.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Editor.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Factories/BlueprintFactory.h"
#include "GameplayAbilitiesEditorModule.h"
#include "GameplayAbilitiesModule.h"
#include "GameplayCueManager.h"
#include "GameplayCueNotify_Actor.h"
#include "GameplayCueNotify_Static.h"
#include "GameplayCueSet.h"
#include "GameplayTagsEditorModule.h"
#include "GameplayTagsManager.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Misc/PackageName.h"
#include "Misc/ScopedSlowTask.h"
#include "Modules/ModuleManager.h"
#include "Selection.h"
#include "UObject/CoreRedirects.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"
#include "UObject/UnrealType.h"
#include "ToolsetRegistry/AssetHelpers.h"
#include "ToolsetRegistry/ObjectAccess.h"
#include "ToolsetRegistry/ToolsetLibrary.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(GameplayCueToolset)

namespace
{
	static const FString GameplayCueRootTag = TEXT("GameplayCue");

	// A caller's tag string as a name, or NAME_None if it is too long to be one: making that FName asserts.
	FName MakeTagName(const FString& Tag)
	{
		return Tag.Len() < NAME_SIZE ? FName(*Tag) : NAME_None;
	}

	TArray<FString> CollectDescendantTagNames(const TSharedPtr<FGameplayTagNode>& ParentNode)
	{
		TArray<FString> TagNames;
		TArray<TSharedPtr<FGameplayTagNode>> Queue = ParentNode->GetChildTagNodes();
		while (Queue.Num() > 0)
		{
			TSharedPtr<FGameplayTagNode> Node = Queue.Pop(EAllowShrinking::No);
			if (Node.IsValid())
			{
				TagNames.Add(Node->GetCompleteTagName().ToString());
				Queue.Append(Node->GetChildTagNodes());
			}
		}
		return TagNames;
	}

	// Raises and returns null if the ability system has not started and cannot be started now.
	UGameplayCueManager* GetCueManager()
	{
		// The first use of the ability system loads its globals class and the cue manager. Later uses only read them.
		if (!IGameplayAbilitiesModule::Get().IsAbilitySystemGlobalsAvailable() && !UE::IsFindObjectAllowed())
		{
			UKismetSystemLibrary::RaiseScriptError(
				UE::ToolsetRegistry::MakeUnsafeReadError(TEXT("The gameplay cue manager"), TEXT("loaded")));
			return nullptr;
		}
		return UAbilitySystemGlobals::Get().GetGameplayCueManager();
	}

	// The cue manager's editor cue set indexes the notifies in the project's gameplay cue notify
	// paths. Raises and returns null if the manager is not available or has not built it.
	const UGameplayCueSet* GetEditorCueSet()
	{
		UGameplayCueManager* Manager = GetCueManager();
		if (!Manager)
		{
			return nullptr;
		}
		const UGameplayCueSet* CueSet = Manager->GetEditorCueSet();
		if (!CueSet)
		{
			UKismetSystemLibrary::RaiseScriptError(TEXT("The gameplay cue editor library is not initialized."));
		}
		return CueSet;
	}

	// The set's tag map redirects a tag without a notify to its parent's notify, so look the
	// notify up by exact tag instead.
	const FGameplayCueNotifyData* FindNotifyForTag(const UGameplayCueSet& CueSet, const FGameplayTag& Tag)
	{
		return CueSet.GameplayCueData.FindByPredicate([&Tag](const FGameplayCueNotifyData& Data)
		{
			return Data.GameplayCueTag == Tag;
		});
	}

	// Whether a Blueprint can handle gameplay cue events, from its parent class tag so it need not be loaded.
	bool IsCueEventHandlerBlueprint(const FAssetData& AssetData, const TSet<FTopLevelAssetPath>& HandlerClassPaths)
	{
		const FString ParentClassTag = AssetData.GetTagValueRef<FString>(FBlueprintTags::ParentClassPath);
		if (ParentClassTag.IsEmpty())
		{
			return false;
		}

		// The tag keeps the parent's path from when the Blueprint was saved, so follow class redirects as the asset registry does
		const FCoreRedirectObjectName ParentClassName = FCoreRedirects::GetRedirectedName(ECoreRedirectFlags::Type_Class,
			FCoreRedirectObjectName(FPackageName::ExportTextPathToObjectPath(ParentClassTag)));
		return HandlerClassPaths.Contains(FTopLevelAssetPath(ParentClassName.ToString()));
	}

	// The path GetCueEventHandlers reports for the class that declares an event function: its Blueprint's object path,
	// or the class path of a native class.
	FString GetCueEventDeclarerPath(const UFunction& Function)
	{
		const UClass* DeclaringClass = Function.GetOwnerClass();
		if (const UBlueprint* Blueprint = UBlueprint::GetBlueprintFromClass(DeclaringClass))
		{
			return Blueprint->GetPathName();
		}
		return DeclaringClass->GetPathName();
	}

	// Credits each cue tag an event function of Class is named for to the class that declares the function.
	void AddCueEventHandlers(const UClass& Class, EFieldIteratorFlags::SuperClassFlags SuperClassFlags,
		const TMultiMap<FName, FName>& CueTagsByEventName, TMap<FName, TArray<FString>>& HandlersByTag)
	{
		// Iterated rather than looked up by name per tag: UClass::FindFunctionByName caches its misses
		TArray<FName, TInlineAllocator<2>> TagNames;
		for (TFieldIterator<UFunction> FunctionIt(&Class, SuperClassFlags); FunctionIt; ++FunctionIt)
		{
			TagNames.Reset();
			CueTagsByEventName.MultiFind(FunctionIt->GetFName(), TagNames);
			for (const FName TagName : TagNames)
			{
				HandlersByTag.FindOrAdd(TagName).AddUnique(GetCueEventDeclarerPath(**FunctionIt));
			}
		}
	}

	// Maps each of CueTags to the sorted paths of the classes that handle it through a gameplay cue event, each listed
	// once as the class that declares the event function: Blueprints under SearchPath, found as the Gameplay Cue Editor's
	// event search finds them (SGameplayCueEditor::BuildEventMap) and counting Blueprints that haven't been saved yet,
	// the Blueprints or native classes they inherit an event from, and native classes deriving from a registered class.
	// Events are looked up as IGameplayCueInterface::HandleGameplayCue looks them up: a function, own or inherited, named
	// after the tag or after the tag with '.' replaced by '_'. Returns false, having raised, if the search is cancelled
	// or cannot load Blueprints now.
	bool FindCueEventHandlers(TConstArrayView<FString> CueTags, const FString& SearchPath, TMap<FName, TArray<FString>>& OutHandlersByTag)
	{
		OutHandlersByTag.Reset();

		TArray<UClass*> HandlerBaseClasses;
		IGameplayAbilitiesEditorModule::Get().GetGameplayCueInterfaceClassesDelegate().ExecuteIfBound(HandlerBaseClasses);
		HandlerBaseClasses.Remove(nullptr);
		if (HandlerBaseClasses.IsEmpty())
		{
			return true;
		}

		// The search finds and loads Blueprints, which is fatal during a package save or the object hash lock.
		if (!UE::IsFindObjectAllowed())
		{
			UKismetSystemLibrary::RaiseScriptError(
				UE::ToolsetRegistry::MakeUnsafeReadError(TEXT("Gameplay cue event handlers"), TEXT("searched for")));
			return false;
		}

		// Maps each possible event function name to its cue tags: tags such as "A.B_C" and "A.B.C" share a '_' form, and
		// HandleGameplayCue calls that function for either. The '_' form is added to the name table rather than found in
		// it, since a Blueprint loaded below can be the first to use it.
		TMultiMap<FName, FName> CueTagsByEventName;
		for (const FString& Tag : CueTags)
		{
			const FName TagName(*Tag);
			CueTagsByEventName.AddUnique(TagName, TagName);
			CueTagsByEventName.AddUnique(FName(*Tag.Replace(TEXT("."), TEXT("_"))), TagName);
		}

		// Native classes need no Blueprint deriving from them to handle events, and are all loaded
		TSet<const UClass*> NativeHandlerClasses;
		for (UClass* BaseClass : HandlerBaseClasses)
		{
			TArray<UClass*> DerivedClasses;
			GetDerivedClasses(BaseClass, DerivedClasses);
			DerivedClasses.Add(BaseClass);
			for (const UClass* Class : DerivedClasses)
			{
				if (Class->HasAnyClassFlags(CLASS_Native))
				{
					NativeHandlerClasses.Add(Class);
				}
			}
		}
		for (const UClass* NativeClass : NativeHandlerClasses)
		{
			AddCueEventHandlers(*NativeClass, EFieldIteratorFlags::ExcludeSuper, CueTagsByEventName, OutHandlersByTag);
		}

		FString PackagePath = SearchPath;
		PackagePath.RemoveFromEnd(TEXT("/"));

		// The class hierarchy can run through Blueprints outside SearchPath, so wait for the whole initial scan
		IAssetRegistry& AssetRegistry = IAssetRegistry::GetChecked();
		if (AssetRegistry.IsLoadingAssets())
		{
			AssetRegistry.WaitForCompletion();
		}

		TArray<FTopLevelAssetPath> BaseClassPaths;
		for (const UClass* BaseClass : HandlerBaseClasses)
		{
			BaseClassPaths.Add(BaseClass->GetClassPathName());
		}
		TSet<FTopLevelAssetPath> HandlerClassPaths(BaseClassPaths);
		AssetRegistry.GetDerivedClassNames(BaseClassPaths, TSet<FTopLevelAssetPath>(), HandlerClassPaths);

		FARFilter Filter;
		Filter.ClassPaths.Add(UBlueprint::StaticClass()->GetClassPathName());
		Filter.bRecursiveClasses = true;
		Filter.PackagePaths.Add(FName(*PackagePath));
		Filter.bRecursivePaths = true;
		TArray<FAssetData> Blueprints;
		AssetRegistry.GetAssets(Filter, Blueprints);
		Blueprints.RemoveAll([&HandlerClassPaths](const FAssetData& AssetData)
		{
			return !IsCueEventHandlerBlueprint(AssetData, HandlerClassPaths);
		});

		// Loading the Blueprints can take a while in a large project, as in BuildEventMap
		FScopedSlowTask SlowTask(static_cast<float>(Blueprints.Num()),
			NSLOCTEXT("GameplayCueToolset", "FindCueEventHandlers", "Searching Blueprints for gameplay cue events"));
		SlowTask.MakeDialogDelayed(1.0f, /*bShowCancelButton=*/ true);

		for (const FAssetData& AssetData : Blueprints)
		{
			// A partial result would read as complete, so a cancelled search returns nothing
			if (SlowTask.ShouldCancel())
			{
				OutHandlersByTag.Reset();
				UKismetSystemLibrary::RaiseScriptError(TEXT("The search for gameplay cue event handlers was cancelled."));
				return false;
			}
			SlowTask.EnterProgressFrame(1.0f);

			const UBlueprint* Blueprint = Cast<UBlueprint>(AssetData.GetAsset());
			const UClass* BlueprintClass = Blueprint ? Blueprint->GeneratedClass.Get() : nullptr;
			if (BlueprintClass)
			{
				AddCueEventHandlers(*BlueprintClass, EFieldIteratorFlags::IncludeSuper, CueTagsByEventName, OutHandlersByTag);
			}
		}

		for (TPair<FName, TArray<FString>>& Handlers : OutHandlersByTag)
		{
			Handlers.Value.Sort();
		}
		return true;
	}

	const TCHAR* const CueEventHandlerSearchPath = TEXT("/Game/");
}

TArray<FString> UGameplayCueToolset::ListCues(const FString& ParentTag)
{
	UGameplayTagsManager& TagManager = UGameplayTagsManager::Get();

	const FString& RootName = ParentTag.IsEmpty() ? GameplayCueRootTag : ParentTag;
	TSharedPtr<FGameplayTagNode> RootNode = TagManager.FindTagNode(MakeTagName(RootName));

	if (!RootNode.IsValid())
	{
		if (!ParentTag.IsEmpty())
		{
			UKismetSystemLibrary::RaiseScriptError(
				FString::Printf(TEXT("Gameplay tag '%s' does not exist."), *ParentTag));
		}
		return {};
	}

	TArray<FString> TagNames = CollectDescendantTagNames(RootNode);
	TagNames.Sort();
	return TagNames;
}

FGameplayCueInfo UGameplayCueToolset::GetCueInfo(const FString& CueTag)
{
	UGameplayTagsManager& TagManager = UGameplayTagsManager::Get();
	if (!TagManager.FindTagNode(MakeTagName(CueTag)).IsValid())
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("Gameplay cue tag '%s' does not exist."), *CueTag));
		return FGameplayCueInfo();
	}

	const UGameplayCueSet* CueSet = GetEditorCueSet();
	if (!CueSet)
	{
		return FGameplayCueInfo();
	}

	FGameplayCueInfo Info;
	Info.Tag = CueTag;
	if (const FGameplayCueNotifyData* Notify = FindNotifyForTag(*CueSet, FGameplayTag::RequestGameplayTag(MakeTagName(CueTag))))
	{
		// The set holds the notify's generated class; the asset path is the same without the "_C" suffix.
		Info.NotifyAssetPath = Notify->GameplayCueNotifyObj.ToString();
		Info.NotifyAssetPath.RemoveFromEnd(TEXT("_C"));
	}
	return Info;
}

bool UGameplayCueToolset::ExecuteCueOnSelectedActor(
	const FString& CueTag, float NormalizedMagnitude, FVector Location, FVector Normal)
{
	if (!GEditor)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Editor not found."));
		return false;
	}

	AActor* TargetActor = nullptr;
	for (FSelectionIterator Iter(*GEditor->GetSelectedActors()); Iter; ++Iter)
	{
		if (AActor* Actor = Cast<AActor>(*Iter))
		{
			TargetActor = Actor;
			break;
		}
	}

	if (!TargetActor)
	{
		UKismetSystemLibrary::RaiseScriptError(
			TEXT("No actor selected. Select an actor in the editor before executing the cue."));
		return false;
	}

	const FGameplayTag Tag =
		UGameplayTagsManager::Get().RequestGameplayTag(MakeTagName(CueTag), false);
	if (!Tag.IsValid())
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("Gameplay cue tag '%s' does not exist."), *CueTag));
		return false;
	}

	FGameplayCueParameters Params;
	Params.NormalizedMagnitude = NormalizedMagnitude;
	Params.Location = Location;
	Params.Normal = Normal;

	UGameplayCueManager::ExecuteGameplayCue_NonReplicated(TargetActor, Tag, Params);
	return true;
}

FString UGameplayCueToolset::CreateCueNotifyAsset(
	const FString& CueTag, const FString& PackagePath,
	const FString& AssetName, bool bIsActor)
{
	if (CueTag.IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("CueTag cannot be empty."));
		return FString();
	}
	if (PackagePath.IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("PackagePath cannot be empty."));
		return FString();
	}
	if (AssetName.IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("AssetName cannot be empty."));
		return FString();
	}

	const FGameplayTag Tag =
		UGameplayTagsManager::Get().RequestGameplayTag(MakeTagName(CueTag), false);
	if (!Tag.IsValid())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("Gameplay cue tag '%s' does not exist. Add it first with AddCueTag."), *CueTag));
		return FString();
	}

	if (!UToolsetLibrary::ValidateAssetPath(PackagePath))
	{
		return FString();
	}

	// The cue manager only registers notifies in its valid cue paths, and otherwise asks the user
	// about it in a dialog, which the guard suppresses.
	UGameplayCueManager* CueManager = GetCueManager();
	if (!CueManager)
	{
		return FString();
	}
	bool bInValidCuePath = false;
	{
		UE::FUnattendedScriptScope NoDialogGuard;
		bInValidCuePath = CueManager->VerifyNotifyAssetIsInValidPath(PackagePath / AssetName);
	}
	if (!bInValidCuePath)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("'%s' is not in a gameplay cue notify path, so a notify created there would not be registered."),
			*PackagePath));
		return FString();
	}

	// The cue set keeps one notify per tag and skips any later one, so a second notify would never be routed.
	const UGameplayCueSet* CueSet = GetEditorCueSet();
	if (!CueSet)
	{
		return FString();
	}
	if (const FGameplayCueNotifyData* ExistingNotify = FindNotifyForTag(*CueSet, Tag))
	{
		FString ExistingPath = ExistingNotify->GameplayCueNotifyObj.ToString();
		ExistingPath.RemoveFromEnd(TEXT("_C"));
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("Gameplay cue tag '%s' already has a notify: %s."), *CueTag, *ExistingPath));
		return FString();
	}

	UBlueprintFactory* Factory = NewObject<UBlueprintFactory>();
	Factory->ParentClass = bIsActor
		? AGameplayCueNotify_Actor::StaticClass()
		: UGameplayCueNotify_Static::StaticClass();

	UBlueprint* NewBP = Cast<UBlueprint>(
		UE::ToolsetRegistry::CreateAsset(PackagePath, AssetName, UBlueprint::StaticClass(), Factory));
	if (!NewBP)
	{
		return FString();
	}
	if (!NewBP->GeneratedClass || !NewBP->GeneratedClass->GetDefaultObject())
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("Failed to create GameplayCueNotify Blueprint '%s'."), *AssetName));
		return FString();
	}

	if (!bIsActor)
	{
		UGameplayCueNotify_Static* CDO = Cast<UGameplayCueNotify_Static>(NewBP->GeneratedClass->GetDefaultObject());
		CDO->GameplayCueTag = Tag;
		CDO->GameplayCueName = Tag.GetTagName();
	}
	else
	{
		AGameplayCueNotify_Actor* CDO = Cast<AGameplayCueNotify_Actor>(NewBP->GeneratedClass->GetDefaultObject());
		CDO->GameplayCueTag = Tag;
		CDO->GameplayCueName = Tag.GetTagName();
	}

	NewBP->MarkPackageDirty();

	// The cue manager registered the notify when the Blueprint was created, before the cue tag was
	// set above, so replace that registration.
	CueManager->HandleAssetDeleted(NewBP);
	CueManager->HandleAssetAdded(NewBP);
	return NewBP->GetPathName();
}

bool UGameplayCueToolset::AddCueTag(const FString& CueTag, const FString& Comment)
{
	if (CueTag.IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("CueTag cannot be empty."));
		return false;
	}

	if (!CueTag.StartsWith(GameplayCueRootTag + TEXT(".")))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("Gameplay cue tags must begin with '%s.' (got '%s')."),
			*GameplayCueRootTag, *CueTag));
		return false;
	}

	// The tag becomes a name when it is added, and making a name that long asserts
	if (MakeTagName(CueTag).IsNone())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(
			TEXT("Gameplay cue tag is too long (%d characters; a tag must be shorter than %d)."), CueTag.Len(), NAME_SIZE));
		return false;
	}

	IGameplayTagsEditorModule& EditorModule =
		FModuleManager::LoadModuleChecked<IGameplayTagsEditorModule>("GameplayTagsEditor");

	const bool bSuccess = EditorModule.AddNewGameplayTagToINI(CueTag, Comment, NAME_None);
	if (!bSuccess)
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("Failed to add gameplay cue tag '%s'."), *CueTag));
	}
	return bSuccess;
}

bool UGameplayCueToolset::RemoveCueTag(const FString& CueTag)
{
	UGameplayTagsManager& TagManager = UGameplayTagsManager::Get();
	TSharedPtr<FGameplayTagNode> TagNode = TagManager.FindTagNode(MakeTagName(CueTag));

	if (!TagNode.IsValid())
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("Gameplay cue tag '%s' does not exist."), *CueTag));
		return false;
	}

	IGameplayTagsEditorModule& EditorModule =
		FModuleManager::LoadModuleChecked<IGameplayTagsEditorModule>("GameplayTagsEditor");

	const bool bSuccess = EditorModule.DeleteTagFromINI(TagNode);
	if (!bSuccess)
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("Failed to remove gameplay cue tag '%s'."), *CueTag));
	}
	return bSuccess;
}

TArray<FString> UGameplayCueToolset::FindCueTagsWithoutNotifies()
{
	TArray<FString> AllCueTags = ListCues(FString());
	if (AllCueTags.IsEmpty())
	{
		return {};
	}

	const UGameplayCueSet* CueSet = GetEditorCueSet();
	if (!CueSet)
	{
		return {};
	}

	TSet<FName> TagsWithNotifies;
	TagsWithNotifies.Reserve(CueSet->GameplayCueData.Num());
	for (const FGameplayCueNotifyData& Notify : CueSet->GameplayCueData)
	{
		if (Notify.GameplayCueTag.IsValid())
		{
			TagsWithNotifies.Add(Notify.GameplayCueTag.GetTagName());
		}
	}

	// ListCues returns sorted tags, so filtering in order keeps the result sorted. A find-only lookup
	// doesn't add names to the name table, and a name that doesn't exist can't be in the set.
	AllCueTags.RemoveAll([&TagsWithNotifies](const FString& Tag)
	{
		return TagsWithNotifies.Contains(FName(*Tag, FNAME_Find));
	});
	return AllCueTags;
}

TArray<FString> UGameplayCueToolset::GetCueEventHandlers(const FString& CueTag)
{
	return GetCueEventHandlersInPath(CueTag, CueEventHandlerSearchPath);
}

TArray<FString> UGameplayCueToolset::FindUnhandledCueTags()
{
	return FindUnhandledCueTagsInPath(CueEventHandlerSearchPath);
}

TArray<FString> UGameplayCueToolset::GetCueEventHandlersInPath(const FString& CueTag, const FString& SearchPath)
{
	if (!UGameplayTagsManager::Get().FindTagNode(MakeTagName(CueTag)).IsValid())
	{
		UKismetSystemLibrary::RaiseScriptError(
			FString::Printf(TEXT("Gameplay cue tag '%s' does not exist."), *CueTag));
		return {};
	}

	TMap<FName, TArray<FString>> HandlersByTag;
	if (!FindCueEventHandlers(MakeConstArrayView(&CueTag, 1), SearchPath, HandlersByTag))
	{
		return {};
	}
	TArray<FString>* Handlers = HandlersByTag.Find(FName(*CueTag, FNAME_Find));
	return Handlers ? MoveTemp(*Handlers) : TArray<FString>();
}

TArray<FString> UGameplayCueToolset::FindUnhandledCueTagsInPath(const FString& SearchPath)
{
	TArray<FString> UnhandledTags = FindCueTagsWithoutNotifies();
	if (UnhandledTags.IsEmpty())
	{
		return UnhandledTags;
	}

	TMap<FName, TArray<FString>> HandlersByTag;
	if (!FindCueEventHandlers(UnhandledTags, SearchPath, HandlersByTag))
	{
		return {};
	}
	UnhandledTags.RemoveAll([&HandlersByTag](const FString& Tag)
	{
		return HandlersByTag.Contains(FName(*Tag, FNAME_Find));
	});
	return UnhandledTags;
}

bool UGameplayCueToolset::IsToolsetHidden_Implementation(const TScriptInterface<IToolsetPermissionProvider>& Provider) const
{
	return Provider->IsRestricted();
}
