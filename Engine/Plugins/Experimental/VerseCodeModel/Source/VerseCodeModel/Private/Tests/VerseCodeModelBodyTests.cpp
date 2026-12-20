// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_AUTOMATION_TESTS

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Misc/Optional.h"
#include "Nodes/VerseCodeModelClass.h"
#include "Nodes/VerseCodeModelExpression.h"
#include "Nodes/VerseCodeModelField.h"
#include "Nodes/VerseCodeModelFunction.h"
#include "Nodes/VerseCodeModelNode.h"
#include "Nodes/VerseCodeModelValue.h"
#include "Nodes/VerseCodeModelVerseModule.h"
#include "Templates/SharedPointer.h"
#include "Types/VerseCodeModelPath.h"
#include "VerseCodeModel.h"
#include "VerseCodeModelTestScope.h"

namespace VerseCodeModelBodyTestsPrivate
{

/** The node Path names, found from its root as a client holding only the model would. */
const FVerseCodeModelNode* ResolveNodePath(const FVerseCodeModel& CodeModel, const FVerseCodeModelNodePath& Path)
{
	const TSharedPtr<FVerseCodeModelNode> Root = CodeModel.FindDefinition(Path.RootVersePath).Pin();
	return Root.IsValid() ? Root->FindDescendant(Path) : nullptr;
}

using FTestScope = UE::VerseCodeModel::Tests::FVerseCodeModelTestScope;
using UE::VerseCodeModel::Tests::StripWhitespace;

/** A state machine: a factory call under LinearSelector, factories, an OnReceive with a handler, and the statement kinds any body needs. */
const TCHAR* StateMachineSnippet = TEXT(R"(
	vcm_node<public> := class<abstract>:

	vcm_state_event<public> := class:

	vcm_sibling_event<public> := class(vcm_state_event):
	    Seconds<public>:float = 0.0

	vcm_receive_result<public> := enum{Consume, Continue}

	vcm_leaves<public> := class:
	    Leaves<public>:[]vcm_state = array{}

	vcm_state<public> := class<abstract>(vcm_node):
	    Parent<public>:vcm_node
	    OnReceive<public>(E:vcm_state_event):vcm_receive_result = vcm_receive_result.Continue
	    MakeChildren<public>()<transacts><decides>:vcm_leaves = vcm_leaves{}
	    TransitionUnder<public>(L:[]vcm_state):void = {}

	vcm_patterns<public> := module:
	    LinearSelector<public>(Factories:[]type{_()<transacts><decides>:vcm_leaves})<transacts><decides>:vcm_leaves =
	        vcm_leaves{}

	vcm_root<public> := class(vcm_state):
	    MakeChildren<override>()<transacts><decides>:vcm_leaves =
	        vcm_leaves{Leaves := vcm_patterns.LinearSelector[array{MakeA, MakeB}].Leaves}
	    MakeA<public>()<transacts><decides>:vcm_leaves =
	        NewState := vcm_child_a{Parent := Self}
	        NewState.MakeChildren[]
	    MakeB<public>()<transacts><decides>:vcm_leaves =
	        NewState := vcm_child_b{Parent := Self}
	        NewState.MakeChildren[]

	vcm_child_a<public> := class(vcm_state):
	    Parent<override>:vcm_root
	    var Count<public>:int = 0

	    OnReceive<override>(E:vcm_state_event):vcm_receive_result =
	        (super:)OnReceive(E)
	        # The sibling handler
	        if (Sibling := vcm_sibling_event[E], Sibling.Seconds <= 2.0, B := Parent.MakeB[]):
	            Parent.TransitionUnder(B.Leaves)
	            return vcm_receive_result.Consume
	        set Count += 1
	        for (Index := 0..2):
	            set Count += Index
	        loop:
	            if (Count > 3):
	                break
	            set Count += 1
	        return vcm_receive_result.Continue

	    Twice<public>(X:int):int = X * 2

	    Bump<public>():void =
	        var Local:int = 0
	        set Local += 2
	        set Count += Local

	vcm_child_b<public> := class(vcm_state):
	    Parent<override>:vcm_root
)");

/** The body of the named function of the named class, with any failure already reported. */
TWeakPtr<const FVerseCodeModelBlockExpr> FindBody(FAutomationTestBase& Test, const FTestScope& Scope, const FString& ClassName, const TCHAR* FunctionName)
{
	const TSharedPtr<FVerseCodeModelClass> Class = Scope.FindSubjectClass(Test, ClassName);
	const TSharedPtr<const FVerseCodeModelFunction> Function = Class.IsValid() ? Class->GetFunction(FunctionName).Pin() : nullptr;
	if (!Test.TestNotNull(*FString::Printf(TEXT("%s.%s is declared"), *ClassName, FunctionName), Function.Get()))
	{
		return nullptr;
	}

	const TWeakPtr<const FVerseCodeModelBlockExpr> Body = Function->GetBody();
	Test.TestTrue(*FString::Printf(TEXT("%s.%s has a body tree"), *ClassName, FunctionName), Body.IsValid());
	return Body;
}

/** The statement at Index as the expected kind, with any failure already reported. */
template <typename TExprClass>
const TExprClass* Statement(FAutomationTestBase& Test, const FVerseCodeModelBlockExpr& Block, int32 Index, const TCHAR* What)
{
	const TArray<TWeakPtr<const FVerseCodeModelExpr>> Statements = Block.GetStatements();
	if (!Test.TestTrue(*FString::Printf(TEXT("%s: statement %d exists"), What, Index), Statements.IsValidIndex(Index)))
	{
		return nullptr;
	}

	const TExprClass* Typed = CastNode<TExprClass>(Statements[Index].Pin().Get());
	Test.TestNotNull(*FString::Printf(TEXT("%s: statement %d is a %s"), What, Index, LexToString(TExprClass::StaticKind)), Typed);
	return Typed;
}

template <typename TExprClass>
const TExprClass* As(FAutomationTestBase& Test, const TWeakPtr<const FVerseCodeModelExpr>& Expr, const TCHAR* What)
{
	const TExprClass* Typed = CastNode<TExprClass>(Expr.Pin().Get());
	Test.TestNotNull(*FString::Printf(TEXT("%s is a %s"), What, LexToString(TExprClass::StaticKind)), Typed);
	return Typed;
}

} // namespace VerseCodeModelBodyTestsPrivate

