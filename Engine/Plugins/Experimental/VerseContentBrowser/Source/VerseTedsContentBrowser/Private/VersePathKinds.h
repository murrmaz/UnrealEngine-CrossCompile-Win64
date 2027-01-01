// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "DataStorage/CommonTypes.h"
#include "DataStorage/Queries/Conditions.h"
#include "Internationalization/Text.h"
#include "TedsVersePathRegistry.h"
#include "VerseSyntax.h"

namespace VerseContentBrowser
{
	/** Returns the word of the kind of a shown Verse path row in Verse code, e.g. "module" */
	inline FText GetVersePathKindText(const UE::Editor::DataStorage::ICoreProvider& DataStorage, UE::Editor::DataStorage::RowHandle Row)
	{
		// A Verse word, which no culture translates
		return FText::AsCultureInvariant(Syntax::GetKindWord(Syntax::FindShownKind(DataStorage, Row)));
	}

	/** Returns the conditions of the Verse path rows shown as folders: the domains and the modules */
	inline UE::Editor::DataStorage::Queries::FConditions MakeFolderConditions()
	{
		using namespace UE::Editor::DataStorage;
		return MatchVersePathKind(UE::Editor::DataStorage::EVersePathKind::Domain) || MatchVersePathKind(UE::Editor::DataStorage::EVersePathKind::Module);
	}

	/**
	 * Returns the conditions of the Verse path rows shown as assets: the classes, the interfaces and the fields. The Verse
	 * content source hides each field with no Verse asset, and the generated base of the class of an asset
	 */
	inline UE::Editor::DataStorage::Queries::FConditions MakeAssetConditions()
	{
		using namespace UE::Editor::DataStorage;
		return MatchVersePathKind(UE::Editor::DataStorage::EVersePathKind::Class)
			|| MatchVersePathKind(UE::Editor::DataStorage::EVersePathKind::Interface)
			|| MatchVersePathKind(UE::Editor::DataStorage::EVersePathKind::Field);
	}
} // namespace VerseContentBrowser
