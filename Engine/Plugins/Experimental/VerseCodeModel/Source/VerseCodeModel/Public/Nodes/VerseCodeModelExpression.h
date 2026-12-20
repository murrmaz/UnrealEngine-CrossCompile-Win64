// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "Containers/VersePath.h"
#include "CoreTypes.h"
#include "Misc/Optional.h"
#include "Nodes/VerseCodeModelNode.h"
#include "Nodes/VerseCodeModelValue.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "Templates/UnrealTemplate.h"
#include "UObject/NameTypes.h"
#include "UObject/ObjectMacros.h"

#include "VerseCodeModelExpression.generated.h"

#define UE_API VERSECODEMODEL_API

namespace UE::VerseCodeModel
{
struct FExprBuilder;
}

/**
 * What a function body is made of. After a build, structure comes from the compiled program's semantic AST and each
 * node's text from its syntax tree; after a text edit, both come from the syntax tree alone and no referent is
 * resolved. Either way everything is copied at extraction: no compiler pointer survives in the tree. Anything the
 * catalog has no kind for is an FVerseCodeModelOpaqueExpr, which keeps its text and is navigable but not introspectable.
 *
 * Nodes are owned by their parent; clients hold TWeakPtr, as for values. They do not survive a Verse build: a node is
 * found again by its FVerseCodeModelNodePath.
 *
 * Editing: each kind has mutators over its own children. A mutator records the node as it was before its first change,
 * changes the tree, and has the owning function render the body again and validate it as the function's declaration
 * text; a change the parser refuses is reverted and reported false. A node made in memory, by Make or by
 * FVerseCodeModelFunction::ParseExpr, is detached until a mutator takes it, and a mutator refuses a node another parent
 * still holds. An unmodified node writes back the text the printer spells its syntax as; a modified or added one is
 * rendered from its structure, with its unmodified children keeping that text.
 */
class FVerseCodeModelExpr : public FVerseCodeModelNode
{
public:
	/** Any expression kind; what CastNode<FVerseCodeModelExpr> tests. */
	static bool CoverKind(EVerseCodeModelNodeKind InTestedKind) { return IsExprKind(InTestedKind); }

	template <typename TExprClass, typename... TArgTypes>
	static TSharedRef<TExprClass> Make(TArgTypes&&... Args)
	{
		return MakeShared<TExprClass>(FPrivateToken{}, Forward<TArgTypes>(Args)...);
	}

	/**
	 * The text the source spelled for this node, as the printer gives it: the first line at no indentation, continuation
	 * lines indented relative to it, prefix comments left out. Empty for a node made in memory.
	 */
	const FString& GetSourceText() const { return SourceText; }

	/** Comment lines written above the node, without the `#`, one per line. */
	const FString& GetPrefixComment() const { return PrefixComment; }

	/** Refused on a node that is not a statement written on its own line: nowhere else is a comment written above it. */
	UE_API bool SetPrefixComment(const FString& Comment);

	/**
	 * What a save writes for this node: the source text while unmodified, a rendering from structure once changed or
	 * when made in memory. The first line is at Indent levels of four spaces, nested lines one level further each.
	 */
	UE_API FString ToVerseText(int32 Indent = 0) const;

	/** Whether this node or one under it has been changed since extraction. */
	UE_API virtual bool IsModified() const override;

	/** The node as it was at its first change of its own, kept from then on; null while only its children have changed, or nothing. */
	TWeakPtr<const FVerseCodeModelExpr> GetOriginal() const { return Original; }

	/** A deep copy, detached and unmodified, that writes back what this one does now: a changed node's copy renders from structure. */
	virtual TSharedRef<FVerseCodeModelExpr> Clone() const = 0;

	/**
	 * Puts Replacement where Child is under this node, and lets Child go. False, with nothing changed, when Child is not
	 * a child of this node, when Replacement has a parent, or when the slot takes a kind Replacement is not.
	 */
	UE_API virtual bool ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement);

	/**
	 * Bytes this node allocates on its own: its object, its texts, the arrays holding its children and the tree it
	 * keeps as Original. Children are not followed; GetTreeAllocatedSize sums a whole tree. The value a Literal wraps
	 * and the shared-pointer control blocks are not counted.
	 */
	UE_API virtual SIZE_T GetAllocatedSize() const;

	/** GetAllocatedSize over Root and every expression under it. */
	UE_API static SIZE_T GetTreeAllocatedSize(const FVerseCodeModelExpr& Root);

	/** Text parsed as statements, each a detached tree read from syntax alone. False, with the reason logged, for text the parser refuses. */
	UE_API static bool ParseStatementsText(const FString& Text, TArray<TSharedRef<FVerseCodeModelExpr>>& OutStatements);

	/** Text parsed as one expression, or as a block when it spells several statements; null, with the reason logged, otherwise. */
	UE_API static TSharedPtr<FVerseCodeModelExpr> ParseExprText(const FString& Text);

