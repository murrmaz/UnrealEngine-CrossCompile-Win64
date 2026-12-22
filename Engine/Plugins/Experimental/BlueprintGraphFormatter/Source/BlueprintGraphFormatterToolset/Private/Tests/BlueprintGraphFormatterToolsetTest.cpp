// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "BlueprintGraphFormatterToolset.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraphNode_Comment.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "GameFramework/Actor.h"
#include "K2Node_CallFunction.h"
#include "K2Node_CustomEvent.h"
#include "K2Node_Knot.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "ToolsetRegistry/ToolCallExceptionHandler.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"

#if WITH_DEV_AUTOMATION_TESTS

BEGIN_DEFINE_SPEC(FBlueprintGraphFormatterToolsetSpec, "AIAssistant.Toolsets.BlueprintGraphFormatterToolset",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

	FString CaptureError(TFunction<void()> Body)
	{
		UE::ToolsetRegistry::FToolCallExceptionHandler ExceptionHandler;
		ExceptionHandler.CaptureErrorsIn(MoveTemp(Body));
		return ExceptionHandler.GetException();
	}

	static int32 CountOutcomes(const FBlueprintGraphFormatSummary& Summary)
	{
		return Summary.Formatted + Summary.AlreadyFormatted + Summary.Skipped + Summary.Failed;
	}

	/** The tooltip that agents read as the tool's description, built from the function's doc comment. */
	static FString GetToolDescription(const TCHAR* FunctionName)
	{
		const UFunction* Function = UBlueprintGraphFormatterToolset::StaticClass()->FindFunctionByName(FunctionName);
		return Function ? Function->GetToolTipText().ToString() : FString();
	}

	TStrongObjectPtr<UBlueprint> Blueprint;
END_DEFINE_SPEC(FBlueprintGraphFormatterToolsetSpec)

void FBlueprintGraphFormatterToolsetSpec::Define()
{
	BeforeEach([this]()
	{
		// The previous It's Blueprint may not be collected yet, and CreateBlueprint asserts on a name clash, so use a unique name.
		const FName BlueprintName = MakeUniqueObjectName(GetTransientPackage(), UBlueprint::StaticClass(), TEXT("BP_FormatterToolsetTest"));
		Blueprint.Reset(FKismetEditorUtilities::CreateBlueprint(AActor::StaticClass(), GetTransientPackage(), BlueprintName,
			BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass()));
	});

	AfterEach([this]()
	{
		if (Blueprint.IsValid())
		{
			// Unhash the Blueprint and both its classes now so garbage collection can take them. The skeleton class
			// points back at the Blueprint, so leaving it alive keeps the Blueprint reachable.
			for (UClass* Class : { Blueprint->GeneratedClass.Get(), Blueprint->SkeletonGeneratedClass.Get() })
			{
				if (Class)
				{
					Class->ClearFlags(RF_Standalone);
					Class->MarkAsGarbage();
				}
			}
			Blueprint->ClearFlags(RF_Standalone);
			Blueprint->MarkAsGarbage();
		}
		Blueprint.Reset();
	});

	Describe("FormatGraph", [this]()
	{
		It("accounts for exactly one graph when the name matches", [this]()
		{
			const FBlueprintGraphFormatSummary Summary = UBlueprintGraphFormatterToolset::FormatGraph(Blueprint.Get(), TEXT("EventGraph"));
			TestEqual(TEXT("One graph considered"), CountOutcomes(Summary), 1);
		});

		It("matches graph names case-insensitively", [this]()
		{
			const FBlueprintGraphFormatSummary Summary = UBlueprintGraphFormatterToolset::FormatGraph(Blueprint.Get(), TEXT("eventgraph"));
			TestEqual(TEXT("One graph considered"), CountOutcomes(Summary), 1);
		});

		It("raises when the Blueprint is null", [this]()
		{
			const FString Error = CaptureError([]() { UBlueprintGraphFormatterToolset::FormatGraph(nullptr, TEXT("EventGraph")); });
			TestTrue(TEXT("Error mentions the Blueprint"), Error.Contains(TEXT("Blueprint must not be null")));
		});

		It("raises when no graph has the name", [this]()
		{
			const FString Error = CaptureError([this]() { UBlueprintGraphFormatterToolset::FormatGraph(Blueprint.Get(), TEXT("NoSuchGraph")); });
			TestTrue(TEXT("Error names the missing graph"), Error.Contains(TEXT("NoSuchGraph")));
		});

		It("points agents adding nodes to FormatNodes", [this]()
		{
			TestTrue(TEXT("Tool description names FormatNodes"), GetToolDescription(TEXT("FormatGraph")).Contains(TEXT("FormatNodes")));
		});
	});

	Describe("FormatAllGraphs", [this]()
	{
		It("accounts for every event graph", [this]()
		{
			const FBlueprintGraphFormatSummary Summary = UBlueprintGraphFormatterToolset::FormatAllGraphs(Blueprint.Get());
			TestEqual(TEXT("Every graph considered"), CountOutcomes(Summary), Blueprint->UbergraphPages.Num() + Blueprint->FunctionGraphs.Num() + Blueprint->MacroGraphs.Num());
			TestEqual(TEXT("Nothing failed"), Summary.Failed, 0);
		});

		It("raises when the Blueprint is null", [this]()
		{
			const FString Error = CaptureError([]() { UBlueprintGraphFormatterToolset::FormatAllGraphs(nullptr); });
			TestTrue(TEXT("Error mentions the Blueprint"), Error.Contains(TEXT("Blueprint must not be null")));
		});

		It("points agents adding nodes to FormatNodes", [this]()
		{
			TestTrue(TEXT("Tool description names FormatNodes"), GetToolDescription(TEXT("FormatAllGraphs")).Contains(TEXT("FormatNodes")));
		});
	});

	Describe("FormatNodes", [this]()
	{
		It("leaves every node outside the selected node's block where it was", [this]()
		{
			UEdGraph* EventGraph = FBlueprintEditorUtils::FindEventGraph(Blueprint.Get());
			if (!TestNotNull(TEXT("Event graph"), EventGraph) || !TestTrue(TEXT("Graph has nodes"), EventGraph->Nodes.Num() > 0))
			{
				return;
			}
			// Each default event sits alone, so the other events are in other blocks (or in none) and must not move.
			UEdGraphNode* Picked = EventGraph->Nodes[0];
			TMap<UEdGraphNode*, FIntPoint> Before;
			for (UEdGraphNode* Node : EventGraph->Nodes)
			{
				Before.Add(Node, FIntPoint(Node->NodePosX, Node->NodePosY));
			}

			const FBlueprintGraphFormatSummary Summary = UBlueprintGraphFormatterToolset::FormatNodes(Blueprint.Get(), TEXT("EventGraph"), { Picked });
			TestEqual(TEXT("One graph considered"), CountOutcomes(Summary), 1);
			TestEqual(TEXT("Nothing failed"), Summary.Failed, 0);
			for (const TPair<UEdGraphNode*, FIntPoint>& Entry : Before)
			{
				if (Entry.Key != Picked)
				{
					TestEqual(TEXT("Unselected node kept its position"), FIntPoint(Entry.Key->NodePosX, Entry.Key->NodePosY), Entry.Value);
				}
			}
		});

		It("leaves a reroute in an unselected block where it was", [this]()
		{
			// Block A runs through a reroute parked far from its consumer, so a format of block A pulls the knot next to
			// its Print String. Formatting block B must leave it alone: the headless knot pass used to walk every knot.
			UEdGraph* EventGraph = FBlueprintEditorUtils::FindEventGraph(Blueprint.Get());
			const UEdGraphSchema_K2* Schema = GetDefault<UEdGraphSchema_K2>();
			const auto AddCustomEvent = [EventGraph](const TCHAR* Name, int32 X, int32 Y)
			{
				UK2Node_CustomEvent* Event = NewObject<UK2Node_CustomEvent>(EventGraph);
				Event->CustomFunctionName = Name;
				Event->CreateNewGuid();
				Event->NodePosX = X;
				Event->NodePosY = Y;
				EventGraph->AddNode(Event, false, false);
				Event->AllocateDefaultPins();
				return Event;
			};
			const auto AddPrintString = [EventGraph](int32 X, int32 Y)
			{
				UK2Node_CallFunction* Call = NewObject<UK2Node_CallFunction>(EventGraph);
				Call->FunctionReference.SetExternalMember(GET_FUNCTION_NAME_CHECKED(UKismetSystemLibrary, PrintString), UKismetSystemLibrary::StaticClass());
				Call->CreateNewGuid();
				Call->NodePosX = X;
				Call->NodePosY = Y;
				EventGraph->AddNode(Call, false, false);
				Call->AllocateDefaultPins();
				return Call;
			};
			UK2Node_CustomEvent* EventA = AddCustomEvent(TEXT("KnotBlock"), 0, 2000);
			UK2Node_CallFunction* PrintA = AddPrintString(400, 2000);
			UK2Node_Knot* Knot = NewObject<UK2Node_Knot>(EventGraph);
			Knot->CreateNewGuid();
			Knot->NodePosX = 900;
			Knot->NodePosY = 2400;
			EventGraph->AddNode(Knot, false, false);
			Knot->AllocateDefaultPins();
			UK2Node_CustomEvent* EventB = AddCustomEvent(TEXT("OtherBlock"), 0, 3000);
			UK2Node_CallFunction* PrintB = AddPrintString(900, 3100);
			TestTrue(TEXT("Event A feeds the reroute"), Schema->TryCreateConnection(EventA->FindPin(UEdGraphSchema_K2::PN_Then), Knot->GetInputPin()));
			TestTrue(TEXT("Reroute feeds Print A"), Schema->TryCreateConnection(Knot->GetOutputPin(), PrintA->FindPin(UEdGraphSchema_K2::PN_Execute)));
			TestTrue(TEXT("Event B feeds Print B"), Schema->TryCreateConnection(EventB->FindPin(UEdGraphSchema_K2::PN_Then), PrintB->FindPin(UEdGraphSchema_K2::PN_Execute)));

			const FIntPoint KnotBefore(Knot->NodePosX, Knot->NodePosY);
			FBlueprintGraphFormatSummary Summary = UBlueprintGraphFormatterToolset::FormatNodes(Blueprint.Get(), TEXT("EventGraph"), { EventB });
			TestEqual(TEXT("Block B considered"), CountOutcomes(Summary), 1);
			TestEqual(TEXT("Block B not skipped or failed"), Summary.Skipped + Summary.Failed, 0);
			TestEqual(TEXT("Reroute in block A kept its position"), FIntPoint(Knot->NodePosX, Knot->NodePosY), KnotBefore);

			Summary = UBlueprintGraphFormatterToolset::FormatNodes(Blueprint.Get(), TEXT("EventGraph"), { EventA });
			TestEqual(TEXT("Block A formatted"), Summary.Formatted, 1);
			// The press pipeline removes a stale reroute it did not plan; the older headless pass kept it and moved it.
			// Either way it no longer sits where it was parked, and Print A still runs from Event A.
			const bool bKnotRemoved = !EventGraph->Nodes.Contains(Knot);
			TestTrue(TEXT("Stale reroute removed or moved with its own block"), bKnotRemoved || FIntPoint(Knot->NodePosX, Knot->NodePosY) != KnotBefore);
			// Walk back through any reroutes, planned or kept, to the node that drives Print A.
			const UEdGraphPin* Upstream = PrintA->FindPin(UEdGraphSchema_K2::PN_Execute);
			const UEdGraphNode* Driver = nullptr;
			for (int32 Hop = 0; Upstream && Upstream->LinkedTo.Num() == 1 && Hop < 8; ++Hop)
			{
				Driver = Upstream->LinkedTo.Last()->GetOwningNode();
				const UK2Node_Knot* Reroute = Cast<UK2Node_Knot>(Driver);
				Upstream = Reroute ? Reroute->GetInputPin() : nullptr;
			}
			TestTrue(TEXT("Print A still runs from Event A"), Driver == EventA);
		});

		It("skips with a reason when no execution block contains the nodes", [this]()
		{
			// A comment box that encloses nothing belongs to no block, by design of the Format Graph key. Keep it far
			// from the default events: a box over a node joins that node's block and would be formatted with it.
			UEdGraph* EventGraph = FBlueprintEditorUtils::FindEventGraph(Blueprint.Get());
			UEdGraphNode_Comment* Comment = NewObject<UEdGraphNode_Comment>(EventGraph);
			Comment->CreateNewGuid();
			Comment->NodeComment = TEXT("Alone");
			Comment->NodePosX = -4000;
			Comment->NodePosY = -4000;
			Comment->NodeWidth = 200;
			Comment->NodeHeight = 100;
			EventGraph->AddNode(Comment, false, false);

			const FBlueprintGraphFormatSummary Summary = UBlueprintGraphFormatterToolset::FormatNodes(Blueprint.Get(), TEXT("EventGraph"), { Comment });
			TestEqual(TEXT("Skipped"), Summary.Skipped, 1);
			TestEqual(TEXT("Nothing formatted"), Summary.Formatted + Summary.AlreadyFormatted + Summary.Failed, 0);
			TestTrue(TEXT("Reason names the selection"), Summary.Problems.Num() == 1 && Summary.Problems[0].Contains(TEXT("no execution block contains the selected nodes")));
		});

		It("raises when Nodes is empty", [this]()
		{
			const FString Error = CaptureError([this]() { UBlueprintGraphFormatterToolset::FormatNodes(Blueprint.Get(), TEXT("EventGraph"), {}); });
			TestTrue(TEXT("Error mentions Nodes"), Error.Contains(TEXT("Nodes must not be empty")));
		});

		It("raises when a node is not in the named graph", [this]()
		{
			UEdGraph* Other = FBlueprintEditorUtils::CreateNewGraph(Blueprint.Get(), TEXT("OtherFunction"), UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
			FBlueprintEditorUtils::AddFunctionGraph<UClass>(Blueprint.Get(), Other, false, nullptr);
			if (!TestTrue(TEXT("Other graph has an entry node"), Other->Nodes.Num() > 0))
			{
				return;
			}
			UEdGraphNode* Foreign = Other->Nodes[0];
			const FString Error = CaptureError([this, Foreign]() { UBlueprintGraphFormatterToolset::FormatNodes(Blueprint.Get(), TEXT("EventGraph"), { Foreign }); });
			TestTrue(TEXT("Error names the graph"), Error.Contains(TEXT("is not in graph \"EventGraph\"")));
		});

		It("raises when no graph has the name", [this]()
		{
			const FString Error = CaptureError([this]() { UBlueprintGraphFormatterToolset::FormatNodes(Blueprint.Get(), TEXT("NoSuchGraph"), {}); });
			TestTrue(TEXT("Error names the missing graph"), Error.Contains(TEXT("NoSuchGraph")));
		});
	});

	Describe("GetNodeLayouts", [this]()
	{
		It("sizes every node at its position with pins on the node edge", [this]()
		{
			const UEdGraph* EventGraph = FBlueprintEditorUtils::FindEventGraph(Blueprint.Get());
			if (!TestNotNull(TEXT("Event graph"), EventGraph) || !TestTrue(TEXT("Graph has nodes"), EventGraph->Nodes.Num() > 0))
			{
				return;
			}
			const TArray<FBlueprintGraphNodeLayout> Layouts = UBlueprintGraphFormatterToolset::GetNodeLayouts(Blueprint.Get(), TEXT("EventGraph"));
			TestEqual(TEXT("One layout per node"), Layouts.Num(), EventGraph->Nodes.Num());
			int32 PinCount = 0;
			for (const FBlueprintGraphNodeLayout& Layout : Layouts)
			{
				if (!TestNotNull(TEXT("Node"), Layout.Node.Get()))
				{
					continue;
				}
				TestEqual(TEXT("Position"), Layout.Position, FIntPoint(Layout.Node->NodePosX, Layout.Node->NodePosY));
				TestTrue(TEXT("Size is positive"), Layout.Size.X > 0.0 && Layout.Size.Y > 0.0);
				TestFalse(TEXT("Measured, not estimated"), Layout.bEstimated);
				for (const FBlueprintGraphPinLayout& Pin : Layout.Pins)
				{
					++PinCount;
					TestTrue(TEXT("Attach Y inside node"), Pin.AttachPoint.Y > 0.0 && Pin.AttachPoint.Y < Layout.Size.Y);
					TestEqual(TEXT("Attach X on the node edge"), Pin.AttachPoint.X, Pin.Direction == EGPD_Output ? Layout.Size.X : 0.0, 0.01);
				}
			}
			TestTrue(TEXT("Default event nodes expose pins"), PinCount > 0);
		});

		It("measures a comment box title bar and its bubble only while shown", [this]()
		{
			UEdGraph* EventGraph = FBlueprintEditorUtils::FindEventGraph(Blueprint.Get());
			UEdGraphNode_Comment* Comment = NewObject<UEdGraphNode_Comment>(EventGraph);
			Comment->CreateNewGuid();
			Comment->NodeComment = TEXT("Comment box");
			Comment->NodeWidth = 400;
			Comment->NodeHeight = 200;
			EventGraph->AddNode(Comment, false, false);

			const auto MeasureComment = [this, Comment]() -> TOptional<FBlueprintGraphNodeLayout>
			{
				const TArray<FBlueprintGraphNodeLayout> Layouts = UBlueprintGraphFormatterToolset::GetNodeLayouts(Blueprint.Get(), TEXT("EventGraph"));
				const FBlueprintGraphNodeLayout* Found = Layouts.FindByPredicate([Comment](const FBlueprintGraphNodeLayout& Entry) { return Entry.Node == Comment; });
				return Found ? TOptional<FBlueprintGraphNodeLayout>(*Found) : TOptional<FBlueprintGraphNodeLayout>();
			};

			// A new comment box shows its pinned bubble by default.
			TOptional<FBlueprintGraphNodeLayout> Layout = MeasureComment();
			if (!TestTrue(TEXT("Comment box was measured"), Layout.IsSet()))
			{
				return;
			}
			TestEqual(TEXT("Comment box keeps its stored size"), Layout->Size, FVector2D(400.0, 200.0));
			TestTrue(TEXT("Title bar is shorter than the box"), Layout->CommentTitleBarHeight > 0.0f && Layout->CommentTitleBarHeight < Layout->Size.Y);
			TestTrue(TEXT("Comment box has no pins"), Layout->Pins.IsEmpty());
			TestTrue(TEXT("Shown bubble has a height"), Layout->BubbleHeight > 0.0f);

			Comment->bCommentBubbleVisible = false;
			Comment->bCommentBubbleVisible_InDetailsPanel = false;
			Layout = MeasureComment();
			TestTrue(TEXT("Hidden bubble has no height"), Layout.IsSet() && Layout->BubbleHeight == 0.0f);
		});

		It("raises when no graph has the name", [this]()
		{
			const FString Error = CaptureError([this]() { UBlueprintGraphFormatterToolset::GetNodeLayouts(Blueprint.Get(), TEXT("NoSuchGraph")); });
			TestTrue(TEXT("Error names the missing graph"), Error.Contains(TEXT("NoSuchGraph")));
		});
	});
}

#endif // WITH_DEV_AUTOMATION_TESTS
