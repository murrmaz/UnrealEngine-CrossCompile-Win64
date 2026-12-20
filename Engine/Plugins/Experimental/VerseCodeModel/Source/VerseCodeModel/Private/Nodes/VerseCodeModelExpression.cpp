// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Nodes/VerseCodeModelExpression.h"

#include "Algo/AllOf.h"

#include "Nodes/VerseCodeModelBuilder.h"
#include "Nodes/VerseCodeModelFunction.h"
#include "Read/VerseCodeModelExtractBody.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(VerseCodeModelExpression)

namespace UE::VerseCodeModel::Private
{

template <typename TChildPtr>
static void AddChild(TArray<const FVerseCodeModelNode*>& OutChildren, const TChildPtr& Child)
{
	if (Child.IsValid())
	{
		OutChildren.Add(Child.Get());
	}
}

static void AddChild(TArray<const FVerseCodeModelNode*>& OutChildren, const TSharedRef<FVerseCodeModelExpr>& Child)
{
	OutChildren.Add(&Child.Get());
}

template <typename TItem>
static int32 IndexOfChild(const TArray<TItem>& Items, const FVerseCodeModelNode& Child)
{
	return Items.IndexOfByPredicate([&Child](const TItem& Item) { return &*Item == &Child; });
}

static FString TextOf(const TSharedPtr<FVerseCodeModelExpr>& Expr)
{
	return Expr.IsValid() ? Expr->ToVerseText() : FString();
}

/** A block's statements joined by Separator on one line: an if's conditions, a for's filters. */
static FString JoinInline(const FVerseCodeModelBlockExpr& Block, const TCHAR* Separator)
{
	TArray<FString> Texts;
	for (const TWeakPtr<const FVerseCodeModelExpr>& Statement : Block.GetStatements())
	{
		Texts.Add(Statement.Pin()->ToVerseText());
	}
	return FString::Join(Texts, Separator);
}

/** Whether Expr is written on a line of its own: a statement of a block that is not the conditions of an if or the filters of a loop. */
static bool IsOnItsOwnLine(const FVerseCodeModelExpr& Expr)
{
	const FVerseCodeModelBlockExpr* Block = CastNode<FVerseCodeModelBlockExpr>(Expr.GetParentNode());
	if (Block == nullptr)
	{
		return false;
	}
	if (const FVerseCodeModelIfExpr* If = CastNode<FVerseCodeModelIfExpr>(Block->GetParentNode()))
	{
		return If->GetConditions().Pin().Get() != Block;
	}
	if (const FVerseCodeModelLoopExpr* Loop = CastNode<FVerseCodeModelLoopExpr>(Block->GetParentNode()))
	{
		return Loop->GetFilters().Pin().Get() != Block;
	}
	return true;
}

/**
 * The owner of the body Expr is in, told that the body changed. True for a detached tree, which has no owner to tell.
 * False, with the reason logged, for a tree held by something that owns no body, whose edit nothing would write.
 */
static bool NotifyBodyOwner(const FVerseCodeModelExpr& Expr)
{
	const FVerseCodeModelNode* Root = &Expr;
	while (Root->GetParentNode() != nullptr && Root->IsA<FVerseCodeModelExpr>())
	{
		Root = Root->GetParentNode();
	}
	if (Root->IsA<FVerseCodeModelExpr>())
	{
		return true;
	}

	// A field's initializer: the value holding the tree validates it, as a function validates its body.
	if (const FVerseCodeModelExpressionValue* Holder = CastNode<FVerseCodeModelExpressionValue>(Root))
	{
		return FModelBuilder::NotifyExpressionValueEdited(*Holder);
	}

	if (const FVerseCodeModelBodyOwner* Owner = FVerseCodeModelBodyOwner::FindBodyOwner(*Root))
	{
		// The tree is the owner's own and the edit came through a mutator, so writing back through the const
		// parent chain changes nothing the owner does not already own.
		return FModelBuilder::NotifyBodyEdited(const_cast<FVerseCodeModelBodyOwner&>(*Owner));
	}

	UE_LOGF(LogVerseCodeModel, Log, "The %ls is held by a %ls, which owns no body, so the edit has nowhere to be written.", LexToString(Expr.GetNodeKind()), LexToString(Root->GetNodeKind()));
	return false;
}

static bool IsInsertIndexInRange(int32 Index, int32 Num, const TCHAR* What)
{
	if (Index < 0 || Index > Num)
	{
		UE_LOGF(LogVerseCodeModel, Log, "%ls %d is out of range: there are %d.", What, Index, Num);
		return false;
	}
	return true;
}

static bool IsIndexInRange(int32 Index, int32 Num, const TCHAR* What)
{
	if (Index < 0 || Index >= Num)
	{
		UE_LOGF(LogVerseCodeModel, Log, "There is no %ls %d: there are %d.", What, Index, Num);
		return false;
	}
	return true;
}

} // namespace UE::VerseCodeModel::Private

// --- Base

bool FVerseCodeModelExpr::IsModified() const
{
	if (Original.IsValid())
	{
		return true;
	}

	TArray<const FVerseCodeModelNode*> Children;
	GetChildNodes(Children);
	for (const FVerseCodeModelNode* Child : Children)
	{
		if (Child->IsModified())
		{
			return true;
		}
	}

	return false;
}

bool FVerseCodeModelExpr::SetPrefixComment(const FString& InComment)
{
	FString Comment = InComment.Replace(TEXT("\r\n"), TEXT("\n"));
	Comment.ReplaceInline(TEXT("\r"), TEXT("\n"));
	if (Comment == PrefixComment)
	{
		return true;
	}
	if (GetParentNode() != nullptr && !UE::VerseCodeModel::Private::IsOnItsOwnLine(*this))
	{
		UE_LOGF(LogVerseCodeModel, Log, "The %ls is not written on a line of its own, so no comment can go above it.", LexToString(GetNodeKind()));
		return false;
	}

	const FString Previous = PrefixComment;
	return Edit(
		[this, &Comment] { PrefixComment = Comment; },
		[this, &Previous] { PrefixComment = Previous; });
}

FString FVerseCodeModelExpr::ToVerseText(int32 Indent) const
{
	return IndentLines(IsModified() || SourceText.IsEmpty() || RendersFromStructure() ? RenderCanonical() : SourceText, Indent);
}

bool FVerseCodeModelExpr::ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement)
{
	UE_LOGF(LogVerseCodeModel, Log, "A %ls has no child expression to replace.", LexToString(GetNodeKind()));
	return false;
}

bool FVerseCodeModelExpr::Edit(TFunctionRef<void()> Apply, TFunctionRef<void()> Revert)
{
	const bool bFirstChange = !Original.IsValid();
	if (bFirstChange)
	{
		Original = Clone();
	}

	Apply();
	if (UE::VerseCodeModel::Private::NotifyBodyOwner(*this))
	{
		return true;
	}

	Revert();
	if (bFirstChange)
	{
		Original.Reset();
	}
	return false;
}

bool FVerseCodeModelExpr::ParseStatementsText(const FString& Text, TArray<TSharedRef<FVerseCodeModelExpr>>& OutStatements)
{
	return UE::VerseCodeModel::FBodyExtractor::ExtractStatementsFromText(Text, OutStatements);
}

TSharedPtr<FVerseCodeModelExpr> FVerseCodeModelExpr::ParseExprText(const FString& Text)
{
	TArray<TSharedRef<FVerseCodeModelExpr>> Statements;
	if (!ParseStatementsText(Text, Statements))
	{
		return nullptr;
	}
	if (Statements.IsEmpty())
	{
		UE_LOGF(LogVerseCodeModel, Log, "The text spells no statement.");
		return nullptr;
	}

	if (Statements.Num() == 1)
	{
		return MoveTemp(Statements[0]);
	}
	return Make<FVerseCodeModelBlockExpr>(MoveTemp(Statements));
}

bool FVerseCodeModelExpr::CanTake(const FVerseCodeModelExpr& Node) const
{
	if (Node.GetParentNode() != nullptr)
	{
		UE_LOGF(LogVerseCodeModel, Log, "The %ls is held by another node; remove it from there first, or insert a Clone.", LexToString(Node.GetNodeKind()));
		return false;
	}
	for (const FVerseCodeModelNode* Ancestor = this; Ancestor != nullptr; Ancestor = Ancestor->GetParentNode())
	{
		if (Ancestor == &Node)
		{
			UE_LOGF(LogVerseCodeModel, Log, "The %ls holds this node, so it cannot go under it.", LexToString(Node.GetNodeKind()));
			return false;
		}
	}
	return true;
}

FString FVerseCodeModelExpr::IndentLines(const FString& Text, int32 Indent)
{
	if (Indent <= 0 || Text.IsEmpty())
	{
		return Text;
	}

	const FString Prefix = FString::ChrN(Indent * 4, TEXT(' '));
	TArray<FString> Lines;
	Text.ParseIntoArray(Lines, TEXT("\n"), /*bCullEmpty*/ false);
	for (FString& Line : Lines)
	{
		if (!Line.IsEmpty())
		{
			Line = Prefix + Line;
		}
	}
	return FString::Join(Lines, TEXT("\n"));
}

FString FVerseCodeModelExpr::RenderClause(const FString& Text)
{
	return Text.IsEmpty() ? FString(TEXT(" {}")) : TEXT(":\n") + IndentLines(Text, 1);
}

FString FVerseCodeModelExpr::JoinStatements(TConstArrayView<TSharedRef<FVerseCodeModelExpr>> Statements)
{
	TArray<FString> Lines;
	for (const TSharedRef<FVerseCodeModelExpr>& Statement : Statements)
	{
		if (!Statement->GetPrefixComment().IsEmpty())
		{
			TArray<FString> Comments;
			Statement->GetPrefixComment().ParseIntoArray(Comments, TEXT("\n"), /*bCullEmpty*/ false);
			for (const FString& Comment : Comments)
			{
				Lines.Add(TEXT("# ") + Comment);
			}
		}
		Lines.Add(Statement->ToVerseText());
	}
	return FString::Join(Lines, TEXT("\n"));
}

FString FVerseCodeModelExpr::JoinTexts(TConstArrayView<TSharedRef<FVerseCodeModelExpr>> Items, const TCHAR* Separator)
{
	TArray<FString> Texts;
	for (const TSharedRef<FVerseCodeModelExpr>& Item : Items)
	{
		Texts.Add(Item->ToVerseText());
	}
	return FString::Join(Texts, Separator);
}

