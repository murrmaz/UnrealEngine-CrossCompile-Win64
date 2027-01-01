// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Tools/AnimationPreview/CharacterAnimationPreviewTool.h"

#include "Animation/AnimSequenceBase.h"
#include "CharacterEditToolsLog.h"
#include "Animation/Skeleton.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "Math/UnrealMathUtility.h"
#include "Retargeter/IKRetargeter.h"
#include "RigMapperDefinition.h"
#include "SkeletalMeshEngineData.h"
#include "Tools/AnimationPreview/CharacterAnimationPreviewAnimInstance.h"
#include "Tools/AnimationPreview/CharacterAnimationPreviewConfig.h"
#include "Tools/AnimationPreview/CharacterAnimationPreviewDrivingActor.h"
#include "Tools/AnimationPreview/ICharacterAnimationPreviewTarget.h"
#if WITH_EDITOR
#include "UObject/UnrealType.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(CharacterAnimationPreviewTool)

namespace UE::CharacterEditTools::AnimationPreview::Private
{
	// Keep in sync with the ClampMin/ClampMax metadata on UCharacterAnimationPreviewTool::PlaybackSpeed.
	constexpr float MinPlaybackSpeed = 0.05f;
	constexpr float MaxPlaybackSpeed = 10.0f;
}

bool UCharacterAnimationPreviewTool::Initialize(const FCharacterAnimationPreviewToolInitParams& InParams)
{
	Shutdown();
	if (!IsValid(InParams.Config) || !InParams.PreviewAnimInstanceClass || InParams.PreviewAnimInstanceClass->HasAnyClassFlags(CLASS_Abstract)
		|| InParams.ToolName.IsNone())
	{
		UE_LOGF(LogCharacterEditTools, Warning, "Animation preview initialization requires a config, a concrete CharacterAnimationPreviewAnimInstance class and a nonempty tool name.");
		return false;
	}
	Config = InParams.Config;
	PreviewAnimInstanceClass = InParams.PreviewAnimInstanceClass;
	ToolName = InParams.ToolName;
	PrimaryAnimation = nullptr;
	SecondaryAnimation = nullptr;
	FaceRigMapperDefinition = nullptr;
	bIsPlaying = false;
	bIsPaused = true;
	bIsScrubbing = false;
	PlayRate = 1.0f;
	PlaybackSpeed = 1.0f;
	CurrentPlayTime = 0.0f;
	bInitialized = true;
	return true;
}

bool UCharacterAnimationPreviewTool::SetPreviewWorld(UWorld* InWorld)
{
	if (!bInitialized || (InWorld && (!IsValid(InWorld) || InWorld->bIsTearingDown)))
	{
		UE_LOGF(LogCharacterEditTools, Warning, "Cannot attach animation preview to an invalid world or an uninitialized tool.");
		return false;
	}
	if (PreviewWorld.Get() == InWorld && (!InWorld || IsValid(DrivingActor)))
	{
		return true;
	}

	CaptureTransport();
	ReleaseDrivingActor();
	PreviewWorld = InWorld;
	return !InWorld || CreateDrivingActor();
}

void UCharacterAnimationPreviewTool::SetPreviewTarget(TScriptInterface<ICharacterAnimationPreviewTarget> InTarget)
{
	// Binding pushes the cached transport back, so refresh it first: the Animation Blueprint has advanced the time since.
	CaptureTransport();
	UnbindPreviewTarget();

	PreviewTarget = nullptr;
	if (bInitialized)
	{
		PreviewTarget = MoveTemp(InTarget);
	}
	BindPreviewTarget();
}

void UCharacterAnimationPreviewTool::Shutdown()
{
	// Host resources are deliberately non-transactional: undo must never resurrect an old session.
	bInitialized = false;
	ReleaseDrivingActor();
	PreviewTarget = nullptr;
	PreviewWorld.Reset();
	Config = nullptr;
	PreviewAnimInstanceClass = nullptr;
	PrimaryAnimation = nullptr;
	SecondaryAnimation = nullptr;
	FaceRigMapperDefinition = nullptr;
	Super::Shutdown();
}

