// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Read/VerseCodeModelExtractBody.h"

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Misc/StringBuilder.h"
#include "Nodes/VerseCodeModelValue.h"
#include "Types/VerseCodeModelPath.h"
#include "VerseCodeModelInternal.h"

#include "uLang/Semantics/Expression.h"
#include "uLang/Semantics/SemanticClass.h"
#include "uLang/Semantics/SemanticEnumeration.h"
#include "uLang/Semantics/SemanticFunction.h"
#include "uLang/Semantics/SemanticProgram.h"
#include "uLang/Syntax/VstNode.h"
#include "uLang/Syntax/VstPrint.h"

namespace UE::VerseCodeModel
{

namespace Private
{

using FExprRef = TSharedRef<FVerseCodeModelExpr>;
using FExprPtr = TSharedPtr<FVerseCodeModelExpr>;
using FExprArray = ::TArray<FExprRef>;

/**
 * The expression the source spells, through the wrappers the analyser puts around it: the coercion to a declared type
 * (an Invoke_Type with no type of its own), and the `var` plumbing between a pointer and its value. An explicit
 * `type[x]` keeps its Invoke_Type: it has a TypeAst.
 */
static const uLang::CExpressionBase& GetAuthoredExpression(const uLang::CExpressionBase& Expression)
{
	using namespace uLang;

	switch (Expression.GetNodeType())
	{
	case EAstNodeType::Invoke_Type:
	{
		const CExprInvokeType& Invoke = static_cast<const CExprInvokeType&>(Expression);
		return Invoke._TypeAst.IsValid() ? Expression : GetAuthoredExpression(*Invoke._Argument);
	}
	case EAstNodeType::Invoke_NewPointer:
		return GetAuthoredExpression(*static_cast<const CExprNewPointer&>(Expression)._Value);
	case EAstNodeType::Invoke_ReferenceToValue:
	case EAstNodeType::Invoke_PointerToReference:
	case EAstNodeType::Invoke_Set:
	{
		const TSPtr<CExpressionBase>& Operand = static_cast<const CExprUnaryOp&>(Expression).Operand();
		return Operand.IsValid() ? GetAuthoredExpression(*Operand) : Expression;
	}
	default:
		return Expression;
	}
}

/**
 * The nearest syntax node that prints on its own: a Clause means nothing without its parent, an Operator token is only
 * part of its expression, an Interpolant only part of its string.
 */
static const Verse::Vst::Node* GetPrintableVst(const Verse::Vst::Node* Vst)
{
	while (Vst != nullptr
		&& (Vst->GetElementType() == Verse::Vst::NodeType::Clause
			|| Vst->GetElementType() == Verse::Vst::NodeType::Operator
			|| Vst->GetElementType() == Verse::Vst::NodeType::Interpolant))
	{
		Vst = Vst->GetParent();
	}

	return Vst;
}

/**
 * The class an archetype macro instantiates, as spelled: its name, then each clause before its body, `constant(float)`
 * of `constant(float){Value := 0.5}`. Empty when a clause before the body is not parenthesized.
 */
static FString GetArchetypeClassText(const Verse::Vst::Macro& MacroVst)
{
	using namespace Verse::Vst;

	FString Text = ToFString(Verse::PrettyPrintVst(MacroVst.GetName()->GetSharedSelf())).TrimStartAndEnd();
	for (int32 Index = 1; Index + 1 < MacroVst.GetChildCount(); ++Index)
	{
		const Node& ClauseVst = *MacroVst.GetChildren()[Index];
		if (ClauseVst.GetElementType() != NodeType::Clause || ClauseVst.As<Clause>().GetPunctuation() != Clause::EPunctuation::Parentheses)
		{
			return FString();
		}

		TArray<FString> Arguments;
		for (const TNodeRef<Node>& Argument : ClauseVst.GetChildren())
		{
			Arguments.Add(ToFString(Verse::PrettyPrintVst(Argument)).TrimStartAndEnd());
		}
		Text += TEXT("(") + FString::Join(Arguments, TEXT(", ")) + TEXT(")");
	}
	return Text;
}

/** The comment lines above a node, each without its `#`, one per line. */
static FString CommentText(const Verse::Vst::Node& Vst)
{
	TArray<FString> Lines;
	for (const Verse::Vst::TNodeRef<Verse::Vst::Node>& Comment : Vst.GetPrefixComments())
	{
		FString Line = ToFString(Verse::PrettyPrintVst(Comment)).TrimStartAndEnd();
		if (Line.StartsWith(TEXT("#")))
		{
			Line.RightChopInline(1);
			Line.TrimStartInline();
		}
		Lines.Add(MoveTemp(Line));
	}

	return FString::Join(Lines, TEXT("\n"));
}

/** The printer puts a node's prefix comments in front of it; the node keeps them apart, so they come off its text. */
static FString StripLeadingCommentLines(const FString& Text, int32 CommentNum)
{
	FString Result = Text;
	for (int32 Index = 0; Index < CommentNum; ++Index)
	{
		const FString Trimmed = Result.TrimStart();
		if (Trimmed.StartsWith(TEXT("<#")))
		{
			// A block comment is printed inline, in front of the statement.
			const int32 CommentEnd = Trimmed.Find(TEXT("#>"));
			if (CommentEnd == INDEX_NONE)
			{
				return FString();
			}

			Result = Trimmed.Mid(CommentEnd + 2);
			continue;
		}

		if (!Trimmed.StartsWith(TEXT("#")))
		{
			break;
		}

		int32 LineEnd = INDEX_NONE;
		if (!Trimmed.FindChar(TEXT('\n'), LineEnd))
		{
			return FString();
		}

		Result = Trimmed.Mid(LineEnd + 1);
	}

	return Result.TrimStartAndEnd();
}

/** Each statement's own text on its own line: a block's syntax node is a bare clause, which cannot print. */
static FString JoinStatements(const FVerseCodeModelBlockExpr& Block)
{
	TArray<FString> Lines;
	for (const TWeakPtr<const FVerseCodeModelExpr>& WeakStatement : Block.GetStatements())
	{
		const TSharedPtr<const FVerseCodeModelExpr> Statement = WeakStatement.Pin();
		if (!Statement->GetPrefixComment().IsEmpty())
		{
			TArray<FString> Comments;
			Statement->GetPrefixComment().ParseIntoArray(Comments, TEXT("\n"), /*bCullEmpty*/ false);
			for (const FString& Comment : Comments)
			{
				Lines.Add(TEXT("# ") + Comment);
			}
		}
		Lines.Add(Statement->GetSourceText());
	}

	return FString::Join(Lines, TEXT("\n"));
}

/** A block's text: its statements', or those under `let:` for a let, whose keyword no statement spells. */
static FString BlockText(const FVerseCodeModelBlockExpr& Block)
{
	return Block.IsLet() ? Block.ToVerseText() : JoinStatements(Block);
}

/** Gives Node the text and prefix comment of its syntax node, as the printer spells them. */
static void CaptureText(FVerseCodeModelExpr& Node, const Verse::Vst::Node& Vst)
{
	// A block's text is its statements', set when they were extracted; a Mutation is `set X`, whose identifier prints on its own.
	if (Node.GetNodeKind() == EVerseCodeModelNodeKind::Block)
	{
		return;
	}

	const Verse::Vst::Node* Printable = GetPrintableVst(&Vst);
	if (Printable != nullptr && Printable->GetElementType() == Verse::Vst::NodeType::Mutation && Printable->GetChildCount() == 1)
	{
		Printable = &*Printable->GetChildren()[0];
	}
	if (Printable == nullptr)
	{
		return;
	}

	const int32 CommentNum = Printable->GetPrefixComments().Num();
	FString Text = ToFString(Verse::PrettyPrintVstWithIndent(Printable->GetSharedSelf())).TrimStartAndEnd();
	Text = StripLeadingCommentLines(Text, CommentNum);
	// The printer indents nested lines by the node's zero-based column rounded down to blocks of four, plus the nesting.
	Text = DedentContinuationLines(Text, (Printable->Whence().BeginColumn() / 4) * 4);
	FExprBuilder::SetSourceText(Node, MoveTemp(Text));

	if (CommentNum > 0)
	{
		FExprBuilder::SetPrefixComment(Node, CommentText(*Printable));
	}
}

static FString GetIdentifierName(const uLang::CExprIdentifierBase& Identifier, const Verse::Vst::Node* Vst)
{
	using namespace uLang;

	switch (Identifier.GetNodeType())
	{
	case EAstNodeType::Identifier_Data:
		return ToFString(static_cast<const CExprIdentifierData&>(Identifier).GetName().AsString());
	case EAstNodeType::Identifier_Function:
		return ToFString(static_cast<const CExprIdentifierFunction&>(Identifier)._Function.AsNameCString());
	case EAstNodeType::Identifier_Unresolved:
		return ToFString(static_cast<const CExprIdentifierUnresolved&>(Identifier)._Symbol.AsString());
	case EAstNodeType::Identifier_OverloadedFunction:
		return ToFString(static_cast<const CExprIdentifierOverloadedFunction&>(Identifier)._Symbol.AsString());
	case EAstNodeType::Identifier_Self:
		return GetReservedSymbolText(EReservedSymbol::Self);
	case EAstNodeType::Literal_Enum:
	{
		const CEnumerator* Enumerator = static_cast<const CExprEnumLiteral&>(Identifier)._Enumerator;
		return Enumerator != nullptr ? ToFString(Enumerator->AsNameCString()) : FString();
	}
	default:
		break;
	}

	// A class, module or enumeration identifier: the source spells the name the way the program resolved it.
	if (Vst != nullptr && Vst->GetElementType() == Verse::Vst::NodeType::Identifier)
	{
		return ToFString(Vst->As<Verse::Vst::Identifier>().GetSourceText());
	}

	if (const CDefinition* Definition = Identifier.IdentifierDefinition())
	{
		return ToFString(Definition->AsNameCString());
	}

	return FString();
}

/** The definition a resolved identifier names, with its kind; an empty path and Unresolved for anything else. */
static UE::Core::FVersePath GetReferent(const uLang::CSemanticProgram& Program, const uLang::CExprIdentifierBase& Identifier, EVerseCodeModelReferentKind& OutKind)
{
	using namespace uLang;

	OutKind = EVerseCodeModelReferentKind::Unresolved;
	switch (Identifier.GetNodeType())
	{
	case EAstNodeType::Identifier_Data:
		OutKind = EVerseCodeModelReferentKind::Data;
		return GetVersePath(static_cast<const CExprIdentifierData&>(Identifier)._DataDefinition);
	case EAstNodeType::Identifier_Function:
		OutKind = EVerseCodeModelReferentKind::Function;
		return GetVersePath(static_cast<const CExprIdentifierFunction&>(Identifier)._Function);
	case EAstNodeType::Identifier_Class:
	{
		OutKind = EVerseCodeModelReferentKind::Class;
		const uLang::CClass* ResolvedClass = static_cast<const CExprIdentifierClass&>(Identifier).GetClass(Program);
		return ResolvedClass != nullptr ? GetClassVersePath(*ResolvedClass) : UE::Core::FVersePath();
	}
	case EAstNodeType::Identifier_Module:
	{
		OutKind = EVerseCodeModelReferentKind::Module;
		const CModule* Module = static_cast<const CExprIdentifierModule&>(Identifier).GetModule(Program);
		return Module != nullptr ? GetVersePath(*Module) : UE::Core::FVersePath();
	}
	case EAstNodeType::Identifier_Enum:
	{
		OutKind = EVerseCodeModelReferentKind::Enumeration;
		const CEnumeration* Enumeration = static_cast<const CExprEnumerationType&>(Identifier).GetEnumeration(Program);
		return Enumeration != nullptr ? GetVersePath(*Enumeration) : UE::Core::FVersePath();
	}
	case EAstNodeType::Literal_Enum:
	{
		OutKind = EVerseCodeModelReferentKind::Enumerator;
		const CEnumerator* Enumerator = static_cast<const CExprEnumLiteral&>(Identifier)._Enumerator;
		return Enumerator != nullptr ? GetVersePath(*Enumerator) : UE::Core::FVersePath();
	}
	case EAstNodeType::Identifier_Self:
		OutKind = EVerseCodeModelReferentKind::Self;
		return UE::Core::FVersePath();
	default:
		return UE::Core::FVersePath();
	}
}

static FString AssignmentOperatorText(Verse::Vst::Assignment::EOp Op)
{
	switch (Op)
	{
	case Verse::Vst::Assignment::EOp::addAssign: return TEXT("+=");
	case Verse::Vst::Assignment::EOp::subAssign: return TEXT("-=");
	case Verse::Vst::Assignment::EOp::mulAssign: return TEXT("*=");
	case Verse::Vst::Assignment::EOp::divAssign: return TEXT("/=");
	default: return TEXT("=");
	}
}

static FString ArithmeticOperatorText(uLang::CExprBinaryArithmetic::EOp Op)
{
	switch (Op)
	{
	case uLang::CExprBinaryArithmetic::EOp::Add: return TEXT("+");
	case uLang::CExprBinaryArithmetic::EOp::Sub: return TEXT("-");
	case uLang::CExprBinaryArithmetic::EOp::Mul: return TEXT("*");
	case uLang::CExprBinaryArithmetic::EOp::Div: return TEXT("/");
	default: return TEXT("?");
	}
}

static FString ComparisonOperatorText(Verse::Vst::BinaryOpCompare::op Op)
{
	switch (Op)
	{
	case Verse::Vst::BinaryOpCompare::op::lt: return TEXT("<");
	case Verse::Vst::BinaryOpCompare::op::lteq: return TEXT("<=");
	case Verse::Vst::BinaryOpCompare::op::gt: return TEXT(">");
	case Verse::Vst::BinaryOpCompare::op::gteq: return TEXT(">=");
	case Verse::Vst::BinaryOpCompare::op::noteq: return TEXT("<>");
	default: return TEXT("=");
	}
}

// -----------------------------------------------------------------------------------------------------
// From the compiled program: the semantic AST gives the structure and the referents, the syntax tree the text.
// -----------------------------------------------------------------------------------------------------

class FBodyExtractorImpl
{
public:
	explicit FBodyExtractorImpl(const uLang::CSemanticProgram& InProgram)
		: Program(InProgram)
	{
	}

