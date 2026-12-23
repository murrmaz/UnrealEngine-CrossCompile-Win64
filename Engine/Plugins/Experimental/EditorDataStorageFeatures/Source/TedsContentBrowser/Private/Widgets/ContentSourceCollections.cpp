// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ContentSourceCollections.h"

#include "CollectionManagerModule.h"
#include "Containers/Set.h"
#include "ContentSources/IContentSource.h"
#include "Framework/Notifications/NotificationManager.h"
#include "ICollectionContainer.h"
#include "ICollectionManager.h"
#include "ICollectionSource.h"
#include "ISourceControlModule.h"
#include "ISourceControlProvider.h"
#include "ISourceControlState.h"
#include "Styling/AppStyle.h"
#include "Widgets/Notifications/SNotificationList.h"

namespace TedsContentBrowser::Private::Collections
{
	namespace Local
	{
		// Returns the given collection, then its child collections at every level
		TArray<FCollectionNameType> GetSelfAndChildren(const ICollectionContainer& Container, const FCollectionNameType& Collection)
		{
			TArray<FCollectionNameType> Collections({ Collection });
			// A collection file edited by hand can name a child as its parent, so each collection is read once
			TSet<FCollectionNameType> ListedCollections({ Collection });
			for (int32 Index = 0; Index < Collections.Num(); ++Index)
			{
				TArray<FCollectionNameType> Children;
				Container.GetChildCollections(Collections[Index].Name, Collections[Index].Type, Children);
				for (const FCollectionNameType& Child : Children)
				{
					bool bIsAlreadyListed = false;
					ListedCollections.Add(Child, &bIsAlreadyListed);
					if (!bIsAlreadyListed)
					{
						Collections.Add(Child);
					}
				}
			}
			return Collections;
		}

		bool IsSourceControlAvailable()
		{
			return ISourceControlModule::Get().IsEnabled() && ISourceControlModule::Get().GetProvider().IsAvailable();
		}

		// Returns true if the cached revision control state of the file which stands for the collection files of the container is controlled
		bool AreCollectionsUnderSourceControl(const ICollectionContainer& Container)
		{
			const FString HintFilename = Container.GetCollectionSource()->GetSourceControlStatusHintFilename();
			if (!IsSourceControlAvailable() || HintFilename.IsEmpty())
			{
				return false;
			}
			// The test of FCollectionContextMenu::UpdateProjectSourceControl
			const FSourceControlStatePtr State = ISourceControlModule::Get().GetProvider().GetState(HintFilename, EStateCacheUsage::Use);
			return State.IsValid() && State->IsSourceControlled() && !State->IsIgnored() && !State->IsUnknown();
		}

		// Returns the files which stand for the collection files of the given containers in revision control, each once
		TArray<FString> GetSourceControlStatusHintFilenames(TConstArrayView<TSharedPtr<ICollectionContainer>> Containers)
		{
			TArray<FString> HintFilenames;
			for (const TSharedPtr<ICollectionContainer>& Container : Containers)
			{
				const FString HintFilename = Container ? Container->GetCollectionSource()->GetSourceControlStatusHintFilename() : FString();
				if (!HintFilename.IsEmpty())
				{
					HintFilenames.AddUnique(HintFilename);
				}
			}
			return HintFilenames;
		}
	} // namespace Local

	void ShowError(const FText& Error)
	{
		// A content source with no collections fails a change with no error
		if (Error.IsEmpty())
		{
			return;
		}
		FNotificationInfo Info(Error);
		Info.ExpireDuration = 5.f;
		if (const TSharedPtr<SNotificationItem> Notification = FSlateNotificationManager::Get().AddNotification(Info))
		{
			Notification->SetCompletionState(SNotificationItem::CS_Fail);
		}
	}

	bool HasStorageMode(ICollectionContainer& Container, const FCollectionNameType& Collection, ECollectionStorageMode::Type StorageMode)
	{
		ECollectionStorageMode::Type CollectionStorageMode = ECollectionStorageMode::Static;
		return Container.GetCollectionStorageMode(Collection.Name, Collection.Type, CollectionStorageMode) && CollectionStorageMode == StorageMode;
	}