bool UCharacterAnimationPreviewTool::CreateDrivingActor()
{
	UWorld* World = PreviewWorld.Get();
	if (!bInitialized || !IsValid(World) || World->bIsTearingDown || !IsValid(Config))
	{
		return false;
	}

	// Resolve all binding assets before publishing a source to the host.
	USkeletalMesh* DrivingMesh = Config->DrivingSkeletalMesh.LoadSynchronous();
	if (!DrivingMesh)
	{
		UE_LOGF(LogCharacterEditTools, Warning, "Animation preview config '%ls' requires a driving mesh.", *Config->GetPathName());
		return false;
	}

	Retargeter = Config->IKRetargeter.LoadSynchronous();
	if (!Retargeter)
	{
		UE_LOGF(LogCharacterEditTools, Warning, "Animation preview config '%ls' requires a valid IK retargeter.", *Config->GetPathName());
		return false;
	}

	FActorSpawnParameters SpawnParameters;
	SpawnParameters.ObjectFlags = RF_Transient;
	SpawnParameters.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	DrivingActor = World->SpawnActor<ACharacterAnimationPreviewDrivingActor>(SpawnParameters);
	if (!IsValid(DrivingActor) || !DrivingActor->Initialize(DrivingMesh, PreviewAnimInstanceClass))
	{
		UE_LOGF(LogCharacterEditTools, Warning, "Could not initialize the animation preview driving actor.");
		ReleaseDrivingActor();
		return false;
	}

	UE_LOGF(LogCharacterEditTools, Log, "Animation preview driving actor created: mesh '%ls', anim instance '%ls', retargeter '%ls'.",
		*GetNameSafe(DrivingActor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset()),
		*GetNameSafe(GetPreviewAnimInstance()->GetClass()),
		*GetNameSafe(Retargeter));

	GetPreviewAnimInstance()->SetAnimation(PrimaryAnimation, SecondaryAnimation);
	ApplyTransport();
	ApplyVisibility();
	ApplyDrivingMeshOffset();
	BindPreviewTarget();
	return true;
}

void UCharacterAnimationPreviewTool::ReleaseDrivingActor()
{
	// The target may retain component references or tick prerequisites; clear those before destroying it.
	UnbindPreviewTarget();
	if (IsValid(DrivingActor))
	{
		DrivingActor->Destroy();
	}
	DrivingActor = nullptr;
	Retargeter = nullptr;
}

void UCharacterAnimationPreviewTool::BindPreviewTarget()
{
	// Only bind while an animation is loaded, so targets drive their preview-only state (e.g. face post-process)
	// only while there is something to preview.
	const bool bCanBind = IsValid(PreviewTarget.GetObject()) && IsValid(PrimaryAnimation) && GetPreviewAnimInstance() && IsValid(Retargeter);
	if (!bCanBind)
	{
		UnbindPreviewTarget();
		UE_LOGF(LogCharacterEditTools, Verbose, "Animation preview target not bound (target: %ls, animation: %ls, anim instance: %ls, retargeter: %ls).",
			IsValid(PreviewTarget.GetObject()) ? TEXT("yes") : TEXT("no"),
			IsValid(PrimaryAnimation) ? TEXT("yes") : TEXT("no"),
			GetPreviewAnimInstance() ? TEXT("yes") : TEXT("no"),
			IsValid(Retargeter) ? TEXT("yes") : TEXT("no"));
		return;
	}

	// Never rebind an already bound target: re-running a URetargetComponent setup force-reinitializes the source
	// mesh's anim instance (SetRetargetAsset -> InitAnim), which wipes the selected animation and transport state.
	if (bIsPreviewTargetBound)
	{
		return;
	}

	ICharacterAnimationPreviewTarget::Execute_SetAnimationPreviewSource(PreviewTarget.GetObject(), DrivingActor->GetSkeletalMeshComponent(), Retargeter);
	bIsPreviewTargetBound = true;
	ApplyFaceRigMapperDefinition();

	// The target may still reinitialize the source anim instance while binding, so push the state back afterwards.
	if (UCharacterAnimationPreviewAnimInstance* PreviewInstance = GetPreviewAnimInstance())
	{
		PreviewInstance->SetAnimation(PrimaryAnimation, SecondaryAnimation);
	}
	else
	{
		UE_LOGF(LogCharacterEditTools, Warning, "Animation preview target binding left the driving mesh without a preview anim instance.");
	}
	ApplyTransport();

	UE_LOGF(LogCharacterEditTools, Log, "Animation preview target bound with retargeter '%ls'.", *GetNameSafe(Retargeter));
}