	TSharedRef<FVerseCodeModelBlockExpr> ExtractRoot(const uLang::CExpressionBase& Body)
	{
		const uLang::CExpressionBase& Authored = GetAuthoredExpression(Body);
		if (Authored.GetNodeType() == uLang::EAstNodeType::Flow_CodeBlock && !IsCompoundAssignment(Authored))
		{
			return ExtractBlock(static_cast<const uLang::CExprCodeBlock&>(Authored), /*bFlattenTuples*/ false);
		}

		// `F():int = X * 2`: one expression standing for the whole body.
		FExprArray Statements;
		Statements.Add(Extract(Authored, nullptr));
		const TSharedRef<FVerseCodeModelBlockExpr> Block = FVerseCodeModelExpr::Make<FVerseCodeModelBlockExpr>(MoveTemp(Statements), EVerseCodeModelBlockForm::Inline);
		FExprBuilder::SetSourceText(*Block, Block->GetStatements()[0].Pin()->GetSourceText());
		return Block;
	}

	/** One expression on its own, as a field's initializer is: the same reading a body's expressions get. */
	FExprRef ExtractExpression(const uLang::CExpressionBase& Expression)
	{
		return Extract(Expression, nullptr);
	}

private:
	/**
	 * @param OuterVst	The syntax node of a wrapper that was looked through on the way here, which stands in when the
	 *					expression itself maps to none.
	 */
	FExprRef Extract(const uLang::CExpressionBase& Expression, const Verse::Vst::Node* OuterVst)
	{
		using namespace uLang;

		const CExpressionBase& Authored = GetAuthoredExpression(Expression);
		const Verse::Vst::Node* Vst = Authored.GetMappedVstNode();
		if (Vst == nullptr)
		{
			Vst = Expression.GetMappedVstNode() != nullptr ? Expression.GetMappedVstNode() : OuterVst;
		}

		FExprRef Node = ExtractAuthored(Authored, Vst);
		if (Vst != nullptr && Authored.GetNodeType() == EAstNodeType::Literal_Number)
		{
			// The analyser folds the sign of `-1` into the number and leaves it the syntax node of the digits, whose
			// text is another number's: the text is the signed node's when the sign is all it adds, and none otherwise.
			const CExprNumber& Number = static_cast<const CExprNumber&>(Authored);
			const Verse::Vst::Node* Signed = Vst->GetParent();
			if ((Number.IsFloat() ? Number.GetFloatValue() < 0 : Number.GetIntValue() < 0)
				&& Signed != nullptr && Signed->GetElementType() == Verse::Vst::NodeType::BinaryOpAddSub && Signed->GetChildCount() >= 2
				&& Signed->GetChildren()[0]->GetElementType() == Verse::Vst::NodeType::Operator && &*Signed->GetChildren()[1] == Vst)
			{
				Vst = Signed->GetChildCount() == 2 ? Signed : nullptr;
			}
		}
		if (Vst != nullptr)
		{
			CaptureText(*Node, *Vst);
		}

		return Node;
	}

