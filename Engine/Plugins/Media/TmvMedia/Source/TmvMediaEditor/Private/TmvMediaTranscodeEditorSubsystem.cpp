// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "TmvMediaTranscodeEditorSubsystem.h"

#include "Algo/AnyOf.h"
#include "Algo/StableSort.h"
#include "CoreGlobals.h"
#include "Encoder/TmvMediaEncoderOptions.h"
#include "Engine/TextureDefines.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/FileManager.h"
#include "IAssetTools.h"
#include "Kismet/KismetSystemLibrary.h"
#include "MediaErrorInfo.h"
#include "MediaSource.h"
#include "MediaSourceInspector.h"
#include "Misc/App.h"
#include "Misc/NamePermissionList.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Templates/UniquePtr.h"
#include "Transcoder/ITmvMediaTranscodeJobManager.h"
#include "Transcoder/ITmvMediaTranscodeJobRunner.h"
#include "Transcoder/TmvMediaTranscodeJob.h"
#include "Transcoder/TmvMediaTranscodeMuxer.h"
#include "Transcoder/TmvMediaTranscodeSerialization.h"
#include "UObject/Class.h"
#include "UObject/NameTypes.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "Utils/TmvMediaMessageContext.h"
#include "Utils/TmvMediaTimeUtils.h"
#include "Widgets/TmvMediaEditorTranscodeUtils.h"
#include "Widgets/TmvMediaTranscodeNotification.h"
#include "Widgets/TmvMediaTranscodeTaskMakeMediaSource.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(TmvMediaTranscodeEditorSubsystem)

namespace UE::TmvMediaEditor::TranscodeSubsystem::Private
{
	/** How long the media player may take to open a source whose frame rate is probed. */
	constexpr double FrameRateProbeTimeoutSeconds = 30.0;

	/** Why the inspection of a probed source failed, one error per line. */
	FString FormatOpenErrors(const FMediaSourceInspector& InInspector)
	{
		TArray<FString> Lines;
		for (const FMediaErrorInfo& Error : InInspector.GetErrors())
		{
			Lines.Add(Error.PlayerName.IsNone() ? Error.Message : FString::Printf(TEXT("%s: %s"), *Error.PlayerName.ToString(), *Error.Message));
		}
		return FString::Join(Lines, TEXT("\n"));
	}

	FTmvMediaTranscodeJobInfo MakeJobInfo(const UTmvMediaTranscodeJob& InJob)
	{
		FTmvMediaTranscodeJobInfo Info;
		Info.Id = InJob.GetId();
		Info.Name = InJob.JobName;

		switch (InJob.JobStatus.load())
		{
		case ETmvMediaTranscodeJobStatus::None:
			Info.State = ETmvMediaTranscodeJobState::Pending;
			break;
		case ETmvMediaTranscodeJobStatus::Running:
			Info.State = ETmvMediaTranscodeJobState::Running;
			break;
		default:
			Info.State = ETmvMediaTranscodeJobState::Stopping;
			break;
		}

		const FTmvMediaTranscodingJobStats Stats = InJob.GetJobStats();
		Info.ProcessedFrames = Stats.ProcessedFrame;
		Info.TotalFrames = Stats.TotalFramesToProcess;
		if (Info.State != ETmvMediaTranscodeJobState::Pending)
		{
			const double EndTime = Stats.StopTime > 0.0 ? Stats.StopTime : FApp::GetCurrentTime();
			Info.ElapsedSeconds = FMath::Max(0.0, EndTime - Stats.StartTime);
		}

		Info.OutputPath = InJob.Settings.OutputFormat == ETmvMediaTranscodeOutputFormat::Container
			? UTmvMediaTranscodeMuxer::GetContainerOutputFilePath(&InJob)
			: InJob.Settings.GetAbsoluteOutputPath();
		return Info;
	}

	/**
	 * The queued or running job with the given id, or null.
	 * A job is unregistered from the manager before the runner announces that it finished, so a finished job is not found.
	 */
	UTmvMediaTranscodeJob* FindActiveOrPendingJob(const FGuid& InJobId)
	{
		const ITmvMediaTranscodeJobRunner* Runner = ITmvMediaTranscodeJobRunner::Get();
		const ITmvMediaTranscodeJobManager* Manager = ITmvMediaTranscodeJobManager::Get();
		if (!Runner || !Manager || !InJobId.IsValid() || !Runner->IsJobActiveOrPending(InJobId))
		{
			return nullptr;
		}
		return Manager->GetTranscodeJob(InJobId);
	}

