// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseContentSource.h"

#include "ContentBrowserDataSubsystem.h"
#include "Containers/VersePath.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "IContentBrowserDataModule.h"
#include "Misc/PackageName.h"
#include "Misc/TextFilterExpressionEvaluator.h"
#include "TedsVersePathRegistry.h"

namespace VerseContentBrowser::Private
{
	// The key of the asset class in the search of the old Content Browser, besides "Type"
	const FStringView ContentBrowserClassKey = TEXTVIEW("Class");

	/**
	 * Returns true if ClassName, a name such as "StaticMesh" or a path such as "/Script/Engine.StaticMesh", is the name of ClassPath.
	 * The case is ignored, as in the Content Browser. The whole name must match: the filter menu of the Content Browser saves whole names
	 */
	bool MatchesClassName(const FTopLevelAssetPath& ClassPath, FStringView ClassName)
	{
		return ClassName.StartsWith(TEXT('/'))
			? ClassName.Equals(ClassPath.ToString(), ESearchCase::IgnoreCase)
			: ClassName.Equals(ClassPath.GetAssetName().ToString(), ESearchCase::IgnoreCase);
	}

	/**
	 * Returns the package path of a Content Browser folder, such as "/Game/Props" for "/All/Game/Props...", an empty path for the All
	 * folder, or unset for a path which is no Content Browser folder. The "..." which SContentBrowser adds for the subfolders goes, as a
	 * Verse path query always shows them
	 */
	TOptional<FString> FindContentBrowserPackagePath(FStringView Value)
	{
		const FStringView FolderPath = Value.EndsWith(TEXTVIEW("...")) ? Value.LeftChop(3) : Value;
		const UContentBrowserDataSubsystem* Subsystem = IContentBrowserDataModule::Get().GetSubsystem();
		if (!Subsystem || !FolderPath.StartsWith(TEXT('/')))
		{
			return {};
		}
		if (FolderPath.Equals(Subsystem->GetAllFolderPrefix(), ESearchCase::IgnoreCase))
		{
			return FString();
		}
		// A virtual folder, such as /All/Plugins, holds several mounts and has no one Verse path, so its query stays a path query which
		// matches no row, as a class with no Verse type does
		FString PackagePath;
		if (Subsystem->TryConvertVirtualPath(FolderPath, PackagePath) != EContentBrowserPathType::Internal || !FPackageName::IsValidPath(PackagePath))
		{
			return {};
		}
		return PackagePath;
	}

	/**
	 * The most brackets in brackets of a saved search which the conversion reads. The reader of the old Content Browser search compiles each
	 * bracket in a call of its own, which reserves room for each word after it, so its memory grows with the depth times the length of the
	 * search. The search of the view reads no deeper either
	 */
	constexpr int32 MaxSearchBracketDepth = 32;

	/**
	 * The most characters of a saved search which the conversion reads, as the memory of the brackets grows with the length too. The search
	 * of the view reads no more either, as its filter is slow on a long search of many words
	 */
	constexpr int32 MaxSearchLength = 2 * 1024;