	FExprRef ExtractAuthored(const uLang::CExpressionBase& Authored, const Verse::Vst::Node* Vst)
	{
		using namespace uLang;

		switch (Authored.GetNodeType())
		{
		case EAstNodeType::Flow_CodeBlock:
			if (IsCompoundAssignment(Authored))
			{
				if (FExprPtr Assignment = TryExtractCompoundAssignment(static_cast<const CExprCodeBlock&>(Authored), *Vst))
				{
					return Assignment.ToSharedRef();
				}

				// The analyser spelled one `set` as several statements of a shape not modeled (a property-changed hook, say):
				// its parts share the one syntax node, so the statement stays whole rather than printing each part as the line.
				return FVerseCodeModelExpr::Make<FVerseCodeModelOpaqueExpr>(ToFString(GetAstNodeTypeInfo(Authored.GetNodeType())._CppClassName));
			}
			return ExtractBlock(static_cast<const CExprCodeBlock&>(Authored), /*bFlattenTuples*/ false);

		case EAstNodeType::Flow_Let:
			return ExtractBlock(static_cast<const CExprCompoundBase&>(Authored), /*bFlattenTuples*/ false, EVerseCodeModelBlockForm::Let);

		case EAstNodeType::Flow_If:
		{
			const CExprIf& If = static_cast<const CExprIf&>(Authored);
			return FVerseCodeModelExpr::Make<FVerseCodeModelIfExpr>(
				ExtractBlock(*If.GetCondition(), /*bFlattenTuples*/ true),
				ExtractOptional(If.GetThenClause()),
				ExtractOptional(If.GetElseClause()));
		}

		case EAstNodeType::Flow_Loop:
		{
			const CExprLoop& Loop = static_cast<const CExprLoop&>(Authored);
			return FVerseCodeModelExpr::Make<FVerseCodeModelLoopExpr>(
				EVerseCodeModelLoopForm::Loop,
				FVerseCodeModelExpr::Make<FVerseCodeModelBlockExpr>(FExprArray()),
				ExtractOptional(Loop.Expr()));
		}

		case EAstNodeType::Flow_Iteration:
		case EAstNodeType::Flow_First:
		{
			const CExprIteration& Iteration = static_cast<const CExprIteration&>(Authored);
			return FVerseCodeModelExpr::Make<FVerseCodeModelLoopExpr>(
				Authored.GetNodeType() == EAstNodeType::Flow_First ? EVerseCodeModelLoopForm::First : EVerseCodeModelLoopForm::For,
				Iteration._Filters.IsValid() ? ExtractFilters(*Iteration._Filters) : FVerseCodeModelExpr::Make<FVerseCodeModelBlockExpr>(FExprArray()),
				ExtractOptional(Iteration._Body));
		}

		case EAstNodeType::Flow_Return:
			return FVerseCodeModelExpr::Make<FVerseCodeModelReturnExpr>(ExtractOptional(static_cast<const CExprReturn&>(Authored).Result()));

		case EAstNodeType::Definition:
		case EAstNodeType::Definition_Data:
			return ExtractDefinition(static_cast<const CExprDefinition&>(Authored));

		case EAstNodeType::Assignment:
		{
			const CExprAssignment& Assignment = static_cast<const CExprAssignment&>(Authored);
			return FVerseCodeModelExpr::Make<FVerseCodeModelAssignmentExpr>(
				AssignmentOperatorText(Assignment.Op()),
				Extract(*Assignment.Lhs(), Vst),
				Extract(*Assignment.Rhs(), nullptr));
		}

		case EAstNodeType::Invoke_Invocation:
		{
			const CExprInvocation& Call = static_cast<const CExprInvocation&>(Authored);
			if (Vst != nullptr && Vst->GetElementType() == Verse::Vst::NodeType::Assignment
				&& Call.GetArgument()->GetNodeType() == EAstNodeType::Invoke_MakeTuple
				&& static_cast<const CExprMakeTuple&>(*Call.GetArgument()).SubExprNum() == 2)
			{
				const CExprMakeTuple& Operands = static_cast<const CExprMakeTuple&>(*Call.GetArgument());
				return MakeAssignment(Vst->As<Verse::Vst::Assignment>(), *Operands.GetSubExprs()[0], *Operands.GetSubExprs()[1]);
			}

			if (!Call.GetCallee().IsValid())
			{
				break;
			}

			UE::Core::FVersePath CalleeVersePath;
			FString CalleeSignature;
			if (Call.GetCallee()->GetNodeType() == EAstNodeType::Identifier_Function)
			{
				const CFunction& CalleeFunction = static_cast<const CExprIdentifierFunction&>(*Call.GetCallee())._Function;
				CalleeVersePath = GetVersePath(CalleeFunction);
				CalleeSignature = GetFunctionSignature(CalleeFunction);
			}

			return FVerseCodeModelExpr::Make<FVerseCodeModelInvocationExpr>(
				Extract(*Call.GetCallee(), nullptr),
				ExtractElements(*Call.GetArgument()),
				Call._CallsiteBracketStyle == CExprInvocation::EBracketingStyle::SquareBrackets ? EVerseCodeModelBracketing::Square : EVerseCodeModelBracketing::Round,
				MoveTemp(CalleeVersePath),
				MoveTemp(CalleeSignature));
		}

		case EAstNodeType::Invoke_Comparison:
		{
			const CExprComparison& Comparison = static_cast<const CExprComparison&>(Authored);
			return FVerseCodeModelExpr::Make<FVerseCodeModelOperatorExpr>(
				ToFString(CExprComparison::OpAsCode(Comparison.Op())), ExtractElements(*Comparison.GetArgument()));
		}

		case EAstNodeType::Invoke_BinaryArithmetic:
		{
			const CExprBinaryArithmetic& Arithmetic = static_cast<const CExprBinaryArithmetic&>(Authored);
			return FVerseCodeModelExpr::Make<FVerseCodeModelOperatorExpr>(
				ArithmeticOperatorText(Arithmetic.Op()), ExtractElements(*Arithmetic.GetArgument()));
		}

		case EAstNodeType::Invoke_UnaryArithmetic:
			return FVerseCodeModelExpr::Make<FVerseCodeModelOperatorExpr>(
				TEXT("-"), ExtractElements(*static_cast<const CExprInvocation&>(Authored).GetArgument()));

		case EAstNodeType::Invoke_MakeRange:
		{
			const CExprMakeRange& Range = static_cast<const CExprMakeRange&>(Authored);
			FExprArray Operands;
			Operands.Add(Extract(*Range._Lhs, nullptr));
			Operands.Add(Extract(*Range._Rhs, nullptr));
			return FVerseCodeModelExpr::Make<FVerseCodeModelOperatorExpr>(TEXT(".."), MoveTemp(Operands));
		}

		case EAstNodeType::Invoke_QueryValue:
			return FVerseCodeModelExpr::Make<FVerseCodeModelOperatorExpr>(
				TEXT("?"), ExtractElements(*static_cast<const CExprInvocation&>(Authored).GetArgument()));

		case EAstNodeType::Invoke_ShortCircuitAnd:
		case EAstNodeType::Invoke_ShortCircuitOr:
		{
			const CExprBinaryOp& Binary = static_cast<const CExprBinaryOp&>(Authored);
			FExprArray Operands;
			if (Binary.Lhs().IsValid())
			{
				Operands.Add(Extract(*Binary.Lhs(), nullptr));
			}
			if (Binary.Rhs().IsValid())
			{
				Operands.Add(Extract(*Binary.Rhs(), nullptr));
			}
			return FVerseCodeModelExpr::Make<FVerseCodeModelOperatorExpr>(
				GetReservedSymbolText(Authored.GetNodeType() == EAstNodeType::Invoke_ShortCircuitAnd ? EReservedSymbol::And : EReservedSymbol::Or), MoveTemp(Operands));
		}

		case EAstNodeType::Invoke_LogicalNot:
		{
			const CExprUnaryOp& Unary = static_cast<const CExprUnaryOp&>(Authored);
			FExprArray Operands;
			if (Unary.Operand().IsValid())
			{
				Operands.Add(Extract(*Unary.Operand(), nullptr));
			}
			return FVerseCodeModelExpr::Make<FVerseCodeModelOperatorExpr>(TEXT("not"), MoveTemp(Operands));
		}

		case EAstNodeType::Invoke_ArchetypeInstantiation:
			return ExtractArchetype(static_cast<const CExprArchetypeInstantiation&>(Authored));

		case EAstNodeType::Invoke_MakeArray:
			return FVerseCodeModelExpr::Make<FVerseCodeModelArrayExpr>(ExtractSubExprs(static_cast<const CExprCompoundBase&>(Authored)));

		case EAstNodeType::Invoke_Type:
		{
			// Only an explicit `type[x]` or `type(x)` gets here: GetAuthoredExpression looked through the coercions.
			const CExprInvokeType& Invoke = static_cast<const CExprInvokeType&>(Authored);
			return FVerseCodeModelExpr::Make<FVerseCodeModelCastExpr>(
				Extract(*Invoke._TypeAst, nullptr), Extract(*Invoke._Argument, nullptr), Invoke._bIsFallible);
		}

		case EAstNodeType::Literal_Logic:
			return MakeLiteral(FVerseCodeModelValue::Make<FVerseCodeModelLogicValue>(static_cast<const CExprLogic&>(Authored)._Value));

		case EAstNodeType::Literal_Number:
		{
			const CExprNumber& Number = static_cast<const CExprNumber&>(Authored);
			return Number.IsFloat()
				? MakeLiteral(FVerseCodeModelValue::Make<FVerseCodeModelFloatValue>(static_cast<double>(Number.GetFloatValue())))
				: MakeLiteral(FVerseCodeModelValue::Make<FVerseCodeModelIntValue>(static_cast<int64>(Number.GetIntValue())));
		}

		case EAstNodeType::Literal_String:
			return MakeLiteral(FVerseCodeModelValue::Make<FVerseCodeModelStringValue>(ToFString(static_cast<const CExprString&>(Authored)._String)));

		default:
			break;
		}

		if (const CExprIdentifierBase* Identifier = Authored.AsIdentifierBase())
		{
			return ExtractIdentifier(*Identifier, Vst);
		}

		return FVerseCodeModelExpr::Make<FVerseCodeModelOpaqueExpr>(ToFString(GetAstNodeTypeInfo(Authored.GetNodeType())._CppClassName));
	}

	FExprPtr ExtractOptional(const uLang::TSPtr<uLang::CExpressionBase>& Expression)
	{
		return Expression.IsValid() ? Extract(*Expression, nullptr).ToSharedPtr() : nullptr;
	}

	/**
	 * The sub-expressions of a block as statements.
	 * @param bFlattenTuples	For a condition or filter block: `if (a, b, c)` puts its three conditions in one tuple, the `if:` line form puts them directly.
	 * @param Form	A `let` keeps its keyword in the block's text, where its parent writes it.
	 */
	TSharedRef<FVerseCodeModelBlockExpr> ExtractBlock(const uLang::CExprCompoundBase& Block, bool bFlattenTuples, EVerseCodeModelBlockForm Form = EVerseCodeModelBlockForm::Lines)
	{
		FExprArray Statements;
		for (const uLang::TSRef<uLang::CExpressionBase>& Sub : Block.GetSubExprs())
		{
			if (bFlattenTuples && Sub->GetNodeType() == uLang::EAstNodeType::Invoke_MakeTuple)
			{
				Statements.Append(ExtractElements(*Sub));
			}
			else
			{
				Statements.Add(Extract(*Sub, nullptr));
			}
		}

		const TSharedRef<FVerseCodeModelBlockExpr> Result = FVerseCodeModelExpr::Make<FVerseCodeModelBlockExpr>(MoveTemp(Statements), Form);
		FExprBuilder::SetSourceText(*Result, BlockText(*Result));
		return Result;
	}

