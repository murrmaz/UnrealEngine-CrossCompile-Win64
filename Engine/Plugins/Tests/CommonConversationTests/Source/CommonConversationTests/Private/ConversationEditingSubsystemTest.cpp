// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "AssetRegistry/IAssetRegistry.h"
#include "AssetScriptingUtils.h"
#include "Containers/Ticker.h"
#include "ConversationChoiceNode.h"
#include "ConversationDatabase.h"
#include "ConversationEntryPointNode.h"
#include "ConversationGraph.h"
#include "ConversationGraphNode.h"
#include "ConversationGraphNode_Choice.h"
#include "ConversationGraphNode_EntryPoint.h"
#include "ConversationGraphNode_Knot.h"
#include "ConversationGraphNode_Requirement.h"
#include "ConversationGraphNode_SideEffect.h"
#include "ConversationGraphUtils.h"
#include "ConversationInstance.h"
#include "ConversationLibrary.h"
#include "ConversationLinkNode.h"
#include "ConversationNode.h"
#include "ConversationParticipantComponent.h"
#include "ConversationRequirementNode.h"
#include "ConversationScriptingTestFixture.h"
#include "ConversationScriptingTestTypes.h"
#include "ConversationTaskNode.h"
#include "Editor.h"
#include "Engine/Blueprint.h"
#include "Engine/World.h"
#include "Factories/BlueprintFactory.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "GameFramework/Actor.h"
#include "IAssetTools.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "Misc/NamePermissionList.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "GraphDiffControl.h"
#include "PackageTools.h"
#include "ScopedTransaction.h"
#include "Scripting/ConversationEditingSubsystem.h"
#include "Subsystems/EditorAssetSubsystem.h"
#include "Tests/AutomationCommon.h"
#include "EdGraphNode_Comment.h"
#include "UObject/Package.h"
#include "UObject/PropertyAccessUtil.h"
#include "UObject/UnrealType.h"

#include <limits>

#define LOCTEXT_NAMESPACE "ConversationEditingSubsystemSpec"

BEGIN_DEFINE_SPEC(FConversationEditingSubsystemSpec, "System.AI.Scripting.Conversation.Editing"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)
	using FSubsystem = UConversationEditingSubsystem;
	using FNodes = TArray<UConversationGraphNode*>;

	TUniquePtr<UE::ConversationScriptingTest::FAssetSandbox> Sandbox;
	UConversationDatabase* Database = nullptr;
	UConversationGraph* Graph = nullptr;

	/** A fresh database with one empty, uncompiled graph. */
	bool MakeDatabaseWithGraph()
	{
		Database = Sandbox->CreateDatabase();
		if (!TestNotNull(TEXT("Fixture database"), Database))
		{
			return false;
		}
		Graph = UE::ConversationScriptingTest::AddGraph(*Database);
		return TestNotNull(TEXT("Fixture graph"), Graph)
			&& TestTrue(TEXT("The project registers a gameplay tag for entry points"), EntryTag().IsValid());
	}

	static FGameplayTag EntryTag(int32 Index = 0)
	{
		return UE::ConversationScriptingTest::ProjectTag(Index);
	}

	UConversationGraphNode* AddEntry(int32 X = 0, int32 Y = 0) const
	{
		return UE::ConversationScriptingTest::AddEntryPoint(*Graph, EntryTag(), X, Y);
	}

	UConversationGraphNode* AddTask(int32 X = 0, int32 Y = 0) const
	{
		return UE::ConversationScriptingTest::AddTask(*Graph, UConversationScriptingTestTask::StaticClass(), X, Y);
	}

	void ForceCompilerVersion(UConversationDatabase& Target, int32 Version)
	{
		UE::ConversationScriptingTest::ForceCompilerVersion(*this, Target, Version);
	}

	/** The database's compiled entry list, read through reflection as a script would. */
	TArray<FConversationEntryList> EntryTagsOf(const UConversationDatabase& Target)
	{
		FArrayProperty* Property = CastField<FArrayProperty>(UConversationDatabase::StaticClass()->FindPropertyByName(TEXT("EntryTags")));
		if (!TestNotNull(TEXT("UConversationDatabase::EntryTags, an array property"), Property))
		{
			return {};
		}
		return *Property->ContainerPtrToValuePtr<TArray<FConversationEntryList>>(&Target);
	}

	/**
	 * Turns a task into one whose class is gone, as a node of a deleted Blueprint class loads: the editor's load-time refresh
	 * cannot recreate its instance (a native class would be recreated), so the compiler reports it as Unknown Node.
	 */
	void MakeClassMissing(UConversationGraphNode& Node)
	{
		AddExpectedError(TEXT("ConversationScriptingTest/Missing"), EAutomationExpectedErrorFlags::Contains, 0);
		AddExpectedError(TEXT("class missing"), EAutomationExpectedErrorFlags::Contains, 0);
		// a fresh package name each time: a package that already failed to load is not reported again
		const FString Package = TEXT("/Game/ConversationScriptingTest/Missing/") + FTestAssetSandbox::UniqueName(TEXT("BP"));
		Node.ClassData = FGraphNodeClassData(TEXT("BP_Missing"), Package, TEXT("BP_Missing_C"), nullptr);
		Node.NodeInstance = nullptr;
	}

	/**
	 * Finishes the asset registry's scan, which may still be running when the tests start, and checks the raise it causes
	 * while it does. The raise is not inducible once the scan is over, so it is covered only on the first call in a run.
	 */
	void FinishAssetRegistryScan()
	{
		IAssetRegistry& Registry = IAssetRegistry::GetChecked();
		if (Registry.IsGathering())
		{
			ExpectRaise(TEXT("Gathering"), TEXT("still scanning"), []()
			{
				FSubsystem::FindOutOfDateDatabases();
			});
			ExpectRaise(TEXT("Gathering"), TEXT("still scanning"), []()
			{
				FSubsystem::RecompileOutOfDateDatabases();
			});
			Registry.WaitForCompletion();
		}
		TestFalse(TEXT("Registry scan finished"), Registry.IsGathering());
	}

	static bool ContainsInternalPath(const TArray<FString>& VirtualPaths, const FString& InternalObjectPath)
	{
		for (const FString& VirtualPath : VirtualPaths)
		{
			FString Internal;
			if (AssetScriptingUtils::TryConvertToInternalPath(VirtualPath, Internal) && Internal == InternalObjectPath)
			{
				return true;
			}
		}
		return false;
	}

	/** The compiler version written into the database by its last compile, read through reflection; INDEX_NONE when it was never compiled. */
	static int32 CompiledVersionOf(const UConversationDatabase& Target)
	{
		const FIntProperty* Property = CastField<FIntProperty>(UConversationDatabase::StaticClass()->FindPropertyByName(TEXT("CompilerVersion")));
		return ensure(Property) ? Property->GetPropertyValue_InContainer(&Target) : MIN_int32;
	}

	void ExpectRaise(const TCHAR* What, const TCHAR* Expected, TFunction<void()>&& Call)
	{
		UE::ConversationScriptingTest::ExpectRaise(*this, What, Expected, MoveTemp(Call));
	}

	void ExpectNoRaise(const TCHAR* What, TFunction<void()>&& Call)
	{
		UE::ConversationScriptingTest::ExpectNoRaise(*this, What, MoveTemp(Call));
	}
END_DEFINE_SPEC(FConversationEditingSubsystemSpec)

