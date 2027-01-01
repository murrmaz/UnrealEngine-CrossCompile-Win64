// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseCodeActions.h"

#include "VerseAssetUtils.h"
#include "VerseFileUtils.h"

#include "Algo/AnyOf.h"
#include "Algo/Find.h"
#include "Api/VerseCodeModelQuery.h"
#include "Api/VerseCodeModelSource.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Containers/BitArray.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Containers/VersePath.h"
#include "CoreGlobals.h"
#include "Documents/VerseSourceDocument.h"
#include "Documents/VerseSourceDocumentSubsystem.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformFileManager.h"
#include "ISourceControlModule.h"
#include "ISourceControlProvider.h"
#include "Logging/LogMacros.h"
#include "Misc/FileHelper.h"
#include "Misc/MessageDialog.h"
#include "Misc/Paths.h"
#include "Misc/ScopedSlowTask.h"
#include "Nodes/VerseCodeModelField.h"
#include "Nodes/VerseCodeModelFunction.h"
#include "Nodes/VerseCodeModelVerseModule.h"
#include "SourceControlHelpers.h"
#include "SourceControlOperations.h"
#include "Types/VerseCodeModelPath.h"
#include "VerseCodeModel.h"
#include "VerseCodeModelSourceControl.h"
#include "VerseCodeModelSubsystem.h"
#include "VerseEditScope.h"
#include "VerseFileDefinitions.h"

#define LOCTEXT_NAMESPACE "VerseCodeActions"

DEFINE_LOG_CATEGORY_STATIC(LogVerseCodeActions, Log, All);

namespace VerseContentBrowser
{
	namespace Private
	{
		/** A line of a text. End is the offset before the line break, and Next is the offset after it */
		struct FTextLine
		{
			int32 Start = 0;
			int32 End = 0;
			int32 Next = 0;
		};

		static TArray<FTextLine> SplitTextLines(FStringView Text)
		{
			TArray<FTextLine> Lines;
			int32 Start = 0;
			while (Start < Text.Len())
			{
				int32 End = Start;
				while (End < Text.Len() && Text[End] != TEXT('\n') && Text[End] != TEXT('\r'))
				{
					++End;
				}
				int32 Next = End;
				if (Next < Text.Len() && Text[Next] == TEXT('\r'))
				{
					++Next;
				}
				if (Next < Text.Len() && Text[Next] == TEXT('\n'))
				{
					++Next;
				}
				Lines.Add({ Start, End, Next });
				Start = Next;
			}
			return Lines;
		}

		static bool IsIdentifierChar(TCHAR Char)
		{
			return Char < 128 && (FChar::IsAlnum(Char) || Char == TEXT('_'));
		}

		/** Returns true when Text holds Name as a whole identifier, such as `UI` in `UI := module` but not in `GUI` */
		static bool ContainsVerseName(FStringView Text, FStringView Name)
		{
			for (int32 Start = Text.Find(Name, 0, ESearchCase::CaseSensitive); Start != INDEX_NONE; Start = Text.Find(Name, Start + 1, ESearchCase::CaseSensitive))
			{
				const int32 End = Start + Name.Len();
				if ((Start == 0 || !IsIdentifierChar(Text[Start - 1])) && (End == Text.Len() || !IsIdentifierChar(Text[End])))
				{
					return true;
				}
			}
			return false;
		}

		static int32 CountIndent(FStringView Line)
		{
			int32 Indent = 0;
			while (Indent < Line.Len() && (Line[Indent] == TEXT(' ') || Line[Indent] == TEXT('\t')))
			{
				++Indent;
			}
			return Indent;
		}

		/** Returns the offset after the character literal which opens at Start of Text, such as '{' or '\{', or Start when none opens there */
		static int32 SkipVerseChar(FStringView Text, int32 Start)
		{
			if (Start + 2 < Text.Len() && Text[Start + 1] != TEXT('\\') && Text[Start + 2] == TEXT('\''))
			{
				return Start + 3;
			}
			if (Start + 3 < Text.Len() && Text[Start + 1] == TEXT('\\') && Text[Start + 3] == TEXT('\''))
			{
				return Start + 4;
			}
			return Start;
		}

		/**
		 * Returns the offset after the string which opens with the quote at Start of Text, or the offset of the end of its line when the string
		 * does not close on its line. Skips each escaped character, and the code of each interpolation in braces with its strings and its
		 * character literals, as in "a{F("}", '}')}b"
		 */
		static int32 SkipVerseString(FStringView Text, int32 Start)
		{
			int32 InterpolationDepth = 0;
			int32 Index = Start + 1;
			for (; Index < Text.Len() && Text[Index] != TEXT('\n') && Text[Index] != TEXT('\r'); ++Index)
			{
				const TCHAR Char = Text[Index];
				if (Char == TEXT('\\'))
				{
					++Index;
				}
				else if (InterpolationDepth == 0 && Char == TEXT('"'))
				{
					return Index + 1;
				}
				else if (InterpolationDepth > 0 && Char == TEXT('"'))
				{
					Index = SkipVerseString(Text, Index) - 1;
				}
				else if (InterpolationDepth > 0 && Char == TEXT('\''))
				{
					Index = FMath::Max(Index, SkipVerseChar(Text, Index) - 1);
				}
				else if (Char == TEXT('{'))
				{
					++InterpolationDepth;
				}
				else if (InterpolationDepth > 0 && Char == TEXT('}'))
				{
					--InterpolationDepth;
				}
			}
			return FMath::Min(Index, Text.Len());
		}

		static bool IsLineBreakChar(TCHAR Char)
		{
			return Char == TEXT('\n') || Char == TEXT('\r');
		}

		/**
		 * The comment readers below copy the private ones of the Verse Code Model (SkipComment and its helpers), so a delete reads the comments
		 * as the Verse Code Model does. Returns true when `<#` at Offset of Text opens a block comment. `<#>` opens an indented comment
		 */
		static bool StartsBlockComment(FStringView Text, int32 Offset)
		{
			return Offset + 1 < Text.Len() && Text[Offset] == TEXT('<') && Text[Offset + 1] == TEXT('#') && (Offset + 2 >= Text.Len() || Text[Offset + 2] != TEXT('>'));
		}

		static bool StartsIndentedComment(FStringView Text, int32 Offset)
		{
			return Offset + 2 < Text.Len() && Text[Offset] == TEXT('<') && Text[Offset + 1] == TEXT('#') && Text[Offset + 2] == TEXT('>');
		}

		static int32 SkipBlockComment(FStringView Text, int32 Offset);

		/**
		 * Returns the offset of the end of the line comment at Offset of Text: the line break of its line, or of the line where a block comment
		 * opened in it closes. `<#>` is text in a comment
		 */
		static int32 SkipLineComment(FStringView Text, int32 Offset)
		{
			int32 Index = Offset + 1;
			while (Index < Text.Len() && !IsLineBreakChar(Text[Index]))
			{
				if (StartsIndentedComment(Text, Index))
				{
					Index += 3;
				}
				else if (StartsBlockComment(Text, Index))
				{
					Index = SkipBlockComment(Text, Index);
				}
				else
				{
					++Index;
				}
			}
			return Index;
		}

		/**
		 * Returns the offset after the block comment which opens at Offset of Text, or the length of Text when it does not close. A block comment
		 * can hold other block comments, and a line comment in it runs to the end of its line
		 */
		static int32 SkipBlockComment(FStringView Text, int32 Offset)
		{
			int32 Index = Offset + 2;
			while (Index < Text.Len())
			{
				if (Text[Index] == TEXT('#'))
				{
					if (Index + 1 < Text.Len() && Text[Index + 1] == TEXT('>'))
					{
						return Index + 2;
					}
					Index = SkipLineComment(Text, Index);
				}
				else if (StartsIndentedComment(Text, Index))
				{
					Index += 3;
				}
				else if (StartsBlockComment(Text, Index))
				{
					Index = SkipBlockComment(Text, Index);
				}
				else
				{
					++Index;
				}
			}
			return Text.Len();
		}

		/**
		 * Returns the offset of the end of the indented comment which opens at Offset of Text with `<#>`: the rest of its line, and each line
		 * below it which is blank or indented deeper than its own line, such as `X:int = 1 <#> note` and the indented lines under it
		 */
		static int32 SkipIndentedComment(FStringView Text, int32 Offset)
		{
			int32 LineStart = Offset;
			while (LineStart > 0 && !IsLineBreakChar(Text[LineStart - 1]))
			{
				--LineStart;
			}
			const int32 Indent = CountIndent(Text.Mid(LineStart, Offset - LineStart));
			int32 Index = SkipLineComment(Text, Offset + 2);
			while (Index < Text.Len())
			{
				int32 NextLine = Index;
				while (NextLine < Text.Len() && IsLineBreakChar(Text[NextLine]))
				{
					++NextLine;
				}
				const int32 NextIndent = CountIndent(Text.RightChop(NextLine));
				const int32 NextContent = NextLine + NextIndent;
				const bool bIsBlank = NextContent >= Text.Len() || IsLineBreakChar(Text[NextContent]);
				if (NextLine >= Text.Len() || (!bIsBlank && NextIndent <= Indent))
				{
					break;
				}
				Index = NextContent;
				while (Index < Text.Len() && !IsLineBreakChar(Text[Index]))
				{
					++Index;
				}
			}
			return Index;
		}

		/** Returns the offset after the comment of any form which starts at Offset of Text, or Offset when no comment starts there */
		static int32 SkipComment(FStringView Text, int32 Offset)
		{
			if (StartsIndentedComment(Text, Offset))
			{
				return SkipIndentedComment(Text, Offset);
			}
			if (StartsBlockComment(Text, Offset))
			{
				return SkipBlockComment(Text, Offset);
			}
			return Offset < Text.Len() && Text[Offset] == TEXT('#') ? SkipLineComment(Text, Offset) : Offset;
		}

		/** The comments of the lines of a text, with one flag for each line */
		struct FCommentLines
		{
			/** True for a line with no code */
			TBitArray<> NoCode;

			/** True for a line which ends inside a comment which goes on to the next line, such as a block comment <# #> */
			TBitArray<> EndsInComment;

			/** The text with a space in place of each character of its comments, so each offset of its code stays. The line breaks stay */
			FString Code;
		};

		/** Returns the comments of Lines, the lines of Text */
		static FCommentLines FindCommentLines(FStringView Text, TConstArrayView<FTextLine> Lines)
		{
			FCommentLines Comments{ .NoCode = TBitArray<>(false, Lines.Num()), .EndsInComment = TBitArray<>(false, Lines.Num()), .Code = FString(Text) };
			// The start and the end of each comment, in the order of Text
			TArray<TPair<int32, int32>> CommentRanges;
			for (int32 Index = 0; Index < Text.Len(); )
			{
				// A string ends with its line, and a # or a <# in it is text, as in a character literal such as '#'
				if (Text[Index] == TEXT('"'))
				{
					Index = SkipVerseString(Text, Index);
					continue;
				}
				if (Text[Index] == TEXT('\''))
				{
					Index = FMath::Max(Index + 1, SkipVerseChar(Text, Index));
					continue;
				}
				const int32 CommentEnd = SkipComment(Text, Index);
				if (CommentEnd == Index)
				{
					++Index;
					continue;
				}
				CommentRanges.Emplace(Index, CommentEnd);
				for (; Index < CommentEnd; ++Index)
				{
					if (!IsLineBreakChar(Text[Index]))
					{
						Comments.Code[Index] = TEXT(' ');
					}
				}
			}
			int32 RangeIndex = 0;
			for (int32 LineIndex = 0; LineIndex < Lines.Num(); ++LineIndex)
			{
				const FTextLine& Line = Lines[LineIndex];
				Comments.NoCode[LineIndex] = FStringView(Comments.Code).Mid(Line.Start, Line.End - Line.Start).TrimStartAndEnd().IsEmpty();
				while (RangeIndex < CommentRanges.Num() && CommentRanges[RangeIndex].Value <= Line.End)
				{
					++RangeIndex;
				}
				Comments.EndsInComment[LineIndex] = Line.End < Line.Next && RangeIndex < CommentRanges.Num() && CommentRanges[RangeIndex].Key <= Line.End;
			}
			return Comments;
		}

		static bool IsUsingLine(FStringView Line)
		{
			const FStringView Trimmed = Line.TrimStart();
			return Trimmed.StartsWith(TEXTVIEW("using"), ESearchCase::CaseSensitive) && Trimmed.Len() > 5 && !IsIdentifierChar(Trimmed[5]);
		}

		/**
		 * Chops the group which opens at the start of InOutText with <, ( or {, such as <public>, with the spaces after it. A group can hold
		 * other groups, such as (t:subtype(comparable)). Returns false when the group does not close on the line
		 */
		static bool ChopBracketGroup(FStringView& InOutText)
		{
			const TCHAR Open = InOutText[0];
			const TCHAR CloseChar = Open == TEXT('<') ? TEXT('>') : Open == TEXT('(') ? TEXT(')') : TEXT('}');
			int32 Depth = 0;
			for (int32 Index = 0; Index < InOutText.Len(); ++Index)
			{
				// A bracket in a string or a character literal is text, as in @doc("Hold (left click")
				if (InOutText[Index] == TEXT('"'))
				{
					Index = SkipVerseString(InOutText, Index) - 1;
				}
				else if (InOutText[Index] == TEXT('\''))
				{
					Index = FMath::Max(Index, SkipVerseChar(InOutText, Index) - 1);
				}
				else if (InOutText[Index] == Open)
				{
					++Depth;
				}
				else if (InOutText[Index] == CloseChar)
				{
					--Depth;
					if (Depth == 0)
					{
						InOutText.RightChopInline(Index + 1);
						InOutText.TrimStartInline();
						return true;
					}
				}
			}
			return false;
		}

		/**
		 * Chops the groups in angle brackets and in parentheses at the start of InOutText, such as <public>(t:type), with the spaces around
		 * them. Returns false when a group does not close on the line
		 */
		static bool ChopBracketGroups(FStringView& InOutText)
		{
			for (InOutText.TrimStartInline(); InOutText.StartsWith(TEXT('<')) || InOutText.StartsWith(TEXT('(')); )
			{
				if (!ChopBracketGroup(InOutText))
				{
					return false;
				}
			}
			return true;
		}

		/**
		 * Chops the attributes at the start of InOutText, such as `@editable` or `@category("Weapons")`, with the spaces after them. Returns
		 * false when the arguments of an attribute do not close on the line
		 */
		static bool ChopAttributes(FStringView& InOutText)
		{
			while (InOutText.StartsWith(TEXT('@')))
			{
				int32 NameEnd = 1;
				while (NameEnd < InOutText.Len() && IsIdentifierChar(InOutText[NameEnd]))
				{
					++NameEnd;
				}
				InOutText.RightChopInline(NameEnd);
				InOutText.TrimStartInline();
				if ((InOutText.StartsWith(TEXT('(')) || InOutText.StartsWith(TEXT('{'))) && !ChopBracketGroup(InOutText))
				{
					return false;
				}
			}
			return true;
		}

		/** The kinds of definition which a declaration search looks for */
		static TConstArrayView<FStringView> GetDeclarationKindWords(EVerseDeclarationKind Kind)
		{
			static constexpr FStringView DefinitionWords[] = { TEXTVIEW("class"), TEXTVIEW("interface"), TEXTVIEW("struct") };
			static constexpr FStringView ModuleWords[] = { TEXTVIEW("module") };
			return Kind == EVerseDeclarationKind::Module ? TConstArrayView<FStringView>(ModuleWords) : TConstArrayView<FStringView>(DefinitionWords);
		}

		/** The form of the body of a declaration, as its line shows it */
		enum class EDeclarationBodyForm : uint8
		{
			/** An indented body after a colon, such as `enemy := class:` */
			Indented,

			/** A body in braces which opens on the line, such as `rock := class{}` */
			Braces,

			/** A body in braces which opens on the next line of code, after `EState := module` */
			BracesOnNextLine,

			/** A body which the text edit cannot cut, such as code after the kind on its line */
			Unknown,
		};

		/** The start of the body of a declaration on its line */
		struct FDeclarationBody
		{
			EDeclarationBodyForm Form = EDeclarationBodyForm::Indented;

			/** The offset of the brace in the line for Braces, else INDEX_NONE */
			int32 OpenBrace = INDEX_NONE;

			/** The offset of the name in the line */
			int32 NameOffset = 0;
		};