	/** The filters of a `for` or a `first` as statements: `for (a, b)` puts its two filters in one tuple, the `for:` line form puts them directly. */
	TSharedRef<FVerseCodeModelBlockExpr> ExtractFilters(const uLang::CExprCompoundBase& Filters)
	{
		FExprArray Statements;
		for (const uLang::TSRef<uLang::CExpressionBase>& Sub : Filters.GetSubExprs())
		{
			if (Sub->GetNodeType() == uLang::EAstNodeType::Invoke_MakeTuple)
			{
				for (const uLang::TSRef<uLang::CExpressionBase>& Element : static_cast<const uLang::CExprCompoundBase&>(*Sub).GetSubExprs())
				{
					Statements.Add(ExtractFilter(*Element));
				}
			}
			else
			{
				Statements.Add(ExtractFilter(*Sub));
			}
		}

		const TSharedRef<FVerseCodeModelBlockExpr> Result = FVerseCodeModelExpr::Make<FVerseCodeModelBlockExpr>(MoveTemp(Statements));
		FExprBuilder::SetSourceText(*Result, BlockText(*Result));
		return Result;
	}

	/** One filter of a `for` or a `first`. A generator, `Name : Domain`, keeps what it iterates as an expression. */
	FExprRef ExtractFilter(const uLang::CExpressionBase& Filter)
	{
		using namespace uLang;

		const CExpressionBase& Authored = GetAuthoredExpression(Filter);
		const Verse::Vst::Node* Vst = Authored.GetMappedVstNode();
		if (Authored.GetNodeType() == EAstNodeType::Definition_Data && Vst != nullptr)
		{
			const CExprDefinition& Definition = static_cast<const CExprDefinition&>(Authored);
			if (Definition.ValueDomain().IsValid() && !Definition.Value().IsValid())
			{
				FExprRef Generator = ExtractDefinition(Definition, Extract(*Definition.ValueDomain(), nullptr));
				CaptureText(*Generator, *Vst);
				return Generator;
			}
		}
		return Extract(Filter, nullptr);
	}

	/** An argument list or an operand list: the elements of a tuple, or the one expression when it is not a tuple. */
	FExprArray ExtractElements(const uLang::CExpressionBase& Expression)
	{
		if (Expression.GetNodeType() == uLang::EAstNodeType::Invoke_MakeTuple)
		{
			return ExtractSubExprs(static_cast<const uLang::CExprCompoundBase&>(Expression));
		}

		FExprArray Elements;
		Elements.Add(Extract(Expression, nullptr));
		return Elements;
	}

	FExprArray ExtractSubExprs(const uLang::CExprCompoundBase& Compound)
	{
		FExprArray Elements;
		for (const uLang::TSRef<uLang::CExpressionBase>& Sub : Compound.GetSubExprs())
		{
			Elements.Add(Extract(*Sub, nullptr));
		}

		return Elements;
	}

	/** @param Domain	For a generator, what it iterates, which is where any other definition has its type. */
	FExprRef ExtractDefinition(const uLang::CExprDefinition& Definition, FExprPtr Domain = nullptr)
	{
		using namespace uLang;

		FName Name;
		bool bIsVar = false;
		if (const CExpressionBase* Element = Definition.Element().Get())
		{
			if (Element->GetNodeType() == EAstNodeType::Definition_Var)
			{
				bIsVar = true;
				Element = static_cast<const CExprUnaryOp&>(*Element).Operand().Get();
			}

			if (const CExprIdentifierBase* Identifier = Element != nullptr ? Element->AsIdentifierBase() : nullptr)
			{
				Name = FName(*GetIdentifierName(*Identifier, Element->GetMappedVstNode()));
			}
			else if (Element != nullptr && Element->GetMappedVstNode() != nullptr)
			{
				Name = FName(*ToFString(Verse::PrettyPrintVst(Element->GetMappedVstNode()->GetSharedSelf())).TrimStartAndEnd());
			}
		}

		FString DeclaredTypeText;
		if (const CExpressionBase* ValueDomain = Domain.IsValid() ? nullptr : Definition.ValueDomain().Get())
		{
			if (const Verse::Vst::Node* TypeVst = GetPrintableVst(ValueDomain->GetMappedVstNode()))
			{
				DeclaredTypeText = ToFString(Verse::PrettyPrintVst(TypeVst->GetSharedSelf())).TrimStartAndEnd();
			}
		}

		return FVerseCodeModelExpr::Make<FVerseCodeModelDefinitionExpr>(Name, bIsVar, MoveTemp(DeclaredTypeText), ExtractOptional(Definition.Value()), MoveTemp(Domain));
	}

	FExprRef ExtractArchetype(const uLang::CExprArchetypeInstantiation& Instantiation)
	{
		// The node holds only `Name := Value` arguments: a `let:` or `block:` clause among them would be dropped by the next edit's print.
		for (const uLang::TSRef<uLang::CExpressionBase>& Argument : Instantiation.Arguments())
		{
			if (Argument->GetNodeType() != uLang::EAstNodeType::Definition)
			{
				return FVerseCodeModelExpr::Make<FVerseCodeModelOpaqueExpr>(ToFString(GetAstNodeTypeInfo(Instantiation.GetNodeType())._CppClassName));
			}
		}

		const uLang::CClass* Class = Instantiation.GetClassOrInterface(Program);
		UE::Core::FVersePath TypeVersePath = Class != nullptr ? GetClassVersePath(*Class) : UE::Core::FVersePath();

		// The class of `constant(float){...}` maps to the whole instantiation, which would carry the arguments into the type text.
		FString TypeText;
		const Verse::Vst::Node* InstantiationVst = GetPrintableVst(Instantiation.GetMappedVstNode());
		if (InstantiationVst != nullptr && InstantiationVst->GetElementType() == Verse::Vst::NodeType::Macro)
		{
			TypeText = GetArchetypeClassText(InstantiationVst->As<Verse::Vst::Macro>());
		}
		if (TypeText.IsEmpty())
		{
			if (const Verse::Vst::Node* ClassVst = GetPrintableVst(Instantiation._ClassAst->GetMappedVstNode()))
			{
				TypeText = ToFString(Verse::PrettyPrintVst(ClassVst->GetSharedSelf())).TrimStartAndEnd();
			}
			else
			{
				TypeText = GetVersePathLeaf(TypeVersePath);
			}
		}

		TArray<FAstArchetypeArgument> AstArguments;
		GetArchetypeArguments(Instantiation, AstArguments);

		TArray<FVerseCodeModelArchetypeExpr::FArgument> Arguments;
		for (const FAstArchetypeArgument& AstArgument : AstArguments)
		{
			if (AstArgument.Value == nullptr)
			{
				continue;
			}

			Arguments.Add({ AstArgument.Name, Extract(*AstArgument.Value, nullptr) });
		}

		return FVerseCodeModelExpr::Make<FVerseCodeModelArchetypeExpr>(MoveTemp(TypeVersePath), MoveTemp(TypeText), MoveTemp(Arguments));
	}

	FExprRef ExtractIdentifier(const uLang::CExprIdentifierBase& Identifier, const Verse::Vst::Node* Vst)
	{
		using namespace uLang;

		FString Qualifier;
		if (Identifier.GetNodeType() == EAstNodeType::Identifier_Function && static_cast<const CExprIdentifierFunction&>(Identifier)._bSuperQualified)
		{
			Qualifier = GetReservedSymbolText(EReservedSymbol::Super);
		}
		else if (const CExpressionBase* QualifierExpr = Identifier.Qualifier().Get())
		{
			if (const CExprIdentifierBase* QualifierIdentifier = QualifierExpr->AsIdentifierBase())
			{
				Qualifier = GetIdentifierName(*QualifierIdentifier, QualifierExpr->GetMappedVstNode());
			}
		}

		EVerseCodeModelReferentKind ReferentKind = EVerseCodeModelReferentKind::Unresolved;
		UE::Core::FVersePath ReferentVersePath = GetReferent(Program, Identifier, ReferentKind);

		// A context the source did not spell is the analyser's: the temporary a compound assignment reads its class var
		// through. It has no text and names nothing the model knows, so the identifier reads as the bare name it was.
		const CExpressionBase* Context = Identifier.Context().Get();
		if (Context != nullptr && Context->GetMappedVstNode() == nullptr && Context->GetNodeType() == EAstNodeType::Identifier_Data)
		{
			Context = nullptr;
		}

		return FVerseCodeModelExpr::Make<FVerseCodeModelIdentifierExpr>(
			FName(*GetIdentifierName(Identifier, Vst)),
			Context != nullptr ? Extract(*Context, nullptr).ToSharedPtr() : nullptr,
			MoveTemp(Qualifier),
			MoveTemp(ReferentVersePath),
			ReferentKind);
	}

	static FExprRef MakeLiteral(TSharedRef<FVerseCodeModelValue> Value)
	{
		return FVerseCodeModelExpr::Make<FVerseCodeModelLiteralExpr>(MoveTemp(Value));
	}

	/** `set X += V`: the analyser's three-statement block, recognised by the one Assignment syntax node it maps to. */
	static bool IsCompoundAssignment(const uLang::CExpressionBase& Expression)
	{
		const Verse::Vst::Node* Vst = Expression.GetMappedVstNode();
		return Expression.GetNodeType() == uLang::EAstNodeType::Flow_CodeBlock
			&& Vst != nullptr
			&& Vst->GetElementType() == Verse::Vst::NodeType::Assignment;
	}

	/**
	 * The block holds a temporary pointing at the target, an operator call on it and the value, and the assignment
	 * back. Null when the shape is not that, in which case the block stays a block.
	 */
	FExprPtr TryExtractCompoundAssignment(const uLang::CExprCodeBlock& Block, const Verse::Vst::Node& Vst)
	{
		using namespace uLang;

		const CExprAssignment* Assignment = nullptr;
		const CExprInvocation* Operation = nullptr;
		for (const TSRef<CExpressionBase>& Sub : Block.GetSubExprs())
		{
			if (Sub->GetNodeType() == EAstNodeType::Assignment)
			{
				Assignment = &static_cast<const CExprAssignment&>(*Sub);
			}
			else if (Sub->GetNodeType() == EAstNodeType::Invoke_Invocation)
			{
				Operation = &static_cast<const CExprInvocation&>(*Sub);
			}
		}

		const CExprMakeTuple* Operands = Operation != nullptr && Operation->GetArgument()->GetNodeType() == EAstNodeType::Invoke_MakeTuple
			? &static_cast<const CExprMakeTuple&>(*Operation->GetArgument())
			: nullptr;
		if (Assignment == nullptr || Operands == nullptr || Operands->SubExprNum() != 2)
		{
			return nullptr;
		}

		return MakeAssignment(Vst.As<Verse::Vst::Assignment>(), *Assignment->Lhs(), *Operands->GetSubExprs()[1]);
	}