void FVerseCodeModelExpr::CopyTextsTo(FVerseCodeModelExpr& Copy) const
{
	// The source text spells the node as extracted; a copy has no Original to say it has moved on from that.
	Copy.SourceText = IsModified() ? FString() : SourceText;
	Copy.PrefixComment = PrefixComment;
}

FVerseCodeModelNodeStep FVerseCodeModelExpr::MakeSlotStep(const FName& Slot, bool bImplied)
{
	FVerseCodeModelNodeStep Step;
	Step.Slot = Slot;
	Step.bImplied = bImplied;
	return Step;
}

FVerseCodeModelNodeStep FVerseCodeModelExpr::MakeIndexStep(int32 Index)
{
	FVerseCodeModelNodeStep Step;
	Step.Index = Index;
	return Step;
}

TArray<TWeakPtr<const FVerseCodeModelExpr>> FVerseCodeModelExpr::ToWeak(const TArray<TSharedRef<FVerseCodeModelExpr>>& Children)
{
	TArray<TWeakPtr<const FVerseCodeModelExpr>> Weak;
	Weak.Reserve(Children.Num());
	for (const TSharedRef<FVerseCodeModelExpr>& Child : Children)
	{
		Weak.Add(Child);
	}
	return Weak;
}

TArray<TSharedRef<FVerseCodeModelExpr>> FVerseCodeModelExpr::CloneAll(const TArray<TSharedRef<FVerseCodeModelExpr>>& Children)
{
	TArray<TSharedRef<FVerseCodeModelExpr>> Copies;
	Copies.Reserve(Children.Num());
	for (const TSharedRef<FVerseCodeModelExpr>& Child : Children)
	{
		Copies.Add(Child->Clone());
	}
	return Copies;
}

SIZE_T FVerseCodeModelExpr::GetAllocatedSize() const
{
	return SourceText.GetAllocatedSize() + PrefixComment.GetAllocatedSize()
		+ (Original.IsValid() ? GetTreeAllocatedSize(*Original) : 0);
}

SIZE_T FVerseCodeModelExpr::GetTreeAllocatedSize(const FVerseCodeModelExpr& Root)
{
	SIZE_T Size = 0;
	for (const FVerseCodeModelExpr* Expr : Root.FindAll<FVerseCodeModelExpr>())
	{
		Size += Expr->GetAllocatedSize();
	}
	return Size;
}

// --- Block

FVerseCodeModelBlockExpr::FVerseCodeModelBlockExpr(FPrivateToken, TArray<TSharedRef<FVerseCodeModelExpr>> InStatements, EVerseCodeModelBlockForm InForm)
	: Statements(MoveTemp(InStatements))
	, Form(InForm)
{
	for (const TSharedRef<FVerseCodeModelExpr>& Statement : Statements)
	{
		Attach(*Statement);
	}
}

FVerseCodeModelBlockExpr::~FVerseCodeModelBlockExpr()
{
	for (const TSharedRef<FVerseCodeModelExpr>& Statement : Statements)
	{
		Detach(*Statement);
	}
}

TWeakPtr<FVerseCodeModelExpr> FVerseCodeModelBlockExpr::GetMutableStatement(int32 Index)
{
	return Statements.IsValidIndex(Index) ? TWeakPtr<FVerseCodeModelExpr>(Statements[Index]) : nullptr;
}

bool FVerseCodeModelBlockExpr::InsertStatement(int32 Index, TSharedRef<FVerseCodeModelExpr> Statement)
{
	using namespace UE::VerseCodeModel::Private;
	if (!IsInsertIndexInRange(Index, Statements.Num(), TEXT("Statement position")) || !CanTake(*Statement))
	{
		return false;
	}

	return Edit(
		[this, Index, &Statement]
		{
			Statements.Insert(Statement, Index);
			Attach(*Statement);
		},
		[this, Index, &Statement]
		{
			Detach(*Statement);
			Statements.RemoveAt(Index);
		});
}

bool FVerseCodeModelBlockExpr::InsertStatements(int32 Index, TArray<TSharedRef<FVerseCodeModelExpr>> InStatements)
{
	using namespace UE::VerseCodeModel::Private;
	if (!IsInsertIndexInRange(Index, Statements.Num(), TEXT("Statement position")))
	{
		return false;
	}
	for (int32 Position = 0; Position < InStatements.Num(); ++Position)
	{
		if (!CanTake(*InStatements[Position]))
		{
			return false;
		}
		// CanTake sees no parent on either mention of one node; the second would share the first's one parent link.
		if (InStatements.Find(InStatements[Position]) != Position)
		{
			UE_LOGF(LogVerseCodeModel, Log, "The same %ls is given twice; give a Clone for the second.", LexToString(InStatements[Position]->GetNodeKind()));
			return false;
		}
	}
	if (InStatements.IsEmpty())
	{
		return true;
	}

	return Edit(
		[this, Index, &InStatements]
		{
			Statements.Insert(InStatements, Index);
			for (const TSharedRef<FVerseCodeModelExpr>& Statement : InStatements)
			{
				Attach(*Statement);
			}
		},
		[this, Index, &InStatements]
		{
			for (const TSharedRef<FVerseCodeModelExpr>& Statement : InStatements)
			{
				Detach(*Statement);
			}
			Statements.RemoveAt(Index, InStatements.Num());
		});
}

TSharedPtr<FVerseCodeModelExpr> FVerseCodeModelBlockExpr::RemoveStatement(int32 Index)
{
	using namespace UE::VerseCodeModel::Private;
	if (!IsIndexInRange(Index, Statements.Num(), TEXT("statement")))
	{
		return nullptr;
	}

	const TSharedRef<FVerseCodeModelExpr> Removed = Statements[Index];
	const bool bRemoved = Edit(
		[this, Index, &Removed]
		{
			Detach(*Removed);
			Statements.RemoveAt(Index);
		},
		[this, Index, &Removed]
		{
			Statements.Insert(Removed, Index);
			Attach(*Removed);
		});
	return bRemoved ? Removed.ToSharedPtr() : nullptr;
}

TSharedPtr<FVerseCodeModelExpr> FVerseCodeModelBlockExpr::ReplaceStatement(int32 Index, TSharedRef<FVerseCodeModelExpr> Statement)
{
	using namespace UE::VerseCodeModel::Private;
	if (!IsIndexInRange(Index, Statements.Num(), TEXT("statement")) || !CanTake(*Statement))
	{
		return nullptr;
	}

	const TSharedRef<FVerseCodeModelExpr> Replaced = Statements[Index];
	const bool bReplaced = Edit(
		[this, Index, &Statement, &Replaced]
		{
			Detach(*Replaced);
			Statements[Index] = Statement;
			Attach(*Statement);
		},
		[this, Index, &Statement, &Replaced]
		{
			Detach(*Statement);
			Statements[Index] = Replaced;
			Attach(*Replaced);
		});
	return bReplaced ? Replaced.ToSharedPtr() : nullptr;
}

bool FVerseCodeModelBlockExpr::MoveStatement(int32 FromIndex, int32 ToIndex)
{
	using namespace UE::VerseCodeModel::Private;
	if (!IsIndexInRange(FromIndex, Statements.Num(), TEXT("statement")) || !IsIndexInRange(ToIndex, Statements.Num(), TEXT("statement position")))
	{
		return false;
	}
	if (FromIndex == ToIndex)
	{
		return true;
	}

	const TSharedRef<FVerseCodeModelExpr> Moved = Statements[FromIndex];
	return Edit(
		[this, FromIndex, ToIndex, &Moved]
		{
			Statements.RemoveAt(FromIndex);
			Statements.Insert(Moved, ToIndex);
		},
		[this, FromIndex, ToIndex, &Moved]
		{
			Statements.RemoveAt(ToIndex);
			Statements.Insert(Moved, FromIndex);
		});
}

TSharedRef<FVerseCodeModelExpr> FVerseCodeModelBlockExpr::Clone() const
{
	const TSharedRef<FVerseCodeModelBlockExpr> Copy = Make<FVerseCodeModelBlockExpr>(CloneAll(Statements), Form);
	CopyTextsTo(*Copy);
	return Copy;
}

bool FVerseCodeModelBlockExpr::ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement)
{
	const int32 Index = UE::VerseCodeModel::Private::IndexOfChild(Statements, Child);
	return Index != INDEX_NONE && ReplaceStatement(Index, MoveTemp(Replacement)).IsValid();
}

void FVerseCodeModelBlockExpr::GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const
{
	for (const TSharedRef<FVerseCodeModelExpr>& Statement : Statements)
	{
		UE::VerseCodeModel::Private::AddChild(OutChildren, Statement);
	}
}

TOptional<FVerseCodeModelNodeStep> FVerseCodeModelBlockExpr::GetStepTo(const FVerseCodeModelNode& Child) const
{
	const int32 Index = UE::VerseCodeModel::Private::IndexOfChild(Statements, Child);
	return Index != INDEX_NONE ? MakeIndexStep(Index) : TOptional<FVerseCodeModelNodeStep>();
}

SIZE_T FVerseCodeModelBlockExpr::GetAllocatedSize() const
{
	return sizeof(*this) + FVerseCodeModelExpr::GetAllocatedSize() + Statements.GetAllocatedSize();
}

FString FVerseCodeModelBlockExpr::RenderCanonical() const
{
	switch (Form)
	{
	case EVerseCodeModelBlockForm::Inline:
		if (Statements.Num() == 1 && Statements[0]->GetPrefixComment().IsEmpty())
		{
			return Statements[0]->ToVerseText();
		}
		return JoinStatements(Statements);
	case EVerseCodeModelBlockForm::Let:
		return TEXT("let") + RenderClause(JoinStatements(Statements));
	default:
		return JoinStatements(Statements);
	}
}

// --- If

FVerseCodeModelIfExpr::FVerseCodeModelIfExpr(FPrivateToken, TSharedRef<FVerseCodeModelBlockExpr> InConditions, TSharedPtr<FVerseCodeModelExpr> InThen, TSharedPtr<FVerseCodeModelExpr> InElse)
	: Conditions(MoveTemp(InConditions))
	, Then(MoveTemp(InThen))
	, Else(MoveTemp(InElse))
{
	Attach(*Conditions);
	if (Then.IsValid())
	{
		Attach(*Then);
	}
	if (Else.IsValid())
	{
		Attach(*Else);
	}
}

FVerseCodeModelIfExpr::~FVerseCodeModelIfExpr()
{
	Detach(*Conditions);
	if (Then.IsValid())
	{
		Detach(*Then);
	}
	if (Else.IsValid())
	{
		Detach(*Else);
	}
}