		/**
		 * Returns the body of the declaration on LineCode of a definition of Kind named Name, such as `enemy<public> := class<concrete>(base):`,
		 * `@editable rock := class{}` or `Guns := module:`. LineCode is a line of FCommentLines::Code, with a space in place of each comment
		 * character. Unset when LineCode declares no such definition, also for a definition of another kind
		 */
		static TOptional<FDeclarationBody> FindDeclarationBody(FStringView LineCode, FStringView Name, EVerseDeclarationKind Kind)
		{
			FStringView Rest = LineCode.RightChop(CountIndent(LineCode));
			if (!ChopAttributes(Rest) || !Rest.StartsWith(Name, ESearchCase::CaseSensitive) || (Rest.Len() > Name.Len() && IsIdentifierChar(Rest[Name.Len()])))
			{
				return {};
			}
			const int32 NameOffset = LineCode.Len() - Rest.Len();
			Rest.RightChopInline(Name.Len());
			// The specifiers of the name, such as <public>, and the parameters of a parametric type, such as (t:type)
			if (!ChopBracketGroups(Rest) || !Rest.StartsWith(TEXTVIEW(":=")))
			{
				return {};
			}
			Rest.RightChopInline(2);
			Rest.TrimStartInline();
			const FStringView* KindWord = Algo::FindByPredicate(GetDeclarationKindWords(Kind), [&Rest](FStringView Candidate)
			{
				return Rest.StartsWith(Candidate, ESearchCase::CaseSensitive) && (Rest.Len() == Candidate.Len() || !IsIdentifierChar(Rest[Candidate.Len()]));
			});
			if (!KindWord)
			{
				return {};
			}
			// The comments are spaces, so a colon before a comment counts, as in `thing := class: <# note #>`
			FStringView Code = Rest.RightChop(KindWord->Len());
			// The specifiers and the parents of the kind can hold braces, such as class<scoped{/MyGame}>(base){}
			if (!ChopBracketGroups(Code))
			{
				return FDeclarationBody{ .Form = EDeclarationBodyForm::Unknown, .NameOffset = NameOffset };
			}
			if (Code.StartsWith(TEXT(':')) && Code.RightChop(1).TrimStartAndEnd().IsEmpty())
			{
				return FDeclarationBody{ .Form = EDeclarationBodyForm::Indented, .NameOffset = NameOffset };
			}
			if (Code.StartsWith(TEXT('{')))
			{
				// Code ends where LineCode ends, so its length gives the offset of the brace in LineCode
				return FDeclarationBody{ .Form = EDeclarationBodyForm::Braces, .OpenBrace = LineCode.Len() - Code.Len(), .NameOffset = NameOffset };
			}
			// A declaration of the name which the edit cannot cut still declares it, so a delete refuses it and does not leave it behind
			return FDeclarationBody{ .Form = Code.TrimEnd().IsEmpty() ? EDeclarationBodyForm::BracesOnNextLine : EDeclarationBodyForm::Unknown, .NameOffset = NameOffset };
		}

		/** Returns the count of the opening braces of Code less the count of its closing braces. Skips the braces of strings and character literals */
		static int32 CountBraceDepthChange(FStringView Code)
		{
			int32 Change = 0;
			for (int32 Index = 0; Index < Code.Len(); ++Index)
			{
				if (Code[Index] == TEXT('"'))
				{
					Index = SkipVerseString(Code, Index) - 1;
				}
				else if (Code[Index] == TEXT('\''))
				{
					Index = FMath::Max(Index, SkipVerseChar(Code, Index) - 1);
				}
				else if (Code[Index] == TEXT('{'))
				{
					++Change;
				}
				else if (Code[Index] == TEXT('}'))
				{
					--Change;
				}
			}
			return Change;
		}

		/**
		 * Returns the offset of the brace which closes the brace at OpenBrace in Code, a text of FCommentLines::Code. Skips the braces of strings
		 * and character literals. INDEX_NONE when no brace closes it
		 */
		static int32 FindClosingBrace(FStringView Code, int32 OpenBrace)
		{
			int32 Depth = 0;
			for (int32 Index = OpenBrace; Index < Code.Len(); ++Index)
			{
				if (Code[Index] == TEXT('"'))
				{
					Index = SkipVerseString(Code, Index) - 1;
				}
				else if (Code[Index] == TEXT('\''))
				{
					Index = FMath::Max(Index, SkipVerseChar(Code, Index) - 1);
				}
				else if (Code[Index] == TEXT('{'))
				{
					++Depth;
				}
				else if (Code[Index] == TEXT('}'))
				{
					--Depth;
					if (Depth == 0)
					{
						return Index;
					}
				}
			}
			return INDEX_NONE;
		}

		/** Reads the file at FilePath into OutText. Returns false and logs a warning when the read fails */
		static bool LoadVerseFile(const FString& FilePath, FString& OutText)
		{
			if (!FFileHelper::LoadFileToString(OutText, *FilePath))
			{
				UE_LOGF(LogVerseCodeActions, Warning, "Could not read '%ls'.", *FilePath);
				return false;
			}
			return true;
		}

		/** Tells the open Verse text editor of the file at FilePath to read the file again, as the delete writes the file around it */
		static void NotifyVerseFileWritten(const FString& FilePath)
		{
			if (UVerseSourceDocumentSubsystem* Documents = UVerseSourceDocumentSubsystem::Get())
			{
				Documents->NotifyFileWritten(FilePath);
			}
		}

		/**
		 * Empties the open Verse text editor of the deleted file at FilePath, as NotifyFileWritten reads only a file on disk. A save of the old
		 * text of the editor would write the deleted code again. The delete refuses a file with unsaved text in the editor, so the editor follows
		 * the empty text
		 */
		static void NotifyVerseFileDeleted(const FString& FilePath)
		{
			const UVerseSourceDocumentSubsystem* Documents = UVerseSourceDocumentSubsystem::Get();
			if (const TSharedPtr<FVerseSourceDocument> Document = Documents ? Documents->FindDocument(FPaths::ConvertRelativePathToFull(FilePath)) : nullptr)
			{
				Document->SetSavedText(FString(), FPlatformTime::Seconds());
			}
		}

		/**
		 * Opens each file of FilePaths which source control lists for edit, in one call, so a write reaches the pending changelist. A writable
		 * file can be closed in source control, as in a workspace which leaves each file writable. A file which source control does not list
		 * stays out of it, such as a file of the Intermediate folder. Returns false when source control cannot open a file which it lists
		 */
		static bool CheckOutVerseFiles(const TArray<FString>& FilePaths)
		{
			if (!USourceControlHelpers::IsEnabled())
			{
				return true;
			}
			ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
			TArray<FSourceControlStateRef> States;
			if (Provider.GetState(FilePaths, States, EStateCacheUsage::ForceUpdate) != ECommandResult::Succeeded)
			{
				UE_LOGF(LogVerseCodeActions, Warning, "Source control could not read the state of '%ls'.", *FString::Join(FilePaths, TEXT("', '")));
				return false;
			}
			TArray<FString> FilesToCheckOut;
			for (const FSourceControlStateRef& State : States)
			{
				if (!State->IsSourceControlled() || State->IsCheckedOut() || State->IsAdded())
				{
					continue;
				}
				if (!State->CanCheckout())
				{
					UE_LOGF(LogVerseCodeActions, Warning, "Source control cannot check out '%ls'.", *State->GetFilename());
					return false;
				}
				FilesToCheckOut.Add(State->GetFilename());
			}
			if (!FilesToCheckOut.IsEmpty() && Provider.Execute(ISourceControlOperation::Create<FCheckOut>(), FilesToCheckOut) != ECommandResult::Succeeded)
			{
				UE_LOGF(LogVerseCodeActions, Warning, "Source control could not check out '%ls'.", *FString::Join(FilesToCheckOut, TEXT("', '")));
				return false;
			}
			return true;
		}

		/**
		 * Puts OldText back as the file at FilePath and as its copy in the Verse IDE, after a failed edit which can have changed both, such as a
		 * revert of the file by source control, or a save which changed the copy in the Verse IDE and failed on disk
		 */
		static void RestoreVerseFile(const FString& FilePath, const FString& OldText)
		{
			auto IsOnDisk = [&FilePath, &OldText]()
			{
				FString DiskText;
				return FFileHelper::LoadFileToString(DiskText, *FilePath) && DiskText.Equals(OldText, ESearchCase::CaseSensitive);
			};
			const bool bWasOnDisk = IsOnDisk();
			const bool bWasReadOnly = IFileManager::Get().IsReadOnly(*FilePath);
			// The old text goes back also when source control cannot open the file, as the file must not keep the failed edit
			if (!bWasOnDisk)
			{
				CheckOutVerseFiles({ FilePath });
			}
			// The editor compiler refuses to save the copy in the Verse IDE of a read-only file, also of a file whose disk text is OldText already
			FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*FilePath, /*bNewReadOnlyValue=*/ false);
			if (UVerseCodeModelSubsystem* CodeModelSubsystem = UVerseCodeModelSubsystem::Get())
			{
				CodeModelSubsystem->GetMutableCodeModel().Source().SaveSourceText(FilePath, OldText);
			}
			if (!IsOnDisk() && !FFileHelper::SaveStringToFile(OldText, *FilePath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
			{
				UE_LOGF(LogVerseCodeActions, Warning, "Could not restore '%ls'.", *FilePath);
			}
			// A file which needed no write keeps its read-only flag, as source control leaves a closed file read-only
			if (bWasOnDisk && bWasReadOnly)
			{
				FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*FilePath, /*bNewReadOnlyValue=*/ true);
			}
			NotifyVerseFileWritten(FilePath);
		}

		/**
		 * Writes Text as the file at FilePath, checked out already, through the Verse IDE when the Verse Code Model is loaded, so a Verse build
		 * which reads the copy held by the Verse IDE also reads the new text
		 */
		static bool WriteCheckedOutVerseFile(const FString& FilePath, const FString& Text)
		{
			UVerseCodeModelSubsystem* CodeModelSubsystem = UVerseCodeModelSubsystem::Get();
			// With no Verse IDE, such as before the first Verse build, the Verse Code Model writes nothing and no IDE copy can go stale. A compiler
			// of the Verse Code Model other than the one of the editor keeps the text in memory only, so the disk is checked after the save
			FString OldText;
			const bool bHasOldText = FFileHelper::LoadFileToString(OldText, *FilePath);
			if (CodeModelSubsystem)
			{
				CodeModelSubsystem->GetMutableCodeModel().Source().SaveSourceText(FilePath, Text);
			}
			FString DiskText;
			const bool bIsWritten = (FFileHelper::LoadFileToString(DiskText, *FilePath) && DiskText.Equals(Text, ESearchCase::CaseSensitive))
				|| FFileHelper::SaveStringToFile(Text, *FilePath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
			if (!bIsWritten)
			{
				// A failed save can still change the copy in the Verse IDE, so the copy gets the old text back for the next build
				if (bHasOldText)
				{
					RestoreVerseFile(FilePath, OldText);
				}
				UE_LOGF(LogVerseCodeActions, Warning, "Could not write '%ls'.", *FilePath);
			}
			else
			{
				// The Verse build reads the .verse files which the asset registry lists, and the registry lists a new file only after its directory
				// watcher finds it, as the Verse Explorer tells the registry of each file which it adds
				IAssetRegistry* AssetRegistry = IAssetRegistry::Get();
				if (!bHasOldText && AssetRegistry)
				{
					AssetRegistry->VerseCreated(FilePath);
				}
				NotifyVerseFileWritten(FilePath);
			}
			return bIsWritten;
		}

		/**
		 * Marks the new files at FilePaths for add in source control, in one call, so the pending changelist which deletes the old files also
		 * holds the new ones, as the Verse Explorer does. Returns false when source control refuses, as the old files must then stay
		 */
		static bool MarkVerseFilesForAdd(const TArray<FString>& FilePaths)
		{
			if (!FilePaths.IsEmpty() && USourceControlHelpers::IsEnabled() && !USourceControlHelpers::MarkFilesForAdd(FilePaths, /*bSilent*/ true))
			{
				UE_LOGF(LogVerseCodeActions, Warning, "Source control could not add '%ls'.", *FString::Join(FilePaths, TEXT("', '")));
				return false;
			}
			return true;
		}

		/** Checks out the file at FilePath, then writes Text as the file, as WriteCheckedOutVerseFile does */
		static bool WriteVerseFile(const FString& FilePath, const FString& Text)
		{
			return CheckOutVerseFiles({ FilePath }) && WriteCheckedOutVerseFile(FilePath, Text);
		}

		/**
		 * Deletes the file at FilePath in source control and on disk. First empties the copy of the file in the Verse IDE, so a Verse build
		 * which reads that copy finds no code either
		 */
		static bool DeleteVerseFile(const FString& FilePath)
		{
			UVerseCodeModelSubsystem* CodeModelSubsystem = UVerseCodeModelSubsystem::Get();
			FString OldText;
			const bool bHasOldText = FFileHelper::LoadFileToString(OldText, *FilePath);
			// A file which is read-only is not checked out, and the code below makes it writable for the save of the empty text
			const bool bWasReadOnly = IFileManager::Get().IsReadOnly(*FilePath);
			if (CodeModelSubsystem && bHasOldText)
			{
				FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*FilePath, /*bNewReadOnlyValue=*/ false);
				CodeModelSubsystem->GetMutableCodeModel().Source().SaveSourceText(FilePath, FString());
			}
			// A file which stays gets its text back, and a file which was not checked out gets its read-only flag back, as source control
			// leaves a closed file read-only
			auto RestoreFile = [&FilePath, &OldText, bHasOldText, bWasReadOnly]()
			{
				if (bHasOldText)
				{
					RestoreVerseFile(FilePath, OldText);
				}
				if (bWasReadOnly)
				{
					FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*FilePath, /*bNewReadOnlyValue=*/ true);
				}
			};
			// Perforce cannot delete an opened file, therefore MarkFileForDelete reverts it first, also when the delete then fails. When
			// MarkFileForDelete fails, the file gets its text back, as a file deleted on disk alone stays in the depot
			if (USourceControlHelpers::IsEnabled() && !USourceControlHelpers::MarkFileForDelete(FilePath, /*bSilent*/ true))
			{
				RestoreFile();
				UE_LOGF(LogVerseCodeActions, Warning, "Source control could not delete '%ls'.", *FilePath);
				return false;
			}
			if (!IFileManager::Get().Delete(*FilePath, /*RequireExists=*/ false, /*EvenReadOnly=*/ true))
			{
				RestoreFile();
				UE_LOGF(LogVerseCodeActions, Warning, "Could not delete '%ls'.", *FilePath);
				return false;
			}
			if (IAssetRegistry* AssetRegistry = IAssetRegistry::Get())
			{
				AssetRegistry->VerseDeleted(FilePath);
			}
			NotifyVerseFileDeleted(FilePath);
			return true;
		}

		/**
		 * Deletes the file at FilePath, a new file written by the edit, as DeleteVerseFile does. A new file which source control refuses to
		 * delete is in no changelist yet, so it goes from the disk and from the Verse IDE alone
		 */
		static bool DeleteWrittenVerseFile(const FString& FilePath)
		{
			if (DeleteVerseFile(FilePath))
			{
				return true;
			}
			// DeleteVerseFile gave the copy in the Verse IDE its text back. The file keeps that text when it stays on disk
			FString OldText;
			const bool bHasOldText = FFileHelper::LoadFileToString(OldText, *FilePath);
			UVerseCodeModelSubsystem* CodeModelSubsystem = UVerseCodeModelSubsystem::Get();
			if (CodeModelSubsystem && bHasOldText)
			{
				CodeModelSubsystem->GetMutableCodeModel().Source().SaveSourceText(FilePath, FString());
			}
			if (!IFileManager::Get().Delete(*FilePath, /*RequireExists=*/ false, /*EvenReadOnly=*/ true))
			{
				if (CodeModelSubsystem && bHasOldText)
				{
					RestoreVerseFile(FilePath, OldText);
				}
				UE_LOGF(LogVerseCodeActions, Warning, "Could not delete '%ls', a new file of the edit.", *FilePath);
				return false;
			}
			if (IAssetRegistry* AssetRegistry = IAssetRegistry::Get())
			{
				AssetRegistry->VerseDeleted(FilePath);
			}
			NotifyVerseFileDeleted(FilePath);
			return true;
		}

		/** Reads the file at FilePath again and finds the declaration at NamePath in it, as an earlier delete of the same edit can change the file */
		static TOptional<FVerseDeclarationBlock> ReloadVerseDeclaration(const FString& FilePath, TConstArrayView<FString> NamePath, EVerseDeclarationKind Kind, FString& OutText)
		{
			TOptional<FVerseDeclarationBlock> Block;
			if (LoadVerseFile(FilePath, OutText))
			{
				Block = FindVerseDeclaration(OutText, NamePath, Kind);
			}
			if (!Block.IsSet())
			{
				UE_LOGF(LogVerseCodeActions, Warning, "Could not find '%ls' in '%ls' again.", *FString::Join(NamePath, TEXT(".")), *FilePath);
			}
			return Block;
		}

		/** Returns the verb of the reasons of the declaration search, which serves each edit */
		static FText GetDeclarationEditVerb()
		{
			return LOCTEXT("EditVerb", "edit");
		}

		/**
		 * Returns the reason why the edit of Kind on the item Name cannot change the file at FilePath now, with the Packages and the Plugins of
		 * the edit, else an empty text. A delete runs after its dialog, and the disk can change while the dialog is open, such as a link made in
		 * the place of a folder
		 */
		static FText FindFileEditError(EVerseEditKind EditKind, const FString& Name, const FString& FilePath, TConstArrayView<FVersePackagePath> Packages, TConstArrayView<FVersePackagePath> Plugins)
		{
			const FDiskEditCheck Check = CheckDiskEdit(FilePath, EDiskEditScope::Path, Packages, Plugins);
			return Check.Block == EDiskEditBlock::None ? FText() : MakeDiskEditError(GetVerseEditVerb(EditKind), Name, Check);
		}

