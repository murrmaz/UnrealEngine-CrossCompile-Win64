// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RigMapperAuthoringSubsystem.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Animation/AnimCurveMetadata.h"
#include "Animation/MirrorDataTable.h"
#include "Animation/Skeleton.h"
#include "CrossRig/RigMapperMappingProposer.h"
#include "CrossRig/RigMapperPoseAuthoringViewModel.h"
#include "Editor.h"
#include "Editor/TransBuffer.h"
#include "EdGraph/EdGraphPin.h"
#include "Engine/SkeletalMesh.h"
#include "SkeletalMeshEngineData.h"
#include "HAL/FileManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "RigMapperDefinition.h"
#include "RigMapperProcessor.h"
#include "RigMapperGraph/RigMapperDefinitionEditorGraph.h"
#include "RigMapperGraph/RigMapperDefinitionEditorGraphNode.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectIterator.h"

/**
 * Propose Mappings from review to commit, through the same view model, subsystem and graph service a hand-authored
 * group uses. The rigs are the engine meshes of RigMapper.CrossRig.Authoring.Subsystem.EndToEnd with temporary
 * raw-curve metadata, so the preview drivers are real; curve names are those of RigMapper.CrossRig.MappingProposerExamples,
 * whose existing-definition and name evidence is already worked out by hand.
 */
namespace UE::RigMapper::CrossRig::Tests::MappingProposalCommit
{
	static const FString AlphaSource = TEXT("alpha_src");
	static const FString ThetaSource = TEXT("theta_src");
	static const FString JawOpen = TEXT("jaw_open_pose");
	static const FString OmegaTarget = TEXT("omega_dst");
	static const FString SigmaTarget = TEXT("sigma_dst");

	/** InOutput = InGain * InInput through one weighted sum. Same as the MappingProposer tests' helper, with object flags. */
	static URigMapperDefinition* MakeGainDefinition(const TCHAR* InBaseName, const FString& InInput, const FString& InOutput, double InGain,
		EObjectFlags InFlags)
	{
		const FName Name = MakeUniqueObjectName(GetTransientPackage(), URigMapperDefinition::StaticClass(), FName(InBaseName));
		URigMapperDefinition* Definition = NewObject<URigMapperDefinition>((UObject*)GetTransientPackage(), Name, InFlags);
		Definition->Inputs.Add(InInput);

		FRigMapperWsFeature Gain(FString::Printf(TEXT("Gain_%s"), *InOutput));
		Gain.Inputs.Add(InInput, InGain);
		if (InGain > 1.0)
		{
			Gain.Range.bHasUpperBound = true;
			Gain.Range.UpperBound = InGain;
		}
		else if (InGain < -1.0)
		{
			Gain.Range.bHasLowerBound = true;
			Gain.Range.LowerBound = InGain;
		}
		Definition->Features.WeightedSums.Add(Gain);
		Definition->Outputs.Add(InOutput, Gain.Name);

		Definition->Validate(nullptr);
		return Definition;
	}

	/** Temporary curve metadata on an engine skeleton; removed again, with the metadata object and dirty flag as found. */
	struct FTemporaryCurves
	{
		USkeleton* Skeleton = nullptr;
		TArray<FName> Added;
		bool bWasDirty = false;
		bool bHadMetaData = false;

		FTemporaryCurves(USkeleton* InSkeleton, const TArray<FString>& InNames)
			: Skeleton(InSkeleton)
		{
			bWasDirty = Skeleton->GetPackage()->IsDirty();
			bHadMetaData = Skeleton->GetAssetUserData<UAnimCurveMetaData>() != nullptr;
			for (const FString& Name : InNames)
			{
				// Only metadata this fixture added is removed; an existing entry is someone else's.
				if (Skeleton->AddCurveMetaData(FName(*Name), false))
				{
					Added.Add(FName(*Name));
				}
			}
		}

