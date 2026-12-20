// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Shapes/VerseCodeModelShapes.h"

#include "Containers/Set.h"
#include "Internationalization/Internationalization.h"
#include "Nodes/VerseCodeModelExpression.h"
#include "Nodes/VerseCodeModelFunction.h"
#include "Shapes/VerseCodeModelShapeView.h"
#include "Types/VerseCodeModelAccess.h"

#define LOCTEXT_NAMESPACE "VerseCodeModelShapes"

const TCHAR* FVerseShapes::HolePrefix = TEXT("vcm_hole_");
const TCHAR* FVerseShapes::SequencePrefix = TEXT("vcm_seq_");
const TCHAR* FVerseShapes::AnyName = TEXT("vcm_any");

namespace UE::VerseCodeModel::ShapesPrivate
{

static const TCHAR* const OverrideWord = TEXT("override");
static const TCHAR* const FinalWord = TEXT("final");

static FViewSlot MakeSingleSlot(FName Name, const TSharedPtr<const FVerseCodeModelExpr>& Child)
{
	FViewSlot Slot;
	Slot.Name = Name;
	if (Child.IsValid())
	{
		Slot.Items.Add(Child.Get());
	}
	return Slot;
}

static FViewSlot MakeListSlot(FName Name, const TArray<TWeakPtr<const FVerseCodeModelExpr>>& Children)
{
	FViewSlot Slot;
	Slot.Name = Name;
	Slot.bList = true;
	for (const TWeakPtr<const FVerseCodeModelExpr>& Child : Children)
	{
		if (const TSharedPtr<const FVerseCodeModelExpr> Pinned = Child.Pin())
		{
			Slot.Items.Add(Pinned.Get());
		}
	}
	return Slot;
}

static const TCHAR* LexBracketing(EVerseCodeModelBracketing Bracketing)
{
	return Bracketing == EVerseCodeModelBracketing::Square ? TEXT("Square") : TEXT("Round");
}

static const TCHAR* LexLoopForm(EVerseCodeModelLoopForm Form)
{
	switch (Form)
	{
	case EVerseCodeModelLoopForm::For:
		return TEXT("For");
	case EVerseCodeModelLoopForm::First:
		return TEXT("First");
	default:
		return TEXT("Loop");
	}
}

// The children are held by the parent, so the raw pointers in a view live as long as the expression viewed.
FExprView MakeView(const FVerseCodeModelExpr& Expr)
{
	using namespace UE::VerseCodeModel;

	FExprView View;
	View.Kind = Expr.GetNodeKind();
	if (const FVerseCodeModelBlockExpr* Block = CastNode<FVerseCodeModelBlockExpr>(&Expr))
	{
		// Only `let:` is a form a pattern can tell apart: `if (A, B)` and `if:` read as the same block of lines.
		if (Block->IsLet())
		{
			View.Attributes.Add(ShapeAttributes::Form, TEXT("Let"));
		}
		View.Slots.Add(MakeListSlot(ShapeSlots::Statements, Block->GetStatements()));
	}
	else if (const FVerseCodeModelIfExpr* If = CastNode<FVerseCodeModelIfExpr>(&Expr))
	{
		View.Slots.Add(MakeSingleSlot(Slots::Condition, If->GetConditions().Pin()));
		View.Slots.Add(MakeSingleSlot(Slots::Then, If->GetThen().Pin()));
		View.Slots.Add(MakeSingleSlot(Slots::Else, If->GetElse().Pin()));
	}
	else if (const FVerseCodeModelLoopExpr* Loop = CastNode<FVerseCodeModelLoopExpr>(&Expr))
	{
		View.Attributes.Add(ShapeAttributes::Form, LexLoopForm(Loop->GetForm()));
		View.Slots.Add(MakeSingleSlot(Slots::Filters, Loop->GetFilters().Pin()));
		View.Slots.Add(MakeSingleSlot(Slots::Body, Loop->GetBody().Pin()));
	}
	else if (const FVerseCodeModelReturnExpr* Return = CastNode<FVerseCodeModelReturnExpr>(&Expr))
	{
		View.Slots.Add(MakeSingleSlot(Slots::Result, Return->GetResult().Pin()));
	}
	else if (const FVerseCodeModelDefinitionExpr* Definition = CastNode<FVerseCodeModelDefinitionExpr>(&Expr))
	{
		View.Attributes.Add(ShapeAttributes::Name, Definition->GetName().ToString());
		View.Attributes.Add(ShapeAttributes::IsVar, Definition->IsVar() ? TEXT("true") : TEXT("false"));
		View.Attributes.Add(ShapeAttributes::DeclaredType, Definition->GetDeclaredTypeText());
		View.Slots.Add(MakeSingleSlot(Slots::Type, Definition->GetDomain().Pin()));
		View.Slots.Add(MakeSingleSlot(Slots::Value, Definition->GetValue().Pin()));
	}
	else if (const FVerseCodeModelAssignmentExpr* Assignment = CastNode<FVerseCodeModelAssignmentExpr>(&Expr))
	{
		View.Attributes.Add(ShapeAttributes::Operator, Assignment->GetOperator());
		View.Slots.Add(MakeSingleSlot(Slots::Target, Assignment->GetTarget().Pin()));
		View.Slots.Add(MakeSingleSlot(Slots::Value, Assignment->GetValue().Pin()));
	}
	else if (const FVerseCodeModelInvocationExpr* Call = CastNode<FVerseCodeModelInvocationExpr>(&Expr))
	{
		View.Attributes.Add(ShapeAttributes::Bracketing, LexBracketing(Call->GetBracketing()));
		View.Slots.Add(MakeSingleSlot(Slots::Callee, Call->GetCallee().Pin()));
		View.Slots.Add(MakeListSlot(ShapeSlots::Arguments, Call->GetArguments()));
	}
	else if (const FVerseCodeModelCastExpr* Cast = CastNode<FVerseCodeModelCastExpr>(&Expr))
	{
		View.Kind = EVerseCodeModelNodeKind::Invocation;
		View.Attributes.Add(ShapeAttributes::Bracketing, Cast->IsFallible() ? TEXT("Square") : TEXT("Round"));
		View.Slots.Add(MakeSingleSlot(Slots::Callee, Cast->GetTypeExpr().Pin()));
		View.Slots.Add(MakeListSlot(ShapeSlots::Arguments, {Cast->GetArgument()}));
	}
	else if (const FVerseCodeModelArchetypeExpr* Archetype = CastNode<FVerseCodeModelArchetypeExpr>(&Expr))
	{
		View.Attributes.Add(ShapeAttributes::TypeText, Archetype->GetTypeText());
		for (int32 Index = 0; Index < Archetype->GetArgumentNum(); ++Index)
		{
			View.Slots.Add(MakeSingleSlot(Archetype->GetArgumentName(Index), Archetype->GetArgumentValue(Index).Pin()));
		}
		// The same arguments by position, for a pattern whose argument name is a hole.
		for (int32 Index = 0; Index < Archetype->GetArgumentNum(); ++Index)
		{
			View.Attributes.Add(ShapeAttributes::ArgumentName(Index), Archetype->GetArgumentName(Index).ToString());
			View.Slots.Add(MakeSingleSlot(ShapeAttributes::ArgumentSlot(Index), Archetype->GetArgumentValue(Index).Pin()));
		}
	}
	else if (const FVerseCodeModelIdentifierExpr* Identifier = CastNode<FVerseCodeModelIdentifierExpr>(&Expr))
	{
		View.Attributes.Add(ShapeAttributes::Name, Identifier->GetName().ToString());
		View.Attributes.Add(ShapeAttributes::Qualifier, Identifier->GetQualifier());
		View.Slots.Add(MakeSingleSlot(Slots::Context, Identifier->GetContext().Pin()));
	}
	else if (const FVerseCodeModelArrayExpr* Array = CastNode<FVerseCodeModelArrayExpr>(&Expr))
	{
		View.Slots.Add(MakeListSlot(ShapeSlots::Elements, Array->GetElements()));
	}
	else if (const FVerseCodeModelOperatorExpr* Operator = CastNode<FVerseCodeModelOperatorExpr>(&Expr))
	{
		View.Attributes.Add(ShapeAttributes::Operator, Operator->GetOperator());
		View.Slots.Add(MakeListSlot(ShapeSlots::Operands, Operator->GetOperands()));
	}
	else
	{
		// A literal and an opaque node are their text.
		View.Attributes.Add(ShapeAttributes::Text, Expr.ToVerseText());
	}

	return View;
}

/** The words of a member's specifiers as one attribute: `override`, `final`, then the call specifiers as declared. */
static FString JoinSpecifiers(bool bOverride, bool bFinal, const TArray<FString>& CallSpecifiers)
{
	TArray<FString> Words;
	if (bOverride)
	{
		Words.Add(OverrideWord);
	}
	if (bFinal)
	{
		Words.Add(FinalWord);
	}
	Words.Append(CallSpecifiers);
	return FString::Join(Words, TEXT(" "));
}

/**
 * The access word the declaration spells before its parameter list, or none. Off the text rather than GetAccess: a
 * staged or imported override holds the inherited level as explicit, which its text does not state.
 */
static FString SpelledAccess(const FVerseCodeModelFunction& Function)
{
	int32 Paren = INDEX_NONE;
	const FString& Declaration = Function.GetDeclarationText();
	const FString Head = Declaration.FindChar(TEXT('('), Paren) ? Declaration.Left(Paren) : Declaration;
	for (int32 Index = 0; Index < static_cast<int32>(EVerseCodeModelAccess::Count); ++Index)
	{
		const TCHAR* Word = LexToString(static_cast<EVerseCodeModelAccess>(Index));
		if (Head.Contains(FString::Printf(TEXT("<%s"), Word), ESearchCase::CaseSensitive))
		{
			return Word;
		}
	}
	return FString();
}

FExprView MakeMemberView(const FVerseCodeModelFunction& Function)
{
	using namespace UE::VerseCodeModel;

	FExprView View;
	View.Kind = EVerseCodeModelNodeKind::Function;
	View.Attributes.Add(ShapeAttributes::Name, Function.GetName().ToString());
	View.Attributes.Add(ShapeAttributes::Access, SpelledAccess(Function));
	View.Attributes.Add(ShapeAttributes::Specifiers, JoinSpecifiers(Function.GetOrigin() == EVerseCodeModelMemberOrigin::Override, Function.IsFinal(), Function.GetCallSpecifiers()));
	View.Attributes.Add(ShapeAttributes::ReturnType, Function.GetReturnTypeText());
	View.Attributes.Add(ShapeAttributes::ParameterText, Function.GetParametersText());
	const TSharedPtr<const FVerseCodeModelBlockExpr> Body = Function.GetBody().Pin();
	View.Slots.Add(MakeListSlot(ShapeSlots::Statements, Body.IsValid() ? Body->GetStatements() : TArray<TWeakPtr<const FVerseCodeModelExpr>>()));
	return View;
}

FName ParseReservedName(const FString& Identifier, bool& bSequence, bool& bAny)
{
	bSequence = false;
	bAny = Identifier == FVerseShapes::AnyName;
	if (bAny)
	{
		return NAME_None;
	}
	if (Identifier.StartsWith(FVerseShapes::SequencePrefix, ESearchCase::CaseSensitive))
	{
		bSequence = true;
		return FName(Identifier.RightChop(FCString::Strlen(FVerseShapes::SequencePrefix)));
	}
	if (Identifier.StartsWith(FVerseShapes::HolePrefix, ESearchCase::CaseSensitive))
	{
		return FName(Identifier.RightChop(FCString::Strlen(FVerseShapes::HolePrefix)));
	}
	return NAME_None;
}

bool ContainsReservedPrefix(const FString& Text)
{
	return Text.Contains(FVerseShapes::HolePrefix, ESearchCase::CaseSensitive)
		|| Text.Contains(FVerseShapes::SequencePrefix, ESearchCase::CaseSensitive)
		|| Text.Contains(FVerseShapes::AnyName, ESearchCase::CaseSensitive);
}

static bool IsIdentifierChar(TCHAR Char)
{
	return FChar::IsAlnum(Char) || Char == TEXT('_');
}

/** Compiles the parsed pattern back into holes. Errors carry the first problem found. */
struct FPatternCompiler
{
	TArray<FVerseShapeHole>& Holes;