		/** Tells the user that the edit of Kind on the item Name failed, as the reason of a failed write is in the log only */
		static void OpenEditFailedDialog(EVerseEditKind EditKind, const FString& Name)
		{
			FMessageDialog::Open(EAppMsgType::Ok, FText::Format(LOCTEXT("EditFailed", "Cannot {0} ``{1}``. The Output Log gives the reason."),
				GetVerseEditVerb(EditKind), FText::FromString(Name)));
		}

		/**
		 * Returns the Verse path of the module of the folder at the full path Folder, from the deepest package of Packages which holds it, such
		 * as /MyGame/Props for the folder Props of the package /MyGame. Empty when no package of Packages holds the folder
		 */
		static FString FindFolderVersePath(const FString& Folder, TConstArrayView<FVersePackagePath> Packages)
		{
			const FVersePackagePath* Root = FindRootOfDiskPath(Folder, Packages, {});
			if (!Root)
			{
				return FString();
			}
			FString RootDir = FPaths::ConvertRelativePathToFull(Root->DirPath);
			FPaths::NormalizeDirectoryName(RootDir);
			FString FolderVersePath(TrimVersePathEnd(Root->VersePath));
			if (!IsSameFolder(Folder, RootDir))
			{
				FString RelativeFolder = Folder;
				if (!FPaths::MakePathRelativeTo(RelativeFolder, *(RootDir / TEXT(""))))
				{
					return FString();
				}
				FolderVersePath /= RelativeFolder;
			}
			return FolderVersePath;
		}

		/**
		 * Returns the names from the top level of the file at FilePath to the definition at VersePath, such as {"Inline", "thing"} for
		 * /MyGame/Props/Inline/thing in a file of the folder Props. Unset when no Verse package holds the folder of the file, or when the module
		 * of the folder is not above VersePath
		 */
		static TOptional<TArray<FString>> FindNamePathInFile(const FString& FilePath, FStringView VersePath)
		{
			const FString FolderVersePath = FindFolderVersePath(FPaths::GetPath(FPaths::ConvertRelativePathToFull(FilePath)), GatherVerseEditSources().Packages);
			if (FolderVersePath.IsEmpty() || !IsAtOrBelowVersePath(VersePath, FolderVersePath) || IsSameVersePath(VersePath, FolderVersePath))
			{
				return {};
			}
			TArray<FString> NamePath;
			FString(VersePath.RightChop(FolderVersePath.Len())).ParseIntoArray(NamePath, TEXT("/"));
			return NamePath;
		}

		/**
		 * Returns true when the file at FilePath holds Text on disk, or when no file is at FilePath and Text holds no definition, as a save
		 * deletes a file left with only its `using` lines
		 */
		static bool IsTextOnDisk(const FString& FilePath, const FString& Text)
		{
			if (FilePath.IsEmpty())
			{
				return false;
			}
			const FString FullPath = FPaths::ConvertRelativePathToFull(FilePath);
			if (!IFileManager::Get().FileExists(*FullPath))
			{
				return HoldsNoVerseDefinition(Text);
			}
			FString DiskText;
			return FFileHelper::LoadFileToString(DiskText, *FullPath) && DiskText.Equals(Text, ESearchCase::CaseSensitive);
		}

		/**
		 * Returns true when the edit of the Verse Code Model at the modified Path is not on disk yet. The Verse Code Model keeps a saved edit
		 * modified until the next Verse build, so a save which would write the text already on disk has nothing to write
		 */
		static bool IsEditUnsaved(const FVerseCodeModel& CodeModel, const UE::Core::FVersePath& Path)
		{
			if (CodeModel.Held().GetVersePathKind(Path) == ::EVersePathKind::Module)
			{
				// A module whose files the Verse Code Model cannot make counts as unsaved
				TMap<FString, FString> TextsByFilePath;
				if (!CodeModel.Source().RegenerateModuleSourceTexts(Path, TextsByFilePath) || TextsByFilePath.IsEmpty())
				{
					return true;
				}
				for (const TPair<FString, FString>& TextByFilePath : TextsByFilePath)
				{
					if (!IsTextOnDisk(TextByFilePath.Key, TextByFilePath.Value))
					{
						return true;
					}
				}
				return false;
			}
			const FString FilePath = CodeModel.Source().GetClassSourceFilePath(Path);
			FString Text;
			if (CodeModel.Source().RegenerateClassSourceText(Path, Text))
			{
				return !IsTextOnDisk(FilePath, Text);
			}
			// A removed class has no text to make. Its save leaves the declaration of the class out of its file, or deletes the file, and the
			// other code of the file can still use the name of the class, or declare it in another inline module
			const TOptional<TArray<FString>> NamePath = FilePath.IsEmpty() ? TOptional<TArray<FString>>() : FindNamePathInFile(FilePath, Path.ToString());
			if (CodeModel.Query().GetVersePathKind(Path) != ::EVersePathKind::Unknown || !NamePath.IsSet())
			{
				return true;
			}
			const FString FullFilePath = FPaths::ConvertRelativePathToFull(FilePath);
			if (!IFileManager::Get().FileExists(*FullFilePath))
			{
				return false;
			}
			// A file which does not read can still hold the class
			FString DiskText;
			return !FFileHelper::LoadFileToString(DiskText, *FullFilePath) || SearchVerseDeclaration(DiskText, *NamePath, EVerseDeclarationKind::Definition).bIsDeclared;
		}

		/**
		 * Returns true when the file at FilePath holds on disk the text which the Verse Code Model holds for it: the text of the last Verse build
		 * of a definition of VersePaths, the text of a save of a class of VersePaths, or the saved text of the Verse text editor for a file
		 * adopted from it. A save of the Verse Code Model writes the file from that text, so it loses no change of the disk then. Returns false
		 * when the file does not read, as the save would write it again, and for an adopted file with no open editor
		 */
		static bool IsFileAsCodeModelHolds(const FVerseCodeModel& CodeModel, const FString& FilePath, TConstArrayView<UE::Core::FVersePath> VersePaths)
		{
			const FString FullFilePath = FPaths::ConvertRelativePathToFull(FilePath);
			FString DiskText;
			if (!FFileHelper::LoadFileToString(DiskText, *FullFilePath))
			{
				return false;
			}
			// The Verse text editor compares the texts with no difference of line breaks, as a save and the disk can differ only in them
			const FString NormalizedDiskText = FVerseSourceDocument::NormalizeText(DiskText);
			auto IsDiskText = [&NormalizedDiskText](const FString& Text) { return NormalizedDiskText.Equals(FVerseSourceDocument::NormalizeText(Text), ESearchCase::CaseSensitive); };
			// The save of a class of a file adopted from the Verse text editor writes over the text of the editor, which its save put on disk
			if (CodeModel.Source().IsFileAdopted(FullFilePath))
			{
				const UVerseSourceDocumentSubsystem* Documents = UVerseSourceDocumentSubsystem::Get();
				const TSharedPtr<FVerseSourceDocument> Document = Documents ? Documents->FindDocument(FullFilePath) : nullptr;
				return Document.IsValid() && IsDiskText(Document->GetSavedText());
			}
			return Algo::AnyOf(VersePaths, [&CodeModel, &IsDiskText](const UE::Core::FVersePath& VersePath)
			{
				FString SavedText;
				return IsDiskText(CodeModel.Source().GetSourceText(VersePath)) || (CodeModel.Source().RegenerateClassSourceText(VersePath, SavedText) && IsDiskText(SavedText));
			});
		}

		/**
		 * Returns the full paths of the files which the last Verse build read for the classes of ClassPaths, and for the data members and the
		 * functions of the modules of ModulePaths. The save of a removed module writes such files. The Verse Code Model gives no file for a
		 * declaration of a module with no member, such as `Inline := module{}`, a known limitation
		 */
		static TArray<FString> FindMemberFiles(const FVerseCodeModel& CodeModel, TConstArrayView<UE::Core::FVersePath> ClassPaths, TConstArrayView<UE::Core::FVersePath> ModulePaths)
		{
			TArray<FString> FilePaths;
			auto AddFilePath = [&FilePaths](const FString& FilePath)
			{
				if (!FilePath.IsEmpty())
				{
					FilePaths.AddUnique(FPaths::ConvertRelativePathToFull(FilePath));
				}
			};
			for (const UE::Core::FVersePath& ClassPath : ClassPaths)
			{
				AddFilePath(CodeModel.Source().GetClassSourceFilePath(ClassPath));
			}
			for (const UE::Core::FVersePath& ModulePath : ModulePaths)
			{
				const TSharedPtr<FVerseCodeModelVerseModule> Module = CodeModel.FindModule(ModulePath).Pin();
				if (!Module.IsValid())
				{
					continue;
				}
				for (const TSharedRef<const FVerseCodeModelField>& Field : Module->GetFields())
				{
					AddFilePath(CodeModel.Source().GetSourceFilePath(Field->GetVersePath()));
				}
				for (const TSharedRef<const FVerseCodeModelFunction>& Function : Module->GetFunctions())
				{
					AddFilePath(CodeModel.Source().GetSourceFilePath(Function->GetVersePath(), Function->GetSignature()));
				}
			}
			return FilePaths;
		}

		/**
		 * Returns the full path of each file which UE::VerseCodeModel::SaveThroughSourceControl writes for SavedPaths, with the Verse path of a
		 * definition which the file declares: the file of a class, and the file of each changed data member and function of a module
		 */
		static TArray<TPair<FString, UE::Core::FVersePath>> FindSavedFiles(const FVerseCodeModel& CodeModel, TConstArrayView<UE::Core::FVersePath> SavedPaths)
		{
			TArray<TPair<FString, UE::Core::FVersePath>> SavedFiles;
			auto AddSavedFile = [&SavedFiles](const FString& FilePath, const UE::Core::FVersePath& VersePath)
			{
				const FString FullFilePath = FilePath.IsEmpty() ? FString() : FPaths::ConvertRelativePathToFull(FilePath);
				if (!FullFilePath.IsEmpty() && !SavedFiles.ContainsByPredicate([&FullFilePath](const TPair<FString, UE::Core::FVersePath>& SavedFile) { return SavedFile.Key == FullFilePath; }))
				{
					SavedFiles.Emplace(FullFilePath, VersePath);
				}
			};
			// The same files as SaveThroughSourceControl
			for (const UE::Core::FVersePath& SavedPath : SavedPaths)
			{
				if (CodeModel.Query().GetVersePathKind(SavedPath) != ::EVersePathKind::Module)
				{
					AddSavedFile(CodeModel.Source().GetClassSourceFilePath(SavedPath), SavedPath);
					continue;
				}
				const TSharedPtr<FVerseCodeModelVerseModule> Module = CodeModel.FindModule(SavedPath).Pin();
				if (!Module.IsValid())
				{
					continue;
				}
				if (Module->IsDeclarationAdded())
				{
					AddSavedFile(CodeModel.Source().GetSourceFilePath(SavedPath), SavedPath);
					continue;
				}
				for (const TSharedRef<const FVerseCodeModelField>& Field : Module->GetFields())
				{
					if (Field->IsModified())
					{
						AddSavedFile(CodeModel.Source().GetSourceFilePath(Field->GetVersePath()), Field->GetVersePath());
					}
				}
				for (const TSharedRef<const FVerseCodeModelFunction>& Function : Module->GetFunctions())
				{
					if (Function->IsModified())
					{
						AddSavedFile(CodeModel.Source().GetSourceFilePath(Function->GetVersePath(), Function->GetSignature()), Function->GetVersePath());
					}
				}
			}
			return SavedFiles;
		}

		/** Returns true when an open Verse text editor of the file at FilePath holds text which is not saved */
		static bool HasUnsavedDocumentText(const FString& FilePath)
		{
			const UVerseSourceDocumentSubsystem* Documents = UVerseSourceDocumentSubsystem::Get();
			const TSharedPtr<FVerseSourceDocument> Document = Documents ? Documents->FindDocument(FPaths::ConvertRelativePathToFull(FilePath)) : nullptr;
			return Document.IsValid() && Document->HasUnsavedText();
		}

		/** Returns the text of an open Verse text editor of the file at FilePath when the text is not saved, else an empty string */
		static FString FindUnsavedDocumentText(const FString& FilePath)
		{
			const UVerseSourceDocumentSubsystem* Documents = UVerseSourceDocumentSubsystem::Get();
			const TSharedPtr<FVerseSourceDocument> Document = Documents ? Documents->FindDocument(FPaths::ConvertRelativePathToFull(FilePath)) : nullptr;
			return Document.IsValid() && Document->HasUnsavedText() ? Document->GetText() : FString();
		}

		/** Returns Text, the text of the file at FilePath, with each full name of Changes rewritten by RewriteVerseFullNames */
		static FString RewriteVerseFullNamesOfFile(const FString& Text, const FString& FilePath, TConstArrayView<FVersePackagePath> Packages,
			TConstArrayView<FVersePathChange> Changes)
		{
			// The folders below the package are its modules. A file which moved with its module reads its names from its new folder, where the
			// dotted names of the module still resolve
			const FString ScopeVersePath = FindFolderVersePath(FPaths::GetPath(FilePath), Packages);
			FString NewText = Text;
			for (const FVersePathChange& Change : Changes)
			{
				NewText = RewriteVerseFullNames(NewText, ScopeVersePath, Change);
			}
			return NewText;
		}

		/**
		 * Returns true when UnsavedPaths, the unsaved edits of the Verse Code Model, hold an edit of a definition of the file at FilePath, other
		 * than of the item at IgnoredVersePath or below it, such as an edit in the Verse Class Editor, or when an open Verse text editor holds
		 * unsaved text of the file. The next Verse build drops such an edit of the Verse Code Model, and a write of the file puts the unsaved text of the
		 * text editor over the new file
		 */
		static bool HasUnsavedEdit(const FString& FilePath, TConstArrayView<UE::Core::FVersePath> UnsavedPaths, FStringView IgnoredVersePath = FStringView())
		{
			if (HasUnsavedDocumentText(FilePath))
			{
				return true;
			}
			const UVerseCodeModelSubsystem* CodeModelSubsystem = UVerseCodeModelSubsystem::Get();
			if (!CodeModelSubsystem)
			{
				return false;
			}
			const FVerseCodeModel& CodeModel = CodeModelSubsystem->GetCodeModel();
			auto IsFile = [&FilePath](const FString& ModifiedFilePath)
			{
				return !ModifiedFilePath.IsEmpty() && FPaths::IsSamePath(FPaths::ConvertRelativePathToFull(ModifiedFilePath), FilePath);
			};
			for (const UE::Core::FVersePath& Path : UnsavedPaths)
			{
				if (!IgnoredVersePath.IsEmpty() && IsAtOrBelowVersePath(Path.ToString(), IgnoredVersePath))
				{
					continue;
				}
				// A module which a build has seen has no file of its own. Each of its modified data members and functions has its file, as in
				// UE::VerseCodeModel::SaveThroughSourceControl
				const TSharedPtr<FVerseCodeModelVerseModule> Module = CodeModel.Query().GetVersePathKind(Path) == ::EVersePathKind::Module
					? CodeModel.FindModule(Path).Pin() : TSharedPtr<FVerseCodeModelVerseModule>();
				if (!Module.IsValid() || Module->IsDeclarationAdded())
				{
					if (IsFile(CodeModel.Source().GetSourceFilePath(Path)))
					{
						return true;
					}
					continue;
				}
				for (const TSharedRef<const FVerseCodeModelField>& Field : Module->GetFields())
				{
					if (Field->IsModified() && IsFile(CodeModel.Source().GetSourceFilePath(Field->GetVersePath())))
					{
						return true;
					}
				}
				for (const TSharedRef<const FVerseCodeModelFunction>& Function : Module->GetFunctions())
				{
					if (Function->IsModified() && IsFile(CodeModel.Source().GetSourceFilePath(Function->GetVersePath(), Function->GetSignature())))
					{
						return true;
					}
				}
			}
			return false;
		}

		/** Returns the reason why the edit of Kind on the item Name cannot run, as EditedName, a definition or a file, has unsaved changes */
		static FText MakeUnsavedEditError(EVerseEditKind EditKind, const FString& Name, const FString& EditedName)
		{
			return FText::Format(LOCTEXT("UnsavedEdit", "Cannot {0} ``{1}``: ``{2}`` has unsaved changes. Save them first."),
				GetVerseEditVerb(EditKind), FText::FromString(Name), FText::FromString(EditedName));
		}

		/**
		 * Returns why the edit of Kind on Item through the Verse Code Model cannot run, when the save of the edit would also write another unsaved
		 * edit of UnsavedPaths, such as an edit of another class of a file of FilePaths, the files of Item, in the Verse Class Editor. Unset
		 * otherwise
		 */
		static TOptional<FText> FindSavedWithError(EVerseEditKind EditKind, const FVerseEditItem& Item, TConstArrayView<FString> FilePaths, TConstArrayView<UE::Core::FVersePath> UnsavedPaths)
		{
			const UVerseCodeModelSubsystem* CodeModelSubsystem = UVerseCodeModelSubsystem::Get();
			UE::Core::FVersePath Path;
			if (!CodeModelSubsystem || !UE::Core::FVersePath::TryMake(Path, Item.VersePath))
			{
				return {};
			}
			// FVerseCodeModel::Save writes each file whole, with each other modified edit of it, and GatherSavedWith lists those edits
			TArray<UE::Core::FVersePath> SavedPaths;
			CodeModelSubsystem->GetCodeModel().Query().GatherSavedWith(Path, SavedPaths);
			const UE::Core::FVersePath* OtherPath = SavedPaths.FindByPredicate([&Item, &UnsavedPaths](const UE::Core::FVersePath& SavedPath)
			{
				return !IsAtOrBelowVersePath(SavedPath.ToString(), Item.VersePath) && UnsavedPaths.Contains(SavedPath);
			});
			// GatherSavedWith finds the other edits of the file only for a class which the Verse Code Model holds already
			const FString* EditedFilePath = FilePaths.FindByPredicate([&Item, &UnsavedPaths](const FString& FilePath) { return !FilePath.IsEmpty() && HasUnsavedEdit(FilePath, UnsavedPaths, Item.VersePath); });
			if (!OtherPath && !EditedFilePath)
			{
				return {};
			}
			return MakeUnsavedEditError(EditKind, Item.Name, OtherPath ? OtherPath->ToString() : FPaths::GetCleanFilename(*EditedFilePath));
		}