	void RaiseUnknownJob(const FGuid& InJobId)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("No transcode job with id %s is queued or running."), *InJobId.ToString()));
	}

	/** Why the job cannot be queued, or empty if it can. */
	FString GetJobError(const FTmvMediaTranscodeListItem& InJob)
	{
		if (InJob.Name.IsEmpty())
		{
			return TEXT("The transcode job has no Name.");
		}

		FString ValidationError;
		if (!UTmvMediaTranscodeList::ValidateJobItem(InJob, &ValidationError))
		{
			return FString::Printf(TEXT("Transcode job '%s' is not valid:\n%s"), *InJob.Name, *ValidationError);
		}

		if (!InJob.EncoderOptions.IsValid())
		{
			return FString::Printf(TEXT("Transcode job '%s' has no EncoderOptions. MakeTranscodeJob returns a job with the default encoder options."), *InJob.Name);
		}

		if (!InJob.EncoderOptions.GetScriptStruct()->IsChildOf(FTmvMediaEncoderOptions::StaticStruct()))
		{
			return FString::Printf(TEXT("Transcode job '%s' has EncoderOptions of type %s, which are not TMV encoder options."), *InJob.Name, *InJob.EncoderOptions.GetScriptStruct()->GetName());
		}

		// The TMV Transcoder panel only offers the values the encoder supports; an empty list means any.
		const FTmvMediaEncoderOptions& EncoderOptions = InJob.EncoderOptions.Get();
		if (EncoderOptions.bEnableColorManagement)
		{
			TArray<ETextureColorSpace> SupportedColorSpaces;
			EncoderOptions.GetSupportedDestinationColorSpaces(SupportedColorSpaces);
			if (!SupportedColorSpaces.IsEmpty() && !SupportedColorSpaces.Contains(EncoderOptions.DestinationColorSpace))
			{
				return FString::Printf(TEXT("Transcode job '%s': its encoder does not support the destination color space %s."), *InJob.Name, *UEnum::GetValueAsString(EncoderOptions.DestinationColorSpace));
			}

			TArray<ETmvMediaEncoderEncoding> SupportedEncodings;
			EncoderOptions.GetSupportedDestinationEncodings(SupportedEncodings);
			if (!SupportedEncodings.IsEmpty() && !SupportedEncodings.Contains(EncoderOptions.DestinationEncoding))
			{
				return FString::Printf(TEXT("Transcode job '%s': its encoder does not support the destination encoding %s."), *InJob.Name, *UEnum::GetValueAsString(EncoderOptions.DestinationEncoding));
			}
		}

		if (InJob.Settings.OutputFormat == ETmvMediaTranscodeOutputFormat::Container && InJob.Settings.Muxer.Name.IsNone())
		{
			return FString::Printf(TEXT("Transcode job '%s' writes a container but names no Muxer. MakeTranscodeJob returns a job with the default muxer."), *InJob.Name);
		}

		if (InJob.Settings.OutputFormat == ETmvMediaTranscodeOutputFormat::Container && !UTmvMediaTranscodeMuxer::FindMuxerFactoryByName(InJob.Settings.Muxer.Name))
		{
			return FString::Printf(TEXT("Transcode job '%s' names an unknown Muxer '%s'."), *InJob.Name, *InJob.Settings.Muxer.Name.ToString());
		}

		// OutputBaseName names the output files; when it is empty, only container output is named after the job's Name.
		const bool bNamesOutputFile = !InJob.Settings.OutputBaseName.IsEmpty() || InJob.Settings.OutputFormat == ETmvMediaTranscodeOutputFormat::Container;
		const FString& OutputBaseName = InJob.Settings.OutputBaseName.IsEmpty() ? InJob.Name : InJob.Settings.OutputBaseName;
		const FString InvalidFileNameChars = FPaths::GetInvalidFileSystemChars();
		const bool bHasInvalidFileNameChar = Algo::AnyOf(OutputBaseName, [&InvalidFileNameChars](TCHAR InChar) { return InvalidFileNameChars.Contains(FStringView(&InChar, 1)); });
		if (bNamesOutputFile && (bHasInvalidFileNameChar || OutputBaseName.Replace(TEXT("."), TEXT("")).IsEmpty()))
		{
			return FString::Printf(TEXT("Transcode job '%s' has an output file name '%s' that is not a valid file name."), *InJob.Name, *OutputBaseName);
		}

		if (InJob.Settings.bMakeOutputAsset)
		{
			// The output asset is named after the job.
			FText InvalidNameReason;
			if (!FName::IsValidXName(InJob.Name, INVALID_OBJECTNAME_CHARACTERS, &InvalidNameReason))
			{
				return FString::Printf(TEXT("Transcode job '%s' makes an output asset but its Name is not a valid asset name: %s"), *InJob.Name, *InvalidNameReason.ToString());
			}

			const FString PackageName = InJob.Settings.OutputAssetDirectory.Path / InJob.Name;
			if (PackageName.Len() >= NAME_SIZE)
			{
				return FString::Printf(TEXT("Transcode job '%s' cannot make its output asset: the asset path is longer than %d characters."), *InJob.Name, NAME_SIZE - 1);
			}

			FText InvalidPackageReason;
			if (!FPackageName::IsValidLongPackageName(PackageName, /*bIncludeReadOnlyRoots*/ false, &InvalidPackageReason))
			{
				return FString::Printf(TEXT("Transcode job '%s' cannot make its output asset '%s': %s"), *InJob.Name, *PackageName, *InvalidPackageReason.ToString());
			}

			if (!IAssetTools::Get().GetWritableFolderPermissionList()->PassesStartsWithFilter(InJob.Settings.OutputAssetDirectory.Path))
			{
				return FString::Printf(TEXT("Transcode job '%s' cannot make its output asset in '%s': the folder is not writable."), *InJob.Name, *InJob.Settings.OutputAssetDirectory.Path);
			}
		}

		return FString();
	}
}

void UTmvMediaTranscodeEditorSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);

	if (ITmvMediaTranscodeJobRunner* Runner = ITmvMediaTranscodeJobRunner::Get())
	{
		RunnerJobFinishedHandle = Runner->GetOnJobFinished().AddUObject(this, &UTmvMediaTranscodeEditorSubsystem::HandleRunnerJobFinished);
	}
}

void UTmvMediaTranscodeEditorSubsystem::Deinitialize()
{
	ITmvMediaTranscodeJobRunner* Runner = ITmvMediaTranscodeJobRunner::Get();
	if (Runner)
	{
		Runner->GetOnJobFinished().Remove(RunnerJobFinishedHandle);
	}
	RunnerJobFinishedHandle.Reset();

	CancelProbes();

	// Moved out first: completing a result runs script callbacks, which may submit again.
	const TMap<FGuid, TObjectPtr<UTmvMediaTranscodeJobResult>> UnfinishedResults = MoveTemp(PendingResults);
	PendingResults.Reset();
	if (Runner)
	{
		// Queued jobs first: cancelling the runner's current job starts the next queued one.
		FGuid CurrentJobId;
		for (const TPair<FGuid, TObjectPtr<UTmvMediaTranscodeJobResult>>& Pending : UnfinishedResults)
		{
			const UTmvMediaTranscodeJob* Job = UE::TmvMediaEditor::TranscodeSubsystem::Private::FindActiveOrPendingJob(Pending.Key);
			if (Job && Job->JobStatus.load() != ETmvMediaTranscodeJobStatus::None)
			{
				CurrentJobId = Pending.Key;
			}
			else
			{
				Runner->CancelJob(Pending.Key);
			}
		}
		Runner->CancelJob(CurrentJobId);
	}
	for (const TPair<FGuid, TObjectPtr<UTmvMediaTranscodeJobResult>>& Pending : UnfinishedResults)
	{
		if (Pending.Value)
		{
			Pending.Value->SetError(TEXT("The transcode subsystem was shut down before the job finished; the job was cancelled."));
		}
	}

	Super::Deinitialize();
}

FTmvMediaTranscodeListItem UTmvMediaTranscodeEditorSubsystem::MakeTranscodeJob() const
{
	// The list owns the defaults of a new job.
	UTmvMediaTranscodeList* List = NewObject<UTmvMediaTranscodeList>(GetTransientPackage());
	List->InsertItemAt(0);
	FTmvMediaTranscodeListItem Job = List->GetItem(0);

	// The name is the default output file name: unique, so jobs sharing an output directory don't overwrite each other.
	Job.Name = FString::Printf(TEXT("TranscodeJob_%s"), *FGuid::NewGuid().ToString(EGuidFormats::Base36Encoded));
	return Job;
}