// -----------------------------------------------------------------------------------------------------
// The LinearSelector shape: an inline body whose archetype's member is read off a fallible call to a module-level
// function, given an array of factory identifiers. Every referent is resolved.
// -----------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelBodyExtractMakeChildrenTest, "System.VerseCodeModel.Body.Extract.MakeChildren", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FVerseCodeModelBodyExtractMakeChildrenTest::RunTest(const FString& Parameters)
{
	using namespace VerseCodeModelBodyTestsPrivate;

	const FTestScope Scope(StateMachineSnippet);
	if (!Scope.ReportCompiled(*this))
	{
		return false;
	}

	const TSharedPtr<const FVerseCodeModelBlockExpr> Body = FindBody(*this, Scope, TEXT("vcm_root"), TEXT("MakeChildren")).Pin();
	if (!Body.IsValid())
	{
		return false;
	}

	TestTrue(TEXT("An expression body is inline"), Body->IsInline());
	TestEqual(TEXT("One statement"), Body->GetStatements().Num(), 1);
	TestTrue(TEXT("The body's text is the expression's"), StripWhitespace(Body->GetSourceText()).Contains(TEXT("vcm_leaves{Leaves:=vcm_patterns.LinearSelector[array{MakeA,MakeB}].Leaves}")));

	// The root coercion to vcm_leaves is unwrapped: the archetype is the statement.
	const FVerseCodeModelArchetypeExpr* Archetype = Statement<FVerseCodeModelArchetypeExpr>(*this, *Body, 0, TEXT("MakeChildren"));
	if (Archetype == nullptr)
	{
		return false;
	}

	TestEqual(TEXT("The archetype's class"), Archetype->GetTypeVersePath().ToString(), FTestScope::MakeTestVersePath(TEXT("vcm_leaves")).ToString());
	TestEqual(TEXT("The archetype's class as spelled"), Archetype->GetTypeText(), FString(TEXT("vcm_leaves")));
	TestEqual(TEXT("One argument"), Archetype->GetArgumentNum(), 1);

	// `Leaves := call.Leaves`: a member read through a call, the member coercion unwrapped.
	const FVerseCodeModelIdentifierExpr* LeavesRead = As<FVerseCodeModelIdentifierExpr>(*this, Archetype->FindArgument(TEXT("Leaves")), TEXT("Leaves argument"));
	if (LeavesRead == nullptr)
	{
		return false;
	}

	TestEqual(TEXT("The member read"), LeavesRead->GetName().ToString(), FString(TEXT("Leaves")));
	TestEqual(TEXT("The member read resolves to the leaves class's field"), LeavesRead->GetReferentVersePath().ToString(), FTestScope::MakeTestVersePath(TEXT("vcm_leaves/Leaves")).ToString());
	TestEqual(TEXT("The member read is data"), LeavesRead->GetReferentKind(), EVerseCodeModelReferentKind::Data);

	const FVerseCodeModelInvocationExpr* Call = As<FVerseCodeModelInvocationExpr>(*this, LeavesRead->GetContext(), TEXT("The context of Leaves"));
	if (Call == nullptr)
	{
		return false;
	}

	TestEqual(TEXT("The call is fallible"), Call->GetBracketing(), EVerseCodeModelBracketing::Square);
	TestEqual(TEXT("The callee resolves to the pattern function"), Call->GetCalleeVersePath().ToString(), FTestScope::MakeTestVersePath(TEXT("vcm_patterns/LinearSelector")).ToString());
	TestTrue(TEXT("The call's text"), StripWhitespace(Call->GetSourceText()).Contains(TEXT("LinearSelector[array{MakeA,MakeB}]")));

	const FVerseCodeModelIdentifierExpr* Callee = As<FVerseCodeModelIdentifierExpr>(*this, Call->GetCallee(), TEXT("The callee"));
	if (Callee != nullptr)
	{
		TestEqual(TEXT("The callee's name"), Callee->GetName().ToString(), FString(TEXT("LinearSelector")));
		TestEqual(TEXT("The callee is a function"), Callee->GetReferentKind(), EVerseCodeModelReferentKind::Function);
		const FVerseCodeModelIdentifierExpr* ModuleContext = As<FVerseCodeModelIdentifierExpr>(*this, Callee->GetContext(), TEXT("The callee's context"));
		if (ModuleContext != nullptr)
		{
			TestEqual(TEXT("The context is the module"), ModuleContext->GetReferentKind(), EVerseCodeModelReferentKind::Module);
			TestEqual(TEXT("The module's path"), ModuleContext->GetReferentVersePath().ToString(), FTestScope::MakeTestVersePath(TEXT("vcm_patterns")).ToString());
		}
	}

	if (TestEqual(TEXT("One argument to the call"), Call->GetArguments().Num(), 1))
	{
		const FVerseCodeModelArrayExpr* Factories = As<FVerseCodeModelArrayExpr>(*this, Call->GetArguments()[0], TEXT("The argument"));
		if (Factories != nullptr && TestEqual(TEXT("Two factories"), Factories->GetElements().Num(), 2))
		{
			const FVerseCodeModelIdentifierExpr* MakeA = As<FVerseCodeModelIdentifierExpr>(*this, Factories->GetElements()[0], TEXT("The first factory"));
			const FVerseCodeModelIdentifierExpr* MakeB = As<FVerseCodeModelIdentifierExpr>(*this, Factories->GetElements()[1], TEXT("The second factory"));
			if (MakeA != nullptr && MakeB != nullptr)
			{
				TestEqual(TEXT("MakeA"), MakeA->GetName().ToString(), FString(TEXT("MakeA")));
				TestEqual(TEXT("MakeA resolves"), MakeA->GetReferentVersePath().ToString(), FTestScope::MakeTestVersePath(TEXT("vcm_root/MakeA")).ToString());
				TestEqual(TEXT("MakeB"), MakeB->GetName().ToString(), FString(TEXT("MakeB")));
				TestEqual(TEXT("MakeB's text"), MakeB->GetSourceText(), FString(TEXT("MakeB")));

				// Statement 0, member Leaves, the call it is read through, argument 0, element 1.
				const TOptional<FVerseCodeModelNodePath> Path = MakeB->GetNodePath();
				if (TestTrue(TEXT("MakeB has a path"), Path.IsSet()))
				{
					TestEqual(TEXT("MakeB's path"), Path->ToString(), FString(TEXT("MakeChildren.0.Leaves.Context.0.1")));
					TestTrue(TEXT("FindDescendant walks back to MakeB"), ResolveNodePath(Scope.GetCodeModel(), *Path) == MakeB);
				}
			}
		}
	}

	// A factory: a definition of an archetype with Self, then a fallible call through the local.
	const TSharedPtr<const FVerseCodeModelBlockExpr> MakeABody = FindBody(*this, Scope, TEXT("vcm_root"), TEXT("MakeA")).Pin();
	if (!MakeABody.IsValid())
	{
		return false;
	}

	TestFalse(TEXT("A two-statement body is not inline"), MakeABody->IsInline());
	if (const FVerseCodeModelDefinitionExpr* NewState = Statement<FVerseCodeModelDefinitionExpr>(*this, *MakeABody, 0, TEXT("MakeA")))
	{
		TestEqual(TEXT("The local's name"), NewState->GetName().ToString(), FString(TEXT("NewState")));
		TestFalse(TEXT("Not a var"), NewState->IsVar());
		TestTrue(TEXT("No declared type"), NewState->GetDeclaredTypeText().IsEmpty());
		if (const FVerseCodeModelArchetypeExpr* Child = As<FVerseCodeModelArchetypeExpr>(*this, NewState->GetValue(), TEXT("The local's value")))
		{
			TestEqual(TEXT("The child class"), Child->GetTypeVersePath().ToString(), FTestScope::MakeTestVersePath(TEXT("vcm_child_a")).ToString());
			if (const FVerseCodeModelIdentifierExpr* Self = As<FVerseCodeModelIdentifierExpr>(*this, Child->FindArgument(TEXT("Parent")), TEXT("Parent := Self")))
			{
				TestEqual(TEXT("Self"), Self->GetReferentKind(), EVerseCodeModelReferentKind::Self);
				const TOptional<FVerseCodeModelNodePath> Path = Self->GetNodePath();
				TestTrue(TEXT("An archetype argument is a member step"), Path.IsSet() && Path->ToString() == TEXT("MakeA.0.Value.Parent")
					&& Path->Steps.Last().OwnerTypeVersePath == FTestScope::MakeTestVersePath(TEXT("vcm_child_a")));
			}
		}
	}
	if (const FVerseCodeModelInvocationExpr* MakeChildrenCall = Statement<FVerseCodeModelInvocationExpr>(*this, *MakeABody, 1, TEXT("MakeA")))
	{
		TestEqual(TEXT("A fallible call"), MakeChildrenCall->GetBracketing(), EVerseCodeModelBracketing::Square);
		TestEqual(TEXT("No arguments"), MakeChildrenCall->GetArguments().Num(), 0);
		TestEqual(TEXT("The callee resolves to the state's MakeChildren"), MakeChildrenCall->GetCalleeVersePath().ToString(), FTestScope::MakeTestVersePath(TEXT("vcm_state/MakeChildren")).ToString());
		TestEqual(TEXT("The call's text"), MakeChildrenCall->GetSourceText(), FString(TEXT("NewState.MakeChildren[]")));
	}

	return true;
}