protected:
	struct FPrivateToken
	{
		explicit FPrivateToken() = default;
	};

	FVerseCodeModelExpr() = default;

	/** The text rendered from structure, first line at no indentation, for when the source text cannot stand. */
	virtual FString RenderCanonical() const = 0;

	/** Whether the node spells itself from its parts even while unmodified: true where that is exact and the captured text may not be. */
	virtual bool RendersFromStructure() const { return false; }

	/**
	 * Runs a change, as every mutator does: keeps the node as it was if this is its first change, runs Apply, and has
	 * the owning function render the body and validate it as its declaration text. When the function refuses the
	 * result, Revert is run to put the node back and false is returned.
	 *
	 * Revert is not editor undo. It only unwinds, in the same call, a change the function will not take. Editor undo
	 * and redo restore the owning class from the transaction's serialized snapshot, which holds the declaration text
	 * and not this tree: the tree is read again from the restored text on the next GetBody. A detached node has no
	 * function to ask, so its change always stands.
	 */
	UE_API bool Edit(TFunctionRef<void()> Apply, TFunctionRef<void()> Revert);

	/** Whether Node can be taken as a child of this node: it is held by no one, and it is not this node or one above it. Logged otherwise. */
	UE_API bool CanTake(const FVerseCodeModelExpr& Node) const;

	/** Lines indented by Indent levels of four spaces, the first included. */
	UE_API static FString IndentLines(const FString& Text, int32 Indent);

	/** A clause holding Text: `:` then its lines one level in, or ` {}` when there is no text, which a bare `:` cannot stand for. */
	UE_API static FString RenderClause(const FString& Text);

	/** Each statement's text on its own line, its prefix comment lines before it. */
	UE_API static FString JoinStatements(TConstArrayView<TSharedRef<FVerseCodeModelExpr>> Statements);

	/** The texts of Items joined by Separator, each rendered at no indentation. */
	UE_API static FString JoinTexts(TConstArrayView<TSharedRef<FVerseCodeModelExpr>> Items, const TCHAR* Separator);

	/** Copies the texts and comment of this node onto a clone of it. */
	UE_API void CopyTextsTo(FVerseCodeModelExpr& Copy) const;

	void Attach(FVerseCodeModelNode& Child) const { SetParentNode(Child, this); }

	void Detach(FVerseCodeModelNode& Child) const { SetParentNode(Child, nullptr); }

	UE_API static FVerseCodeModelNodeStep MakeSlotStep(const FName& Slot, bool bImplied = false);

	UE_API static FVerseCodeModelNodeStep MakeIndexStep(int32 Index);

	UE_API static TArray<TWeakPtr<const FVerseCodeModelExpr>> ToWeak(const TArray<TSharedRef<FVerseCodeModelExpr>>& Children);

	UE_API static TArray<TSharedRef<FVerseCodeModelExpr>> CloneAll(const TArray<TSharedRef<FVerseCodeModelExpr>>& Children);

private:
	friend struct UE::VerseCodeModel::FExprBuilder;

	TSharedPtr<const FVerseCodeModelExpr> Original;

	FString SourceText;

	FString PrefixComment;
};

/** How a block is written. */
enum class EVerseCodeModelBlockForm : uint8
{
	/** Statements on lines of their own: a function body, a then or else clause, a loop body, the conditions of an `if`. */
	Lines,
	/** A body written as one expression, `F():int = X * 2`, which renders back as `= expr` rather than on its own line. */
	Inline,
	/** `let:` over its statements: a scope of its own, whose keyword the block has to write since no statement does. */
	Let
};

/** A sequence of statements: a function body, a then or else clause, a loop body, the conditions of an `if`, a `let`. */
class FVerseCodeModelBlockExpr : public FVerseCodeModelExpr
{
public:
	static constexpr EVerseCodeModelNodeKind StaticKind = EVerseCodeModelNodeKind::Block;

	static bool CoverKind(EVerseCodeModelNodeKind InTestedKind) { return InTestedKind == StaticKind; }

	UE_API FVerseCodeModelBlockExpr(FPrivateToken, TArray<TSharedRef<FVerseCodeModelExpr>> InStatements, EVerseCodeModelBlockForm InForm = EVerseCodeModelBlockForm::Lines);

	UE_API virtual ~FVerseCodeModelBlockExpr() override;

	virtual EVerseCodeModelNodeKind GetNodeKind() const override { return StaticKind; }

	TArray<TWeakPtr<const FVerseCodeModelExpr>> GetStatements() const { return ToWeak(Statements); }

	/** Null for an index out of range. */
	UE_API TWeakPtr<FVerseCodeModelExpr> GetMutableStatement(int32 Index);

	EVerseCodeModelBlockForm GetForm() const { return Form; }

	bool IsInline() const { return Form == EVerseCodeModelBlockForm::Inline; }

	bool IsLet() const { return Form == EVerseCodeModelBlockForm::Let; }

	/** Index may be the statement count, to append. */
	UE_API bool InsertStatement(int32 Index, TSharedRef<FVerseCodeModelExpr> Statement);

	/** InsertStatement for several at once, in order, as one change: all go in or none does. */
	UE_API bool InsertStatements(int32 Index, TArray<TSharedRef<FVerseCodeModelExpr>> InStatements);

	/** The statement taken out, detached, or null when the index is out of range or the function refused the body. */
	UE_API TSharedPtr<FVerseCodeModelExpr> RemoveStatement(int32 Index);

	/** The statement replaced, detached, or null. */
	UE_API TSharedPtr<FVerseCodeModelExpr> ReplaceStatement(int32 Index, TSharedRef<FVerseCodeModelExpr> Statement);

	/** @param ToIndex	Where the statement ends up, counted after it is taken out. */
	UE_API bool MoveStatement(int32 FromIndex, int32 ToIndex);

	UE_API virtual TSharedRef<FVerseCodeModelExpr> Clone() const override;

	UE_API virtual bool ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement) override;

	UE_API virtual void GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const override;

	UE_API virtual TOptional<FVerseCodeModelNodeStep> GetStepTo(const FVerseCodeModelNode& Child) const override;

	UE_API virtual SIZE_T GetAllocatedSize() const override;