		/** Returns why a text edit of the file at FilePath cannot run, when HasUnsavedEdit is true for it. Unset otherwise */
		static TOptional<FText> FindUnsavedEditError(EVerseEditKind EditKind, const FString& Name, const FString& FilePath, TConstArrayView<UE::Core::FVersePath> UnsavedPaths)
		{
			if (!HasUnsavedEdit(FilePath, UnsavedPaths))
			{
				return {};
			}
			return MakeUnsavedEditError(EditKind, Name, FPaths::GetCleanFilename(FilePath));
		}

		/** Returns true when the character at Index of Text follows an odd count of backslashes, as in "\"" but not in "\\" */
		static bool IsEscaped(FStringView Text, int32 Index)
		{
			int32 NumBackslashes = 0;
			while (Index - NumBackslashes > 0 && Text[Index - NumBackslashes - 1] == TEXT('\\'))
			{
				++NumBackslashes;
			}
			return NumBackslashes % 2 == 1;
		}

		static FString JoinLevels(TConstArrayView<FString> Levels, int32 First, const TCHAR* Separator)
		{
			return FString::Join(Levels.RightChop(First), Separator);
		}

		/** The domain and the levels below it of a Verse path, such as MyGame and {Props, Rock} for /MyGame/Props/Rock */
		struct FVersePathLevels
		{
			FString Domain;
			TArray<FString> Levels;
		};

		static FVersePathLevels SplitVersePath(FStringView VersePath)
		{
			TArray<FString> Parts;
			FString(VersePath).ParseIntoArray(Parts, TEXT("/"));
			FVersePathLevels Path;
			if (!Parts.IsEmpty())
			{
				Path.Domain = Parts[0];
				Path.Levels = TArray<FString>(TConstArrayView<FString>(Parts).RightChop(1));
			}
			return Path;
		}