/** Swaps an optional child slot for another node, as an edit: the previous occupant is let go, the new one taken. */
static bool SetOptionalChild(FVerseCodeModelExpr& Owner, TSharedPtr<FVerseCodeModelExpr>& Slot, TSharedPtr<FVerseCodeModelExpr> NewChild, TFunctionRef<bool(TFunctionRef<void()>, TFunctionRef<void()>)> Edit, TFunctionRef<void(FVerseCodeModelNode&, const FVerseCodeModelNode*)> SetParent)
{
	const TSharedPtr<FVerseCodeModelExpr> Previous = Slot;
	return Edit(
		[&]
		{
			if (Previous.IsValid())
			{
				SetParent(*Previous, nullptr);
			}
			Slot = NewChild;
			if (Slot.IsValid())
			{
				SetParent(*Slot, &Owner);
			}
		},
		[&]
		{
			if (Slot.IsValid())
			{
				SetParent(*Slot, nullptr);
			}
			Slot = Previous;
			if (Slot.IsValid())
			{
				SetParent(*Slot, &Owner);
			}
		});
}

#define VCM_SET_OPTIONAL_CHILD(Slot, NewChild) \
	((!(NewChild).IsValid() || CanTake(*(NewChild))) \
		&& SetOptionalChild(*this, Slot, NewChild, \
			[this](TFunctionRef<void()> Apply, TFunctionRef<void()> Revert) { return Edit(Apply, Revert); }, \
			[](FVerseCodeModelNode& Child, const FVerseCodeModelNode* NewParent) { SetParentNode(Child, NewParent); }))

/** Swaps a required child slot for another node, as an edit. */
#define VCM_SET_REQUIRED_CHILD(Slot, NewChild) \
	(CanTake(*(NewChild)) && [this, &NewChild] \
	{ \
		const TSharedRef<FVerseCodeModelExpr> Previous = Slot; \
		return Edit( \
			[this, &NewChild, &Previous] { Detach(*Previous); Slot = NewChild; Attach(*Slot); }, \
			[this, &NewChild, &Previous] { Detach(*NewChild); Slot = Previous; Attach(*Slot); }); \
	}())

bool FVerseCodeModelIfExpr::SetThen(TSharedPtr<FVerseCodeModelExpr> InThen)
{
	return VCM_SET_OPTIONAL_CHILD(Then, InThen);
}

bool FVerseCodeModelIfExpr::SetElse(TSharedPtr<FVerseCodeModelExpr> InElse)
{
	return VCM_SET_OPTIONAL_CHILD(Else, InElse);
}

TSharedRef<FVerseCodeModelExpr> FVerseCodeModelIfExpr::Clone() const
{
	const TSharedRef<FVerseCodeModelIfExpr> Copy = Make<FVerseCodeModelIfExpr>(
		StaticCastSharedRef<FVerseCodeModelBlockExpr>(Conditions->Clone()),
		Then.IsValid() ? Then->Clone().ToSharedPtr() : nullptr,
		Else.IsValid() ? Else->Clone().ToSharedPtr() : nullptr);
	CopyTextsTo(*Copy);
	return Copy;
}

bool FVerseCodeModelIfExpr::ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement)
{
	if (&Child == &Conditions.Get())
	{
		const TSharedPtr<FVerseCodeModelBlockExpr> Block = CastNode<FVerseCodeModelBlockExpr>(Replacement);
		if (!Block.IsValid())
		{
			UE_LOGF(LogVerseCodeModel, Log, "The conditions of an if are a block, not a %ls.", LexToString(Replacement->GetNodeKind()));
			return false;
		}
		if (!CanTake(*Block))
		{
			return false;
		}

		const TSharedRef<FVerseCodeModelBlockExpr> Previous = Conditions;
		const TSharedRef<FVerseCodeModelBlockExpr> Next = Block.ToSharedRef();
		return Edit(
			[this, &Next, &Previous] { Detach(*Previous); Conditions = Next; Attach(*Conditions); },
			[this, &Next, &Previous] { Detach(*Next); Conditions = Previous; Attach(*Conditions); });
	}
	if (&Child == Then.Get())
	{
		return SetThen(MoveTemp(Replacement));
	}
	if (&Child == Else.Get())
	{
		return SetElse(MoveTemp(Replacement));
	}
	return FVerseCodeModelExpr::ReplaceChildExpression(Child, MoveTemp(Replacement));
}

void FVerseCodeModelIfExpr::GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const
{
	using namespace UE::VerseCodeModel::Private;
	OutChildren.Add(&Conditions.Get());
	AddChild(OutChildren, Then);
	AddChild(OutChildren, Else);
}

TOptional<FVerseCodeModelNodeStep> FVerseCodeModelIfExpr::GetStepTo(const FVerseCodeModelNode& Child) const
{
	using namespace UE::VerseCodeModel::Slots;
	if (&Child == &Conditions.Get())
	{
		return MakeSlotStep(Condition);
	}
	if (&Child == Then.Get())
	{
		return MakeSlotStep(UE::VerseCodeModel::Slots::Then);
	}
	if (&Child == Else.Get())
	{
		return MakeSlotStep(UE::VerseCodeModel::Slots::Else);
	}
	return TOptional<FVerseCodeModelNodeStep>();
}

SIZE_T FVerseCodeModelIfExpr::GetAllocatedSize() const
{
	return sizeof(*this) + FVerseCodeModelExpr::GetAllocatedSize();
}

FString FVerseCodeModelIfExpr::RenderCanonical() const
{
	using namespace UE::VerseCodeModel::Private;

	FString Text = TEXT("if (") + JoinInline(*Conditions, TEXT(", ")) + TEXT(")") + RenderClause(TextOf(Then));
	if (Else.IsValid())
	{
		// `else if` keeps a chain flat: the nested if's lines are relative to its own first line, which follows `else `.
		Text += Else->IsA<FVerseCodeModelIfExpr>()
			? TEXT("\nelse ") + Else->ToVerseText()
			: TEXT("\nelse") + RenderClause(Else->ToVerseText());
	}
	return Text;
}

// --- Loop

FVerseCodeModelLoopExpr::FVerseCodeModelLoopExpr(FPrivateToken, EVerseCodeModelLoopForm InForm, TSharedRef<FVerseCodeModelBlockExpr> InFilters, TSharedPtr<FVerseCodeModelExpr> InBody)
	: Form(InForm)
	, Filters(MoveTemp(InFilters))
	, Body(MoveTemp(InBody))
{
	Attach(*Filters);
	if (Body.IsValid())
	{
		Attach(*Body);
	}
}

FVerseCodeModelLoopExpr::~FVerseCodeModelLoopExpr()
{
	Detach(*Filters);
	if (Body.IsValid())
	{
		Detach(*Body);
	}
}

bool FVerseCodeModelLoopExpr::SetForm(EVerseCodeModelLoopForm InForm)
{
	if (InForm == Form)
	{
		return true;
	}
	if (InForm != EVerseCodeModelLoopForm::Loop && Filters->GetStatements().IsEmpty())
	{
		UE_LOGF(LogVerseCodeModel, Log, "A %ls takes at least one filter; add one to the filters first.", InForm == EVerseCodeModelLoopForm::For ? TEXT("for") : TEXT("first"));
		return false;
	}

	const EVerseCodeModelLoopForm Previous = Form;
	return Edit([this, InForm] { Form = InForm; }, [this, Previous] { Form = Previous; });
}

bool FVerseCodeModelLoopExpr::SetBody(TSharedPtr<FVerseCodeModelExpr> InBody)
{
	return VCM_SET_OPTIONAL_CHILD(Body, InBody);
}

TSharedRef<FVerseCodeModelExpr> FVerseCodeModelLoopExpr::Clone() const
{
	const TSharedRef<FVerseCodeModelLoopExpr> Copy = Make<FVerseCodeModelLoopExpr>(
		Form, StaticCastSharedRef<FVerseCodeModelBlockExpr>(Filters->Clone()), Body.IsValid() ? Body->Clone().ToSharedPtr() : nullptr);
	CopyTextsTo(*Copy);
	return Copy;
}

bool FVerseCodeModelLoopExpr::ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement)
{
	if (&Child == &Filters.Get())
	{
		const TSharedPtr<FVerseCodeModelBlockExpr> Block = CastNode<FVerseCodeModelBlockExpr>(Replacement);
		if (!Block.IsValid())
		{
			UE_LOGF(LogVerseCodeModel, Log, "The filters of a loop are a block, not a %ls.", LexToString(Replacement->GetNodeKind()));
			return false;
		}
		if (!CanTake(*Block))
		{
			return false;
		}

		const TSharedRef<FVerseCodeModelBlockExpr> Previous = Filters;
		const TSharedRef<FVerseCodeModelBlockExpr> Next = Block.ToSharedRef();
		return Edit(
			[this, &Next, &Previous] { Detach(*Previous); Filters = Next; Attach(*Filters); },
			[this, &Next, &Previous] { Detach(*Next); Filters = Previous; Attach(*Filters); });
	}
	if (&Child == Body.Get())
	{
		return SetBody(MoveTemp(Replacement));
	}
	return FVerseCodeModelExpr::ReplaceChildExpression(Child, MoveTemp(Replacement));
}

void FVerseCodeModelLoopExpr::GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const
{
	// A `loop` has no filters to speak of, so its block stays out of the walk.
	if (Form != EVerseCodeModelLoopForm::Loop)
	{
		OutChildren.Add(&Filters.Get());
	}
	UE::VerseCodeModel::Private::AddChild(OutChildren, Body);
}

TOptional<FVerseCodeModelNodeStep> FVerseCodeModelLoopExpr::GetStepTo(const FVerseCodeModelNode& Child) const
{
	if (&Child == &Filters.Get() && Form != EVerseCodeModelLoopForm::Loop)
	{
		return MakeSlotStep(UE::VerseCodeModel::Slots::Filters);
	}
	if (&Child == Body.Get())
	{
		return MakeSlotStep(UE::VerseCodeModel::Slots::Body);
	}
	return TOptional<FVerseCodeModelNodeStep>();
}

SIZE_T FVerseCodeModelLoopExpr::GetAllocatedSize() const
{
	return sizeof(*this) + FVerseCodeModelExpr::GetAllocatedSize();
}