	bool CanUseShareType(const ICollectionContainer& Container, ECollectionShareType::Type ShareType)
	{
		// A shared or a private collection needs its files under revision control, as in the menus of SCollectionView
		return !Container.IsReadOnly(ShareType) && (ShareType == ECollectionShareType::CST_Local || Local::AreCollectionsUnderSourceControl(Container));
	}

	void ForceContainerStatusUpdate(TConstArrayView<TSharedPtr<ICollectionContainer>> Containers)
	{
		const TArray<FString> HintFilenames = Local::GetSourceControlStatusHintFilenames(Containers);
		if (Local::IsSourceControlAvailable() && !HintFilenames.IsEmpty())
		{
			TArray<FSourceControlStateRef> States;
			ISourceControlModule::Get().GetProvider().GetState(HintFilenames, States, EStateCacheUsage::ForceUpdate);
		}
	}

	TArray<FCollectionNameType> GetListedCollections(const FCollectionRef& Collection, ECollectionRecursionFlags::Flags RecursionMode)
	{
		if (!Collection.Container)
		{
			return {};
		}
		const FCollectionNameType Self(Collection.Name, Collection.Type);
		return (RecursionMode & ECollectionRecursionFlags::Children) ? Local::GetSelfAndChildren(*Collection.Container, Self) : TArray<FCollectionNameType>({ Self });
	}

	TArray<UE::Editor::DataStorage::RowHandle> GetRows(
		const UE::Editor::ContentBrowser::IContentSource& ContentSource,
		const FCollectionRef& Collection,
		ECollectionRecursionFlags::Flags RecursionMode)
	{
		if (!Collection.Container)
		{
			return {};
		}
		// Two lines of one asset give its row twice
		TArray<UE::Editor::DataStorage::RowHandle> Rows;
		TSet<UE::Editor::DataStorage::RowHandle> AddedRows;
		for (const FCollectionNameType& ListedCollection : GetListedCollections(Collection, RecursionMode))
		{
			for (const UE::Editor::DataStorage::RowHandle Row : ContentSource.GetRowsInCollection(FCollectionRef(Collection.Container, ListedCollection)))
			{
				bool bIsAlreadyAdded = false;
				AddedRows.Add(Row, &bIsAlreadyAdded);
				if (!bIsAlreadyAdded)
				{
					Rows.Add(Row);
				}
			}
		}
		return Rows;
	}

	TArray<FCollectionNameType> GetShownCollections(const ICollectionContainer& Container)
	{
		TArray<FCollectionNameType> Collections;
		Container.GetCollections(Collections);
		// SCollectionView shows no system collection
		Collections.RemoveAll([](const FCollectionNameType& Collection)
		{
			return Collection.Type == ECollectionShareType::CST_System;
		});
		Collections.Sort([](const FCollectionNameType& Left, const FCollectionNameType& Right)
		{
			return Left.Name.LexicalLess(Right.Name);
		});
		return Collections;
	}

	bool IsSelfOrChild(const FCollectionRef& ParentCollection, const ICollectionContainer& Container, const FCollectionNameType& Collection)
	{
		return ParentCollection.Container.Get() == &Container && Local::GetSelfAndChildren(Container, FCollectionNameType(ParentCollection.Name, ParentCollection.Type)).Contains(Collection);
	}

	void RemoveRowsFromCollection(const UE::Editor::ContentBrowser::IContentSource& ContentSource, const FCollectionRef& Collection, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)
	{
		FText Error;
		if (Collection.Container && !Rows.IsEmpty() && !ContentSource.RemoveRowsFromCollection(Collection, Rows, nullptr, &Error))
		{
			ShowError(Error);
		}
	}