// -----------------------------------------------------------------------------------------------------
// The OnReceive shape: the super call, a handler `if` whose tuple of conditions is flattened, compound assignments
// read as one node, `for`, `loop`, and the enum literals the state machine returns. Texts and comments survive.
// -----------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelBodyExtractOnReceiveTest, "System.VerseCodeModel.Body.Extract.OnReceive", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FVerseCodeModelBodyExtractOnReceiveTest::RunTest(const FString& Parameters)
{
	using namespace VerseCodeModelBodyTestsPrivate;

	const FTestScope Scope(StateMachineSnippet);
	if (!Scope.ReportCompiled(*this))
	{
		return false;
	}

	const TSharedPtr<const FVerseCodeModelBlockExpr> Body = FindBody(*this, Scope, TEXT("vcm_child_a"), TEXT("OnReceive")).Pin();
	if (!Body.IsValid())
	{
		return false;
	}

	TestFalse(TEXT("Not inline"), Body->IsInline());
	if (!TestEqual(TEXT("Six statements"), Body->GetStatements().Num(), 6))
	{
		return false;
	}

	// [0] (super:)OnReceive(E)
	if (const FVerseCodeModelInvocationExpr* SuperCall = Statement<FVerseCodeModelInvocationExpr>(*this, *Body, 0, TEXT("OnReceive")))
	{
		TestEqual(TEXT("The super call's text"), SuperCall->GetSourceText(), FString(TEXT("(super:)OnReceive(E)")));
		TestEqual(TEXT("Round brackets"), SuperCall->GetBracketing(), EVerseCodeModelBracketing::Round);
		TestEqual(TEXT("The callee is the base's OnReceive"), SuperCall->GetCalleeVersePath().ToString(), FTestScope::MakeTestVersePath(TEXT("vcm_state/OnReceive")).ToString());
		if (const FVerseCodeModelIdentifierExpr* Callee = As<FVerseCodeModelIdentifierExpr>(*this, SuperCall->GetCallee(), TEXT("The super callee")))
		{
			TestEqual(TEXT("The qualifier"), Callee->GetQualifier(), FString(TEXT("super")));
			TestEqual(TEXT("The name alone"), Callee->GetName().ToString(), FString(TEXT("OnReceive")));
		}
		if (TestEqual(TEXT("One argument"), SuperCall->GetArguments().Num(), 1))
		{
			const FVerseCodeModelIdentifierExpr* E = As<FVerseCodeModelIdentifierExpr>(*this, SuperCall->GetArguments()[0], TEXT("The argument"));
			TestTrue(TEXT("The parameter is data"), E != nullptr && E->GetName() == FName(TEXT("E")) && E->GetReferentKind() == EVerseCodeModelReferentKind::Data);
		}
	}

	// [1] the handler
	const FVerseCodeModelIfExpr* Handler = Statement<FVerseCodeModelIfExpr>(*this, *Body, 1, TEXT("OnReceive"));
	if (Handler == nullptr)
	{
		return false;
	}

	TestEqual(TEXT("The comment above the if is its prefix comment"), Handler->GetPrefixComment(), FString(TEXT("The sibling handler")));
	TestTrue(TEXT("The if's text starts at the if, not the comment"), Handler->GetSourceText().StartsWith(TEXT("if (")));
	TestTrue(TEXT("The if's text carries its block"), StripWhitespace(Handler->GetSourceText()).Contains(TEXT("Parent.TransitionUnder(B.Leaves)returnvcm_receive_result.Consume")));
	TestTrue(*FString::Printf(TEXT("Continuation lines are indented relative to the if: [%s]"), *Handler->GetSourceText()), Handler->GetSourceText().Contains(TEXT("\n    Parent.TransitionUnder")));
	TestFalse(TEXT("No else"), Handler->GetElse().IsValid());

	const TSharedPtr<const FVerseCodeModelBlockExpr> Conditions = Handler->GetConditions().Pin();
	if (TestEqual(TEXT("Three conditions, the tuple flattened"), Conditions->GetStatements().Num(), 3))
	{
		if (const FVerseCodeModelDefinitionExpr* Binding = Statement<FVerseCodeModelDefinitionExpr>(*this, *Conditions, 0, TEXT("Conditions")))
		{
			TestEqual(TEXT("The event binding"), Binding->GetName().ToString(), FString(TEXT("Sibling")));
			if (const FVerseCodeModelCastExpr* Cast = As<FVerseCodeModelCastExpr>(*this, Binding->GetValue(), TEXT("The binding's value")))
			{
				TestTrue(TEXT("A fallible cast"), Cast->IsFallible());
				const FVerseCodeModelIdentifierExpr* EventType = As<FVerseCodeModelIdentifierExpr>(*this, Cast->GetTypeExpr(), TEXT("The cast's type"));
				TestTrue(TEXT("The type is the event class"), EventType != nullptr && EventType->GetReferentKind() == EVerseCodeModelReferentKind::Class
					&& EventType->GetReferentVersePath() == FTestScope::MakeTestVersePath(TEXT("vcm_sibling_event")));
				TestEqual(TEXT("The cast's text"), Cast->GetSourceText(), FString(TEXT("vcm_sibling_event[E]")));
			}
		}

		if (const FVerseCodeModelOperatorExpr* Guard = Statement<FVerseCodeModelOperatorExpr>(*this, *Conditions, 1, TEXT("Conditions")))
		{
			TestEqual(TEXT("The comparison"), Guard->GetOperator(), FString(TEXT("<=")));
			TestEqual(TEXT("The comparison's text"), Guard->GetSourceText(), FString(TEXT("Sibling.Seconds <= 2.0")));
			if (TestEqual(TEXT("Two operands"), Guard->GetOperands().Num(), 2))
			{
				const FVerseCodeModelIdentifierExpr* Seconds = As<FVerseCodeModelIdentifierExpr>(*this, Guard->GetOperands()[0], TEXT("The left operand"));
				TestTrue(TEXT("Seconds is read through Sibling"), Seconds != nullptr && Seconds->GetName() == FName(TEXT("Seconds")) && Seconds->GetContext().IsValid()
					&& Seconds->GetReferentVersePath() == FTestScope::MakeTestVersePath(TEXT("vcm_sibling_event/Seconds")));
				const FVerseCodeModelLiteralExpr* Two = As<FVerseCodeModelLiteralExpr>(*this, Guard->GetOperands()[1], TEXT("The right operand"));
				if (Two != nullptr)
				{
					const FVerseCodeModelFloatValue* Float = CastNode<FVerseCodeModelFloatValue>(Two->GetValue().Pin().Get());
					TestTrue(TEXT("2.0 is a float literal"), Float != nullptr && Float->GetValue() == 2.0);
					TestEqual(TEXT("The literal's text"), Two->GetSourceText(), FString(TEXT("2.0")));
					const TOptional<FVerseCodeModelNodePath> Path = Two->GetNodePath();
					TestTrue(TEXT("The literal's path"), Path.IsSet() && Path->ToString() == TEXT("OnReceive.1.Condition.1.1"));
					const TOptional<FVerseCodeModelNodePath> ValuePath = Two->GetValue().Pin()->GetNodePath();
					TestTrue(TEXT("The literal's value shares the string"), ValuePath.IsSet() && ValuePath->ToString() == TEXT("OnReceive.1.Condition.1.1") && ValuePath->Steps.Num() == Path->Steps.Num() + 1);
				}
			}
		}

		if (const FVerseCodeModelDefinitionExpr* Factory = Statement<FVerseCodeModelDefinitionExpr>(*this, *Conditions, 2, TEXT("Conditions")))
		{
			const FVerseCodeModelInvocationExpr* FactoryCall = As<FVerseCodeModelInvocationExpr>(*this, Factory->GetValue(), TEXT("The factory call"));
			if (FactoryCall != nullptr)
			{
				TestEqual(TEXT("The factory call resolves"), FactoryCall->GetCalleeVersePath().ToString(), FTestScope::MakeTestVersePath(TEXT("vcm_root/MakeB")).ToString());
				const FVerseCodeModelIdentifierExpr* Callee = As<FVerseCodeModelIdentifierExpr>(*this, FactoryCall->GetCallee(), TEXT("The factory callee"));
				if (Callee != nullptr)
				{
					TestTrue(TEXT("MakeB is read through Parent"), Callee->GetName() == FName(TEXT("MakeB")) && Callee->GetContext().IsValid());
					const TOptional<FVerseCodeModelNodePath> Path = Callee->GetNodePath();
					TestTrue(TEXT("The callee's path"), Path.IsSet() && Path->ToString() == TEXT("OnReceive.1.Condition.2.Value.Callee"));
				}
			}
		}
	}

	const FVerseCodeModelBlockExpr* Then = As<FVerseCodeModelBlockExpr>(*this, Handler->GetThen(), TEXT("The then clause"));
	if (Then != nullptr && TestEqual(TEXT("Two statements in the then clause"), Then->GetStatements().Num(), 2))
	{
		if (const FVerseCodeModelInvocationExpr* Transition = Statement<FVerseCodeModelInvocationExpr>(*this, *Then, 0, TEXT("Then")))
		{
			TestEqual(TEXT("The transition's text"), Transition->GetSourceText(), FString(TEXT("Parent.TransitionUnder(B.Leaves)")));
			if (TestEqual(TEXT("One argument"), Transition->GetArguments().Num(), 1))
			{
				const TOptional<FVerseCodeModelNodePath> Path = Transition->GetArguments()[0].Pin()->GetNodePath();
				TestTrue(TEXT("The argument's path"), Path.IsSet() && Path->ToString() == TEXT("OnReceive.1.Then.0.0"));
			}
		}
		if (const FVerseCodeModelReturnExpr* Return = Statement<FVerseCodeModelReturnExpr>(*this, *Then, 1, TEXT("Then")))
		{
			const FVerseCodeModelIdentifierExpr* Consume = As<FVerseCodeModelIdentifierExpr>(*this, Return->GetResult(), TEXT("The returned enumerator"));
			TestTrue(TEXT("Consume is an enumerator"), Consume != nullptr && Consume->GetName() == FName(TEXT("Consume")) && Consume->GetReferentKind() == EVerseCodeModelReferentKind::Enumerator
				&& Consume->GetReferentVersePath() == FTestScope::MakeTestVersePath(TEXT("vcm_receive_result/Consume")));
			TestTrue(TEXT("Read through the enumeration"), Consume != nullptr && Consume->GetContext().IsValid()
				&& CastNode<FVerseCodeModelIdentifierExpr>(Consume->GetContext().Pin().Get()) != nullptr
				&& CastNode<FVerseCodeModelIdentifierExpr>(Consume->GetContext().Pin().Get())->GetReferentKind() == EVerseCodeModelReferentKind::Enumeration);
			TestEqual(TEXT("The return's text"), Return->GetSourceText(), FString(TEXT("return vcm_receive_result.Consume")));
		}
	}

	// [2] set Count += 1
	if (const FVerseCodeModelAssignmentExpr* Increment = Statement<FVerseCodeModelAssignmentExpr>(*this, *Body, 2, TEXT("OnReceive")))
	{
		TestEqual(TEXT("A compound assignment is one node"), Increment->GetOperator(), FString(TEXT("+=")));
		TestEqual(TEXT("Its text"), Increment->GetSourceText(), FString(TEXT("set Count += 1")));
		const FVerseCodeModelIdentifierExpr* Target = As<FVerseCodeModelIdentifierExpr>(*this, Increment->GetTarget(), TEXT("The target"));
		TestTrue(TEXT("The target is the var"), Target != nullptr && Target->GetName() == FName(TEXT("Count"))
			&& Target->GetReferentVersePath() == FTestScope::MakeTestVersePath(TEXT("vcm_child_a/Count")));
		TestTrue(TEXT("The analyser's temporary is not the target's context"), Target != nullptr && !Target->GetContext().IsValid());
		TestEqual(TEXT("The target's text"), Target != nullptr ? Target->GetSourceText() : FString(), FString(TEXT("Count")));
		const FVerseCodeModelLiteralExpr* One = As<FVerseCodeModelLiteralExpr>(*this, Increment->GetValue(), TEXT("The value"));
		TestTrue(TEXT("The value is 1"), One != nullptr && CastNode<FVerseCodeModelIntValue>(One->GetValue().Pin().Get()) != nullptr && CastNode<FVerseCodeModelIntValue>(One->GetValue().Pin().Get())->GetValue() == 1);
	}

	// [3] for (Index := 0..2): set Count += Index
	if (const FVerseCodeModelLoopExpr* For = Statement<FVerseCodeModelLoopExpr>(*this, *Body, 3, TEXT("OnReceive")))
	{
		TestEqual(TEXT("A for"), For->GetForm(), EVerseCodeModelLoopForm::For);
		TestEqual(TEXT("One filter"), For->GetFilters().Pin()->GetStatements().Num(), 1);
		if (const FVerseCodeModelDefinitionExpr* Generator = Statement<FVerseCodeModelDefinitionExpr>(*this, *For->GetFilters().Pin(), 0, TEXT("For filters")))
		{
			TestEqual(TEXT("The generator's name"), Generator->GetName().ToString(), FString(TEXT("Index")));
			const TSharedPtr<const FVerseCodeModelExpr> Range = Generator->GetValue().Pin();
			if (TestTrue(TEXT("A range is an operator"), Range.IsValid() && Range->GetNodeKind() == EVerseCodeModelNodeKind::Operator && StaticCastSharedPtr<const FVerseCodeModelOperatorExpr>(Range)->GetOperator() == TEXT("..")))
			{
				TestEqual(TEXT("The range keeps its text"), Range->GetSourceText(), FString(TEXT("0..2")));
			}
		}
		const FVerseCodeModelBlockExpr* ForBody = As<FVerseCodeModelBlockExpr>(*this, For->GetBody(), TEXT("The for body"));
		if (ForBody != nullptr && TestEqual(TEXT("One statement in the for"), ForBody->GetStatements().Num(), 1))
		{
			const FVerseCodeModelAssignmentExpr* Add = Statement<FVerseCodeModelAssignmentExpr>(*this, *ForBody, 0, TEXT("For body"));
			TestTrue(TEXT("The for adds Index"), Add != nullptr && Add->GetOperator() == TEXT("+=") && CastNode<FVerseCodeModelIdentifierExpr>(Add->GetValue().Pin().Get()) != nullptr);
		}
	}

	// [4] loop: if (Count > 3): break ...
	if (const FVerseCodeModelLoopExpr* Loop = Statement<FVerseCodeModelLoopExpr>(*this, *Body, 4, TEXT("OnReceive")))
	{
		TestEqual(TEXT("A loop"), Loop->GetForm(), EVerseCodeModelLoopForm::Loop);
		const FVerseCodeModelBlockExpr* LoopBody = As<FVerseCodeModelBlockExpr>(*this, Loop->GetBody(), TEXT("The loop body"));
		if (LoopBody != nullptr && TestEqual(TEXT("Two statements in the loop"), LoopBody->GetStatements().Num(), 2))
		{
			if (const FVerseCodeModelIfExpr* Exit = Statement<FVerseCodeModelIfExpr>(*this, *LoopBody, 0, TEXT("Loop body")))
			{
				TestEqual(TEXT("One condition in the line form"), Exit->GetConditions().Pin()->GetStatements().Num(), 1);
				const FVerseCodeModelOperatorExpr* Greater = Statement<FVerseCodeModelOperatorExpr>(*this, *Exit->GetConditions().Pin(), 0, TEXT("Exit condition"));
				TestTrue(TEXT("Count > 3"), Greater != nullptr && Greater->GetOperator() == TEXT(">"));
				const FVerseCodeModelBlockExpr* ExitThen = As<FVerseCodeModelBlockExpr>(*this, Exit->GetThen(), TEXT("The exit's then"));
				if (ExitThen != nullptr && TestEqual(TEXT("One statement"), ExitThen->GetStatements().Num(), 1))
				{
					const FVerseCodeModelOpaqueExpr* Break = Statement<FVerseCodeModelOpaqueExpr>(*this, *ExitThen, 0, TEXT("Exit then"));
					TestTrue(TEXT("break is opaque with its text"), Break != nullptr && Break->GetSourceText() == TEXT("break") && Break->GetAstNodeName() == TEXT("CExprBreak"));
				}
			}
		}
		TestTrue(TEXT("The loop's path"), Loop->GetNodePath().IsSet() && Loop->GetNodePath()->ToString() == TEXT("OnReceive.4"));
	}

	// [5] return vcm_receive_result.Continue, with no root coercion for an enum result.
	if (const FVerseCodeModelReturnExpr* Final = Statement<FVerseCodeModelReturnExpr>(*this, *Body, 5, TEXT("OnReceive")))
	{
		const FVerseCodeModelIdentifierExpr* Continue = As<FVerseCodeModelIdentifierExpr>(*this, Final->GetResult(), TEXT("The final result"));
		TestTrue(TEXT("Continue"), Continue != nullptr && Continue->GetName() == FName(TEXT("Continue")));
	}

	// Bump: a compound assignment on a local var is one operator call in the AST, on a class var a three-statement block.
	if (const TSharedPtr<const FVerseCodeModelBlockExpr> BumpBody = FindBody(*this, Scope, TEXT("vcm_child_a"), TEXT("Bump")).Pin())
	{
		if (TestEqual(TEXT("Three statements in Bump"), BumpBody->GetStatements().Num(), 3))
		{
			const FVerseCodeModelDefinitionExpr* Local = Statement<FVerseCodeModelDefinitionExpr>(*this, *BumpBody, 0, TEXT("Bump"));
			TestTrue(TEXT("A var definition"), Local != nullptr && Local->IsVar() && Local->GetName() == FName(TEXT("Local")) && Local->GetDeclaredTypeText() == TEXT("int"));

			if (const FVerseCodeModelAssignmentExpr* OnLocal = Statement<FVerseCodeModelAssignmentExpr>(*this, *BumpBody, 1, TEXT("Bump")))
			{
				TestEqual(TEXT("The local's operator"), OnLocal->GetOperator(), FString(TEXT("+=")));
				TestEqual(TEXT("The local's text"), OnLocal->GetSourceText(), FString(TEXT("set Local += 2")));
				const FVerseCodeModelIdentifierExpr* LocalTarget = As<FVerseCodeModelIdentifierExpr>(*this, OnLocal->GetTarget(), TEXT("The local target"));
				TestTrue(TEXT("The local by name"), LocalTarget != nullptr && LocalTarget->GetName() == FName(TEXT("Local")) && !LocalTarget->GetContext().IsValid());
				TestTrue(TEXT("The value is 2"), CastNode<FVerseCodeModelLiteralExpr>(OnLocal->GetValue().Pin().Get()) != nullptr);
			}

			if (const FVerseCodeModelAssignmentExpr* OnMember = Statement<FVerseCodeModelAssignmentExpr>(*this, *BumpBody, 2, TEXT("Bump")))
			{
				TestEqual(TEXT("The member's text"), OnMember->GetSourceText(), FString(TEXT("set Count += Local")));
				const FVerseCodeModelIdentifierExpr* Read = As<FVerseCodeModelIdentifierExpr>(*this, OnMember->GetValue(), TEXT("The value read"));
				TestTrue(TEXT("The value is the local"), Read != nullptr && Read->GetName() == FName(TEXT("Local")));
			}
		}
	}

	if (const TSharedPtr<const FVerseCodeModelBlockExpr> TwiceBody = FindBody(*this, Scope, TEXT("vcm_child_a"), TEXT("Twice")).Pin())
	{
		TestTrue(TEXT("Inline"), TwiceBody->IsInline());
		if (const FVerseCodeModelOperatorExpr* Times = Statement<FVerseCodeModelOperatorExpr>(*this, *TwiceBody, 0, TEXT("Twice")))
		{
			TestEqual(TEXT("The operator"), Times->GetOperator(), FString(TEXT("*")));
			TestEqual(TEXT("An arithmetic node prints its whole expression"), Times->GetSourceText(), FString(TEXT("X * 2")));
			TestEqual(TEXT("Two operands"), Times->GetOperands().Num(), 2);
		}
	}

	return true;
}