FString FVerseCodeModelLoopExpr::RenderCanonical() const
{
	using namespace UE::VerseCodeModel::Private;

	FString Text;
	switch (Form)
	{
	case EVerseCodeModelLoopForm::For:
		Text = TEXT("for (") + JoinInline(*Filters, TEXT(", ")) + TEXT(")");
		break;
	case EVerseCodeModelLoopForm::First:
		Text = TEXT("first (") + JoinInline(*Filters, TEXT(", ")) + TEXT(")");
		break;
	default:
		Text = TEXT("loop");
		break;
	}
	Text += RenderClause(TextOf(Body));
	return Text;
}

// --- Return

FVerseCodeModelReturnExpr::FVerseCodeModelReturnExpr(FPrivateToken, TSharedPtr<FVerseCodeModelExpr> InResult)
	: Result(MoveTemp(InResult))
{
	if (Result.IsValid())
	{
		Attach(*Result);
	}
}

FVerseCodeModelReturnExpr::~FVerseCodeModelReturnExpr()
{
	if (Result.IsValid())
	{
		Detach(*Result);
	}
}

bool FVerseCodeModelReturnExpr::SetResult(TSharedPtr<FVerseCodeModelExpr> InResult)
{
	return VCM_SET_OPTIONAL_CHILD(Result, InResult);
}

TSharedRef<FVerseCodeModelExpr> FVerseCodeModelReturnExpr::Clone() const
{
	const TSharedRef<FVerseCodeModelReturnExpr> Copy = Make<FVerseCodeModelReturnExpr>(Result.IsValid() ? Result->Clone().ToSharedPtr() : nullptr);
	CopyTextsTo(*Copy);
	return Copy;
}

bool FVerseCodeModelReturnExpr::ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement)
{
	return &Child == Result.Get() ? SetResult(MoveTemp(Replacement)) : FVerseCodeModelExpr::ReplaceChildExpression(Child, MoveTemp(Replacement));
}

void FVerseCodeModelReturnExpr::GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const
{
	UE::VerseCodeModel::Private::AddChild(OutChildren, Result);
}

TOptional<FVerseCodeModelNodeStep> FVerseCodeModelReturnExpr::GetStepTo(const FVerseCodeModelNode& Child) const
{
	return &Child == Result.Get() ? MakeSlotStep(UE::VerseCodeModel::Slots::Result) : TOptional<FVerseCodeModelNodeStep>();
}

SIZE_T FVerseCodeModelReturnExpr::GetAllocatedSize() const
{
	return sizeof(*this) + FVerseCodeModelExpr::GetAllocatedSize();
}

FString FVerseCodeModelReturnExpr::RenderCanonical() const
{
	return Result.IsValid() ? TEXT("return ") + Result->ToVerseText() : FString(TEXT("return"));
}

// --- Definition

FVerseCodeModelDefinitionExpr::FVerseCodeModelDefinitionExpr(FPrivateToken, FName InName, bool bInIsVar, FString InDeclaredTypeText, TSharedPtr<FVerseCodeModelExpr> InValue, TSharedPtr<FVerseCodeModelExpr> InDomain)
	: Name(InName)
	, bIsVar(bInIsVar)
	, DeclaredTypeText(MoveTemp(InDeclaredTypeText))
	, Value(MoveTemp(InValue))
	, Domain(MoveTemp(InDomain))
{
	check(!Domain.IsValid() || DeclaredTypeText.IsEmpty());
	if (Value.IsValid())
	{
		Attach(*Value);
	}
	if (Domain.IsValid())
	{
		Attach(*Domain);
	}
}

FVerseCodeModelDefinitionExpr::~FVerseCodeModelDefinitionExpr()
{
	if (Value.IsValid())
	{
		Detach(*Value);
	}
	if (Domain.IsValid())
	{
		Detach(*Domain);
	}
}

bool FVerseCodeModelDefinitionExpr::SetName(FName InName)
{
	// FName equality ignores case; Verse names do not.
	if (InName.IsEqual(Name, ENameCase::CaseSensitive))
	{
		return true;
	}
	const FName Previous = Name;
	return Edit([this, InName] { Name = InName; }, [this, Previous] { Name = Previous; });
}

bool FVerseCodeModelDefinitionExpr::SetIsVar(bool bInIsVar)
{
	if (bInIsVar == bIsVar)
	{
		return true;
	}
	const bool bPrevious = bIsVar;
	return Edit([this, bInIsVar] { bIsVar = bInIsVar; }, [this, bPrevious] { bIsVar = bPrevious; });
}

bool FVerseCodeModelDefinitionExpr::SetDeclaredTypeText(const FString& TypeText)
{
	if (TypeText == DeclaredTypeText)
	{
		return true;
	}
	if (Domain.IsValid())
	{
		return false;
	}
	const FString Previous = DeclaredTypeText;
	return Edit([this, &TypeText] { DeclaredTypeText = TypeText; }, [this, &Previous] { DeclaredTypeText = Previous; });
}

bool FVerseCodeModelDefinitionExpr::SetValue(TSharedPtr<FVerseCodeModelExpr> InValue)
{
	return VCM_SET_OPTIONAL_CHILD(Value, InValue);
}

TSharedRef<FVerseCodeModelExpr> FVerseCodeModelDefinitionExpr::Clone() const
{
	const TSharedRef<FVerseCodeModelDefinitionExpr> Copy = Make<FVerseCodeModelDefinitionExpr>(
		Name, bIsVar, DeclaredTypeText, Value.IsValid() ? Value->Clone().ToSharedPtr() : nullptr, Domain.IsValid() ? Domain->Clone().ToSharedPtr() : nullptr);
	CopyTextsTo(*Copy);
	return Copy;
}

bool FVerseCodeModelDefinitionExpr::ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement)
{
	if (&Child == Domain.Get())
	{
		const TSharedPtr<FVerseCodeModelExpr> NewDomain = Replacement;
		return VCM_SET_OPTIONAL_CHILD(Domain, NewDomain);
	}
	return &Child == Value.Get() ? SetValue(MoveTemp(Replacement)) : FVerseCodeModelExpr::ReplaceChildExpression(Child, MoveTemp(Replacement));
}

void FVerseCodeModelDefinitionExpr::GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const
{
	UE::VerseCodeModel::Private::AddChild(OutChildren, Domain);
	UE::VerseCodeModel::Private::AddChild(OutChildren, Value);
}

TOptional<FVerseCodeModelNodeStep> FVerseCodeModelDefinitionExpr::GetStepTo(const FVerseCodeModelNode& Child) const
{
	if (&Child == Domain.Get())
	{
		return MakeSlotStep(UE::VerseCodeModel::Slots::Type);
	}
	return &Child == Value.Get() ? MakeSlotStep(UE::VerseCodeModel::Slots::Value) : TOptional<FVerseCodeModelNodeStep>();
}

SIZE_T FVerseCodeModelDefinitionExpr::GetAllocatedSize() const
{
	return sizeof(*this) + FVerseCodeModelExpr::GetAllocatedSize() + DeclaredTypeText.GetAllocatedSize();
}

FString FVerseCodeModelDefinitionExpr::RenderCanonical() const
{
	FString Text = bIsVar ? TEXT("var ") + Name.ToString() : Name.ToString();
	if (Domain.IsValid())
	{
		Text += TEXT(" : ") + Domain->ToVerseText();
	}
	else if (DeclaredTypeText.IsEmpty())
	{
		Text += TEXT(" := ") + UE::VerseCodeModel::Private::TextOf(Value);
	}
	else
	{
		Text += TEXT(":") + DeclaredTypeText;
		if (Value.IsValid())
		{
			Text += TEXT(" = ") + Value->ToVerseText();
		}
	}
	return Text;
}

// --- Assignment

FVerseCodeModelAssignmentExpr::FVerseCodeModelAssignmentExpr(FPrivateToken, FString InOperator, TSharedRef<FVerseCodeModelExpr> InTarget, TSharedRef<FVerseCodeModelExpr> InValue)
	: Operator(MoveTemp(InOperator))
	, Target(MoveTemp(InTarget))
	, Value(MoveTemp(InValue))
{
	Attach(*Target);
	Attach(*Value);
}

FVerseCodeModelAssignmentExpr::~FVerseCodeModelAssignmentExpr()
{
	Detach(*Target);
	Detach(*Value);
}

bool FVerseCodeModelAssignmentExpr::SetOperator(const FString& InOperator)
{
	if (InOperator == Operator)
	{
		return true;
	}
	const FString Previous = Operator;
	return Edit([this, &InOperator] { Operator = InOperator; }, [this, &Previous] { Operator = Previous; });
}

bool FVerseCodeModelAssignmentExpr::SetTarget(TSharedRef<FVerseCodeModelExpr> InTarget)
{
	return VCM_SET_REQUIRED_CHILD(Target, InTarget);
}

bool FVerseCodeModelAssignmentExpr::SetValue(TSharedRef<FVerseCodeModelExpr> InValue)
{
	return VCM_SET_REQUIRED_CHILD(Value, InValue);
}

TSharedRef<FVerseCodeModelExpr> FVerseCodeModelAssignmentExpr::Clone() const
{
	const TSharedRef<FVerseCodeModelAssignmentExpr> Copy = Make<FVerseCodeModelAssignmentExpr>(Operator, Target->Clone(), Value->Clone());
	CopyTextsTo(*Copy);
	return Copy;
}

bool FVerseCodeModelAssignmentExpr::ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement)
{
	if (&Child == &Target.Get())
	{
		return SetTarget(MoveTemp(Replacement));
	}
	if (&Child == &Value.Get())
	{
		return SetValue(MoveTemp(Replacement));
	}
	return FVerseCodeModelExpr::ReplaceChildExpression(Child, MoveTemp(Replacement));
}

void FVerseCodeModelAssignmentExpr::GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const
{
	OutChildren.Add(&Target.Get());
	OutChildren.Add(&Value.Get());
}

TOptional<FVerseCodeModelNodeStep> FVerseCodeModelAssignmentExpr::GetStepTo(const FVerseCodeModelNode& Child) const
{
	if (&Child == &Target.Get())
	{
		return MakeSlotStep(UE::VerseCodeModel::Slots::Target);
	}
	if (&Child == &Value.Get())
	{
		return MakeSlotStep(UE::VerseCodeModel::Slots::Value);
	}
	return TOptional<FVerseCodeModelNodeStep>();
}

SIZE_T FVerseCodeModelAssignmentExpr::GetAllocatedSize() const
{
	return sizeof(*this) + FVerseCodeModelExpr::GetAllocatedSize() + Operator.GetAllocatedSize();
}

FString FVerseCodeModelAssignmentExpr::RenderCanonical() const
{
	return TEXT("set ") + Target->ToVerseText() + TEXT(" ") + Operator + TEXT(" ") + Value->ToVerseText();
}