UTmvMediaTranscodeJobResult* UTmvMediaTranscodeEditorSubsystem::SubmitTranscodeJob(const FTmvMediaTranscodeListItem& Job)
{
	ITmvMediaTranscodeJobRunner* Runner = ITmvMediaTranscodeJobRunner::Get();
	if (!Runner)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("The TMV transcode job runner is not available."));
		return nullptr;
	}

	// The runner cancels every job at engine exit, which completes results and runs script callbacks.
	// The subsystem stops listening to the runner when it is deinitialized.
	if (IsEngineExitRequested() || !RunnerJobFinishedHandle.IsValid())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("The transcode subsystem is shutting down."));
		return nullptr;
	}

	if (const FString JobError = UE::TmvMediaEditor::TranscodeSubsystem::Private::GetJobError(Job); !JobError.IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(JobError);
		return nullptr;
	}

	FTmvMediaTranscodeListItem Item = Job;
	Item.Id = FGuid::NewGuid();

	FTmvMediaMessageContext BuildMessages;
	UTmvMediaTranscodeJob* NewJob = UE::TmvMediaEditor::Transcode::MakeJob(&Item, &BuildMessages);
	if (!NewJob)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("Transcode job '%s' could not be built:\n%s"), *Item.Name, *BuildMessages.ToText().ToString()));
		return nullptr;
	}

	FTmvMediaTranscodeJobRunOptions RunOptions;
	if (FSlateApplication::IsInitialized())
	{
		// Same progress notification as the jobs started from the TMV Transcoder panel.
		RunOptions.OnPreStart = FOnTranscodeJobStarting::CreateLambda([](UTmvMediaTranscodeJob* InStartingJob)
		{
			if (InStartingJob)
			{
				InStartingJob->SetNotificationHandler(MakeShared<FTmvMediaTranscodeNotificationSafe>());
			}
		});
	}

	// Registered before queuing: a job that fails to start finishes inside the runner's EnqueueJob.
	UTmvMediaTranscodeJobResult* Result = NewObject<UTmvMediaTranscodeJobResult>(this);
	Result->JobId = Item.Id;
	PendingResults.Add(Item.Id, Result);

	Runner->EnqueueJob(NewJob, RunOptions);
	return Result;
}

TArray<FTmvMediaTranscodeJobInfo> UTmvMediaTranscodeEditorSubsystem::ListTranscodeJobs() const
{
	using namespace UE::TmvMediaEditor::TranscodeSubsystem::Private;

	TArray<FTmvMediaTranscodeJobInfo> Jobs;

	const ITmvMediaTranscodeJobRunner* Runner = ITmvMediaTranscodeJobRunner::Get();
	const ITmvMediaTranscodeJobManager* Manager = ITmvMediaTranscodeJobManager::Get();
	if (!Runner || !Manager)
	{
		return Jobs;
	}

	TArray<TWeakObjectPtr<UTmvMediaTranscodeJob>> RegisteredJobs;
	Manager->GetTranscodeJobs(RegisteredJobs);
	for (const TWeakObjectPtr<UTmvMediaTranscodeJob>& WeakJob : RegisteredJobs)
	{
		const UTmvMediaTranscodeJob* Job = WeakJob.Get();
		if (Job && Runner->IsJobActiveOrPending(Job->GetId()))
		{
			Jobs.Add(MakeJobInfo(*Job));
		}
	}

	// The running job first.
	Algo::StableSortBy(Jobs, [](const FTmvMediaTranscodeJobInfo& InJob) { return InJob.State == ETmvMediaTranscodeJobState::Pending; });
	return Jobs;
}

FTmvMediaTranscodeJobInfo UTmvMediaTranscodeEditorSubsystem::GetTranscodeJob(const FGuid& JobId) const
{
	using namespace UE::TmvMediaEditor::TranscodeSubsystem::Private;

	const UTmvMediaTranscodeJob* Job = FindActiveOrPendingJob(JobId);
	if (!Job)
	{
		RaiseUnknownJob(JobId);
		return FTmvMediaTranscodeJobInfo();
	}
	return MakeJobInfo(*Job);
}

