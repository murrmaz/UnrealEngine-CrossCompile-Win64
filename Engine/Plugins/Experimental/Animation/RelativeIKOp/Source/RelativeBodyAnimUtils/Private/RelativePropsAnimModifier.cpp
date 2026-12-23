// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RelativePropsAnimModifier.h"
#include "RelativeBodyBakeUtils.h"

#include "AnimPose.h"
#include "Animation/AnimSequence.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkeletalMeshSocket.h"
#include "Engine/StaticMesh.h"
#include "Logging/MessageLog.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "RelativeBodyAnimNotifies.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "StaticMeshEditorData.h"

#define LOCTEXT_NAMESPACE "RelativePropsAnimModifier"

FMeshDescription* FPropsInfo::GetMeshDescription(int32 LodIndex) const
{
	if (PropSkeletalMeshAsset)
	{
		return PropSkeletalMeshAsset->GetMeshDescription(LodIndex);
	}
	
	if (PropStaticMeshAsset)
	{
		return PropStaticMeshAsset->GetPartial<FStaticMeshEditorData>().GetMeshDescription(LodIndex);
	}
	
	return nullptr;
}

void URelativePropsAnimModifier::OnApply_Implementation(UAnimSequence* InAnimation)
{
	if (!InAnimation)
	{
		FMessageLog(RelativeBodyBakeLogName).Error(LOCTEXT("PropsBake.InvalidAnim", "Cannot create RelativePropsAnimNotify. Reason: Invalid Animation"));
		return;
	}
	if (!SkeletalMeshAsset)
	{
		FMessageLog(RelativeBodyBakeLogName).Error(LOCTEXT("PropsBake.InvalidSkelMesh", "Cannot create RelativePropsAnimNotify. Reason: Invalid SkeletalMeshComponent"));
		return;
	}
	if (!PropsNotifyClass || PropsNotifyClass == URelativeBodyAnimNotifyBase::StaticClass())
	{
		FMessageLog(RelativeBodyBakeLogName).Error(LOCTEXT("PropsBake.InvalidNotifyClass", "Cannot create RelativePropsAnimNotify. Reason: Must specify valid relative props notify subclass to create"));
		return;
	}
	if (!PhysicsAssetOverride)
	{
		FMessageLog(RelativeBodyBakeLogName).Warning(LOCTEXT("PropsBake.NoPhysAssetOverride", "RelativePropsAnimModifier: No physics asset override specified, using skeletal mesh physics asset!"));
	}

	UPhysicsAsset* PhysicsAsset = GetPhysicsAsset();
	if (!PhysicsAsset)
	{
		FMessageLog(RelativeBodyBakeLogName).Error(LOCTEXT("PropsBake.InvalidPhysAsset", "Cannot create RelativePropsAnimNotify. Reason: Must specify valid physics asset"));
		return;
	}

	FBakeData BakeData;
	FRelativeBodyBakeUtils::BuildBakeData(
		BakeData,
		SkeletalMeshAsset,
		PhysicsAsset,
		InAnimation,
		DomainBodyNames,
		ContactBodyNames,
		PropsData,
		{},
		{},
		{},
		bPropsFloorInfoBaking,
		false,
		false);

	// Translator emits nothing if every prop was invalid -- skip prop-notify writing only,
	// body data still needs to bake and write below (this modifier doubles as the main
	// body-data baker for older content, so no-prop-data is a normal, expected state).
	const bool bHasPropData = BakeData.AttributeGraph.Edges.Num() > BakeData.BodyEdgeCount;

	FBakeSampleData SampleData;
	FRelativeBodyBakeUtils::SampleFramePairVerts(SampleData, BakeData, SampleRate, ContactThreshold);

	if (NotifyClass && NotifyClass->IsChildOf(URelativeBodyBakeAnimNotify::StaticClass()))
	{
		FName TrackName("RelBody-<" + SkeletalMeshAsset->GetName() + ">");
		if (!UAnimationBlueprintLibrary::IsValidAnimNotifyTrackName(InAnimation, TrackName))
		{
			UAnimationBlueprintLibrary::AddAnimationNotifyTrack(InAnimation, TrackName, FLinearColor::MakeRandomColor());
			GeneratedNotifyTracks.Add(TrackName);
		}
		if (URelativeBodyBakeAnimNotify* BodyNotify = Cast<URelativeBodyBakeAnimNotify>(
			UAnimationBlueprintLibrary::AddAnimationNotifyEvent(InAnimation, TrackName, 0., NotifyClass)))
		{
			FRelativeBodyBakeUtils::WriteBodyNotify(BodyNotify, BakeData, SampleData);
		}
	}

	if (bHasPropData && PropsNotifyClass->IsChildOf(URelativePropsBakeAnimNotify::StaticClass()))
	{
		FName TrackName("RelProps-<" + SkeletalMeshAsset->GetName() + ">");
		if (!UAnimationBlueprintLibrary::IsValidAnimNotifyTrackName(InAnimation, TrackName))
		{
			UAnimationBlueprintLibrary::AddAnimationNotifyTrack(InAnimation, TrackName, FLinearColor::MakeRandomColor());
			GeneratedNotifyTracks.Add(TrackName);
		}
		if (URelativePropsBakeAnimNotify* PropsNotify = Cast<URelativePropsBakeAnimNotify>(
			UAnimationBlueprintLibrary::AddAnimationNotifyEvent(InAnimation, TrackName, 0., PropsNotifyClass)))
		{
			FRelativeBodyBakeUtils::WritePropsNotify(PropsNotify, BakeData, SampleData);
		}
	}
}

#undef LOCTEXT_NAMESPACE