	FText Error;

	FVerseShapeHole& UseHole(FName Name, bool bSequence)
	{
		if (FVerseShapeHole* Existing = Holes.FindByPredicate([Name](const FVerseShapeHole& Hole) { return Hole.Name == Name; }))
		{
			// FName compares without case; a hole's reserved spelling does not, so `$a` and `$A` cannot be one hole.
			if (!Existing->Name.ToString().Equals(Name.ToString(), ESearchCase::CaseSensitive))
			{
				Fail(FText::Format(LOCTEXT("HoleCase", "'{0}' and '{1}' differ only in case; give holes names that differ otherwise."), FText::FromName(Existing->Name), FText::FromString(Name.ToString())));
			}
			return *Existing;
		}
		FVerseShapeHole& Hole = Holes.AddDefaulted_GetRef();
		Hole.Name = Name;
		Hole.bSequence = bSequence;
		return Hole;
	}

	bool Fail(const FText& InError)
	{
		if (Error.IsEmpty())
		{
			Error = InError;
		}
		return false;
	}

	/** A hole standing for the whole node: a bare reserved identifier. */
	bool TryCompileHole(const FVerseCodeModelExpr& Expr, bool bInList, FVerseShapeNode& Out)
	{
		const FVerseCodeModelIdentifierExpr* Identifier = CastNode<FVerseCodeModelIdentifierExpr>(&Expr);
		if (Identifier == nullptr || Identifier->GetContext().IsValid() || !Identifier->GetQualifier().IsEmpty())
		{
			return false;
		}

		bool bSequence = false;
		bool bAny = false;
		const FName HoleName = ParseReservedName(Identifier->GetName().ToString(), bSequence, bAny);
		if (bAny)
		{
			Out.Type = EVerseShapeNodeType::Any;
			return true;
		}
		if (HoleName.IsNone())
		{
			return false;
		}
		if (bSequence && HoleName == TEXT("_") && bInList)
		{
			// `$$$_`: any run, bound to nothing.
			Out.Type = EVerseShapeNodeType::Sequence;
			Out.HoleName = NAME_None;
			return true;
		}
		if (bSequence && !bInList)
		{
			Fail(FText::Format(LOCTEXT("SequenceOutsideList", "'$$${0}' stands where one node goes; a sequence hole stands only in a list (statements, arguments, operands, elements)."), FText::FromName(HoleName)));
			return true;
		}

		const FVerseShapeHole& Hole = UseHole(HoleName, bSequence);
		if (Hole.bSequence != bSequence)
		{
			Fail(FText::Format(LOCTEXT("HoleBothForms", "'{0}' is used both as a hole and as a sequence hole."), FText::FromName(HoleName)));
			return true;
		}

		Out.Type = bSequence ? EVerseShapeNodeType::Sequence : EVerseShapeNodeType::Hole;
		Out.HoleName = HoleName;
		return true;
	}

