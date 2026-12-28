// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "DataStorage/Queries/Conditions.h"
#include "Elements/Framework/TypedElementRowHandleArray.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Misc/Optional.h"
#include "TedsQueryStackInterfaces.h"
#include "Templates/Function.h"

namespace TedsContentBrowser::Private
{
	/**
	 * The extra items of a location which match the FConditions of the query, as FFolderRowsNode tests the children of its location. The
	 * items are read again on each update, as FFolderRowsNode reads the children
	 */
	class FExtraItemsNode final : public UE::Editor::DataStorage::QueryStack::IRowNode
	{
	public:
		FExtraItemsNode(const UE::Editor::DataStorage::ICoreProvider& InStorage,
			TFunction<TArray<UE::Editor::DataStorage::RowHandle>(UE::Editor::DataStorage::RowHandle Location)> InFindExtraItems,
			UE::Editor::DataStorage::RowHandle InLocation, TOptional<UE::Editor::DataStorage::Queries::FConditions> InConditions)
			: Storage(InStorage)
			, FindExtraItems(MoveTemp(InFindExtraItems))
			, Location(InLocation)
			, Conditions(MoveTemp(InConditions))
		{
		}

		// IRowNode
		virtual RevisionId GetRevision() const override
		{
			return Revision;
		}

		virtual void VisitParents(ParentListCallback Callback) override
		{
		}

		virtual UE::Editor::DataStorage::FRowHandleArrayView GetRows() const override
		{
			return Rows.GetRows();
		}

		virtual UE::Editor::DataStorage::FRowHandleArray& GetMutableRows() override
		{
			return Rows;
		}
		// ~IRowNode

	protected:
		// IRowNode
		virtual void Update(FTimespan AllottedTime) override
		{
			Rows.Reset();
			if (Storage.IsRowAvailable(Location))
			{
				for (const UE::Editor::DataStorage::RowHandle Item : FindExtraItems(Location))
				{
					// Only the conditions are tested, so an item which fails another part of the query, such as its condition types, still
					// shows. IContentSource asks the content source to select its extra items in its query, so only a content source which
					// breaks that rule gives such an item
					if (Storage.IsRowAvailable(Item) && (!Conditions.IsSet() || Storage.MatchesColumns(Item, Conditions.GetValue())))
					{
						Rows.Add(Item);
					}
				}
			}
			++Revision;
		}
		// ~IRowNode

	private:
		const UE::Editor::DataStorage::ICoreProvider& Storage;
		TFunction<TArray<UE::Editor::DataStorage::RowHandle>(UE::Editor::DataStorage::RowHandle Location)> FindExtraItems;
		UE::Editor::DataStorage::RowHandle Location;
		TOptional<UE::Editor::DataStorage::Queries::FConditions> Conditions;
		UE::Editor::DataStorage::FRowHandleArray Rows;
		RevisionId Revision = UninitializedRevisionId;
	};
} // namespace TedsContentBrowser::Private