// --- Invocation

FVerseCodeModelInvocationExpr::FVerseCodeModelInvocationExpr(FPrivateToken, TSharedRef<FVerseCodeModelExpr> InCallee, TArray<TSharedRef<FVerseCodeModelExpr>> InArguments, EVerseCodeModelBracketing InBracketing, UE::Core::FVersePath InCalleeVersePath, FString InCalleeSignature)
	: Callee(MoveTemp(InCallee))
	, Arguments(MoveTemp(InArguments))
	, Bracketing(InBracketing)
	, CalleeVersePath(MoveTemp(InCalleeVersePath))
	, CalleeSignature(MoveTemp(InCalleeSignature))
{
	Attach(*Callee);
	for (const TSharedRef<FVerseCodeModelExpr>& Argument : Arguments)
	{
		Attach(*Argument);
	}
}

FVerseCodeModelInvocationExpr::~FVerseCodeModelInvocationExpr()
{
	Detach(*Callee);
	for (const TSharedRef<FVerseCodeModelExpr>& Argument : Arguments)
	{
		Detach(*Argument);
	}
}

bool FVerseCodeModelInvocationExpr::SetCallee(TSharedRef<FVerseCodeModelExpr> InCallee)
{
	if (!CanTake(*InCallee))
	{
		return false;
	}

	const TSharedRef<FVerseCodeModelExpr> Previous = Callee;
	const UE::Core::FVersePath PreviousPath = CalleeVersePath;
	return Edit(
		[this, &InCallee, &Previous]
		{
			Detach(*Previous);
			Callee = InCallee;
			Attach(*Callee);
			CalleeVersePath = UE::Core::FVersePath();
		},
		[this, &InCallee, &Previous, &PreviousPath]
		{
			Detach(*InCallee);
			Callee = Previous;
			Attach(*Callee);
			CalleeVersePath = PreviousPath;
		});
}

UE::Core::FVersePath FVerseCodeModelInvocationExpr::GetCalleeVersePath() const
{
	// The build answered for the callee as it stood; one changed since names what the next build says.
	return Callee->IsModified() ? UE::Core::FVersePath() : CalleeVersePath;
}

FString FVerseCodeModelInvocationExpr::GetCalleeSignature() const
{
	return GetCalleeVersePath().IsValid() ? CalleeSignature : FString();
}

TWeakPtr<FVerseCodeModelExpr> FVerseCodeModelInvocationExpr::GetMutableArgument(int32 Index)
{
	return Arguments.IsValidIndex(Index) ? TWeakPtr<FVerseCodeModelExpr>(Arguments[Index]) : nullptr;
}

/** Replaces Items[Index] with Item as an edit of Owner; the previous item comes back detached, or null when refused. */
template <typename TOwner>
static TSharedPtr<FVerseCodeModelExpr> ReplaceItem(TOwner& Owner, TArray<TSharedRef<FVerseCodeModelExpr>>& Items, int32 Index, TSharedRef<FVerseCodeModelExpr> Item, TFunctionRef<bool(TFunctionRef<void()>, TFunctionRef<void()>)> Edit, TFunctionRef<void(FVerseCodeModelNode&, const FVerseCodeModelNode*)> SetParent)
{
	const TSharedRef<FVerseCodeModelExpr> Previous = Items[Index];
	const bool bReplaced = Edit(
		[&]
		{
			SetParent(*Previous, nullptr);
			Items[Index] = Item;
			SetParent(*Item, &Owner);
		},
		[&]
		{
			SetParent(*Item, nullptr);
			Items[Index] = Previous;
			SetParent(*Previous, &Owner);
		});
	return bReplaced ? Previous.ToSharedPtr() : nullptr;
}

/** Inserts Item at Index as an edit of Owner. */
template <typename TOwner>
static bool InsertItem(TOwner& Owner, TArray<TSharedRef<FVerseCodeModelExpr>>& Items, int32 Index, TSharedRef<FVerseCodeModelExpr> Item, TFunctionRef<bool(TFunctionRef<void()>, TFunctionRef<void()>)> Edit, TFunctionRef<void(FVerseCodeModelNode&, const FVerseCodeModelNode*)> SetParent)
{
	return Edit(
		[&]
		{
			Items.Insert(Item, Index);
			SetParent(*Item, &Owner);
		},
		[&]
		{
			SetParent(*Item, nullptr);
			Items.RemoveAt(Index);
		});
}

/** Takes Items[Index] out as an edit of Owner; it comes back detached, or null when refused. */
template <typename TOwner>
static TSharedPtr<FVerseCodeModelExpr> RemoveItem(TOwner& Owner, TArray<TSharedRef<FVerseCodeModelExpr>>& Items, int32 Index, TFunctionRef<bool(TFunctionRef<void()>, TFunctionRef<void()>)> Edit, TFunctionRef<void(FVerseCodeModelNode&, const FVerseCodeModelNode*)> SetParent)
{
	const TSharedRef<FVerseCodeModelExpr> Removed = Items[Index];
	const bool bRemoved = Edit(
		[&]
		{
			SetParent(*Removed, nullptr);
			Items.RemoveAt(Index);
		},
		[&]
		{
			Items.Insert(Removed, Index);
			SetParent(*Removed, &Owner);
		});
	return bRemoved ? Removed.ToSharedPtr() : nullptr;
}

#define VCM_EDIT_FN [this](TFunctionRef<void()> Apply, TFunctionRef<void()> Revert) { return Edit(Apply, Revert); }
#define VCM_SET_PARENT_FN [](FVerseCodeModelNode& Child, const FVerseCodeModelNode* NewParent) { SetParentNode(Child, NewParent); }

bool FVerseCodeModelInvocationExpr::SetArgument(int32 Index, TSharedRef<FVerseCodeModelExpr> Argument)
{
	using namespace UE::VerseCodeModel::Private;
	return IsIndexInRange(Index, Arguments.Num(), TEXT("argument")) && CanTake(*Argument)
		&& ReplaceItem(*this, Arguments, Index, MoveTemp(Argument), VCM_EDIT_FN, VCM_SET_PARENT_FN).IsValid();
}

bool FVerseCodeModelInvocationExpr::InsertArgument(int32 Index, TSharedRef<FVerseCodeModelExpr> Argument)
{
	using namespace UE::VerseCodeModel::Private;
	return IsInsertIndexInRange(Index, Arguments.Num(), TEXT("Argument position")) && CanTake(*Argument)
		&& InsertItem(*this, Arguments, Index, MoveTemp(Argument), VCM_EDIT_FN, VCM_SET_PARENT_FN);
}

bool FVerseCodeModelInvocationExpr::AddArgument(TSharedRef<FVerseCodeModelExpr> Argument)
{
	return InsertArgument(Arguments.Num(), MoveTemp(Argument));
}

TSharedPtr<FVerseCodeModelExpr> FVerseCodeModelInvocationExpr::RemoveArgument(int32 Index)
{
	using namespace UE::VerseCodeModel::Private;
	return IsIndexInRange(Index, Arguments.Num(), TEXT("argument"))
		? RemoveItem(*this, Arguments, Index, VCM_EDIT_FN, VCM_SET_PARENT_FN)
		: nullptr;
}

bool FVerseCodeModelInvocationExpr::SetBracketing(EVerseCodeModelBracketing InBracketing)
{
	if (InBracketing == Bracketing)
	{
		return true;
	}
	const EVerseCodeModelBracketing Previous = Bracketing;
	return Edit([this, InBracketing] { Bracketing = InBracketing; }, [this, Previous] { Bracketing = Previous; });
}

TSharedRef<FVerseCodeModelExpr> FVerseCodeModelInvocationExpr::Clone() const
{
	const TSharedRef<FVerseCodeModelInvocationExpr> Copy = Make<FVerseCodeModelInvocationExpr>(Callee->Clone(), CloneAll(Arguments), Bracketing, GetCalleeVersePath(), GetCalleeSignature());
	CopyTextsTo(*Copy);
	return Copy;
}

bool FVerseCodeModelInvocationExpr::ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement)
{
	if (&Child == &Callee.Get())
	{
		return SetCallee(MoveTemp(Replacement));
	}

	const int32 Index = UE::VerseCodeModel::Private::IndexOfChild(Arguments, Child);
	return Index != INDEX_NONE ? SetArgument(Index, MoveTemp(Replacement)) : FVerseCodeModelExpr::ReplaceChildExpression(Child, MoveTemp(Replacement));
}

void FVerseCodeModelInvocationExpr::GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const
{
	OutChildren.Add(&Callee.Get());
	for (const TSharedRef<FVerseCodeModelExpr>& Argument : Arguments)
	{
		OutChildren.Add(&Argument.Get());
	}
}

TOptional<FVerseCodeModelNodeStep> FVerseCodeModelInvocationExpr::GetStepTo(const FVerseCodeModelNode& Child) const
{
	if (&Child == &Callee.Get())
	{
		return MakeSlotStep(UE::VerseCodeModel::Slots::Callee);
	}

	const int32 Index = UE::VerseCodeModel::Private::IndexOfChild(Arguments, Child);
	return Index != INDEX_NONE ? MakeIndexStep(Index) : TOptional<FVerseCodeModelNodeStep>();
}

SIZE_T FVerseCodeModelInvocationExpr::GetAllocatedSize() const
{
	return sizeof(*this) + FVerseCodeModelExpr::GetAllocatedSize() + Arguments.GetAllocatedSize() + CalleeVersePath.ToString().GetAllocatedSize() + CalleeSignature.GetAllocatedSize();
}

FString FVerseCodeModelInvocationExpr::RenderCanonical() const
{
	const bool bSquare = Bracketing == EVerseCodeModelBracketing::Square;
	return Callee->ToVerseText() + (bSquare ? TEXT("[") : TEXT("(")) + JoinTexts(Arguments, TEXT(", ")) + (bSquare ? TEXT("]") : TEXT(")"));
}

// --- Archetype

FVerseCodeModelArchetypeExpr::FVerseCodeModelArchetypeExpr(FPrivateToken, UE::Core::FVersePath InTypeVersePath, FString InTypeText, TArray<FArgument> InArguments)
	: TypeVersePath(MoveTemp(InTypeVersePath))
	, TypeText(MoveTemp(InTypeText))
	, Arguments(MoveTemp(InArguments))
{
	for (const FArgument& Argument : Arguments)
	{
		Attach(*Argument.Value);
	}
}

