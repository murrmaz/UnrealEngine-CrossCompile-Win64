// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Set.h"
#include "DataStorage/Handles.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "Templates/UniquePtr.h"

class SWidget;

namespace UE::Editor
{
	class FWidgetDropHandler;
}

namespace UE::Editor::DataStorage
{
	class ICoreProvider;
	class SHierarchyViewer;
}

/** The drops on the navigation tree of the view of a content source */
namespace TedsContentBrowser::Private
{
	/**
	 * Returns the drop handler of the collections dragged in the given navigation tree, as in SCollectionView: a drop on a collection makes
	 * them its children, and a drop on the given Collections heading row, on the heading of a container or below the rows moves them to the
	 * top level. A drop leaves out the dragged rows which FindHiddenRows returns
	 */
	TUniquePtr<UE::Editor::FWidgetDropHandler> MakeCollectionDropHandler(UE::Editor::DataStorage::RowHandle CollectionsHeadingRow,
		TWeakPtr<UE::Editor::DataStorage::SHierarchyViewer> Tree, TFunction<TSet<UE::Editor::DataStorage::RowHandle>()> FindHiddenRows);

	/**
	 * Returns the given content, which passes its drag events to the given navigation tree as a drag over the given row, for a copy of a
	 * row drawn over the tree such as a pinned heading
	 */
	TSharedRef<SWidget> MakeTreeDropForwarder(UE::Editor::DataStorage::ICoreProvider& Storage, const TSharedRef<UE::Editor::DataStorage::SHierarchyViewer>& Tree,
		UE::Editor::DataStorage::RowHandle TargetRow, const TSharedRef<SWidget>& Content);
}