protected:
	UE_API virtual FString RenderCanonical() const override;

private:
	friend struct UE::VerseCodeModel::FExprBuilder;

	TArray<TSharedRef<FVerseCodeModelExpr>> Statements;

	EVerseCodeModelBlockForm Form = EVerseCodeModelBlockForm::Lines;
};

/**
 * `if (C1, C2): then-block else: else-block`. The conditions read as statements of one block whichever way the source
 * spelled them, `if (a, b)` or the `if:` line form: the tuple the analyser inserts for the first never appears.
 */
class FVerseCodeModelIfExpr : public FVerseCodeModelExpr
{
public:
	static constexpr EVerseCodeModelNodeKind StaticKind = EVerseCodeModelNodeKind::If;

	static bool CoverKind(EVerseCodeModelNodeKind InTestedKind) { return InTestedKind == StaticKind; }

	UE_API FVerseCodeModelIfExpr(FPrivateToken, TSharedRef<FVerseCodeModelBlockExpr> InConditions, TSharedPtr<FVerseCodeModelExpr> InThen, TSharedPtr<FVerseCodeModelExpr> InElse);

	UE_API virtual ~FVerseCodeModelIfExpr() override;

	virtual EVerseCodeModelNodeKind GetNodeKind() const override { return StaticKind; }

	TWeakPtr<const FVerseCodeModelBlockExpr> GetConditions() const { return Conditions; }

	TWeakPtr<FVerseCodeModelBlockExpr> GetMutableConditions() { return Conditions; }

	TWeakPtr<const FVerseCodeModelExpr> GetThen() const { return Then; }

	TWeakPtr<FVerseCodeModelExpr> GetMutableThen() { return Then; }

	TWeakPtr<const FVerseCodeModelExpr> GetElse() const { return Else; }

	TWeakPtr<FVerseCodeModelExpr> GetMutableElse() { return Else; }

	/** Null clears the clause. */
	UE_API bool SetThen(TSharedPtr<FVerseCodeModelExpr> InThen);

	/** Null clears the clause. */
	UE_API bool SetElse(TSharedPtr<FVerseCodeModelExpr> InElse);

	UE_API virtual TSharedRef<FVerseCodeModelExpr> Clone() const override;

	UE_API virtual bool ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement) override;

	UE_API virtual void GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const override;

	UE_API virtual TOptional<FVerseCodeModelNodeStep> GetStepTo(const FVerseCodeModelNode& Child) const override;

	UE_API virtual SIZE_T GetAllocatedSize() const override;

protected:
	UE_API virtual FString RenderCanonical() const override;

private:
	TSharedRef<FVerseCodeModelBlockExpr> Conditions;

	TSharedPtr<FVerseCodeModelExpr> Then;

	TSharedPtr<FVerseCodeModelExpr> Else;
};

UENUM(BlueprintType)
enum class EVerseCodeModelLoopForm : uint8
{
	/** `loop:` */
	Loop,
	/** `for (Filters):` */
	For,
	/** `first (Filters):` */
	First
};

class FVerseCodeModelLoopExpr : public FVerseCodeModelExpr
{
public:
	static constexpr EVerseCodeModelNodeKind StaticKind = EVerseCodeModelNodeKind::Loop;

	static bool CoverKind(EVerseCodeModelNodeKind InTestedKind) { return InTestedKind == StaticKind; }

	/** @param InFilters	The generators and conditions of a `for`, flattened as an if's conditions are; empty for a `loop`. */
	UE_API FVerseCodeModelLoopExpr(FPrivateToken, EVerseCodeModelLoopForm InForm, TSharedRef<FVerseCodeModelBlockExpr> InFilters, TSharedPtr<FVerseCodeModelExpr> InBody);

	UE_API virtual ~FVerseCodeModelLoopExpr() override;

	virtual EVerseCodeModelNodeKind GetNodeKind() const override { return StaticKind; }

	EVerseCodeModelLoopForm GetForm() const { return Form; }

	/**
	 * Refused for `for` or `first` with no filter, which the parser rejects: fill GetMutableFilters first. A `loop`
	 * keeps its filters, unwalked, so switching back restores them until the tree is next read from text.
	 */
	UE_API bool SetForm(EVerseCodeModelLoopForm InForm);

	TWeakPtr<const FVerseCodeModelBlockExpr> GetFilters() const { return Filters; }

	TWeakPtr<FVerseCodeModelBlockExpr> GetMutableFilters() { return Filters; }

	TWeakPtr<const FVerseCodeModelExpr> GetBody() const { return Body; }

	TWeakPtr<FVerseCodeModelExpr> GetMutableBody() { return Body; }

	/** Null clears the body. */
	UE_API bool SetBody(TSharedPtr<FVerseCodeModelExpr> InBody);

	UE_API virtual TSharedRef<FVerseCodeModelExpr> Clone() const override;

	UE_API virtual bool ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement) override;

	UE_API virtual void GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const override;

	UE_API virtual TOptional<FVerseCodeModelNodeStep> GetStepTo(const FVerseCodeModelNode& Child) const override;

	UE_API virtual SIZE_T GetAllocatedSize() const override;

protected:
	UE_API virtual FString RenderCanonical() const override;

private:
	EVerseCodeModelLoopForm Form = EVerseCodeModelLoopForm::Loop;

	TSharedRef<FVerseCodeModelBlockExpr> Filters;

	TSharedPtr<FVerseCodeModelExpr> Body;
};