		/**
		 * Returns the Verse paths of the `using { /path }` lines of Text at the start of a line, outside comments, as an indented `using`
		 * belongs to an inline module. A qualified form, such as (/MyGame:)Props, gives /MyGame/Props. A form qualified by a name, such as
		 * (Corpus:)Digest, gives no path, as only the Verse build resolves the name
		 */
		static TArray<FString> FindUsingPaths(FStringView Text)
		{
			const TArray<FTextLine> Lines = SplitTextLines(Text);
			const FString Code = FindCommentLines(Text, Lines).Code;
			TArray<FString> Paths;
			for (const FTextLine& Line : Lines)
			{
				const FStringView LineCode = FStringView(Code).Mid(Line.Start, Line.End - Line.Start);
				int32 Open = INDEX_NONE;
				int32 Close = INDEX_NONE;
				if (!LineCode.IsEmpty() && !FChar::IsWhitespace(LineCode[0]) && IsUsingLine(LineCode) && LineCode.FindChar(TEXT('{'), Open) && LineCode.FindLastChar(TEXT('}'), Close) && Close > Open)
				{
					const FStringView Path = LineCode.Mid(Open + 1, Close - Open - 1).TrimStartAndEnd();
					int32 QualifierEnd = INDEX_NONE;
					if (Path.StartsWith(TEXTVIEW("(/")) && Path.FindChar(TEXT(')'), QualifierEnd) && QualifierEnd > 1 && Path[QualifierEnd - 1] == TEXT(':'))
					{
						Paths.Add(FString(Path.Mid(1, QualifierEnd - 2)) / FString(Path.RightChop(QualifierEnd + 1).TrimStart()).Replace(TEXT("."), TEXT("/")));
					}
					else if (Path.StartsWith(TEXT('/')))
					{
						Paths.Add(FString(Path));
					}
				}
			}
			return Paths;
		}
	} // namespace Private

	TArray<UE::Core::FVersePath> FindUnsavedVersePaths()
	{
		TArray<UE::Core::FVersePath> Paths;
		const UVerseCodeModelSubsystem* CodeModelSubsystem = UVerseCodeModelSubsystem::Get();
		if (!CodeModelSubsystem)
		{
			return Paths;
		}
		const FVerseCodeModel& CodeModel = CodeModelSubsystem->GetCodeModel();
		CodeModel.Held().GatherModifiedVersePaths(Paths);
		Paths.RemoveAll([&CodeModel](const UE::Core::FVersePath& Path) { return !Private::IsEditUnsaved(CodeModel, Path); });
		return Paths;
	}

	FVerseDeclarationSearch SearchVerseDeclaration(FStringView Text, TConstArrayView<FString> NamePath, EVerseDeclarationKind Kind)
	{
		using namespace Private;

		const TArray<FTextLine> Lines = SplitTextLines(Text);
		const FCommentLines Comments = FindCommentLines(Text, Lines);
		const TBitArray<>& CommentLines = Comments.NoCode;
		auto LineText = [&Text, &Lines](int32 Index)
		{
			return Text.Mid(Lines[Index].Start, Lines[Index].End - Lines[Index].Start);
		};
		// The lines of the body of the current scope: the whole file, then the body of each module of NamePath
		int32 FirstLine = 0;
		int32 EndLine = Lines.Num();
		FVerseDeclarationBlock Block;
		for (int32 NameIndex = 0; NameIndex < NamePath.Num(); ++NameIndex)
		{
			const FString& Name = NamePath[NameIndex];
			int32 BodyIndent = INDEX_NONE;
			int32 FoundLine = INDEX_NONE;
			FDeclarationBody FoundBody;
			int32 BraceDepth = 0;
			for (int32 Index = FirstLine; Index < EndLine; ++Index)
			{
				if (CommentLines[Index])
				{
					continue;
				}
				const FStringView Line = LineText(Index);
				// The definitions of a scope share the indentation of the first definition. A deeper line belongs to the body of a definition
				const int32 Indent = CountIndent(Line);
				if (BodyIndent == INDEX_NONE)
				{
					BodyIndent = Indent;
				}
				const FStringView Code = FStringView(Comments.Code).Mid(Lines[Index].Start, Lines[Index].End - Lines[Index].Start);
				// A line inside a body in braces belongs to that body also at the indentation of the scope, as in `Other := module{` then `Guns := module{}`
				const bool bIsInBraces = BraceDepth > 0;
				BraceDepth += CountBraceDepthChange(Code);
				// Each name above the item is an inline module around it
				const EVerseDeclarationKind NameKind = NameIndex == NamePath.Num() - 1 ? Kind : EVerseDeclarationKind::Module;
				TOptional<FDeclarationBody> Body = Indent == BodyIndent && !bIsInBraces ? FindDeclarationBody(Code, Name, NameKind) : TOptional<FDeclarationBody>();
				if (!Body.IsSet())
				{
					continue;
				}
				// A block covers whole lines, so a declaration after a comment on its line, such as `note #> stone := class{}`, would take a part
				// of the comment
				if (CountIndent(Code) != Indent)
				{
					return { .bIsDeclared = true };
				}
				if (FoundLine != INDEX_NONE)
				{
					return { .bIsDeclared = true };
				}
				FoundLine = Index;
				FoundBody = Body.GetValue();
			}
			if (FoundLine == INDEX_NONE)
			{
				return {};
			}
			int32 OpenBrace = INDEX_NONE;
			if (FoundBody.Form == EDeclarationBodyForm::Unknown)
			{
				// A scope of an unknown form declares the item when its code below holds the name, as for a scope in braces
				const int32 ScopeEnd = EndLine < Lines.Num() ? Lines[EndLine].Start : Text.Len();
				const bool bHoldsItem = NameIndex == NamePath.Num() - 1
					|| ContainsVerseName(FStringView(Comments.Code).Mid(Lines[FoundLine].Start, ScopeEnd - Lines[FoundLine].Start), NamePath.Last());
				return { .bIsDeclared = bHoldsItem };
			}
			if (FoundBody.Form == EDeclarationBodyForm::Braces)
			{
				OpenBrace = Lines[FoundLine].Start + FoundBody.OpenBrace;
			}
			else if (FoundBody.Form == EDeclarationBodyForm::BracesOnNextLine)
			{
				int32 BraceLine = FoundLine + 1;
				while (BraceLine < EndLine && CommentLines[BraceLine])
				{
					++BraceLine;
				}
				const FStringView BraceCode = BraceLine < EndLine ? FStringView(Comments.Code).Mid(Lines[BraceLine].Start, Lines[BraceLine].End - Lines[BraceLine].Start) : FStringView();
				if (!BraceCode.TrimStart().StartsWith(TEXT('{')))
				{
					return { .bIsDeclared = true };
				}
				OpenBrace = Lines[BraceLine].Start + CountIndent(BraceCode);
			}
			int32 LastBodyLine = FoundLine;
			if (OpenBrace != INDEX_NONE)
			{
				const int32 CloseBrace = FindClosingBrace(Comments.Code, OpenBrace);
				// The search of a name below a scope reads the indented lines of the scope, so it cannot cut an item from a scope in braces. The
				// scope declares the item only when its code holds the name, as an empty scope such as `Shooter := module{}` does not
				if (NameIndex < NamePath.Num() - 1)
				{
					const int32 InsideEnd = CloseBrace == INDEX_NONE ? Text.Len() : CloseBrace;
					return { .bIsDeclared = ContainsVerseName(FStringView(Comments.Code).Mid(OpenBrace + 1, InsideEnd - OpenBrace - 1), NamePath.Last()) };
				}
				if (CloseBrace == INDEX_NONE)
				{
					return { .bIsDeclared = true };
				}
				while (Lines[LastBodyLine].End <= CloseBrace)
				{
					++LastBodyLine;
				}
				// A block covers whole lines, so a block with code after its closing brace, such as `rock := class{} stone := class{}`, would take that code
				if (!FStringView(Comments.Code).Mid(CloseBrace + 1, Lines[LastBodyLine].End - CloseBrace - 1).TrimStartAndEnd().IsEmpty())
				{
					return { .bIsDeclared = true };
				}
			}
			else
			{
				for (int32 BodyEnd = FoundLine + 1; BodyEnd < EndLine; ++BodyEnd)
				{
					if (CommentLines[BodyEnd])
					{
						continue;
					}
					if (CountIndent(LineText(BodyEnd)) <= BodyIndent)
					{
						break;
					}
					LastBodyLine = BodyEnd;
				}
			}
			// A comment which the last line of the body opens can end on a later line, such as a block comment or an indented comment, and
			// its lines go with the block
			const int32 LastCodeLine = LastBodyLine;
			while (LastBodyLine + 1 < EndLine && Comments.EndsInComment[LastBodyLine])
			{
				++LastBodyLine;
			}
			// The code after the end of the comment, such as `#> stone := class{}`, is not part of the block
			if (LastBodyLine != LastCodeLine && !CommentLines[LastBodyLine])
			{
				return { .bIsDeclared = true };
			}
			// The attributes of the declaration, such as @editable, sit on the lines above it, and the comments between them and the declaration
			// go with them. A line with an attribute and a declaration, such as `@editable stone := class{}`, holds no attribute of this declaration
			auto IsAttributeLine = [&Comments, &Lines, &LineText, BodyIndent](int32 Index)
			{
				FStringView Code = FStringView(Comments.Code).Mid(Lines[Index].Start, Lines[Index].End - Lines[Index].Start).TrimStart();
				return Code.StartsWith(TEXT('@')) && ChopAttributes(Code) && Code.TrimEnd().IsEmpty() && CountIndent(LineText(Index)) == BodyIndent;
			};
			int32 StartLine = FoundLine;
			for (int32 AboveLine = FoundLine - 1; AboveLine >= FirstLine && (CommentLines[AboveLine] || IsAttributeLine(AboveLine)); --AboveLine)
			{
				if (!CommentLines[AboveLine])
				{
					StartLine = AboveLine;
				}
			}
			Block.Start = Lines[StartLine].Start;
			Block.End = Lines[LastBodyLine].Next;
			Block.Indent = BodyIndent;
			Block.NameStart = Lines[FoundLine].Start + FoundBody.NameOffset;
			FirstLine = FoundLine + 1;
			EndLine = LastBodyLine + 1;
		}
		if (NamePath.IsEmpty())
		{
			return {};
		}
		return { .Block = Block, .bIsDeclared = true };
	}

	TOptional<FVerseDeclarationBlock> FindVerseDeclaration(FStringView Text, TConstArrayView<FString> NamePath, EVerseDeclarationKind Kind)
	{
		return SearchVerseDeclaration(Text, NamePath, Kind).Block;
	}

	FString RenameVerseDeclaration(FStringView Text, const FVerseDeclarationBlock& Block, FStringView NewName)
	{
		int32 NameEnd = Block.NameStart;
		while (NameEnd < Text.Len() && Private::IsIdentifierChar(Text[NameEnd]))
		{
			++NameEnd;
		}
		return FString(Text.Left(Block.NameStart)) + NewName + Text.RightChop(NameEnd);
	}

	FString RemoveVerseBlock(FStringView Text, const FVerseDeclarationBlock& Block)
	{
		using namespace Private;

		int32 End = Block.End;
		for (const FTextLine& Line : SplitTextLines(Text.RightChop(Block.End)))
		{
			if (!Text.Mid(Block.End + Line.Start, Line.End - Line.Start).TrimStartAndEnd().IsEmpty())
			{
				break;
			}
			End = Block.End + Line.Next;
		}
		FString Result = FString(Text.Left(Block.Start)) + Text.RightChop(End);
		// A scope with no definition left keeps an empty body in braces, such as Inline := module{}, as a colon needs an indented body
		const TArray<FTextLine> Lines = SplitTextLines(Result);
		const FCommentLines Comments = FindCommentLines(Result, Lines);
		const TBitArray<>& CommentLines = Comments.NoCode;
		const int32 NextLine = Lines.IndexOfByPredicate([&Block](const FTextLine& Line) { return Line.Start >= Block.Start; });
		int32 ScopeLine = (NextLine == INDEX_NONE ? Lines.Num() : NextLine) - 1;
		while (ScopeLine >= 0 && CommentLines[ScopeLine])
		{
			--ScopeLine;
		}
		int32 BodyLine = NextLine == INDEX_NONE ? Lines.Num() : NextLine;
		while (BodyLine < Lines.Num() && CommentLines[BodyLine])
		{
			++BodyLine;
		}
		auto LineIndent = [&Result, &Lines](int32 Index)
		{
			return CountIndent(FStringView(Result).Mid(Lines[Index].Start, Lines[Index].End - Lines[Index].Start));
		};
		if (ScopeLine >= 0 && LineIndent(ScopeLine) < Block.Indent && (BodyLine >= Lines.Num() || LineIndent(BodyLine) < Block.Indent))
		{
			// A comment after the colon, such as Inline := module: # Props or Inline := module: <# Props #>, is not part of the scope
			const FStringView ScopeText = FStringView(Comments.Code).Mid(Lines[ScopeLine].Start, Lines[ScopeLine].End - Lines[ScopeLine].Start).TrimEnd();
			if (ScopeText.EndsWith(TEXT(':')))
			{
				Result = Result.Left(Lines[ScopeLine].Start + ScopeText.Len() - 1) + TEXT("{}") + Result.RightChop(Lines[ScopeLine].Start + ScopeText.Len());
			}
		}
		return Result;
	}

	bool HoldsNoVerseDefinition(FStringView Text)
	{
		using namespace Private;

		const TArray<FTextLine> Lines = SplitTextLines(Text);
		const TBitArray<> CommentLines = FindCommentLines(Text, Lines).NoCode;
		for (int32 Index = 0; Index < Lines.Num(); ++Index)
		{
			if (!CommentLines[Index] && !IsUsingLine(Text.Mid(Lines[Index].Start, Lines[Index].End - Lines[Index].Start)))
			{
				return false;
			}
		}
		return true;
	}

	bool IsDefinedInVerseFile(const FString& VersePath)
	{
		const UVerseCodeModelSubsystem* CodeModelSubsystem = UVerseCodeModelSubsystem::Get();
		UE::Core::FVersePath Path;
		if (!CodeModelSubsystem || !UE::Core::FVersePath::TryMake(Path, VersePath))
		{
			return false;
		}
		// The asset reflection compiles its definitions from a text in memory, which has no file on disk. A digest is a file of the build
		const FString FilePath = CodeModelSubsystem->GetCodeModel().Source().GetSourceFilePath(Path);
		return !FilePath.IsEmpty() && !FilePath.EndsWith(TEXT(".digest.verse")) && IFileManager::Get().FileExists(*FilePath);
	}

	FString RewriteVerseFullNames(FStringView Text, FStringView FileScopeVersePath, const FVersePathChange& Change)
	{
		using namespace Private;

		const FVersePathLevels Old = SplitVersePath(Change.OldVersePath);
		const FVersePathLevels New = SplitVersePath(Change.NewVersePath);
		if (Old.Levels.IsEmpty() || New.Levels.IsEmpty() || IsSameVersePath(Change.OldVersePath, Change.NewVersePath))
		{
			return FString(Text);
		}
		const bool bIsSameDomain = Old.Domain.Equals(New.Domain, ESearchCase::IgnoreCase);
		// NumSharedLevels counts the first levels which the old and the new path share. It is 0 when the domain differs
		int32 NumSharedLevels = 0;
		while (bIsSameDomain && NumSharedLevels < Old.Levels.Num() && NumSharedLevels < New.Levels.Num()
			&& Old.Levels[NumSharedLevels].Equals(New.Levels[NumSharedLevels], ESearchCase::CaseSensitive))
		{
			++NumSharedLevels;
		}

		// The dotted forms, from the longest, such as Game.Props.Rock then Props.Rock for /MyGame/Game/Props/Rock. A dotted form resolves in
		// the module which holds its first level. Therefore it is rewritten only in a file at or below that module, or in a file with a
		// `using` of that module. An inline module of the file can resolve more forms, which stay as they are: the Verse build after the
		// rename reports each use of the old name
		struct FDottedForm
		{
			FString OldText;
			FString NewText;
			/** Whether the form is the name of a module alone, which is a full name only before the name of an item of the module, as in Props.Rock */
			bool bNeedsItem = false;
		};
		TArray<FDottedForm> DottedForms;
		const TArray<FString> UsingPaths = FindUsingPaths(Text);
		const int32 NumForms = Change.bIsModule ? Old.Levels.Num() : Old.Levels.Num() - 1;
		for (int32 First = 0; First < NumForms; ++First)
		{
			const FString ScopeVersePath = TEXT("/") + Old.Domain + (First > 0 ? TEXT("/") + JoinLevels(TConstArrayView<FString>(Old.Levels).Left(First), 0, TEXT("/")) : FString());
			const bool bResolves = IsAtOrBelowVersePath(FileScopeVersePath, ScopeVersePath)
				|| UsingPaths.ContainsByPredicate([&ScopeVersePath](const FString& UsingPath) { return IsSameVersePath(UsingPath, ScopeVersePath); });
			if (bResolves)
			{
				DottedForms.Add({ .OldText = JoinLevels(Old.Levels, First, TEXT(".")), .bNeedsItem = First == Old.Levels.Num() - 1 });
			}
		}
		const FString OldLevelsPath = TEXT("/") + JoinLevels(Old.Levels, 0, TEXT("/"));
		const FString NewLevelsPath = TEXT("/") + JoinLevels(New.Levels, 0, TEXT("/"));
		// The qualified forms, such as (/MyGame/Props:)Rock or (/MyGame:)Props.Rock: a module path in the parentheses, then the dotted levels
		// below it. Each one becomes the qualified form of the new path with its last level alone
		TArray<FString> OldQualifiedNames;
		for (int32 NumModuleLevels = Old.Levels.Num() - 1; NumModuleLevels >= 0; --NumModuleLevels)
		{
			const TConstArrayView<FString> ModuleLevels = TConstArrayView<FString>(Old.Levels).Left(NumModuleLevels);
			OldQualifiedNames.Add((ModuleLevels.IsEmpty() ? FString() : TEXT("/") + JoinLevels(ModuleLevels, 0, TEXT("/"))) + TEXT(":)")
				+ JoinLevels(Old.Levels, NumModuleLevels, TEXT(".")));
		}
		const TConstArrayView<FString> NewModuleLevels = TConstArrayView<FString>(New.Levels).LeftChop(1);
		const FString NewQualifiedName = (NewModuleLevels.IsEmpty() ? FString() : TEXT("/") + JoinLevels(NewModuleLevels, 0, TEXT("/"))) + TEXT(":)")
			+ New.Levels.Last();
		for (int32 First = 0; FDottedForm& Form : DottedForms)
		{
			while (!Form.OldText.Equals(JoinLevels(Old.Levels, First, TEXT(".")), ESearchCase::CaseSensitive))
			{
				++First;
			}
			// A form which starts below the levels shared with the new path resolves only through its old module, so it becomes the
			// qualified form too
			Form.NewText = (bIsSameDomain && First <= NumSharedLevels && First < New.Levels.Num()) ? JoinLevels(New.Levels, First, TEXT(".")) : TEXT("(/") + New.Domain + NewQualifiedName;
		}

		// The search reads the text with its comments blanked out, at the same offsets, so the text of a comment stays. A comment inside the
		// interpolation of a string stays in the search, and a brace in it can end the interpolation early
		const FString Code = FindCommentLines(Text, SplitTextLines(Text)).Code;
		FString Result;
		Result.Reserve(Text.Len());
		bool bIsInString = false;
		// The brace count of each open interpolation of a string, such as "{Props.Rock.Name}", whose text is code
		TArray<int32, TInlineAllocator<4>> InterpolationBraces;
		int32 Index = 0;
		while (Index < Code.Len())
		{
			const TCHAR Char = Code[Index];
			const bool bIsEscaped = IsEscaped(Code, Index);
			// A quote in a character literal, such as '"', opens no string
			if (!bIsInString && Char == TEXT('\''))
			{
				const int32 CharEnd = FMath::Max(Index + 1, SkipVerseChar(Code, Index));
				Result += Text.Mid(Index, CharEnd - Index);
				Index = CharEnd;
				continue;
			}
			if (Char == TEXT('\n') || Char == TEXT('\r'))
			{
				bIsInString = false;
				InterpolationBraces.Reset();
			}
			else if (Char == TEXT('"') && !bIsEscaped)
			{
				bIsInString = !bIsInString;
			}
			else if (Char == TEXT('{') && !bIsEscaped && (bIsInString || !InterpolationBraces.IsEmpty()))
			{
				if (bIsInString)
				{
					bIsInString = false;
					InterpolationBraces.Add(0);
				}
				else
				{
					++InterpolationBraces.Last();
				}
			}
			else if (Char == TEXT('}') && !bIsInString && !InterpolationBraces.IsEmpty())
			{
				if (InterpolationBraces.Last() == 0)
				{
					InterpolationBraces.Pop();
					bIsInString = true;
				}
				else
				{
					--InterpolationBraces.Last();
				}
			}
			const TCHAR Previous = Index > 0 ? Code[Index - 1] : TEXT(' ');
			const bool bStartsName = !bIsInString && !IsIdentifierChar(Previous) && Previous != TEXT('.') && Previous != TEXT('/');
			if (!bIsInString && Char == TEXT('(') && FStringView(Code).RightChop(Index + 1).StartsWith(TEXT('/')))
			{
				const FStringView Rest = FStringView(Code).RightChop(Index + 2);
				const int32 NameStart = Old.Domain.Len();
				const FString* OldQualifiedName = Rest.StartsWith(Old.Domain, ESearchCase::IgnoreCase) ? OldQualifiedNames.FindByPredicate([&Rest, NameStart](const FString& Candidate)
				{
					return Rest.RightChop(NameStart).StartsWith(Candidate, ESearchCase::CaseSensitive)
						&& (Rest.Len() == NameStart + Candidate.Len() || !IsIdentifierChar(Rest[NameStart + Candidate.Len()]));
				}) : nullptr;
				if (OldQualifiedName)
				{
					Result += TEXT("(/");
					Result += bIsSameDomain ? Text.Mid(Index + 2, NameStart) : FStringView(New.Domain);
					Result += NewQualifiedName;
					Index += 2 + NameStart + OldQualifiedName->Len();
					continue;
				}
			}
			if (bStartsName && Char == TEXT('/'))
			{
				// The path form: the domain in any case, then the levels with their case
				const FStringView Rest = FStringView(Code).RightChop(Index + 1);
				const int32 LevelsStart = Old.Domain.Len();
				if (Rest.StartsWith(Old.Domain, ESearchCase::IgnoreCase) && Rest.RightChop(LevelsStart).StartsWith(OldLevelsPath, ESearchCase::CaseSensitive))
				{
					const int32 MatchLen = 1 + LevelsStart + OldLevelsPath.Len();
					if (Index + MatchLen >= Code.Len() || !IsIdentifierChar(Code[Index + MatchLen]))
					{
						// The domain keeps the case of the text when it does not change
						Result += TEXT("/");
						Result += bIsSameDomain ? Text.Mid(Index + 1, LevelsStart) : FStringView(New.Domain);
						Result += NewLevelsPath;
						Index += MatchLen;
						continue;
					}
				}
			}
			// A name after a qualifier, such as Props.Rock in (/MyGame/Sub:)Props.Rock, belongs to the module of the qualifier
			else if (bStartsName && Previous != TEXT(')') && IsIdentifierChar(Char))
			{
				const FStringView Rest = FStringView(Code).RightChop(Index);
				const FDottedForm* Form = DottedForms.FindByPredicate([&Rest](const FDottedForm& Candidate)
				{
					const int32 Len = Candidate.OldText.Len();
					if (!Rest.StartsWith(Candidate.OldText, ESearchCase::CaseSensitive))
					{
						return false;
					}
					return Candidate.bNeedsItem
						? Rest.Len() > Len + 1 && Rest[Len] == TEXT('.') && IsIdentifierChar(Rest[Len + 1])
						: Rest.Len() == Len || !IsIdentifierChar(Rest[Len]);
				});
				if (Form)
				{
					Result += Form->NewText;
					Index += Form->OldText.Len();
					continue;
				}
			}
			Result.AppendChar(Text[Index]);
			++Index;
		}
		return Result;
	}

	FVerseCodeActions::FVerseCodeActions(const FVerseEditSources& InSources)
		: Sources(InSources)
	{
	}

	TOptional<TArray<FVerseCodeActions::FDeclarationSource>> FVerseCodeActions::FindDeclarationSources(const FVerseEditItem& Item, FText& OutReason) const
	{
		struct FFoundSources
		{
			TOptional<TArray<FDeclarationSource>> Declarations;
			FText Reason;
		};
		static uint64 FoundFrame = MAX_uint64;
		static TMap<FString, FFoundSources> FoundSources;
		if (FoundFrame != GFrameCounter)
		{
			FoundFrame = GFrameCounter;
			FoundSources.Reset();
		}
		// The declarations depend on the packages and the plugins of Sources too, so they are part of the key
		uint32 SourcesHash = 0;
		for (const TArray<FVersePackagePath>* Roots : { &Sources.Packages, &Sources.Plugins })
		{
			for (const FVersePackagePath& Root : *Roots)
			{
				SourcesHash = HashCombineFast(SourcesHash, HashCombineFast(HashCombineFast(GetTypeHash(Root.VersePath), GetTypeHash(Root.DirPath)), GetTypeHash(Root.bIsReadOnly)));
			}
		}
		// A class and a module of one Verse path, as after a failed build, look for declarations of other kinds
		const FString Key = FString::Printf(TEXT("%08x%d%s"), SourcesHash, Item.Kind == EVerseEditItemKind::VerseDefinition ? 1 : 0, *Item.VersePath);
		if (const FFoundSources* Found = FoundSources.Find(Key))
		{
			OutReason = Found->Reason;
			return Found->Declarations;
		}
		FFoundSources& Found = FoundSources.Add(Key);
		Found.Declarations = FindDeclarationSourcesInFiles(Item, Found.Reason);
		OutReason = Found.Reason;
		return Found.Declarations;
	}

	TOptional<TArray<FVerseCodeActions::FDeclarationSource>> FVerseCodeActions::FindDeclarationSourcesInFiles(const FVerseEditItem& Item, FText& OutReason) const
	{
		using namespace Private;

		// A menu checks the edits of each selected item in one frame, so the texts of a folder are read once in the frame
		static uint64 ReadFrame = MAX_uint64;
		static TMap<FString, FString> ReadTexts;
		if (ReadFrame != GFrameCounter)
		{
			ReadFrame = GFrameCounter;
			ReadTexts.Reset();
		}
		// A declaration sits in a file of a folder module above the item, inside the inline modules between them, such as
		// `Guns := module:` in a file of the folder Shooter, or `Guns := module:` inside `Shooter := module:` in a file of its parent folder
		TArray<FDeclarationSource> Declarations;
		TArray<FString> NamePath;
		// A stale item, such as a class turned into a module of the same name after a failed build, finds no declaration of its kind
		const EVerseDeclarationKind Kind = Item.Kind == EVerseEditItemKind::VerseDefinition ? EVerseDeclarationKind::Definition : EVerseDeclarationKind::Module;
		FString ScopeVersePath = Item.VersePath;
		bool bHasFolder = false;
		int32 Slash = INDEX_NONE;
		while (ScopeVersePath.FindLastChar(TEXT('/'), Slash) && Slash > 0)
		{
			NamePath.Insert(ScopeVersePath.RightChop(Slash + 1), 0);
			ScopeVersePath.LeftInline(Slash);
			// A module can have a folder in several plugins, and a declaration can be in any of them. The project cannot edit the files of a
			// read-only package, which can share the Verse path of an editable one or sit inside its folder. Its declarations are read too, as
			// the Verse Code Model removes each part of a module
			TArray<FVerseModuleFolder> Folders;
			TArray<FVerseModuleFolder> ReadOnlyFolders;
			for (FVerseModuleFolder& Folder : FindModuleFolders(ScopeVersePath, Sources.Packages, &DirectoryExistsInCase))
			{
				const FDiskEditCheck Check = Folder.Root->bIsReadOnly ? FDiskEditCheck{ .Block = EDiskEditBlock::ReadOnly, .Root = Folder.Root } : CheckDiskEdit(Folder.Folder, EDiskEditScope::Path, Sources.Packages, Sources.Plugins);
				if (Check.Block == EDiskEditBlock::None)
				{
					Folders.Add(MoveTemp(Folder));
				}
				else if (Check.Block == EDiskEditBlock::ReadOnly)
				{
					ReadOnlyFolders.Add({ .Folder = MoveTemp(Folder.Folder), .Root = Check.Root });
				}
				else
				{
					OutReason = MakeDiskEditError(GetDeclarationEditVerb(), Item.Name, Check);
					return {};
				}
			}
			bHasFolder |= !Folders.IsEmpty();
			for (const FVerseModuleFolder& Folder : ReadOnlyFolders)
			{
				TArray<FString> FileNames;
				IFileManager::Get().FindFiles(FileNames, *(Folder.Folder / TEXT("*.verse")), /*Files=*/ true, /*Directories=*/ false);
				for (const FString& FileName : FileNames)
				{
					const FString FilePath = Folder.Folder / FileName;
					FString* Text = ReadTexts.Find(FilePath);
					FString ReadText;
					if (!Text && LoadVerseFile(FilePath, ReadText))
					{
						Text = &ReadTexts.Add(FilePath, MoveTemp(ReadText));
					}
					if (Text && ContainsVerseName(*Text, NamePath.Last()) && SearchVerseDeclaration(*Text, NamePath, Kind).bIsDeclared)
					{
						Declarations.Add({ .FilePath = FilePath, .NamePath = NamePath, .Kind = Kind, .ReadOnlyRootName = Folder.Root ? Folder.Root->Name : FString() });
					}
				}
			}
			// A legacy .vmodule file can give a folder another module, so the folder found from the Verse path can be the wrong one
			if (const FVerseModuleFolder* LegacyFolder = Folders.FindByPredicate([](const FVerseModuleFolder& Folder) { return HoldsLegacyModuleFiles(Folder.Root->DirPath); }))
			{
				OutReason = FText::Format(LOCTEXT("SourceLegacyModuleFiles", "Cannot edit ``{0}``: the Verse package ``{1}`` has legacy .vmodule files, which can rename its modules."),
					FText::FromString(Item.Name), FText::FromString(LegacyFolder->Root->Name));
				return {};
			}
			for (const FVerseModuleFolder& Folder : Folders)
			{
				TArray<FString> FileNames;
				IFileManager::Get().FindFiles(FileNames, *(Folder.Folder / TEXT("*.verse")), /*Files=*/ true, /*Directories=*/ false);
				FileNames.Sort();
				for (const FString& FileName : FileNames)
				{
					const FString FilePath = Folder.Folder / FileName;
					FString* Text = ReadTexts.Find(FilePath);
					if (!Text)
					{
						FString ReadText;
						// A file which cannot be read can hold a declaration, which would stay after the delete of the item
						if (!LoadVerseFile(FilePath, ReadText))
						{
							OutReason = FText::Format(LOCTEXT("SourceNotRead", "Cannot edit ``{0}``: the file ``{1}`` cannot be read. The Output Log gives the reason."),
								FText::FromString(Item.Name), FText::FromString(FPaths::GetCleanFilename(FilePath)));
							return {};
						}
						Text = &ReadTexts.Add(FilePath, MoveTemp(ReadText));
					}
					// The name is in each form of the declaration, so a file without it needs no parse
					const FVerseDeclarationSearch Search = ContainsVerseName(*Text, NamePath.Last()) ? SearchVerseDeclaration(*Text, NamePath, Kind) : FVerseDeclarationSearch();
					// A declaration which the text edit cannot cut would stay after the delete of the item
					if (Search.bIsDeclared && !Search.Block.IsSet())
					{
						OutReason = FText::Format(LOCTEXT("DeclarationNotEditable", "Cannot edit ``{0}``: the Verse Browser cannot edit its declaration in ``{1}``, such as two declarations in one file."),
							FText::FromString(Item.Name), FText::FromString(FileName));
						return {};
					}
					if (!Search.Block.IsSet())
					{
						continue;
					}
					// The edit writes the file, which can be a link to a file of another package
					if (const FDiskEditCheck FileCheck = CheckDiskEdit(FilePath, EDiskEditScope::Path, Sources.Packages, Sources.Plugins); FileCheck.Block != EDiskEditBlock::None)
					{
						OutReason = MakeDiskEditError(GetDeclarationEditVerb(), Item.Name, FileCheck);
						return {};
					}
					Declarations.Add({ .FilePath = FilePath, .NamePath = NamePath, .Kind = Kind });
				}
			}
		}
		if (!bHasFolder)
		{
			OutReason = FText::Format(LOCTEXT("NoModuleFolder", "Cannot find the folder on disk of the module of ``{0}``."), FText::FromString(Item.Name));
		}
		return Declarations;
	}

	TArray<FVerseCodeActions::FDeclarationSource> FVerseCodeActions::FindEditableDeclarations(TArray<FDeclarationSource> Declarations)
	{
		Declarations.RemoveAll([](const FDeclarationSource& Declaration) { return !Declaration.ReadOnlyRootName.IsEmpty(); });
		return Declarations;
	}

	TOptional<TArray<FVerseCodeActions::FDeclarationSource>> FVerseCodeActions::FindItemDeclarations(const FVerseEditItem& Item, FText& OutReason) const
	{
		TOptional<TArray<FDeclarationSource>> Declarations = FindDeclarationSources(Item, OutReason);
		if (!Declarations.IsSet())
		{
			return {};
		}
		if (FindEditableDeclarations(*Declarations).IsEmpty())
		{
			if (!Declarations->IsEmpty())
			{
				OutReason = FText::Format(LOCTEXT("ReadOnlyDeclaration", "Cannot edit ``{0}``: it belongs to ``{1}``, which the project uses but cannot edit."),
					FText::FromString(Item.Name), FText::FromString((*Declarations)[0].ReadOnlyRootName));
			}
			// A reason already given says that no module above the item has an editable folder
			else if (OutReason.IsEmpty())
			{
				OutReason = FText::Format(LOCTEXT("NoDeclaration", "Cannot find the declaration ``{0} := ...`` of ``{0}`` in the .verse files of its folder."), FText::FromString(Item.Name));
			}
			return {};
		}
		// The compiler joins the declarations of one module, and refuses two declarations of one definition
		if (Item.Kind != EVerseEditItemKind::InlineModule && Declarations->Num() > 1)
		{
			OutReason = FText::Format(LOCTEXT("SeveralDeclarations", "Cannot edit ``{0}``: two .verse files declare it."), FText::FromString(Item.Name));
			return {};
		}
		return Declarations;
	}

	TFunction<FString()> FVerseCodeActions::MakeDeclarationsTextDelete(const FVerseEditItem& Item, TArray<FDeclarationSource> Declarations, FText& OutReason) const
	{
		using namespace Private;

		for (const FDeclarationSource& Declaration : Declarations)
		{
			if (TOptional<FText> UnsavedError = FindUnsavedEditError(EVerseEditKind::Delete, Item.Name, Declaration.FilePath, Sources.UnsavedVersePaths))
			{
				OutReason = MoveTemp(*UnsavedError);
				return {};
			}
		}
		return [Declarations = MoveTemp(Declarations), VersePath = Item.VersePath, Name = Item.Name, Packages = Sources.Packages, Plugins = Sources.Plugins]() -> FString
		{
			bool bHasDeleted = false;
			bool bHasFailed = false;
			for (const FDeclarationSource& Declaration : Declarations)
			{
				if (const FText DiskError = FindFileEditError(EVerseEditKind::Delete, Name, Declaration.FilePath, Packages, Plugins); !DiskError.IsEmpty())
				{
					UE_LOGF(LogVerseCodeActions, Warning, "%ls", *DiskError.ToString());
					bHasFailed = true;
					continue;
				}
				FString Text;
				const TOptional<FVerseDeclarationBlock> Block = ReloadVerseDeclaration(Declaration.FilePath, Declaration.NamePath, Declaration.Kind, Text);
				const FString TextWithoutBlock = Block.IsSet() ? RemoveVerseBlock(Text, Block.GetValue()) : FString();
				// A file left with only its `using` lines goes, as the delete through the Verse Code Model does
				const bool bIsDeleted = Block.IsSet()
					&& (HoldsNoVerseDefinition(TextWithoutBlock) ? DeleteVerseFile(Declaration.FilePath) : WriteVerseFile(Declaration.FilePath, TextWithoutBlock));
				bHasDeleted |= bIsDeleted;
				bHasFailed |= !bIsDeleted;
			}
			if (bHasFailed)
			{
				OpenEditFailedDialog(EVerseEditKind::Delete, Name);
			}
			// A module with one declaration deleted out of two still changes the Verse program, so the edit builds Verse
			return bHasDeleted ? VersePath : FString();
		};
	}

	TFunction<FString()> FVerseCodeActions::MakeTextDelete(const FVerseEditItem& Item, FText& OutReason) const
	{
		TOptional<TArray<FDeclarationSource>> Declarations = FindItemDeclarations(Item, OutReason);
		if (!Declarations.IsSet())
		{
			return {};
		}
		// A declaration in a read-only package stays, and the Verse build after the delete tells that the item still exists
		return MakeDeclarationsTextDelete(Item, FindEditableDeclarations(MoveTemp(*Declarations)), OutReason);
	}

	TFunction<FString()> FVerseCodeActions::MakeModuleDeclarationsDelete(const FVerseEditItem& Item, FText& OutReason) const
	{
		TOptional<TArray<FDeclarationSource>> Declarations = FindDeclarationSources(Item, OutReason);
		if (!Declarations.IsSet())
		{
			return {};
		}
		// A declaration in a read-only package stays, as each read-only folder of the module does
		TArray<FDeclarationSource> EditableDeclarations = FindEditableDeclarations(MoveTemp(*Declarations));
		if (EditableDeclarations.IsEmpty())
		{
			// A module with no editable folder above it, such as a module of a content plugin below a read-only package, has no declaration to delete
			OutReason = FText();
			return {};
		}
		// The Verse Code Model refuses to remove a module with a folder, so the declarations go by a text edit in each state of the model.
		// While a build runs, a change of the text would not reach the build
		if (Sources.CodeModelState == EVerseCodeModelState::Building)
		{
			OutReason = FText::Format(LOCTEXT("ModuleDeclarationsBuildRuns", "Cannot delete ``{0}`` while the Verse build runs."), FText::FromString(Item.Name));
			return {};
		}
		return MakeDeclarationsTextDelete(Item, MoveTemp(EditableDeclarations), OutReason);
	}

	FText FVerseCodeActions::FindReadOnlyPartError(const FVerseEditItem& Item, TConstArrayView<FDeclarationSource> Declarations)
	{
		const FDeclarationSource* ReadOnlyDeclaration = Declarations.FindByPredicate([](const FDeclarationSource& Declaration) { return !Declaration.ReadOnlyRootName.IsEmpty(); });
		return ReadOnlyDeclaration
			? FText::Format(LOCTEXT("ReadOnlyRenamePart", "Cannot rename ``{0}``: a part of it belongs to ``{1}``, which the project uses but cannot edit."),
				FText::FromString(Item.Name), FText::FromString(ReadOnlyDeclaration->ReadOnlyRootName))
			: FText();
	}

	TFunction<FString()> FVerseCodeActions::MakeDeclarationsTextRename(const FVerseEditItem& Item, TArray<FDeclarationSource> Declarations, const FString& NewName, FText& OutReason) const
	{
		using namespace Private;

		for (const FDeclarationSource& Declaration : Declarations)
		{
			if (TOptional<FText> UnsavedError = FindUnsavedEditError(EVerseEditKind::Rename, Item.Name, Declaration.FilePath, Sources.UnsavedVersePaths))
			{
				OutReason = MoveTemp(*UnsavedError);
				return {};
			}
		}
		// As the rename through the Verse Code Model, a class alone in the file of its name takes the file of its new name
		const bool bMayMoveFile = Item.Kind == EVerseEditItemKind::VerseDefinition && Declarations.Num() == 1
			&& FPaths::GetBaseFilename(Declarations[0].FilePath).Equals(Item.Name, ESearchCase::CaseSensitive);
		if (bMayMoveFile && NewName.Equals(Item.Name, ESearchCase::IgnoreCase))
		{
			// Refused as in the Verse Explorer, because Windows treats two file names which differ only in case as one
			OutReason = LOCTEXT("CaseOnlyRename", "A rename can't only change the letter case of a name.");
			return {};
		}
		if (NewName.IsEmpty())
		{
			return [] { return FString(); };
		}
		// The name checks of the caller read the rows of the last good build, and the text rename can run after a failed build. A class or a
		// module of the new name declared since would fail the next build
		for (const EVerseEditItemKind NewKind : { EVerseEditItemKind::VerseDefinition, EVerseEditItemKind::InlineModule })
		{
			FVerseEditItem NewItem = Item;
			NewItem.Kind = NewKind;
			NewItem.Name = NewName;
			NewItem.VersePath = FPaths::GetPath(Item.VersePath) / NewName;
			FText NewItemReason;
			const TOptional<TArray<FDeclarationSource>> NewDeclarations = FindDeclarationSources(NewItem, NewItemReason);
			if (NewDeclarations.IsSet() && !NewDeclarations->IsEmpty())
			{
				OutReason = FText::Format(LOCTEXT("NewNameDeclared", "Cannot rename ``{0}``: a .verse file declares ``{1}`` already."), FText::FromString(Item.Name), FText::FromString(NewName));
				return {};
			}
		}
		return [Declarations = MoveTemp(Declarations), Name = Item.Name, NewName, NewVersePath = FPaths::GetPath(Item.VersePath) / NewName, bMayMoveFile,
			Packages = Sources.Packages, Plugins = Sources.Plugins]() -> FString
		{
			bool bHasRenamed = false;
			bool bHasFailed = false;
			for (const FDeclarationSource& Declaration : Declarations)
			{
				if (const FText DiskError = FindFileEditError(EVerseEditKind::Rename, Name, Declaration.FilePath, Packages, Plugins); !DiskError.IsEmpty())
				{
					UE_LOGF(LogVerseCodeActions, Warning, "%ls", *DiskError.ToString());
					bHasFailed = true;
					continue;
				}
				FString Text;
				const TOptional<FVerseDeclarationBlock> Block = ReloadVerseDeclaration(Declaration.FilePath, Declaration.NamePath, Declaration.Kind, Text);
				if (!Block.IsSet())
				{
					bHasFailed = true;
					continue;
				}
				// The text rename changes the declaration, and RewriteVerseFullNamesInPackages the full names of the item. A bare name, such as
				// rock{} in the file, can resolve to another definition, so it stays, and the Verse build after the rename reports each such use
				const FString NewText = RenameVerseDeclaration(Text, Block.GetValue(), NewName);
				const FString NewFilePath = FPaths::GetPath(Declaration.FilePath) / NewName + TEXT(".verse");
				const bool bMovesFile = bMayMoveFile && HoldsNoVerseDefinition(RemoveVerseBlock(Text, Block.GetValue())) && !IFileManager::Get().FileExists(*NewFilePath);
				bool bIsRenamed = bMovesFile ? WriteCheckedOutVerseFile(NewFilePath, NewText) : WriteVerseFile(Declaration.FilePath, NewText);
				// Two files which declare the class fail the Verse build, so the class keeps its old file when the new file is not added, or when the
				// old file stays
				if (bIsRenamed && bMovesFile && (!MarkVerseFilesForAdd({ NewFilePath }) || !DeleteVerseFile(Declaration.FilePath)))
				{
					bIsRenamed = DeleteWrittenVerseFile(NewFilePath) && WriteVerseFile(Declaration.FilePath, NewText);
				}
				bHasRenamed |= bIsRenamed;
				bHasFailed |= !bIsRenamed;
			}
			if (bHasFailed)
			{
				OpenEditFailedDialog(EVerseEditKind::Rename, Name);
			}
			// A module with one declaration renamed out of two still changes the Verse program, so the edit builds Verse
			return bHasRenamed ? NewVersePath : FString();
		};
	}

	TFunction<FString()> FVerseCodeActions::MakeCodeModelRename(const FVerseEditItem& Item, const FString& NewName, FText& OutReason) const
	{
		using namespace Private;

		const UVerseCodeModelSubsystem* CodeModelSubsystem = UVerseCodeModelSubsystem::Get();
		UE::Core::FVersePath Path;
		if (!CodeModelSubsystem || !UE::Core::FVersePath::TryMake(Path, Item.VersePath))
		{
			OutReason = FText::Format(LOCTEXT("NoCodeModelClass", "Cannot rename ``{0}``: the Verse Code Model does not hold it."), FText::FromString(Item.Name));
			return {};
		}
		const FVerseCodeModel& CodeModel = CodeModelSubsystem->GetCodeModel();
		// FVerseCodeModel::RenameClass refuses the name of the module of the class, as the members of a module go to the file with the name of
		// the module
		if (NewName.Equals(FPaths::GetCleanFilename(FPaths::GetPath(Item.VersePath)), ESearchCase::IgnoreCase))
		{
			OutReason = FText::Format(LOCTEXT("RenameAsModule", "Cannot rename ``{0}`` to ``{1}``: its module has that name."), FText::FromString(Item.Name), FText::FromString(NewName));
			return {};
		}
		if (!CodeModel.Source().IsSourceTextEditable(Path))
		{
			OutReason = FText::Format(LOCTEXT("SourceNotEditable", "Cannot rename ``{0}``: the Verse Code Model cannot write its file."), FText::FromString(Item.Name));
			return {};
		}
		// An empty path, as for a generated class, stays empty: a full path of it names the base directory
		FString FilePath = CodeModel.Source().GetClassSourceFilePath(Path);
		if (!FilePath.IsEmpty())
		{
			FilePath = FPaths::ConvertRelativePathToFull(FilePath);
			// A read-only package can share the Verse path of an editable one, so the file of the class tells which package holds it
			if (const FText DiskError = FindFileEditError(EVerseEditKind::Rename, Item.Name, FilePath, Sources.Packages, Sources.Plugins); !DiskError.IsEmpty())
			{
				OutReason = DiskError;
				return {};
			}
			// The save of the rename writes the file from the text which the Verse Code Model holds, so a change saved on disk outside of it
			// since the last Verse build would be lost
			if (!IsFileAsCodeModelHolds(CodeModel, FilePath, { Path }))
			{
				OutReason = FText::Format(LOCTEXT("RenameFileChangedOnDisk", "Cannot rename ``{0}``: the file ``{1}`` changed on disk after the last Verse build. Build the Verse code and try again."),
					FText::FromString(Item.Name), FText::FromString(FPaths::GetCleanFilename(FilePath)));
				return {};
			}
		}
		if (TOptional<FText> SavedWithError = FindSavedWithError(EVerseEditKind::Rename, Item, { FilePath }, Sources.UnsavedVersePaths))
		{
			OutReason = MoveTemp(*SavedWithError);
			return {};
		}
		// The file takes the new name only when it has the name of the class and the last Verse build finds no other definition in it
		bool bMovesFile = false;
		if (!FilePath.IsEmpty() && FPaths::GetBaseFilename(FilePath).Equals(Item.Name, ESearchCase::CaseSensitive) && UE::Verse::HasUsableBuild())
		{
			TArray<FVerseFileContents> Contents;
			FVerseFileContentsErrors Errors;
			const bool bHasContents = UE::Verse::GetFileContents({ FVerseFileQuery{ .FilePath = FilePath, .bNamesOnly = true } }, Contents, &Errors)
				&& Contents.Num() == 1 && (Errors.ContentErrors.IsEmpty() || Errors.ContentErrors[0].IsEmpty());
			bMovesFile = bHasContents && Contents[0].Definitions.Num() == 1 && Contents[0].Definitions[0].Name.Equals(Item.Name, ESearchCase::CaseSensitive);
		}
		const FString NewFilePath = FPaths::GetPath(FilePath) / NewName + TEXT(".verse");
		if (bMovesFile && NewName.Equals(Item.Name, ESearchCase::IgnoreCase))
		{
			// Refused as in the Verse Explorer, because Windows treats two file names which differ only in case as one
			OutReason = LOCTEXT("CaseOnlyRename", "A rename can't only change the letter case of a name.");
			return {};
		}
		if (bMovesFile && !NewName.IsEmpty() && IFileManager::Get().FileExists(*NewFilePath))
		{
			OutReason = FText::Format(LOCTEXT("RenameFileExists", "Cannot rename ``{0}``: the file ``{1}`` already exists."), FText::FromString(Item.Name), FText::FromString(NewName + TEXT(".verse")));
			return {};
		}
		if (NewName.IsEmpty())
		{
			return [] { return FString(); };
		}
		return [Path, Name = Item.Name, NewName, FilePath, NewFilePath, bMovesFile, Packages = Sources.Packages, Plugins = Sources.Plugins]() -> FString
		{
			UVerseCodeModelSubsystem* RunSubsystem = UVerseCodeModelSubsystem::Get();
			if (!RunSubsystem)
			{
				return FString();
			}
			FVerseCodeModel& RunCodeModel = RunSubsystem->GetMutableCodeModel();
			const UE::Core::FVersePath NewPath = RunCodeModel.RenameClass(Path, FName(NewName));
			if (!NewPath.IsValid())
			{
				// FVerseCodeModel::RenameClass writes its reason in the log only
				FMessageDialog::Open(EAppMsgType::Ok, FText::Format(LOCTEXT("RenameRefused", "Cannot rename ``{0}`` to ``{1}``. The Output Log gives the reason."),
					FText::FromString(Name), FText::FromString(NewName)));
				return FString();
			}
			// The save also writes each definition which the rename respelled, such as a class or a module function of another file which uses the
			// renamed class, and the rename tells them only once it is made. Each such file takes the checks of the file of the class
			TArray<UE::Core::FVersePath> SavedPaths;
			RunCodeModel.Query().GatherSavedWith(NewPath, SavedPaths);
			TArray<FString> SavedFiles;
			if (!FilePath.IsEmpty())
			{
				SavedFiles.Add(FilePath);
			}
			FText SavedFileError;
			for (const TPair<FString, UE::Core::FVersePath>& SavedFilePair : FindSavedFiles(RunCodeModel, SavedPaths))
			{
				const FString& FullSavedFile = SavedFilePair.Key;
				const UE::Core::FVersePath& SavedPath = SavedFilePair.Value;
				if (SavedFiles.Contains(FullSavedFile))
				{
					continue;
				}
				SavedFiles.Add(FullSavedFile);
				if (SavedFileError.IsEmpty())
				{
					SavedFileError = FindFileEditError(EVerseEditKind::Rename, Name, FullSavedFile, Packages, Plugins);
				}
				if (SavedFileError.IsEmpty() && (HasUnsavedDocumentText(FullSavedFile) || !IsFileAsCodeModelHolds(RunCodeModel, FullSavedFile, { SavedPath })))
				{
					SavedFileError = FText::Format(LOCTEXT("RenameUserFileChanged", "Cannot rename ``{0}``: the file ``{1}``, which uses it, has changes which the Verse Code Model does not hold. Save them, build the Verse code, and try again."),
						FText::FromString(Name), FText::FromString(FPaths::GetCleanFilename(FullSavedFile)));
				}
			}
			// SaveThroughSourceControl checks out only a read-only file, and a workspace can leave each file writable
			if (SavedFileError.IsEmpty() && !CheckOutVerseFiles(SavedFiles))
			{
				SavedFileError = FText::Format(LOCTEXT("RenameNotCheckedOut", "Cannot rename ``{0}``: source control cannot check out its files. The Output Log gives the reason."), FText::FromString(Name));
			}
			if (!SavedFileError.IsEmpty())
			{
				// No save ran, so the rename back leaves each file as it is
				RunCodeModel.RenameClass(NewPath, FName(Name));
				FMessageDialog::Open(EAppMsgType::Ok, SavedFileError);
				return FString();
			}
			// The save writes each file alone, and a failed save can follow the write of another file, so the files get their old text back
			TMap<FString, FString> OldTexts;
			for (const FString& SavedFile : SavedFiles)
			{
				if (FString OldText; LoadVerseFile(SavedFile, OldText))
				{
					OldTexts.Add(SavedFile, MoveTemp(OldText));
				}
			}
			if (!UE::VerseCodeModel::SaveThroughSourceControl(RunCodeModel, NewPath))
			{
				// The Verse Code Model keeps an edit until a save writes it, so the next save of the file would write this rename. The copy in
				// the Verse IDE can hold the rename also when the disk does not
				RunCodeModel.RenameClass(NewPath, FName(Name));
				for (const TPair<FString, FString>& OldText : OldTexts)
				{
					RestoreVerseFile(OldText.Key, OldText.Value);
				}
				FMessageDialog::Open(EAppMsgType::Ok, FText::Format(LOCTEXT("RenameNotSaved", "Cannot save the rename of ``{0}``. The Output Log gives the reason."), FText::FromString(Name)));
				return FString();
			}
			// The save writes the files around their open Verse text editors, which a later save of the old text would undo
			for (const FString& SavedFile : SavedFiles)
			{
				NotifyVerseFileWritten(SavedFile);
			}
			// The Verse Code Model takes the file of the class from the last Verse build, so a save of the class before the build after the rename
			// would write the old file again. The rename builds Verse at once, and tells the user to build when the build does not start
			if (bMovesFile)
			{
				FString Text;
				bool bIsFileMoved = false;
				if (LoadVerseFile(FilePath, Text) && WriteCheckedOutVerseFile(NewFilePath, Text))
				{
					// Two files which declare the class fail the Verse build, so the class keeps its old file when the new file is not added, or
					// when the old file stays
					bIsFileMoved = MarkVerseFilesForAdd({ NewFilePath }) && DeleteVerseFile(FilePath);
					if (!bIsFileMoved && !DeleteWrittenVerseFile(NewFilePath))
					{
						FMessageDialog::Open(EAppMsgType::Ok, FText::Format(LOCTEXT("RenameFileTwice", "``{0}`` is renamed, but both ``{1}`` and ``{2}`` declare it. Delete one of them, then build the Verse code."),
							FText::FromString(NewName), FText::FromString(FPaths::GetCleanFilename(FilePath)), FText::FromString(FPaths::GetCleanFilename(NewFilePath))));
						return NewPath.ToString();
					}
				}
				if (!bIsFileMoved)
				{
					FMessageDialog::Open(EAppMsgType::Ok, FText::Format(LOCTEXT("RenameFileKept", "``{0}`` is renamed, but its file keeps the name ``{1}``. The Output Log gives the reason."),
						FText::FromString(NewName), FText::FromString(FPaths::GetCleanFilename(FilePath))));
				}
			}
			return NewPath.ToString();
		};
	}

	TFunction<FString()> FVerseCodeActions::MakeRename(const FVerseEditItem& Item, const FString& NewName, FText& OutReason) const
	{
		// The Verse Code Model refuses each change after a failed build, and does nothing before its subsystem starts, so the rename edits the
		// text of the file then, as a delete does. The Verse Code Model has no rename of a module
		if (Item.Kind == EVerseEditItemKind::VerseDefinition && Sources.CodeModelState == EVerseCodeModelState::Available)
		{
			return MakeCodeModelRename(Item, NewName, OutReason);
		}
		TOptional<TArray<FDeclarationSource>> Declarations = FindItemDeclarations(Item, OutReason);
		if (!Declarations.IsSet())
		{
			return {};
		}
		// A declaration in a read-only package would keep the old name, and the module would split in two
		if (FText ReadOnlyError = FindReadOnlyPartError(Item, *Declarations); !ReadOnlyError.IsEmpty())
		{
			OutReason = MoveTemp(ReadOnlyError);
			return {};
		}
		return MakeDeclarationsTextRename(Item, MoveTemp(*Declarations), NewName, OutReason);
	}

	TFunction<FString()> FVerseCodeActions::MakeModuleDeclarationsRename(const FVerseEditItem& Item, const FString& NewName, FText& OutReason) const
	{
		TOptional<TArray<FDeclarationSource>> Declarations = FindDeclarationSources(Item, OutReason);
		if (!Declarations.IsSet())
		{
			return {};
		}
		if (FText ReadOnlyError = FindReadOnlyPartError(Item, *Declarations); !ReadOnlyError.IsEmpty())
		{
			OutReason = MoveTemp(ReadOnlyError);
			return {};
		}
		// A module with no editable folder above it, such as a module of a content plugin, has no declaration to rename
		if (Declarations->IsEmpty())
		{
			OutReason = FText();
			return {};
		}
		// While a build runs, a change of the text would not reach the build. A virtual module with no .verse file starts the build only by
		// this rename, so the caller does not refuse it
		if (Sources.CodeModelState == EVerseCodeModelState::Building)
		{
			OutReason = FText::Format(LOCTEXT("RenameBuildRuns", "Cannot rename ``{0}`` while the Verse build runs."), FText::FromString(Item.Name));
			return {};
		}
		return MakeDeclarationsTextRename(Item, MoveTemp(*Declarations), NewName, OutReason);
	}

	TFunction<FString()> FVerseCodeActions::MakeDelete(const FVerseEditItem& Item, FText& OutReason) const
	{
		using namespace Private;

		// While a build runs, a change of the text would not reach the build, and the build which follows the delete cannot start. The
		// Verse Code Model refuses each change after a failed build, and does nothing before its subsystem starts, so the delete edits the text
		// of the file then
		if (Sources.CodeModelState == EVerseCodeModelState::Building)
		{
			OutReason = FText::Format(LOCTEXT("VerseBuildRuns", "Cannot delete ``{0}`` while the Verse build runs."), FText::FromString(Item.Name));
			return {};
		}
		if (Sources.CodeModelState != EVerseCodeModelState::Available)
		{
			return MakeTextDelete(Item, OutReason);
		}
		const bool bIsModule = Item.Kind == EVerseEditItemKind::InlineModule;
		// The Verse Code Model gives no file for a module which a Verse build has seen, so the files of an inline module come from its text
		TArray<FString> ModuleFilePaths;
		// The text edit of the module, for a file which the Verse Code Model cannot tell unchanged since the last Verse build
		TFunction<FString()> ModuleTextDelete;
		if (bIsModule)
		{
			TOptional<TArray<FDeclarationSource>> Declarations = FindItemDeclarations(Item, OutReason);
			if (!Declarations.IsSet())
			{
				return {};
			}
			for (const FDeclarationSource& Declaration : *Declarations)
			{
				// RemoveModuleCascading removes each part of the module, also the part in a read-only package
				if (!Declaration.ReadOnlyRootName.IsEmpty())
				{
					OutReason = FText::Format(LOCTEXT("ReadOnlyModulePart", "Cannot delete ``{0}``: a part of it belongs to ``{1}``, which the project uses but cannot edit."),
						FText::FromString(Item.Name), FText::FromString(Declaration.ReadOnlyRootName));
					return {};
				}
				ModuleFilePaths.AddUnique(Declaration.FilePath);
			}
			// The text edit refuses a declaration which it cannot cut, and the Verse Code Model delete then still runs on a file which it holds
			FText TextDeleteReason;
			ModuleTextDelete = MakeDeclarationsTextDelete(Item, *Declarations, TextDeleteReason);
		}
		TArray<FString> FilePaths = ModuleFilePaths;
		const UVerseCodeModelSubsystem* CodeModelSubsystem = UVerseCodeModelSubsystem::Get();
		UE::Core::FVersePath Path;
		if (!bIsModule && CodeModelSubsystem && UE::Core::FVersePath::TryMake(Path, Item.VersePath))
		{
			const FString ClassFilePath = CodeModelSubsystem->GetCodeModel().Source().GetClassSourceFilePath(Path);
			if (!ClassFilePath.IsEmpty())
			{
				FilePaths.Add(FPaths::ConvertRelativePathToFull(ClassFilePath));
			}
		}
		// A read-only package can share the Verse path of an editable one, so the file of the class tells which package holds it
		for (const FString& FilePath : FilePaths)
		{
			if (const FDiskEditCheck Check = CheckDiskEdit(FilePath, EDiskEditScope::Path, Sources.Packages, Sources.Plugins); Check.Block != EDiskEditBlock::None)
			{
				OutReason = MakeDiskEditError(GetVerseEditVerb(EVerseEditKind::Delete), Item.Name, Check);
				return {};
			}
		}
		if (TOptional<FText> SavedWithError = FindSavedWithError(EVerseEditKind::Delete, Item, FilePaths, Sources.UnsavedVersePaths))
		{
			OutReason = MoveTemp(*SavedWithError);
			return {};
		}
		return [VersePath = Item.VersePath, Name = Item.Name, bIsModule, ModuleFilePaths, ModuleTextDelete = MoveTemp(ModuleTextDelete), Packages = Sources.Packages, Plugins = Sources.Plugins,
			CodeModelSavedTexts = CodeModelSavedTexts]() -> FString
		{
			UVerseCodeModelSubsystem* CodeModelSubsystem = UVerseCodeModelSubsystem::Get();
			UE::Core::FVersePath Path;
			if (!CodeModelSubsystem || !UE::Core::FVersePath::TryMake(Path, VersePath))
			{
				return FString();
			}
			FVerseCodeModel& CodeModel = CodeModelSubsystem->GetMutableCodeModel();
			// The save of the delete writes each file from the text which the Verse Code Model holds, so a change saved on disk outside of it since
			// the last Verse build would be lost. A file of a module can hold no class, and the text edit then deletes the module from the disk
			auto RefuseChangedFile = [&Name](const FString& FilePath)
			{
				FMessageDialog::Open(EAppMsgType::Ok, FText::Format(LOCTEXT("DeleteFileChangedOnDisk", "Cannot delete ``{0}``: the file ``{1}`` changed on disk after the last Verse build. Build the Verse code and try again."),
					FText::FromString(Name), FText::FromString(FPaths::GetCleanFilename(FilePath))));
				return FString();
			};
			// An earlier delete of the same edit can have saved the file through the Verse Code Model, as for two classes of one file
			auto IsFileSavedByEdit = [&CodeModelSavedTexts](const FString& FilePath)
			{
				const FString* SavedText = CodeModelSavedTexts->Find(FPaths::ConvertRelativePathToFull(FilePath));
				FString DiskText;
				return SavedText && FFileHelper::LoadFileToString(DiskText, *FPaths::ConvertRelativePathToFull(FilePath)) && DiskText.Equals(*SavedText, ESearchCase::CaseSensitive);
			};
			// The paths to restore after a failed save are found before the remove, as the remove hides the module and its classes from the
			// queries
			TArray<UE::Core::FVersePath> ClassPaths;
			TArray<UE::Core::FVersePath> ModulePaths;
			TArray<FString> FilePaths = ModuleFilePaths;
			if (bIsModule)
			{
				CodeModel.Query().GatherClassVersePaths(Path, ClassPaths);
				CodeModel.Query().GatherAllModuleVersePaths(ModulePaths);
				ModulePaths.RemoveAll([&VersePath](const UE::Core::FVersePath& ModulePath) { return !IsAtOrBelowVersePath(ModulePath.ToString(), VersePath); });
				TArray<UE::Core::FVersePath> PathsInModule = ClassPaths;
				PathsInModule.Append(ModulePaths);
				PathsInModule.AddUnique(Path);
				// The save of the module writes the files which the last Verse build read for its parts, also a file where the search finds no
				// declaration of the module any more. The save refuses a file adopted from the Verse text editor
				for (const FString& MemberFile : FindMemberFiles(CodeModel, ClassPaths, ModulePaths))
				{
					FilePaths.AddUnique(MemberFile);
				}
				const FString* ChangedFilePath = FilePaths.FindByPredicate([&CodeModel, &PathsInModule, &IsFileSavedByEdit](const FString& FilePath)
				{
					const bool bIsAdopted = CodeModel.Source().IsFileAdopted(FPaths::ConvertRelativePathToFull(FilePath));
					return bIsAdopted || (!IsFileAsCodeModelHolds(CodeModel, FilePath, PathsInModule) && !IsFileSavedByEdit(FilePath));
				});
				if (ChangedFilePath && ModuleTextDelete)
				{
					return ModuleTextDelete();
				}
				if (ChangedFilePath)
				{
					return RefuseChangedFile(*ChangedFilePath);
				}
			}
			else if (const FString ClassFilePath = CodeModel.Source().GetClassSourceFilePath(Path); !ClassFilePath.IsEmpty())
			{
				if (!IsFileAsCodeModelHolds(CodeModel, ClassFilePath, { Path }) && !IsFileSavedByEdit(ClassFilePath))
				{
					return RefuseChangedFile(ClassFilePath);
				}
				FilePaths.Add(FPaths::ConvertRelativePathToFull(ClassFilePath));
			}
			// The files are checked out before the remove, as the save refuses a read-only file
			for (const FString& FilePath : FilePaths)
			{
				if (const FText DiskError = FindFileEditError(EVerseEditKind::Delete, Name, FilePath, Packages, Plugins); !DiskError.IsEmpty())
				{
					FMessageDialog::Open(EAppMsgType::Ok, DiskError);
					return FString();
				}
			}
			if (!CheckOutVerseFiles(FilePaths))
			{
				OpenEditFailedDialog(EVerseEditKind::Delete, Name);
				return FString();
			}
			for (const FString& FilePath : FilePaths)
			{
				if (IFileManager::Get().IsReadOnly(*FilePath))
				{
					FMessageDialog::Open(EAppMsgType::Ok, FText::Format(LOCTEXT("DeleteFileReadOnly", "Cannot delete ``{0}``: the file ``{1}`` is read-only."),
						FText::FromString(Name), FText::FromString(FPaths::GetCleanFilename(FilePath))));
					return FString();
				}
			}
			// The save writes each file alone, and a failed save can follow the write of another file, so the files get their old text back
			TMap<FString, FString> OldTexts;
			for (const FString& FilePath : FilePaths)
			{
				FString OldText;
				if (LoadVerseFile(FilePath, OldText))
				{
					OldTexts.Add(FilePath, MoveTemp(OldText));
				}
			}
			// The scope puts back the data members and the functions of the removed modules, and the removed classes, when it fails. With no
			// editor transaction open, it records no undo, as the old Content Browser has no undo of a delete
			FVerseEditScope Scope = FVerseEditScope::JoinOpenTransaction(Path);
			for (const UE::Core::FVersePath& ModulePath : ModulePaths)
			{
				Scope.GetMutableModule(ModulePath);
			}
			for (const UE::Core::FVersePath& ClassPath : ClassPaths)
			{
				Scope.Touch(ClassPath);
			}
			const FVerseCodeModelResult Result = bIsModule ? CodeModel.RemoveModuleCascading(Path) : CodeModel.RemoveClass(Path);
			if (!Result)
			{
				FMessageDialog::Open(EAppMsgType::Ok, FText::Format(LOCTEXT("DeleteRefused", "Cannot delete ``{0}``: {1}"), FText::FromString(Name), Result.Reason));
				return FString();
			}
			// SaveThroughSourceControl finds no file for a removed module. A module therefore saves with CodeModel.Save, and the code above
			// already checked its file out
			const bool bIsSaved = bIsModule ? CodeModel.Save(Path) : UE::VerseCodeModel::SaveThroughSourceControl(CodeModel, Path);
			if (!bIsSaved)
			{
				// The Verse Code Model keeps a remove until a save writes it, so the next save of the file would write this delete. The
				// modules go back from the top, before the classes in them
				ModulePaths.Sort([](const UE::Core::FVersePath& A, const UE::Core::FVersePath& B) { return A.ToString().Len() < B.ToString().Len(); });
				for (const UE::Core::FVersePath& ModulePath : ModulePaths)
				{
					CodeModel.RestoreRemovedModule(ModulePath);
				}
				for (const UE::Core::FVersePath& ClassPath : bIsModule ? ClassPaths : TArray<UE::Core::FVersePath>{ Path })
				{
					CodeModel.RestoreRemovedClass(ClassPath);
				}
				// The copy in the Verse IDE can hold the delete also when the disk does not
				for (const TPair<FString, FString>& OldText : OldTexts)
				{
					RestoreVerseFile(OldText.Key, OldText.Value);
				}
				// The modules exist again, so the scope can put back their data members and functions as it closes
				Scope.Fail(LOCTEXT("DeleteNotSavedReason", "The save of the delete failed."));
				FMessageDialog::Open(EAppMsgType::Ok, FText::Format(LOCTEXT("DeleteNotSaved", "Cannot save the delete of ``{0}``. The Output Log gives the reason."), FText::FromString(Name)));
				return FString();
			}
			for (const FString& FilePath : FilePaths)
			{
				if (FString SavedText; LoadVerseFile(FilePath, SavedText))
				{
					CodeModelSavedTexts->Add(FPaths::ConvertRelativePathToFull(FilePath), MoveTemp(SavedText));
				}
			}
			// The Verse Code Model deletes a file left with only its `using` lines on disk only, so source control gets the delete here. A file
			// left with comments too stays on disk, therefore DeleteVerseFile deletes it
			for (const FString& FilePath : FilePaths)
			{
				FString Text;
				if (!IFileManager::Get().FileExists(*FilePath))
				{
					if (USourceControlHelpers::IsEnabled() && !USourceControlHelpers::MarkFileForDelete(FilePath, /*bSilent*/ true))
					{
						// The delete still returns its path: the file is gone from the disk, so the views and the Verse build follow it, and the
						// user marks the file for delete by hand
						FMessageDialog::Open(EAppMsgType::Ok, FText::Format(LOCTEXT("DeleteNotInSourceControl", "``{0}`` is deleted, but source control could not mark ``{1}`` for delete."),
							FText::FromString(Name), FText::FromString(FPaths::GetCleanFilename(FilePath))));
					}
					// The save of the Verse Code Model deletes the file and leaves it in the asset registry, which the Verse build reads
					if (IAssetRegistry* AssetRegistry = IAssetRegistry::Get())
					{
						AssetRegistry->VerseDeleted(FilePath);
					}
					NotifyVerseFileDeleted(FilePath);
				}
				else if (LoadVerseFile(FilePath, Text) && HoldsNoVerseDefinition(Text))
				{
					DeleteVerseFile(FilePath);
				}
			}
			return VersePath;
		};
	}

	TArray<FString> FVerseCodeActions::FindFolderFiles(const FString& Folder)
	{
		return FindFilesInFolderTree(Folder, TEXTVIEW(".verse"));
	}

	FText FVerseCodeActions::FindFolderFilesUnsavedError(EVerseEditKind EditKind, const FVerseEditItem& Item) const
	{
		const TArray<FString> FilePaths = Item.Folder.IsEmpty() ? TArray<FString>() : FindFolderFiles(Item.Folder);
		for (const FString& FilePath : FilePaths)
		{
			if (TOptional<FText> UnsavedError = Private::FindUnsavedEditError(EditKind, Item.Name, FilePath, Sources.UnsavedVersePaths))
			{
				return MoveTemp(*UnsavedError);
			}
		}
		return FText();
	}

	bool FVerseCodeActions::MoveFolderFiles(const FString& OldFolder, const FString& NewFolder)
	{
		using namespace Private;

		// Each new file is written before an old file goes, as two files which declare one definition fail the Verse build, so a failed write
		// leaves the old files
		TArray<FString> NewFilePaths;
		auto DeleteWrittenFiles = [&NewFilePaths]()
		{
			for (const FString& WrittenFilePath : NewFilePaths)
			{
				DeleteWrittenVerseFile(WrittenFilePath);
			}
		};
		for (const FString& OldFilePath : FindFolderFiles(OldFolder))
		{
			const FString NewFilePath = NewFolder / OldFilePath.RightChop(OldFolder.Len());
			FString Text;
			FString NewFileText;
			// A data source of the Content Browser can move the .verse files with the folder first, so an equal file counts as moved
			const bool bIsLoaded = LoadVerseFile(OldFilePath, Text);
			const bool bIsMoved = bIsLoaded && IFileManager::Get().FileExists(*NewFilePath)
				&& FFileHelper::LoadFileToString(NewFileText, *NewFilePath) && NewFileText.Equals(Text, ESearchCase::CaseSensitive);
			if (bIsMoved)
			{
				continue;
			}
			if (!bIsLoaded || IFileManager::Get().FileExists(*NewFilePath) || !WriteCheckedOutVerseFile(NewFilePath, Text))
			{
				UE_LOGF(LogVerseCodeActions, Warning, "Could not move '%ls' to '%ls'.", *OldFilePath, *NewFilePath);
				DeleteWrittenFiles();
				return false;
			}
			NewFilePaths.Add(NewFilePath);
		}
		if (!MarkVerseFilesForAdd(NewFilePaths))
		{
			DeleteWrittenFiles();
			return false;
		}
		// The module rename refuses first when source control shows an old file as checked out by another user or out of date, or gives no
		// state (FindFolderFileLockError). A mark for delete which still fails takes the steps of a delete, and the caller tells the user
		const bool bIsDone = DeleteFolderFiles(OldFolder);
		// The engine deletes the old folder of a folder rename only when the folder is empty, and the .verse files were in it then
		TArray<FString> LeftFiles;
		IFileManager::Get().FindFilesRecursive(LeftFiles, *OldFolder, TEXT("*"), /*Files=*/ true, /*Directories=*/ false);
		if (LeftFiles.IsEmpty() && IFileManager::Get().DirectoryExists(*OldFolder))
		{
			IFileManager::Get().DeleteDirectory(*OldFolder, /*RequireExists=*/ false, /*Tree=*/ true);
			FString OldPackagePath;
			IAssetRegistry* AssetRegistry = IAssetRegistry::Get();
			if (AssetRegistry && FPackageName::TryConvertFilenameToLongPackageName(OldFolder, OldPackagePath))
			{
				AssetRegistry->RemovePath(OldPackagePath);
			}
		}
		return bIsDone;
	}

	void FVerseCodeActions::NotifyFolderFilesMoved(TConstArrayView<FString> OldFilePaths, const FString& OldFolder, const FString& NewFolder)
	{
		using namespace Private;

		IAssetRegistry* AssetRegistry = IAssetRegistry::Get();
		for (const FString& OldFilePath : OldFilePaths)
		{
			const FString NewFilePath = NewFolder / OldFilePath.RightChop(OldFolder.Len());
			if (IFileManager::Get().FileExists(*OldFilePath) || !IFileManager::Get().FileExists(*NewFilePath))
			{
				continue;
			}
			if (AssetRegistry)
			{
				AssetRegistry->VerseDeleted(OldFilePath);
				AssetRegistry->VerseCreated(NewFilePath);
			}
			NotifyVerseFileDeleted(OldFilePath);
			NotifyVerseFileWritten(NewFilePath);
		}
	}

	FText FVerseCodeActions::FindUnsavedUseError(TConstArrayView<FVersePackagePath> Packages, TConstArrayView<FVersePathChange> Changes, const FString& Name)
	{
		using namespace Private;

		for (const FVersePackagePath& Package : Packages)
		{
			if (Package.bIsReadOnly || Package.DirPath.IsEmpty())
			{
				continue;
			}
			FString PackageDir = FPaths::ConvertRelativePathToFull(Package.DirPath);
			FPaths::NormalizeDirectoryName(PackageDir);
			for (const FString& FilePath : FindFolderFiles(PackageDir))
			{
				const FString UnsavedText = FindUnsavedDocumentText(FilePath);
				if (!UnsavedText.IsEmpty() && !RewriteVerseFullNamesOfFile(UnsavedText, FilePath, Packages, Changes).Equals(UnsavedText, ESearchCase::CaseSensitive))
				{
					return FText::Format(LOCTEXT("RenameUnsavedUse", "Cannot rename ``{0}``: ``{1}`` has unsaved changes which use it. Save them, then try again."),
						FText::FromString(Name), FText::FromString(FPaths::GetCleanFilename(FilePath)));
				}
			}
		}
		return FText();
	}

	TArray<FString> FVerseCodeActions::RewriteVerseFullNamesInPackages(const FVerseEditSources& Sources, TConstArrayView<FVersePathChange> Changes)
	{
		using namespace Private;

		TArray<FString> UnwrittenFiles;
		if (Changes.IsEmpty())
		{
			return UnwrittenFiles;
		}
		TArray<FString> OldLastLevels;
		for (const FVersePathChange& Change : Changes)
		{
			OldLastLevels.Add(FPaths::GetCleanFilename(Change.OldVersePath));
		}
		TSet<FString> VisitedFiles;
		// The new text of each file to write, by full path. The files are checked out in one call, as each call waits for the server
		TMap<FString, FString> NewTexts;
		// The update reads each .verse file of the project, which takes a while in a large project
		FScopedSlowTask SlowTask(static_cast<float>(Sources.Packages.Num()), LOCTEXT("UpdateNames", "Updating the Verse names..."));
		SlowTask.MakeDialogDelayed(1.0f);
		for (const FVersePackagePath& Package : Sources.Packages)
		{
			SlowTask.EnterProgressFrame();
			if (Package.bIsReadOnly || Package.DirPath.IsEmpty())
			{
				continue;
			}
			FString PackageDir = FPaths::ConvertRelativePathToFull(Package.DirPath);
			FPaths::NormalizeDirectoryName(PackageDir);
			for (const FString& FilePath : FindFolderFiles(PackageDir))
			{
				bool bIsVisited = false;
				VisitedFiles.Add(FilePath, &bIsVisited);
				if (bIsVisited)
				{
					continue;
				}
				// A file which does not read can use the old name
				FString Text;
				if (!LoadVerseFile(FilePath, Text))
				{
					UnwrittenFiles.Add(FPaths::GetCleanFilename(FilePath));
					continue;
				}
				// Each form of a full name holds the last level of the path, so a text without it needs no rewrite. An open Verse text editor
				// can hold unsaved uses of the old names, which its save would write back
				const FString UnsavedText = FindUnsavedDocumentText(FilePath);
				if (!Algo::AnyOf(OldLastLevels, [&Text, &UnsavedText](const FString& Level) { return ContainsVerseName(Text, Level) || ContainsVerseName(UnsavedText, Level); }))
				{
					continue;
				}
				// A file of a read-only package inside the folder of this package, or of a folder which a link puts there, stays
				if (CheckDiskEdit(FilePath, EDiskEditScope::Path, Sources.Packages, Sources.Plugins).Block != EDiskEditBlock::None)
				{
					continue;
				}
				FString NewText = RewriteVerseFullNamesOfFile(Text, FilePath, Sources.Packages, Changes);
				const bool bUnsavedTextUsesOldNames = !UnsavedText.IsEmpty()
					&& !RewriteVerseFullNamesOfFile(UnsavedText, FilePath, Sources.Packages, Changes).Equals(UnsavedText, ESearchCase::CaseSensitive);
				if (NewText.Equals(Text, ESearchCase::CaseSensitive) && !bUnsavedTextUsesOldNames)
				{
					continue;
				}
				if (HasUnsavedEdit(FilePath, Sources.UnsavedVersePaths))
				{
					UE_LOGF(LogVerseCodeActions, Warning, "'%ls' has unsaved changes, so its Verse names stay.", *FilePath);
					UnwrittenFiles.Add(FPaths::GetCleanFilename(FilePath));
				}
				else
				{
					NewTexts.Add(FilePath, MoveTemp(NewText));
				}
			}
		}
		TArray<FString> FilesToWrite;
		NewTexts.GenerateKeyArray(FilesToWrite);
		const bool bIsCheckedOut = FilesToWrite.IsEmpty() || CheckOutVerseFiles(FilesToWrite);
		for (const TPair<FString, FString>& NewText : NewTexts)
		{
			if (!bIsCheckedOut || !WriteCheckedOutVerseFile(NewText.Key, NewText.Value))
			{
				UnwrittenFiles.Add(FPaths::GetCleanFilename(NewText.Key));
			}
		}
		return UnwrittenFiles;
	}

	bool FVerseCodeActions::DeleteFolderFiles(const FString& Folder)
	{
		const TArray<FString> FilePaths = FindFolderFiles(Folder);
		// As in DeleteVerseFile, the copy of each file in the Verse IDE is emptied first
		UVerseCodeModelSubsystem* CodeModelSubsystem = UVerseCodeModelSubsystem::Get();
		TMap<FString, FString> OldTexts;
		TSet<FString> ReadOnlyFiles;
		for (const FString& FilePath : FilePaths)
		{
			FString OldText;
			if (!FFileHelper::LoadFileToString(OldText, *FilePath))
			{
				continue;
			}
			if (IFileManager::Get().IsReadOnly(*FilePath))
			{
				ReadOnlyFiles.Add(FilePath);
			}
			if (CodeModelSubsystem)
			{
				FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*FilePath, /*bNewReadOnlyValue=*/ false);
				CodeModelSubsystem->GetMutableCodeModel().Source().SaveSourceText(FilePath, FString());
			}
			OldTexts.Add(FilePath, MoveTemp(OldText));
		}
		// One source control call for all the files, as each call waits for the server. Source control marks a read-only file for delete too,
		// as a file which is not checked out is read-only. When MarkFilesForDelete fails, the steps of ContentBrowserFileData::DeleteFileItems
		// follow, and the delete counts as done with a message: a writable file goes from the disk alone, a file which was read-only stays,
		// and a file which MarkFilesForDelete deleted on disk without its mark stays deleted
		const bool bUsesSourceControl = USourceControlHelpers::IsEnabled();
		const bool bIsMarked = bUsesSourceControl && USourceControlHelpers::MarkFilesForDelete(FilePaths, /*bSilent*/ true);
		bool bIsDone = !bUsesSourceControl || bIsMarked;
		UE_CLOGF(!bIsDone, LogVerseCodeActions, Warning, "Source control could not mark each .verse file of '%ls' for delete.", *Folder);
		for (const FString& FilePath : FilePaths)
		{
			// The copy in the Verse IDE can clear the read-only flag of a file above, so ReadOnlyFiles holds the flag before the delete
			const bool bIsGone = !IFileManager::Get().FileExists(*FilePath)
				|| (!bIsMarked && !ReadOnlyFiles.Contains(FilePath) && IFileManager::Get().Delete(*FilePath, /*RequireExists=*/ false, /*EvenReadOnly=*/ true));
			if (!bIsGone)
			{
				// A file which stays gets its text back on disk and in the Verse IDE, as MarkFilesForDelete reverts an opened file first. A file
				// which was not checked out gets its read-only flag back, as source control leaves a closed file read-only
				if (const FString* OldText = OldTexts.Find(FilePath))
				{
					Private::RestoreVerseFile(FilePath, *OldText);
				}
				if (ReadOnlyFiles.Contains(FilePath))
				{
					FPlatformFileManager::Get().GetPlatformFile().SetReadOnly(*FilePath, /*bNewReadOnlyValue=*/ true);
				}
				UE_LOGF(LogVerseCodeActions, Warning, "Could not delete '%ls'.", *FilePath);
				bIsDone = false;
				continue;
			}
			if (IAssetRegistry* AssetRegistry = IAssetRegistry::Get())
			{
				AssetRegistry->VerseDeleted(FilePath);
			}
			Private::NotifyVerseFileDeleted(FilePath);
		}
		return bIsDone;
	}
} // namespace VerseContentBrowser

#undef LOCTEXT_NAMESPACE