void UCharacterAnimationPreviewTool::UnbindPreviewTarget()
{
	if (bIsPreviewTargetBound && IsValid(PreviewTarget.GetObject()))
	{
		ICharacterAnimationPreviewTarget::Execute_ClearAnimationPreviewSource(PreviewTarget.GetObject());
		UE_LOGF(LogCharacterEditTools, Log, "Animation preview target unbound.");
	}
	bIsPreviewTargetBound = false;
}

UCharacterAnimationPreviewAnimInstance* UCharacterAnimationPreviewTool::GetPreviewAnimInstance() const
{
	return IsValid(DrivingActor) ? DrivingActor->GetPreviewAnimInstance() : nullptr;
}

void UCharacterAnimationPreviewTool::ApplyVisibility()
{
	if (IsValid(DrivingActor))
	{
		USkeletalMeshComponent* SourceComponent = DrivingActor->GetSkeletalMeshComponent();
		SourceComponent->SetVisibility(bShowDrivingMesh);
		SourceComponent->SetHiddenInGame(!bShowDrivingMesh);
	}
}

void UCharacterAnimationPreviewTool::ApplyDrivingMeshOffset()
{
	if (IsValid(DrivingActor))
	{
		DrivingActor->SetActorRelativeLocation(DrivingMeshOffset);
	}
}

void UCharacterAnimationPreviewTool::ApplyFaceRigMapperDefinition()
{
	if (bIsPreviewTargetBound && IsValid(PreviewTarget.GetObject()))
	{
		URigMapperDefinition* Definition = IsValid(FaceRigMapperDefinition) ? FaceRigMapperDefinition.Get() : nullptr;
		ICharacterAnimationPreviewTarget::Execute_SetFaceRigMapperDefinition(PreviewTarget.GetObject(), Definition);
	}
}

void UCharacterAnimationPreviewTool::SetFaceRigMapperDefinition(URigMapperDefinition* InDefinition)
{
	FaceRigMapperDefinition = InDefinition;
	ApplyFaceRigMapperDefinition();
	NotifyChanged();
}

void UCharacterAnimationPreviewTool::LogTransportCommand(const TCHAR* InCommand) const
{
	const UCharacterAnimationPreviewAnimInstance* PreviewInstance = GetPreviewAnimInstance();
	if (!PreviewInstance)
	{
		UE_LOGF(LogCharacterEditTools, Warning, "Animation preview %ls only updated cached state: no driving actor or anim instance exists.", InCommand);
		return;
	}

	UE_LOGF(LogCharacterEditTools, Log, "Animation preview %ls: state %ls, time %.3f / %.3f s, rate %.2f, primary '%ls'.",
		InCommand,
		*StaticEnum<ECharacterAnimationPreviewPlayState>()->GetNameStringByValue(static_cast<int64>(GetAnimationPlayState())),
		PreviewInstance->GetCurrentPlayTime(),
		PreviewInstance->GetAnimationLength(),
		PreviewInstance->PlayRate,
		*GetNameSafe(PreviewInstance->PrimaryAnimation));
}