class FVerseCodeModelReturnExpr : public FVerseCodeModelExpr
{
public:
	static constexpr EVerseCodeModelNodeKind StaticKind = EVerseCodeModelNodeKind::Return;

	static bool CoverKind(EVerseCodeModelNodeKind InTestedKind) { return InTestedKind == StaticKind; }

	UE_API FVerseCodeModelReturnExpr(FPrivateToken, TSharedPtr<FVerseCodeModelExpr> InResult);

	UE_API virtual ~FVerseCodeModelReturnExpr() override;

	virtual EVerseCodeModelNodeKind GetNodeKind() const override { return StaticKind; }

	/** Null for a bare `return`. */
	TWeakPtr<const FVerseCodeModelExpr> GetResult() const { return Result; }

	TWeakPtr<FVerseCodeModelExpr> GetMutableResult() { return Result; }

	/** Null makes it a bare `return`. */
	UE_API bool SetResult(TSharedPtr<FVerseCodeModelExpr> InResult);

	UE_API virtual TSharedRef<FVerseCodeModelExpr> Clone() const override;

	UE_API virtual bool ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement) override;

	UE_API virtual void GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const override;

	UE_API virtual TOptional<FVerseCodeModelNodeStep> GetStepTo(const FVerseCodeModelNode& Child) const override;

	UE_API virtual SIZE_T GetAllocatedSize() const override;

protected:
	UE_API virtual FString RenderCanonical() const override;

private:
	TSharedPtr<FVerseCodeModelExpr> Result;
};

/**
 * `Name := Value`, `Name:type = Value`, `var Name:type = Value`, or a declaration without a value.
 * A filter of a `for` or a `first` that gives a name each value of what it iterates, `Name : Domain`, is a generator.
 */
class FVerseCodeModelDefinitionExpr : public FVerseCodeModelExpr
{
public:
	static constexpr EVerseCodeModelNodeKind StaticKind = EVerseCodeModelNodeKind::Definition;

	static bool CoverKind(EVerseCodeModelNodeKind InTestedKind) { return InTestedKind == StaticKind; }

	/** @param InDomain	What a generator iterates. It takes the place of the declared type, so InDeclaredTypeText is empty with it. */
	UE_API FVerseCodeModelDefinitionExpr(FPrivateToken, FName InName, bool bInIsVar, FString InDeclaredTypeText, TSharedPtr<FVerseCodeModelExpr> InValue, TSharedPtr<FVerseCodeModelExpr> InDomain = nullptr);

	UE_API virtual ~FVerseCodeModelDefinitionExpr() override;

	virtual EVerseCodeModelNodeKind GetNodeKind() const override { return StaticKind; }

	FName GetName() const { return Name; }

	UE_API bool SetName(FName InName);

	bool IsVar() const { return bIsVar; }

	UE_API bool SetIsVar(bool bInIsVar);

	/** The type as the declaration spells it; empty for `Name := Value` and for a generator. */
	const FString& GetDeclaredTypeText() const { return DeclaredTypeText; }

	/** Refused for a generator unless TypeText is empty, since the generator's domain takes the place of its type. */
	UE_API bool SetDeclaredTypeText(const FString& TypeText);

	TWeakPtr<const FVerseCodeModelExpr> GetValue() const { return Value; }

	TWeakPtr<FVerseCodeModelExpr> GetMutableValue() { return Value; }

	/** Null leaves a declaration without a value, which takes a declared type. */
	UE_API bool SetValue(TSharedPtr<FVerseCodeModelExpr> InValue);

	/** What a generator iterates: `array{1, 2}` in `for (Item : array{1, 2})`. Null for any other definition. */
	TWeakPtr<const FVerseCodeModelExpr> GetDomain() const { return Domain; }

	UE_API virtual TSharedRef<FVerseCodeModelExpr> Clone() const override;

	UE_API virtual bool ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement) override;

	UE_API virtual void GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const override;

	UE_API virtual TOptional<FVerseCodeModelNodeStep> GetStepTo(const FVerseCodeModelNode& Child) const override;

	UE_API virtual SIZE_T GetAllocatedSize() const override;

protected:
	UE_API virtual FString RenderCanonical() const override;

private:
	friend struct UE::VerseCodeModel::FExprBuilder;

	FName Name;

	bool bIsVar = false;

	FString DeclaredTypeText;

	TSharedPtr<FVerseCodeModelExpr> Value;

	TSharedPtr<FVerseCodeModelExpr> Domain;
};

/** `set Target = Value`, `set Target += Value`. One node whatever the analyser desugars a compound assignment into. */
class FVerseCodeModelAssignmentExpr : public FVerseCodeModelExpr
{
public:
	static constexpr EVerseCodeModelNodeKind StaticKind = EVerseCodeModelNodeKind::Assignment;

	static bool CoverKind(EVerseCodeModelNodeKind InTestedKind) { return InTestedKind == StaticKind; }

	/** @param InOperator	`=`, `+=`, `-=`, `*=` or `/=`. */
	UE_API FVerseCodeModelAssignmentExpr(FPrivateToken, FString InOperator, TSharedRef<FVerseCodeModelExpr> InTarget, TSharedRef<FVerseCodeModelExpr> InValue);

	UE_API virtual ~FVerseCodeModelAssignmentExpr() override;

	virtual EVerseCodeModelNodeKind GetNodeKind() const override { return StaticKind; }

	const FString& GetOperator() const { return Operator; }

	UE_API bool SetOperator(const FString& InOperator);

