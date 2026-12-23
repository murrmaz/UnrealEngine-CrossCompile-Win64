// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "LoreSourceControlConflictResolution.h"
#include "Misc/Paths.h"

class FLoreSourceControlConflictResolutionDummyController : public ILoreSourceControlConflictResolutionController
{
public:
	FLoreSourceControlConflictResolutionDummyController()
	{
		FString ProjectDir = GetProjectDir();
		FString ContentDir = GetContentDir();

		TSharedPtr<FLoreSourceControlConflictData> Conflict1 = MakeShared<FLoreSourceControlConflictData>();
		Conflict1->FileName = ContentDir / TEXT("DirtTexture.uasset");
		Conflict1->Revisions.SetNum(2);
		Conflict1->Revisions[0].bYours = true;
		Conflict1->Revisions[0].bOnDisk = true;
		Conflict1->Revisions[0].ThumbFileName = FString();
		Conflict1->Revisions[0].UserName = TEXT("My Name");
		Conflict1->Revisions[0].UserId = TEXT("43f6c54a-ece1-46d4-8db5-8c431241e68f");
		Conflict1->Revisions[0].AssetName = TEXT("Dirt Texture");
		Conflict1->Revisions[0].AssetClass = TEXT("BaseTexture");
		Conflict1->Revisions[0].AssetColor = FLinearColor(FColor(192, 64, 64));
		Conflict1->Revisions[0].RevisionId = FString();
		Conflict1->Revisions[0].RevisionSequence = 0;
		Conflict1->Revisions[0].RevisionDescription = FString();
		Conflict1->Revisions[0].Size = 3779 * 1024;
		FDateTime::ParseIso8601(TEXT("2023-04-27T13:01:16+0000"), Conflict1->Revisions[0].DateModified);
		Conflict1->Revisions[0].Tags.Add(TEXT("Material Domain"), TEXT("DeferredDecal"));
		Conflict1->Revisions[0].Tags.Add(TEXT("Blend Mode"), TEXT("Opaque"));
		Conflict1->Revisions[0].Tags.Add(TEXT("Shading Model"), TEXT("None"));
		Conflict1->Revisions[0].Tags.Add(TEXT("Example Same Both Key"), TEXT("Dummy"));
		Conflict1->Revisions[0].Tags.Add(TEXT("Example Mine Only Key"), TEXT("Only set in mine"));
		Conflict1->Revisions[1].ThumbFileName = FString();
		Conflict1->Revisions[1].UserName = TEXT("Ken Adams");
		Conflict1->Revisions[1].UserId = TEXT("a22c1d43-67c1-4e17-addd-6ef8695715bc");
		Conflict1->Revisions[1].AssetName = TEXT("Dirt Texture");
		Conflict1->Revisions[1].AssetClass = TEXT("BaseTexture");
		Conflict1->Revisions[1].AssetColor = FLinearColor(FColor(192, 64, 64));
		Conflict1->Revisions[1].RevisionId = FString(TEXT("102"));
		Conflict1->Revisions[1].RevisionSequence = 102;
		Conflict1->Revisions[1].RevisionDescription = FString("Modified texture because I did not like the other one.");
		Conflict1->Revisions[1].Size = 4012 * 1024;
		FDateTime::ParseIso8601(TEXT("2023-04-27T16:16:16+0000"), Conflict1->Revisions[1].DateModified);
		Conflict1->Revisions[1].Tags.Add(TEXT("Material Domain"), TEXT("Surface"));
		Conflict1->Revisions[1].Tags.Add(TEXT("Blend Mode"), TEXT("Transulescent"));
		Conflict1->Revisions[1].Tags.Add(TEXT("Shading Model"), TEXT("DefaultLit"));
		Conflict1->Revisions[1].Tags.Add(TEXT("Example Same Both Key"), TEXT("Dummy"));
		Conflict1->Revisions[1].Tags.Add(TEXT("Example Theirs Only Key"), TEXT("Only set in theirs"));
		Conflicts.Add(Conflict1);

		TSharedPtr<FLoreSourceControlConflictData> Conflict2 = MakeShared<FLoreSourceControlConflictData>();
		Conflict2->FileName = ContentDir / TEXT("RockTexture.uasset");
		Conflict2->Revisions.SetNum(2);
		Conflict2->Revisions[0].bYours = true;
		Conflict2->Revisions[0].bOnDisk = true;
		Conflict2->Revisions[0].ThumbFileName = FString();
		Conflict2->Revisions[0].UserName = TEXT("My Name");
		Conflict2->Revisions[0].UserId = TEXT("43f6c54a-ece1-46d4-8db5-8c431241e68f");
		Conflict2->Revisions[0].AssetName = TEXT("Cliff D 02");
		Conflict2->Revisions[0].AssetClass = TEXT("BaseTexture");
		Conflict2->Revisions[0].AssetColor = FLinearColor(FColor(192, 64, 64));
		Conflict2->Revisions[0].RevisionId = FString();
		Conflict2->Revisions[0].RevisionSequence = 0;
		Conflict2->Revisions[0].RevisionDescription = FString();
		Conflict2->Revisions[0].Size = 4 * 1024 * 1024;
		FDateTime::ParseIso8601(TEXT("2023-04-27T12:34:16+0000"), Conflict2->Revisions[0].DateModified);
		Conflict2->Revisions[1].ThumbFileName = FString();
		Conflict2->Revisions[1].UserName = TEXT("Regina Phalange");
		Conflict2->Revisions[1].UserId = TEXT("a16b3654-eacc-4a06-9b50-aa506aa2aeb7");
		Conflict2->Revisions[1].AssetName = TEXT("Cliff D 02");
		Conflict2->Revisions[1].AssetClass = TEXT("BaseTexture");
		Conflict2->Revisions[1].AssetColor = FLinearColor(FColor(192, 64, 64));
		Conflict2->Revisions[1].RevisionId = FString(TEXT("99"));
		Conflict2->Revisions[1].RevisionSequence = 99;
		Conflict2->Revisions[1].RevisionDescription = FString("The rock texture needed to be more rocky so I changed it.");
		Conflict2->Revisions[1].Size = 4 * 1024 * 1024;
		FDateTime::ParseIso8601(TEXT("2023-04-26T17:59:16+0000"), Conflict2->Revisions[1].DateModified);
		Conflicts.Add(Conflict2);

		TSharedPtr<FLoreSourceControlConflictData> Conflict3 = MakeShared<FLoreSourceControlConflictData>();
		Conflict3->FileName = ProjectDir / TEXT("MyScript.verse");
		Conflict3->Revisions.SetNum(2);
		Conflict3->Revisions[0].bYours = true;
		Conflict3->Revisions[0].ThumbFileName = FString();
		Conflict3->Revisions[0].UserName = TEXT("My Name");
		Conflict3->Revisions[0].UserId = TEXT("43f6c54a-ece1-46d4-8db5-8c431241e68f");
		Conflict3->Revisions[0].AssetName = TEXT("MyScript.verse");
		Conflict3->Revisions[0].AssetClass = FString();
		Conflict3->Revisions[0].AssetColor = FLinearColor::White;
		Conflict3->Revisions[0].RevisionId = FString();
		Conflict3->Revisions[0].RevisionSequence = 0;
		Conflict3->Revisions[0].RevisionDescription = FString();
		Conflict3->Revisions[0].Size = 63 * 1024;
		FDateTime::ParseIso8601(TEXT("2023-05-21T13:01:16+0000"), Conflict3->Revisions[0].DateModified);
		Conflict3->Revisions[1].ThumbFileName = FString();
		Conflict3->Revisions[1].UserName = TEXT("Ken Adams");
		Conflict3->Revisions[1].UserId = TEXT("a22c1d43-67c1-4e17-addd-6ef8695715bc");
		Conflict3->Revisions[1].AssetName = TEXT("MyScript.verse");
		Conflict3->Revisions[1].AssetClass = FString();
		Conflict3->Revisions[1].AssetColor = FLinearColor::White;
		Conflict3->Revisions[1].RevisionId = FString(TEXT("104"));
		Conflict3->Revisions[1].RevisionSequence = 104;
		Conflict3->Revisions[1].RevisionDescription = FString("Fixed compile error in Verse script.");
		Conflict3->Revisions[1].Size = 65 * 1024;
		FDateTime::ParseIso8601(TEXT("2023-05-22T16:16:16+0000"), Conflict3->Revisions[1].DateModified);
		Conflict3->ResolveState = EConflictResolveState::AutoMerge;
		Conflict3->bMergeable = true;
		Conflicts.Add(Conflict3);

		TSharedPtr<FLoreSourceControlConflictData> Conflict4 = MakeShared<FLoreSourceControlConflictData>();
		Conflict4->FileName = ProjectDir / TEXT("NewScript.verse");
		Conflict4->Revisions.SetNum(2);
		Conflict4->Revisions[0].bYours = true;
		Conflict4->Revisions[0].bOnDisk = true;
		Conflict4->Revisions[0].ThumbFileName = FString();
		Conflict4->Revisions[0].UserName = TEXT("My Name");
		Conflict4->Revisions[0].UserId = TEXT("43f6c54a-ece1-46d4-8db5-8c431241e68f");
		Conflict4->Revisions[0].AssetName = TEXT("NewScript.verse");
		Conflict4->Revisions[0].AssetClass = FString();
		Conflict4->Revisions[0].AssetColor = FLinearColor::White;
		Conflict4->Revisions[0].RevisionId = FString();
		Conflict4->Revisions[0].RevisionSequence = 0;
		Conflict4->Revisions[0].RevisionDescription = FString();
		Conflict4->Revisions[0].Size = 125 * 1024;
		FDateTime::ParseIso8601(TEXT("2023-06-21T13:01:16+0000"), Conflict4->Revisions[0].DateModified);
		Conflict4->Revisions[1].ThumbFileName = FString();
		Conflict4->Revisions[1].UserName = TEXT("Regina Phalange");
		Conflict4->Revisions[1].UserId = TEXT("a16b3654-eacc-4a06-9b50-aa506aa2aeb7");
		Conflict4->Revisions[1].AssetName = TEXT("NewScript.verse");
		Conflict4->Revisions[1].AssetClass = FString();
		Conflict4->Revisions[1].AssetColor = FLinearColor::White;
		Conflict4->Revisions[1].RevisionId = FString(TEXT("105"));
		Conflict4->Revisions[1].RevisionSequence = 105;
		Conflict4->Revisions[1].RevisionDescription = FString("Introduced awesome function.");
		Conflict4->Revisions[1].Size = 167 * 1024;
		FDateTime::ParseIso8601(TEXT("2023-06-22T16:16:16+0000"), Conflict4->Revisions[1].DateModified);
		Conflict4->bMergeable = true;
		Conflicts.Add(Conflict4);

		TSharedPtr<FLoreSourceControlConflictData> Conflict5 = MakeShared<FLoreSourceControlConflictData>();
		Conflict5->FileName = ContentDir / TEXT("BlackMaterial.uasset");
		Conflict5->Revisions.SetNum(2);
		Conflict5->Revisions[0].bYours = true;
		Conflict5->Revisions[0].bOnDisk = true;
		Conflict5->Revisions[0].ThumbFileName = FString();
		Conflict5->Revisions[0].UserName = TEXT("My Name");
		Conflict5->Revisions[0].UserId = TEXT("43f6c54a-ece1-46d4-8db5-8c431241e68f");
		Conflict5->Revisions[0].AssetName = TEXT("BlackMaterial.uasset");
		Conflict5->Revisions[0].AssetClass = TEXT("Material");
		Conflict5->Revisions[0].AssetColor = FLinearColor(FColor(64, 192, 64));
		Conflict5->Revisions[0].RevisionId = FString();
		Conflict5->Revisions[0].RevisionSequence = 0;
		Conflict5->Revisions[0].RevisionDescription = FString();
		Conflict5->Revisions[0].Size = 67 * 1024;
		FDateTime::ParseIso8601(TEXT("2023-07-18T55:01:16+0000"), Conflict5->Revisions[0].DateModified);
		Conflict5->Revisions[1].ThumbFileName = FString();
		Conflict5->Revisions[1].UserName = TEXT("Ken Adams");
		Conflict5->Revisions[1].UserId = TEXT("a22c1d43-67c1-4e17-addd-6ef8695715bc");
		Conflict5->Revisions[1].AssetName = FString();
		Conflict5->Revisions[1].AssetClass = FString();
		Conflict5->Revisions[1].AssetColor = FLinearColor::White;
		Conflict5->Revisions[1].RevisionId = FString(TEXT("107"));
		Conflict5->Revisions[1].RevisionSequence = 107;
		Conflict5->Revisions[1].RevisionDescription = FString("Removed BlackMaterial from project.");
		Conflict5->Revisions[1].Size = 0;
		FDateTime::ParseIso8601(TEXT("2023-09-07T22:16:16+0000"), Conflict5->Revisions[1].DateModified);
		Conflict5->Revisions[1].bDeleted = true;
		Conflicts.Add(Conflict5);

		TSharedPtr<FLoreSourceControlConflictData> Conflict6 = MakeShared<FLoreSourceControlConflictData>();
		Conflict6->FileName = ContentDir / TEXT("BlackMaterial.uasset");
		Conflict6->Revisions.SetNum(2);
		Conflict6->Revisions[0].bYours = true;
		Conflict6->Revisions[0].bOnDisk = true;
		Conflict6->Revisions[0].ThumbFileName = FString();
		Conflict6->Revisions[0].UserName = TEXT("My Name");
		Conflict6->Revisions[0].UserId = TEXT("43f6c54a-ece1-46d4-8db5-8c431241e68f");
		Conflict6->Revisions[0].AssetName = FString();
		Conflict6->Revisions[0].AssetClass = FString();
		Conflict6->Revisions[0].AssetColor = FLinearColor::White;
		Conflict6->Revisions[0].RevisionId = FString();
		Conflict6->Revisions[0].RevisionSequence = 0;
		Conflict6->Revisions[0].RevisionDescription = FString();
		Conflict6->Revisions[0].Size = 0;
		FDateTime::ParseIso8601(TEXT("2023-07-18T55:01:16+0000"), Conflict6->Revisions[0].DateModified);
		Conflict6->Revisions[0].bDeleted = true;
		Conflict6->Revisions[1].ThumbFileName = FString();
		Conflict6->Revisions[1].UserName = TEXT("Ken Adams");
		Conflict6->Revisions[1].UserId = TEXT("a22c1d43-67c1-4e17-addd-6ef8695715bc");
		Conflict6->Revisions[1].AssetName = TEXT("BlackMaterial.uasset");
		Conflict6->Revisions[1].AssetClass = TEXT("Material");
		Conflict6->Revisions[1].AssetColor = FLinearColor(FColor(64, 192, 64));
		Conflict6->Revisions[1].RevisionId = FString(TEXT("108"));
		Conflict6->Revisions[1].RevisionSequence = 108;
		Conflict6->Revisions[1].RevisionDescription = FString("Bringing BlackMaterial back - it's great.");
		Conflict6->Revisions[1].Size = 67 * 1024;
		FDateTime::ParseIso8601(TEXT("2023-09-07T22:16:16+0000"), Conflict6->Revisions[1].DateModified);
		Conflicts.Add(Conflict6);

		// All dummy files are in conflict, so their rows can be resolved
		for (const TSharedPtr<FLoreSourceControlConflictData>& Conflict : Conflicts)
		{
			Conflict->ConflictState = EConflictState::Conflict;
		}
	}

public:
	virtual void Refresh() override
	{
		OnSourceControlConflictsChanged.Broadcast(Conflicts);
	}