FVerseCodeModelArchetypeExpr::~FVerseCodeModelArchetypeExpr()
{
	for (const FArgument& Argument : Arguments)
	{
		Detach(*Argument.Value);
	}
}

bool FVerseCodeModelArchetypeExpr::SetTypeText(const FString& InTypeText)
{
	if (InTypeText == TypeText)
	{
		return true;
	}
	const FString PreviousText = TypeText;
	const UE::Core::FVersePath PreviousPath = TypeVersePath;
	return Edit(
		[this, &InTypeText] { TypeText = InTypeText; TypeVersePath = UE::Core::FVersePath(); },
		[this, &PreviousText, &PreviousPath] { TypeText = PreviousText; TypeVersePath = PreviousPath; });
}

int32 FVerseCodeModelArchetypeExpr::IndexOfArgument(FName Name) const
{
	return Arguments.IndexOfByPredicate([Name](const FArgument& Argument) { return Argument.Name.IsEqual(Name, ENameCase::CaseSensitive); });
}

TWeakPtr<FVerseCodeModelExpr> FVerseCodeModelArchetypeExpr::GetMutableArgumentValue(int32 Index)
{
	return Arguments.IsValidIndex(Index) ? TWeakPtr<FVerseCodeModelExpr>(Arguments[Index].Value) : nullptr;
}

TWeakPtr<const FVerseCodeModelExpr> FVerseCodeModelArchetypeExpr::FindArgument(FName Name) const
{
	const int32 Index = IndexOfArgument(Name);
	return Index != INDEX_NONE ? TWeakPtr<const FVerseCodeModelExpr>(Arguments[Index].Value) : TWeakPtr<const FVerseCodeModelExpr>();
}

TWeakPtr<FVerseCodeModelExpr> FVerseCodeModelArchetypeExpr::FindMutableArgument(FName Name)
{
	return GetMutableArgumentValue(IndexOfArgument(Name));
}

bool FVerseCodeModelArchetypeExpr::SetArgument(FName Name, TSharedRef<FVerseCodeModelExpr> Value)
{
	if (!CanTake(*Value))
	{
		return false;
	}

	const int32 Index = IndexOfArgument(Name);
	if (Index == INDEX_NONE)
	{
		return Edit(
			[this, Name, &Value]
			{
				Arguments.Add({ Name, Value });
				Attach(*Value);
			},
			[this, &Value]
			{
				Detach(*Value);
				Arguments.Pop();
			});
	}

	const TSharedRef<FVerseCodeModelExpr> Previous = Arguments[Index].Value;
	return Edit(
		[this, Index, &Value, &Previous]
		{
			Detach(*Previous);
			Arguments[Index].Value = Value;
			Attach(*Value);
		},
		[this, Index, &Value, &Previous]
		{
			Detach(*Value);
			Arguments[Index].Value = Previous;
			Attach(*Previous);
		});
}

TSharedPtr<FVerseCodeModelExpr> FVerseCodeModelArchetypeExpr::RemoveArgument(FName Name)
{
	const int32 Index = IndexOfArgument(Name);
	if (Index == INDEX_NONE)
	{
		UE_LOGF(LogVerseCodeModel, Log, "'%ls' has no argument named '%ls'.", *TypeText, *Name.ToString());
		return nullptr;
	}

	const FArgument Removed = Arguments[Index];
	const bool bRemoved = Edit(
		[this, Index, &Removed]
		{
			Detach(*Removed.Value);
			Arguments.RemoveAt(Index);
		},
		[this, Index, &Removed]
		{
			Arguments.Insert(Removed, Index);
			Attach(*Removed.Value);
		});
	return bRemoved ? Removed.Value.ToSharedPtr() : nullptr;
}

bool FVerseCodeModelArchetypeExpr::SetArgumentName(FName OldName, FName NewName)
{
	const int32 Index = IndexOfArgument(OldName);
	if (Index == INDEX_NONE)
	{
		UE_LOGF(LogVerseCodeModel, Log, "'%ls' has no argument named '%ls'.", *TypeText, *OldName.ToString());
		return false;
	}
	if (OldName.IsEqual(NewName, ENameCase::CaseSensitive))
	{
		return true;
	}

	const FString NewText = NewName.ToString();
	const bool bIsIdentifier = !NewText.IsEmpty() && (FChar::IsAlpha(NewText[0]) || NewText[0] == TEXT('_'))
		&& Algo::AllOf(NewText, [](TCHAR Char) { return FChar::IsAlnum(Char) || Char == TEXT('_'); });
	if (!bIsIdentifier)
	{
		UE_LOGF(LogVerseCodeModel, Log, "'%ls' is not an identifier, so no argument can be named so.", *NewText);
		return false;
	}
	if (IndexOfArgument(NewName) != INDEX_NONE)
	{
		UE_LOGF(LogVerseCodeModel, Log, "'%ls' already has an argument named '%ls'.", *TypeText, *NewText);
		return false;
	}

	return Edit(
		[this, Index, NewName] { Arguments[Index].Name = NewName; },
		[this, Index, OldName] { Arguments[Index].Name = OldName; });
}

TSharedRef<FVerseCodeModelExpr> FVerseCodeModelArchetypeExpr::Clone() const
{
	TArray<FArgument> CopiedArguments;
	CopiedArguments.Reserve(Arguments.Num());
	for (const FArgument& Argument : Arguments)
	{
		CopiedArguments.Add({ Argument.Name, Argument.Value->Clone() });
	}

	const TSharedRef<FVerseCodeModelArchetypeExpr> Copy = Make<FVerseCodeModelArchetypeExpr>(TypeVersePath, TypeText, MoveTemp(CopiedArguments));
	CopyTextsTo(*Copy);
	return Copy;
}

bool FVerseCodeModelArchetypeExpr::ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement)
{
	const FArgument* Found = Arguments.FindByPredicate([&Child](const FArgument& Argument) { return &Argument.Value.Get() == &Child; });
	return Found != nullptr ? SetArgument(Found->Name, MoveTemp(Replacement)) : FVerseCodeModelExpr::ReplaceChildExpression(Child, MoveTemp(Replacement));
}

void FVerseCodeModelArchetypeExpr::GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const
{
	for (const FArgument& Argument : Arguments)
	{
		OutChildren.Add(&Argument.Value.Get());
	}
}

TOptional<FVerseCodeModelNodeStep> FVerseCodeModelArchetypeExpr::GetStepTo(const FVerseCodeModelNode& Child) const
{
	const FArgument* Found = Arguments.FindByPredicate([&Child](const FArgument& Argument) { return &Argument.Value.Get() == &Child; });
	if (Found == nullptr)
	{
		return TOptional<FVerseCodeModelNodeStep>();
	}

	FVerseCodeModelNodeStep Step;
	Step.Slot = Found->Name;
	Step.OwnerTypeVersePath = TypeVersePath;
	return Step;
}

SIZE_T FVerseCodeModelArchetypeExpr::GetAllocatedSize() const
{
	return sizeof(*this) + FVerseCodeModelExpr::GetAllocatedSize() + TypeText.GetAllocatedSize() + TypeVersePath.ToString().GetAllocatedSize() + Arguments.GetAllocatedSize();
}

FString FVerseCodeModelArchetypeExpr::RenderCanonical() const
{
	TArray<FString> Texts;
	for (const FArgument& Argument : Arguments)
	{
		Texts.Add(Argument.Name.ToString() + TEXT(" := ") + Argument.Value->ToVerseText());
	}
	return TypeText + TEXT("{") + FString::Join(Texts, TEXT(", ")) + TEXT("}");
}

// --- Identifier

FVerseCodeModelIdentifierExpr::FVerseCodeModelIdentifierExpr(FPrivateToken, FName InName, TSharedPtr<FVerseCodeModelExpr> InContext, FString InQualifier, UE::Core::FVersePath InReferentVersePath, EVerseCodeModelReferentKind InReferentKind)
	: Name(InName)
	, Context(MoveTemp(InContext))
	, Qualifier(MoveTemp(InQualifier))
	, ReferentVersePath(MoveTemp(InReferentVersePath))
	, ReferentKind(InReferentKind)
{
	if (Context.IsValid())
	{
		Attach(*Context);
	}
}

FVerseCodeModelIdentifierExpr::~FVerseCodeModelIdentifierExpr()
{
	if (Context.IsValid())
	{
		Detach(*Context);
	}
}

bool FVerseCodeModelIdentifierExpr::SetName(FName InName)
{
	// FName equality ignores case; Verse names do not.
	if (InName.IsEqual(Name, ENameCase::CaseSensitive))
	{
		return true;
	}
	const FName PreviousName = Name;
	const UE::Core::FVersePath PreviousPath = ReferentVersePath;
	const EVerseCodeModelReferentKind PreviousKind = ReferentKind;
	return Edit(
		[this, InName]
		{
			Name = InName;
			ReferentVersePath = UE::Core::FVersePath();
			ReferentKind = EVerseCodeModelReferentKind::Unresolved;
		},
		[this, PreviousName, &PreviousPath, PreviousKind]
		{
			Name = PreviousName;
			ReferentVersePath = PreviousPath;
			ReferentKind = PreviousKind;
		});
}

bool FVerseCodeModelIdentifierExpr::SetContext(TSharedPtr<FVerseCodeModelExpr> InContext)
{
	if (InContext.IsValid() && !CanTake(*InContext))
	{
		return false;
	}

	const TSharedPtr<FVerseCodeModelExpr> Previous = Context;
	const UE::Core::FVersePath PreviousPath = ReferentVersePath;
	const EVerseCodeModelReferentKind PreviousKind = ReferentKind;
	return Edit(
		[this, &InContext, &Previous]
		{
			if (Previous.IsValid())
			{
				Detach(*Previous);
			}
			Context = InContext;
			if (Context.IsValid())
			{
				Attach(*Context);
			}
			ReferentVersePath = UE::Core::FVersePath();
			ReferentKind = EVerseCodeModelReferentKind::Unresolved;
		},
		[this, &Previous, &PreviousPath, PreviousKind]
		{
			if (Context.IsValid())
			{
				Detach(*Context);
			}
			Context = Previous;
			if (Context.IsValid())
			{
				Attach(*Context);
			}
			ReferentVersePath = PreviousPath;
			ReferentKind = PreviousKind;
		});
}