	/**
	 * Whether a pattern node tests Slot. An archetype's argument is tested once: by name when the pattern names it, by
	 * position (its ArgumentSlot) when the name is a hole.
	 */
	static bool IsPatternSlot(const FVerseCodeModelExpr& Expr, const FExprView& View, const FViewSlot& Slot)
	{
		const FVerseCodeModelArchetypeExpr* Archetype = CastNode<FVerseCodeModelArchetypeExpr>(&Expr);
		if (Archetype == nullptr)
		{
			return true;
		}
		for (int32 Index = 0; Index < Archetype->GetArgumentNum(); ++Index)
		{
			const bool bNameIsHole = ContainsReservedPrefix(Archetype->GetArgumentName(Index).ToString());
			if (Slot.Name == ShapeAttributes::ArgumentSlot(Index))
			{
				return bNameIsHole;
			}
			if (Slot.Name == Archetype->GetArgumentName(Index))
			{
				return !bNameIsHole;
			}
		}
		return true;
	}

	bool CompileAttributes(const FVerseCodeModelExpr& Expr, const FExprView& View, FVerseShapeNode& Out)
	{
		for (const TPair<FName, FString>& Attribute : View.Attributes)
		{
			// A written argument name is tested by its slot; only a hole on one takes part as an attribute.
			if (ShapeAttributes::ParseArgumentNameIndex(Attribute.Key) != INDEX_NONE && !ContainsReservedPrefix(Attribute.Value))
			{
				continue;
			}

			bool bSequence = false;
			bool bAny = false;
			const FName HoleName = ParseReservedName(Attribute.Value, bSequence, bAny);
			if (!HoleName.IsNone() && !bSequence)
			{
				UseHole(HoleName, false);
				Out.AttributeHoles.Add(Attribute.Key, HoleName);
			}
			else if (bAny)
			{
				continue;
			}
			else if (ContainsReservedPrefix(Attribute.Value))
			{
				return Fail(FText::Format(LOCTEXT("PartialHole", "A hole is a whole name, not part of one: '{0}' of a {1} is '{2}'."),
					FText::FromName(Attribute.Key), FText::FromString(LexToString(Expr.GetNodeKind())), FText::FromString(Attribute.Value)));
			}
			else
			{
				Out.Attributes.Add(Attribute.Key, Attribute.Value);
			}
		}
		return true;
	}