	virtual void Request(const FString& File) override
	{
	}

	virtual void Confirm(const FLoreSourceControlConflictsOperationCompleted& InOperationCompleteDelegate /* = FLoreSourceControlConflictsOperationCompleted() */) override
	{
		InOperationCompleteDelegate.ExecuteIfBound(EConflictOperationResult::Failed);
	}

	virtual bool Resolve(const TArray<FString>& InFilesMine, const TArray<FString>& InFilesTheirs, bool bInteractive /* = true */) override
	{
		return false;
	}

	virtual bool Diff(const FString& File) override
	{
		return false;
	}

	virtual bool DiffVisualStudioCode(const FString& File) override
	{
		return false;
	}

	virtual bool Apply(const TMap<FString, FString>& InRevisionIds) override
	{
		return false;
	}

	virtual bool FocusViewport(const FString& File) override
	{
		return false;
	}

	virtual bool FocusContentBrowser(const FString& File) override
	{
		return false;
	}

	virtual bool FocusReferenceViewer(const FString& File) override
	{
		return false;
	}

	virtual bool FocusVisualStudioCode(const FString& File) override
	{
		return false;
	}

	virtual bool MergeVisualStudioCode(const FString& File) override
	{
		return false;
	}

	virtual bool ShowConfirmModal() override
	{
		return true;
	}