void UTmvMediaTranscodeEditorSubsystem::CancelTranscodeJob(const FGuid& JobId)
{
	using namespace UE::TmvMediaEditor::TranscodeSubsystem::Private;

	ITmvMediaTranscodeJobRunner* Runner = ITmvMediaTranscodeJobRunner::Get();
	if (!Runner || !FindActiveOrPendingJob(JobId))
	{
		RaiseUnknownJob(JobId);
		return;
	}
	Runner->CancelJob(JobId);
}

TArray<FTmvMediaTranscodeListItem> UTmvMediaTranscodeEditorSubsystem::LoadTranscodeJobList(const FString& FilePath) const
{
	TArray<FTmvMediaTranscodeListItem> Jobs;

	const TUniquePtr<FArchive> FileReader(IFileManager::Get().CreateFileReader(*FilePath));
	if (!FileReader)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("Cannot open '%s'."), *FilePath));
		return Jobs;
	}

	UTmvMediaTranscodeList* List = NewObject<UTmvMediaTranscodeList>(GetTransientPackage());
	if (!UE::TmvMedia::TranscodeSerialization::DeserializeTranscodeListFromJson(*FileReader, *List))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("'%s' is not a TMV transcode job list (the LogTmvMedia log says why)."), *FilePath));
		return Jobs;
	}

	Jobs.Reserve(List->GetNumItems());
	for (int32 Index = 0; Index < List->GetNumItems(); ++Index)
	{
		Jobs.Add(List->GetItem(Index));
	}
	return Jobs;
}

FTmvMediaTranscodeListItem UTmvMediaTranscodeEditorSubsystem::LoadTranscodeJob(const FString& FilePath) const
{
	FTmvMediaTranscodeListItem Job;

	const TUniquePtr<FArchive> FileReader(IFileManager::Get().CreateFileReader(*FilePath));
	if (!FileReader)
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("Cannot open '%s'."), *FilePath));
		return Job;
	}

	if (!UE::TmvMedia::TranscodeSerialization::DeserializeTranscodeJobSettingsFromJson(*FileReader, &Job.Settings, Job.EncoderOptions))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("'%s' is not a TMV transcode job (the LogTmvMedia log says why)."), *FilePath));
		return FTmvMediaTranscodeListItem();
	}

	Job.Name = FPaths::GetBaseFilename(FilePath);
	return Job;
}

UTmvMediaFrameRateProbeResult* UTmvMediaTranscodeEditorSubsystem::ProbeFrameRate(UMediaSource* MediaSource, FName PlayerName)
{
	if (!MediaSource)
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("MediaSource is not set."));
		return nullptr;
	}
	// Cancelling the probes at shutdown completes results and runs script callbacks, which must not start new ones.
	if (IsEngineExitRequested() || !RunnerJobFinishedHandle.IsValid())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("The transcode subsystem is shutting down."));
		return nullptr;
	}

	UTmvMediaFrameRateProbeResult* Result = NewObject<UTmvMediaFrameRateProbeResult>(this);
	const TSharedRef<FMediaSourceInspector> Inspector = MakeShared<FMediaSourceInspector>();
	if (!Inspector->Open(MediaSource, PlayerName, UE::TmvMediaEditor::TranscodeSubsystem::Private::FrameRateProbeTimeoutSeconds,
		EMediaSourceInspectorWait::VideoFrameRate))
	{
		Result->SetError(UE::TmvMediaEditor::TranscodeSubsystem::Private::FormatOpenErrors(*Inspector));
		return Result;
	}

	PendingProbes.Add({ Inspector, TStrongObjectPtr<UTmvMediaFrameRateProbeResult>(Result) });
	if (!ProbeTickerHandle.IsValid())
	{
		ProbeTickerHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateUObject(this, &UTmvMediaTranscodeEditorSubsystem::TickProbes));
	}
	return Result;
}