	bool Compile(const FVerseCodeModelExpr& Expr, bool bInList, FVerseShapeNode& Out)
	{
		if (TryCompileHole(Expr, bInList, Out))
		{
			return Error.IsEmpty();
		}

		const FExprView View = MakeView(Expr);
		Out.Type = EVerseShapeNodeType::Node;
		Out.Kind = View.Kind;
		if (!CompileAttributes(Expr, View, Out))
		{
			return false;
		}

		for (const FViewSlot& Slot : View.Slots)
		{
			if (!IsPatternSlot(Expr, View, Slot))
			{
				continue;
			}

			FVerseShapeSlot& PatternSlot = Out.Slots.AddDefaulted_GetRef();
			PatternSlot.Name = Slot.Name;
			PatternSlot.bList = Slot.bList;
			for (const FVerseCodeModelExpr* Item : Slot.Items)
			{
				if (!Compile(*Item, Slot.bList, PatternSlot.Items.AddDefaulted_GetRef()))
				{
					return false;
				}
			}
		}
		return true;
	}
};

static bool IsAccessWord(const FString& Word)
{
	for (int32 Index = 0; Index < static_cast<int32>(EVerseCodeModelAccess::Count); ++Index)
	{
		if (Word == LexToString(static_cast<EVerseCodeModelAccess>(Index)))
		{
			return true;
		}
	}
	return false;
}

/** The declaration half of a member pattern: the attributes a function declaration spells, each a literal or a hole. */
struct FMemberPatternCompiler
{
	FPatternCompiler& Compiler;

	/** A text that is one hole binds Attribute; one that spells a hole as part of itself is refused; anything else is a literal test. */
	bool CompileAttribute(FName Attribute, const FString& Text, FVerseShapeNode& Out)
	{
		bool bSequence = false;
		bool bAny = false;
		const FName HoleName = ParseReservedName(Text.TrimStartAndEnd(), bSequence, bAny);
		if (!HoleName.IsNone() && !bSequence)
		{
			Compiler.UseHole(HoleName, false);
			Out.AttributeHoles.Add(Attribute, HoleName);
			return Compiler.Error.IsEmpty();
		}
		if (bAny || bSequence || ContainsReservedPrefix(Text))
		{
			return Compiler.Fail(FText::Format(LOCTEXT("MemberPartialHole", "A declaration's {0} is a name or one hole, not '{1}'."), FText::FromName(Attribute), FText::FromString(Text)));
		}
		Out.Attributes.Add(Attribute, Text);
		return true;
	}