void UCharacterAnimationPreviewTool::CaptureTransport()
{
	if (const UCharacterAnimationPreviewAnimInstance* PreviewInstance = GetPreviewAnimInstance())
	{
		CurrentPlayTime = PreviewInstance->GetCurrentPlayTime();
		PlayRate = PreviewInstance->PlayRate;
		bIsPlaying = PreviewInstance->bIsAnimationPlaying;
		bIsPaused = PreviewInstance->bIsPaused;
		bIsScrubbing = PreviewInstance->bIsScrubbing;
	}
}

void UCharacterAnimationPreviewTool::ApplyTransport()
{
	if (UCharacterAnimationPreviewAnimInstance* PreviewInstance = GetPreviewAnimInstance())
	{
		PreviewInstance->CurrentPlayTime = CurrentPlayTime;
		PreviewInstance->PlayRate = PlayRate;
		PreviewInstance->bIsAnimationPlaying = bIsPlaying;
		PreviewInstance->bIsPaused = bIsPaused;
		PreviewInstance->bIsScrubbing = bIsScrubbing;
	}
}

void UCharacterAnimationPreviewTool::SetAnimation(UAnimSequenceBase* InPrimaryAnimation, UAnimSequenceBase* InSecondaryAnimation)
{
	if ((InPrimaryAnimation && !IsValid(InPrimaryAnimation)) || (InSecondaryAnimation && !IsValid(InSecondaryAnimation)))
	{
		UE_LOGF(LogCharacterEditTools, Warning, "Cannot select invalid animation preview assets.");

		// The details panel writes the members before calling this, so restore the selection that is still evaluated.
		if (const UCharacterAnimationPreviewAnimInstance* PreviewInstance = GetPreviewAnimInstance())
		{
			PrimaryAnimation = PreviewInstance->PrimaryAnimation;
			SecondaryAnimation = PreviewInstance->SecondaryAnimation;
		}
		return;
	}
	CaptureTransport();
	PrimaryAnimation = InPrimaryAnimation;
	SecondaryAnimation = InSecondaryAnimation;
	// Restart from the beginning in the playback direction; reverse playback starting at 0 would stay on the last frame.
	CurrentPlayTime = PlayRate < 0.0f ? GetAnimationLength() : 0.0f;
	if (UCharacterAnimationPreviewAnimInstance* PreviewInstance = GetPreviewAnimInstance())
	{
		PreviewInstance->SetAnimation(PrimaryAnimation, SecondaryAnimation);

#if WITH_EDITORONLY_DATA
		// A skeleton mismatch makes the Animation Blueprint output the reference pose without any other error.
		const USkeletalMesh* DrivingMesh = DrivingActor->GetSkeletalMeshComponent()->GetSkeletalMeshAsset();
		const USkeleton* DrivingSkeleton = DrivingMesh ? DrivingMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton() : nullptr;
		for (const UAnimSequenceBase* Animation : { PrimaryAnimation.Get(), SecondaryAnimation.Get() })
		{
			if (Animation && DrivingSkeleton && !DrivingSkeleton->IsCompatibleForEditor(Animation->GetSkeleton()))
			{
				UE_LOGF(LogCharacterEditTools, Warning, "Animation '%ls' uses skeleton '%ls', which is not compatible with driving skeleton '%ls'.",
					*Animation->GetName(), *GetNameSafe(Animation->GetSkeleton()), *DrivingSkeleton->GetName());
			}
		}
#endif
	}
	BindPreviewTarget();
	ApplyTransport();
	UE_LOGF(LogCharacterEditTools, Log, "Animation preview selection: primary '%ls' (%.3f s), secondary '%ls'.",
		*GetNameSafe(PrimaryAnimation), GetAnimationLength(), *GetNameSafe(SecondaryAnimation));
	LogTransportCommand(TEXT("SetAnimation"));
	NotifyChanged();
}

#if WITH_EDITOR
bool UCharacterAnimationPreviewTool::ShouldFilterAnimation(const FAssetData& InAssetData) const
{
	const USkeletalMesh* DrivingMesh = IsValid(Config) ? Config->DrivingSkeletalMesh.Get() : nullptr;
	const USkeleton* DrivingSkeleton = DrivingMesh ? DrivingMesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton() : nullptr;
	return DrivingSkeleton && DrivingSkeleton->ShouldFilterAsset(InAssetData);
}
#endif