	TOptional<FCollectionRef> CreateCollection(const FNewCollection& NewCollection, FName Name)
	{
		ICollectionContainer* Container = NewCollection.Container.Get();
		FText Error;
		if (!Container || !Container->CreateCollection(Name, NewCollection.ShareType, NewCollection.StorageMode, &Error))
		{
			ShowError(FText::Format(NSLOCTEXT("ContentBrowser", "CreateCollectionFailed", "Failed to create the collection. {0}"), Error));
			return {};
		}
		// The collection stays when its search or its parent fails, as in SCollectionView: with no search, or at the top level
		const bool bIsDynamic = NewCollection.StorageMode == ECollectionStorageMode::Dynamic;
		if (bIsDynamic && !Container->SetDynamicQueryText(Name, NewCollection.ShareType, NewCollection.DynamicQuery, &Error))
		{
			ShowError(Error);
		}
		const TOptional<FCollectionNameType>& Parent = NewCollection.ParentCollection;
		if (Parent.IsSet() && !Container->ReparentCollection(Name, NewCollection.ShareType, Parent->Name, Parent->Type, &Error))
		{
			ShowError(Error);
		}
		return FCollectionRef(NewCollection.Container.ToSharedRef(), Name, NewCollection.ShareType);
	}

	EStatus GetStatus(const FCollectionRef& Collection)
	{
		FCollectionStatusInfo StatusInfo;
		if (!Collection.Container || !Collection.Container->GetCollectionStatusInfo(Collection.Name, Collection.Type, StatusInfo))
		{
			return EStatus::UpToDate;
		}
		// Checks the revision control state before the unsaved changes, as SCollectionView does
		if (StatusInfo.bUseSCC)
		{
			if (!StatusInfo.SCCState.IsValid() || !StatusInfo.SCCState->IsSourceControlled())
			{
				return EStatus::MissingSourceControl;
			}
			if (StatusInfo.SCCState->IsCheckedOutOther())
			{
				return EStatus::CheckedOutByAnotherUser;
			}
			if (StatusInfo.SCCState->IsConflicted())
			{
				return EStatus::Conflicted;
			}
			if (!StatusInfo.SCCState->IsCurrent())
			{
				return EStatus::OutOfDate;
			}
			if (StatusInfo.SCCState->IsModified())
			{
				return EStatus::HasLocalChanges;
			}
		}
		return StatusInfo.bIsDirty ? EStatus::HasLocalChanges : EStatus::UpToDate;
	}

	void QueueStatusUpdate(TConstArrayView<FCollectionRef> Collections)
	{
		if (!ISourceControlModule::Get().IsEnabled())
		{
			return;
		}
		TArray<FString> Filenames;
		for (const FCollectionRef& Collection : Collections)
		{
			FCollectionStatusInfo StatusInfo;
			if (Collection.Container && Collection.Container->GetCollectionStatusInfo(Collection.Name, Collection.Type, StatusInfo) && StatusInfo.bUseSCC
				&& StatusInfo.SCCState.IsValid())
			{
				Filenames.Add(StatusInfo.SCCState->GetFilename());
			}
		}
		if (!Filenames.IsEmpty())
		{
			ISourceControlModule::Get().QueueStatusUpdate(Filenames);
		}
	}

	FText GetStatusWarning(EStatus Status)
	{
		// The texts and the localization keys of SCollectionTreeItem
		switch (Status)
		{
		case EStatus::OutOfDate:
			return NSLOCTEXT("ContentBrowser", "CollectionStatus_IsOutOfDate", "Collection is not at the latest revision");
		case EStatus::CheckedOutByAnotherUser:
			return NSLOCTEXT("ContentBrowser", "CollectionStatus_IsCheckedOutByAnotherUser", "Collection is checked out by another user");
		case EStatus::Conflicted:
			return NSLOCTEXT("ContentBrowser", "CollectionStatus_IsConflicted",
				"Collection is conflicted - please use your external revision control provider to resolve this conflict");
		case EStatus::MissingSourceControl:
			return NSLOCTEXT("ContentBrowser", "CollectionStatus_IsMissingSCCProvider",
				"Collection is missing its revision control provider - please check your revision control settings");
		case EStatus::HasLocalChanges:
			return NSLOCTEXT("ContentBrowser", "CollectionStatus_HasLocalChanges", "Collection has local unsaved or uncomitted changes");
		case EStatus::UpToDate:
			break;
		}
		return FText::GetEmpty();
	}

