// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_AUTOMATION_TESTS

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Nodes/VerseCodeModelClass.h"
#include "Nodes/VerseCodeModelExpression.h"
#include "Nodes/VerseCodeModelFunction.h"
#include "Shapes/VerseCodeModelShapes.h"
#include "Templates/SharedPointer.h"
#include "VerseCodeModel.h"
#include "VerseCodeModelTestScope.h"

namespace VerseCodeModelShapeTestsPrivate
{

using FTestScope = UE::VerseCodeModel::Tests::FVerseCodeModelTestScope;

/** Handlers of OnEvent: a guarded one, an opaque statement, one with a statement before its return, the deferral. */
const TCHAR* Snippet = TEXT(R"VCM(
	shp_event<public> := class:

	shp_kill<public> := class(shp_event):
	    Count<public>:int = 0

	shp_talk<public> := class(shp_event):
	    Npc<public>:string = ""

	shp_base<public> := class<abstract>:
	    var Seen<public>:int = 0
	    Make_shp_a<public>()<transacts>:shp_a = shp_a{}
	    Make_shp_b<public>()<transacts>:shp_b = shp_b{}
	    OnEvent<public>(Event:shp_event)<transacts>:shp_base = Make_shp_a()

	shp_a<public> := class(shp_base):
	    OnEvent<override>(Event:shp_event)<transacts>:shp_base =
	        if (E := shp_kill[Event], E.Count > 3):
	            return Make_shp_b()
	        set Seen += 1
	        if (T := shp_talk[Event]):
	            set Seen += 2
	            return Make_shp_a()
	        (super:)OnEvent(Event)

	shp_b<public> := class(shp_base):
)VCM");

FString TestPath(const TCHAR* Relative)
{
	return FTestScope::MakeTestVersePath(Relative).ToString();
}

/** The handler shape over the snippet: the canonical pattern, and a hand-written spelling with statements before the return. */
FString MakeHandlerJson()
{
	return FString::Printf(TEXT(R"VCM({
		"shape": "test_handler", "within": "OnEvent", "insert": "before-last",
		"pattern": "if ($E := $EventType[Event], $$$Guards):\n    return $Factory()",
		"alternatives": ["if ($E := $EventType[Event], $$$Guards):\n    $$$Before\n    return $Factory()"],
		"holes": {
			"EventType": { "kind": "Identifier", "constraint": { "subtype_of": "%s", "fallback": "name" }, "choices": "Types" },
			"Factory": { "kind": ["Identifier"], "constraints": [{ "subtype_of": "%s" }], "choices": "Functions" } },
		"defaults": { "E": "E" },
		"key": ["EventType", "Factory"],
		"hooks": ["OverrideOnCreate", "ClearBareOverride"] })VCM"), *TestPath(TEXT("shp_event")), *TestPath(TEXT("shp_base")));
}

/** The factory shape over the snippet's shp_base: a member pattern whose return type and archetype are one hole. */
FString MakeFactoryJson()
{
	return FString::Printf(TEXT(R"VCM({
		"shape": "test_factory", "within": "@Members",
		"pattern": "$Name<public>()<transacts>:$Type = $Type{}",
		"holes": { "Type": { "constraint": { "subtype_of": "%s" }, "choices": "Types" } },
		"key": ["Name"] })VCM"), *TestPath(TEXT("shp_base")));
}

bool MakeFactoryShape(FAutomationTestBase& Test, FVerseShape& OutShape)
{
	FText Error;
	const bool bParsed = FVerseShapes::FromJson(MakeFactoryJson(), OutShape, Error);
	Test.TestTrue(FString::Printf(TEXT("The factory shape reads from JSON (%s)"), *Error.ToString()), bParsed);
	return bParsed;
}

bool MakeHandlerShape(FAutomationTestBase& Test, FVerseShape& OutShape)
{
	FText Error;
	const bool bParsed = FVerseShapes::FromJson(MakeHandlerJson(), OutShape, Error);
	Test.TestTrue(FString::Printf(TEXT("The handler shape reads from JSON (%s)"), *Error.ToString()), bParsed);
	return bParsed;
}

const FVerseShapeBinding* Find(const FVerseShapeRow& Row, const TCHAR* Hole)
{
	return Row.FindBinding(FName(Hole));
}

FString TextOf(const FVerseShapeRow& Row, const TCHAR* Hole)
{
	const FVerseShapeBinding* Binding = Find(Row, Hole);
	return Binding != nullptr ? Binding->Text : FString(TEXT("<unbound>"));
}

} // namespace VerseCodeModelShapeTestsPrivate

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelShapePrePassTest, "System.VerseCodeModel.Shape.PrePass",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FVerseCodeModelShapePrePassTest::RunTest(const FString& Parameters)
{
	FString Reserved;
	FText Error;
	TestTrue(TEXT("Holes, sequences and the wildcard rewrite"), FVerseShapes::RewriteHoles(TEXT("if ($E := $EventType[Event], $$$Guards, $_):"), Reserved, Error));
	TestEqual(TEXT("Reserved spelling"), Reserved, FString(TEXT("if (vcm_hole_E := vcm_hole_EventType[Event], vcm_seq_Guards, vcm_any):")));

	TestTrue(TEXT("A '$' in a string or a comment is text"), FVerseShapes::RewriteHoles(TEXT("F(\"$5 \\\" $x\") # costs $Y"), Reserved, Error));
	TestEqual(TEXT("String and comment untouched"), Reserved, FString(TEXT("F(\"$5 \\\" $x\") # costs $Y")));

	TestFalse(TEXT("A '$' with no name is refused"), FVerseShapes::RewriteHoles(TEXT("F($ )"), Reserved, Error));
	TestFalse(TEXT("A name starting with a digit is refused"), FVerseShapes::RewriteHoles(TEXT("F($1)"), Reserved, Error));
	TestFalse(TEXT("A reserved name written by hand is refused"), FVerseShapes::RewriteHoles(TEXT("F(vcm_hole_X)"), Reserved, Error));
	TestFalse(TEXT("The refusal says why"), Error.IsEmpty());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelShapeCompileTest, "System.VerseCodeModel.Shape.Compile",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FVerseCodeModelShapeCompileTest::RunTest(const FString& Parameters)
{
	using namespace UE::VerseCodeModel;

	FVerseShapePattern Pattern;
	TArray<FVerseShapeHole> Holes;
	FText Error;
	if (!TestTrue(TEXT("The quest handler compiles"), FVerseShapes::CompilePattern(TEXT("if ($E := $EventType[Event], $$$Guards):\n    return $Factory()"), Pattern, Holes, Error)))
	{
		AddError(Error.ToString());
		return false;
	}

	TestEqual(TEXT("Holes in order of first use"), Holes.Num(), 4);
	TestEqual(TEXT("The definition name is a hole"), Holes.IsValidIndex(0) ? Holes[0].Name : NAME_None, FName(TEXT("E")));
	TestTrue(TEXT("Guards is a sequence"), Holes.IsValidIndex(2) && Holes[2].bSequence);

	const FVerseShapeNode& Root = Pattern.Root;
	TestTrue(TEXT("The root is an If node"), Root.Type == EVerseShapeNodeType::Node && Root.Kind == EVerseCodeModelNodeKind::If);
	const FVerseShapeSlot* Condition = Root.Slots.FindByPredicate([](const FVerseShapeSlot& Slot) { return Slot.Name == Slots::Condition; });
	const FVerseShapeNode* ConditionBlock = Condition != nullptr && Condition->Items.Num() == 1 ? &Condition->Items[0] : nullptr;
	const FVerseShapeSlot* ConditionList = ConditionBlock != nullptr && ConditionBlock->Slots.Num() == 1 ? &ConditionBlock->Slots[0] : nullptr;
	if (!TestTrue(TEXT("The conditions are a list of two"), ConditionList != nullptr && ConditionList->bList && ConditionList->Items.Num() == 2) || ConditionList == nullptr)
	{
		return false;
	}

	const FVerseShapeNode& EventBinding = ConditionList->Items[0];
	TestEqual(TEXT("The binding's name is a hole on the Name attribute, not a child"), EventBinding.AttributeHoles.FindRef(ShapeAttributes::Name), FName(TEXT("E")));
	TestFalse(TEXT("No Name test is left on the binding"), EventBinding.Attributes.Contains(ShapeAttributes::Name));
	TestTrue(TEXT("The sequence sits in the list"), ConditionList->Items[1].Type == EVerseShapeNodeType::Sequence && ConditionList->Items[1].HoleName == TEXT("Guards"));

	TestFalse(TEXT("A sequence hole outside a list is refused"), FVerseShapes::CompilePattern(TEXT("return $$$X"), Pattern, Holes, Error));
	TestFalse(TEXT("Part of a name is not a hole"), FVerseShapes::CompilePattern(TEXT("F(Make$X)"), Pattern, Holes, Error));
	TArray<FVerseShapeHole> MemberHoles;
	TestTrue(TEXT("An archetype argument's name may be a hole"), FVerseShapes::CompilePattern(TEXT("quest_step{$Member := 1}"), Pattern, MemberHoles, Error));
	TestTrue(TEXT("It binds the first argument's name"), Pattern.Root.AttributeHoles.FindRef(ShapeAttributes::ArgumentName(0)) == TEXT("Member"));
	TestFalse(TEXT("Two statements are not one pattern"), FVerseShapes::CompilePattern(TEXT("F()\nG()"), Pattern, Holes, Error));
	TArray<FVerseShapeHole> BareHoles;
	TestTrue(TEXT("A bare hole compiles: the shape decides whether it has structure"), FVerseShapes::CompilePattern(TEXT("$X"), Pattern, BareHoles, Error));
	FVerseShape BareShape;
	TestFalse(TEXT("A shape whose pattern is a bare hole with no kind or constraint is refused"), FVerseShapes::FromPattern(TEXT("bare"), TEXT("F"), TEXT("$X"), BareShape, Error));
	TestTrue(TEXT("A bare hole with a kind is a pattern of one element"), FVerseShapes::FromJson(TEXT("{\"shape\": \"names\", \"within\": \"F\", \"pattern\": \"$X\", \"holes\": {\"X\": {\"kind\": \"Identifier\"}}}"), BareShape, Error));

	TArray<FVerseShapeHole> QualifierHoles;
	TestTrue(TEXT("A qualifier and a declared type may be holes"), FVerseShapes::CompilePattern(TEXT("X : $Type = ($Q:)F()"), Pattern, QualifierHoles, Error));
	TestEqual(TEXT("Both holes are found"), QualifierHoles.Num(), 2);

	// A member pattern: a function declaration, its name, access and return type holes, its body the Statements slot.
	TArray<FVerseShapeHole> MemberPatternHoles;
	if (TestTrue(TEXT("A declaration compiles as a member pattern"), FVerseShapes::CompileMemberPattern(TEXT("$Name<$Access>()<transacts><decides>:$Type =\n    $$$Before\n    $R := $Type{Parent := Self}"), Pattern, MemberPatternHoles, Error)))
	{
		TestTrue(TEXT("The root is a Function node"), Pattern.Root.Type == EVerseShapeNodeType::Node && Pattern.Root.Kind == EVerseCodeModelNodeKind::Function);
		TestEqual(TEXT("Name, Access and ReturnType are holes"), Pattern.Root.AttributeHoles.Num(), 3);
		TestEqual(TEXT("The name hole"), Pattern.Root.AttributeHoles.FindRef(ShapeAttributes::Name), FName(TEXT("Name")));
		TestEqual(TEXT("The access hole"), Pattern.Root.AttributeHoles.FindRef(ShapeAttributes::Access), FName(TEXT("Access")));
		TestEqual(TEXT("The return type hole"), Pattern.Root.AttributeHoles.FindRef(ShapeAttributes::ReturnType), FName(TEXT("Type")));
		TestEqual(TEXT("The specifiers as written"), Pattern.Root.Attributes.FindRef(ShapeAttributes::Specifiers), FString(TEXT("transacts decides")));
		TestEqual(TEXT("The parameter list as written"), Pattern.Root.Attributes.FindRef(ShapeAttributes::ParameterText), FString(TEXT("()")));
		TestTrue(TEXT("The body is a Statements list of two"), Pattern.Root.Slots.Num() == 1 && Pattern.Root.Slots[0].bList && Pattern.Root.Slots[0].Items.Num() == 2);
		TestEqual(TEXT("Holes in order of first use, the body's included"), MemberPatternHoles.Num(), 5);
	}
	else
	{
		AddError(Error.ToString());
	}
	TestFalse(TEXT("A statement is not a member pattern"), FVerseShapes::CompileMemberPattern(TEXT("return $X"), Pattern, MemberPatternHoles, Error));
	TestFalse(TEXT("A hole in the parameter list is refused"), FVerseShapes::CompileMemberPattern(TEXT("F($P):void = {}"), Pattern, MemberPatternHoles, Error));
	TestFalse(TEXT("A hole among the specifiers is refused"), FVerseShapes::CompileMemberPattern(TEXT("F()<$S>:void = {}"), Pattern, MemberPatternHoles, Error));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelShapeJsonRoundTripTest, "System.VerseCodeModel.Shape.JsonRoundTrip",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FVerseCodeModelShapeJsonRoundTripTest::RunTest(const FString& Parameters)
{
	using namespace VerseCodeModelShapeTestsPrivate;

	FVerseShape Shape;
	if (!MakeHandlerShape(*this, Shape))
	{
		return false;
	}

	const FString Json = FVerseShapes::ToJson(Shape);
	FVerseShape Again;
	FText Error;
	if (!TestTrue(TEXT("The written JSON reads back"), FVerseShapes::FromJson(Json, Again, Error)))
	{
		AddError(Error.ToString());
		return false;
	}

	TestEqual(TEXT("Written again, the JSON is the same"), FVerseShapes::ToJson(Again), Json);
	TestEqual(TEXT("Name"), Again.Name, Shape.Name);
	TestEqual(TEXT("Within"), Again.Within, Shape.Within);
	TestEqual(TEXT("Insert"), Again.Insert, Shape.Insert);
	TestEqual(TEXT("Alternatives"), Again.Alternatives.Num(), 2);
	TestEqual(TEXT("Second pattern text"), Again.Alternatives.IsValidIndex(1) ? Again.Alternatives[1].Text : FString(), Shape.Alternatives[1].Text);
	TestEqual(TEXT("Holes"), Again.Holes.Num(), Shape.Holes.Num());
	const FVerseShapeHole* Factory = Again.FindHole(TEXT("Factory"));
	TestTrue(TEXT("Factory keeps its kind, constraint and choices"), Factory != nullptr && Factory->Kinds.Num() == 1 && Factory->Constraints.Num() == 1
		&& Factory->Constraints[0].Kind == EVerseShapeConstraintKind::SubtypeOf && Factory->Choices == TEXT("Functions"));
	TestEqual(TEXT("Defaults"), Again.Defaults.FindRef(TEXT("E")), FString(TEXT("E")));
	TestEqual(TEXT("Key"), Again.Key, Shape.Key);
	TestEqual(TEXT("Hooks"), Again.Hooks, Shape.Hooks);

	TestFalse(TEXT("A key naming no hole is refused"), FVerseShapes::FromJson(TEXT(R"VCM({"shape":"s","within":"F","pattern":"F($X)","key":["Y"]})VCM"), Again, Error));
	TestFalse(TEXT("A kind that is no expression kind is refused"), FVerseShapes::FromJson(TEXT(R"VCM({"shape":"s","within":"F","pattern":"F($X)","holes":{"X":{"kind":"Field"}}})VCM"), Again, Error));
	TestFalse(TEXT("A shape with no pattern is refused"), FVerseShapes::FromJson(TEXT(R"VCM({"shape":"s","within":"F"})VCM"), Again, Error));

	FVerseShape FromVerse;
	TestTrue(TEXT("The Verse-string front end gives a shape"), FVerseShapes::FromPattern(TEXT("calls"), TEXT("OnEvent"), TEXT("$Callee($$$Args)"), FromVerse, Error));
	TestEqual(TEXT("with its holes"), FromVerse.Holes.Num(), 2);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelShapeMatchBuiltTest, "System.VerseCodeModel.Shape.MatchBuiltTree",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FVerseCodeModelShapeMatchBuiltTest::RunTest(const FString& Parameters)
{
	using namespace VerseCodeModelShapeTestsPrivate;

	const FTestScope Scope(Snippet);
	FVerseShape Shape;
	const TSharedPtr<FVerseCodeModelClass> Class = Scope.ReportCompiled(*this) ? Scope.FindSubjectClass(*this, TEXT("shp_a")) : nullptr;
	if (!Class.IsValid() || !MakeHandlerShape(*this, Shape))
	{
		return false;
	}

	const FVerseShapeRead Read = FVerseShapes::Read(*Class, Shape);
	if (!TestEqual(TEXT("One row per statement of OnEvent"), Read.Rows.Num(), 4))
	{
		return false;
	}

	const FVerseShapeRow& Kill = Read.Rows[0];
	TestEqual(TEXT("The guarded handler matches the canonical pattern"), Kill.Alternative, 0);
	TestEqual(TEXT("E binds the definition's name"), TextOf(Kill, TEXT("E")), FString(TEXT("E")));
	TestEqual(TEXT("EventType binds the cast's type"), TextOf(Kill, TEXT("EventType")), FString(TEXT("shp_kill")));
	TestEqual(TEXT("Guards binds the guard"), TextOf(Kill, TEXT("Guards")), FString(TEXT("E.Count > 3")));
	TestEqual(TEXT("Factory binds the callee"), TextOf(Kill, TEXT("Factory")), FString(TEXT("Make_shp_b")));
	TestEqual(TEXT("The key is the event and the factory"), Kill.Key, FString(TEXT("shp_kill|Make_shp_b")));

	const FVerseShapeBinding* EventType = Find(Kill, TEXT("EventType"));
	TestTrue(TEXT("A built tree resolves the event type"), EventType != nullptr && EventType->Resolution == EVerseShapeResolution::Resolved
		&& EventType->Referent == FTestScope::MakeTestVersePath(TEXT("shp_kill")));

	// The pattern spells a square call; the built tree has a fallible cast there, which reads as one.
	const FVerseCodeModelNode* EventTypeNode = EventType != nullptr ? Class->FindDescendant(EventType->NodePaths[0]) : nullptr;
	TestTrue(TEXT("The built tree has a cast where the pattern has a call"), EventTypeNode != nullptr && EventTypeNode->GetParentNode() != nullptr && EventTypeNode->GetParentNode()->IsA<FVerseCodeModelCastExpr>());

	TestTrue(TEXT("The set statement is an opaque row"), Read.Rows[1].IsOpaque() && Read.Rows[1].Text == TEXT("set Seen += 1"));
	TestEqual(TEXT("The handler with a statement before its return matches the hand-written alternative"), Read.Rows[2].Alternative, 1);
	TestEqual(TEXT("whose statement binds Before"), TextOf(Read.Rows[2], TEXT("Before")), FString(TEXT("set Seen += 2")));
	TestTrue(TEXT("The deferral is an opaque row"), Read.Rows[3].IsOpaque());
	TestNotNull(TEXT("A row is found by key"), Read.FindRow(TEXT("shp_talk|Make_shp_a")));
	TestEqual(TEXT("Two matches"), Read.GetMatches().Num(), 2);

	const TSharedPtr<FVerseCodeModelClass> Other = Scope.FindSubjectClass(*this, TEXT("shp_b"));
	TestFalse(TEXT("A class that only inherits OnEvent has no container"), Other.IsValid() && FVerseShapes::Read(*Other, Shape).bHasContainer);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelShapeMatchTextTest, "System.VerseCodeModel.Shape.MatchTextReadTree",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FVerseCodeModelShapeMatchTextTest::RunTest(const FString& Parameters)
{
	using namespace VerseCodeModelShapeTestsPrivate;

	const FTestScope Scope(Snippet);
	FVerseShape Shape;
	const TSharedPtr<FVerseCodeModelClass> Class = Scope.ReportCompiled(*this) ? Scope.FindSubjectClass(*this, TEXT("shp_a")) : nullptr;
	const TSharedPtr<FVerseCodeModelFunction> OnEvent = Class.IsValid() ? Class->GetMutableFunctions()[0].ToSharedPtr() : nullptr;
	if (!OnEvent.IsValid() || !MakeHandlerShape(*this, Shape))
	{
		return false;
	}

	// A body set as text is read from the text alone: casts read as square calls and no name has a referent.
	const FString Body = OnEvent->GetBodyText().Replace(TEXT("set Seen += 1"), TEXT("set Seen += 5"));
	if (!TestTrue(TEXT("The body takes the text"), OnEvent->SetBodyText(Body)))
	{
		return false;
	}

	const FVerseShapeRead Read = FVerseShapes::Read(*Class, Shape);
	if (!TestEqual(TEXT("Still one row per statement"), Read.Rows.Num(), 4))
	{
		return false;
	}

	const FVerseShapeRow& Kill = Read.Rows[0];
	TestEqual(TEXT("The handler still matches"), Kill.Alternative, 0);
	const FVerseShapeBinding* EventType = Find(Kill, TEXT("EventType"));
	const FVerseCodeModelNode* EventTypeNode = EventType != nullptr ? Class->FindDescendant(EventType->NodePaths[0]) : nullptr;
	TestTrue(TEXT("The text-read tree has a square call"), EventTypeNode != nullptr && EventTypeNode->GetParentNode() != nullptr && EventTypeNode->GetParentNode()->IsA<FVerseCodeModelInvocationExpr>());
	TestTrue(TEXT("The event type is found by name"), EventType != nullptr && EventType->Resolution == EVerseShapeResolution::ByName && EventType->Referent == FTestScope::MakeTestVersePath(TEXT("shp_kill")));
	const FVerseShapeBinding* Factory = Find(Kill, TEXT("Factory"));
	TestTrue(TEXT("The factory is found by name"), Factory != nullptr && Factory->Resolution == EVerseShapeResolution::ByName);
	TestEqual(TEXT("The talk handler still matches the alternative"), Read.Rows[2].Alternative, 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelShapeConstraintTest, "System.VerseCodeModel.Shape.Constraints",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FVerseCodeModelShapeConstraintTest::RunTest(const FString& Parameters)
{
	using namespace VerseCodeModelShapeTestsPrivate;

	const FTestScope Scope(Snippet);
	FVerseShape Shape;
	const TSharedPtr<FVerseCodeModelClass> Class = Scope.ReportCompiled(*this) ? Scope.FindSubjectClass(*this, TEXT("shp_a")) : nullptr;
	if (!Class.IsValid() || !MakeHandlerShape(*this, Shape))
	{
		return false;
	}

	auto MatchCount = [&Class](const FVerseShape& Constrained) { return FVerseShapes::Read(*Class, Constrained).GetMatches().Num(); };
	FVerseShapeHole* Factory = const_cast<FVerseShapeHole*>(Shape.FindHole(TEXT("Factory")));

	Factory->Constraints = {FVerseShapeConstraint{EVerseShapeConstraintKind::RefersTo, TestPath(TEXT("shp_base/Make_shp_b"))}};
	TestEqual(TEXT("RefersTo keeps the handler naming that factory"), MatchCount(Shape), 1);

	Factory->Constraints = {FVerseShapeConstraint{EVerseShapeConstraintKind::Spells, TEXT("Make_shp_a")}};
	TestEqual(TEXT("Spells compares the text"), MatchCount(Shape), 1);

	Factory->Constraints = {FVerseShapeConstraint{EVerseShapeConstraintKind::SubtypeOf, TestPath(TEXT("shp_event"))}};
	TestEqual(TEXT("No factory returns an event"), MatchCount(Shape), 0);

	Factory->Constraints = {FVerseShapeConstraint{EVerseShapeConstraintKind::Native, TEXT("Test.FactoryIsB")}};
	FVerseShapeNative Native;
	Native.Predicate = [](const FVerseShapeNativeContext& Context)
	{
		return Context.Binding.Text == TEXT("Make_shp_b") ? EVerseShapeVerdict::Yes : EVerseShapeVerdict::Unknown;
	};
	FVerseShapeNatives::Register(TEXT("Test.FactoryIsB"), Native);
	TestEqual(TEXT("A native's Unknown falls back to accept under name"), MatchCount(Shape), 2);
	Shape.Holes.FindByPredicate([](const FVerseShapeHole& Hole) { return Hole.Name == TEXT("Factory"); })->Constraints[0].Fallback = EVerseShapeFallback::Reject;
	TestEqual(TEXT("and to refuse under reject"), MatchCount(Shape), 1);
	FVerseShapeNatives::Unregister(TEXT("Test.FactoryIsB"));
	TestEqual(TEXT("A native nothing registers matches nothing"), MatchCount(Shape), 0);

	Factory->Constraints = {FVerseShapeConstraint{EVerseShapeConstraintKind::Same, TEXT("EventType")}};
	TestEqual(TEXT("Same compares two holes"), MatchCount(Shape), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelShapeNodeTypesTest, "System.VerseCodeModel.Shape.AnyOfNotAny",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FVerseCodeModelShapeNodeTypesTest::RunTest(const FString& Parameters)
{
	using namespace VerseCodeModelShapeTestsPrivate;

	const FTestScope Scope(Snippet);
	const TSharedPtr<FVerseCodeModelClass> Class = Scope.ReportCompiled(*this) ? Scope.FindSubjectClass(*this, TEXT("shp_a")) : nullptr;
	FVerseShape Shape;
	FText Error;
	if (!Class.IsValid() || !TestTrue(TEXT("The base pattern compiles"), FVerseShapes::FromPattern(TEXT("calls"), TEXT("OnEvent"), TEXT("($_:)OnEvent($Arg)"), Shape, Error)))
	{
		return false;
	}
	TestEqual(TEXT("`$_` as a qualifier matches the deferral"), FVerseShapes::Read(*Class, Shape).GetMatches().Num(), 1);

	// AnyOf over an `if` and a `set`, built by hand: the JSON front end has no syntax for nested choices.
	FVerseShapePattern If;
	FVerseShapePattern Set;
	TestTrue(TEXT("if compiles"), FVerseShapes::CompilePattern(TEXT("if ($E := $T[Event], $$$G):\n    $$$Body"), If, Shape.Holes, Error));
	TestTrue(TEXT("set compiles"), FVerseShapes::CompilePattern(TEXT("set $Target += $Amount"), Set, Shape.Holes, Error));
	FVerseShapeNode AnyOf;
	AnyOf.Type = EVerseShapeNodeType::AnyOf;
	AnyOf.Options = {If.Root, Set.Root};
	Shape.Alternatives[0].Root = AnyOf;
	TestEqual(TEXT("AnyOf matches the two handlers and the set"), FVerseShapes::Read(*Class, Shape).GetMatches().Num(), 3);

	FVerseShapeNode Not;
	Not.Type = EVerseShapeNodeType::Not;
	Not.Options = {AnyOf};
	Shape.Alternatives[0].Root = Not;
	const FVerseShapeRead Negated = FVerseShapes::Read(*Class, Shape);
	TestEqual(TEXT("Not matches the one statement AnyOf does not"), Negated.GetMatches().Num(), 1);
	TestTrue(TEXT("that is the deferral"), Negated.Rows.IsValidIndex(3) && !Negated.Rows[3].IsOpaque());

	FVerseShapeNode Any;
	Any.Type = EVerseShapeNodeType::Any;
	Shape.Alternatives[0].Root = Any;
	TestEqual(TEXT("Any matches every statement"), FVerseShapes::Read(*Class, Shape).GetMatches().Num(), 4);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelShapeInstantiateTest, "System.VerseCodeModel.Shape.Instantiate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FVerseCodeModelShapeInstantiateTest::RunTest(const FString& Parameters)
{
	FVerseShape Shape;
	FText Error;
	if (!TestTrue(TEXT("The transition-like pattern compiles"), FVerseShapes::FromPattern(TEXT("t"), TEXT("OnReceive"),
		TEXT("if:\n    $E := $EventType[StateEvent]\n    $$$Guards\n    $R := $Factory[]\nthen:\n    $$$Then"), Shape, Error)))
	{
		return false;
	}
	Shape.Defaults.Add(TEXT("E"), TEXT("TypedEvent"));
	Shape.Defaults.Add(TEXT("R"), TEXT("ResultState"));
	Shape.Defaults.Add(TEXT("Then"), TEXT("TransitionUnder($R.Leaves)\nreturn state_receive_result.Consume"));

	TMap<FName, FString> Values;
	Values.Add(TEXT("EventType"), TEXT("tick_event"));
	Values.Add(TEXT("Factory"), TEXT("Parent.Make_b"));
	FString Text;
	TestTrue(TEXT("Instantiates with defaults, an empty sequence on its own line dropped"), FVerseShapes::Instantiate(Shape, 0, Values, Text, Error));
	TestEqual(TEXT("Text"), Text, FString(TEXT("if:\n    TypedEvent := tick_event[StateEvent]\n    ResultState := Parent.Make_b[]\nthen:\n    TransitionUnder(ResultState.Leaves)\n    return state_receive_result.Consume")));

	Values.Add(TEXT("Guards"), TEXT("TypedEvent.X > 0\nTypedEvent.Y > 0"));
	TestTrue(TEXT("A sequence takes one line per line"), FVerseShapes::Instantiate(Shape, 0, Values, Text, Error));
	TestTrue(TEXT("both guards"), Text.Contains(TEXT("    TypedEvent.X > 0\n    TypedEvent.Y > 0\n")));

	FVerseShape Inline;
	TestTrue(TEXT("Inline pattern"), FVerseShapes::FromPattern(TEXT("q"), TEXT("OnEvent"), TEXT("if ($E := $T[Event], $$$Guards):\n    return $F()"), Inline, Error));
	TMap<FName, FString> InlineValues;
	InlineValues.Add(TEXT("E"), TEXT("E"));
	InlineValues.Add(TEXT("T"), TEXT("kill"));
	InlineValues.Add(TEXT("F"), TEXT("Make_x"));
	TestTrue(TEXT("An empty inline sequence takes its comma with it"), FVerseShapes::Instantiate(Inline, 0, InlineValues, Text, Error));
	TestEqual(TEXT("Inline text"), Text, FString(TEXT("if (E := kill[Event]):\n    return Make_x()")));
	InlineValues.Remove(TEXT("F"));
	TestFalse(TEXT("A hole with neither value nor default is refused"), FVerseShapes::Instantiate(Inline, 0, InlineValues, Text, Error));

	FVerseShape Leading;
	TestTrue(TEXT("Leading sequence pattern"), FVerseShapes::FromPattern(TEXT("l"), TEXT("OnEvent"), TEXT("Foo($$$Lead, $X)"), Leading, Error));
	TMap<FName, FString> LeadingValues;
	LeadingValues.Add(TEXT("X"), TEXT("x"));
	TestTrue(TEXT("An empty leading sequence"), FVerseShapes::Instantiate(Leading, 0, LeadingValues, Text, Error));
	TestEqual(TEXT("takes the comma after it"), Text, FString(TEXT("Foo(x)")));

	// Holes only another alternative uses need no value; defaults naming defaults expand in any order.
	FVerseShape Two;
	TestTrue(TEXT("First alternative"), FVerseShapes::FromPattern(TEXT("two"), TEXT("OnEvent"), TEXT("F($A)"), Two, Error));
	TestTrue(TEXT("Second alternative"), FVerseShapes::CompilePattern(TEXT("G($A, $Only)"), Two.Alternatives.AddDefaulted_GetRef(), Two.Holes, Error));
	TestTrue(TEXT("Instantiates without the other alternative's hole"), FVerseShapes::Instantiate(Two, 0, InlineValues.Contains(TEXT("A")) ? InlineValues : TMap<FName, FString>({{TEXT("A"), TEXT("\"$Price\"")}}), Text, Error));
	TestEqual(TEXT("and leaves a caller's `$` as written"), Text, FString(TEXT("F(\"$Price\")")));

	FVerseShape Chain;
	TestTrue(TEXT("Chain pattern"), FVerseShapes::FromPattern(TEXT("chain"), TEXT("OnEvent"), TEXT("F($A, $C, $B)"), Chain, Error));
	Chain.Defaults.Add(TEXT("A"), TEXT("$B"));
	Chain.Defaults.Add(TEXT("B"), TEXT("$C"));
	Chain.Defaults.Add(TEXT("C"), TEXT("c"));
	TestTrue(TEXT("A chain of defaults"), FVerseShapes::Instantiate(Chain, 0, TMap<FName, FString>(), Text, Error));
	TestEqual(TEXT("expands whatever the hole order"), Text, FString(TEXT("F(c, c, c)")));

	TArray<FVerseShapeHole> CaseHoles;
	FVerseShapePattern CasePattern;
	TestFalse(TEXT("Holes differing only in case are refused"), FVerseShapes::CompilePattern(TEXT("F($a, $A)"), CasePattern, CaseHoles, Error));
	TArray<FVerseShapeHole> AnyHoles;
	TestTrue(TEXT("`$$$_` compiles"), FVerseShapes::CompilePattern(TEXT("F($$$_)"), CasePattern, AnyHoles, Error));
	TestTrue(TEXT("as an unnamed sequence"), AnyHoles.IsEmpty());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelShapeChoicesTest, "System.VerseCodeModel.Shape.ChoicesAndKeys",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FVerseCodeModelShapeChoicesTest::RunTest(const FString& Parameters)
{
	using namespace VerseCodeModelShapeTestsPrivate;

	const FTestScope Scope(Snippet);
	FVerseShape Shape;
	const TSharedPtr<FVerseCodeModelClass> Class = Scope.ReportCompiled(*this) ? Scope.FindSubjectClass(*this, TEXT("shp_a")) : nullptr;
	if (!Class.IsValid() || !MakeHandlerShape(*this, Shape))
	{
		return false;
	}

	auto Labels = [](const TArray<FVerseShapeChoice>& Choices)
	{
		TArray<FString> Texts;
		for (const FVerseShapeChoice& Choice : Choices)
		{
			Texts.Add(Choice.Text);
		}
		return FString::Join(Texts, TEXT(","));
	};
	TestEqual(TEXT("Event types: the classes deriving from shp_event"), Labels(FVerseShapes::GetChoices(*Class, Shape, TEXT("EventType"))), FString(TEXT("shp_kill,shp_talk")));
	TestEqual(TEXT("Factories: the functions returning a class deriving from shp_base"), Labels(FVerseShapes::GetChoices(*Class, Shape, TEXT("Factory"))), FString(TEXT("Make_shp_a,Make_shp_b")));

	// A shape that declares no key keys its rows by position.
	Shape.Key.Reset();
	const FVerseShapeRead Read = FVerseShapes::Read(*Class, Shape);
	TestEqual(TEXT("Keyless: the first match by position"), Read.Rows[0].Key, FString(TEXT("0")));
	TestEqual(TEXT("Keyless: the second match by position"), Read.Rows[2].Key, FString(TEXT("2")));
	TestTrue(TEXT("An opaque row has no key"), Read.Rows[1].Key.IsEmpty());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelShapeMemberRowsTest, "System.VerseCodeModel.Shape.MemberRows",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FVerseCodeModelShapeMemberRowsTest::RunTest(const FString& Parameters)
{
	using namespace VerseCodeModelShapeTestsPrivate;

	const FTestScope Scope(Snippet);
	FVerseShape Shape;
	const TSharedPtr<FVerseCodeModelClass> Class = Scope.ReportCompiled(*this) ? Scope.FindSubjectClass(*this, TEXT("shp_base")) : nullptr;
	if (!Class.IsValid() || !MakeFactoryShape(*this, Shape))
	{
		return false;
	}
	TestTrue(TEXT("The shape reads members"), FVerseShapes::IsMemberShape(Shape));

	FVerseShape Again;
	FText Error;
	TestTrue(TEXT("The member shape round-trips through JSON"), FVerseShapes::FromJson(FVerseShapes::ToJson(Shape), Again, Error) && Again.Alternatives.Num() == 1 && Again.Alternatives[0].Root.Kind == EVerseCodeModelNodeKind::Function);

	// The class's own members, fields first: Seen, Make_shp_a, Make_shp_b, OnEvent.
	const FVerseShapeRead Read = FVerseShapes::Read(*Class, Shape);
	TestTrue(TEXT("A class always has its members as a container"), Read.bHasContainer);
	TestEqual(TEXT("The container is the class"), Read.ContainerPath.ToString(), FString());
	if (!TestEqual(TEXT("One row per member"), Read.Rows.Num(), 4))
	{
		return false;
	}
	TestTrue(TEXT("The field is an opaque row"), Read.Rows[0].IsOpaque() && Read.Rows[0].Text.Contains(TEXT("Seen")));
	TestEqual(TEXT("A factory matches"), Read.Rows[1].Alternative, 0);
	TestEqual(TEXT("Name binds the function's name"), TextOf(Read.Rows[1], TEXT("Name")), FString(TEXT("Make_shp_a")));
	TestEqual(TEXT("Type binds the return type and the archetype, one text"), TextOf(Read.Rows[1], TEXT("Type")), FString(TEXT("shp_a")));
	TestEqual(TEXT("The row's key"), Read.Rows[1].Key, FString(TEXT("Make_shp_a")));
	TestEqual(TEXT("The row's text is the declaration"), FVerseShapes::NormalizeText(Read.Rows[1].Text), FString(TEXT("Make_shp_a<public>()<transacts>:shp_a=shp_a{}")));
	TestEqual(TEXT("The row's path is the member's"), Read.Rows[1].NodePath.ToString(), FString(TEXT("Make_shp_a")));
	TestEqual(TEXT("The second factory"), Read.Rows[2].Key, FString(TEXT("Make_shp_b")));
	TestTrue(TEXT("A function of another shape is opaque"), Read.Rows[3].IsOpaque() && Read.Rows[3].Text.StartsWith(TEXT("OnEvent")));

	const FVerseShapeBinding* Type = Find(Read.Rows[1], TEXT("Type"));
	TestTrue(TEXT("The archetype's type is the binding's referent"), Type != nullptr && Type->Referent == FTestScope::MakeTestVersePath(TEXT("shp_a")));
	TestTrue(TEXT("Type binds two places: the return type on the function, the archetype in the body"), Type != nullptr && Type->NodePaths.Num() == 2);

	TArray<FString> Choices;
	for (const FVerseShapeChoice& Choice : FVerseShapes::GetChoices(*Class, Shape, TEXT("Type")))
	{
		Choices.Add(Choice.Text);
	}
	TestEqual(TEXT("Types: the classes deriving from shp_base"), FString::Join(Choices, TEXT(",")), FString(TEXT("shp_a,shp_b")));

	FString Text;
	TMap<FName, FString> Values;
	Values.Add(TEXT("Name"), TEXT("Make_other"));
	Values.Add(TEXT("Type"), TEXT("shp_b"));
	TestTrue(TEXT("A member row instantiates as a declaration"), FVerseShapes::Instantiate(Shape, 0, Values, Text, Error));
	TestEqual(TEXT("with its holes filled"), Text, FString(TEXT("Make_other<public>()<transacts>:shp_b = shp_b{}")));

	// A subclass declares no factory of its own: every member is opaque, and an inherited one is no row.
	const TSharedPtr<FVerseCodeModelClass> Sub = Scope.FindSubjectClass(*this, TEXT("shp_a"));
	const FVerseShapeRead SubRead = Sub.IsValid() ? FVerseShapes::Read(*Sub, Shape) : FVerseShapeRead();
	TestTrue(TEXT("shp_a's one member is its OnEvent override, opaque"), SubRead.Rows.Num() == 1 && SubRead.Rows[0].IsOpaque());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVerseCodeModelShapeLoopDomainTest, "System.VerseCodeModel.Shape.LoopDomain",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FVerseCodeModelShapeLoopDomainTest::RunTest(const FString& Parameters)
{
	using namespace VerseCodeModelShapeTestsPrivate;

	const FTestScope Scope(TEXT(R"VCM(
		shp_loops<public> := class:
		    var Seen<public>:int = 0
		    Items<public>:[]int = array{1, 2}
		    Others<public>:[]int = array{3}
		    Run<public>()<transacts>:void =
		        for (I : Items):
		            set Seen += I
		        for (I : Others):
		            set Seen += I
	)VCM"));
	const TSharedPtr<FVerseCodeModelClass> Class = Scope.ReportCompiled(*this) ? Scope.FindSubjectClass(*this, TEXT("shp_loops")) : nullptr;
	const TSharedPtr<FVerseCodeModelFunction> Run = Class.IsValid() ? Class->GetMutableFunction(TEXT("Run")).Pin() : nullptr;
	FVerseShape Spelled;
	FVerseShape Held;
	FText Error;
	if (!TestNotNull(TEXT("Run is declared"), Run.Get())
		|| !TestTrue(TEXT("The spelled-domain pattern compiles"), FVerseShapes::FromPattern(TEXT("items"), TEXT("Run"), TEXT("for ($I : Items):\n    $$$Body"), Spelled, Error))
		|| !TestTrue(TEXT("The domain-hole pattern compiles"), FVerseShapes::FromPattern(TEXT("loops"), TEXT("Run"), TEXT("for ($I : $Source):\n    $$$Body"), Held, Error)))
	{
		return false;
	}

	// The same reads over the built tree, then over the tree read back from the text.
	for (const TCHAR* Tree : {TEXT("built"), TEXT("text-read")})
	{
		if (FCString::Strcmp(Tree, TEXT("text-read")) == 0 && !TestTrue(TEXT("The body takes the text"), Run->SetBodyText(Run->GetBodyText().Replace(TEXT("Seen += I"), TEXT("Seen += 2 * I")))))
		{
			return false;
		}

		const FVerseShapeRead SpelledRead = FVerseShapes::Read(*Class, Spelled);
		TestTrue(FString::Printf(TEXT("%s: a pattern's domain tells the two loops apart"), Tree),
			SpelledRead.Rows.Num() == 2 && !SpelledRead.Rows[0].IsOpaque() && SpelledRead.Rows[1].IsOpaque());

		const FVerseShapeRead HeldRead = FVerseShapes::Read(*Class, Held);
		TestTrue(FString::Printf(TEXT("%s: a hole binds each loop's domain"), Tree),
			HeldRead.Rows.Num() == 2 && TextOf(HeldRead.Rows[0], TEXT("Source")) == TEXT("Items") && TextOf(HeldRead.Rows[1], TEXT("Source")) == TEXT("Others"));
	}

	// A generator's domain takes the place of its declared type, so the type cannot be set alongside it.
	const TSharedPtr<FVerseCodeModelExpr> Loop = FVerseCodeModelExpr::ParseExprText(TEXT("for (I : Items):\n    I"));
	const TArray<FVerseCodeModelDefinitionExpr*> Generators = Loop.IsValid() ? Loop->FindAll<FVerseCodeModelDefinitionExpr>() : TArray<FVerseCodeModelDefinitionExpr*>();
	if (TestEqual(TEXT("One generator"), Generators.Num(), 1))
	{
		TestFalse(TEXT("A generator refuses a declared type"), Generators[0]->SetDeclaredTypeText(TEXT("int")));
		TestTrue(TEXT("and keeps none"), Generators[0]->GetDeclaredTypeText().IsEmpty());
	}
	return true;
}

#endif // WITH_AUTOMATION_TESTS