		~FTemporaryCurves()
		{
			for (const FName& Name : Added)
			{
				Skeleton->RemoveCurveMetaData(Name);
			}
			if (!bHadMetaData)
			{
				Skeleton->RemoveUserDataOfClass(UAnimCurveMetaData::StaticClass());
			}
			Skeleton->GetPackage()->SetDirtyFlag(bWasDirty);
		}
	};

	static int32 FindRowIndex(const FRigMapperMappingReview& InReview, const FString& InSourceName)
	{
		return InReview.Rows.IndexOfByPredicate([&InSourceName](const FRigMapperProposalRow& InRow)
		{
			return InRow.SourceNames.Num() == 1 && InRow.SourceNames[0].Equals(InSourceName, ESearchCase::CaseSensitive);
		});
	}

	/** Every definition path the review mentions anywhere. */
	static TArray<FString> GatherMentionedDefinitions(const FRigMapperMappingReview& InReview)
	{
		TArray<FString> Paths;
		const TArray<const TArray<FRigMapperProposalRow>*> RowLists = { &InReview.Rows, &InReview.CombinationRows };
		for (const TArray<FRigMapperProposalRow>* RowList : RowLists)
		{
			for (const FRigMapperProposalRow& Row : *RowList)
			{
				Paths.Append(Row.Proposed.DefinitionPaths);
				for (const FRigMapperProposalCandidate& Alternative : Row.Alternatives)
				{
					Paths.Append(Alternative.DefinitionPaths);
				}
				for (const FRigMapperProposalCandidate& Rejected : Row.Rejected)
				{
					Paths.Append(Rejected.DefinitionPaths);
				}
			}
		}
		return Paths;
	}

	static double FindPoseValue(const FRigMapperPoseSnapshot& InSnapshot, const FString& InName, double InDefault)
	{
		const FRigMapperPoseValue* Value = InSnapshot.FindValue(InName);
		return Value ? Value->Value : InDefault;
	}