	FLinearColor GetColor(const FCollectionRef& Collection)
	{
		TOptional<FLinearColor> Color;
		if (Collection.Container && Collection.Container->GetCollectionColor(Collection.Name, Collection.Type, Color) && Color.IsSet())
		{
			return Color.GetValue();
		}
		// The same default as CollectionViewUtils::GetDefaultColor. Its legacy colors, kept in the editor settings before UE 4.24, are
		// left out
		const FSlateColor DefaultColor = FAppStyle::GetSlateColor("SelectionColor");
		return DefaultColor.IsColorSpecified() ? DefaultColor.GetSpecifiedColor() : FLinearColor::White;
	}

	bool CanChangeCollection(const FCollectionRef& Collection)
	{
		return Collection.Container && CanUseShareType(*Collection.Container, Collection.Type);
	}

	void QueueContainerStatusUpdate()
	{
		TArray<TSharedPtr<ICollectionContainer>> Containers;
		FCollectionManagerModule::GetModule().Get().GetVisibleCollectionContainers(Containers);
		const TArray<FString> HintFilenames = Local::GetSourceControlStatusHintFilenames(Containers);
		if (Local::IsSourceControlAvailable() && !HintFilenames.IsEmpty())
		{
			ISourceControlModule::Get().QueueStatusUpdate(HintFilenames);
		}
	}

	bool RenameCollection(const FCollectionRef& Collection, const FString& NewName)
	{
		// A name which differs only by case is the same FName, so the rename does nothing, as in SCollectionView
		if (!Collection.Container || NewName.Equals(Collection.Name.ToString(), ESearchCase::IgnoreCase))
		{
			return false;
		}
		FText Error;
		const bool bIsRenamed = Collection.Container->IsValidCollectionName(NewName, ECollectionShareType::CST_All, &Error)
			&& Collection.Container->RenameCollection(Collection.Name, Collection.Type, FName(NewName), Collection.Type, &Error);
		if (!bIsRenamed)
		{
			ShowError(FText::Format(NSLOCTEXT("ContentBrowser", "RenameCollectionFailed", "Failed to rename the collection. {0}"), Error));
		}
		return bIsRenamed;
	}

	TOptional<FText> GetReparentError(const FCollectionRef& Collection, const ICollectionContainer& Container, const TOptional<FCollectionNameType>& ParentCollection)
	{
		// The checks of a drop in SCollectionView
		if (Collection.Container.Get() != &Container)
		{
			return NSLOCTEXT("ContentBrowser", "InvalidParentCollectionContainer", "A collection cannot be parented to a different collection container");
		}
		// The check of FCollectionContainer::ReparentCollection, so the drop shows as invalid before it fails
		if (Container.IsReadOnly(Collection.Type) || (ParentCollection.IsSet() && Container.IsReadOnly(ParentCollection->Type)))
		{
			return NSLOCTEXT("CollectionManager", "Error_ReadOnly", "The collection container is read-only.");
		}
		FText Error;
		if (ParentCollection.IsSet() && !Container.IsValidParentCollection(Collection.Name, Collection.Type, ParentCollection->Name, ParentCollection->Type, &Error))
		{
			return Error;
		}
		return {};
	}

	bool ReparentCollection(const FCollectionRef& Collection, const TOptional<FCollectionNameType>& ParentCollection)
	{
		const FCollectionNameType Parent = ParentCollection.Get(FCollectionNameType(NAME_None, ECollectionShareType::CST_All));
		FText Error;
		if (!Collection.Container || !Collection.Container->ReparentCollection(Collection.Name, Collection.Type, Parent.Name, Parent.Type, &Error))
		{
			ShowError(Error);
			return false;
		}
		return true;
	}
}