void UCharacterAnimationPreviewTool::PlayAnimation()
{
	CaptureTransport();
	bIsPlaying = true;
	bIsPaused = false;
	PlayRate = FMath::Abs(PlayRate);
	// Playback cannot advance past the end of the timeline, so restart from the opposite end.
	if (CurrentPlayTime >= GetAnimationLength() - UE_KINDA_SMALL_NUMBER)
	{
		CurrentPlayTime = 0.0f;
	}
	ApplyTransport();
	LogTransportCommand(TEXT("Play"));
	NotifyChanged();
}

void UCharacterAnimationPreviewTool::PlayReverseAnimation()
{
	CaptureTransport();
	bIsPlaying = true;
	bIsPaused = false;
	PlayRate = -FMath::Abs(PlayRate);
	// Playback cannot advance past the end of the timeline, so restart from the opposite end.
	if (CurrentPlayTime <= UE_KINDA_SMALL_NUMBER)
	{
		CurrentPlayTime = GetAnimationLength();
	}
	ApplyTransport();
	LogTransportCommand(TEXT("PlayReverse"));
	NotifyChanged();
}

void UCharacterAnimationPreviewTool::PauseAnimation()
{
	CaptureTransport();
	bIsPaused = true;
	ApplyTransport();
	LogTransportCommand(TEXT("Pause"));
	NotifyChanged();
}

void UCharacterAnimationPreviewTool::StopAnimation()
{
	CaptureTransport();
	bIsPlaying = false;
	// Scrubbing sets bIsPlaying again, so without this, releasing a scrub after Stop would resume playback.
	bIsPaused = true;
	bIsScrubbing = false;
	CurrentPlayTime = PlayRate < 0.0f ? GetAnimationLength() : 0.0f;
	ApplyTransport();
	LogTransportCommand(TEXT("Stop"));
	NotifyChanged();
}

void UCharacterAnimationPreviewTool::BeginScrubbingAnimation()
{
	CaptureTransport();
	bIsPlaying = true;
	bIsScrubbing = true;
	ApplyTransport();
	LogTransportCommand(TEXT("BeginScrubbing"));
	NotifyChanged();
}

void UCharacterAnimationPreviewTool::ScrubAnimation(float InTimeSeconds)
{
	if (!ensureMsgf(FMath::IsFinite(InTimeSeconds), TEXT("Animation preview time must be finite.")))
	{
		return;
	}
	CaptureTransport();
	CurrentPlayTime = FMath::Clamp(InTimeSeconds, 0.0f, GetAnimationLength());
	ApplyTransport();
	NotifyChanged();
}

void UCharacterAnimationPreviewTool::EndScrubbingAnimation()
{
	CaptureTransport();
	bIsScrubbing = false;
	ApplyTransport();
	LogTransportCommand(TEXT("EndScrubbing"));
	NotifyChanged();
}

void UCharacterAnimationPreviewTool::SetAnimationPlayRate(float InNewPlayRate)
{
	if (!ensureMsgf(FMath::IsFinite(InNewPlayRate), TEXT("Animation preview play rate must be finite.")))
	{
		return;
	}
	CaptureTransport();
	// Direction is stored only in the sign of PlayRate, so a zero speed would lose it.
	const float Speed = FMath::Clamp(FMath::Abs(InNewPlayRate),
		UE::CharacterEditTools::AnimationPreview::Private::MinPlaybackSpeed,
		UE::CharacterEditTools::AnimationPreview::Private::MaxPlaybackSpeed);
	PlaybackSpeed = Speed;
	PlayRate = PlayRate < 0.0f ? -Speed : Speed;
	ApplyTransport();
	LogTransportCommand(TEXT("SetPlayRate"));
	NotifyChanged();
}

float UCharacterAnimationPreviewTool::GetAnimationLength() const
{
	return IsValid(PrimaryAnimation) ? PrimaryAnimation->GetPlayLength() : 0.0f;
}