	bool Compile(const FVerseCodeModelFunctionDeclarationText& Declaration, FVerseShapeNode& Out)
	{
		using namespace UE::VerseCodeModel;

		Out.Type = EVerseShapeNodeType::Node;
		Out.Kind = EVerseCodeModelNodeKind::Function;

		if (!CompileAttribute(ShapeAttributes::Name, Declaration.Name, Out))
		{
			return false;
		}

		// The words before the parameter list: the access level, a hole standing for it, or a specifier such as `override`.
		FString Access;
		TArray<FString> Specifiers;
		for (const FString& Word : Declaration.NameSpecifiers)
		{
			bool bSequence = false;
			bool bAny = false;
			const bool bIsHole = !ParseReservedName(Word, bSequence, bAny).IsNone() || bAny || bSequence;
			if (IsAccessWord(Word) || bIsHole)
			{
				if (!Access.IsEmpty())
				{
					return Compiler.Fail(LOCTEXT("MemberTwoAccess", "A declaration states one access level."));
				}
				Access = Word;
			}
			else
			{
				Specifiers.Add(Word);
			}
		}
		if (!CompileAttribute(ShapeAttributes::Access, Access, Out))
		{
			return false;
		}

		const FString SpecifierText = JoinSpecifiers(Specifiers.Contains(OverrideWord), Specifiers.Contains(FinalWord), Declaration.CallSpecifiers);
		if (ContainsReservedPrefix(SpecifierText) || ContainsReservedPrefix(FString::Join(Specifiers, TEXT(" "))))
		{
			return Compiler.Fail(LOCTEXT("MemberSpecifierHole", "A declaration's specifiers are compared as written; a hole cannot stand for one."));
		}
		Out.Attributes.Add(ShapeAttributes::Specifiers, SpecifierText);

		if (!CompileAttribute(ShapeAttributes::ReturnType, Declaration.ReturnTypeText, Out))
		{
			return false;
		}

		if (ContainsReservedPrefix(Declaration.ParametersText))
		{
			return Compiler.Fail(LOCTEXT("MemberParameterHole", "A declaration's parameter list is compared as written; a hole cannot stand in it."));
		}
		Out.Attributes.Add(ShapeAttributes::ParameterText, Declaration.ParametersText);

		// The body's statements, each a pattern node of its own; a declaration without a body matches one without.
		FVerseShapeSlot& Statements = Out.Slots.AddDefaulted_GetRef();
		Statements.Name = ShapeSlots::Statements;
		Statements.bList = true;
		TArray<TSharedRef<FVerseCodeModelExpr>> BodyStatements;
		if (!FVerseCodeModelExpr::ParseStatementsText(Declaration.BodyText, BodyStatements))
		{
			return Compiler.Fail(LOCTEXT("MemberBodyNotParsed", "The declaration's body does not parse as Verse."));
		}
		for (const TSharedRef<FVerseCodeModelExpr>& Statement : BodyStatements)
		{
			if (!Compiler.Compile(*Statement, /*bInList*/ true, Statements.Items.AddDefaulted_GetRef()))
			{
				return false;
			}
		}
		return true;
	}
};

static FString ReplaceWord(const FString& Text, const FString& Word, const FString& Replacement)
{
	FString Result;
	int32 Index = 0;
	while (Index < Text.Len())
	{
		const int32 Found = Text.Find(Word, ESearchCase::CaseSensitive, ESearchDir::FromStart, Index);
		if (Found == INDEX_NONE)
		{
			Result += Text.Mid(Index);
			break;
		}

		const int32 End = Found + Word.Len();
		const bool bWordStart = Found == 0 || !IsIdentifierChar(Text[Found - 1]);
		const bool bWordEnd = End >= Text.Len() || !IsIdentifierChar(Text[End]);
		Result += Text.Mid(Index, Found - Index);
		Result += bWordStart && bWordEnd ? Replacement : Word;
		Index = End;
	}
	return Result;
}

/** Each line of Text but the first given Indent in front. */
static FString IndentFollowingLines(const FString& Text, const FString& Indent)
{
	TArray<FString> Lines;
	Text.ParseIntoArrayLines(Lines, /*bCullEmpty*/ false);
	FString Result;
	for (int32 Index = 0; Index < Lines.Num(); ++Index)
	{
		Result += Index == 0 ? Lines[Index] : TEXT("\n") + Indent + Lines[Index];
	}
	return Result;
}

/** Text with each whole-word Word taken out of the list it is an item of, with the comma that separated it. */
static FString RemoveListItem(const FString& Text, const FString& Word)
{
	FString Result = Text;
	for (int32 Found = Result.Find(Word, ESearchCase::CaseSensitive); Found != INDEX_NONE; Found = Result.Find(Word, ESearchCase::CaseSensitive, ESearchDir::FromStart, Found))
	{
		const int32 End = Found + Word.Len();
		if ((Found > 0 && IsIdentifierChar(Result[Found - 1])) || (End < Result.Len() && IsIdentifierChar(Result[End])))
		{
			Found = End;
			continue;
		}

		int32 Start = Found;
		int32 Stop = End;
		if (Result.Mid(Found - 2, 2) == TEXT(", "))
		{
			Start = Found - 2;
		}
		else if (Result.Mid(End, 2) == TEXT(", "))
		{
			Stop = End + 2;
		}
		Result.RemoveAt(Start, Stop - Start);
		Found = Start;
	}
	return Result;
}

/** A sequence hole that is a whole line takes one line per line of its value; one inline takes them joined by commas. */
static FString FillSequence(const FString& Text, const FString& Reserved, const FString& Value)
{
	TArray<FString> ValueLines;
	Value.ParseIntoArrayLines(ValueLines, /*bCullEmpty*/ true);

	TArray<FString> Lines;
	Text.ParseIntoArrayLines(Lines, /*bCullEmpty*/ false);
	TArray<FString> Out;
	for (const FString& Line : Lines)
	{
		if (Line.TrimStartAndEnd() == Reserved)
		{
			const FString Indent = Line.Left(Line.Find(Reserved, ESearchCase::CaseSensitive));
			for (const FString& ValueLine : ValueLines)
			{
				Out.Add(Indent + ValueLine.TrimEnd());
			}
			continue;
		}

		FString Filled = Line;
		if (ValueLines.IsEmpty())
		{
			Filled = RemoveListItem(Filled, Reserved);
		}
		else
		{
			TArray<FString> Trimmed;
			for (const FString& ValueLine : ValueLines)
			{
				Trimmed.Add(ValueLine.TrimStartAndEnd());
			}
			Filled = ReplaceWord(Filled, Reserved, FString::Join(Trimmed, TEXT(", ")));
		}
		Out.Add(Filled);
	}
	return FString::Join(Out, TEXT("\n"));
}

/** Fills each `vcm_hole_X` on a line, continuation lines of its value at the line's indentation. */
static FString FillHole(const FString& Text, const FString& Reserved, const FString& Value)
{
	TArray<FString> Lines;
	Text.ParseIntoArrayLines(Lines, /*bCullEmpty*/ false);
	for (FString& Line : Lines)
	{
		const FString Indent = Line.Left(Line.Len() - Line.TrimStart().Len());
		Line = ReplaceWord(Line, Reserved, IndentFollowingLines(Value.TrimStartAndEnd(), Indent));
	}
	return FString::Join(Lines, TEXT("\n"));
}

} // namespace UE::VerseCodeModel::ShapesPrivate