void FConversationEditingSubsystemSpec::Define()
{
	using namespace UE::ConversationScriptingTest;

	BeforeEach([this]()
	{
		Sandbox = MakeUnique<FAssetSandbox>();
		Database = nullptr;
		Graph = nullptr;
	});

	AfterEach([this]()
	{
		Database = nullptr;
		Graph = nullptr;
		Sandbox.Reset();
	});

	Describe("Graphs", [this]()
	{
		It("lists no graph for a never-opened database and dirties nothing", [this]()
		{
			Database = Sandbox->CreateDatabase();
			if (!TestNotNull(TEXT("Database"), Database))
			{
				return;
			}
			Database->GetOutermost()->SetDirtyFlag(false);
			TestEqual(TEXT("No graphs"), FSubsystem::GetGraphs(Database).Num(), 0);
			TestFalse(TEXT("Reading dirtied nothing"), Database->GetOutermost()->IsDirty());
			TestEqual(TEXT("Reading compiled nothing"), CompiledVersionOf(*Database), (int32)INDEX_NONE);
		});

		It("creates the default graph once and compiles it", [this]()
		{
			Database = Sandbox->CreateDatabase();
			if (!TestNotNull(TEXT("Database"), Database))
			{
				return;
			}
			Database->GetOutermost()->SetDirtyFlag(false);
			UConversationGraph* Created = FSubsystem::EnsureDefaultGraph(Database);
			if (!TestNotNull(TEXT("Graph created"), Created))
			{
				return;
			}
			TestEqual(TEXT("One graph"), FSubsystem::GetGraphs(Database), TArray<UConversationGraph*>({ Created }));
			TestTrue(TEXT("Creating dirtied the package"), Database->GetOutermost()->IsDirty());
			TestNotEqual(TEXT("Creating compiled the database"), CompiledVersionOf(*Database), (int32)INDEX_NONE);
			TestTrue(TEXT("Graph is outered to the database"), Created->GetOuter() == Database);
			TestTrue(TEXT("Second call returns the same graph"), FSubsystem::EnsureDefaultGraph(Database) == Created);
			TestEqual(TEXT("Still one graph"), FSubsystem::GetGraphs(Database).Num(), 1);
		});

		It("refuses to create the default graph on a read-only database or during PIE", [this]()
		{
			Database = Sandbox->CreateDatabase();
			if (!TestNotNull(TEXT("Database"), Database))
			{
				return;
			}
			{
				const UE::ConversationScriptingTest::FScopedFolderDenial DeniedFolder(IAssetTools::Get().GetWritableFolderPermissionList()
					, Sandbox->Folder());
				ExpectRaise(TEXT("Read-only"), TEXT("read-only"), [this]()
				{
					FSubsystem::EnsureDefaultGraph(Database);
				});
			}
			{
				const UE::ConversationScriptingTest::FScopedSimulatingInEditor Simulating;
				ExpectRaise(TEXT("PIE"), TEXT("PIE"), [this]()
				{
					FSubsystem::EnsureDefaultGraph(Database);
				});
			}
			TestEqual(TEXT("Nothing created"), FSubsystem::GetGraphs(Database).Num(), 0);
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::EnsureDefaultGraph(nullptr);
			});
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::GetGraphs(nullptr);
			});
		});
	});

	Describe("Listing", [this]()
	{
		It("lists every node, subnode and reroute node in graph order", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = AddEntry();
			UConversationGraphNode* Task = AddTask(300, 0);
			UConversationGraphNode_Knot* Knot = AddKnot(*Graph, 150, 0);
			UConversationGraphNode* Requirement = AddSubNode(*Task, *UConversationScriptingTestRequirement::StaticClass());
			UConversationGraphNode* Choice = AddSubNode(*Task, *UConversationChoiceNode::StaticClass());
			UConversationGraphNode* SideEffect = AddSubNode(*Task, *UConversationScriptingTestSideEffect::StaticClass());

			TestEqual(TEXT("Top-level nodes"), FSubsystem::GetGraphNodes(Database), FNodes({ Entry, Task }));
			TestEqual(TEXT("With subnodes"), FSubsystem::GetGraphNodes(Database, /*bIncludeSubNodes*/ true)
				, FNodes({ Entry, Task, Requirement, Choice, SideEffect }));
			TestEqual(TEXT("Reroute nodes"), FSubsystem::GetRerouteNodes(Database), TArray<UConversationGraphNode_Knot*>({ Knot }));
			TestEqual(TEXT("Subnodes in attach order"), FSubsystem::GetSubNodes(Task), FNodes({ Requirement, Choice, SideEffect }));
			TestEqual(TEXT("An entry point has no subnodes"), FSubsystem::GetSubNodes(Entry).Num(), 0);

			ExpectRaise(TEXT("Subnodes of a subnode"), TEXT("subnode"), [Requirement]()
			{
				FSubsystem::GetSubNodes(Requirement);
			});
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::GetGraphNodes(nullptr);
			});
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::GetRerouteNodes(nullptr);
			});
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::GetSubNodes(nullptr);
			});
		});

		It("connects graph nodes, instances and GUIDs both ways, subnodes included", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = AddEntry();
			UConversationGraphNode* Task = AddTask(300, 0);
			UConversationGraphNode* Requirement = AddSubNode(*Task, *UConversationScriptingTestRequirement::StaticClass());

			for (UConversationGraphNode* Node : { Entry, Task, Requirement })
			{
				UConversationNode* Instance = FSubsystem::GetNodeInstance(Node);
				TestNotNull(TEXT("Instance"), Instance);
				TestTrue(TEXT("Round trip through the instance"), FSubsystem::GetGraphNode(Instance) == Node);
				TestTrue(TEXT("Round trip through the GUID"), FSubsystem::FindGraphNodeByGuid(Database, Node->NodeGuid) == Node);
			}

			UConversationNode* Orphan = NewObject<UConversationLinkNode>(Database);
			ExpectRaise(TEXT("Instance no node wraps"), TEXT("No graph node"), [Orphan]()
			{
				FSubsystem::GetGraphNode(Orphan);
			});
			UConversationNode* Stray = NewObject<UConversationLinkNode>(GetTransientPackage());
			ExpectRaise(TEXT("Instance outside a database"), TEXT("not a node of a Conversation Database"), [Stray]()
			{
				FSubsystem::GetGraphNode(Stray);
			});
			ExpectRaise(TEXT("Unknown GUID"), TEXT("no node with GUID"), [this]()
			{
				FSubsystem::FindGraphNodeByGuid(Database, FGuid::NewGuid());
			});

			UConversationGraphNode* Unknown = AddTask(600, 0);
			Unknown->NodeInstance = nullptr;
			ExpectRaise(TEXT("Node without an instance"), TEXT("no node instance"), [Unknown]()
			{
				FSubsystem::GetNodeInstance(Unknown);
			});

			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::GetNodeInstance(nullptr);
			});
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::GetGraphNode(nullptr);
			});
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::FindGraphNodeByGuid(nullptr, FGuid());
			});
			UConversationGraphNode* Detached = NewObject<UConversationGraphNode_Task>(GetTransientPackage());
			ExpectRaise(TEXT("Node outside a graph"), TEXT("not part of a Conversation Database graph"), [Detached]()
			{
				FSubsystem::GetNodeInstance(Detached);
			});
		});

		It("refuses stale handles and nodes of other kinds", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Task = AddTask();
			UConversationGraphNode* Choice = AddSubNode(*Task, *UConversationChoiceNode::StaticClass());
			UConversationGraphNode* Removed = AddTask(300, 0);

			Task->RemoveSubNode(Choice);
			ExpectRaise(TEXT("Detached subnode"), TEXT("stale"), [Choice]()
			{
				FSubsystem::IsNodeReachable(Choice);
			});
			Graph->RemoveNode(Removed);
			ExpectRaise(TEXT("Removed node"), TEXT("stale"), [Removed]()
			{
				FSubsystem::GetSubNodes(Removed);
			});

			UEdGraphNode_Comment* Comment = UE::ConversationScriptingTest::AddCommentNode(*Graph);
			ExpectRaise(TEXT("Comment node outgoing"), TEXT("neither a Conversation node nor a reroute node"), [Comment]()
			{
				FSubsystem::GetOutgoingGraphNodes(Comment);
			});
			ExpectRaise(TEXT("Comment node incoming"), TEXT("neither a Conversation node nor a reroute node"), [Comment]()
			{
				FSubsystem::GetIncomingGraphNodes(Comment);
			});
		});

		It("writes an instance property through the editor property path", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationNode* Instance = FSubsystem::GetNodeInstance(AddTask());
			FProperty* NodeNameProperty = PropertyAccessUtil::FindPropertyByName(TEXT("NodeName"), UConversationNode::StaticClass());
			if (!TestNotNull(TEXT("NodeName property"), NodeNameProperty))
			{
				return;
			}
			const FString NewName(TEXT("Renamed from script"));
			const EPropertyAccessResultFlags Result = PropertyAccessUtil::SetPropertyValue_Object(
				NodeNameProperty, Instance, NodeNameProperty, &NewName, INDEX_NONE
				, PropertyAccessUtil::EditorReadOnlyFlags, EPropertyAccessChangeNotifyMode::Default);
			TestTrue(TEXT("Set succeeded on a Const class"), Result == EPropertyAccessResultFlags::Success);
			TestEqual(TEXT("Name written"), Instance->GetDisplayNameText().ToString(), NewName);
		});
	});

	Describe("Reachability", [this]()
	{
		It("reports the nodes no entry point reaches, as of the last compile", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = AddEntry();
			UConversationGraphNode* A = AddTask(300, 0);
			UConversationGraphNode* Orphan = AddTask(300, 300);
			UConversationGraphNode* C = AddTask(0, 600);
			UConversationGraphNode* D = AddTask(300, 600);
			Link(*Entry, *A);
			Link(*C, *D);

			TestEqual(TEXT("Uncompiled: nothing is reachable yet"), FSubsystem::GetUnreachableGraphNodes(Database)
				, FNodes({ Entry, A, Orphan, C, D }));
			FSubsystem::RecompileDatabase(Database);
			TestEqual(TEXT("Unreachable after compile"), FSubsystem::GetUnreachableGraphNodes(Database), FNodes({ Orphan, C, D }));
			TestTrue(TEXT("A reachable"), FSubsystem::IsNodeReachable(A));
			TestFalse(TEXT("Orphan unreachable"), FSubsystem::IsNodeReachable(Orphan));

			Link(*A, *C);
			TestFalse(TEXT("A raw link changes nothing until the next compile"), FSubsystem::IsNodeReachable(C));
			FSubsystem::RecompileDatabase(Database);
			TestTrue(TEXT("C reachable after recompile"), FSubsystem::IsNodeReachable(C));
			TestEqual(TEXT("Only the orphan is left"), FSubsystem::GetUnreachableGraphNodes(Database), FNodes({ Orphan }));

			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::GetUnreachableGraphNodes(nullptr);
			});
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::IsNodeReachable(nullptr);
			});
		});

		It("answers for a subnode with its owner's reachability", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = AddEntry();
			UConversationGraphNode* Reached = AddTask(300, 0);
			UConversationGraphNode* Orphan = AddTask(300, 300);
			Link(*Entry, *Reached);
			UConversationGraphNode* ReachedChoice = AddSubNode(*Reached, *UConversationChoiceNode::StaticClass());
			UConversationGraphNode* OrphanChoice = AddSubNode(*Orphan, *UConversationChoiceNode::StaticClass());
			FSubsystem::RecompileDatabase(Database);

			TestTrue(TEXT("Subnode of a reached task"), FSubsystem::IsNodeReachable(ReachedChoice));
			TestFalse(TEXT("Subnode of an orphan"), FSubsystem::IsNodeReachable(OrphanChoice));
			TestFalse(TEXT("Subnodes are never in the reachable map themselves"), Database->IsNodeReachable(ReachedChoice->NodeGuid));
		});

		It("refreshes class errors on recompile as opening the editor would", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			// the load-time refresh logs every class error
			AddExpectedError(TEXT("DEPRECATED: Scripting test deprecated task"), EAutomationExpectedErrorFlags::Contains, 0);
			UConversationGraphNode* Entry = AddEntry();
			UConversationGraphNode* Deprecated =
				UE::ConversationScriptingTest::AddTask(*Graph, UConversationScriptingTestDeprecatedTask::StaticClass(), 300, 0);
			Link(*Entry, *Deprecated);
			// a saved asset carries no error text for a class deprecated after the save; the editor computes it on load
			TestTrue(TEXT("No error text before load"), Deprecated->ErrorMessage.IsEmpty());

			Compile(*Database);
			TestTrue(TEXT("A bare rebuild still reaches the node"), FSubsystem::IsNodeReachable(Deprecated));

			FSubsystem::RecompileDatabase(Database);
			TestTrue(TEXT("Recompile flagged the class"), Deprecated->ErrorMessage.Contains(TEXT("DEPRECATED")));
			TestFalse(TEXT("Recompile dropped the node"), FSubsystem::IsNodeReachable(Deprecated));
		});
	});

	Describe("Traversal", [this]()
	{
		It("orders outgoing nodes as the compiler does: X order, link order behind a reroute node", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = AddEntry(0, 0);
			UConversationGraphNode* C = AddTask(-50, 300);
			UConversationGraphNode_Knot* Knot = AddKnot(*Graph, 0, 150);
			UConversationGraphNode* B = AddTask(100, 300);
			UConversationGraphNode* A = AddTask(0, 300);
			Link(*Entry, *Knot);
			Link(*Entry, *C);
			Link(*Knot, *B);
			Link(*Knot, *A);
			FSubsystem::RecompileDatabase(Database);

			const FNodes Outgoing = FSubsystem::GetOutgoingGraphNodes(Entry);
			TestEqual(TEXT("C by X, then the reroute node's links in link order"), Outgoing, FNodes({ C, B, A }));
			TestEqual(TEXT("Matches the compiled OutputConnections"), GuidsOf(Outgoing), OutputConnectionsOf(*Entry));
			TestEqual(TEXT("From the reroute node"), FSubsystem::GetOutgoingGraphNodes(Knot), FNodes({ B, A }));
			TestEqual(TEXT("A leaf has nothing outgoing"), FSubsystem::GetOutgoingGraphNodes(A).Num(), 0);

			TestEqual(TEXT("Incoming through the reroute node"), FSubsystem::GetIncomingGraphNodes(A), FNodes({ Entry }));
			TestEqual(TEXT("Incoming direct"), FSubsystem::GetIncomingGraphNodes(C), FNodes({ Entry }));
			TestEqual(TEXT("Incoming of the reroute node"), FSubsystem::GetIncomingGraphNodes(Knot), FNodes({ Entry }));
			TestEqual(TEXT("An entry point has nothing incoming"), FSubsystem::GetIncomingGraphNodes(Entry).Num(), 0);

			UConversationGraphNode* Choice = AddSubNode(*A, *UConversationChoiceNode::StaticClass());
			ExpectRaise(TEXT("Outgoing of a subnode"), TEXT("no output pin"), [Choice]()
			{
				FSubsystem::GetOutgoingGraphNodes(Choice);
			});
			ExpectRaise(TEXT("Incoming of a subnode"), TEXT("no input pin"), [Choice]()
			{
				FSubsystem::GetIncomingGraphNodes(Choice);
			});
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::GetOutgoingGraphNodes(nullptr);
			});
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::GetIncomingGraphNodes(nullptr);
			});
		});

		It("keeps a node reached through two reroute routes twice, as the compiler does", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = AddEntry(0, 0);
			UConversationGraphNode_Knot* Left = AddKnot(*Graph, -100, 150);
			UConversationGraphNode_Knot* Right = AddKnot(*Graph, 100, 150);
			UConversationGraphNode_Knot* Merge = AddKnot(*Graph, 0, 300);
			UConversationGraphNode* A = AddTask(0, 450);
			Link(*Entry, *Left);
			Link(*Entry, *Right);
			Link(*Left, *Merge);
			Link(*Right, *Merge);
			Link(*Merge, *A);
			FSubsystem::RecompileDatabase(Database);

			TestEqual(TEXT("Diamond lists A twice"), FSubsystem::GetOutgoingGraphNodes(Entry), FNodes({ A, A }));
			TestEqual(TEXT("Compiled the same way"), OutputConnectionsOf(*Entry), TArray<FGuid>({ A->NodeGuid, A->NodeGuid }));
			TestEqual(TEXT("Incoming lists the entry once per route"), FSubsystem::GetIncomingGraphNodes(A), FNodes({ Entry, Entry }));

			// the same diamond with a reroute node as the split: both directions still count routes
			UConversationGraphNode* Entry2 = AddEntry(600, 0);
			UConversationGraphNode_Knot* Split = AddKnot(*Graph, 600, 100);
			UConversationGraphNode_Knot* Left2 = AddKnot(*Graph, 500, 200);
			UConversationGraphNode_Knot* Right2 = AddKnot(*Graph, 700, 200);
			UConversationGraphNode* B = AddTask(600, 450);
			Link(*Entry2, *Split);
			Link(*Split, *Left2);
			Link(*Split, *Right2);
			Link(*Left2, *B);
			Link(*Right2, *B);
			TestEqual(TEXT("Split by a reroute node: outgoing lists B twice"), FSubsystem::GetOutgoingGraphNodes(Entry2), FNodes({ B, B }));
			TestEqual(TEXT("Split by a reroute node: incoming lists the entry twice"), FSubsystem::GetIncomingGraphNodes(B)
				, FNodes({ Entry2, Entry2 }));
		});

		It("terminates on a reroute cycle built without the schema", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			// not compiled: the compiler's own reroute walk has no cycle guard and would not return from this graph
			UConversationGraphNode* Entry = AddEntry(0, 0);
			UConversationGraphNode_Knot* First = AddKnot(*Graph, 0, 150);
			UConversationGraphNode_Knot* Second = AddKnot(*Graph, 0, 300);
			UConversationGraphNode* A = AddTask(0, 450);
			Link(*Entry, *First);
			Link(*First, *Second);
			Link(*Second, *First);
			Link(*Second, *A);

			TestEqual(TEXT("Outgoing skips the cycle"), FSubsystem::GetOutgoingGraphNodes(Entry), FNodes({ A }));
			TestEqual(TEXT("Outgoing from inside the cycle"), FSubsystem::GetOutgoingGraphNodes(First), FNodes({ A }));
			TestEqual(TEXT("Incoming skips the cycle"), FSubsystem::GetIncomingGraphNodes(A), FNodes({ Entry }));
			TestEqual(TEXT("Incoming from inside the cycle"), FSubsystem::GetIncomingGraphNodes(Second), FNodes({ Entry }));
		});
	});

	Describe("Recompile", [this]()
	{
		It("is undoable down to the compiled fields and the instances", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = AddEntry(0, 0);
			UConversationGraphNode* A = AddTask(0, 300);
			UConversationGraphNode* B = AddTask(0, 600);
			Link(*Entry, *A);
			Compile(*Database);
			TestEqual(TEXT("Baseline: A links nowhere"), OutputConnectionsOf(*A).Num(), 0);
			TestFalse(TEXT("Baseline: B unreachable"), Database->IsNodeReachable(B->NodeGuid));

			Link(*A, *B);
			FSubsystem::RecompileDatabase(Database);
			TestEqual(TEXT("A now links to B"), OutputConnectionsOf(*A), TArray<FGuid>({ B->NodeGuid }));
			TestTrue(TEXT("B reachable"), Database->IsNodeReachable(B->NodeGuid));
			TestTrue(TEXT("Dirty"), Database->GetOutermost()->IsDirty());

			TestTrue(TEXT("Undo"), GEditor->UndoTransaction());
			TestEqual(TEXT("Undo restored the instance"), OutputConnectionsOf(*A).Num(), 0);
			TestFalse(TEXT("Undo restored the reachable map"), Database->IsNodeReachable(B->NodeGuid));
			TestTrue(TEXT("The raw link itself was never transacted"), OutputPinOf(*A)->LinkedTo.Contains(InputPinOf(*B)));

			TestTrue(TEXT("Redo"), GEditor->RedoTransaction());
			TestEqual(TEXT("Redo restored the link"), OutputConnectionsOf(*A), TArray<FGuid>({ B->NodeGuid }));
		});

		It("refuses a hidden database, PIE, a disallowed path and null, and compiles nothing when it refuses", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			{
				const UE::ConversationScriptingTest::FScopedFolderDenial DeniedFolder(IAssetTools::Get().GetFolderPermissionList()
					, Sandbox->Folder());
				ExpectRaise(TEXT("Hidden"), TEXT("hidden"), [this]()
				{
					FSubsystem::RecompileDatabase(Database);
				});
			}
			{
				const UE::ConversationScriptingTest::FScopedSimulatingInEditor Simulating;
				ExpectRaise(TEXT("PIE"), TEXT("PIE"), [this]()
				{
					FSubsystem::RecompileDatabase(Database);
				});
			}
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::RecompileDatabase(nullptr);
			});
			TestEqual(TEXT("No refusal compiled"), CompiledVersionOf(*Database), (int32)INDEX_NONE);
			ExpectNoRaise(TEXT("Allowed again"), [this]()
			{
				FSubsystem::RecompileDatabase(Database);
			});
			TestNotEqual(TEXT("The allowed call compiled"), CompiledVersionOf(*Database), (int32)INDEX_NONE);
		});
	});

	Describe("Search", [this]()
	{
		It("matches the Find tab's rule over nodes and subnodes", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = AddEntry();
			UConversationGraphNode* Named = AddTask(300, 0);
			UConversationGraphNode* Commented = AddTask(300, 300);
			UConversationGraphNode* Requirement = AddSubNode(*Named, *UConversationScriptingTestRequirement::StaticClass());

			FProperty* NodeNameProperty = PropertyAccessUtil::FindPropertyByName(TEXT("NodeName"), UConversationNode::StaticClass());
			if (!TestNotNull(TEXT("UConversationNode::NodeName property"), NodeNameProperty))
			{
				return;
			}
			const FString Name(TEXT("Greet Player"));
			PropertyAccessUtil::SetPropertyValue_Object(NodeNameProperty, FSubsystem::GetNodeInstance(Named), NodeNameProperty, &Name, INDEX_NONE
				, PropertyAccessUtil::EditorReadOnlyFlags, EPropertyAccessChangeNotifyMode::Default);
			Commented->NodeComment = TEXT("needs review");
			CastChecked<UConversationScriptingTestTask>(FSubsystem::GetNodeInstance(Commented))->Weight = 4242;

			TestEqual(TEXT("Title tokens, spaces ignored"), FSubsystem::FindGraphNodes(Database, TEXT("greet player")), FNodes({ Named }));
			TestEqual(TEXT("Class name"), FSubsystem::FindGraphNodes(Database, TEXT("GraphNode_Task")), FNodes({ Named, Commented }));
			TestEqual(TEXT("Comment"), FSubsystem::FindGraphNodes(Database, TEXT("NEEDS review")), FNodes({ Commented }));
			TestEqual(TEXT("Subnode by class"), FSubsystem::FindGraphNodes(Database, TEXT("GraphNode_Requirement")), FNodes({ Requirement }));
			TestEqual(TEXT("Every token must match"), FSubsystem::FindGraphNodes(Database, TEXT("greet review")).Num(), 0);
			TestEqual(TEXT("Property values are not searched"), FSubsystem::FindGraphNodes(Database, TEXT("4242")).Num(), 0);
			TestEqual(TEXT("Empty text matches nothing"), FSubsystem::FindGraphNodes(Database, TEXT("  ")).Num(), 0);
			TestEqual(TEXT("Entry point by its title"), FSubsystem::FindGraphNodes(Database, TEXT("EntryPoint")), FNodes({ Entry }));

			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::FindGraphNodes(nullptr, TEXT("x"));
			});
		});
	});

	Describe("Diff", [this]()
	{
		It("reports subnode additions, removals and property changes through the graph diff, soft matches included", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraph* OldGraph = Graph;
			UConversationGraphNode* OldEntry = AddEntry();
			UConversationGraphNode* OldTask = AddTask(300, 0);
			Link(*OldEntry, *OldTask);
			CastChecked<UConversationScriptingTestTask>(FSubsystem::GetNodeInstance(OldTask))->Weight = 1;
			UConversationGraphNode* OldRequirement = AddSubNode(*OldTask, *UConversationScriptingTestRequirement::StaticClass());
			UConversationGraphNode* OldKept = AddSubNode(*OldTask, *UConversationChoiceNode::StaticClass());
			UConversationGraphNode* OldRecreated = AddSubNode(*OldTask, *UConversationScriptingTestSideEffect::StaticClass());

			// the next revision: same node GUIDs, Weight changed, the requirement gone, a choice added before the kept one
			// (so an exact match later in the list must not be stolen by the soft pass), the kept choice's text changed,
			// the side effect re-created with a new GUID
			Database = Sandbox->CreateDatabase();
			if (!TestNotNull(TEXT("Second database"), Database))
			{
				return;
			}
			Graph = AddGraph(*Database);
			UConversationGraphNode* NewEntry = AddEntry();
			UConversationGraphNode* NewTask = AddTask(300, 0);
			NewEntry->NodeGuid = OldEntry->NodeGuid;
			NewTask->NodeGuid = OldTask->NodeGuid;
			Link(*NewEntry, *NewTask);
			CastChecked<UConversationScriptingTestTask>(FSubsystem::GetNodeInstance(NewTask))->Weight = 2;
			UConversationGraphNode* NewAdded = AddSubNode(*NewTask, *UConversationChoiceNode::StaticClass());
			UConversationGraphNode* NewKept = AddSubNode(*NewTask, *UConversationChoiceNode::StaticClass());
			NewKept->NodeGuid = OldKept->NodeGuid;
			CastChecked<UConversationChoiceNode>(FSubsystem::GetNodeInstance(NewKept))->DefaultChoiceDisplayText =
				FText::FromString(TEXT("Changed choice text"));
			UConversationGraphNode* NewRecreated = AddSubNode(*NewTask, *UConversationScriptingTestSideEffect::StaticClass());

			TArray<FDiffSingleResult> Diffs;
			TestTrue(TEXT("Differences found"), FGraphDiffControl::DiffGraphs(OldGraph, Graph, Diffs));

			bool bWeightChanged = false;
			bool bChoiceTextChanged = false;
			TArray<UEdGraphNode*> Added;
			TArray<UEdGraphNode*> Removed;
			TArray<FString> AddedText;
			TArray<FString> RemovedText;
			for (const FDiffSingleResult& Diff : Diffs)
			{
				switch (Diff.Diff)
				{
				case EDiffType::NODE_PROPERTY:
					bWeightChanged |= Diff.Node1 == OldTask && Diff.Node2 == NewTask && Diff.DisplayString.ToString().Contains(TEXT("Weight"));
					bChoiceTextChanged |= Diff.Node1 == OldKept && Diff.Node2 == NewKept
						&& Diff.DisplayString.ToString().Contains(TEXT("DefaultChoiceDisplayText"));
					break;
				case EDiffType::NODE_ADDED:
					Added.Add(Diff.Node1);
					AddedText.Add(Diff.DisplayString.ToString());
					break;
				case EDiffType::NODE_REMOVED:
					Removed.Add(Diff.Node1);
					RemovedText.Add(Diff.DisplayString.ToString());
					break;
				default:
					break;
				}
			}
			TestTrue(TEXT("Task property change"), bWeightChanged);
			TestTrue(TEXT("Subnode property change on the exactly matched choice"), bChoiceTextChanged);
			TestEqual(TEXT("The added choice is the only addition"), Added, TArray<UEdGraphNode*>({ NewAdded }));
			TestEqual(TEXT("The dropped requirement is the only removal"), Removed, TArray<UEdGraphNode*>({ OldRequirement }));
			TestTrue(TEXT("The addition names its kind"), AddedText.Num() == 1 && AddedText[0].Contains(TEXT("Choice")));
			TestTrue(TEXT("The removal names its kind"), RemovedText.Num() == 1 && RemovedText[0].Contains(TEXT("Requirement")));
			TestFalse(TEXT("A re-created side effect soft-matches, neither added nor removed")
				, Added.Contains(NewRecreated) || Removed.Contains(OldRecreated));
			TestFalse(TEXT("The kept choice matches exactly"), Added.Contains(NewKept) || Removed.Contains(OldKept));

			TArray<FDiffSingleResult> None;
			TestFalse(TEXT("A graph against itself differs nowhere"), FGraphDiffControl::DiffGraphs(Graph, Graph, None));
			TestEqual(TEXT("No results"), None.Num(), 0);
		});
	});

	Describe("Compile", [this]()
	{
		It("reports the compiler version and whether a database is behind it", [this]()
		{
			Database = Sandbox->CreateDatabase();
			if (!TestNotNull(TEXT("Database"), Database))
			{
				return;
			}
			TestEqual(TEXT("Version"), FSubsystem::GetCompilerVersion(), FConversationCompiler::GetCompilerVersion());
			TestTrue(TEXT("Never compiled counts as out of date"), FSubsystem::IsCompiledDataOutOfDate(Database));
			FSubsystem::EnsureDefaultGraph(Database);
			TestFalse(TEXT("Compiled is current"), FSubsystem::IsCompiledDataOutOfDate(Database));
			TestEqual(TEXT("Compiled version"), CompiledVersionOf(*Database), FSubsystem::GetCompilerVersion());
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::IsCompiledDataOutOfDate(nullptr);
			});
		});

		It("picks up a raw entry tag write and a raw link on recompile", [this]()
		{
			if (!MakeDatabaseWithGraph() || !TestTrue(TEXT("The project registers two gameplay tags"), EntryTag(1).IsValid()))
			{
				return;
			}
			UConversationGraphNode* Entry = AddEntry();
			UConversationGraphNode* A = AddTask(300, 300);
			UConversationGraphNode* B = AddTask(600, 300);
			Link(*Entry, *A);
			FSubsystem::RecompileDatabase(Database);
			TArray<FConversationEntryList> Entries = EntryTagsOf(*Database);
			if (!TestEqual(TEXT("One entry"), Entries.Num(), 1))
			{
				return;
			}
			TestEqual(TEXT("Entry tag"), Entries[0].EntryTag, EntryTag(0));
			TestEqual(TEXT("Entry destination"), Entries[0].DestinationList, TArray<FGuid>({ Entry->NodeGuid }));
			TestEqual(TEXT("Entry links to A"), OutputConnectionsOf(*Entry), TArray<FGuid>({ A->NodeGuid }));

			// what set_editor_property("entry_tag") and a raw pin link do: nothing compiled changes until the recompile
			FProperty* TagProperty = PropertyAccessUtil::FindPropertyByName(TEXT("EntryTag"), UConversationEntryPointNode::StaticClass());
			if (!TestNotNull(TEXT("UConversationEntryPointNode::EntryTag property"), TagProperty))
			{
				return;
			}
			const FGameplayTag NewTag = EntryTag(1);
			const EPropertyAccessResultFlags Result = PropertyAccessUtil::SetPropertyValue_Object(
				TagProperty, FSubsystem::GetNodeInstance(Entry), TagProperty, &NewTag, INDEX_NONE
				, PropertyAccessUtil::EditorReadOnlyFlags, EPropertyAccessChangeNotifyMode::Default);
			TestTrue(TEXT("Tag written"), Result == EPropertyAccessResultFlags::Success);
			Link(*Entry, *B);
			TestEqual(TEXT("Compiled tag unchanged before recompile"), EntryTagsOf(*Database)[0].EntryTag, EntryTag(0));
			TestEqual(TEXT("Compiled links unchanged before recompile"), OutputConnectionsOf(*Entry).Num(), 1);

			FSubsystem::RecompileDatabase(Database);
			Entries = EntryTagsOf(*Database);
			TestEqual(TEXT("Still one entry"), Entries.Num(), 1);
			TestEqual(TEXT("New tag compiled"), Entries.IsEmpty() ? FGameplayTag() : Entries[0].EntryTag, NewTag);
			TestEqual(TEXT("Both links compiled, X order"), OutputConnectionsOf(*Entry), TArray<FGuid>({ A->NodeGuid, B->NodeGuid }));
		});

		It("finds and recompiles out-of-date databases from the asset registry, hidden ones excluded", [this]()
		{
			FinishAssetRegistryScan();
			Database = Sandbox->CreateDatabase();
			if (!TestNotNull(TEXT("Database"), Database))
			{
				return;
			}
			FSubsystem::EnsureDefaultGraph(Database);
			FAssetToolsModule& AssetToolsModule = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools");
			const FString HiddenFolder = Sandbox->Folder() / TEXT("Hidden");
			UConversationDatabase* Hidden = Cast<UConversationDatabase>(AssetToolsModule.Get().CreateAsset(
				FTestAssetSandbox::UniqueName(TEXT("CVDB")), HiddenFolder, UConversationDatabase::StaticClass(), nullptr));
			if (!TestNotNull(TEXT("Hidden database"), Hidden))
			{
				return;
			}
			FSubsystem::EnsureDefaultGraph(Hidden);
			ForceCompilerVersion(*Database, 0);
			ForceCompilerVersion(*Hidden, 0);
			TestTrue(TEXT("Forced out of date"), FSubsystem::IsCompiledDataOutOfDate(Database));

			const UE::ConversationScriptingTest::FScopedFolderDenial DeniedFolder(IAssetTools::Get().GetFolderPermissionList(), HiddenFolder);

			const TArray<FString> Found = FSubsystem::FindOutOfDateDatabases();
			TestTrue(TEXT("Out-of-date database listed by virtual path"), ContainsInternalPath(Found, Database->GetPathName()));
			TestFalse(TEXT("Hidden database not listed"), ContainsInternalPath(Found, Hidden->GetPathName()));

			const TArray<UConversationDatabase*> Recompiled = FSubsystem::RecompileOutOfDateDatabases();
			TestTrue(TEXT("Recompiled"), Recompiled.Contains(Database));
			TestFalse(TEXT("Hidden left alone"), Recompiled.Contains(Hidden));
			TestFalse(TEXT("Current again"), FSubsystem::IsCompiledDataOutOfDate(Database));
			TestTrue(TEXT("Hidden still out of date"), FSubsystem::IsCompiledDataOutOfDate(Hidden));
			TestFalse(TEXT("Not listed any more"), ContainsInternalPath(FSubsystem::FindOutOfDateDatabases(), Database->GetPathName()));

			{
				const UE::ConversationScriptingTest::FScopedSimulatingInEditor Simulating;
				ExpectRaise(TEXT("PIE"), TEXT("PIE"), []()
				{
					FSubsystem::RecompileOutOfDateDatabases();
				});
			}
		});

		It("names a read-only database among the failures after recompiling the rest", [this]()
		{
			FinishAssetRegistryScan();
			Database = Sandbox->CreateDatabase();
			if (!TestNotNull(TEXT("Database"), Database))
			{
				return;
			}
			FSubsystem::EnsureDefaultGraph(Database);
			const FString ReadOnlyFolder = Sandbox->Folder() / TEXT("ReadOnly");
			FAssetToolsModule& AssetToolsModule = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools");
			UConversationDatabase* ReadOnly = Cast<UConversationDatabase>(AssetToolsModule.Get().CreateAsset(
				FTestAssetSandbox::UniqueName(TEXT("CVDB")), ReadOnlyFolder, UConversationDatabase::StaticClass(), nullptr));
			if (!TestNotNull(TEXT("Read-only database"), ReadOnly))
			{
				return;
			}
			FSubsystem::EnsureDefaultGraph(ReadOnly);
			ForceCompilerVersion(*Database, 0);
			ForceCompilerVersion(*ReadOnly, 0);

			const UE::ConversationScriptingTest::FScopedFolderDenial DeniedFolder(IAssetTools::Get().GetWritableFolderPermissionList()
				, ReadOnlyFolder);

			ExpectRaise(TEXT("Read-only listed"), TEXT("read-only"), []()
			{
				FSubsystem::RecompileOutOfDateDatabases();
			});
			TestFalse(TEXT("The writable one was recompiled first"), FSubsystem::IsCompiledDataOutOfDate(Database));
			TestTrue(TEXT("The read-only one was not"), FSubsystem::IsCompiledDataOutOfDate(ReadOnly));
		});

		It("names a database that fails to load among the failures", [this]()
		{
			FinishAssetRegistryScan();
			Database = Sandbox->CreateDatabase();
			if (!TestNotNull(TEXT("Database"), Database))
			{
				return;
			}
			FSubsystem::EnsureDefaultGraph(Database);
			if (!TestTrue(TEXT("Saved"), Sandbox->SaveDirtyPackages()))
			{
				return;
			}
			UPackage* Package = Database->GetOutermost();
			const FString Filename = FPackageName::LongPackageNameToFilename(Package->GetName(), FPackageName::GetAssetPackageExtension());
			// the registry keeps the saved entry, forced out of date, while the file and the loaded object go away
			ForceCompilerVersion(*Database, 0);
			Database = nullptr;
			if (!TestTrue(TEXT("Unloaded"), UPackageTools::UnloadPackages({ Package })))
			{
				return;
			}
			TestTrue(TEXT("File deleted"), IFileManager::Get().Delete(*Filename));
			ON_SCOPE_EXIT
			{
				// drop the dangling registry entry so the sandbox teardown does not try to load it
				IAssetRegistry::GetChecked().ScanModifiedAssetFiles({ Filename });
			};

			ExpectRaise(TEXT("Load failure listed"), TEXT("failed to load"), []()
			{
				FSubsystem::RecompileOutOfDateDatabases();
			});
		});

		It("recompiles a duplicate on the tick after the duplication", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = AddEntry();
			UConversationGraphNode* A = AddTask(300, 0);
			Link(*Entry, *A);
			FSubsystem::RecompileDatabase(Database);
			// a bare compile keeps a deprecated node reachable; the copy's recompile runs the load-time refresh that drops it
			UConversationGraphNode* Deprecated =
				UE::ConversationScriptingTest::AddTask(*Graph, UConversationScriptingTestDeprecatedTask::StaticClass(), 300, 300);
			Link(*Entry, *Deprecated);
			Compile(*Database);
			TestTrue(TEXT("The source reaches the deprecated node before any refresh"), Database->IsNodeReachable(Deprecated->NodeGuid));
			AddExpectedError(TEXT("DEPRECATED: Scripting test deprecated task"), EAutomationExpectedErrorFlags::Contains, 0);

			UEditorAssetSubsystem* AssetSubsystem = GEditor->GetEditorSubsystem<UEditorAssetSubsystem>();
			UConversationDatabase* Copy = Cast<UConversationDatabase>(
				AssetSubsystem->DuplicateLoadedAsset(Database, Sandbox->Folder() / FTestAssetSandbox::UniqueName(TEXT("Copy"))));
			if (!TestNotNull(TEXT("Duplicate"), Copy))
			{
				return;
			}
			const FNodes CopyNodes = FSubsystem::GetGraphNodes(Copy);
			if (!TestEqual(TEXT("Duplicate has the three nodes"), CopyNodes.Num(), 3))
			{
				return;
			}
			TestNotEqual(TEXT("The copied entry point carries a new GUID"), CopyNodes[0]->NodeGuid, Entry->NodeGuid);
			TestNotEqual(TEXT("The copied task carries a new GUID"), CopyNodes[1]->NodeGuid, A->NodeGuid);
			TestNotEqual(TEXT("The copied deprecated task carries a new GUID"), CopyNodes[2]->NodeGuid, Deprecated->NodeGuid);
			TestTrue(TEXT("Before the tick the copy's map still names the old GUIDs"), Copy->IsNodeReachable(A->NodeGuid));
			TestFalse(TEXT("Before the tick the new GUIDs are unknown"), Copy->IsNodeReachable(CopyNodes[1]->NodeGuid));

			FTSTicker::GetCoreTicker().Tick(0.0f);
			TestTrue(TEXT("After the tick the new task is reachable"), Copy->IsNodeReachable(CopyNodes[1]->NodeGuid));
			TestFalse(TEXT("After the tick the old GUID is gone"), Copy->IsNodeReachable(A->NodeGuid));
			TestFalse(TEXT("After the tick the copy's deprecated node is refreshed out of reach"), Copy->IsNodeReachable(CopyNodes[2]->NodeGuid));
			TestTrue(TEXT("The source still reaches its task"), Database->IsNodeReachable(A->NodeGuid));
			TestTrue(TEXT("The source still reaches its deprecated task"), Database->IsNodeReachable(Deprecated->NodeGuid));
		});

		It("lists the compiler's and the editor's messages per node", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			AddExpectedError(TEXT("DEPRECATED: Scripting test deprecated task"), EAutomationExpectedErrorFlags::Contains, 0);
			UConversationGraphNode* NoTag = UE::ConversationScriptingTest::AddEntryPoint(*Graph, FGameplayTag());
			UConversationGraphNode* Unknown = AddTask(300, 0);
			MakeClassMissing(*Unknown);
			UConversationGraphNode* First = AddTask(300, 300);
			UConversationGraphNode* Duplicate = AddTask(300, 600);
			Duplicate->NodeGuid = First->NodeGuid;
			UConversationGraphNode* Deprecated =
				UE::ConversationScriptingTest::AddTask(*Graph, UConversationScriptingTestDeprecatedTask::StaticClass(), 300, 900);
			UConversationGraphNode* Clean = AddTask(300, 1200);
			FSubsystem::RecompileDatabase(Database);

			const TArray<FConversationCompileMessage> Messages = FSubsystem::GetCompileMessages(Database);
			const auto MessagesOf = [&Messages](const UEdGraphNode* Node)
			{
				TArray<FString> Result;
				for (const FConversationCompileMessage& Message : Messages)
				{
					if (Message.GraphNode == Node)
					{
						Result.Add(Message.Message);
					}
				}
				return Result;
			};
			TestEqual(TEXT("Entry without a tag"), MessagesOf(NoTag), TArray<FString>({ TEXT("No EntryTag set") }));
			TestEqual(TEXT("Node without an instance: compiler first, then the load-time class error"), MessagesOf(Unknown).Num(), 2);
			TestEqual(TEXT("Unknown Node"), MessagesOf(Unknown).IsEmpty() ? FString() : MessagesOf(Unknown)[0], FString(TEXT("Unknown Node")));
			TestEqual(TEXT("Duplicate GUID"), MessagesOf(Duplicate), TArray<FString>({ TEXT("Duplicate GUID") }));
			TestEqual(TEXT("Deprecated class"), MessagesOf(Deprecated).Num(), 1);
			TestTrue(TEXT("Deprecated class text"), MessagesOf(Deprecated).Num() == 1 && MessagesOf(Deprecated)[0].Contains(TEXT("DEPRECATED")));
			TestEqual(TEXT("Clean node"), MessagesOf(Clean).Num(), 0);
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::GetCompileMessages(nullptr);
			});
		});
	});
	Describe("Authoring", [this]()
	{
		BeforeEach([]()
		{
			// the class cache lists Blueprint classes from the asset registry; placeability raises while it gathers
			IAssetRegistry::GetChecked().WaitForCompletion();
		});

		It("builds entry -> task -> two tasks and compiles the links, X order included", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = FSubsystem::AddEntryPoint(Graph, EntryTag(), FVector2D(0, 0));
			UConversationGraphNode* First = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(300, 0), Entry);
			UConversationGraphNode* Left = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(600, 0));
			UConversationGraphNode* Right = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(900, 0));
			if (!TestNotNull(TEXT("Entry"), Entry) || !TestNotNull(TEXT("First"), First) || !TestNotNull(TEXT("Left"), Left)
				|| !TestNotNull(TEXT("Right"), Right))
			{
				return;
			}
			FSubsystem::ConnectNodes(First, Right);
			FSubsystem::ConnectNodes(First, Left);

			TestTrue(TEXT("Entry point class"), Entry->IsA<UConversationGraphNode_EntryPoint>()
				&& Entry->GetRuntimeNode<UConversationEntryPointNode>() != nullptr);
			TestEqual(TEXT("Entry tag written"), Entry->GetRuntimeNode<UConversationEntryPointNode>()->EntryTag, EntryTag());
			TestTrue(TEXT("Task class"), First->GetRuntimeNode<UConversationScriptingTestTask>() != nullptr);
			TestTrue(TEXT("Instances live in the database"), First->NodeInstance->GetOuter() == Database);
			TestTrue(TEXT("Transactional"), First->HasAnyFlags(RF_Transactional) && First->NodeInstance->HasAnyFlags(RF_Transactional));
			const TArray<FConversationEntryList> Entries = EntryTagsOf(*Database);
			TestTrue(TEXT("Entry compiled"), Entries.Num() == 1 && Entries[0].EntryTag == EntryTag()
				&& Entries[0].DestinationList == TArray<FGuid>({ Entry->NodeGuid }));
			TestEqual(TEXT("Entry -> First compiled at creation"), OutputConnectionsOf(*Entry), TArray<FGuid>({ First->NodeGuid }));
			TestEqual(TEXT("First -> Left, Right in X order, not link order"), OutputConnectionsOf(*First)
				, TArray<FGuid>({ Left->NodeGuid, Right->NodeGuid }));
			TestEqual(TEXT("Linked nodes in link order"), FSubsystem::GetOutputLinkedNodes(First), TArray<UEdGraphNode*>({ Right, Left }));
			TestEqual(TEXT("Incoming raw links"), FSubsystem::GetInputLinkedNodes(Left), TArray<UEdGraphNode*>({ First }));
			TestEqual(TEXT("An entry point has no incoming links"), FSubsystem::GetInputLinkedNodes(Entry).Num(), 0);
			UConversationGraphNode* Choice = FSubsystem::AddSubNode(First, UConversationChoiceNode::StaticClass());
			ExpectRaise(TEXT("Linked nodes of a subnode"), TEXT("subnodes carry no links"), [Choice]()
			{
				FSubsystem::GetOutputLinkedNodes(Choice);
			});
			ExpectRaise(TEXT("Linked nodes of null"), TEXT("null"), []()
			{
				FSubsystem::GetOutputLinkedNodes(nullptr);
			});
			UEdGraphNode_Comment* Comment = UE::ConversationScriptingTest::AddCommentNode(*Graph);
			ExpectRaise(TEXT("Linked nodes of a comment node"), TEXT("neither a Conversation node nor a reroute node"), [Comment]()
			{
				FSubsystem::GetInputLinkedNodes(Comment);
			});
			ExpectRaise(TEXT("Position out of range"), TEXT("finite graph units"), [this]()
			{
				FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(1.0e12, 0));
			});
			ExpectRaise(TEXT("Position not a number"), TEXT("finite graph units"), [this]()
			{
				FSubsystem::AddEntryPoint(Graph, FGameplayTag(), FVector2D(0, std::numeric_limits<double>::quiet_NaN()));
			});
			TestTrue(TEXT("All reachable"), FSubsystem::GetUnreachableGraphNodes(Database).IsEmpty());
			TestTrue(TEXT("Dirty"), Database->GetOutermost()->IsDirty());

			UConversationGraphNode* Untagged = FSubsystem::AddEntryPoint(Graph, FGameplayTag(), FVector2D(0, 300));
			bool bNoTagReported = false;
			for (const FConversationCompileMessage& Message : FSubsystem::GetCompileMessages(Database))
			{
				bNoTagReported |= Message.GraphNode == Untagged && Message.Message.Contains(TEXT("No EntryTag"));
			}
			TestTrue(TEXT("An invalid tag is accepted and reported by the compiler"), bNoTagReported);
		});

		It("refuses a task of an abstract, deprecated or null class, in a null or orphan graph, or linked from a subnode or another graph", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Task = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(0, 0));
			UConversationGraphNode* Choice = FSubsystem::AddSubNode(Task, UConversationChoiceNode::StaticClass());
			UConversationDatabase* Other = Sandbox->CreateDatabase();
			if (!TestNotNull(TEXT("Other"), Other))
			{
				return;
			}
			UConversationGraph* OtherGraph = AddGraph(*Other);
			const int32 NodeCount = Graph->Nodes.Num();

			ExpectRaise(TEXT("LinkFrom subnode"), TEXT("subnodes carry no links"), [this, Choice]()
			{
				FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(300, 0), Choice);
			});
			ExpectRaise(TEXT("LinkFrom of another graph"), TEXT("not a node of Graph"), [this, Task, OtherGraph]()
			{
				FSubsystem::AddTask(OtherGraph, UConversationScriptingTestTask::StaticClass(), FVector2D(300, 0), Task);
			});
			ExpectRaise(TEXT("Abstract class"), TEXT("not a placeable"), [this]()
			{
				FSubsystem::AddTask(Graph, UConversationTaskNode::StaticClass(), FVector2D(300, 0));
			});
			ExpectRaise(TEXT("Deprecated class"), TEXT("not a placeable"), [this]()
			{
				FSubsystem::AddTask(Graph, UConversationScriptingTestDeprecatedTask::StaticClass(), FVector2D(300, 0));
			});
			ExpectRaise(TEXT("Null class"), TEXT("not a placeable"), [this]()
			{
				FSubsystem::AddTask(Graph, nullptr, FVector2D(300, 0));
			});
			ExpectRaise(TEXT("Null graph"), TEXT("null"), []()
			{
				FSubsystem::AddTask(nullptr, UConversationScriptingTestTask::StaticClass(), FVector2D(300, 0));
			});
			ExpectRaise(TEXT("Null graph"), TEXT("null"), []()
			{
				FSubsystem::AddEntryPoint(nullptr, FGameplayTag(), FVector2D::ZeroVector);
			});
			UConversationGraph* Loose = NewObject<UConversationGraph>(GetTransientPackage());
			ExpectRaise(TEXT("Graph outside a database"), TEXT("not a graph of a Conversation Database"), [Loose]()
			{
				FSubsystem::AddTask(Loose, UConversationScriptingTestTask::StaticClass(), FVector2D::ZeroVector);
			});
			TestEqual(TEXT("Nothing added"), Graph->Nodes.Num(), NodeCount);
			TestEqual(TEXT("Nothing added to the other graph"), OtherGraph->Nodes.Num(), 0);
		});

		It("attaches, orders, moves and removes subnodes of every kind", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = FSubsystem::AddEntryPoint(Graph, EntryTag(), FVector2D(0, 0));
			UConversationGraphNode* Task = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(300, 0), Entry);
			UConversationGraphNode* OtherTask = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(600, 0), Entry);
			UConversationGraphNode* Requirement = FSubsystem::AddSubNode(Task, UConversationScriptingTestRequirement::StaticClass());
			UConversationGraphNode* SideEffect = FSubsystem::AddSubNode(Task, UConversationScriptingTestSideEffect::StaticClass());
			UConversationGraphNode* Choice = FSubsystem::AddSubNode(Task, UConversationChoiceNode::StaticClass(), /*Index*/ 1);
			TestNotNull(TEXT("Requirement"), Requirement);
			TestNotNull(TEXT("SideEffect"), SideEffect);
			TestNotNull(TEXT("Choice"), Choice);
			if (Requirement == nullptr || SideEffect == nullptr || Choice == nullptr)
			{
				return;
			}
			TestTrue(TEXT("Kinds follow the class"), Requirement->IsA<UConversationGraphNode_Requirement>()
				&& SideEffect->IsA<UConversationGraphNode_SideEffect>() && Choice->IsA<UConversationGraphNode_Choice>());
			TestEqual(TEXT("Index honored, no duplicate"), FSubsystem::GetSubNodes(Task), FNodes({ Requirement, Choice, SideEffect }));
			const UConversationTaskNode* TaskInstance = Task->GetRuntimeNode<UConversationTaskNode>();
			if (!TestNotNull(TEXT("Task instance"), TaskInstance))
			{
				return;
			}
			TestTrue(TEXT("Compiled into the task's SubNodes"), TaskInstance->SubNodes.Num() == 3
				&& TaskInstance->SubNodes[1] == Choice->NodeInstance);

			FSubsystem::MoveSubNode(Choice, Task, /*Index*/ 0);
			TestEqual(TEXT("Reordered within the task"), FSubsystem::GetSubNodes(Task), FNodes({ Choice, Requirement, SideEffect }));
			FSubsystem::MoveSubNode(Requirement, OtherTask);
			TestEqual(TEXT("Moved away"), FSubsystem::GetSubNodes(Task), FNodes({ Choice, SideEffect }));
			TestEqual(TEXT("Moved onto the other task"), FSubsystem::GetSubNodes(OtherTask), FNodes({ Requirement }));
			TestTrue(TEXT("Other task compiled"), OtherTask->GetRuntimeNode<UConversationTaskNode>()->SubNodes.Num() == 1);
			TestTrue(TEXT("Source task compiled"), TaskInstance->SubNodes.Num() == 2);

			// a second graph of the same database, as another graph of one asset
			UConversationGraph* SecondGraph = AddGraph(*Database);
			UConversationGraphNode* FarTask = FSubsystem::AddTask(SecondGraph, UConversationScriptingTestTask::StaticClass(), FVector2D::ZeroVector);
			FSubsystem::MoveSubNode(SideEffect, FarTask);
			TestEqual(TEXT("Moved across graphs"), FSubsystem::GetSubNodes(FarTask), FNodes({ SideEffect }));
			if (SideEffect == nullptr)
			{
				return;
			}
			TestTrue(TEXT("Re-outered into the new graph"), SideEffect->GetOuter() == SecondGraph);
			TestTrue(TEXT("Still found by GUID"), FSubsystem::FindGraphNodeByGuid(Database, SideEffect->NodeGuid) == SideEffect);

			FSubsystem::RemoveSubNode(Choice);
			TestTrue(TEXT("Removed"), FSubsystem::GetSubNodes(Task).IsEmpty() && TaskInstance->SubNodes.IsEmpty());
			ExpectRaise(TEXT("Removed subnode handle"), TEXT("stale"), [Choice]()
			{
				FSubsystem::RemoveSubNode(Choice);
			});

			UConversationDatabase* Other = Sandbox->CreateDatabase();
			if (!TestNotNull(TEXT("Other"), Other))
			{
				return;
			}
			UConversationGraph* OtherGraph = AddGraph(*Other);
			UConversationGraphNode* ForeignTask =
				FSubsystem::AddTask(OtherGraph, UConversationScriptingTestTask::StaticClass(), FVector2D::ZeroVector);
			ExpectRaise(TEXT("Move across databases"), TEXT("within one database"), [Requirement, ForeignTask]()
			{
				FSubsystem::MoveSubNode(Requirement, ForeignTask);
			});
			ExpectRaise(TEXT("Non-task owner"), TEXT("attach to tasks only"), [Entry]()
			{
				FSubsystem::AddSubNode(Entry, UConversationChoiceNode::StaticClass());
			});
			ExpectRaise(TEXT("Subnode as owner"), TEXT("attach to tasks only"), [Requirement]()
			{
				FSubsystem::AddSubNode(Requirement, UConversationChoiceNode::StaticClass());
			});
			ExpectRaise(TEXT("Class without a subnode kind"), TEXT("not a requirement, choice or side effect"), [Task]()
			{
				FSubsystem::AddSubNode(Task, nullptr);
			});
			ExpectRaise(TEXT("Abstract subnode class"), TEXT("not a placeable"), [Task]()
			{
				FSubsystem::AddSubNode(Task, UConversationRequirementNode::StaticClass());
			});
			ExpectRaise(TEXT("Move a task"), TEXT("not a subnode"), [Task, OtherTask]()
			{
				FSubsystem::MoveSubNode(Task, OtherTask);
			});
			ExpectRaise(TEXT("Move onto a subnode"), TEXT("not a task"), [Requirement, SideEffect]()
			{
				FSubsystem::MoveSubNode(Requirement, SideEffect);
			});
			ExpectRaise(TEXT("Remove a task as a subnode"), TEXT("use RemoveGraphNode"), [Task]()
			{
				FSubsystem::RemoveSubNode(Task);
			});
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::AddSubNode(nullptr, UConversationChoiceNode::StaticClass());
			});
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::MoveSubNode(nullptr, nullptr);
			});
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::RemoveSubNode(nullptr);
			});
		});

		It("links under the editor's rules, refuses cycles with the editor's check off, and reports replacing links", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = FSubsystem::AddEntryPoint(Graph, EntryTag(), FVector2D(0, 0));
			UConversationGraphNode* A = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(300, 0), Entry);
			UConversationGraphNode* B = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(600, 0), A);
			UConversationGraphNode* C = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(900, 0), B);
			UConversationGraphNode* Choice = FSubsystem::AddSubNode(A, UConversationChoiceNode::StaticClass());

			IConsoleVariable* CheckForCycles = IConsoleManager::Get().FindConsoleVariable(TEXT("ConversationEditor.CheckForCycles"));
			if (!TestNotNull(TEXT("Cycle cvar"), CheckForCycles))
			{
				return;
			}
			const bool bWasChecking = CheckForCycles->GetBool();
			CheckForCycles->Set(false, ECVF_SetByCode);
			ON_SCOPE_EXIT
			{
				CheckForCycles->Set(bWasChecking, ECVF_SetByCode);
			};
			const FConversationConnectionCheck Cycle = FSubsystem::CanConnectNodes(C, A);
			TestTrue(TEXT("Cycle reported"), !Cycle.bAllowed && !Cycle.bReplacesExisting && Cycle.Reason.Contains(TEXT("cycle")));
			ExpectRaise(TEXT("Cycle through three nodes"), TEXT("cycle"), [A, C]()
			{
				FSubsystem::ConnectNodes(C, A);
			});
			ExpectRaise(TEXT("Self link"), TEXT("cycle"), [A]()
			{
				FSubsystem::ConnectNodes(A, A);
			});
			TestEqual(TEXT("Graph unchanged"), FSubsystem::GetOutputLinkedNodes(C).Num(), 0);
			TestEqual(TEXT("Compiled links unchanged"), OutputConnectionsOf(*C).Num(), 0);

			const FConversationConnectionCheck Already = FSubsystem::CanConnectNodes(A, B);
			TestTrue(TEXT("Already linked is not allowed"), !Already.bAllowed && Already.Reason.Contains(TEXT("already linked")));
			TestTrue(TEXT("Allowed"), FSubsystem::CanConnectNodes(Entry, C).bAllowed);
			ExpectRaise(TEXT("Entry point as To"), TEXT("has no input pin"), [A, Entry]()
			{
				FSubsystem::ConnectNodes(A, Entry);
			});
			ExpectRaise(TEXT("Subnode as From"), TEXT("subnodes carry no links"), [Choice, B]()
			{
				FSubsystem::ConnectNodes(Choice, B);
			});
			ExpectRaise(TEXT("Subnode as To"), TEXT("subnodes carry no links"), [Choice, B]()
			{
				FSubsystem::CanConnectNodes(B, Choice);
			});
			UConversationDatabase* Other = Sandbox->CreateDatabase();
			if (!TestNotNull(TEXT("Other"), Other))
			{
				return;
			}
			UConversationGraphNode* Foreign =
				FSubsystem::AddTask(AddGraph(*Other), UConversationScriptingTestTask::StaticClass(), FVector2D::ZeroVector);
			ExpectRaise(TEXT("Different graphs"), TEXT("different graphs"), [A, Foreign]()
			{
				FSubsystem::ConnectNodes(A, Foreign);
			});
			ExpectRaise(TEXT("Null"), TEXT("null"), [A]()
			{
				FSubsystem::ConnectNodes(A, nullptr);
			});
			ExpectRaise(TEXT("Null"), TEXT("null"), [A]()
			{
				FSubsystem::CanConnectNodes(nullptr, A);
			});

			// a reroute node limited to one output link: the editor's response is "replace", which the script refuses
			UConversationGraphNode_Knot* Knot = FSubsystem::InsertRerouteNode(B, C, FVector2D(750, 0));
			if (!TestNotNull(TEXT("Knot"), Knot))
			{
				return;
			}
			IConsoleVariable* SingleOutput =
				IConsoleManager::Get().FindConsoleVariable(TEXT("ConversationEditor.DisallowMultipleRerouteNodeOutputLinks"));
			if (!TestNotNull(TEXT("Reroute cvar"), SingleOutput))
			{
				return;
			}
			const bool bWasSingle = SingleOutput->GetBool();
			SingleOutput->Set(true, ECVF_SetByCode);
			ON_SCOPE_EXIT
			{
				SingleOutput->Set(bWasSingle, ECVF_SetByCode);
			};
			UConversationGraphNode* D = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(900, 300));
			const FConversationConnectionCheck Replacing = FSubsystem::CanConnectNodes(Knot, D);
			TestTrue(TEXT("Replacing reported")
				, !Replacing.bAllowed && Replacing.bReplacesExisting && Replacing.Reason.Contains(TEXT("Disconnect it first")));
			ExpectRaise(TEXT("Replacing link"), TEXT("Disconnect it first"), [Knot, D]()
			{
				FSubsystem::ConnectNodes(Knot, D);
			});
			TestEqual(TEXT("Knot still links C only"), FSubsystem::GetOutputLinkedNodes(Knot), TArray<UEdGraphNode*>({ C }));
			const int32 NodeCount = Graph->Nodes.Num();
			ExpectRaise(TEXT("AddTask linked from a reroute node limited to one link"), TEXT("Nothing was added"), [this, Knot]()
			{
				FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(1200, 0), Knot);
			});
			TestEqual(TEXT("The refused task was not added"), Graph->Nodes.Num(), NodeCount);
			{
				// a refusal inside a caller's transaction (ScopedEditorTransaction from Python) must not cancel the caller's
				const FScopedTransaction Outer(LOCTEXT("OuterTransaction", "Script step"));
				ExpectRaise(TEXT("Refused inside an outer transaction"), TEXT("Nothing was added"), [this, Knot]()
				{
					FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(1200, 0), Knot);
				});
				TestTrue(TEXT("The caller's transaction is still open"), GEditor->IsTransactionActive());
				TestEqual(TEXT("Nothing added inside the outer transaction"), Graph->Nodes.Num(), NodeCount);
			}
			// the schema answers "replace" for a reroute output pin with no link too; the script links it, as the editor does
			FSubsystem::DisconnectNodes(Knot, C);
			const FConversationConnectionCheck Unlinked = FSubsystem::CanConnectNodes(Knot, C);
			TestTrue(TEXT("Unlinked reroute node allowed"), Unlinked.bAllowed && !Unlinked.bReplacesExisting);
			FSubsystem::ConnectNodes(Knot, C);
			TestEqual(TEXT("Knot relinked to C"), FSubsystem::GetOutputLinkedNodes(Knot), TArray<UEdGraphNode*>({ C }));
			SingleOutput->Set(false, ECVF_SetByCode);
			FSubsystem::ConnectNodes(Knot, D);
			TestEqual(TEXT("Knot splits with the cvar off"), FSubsystem::GetOutgoingGraphNodes(B), FNodes({ C, D }));
		});

		It("inserts reroute nodes on links, disconnects, and deletes nodes with their links and subnodes", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = FSubsystem::AddEntryPoint(Graph, EntryTag(), FVector2D(0, 0));
			UConversationGraphNode* A = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(300, 0), Entry);
			TestNotNull(TEXT("A"), A);
			if (A == nullptr)
			{
				return;
			}
			UConversationGraphNode* B = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(600, 0), A);
			UConversationGraphNode* Choice = FSubsystem::AddSubNode(A, UConversationChoiceNode::StaticClass());

			UConversationGraphNode_Knot* Knot = FSubsystem::InsertRerouteNode(Entry, A, FVector2D(150, 0));
			if (!TestNotNull(TEXT("Knot"), Knot))
			{
				return;
			}
			TestEqual(TEXT("Knot on the wire"), FSubsystem::GetOutputLinkedNodes(Entry), TArray<UEdGraphNode*>({ Knot }));
			TestEqual(TEXT("Knot leads to A"), FSubsystem::GetOutputLinkedNodes(Knot), TArray<UEdGraphNode*>({ A }));
			TestEqual(TEXT("Followed through"), FSubsystem::GetOutgoingGraphNodes(Entry), FNodes({ A }));
			if (A == nullptr)
			{
				return;
			}
			TestEqual(TEXT("Compiled connections unchanged"), OutputConnectionsOf(*Entry), TArray<FGuid>({ A->NodeGuid }));
			TestEqual(TEXT("Listed"), FSubsystem::GetRerouteNodes(Database), TArray<UConversationGraphNode_Knot*>({ Knot }));
			ExpectRaise(TEXT("Reroute on unlinked nodes"), TEXT("not linked"), [Entry, B]()
			{
				FSubsystem::InsertRerouteNode(Entry, B, FVector2D::ZeroVector);
			});
			ExpectRaise(TEXT("Reroute on the replaced link"), TEXT("not linked"), [Entry, A]()
			{
				FSubsystem::InsertRerouteNode(Entry, A, FVector2D::ZeroVector);
			});

			FSubsystem::DisconnectNodes(A, B);
			TestEqual(TEXT("Disconnected"), FSubsystem::GetOutputLinkedNodes(A).Num(), 0);
			TestEqual(TEXT("Disconnect compiled"), OutputConnectionsOf(*A).Num(), 0);
			TestEqual(TEXT("B unreachable"), FSubsystem::GetUnreachableGraphNodes(Database), FNodes({ B }));
			ExpectRaise(TEXT("Disconnect unlinked"), TEXT("not linked"), [A, B]()
			{
				FSubsystem::DisconnectNodes(A, B);
			});
			ExpectRaise(TEXT("Disconnect through a reroute node is not a direct link"), TEXT("not linked"), [Entry, A]()
			{
				FSubsystem::DisconnectNodes(Entry, A);
			});
			FSubsystem::DisconnectNodes(Knot, A);
			TestEqual(TEXT("Reroute link broken"), FSubsystem::GetOutgoingGraphNodes(Entry).Num(), 0);
			FSubsystem::RemoveGraphNode(Knot);
			TestEqual(TEXT("Knot removed with its link"), FSubsystem::GetOutputLinkedNodes(Entry).Num(), 0);
			TestEqual(TEXT("No reroute nodes left"), FSubsystem::GetRerouteNodes(Database).Num(), 0);

			FSubsystem::ConnectNodes(Entry, A);
			FSubsystem::ConnectNodes(A, B);
			ExpectRaise(TEXT("Subnode to RemoveGraphNode"), TEXT("use RemoveSubNode"), [Choice]()
			{
				FSubsystem::RemoveGraphNode(Choice);
			});
			A->bIsReadOnly = true;
			ExpectRaise(TEXT("Read-only node"), TEXT("read-only and cannot be deleted"), [A]()
			{
				FSubsystem::RemoveGraphNode(A);
			});
			A->bIsReadOnly = false;
			FSubsystem::RemoveGraphNode(A);
			TestEqual(TEXT("A gone"), FSubsystem::GetGraphNodes(Database, /*bIncludeSubNodes*/ true), FNodes({ Entry, B }));
			TestEqual(TEXT("Entry's link gone"), FSubsystem::GetOutputLinkedNodes(Entry).Num(), 0);
			TestEqual(TEXT("B's incoming link gone"), FSubsystem::GetInputLinkedNodes(B).Num(), 0);
			TestEqual(TEXT("Compiled without A"), OutputConnectionsOf(*Entry).Num(), 0);
			TestFalse(TEXT("Reachable map without A"), Database->IsNodeReachable(A->NodeGuid));
			ExpectRaise(TEXT("Removed node handle"), TEXT("stale"), [A]()
			{
				FSubsystem::RemoveGraphNode(A);
			});
			UEdGraphNode_Comment* Comment = UE::ConversationScriptingTest::AddCommentNode(*Graph);
			ExpectRaise(TEXT("Comment node"), TEXT("neither a Conversation node nor a reroute node"), [Comment]()
			{
				FSubsystem::RemoveGraphNode(Comment);
			});
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::RemoveGraphNode(nullptr);
			});
			ExpectRaise(TEXT("Null"), TEXT("null"), [B]()
			{
				FSubsystem::DisconnectNodes(nullptr, B);
			});
			ExpectRaise(TEXT("Null"), TEXT("null"), [B]()
			{
				FSubsystem::InsertRerouteNode(B, nullptr, FVector2D::ZeroVector);
			});
		});

		It("orders outgoing nodes by re-spacing X and refuses what X cannot order", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = FSubsystem::AddEntryPoint(Graph, EntryTag(), FVector2D(0, 0));
			UConversationGraphNode* Hub = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(300, 0), Entry);
			UConversationGraphNode* A = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(600, 0), Hub);
			UConversationGraphNode* B = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(650, 0), Hub);
			UConversationGraphNode* C = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(700, 0), Hub);
			UConversationGraphNode_Knot* Knot = FSubsystem::InsertRerouteNode(Hub, B, FVector2D(640, 100));
			if (!TestNotNull(TEXT("Knot"), Knot))
			{
				return;
			}
			TestEqual(TEXT("Initial order"), OutputConnectionsOf(*Hub), TArray<FGuid>({ A->NodeGuid, B->NodeGuid, C->NodeGuid }));
			const int32 LeftmostX = FMath::Min3(A->NodePosX, Knot->NodePosX, C->NodePosX);

			FSubsystem::SetOutgoingOrder(Hub, { C, Knot, A });
			TestEqual(TEXT("Reversed through the reroute node"), OutputConnectionsOf(*Hub)
				, TArray<FGuid>({ C->NodeGuid, B->NodeGuid, A->NodeGuid }));
			TestTrue(TEXT("Distinct, increasing X")
				, C->NodePosX < Knot->NodePosX && Knot->NodePosX < A->NodePosX && A->NodePosX - C->NodePosX >= 500);
			TestEqual(TEXT("Y kept"), A->NodePosY, 0);
			TestEqual(TEXT("Leftmost kept"), C->NodePosX, LeftmostX);

			ExpectRaise(TEXT("Missing target"), TEXT("missing from OrderedTargets"), [Hub, C, A]()
			{
				FSubsystem::SetOutgoingOrder(Hub, { C, A });
			});
			ExpectRaise(TEXT("Extra target"), TEXT("is not linked from"), [Hub, C, Knot, A, B]()
			{
				FSubsystem::SetOutgoingOrder(Hub, { C, Knot, A, B });
			});
			ExpectRaise(TEXT("Duplicate target"), TEXT("listed twice"), [Hub, C, Knot, A]()
			{
				FSubsystem::SetOutgoingOrder(Hub, { C, Knot, A, A });
			});
			UConversationGraphNode* Choice = FSubsystem::AddSubNode(Hub, UConversationChoiceNode::StaticClass());
			ExpectRaise(TEXT("Subnode as From"), TEXT("subnodes carry no links"), [Choice]()
			{
				FSubsystem::SetOutgoingOrder(Choice, {});
			});
			UConversationGraphNode* D = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(900, 300), Knot);
			ExpectRaise(TEXT("Multi-output reroute node"), TEXT("link order"), [Hub, C, Knot, A]()
			{
				FSubsystem::SetOutgoingOrder(Hub, { A, Knot, C });
			});
			FSubsystem::DisconnectNodes(Knot, D);
			// the split sits one reroute node further down the chain: Hub -> Knot -> Second -> {B, D}
			UConversationGraphNode_Knot* Second = FSubsystem::InsertRerouteNode(Knot, B, FVector2D(660, 150));
			if (!TestNotNull(TEXT("Second"), Second))
			{
				return;
			}
			FSubsystem::ConnectNodes(Second, D);
			const FString ChainWording = FString::Printf(TEXT("%s behind %s"), *Second->GetName(), *Knot->GetName());
			ExpectRaise(TEXT("Split behind a reroute chain"), *ChainWording, [Hub, C, Knot, A]()
			{
				FSubsystem::SetOutgoingOrder(Hub, { A, Knot, C });
			});
			FSubsystem::DisconnectNodes(Second, D);
			FSubsystem::ConnectNodes(A, C);
			ExpectRaise(TEXT("Target with a second parent"), TEXT("also linked from"), [Hub, C, Knot, A]()
			{
				FSubsystem::SetOutgoingOrder(Hub, { A, Knot, C });
			});
			TestEqual(TEXT("Order unchanged by the refusals"), OutputConnectionsOf(*Hub), TArray<FGuid>({ C->NodeGuid, B->NodeGuid, A->NodeGuid }));
			// a reroute parent lists its children in link order, so C's X orders nothing for it: D -> ParentKnot -> C
			FSubsystem::DisconnectNodes(A, C);
			FSubsystem::ConnectNodes(D, C);
			UConversationGraphNode_Knot* ParentKnot = FSubsystem::InsertRerouteNode(D, C, FVector2D(800, 300));
			if (!TestNotNull(TEXT("ParentKnot"), ParentKnot))
			{
				return;
			}
			TestEqual(TEXT("C's parents"), FSubsystem::GetInputLinkedNodes(C), TArray<UEdGraphNode*>({ Hub, ParentKnot }));
			ExpectNoRaise(TEXT("Target behind a reroute parent"), [Hub, C, Knot, A]()
			{
				FSubsystem::SetOutgoingOrder(Hub, { A, Knot, C });
			});
			TestEqual(TEXT("Reordered past the reroute parent"), OutputConnectionsOf(*Hub), TArray<FGuid>({ A->NodeGuid, B->NodeGuid, C->NodeGuid }));
			ExpectRaise(TEXT("Null"), TEXT("null"), []()
			{
				FSubsystem::SetOutgoingOrder(nullptr, {});
			});
		});

		It("copies branches with subnodes within and across databases, dropping outside links", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = FSubsystem::AddEntryPoint(Graph, EntryTag(), FVector2D(0, 0));
			UConversationGraphNode* A = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(300, 0), Entry);
			UConversationGraphNode* B = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(600, 0), A);
			UConversationGraphNode* Outside = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(900, 0), B);
			UConversationGraphNode* Choice = FSubsystem::AddSubNode(A, UConversationChoiceNode::StaticClass());
			UConversationGraphNode_Knot* Knot = FSubsystem::InsertRerouteNode(A, B, FVector2D(450, 0));
			if (!TestNotNull(TEXT("A"), A) || !TestNotNull(TEXT("B"), B) || !TestNotNull(TEXT("Outside"), Outside)
				|| !TestNotNull(TEXT("Choice"), Choice) || !TestNotNull(TEXT("Knot"), Knot))
			{
				return;
			}
			CastChecked<UConversationScriptingTestTask>(A->NodeInstance)->Weight = 7;
			const int32 NodeCount = Graph->Nodes.Num();

			const TArray<UEdGraphNode*> Copies = FSubsystem::CopyGraphNodes({ A, Knot, B }, Graph, FVector2D(300, 600));
			if (!TestEqual(TEXT("One copy per node"), Copies.Num(), 3))
			{
				return;
			}
			UConversationGraphNode* CopyA = Cast<UConversationGraphNode>(Copies[0]);
			UConversationGraphNode_Knot* CopyKnot = Cast<UConversationGraphNode_Knot>(Copies[1]);
			UConversationGraphNode* CopyB = Cast<UConversationGraphNode>(Copies[2]);
			TestNotNull(TEXT("Copy of A"), CopyA);
			TestNotNull(TEXT("Copy of the knot"), CopyKnot);
			TestNotNull(TEXT("Copy of B"), CopyB);
			if (CopyA == nullptr || CopyKnot == nullptr || CopyB == nullptr)
			{
				return;
			}
			TestEqual(TEXT("Three nodes added"), Graph->Nodes.Num(), NodeCount + 3);
			TestTrue(TEXT("New GUIDs"), CopyA->NodeGuid != A->NodeGuid && CopyB->NodeGuid != B->NodeGuid && CopyKnot->NodeGuid != Knot->NodeGuid);
			TestTrue(TEXT("Settings copied"), CopyA->NodeInstance != A->NodeInstance
				&& CastChecked<UConversationScriptingTestTask>(CopyA->NodeInstance)->Weight == 7);
			const FNodes CopiedSubNodes = FSubsystem::GetSubNodes(CopyA);
			if (!TestEqual(TEXT("Subnode copied"), CopiedSubNodes.Num(), 1))
			{
				return;
			}
			TestTrue(TEXT("Subnode is a new node"), CopiedSubNodes[0] != Choice && CopiedSubNodes[0]->NodeGuid != Choice->NodeGuid);
			TestEqual(TEXT("Inner link through the knot survives"), FSubsystem::GetOutgoingGraphNodes(CopyA), FNodes({ CopyB }));
			TestEqual(TEXT("Link from Entry dropped"), FSubsystem::GetInputLinkedNodes(CopyA).Num(), 0);
			TestEqual(TEXT("Link to Outside dropped"), FSubsystem::GetOutputLinkedNodes(CopyB).Num(), 0);
			TestEqual(TEXT("Copies compiled as unreachable"), FSubsystem::GetUnreachableGraphNodes(Database), FNodes({ CopyA, CopyB }));
			if (CopyB == nullptr)
			{
				return;
			}
			TestEqual(TEXT("Copied link compiled"), OutputConnectionsOf(*CopyA), TArray<FGuid>({ CopyB->NodeGuid }));
			TestTrue(TEXT("Original untouched"), FSubsystem::GetOutgoingGraphNodes(Entry) == FNodes({ A })
				&& FSubsystem::GetOutgoingGraphNodes(B) == FNodes({ Outside }));

			UConversationDatabase* Other = Sandbox->CreateDatabase();
			if (!TestNotNull(TEXT("Other"), Other))
			{
				return;
			}
			UConversationGraph* OtherGraph = AddGraph(*Other);
			const TArray<UEdGraphNode*> Across = FSubsystem::CopyGraphNodes({ Entry, A }, OtherGraph, FVector2D::ZeroVector);
			if (!TestEqual(TEXT("Copied across"), Across.Num(), 2))
			{
				return;
			}
			UConversationGraphNode* FarEntry = CastChecked<UConversationGraphNode>(Across[0]);
			UConversationGraphNode* FarA = CastChecked<UConversationGraphNode>(Across[1]);
			const FNodes FarSubNodes = FSubsystem::GetSubNodes(FarA);
			if (!TestEqual(TEXT("Subnode copied across"), FarSubNodes.Num(), 1))
			{
				return;
			}
			TestTrue(TEXT("Instances re-outered into the other database"), FarA->NodeInstance->GetOuter() == Other
				&& FarEntry->NodeInstance->GetOuter() == Other && FarSubNodes[0]->NodeInstance->GetOuter() == Other);
			TestEqual(TEXT("Entry -> A link kept"), FSubsystem::GetOutgoingGraphNodes(FarEntry), FNodes({ FarA }));
			TestEqual(TEXT("A -> knot link dropped"), FSubsystem::GetOutputLinkedNodes(FarA).Num(), 0);
			const TArray<FConversationEntryList> FarEntries = EntryTagsOf(*Other);
			TestTrue(TEXT("Other database compiled")
				, FarEntries.Num() == 1 && FarEntries[0].DestinationList == TArray<FGuid>({ FarEntry->NodeGuid }));
			TestTrue(TEXT("Reachable in the other database"), FSubsystem::IsNodeReachable(FarA));

			// a cycle that leaves the copied set is no cycle of the copy: B -> Outside -> Cycle -> B is cut when Cycle stays behind
			UConversationGraphNode* Cycle = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(900, 300), Outside);
			if (!TestNotNull(TEXT("Cycle"), Cycle))
			{
				return;
			}
			Link(*Cycle, *B);
			const TArray<UEdGraphNode*> Partial = FSubsystem::CopyGraphNodes({ B, Outside }, Graph, FVector2D(600, 900));
			if (TestEqual(TEXT("Copied out of a cycle"), Partial.Num(), 2))
			{
				TestEqual(TEXT("Inner link copied"), FSubsystem::GetOutputLinkedNodes(Partial[0]), TArray<UEdGraphNode*>({ Partial[1] }));
				TestEqual(TEXT("Link back into the cycle dropped"), FSubsystem::GetOutputLinkedNodes(Partial[1]).Num(), 0);
			}
			ExpectRaise(TEXT("Whole cycle"), TEXT("cycle"), [this, B, Outside, Cycle]()
			{
				FSubsystem::CopyGraphNodes({ B, Outside, Cycle }, Graph, FVector2D(600, 1200));
			});
			FSubsystem::DisconnectNodes(Cycle, B);
			// the "Duplicate GUID" state the compiler reports would pair both sources with one copy
			const FGuid CycleGuid = Cycle->NodeGuid;
			Cycle->NodeGuid = B->NodeGuid;
			ExpectRaise(TEXT("Duplicate GUID"), TEXT("GUID"), [this, B, Cycle]()
			{
				FSubsystem::CopyGraphNodes({ B, Cycle }, Graph, FVector2D(600, 1200));
			});
			Cycle->NodeGuid = CycleGuid;

			const int32 OtherCount = OtherGraph->Nodes.Num();
			ExpectRaise(TEXT("Empty list"), TEXT("empty"), [OtherGraph]()
			{
				FSubsystem::CopyGraphNodes({}, OtherGraph, FVector2D::ZeroVector);
			});
			ExpectRaise(TEXT("Two graphs"), TEXT("different graphs"), [OtherGraph, A, FarA]()
			{
				FSubsystem::CopyGraphNodes({ A, FarA }, OtherGraph, FVector2D::ZeroVector);
			});
			ExpectRaise(TEXT("Subnode"), TEXT("copy the owning task"), [OtherGraph, Choice]()
			{
				FSubsystem::CopyGraphNodes({ Choice }, OtherGraph, FVector2D::ZeroVector);
			});
			ExpectRaise(TEXT("Duplicate"), TEXT("listed twice"), [OtherGraph, A]()
			{
				FSubsystem::CopyGraphNodes({ A, A }, OtherGraph, FVector2D::ZeroVector);
			});
			ExpectRaise(TEXT("Null target"), TEXT("null"), [A]()
			{
				FSubsystem::CopyGraphNodes({ A }, nullptr, FVector2D::ZeroVector);
			});
			ExpectRaise(TEXT("Null node"), TEXT("null"), [OtherGraph]()
			{
				FSubsystem::CopyGraphNodes({ nullptr }, OtherGraph, FVector2D::ZeroVector);
			});
			UEdGraphNode_Comment* Comment = UE::ConversationScriptingTest::AddCommentNode(*Graph);
			ExpectRaise(TEXT("Comment node"), TEXT("neither a Conversation node nor a reroute node"), [OtherGraph, Comment]()
			{
				FSubsystem::CopyGraphNodes({ Comment }, OtherGraph, FVector2D::ZeroVector);
			});
			// a cycle only the raw link can build: the copy refuses it rather than paste it
			Link(*Outside, *B);
			ExpectRaise(TEXT("Cycle among the copied nodes"), TEXT("cycle"), [OtherGraph, B, Outside]()
			{
				FSubsystem::CopyGraphNodes({ B, Outside }, OtherGraph, FVector2D::ZeroVector);
			});
			TestEqual(TEXT("Nothing copied by the refusals"), OtherGraph->Nodes.Num(), OtherCount);
		});

		It("undoes graph edits down to the compiled fields", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = FSubsystem::AddEntryPoint(Graph, EntryTag(), FVector2D(0, 0));
			UConversationGraphNode* A = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(300, 0), Entry);
			UConversationGraphNode* B = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(600, 0));
			const TArray<FGuid> EntryLinks = OutputConnectionsOf(*Entry);
			const int32 NodeCount = Graph->Nodes.Num();

			// each step: edit, check it compiled, undo, check the compiled state and the graph are back
			const auto UndoRestores = [this, Entry, A, B, NodeCount](const TCHAR* What, TFunctionRef<void()> Edit)
			{
				Edit();
				TestTrue(FString::Printf(TEXT("%s: undo"), What), GEditor->UndoTransaction());
				TestEqual(FString::Printf(TEXT("%s: node count restored"), What), Graph->Nodes.Num(), NodeCount);
				TestEqual(FString::Printf(TEXT("%s: A's compiled links restored"), What), OutputConnectionsOf(*A).Num(), 0);
				TestEqual(FString::Printf(TEXT("%s: A's compiled subnodes restored"), What)
					, A->GetRuntimeNode<UConversationTaskNode>()->SubNodes.Num(), 0);
				TestEqual(FString::Printf(TEXT("%s: A's subnodes restored"), What), FSubsystem::GetSubNodes(A).Num(), 0);
				TestEqual(FString::Printf(TEXT("%s: Entry's compiled links restored"), What), OutputConnectionsOf(*Entry)
					, TArray<FGuid>({ A->NodeGuid }));
				TestEqual(FString::Printf(TEXT("%s: B unreachable again"), What), FSubsystem::GetUnreachableGraphNodes(Database), FNodes({ B }));
			};
			UndoRestores(TEXT("ConnectNodes"), [A, B]()
			{
				FSubsystem::ConnectNodes(A, B);
			});
			UndoRestores(TEXT("AddSubNode"), [A]()
			{
				FSubsystem::AddSubNode(A, UConversationChoiceNode::StaticClass());
			});
			UndoRestores(TEXT("AddTask linked"), [this, A]()
			{
				FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(900, 0), A);
			});
			UndoRestores(TEXT("RemoveGraphNode"), [A]()
			{
				FSubsystem::RemoveGraphNode(A);
			});
			UndoRestores(TEXT("InsertRerouteNode"), [Entry, A]()
			{
				FSubsystem::InsertRerouteNode(Entry, A, FVector2D(150, 0));
			});
			UndoRestores(TEXT("CopyGraphNodes"), [this, A]()
			{
				FSubsystem::CopyGraphNodes({ A }, Graph, FVector2D(300, 600));
			});
			UndoRestores(TEXT("DisconnectNodes"), [Entry, A]()
			{
				FSubsystem::DisconnectNodes(Entry, A);
			});
			UndoRestores(TEXT("AddEntryPoint"), [this]()
			{
				FSubsystem::AddEntryPoint(Graph, EntryTag(1), FVector2D(0, 300));
			});
			TestTrue(TEXT("A still reachable"), FSubsystem::IsNodeReachable(A));
		});

		It("refuses every edit on a read-only database and during PIE", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = FSubsystem::AddEntryPoint(Graph, EntryTag(), FVector2D(0, 0));
			UConversationGraphNode* A = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(300, 0), Entry);
			UConversationGraphNode* B = FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D(600, 0));
			UConversationGraphNode* Choice = FSubsystem::AddSubNode(A, UConversationChoiceNode::StaticClass());
			UConversationDatabase* Other = Sandbox->CreateDatabase();
			if (!TestNotNull(TEXT("Other"), Other))
			{
				return;
			}
			UConversationGraph* OtherGraph = AddGraph(*Other);

			const auto RunEveryMutator = [this, Entry, A, B, Choice, OtherGraph](const TCHAR* Expected)
			{
				ExpectRaise(TEXT("AddEntryPoint"), Expected, [this]() { FSubsystem::AddEntryPoint(Graph, FGameplayTag(), FVector2D::ZeroVector); });
				ExpectRaise(TEXT("AddTask"), Expected, [this]()
				{
					FSubsystem::AddTask(Graph, UConversationScriptingTestTask::StaticClass(), FVector2D::ZeroVector);
				});
				ExpectRaise(TEXT("AddSubNode"), Expected, [A]() { FSubsystem::AddSubNode(A, UConversationChoiceNode::StaticClass()); });
				ExpectRaise(TEXT("MoveSubNode"), Expected, [Choice, B]() { FSubsystem::MoveSubNode(Choice, B); });
				ExpectRaise(TEXT("RemoveSubNode"), Expected, [Choice]() { FSubsystem::RemoveSubNode(Choice); });
				ExpectRaise(TEXT("ConnectNodes"), Expected, [A, B]() { FSubsystem::ConnectNodes(A, B); });
				ExpectRaise(TEXT("DisconnectNodes"), Expected, [Entry, A]() { FSubsystem::DisconnectNodes(Entry, A); });
				ExpectRaise(TEXT("InsertRerouteNode"), Expected, [Entry, A]() { FSubsystem::InsertRerouteNode(Entry, A, FVector2D::ZeroVector); });
				ExpectRaise(TEXT("RemoveGraphNode"), Expected, [B]() { FSubsystem::RemoveGraphNode(B); });
				ExpectRaise(TEXT("SetOutgoingOrder"), Expected, [Entry, A]() { FSubsystem::SetOutgoingOrder(Entry, { A }); });
				ExpectRaise(TEXT("CopyGraphNodes into it"), Expected
					, [this, A]() { FSubsystem::CopyGraphNodes({ A }, Graph, FVector2D::ZeroVector); });
			};
			{
				const UE::ConversationScriptingTest::FScopedFolderDenial DeniedFolder(IAssetTools::Get().GetWritableFolderPermissionList()
					, Sandbox->Folder());
				RunEveryMutator(TEXT("read-only"));
				// reading a read-only database is fine, and so is copying out of it
				TestEqual(TEXT("Read while read-only"), FSubsystem::GetOutputLinkedNodes(Entry), TArray<UEdGraphNode*>({ A }));
			}
			{
				const UE::ConversationScriptingTest::FScopedSimulatingInEditor Simulating;
				RunEveryMutator(TEXT("PIE"));
			}
			TestEqual(TEXT("Nothing changed"), FSubsystem::GetGraphNodes(Database, /*bIncludeSubNodes*/ true), FNodes({ Entry, A, Choice, B }));
			TestEqual(TEXT("Links unchanged"), FSubsystem::GetOutputLinkedNodes(Entry), TArray<UEdGraphNode*>({ A }));
			TestEqual(TEXT("Nothing copied"), OtherGraph->Nodes.Num(), 0);
		});

		It("lists the add menu's classes, loads a sandbox Blueprint task and drops it when hidden", [this]()
		{
			using FInfos = TArray<FConversationNodeClassInfo>;
			const auto FindInfo = [](const FInfos& Infos, const FString& ClassName) -> const FConversationNodeClassInfo*
			{
				return Infos.FindByPredicate([&ClassName](const FConversationNodeClassInfo& Info) { return Info.ClassName == ClassName; });
			};
			const FInfos Tasks = FSubsystem::GetPlaceableNodeClasses(UConversationTaskNode::StaticClass());
			const FConversationNodeClassInfo* TestTask = FindInfo(Tasks, UConversationScriptingTestTask::StaticClass()->GetName());
			if (!TestNotNull(TEXT("Test task listed"), TestTask))
			{
				return;
			}
			TestTrue(TEXT("Native entry"), !TestTask->bIsBlueprint && TestTask->LoadedClass == UConversationScriptingTestTask::StaticClass()
				&& TestTask->GeneratedClassPackage.IsEmpty());
			TestEqual(TEXT("Display name"), TestTask->DisplayName, FString(TEXT("Scripting Test Task")));
			TestEqual(TEXT("LoadNodeClass on a native entry"), FSubsystem::LoadNodeClass(*TestTask), UConversationScriptingTestTask::StaticClass());
			TestNull(TEXT("Abstract base not listed"), FindInfo(Tasks, UConversationTaskNode::StaticClass()->GetName()));
			TestNull(TEXT("Deprecated class not listed"), FindInfo(Tasks, UConversationScriptingTestDeprecatedTask::StaticClass()->GetName()));
			const FInfos Requirements = FSubsystem::GetPlaceableNodeClasses(UConversationRequirementNode::StaticClass());
			TestNull(TEXT("Not listed under another base"), FindInfo(Requirements, UConversationScriptingTestTask::StaticClass()->GetName()));
			TestTrue(TEXT("Placeable"), FSubsystem::IsPlaceableNodeClass(UConversationScriptingTestTask::StaticClass()));
			TestTrue(TEXT("Entry point class placeable"), FSubsystem::IsPlaceableNodeClass(UConversationEntryPointNode::StaticClass()));
			TestFalse(TEXT("Abstract not placeable"), FSubsystem::IsPlaceableNodeClass(UConversationTaskNode::StaticClass()));
			TestFalse(TEXT("Deprecated not placeable"), FSubsystem::IsPlaceableNodeClass(UConversationScriptingTestDeprecatedTask::StaticClass()));
			TestFalse(TEXT("Null not placeable"), FSubsystem::IsPlaceableNodeClass(nullptr));
			ExpectRaise(TEXT("Null base"), TEXT("null"), []()
			{
				FSubsystem::GetPlaceableNodeClasses(nullptr);
			});
			ExpectRaise(TEXT("Unknown native name"), TEXT("No native class"), []()
			{
				FConversationNodeClassInfo Forged;
				Forged.ClassName = TEXT("ConversationScriptingNoSuchClass");
				FSubsystem::LoadNodeClass(Forged);
			});
			ExpectRaise(TEXT("Native class outside the node hierarchy"), TEXT("not a Conversation node class"), []()
			{
				FConversationNodeClassInfo Forged;
				Forged.ClassName = TEXT("Actor");
				FSubsystem::LoadNodeClass(Forged);
			});
			// an unknown root passes the path conversion unchanged, so the failure is the registry's
			ExpectRaise(TEXT("Blueprint under a root that does not exist"), TEXT("no Blueprint asset"), []()
			{
				FConversationNodeClassInfo Forged;
				Forged.bIsBlueprint = true;
				Forged.ClassName = TEXT("BP_Nowhere_C");
				Forged.GeneratedClassPackage = TEXT("/NoSuchRoot/BP_Nowhere");
				FSubsystem::LoadNodeClass(Forged);
			});

			IAssetTools& AssetTools = IAssetTools::Get();
			UBlueprintFactory* Factory = NewObject<UBlueprintFactory>();
			Factory->ParentClass = UConversationScriptingTestTask::StaticClass();
			UBlueprint* Blueprint = Cast<UBlueprint>(AssetTools.CreateAsset(
				FTestAssetSandbox::UniqueName(TEXT("BP_CVTask")), Sandbox->Folder(), UBlueprint::StaticClass(), Factory));
			if (!TestNotNull(TEXT("Blueprint task created"), Blueprint) || !TestNotNull(TEXT("Generated class"), Blueprint->GeneratedClass.Get()))
			{
				return;
			}
			TestTrue(TEXT("Saved so the class cache treats the package as known"), Sandbox->SaveDirtyPackages());
			// the class cache rebuilds on OnBlueprintCompiled; the save itself fires nothing it listens to
			FKismetEditorUtilities::CompileBlueprint(Blueprint);
			const FString ClassName = Blueprint->GeneratedClass->GetName();
			const FString PackageName = Blueprint->GetOutermost()->GetName();
			const FInfos AfterSave = FSubsystem::GetPlaceableNodeClasses(UConversationTaskNode::StaticClass());
			const FConversationNodeClassInfo* Info = FindInfo(AfterSave, ClassName);
			if (!TestNotNull(TEXT("Blueprint task listed"), Info))
			{
				return;
			}
			TestTrue(TEXT("Marked as Blueprint"), Info->bIsBlueprint);
			TestTrue(TEXT("Package reported as a virtual path"), Info->GeneratedClassPackage.StartsWith(TEXT("/All/"))
				&& Info->GeneratedClassPackage != PackageName);
			TestEqual(TEXT("Loaded class matches"), FSubsystem::LoadNodeClass(*Info), Blueprint->GeneratedClass.Get());
			TestTrue(TEXT("Placeable as the editor sees it"), FSubsystem::IsPlaceableNodeClass(Blueprint->GeneratedClass.Get()));
			FConversationNodeClassInfo Saved = *Info;

			// a second Blueprint of the same name in another folder: both are placeable, whichever the cache lists first
			UBlueprintFactory* TwinFactory = NewObject<UBlueprintFactory>();
			TwinFactory->ParentClass = UConversationScriptingTestTask::StaticClass();
			UBlueprint* Twin = Cast<UBlueprint>(AssetTools.CreateAsset(
				Blueprint->GetName(), Sandbox->Folder() / TEXT("Twin"), UBlueprint::StaticClass(), TwinFactory));
			if (TestNotNull(TEXT("Same-named Blueprint created"), Twin) && TestNotNull(TEXT("Twin generated class"), Twin->GeneratedClass.Get()))
			{
				TestTrue(TEXT("Twin saved"), Sandbox->SaveDirtyPackages());
				FKismetEditorUtilities::CompileBlueprint(Twin);
				TestTrue(TEXT("First of two same-named classes placeable"), FSubsystem::IsPlaceableNodeClass(Blueprint->GeneratedClass.Get()));
				TestTrue(TEXT("Second of two same-named classes placeable"), FSubsystem::IsPlaceableNodeClass(Twin->GeneratedClass.Get()));
			}

			if (MakeDatabaseWithGraph())
			{
				UConversationGraphNode* BlueprintTask = FSubsystem::AddTask(Graph, Blueprint->GeneratedClass.Get(), FVector2D::ZeroVector);
				TestTrue(TEXT("A Blueprint task is placed"), BlueprintTask && BlueprintTask->NodeInstance
					&& BlueprintTask->NodeInstance->GetClass() == Blueprint->GeneratedClass);
				TestTrue(TEXT("Its class data names the Blueprint package, as a menu-placed node's does")
					, BlueprintTask && BlueprintTask->ClassData.IsBlueprint()
					&& BlueprintTask->ClassData.GetPackageName() == Blueprint->GetOutermost()->GetName());
				FSubsystem::RemoveGraphNode(BlueprintTask);
			}

			FText UnloadError;
			if (!TestTrue(TEXT("Blueprint package unloaded"), UPackageTools::UnloadPackages({ Blueprint->GetOutermost() }, UnloadError)))
			{
				AddInfo(UnloadError.ToString());
				return;
			}
			Blueprint = nullptr;
			// UnloadPackages broadcasts this only for a package with PKG_ContainsScript, which a Blueprint asset package is not;
			// the class cache rebuilds from the asset registry on it
			GEditor->BroadcastClassPackageLoadedOrUnloaded();
			const FInfos AfterUnload = FSubsystem::GetPlaceableNodeClasses(UConversationTaskNode::StaticClass());
			// by package: the twin shares the class name, and the cache's order between the two is not pinned
			const FConversationNodeClassInfo* UnloadedInfo = AfterUnload.FindByPredicate(
				[&Saved](const FConversationNodeClassInfo& Candidate) { return Candidate.GeneratedClassPackage == Saved.GeneratedClassPackage; });
			if (TestNotNull(TEXT("Unloaded Blueprint still listed"), UnloadedInfo))
			{
				TestNull(TEXT("Unloaded Blueprint has no loaded class"), UnloadedInfo->LoadedClass.Get());
				TestEqual(TEXT("Virtual path survives the unload"), UnloadedInfo->GeneratedClassPackage, Saved.GeneratedClassPackage);
				UClass* Reloaded = FSubsystem::LoadNodeClass(*UnloadedInfo);
				TestTrue(TEXT("LoadNodeClass loads the package and finds the class"), Reloaded && Reloaded->GetName() == ClassName
					&& Reloaded->GetOutermost()->GetName() == PackageName);
				Saved.LoadedClass = Reloaded;
			}
			ExpectRaise(TEXT("Missing package under a known folder"), TEXT("no Blueprint asset"), [Saved]()
			{
				FConversationNodeClassInfo Missing = Saved;
				Missing.LoadedClass = nullptr;
				Missing.ClassName = TEXT("BP_Missing_C");
				Missing.GeneratedClassPackage = Saved.GeneratedClassPackage + TEXT("_Missing");
				FSubsystem::LoadNodeClass(Missing);
			});
			ExpectRaise(TEXT("No Blueprint asset of that name in the package"), TEXT("no Blueprint asset"), [Saved]()
			{
				FConversationNodeClassInfo WrongName = Saved;
				WrongName.LoadedClass = nullptr;
				WrongName.ClassName = TEXT("BP_NotInThisPackage_C");
				FSubsystem::LoadNodeClass(WrongName);
			});
			// the asset name without _C names the Blueprint asset, which the package holds, but no class of that name
			ExpectRaise(TEXT("Class name without the generated-class suffix"), TEXT("holds no class named"), [Saved]()
			{
				FConversationNodeClassInfo NoSuffix = Saved;
				NoSuffix.LoadedClass = nullptr;
				NoSuffix.ClassName = Saved.ClassName.LeftChop(2);
				FSubsystem::LoadNodeClass(NoSuffix);
			});
			const UE::ConversationScriptingTest::FScopedFolderDenial DeniedFolder(IAssetTools::Get().GetFolderPermissionList(), Sandbox->Folder());
			const FInfos WhileHidden = FSubsystem::GetPlaceableNodeClasses(UConversationTaskNode::StaticClass());
			TestNull(TEXT("Hidden Blueprint dropped from the listing"), FindInfo(WhileHidden, ClassName));
			ExpectRaise(TEXT("Hidden Blueprint refused by LoadNodeClass"), TEXT("hidden"), [Saved]()
			{
				FSubsystem::LoadNodeClass(Saved);
			});
		});
	});

	Describe("Debugger", [this]()
	{
		It("sets, disables, lists and removes breakpoints on entry points and tasks, and refuses subnodes", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = AddEntry();
			UConversationGraphNode* Task = AddTask(300, 0);
			UConversationGraphNode* Choice = AddSubNode(*Task, *UConversationChoiceNode::StaticClass());
			int32 Fires = 0;
			const FDelegateHandle Handle = UE::ConversationGraph::OnBreakpointChanged().AddLambda([&Fires](UConversationGraphNode*) { ++Fires; });
			ON_SCOPE_EXIT
			{
				UE::ConversationGraph::OnBreakpointChanged().Remove(Handle);
			};

			TestTrue(TEXT("Task can hold one"), FSubsystem::CanPlaceBreakpoint(Task));
			TestTrue(TEXT("Entry point can hold one"), FSubsystem::CanPlaceBreakpoint(Entry));
			TestFalse(TEXT("Subnode cannot"), FSubsystem::CanPlaceBreakpoint(Choice));
			TestEqual(TEXT("None yet"), FSubsystem::GetBreakpoints(Database).Num(), 0);
			Database->GetOutermost()->SetDirtyFlag(false);

			FSubsystem::SetBreakpoint(Task);
			FSubsystem::SetBreakpoint(Entry, /*bEnabled*/ false);
			TArray<FConversationBreakpoint> Breakpoints = FSubsystem::GetBreakpoints(Database);
			if (TestEqual(TEXT("Two listed, in graph order"), Breakpoints.Num(), 2))
			{
				TestTrue(TEXT("Entry point first, disabled"), Breakpoints[0].GraphNode == Entry && Breakpoints[0].NodeGuid == Entry->NodeGuid
					&& !Breakpoints[0].bEnabled);
				TestTrue(TEXT("Task second, enabled"), Breakpoints[1].GraphNode == Task && Breakpoints[1].NodeGuid == Task->NodeGuid
					&& Breakpoints[1].bEnabled);
			}
			TestTrue(TEXT("Flags on the node")
				, Task->bHasBreakpoint && Task->bIsBreakpointEnabled && Entry->bHasBreakpoint && !Entry->bIsBreakpointEnabled);
			TestEqual(TEXT("One change each"), Fires, 2);

			FSubsystem::SetBreakpoint(Task, /*bEnabled*/ false);
			Breakpoints = FSubsystem::GetBreakpoints(Database);
			TestTrue(TEXT("Disabled"), Breakpoints.Num() == 2 && !Breakpoints[1].bEnabled);
			FSubsystem::SetBreakpoint(Task, /*bEnabled*/ false);
			TestEqual(TEXT("Disabling again changes nothing"), Fires, 3);
			FSubsystem::RemoveBreakpoint(Task);
			Breakpoints = FSubsystem::GetBreakpoints(Database);
			TestTrue(TEXT("Removed"), Breakpoints.Num() == 1 && Breakpoints[0].GraphNode == Entry && !Task->bHasBreakpoint);
			TestEqual(TEXT("Four changes"), Fires, 4);
			FSubsystem::RemoveBreakpoint(Task);
			TestEqual(TEXT("Removing a missing breakpoint changes nothing"), Fires, 4);
			TestFalse(TEXT("Not dirtied"), Database->GetOutermost()->IsDirty());

			ExpectRaise(TEXT("Breakpoint on a subnode"), TEXT("cannot hold a breakpoint"), [Choice]()
			{
				FSubsystem::SetBreakpoint(Choice);
			});
			ExpectRaise(TEXT("Remove on a subnode"), TEXT("cannot hold a breakpoint"), [Choice]()
			{
				FSubsystem::RemoveBreakpoint(Choice);
			});
			ExpectRaise(TEXT("Null SetBreakpoint"), TEXT("null"), []()
			{
				FSubsystem::SetBreakpoint(nullptr);
			});
			ExpectRaise(TEXT("Null RemoveBreakpoint"), TEXT("null"), []()
			{
				FSubsystem::RemoveBreakpoint(nullptr);
			});
			ExpectRaise(TEXT("Null CanPlaceBreakpoint"), TEXT("null"), []()
			{
				FSubsystem::CanPlaceBreakpoint(nullptr);
			});
			ExpectRaise(TEXT("Null GetBreakpoints"), TEXT("null"), []()
			{
				FSubsystem::GetBreakpoints(nullptr);
			});
			TestEqual(TEXT("Refusals fire nothing"), Fires, 4);
		});

#if WITH_SERVER_CODE // conversations only start, and UConversationInstance::ServerAbortConversation only exists, with server code
		It("lists running conversations with their node, participants, choices and recorded path", [this]()
		{
			if (!MakeDatabaseWithGraph())
			{
				return;
			}
			UConversationGraphNode* Entry = AddEntry();
			UConversationGraphNode* Pausing =
				UE::ConversationScriptingTest::AddTask(*Graph, UConversationScriptingTestPausingTask::StaticClass(), 300, 0);
			UConversationGraphNode* Left = AddTask(600, 0);
			UConversationGraphNode* Right = AddTask(900, 0);
			// the choices a paused conversation offers are its destinations' choice subnodes
			AddSubNode(*Left, *UConversationChoiceNode::StaticClass());
			AddSubNode(*Right, *UConversationChoiceNode::StaticClass());
			Link(*Entry, *Pausing);
			Link(*Pausing, *Left);
			Link(*Pausing, *Right);
			Compile(*Database);
			UConversationDatabase* Other = Sandbox->CreateDatabase();
			if (!TestNotNull(TEXT("Other"), Other))
			{
				return;
			}
			AddGraph(*Other);
			Compile(*Other);

			FTestWorldWrapper TestWorld;
			if (!TestWorld.CreateTestWorld(EWorldType::Game) || !TestWorld.BeginPlayInTestWorld())
			{
				AddError(TEXT("Could not create the game test world"));
				return;
			}
			UWorld* World = TestWorld.GetTestWorld();
			const auto SpawnParticipant = [World]() -> AActor*
			{
				AActor* Actor = World->SpawnActor<AActor>();
				UConversationParticipantComponent* Component = NewObject<UConversationParticipantComponent>(Actor);
				Component->RegisterComponent();
				return Actor;
			};
			AActor* Instigator = SpawnParticipant();
			AActor* Target = SpawnParticipant();
			const FGameplayTag InstigatorTag = EntryTag(1);
			const FGameplayTag TargetTag = EntryTag(2);
			const auto Start = [this, Instigator, InstigatorTag, Target, TargetTag]() -> UConversationInstance*
			{
				return UConversationLibrary::StartConversationFromGraph(EntryTag(), Instigator, InstigatorTag, Target, TargetTag
					, Database, FString());
			};

			TestEqual(TEXT("Nothing runs yet"), FSubsystem::GetActiveConversations(World).Num(), 0);
			UConversationInstance* Instance = Start();
			if (!TestNotNull(TEXT("Conversation started"), Instance))
			{
				return;
			}
			TestEqual(TEXT("Listed for the world"), FSubsystem::GetActiveConversations(World), TArray<UConversationInstance*>({ Instance }));
			TestEqual(TEXT("Listed for the database"), FSubsystem::GetActiveConversationsForDatabase(World, Database)
				, TArray<UConversationInstance*>({ Instance }));
			TestEqual(TEXT("Not listed for another database"), FSubsystem::GetActiveConversationsForDatabase(World, Other).Num(), 0);

			const FConversationInstanceState State = FSubsystem::GetConversationState(Instance);
			TestTrue(TEXT("Started"), State.bStarted && State.Instance == Instance);
			TestTrue(TEXT("Standing on the pausing task"), State.CurrentNodeGuid == Pausing->NodeGuid && State.CurrentNode == Pausing->NodeInstance);
			TestTrue(TEXT("Database resolved"), State.Database == Database);
			TestEqual(TEXT("Two participants"), State.Participants.Num(), 2);
			TestEqual(TEXT("Two choices offered"), State.CurrentChoices.Num(), 2);

			// an open Conversation editor in the session would already be recording; everything below is relative to that
			const int32 BaseCount = UConversationInstance::ActiveDebuggerCounter;
			const FConversationInstanceDebugState Debug = FSubsystem::GetConversationDebugState(Instance);
			TestTrue(TEXT("Graph node of the current node"), Debug.CurrentGraphNode == Pausing);
			TestFalse(TEXT("No breakpoint holds it"), Debug.bSuspendedByBreakpoint);
			TestEqual(TEXT("Recorded only while a Conversation editor is open"), Debug.bDebugDataRecorded, BaseCount > 0);
			TestEqual(TEXT("Recording reader agrees"), FSubsystem::IsDebugDataRecording(), BaseCount > 0);
			if (BaseCount == 0)
			{
				TestEqual(TEXT("No visited nodes recorded"), Debug.VisitedNodeGuids.Num(), 0);
			}
			else
			{
				AddInfo(TEXT("A Conversation editor is open in this session, so the no-recording path was not checked."));
			}

			FSubsystem::SetDebugDataRecording(true);
			ON_SCOPE_EXIT
			{
				FSubsystem::SetDebugDataRecording(false);
			};
			FSubsystem::SetDebugDataRecording(true);
			TestEqual(TEXT("Recording holds one count however often asked"), UConversationInstance::ActiveDebuggerCounter, BaseCount + 1);
			TestTrue(TEXT("Recording reported on"), FSubsystem::IsDebugDataRecording());
			UConversationInstance* Recorded = Start();
			if (TestNotNull(TEXT("Second conversation started"), Recorded))
			{
				const FConversationInstanceDebugState RecordedDebug = FSubsystem::GetConversationDebugState(Recorded);
				TestTrue(TEXT("Recorded"), RecordedDebug.bDebugDataRecorded);
				TestTrue(TEXT("Entry point visited"), RecordedDebug.VisitedNodeGuids.Contains(Entry->NodeGuid));
				TestTrue(TEXT("Task visited"), RecordedDebug.VisitedNodeGuids.Contains(Pausing->NodeGuid));
				TestEqual(TEXT("Both listed"), FSubsystem::GetActiveConversations(World).Num(), 2);
			}
			FSubsystem::SetDebugDataRecording(false);
			TestEqual(TEXT("Count released"), UConversationInstance::ActiveDebuggerCounter, BaseCount);

			FTestWorldWrapper OtherWorld;
			if (TestTrue(TEXT("Other test world created"), OtherWorld.CreateTestWorld(EWorldType::Game)))
			{
				UWorld* SecondWorld = OtherWorld.GetTestWorld();
				TestEqual(TEXT("Another world lists nothing"), FSubsystem::GetActiveConversations(SecondWorld).Num(), 0);
				TestEqual(TEXT("Another world lists nothing for the database")
					, FSubsystem::GetActiveConversationsForDatabase(SecondWorld, Database).Num(), 0);
			}

			ExpectRaise(TEXT("CDO debug state"), TEXT("class default object"), []()
			{
				FSubsystem::GetConversationDebugState(GetMutableDefault<UConversationInstance>());
			});
			ExpectRaise(TEXT("Null subsystem state"), TEXT("null"), []()
			{
				FSubsystem::GetConversationState(nullptr);
			});
			ExpectRaise(TEXT("CDO subsystem state"), TEXT("class default object"), []()
			{
				FSubsystem::GetConversationState(GetMutableDefault<UConversationInstance>());
			});
			ExpectRaise(TEXT("Null world conversations"), TEXT("null"), []()
			{
				FSubsystem::GetActiveConversations(nullptr);
			});
			ExpectRaise(TEXT("Null debug state"), TEXT("null"), []()
			{
				FSubsystem::GetConversationDebugState(nullptr);
			});
			ExpectRaise(TEXT("Null world"), TEXT("null"), [this]()
			{
				FSubsystem::GetActiveConversationsForDatabase(nullptr, Database);
			});
			ExpectRaise(TEXT("Null database"), TEXT("null"), [World]()
			{
				FSubsystem::GetActiveConversationsForDatabase(World, nullptr);
			});
			UWorld* BareWorld = NewObject<UWorld>(GetTransientPackage());
			ExpectRaise(TEXT("World without subsystems"), TEXT("no Conversation registry"), [this, BareWorld]()
			{
				FSubsystem::GetActiveConversationsForDatabase(BareWorld, Database);
			});
			UConversationInstance* Loose = NewObject<UConversationInstance>(GetTransientPackage());
			ExpectRaise(TEXT("Instance outside a world"), TEXT("null"), [Loose]()
			{
				FSubsystem::GetConversationDebugState(Loose);
			});

			Instance->ServerAbortConversation();
			TestFalse(TEXT("An ended conversation is no longer listed"), FSubsystem::GetActiveConversations(World).Contains(Instance));
		});
#endif
	});

}

#undef LOCTEXT_NAMESPACE

#endif // WITH_DEV_AUTOMATION_TESTS