	/**
	 * Returns true if the reader of the old Content Browser search can read SearchText: at most MaxSearchLength characters, no word of
	 * NAME_SIZE characters or more, and brackets at most MaxSearchBracketDepth deep. The same test as the search of the view, in
	 * FRowTextSearch::IsReadableSearchText of TedsContentBrowser, so a search which the view can read converts. A converted query can be
	 * longer than the old one, such as "not(type:A)" for "Class!=A", so a search close to a limit can pass it once converted, and the view
	 * then shows its error
	 */
	bool IsReadableSearch(FStringView SearchText)
	{
		if (SearchText.Len() > MaxSearchLength)
		{
			return false;
		}
		// The characters which end a token of ETextFilterExpressionEvaluatorMode::Complex, in TextFilterExpressionEvaluator.cpp. A word here
		// can be longer than a token of the reader, such as "1st", which the reader reads as a number and a word, so no long token goes unseen
		constexpr FStringView TokenEndCharacters = TEXTVIEW("()=:<>!&| ");
		int32 WordStart = 0;
		int32 BracketDepth = 0;
		// The quote character of the quoted text, or 0 outside quotes. A quote after an odd number of backslashes is a part of the quoted
		// text, as in the reader
		TCHAR OpenQuote = 0;
		int32 NumBackslashes = 0;
		for (int32 Index = 0; Index < SearchText.Len(); ++Index)
		{
			const TCHAR Character = SearchText[Index];
			const bool bIsOutOfQuotes = OpenQuote == 0;
			if (bIsOutOfQuotes)
			{
				if (Character == TEXT('"') || Character == TEXT('\''))
				{
					OpenQuote = Character;
					NumBackslashes = 0;
				}
				else if (Character == TEXT('('))
				{
					++BracketDepth;
					if (BracketDepth > MaxSearchBracketDepth)
					{
						return false;
					}
				}
				else if (Character == TEXT(')') && BracketDepth > 0)
				{
					--BracketDepth;
				}
			}
			else
			{
				if (Character == OpenQuote && NumBackslashes % 2 == 0)
				{
					OpenQuote = 0;
				}
				NumBackslashes = Character == TEXT('\\') ? NumBackslashes + 1 : 0;
			}
			// The reader skips a tab before a token, as a space, and keeps a tab after the start of a token in the token
			int32 CharIndex = INDEX_NONE;
			if (bIsOutOfQuotes && (TokenEndCharacters.FindChar(Character, CharIndex) || (Index == WordStart && FChar::IsWhitespace(Character))))
			{
				WordStart = Index + 1;
			}
			else if (Index + 1 - WordStart >= NAME_SIZE)
			{
				return false;
			}
		}
		return true;
	}
} // namespace VerseContentBrowser::Private

bool FVerseContentSource::LooksLikeVerseQuery(FStringView Key, FStringView Value) const
{
	using namespace VerseContentBrowser::Private;
	using namespace UE::Editor::DataStorage;

	if (!Storage)
	{
		return false;
	}
	if (Key.Equals(PathQueryKey, ESearchCase::IgnoreCase))
	{
		return Storage->IsRowAvailable(ResolveVersePathRow(*Storage, FString(Value)).GetValueOr(FTedsRowHandle{}));
	}
	if (Key.Equals(TypeQueryKey, ESearchCase::IgnoreCase))
	{
		UpdateLastAssetTypes();
		// FNAME_Find adds no name for a typed word. The type filter compares FNames, which ignore the case
		const FName TypeName(Value, FNAME_Find);
		return !TypeName.IsNone() && LastAssetTypes.ContainsByPredicate([TypeName](const FVerseAssetType& AssetType)
		{
			return AssetType.Name == TypeName;
		});
	}
	// Of the Verse keys, TryConvertContentBrowserQuery converts only "type" and "path", so any value of the other keys stays a Verse value
	return IsVerseQueryKey(Key);
}

TOptional<FString> FVerseContentSource::TryConvertContentBrowserQuery(FStringView Key, FStringView Value) const
{
	using namespace VerseContentBrowser::Private;

	if (Value.IsEmpty())
	{
		return {};
	}
	if (Key.Equals(PathQueryKey, ESearchCase::IgnoreCase))
	{
		const TOptional<FString> FoundPackagePath = FindContentBrowserPackagePath(Value);
		if (!FoundPackagePath.IsSet())
		{
			return {};
		}
		// The All folder becomes the Verse root "/", which has no package path to convert
		FString VersePathText = TEXT("/");
		if (!FoundPackagePath->IsEmpty())
		{
			FStringView PackagePath = FoundPackagePath.GetValue();
			if (PackagePath.Len() > 1 && PackagePath.EndsWith(TEXT('/')))
			{
				PackagePath.LeftChopInline(1);
			}
			const UE::Core::FVersePath VersePath = FPackageName::LongPackagePathToVersePath(PackagePath);
			if (!VersePath.IsValid())
			{
				return {};
			}
			VersePathText = VersePath.ToString();
		}
		return FString(PathQueryKey) + TEXT(":") + VersePathText;
	}
	const bool bIsClassKey = Key.Equals(ContentBrowserClassKey, ESearchCase::IgnoreCase);
	if (!bIsClassKey && !Key.Equals(TypeQueryKey, ESearchCase::IgnoreCase))
	{
		return {};
	}
	// The Verse search has no part match of a type, so a class with the "..." mark of a start or an end stays a search
	if (Value.StartsWith(TEXTVIEW("...")) || Value.EndsWith(TEXTVIEW("...")))
	{
		return {};
	}
	// The Verse search has no class key, so the class becomes one Verse type
	UpdateLastAssetTypes();
	const FVerseAssetType* ClassType = FindClassAssetType([Value](const FTopLevelAssetPath& ClassPath)
	{
		return MatchesClassName(ClassPath, Value);
	});
	// A Type query with no class of a Verse asset stays a Verse type, such as "material" before the asset registry scan. A class of no
	// Verse asset becomes a type of its name, which matches no asset unless a Verse type has that name. So does a class of assets which
	// the scan has not found yet, until the dynamic collection opens again
	if (!ClassType && !bIsClassKey)
	{
		return {};
	}
	const FString TypeName = ClassType ? ClassType->Name.ToString() : FString(Value);
	return FString(TypeQueryKey) + TEXT(":") + TypeName;
}