	TWeakPtr<const FVerseCodeModelExpr> GetTarget() const { return Target; }

	TWeakPtr<FVerseCodeModelExpr> GetMutableTarget() { return Target; }

	UE_API bool SetTarget(TSharedRef<FVerseCodeModelExpr> InTarget);

	TWeakPtr<const FVerseCodeModelExpr> GetValue() const { return Value; }

	TWeakPtr<FVerseCodeModelExpr> GetMutableValue() { return Value; }

	UE_API bool SetValue(TSharedRef<FVerseCodeModelExpr> InValue);

	UE_API virtual TSharedRef<FVerseCodeModelExpr> Clone() const override;

	UE_API virtual bool ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement) override;

	UE_API virtual void GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const override;

	UE_API virtual TOptional<FVerseCodeModelNodeStep> GetStepTo(const FVerseCodeModelNode& Child) const override;

	UE_API virtual SIZE_T GetAllocatedSize() const override;

protected:
	UE_API virtual FString RenderCanonical() const override;

private:
	FString Operator;

	TSharedRef<FVerseCodeModelExpr> Target;

	TSharedRef<FVerseCodeModelExpr> Value;
};

UENUM(BlueprintType)
enum class EVerseCodeModelBracketing : uint8
{
	/** `F(X)` */
	Round,
	/** `F[X]`: a call that may fail. */
	Square
};

/** `Callee(A, B)` or `Callee[A, B]`. A tuple argument is split into one argument per element. */
class FVerseCodeModelInvocationExpr : public FVerseCodeModelExpr
{
public:
	static constexpr EVerseCodeModelNodeKind StaticKind = EVerseCodeModelNodeKind::Invocation;

	static bool CoverKind(EVerseCodeModelNodeKind InTestedKind) { return InTestedKind == StaticKind; }

	UE_API FVerseCodeModelInvocationExpr(FPrivateToken, TSharedRef<FVerseCodeModelExpr> InCallee, TArray<TSharedRef<FVerseCodeModelExpr>> InArguments, EVerseCodeModelBracketing InBracketing, UE::Core::FVersePath InCalleeVersePath = UE::Core::FVersePath(), FString InCalleeSignature = FString());

	UE_API virtual ~FVerseCodeModelInvocationExpr() override;

	virtual EVerseCodeModelNodeKind GetNodeKind() const override { return StaticKind; }

	TWeakPtr<const FVerseCodeModelExpr> GetCallee() const { return Callee; }

	TWeakPtr<FVerseCodeModelExpr> GetMutableCallee() { return Callee; }

	/** The callee's Verse path is cleared: what the new callee names is the next build's to say. */
	UE_API bool SetCallee(TSharedRef<FVerseCodeModelExpr> InCallee);

	TArray<TWeakPtr<const FVerseCodeModelExpr>> GetArguments() const { return ToWeak(Arguments); }

	UE_API TWeakPtr<FVerseCodeModelExpr> GetMutableArgument(int32 Index);

	UE_API bool SetArgument(int32 Index, TSharedRef<FVerseCodeModelExpr> Argument);

	/** Index may be the argument count, to append. */
	UE_API bool InsertArgument(int32 Index, TSharedRef<FVerseCodeModelExpr> Argument);

	UE_API bool AddArgument(TSharedRef<FVerseCodeModelExpr> Argument);

	UE_API TSharedPtr<FVerseCodeModelExpr> RemoveArgument(int32 Index);

	EVerseCodeModelBracketing GetBracketing() const { return Bracketing; }

	UE_API bool SetBracketing(EVerseCodeModelBracketing InBracketing);

	/** The function the callee resolved to at the last build; empty for an unresolved call, an operator, a node made in memory, a tree read from text, or a callee changed since. */
	UE_API UE::Core::FVersePath GetCalleeVersePath() const;

	/**
	 * The overload of the function at GetCalleeVersePath that the last build chose, as FVerseCodeModelFunction::GetSignature spells it.
	 * FVerseCodeModel::FindFunction takes the two, and gives null for a function the model does not hold.
	 * Empty wherever GetCalleeVersePath is empty.
	 */
	UE_API FString GetCalleeSignature() const;

	UE_API virtual TSharedRef<FVerseCodeModelExpr> Clone() const override;

	UE_API virtual bool ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement) override;

	UE_API virtual void GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const override;

	/** The Callee slot, or the argument's position. */
	UE_API virtual TOptional<FVerseCodeModelNodeStep> GetStepTo(const FVerseCodeModelNode& Child) const override;

	UE_API virtual SIZE_T GetAllocatedSize() const override;

protected:
	UE_API virtual FString RenderCanonical() const override;

private:
	friend struct UE::VerseCodeModel::FExprBuilder;

	TSharedRef<FVerseCodeModelExpr> Callee;

	TArray<TSharedRef<FVerseCodeModelExpr>> Arguments;

	EVerseCodeModelBracketing Bracketing = EVerseCodeModelBracketing::Round;

	UE::Core::FVersePath CalleeVersePath;

	/** Read only with CalleeVersePath: SetCallee clears the path alone. */
	FString CalleeSignature;
};

/** `type_name{Name := Value, Other := W}` inside a body. */
class FVerseCodeModelArchetypeExpr : public FVerseCodeModelExpr
{
public:
	static constexpr EVerseCodeModelNodeKind StaticKind = EVerseCodeModelNodeKind::ArchetypeExpr;

	static bool CoverKind(EVerseCodeModelNodeKind InTestedKind) { return InTestedKind == StaticKind; }

	struct FArgument
	{
		FName Name;

