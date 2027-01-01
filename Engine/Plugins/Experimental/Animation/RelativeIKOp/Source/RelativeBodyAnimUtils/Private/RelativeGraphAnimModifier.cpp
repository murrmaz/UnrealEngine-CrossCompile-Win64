// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RelativeGraphAnimModifier.h"
#include "RelativeBodyAnimAttributes.h"
#include "RelativeBodyAnnotation.h"
#include "RelativeBodyAnnotationWriter.h"
#include "RelativeBodyBakeUtils.h"

#include "RelativeBodyAnimNotifies.h"
#include "Animation/AnimSequence.h"
#include "Engine/SkeletalMesh.h"
#include "SkeletalMeshEngineData.h"
#include "Logging/MessageLog.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "Animation/AnimData/AttributeIdentifier.h"

#define LOCTEXT_NAMESPACE "RelativeGraphAnimModifier"

namespace UE::RelativeBody::Private
{
	/**
	 * Removes the graph and frame attributes that bakes wrote before the annotation asset. The framework only removes them by reverting the bake that wrote
	 * them, which needs that bake's modifier instance to still be found on the sequence; this finds them by name and type so a re-bake never leaves both.
	 */
	static void RemoveAttributeAnnotations(UAnimSequence& Sequence)
	{
		TArray<FAnimationAttributeIdentifier> Identifiers;
		for (const FAnimatedBoneAttribute& Attribute : Sequence.GetDataModel()->GetAttributes())
		{
			const FAnimationAttributeIdentifier& Identifier = Attribute.Identifier;
			if ((Identifier.GetName() == FRelativeBodyGraphData::GetAttributeName() && Identifier.GetType() == FRelativeBodyGraphData::StaticStruct())
				|| (Identifier.GetName() == FRelativeBodyFrameData::GetAttributeName() && Identifier.GetType() == FRelativeBodyFrameData::StaticStruct()))
			{
				Identifiers.Add(Identifier);
			}
		}
		for (const FAnimationAttributeIdentifier& Identifier : Identifiers)
		{
			Sequence.GetController().RemoveAttribute(Identifier);
		}
	}
}