	virtual bool IsDiffable(const FString& File) override
	{
		return false;
	}

	virtual bool IsAppliable(const FString& File) override
	{
		return false;
	}

	virtual bool IsFocusableInViewport(const FString& File) override
	{
		return true;
	}

	virtual bool IsFocusableInContentBrowser(const FString& File) override
	{
		return true;
	}

	virtual bool IsFocusableInReferenceViewer(const FString& File) override
	{
		return true;
	}

	virtual int32 GetNumConflictsUpcoming() override
	{
		return 0;
	}

public:
	virtual FDelegateHandle RegisterSourceControlConflictsChanged(const FLoreSourceControlConflictsChanged::FDelegate& SourceControlConflictsChanged) override
	{
		return OnSourceControlConflictsChanged.Add(SourceControlConflictsChanged);
	}

	virtual void UnregisterSourceControlConflictsChanged(FDelegateHandle Handle) override
	{
		OnSourceControlConflictsChanged.Remove(Handle);
	}

private:
	FString GetProjectDir() const
	{
		FString Root = FPaths::RootDir();
		return Root / TEXT("Engine") / TEXT("Plugins") / TEXT("Experimental") / TEXT("LoreSourceControl");
	}

	FString GetContentDir() const
	{
		return GetProjectDir() / TEXT("Content");
	}

private:
	/** The list of dummy conflicts */
	TArray<TSharedPtr<FLoreSourceControlConflictData>> Conflicts;

	/** For notifying when the conflict data is changed */
	FLoreSourceControlConflictsChanged OnSourceControlConflictsChanged;
};

namespace LoreSourceControlConflictResolutionDummyController
{

TSharedPtr<ILoreSourceControlConflictResolutionController> Get()
{
	static TSharedPtr<ILoreSourceControlConflictResolutionController> Controller = MakeShared<FLoreSourceControlConflictResolutionDummyController>();
	return Controller;
}

}