	static bool IsOutputConnected(URigMapperDefinitionEditorGraph* InGraph, const FString& InOutput)
	{
		URigMapperDefinitionEditorGraphNode* Node = InGraph->FindOutputNodeByName(InOutput);
		return Node && Node->GetInputPins().Num() == 1 && !Node->GetInputPins()[0]->LinkedTo.IsEmpty();
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRigMapperMappingProposalCommitTest,
	"RigMapper.CrossRig.MappingProposalCommit",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRigMapperMappingProposalCommitTest::RunTest(const FString& Parameters)
{
	using namespace UE::RigMapper::CrossRig::Tests::MappingProposalCommit;

	if (!GEditor)
	{
		AddWarning(TEXT("SKIPPED proposal commit: GEditor is required."));
		return true;
	}
	URigMapperAuthoringSubsystem* Subsystem = GEditor->GetEditorSubsystem<URigMapperAuthoringSubsystem>();
	USkeletalMesh* SourceMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
	USkeletalMesh* TargetMesh = LoadObject<USkeletalMesh>(nullptr,
		TEXT("/Engine/Tutorial/SubEditors/TutorialAssets/Character/TutorialTPP.TutorialTPP"));
	if (!TestNotNull(TEXT("Authoring subsystem exists in the editor"), Subsystem)
		|| !TestTrue(TEXT("Engine source mesh loads with a skeleton"), SourceMesh && SourceMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton())
		|| !TestTrue(TEXT("Engine target mesh loads with a skeleton"), TargetMesh && TargetMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton()))
	{
		return false;
	}
	USkeleton* SourceSkeleton = SourceMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton();
	USkeleton* TargetSkeleton = TargetMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton();
	// A loaded mirror data table for either skeleton can add rows for the test curves that removing them does not take out.
	for (TObjectIterator<UMirrorDataTable> It; It; ++It)
	{
		if (It->Skeleton == SourceSkeleton || It->Skeleton == TargetSkeleton)
		{
			AddWarning(FString::Printf(TEXT("SKIPPED proposal commit: mirror data table %s uses an engine test skeleton."),
				*It->GetPathName()));
			return true;
		}
	}
	if (GEditor->IsTransactionActive())
	{
		AddWarning(TEXT("SKIPPED proposal commit: an idle editor is required."));
		return true;
	}

	// Never reset or consume the interactive editor's undo history; the displaced buffer is held until it is restored.
	const TStrongObjectPtr<UTransactor> Previous(GEditor->Trans);
	const TStrongObjectPtr<UTransBuffer> Buffer(NewObject<UTransBuffer>());
	Buffer->Initialize(4 * 1024 * 1024);
	GEditor->Trans = Buffer.Get();

	// Declared after the undo buffer so the curves are removed before the buffer is restored, as in EndToEnd.
	TUniquePtr<FTemporaryCurves> SourceCurves = MakeUnique<FTemporaryCurves>(SourceSkeleton, TArray<FString>({ AlphaSource, JawOpen, ThetaSource }));
	TUniquePtr<FTemporaryCurves> TargetCurves = MakeUnique<FTemporaryCurves>(TargetSkeleton, TArray<FString>({ OmegaTarget, JawOpen, SigmaTarget }));

	// The one existing definition: alpha_src -> omega_dst at gain 0.5.
	URigMapperDefinition* Evidence = MakeGainDefinition(TEXT("RM_Test_ProposalEvidence"), AlphaSource, OmegaTarget, 0.5, RF_Transient);
	// The definition being authored already maps theta_src -> sigma_dst. Offered as evidence too, it must not find itself.
	URigMapperDefinition* Authored = MakeGainDefinition(TEXT("RM_Test_ProposalAuthored"), ThetaSource, SigmaTarget, 2.0, RF_Transactional);
	const FString SessionPath = FPaths::ProjectSavedDir() / (TEXT("MappingProposalCommitTest_") + FGuid::NewGuid().ToString() + TEXT(".json"));
	ON_SCOPE_EXIT
	{
		Subsystem->CloseSession(Authored, true);
		IFileManager::Get().Delete(*SessionPath);
		// Compiled mappings are cached by path, which would outlive these transient definitions.
		Authored->InvalidateCache();
		Evidence->InvalidateCache();
		TargetCurves.Reset();
		SourceCurves.Reset();
		GEditor->Trans = Previous.Get();
		Buffer->Reset(NSLOCTEXT("RigMapperMappingProposalCommitTests", "DiscardUndo", "Discard test undo history"));
	};

	FRigMapperScriptRigSettings Source;
	Source.Mesh = FSoftObjectPath(SourceMesh);
	FRigMapperScriptRigSettings Target;
	Target.Mesh = FSoftObjectPath(TargetMesh);
	TestTrue(TEXT("Open the session"), Subsystem->OpenSession(Authored).bSucceeded);
	const FRigMapperScriptSessionInfo Configured = Subsystem->ConfigureRigs(Authored, Source, Target, -1, true);
	if (!TestTrue(*FString::Printf(TEXT("Raw-curve rigs configure: %s"), *Configured.Status), Configured.bSucceeded))
	{
		return false;
	}
	const TSharedPtr<FRigMapperPoseAuthoringViewModel> Session = Subsystem->GetOrCreateSession(Authored);
	URigMapperDefinitionEditorGraph* Graph = Cast<URigMapperDefinitionEditorGraph>(Authored->EditorGraph);
	if (!TestTrue(TEXT("The session and its graph exist"), Session.IsValid() && Graph != nullptr))
	{
		return false;
	}
	for (const FString& Name : { AlphaSource, JawOpen, ThetaSource })
	{
		TestNotNull(*FString::Printf(TEXT("The source rig exposes %s"), *Name), Session->FindChannel(true, Name));
	}
	for (const FString& Name : { OmegaTarget, JawOpen, SigmaTarget })
	{
		TestNotNull(*FString::Printf(TEXT("The target rig exposes %s"), *Name), Session->FindChannel(false, Name));
	}

	// An existing hand-authored group with one example, which nothing below may modify.
	{
		FRigMapperScriptChannelValue SourceValue;
		SourceValue.Name = ThetaSource;
		SourceValue.Value = 1.0;
		FRigMapperScriptChannelValue TargetValue;
		TargetValue.Name = SigmaTarget;
		TargetValue.Value = 2.0;
		Subsystem->SetChannelsIncluded(Authored, true, { ThetaSource }, true);
		Subsystem->SetChannelsIncluded(Authored, false, { SigmaTarget }, true);
		TestTrue(TEXT("Pose the source for the existing example"), Subsystem->SetChannelValues(Authored, true, { SourceValue }).bSucceeded);
		TestTrue(TEXT("Pose the target for the existing example"), Subsystem->SetChannelValues(Authored, false, { TargetValue }).bSucceeded);
		if (!TestTrue(TEXT("Add the existing example"), Subsystem->AddExample(Authored, TEXT("Existing")).bSucceeded))
		{
			return false;
		}
	}
	const FGuid ExistingGroupId = Session->GetSession().GroupId;
	const FRigMapperPosePair ExistingExample = Session->GetSession().Examples[0];
	const TFunction<void(const TCHAR*)> ExpectExistingGroupUntouched = [this, &Session, &ExistingGroupId, &ExistingExample](const TCHAR* InWhen)
	{
		const FRigMapperPoseAuthoringSession& Current = Session->GetSession();
		TestTrue(*FString::Printf(TEXT("%s: the current group is the same"), InWhen), Current.GroupId == ExistingGroupId);
		if (TestEqual(*FString::Printf(TEXT("%s: the current group still has one example"), InWhen), Current.Examples.Num(), 1))
		{
			const FRigMapperPosePair& Example = Current.Examples[0];
			TestEqual(*FString::Printf(TEXT("%s: the existing example keeps its label"), InWhen), Example.Label, ExistingExample.Label);
			TestEqual(*FString::Printf(TEXT("%s: the existing example keeps its source"), InWhen),
				FindPoseValue(Example.Source, ThetaSource, -1.0), FindPoseValue(ExistingExample.Source, ThetaSource, -2.0));
			TestEqual(*FString::Printf(TEXT("%s: the existing example keeps its target"), InWhen),
				FindPoseValue(Example.TargetReference, SigmaTarget, -1.0), FindPoseValue(ExistingExample.TargetReference, SigmaTarget, -2.0));
			TestEqual(*FString::Printf(TEXT("%s: the existing example keeps its value counts"), InWhen),
				Example.Source.Values.Num() + Example.TargetReference.Values.Num(),
				ExistingExample.Source.Values.Num() + ExistingExample.TargetReference.Values.Num());
		}
	};
	// Saving clears the dirty flag, so (a) can tell whether proposing or an empty add dirties the session.
	if (!TestTrue(TEXT("Save the session"), Session->SaveSession(SessionPath)) || !TestFalse(TEXT("A saved session is clean"), Session->IsDirty()))
	{
		return false;
	}

	// (f) The definition being authored is excluded from the evidence, even when it is offered.
	const int32 UndoQueueBefore = Buffer->GetQueueLength();
	if (!TestTrue(TEXT("Propose Mappings succeeds on a configured session"), Session->ProposeMappings({ Evidence, Authored, nullptr })))
	{
		return false;
	}
	TestTrue(TEXT("(f) Only the other definition is used as evidence"),
		Session->GetReviewEvidencePaths() == TArray<FString>({ Evidence->GetPathName() }));
	TestFalse(TEXT("(f) No row mentions the definition being authored"),
		GatherMentionedDefinitions(Session->GetReview()).Contains(Authored->GetPathName()));
	{
		const int32 ThetaRow = FindRowIndex(Session->GetReview(), ThetaSource);
		if (TestTrue(TEXT("(f) theta_src has a review row"), ThetaRow != INDEX_NONE))
		{
			const FRigMapperProposalRow& Row = Session->GetReview().Rows[ThetaRow];
			TestTrue(TEXT("(f) theta_src, mapped only by the authored definition, is not definition-backed"),
				Row.Status != ERigMapperProposalStatus::Proposed || Row.Proposed.Evidence == ERigMapperProposalEvidence::Semantic);
		}
	}

	// (a) Every row starts unticked; adding with nothing ticked adds nothing and dirties nothing.
	const FRigMapperMappingReview& Review = Session->GetReview();
	TestTrue(TEXT("(a) The review exists"), Session->HasReview());
	TestEqual(TEXT("(a) One row per source channel"), Review.Rows.Num(), Session->GetSide(true).Channels.Num());
	for (const FRigMapperProposalRow& Row : Review.Rows)
	{
		TestFalse(*FString::Printf(TEXT("(a) Row %s starts unticked"), *Row.GetSourceName()), Row.bTicked);
	}
	TestEqual(TEXT("(a) Nothing is ticked"), Session->GetTickedRowCount(), 0);
	TestFalse(TEXT("(a) Proposing does not dirty the session"), Session->IsDirty());
	const uint64 RevisionBeforeEmptyAdd = Session->GetRevision();
	TestEqual(TEXT("(a) Nothing ticked adds nothing"), Session->AddTickedRowsAsExamples(), 0);
	TestFalse(TEXT("(a) An empty add does not dirty the session"), Session->IsDirty());
	TestEqual(TEXT("(a) An empty add leaves the revision unchanged"), Session->GetRevision(), RevisionBeforeEmptyAdd);
	TestEqual(TEXT("(a) An empty add queues no group"), Session->GetProposedGroups().Num(), 0);
	TestEqual(TEXT("(a) Proposing and an empty add create no undo entry"), Buffer->GetQueueLength(), UndoQueueBefore);
	ExpectExistingGroupUntouched(TEXT("(a)"));
	for (int32 RowIndex = 0; RowIndex < Review.Rows.Num(); ++RowIndex)
	{
		if (Review.Rows[RowIndex].Status != ERigMapperProposalStatus::Proposed)
		{
			TestFalse(*FString::Printf(TEXT("(a) Unproposed row %s cannot be ticked"), *Review.Rows[RowIndex].GetSourceName()),
				Session->SetRowTicked(RowIndex, true));
		}
	}

	// (b) Tick one definition-backed row and one name row: exactly two new groups, one example each.
	const int32 DirectRow = FindRowIndex(Review, AlphaSource);
	const int32 SemanticRow = FindRowIndex(Review, JawOpen);
	if (!TestTrue(TEXT("(b) alpha_src has a review row"), DirectRow != INDEX_NONE)
		|| !TestTrue(TEXT("(b) jaw_open_pose has a review row"), SemanticRow != INDEX_NONE))
	{
		return false;
	}
	const FRigMapperProposalCandidate DirectCandidate = Review.Rows[DirectRow].Proposed;
	const FRigMapperProposalCandidate SemanticCandidate = Review.Rows[SemanticRow].Proposed;
	if (!TestTrue(TEXT("(b) alpha_src is proposed"), Review.Rows[DirectRow].Status == ERigMapperProposalStatus::Proposed)
		|| !TestTrue(TEXT("(b) jaw_open_pose is proposed"), Review.Rows[SemanticRow].Status == ERigMapperProposalStatus::Proposed))
	{
		return false;
	}
	TestEqual(TEXT("(b) alpha_src is proposed onto omega_dst"), DirectCandidate.TargetName, OmegaTarget);
	TestTrue(TEXT("(b) alpha_src is backed directly by the existing definition"),
		DirectCandidate.Evidence == ERigMapperProposalEvidence::ExistingDefinition
		&& DirectCandidate.DefinitionPaths == TArray<FString>({ Evidence->GetPathName() }));
	TestEqual(TEXT("(b) jaw_open_pose is proposed onto the same name"), SemanticCandidate.TargetName, JawOpen);
	TestTrue(TEXT("(b) jaw_open_pose is a name match"), SemanticCandidate.Evidence == ERigMapperProposalEvidence::Semantic);
	TestEqual(TEXT("(b) The first choice of a row is its proposal"), Session->GetRowChoice(DirectRow), 0);

	// (e, part 1) Ticking the same row twice ticks it once.
	TestTrue(TEXT("(b) Tick the definition-backed row"), Session->SetRowTicked(DirectRow, true));
	TestTrue(TEXT("(e) Ticking it again is accepted"), Session->SetRowTicked(DirectRow, true));
	TestTrue(TEXT("(b) Tick the name row"), Session->SetRowTicked(SemanticRow, true));
	TestEqual(TEXT("(e) Two rows are ticked, not three"), Session->GetTickedRowCount(), 2);

	if (!TestEqual(TEXT("(b) Exactly two groups are added"), Session->AddTickedRowsAsExamples(), 2))
	{
		return false;
	}
	const TArray<FRigMapperPoseAuthoringSession>& ProposedGroups = Session->GetProposedGroups();
	if (!TestEqual(TEXT("(b) Both groups wait behind the current group, which has examples"), ProposedGroups.Num(), 2))
	{
		return false;
	}
	ExpectExistingGroupUntouched(TEXT("(b)"));
	TestEqual(TEXT("(b) Adding creates no undo entry"), Buffer->GetQueueLength(), UndoQueueBefore);
	TestTrue(TEXT("(b) The groups are distinct"), ProposedGroups[0].GroupId != ProposedGroups[1].GroupId);
	const FRigMapperPoseAuthoringSession* DirectGroup = nullptr;
	const FRigMapperPoseAuthoringSession* SemanticGroup = nullptr;
	for (const FRigMapperPoseAuthoringSession& Group : ProposedGroups)
	{
		TestTrue(TEXT("(b) A proposed group is a new group"), Group.GroupId != ExistingGroupId);
		TestEqual(TEXT("(b) A proposed group belongs to the authored definition"), Group.DefinitionPath, Authored->GetPathName());
		TestTrue(TEXT("(b) A single-source group learns its weights"), Group.Rule == ERigMapperAuthoringRule::Independent);
		if (!TestEqual(TEXT("(b) Each group has one example"), Group.Examples.Num(), 1)
			|| !TestEqual(TEXT("(b) Each example has its replay"), Group.ExampleReplays.Num(), 1))
		{
			return false;
		}
		TestEqual(TEXT("(b) Each example records one source and one target"),
			Group.Examples[0].Source.Values.Num() + Group.Examples[0].TargetReference.Values.Num(), 2);
		for (const FRigMapperAuthoringSide* Side : { &Group.Source, &Group.Target })
		{
			for (const FRigMapperAuthoringChannel& Channel : Side->Channels)
			{
				TestFalse(TEXT("(b) A proposed group starts with no channel selected, like a new group"), Channel.bIncluded);
			}
		}
		if (Group.Examples[0].Source.FindValue(AlphaSource))
		{
			DirectGroup = &Group;
		}
		else if (Group.Examples[0].Source.FindValue(JawOpen))
		{
			SemanticGroup = &Group;
		}
	}
	if (!TestNotNull(TEXT("(b) The definition-backed group exists"), DirectGroup) || !TestNotNull(TEXT("(b) The name group exists"), SemanticGroup))
	{
		return false;
	}
	{
		const FRigMapperPosePair& Pair = SemanticGroup->Examples[0];
		const double SourceNeutral = FindPoseValue(SemanticGroup->Source.Neutral, JawOpen, 0.0);
		const double TargetNeutral = FindPoseValue(SemanticGroup->Target.Neutral, JawOpen, 0.0);
		TestEqual(TEXT("(b) Name group: source is neutral + 1"), FindPoseValue(Pair.Source, JawOpen, MAX_dbl) - SourceNeutral, 1.0, 1.0e-6);
		TestEqual(TEXT("(b) Name group: target is neutral + 1 (1:1)"), FindPoseValue(Pair.TargetReference, JawOpen, MAX_dbl) - TargetNeutral,
			1.0, 1.0e-6);
	}
	{
		// The definition's measured response, probed independently of the review.
		FRigMapperDefinitionProbe Probe(Evidence);
		TArray<FRigMapperProbeResponse> Responses;
		double MeasuredDelta = MAX_dbl;
		if (TestTrue(TEXT("(b) The existing definition can be probed"), Probe.IsValid()
			&& Probe.ProbeSingle(AlphaSource, static_cast<float>(DirectCandidate.SourceDelta), 1.0e-3, Responses)))
		{
			for (const FRigMapperProbeResponse& Response : Responses)
			{
				if (Response.Output.Equals(OmegaTarget, ESearchCase::CaseSensitive))
				{
					MeasuredDelta = Response.Delta;
				}
			}
		}
		const FRigMapperPosePair& Pair = DirectGroup->Examples[0];
		const double SourceNeutral = FindPoseValue(DirectGroup->Source.Neutral, AlphaSource, 0.0);
		const double TargetNeutral = FindPoseValue(DirectGroup->Target.Neutral, OmegaTarget, 0.0);
		TestEqual(TEXT("(b) Definition group: source moves by the probed offset"),
			FindPoseValue(Pair.Source, AlphaSource, MAX_dbl) - SourceNeutral, DirectCandidate.SourceDelta, 1.0e-6);
		TestEqual(TEXT("(b) Definition group: target moves by the definition's measured response"),
			FindPoseValue(Pair.TargetReference, OmegaTarget, MAX_dbl) - TargetNeutral, MeasuredDelta, 1.0e-4);
		TestEqual(TEXT("(b) The measured response is the definition's gain"), MeasuredDelta, 0.5, 1.0e-4);
	}

	// (e, part 2) Ticks are consumed: an added row cannot be ticked or added again.
	TestEqual(TEXT("(e) Adding consumes the ticks"), Session->GetTickedRowCount(), 0);
	TestTrue(TEXT("(e) The definition-backed row is marked added"), Session->IsRowAdded(DirectRow));
	TestFalse(TEXT("(e) An added row cannot be ticked again"), Session->SetRowTicked(DirectRow, true));
	TestFalse(TEXT("(e) An added row cannot change target"), Session->SetRowTarget(DirectRow, 0));
	TestEqual(TEXT("(e) Adding again adds nothing"), Session->AddTickedRowsAsExamples(), 0);
	TestEqual(TEXT("(e) Still exactly two proposed groups"), Session->GetProposedGroups().Num(), 2);

	// (c) The definition-backed group is reviewed and committed exactly like a hand-authored one.
	const uint32 HashBeforeCommit = Authored->ComputeContentHash();
	const int32 NodesBeforeCommit = Graph->Nodes.Num();
	const int32 UndoQueueBeforeCommit = Buffer->GetQueueLength();
	TestNull(TEXT("(c) alpha_src is not in the graph before the commit"), Graph->FindFeatureNodeByName(AlphaSource));
	TestNull(TEXT("(c) omega_dst is not in the graph before the commit"), Graph->FindOutputNodeByName(OmegaTarget));
	while (!Session->GetProposedGroups().IsEmpty() && Session->GetProposedGroups()[0].Examples[0].Source.FindValue(AlphaSource) == nullptr)
	{
		// Groups are queued in review order; definition-backed rows rank first, so this normally does not run.
		if (!TestTrue(TEXT("(c) Skip a group that is not the definition-backed one"), Session->StartNextProposedGroup()))
		{
			return false;
		}
	}
	if (!TestTrue(TEXT("(c) Start the definition-backed group"), Session->StartNextProposedGroup()))
	{
		return false;
	}
	if (!TestEqual(TEXT("(c) The current group has the one proposed example"), Session->GetSession().Examples.Num(), 1)
		|| !TestTrue(TEXT("(c) The current group is the definition-backed one"),
			Session->GetSession().Examples[0].Source.FindValue(AlphaSource) != nullptr))
	{
		return false;
	}
	const FRigMapperScriptSessionInfo Reviewed = Subsystem->ReviewProposal(Authored);
	if (!TestTrue(*FString::Printf(TEXT("(c) Review fits and compares the group: %s"), *Reviewed.Status),
		Reviewed.bSucceeded && Reviewed.bHasProposal))
	{
		return false;
	}
	const FRigMapperScriptSessionInfo Committed = Subsystem->CommitProposal(Authored, false, -1);
	if (!TestTrue(*FString::Printf(TEXT("(c) Commit succeeds: %s"), *Committed.Status), Committed.bSucceeded))
	{
		return false;
	}
	TestEqual(TEXT("(c) The commit is one undo entry"), Buffer->GetQueueLength(), UndoQueueBeforeCommit + 1);
	TestNotNull(TEXT("(c) The graph has the alpha_src input node"), Graph->FindFeatureNodeByName(AlphaSource));
	TestTrue(TEXT("(c) The graph connects the omega_dst output"), IsOutputConnected(Graph, OmegaTarget));
	TestTrue(TEXT("(c) The existing sigma_dst output stays connected"), IsOutputConnected(Graph, SigmaTarget));
	TestTrue(TEXT("(c) The definition reads alpha_src"), Authored->Inputs.Contains(AlphaSource));
	TestTrue(TEXT("(c) The definition keeps theta_src"), Authored->Inputs.Contains(ThetaSource));
	TestTrue(TEXT("(c) The definition drives omega_dst"), Authored->Outputs.Contains(OmegaTarget));
	TestTrue(TEXT("(c) The definition keeps sigma_dst"), Authored->Outputs.Contains(SigmaTarget));
	TestTrue(TEXT("(c) The committed definition validates"), Authored->Validate());
	{
		FRigMapperProcessor Processor(Authored);
		if (TestTrue(TEXT("(c) The committed definition compiles"), Processor.IsValid()))
		{
			TArray<FName> OutputNames;
			FRigMapperProcessor::FPoseValues OutputValues;
			TestTrue(TEXT("(c) The committed definition evaluates"),
				Processor.EvaluateFrame({ FName(*AlphaSource), FName(*ThetaSource) }, { 1.0f, 0.0f }, OutputNames, OutputValues));
			const int32 OmegaIndex = OutputNames.IndexOfByKey(FName(*OmegaTarget));
			if (TestTrue(TEXT("(c) The evaluation outputs omega_dst"), OutputValues.IsValidIndex(OmegaIndex) && OutputValues[OmegaIndex].IsSet()))
			{
				TestEqual(TEXT("(c) The committed mapping reproduces the existing definition's response"),
					OutputValues[OmegaIndex].GetValue(), 0.5f, 1.e-3f);
			}
		}
	}
	TestEqual(TEXT("(c) The name group is still queued"), Session->GetProposedGroups().Num(), 1);

	// (d) Undo after Commit restores the previous graph and definition.
	if (!TestTrue(TEXT("(d) The commit undoes"), Buffer->Undo()))
	{
		return false;
	}
	TestNull(TEXT("(d) Undo removes the alpha_src input node"), Graph->FindFeatureNodeByName(AlphaSource));
	TestNull(TEXT("(d) Undo removes the omega_dst output node"), Graph->FindOutputNodeByName(OmegaTarget));
	TestTrue(TEXT("(d) Undo keeps the existing sigma_dst output connected"), IsOutputConnected(Graph, SigmaTarget));
	TestEqual(TEXT("(d) Undo restores the node count"), Graph->Nodes.Num(), NodesBeforeCommit);
	TestEqual(TEXT("(d) Undo restores the definition content"), Authored->ComputeContentHash(), HashBeforeCommit);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