bool UTmvMediaTranscodeEditorSubsystem::TickProbes(float InDeltaTime)
{
	// Completing a result runs script callbacks, which may start other probes or collect garbage: the finished probes
	// are read and taken out first, and their results kept alive until they are completed.
	TArray<FPendingProbe> FinishedProbes;
	for (int32 Index = 0; Index < PendingProbes.Num();)
	{
		if (PendingProbes[Index].Inspector->Tick())
		{
			FinishedProbes.Add(MoveTemp(PendingProbes[Index]));
			PendingProbes.RemoveAt(Index);
		}
		else
		{
			++Index;
		}
	}

	for (const FPendingProbe& Finished : FinishedProbes)
	{
		const FMediaSourceInspector& Inspector = *Finished.Inspector;
		if (!Inspector.HasSucceeded())
		{
			Finished.Result->PlayerName = Inspector.GetErrors().IsEmpty() ? NAME_None : Inspector.GetErrors()[0].PlayerName;
			Finished.Result->SetError(UE::TmvMediaEditor::TranscodeSubsystem::Private::FormatOpenErrors(Inspector));
			continue;
		}
		const FMediaSourceInfo& Info = Inspector.GetInfo();
		Finished.Result->PlayerName = Info.PlayerName;
		const FMediaSourceVideoFormat* VideoFormat = Info.GetPlayedVideoFormat();
		if (VideoFormat != nullptr && VideoFormat->FrameRate > 0.0f)
		{
			Finished.Result->SetValue(UE::TmvMedia::TimeUtils::GetFrameRate(VideoFormat->FrameRate));
		}
		else
		{
			Finished.Result->SetError(FString::Printf(TEXT("The %s player reported no frame rate for the media source."), *Info.PlayerName.ToString()));
		}
	}

	if (PendingProbes.IsEmpty())
	{
		ProbeTickerHandle.Reset();
		return false;
	}
	return true;
}

void UTmvMediaTranscodeEditorSubsystem::CancelProbes()
{
	if (ProbeTickerHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(ProbeTickerHandle);
		ProbeTickerHandle.Reset();
	}

	// The probes are closed and their results kept alive first: completing a result runs script callbacks.
	TArray<FPendingProbe> UnfinishedProbes = MoveTemp(PendingProbes);
	PendingProbes.Reset();
	for (const FPendingProbe& Unfinished : UnfinishedProbes)
	{
		Unfinished.Inspector->Close();
	}
	for (const FPendingProbe& Unfinished : UnfinishedProbes)
	{
		Unfinished.Result->SetError(TEXT("The transcode subsystem was shut down before the frame rate was known."));
	}
}

void UTmvMediaTranscodeEditorSubsystem::HandleRunnerJobFinished(UTmvMediaTranscodeJob* InJob)
{
	if (!InJob)
	{
		return;
	}

	TObjectPtr<UTmvMediaTranscodeJobResult> Result;
	if (!PendingResults.RemoveAndCopyValue(InJob->GetId(), Result) || !Result)
	{
		return;
	}

	if (!InJob->bIsError && InJob->StopReason == ETmvMediaTranscodeJobStopReason::Completed)
	{
		FTmvMediaTranscodeJobInfo Info = UE::TmvMediaEditor::TranscodeSubsystem::Private::MakeJobInfo(*InJob);
		Info.State = ETmvMediaTranscodeJobState::Completed;
		if (InJob->Settings.bMakeOutputAsset)
		{
			const FString PackageName = UE::TmvMediaEditor::TranscodeTask::MakeMediaSourceFullAssetName(InJob);
			const FString ObjectPath = PackageName + TEXT(".") + FPackageName::GetShortName(PackageName);
			Info.OutputMediaSource = LoadObject<UMediaSource>(nullptr, *ObjectPath, nullptr, LOAD_NoWarn);
			if (!Info.OutputMediaSource)
			{
				Result->SetError(FString::Printf(TEXT("Transcode job '%s' wrote '%s' but could not make its output asset '%s' (the LogTmvMediaEditor log says why)."),
					*InJob->JobName, *Info.OutputPath, *ObjectPath));
				return;
			}
		}
		Result->SetValue(Info);
	}
	else if (InJob->bIsError)
	{
		const FText ErrorMessage = InJob->GetErrorMessage();
		Result->SetError(FString::Printf(TEXT("Transcode job '%s' failed: %s"), *InJob->JobName,
			ErrorMessage.IsEmpty() ? TEXT("the LogTmvMedia log says why.") : *ErrorMessage.ToString()));
	}
	else
	{
		Result->SetError(FString::Printf(TEXT("Transcode job '%s' was cancelled."), *InJob->JobName));
	}
}