bool FVerseCodeModelIdentifierExpr::SetQualifier(const FString& InQualifier)
{
	if (InQualifier == Qualifier)
	{
		return true;
	}
	const FString Previous = Qualifier;
	const UE::Core::FVersePath PreviousPath = ReferentVersePath;
	const EVerseCodeModelReferentKind PreviousKind = ReferentKind;
	return Edit(
		[this, &InQualifier]
		{
			Qualifier = InQualifier;
			ReferentVersePath = UE::Core::FVersePath();
			ReferentKind = EVerseCodeModelReferentKind::Unresolved;
		},
		[this, &Previous, &PreviousPath, PreviousKind]
		{
			Qualifier = Previous;
			ReferentVersePath = PreviousPath;
			ReferentKind = PreviousKind;
		});
}

TSharedRef<FVerseCodeModelExpr> FVerseCodeModelIdentifierExpr::Clone() const
{
	const TSharedRef<FVerseCodeModelIdentifierExpr> Copy = Make<FVerseCodeModelIdentifierExpr>(
		Name, Context.IsValid() ? Context->Clone().ToSharedPtr() : nullptr, Qualifier, ReferentVersePath, ReferentKind);
	CopyTextsTo(*Copy);
	return Copy;
}

bool FVerseCodeModelIdentifierExpr::ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement)
{
	return &Child == Context.Get() ? SetContext(MoveTemp(Replacement)) : FVerseCodeModelExpr::ReplaceChildExpression(Child, MoveTemp(Replacement));
}

void FVerseCodeModelIdentifierExpr::GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const
{
	UE::VerseCodeModel::Private::AddChild(OutChildren, Context);
}

TOptional<FVerseCodeModelNodeStep> FVerseCodeModelIdentifierExpr::GetStepTo(const FVerseCodeModelNode& Child) const
{
	return &Child == Context.Get() ? MakeSlotStep(UE::VerseCodeModel::Slots::Context) : TOptional<FVerseCodeModelNodeStep>();
}

SIZE_T FVerseCodeModelIdentifierExpr::GetAllocatedSize() const
{
	return sizeof(*this) + FVerseCodeModelExpr::GetAllocatedSize() + Qualifier.GetAllocatedSize() + ReferentVersePath.ToString().GetAllocatedSize();
}

FString FVerseCodeModelIdentifierExpr::RenderCanonical() const
{
	FString Text;
	if (!Qualifier.IsEmpty())
	{
		Text += TEXT("(") + Qualifier + TEXT(":)");
	}
	if (Context.IsValid())
	{
		Text += Context->ToVerseText() + TEXT(".");
	}
	return Text + Name.ToString();
}

// --- Cast

FVerseCodeModelCastExpr::FVerseCodeModelCastExpr(FPrivateToken, TSharedRef<FVerseCodeModelExpr> InTypeExpr, TSharedRef<FVerseCodeModelExpr> InArgument, bool bInFallible)
	: TypeExpr(MoveTemp(InTypeExpr))
	, Argument(MoveTemp(InArgument))
	, bFallible(bInFallible)
{
	Attach(*TypeExpr);
	Attach(*Argument);
}

FVerseCodeModelCastExpr::~FVerseCodeModelCastExpr()
{
	Detach(*TypeExpr);
	Detach(*Argument);
}

bool FVerseCodeModelCastExpr::SetTypeExpr(TSharedRef<FVerseCodeModelExpr> InTypeExpr)
{
	return VCM_SET_REQUIRED_CHILD(TypeExpr, InTypeExpr);
}

bool FVerseCodeModelCastExpr::SetArgument(TSharedRef<FVerseCodeModelExpr> InArgument)
{
	return VCM_SET_REQUIRED_CHILD(Argument, InArgument);
}

bool FVerseCodeModelCastExpr::SetFallible(bool bInFallible)
{
	if (bInFallible == bFallible)
	{
		return true;
	}
	const bool bPrevious = bFallible;
	return Edit([this, bInFallible] { bFallible = bInFallible; }, [this, bPrevious] { bFallible = bPrevious; });
}

TSharedRef<FVerseCodeModelExpr> FVerseCodeModelCastExpr::Clone() const
{
	const TSharedRef<FVerseCodeModelCastExpr> Copy = Make<FVerseCodeModelCastExpr>(TypeExpr->Clone(), Argument->Clone(), bFallible);
	CopyTextsTo(*Copy);
	return Copy;
}

bool FVerseCodeModelCastExpr::ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement)
{
	if (&Child == &TypeExpr.Get())
	{
		return SetTypeExpr(MoveTemp(Replacement));
	}
	if (&Child == &Argument.Get())
	{
		return SetArgument(MoveTemp(Replacement));
	}
	return FVerseCodeModelExpr::ReplaceChildExpression(Child, MoveTemp(Replacement));
}

void FVerseCodeModelCastExpr::GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const
{
	OutChildren.Add(&TypeExpr.Get());
	OutChildren.Add(&Argument.Get());
}

TOptional<FVerseCodeModelNodeStep> FVerseCodeModelCastExpr::GetStepTo(const FVerseCodeModelNode& Child) const
{
	if (&Child == &TypeExpr.Get())
	{
		return MakeSlotStep(UE::VerseCodeModel::Slots::Type);
	}
	if (&Child == &Argument.Get())
	{
		return MakeSlotStep(UE::VerseCodeModel::Slots::Argument);
	}
	return TOptional<FVerseCodeModelNodeStep>();
}

SIZE_T FVerseCodeModelCastExpr::GetAllocatedSize() const
{
	return sizeof(*this) + FVerseCodeModelExpr::GetAllocatedSize();
}

FString FVerseCodeModelCastExpr::RenderCanonical() const
{
	return TypeExpr->ToVerseText() + (bFallible ? TEXT("[") : TEXT("(")) + Argument->ToVerseText() + (bFallible ? TEXT("]") : TEXT(")"));
}

// --- Literal

FVerseCodeModelLiteralExpr::FVerseCodeModelLiteralExpr(FPrivateToken, TSharedRef<FVerseCodeModelValue> InValue)
	: Value(MoveTemp(InValue))
{
	ensureMsgf(!Value->IsA<FVerseCodeModelCompositeValue>(), TEXT("A literal holds a scalar; its value's edits would not reach it otherwise."));
	Attach(*Value);
}

FVerseCodeModelLiteralExpr::~FVerseCodeModelLiteralExpr()
{
	Detach(*Value);
}

bool FVerseCodeModelLiteralExpr::SetValue(TSharedRef<FVerseCodeModelValue> InValue)
{
	if (InValue->GetParentNode() != nullptr)
	{
		UE_LOGF(LogVerseCodeModel, Log, "The value is held by another node; a literal takes a value of its own.");
		return false;
	}
	if (InValue->IsA<FVerseCodeModelCompositeValue>())
	{
		UE_LOGF(LogVerseCodeModel, Log, "A literal holds a single value; a %ls is written as an expression of its own.", LexToString(InValue->GetNodeKind()));
		return false;
	}
	if (!InValue->ToVerseText().IsSet())
	{
		UE_LOGF(LogVerseCodeModel, Log, "The value has no Verse spelling, so no literal can write it.");
		return false;
	}

	const TSharedRef<FVerseCodeModelValue> Previous = Value;
	return Edit(
		[this, &InValue, &Previous] { Detach(*Previous); Value = InValue; Attach(*Value); },
		[this, &InValue, &Previous] { Detach(*InValue); Value = Previous; Attach(*Value); });
}

bool FVerseCodeModelLiteralExpr::HandleValueEdited() const
{
	if (!Value->ToVerseText().IsSet())
	{
		UE_LOGF(LogVerseCodeModel, Log, "The value has no Verse spelling, so no literal can write it.");
		return false;
	}

	return UE::VerseCodeModel::Private::NotifyBodyOwner(*this);
}

TSharedRef<FVerseCodeModelExpr> FVerseCodeModelLiteralExpr::Clone() const
{
	const TSharedRef<FVerseCodeModelLiteralExpr> Copy = Make<FVerseCodeModelLiteralExpr>(FVerseCodeModelDefaultValue(Value).MakeInstance());
	CopyTextsTo(*Copy);
	return Copy;
}

void FVerseCodeModelLiteralExpr::GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const
{
	OutChildren.Add(&Value.Get());
}

TOptional<FVerseCodeModelNodeStep> FVerseCodeModelLiteralExpr::GetStepTo(const FVerseCodeModelNode& Child) const
{
	return &Child == &Value.Get() ? MakeSlotStep(UE::VerseCodeModel::Slots::Value, /*bImplied*/ true) : TOptional<FVerseCodeModelNodeStep>();
}

SIZE_T FVerseCodeModelLiteralExpr::GetAllocatedSize() const
{
	return sizeof(*this) + FVerseCodeModelExpr::GetAllocatedSize();
}

FString FVerseCodeModelLiteralExpr::RenderCanonical() const
{
	const TOptional<FString> Text = Value->ToVerseText();
	if (!Text.IsSet())
	{
		return GetSourceText();
	}
	// A string value is held decoded, as Verse reads it.
	return Value->GetNodeKind() == EVerseCodeModelNodeKind::String
		? TEXT("\"") + UE::VerseCodeModel::Private::EscapeStringText(Text.GetValue()) + TEXT("\"")
		: Text.GetValue();
}

// --- Array

FVerseCodeModelArrayExpr::FVerseCodeModelArrayExpr(FPrivateToken, TArray<TSharedRef<FVerseCodeModelExpr>> InElements)
	: Elements(MoveTemp(InElements))
{
	for (const TSharedRef<FVerseCodeModelExpr>& Element : Elements)
	{
		Attach(*Element);
	}
}

FVerseCodeModelArrayExpr::~FVerseCodeModelArrayExpr()
{
	for (const TSharedRef<FVerseCodeModelExpr>& Element : Elements)
	{
		Detach(*Element);
	}
}

TWeakPtr<FVerseCodeModelExpr> FVerseCodeModelArrayExpr::GetMutableElement(int32 Index)
{
	return Elements.IsValidIndex(Index) ? TWeakPtr<FVerseCodeModelExpr>(Elements[Index]) : nullptr;
}

bool FVerseCodeModelArrayExpr::InsertElement(int32 Index, TSharedRef<FVerseCodeModelExpr> Element)
{
	using namespace UE::VerseCodeModel::Private;
	return IsInsertIndexInRange(Index, Elements.Num(), TEXT("Element position")) && CanTake(*Element)
		&& InsertItem(*this, Elements, Index, MoveTemp(Element), VCM_EDIT_FN, VCM_SET_PARENT_FN);
}