// -----------------------------------------------------------------------------------------------------
// Bodies the catalog does not cover come back as Opaque with their AST class and text; a declaration without a body
// has no tree; a declaration edited in the model hands out none until the next build.
// -----------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelBodyOpaqueTest, "System.VerseCodeModel.Body.Opaque", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FVerseCodeModelBodyOpaqueTest::RunTest(const FString& Parameters)
{
	using namespace VerseCodeModelBodyTestsPrivate;

	const FTestScope Scope = FTestScope::MakeWithNativePaths(TEXT(R"(
		opaque_subject<public> := class:
		    Counts<public>:[]int = array{}
		    Run<public>()<suspends>:void =
		        defer:
		            Log()
		        spawn{Wait()}
		        Pairs := map{1 => 2}
		        for (Count : Counts):
		            Log()
		    Log<public>():void = {}
		    Wait<public>()<suspends>:void = {}

		opaque_interface<public> := interface:
		    Abstract<public>():void
	)"), { TEXT("/Verse.org/Concurrency") });

	if (!Scope.ReportCompiled(*this))
	{
		return false;
	}

	const TSharedPtr<const FVerseCodeModelBlockExpr> Body = FindBody(*this, Scope, TEXT("opaque_subject"), TEXT("Run")).Pin();
	if (!Body.IsValid())
	{
		return false;
	}

	if (TestEqual(TEXT("Four statements"), Body->GetStatements().Num(), 4))
	{
		const FVerseCodeModelOpaqueExpr* Defer = Statement<FVerseCodeModelOpaqueExpr>(*this, *Body, 0, TEXT("Run"));
		TestTrue(TEXT("defer keeps its AST class and text"), Defer != nullptr && Defer->GetAstNodeName() == TEXT("CExprDefer") && StripWhitespace(Defer->GetSourceText()) == TEXT("defer:Log()"));

		const FVerseCodeModelOpaqueExpr* Spawn = Statement<FVerseCodeModelOpaqueExpr>(*this, *Body, 1, TEXT("Run"));
		TestTrue(TEXT("spawn is opaque"), Spawn != nullptr && Spawn->GetAstNodeName() == TEXT("CExprSpawn") && StripWhitespace(Spawn->GetSourceText()) == TEXT("spawn{Wait()}"));

		const FVerseCodeModelDefinitionExpr* Pairs = Statement<FVerseCodeModelDefinitionExpr>(*this, *Body, 2, TEXT("Run"));
		TestTrue(TEXT("A map literal is opaque under its definition"), Pairs != nullptr && Pairs->GetValue().IsValid()
			&& Pairs->GetValue().Pin()->GetNodeKind() == EVerseCodeModelNodeKind::Opaque && StripWhitespace(Pairs->GetValue().Pin()->GetSourceText()) == TEXT("map{1=>2}"));

		const FVerseCodeModelLoopExpr* For = Statement<FVerseCodeModelLoopExpr>(*this, *Body, 3, TEXT("Run"));
		if (For != nullptr && TestEqual(TEXT("One generator"), For->GetFilters().Pin()->GetStatements().Num(), 1))
		{
			TestTrue(TEXT("The generator is a definition"), For->GetFilters().Pin()->GetStatements()[0].Pin()->GetNodeKind() == EVerseCodeModelNodeKind::Definition);
		}
	}

	// Every node has a path and FindDescendant resolves it; a walk from the class reaches the body's nodes.
	const TSharedPtr<FVerseCodeModelClass> Subject = Scope.FindSubjectClass(*this, TEXT("opaque_subject"));
	const FVerseCodeModel& CodeModel = Scope.GetCodeModel();
	int32 ExprNum = 0;
	Body->Visit([this, &CodeModel, &ExprNum](const FVerseCodeModelNode& Node)
	{
		if (CastNode<FVerseCodeModelExpr>(&Node) != nullptr)
		{
			++ExprNum;
			const TOptional<FVerseCodeModelNodePath> Path = Node.GetNodePath();
			if (!TestTrue(TEXT("Every expression has a path"), Path.IsSet()) || !TestTrue(*FString::Printf(TEXT("'%s' resolves to its node"), *Path->ToString()), ResolveNodePath(CodeModel, *Path) == &Node))
			{
				return EVerseCodeModelVisit::Stop;
			}
		}
		return EVerseCodeModelVisit::Continue;
	});
	TestTrue(TEXT("The walk reached the body's nodes"), ExprNum >= 10);

	const TArray<FVerseCodeModelOpaqueExpr*> Opaques = Subject->FindAll<FVerseCodeModelOpaqueExpr>();
	TestTrue(TEXT("FindAll from the class reaches the opaque nodes"), Opaques.Num() >= 3);

	if (const TSharedPtr<FVerseCodeModelClass> Interface = Scope.FindSubjectClass(*this, TEXT("opaque_interface")))
	{
		const TSharedPtr<const FVerseCodeModelFunction> Abstract = Interface->GetFunction(TEXT("Abstract")).Pin();
		TestTrue(TEXT("A signature alone has no body tree"), Abstract.IsValid() && !Abstract->GetBody().IsValid());
	}

	// An edit to the declaration text: the build's tree is dropped for one read from the text, which resolves nothing.
	const TSharedPtr<FVerseCodeModelFunction> Log = Subject->GetMutableFunction(TEXT("Log")).Pin();
	if (TestNotNull(TEXT("Log is declared"), Log.Get()))
	{
		const TSharedPtr<const FVerseCodeModelBlockExpr> Built = Log->GetBody().Pin();
		TestTrue(TEXT("Log has a body tree before the edit"), Built.IsValid());
		TestTrue(TEXT("Rewrites the body"), Log->SetBodyText(TEXT("Wait()")));
		const TSharedPtr<const FVerseCodeModelBlockExpr> Reread = Log->GetBody().Pin();
		if (TestTrue(TEXT("A tree read from the new text"), Reread.IsValid()))
		{
			TestTrue(TEXT("Not the build's tree"), Reread != Built);
			TestEqual(TEXT("One statement"), Reread->GetStatements().Num(), 1);
			const FVerseCodeModelInvocationExpr* Call = CastNode<FVerseCodeModelInvocationExpr>(Reread->GetStatements()[0].Pin().Get());
			TestTrue(TEXT("The call, unresolved"), Call != nullptr && Call->GetCalleeVersePath().ToString().IsEmpty() && Call->GetSourceText() == TEXT("Wait()"));
		}
		TArray<const FVerseCodeModelNode*> Children;
		Log->GetChildNodes(Children);
		TestEqual(TEXT("The tree is the function's child"), Children.Num(), 1);
	}

	return true;
}

// -----------------------------------------------------------------------------------------------------
// A call of an overloaded name records the overload the build chose: the path and the signature together find the
// function the call runs.
// -----------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelBodyExtractOverloadedCalleeTest, "System.VerseCodeModel.Body.Extract.OverloadedCallee", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FVerseCodeModelBodyExtractOverloadedCalleeTest::RunTest(const FString& Parameters)
{
	using namespace VerseCodeModelBodyTestsPrivate;

	const FTestScope Scope(TEXT(R"(
		vcm_overloads<public> := class:
		    Pick<public>(A:int):int = A
		    Pick<public>(A:float):float = A
		    Keep<public>():int = 0
		    Use<public>():int =
		        Pick(1)
		        Pick(2.0)
		        Keep()
	)"));
	if (!Scope.ReportCompiled(*this))
	{
		return false;
	}

	const FVerseCodeModel& CodeModel = Scope.GetCodeModel();
	const TSharedPtr<const FVerseCodeModelBlockExpr> Body = FindBody(*this, Scope, TEXT("vcm_overloads"), TEXT("Use")).Pin();
	if (!Body.IsValid())
	{
		return false;
	}

	const auto TestCallee = [this, &CodeModel, &Body](int32 StatementIndex, const TCHAR* CalleePath, const TCHAR* Signature, const TCHAR* ReturnTypeText)
	{
		const FVerseCodeModelInvocationExpr* Call = Statement<FVerseCodeModelInvocationExpr>(*this, *Body, StatementIndex, TEXT("Use"));
		if (Call == nullptr)
		{
			return;
		}

		TestEqual(TEXT("The callee's path"), Call->GetCalleeVersePath(), FTestScope::MakeTestVersePath(CalleePath));
		TestEqual(TEXT("The callee's signature"), Call->GetCalleeSignature(), FString(Signature));
		const TSharedPtr<const FVerseCodeModelFunction> Callee = CodeModel.FindFunction(Call->GetCalleeVersePath(), Call->GetCalleeSignature()).Pin();
		if (TestNotNull(TEXT("The path and the signature find the callee"), Callee.Get()))
		{
			TestEqual(TEXT("The callee is the overload the call runs"), Callee->GetReturnTypeText(), FString(ReturnTypeText));
		}

		const TSharedRef<FVerseCodeModelExpr> CallClone = Call->Clone();
		const FVerseCodeModelInvocationExpr* ClonedCall = CastNode<FVerseCodeModelInvocationExpr>(&CallClone.Get());
		TestTrue(TEXT("A clone names the same overload"), ClonedCall != nullptr && ClonedCall->GetCalleeSignature() == Call->GetCalleeSignature());
	};
	TestCallee(0, TEXT("vcm_overloads/Pick"), TEXT("(:int)"), TEXT("int"));
	TestCallee(1, TEXT("vcm_overloads/Pick"), TEXT("(:float)"), TEXT("float"));
	TestCallee(2, TEXT("vcm_overloads/Keep"), TEXT("()"), TEXT("int"));

	// A body read from text has had no build to choose an overload.
	const TSharedPtr<FVerseCodeModelClass> Class = Scope.FindSubjectClass(*this, TEXT("vcm_overloads"));
	const TSharedPtr<FVerseCodeModelFunction> Use = Class.IsValid() ? Class->GetMutableFunction(TEXT("Use")).Pin() : nullptr;
	if (TestNotNull(TEXT("Use is declared"), Use.Get()) && TestTrue(TEXT("Rewrites the body"), Use->SetBodyText(TEXT("Pick(3)"))))
	{
		const TSharedPtr<const FVerseCodeModelBlockExpr> Reread = Use->GetBody().Pin();
		const FVerseCodeModelInvocationExpr* Call = Reread.IsValid() ? Statement<FVerseCodeModelInvocationExpr>(*this, *Reread, 0, TEXT("Use, reread")) : nullptr;
		TestTrue(TEXT("The call names no overload"), Call != nullptr && !Call->GetCalleeVersePath().IsValid() && Call->GetCalleeSignature().IsEmpty());
	}

	return true;
}

// -----------------------------------------------------------------------------------------------------
// A class with every covered construct regenerates to the same text as the source: the body tree changes nothing
// about what a save writes.
// -----------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelBodyRegenerateStabilityTest, "System.VerseCodeModel.Body.RegenerateStability", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FVerseCodeModelBodyRegenerateStabilityTest::RunTest(const FString& Parameters)
{
	using namespace VerseCodeModelBodyTestsPrivate;

	FString Previous;
	{
		const FTestScope Scope(StateMachineSnippet);
		if (!Scope.ReportCompiled(*this)
			|| !FindBody(*this, Scope, TEXT("vcm_child_a"), TEXT("OnReceive")).IsValid()
			|| !Scope.RegenerateSource(*this, TEXT("vcm_child_a"), Previous))
		{
			return false;
		}
	}

	for (int32 Round = 1; Round <= 2; ++Round)
	{
		const FTestScope Scope(Previous);
		if (!Scope.ReportCompiled(*this))
		{
			return false;
		}

		FString Current;
		if (!FindBody(*this, Scope, TEXT("vcm_child_a"), TEXT("OnReceive")).IsValid()
			|| !Scope.RegenerateSource(*this, TEXT("vcm_child_a"), Current))
		{
			return false;
		}

		TestEqual(*FString::Printf(TEXT("Round %d regenerates the same text"), Round), Current, Previous);
		Previous = Current;
	}

	return true;
}

// -----------------------------------------------------------------------------------------------------
// One walk from a class reaches every field, value, function and body node once, in document order; SkipChildren
// prunes, Stop ends; FindAll over a class finds a name in a field initializer and in a body in one call.
// -----------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelNodeVisitTest, "System.VerseCodeModel.Node.Visit", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FVerseCodeModelNodeVisitTest::RunTest(const FString& Parameters)
{
	using namespace VerseCodeModelBodyTestsPrivate;

	const FTestScope Scope(TEXT(R"(
		visit_part<public> := class<concrete>:
		    Count<public>:int = 2

		visit_subject<public> := class:
		    Part<public>:visit_part = visit_part{Count := 3}
		    Limit<public>:int = 4
		    Read<public>():int = Part.Count + Limit
	)"));

	if (!Scope.ReportCompiled(*this))
	{
		return false;
	}

	const TSharedPtr<FVerseCodeModelClass> Subject = Scope.FindSubjectClass(*this, TEXT("visit_subject"));
	if (!Subject.IsValid())
	{
		return false;
	}

	TArray<EVerseCodeModelNodeKind> Kinds;
	TSet<const FVerseCodeModelNode*> Seen;
	bool bEachOnce = true;
	Subject->Visit([&Kinds, &Seen, &bEachOnce](const FVerseCodeModelNode& Node)
	{
		Kinds.Add(Node.GetNodeKind());
		bool bAlreadySeen = false;
		Seen.Add(&Node, &bAlreadySeen);
		bEachOnce &= !bAlreadySeen;
		return EVerseCodeModelVisit::Continue;
	});

	TestTrue(TEXT("Each node is visited once"), bEachOnce);
	const TArray<EVerseCodeModelNodeKind> Expected = {
		EVerseCodeModelNodeKind::Class,
		EVerseCodeModelNodeKind::Field, EVerseCodeModelNodeKind::Archetype, EVerseCodeModelNodeKind::Int,
		EVerseCodeModelNodeKind::Field, EVerseCodeModelNodeKind::Int,
		EVerseCodeModelNodeKind::Function, EVerseCodeModelNodeKind::Block, EVerseCodeModelNodeKind::Operator,
		EVerseCodeModelNodeKind::Identifier, EVerseCodeModelNodeKind::Identifier, EVerseCodeModelNodeKind::Identifier };
	TestTrue(TEXT("Pre-order, fields then functions, values and bodies under them"), Kinds == Expected);

	int32 SkippedNum = 0;
	Subject->Visit([&SkippedNum](const FVerseCodeModelNode& Node)
	{
		++SkippedNum;
		return Node.GetNodeKind() == EVerseCodeModelNodeKind::Field ? EVerseCodeModelVisit::SkipChildren : EVerseCodeModelVisit::Continue;
	});
	TestEqual(TEXT("SkipChildren leaves the values out and goes on to the function"), SkippedNum, Expected.Num() - 3);

	int32 StoppedNum = 0;
	const EVerseCodeModelVisit Verdict = Subject->Visit([&StoppedNum](const FVerseCodeModelNode& Node)
	{
		++StoppedNum;
		return Node.GetNodeKind() == EVerseCodeModelNodeKind::Archetype ? EVerseCodeModelVisit::Stop : EVerseCodeModelVisit::Continue;
	});
	TestEqual(TEXT("Stop ends the walk"), StoppedNum, 3);
	TestEqual(TEXT("And says so"), Verdict, EVerseCodeModelVisit::Stop);

	// The name Count appears as an archetype member in the field and as an identifier in the body: one FindAll each.
	const TArray<FVerseCodeModelIdentifierExpr*> CountReads = Subject->FindAll<FVerseCodeModelIdentifierExpr>([](const FVerseCodeModelIdentifierExpr& Id) { return Id.GetName() == FName(TEXT("Count")); });
	TestEqual(TEXT("One Count identifier in the body"), CountReads.Num(), 1);
	TestTrue(TEXT("Which resolves to the part's field"), CountReads.Num() == 1 && CountReads[0]->GetReferentVersePath() == FTestScope::MakeTestVersePath(TEXT("visit_part/Count")));

	const TArray<FVerseCodeModelIntValue*> Ints = Subject->FindAll<FVerseCodeModelIntValue>();
	TestEqual(TEXT("Two int values: the archetype member and Limit"), Ints.Num(), 2);

	const TArray<FVerseCodeModelNode*> Modified = Subject->FindAll<FVerseCodeModelNode>([](const FVerseCodeModelNode& Node) { return Node.IsModified(); });
	TestTrue(TEXT("Nothing is modified"), Modified.IsEmpty());

	TestTrue(TEXT("An identifier's owning class"), CountReads.Num() == 1 && CountReads[0]->GetOwningClass() == Subject.Get());

	return true;
}

// -----------------------------------------------------------------------------------------------------
// A class's parent is its module; an inline module and the package are the same kind of node; a walk from a module
// reaches its submodules and classes, extracting every class it reaches even when the visitor skips them.
// -----------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelModuleNodeTest, "System.VerseCodeModel.Node.Module", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FVerseCodeModelModuleNodeTest::RunTest(const FString& Parameters)
{
	using namespace VerseCodeModelBodyTestsPrivate;

	const FTestScope Scope(TEXT(R"(
		module_base<public> := class:

		module_inner<public> := module:
		    module_a<public> := class(module_base):
		    module_b<public> := class:

		module_outer<public> := class(module_base):
	)"));

	if (!Scope.ReportCompiled(*this))
	{
		return false;
	}

	FVerseCodeModel& CodeModel = Scope.GetMutableCodeModel();
	// The test package's own path, which MakeTestVersePath cannot spell: it appends a step.
	const UE::Core::FVersePath PackagePath = GetVersePathParent(FTestScope::MakeTestVersePath(TEXT("module_base")));
	const TSharedPtr<FVerseCodeModelVerseModule> Package = CodeModel.FindModule(PackagePath).Pin();
	if (!TestNotNull(TEXT("The package is a module node"), Package.Get()))
	{
		return false;
	}

	TestEqual(TEXT("A module's kind"), Package->GetNodeKind(), EVerseCodeModelNodeKind::Module);
	TestTrue(TEXT("The package has no parent"), Package->GetParentNode() == nullptr);
	// A module answers as its classes do: the test snippet lives in memory, so neither is editable.
	TestEqual(TEXT("The module is editable exactly when its classes' source is"), Package->IsEditable(), CodeModel.Source().IsSourceTextEditable(FTestScope::MakeTestVersePath(TEXT("module_base"))));
	TestTrue(TEXT("Its path is its root"), Package->GetNodePath().IsSet() && Package->GetNodePath()->Steps.IsEmpty()
		&& Package->GetNodePath()->RootVersePath == PackagePath);
	TestEqual(TEXT("One submodule"), Package->GetSubmoduleVersePaths().Num(), 1);
	TestEqual(TEXT("Two classes directly in the package"), Package->GetClassVersePaths().Num(), 2);

	const TSharedPtr<FVerseCodeModelVerseModule> Inner = CodeModel.FindModule(FTestScope::MakeTestVersePath(TEXT("module_inner"))).Pin();
	if (!TestNotNull(TEXT("The inline module is a module node"), Inner.Get()))
	{
		return false;
	}

	TestEqual(TEXT("The same kind as the package"), Inner->GetNodeKind(), EVerseCodeModelNodeKind::Module);
	TestTrue(TEXT("Its parent is the package"), Inner->GetParentNode() == Package.Get());
	TestTrue(TEXT("Reached through the package too"), Package->GetSubmodule(FTestScope::MakeTestVersePath(TEXT("module_inner"))).Pin() == Inner);
	TestEqual(TEXT("Two classes in the inline module"), Inner->GetClassVersePaths().Num(), 2);
	TestFalse(TEXT("A class is not a module"), CodeModel.FindModule(FTestScope::MakeTestVersePath(TEXT("module_base"))).IsValid());

	// Nothing is extracted until asked.
	const int32 ExtractedBefore = CodeModel.Debug().GetMemoryReport().ExtractedSinceModelChangeNum;

	// A walk that skips every class reaches the modules and extracts the classes it stops at.
	TArray<FString> Visited;
	Package->Visit([&Visited](const FVerseCodeModelNode& Node)
	{
		if (const FVerseCodeModelClass* Class = CastNode<FVerseCodeModelClass>(&Node))
		{
			Visited.Add(TEXT("class ") + GetVersePathLeaf(Class->GetVersePath()));
			return EVerseCodeModelVisit::SkipChildren;
		}
		Visited.Add(TEXT("module ") + GetVersePathLeaf(static_cast<const FVerseCodeModelVerseModule&>(Node).GetVersePath()));
		return EVerseCodeModelVisit::Continue;
	});
	const TArray<FString> ExpectedVisit = { TEXT("module vcm_tests"), TEXT("module module_inner"), TEXT("class module_a"), TEXT("class module_b"), TEXT("class module_base"), TEXT("class module_outer") };
	TestTrue(TEXT("Submodules first, then classes, in path order"), Visited == ExpectedVisit);
	TestEqual(TEXT("The walk extracted the four classes"), CodeModel.Debug().GetMemoryReport().ExtractedSinceModelChangeNum - ExtractedBefore, 4);

	const TSharedPtr<FVerseCodeModelClass> ModuleA = Scope.FindSubjectClass(*this, TEXT("module_inner/module_a"));
	TestTrue(TEXT("A class's parent is its module"), ModuleA.IsValid() && ModuleA->GetParentNode() == Inner.Get());
	TestTrue(TEXT("A class owns itself"), ModuleA.IsValid() && ModuleA->GetOwningClass() == ModuleA.Get());
	TestTrue(TEXT("A module owns no class"), Inner->GetOwningClass() == nullptr);

	const TArray<TSharedRef<FVerseCodeModelClass>> Derived = Inner->GetClassesDerivedFrom(FTestScope::MakeTestVersePath(TEXT("module_base")));
	TestTrue(TEXT("The derived classes of the inline module"), Derived.Num() == 1 && Derived[0]->GetVersePath() == FTestScope::MakeTestVersePath(TEXT("module_inner/module_a")));
	TestEqual(TEXT("The package's own, the base itself included"), Package->GetClassesDerivedFrom(FTestScope::MakeTestVersePath(TEXT("module_base"))).Num(), 2);

	// The module node is kept through the build, as a held class is.
	if (!TestTrue(TEXT("Rebuilt"), Scope.Recompile()))
	{
		return false;
	}
	const TSharedPtr<FVerseCodeModelVerseModule> Again = CodeModel.FindModule(PackagePath).Pin();
	TestTrue(TEXT("And finds the node held through the build again"), Again.IsValid() && Again == Package);

	// The package and the inline module, both held here.
	const FVerseCodeModelMemoryReport Report = CodeModel.Debug().GetMemoryReport();
	TestTrue(TEXT("The memory report lists the module nodes"), Report.Caches.ContainsByPredicate([](const FVerseCodeModelCacheMemory& Cache) { return Cache.Name == FName("Model.ModuleInstances") && Cache.Num == 2; }));
	TestTrue(TEXT("And the reader's module children"), Report.Caches.ContainsByPredicate([](const FVerseCodeModelCacheMemory& Cache) { return Cache.Name == FName("Reader.ModuleChildrenCache"); }));

	return true;
}

#endif // WITH_AUTOMATION_TESTS