		TSharedRef<FVerseCodeModelExpr> Value;
	};

	/**
	 * @param InTypeVersePath	The class instantiated, as resolved at the last build; empty when unresolved.
	 * @param InTypeText		The class as the source spells it.
	 */
	UE_API FVerseCodeModelArchetypeExpr(FPrivateToken, UE::Core::FVersePath InTypeVersePath, FString InTypeText, TArray<FArgument> InArguments);

	UE_API virtual ~FVerseCodeModelArchetypeExpr() override;

	virtual EVerseCodeModelNodeKind GetNodeKind() const override { return StaticKind; }

	const UE::Core::FVersePath& GetTypeVersePath() const { return TypeVersePath; }

	const FString& GetTypeText() const { return TypeText; }

	/** The type's Verse path is cleared: what the new spelling names is the next build's to say. */
	UE_API bool SetTypeText(const FString& InTypeText);

	int32 GetArgumentNum() const { return Arguments.Num(); }

	FName GetArgumentName(int32 Index) const { return Arguments[Index].Name; }

	TWeakPtr<const FVerseCodeModelExpr> GetArgumentValue(int32 Index) const { return Arguments[Index].Value; }

	UE_API TWeakPtr<FVerseCodeModelExpr> GetMutableArgumentValue(int32 Index);

	/** The argument spelled Name, or null. */
	UE_API TWeakPtr<const FVerseCodeModelExpr> FindArgument(FName Name) const;

	UE_API TWeakPtr<FVerseCodeModelExpr> FindMutableArgument(FName Name);

	/** Replaces the value of the argument spelled Name, or appends the argument when there is none. */
	UE_API bool SetArgument(FName Name, TSharedRef<FVerseCodeModelExpr> Value);

	UE_API TSharedPtr<FVerseCodeModelExpr> RemoveArgument(FName Name);

	/** Respells the argument OldName as NewName, keeping its value and place. Refused when NewName is taken or is not an identifier. */
	UE_API bool SetArgumentName(FName OldName, FName NewName);

	UE_API virtual TSharedRef<FVerseCodeModelExpr> Clone() const override;

	UE_API virtual bool ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement) override;

	UE_API virtual void GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const override;

	/** A member step: the argument's name, owned by the class instantiated, the same shape as an archetype value's member. */
	UE_API virtual TOptional<FVerseCodeModelNodeStep> GetStepTo(const FVerseCodeModelNode& Child) const override;

	UE_API virtual SIZE_T GetAllocatedSize() const override;

protected:
	UE_API virtual FString RenderCanonical() const override;

private:
	friend struct UE::VerseCodeModel::FExprBuilder;

	int32 IndexOfArgument(FName Name) const;

	UE::Core::FVersePath TypeVersePath;

	FString TypeText;

	TArray<FArgument> Arguments;
};

/** What an identifier resolved to at the last build. */
UENUM(BlueprintType)
enum class EVerseCodeModelReferentKind : uint8
{
	/** Not resolved: a node made in memory or read from text, or a name the build could not bind. */
	Unresolved,
	/** A data definition: a member, a parameter or a local. */
	Data,
	Function,
	Class,
	Module,
	Enumeration,
	Enumerator,
	Self
};

/** A name, with the expression it is read through (`A.B` reads B through A) and the qualifier it carries (`(super:)F`). */
class FVerseCodeModelIdentifierExpr : public FVerseCodeModelExpr
{
public:
	static constexpr EVerseCodeModelNodeKind StaticKind = EVerseCodeModelNodeKind::Identifier;

	static bool CoverKind(EVerseCodeModelNodeKind InTestedKind) { return InTestedKind == StaticKind; }

	/**
	 * @param InQualifier			`super` for `(super:)F`, `local` for `(local:)X`, a class name for `(c:)X`; empty for none.
	 * @param InReferentVersePath	The definition the name resolved to at the last build; empty for a local or an unresolved name.
	 */
	UE_API FVerseCodeModelIdentifierExpr(FPrivateToken, FName InName, TSharedPtr<FVerseCodeModelExpr> InContext = nullptr, FString InQualifier = FString(), UE::Core::FVersePath InReferentVersePath = UE::Core::FVersePath(), EVerseCodeModelReferentKind InReferentKind = EVerseCodeModelReferentKind::Unresolved);

	UE_API virtual ~FVerseCodeModelIdentifierExpr() override;

	virtual EVerseCodeModelNodeKind GetNodeKind() const override { return StaticKind; }

	FName GetName() const { return Name; }

	/** The referent is cleared: what the new name binds to is the next build's to say. */
	UE_API bool SetName(FName InName);

	/** The expression the name is read through, `A` in `A.B`; null for a bare name. */
	TWeakPtr<const FVerseCodeModelExpr> GetContext() const { return Context; }

	TWeakPtr<FVerseCodeModelExpr> GetMutableContext() { return Context; }

	/** Null makes it a bare name. The referent is cleared. */
	UE_API bool SetContext(TSharedPtr<FVerseCodeModelExpr> InContext);

	const FString& GetQualifier() const { return Qualifier; }

	UE_API bool SetQualifier(const FString& InQualifier);

	const UE::Core::FVersePath& GetReferentVersePath() const { return ReferentVersePath; }

	EVerseCodeModelReferentKind GetReferentKind() const { return ReferentKind; }

	UE_API virtual TSharedRef<FVerseCodeModelExpr> Clone() const override;