	/** `set Target op Value` from the parts the analyser left of it and the syntax node that spells it. */
	FExprRef MakeAssignment(const Verse::Vst::Assignment& AssignmentVst, const uLang::CExpressionBase& Target, const uLang::CExpressionBase& Value)
	{
		// The target's own syntax node is the `set X` mutation; its identifier is what the text should spell.
		const Verse::Vst::Node* TargetVst = &*AssignmentVst.GetOperandLeft();
		if (TargetVst->GetElementType() == Verse::Vst::NodeType::Mutation && TargetVst->GetChildCount() == 1)
		{
			TargetVst = &*TargetVst->GetChildren()[0];
		}

		return FVerseCodeModelExpr::Make<FVerseCodeModelAssignmentExpr>(
			AssignmentOperatorText(AssignmentVst.GetOperandRight()->GetTag<Verse::Vst::Assignment::EOp>()),
			Extract(Target, TargetVst),
			Extract(Value, &*AssignmentVst.GetOperandRight()));
	}

	const uLang::CSemanticProgram& Program;
};

// -----------------------------------------------------------------------------------------------------
// From syntax alone: the same kinds, read off the parser's tree. Nothing is resolved, so an identifier has no referent,
// a call no callee path, and `type[x]` is a call like any other. What a build would have told apart is left to the next.
// -----------------------------------------------------------------------------------------------------

/** Macros that are not an archetype instantiation: control forms, container literals and declarations, which the catalog has no kind for or reads otherwise. */
static bool IsReservedMacroName(const FString& Name)
{
	static const TCHAR* const Reserved[] = {
		TEXT("option"), TEXT("map"), TEXT("tuple"), TEXT("spawn"), TEXT("defer"), TEXT("branch"), TEXT("race"), TEXT("sync"), TEXT("let"),
		TEXT("rush"), TEXT("block"), TEXT("case"), TEXT("external"), TEXT("profile"), TEXT("class"), TEXT("struct"),
		TEXT("interface"), TEXT("enum"), TEXT("module"), TEXT("subtype"), TEXT("type"), TEXT("logic"), TEXT("generator"),
		TEXT("using"), TEXT("scoped"), TEXT("castable_subtype")
	};
	for (const TCHAR* Word : Reserved)
	{
		if (Name.Equals(Word, ESearchCase::CaseSensitive))
		{
			return true;
		}
	}
	return false;
}

class FVstBodyExtractor
{
public:
	TSharedRef<FVerseCodeModelBlockExpr> ExtractRoot(const Verse::Vst::Node& DeclarationVst)
	{
		using namespace Verse::Vst;

		const Node& Raw = *DeclarationVst.GetChildren()[1];
		if (Raw.GetElementType() == NodeType::Clause)
		{
			const Clause& BodyClause = Raw.As<Clause>();
			const bool bBlockForm = BodyClause.GetChildCount() != 1
				|| BodyClause.GetForm() == Clause::EForm::HasSemicolonOrNewline
				|| BodyClause.GetPunctuation() == Clause::EPunctuation::Indentation
				|| BodyClause.GetPunctuation() == Clause::EPunctuation::Braces;
			if (bBlockForm)
			{
				return ExtractClause(BodyClause, /*bFlattenCommas*/ false);
			}
		}

		// `F():int = X * 2`: one expression standing for the whole body.
		const Node& Inline = Raw.GetElementType() == NodeType::Clause ? *Raw.GetChildren()[0] : Raw;
		FExprArray Statements;
		Statements.Add(Extract(Inline));
		const TSharedRef<FVerseCodeModelBlockExpr> Block = FVerseCodeModelExpr::Make<FVerseCodeModelBlockExpr>(MoveTemp(Statements), EVerseCodeModelBlockForm::Inline);
		FExprBuilder::SetSourceText(*Block, Block->GetStatements()[0].Pin()->GetSourceText());
		return Block;
	}

	/** One expression in a value position, through the clauses the parser wraps it in. */
	FExprRef ExtractExpression(const Verse::Vst::Node& Vst)
	{
		return ExtractValue(Vst);
	}

private:
	FExprRef Extract(const Verse::Vst::Node& Vst)
	{
		FExprRef Node = ExtractNode(Vst);
		// A node built from parts spelled its own text; the rest read theirs off the syntax node.
		if (Node->GetSourceText().IsEmpty())
		{
			CaptureText(*Node, Vst);
		}
		return Node;
	}

	/** An expression in a value position, through the one-child clauses the parser may wrap it in. */
	FExprRef ExtractValue(const Verse::Vst::Node& Vst)
	{
		const Verse::Vst::Node* Inner = &Vst;
		while (Inner->GetElementType() == Verse::Vst::NodeType::Clause && Inner->GetChildCount() == 1)
		{
			Inner = &*Inner->GetChildren()[0];
		}
		return Extract(*Inner);
	}

	FExprRef ExtractNode(const Verse::Vst::Node& Vst)
	{
		using namespace Verse::Vst;

		switch (Vst.GetElementType())
		{
		case NodeType::Clause:
			return ExtractClause(Vst.As<Clause>(), /*bFlattenCommas*/ false);

		case NodeType::Parens:
			return Vst.GetChildCount() == 1 ? ExtractValue(*Vst.GetChildren()[0]) : MakeOpaque(Vst);

		case NodeType::FlowIf:
			return ExtractIf(Vst);

		case NodeType::Macro:
			return ExtractMacro(Vst.As<Macro>());

		case NodeType::Control:
			if (Vst.As<Control>()._Keyword == Control::EKeyword::Return)
			{
				return FVerseCodeModelExpr::Make<FVerseCodeModelReturnExpr>(Vst.GetChildCount() > 0 ? ExtractValue(*Vst.GetChildren()[0]).ToSharedPtr() : nullptr);
			}
			return MakeOpaque(Vst);

		case NodeType::Definition:
			return ExtractDefinition(Vst.As<Definition>());

		case NodeType::TypeSpec:
			return ExtractTypeSpec(Vst, /*bIsVar*/ false, nullptr);

		case NodeType::Assignment:
		{
			const Assignment& AssignmentVst = Vst.As<Assignment>();
			const Node* TargetVst = &*AssignmentVst.GetOperandLeft();
			if (TargetVst->GetElementType() == NodeType::Mutation && TargetVst->GetChildCount() == 1)
			{
				TargetVst = &*TargetVst->GetChildren()[0];
			}
			return FVerseCodeModelExpr::Make<FVerseCodeModelAssignmentExpr>(
				AssignmentOperatorText(AssignmentVst.GetOperandRight()->GetTag<Assignment::EOp>()),
				ExtractValue(*TargetVst),
				ExtractValue(*AssignmentVst.GetOperandRight()));
		}

		case NodeType::PrePostCall:
			return ExtractCallChain(Vst.As<PrePostCall>());

		case NodeType::Identifier:
			return ExtractIdentifier(Vst.As<Identifier>(), nullptr);

		case NodeType::IntLiteral:
		{
			// Decimal unless spelled hexadecimal: a leading zero is not octal to the analyser.
			const FString Text = ToFString(Vst.As<IntLiteral>().GetSourceText());
			const bool bHexadecimal = Text.StartsWith(TEXT("0x")) || Text.StartsWith(TEXT("0X"));
			// Read as a magnitude: `-9223372036854775808` is 2^63 under a sign, which a signed read clamps before the fold negates it.
			return MakeLiteral(FVerseCodeModelValue::Make<FVerseCodeModelIntValue>(static_cast<int64>(FCString::Strtoui64(*Text, nullptr, bHexadecimal ? 16 : 10))));
		}

		case NodeType::FloatLiteral:
			return MakeLiteral(FVerseCodeModelValue::Make<FVerseCodeModelFloatValue>(FCString::Atod(*ToFString(Vst.As<FloatLiteral>().GetSourceText()))));

		case NodeType::StringLiteral:
			// The parser keeps the content between the quotes as spelled, escapes included; the analyser decodes them and
			// this path does not, so a string read from text is its spelling.
			return MakeLiteral(FVerseCodeModelValue::Make<FVerseCodeModelStringValue>(ToFString(Vst.As<StringLiteral>().GetSourceText())));

		case NodeType::BinaryOpCompare:
		{
			const BinaryOpCompare& Compare = Vst.As<BinaryOpCompare>();
			FExprArray Operands;
			Operands.Add(ExtractValue(*Compare.GetOperandLeft()));
			Operands.Add(ExtractValue(*Compare.GetOperandRight()));
			return FVerseCodeModelExpr::Make<FVerseCodeModelOperatorExpr>(ComparisonOperatorText(Compare.GetOp()), MoveTemp(Operands));
		}

		case NodeType::BinaryOpAddSub:
		case NodeType::BinaryOpMulDivInfix:
			return ExtractOperatorChain(Vst, FString());

		case NodeType::BinaryOpLogicalAnd:
			return ExtractOperatorChain(Vst, GetReservedSymbolText(uLang::EReservedSymbol::And));

		case NodeType::BinaryOpLogicalOr:
			return ExtractOperatorChain(Vst, GetReservedSymbolText(uLang::EReservedSymbol::Or));

		case NodeType::BinaryOpRange:
			return ExtractOperatorChain(Vst, TEXT(".."));

		case NodeType::PrefixOpLogicalNot:
		{
			FExprArray Operands;
			if (Vst.GetChildCount() > 0)
			{
				Operands.Add(ExtractValue(*Vst.GetChildren()[Vst.GetChildCount() - 1]));
			}
			return FVerseCodeModelExpr::Make<FVerseCodeModelOperatorExpr>(TEXT("not"), MoveTemp(Operands));
		}

		default:
			return MakeOpaque(Vst);
		}
	}