bool FVerseShapes::RewriteHoles(const FString& Pattern, FString& OutReserved, FText& OutError)
{
	using namespace UE::VerseCodeModel::ShapesPrivate;

	if (ContainsReservedPrefix(Pattern))
	{
		OutError = FText::Format(LOCTEXT("ReservedInPattern", "The pattern spells a reserved name ({0}, {1} or {2}) itself; write holes as $Name."),
			FText::FromString(HolePrefix), FText::FromString(SequencePrefix), FText::FromString(AnyName));
		return false;
	}

	OutReserved.Reset();
	int32 Index = 0;
	while (Index < Pattern.Len())
	{
		const TCHAR Char = Pattern[Index];
		if (Char == TEXT('"'))
		{
			// A string runs to the next unescaped quote; a `$` inside it is text.
			const int32 Start = Index++;
			while (Index < Pattern.Len() && Pattern[Index] != TEXT('"'))
			{
				Index += Pattern[Index] == TEXT('\\') ? 2 : 1;
			}
			Index = FMath::Min(Index + 1, Pattern.Len());
			OutReserved += Pattern.Mid(Start, Index - Start);
			continue;
		}
		if (Char == TEXT('#'))
		{
			const int32 End = Pattern.Find(TEXT("\n"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Index);
			const int32 Stop = End == INDEX_NONE ? Pattern.Len() : End;
			OutReserved += Pattern.Mid(Index, Stop - Index);
			Index = Stop;
			continue;
		}
		if (Char != TEXT('$'))
		{
			OutReserved.AppendChar(Char);
			++Index;
			continue;
		}

		const bool bSequence = Pattern.Mid(Index, 3) == TEXT("$$$");
		const int32 NameStart = Index + (bSequence ? 3 : 1);
		int32 NameEnd = NameStart;
		while (NameEnd < Pattern.Len() && IsIdentifierChar(Pattern[NameEnd]))
		{
			++NameEnd;
		}

		const FString Name = Pattern.Mid(NameStart, NameEnd - NameStart);
		if (Name.IsEmpty() || FChar::IsDigit(Name[0]))
		{
			OutError = FText::Format(LOCTEXT("BadHoleName", "A '$' at {0} is not followed by a hole name (letters, digits and '_', not starting with a digit)."), Index);
			return false;
		}

		if (Name == TEXT("_"))
		{
			OutReserved += bSequence ? FString(SequencePrefix) + Name : FString(AnyName);
		}
		else
		{
			OutReserved += (bSequence ? SequencePrefix : HolePrefix) + Name;
		}
		Index = NameEnd;
	}
	return true;
}

bool FVerseShapes::CompilePattern(const FString& Pattern, FVerseShapePattern& OutPattern, TArray<FVerseShapeHole>& InOutHoles, FText& OutError)
{
	using namespace UE::VerseCodeModel;
	using namespace UE::VerseCodeModel::ShapesPrivate;

	OutPattern = FVerseShapePattern();
	OutPattern.Text = Pattern;
	if (!RewriteHoles(Pattern, OutPattern.ReservedText, OutError))
	{
		return false;
	}

	TArray<TSharedRef<FVerseCodeModelExpr>> Statements;
	if (!FVerseCodeModelExpr::ParseStatementsText(OutPattern.ReservedText, Statements))
	{
		OutError = FText::Format(LOCTEXT("PatternNotParsed", "The pattern does not parse as Verse:\n{0}"), FText::FromString(OutPattern.ReservedText));
		return false;
	}
	if (Statements.Num() != 1)
	{
		OutError = FText::Format(LOCTEXT("PatternNotOneStatement", "A pattern is one statement or expression; this one spells {0}."), Statements.Num());
		return false;
	}

	FPatternCompiler Compiler{InOutHoles};
	if (!Compiler.Compile(*Statements[0], /*bInList*/ false, OutPattern.Root))
	{
		OutError = Compiler.Error;
		return false;
	}
	return true;
}

bool FVerseShapes::CompileMemberPattern(const FString& Pattern, FVerseShapePattern& OutPattern, TArray<FVerseShapeHole>& InOutHoles, FText& OutError)
{
	using namespace UE::VerseCodeModel;
	using namespace UE::VerseCodeModel::ShapesPrivate;

	OutPattern = FVerseShapePattern();
	OutPattern.Text = Pattern;
	if (!RewriteHoles(Pattern, OutPattern.ReservedText, OutError))
	{
		return false;
	}

	const TOptional<FVerseCodeModelFunctionDeclarationText> Declaration = FVerseCodeModelFunction::ParseDeclarationText(OutPattern.ReservedText);
	if (!Declaration.IsSet())
	{
		OutError = FText::Format(LOCTEXT("MemberPatternNotDeclaration", "A member pattern is a function declaration; this one does not read as one:\n{0}"), FText::FromString(OutPattern.ReservedText));
		return false;
	}

	FPatternCompiler Compiler{InOutHoles};
	FMemberPatternCompiler MemberCompiler{Compiler};
	if (!MemberCompiler.Compile(*Declaration, OutPattern.Root))
	{
		OutError = Compiler.Error;
		return false;
	}
	return true;
}

bool FVerseShapes::IsMemberShape(const FVerseShape& Shape)
{
	return FName(*Shape.Within.TrimStartAndEnd()) == FName(UE::VerseCodeModel::ShapeSlots::Members);
}

bool FVerseShapes::FromPattern(FName ShapeName, const FString& Within, const FString& Pattern, FVerseShape& OutShape, FText& OutError)
{
	OutShape = FVerseShape();
	OutShape.Name = ShapeName;
	OutShape.Within = Within;
	if (ShapeName.IsNone() || Within.IsEmpty())
	{
		OutError = LOCTEXT("ShapeNeedsNameAndWithin", "A shape needs a name and the block it reads (\"within\").");
		return false;
	}
	FVerseShapePattern& Compiled = OutShape.Alternatives.AddDefaulted_GetRef();
	const bool bCompiled = IsMemberShape(OutShape)
		? CompileMemberPattern(Pattern, Compiled, OutShape.Holes, OutError)
		: CompilePattern(Pattern, Compiled, OutShape.Holes, OutError);
	return bCompiled && Validate(OutShape, OutError);
}

bool FVerseShapes::Instantiate(const FVerseShape& Shape, int32 Alternative, const TMap<FName, FString>& Values, FString& OutText, FText& OutError)
{
	using namespace UE::VerseCodeModel::ShapesPrivate;

	if (!Shape.Alternatives.IsValidIndex(Alternative))
	{
		OutError = FText::Format(LOCTEXT("NoAlternative", "'{0}' has no pattern {1}."), FText::FromName(Shape.Name), Alternative);
		return false;
	}

	// A default may name other holes; a value the caller gives is text as written.
	TMap<FName, FString> Filled;
	TSet<FName> FromDefault;
	for (const FVerseShapeHole& Hole : Shape.Holes)
	{
		if (!UsesHole(Shape, Alternative, Hole.Name))
		{
			continue;
		}
		const FString* Value = Values.Find(Hole.Name);
		const FString* Default = Shape.Defaults.Find(Hole.Name);
		if (Value == nullptr && Default == nullptr)
		{
			if (Hole.bSequence)
			{
				Filled.Add(Hole.Name, FString());
				continue;
			}
			OutError = FText::Format(LOCTEXT("HoleWithoutValue", "'{0}' needs a value for ${1}: it has no default."), FText::FromName(Shape.Name), FText::FromName(Hole.Name));
			return false;
		}
		Filled.Add(Hole.Name, Value != nullptr ? *Value : *Default);
		if (Value == nullptr)
		{
			FromDefault.Add(Hole.Name);
		}
	}

	// One pass per hole reaches every chain of defaults naming defaults; a cycle is left unexpanded and refused below.
	for (int32 Pass = 0; Pass < Filled.Num(); ++Pass)
	{
		for (TPair<FName, FString>& Entry : Filled)
		{
			if (!FromDefault.Contains(Entry.Key))
			{
				continue;
			}
			for (const TPair<FName, FString>& Other : Filled)
			{
				if (Other.Key != Entry.Key)
				{
					const FString Reserved = FString(HolePrefix) + Other.Key.ToString();
					Entry.Value = ReplaceWord(Entry.Value.Replace(*(TEXT("$") + Other.Key.ToString()), *Reserved, ESearchCase::CaseSensitive), Reserved, Other.Value.TrimStartAndEnd());
				}
			}
		}
	}

	FString Text = Shape.Alternatives[Alternative].ReservedText;
	for (const FVerseShapeHole& Hole : Shape.Holes)
	{
		const FString* FoundValue = Filled.Find(Hole.Name);
		if (FoundValue == nullptr)
		{
			continue;
		}
		const FString& Value = *FoundValue;
		Text = Hole.bSequence
			? FillSequence(Text, SequencePrefix + Hole.Name.ToString(), Value)
			: FillHole(Text, HolePrefix + Hole.Name.ToString(), Value);
	}

	if (ContainsReservedPrefix(Text))
	{
		OutError = FText::Format(LOCTEXT("UnfilledHole", "'{0}' still has a hole after filling: {1}"), FText::FromName(Shape.Name), FText::FromString(Text));
		return false;
	}
	OutText = MoveTemp(Text);
	return true;
}

bool FVerseShapes::UsesHole(const FVerseShape& Shape, int32 Alternative, FName HoleName)
{
	using namespace UE::VerseCodeModel::ShapesPrivate;

	if (!Shape.Alternatives.IsValidIndex(Alternative))
	{
		return false;
	}
	const FString& Reserved = Shape.Alternatives[Alternative].ReservedText;
	const FString Name = HoleName.ToString();
	for (const FString& Spelling : {FString(HolePrefix) + Name, FString(SequencePrefix) + Name})
	{
		if (ReplaceWord(Reserved, Spelling, FString()) != Reserved)
		{
			return true;
		}
	}
	return false;
}

FString FVerseShapes::NormalizeText(const FString& Text)
{
	FString Result;
	Result.Reserve(Text.Len());
	for (const TCHAR Char : Text)
	{
		if (!FChar::IsWhitespace(Char))
		{
			Result.AppendChar(Char);
		}
	}
	return Result;
}

const FVerseShapeHole* FVerseShape::FindHole(FName HoleName) const
{
	return Holes.FindByPredicate([HoleName](const FVerseShapeHole& Hole) { return Hole.Name == HoleName; });
}

const FVerseShapeBinding* FVerseShapeRow::FindBinding(FName HoleName) const
{
	return Bindings.FindByPredicate([HoleName](const FVerseShapeBinding& Binding) { return Binding.Hole == HoleName; });
}

const FVerseShapeRow* FVerseShapeRead::FindRow(const FString& Key) const
{
	return Key.IsEmpty() ? nullptr : Rows.FindByPredicate([&Key](const FVerseShapeRow& Row) { return Row.Key == Key; });
}

TArray<const FVerseShapeRow*> FVerseShapeRead::GetMatches() const
{
	TArray<const FVerseShapeRow*> Matches;
	for (const FVerseShapeRow& Row : Rows)
	{
		if (!Row.IsOpaque())
		{
			Matches.Add(&Row);
		}
	}
	return Matches;
}

static TMap<FName, TSharedRef<const FVerseShapeNative>>& GetNativeRegistry()
{
	static TMap<FName, TSharedRef<const FVerseShapeNative>> Registry;
	return Registry;
}

void FVerseShapeNatives::Register(FName Id, FVerseShapeNative Native)
{
	check(IsInGameThread());
	GetNativeRegistry().Add(Id, MakeShared<const FVerseShapeNative>(MoveTemp(Native)));
}

void FVerseShapeNatives::Unregister(FName Id)
{
	check(IsInGameThread());
	GetNativeRegistry().Remove(Id);
}

TSharedPtr<const FVerseShapeNative> FVerseShapeNatives::Find(FName Id)
{
	const TSharedRef<const FVerseShapeNative>* Found = GetNativeRegistry().Find(Id);
	return Found != nullptr ? Found->ToSharedPtr() : nullptr;
}

TArray<FName> FVerseShapeNatives::GetIds()
{
	TArray<FName> Ids;
	GetNativeRegistry().GetKeys(Ids);
	Ids.Sort(FNameLexicalLess());
	return Ids;
}

static TMap<FName, TSharedRef<const FVerseShape>>& GetShapeLibrary()
{
	static TMap<FName, TSharedRef<const FVerseShape>> Library;
	return Library;
}

void FVerseShapeLibrary::Define(FVerseShape Shape)
{
	check(IsInGameThread());
	const FName Name = Shape.Name;
	GetShapeLibrary().Add(Name, MakeShared<const FVerseShape>(MoveTemp(Shape)));
}

void FVerseShapeLibrary::Remove(FName ShapeName)
{
	check(IsInGameThread());
	GetShapeLibrary().Remove(ShapeName);
}

TSharedPtr<const FVerseShape> FVerseShapeLibrary::Find(FName ShapeName)
{
	const TSharedRef<const FVerseShape>* Found = GetShapeLibrary().Find(ShapeName);
	return Found != nullptr ? Found->ToSharedPtr() : nullptr;
}

TArray<FName> FVerseShapeLibrary::GetNames()
{
	TArray<FName> Names;
	GetShapeLibrary().GetKeys(Names);
	Names.Sort(FNameLexicalLess());
	return Names;
}

#undef LOCTEXT_NAMESPACE