void URelativeGraphAnimModifier::OnApply_Implementation(UAnimSequence* InAnimation)
{
	if (!InAnimation)
	{
		FMessageLog(RelativeBodyBakeLogName).Error(LOCTEXT("GraphBake.InvalidAnim", "Cannot create RelativeGraphAnimNotify. Reason: Invalid Animation"));
		return;
	}
	if (!SkeletalMeshAsset)
	{
		FMessageLog(RelativeBodyBakeLogName).Error(LOCTEXT("GraphBake.InvalidSkelMesh", "Cannot create RelativeGraphAnimNotify. Reason: Invalid SkeletalMeshComponent"));
		return;
	}
	if (!PhysicsAssetOverride)
	{
		FMessageLog(RelativeBodyBakeLogName).Warning(LOCTEXT("GraphBake.NoPhysAssetOverride", "RelativeGraphAnimModifier: No physics asset override specified, using skeletal mesh physics asset!"));
	}

	UPhysicsAsset* PhysicsAsset = GetPhysicsAsset();
	if (!PhysicsAsset)
	{
		FMessageLog(RelativeBodyBakeLogName).Error(LOCTEXT("GraphBake.InvalidPhysAsset", "Cannot create RelativeGraphAnimNotify. Reason: Must specify valid physics asset"));
		return;
	}

	FBakeData BakeData;
	TArray<bool> NodeGlueToPropWhenContact;
	FRelativeBodyBakeUtils::BuildBakeData(BakeData,
		SkeletalMeshAsset,
		PhysicsAsset,
		InAnimation,
		TrackingBodyNames,
		EffectorBodyNames,
		PropsData,
		PropPropEdges,
		NodeNodeEdges,
		BodyFloorPelvisAnchors,
		bPropsFloorInfoBaking,
		bBodyFloorBaking,
		bEffectorFloorBaking,
		&NodeGlueToPropWhenContact);

	// Unlike the legacy props modifier, invalid props don't bail the whole bake -- they just mean
	// no prop-body edges got added; the body-body bake is unaffected and still worth writing.
	if (!PropsData.IsEmpty() && BakeData.AttributeGraph.Edges.Num() <= BakeData.BodyEdgeCount)
	{
		FMessageLog(RelativeBodyBakeLogName).Warning(LOCTEXT("GraphBake.PropsInvalid", "RelativeGraphAnimModifier: PropsData was configured but every prop failed to translate; no prop-body edges baked."));
	}

	const float LargeDistThresh = 500.0f;
	FBakeSampleData SampleData;
	FRelativeBodyBakeUtils::SampleFramePairVerts(SampleData, BakeData, SampleRate, LargeDistThresh);

	// Freeze contact points for props that opt in (GlueToPropWhenContact), before smoothing runs,
	// so smoothing refines an already-stable value instead of blending across contact-point jitter.
	FRelativeBodyBakeUtils::ApplyGlueToPropWhenContact(SampleData, BakeData.AttributeGraph, NodeGlueToPropWhenContact, ContactThreshold);

	FBakeSampleData SmoothedSampleData;
	FRelativeBodyBakeUtils::TemporalSmoothFrameSamples(SmoothedSampleData, SampleData, TemporalSmoothingRadius);
	if (SmoothedSampleData.PairSamples.IsEmpty())
	{
		return;
	}
	
	// TODO: Possibly set this to crc32, but maybe also just use passed-in montage data (avoids reset across internal sequences)
	// Make (stable) UID from anim seq path/name
	const uint32 SeqUID = (!MontagePath.IsEmpty()) ? GetTypeHash(MontagePath) : GetTypeHash(InAnimation->GetPathName());
	BakeData.AttributeGraph.UID = SeqUID;
	
	// Write anim attributes
	FName RootBoneName = SkeletalMeshAsset->GetRefSkeleton().GetBoneName(0);

	if (!bBakeOldGraphNotify)
	{
		// The graph and samples go to their own asset, which the sequence keeps loaded through its user data
		FRelativeBodyAnnotation Annotation;
		Annotation.Graph = BakeData.AttributeGraph;
		Annotation.SampleTimes = SmoothedSampleData.SampleTimes;
		for (const FRelativeBodyFrameData& Sample : SmoothedSampleData.PairSamples)
		{
			Annotation.SamplePairPoints.Append(Sample.LocalPairPts);
		}

		FAnimationAttributeIdentifier RefAttribId;
		FText Error;
		if (!UE::RelativeBody::WriteAnnotation(*InAnimation, MoveTemp(Annotation), RootBoneName, AnnotationAsset.LoadSynchronous(), RefAttribId, Error))
		{
			FMessageLog(RelativeBodyBakeLogName).Error(FText::Format(LOCTEXT("GraphBake.AnnotationFailed", "Cannot write the Relative IK annotation. Reason: {0}"), Error));
			return;
		}
		GeneratedAttributes.Add(RefAttribId);
		UE::RelativeBody::Private::RemoveAttributeAnnotations(*InAnimation);
	}
	else
	{
		// Write graph notify
		FName TrackName("RelGraph-<" + SkeletalMeshAsset->GetName() + ">");
		if (!UAnimationBlueprintLibrary::IsValidAnimNotifyTrackName(InAnimation, TrackName))
		{
			UAnimationBlueprintLibrary::AddAnimationNotifyTrack(InAnimation, TrackName, FLinearColor::MakeRandomColor());
		}
	
		// TODO: Move this to AssetUserData instead, slightly simplifies read and probably removes notify annoyance we don't need
		UAnimNotify* Notify = UAnimationBlueprintLibrary::AddAnimationNotifyEvent(InAnimation, TrackName, 0., URelativeGraphBakeAnimNotify::StaticClass());
		if (URelativeGraphBakeAnimNotify* GraphNotify = Cast<URelativeGraphBakeAnimNotify>(Notify))
		{
			FRelativeBodyBakeUtils::WriteGraphNotify(GraphNotify, BakeData, SmoothedSampleData);
		}
	}
}

void URelativeGraphAnimModifier::OnRevert_Implementation(UAnimSequence* InAnimation)
{
	// Remove graph notify
	if (IsValid(SkeletalMeshAsset))
	{
		// TODO: Remove once we think it's not necessary
		FName TrackName("RelGraph-<" + SkeletalMeshAsset->GetName() + ">");
		UAnimationBlueprintLibrary::RemoveAnimationNotifyTrack(InAnimation, TrackName);
	}
	
	// The sequence keeps its link to the annotation asset: a re-bake reverts first, and must find the asset again wherever it was moved to. Without the
	// attribute the ops do not read it
	// Remove generated attributes
	IAnimationDataModel* Model = InAnimation->GetDataModel();
	IAnimationDataController& Controller = InAnimation->GetController();
	for (const FAnimationAttributeIdentifier& AttribId : GeneratedAttributes)
	{
		if (Model->FindAttribute(AttribId))
		{
			Controller.RemoveAttribute(AttribId);
		}
	}
	
	GeneratedAttributes.Reset();
}

UPhysicsAsset* URelativeGraphAnimModifier::GetPhysicsAsset() const
{
	if (PhysicsAssetOverride)
		return PhysicsAssetOverride;
	if (SkeletalMeshAsset)
		return SkeletalMeshAsset->GetPartial<FSkeletalMeshEngineData>().GetPhysicsAsset();
	return nullptr;
}

#undef LOCTEXT_NAMESPACE