	static FExprRef MakeOpaque(const Verse::Vst::Node& Vst)
	{
		return FVerseCodeModelExpr::Make<FVerseCodeModelOpaqueExpr>(ToFString(reinterpret_cast<const char*>(Vst.GetElementName())));
	}

	static FExprRef MakeLiteral(TSharedRef<FVerseCodeModelValue> Value)
	{
		return FVerseCodeModelExpr::Make<FVerseCodeModelLiteralExpr>(MoveTemp(Value));
	}

	/** Gives a node built from parts the text those parts spell, since no one syntax node is its own. */
	static FExprRef WithSpelledText(FExprRef Node)
	{
		FExprBuilder::SetSourceText(*Node, Node->ToVerseText());
		return Node;
	}

	/**
	 * The children of a clause as statements.
	 * @param bFlattenCommas	For a condition or filter clause: `if (a, b)` groups its conditions under one node.
	 * @param Form				A `let` keeps its keyword in the block's text, where its parent writes it.
	 */
	TSharedRef<FVerseCodeModelBlockExpr> ExtractClause(const Verse::Vst::Node& ClauseVst, bool bFlattenCommas, EVerseCodeModelBlockForm Form = EVerseCodeModelBlockForm::Lines)
	{
		FExprArray Statements;
		AppendElements(ClauseVst, bFlattenCommas, Statements);

		const TSharedRef<FVerseCodeModelBlockExpr> Result = FVerseCodeModelExpr::Make<FVerseCodeModelBlockExpr>(MoveTemp(Statements), Form);
		FExprBuilder::SetSourceText(*Result, BlockText(*Result));
		return Result;
	}

	/** The children of a list node, each as a node, looking through the Commas and Parens the parser groups them with. */
	void AppendElements(const Verse::Vst::Node& ListVst, bool bFlattenGroups, FExprArray& OutElements)
	{
		using namespace Verse::Vst;

		for (const TNodeRef<Node>& Child : ListVst.GetChildren())
		{
			if (bFlattenGroups && (Child->GetElementType() == NodeType::Commas || Child->GetElementType() == NodeType::Parens))
			{
				AppendElements(*Child, bFlattenGroups, OutElements);
			}
			else
			{
				OutElements.Add(ExtractValue(*Child));
			}
		}
	}

	/** The filters of a `for` or a `first` as statements. */
	TSharedRef<FVerseCodeModelBlockExpr> ExtractFilters(const Verse::Vst::Node& ClauseVst)
	{
		FExprArray Statements;
		AppendFilters(ClauseVst, Statements);

		const TSharedRef<FVerseCodeModelBlockExpr> Result = FVerseCodeModelExpr::Make<FVerseCodeModelBlockExpr>(MoveTemp(Statements));
		FExprBuilder::SetSourceText(*Result, BlockText(*Result));
		return Result;
	}

	/** AppendElements for filters. A generator, `Name : Domain`, keeps what it iterates as an expression. */
	void AppendFilters(const Verse::Vst::Node& ListVst, FExprArray& OutFilters)
	{
		using namespace Verse::Vst;

		for (const TNodeRef<Node>& Child : ListVst.GetChildren())
		{
			if (Child->GetElementType() == NodeType::Commas || Child->GetElementType() == NodeType::Parens)
			{
				AppendFilters(*Child, OutFilters);
			}
			else if (Child->GetElementType() == NodeType::TypeSpec && Child->GetChildCount() == 2 && Child->GetChildren()[0]->GetElementType() == NodeType::Identifier)
			{
				FExprRef Generator = FVerseCodeModelExpr::Make<FVerseCodeModelDefinitionExpr>(
					FName(*ToFString(Child->GetChildren()[0]->As<Identifier>().GetSourceText())), /*bIsVar*/ false, FString(), nullptr, ExtractValue(*Child->GetChildren()[1]).ToSharedPtr());
				CaptureText(*Generator, *Child);
				OutFilters.Add(MoveTemp(Generator));
			}
			else
			{
				OutFilters.Add(ExtractValue(*Child));
			}
		}
	}

	FExprRef ExtractIf(const Verse::Vst::Node& IfVst)
	{
		using namespace Verse::Vst;

		struct FBranch
		{
			const Node* Condition = nullptr;
			const Node* Then = nullptr;
		};
		TArray<FBranch> Branches;
		const Node* ElseVst = nullptr;
		for (const TNodeRef<Node>& Child : IfVst.GetChildren())
		{
			switch (Child->GetTag<FlowIf::ClauseTag>())
			{
			case FlowIf::ClauseTag::condition:
				Branches.Add(FBranch{ &*Child, nullptr });
				break;
			case FlowIf::ClauseTag::then_body:
				if (Branches.IsEmpty() || Branches.Last().Then != nullptr)
				{
					Branches.Add(FBranch());
				}
				Branches.Last().Then = &*Child;
				break;
			case FlowIf::ClauseTag::else_body:
				ElseVst = &*Child;
				break;
			default:
				break;
			}
		}

		if (Branches.IsEmpty())
		{
			return MakeOpaque(IfVst);
		}

		// `else if` chains are several condition/then pairs under one node; the model nests them, as the analyser does.
		FExprPtr Else = ElseVst != nullptr ? Extract(*ElseVst).ToSharedPtr() : nullptr;
		for (int32 Index = Branches.Num() - 1; Index >= 0; --Index)
		{
			FExprRef If = FVerseCodeModelExpr::Make<FVerseCodeModelIfExpr>(
				Branches[Index].Condition != nullptr ? ExtractClause(*Branches[Index].Condition, /*bFlattenCommas*/ true) : FVerseCodeModelExpr::Make<FVerseCodeModelBlockExpr>(FExprArray()),
				Branches[Index].Then != nullptr ? Extract(*Branches[Index].Then).ToSharedPtr() : nullptr,
				Else);
			Else = Index > 0 ? WithSpelledText(If).ToSharedPtr() : If.ToSharedPtr();
		}

		return Else.ToSharedRef();
	}

	FExprRef ExtractMacro(const Verse::Vst::Macro& MacroVst)
	{
		using namespace Verse::Vst;

		const Node& NameVst = *MacroVst.GetName();
		const int32 ClauseNum = MacroVst.GetChildCount() - 1;
		const FString Name = NameVst.GetElementType() == NodeType::Identifier
			? ToFString(NameVst.As<Identifier>().GetSourceText())
			: ToFString(Verse::PrettyPrintVst(NameVst.GetSharedSelf())).TrimStartAndEnd();

		if (Name == TEXT("for") || Name == TEXT("first"))
		{
			return FVerseCodeModelExpr::Make<FVerseCodeModelLoopExpr>(
				Name == TEXT("first") ? EVerseCodeModelLoopForm::First : EVerseCodeModelLoopForm::For,
				ClauseNum > 0 ? ExtractFilters(*MacroVst.GetClause(0)) : FVerseCodeModelExpr::Make<FVerseCodeModelBlockExpr>(FExprArray()),
				ClauseNum > 1 ? Extract(*MacroVst.GetClause(1)).ToSharedPtr() : nullptr);
		}
		if (Name == TEXT("let"))
		{
			return ClauseNum > 0
				? ExtractClause(*MacroVst.GetClause(0), /*bFlattenCommas*/ false, EVerseCodeModelBlockForm::Let)
				: FVerseCodeModelExpr::Make<FVerseCodeModelBlockExpr>(FExprArray(), EVerseCodeModelBlockForm::Let);
		}
		if (Name == TEXT("loop"))
		{
			return FVerseCodeModelExpr::Make<FVerseCodeModelLoopExpr>(
				EVerseCodeModelLoopForm::Loop,
				FVerseCodeModelExpr::Make<FVerseCodeModelBlockExpr>(FExprArray()),
				ClauseNum > 0 ? Extract(*MacroVst.GetClause(0)).ToSharedPtr() : nullptr);
		}
		if (Name == TEXT("array"))
		{
			FExprArray Elements;
			if (ClauseNum > 0)
			{
				AppendElements(*MacroVst.GetClause(0), /*bFlattenGroups*/ true, Elements);
			}
			return FVerseCodeModelExpr::Make<FVerseCodeModelArrayExpr>(MoveTemp(Elements));
		}
		if (ClauseNum < 1 || IsReservedMacroName(Name))
		{
			return MakeOpaque(MacroVst);
		}

		FString TypeText = Name;
		if (ClauseNum > 1)
		{
			TypeText = GetArchetypeClassText(MacroVst);
			if (TypeText.IsEmpty())
			{
				return MakeOpaque(MacroVst);
			}
		}

		// `type{Name := Value}`: every child a definition, or none.
		TArray<FVerseCodeModelArchetypeExpr::FArgument> Arguments;
		for (const TNodeRef<Node>& Child : MacroVst.GetClause(ClauseNum - 1)->GetChildren())
		{
			if (Child->GetElementType() != NodeType::Definition)
			{
				return MakeOpaque(MacroVst);
			}

			const Definition& Argument = Child->As<Definition>();
			const Node* ArgumentName = &*Argument.GetOperandLeft();
			if (ArgumentName->GetElementType() != NodeType::Identifier)
			{
				return MakeOpaque(MacroVst);
			}

			Arguments.Add({ FName(*ToFString(ArgumentName->As<Identifier>().GetSourceText())), ExtractValue(*Argument.GetOperandRight()) });
		}

		return FVerseCodeModelExpr::Make<FVerseCodeModelArchetypeExpr>(UE::Core::FVersePath(), MoveTemp(TypeText), MoveTemp(Arguments));
	}