float UCharacterAnimationPreviewTool::GetCurrentPlayTime() const
{
	const UCharacterAnimationPreviewAnimInstance* PreviewInstance = GetPreviewAnimInstance();
	return PreviewInstance ? PreviewInstance->GetCurrentPlayTime() : CurrentPlayTime;
}

bool UCharacterAnimationPreviewTool::IsPreviewAvailable() const
{
	return GetPreviewAnimInstance() != nullptr && IsValid(PrimaryAnimation);
}

int32 UCharacterAnimationPreviewTool::GetNumberOfKeys() const
{
	return IsValid(PrimaryAnimation) ? PrimaryAnimation->GetNumberOfSampledKeys() : 0;
}

ECharacterAnimationPreviewPlayState UCharacterAnimationPreviewTool::GetAnimationPlayState() const
{
	const UCharacterAnimationPreviewAnimInstance* PreviewInstance = GetPreviewAnimInstance();
	if (PreviewInstance ? PreviewInstance->bIsScrubbing : bIsScrubbing)
	{
		return ECharacterAnimationPreviewPlayState::Scrubbing;
	}
	if (!(PreviewInstance ? PreviewInstance->bIsAnimationPlaying : bIsPlaying))
	{
		return ECharacterAnimationPreviewPlayState::Stopped;
	}
	if (PreviewInstance ? PreviewInstance->bIsPaused : bIsPaused)
	{
		return ECharacterAnimationPreviewPlayState::Paused;
	}
	return (PreviewInstance ? PreviewInstance->PlayRate : PlayRate) < 0.0f
		? ECharacterAnimationPreviewPlayState::PlayingReverse
		: ECharacterAnimationPreviewPlayState::PlayingForward;
}

void UCharacterAnimationPreviewTool::ReconcileAfterUndo()
{
	// Only the details debug settings can be transacted. Never recreate resources or rewind live playback.
	if (bInitialized)
	{
		ApplyVisibility();
		ApplyDrivingMeshOffset();
	}
}

#if WITH_EDITOR
void UCharacterAnimationPreviewTool::PostEditUndo()
{
	// The state-tool base commits undo-restored edits to an asset. This tool has no persistent state,
	// so invoke UObject's undo handling directly and never notify a detached session's host.
	UObject::PostEditUndo();
	if (bInitialized)
	{
		ReconcileAfterUndo();
		NotifyChanged();
	}
}

void UCharacterAnimationPreviewTool::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	if (!bInitialized)
	{
		return;
	}

	// The details panel has already written the property; route it through the setter that applies it.
	// Member name, so editing a single component of the offset vector still matches.
	const FName PropertyName = PropertyChangedEvent.GetMemberPropertyName();
	if (PropertyName == GET_MEMBER_NAME_CHECKED(UCharacterAnimationPreviewTool, bShowDrivingMesh))
	{
		ApplyVisibility();
		NotifyChanged();
	}
	else if (PropertyName == GET_MEMBER_NAME_CHECKED(UCharacterAnimationPreviewTool, DrivingMeshOffset))
	{
		ApplyDrivingMeshOffset();
		NotifyChanged();
	}
	else if (PropertyName == GET_MEMBER_NAME_CHECKED(UCharacterAnimationPreviewTool, PrimaryAnimation)
		|| PropertyName == GET_MEMBER_NAME_CHECKED(UCharacterAnimationPreviewTool, SecondaryAnimation))
	{
		SetAnimation(PrimaryAnimation, SecondaryAnimation);
	}
	else if (PropertyName == GET_MEMBER_NAME_CHECKED(UCharacterAnimationPreviewTool, PlaybackSpeed))
	{
		SetAnimationPlayRate(PlaybackSpeed);
	}
	else if (PropertyName == GET_MEMBER_NAME_CHECKED(UCharacterAnimationPreviewTool, FaceRigMapperDefinition))
	{
		ApplyFaceRigMapperDefinition();
		NotifyChanged();
	}
}
#endif
