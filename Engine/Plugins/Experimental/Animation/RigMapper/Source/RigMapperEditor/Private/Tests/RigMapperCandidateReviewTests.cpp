// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RigMapperAuthoringSubsystem.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Animation/AnimCurveMetadata.h"
#include "Animation/MirrorDataTable.h"
#include "Animation/Skeleton.h"
#include "CrossRig/RigMapperSemanticMatcher.h"
#include "Editor.h"
#include "Editor/TransBuffer.h"
#include "Engine/SkeletalMesh.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "RigMapperDefinition.h"
#include "RigMapperDefinitionService.h"
#include "RigMapperEditorGraphUtils.h"
#include "RigMapperGraph/RigMapperDefinitionEditorGraph.h"
#include "RigMapperGraphService.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectIterator.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRigMapperCandidateReviewTest, "RigMapper.CrossRig.Authoring.CandidateReview",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRigMapperCandidateReviewTest::RunTest(const FString& Parameters)
{
	if (!GEditor || GEditor->IsTransactionActive())
	{
		AddWarning(TEXT("Candidate review requires an idle editor."));
		return true;
	}
	URigMapperAuthoringSubsystem* Subsystem = GEditor->GetEditorSubsystem<URigMapperAuthoringSubsystem>();
	USkeletalMesh* Mesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
	if (!TestNotNull(TEXT("Authoring subsystem"), Subsystem) || !TestTrue(TEXT("Engine skeleton available"), Mesh && Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton()))
	{
		return false;
	}
	USkeleton* Skeleton = Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton();
	for (TObjectIterator<UMirrorDataTable> It; It; ++It)
	{
		if (It->Skeleton == Skeleton)
		{
			AddWarning(TEXT("Skipping temporary curve edits because a loaded mirror table references the test skeleton."));
			return true;
		}
	}

	const TStrongObjectPtr<UTransactor> Previous(GEditor->Trans);
	const TStrongObjectPtr<UTransBuffer> Buffer(NewObject<UTransBuffer>());
	Buffer->Initialize(4 * 1024 * 1024);
	GEditor->Trans = Buffer.Get();
	const bool bWasDirty = Skeleton->GetPackage()->IsDirty();
	const bool bHadMetadata = Skeleton->GetAssetUserData<UAnimCurveMetaData>() != nullptr;
	TArray<FName> Added;
	URigMapperDefinition* Definition = NewObject<URigMapperDefinition>(GetTransientPackage(), NAME_None, RF_Transactional);
	ON_SCOPE_EXIT
	{
		Subsystem->CloseSession(Definition, true);
		for (const FName Name : Added)
		{
			Skeleton->RemoveCurveMetaData(Name);
		}
		if (!bHadMetadata)
		{
			Skeleton->RemoveUserDataOfClass(UAnimCurveMetaData::StaticClass());
		}
		Skeleton->GetPackage()->SetDirtyFlag(bWasDirty);
		GEditor->Trans = Previous.Get();
		Buffer->Reset(NSLOCTEXT("RigMapperCandidateReview", "Clear", "Discard review test history"));
	};
	const TArray<FString> Names = { TEXT("jaw_open"), TEXT("jawOpen"), TEXT("brow_raise"), TEXT("nose_wrinkle"), TEXT("brow_raise_inner") };
	for (const FString& Name : Names)
	{
		const FName Curve(*Name);
		if (Skeleton->AddCurveMetaData(Curve, false))
		{
			Added.Add(Curve);
		}
	}
	FRigMapperScriptRigSettings Settings;
	Settings.Mesh = FSoftObjectPath(Mesh);
	Settings.Provider = ERigMapperScriptProvider::RawCurves;
	if (!TestTrue(TEXT("Open session"), Subsystem->OpenSession(Definition).bSucceeded)
		|| !TestTrue(TEXT("Configure raw curves"), Subsystem->ConfigureRigs(Definition, Settings, Settings).bConfigured))
	{
		return false;
	}
	const uint32 Before = Definition->ComputeContentHash();
	FRigMapperSemanticMatcherConfig Config;
	Config.MinConfidence = 0.9;
	Config.MaxAlternativesPerTarget = 0;
	const TArray<FRigMapperScriptChannelMatch> Matches = Subsystem->SuggestChannelMatchesWithConfig(Definition, Names, Config);
	if (!TestEqual(TEXT("Preserve source order"), Matches.Num(), Names.Num()))
	{
		return false;
	}
	TestTrue(TEXT("Token-equivalent candidates tie even with alternatives hidden"), Matches[0].bAmbiguous && Matches[0].Alternatives.IsEmpty());
	TestEqual(TEXT("Tie order is deterministic"), Matches[0].TargetName, Matches[1].TargetName);
	const TArray<FString> Requested = { Names[1], Names[2], Names[0], Names[3], TEXT("Missing") };
	const FRigMapperScriptChannelReview Review = Subsystem->ReviewChannelMatches(Definition, Requested, Config);
	if (!TestEqual(TEXT("One row per requested source"), Review.Rows.Num(), Requested.Num()))
	{
		return false;
	}
	TestEqual(TEXT("Shared targets flag both claimants"), Review.ConflictCount, 2);
	TestEqual(TEXT("Unique matches"), Review.AcceptCount, 2);
	TestEqual(TEXT("Conflicts take precedence over ambiguity"), Review.ReviewCount, 0);
	TestEqual(TEXT("Unknown source"), Review.UnmatchedCount, 1);
	TestEqual(TEXT("Input order"), Review.Rows[0].SourceName, Names[1]);
	TestEqual(TEXT("Same solver target as suggestions"), Review.Rows[0].Proposed.TargetName, Matches[1].TargetName);
	TestTrue(TEXT("Conflict retains hidden tie"), Review.Rows[0].bAmbiguous && Review.Rows[0].Alternatives.IsEmpty());
	TestEqual(TEXT("Two distinct sources"), Review.Rows[0].ClaimCount, 2);
	TestFalse(TEXT("Unknown source has diagnostic"), Review.Rows.Last().Reason.IsEmpty());

	Config.MaxAlternativesPerTarget = 1;
	Config.MinConfidence = 0.5;
	const FRigMapperScriptChannelReview Detailed = Subsystem->ReviewChannelMatches(Definition, { Names[0], Names[0], Names[2] }, Config, 0.0);
	if (!TestTrue(TEXT("Scored alternative available"), Detailed.Rows.Num() == 3 && Detailed.Rows[2].Alternatives.Num() == 1))
	{
		return false;
	}
	TestEqual(TEXT("Repeated sources do not compete with themselves"), Detailed.ConflictCount, 0);
	TestEqual(TEXT("Tied rows require review"), Detailed.ReviewCount, 2);
	const FRigMapperScriptChannelReviewRow& Brow = Detailed.Rows[2];
	const FRigMapperScriptChannelCandidate& RunnerUp = Brow.Alternatives[0];
	TestEqual(TEXT("Runner-up target"), RunnerUp.TargetName, Names[4]);
	TestFalse(TEXT("Runner-up evidence"), RunnerUp.Evidence.IsEmpty());
	const double Gap = Brow.Proposed.Confidence - RunnerUp.Confidence;
	TestTrue(TEXT("Distinct confidence scores"), Gap > 0.0 && !Brow.bAmbiguous);
	const FRigMapperScriptChannelReview Wider = Subsystem->ReviewChannelMatches(Definition, { Names[2] }, Config, Gap);
	TestEqual(TEXT("Inclusive ambiguity margin"), Wider.ReviewCount, 1);
	TestEqual(TEXT("Suggestions do not write"), Definition->ComputeContentHash(), Before);
	TArray<FRigMapperScriptBulkMappingItem> Accepted;
	for (const FRigMapperScriptChannelReviewRow& Match : Review.Rows)
	{
		if (Match.Recommendation == ERigMapperChannelRecommendation::Accept && Match.SourceName == Names[2])
		{
			FRigMapperScriptBulkMappingItem& Link = Accepted.AddDefaulted_GetRef();
			Link.SourceName = Match.SourceName;
			Link.OutputName = Match.Proposed.TargetName;
		}
	}
	if (!TestEqual(TEXT("Only the reviewed match is selected"), Accepted.Num(), 1))
	{
		return false;
	}
	URigMapperDefinitionEditorGraph* Graph = UE::RigMapper::EditorGraph::GetOrCreateInitializedGraph(Definition, false);
	if (!TestNotNull(TEXT("Review graph"), Graph))
	{
		return false;
	}
	const int32 NodesBefore = Graph->Nodes.Num();
	const int32 UndoBefore = Buffer->GetQueueLength();
	FRigMapperScriptBulkMappingItem Conflict = Accepted[0];
	Conflict.SourceName = Names[3];
	const FRigMapperScriptBulkMappingResult Rejected = URigMapperGraphService::AddMappingsBulk(Definition, { Accepted[0], Conflict });
	TestFalse(TEXT("Two sources cannot claim one target"), Rejected.bSucceeded);
	TestTrue(TEXT("Conflict identifies second row"), Rejected.ItemResults.Num() == 2 && !Rejected.ItemResults[1].bSucceeded);
	TestEqual(TEXT("Rejected review adds no undo"), Buffer->GetQueueLength(), UndoBefore);
	const FRigMapperScriptBulkMappingResult Applied = URigMapperGraphService::AddMappingsBulk(Definition, Accepted);
	if (!TestTrue(*Applied.Status, Applied.bSucceeded))
	{
		return false;
	}
	TestEqual(TEXT("Single undo entry"), Buffer->GetQueueLength(), UndoBefore + 1);
	const FRigMapperScriptEvaluateResult Eval = URigMapperDefinitionService::EvaluateDefinition(Definition,
		{ { Names[2], 0.75 }, { Names[3], 0.5 }, { Names[0], 1.0 } });
	if (TestEqual(TEXT("Rejected and unselected channels absent"), Eval.Outputs.Num(), 1))
	{
		TestEqual(TEXT("Accepted target"), Eval.Outputs[0].Name, Names[2]);
		TestEqual(TEXT("Confidence is not a weight"), Eval.Outputs[0].Value, 0.75);
	}
	GEditor->UndoTransaction();
	TestEqual(TEXT("One undo removes the accepted mapping"), Graph->Nodes.Num(), NodesBefore);
	return true;
}

#endif