	FExprRef ExtractDefinition(const Verse::Vst::Definition& DefinitionVst)
	{
		using namespace Verse::Vst;

		const Node* Lhs = &*DefinitionVst.GetOperandLeft();
		bool bIsVar = false;
		if (Lhs->GetElementType() == NodeType::Mutation && Lhs->GetChildCount() == 1)
		{
			bIsVar = Lhs->As<Mutation>()._Keyword == Mutation::EKeyword::Var;
			Lhs = &*Lhs->GetChildren()[0];
		}

		if (Lhs->GetElementType() == NodeType::TypeSpec)
		{
			return ExtractTypeSpec(*Lhs, bIsVar, &*DefinitionVst.GetOperandRight());
		}
		if (Lhs->GetElementType() == NodeType::Identifier)
		{
			return FVerseCodeModelExpr::Make<FVerseCodeModelDefinitionExpr>(
				FName(*ToFString(Lhs->As<Identifier>().GetSourceText())), bIsVar, FString(), ExtractValue(*DefinitionVst.GetOperandRight()).ToSharedPtr());
		}

		return MakeOpaque(DefinitionVst);
	}

	/** `Name:type`, with the value a definition gives it when there is one. */
	FExprRef ExtractTypeSpec(const Verse::Vst::Node& TypeSpecVst, bool bIsVar, const Verse::Vst::Node* ValueVst)
	{
		using namespace Verse::Vst;

		if (TypeSpecVst.GetChildCount() < 2)
		{
			return MakeOpaque(TypeSpecVst);
		}

		const Node* NameVst = &*TypeSpecVst.GetChildren()[0];
		if (NameVst->GetElementType() == NodeType::Mutation && NameVst->GetChildCount() == 1)
		{
			bIsVar = bIsVar || NameVst->As<Mutation>()._Keyword == Mutation::EKeyword::Var;
			NameVst = &*NameVst->GetChildren()[0];
		}
		if (NameVst->GetElementType() != NodeType::Identifier)
		{
			return MakeOpaque(TypeSpecVst);
		}

		return FVerseCodeModelExpr::Make<FVerseCodeModelDefinitionExpr>(
			FName(*ToFString(NameVst->As<Identifier>().GetSourceText())),
			bIsVar,
			ToFString(Verse::PrettyPrintVst(TypeSpecVst.GetChildren()[1])).TrimStartAndEnd(),
			ValueVst != nullptr ? ExtractValue(*ValueVst).ToSharedPtr() : nullptr);
	}

	FExprRef ExtractIdentifier(const Verse::Vst::Identifier& IdentifierVst, FExprPtr Context)
	{
		using namespace Verse::Vst;

		const FString Name = ToFString(IdentifierVst.GetSourceText());
		if (!Context.IsValid() && !IdentifierVst.IsQualified())
		{
			if (Name == TEXT("true"))
			{
				return MakeLiteral(FVerseCodeModelValue::Make<FVerseCodeModelLogicValue>(true));
			}
			if (Name == TEXT("false"))
			{
				return MakeLiteral(FVerseCodeModelValue::Make<FVerseCodeModelLogicValue>(false));
			}
		}

		FString Qualifier;
		if (IdentifierVst.IsQualified())
		{
			const Node& Qualification = *IdentifierVst.GetQualification();
			const Node* QualifierVst = Qualification.GetElementType() == NodeType::Identifier ? &Qualification : FindFirstIdentifier(Qualification);
			Qualifier = QualifierVst != nullptr
				? ToFString(QualifierVst->As<Identifier>().GetSourceText())
				: ToFString(Verse::PrettyPrintVst(Qualification.GetSharedSelf())).TrimStartAndEnd();
		}

		return FVerseCodeModelExpr::Make<FVerseCodeModelIdentifierExpr>(FName(*Name), MoveTemp(Context), MoveTemp(Qualifier));
	}

	static const Verse::Vst::Node* FindFirstIdentifier(const Verse::Vst::Node& Vst)
	{
		for (const Verse::Vst::TNodeRef<Verse::Vst::Node>& Child : Vst.GetChildren())
		{
			if (Child->GetElementType() == Verse::Vst::NodeType::Identifier)
			{
				return &*Child;
			}
			if (const Verse::Vst::Node* Found = FindFirstIdentifier(*Child))
			{
				return Found;
			}
		}
		return nullptr;
	}

	/**
	 * `A.B(X).C[Y]?` folds left to right: a dotted name reads through what came before it, an argument list calls it,
	 * `?` and `^` apply to it. Every node but the last spells its own text from its parts, the last reads the whole.
	 */
	FExprRef ExtractCallChain(const Verse::Vst::PrePostCall& ChainVst)
	{
		using namespace Verse::Vst;

		FExprPtr Current;
		bool bQueryPending = false;
		for (const TNodeRef<Node>& Child : ChainVst.GetChildren())
		{
			if (Current.IsValid() && Current->GetSourceText().IsEmpty())
			{
				WithSpelledText(Current.ToSharedRef());
			}

			switch (Child->GetTag<PrePostCall::Op>())
			{
			case PrePostCall::Op::Expression:
				if (Current.IsValid())
				{
					return MakeOpaque(ChainVst);
				}
				Current = ExtractValue(*Child);
				if (bQueryPending)
				{
					FExprArray Operands;
					Operands.Add(Current.ToSharedRef());
					Current = FVerseCodeModelExpr::Make<FVerseCodeModelOperatorExpr>(TEXT("?"), MoveTemp(Operands));
					bQueryPending = false;
				}
				break;

			case PrePostCall::Op::DotIdentifier:
				if (!Current.IsValid() || Child->GetElementType() != NodeType::Identifier)
				{
					return MakeOpaque(ChainVst);
				}
				Current = ExtractIdentifier(Child->As<Identifier>(), Current);
				break;

			case PrePostCall::Op::SureCall:
			case PrePostCall::Op::FailCall:
			{
				if (!Current.IsValid())
				{
					return MakeOpaque(ChainVst);
				}
				FExprArray Arguments;
				AppendElements(*Child, /*bFlattenGroups*/ true, Arguments);
				Current = FVerseCodeModelExpr::Make<FVerseCodeModelInvocationExpr>(
					Current.ToSharedRef(), MoveTemp(Arguments),
					Child->GetTag<PrePostCall::Op>() == PrePostCall::Op::FailCall ? EVerseCodeModelBracketing::Square : EVerseCodeModelBracketing::Round);
				break;
			}

			case PrePostCall::Op::Option:
				if (Current.IsValid())
				{
					FExprArray Operands;
					Operands.Add(Current.ToSharedRef());
					Current = FVerseCodeModelExpr::Make<FVerseCodeModelOperatorExpr>(TEXT("?"), MoveTemp(Operands));
				}
				else
				{
					bQueryPending = true;
				}
				break;

			case PrePostCall::Op::Pointer:
			{
				if (!Current.IsValid())
				{
					return MakeOpaque(ChainVst);
				}
				FExprArray Operands;
				Operands.Add(Current.ToSharedRef());
				Current = FVerseCodeModelExpr::Make<FVerseCodeModelOperatorExpr>(TEXT("^"), MoveTemp(Operands));
				break;
			}

			default:
				return MakeOpaque(ChainVst);
			}
		}

		if (!Current.IsValid())
		{
			return MakeOpaque(ChainVst);
		}

		// The last node spells the whole chain: its own text is cleared so the capture reads the syntax node.
		FExprBuilder::SetSourceText(*Current, FString());
		return Current.ToSharedRef();
	}

	/** `-1` as the analyser reads it: the sign folded into the number rather than applied to it. Null for any other operand. */
	static FExprPtr FoldSignedLiteral(const FString& Operator, const FVerseCodeModelExpr& Operand)
	{
		if (Operator != TEXT("-") && Operator != TEXT("+"))
		{
			return nullptr;
		}
		const FVerseCodeModelLiteralExpr* Literal = CastNode<FVerseCodeModelLiteralExpr>(&Operand);
		const TSharedPtr<const FVerseCodeModelValue> Value = Literal != nullptr ? Literal->GetValue().Pin() : nullptr;
		const bool bNegate = Operator == TEXT("-");
		if (const FVerseCodeModelIntValue* Int = CastNode<FVerseCodeModelIntValue>(Value.Get()))
		{
			// Negated unsigned, so that 2^63 read as the lowest int comes back as itself rather than overflowing.
			return MakeLiteral(FVerseCodeModelValue::Make<FVerseCodeModelIntValue>(bNegate ? static_cast<int64>(0u - static_cast<uint64>(Int->GetValue())) : Int->GetValue()));
		}
		if (const FVerseCodeModelFloatValue* Float = CastNode<FVerseCodeModelFloatValue>(Value.Get()))
		{
			return MakeLiteral(FVerseCodeModelValue::Make<FVerseCodeModelFloatValue>(bNegate ? -Float->GetValue() : Float->GetValue()));
		}
		return nullptr;
	}