FString FVerseContentSource::ConvertContentBrowserSearch(FStringView SearchText) const
{
	using namespace TextFilterExpressionParser;
	using TextFilterExpressionParser::FTextToken;

	// The tokens of the reader of the old Content Browser search, so each spacing which it reads, such as "Class=A||Class=B", converts the
	// same. The text between the converted queries stays as it is
	// The reader makes an FName of each key when it checks the search, and TryConvertVirtualPath of each path, which fail a check at
	// NAME_SIZE characters, and its memory grows with the depth of the brackets times the length. A search past these limits stays as it
	// is, and the search of the view shows its error
	if (!VerseContentBrowser::Private::IsReadableSearch(SearchText))
	{
		return FString(SearchText);
	}
	FTextFilterExpressionEvaluator Evaluator(ETextFilterExpressionEvaluatorMode::Complex);
	Evaluator.SetFilterText(FText::FromString(FString(SearchText)));
	const TArray<FExpressionToken>& Tokens = Evaluator.GetFilterExpressionTokens();
	// The evaluator adds tokens with no text around a function call, such as "Name(Apple)"
	auto IsTextOfSearch = [&Tokens](int32 Index)
	{
		return Tokens.IsValidIndex(Index) && Tokens[Index].Context.IsValid();
	};
	auto GetTokenStart = [&Tokens](int32 Index)
	{
		return Tokens[Index].Context.GetCharacterIndex();
	};
	auto GetTokenEnd = [&Tokens](int32 Index)
	{
		return Tokens[Index].Context.GetCharacterIndex() + UE_PTRDIFF_TO_INT32(Tokens[Index].Context.GetTokenEndPos() - Tokens[Index].Context.GetTokenStartPos());
	};
	auto GetTokenText = [&SearchText, &GetTokenStart, &GetTokenEnd](int32 Index)
	{
		return SearchText.Mid(GetTokenStart(Index), GetTokenEnd(Index) - GetTokenStart(Index));
	};

	FString ConvertedText;
	int32 CopiedLength = 0;
	for (int32 Index = 0; Index + 2 < Tokens.Num(); ++Index)
	{
		// A query is a key, "=", ":", "==", "!=" or "!:", then a value
		const FTextToken* ValueToken = Tokens[Index + 2].Node.Cast<FTextToken>();
		const bool bIsNotEqual = Tokens[Index + 1].Node.Cast<FNotEqual>() != nullptr;
		if (!Tokens[Index].Node.Cast<FTextToken>() || !(bIsNotEqual || Tokens[Index + 1].Node.Cast<FEqual>()) || !ValueToken
			|| !IsTextOfSearch(Index) || !IsTextOfSearch(Index + 1) || !IsTextOfSearch(Index + 2) || GetTokenStart(Index) < CopiedLength)
		{
			continue;
		}
		// The value as the Content Browser reads it (CreateTextTokenFromUnquotedString), from the text of the search, as the token keeps
		// it in upper case: first "+" for the whole value or "..." for a part, then "-" for a different value, then the quotes
		FString Value(GetTokenText(Index + 2));
		const ETextFilterTextComparisonMode ComparisonMode = ValueToken->GetTextComparisonMode();
		if (ComparisonMode == ETextFilterTextComparisonMode::Exact)
		{
			Value.RightChopInline(1);
		}
		else if (ComparisonMode == ETextFilterTextComparisonMode::EndsWith)
		{
			Value.RightChopInline(3);
		}
		else if (ComparisonMode == ETextFilterTextComparisonMode::StartsWith)
		{
			Value.LeftChopInline(3);
		}
		const bool bIsValueInverted = Value.StartsWith(TEXT("-"));
		if (bIsValueInverted)
		{
			Value.RightChopInline(1);
		}
		if (Value.Len() > 1 && (Value[0] == TEXT('\'') || Value[0] == TEXT('"')) && Value[Value.Len() - 1] == Value[0])
		{
			const TCHAR Quote[] = { Value[0], TEXT('\0') };
			const TCHAR EscapedQuote[] = { TEXT('\\'), Value[0], TEXT('\0') };
			Value.MidInline(1, Value.Len() - 2);
			Value.ReplaceInline(EscapedQuote, Quote);
			Value.ReplaceInline(TEXT("\\\\"), TEXT("\\"));
		}
		// A part of a value keeps its "...", which a path query reads as the folder and its subfolders
		if (ComparisonMode == ETextFilterTextComparisonMode::EndsWith)
		{
			Value = TEXT("...") + Value;
		}
		else if (ComparisonMode == ETextFilterTextComparisonMode::StartsWith)
		{
			Value += TEXT("...");
		}
		// The key without its quotes, such as Class in "Class"=StaticMesh. The token keeps it in upper case, and the keys are compared with
		// the case ignored
		const FString& Key = Tokens[Index].Node.Cast<FTextToken>()->GetString().AsString();
		// A Verse query, such as "type:mesh", stays as it is
		const TOptional<FString> VerseQuery = LooksLikeVerseQuery(Key, Value) ? TOptional<FString>() : TryConvertContentBrowserQuery(Key, Value);
		if (!VerseQuery.IsSet())
		{
			continue;
		}
		// "!Class=StaticMesh", "NOT Class=StaticMesh" and "NOT(Class=StaticMesh)" are read as a different value, and the NOT goes with the query
		int32 QueryStart = Index;
		int32 QueryEnd = Index + 2;
		bool bIsDifferent = bIsNotEqual != bIsValueInverted;
		if (IsTextOfSearch(Index - 1) && Tokens[Index - 1].Node.Cast<FNot>() && GetTokenStart(Index - 1) >= CopiedLength)
		{
			const bool bOpensBracket = GetTokenText(Index - 1).EndsWith(TEXT('('));
			if (!bOpensBracket || (IsTextOfSearch(Index + 3) && Tokens[Index + 3].Node.Cast<FSubExpressionEnd>()))
			{
				QueryStart = Index - 1;
				QueryEnd = bOpensBracket ? Index + 3 : Index + 2;
				bIsDifferent = !bIsDifferent;
			}
		}
		// The brackets of a hiding query alone in them go, as in "(Class!=StaticMesh) AND (Path:'/All'...)" from SContentBrowser, as the
		// search makes no badge of a word with a bracket inside, such as "(not(type:mesh))"
		while (bIsDifferent && IsTextOfSearch(QueryStart - 1) && Tokens[QueryStart - 1].Node.Cast<FSubExpressionStart>() && GetTokenStart(QueryStart - 1) >= CopiedLength
			&& IsTextOfSearch(QueryEnd + 1) && Tokens[QueryEnd + 1].Node.Cast<FSubExpressionEnd>())
		{
			--QueryStart;
			++QueryEnd;
		}
		ConvertedText += SearchText.Mid(CopiedLength, GetTokenStart(QueryStart) - CopiedLength);
		// The search splits words at spaces only, and a word with an operator or a bracket inside makes no badge. So a space keeps the
		// query apart from the text next to it, as in "Rock!Class=StaticMesh" or "Class=StaticMesh||Class=Texture2D"
		if (!ConvertedText.IsEmpty() && !FChar::IsWhitespace(ConvertedText[ConvertedText.Len() - 1]) && !ConvertedText.EndsWith(TEXT("(")))
		{
			ConvertedText += TEXT(' ');
		}
		// "Class!=StaticMesh" hides the meshes, as "not(type:mesh)" does
		ConvertedText += bIsDifferent ? TEXT("not(") + VerseQuery.GetValue() + TEXT(")") : VerseQuery.GetValue();
		CopiedLength = GetTokenEnd(QueryEnd);
		if (CopiedLength < SearchText.Len() && !FChar::IsWhitespace(SearchText[CopiedLength]) && SearchText[CopiedLength] != TEXT(')'))
		{
			ConvertedText += TEXT(' ');
		}
		Index = QueryEnd;
	}
	ConvertedText += SearchText.RightChop(CopiedLength);
	return ConvertedText;
}