	UE_API virtual bool ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement) override;

	UE_API virtual void GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const override;

	UE_API virtual TOptional<FVerseCodeModelNodeStep> GetStepTo(const FVerseCodeModelNode& Child) const override;

	UE_API virtual SIZE_T GetAllocatedSize() const override;

protected:
	UE_API virtual FString RenderCanonical() const override;

	/** A name read through a context: the syntax node captured for it may spell more or less than the name and its context. */
	virtual bool RendersFromStructure() const override { return Context.IsValid(); }

private:
	friend struct UE::VerseCodeModel::FExprBuilder;

	FName Name;

	TSharedPtr<FVerseCodeModelExpr> Context;

	FString Qualifier;

	UE::Core::FVersePath ReferentVersePath;

	EVerseCodeModelReferentKind ReferentKind = EVerseCodeModelReferentKind::Unresolved;
};

/** `type[Argument]`, which may fail, or `type(Argument)`. Only a cast the source spells: the analyser's own coercions are never modeled. */
class FVerseCodeModelCastExpr : public FVerseCodeModelExpr
{
public:
	static constexpr EVerseCodeModelNodeKind StaticKind = EVerseCodeModelNodeKind::Cast;

	static bool CoverKind(EVerseCodeModelNodeKind InTestedKind) { return InTestedKind == StaticKind; }

	UE_API FVerseCodeModelCastExpr(FPrivateToken, TSharedRef<FVerseCodeModelExpr> InTypeExpr, TSharedRef<FVerseCodeModelExpr> InArgument, bool bInFallible);

	UE_API virtual ~FVerseCodeModelCastExpr() override;

	virtual EVerseCodeModelNodeKind GetNodeKind() const override { return StaticKind; }

	TWeakPtr<const FVerseCodeModelExpr> GetTypeExpr() const { return TypeExpr; }

	TWeakPtr<FVerseCodeModelExpr> GetMutableTypeExpr() { return TypeExpr; }

	UE_API bool SetTypeExpr(TSharedRef<FVerseCodeModelExpr> InTypeExpr);

	TWeakPtr<const FVerseCodeModelExpr> GetArgument() const { return Argument; }

	TWeakPtr<FVerseCodeModelExpr> GetMutableArgument() { return Argument; }

	UE_API bool SetArgument(TSharedRef<FVerseCodeModelExpr> InArgument);

	bool IsFallible() const { return bFallible; }

	UE_API bool SetFallible(bool bInFallible);

	UE_API virtual TSharedRef<FVerseCodeModelExpr> Clone() const override;

	UE_API virtual bool ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement) override;

	UE_API virtual void GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const override;

	UE_API virtual TOptional<FVerseCodeModelNodeStep> GetStepTo(const FVerseCodeModelNode& Child) const override;

	UE_API virtual SIZE_T GetAllocatedSize() const override;

protected:
	UE_API virtual FString RenderCanonical() const override;

private:
	TSharedRef<FVerseCodeModelExpr> TypeExpr;

	TSharedRef<FVerseCodeModelExpr> Argument;

	bool bFallible = false;
};

/**
 * A literal inside a body. A setter of the held value, such as FVerseCodeModelIntValue::SetValue, is a body edit: the
 * owning function renders and validates it, and may refuse it. A string is held as Verse reads it and written escaped.
 * The value is always a scalar: a composite's element edits would not reach the literal.
 */
class FVerseCodeModelLiteralExpr : public FVerseCodeModelExpr
{
public:
	static constexpr EVerseCodeModelNodeKind StaticKind = EVerseCodeModelNodeKind::Literal;

	static bool CoverKind(EVerseCodeModelNodeKind InTestedKind) { return InTestedKind == StaticKind; }

	UE_API FVerseCodeModelLiteralExpr(FPrivateToken, TSharedRef<FVerseCodeModelValue> InValue);

	UE_API virtual ~FVerseCodeModelLiteralExpr() override;

	virtual EVerseCodeModelNodeKind GetNodeKind() const override { return StaticKind; }

	TWeakPtr<const FVerseCodeModelValue> GetValue() const { return Value; }

	/** The value, for an edit through its own setters; the literal reports modified through it, with no original of its own. */
	TWeakPtr<FVerseCodeModelValue> GetMutableValue() { return Value; }

	/** Replaces the value, as needed for one of another kind. Refused for a composite, and for a value with no Verse spelling, such as a non-finite float. */
	UE_API bool SetValue(TSharedRef<FVerseCodeModelValue> InValue);

	UE_API virtual TSharedRef<FVerseCodeModelExpr> Clone() const override;

	UE_API virtual void GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const override;

	/** The implied Value slot. */
	UE_API virtual TOptional<FVerseCodeModelNodeStep> GetStepTo(const FVerseCodeModelNode& Child) const override;

	UE_API virtual SIZE_T GetAllocatedSize() const override;

protected:
	UE_API virtual FString RenderCanonical() const override;

private:
	friend class FVerseCodeModelValue;

	/** The held value changed through its own setter: the owning function takes the body as edited, or refuses it. */
	bool HandleValueEdited() const;

	TSharedRef<FVerseCodeModelValue> Value;
};

/** `array{E1, E2}` inside a body. */
class FVerseCodeModelArrayExpr : public FVerseCodeModelExpr
{
public:
	static constexpr EVerseCodeModelNodeKind StaticKind = EVerseCodeModelNodeKind::ArrayExpr;

	static bool CoverKind(EVerseCodeModelNodeKind InTestedKind) { return InTestedKind == StaticKind; }

	UE_API FVerseCodeModelArrayExpr(FPrivateToken, TArray<TSharedRef<FVerseCodeModelExpr>> InElements);