	/**
	 * `A + B - C` is one node with operands and operator tokens interleaved; it folds left to right into nested
	 * operator nodes, as the analyser builds them. A leading token is a unary operator, except on a number, where
	 * the analyser folds the sign into the literal.
	 */
	FExprRef ExtractOperatorChain(const Verse::Vst::Node& ChainVst, const FString& DefaultOperator)
	{
		using namespace Verse::Vst;

		FExprPtr Current;
		FString PendingOperator;
		bool bOperatorSeen = false;
		for (const TNodeRef<Node>& Child : ChainVst.GetChildren())
		{
			if (Child->GetElementType() == NodeType::Operator)
			{
				PendingOperator = ToFString(Child->As<Operator>().GetSourceText()).TrimStartAndEnd();
				bOperatorSeen = true;
				continue;
			}

			FExprRef Operand = ExtractValue(*Child);
			if (!Current.IsValid())
			{
				if (bOperatorSeen)
				{
					Current = FoldSignedLiteral(PendingOperator, *Operand);
					if (!Current.IsValid())
					{
						FExprArray Operands;
						Operands.Add(MoveTemp(Operand));
						Current = FVerseCodeModelExpr::Make<FVerseCodeModelOperatorExpr>(PendingOperator, MoveTemp(Operands));
					}
				}
				else
				{
					Current = Operand;
				}
			}
			else
			{
				if (Current->GetSourceText().IsEmpty())
				{
					WithSpelledText(Current.ToSharedRef());
				}
				FExprArray Operands;
				Operands.Add(Current.ToSharedRef());
				Operands.Add(Operand);
				Current = FVerseCodeModelExpr::Make<FVerseCodeModelOperatorExpr>(bOperatorSeen ? PendingOperator : DefaultOperator, MoveTemp(Operands));
			}
			bOperatorSeen = false;
			PendingOperator.Reset();
		}

		if (!Current.IsValid())
		{
			return MakeOpaque(ChainVst);
		}

		FExprBuilder::SetSourceText(*Current, FString());
		return Current.ToSharedRef();
	}
};

} // namespace Private

TSharedPtr<FVerseCodeModelBlockExpr> FBodyExtractor::ExtractBody(const uLang::CSemanticProgram& Program, const uLang::CFunction& Function)
{
	const uLang::CExprFunctionDefinition* Definition = Function.GetAstNode();
	const uLang::TSPtr<uLang::CExpressionBase> Body = Definition != nullptr ? Definition->Value() : nullptr;
	if (!Body.IsValid() || Function.IsNative())
	{
		return nullptr;
	}

	Private::FBodyExtractorImpl Extractor(Program);
	return Extractor.ExtractRoot(*Body);
}

TSharedPtr<FVerseCodeModelBlockExpr> FBodyExtractor::ExtractBodyVst(const Verse::Vst::Node& DeclarationVst)
{
	if (Private::GetFunctionBodyVst(DeclarationVst) == nullptr)
	{
		return nullptr;
	}

	Private::FVstBodyExtractor Extractor;
	return Extractor.ExtractRoot(DeclarationVst);
}

TSharedPtr<FVerseCodeModelBlockExpr> FBodyExtractor::ExtractBlockClauseBodyVst(const Verse::Vst::Node& BlockClauseVst)
{
	if (!Private::IsBlockClauseVst(BlockClauseVst))
	{
		return nullptr;
	}

	// The clause is the macro's second child, where a function declaration has its body.
	Private::FVstBodyExtractor Extractor;
	return Extractor.ExtractRoot(BlockClauseVst);
}

/** Text with OldName and NewName read as one word, so that two texts compare equal when a rename is all that tells them apart. */
static FString ReadRenameAsOneWord(const FString& Text, const FString& OldName, const FString& NewName)
{
	static const FString Word(TEXT("renamed"));
	FString Result = Text;
	Private::ReplaceIdentifier(Result, OldName, Word);
	Private::ReplaceIdentifier(Result, NewName, Word);
	return Result;
}

static void GatherChildExprs(FVerseCodeModelExpr& Expr, TArray<FVerseCodeModelExpr*>& OutChildren)
{
	TArray<FVerseCodeModelNode*> Children;
	Expr.GetChildNodes(Children);
	for (FVerseCodeModelNode* Child : Children)
	{
		// A Literal's child is the value it wraps, which no rename reaches.
		if (FVerseCodeModelExpr* ChildExpr = CastNode<FVerseCodeModelExpr>(Child))
		{
			OutChildren.Add(ChildExpr);
		}
	}
}

void FExprBuilder::AdoptSpelling(
	FVerseCodeModelExpr& Target,
	const FVerseCodeModelExpr* Respelled,
	const TMap<UE::Core::FVersePath, UE::Core::FVersePath>& RenamedPaths,
	const FString& OldName,
	const FString& NewName)
{
	if (Respelled != nullptr && Respelled->GetNodeKind() != Target.GetNodeKind())
	{
		Respelled = nullptr;
	}

	if (FVerseCodeModelIdentifierExpr* Identifier = CastNode<FVerseCodeModelIdentifierExpr>(&Target))
	{
		const UE::Core::FVersePath* NewVersePath = RenamedPaths.Find(Identifier->ReferentVersePath);
		const bool bSpellsOldName = Identifier->Name.ToString().Equals(OldName, ESearchCase::CaseSensitive);
		const bool bRespelled = Respelled != nullptr
			? static_cast<const FVerseCodeModelIdentifierExpr*>(Respelled)->Name.ToString().Equals(NewName, ESearchCase::CaseSensitive)
			: NewVersePath != nullptr;
		if (bSpellsOldName && bRespelled)
		{
			Identifier->Name = FName(*NewName);
			if (NewVersePath != nullptr)
			{
				Identifier->ReferentVersePath = *NewVersePath;
			}
		}
	}
	else if (FVerseCodeModelArchetypeExpr* Archetype = CastNode<FVerseCodeModelArchetypeExpr>(&Target))
	{
		const FVerseCodeModelArchetypeExpr* RespelledArchetype = static_cast<const FVerseCodeModelArchetypeExpr*>(Respelled);
		const bool bPairs = RespelledArchetype != nullptr && RespelledArchetype->Arguments.Num() == Archetype->Arguments.Num();
		const bool bSetsRenamedMember = Archetype->TypeVersePath.IsValid() && RenamedPaths.Contains(Private::MakeChildVersePath(Archetype->TypeVersePath, OldName));
		for (int32 Index = 0; Index < Archetype->Arguments.Num(); ++Index)
		{
			FVerseCodeModelArchetypeExpr::FArgument& Argument = Archetype->Arguments[Index];
			const bool bRespelled = bPairs
				? RespelledArchetype->Arguments[Index].Name.ToString().Equals(NewName, ESearchCase::CaseSensitive)
				: bSetsRenamedMember;
			if (bRespelled && Argument.Name.ToString().Equals(OldName, ESearchCase::CaseSensitive))
			{
				Argument.Name = FName(*NewName);
			}
		}
	}

	if (Private::ContainsIdentifier(Target.SourceText, OldName))
	{
		if (Respelled != nullptr && ReadRenameAsOneWord(Target.SourceText, OldName, NewName) == ReadRenameAsOneWord(Respelled->SourceText, OldName, NewName))
		{
			Target.SourceText = Respelled->SourceText;
		}
		else if (FVerseCodeModelOpaqueExpr* Opaque = CastNode<FVerseCodeModelOpaqueExpr>(&Target))
		{
			// An opaque node renders from its text alone, so its text is what follows the rename.
			Private::ReplaceIdentifier(Opaque->SourceText, OldName, NewName);
			Private::ReplaceIdentifier(Opaque->Text, OldName, NewName);
		}
		else
		{
			Target.SourceText.Reset();
		}
	}

	TArray<FVerseCodeModelExpr*> Children;
	GatherChildExprs(Target, Children);
	TArray<FVerseCodeModelExpr*> RespelledChildren;
	if (Respelled != nullptr)
	{
		// Read only: the mutable walk is the one way a node lists its child expressions.
		GatherChildExprs(const_cast<FVerseCodeModelExpr&>(*Respelled), RespelledChildren);
	}
	const bool bChildrenPair = RespelledChildren.Num() == Children.Num();
	for (int32 Index = 0; Index < Children.Num(); ++Index)
	{
		AdoptSpelling(*Children[Index], bChildrenPair ? RespelledChildren[Index] : nullptr, RenamedPaths, OldName, NewName);
	}

	if (FVerseCodeModelInvocationExpr* Invocation = CastNode<FVerseCodeModelInvocationExpr>(&Target))
	{
		const UE::Core::FVersePath* NewVersePath = RenamedPaths.Find(Invocation->CalleeVersePath);
		const FVerseCodeModelIdentifierExpr* Callee = CastNode<FVerseCodeModelIdentifierExpr>(&Invocation->Callee.Get());
		if (NewVersePath != nullptr && Callee != nullptr && Callee->ReferentVersePath == *NewVersePath)
		{
			Invocation->CalleeVersePath = *NewVersePath;
		}
	}
}

TSharedRef<FVerseCodeModelExpr> FBodyExtractor::ExtractExpression(const uLang::CSemanticProgram& Program, const uLang::CExpressionBase& Expression)
{
	Private::FBodyExtractorImpl Extractor(Program);
	return Extractor.ExtractExpression(Expression);
}

TSharedRef<FVerseCodeModelExpr> FBodyExtractor::ExtractExpressionVst(const Verse::Vst::Node& ExpressionVst)
{
	Private::FVstBodyExtractor Extractor;
	return Extractor.ExtractExpression(ExpressionVst);
}

TSharedRef<FVerseCodeModelBlockExpr> FBodyExtractor::ExtractBlockClauseBody(const uLang::CSemanticProgram& Program, const uLang::CExprCodeBlock& BlockClause)
{
	Private::FBodyExtractorImpl Extractor(Program);
	return Extractor.ExtractRoot(BlockClause);
}

TSharedPtr<FVerseCodeModelBlockExpr> FBodyExtractor::ExtractBodyFromText(const FString& BodyText)
{
	uLang::TOptional<Verse::Vst::TNodeRef<Verse::Vst::Snippet>> Snippet;
	const Verse::Vst::Node* Probe = Private::ParseBodyProbeVst(BodyText, Snippet);
	if (Probe == nullptr)
	{
		UE_LOGF(LogVerseCodeModel, Log, "The text does not parse as statements of a body:\n%ls", *BodyText);
		return nullptr;
	}

	Private::FVstBodyExtractor Extractor;
	return Extractor.ExtractRoot(*Probe);
}

bool FBodyExtractor::ExtractStatementsFromText(const FString& Text, TArray<TSharedRef<FVerseCodeModelExpr>>& OutStatements)
{
	const TSharedPtr<FVerseCodeModelBlockExpr> Block = ExtractBodyFromText(Text);
	if (!Block.IsValid())
	{
		return false;
	}

	OutStatements = FExprBuilder::TakeStatements(*Block);
	return true;
}

} // namespace UE::VerseCodeModel