TSharedPtr<FVerseCodeModelExpr> FVerseCodeModelArrayExpr::RemoveElement(int32 Index)
{
	using namespace UE::VerseCodeModel::Private;
	return IsIndexInRange(Index, Elements.Num(), TEXT("element"))
		? RemoveItem(*this, Elements, Index, VCM_EDIT_FN, VCM_SET_PARENT_FN)
		: nullptr;
}

TSharedPtr<FVerseCodeModelExpr> FVerseCodeModelArrayExpr::ReplaceElement(int32 Index, TSharedRef<FVerseCodeModelExpr> Element)
{
	using namespace UE::VerseCodeModel::Private;
	return IsIndexInRange(Index, Elements.Num(), TEXT("element")) && CanTake(*Element)
		? ReplaceItem(*this, Elements, Index, MoveTemp(Element), VCM_EDIT_FN, VCM_SET_PARENT_FN)
		: nullptr;
}

bool FVerseCodeModelArrayExpr::MoveElement(int32 FromIndex, int32 ToIndex)
{
	using namespace UE::VerseCodeModel::Private;
	if (!IsIndexInRange(FromIndex, Elements.Num(), TEXT("element")) || !IsIndexInRange(ToIndex, Elements.Num(), TEXT("element position")))
	{
		return false;
	}
	if (FromIndex == ToIndex)
	{
		return true;
	}

	const TSharedRef<FVerseCodeModelExpr> Moved = Elements[FromIndex];
	return Edit(
		[this, FromIndex, ToIndex, &Moved]
		{
			Elements.RemoveAt(FromIndex);
			Elements.Insert(Moved, ToIndex);
		},
		[this, FromIndex, ToIndex, &Moved]
		{
			Elements.RemoveAt(ToIndex);
			Elements.Insert(Moved, FromIndex);
		});
}

TSharedRef<FVerseCodeModelExpr> FVerseCodeModelArrayExpr::Clone() const
{
	const TSharedRef<FVerseCodeModelArrayExpr> Copy = Make<FVerseCodeModelArrayExpr>(CloneAll(Elements));
	CopyTextsTo(*Copy);
	return Copy;
}

bool FVerseCodeModelArrayExpr::ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement)
{
	const int32 Index = UE::VerseCodeModel::Private::IndexOfChild(Elements, Child);
	return Index != INDEX_NONE ? ReplaceElement(Index, MoveTemp(Replacement)).IsValid() : FVerseCodeModelExpr::ReplaceChildExpression(Child, MoveTemp(Replacement));
}

void FVerseCodeModelArrayExpr::GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const
{
	for (const TSharedRef<FVerseCodeModelExpr>& Element : Elements)
	{
		OutChildren.Add(&Element.Get());
	}
}

TOptional<FVerseCodeModelNodeStep> FVerseCodeModelArrayExpr::GetStepTo(const FVerseCodeModelNode& Child) const
{
	const int32 Index = UE::VerseCodeModel::Private::IndexOfChild(Elements, Child);
	return Index != INDEX_NONE ? MakeIndexStep(Index) : TOptional<FVerseCodeModelNodeStep>();
}

SIZE_T FVerseCodeModelArrayExpr::GetAllocatedSize() const
{
	return sizeof(*this) + FVerseCodeModelExpr::GetAllocatedSize() + Elements.GetAllocatedSize();
}

FString FVerseCodeModelArrayExpr::RenderCanonical() const
{
	return TEXT("array{") + JoinTexts(Elements, TEXT(", ")) + TEXT("}");
}

// --- Operator

FVerseCodeModelOperatorExpr::FVerseCodeModelOperatorExpr(FPrivateToken, FString InOperator, TArray<TSharedRef<FVerseCodeModelExpr>> InOperands)
	: Operator(MoveTemp(InOperator))
	, Operands(MoveTemp(InOperands))
{
	for (const TSharedRef<FVerseCodeModelExpr>& Operand : Operands)
	{
		Attach(*Operand);
	}
}

FVerseCodeModelOperatorExpr::~FVerseCodeModelOperatorExpr()
{
	for (const TSharedRef<FVerseCodeModelExpr>& Operand : Operands)
	{
		Detach(*Operand);
	}
}

bool FVerseCodeModelOperatorExpr::SetOperator(const FString& InOperator)
{
	if (InOperator == Operator)
	{
		return true;
	}
	const FString Previous = Operator;
	return Edit([this, &InOperator] { Operator = InOperator; }, [this, &Previous] { Operator = Previous; });
}

TWeakPtr<FVerseCodeModelExpr> FVerseCodeModelOperatorExpr::GetMutableOperand(int32 Index)
{
	return Operands.IsValidIndex(Index) ? TWeakPtr<FVerseCodeModelExpr>(Operands[Index]) : nullptr;
}

bool FVerseCodeModelOperatorExpr::SetOperand(int32 Index, TSharedRef<FVerseCodeModelExpr> Operand)
{
	using namespace UE::VerseCodeModel::Private;
	return IsIndexInRange(Index, Operands.Num(), TEXT("operand")) && CanTake(*Operand)
		&& ReplaceItem(*this, Operands, Index, MoveTemp(Operand), VCM_EDIT_FN, VCM_SET_PARENT_FN).IsValid();
}

TSharedRef<FVerseCodeModelExpr> FVerseCodeModelOperatorExpr::Clone() const
{
	const TSharedRef<FVerseCodeModelOperatorExpr> Copy = Make<FVerseCodeModelOperatorExpr>(Operator, CloneAll(Operands));
	CopyTextsTo(*Copy);
	return Copy;
}

bool FVerseCodeModelOperatorExpr::ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement)
{
	const int32 Index = UE::VerseCodeModel::Private::IndexOfChild(Operands, Child);
	return Index != INDEX_NONE ? SetOperand(Index, MoveTemp(Replacement)) : FVerseCodeModelExpr::ReplaceChildExpression(Child, MoveTemp(Replacement));
}

void FVerseCodeModelOperatorExpr::GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const
{
	for (const TSharedRef<FVerseCodeModelExpr>& Operand : Operands)
	{
		OutChildren.Add(&Operand.Get());
	}
}

TOptional<FVerseCodeModelNodeStep> FVerseCodeModelOperatorExpr::GetStepTo(const FVerseCodeModelNode& Child) const
{
	const int32 Index = UE::VerseCodeModel::Private::IndexOfChild(Operands, Child);
	return Index != INDEX_NONE ? MakeIndexStep(Index) : TOptional<FVerseCodeModelNodeStep>();
}

SIZE_T FVerseCodeModelOperatorExpr::GetAllocatedSize() const
{
	return sizeof(*this) + FVerseCodeModelExpr::GetAllocatedSize() + Operator.GetAllocatedSize() + Operands.GetAllocatedSize();
}

/** Operators that chain at one level, `A - B + C`, so that the left one of a pair folds without brackets; 0 for the rest. */
static int32 GetOperatorChainClass(const FString& Operator)
{
	if (Operator == TEXT("+") || Operator == TEXT("-"))
	{
		return 1;
	}
	if (Operator == TEXT("*") || Operator == TEXT("/"))
	{
		return 2;
	}
	if (Operator == TEXT("and") || Operator == TEXT("or"))
	{
		return Operator == TEXT("and") ? 3 : 4;
	}
	return 0;
}

/**
 * An operand's text as the operator writes it. Extraction looks through brackets, so an operand that is itself an
 * operator node carries none: it is bracketed again unless it is the left operand of the same chain, which the
 * extractor folded from one unbracketed run. Brackets where the source had none are harmless.
 */
static FString RenderOperand(const FVerseCodeModelExpr& Operand, const FString& Operator, bool bLeftmost)
{
	const FString Text = Operand.ToVerseText();
	const FVerseCodeModelOperatorExpr* Inner = CastNode<FVerseCodeModelOperatorExpr>(&Operand);
	if (Inner == nullptr)
	{
		return Text;
	}
	const int32 ChainClass = GetOperatorChainClass(Operator);
	const bool bSameChain = bLeftmost && Inner->GetOperands().Num() > 1 && ChainClass != 0 && GetOperatorChainClass(Inner->GetOperator()) == ChainClass;
	return bSameChain ? Text : TEXT("(") + Text + TEXT(")");
}

FString FVerseCodeModelOperatorExpr::RenderCanonical() const
{
	if (Operands.Num() == 1)
	{
		const FString Operand = RenderOperand(*Operands[0], Operator, false);
		if (Operator == TEXT("?") || Operator == TEXT("^"))
		{
			return Operand + Operator;
		}
		return Operator == TEXT("not") ? TEXT("not ") + Operand : Operator + Operand;
	}

	// A range reads as its operands do, `0..2`; every other operator is spaced.
	const FString Separator = Operator == TEXT("..") ? Operator : TEXT(" ") + Operator + TEXT(" ");
	TArray<FString> Texts;
	for (int32 Index = 0; Index < Operands.Num(); ++Index)
	{
		Texts.Add(RenderOperand(*Operands[Index], Operator, Index == 0));
	}
	return FString::Join(Texts, *Separator);
}

// --- Opaque

FVerseCodeModelOpaqueExpr::FVerseCodeModelOpaqueExpr(FPrivateToken, FString InAstNodeName, FString InText)
	: AstNodeName(MoveTemp(InAstNodeName))
{
	Text = MoveTemp(InText);
}

bool FVerseCodeModelOpaqueExpr::SetText(const FString& InText)
{
	if (InText == Text)
	{
		return true;
	}
	const FString Previous = Text;
	return Edit([this, &InText] { Text = InText; }, [this, &Previous] { Text = Previous; });
}

TSharedRef<FVerseCodeModelExpr> FVerseCodeModelOpaqueExpr::Clone() const
{
	// The copy of a changed node drops the source text, which is all an extracted opaque node has: it goes over as the text.
	const TSharedRef<FVerseCodeModelOpaqueExpr> Copy = Make<FVerseCodeModelOpaqueExpr>(AstNodeName, Text.IsEmpty() && IsModified() ? GetSourceText() : Text);
	CopyTextsTo(*Copy);
	return Copy;
}

SIZE_T FVerseCodeModelOpaqueExpr::GetAllocatedSize() const
{
	return sizeof(*this) + FVerseCodeModelExpr::GetAllocatedSize() + AstNodeName.GetAllocatedSize() + Text.GetAllocatedSize();
}

FString FVerseCodeModelOpaqueExpr::RenderCanonical() const
{
	return Text.IsEmpty() ? GetSourceText() : Text;
}

#undef VCM_SET_OPTIONAL_CHILD
#undef VCM_SET_REQUIRED_CHILD
#undef VCM_EDIT_FN
#undef VCM_SET_PARENT_FN
