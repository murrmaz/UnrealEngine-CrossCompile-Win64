// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/StringView.h"
#include "Internationalization/Text.h"
#include "Misc/Optional.h"
#include "TedsVersePathRegistry.h"
#include "VerseVM/VVMVerseAccessSpecifier.h"

/**
 * The words of the Verse language which the Verse content browser shows and reads, such as the specifiers and the kinds of the
 * definitions. The Verse compiler keeps them in tables which the editor cannot read, so the browser keeps its own copy
 */
namespace VerseContentBrowser::Syntax
{
	/** A specifier of a class which the Verse path registry keeps as a flag, with its word in Verse code */
	struct FFlagSpecifier
	{
		UE::Editor::DataStorage::EVersePathFlag Flag;
		const TCHAR* Word;
	};

	/** The specifiers of a class which the Verse path registry keeps as flags */
	inline constexpr FFlagSpecifier FlagSpecifiers[] = {
		{ UE::Editor::DataStorage::EVersePathFlag::Abstract, TEXT("abstract") },
		{ UE::Editor::DataStorage::EVersePathFlag::Final, TEXT("final") } };

	/** The specifiers of a class which only the loaded UVerseClass gives */
	inline const TCHAR* const ConcreteSpecifier = TEXT("concrete");
	inline const TCHAR* const CastableSpecifier = TEXT("castable");
	inline const TCHAR* const NativeSpecifier = TEXT("native");
	inline const TCHAR* const FinalSuperSpecifier = TEXT("final_super");
	inline const TCHAR* const ClassSpecifiers[] = { ConcreteSpecifier, CastableSpecifier, NativeSpecifier, FinalSuperSpecifier };

	/** Returns the word of an access level in Verse code, such as "public" */
	inline FString GetAccessLevelWord(EVerseAccessLevel Level)
	{
		// The DisplayName metadata holds the Verse word. GetDisplayNameTextByValue gives that word translated in the language of the editor
		const UEnum* AccessEnum = StaticEnum<EVerseAccessLevel>();
		return AccessEnum->GetMetaData(TEXT("DisplayName"), AccessEnum->GetIndexByValue(static_cast<int64>(Level)));
	}

	/** Returns the access level of Word, a word of Verse code such as "public", in any case. Unset for another word */
	inline TOptional<EVerseAccessLevel> FindAccessLevel(FStringView Word)
	{
		const UEnum* AccessEnum = StaticEnum<EVerseAccessLevel>();
		// UHT adds a MAX entry after the levels
		for (int32 Index = 0; Index < AccessEnum->NumEnums() - 1; ++Index)
		{
			const EVerseAccessLevel Level = static_cast<EVerseAccessLevel>(AccessEnum->GetValueByIndex(Index));
			if (Word.Equals(GetAccessLevelWord(Level), ESearchCase::IgnoreCase))
			{
				return Level;
			}
		}
		return {};
	}

	/** Returns the word of Specifier in Verse code, such as "<public>" for "public" */
	inline FString MakeSpecifierText(FStringView Specifier)
	{
		return FString::Printf(TEXT("<%.*s>"), Specifier.Len(), Specifier.GetData());
	}

	/** The kinds of definitions which the Verse content source shows, by their word in Verse code */
	enum class EShownKind : uint8
	{
		Domain,
		Module,
		Class,
		Interface,
		Constant,
		Variable
	};

	/** Returns the word of Kind in Verse code, such as "module" */
	inline const TCHAR* GetKindWord(EShownKind Kind)
	{
		switch (Kind)
		{
		case EShownKind::Domain:
			return TEXT("domain");
		case EShownKind::Module:
			return TEXT("module");
		case EShownKind::Interface:
			return TEXT("interface");
		case EShownKind::Constant:
			return TEXT("constant");
		case EShownKind::Variable:
			return TEXT("variable");
		case EShownKind::Class:
		default:
			return TEXT("class");
		}
	}

	/** Returns the kind of a shown Verse path row. A struct registers as a class, and the Verse content source shows no other kind */
	inline EShownKind FindShownKind(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row)
	{
		using namespace UE::Editor::DataStorage;

		switch (GetVersePathKind(Storage, Row).GetValueOr(UE::Editor::DataStorage::EVersePathKind::Undetermined))
		{
		case UE::Editor::DataStorage::EVersePathKind::Domain:
			return EShownKind::Domain;
		case UE::Editor::DataStorage::EVersePathKind::Module:
			return EShownKind::Module;
		case UE::Editor::DataStorage::EVersePathKind::Interface:
			return EShownKind::Interface;
		case UE::Editor::DataStorage::EVersePathKind::Field:
			return HasVersePathFlag(Storage, Row, EVersePathFlag::Var).GetValueOr(false) ? EShownKind::Variable : EShownKind::Constant;
		default:
			return EShownKind::Class;
		}
	}
} // namespace VerseContentBrowser::Syntax