	UE_API virtual ~FVerseCodeModelArrayExpr() override;

	virtual EVerseCodeModelNodeKind GetNodeKind() const override { return StaticKind; }

	TArray<TWeakPtr<const FVerseCodeModelExpr>> GetElements() const { return ToWeak(Elements); }

	UE_API TWeakPtr<FVerseCodeModelExpr> GetMutableElement(int32 Index);

	/** Index may be the element count, to append. */
	UE_API bool InsertElement(int32 Index, TSharedRef<FVerseCodeModelExpr> Element);

	UE_API TSharedPtr<FVerseCodeModelExpr> RemoveElement(int32 Index);

	UE_API TSharedPtr<FVerseCodeModelExpr> ReplaceElement(int32 Index, TSharedRef<FVerseCodeModelExpr> Element);

	/** @param ToIndex	Where the element ends up, counted after it is taken out. */
	UE_API bool MoveElement(int32 FromIndex, int32 ToIndex);

	UE_API virtual TSharedRef<FVerseCodeModelExpr> Clone() const override;

	UE_API virtual bool ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement) override;

	UE_API virtual void GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const override;

	UE_API virtual TOptional<FVerseCodeModelNodeStep> GetStepTo(const FVerseCodeModelNode& Child) const override;

	UE_API virtual SIZE_T GetAllocatedSize() const override;

protected:
	UE_API virtual FString RenderCanonical() const override;

private:
	TArray<TSharedRef<FVerseCodeModelExpr>> Elements;
};

/** An operator applied to its operands: `A <= B`, `X * 2`, `-X`, `A and B`, `not A`, `X?`. */
class FVerseCodeModelOperatorExpr : public FVerseCodeModelExpr
{
public:
	static constexpr EVerseCodeModelNodeKind StaticKind = EVerseCodeModelNodeKind::Operator;

	static bool CoverKind(EVerseCodeModelNodeKind InTestedKind) { return InTestedKind == StaticKind; }

	/** @param InOperator	The operator as the source spells it: `<=`, `+`, `and`, `not`, `?`. */
	UE_API FVerseCodeModelOperatorExpr(FPrivateToken, FString InOperator, TArray<TSharedRef<FVerseCodeModelExpr>> InOperands);

	UE_API virtual ~FVerseCodeModelOperatorExpr() override;

	virtual EVerseCodeModelNodeKind GetNodeKind() const override { return StaticKind; }

	const FString& GetOperator() const { return Operator; }

	UE_API bool SetOperator(const FString& InOperator);

	TArray<TWeakPtr<const FVerseCodeModelExpr>> GetOperands() const { return ToWeak(Operands); }

	UE_API TWeakPtr<FVerseCodeModelExpr> GetMutableOperand(int32 Index);

	UE_API bool SetOperand(int32 Index, TSharedRef<FVerseCodeModelExpr> Operand);

	UE_API virtual TSharedRef<FVerseCodeModelExpr> Clone() const override;

	UE_API virtual bool ReplaceChildExpression(const FVerseCodeModelExpr& Child, TSharedRef<FVerseCodeModelExpr> Replacement) override;

	UE_API virtual void GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const override;

	UE_API virtual TOptional<FVerseCodeModelNodeStep> GetStepTo(const FVerseCodeModelNode& Child) const override;

	UE_API virtual SIZE_T GetAllocatedSize() const override;

protected:
	UE_API virtual FString RenderCanonical() const override;

private:
	FString Operator;

	TArray<TSharedRef<FVerseCodeModelExpr>> Operands;
};

/** An expression of a kind the catalog does not cover: `defer`, `spawn`, a lambda, a map literal, `break`. Its text is all it has. */
class FVerseCodeModelOpaqueExpr : public FVerseCodeModelExpr
{
public:
	static constexpr EVerseCodeModelNodeKind StaticKind = EVerseCodeModelNodeKind::Opaque;

	static bool CoverKind(EVerseCodeModelNodeKind InTestedKind) { return InTestedKind == StaticKind; }

	/**
	 * @param InAstNodeName	The compiler's class for the node, as FVerseCodeModelUnsupportedValue keeps it; the syntax
	 *						node's name for a node no build backs.
	 * @param InText		The node's Verse text, for one made in memory; extraction sets it for the rest.
	 */
	UE_API FVerseCodeModelOpaqueExpr(FPrivateToken, FString InAstNodeName, FString InText = FString());

	virtual EVerseCodeModelNodeKind GetNodeKind() const override { return StaticKind; }

	const FString& GetAstNodeName() const { return AstNodeName; }

	/** The text given in memory or set since extraction; empty while the node still reads as the source spelled it. */
	const FString& GetText() const { return Text; }

	/** Replaces the node's text, which is validated as part of the body like any other change. */
	UE_API bool SetText(const FString& InText);

	UE_API virtual TSharedRef<FVerseCodeModelExpr> Clone() const override;

	virtual void GetChildNodes(TArray<const FVerseCodeModelNode*>& OutChildren) const override {}

	virtual TOptional<FVerseCodeModelNodeStep> GetStepTo(const FVerseCodeModelNode& Child) const override { return TOptional<FVerseCodeModelNodeStep>(); }

	UE_API virtual SIZE_T GetAllocatedSize() const override;

protected:
	UE_API virtual FString RenderCanonical() const override;

private:
	friend struct UE::VerseCodeModel::FExprBuilder;

	FString AstNodeName;

	FString Text;
};

#undef UE_API
