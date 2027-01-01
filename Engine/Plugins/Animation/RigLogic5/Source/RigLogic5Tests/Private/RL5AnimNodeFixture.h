// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "AnimNode_RL5.h"
#include "DNA3Asset.h"
#include "DNA3AssetUserData.h"
#include "DNA3Image.h"
#include "RL5AnimInstance.h"
#include "RL5AuthoredRig.h"
#include "RL5Module.h"
#include "RL5RigInstance.h"
#include "RL5RigLogic.h"
#include "RL5SharedRig.h"
#include "RL5SharedRigsTestSeam.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Animation/AnimCurveElementFlags.h"
#include "Animation/AnimCurveTypes.h"
#include "Animation/AnimInstance.h"
#include "Animation/AnimInstanceProxy.h"
#include "Animation/AnimNodeBase.h"
#include "Animation/AttributesRuntime.h"
#include "Animation/Skeleton.h"
#include "Animation/SkeletalMeshActor.h"
#include "Async/Async.h"
#include "BoneIndices.h"
#include "Components/PrimitiveComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Containers/ArrayView.h"
#include "Engine/Engine.h"
#include "Engine/EngineBaseTypes.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HAL/CriticalSection.h"
#include "HAL/Event.h"
#include "HAL/PlatformTLS.h"
#include "Logging/LogVerbosity.h"
#include "Logging/StructuredLog.h"
#include "Misc/AutomationTest.h"
#include "Misc/FeedbackContext.h"
#include "Misc/Optional.h"
#include "Misc/OutputDevice.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/ScopeLock.h"
#include "Misc/StringBuilder.h"
#include "PrimitiveSceneInfoData.h"
#include "ReferenceSkeleton.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkeletalMeshEngineData.h"
#include "Templates/Casts.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/WeakObjectPtrTemplates.h"

#include <atomic>

#include <n2io/PersistentId.h>
#include <pma/ScopedPtr.h>
#include <riglogic5/riglogic/RigInstance.h>
#include <riglogic5/riglogic/RigLogic.h>

namespace UE::RL5Module::Tests
{
	inline bool SameBits(const TArray<FTransform>& A, const TArray<FTransform>& B)
	{
		if (A.Num() != B.Num())
		{
			return false;
		}
		for (int32 Bone = 0; Bone < A.Num(); ++Bone)
		{
			if (A[Bone].GetTranslation() != B[Bone].GetTranslation() || A[Bone].GetRotation() != B[Bone].GetRotation() || A[Bone].GetScale3D() != B[Bone].GetScale3D())
			{
				return false;
			}
		}
		return true;
	}

	// A whole image's rig made and taken ahead of any node, by the call a caller with no claim makes, and Mesh's
	// mapping on it published by the frame ends behind: a node on Mesh then binds at its first bind, as it does
	// behind the frame's end that takes the rig its claim named Mesh ahead of.
	inline void TakeRigAhead(FAutomationTestBase& Test, UDNA3Asset& Asset, const USkeletalMesh& Mesh)
	{
		const TSharedPtr<const FDNA3Image> Image = Asset.GetImage();
		URL5SharedRigs* SharedRigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
		if (Image.IsValid() && !Image->IsStreamed() && SharedRigs != nullptr)
		{
			if (const TSharedPtr<FRL5SharedRig> Shared = FRL5SharedRigsTestSeam::TakeRig(*SharedRigs, Asset).Rig)
			{
				PublishedMappingOf(Test, *Shared, Asset, Mesh, ERL5NameCheck::Compare);
			}
		}
	}

	// A skeletal mesh component carrying the authored rig and running an anim instance of a class that
	// holds the RigLogic 5 node, evaluated through the component's own animation processing. The mesh is
	// transient and holds no render data, so the component is not registered and its required bones are
	// set here.
	struct FAnimNodeFixture
	{
		bool Build(FAutomationTestBase& Test, bool bAttachAsset, UClass* AnimClass = URL5AnimInstance::StaticClass())
		{
			if (!BuildMesh(Test, bAttachAsset))
			{
				return false;
			}
			BuildComponent(AnimClass);
			return true;
		}

		// The skeleton, the mesh and the asset alone, for an anim class that is made from the skeleton; the rig of NumLODs LODs,
		// its objects stored at the unit LOD.
		bool BuildMesh(FAutomationTestBase& Test, bool bAttachAsset, uint32 NumLODs = 1u, uint32 LOD = 0u)
		{
			Rig = AuthorRig(Test, NumLODs, nullptr, LOD);
			if (!Rig.Image.IsValid())
			{
				return false;
			}
			const TCHAR* const Unprefixed[] = {TEXT("")};
			BuildSkeletalMesh(Unprefixed);
			return BuildAsset(Test, Rig.Image, n2io::PersistentId(), bAttachAsset);
		}

		// The skeleton and the mesh of the rigs AuthorRigFragment names behind InPrefixes, rig by rig: a rig's
		// joints are its bones, the root of a rig past the first a child of the first bone, and a rig's
		// (mesh, blend shape channel) pairs, then MoreMorphTargets, the mesh's morph targets.
		void BuildSkeletalMesh(TConstArrayView<const TCHAR*> InPrefixes, TConstArrayView<FName> MoreMorphTargets = TConstArrayView<FName>())
		{
			Prefixes.Reset();
			Skeleton.Reset(NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient));
			{
				FReferenceSkeletonModifier Modifier(Skeleton.Get());
				for (const TCHAR* Prefix : InPrefixes)
				{
					const int32 FirstBone = Prefixes.Num() * FAuthoredRig::NumJoints;
					for (int32 Index = 0; Index < FAuthoredRig::NumJoints; ++Index)
					{
						const FAuthoredRig::FJoint& Joint = FAuthoredRig::Joints()[Index];
						const FName Name(*(FString(Prefix) + Joint.Name));
						const int32 Parent = Index != 0 ? FirstBone + Joint.Parent : (FirstBone != 0 ? 0 : INDEX_NONE);
						Modifier.Add(FMeshBoneInfo(Name, Name.ToString(), Parent), FTransform(FQuat(Joint.MeshRotation), FVector(Joint.MeshTranslation), FVector(Joint.Scale)));
					}
					Prefixes.Add(Prefix);
				}
			}

			Mesh.Reset(NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient));
			Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton.Get());
			Mesh->SetRefSkeleton(Skeleton->GetReferenceSkeleton());
			// Empty morph targets, kept: only their names matter to the mapping.
			TArray<FName> MorphTargetNames(Mesh->GetMorphTargetNames());
			for (const FString& Prefix : Prefixes)
			{
				for (int32 Channel = 0; Channel < FAuthoredRig::NumControls; ++Channel)
				{
					MorphTargetNames.Add(FAuthoredRig::MorphTargetCurve(Prefix, Channel));
				}
			}
			for (const FName Curve : MoreMorphTargets)
			{
				MorphTargetNames.Add(Curve);
			}
			Mesh->SetMorphTargetNames(MoveTemp(MorphTargetNames));
		}

		// The asset of Image under Composition, or under none, attached to the mesh where asked.
		bool BuildAsset(FAutomationTestBase& Test, const TSharedPtr<FDNA3Image>& Image, n2io::PersistentId Composition, bool bAttachAsset)
		{
			Asset.Reset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
			if (!Image.IsValid() || !Asset->Import(Image.ToSharedRef(), Composition))
			{
				Test.AddError(TEXT("the asset refuses the authored image"));
				return false;
			}
			if (bAttachAsset)
			{
				AttachAsset(Test, Asset.Get());
			}
			return true;
		}

		// InAsset as the DNA3 asset the mesh carries, its rig taken ahead where its image is whole.
		void AttachAsset(FAutomationTestBase& Test, UDNA3Asset* InAsset)
		{
			UDNA3AssetUserData* UserData = NewObject<UDNA3AssetUserData>(Mesh.Get(), NAME_None, RF_Transient);
			UserData->DNA3Asset = InAsset;
			Mesh->AddAssetUserData(UserData);
			if (InAsset != nullptr)
			{
				TakeRigAhead(Test, *InAsset, *Mesh);
			}
		}

		// MeshLOD: the component's LOD from its anim instance's initialization on, which its nodes' first bind reads. Owner,
		// where given, owns the component as an actor owns its components, unregistered all the same.
		void BuildComponent(UClass* AnimClass, int32 MeshLOD = 0, AActor* Owner = nullptr)
		{
			Component.Reset(NewObject<USkeletalMeshComponent>(Owner != nullptr ? static_cast<UObject*>(Owner) : GetTransientPackage(), NAME_None, RF_Transient));
			Component->SetSkinnedAssetAndUpdate(Mesh.Get(), true);
			Component->SetPredictedLODLevel(MeshLOD);
			const int32 NumBones = Mesh->GetRefSkeleton().GetNum();
			for (int32 Bone = 0; Bone < NumBones; ++Bone)
			{
				Component->RequiredBones.Add(static_cast<FBoneIndexType>(Bone));
				Component->FillComponentSpaceTransformsRequiredBones.Add(static_cast<FBoneIndexType>(Bone));
			}
			AnimInstance.Reset(NewObject<UAnimInstance>(Component.Get(), AnimClass, NAME_None, RF_Transient));
			Component->AnimScriptInstance = AnimInstance.Get();
			AnimInstance->InitializeAnimation();

			ComponentSpace.SetNum(NumBones);
			BoneSpace = Mesh->GetRefSkeleton().GetRefBonePose();
		}

		// The component at a mesh LOD, its required bones made again as a component makes them where its LOD
		// changes: the next update has the nodes cache their bones.
		void SetMeshLOD(int32 MeshLOD)
		{
			Component->SetPredictedLODLevel(MeshLOD);
			AnimInstance->RecalcRequiredBones();
		}

		// The native host's controls: ControlValues holds those of each rig the mesh was built of, in turn.
		void SetControls(TConstArrayView<float> ControlValues)
		{
			for (int32 Control = 0; Control < ControlValues.Num(); ++Control)
			{
				Native()->SetControl(FAuthoredRig::ControlCurve(Prefixes[Control / FAuthoredRig::NumControls], Control % FAuthoredRig::NumControls), ControlValues[Control]);
			}
		}

		// One frame: the binds of the frame end ahead of it, the anim instance's update, then the component's evaluation into
		// BoneSpace and Curves.
		void Tick()
		{
			FRL5SharedRigsTestSeam::BindAtFrameEnd();
			AnimInstance->UpdateAnimation(1.0f / 30.0f, false);
			Evaluate();
		}

		// One frame updated and not evaluated: the binds of the frame end ahead of it, the anim instance's update, then the
		// component's animation processing with no evaluation, which runs the graph's update the engine defers to it, as it
		// runs it for a component ticked and not rendered.
		void Update()
		{
			FRL5SharedRigsTestSeam::BindAtFrameEnd();
			AnimInstance->UpdateAnimation(1.0f / 30.0f, false);
			FVector RootBoneTranslation;
			UE::Anim::FMeshAttributeContainer Attributes;
			Component->PerformAnimationProcessing(Mesh.Get(), AnimInstance.Get(), false, false, ComponentSpace, BoneSpace, RootBoneTranslation, Curves, Attributes);
		}

		// The component's evaluation alone, on the calling thread, behind the graph's update an UpdateAnimation left to it:
		// the engine defers that update to the component's animation processing where the instance may update in parallel.
		void Evaluate()
		{
			FVector RootBoneTranslation;
			UE::Anim::FMeshAttributeContainer Attributes;
			Component->PerformAnimationProcessing(Mesh.Get(), AnimInstance.Get(), true, false, ComponentSpace, BoneSpace, RootBoneTranslation, Curves, Attributes);
		}

		// The anim instance of the native host.
		URL5AnimInstance* Native() const
		{
			return CastChecked<URL5AnimInstance>(AnimInstance.Get());
		}

		const UE::Anim::FCurveElement* FindCurve(FName Name) const
		{
			const UE::Anim::FCurveElement* Found = nullptr;
			Curves.ForEachElement([&Found, Name](const UE::Anim::FCurveElement& Element)
			{
				if (Element.Name == Name)
				{
					Found = &Element;
				}
			});
			return Found;
		}

		// What a rig computes for the rigs the mesh was built of, composed here and not by the mapping. Per
		// rig: every joint's bone-space transform as the component hands it out - the reference pose, the
		// attributes the rig writes replaced by the neutral composed with the rig's delta, the rotation
		// normalized as the component normalizes every evaluated pose - the blend shape weights and the
		// animated map; and what a LOD makes of them: bEvaluated, whether it evaluates the rig's objects -
		// where not, the rig's bones are the reference pose's and its animated map curve is not written -
		// and bMeshActive, whether the rig's mesh is active at it - where not, none of its morph target
		// curves is written.
		struct FExpected
		{
			struct FRig
			{
				FTransform Joints[FAuthoredRig::NumJoints];
				float Channels[FAuthoredRig::NumControls];
				float AnimatedMap;
				bool bEvaluated = true;
				bool bMeshActive = true;
			};

			TArray<FRig> Rigs;
		};

		// Of the asset's shared rig at LOD 0, for the control values of the rig BuildMesh authors.
		bool Expect(FAutomationTestBase& Test, TConstArrayView<float> ControlValues, FExpected& OutExpected) const
		{
			URL5SharedRigs* SharedRigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
			const TSharedPtr<FRL5SharedRig> Shared = SharedRigs != nullptr ? FRL5SharedRigsTestSeam::TakeRig(*SharedRigs, *Asset).Rig : nullptr;
			if (!Shared.IsValid())
			{
				Test.AddError(TEXT("the authored rig has no shared rig"));
				return false;
			}
			return Expect(Test, Shared->GetRigLogic().GetLibraryRig(), 0u, TConstArrayView<FAuthoredRig>(&Rig, 1), ControlValues, OutExpected);
		}

		// Of one lane of Library at LOD, staged as the node stages it from the mesh's reference pose. Rigs are
		// the rigs the mesh was built of, in their order, and ControlValues holds each rig's in turn.
		bool Expect(FAutomationTestBase& Test, const rl5::RigLogic& Library, uint32 LOD, TConstArrayView<FAuthoredRig> Rigs, TConstArrayView<float> ControlValues, FExpected& OutExpected) const
		{
			const pma::ScopedPtr<rl5::RigInstance> Instance{rl5::RigInstance::create(Library, 1u, 1u, FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch))};
			const TArray<FTransform>& ReferencePose = Mesh->GetRefSkeleton().GetRefBonePose();
			bool bSet = Instance && Rigs.Num() == Prefixes.Num() && ControlValues.Num() == Rigs.Num() * FAuthoredRig::NumControls && static_cast<bool>(Instance->setLOD(0u, LOD));
			for (int32 Index = 0; bSet && Index < Rigs.Num(); ++Index)
			{
				for (int32 Control = 0; Control < FAuthoredRig::NumControls; ++Control)
				{
					bSet = bSet && static_cast<bool>(Instance->setControl(0u, Rigs[Index].ControlIds[Control], ControlValues[Index * FAuthoredRig::NumControls + Control]));
				}
				// The joint the twist reads, set as the node sets it from its source pose.
				const FAuthoredRig::FJoint& Driver = FAuthoredRig::Joints()[FAuthoredRig::DriverJoint];
				const FQuat DriverDelta = FQuat(Driver.Rotation.X, Driver.Rotation.Y, Driver.Rotation.Z, Driver.Rotation.W).Inverse() * ReferencePose[Index * FAuthoredRig::NumJoints + FAuthoredRig::DriverJoint].GetRotation();
				bSet = bSet && static_cast<bool>(Instance->setTransform(0u, Rigs[Index].JointIds[FAuthoredRig::DriverJoint],
					rl5::fquat{static_cast<float>(DriverDelta.X), static_cast<float>(DriverDelta.Y), static_cast<float>(DriverDelta.Z), static_cast<float>(DriverDelta.W)}));
			}
			if (!bSet)
			{
				Test.AddError(TEXT("the rig refuses the LOD or the control values"));
				return false;
			}
			Library.evaluate(Instance.get());

			const pma::ScopedPtr<rl5::Binding> Binding = pma::makeScoped<rl5::Binding>(FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch));
			const rl5::ConstArrayView<float> Neutral = Library.values(rl5::AddressSpace::Transform);
			const rl5::RigInstance& Outputs = *Instance;
			const rl5::ConstArrayView<float> Delta = Outputs.values(rl5::AddressSpace::Transform);
			const uint32 LaneStride = Outputs.laneStride();
			const auto ValueOf = [&](rl5::AddressSpace AddressSpace, n2io::PersistentId Id, float& OutValue)
			{
				if (!Library.bind(Binding.get(), AddressSpace, rl5::ConstArrayView<n2io::PersistentId>(&Id, 1)) || Binding->slots().size() != 1)
				{
					Test.AddError(TEXT("an output of the authored rig does not bind"));
					return false;
				}
				OutValue = Outputs.values(AddressSpace)[rl5::address(Binding->slots()[0], 0, LaneStride)];
				return true;
			};
			OutExpected.Rigs.Reset();
			OutExpected.Rigs.SetNum(Rigs.Num());
			bool bRead = true;
			for (int32 Index = 0; Index < Rigs.Num(); ++Index)
			{
				FExpected::FRig& Expected = OutExpected.Rigs[Index];
				for (int32 Joint = 0; Joint < FAuthoredRig::NumJoints; ++Joint)
				{
					const n2io::PersistentId Id = Rigs[Index].JointIds[Joint];
					const n2io::PersistentId Ids[10] = {Id, Id, Id, Id, Id, Id, Id, Id, Id, Id};
					if (!Library.bind(Binding.get(), rl5::AddressSpace::Transform, rl5::ConstArrayView<n2io::PersistentId>(Ids, 10), rl5::ConstArrayView<rl5::JointAttribute>(UE::RL5Module::JointAttributes, FRL5JointMapping::NumAttributes)))
					{
						Test.AddError(TEXT("a joint of the authored rig does not bind"));
						return false;
					}
					// Sums in single precision and the product in double, as the node composes.
					float N[10];
					float D[10];
					for (int32 Attribute = 0; Attribute < 10; ++Attribute)
					{
						const rl5::Slot Slot = Binding->slots()[Attribute];
						N[Attribute] = Neutral[Slot];
						D[Attribute] = Delta[rl5::address(Slot, 0, LaneStride)];
					}
					const uint16 Written = FAuthoredRig::Joints()[Joint].Written;
					FTransform& Transform = Expected.Joints[Joint];
					Transform = ReferencePose[Index * FAuthoredRig::NumJoints + Joint];
					FVector Translation = Transform.GetTranslation();
					FVector Scale = Transform.GetScale3D();
					for (int32 Axis = 0; Axis < 3; ++Axis)
					{
						if ((Written & (1 << Axis)) != 0)
						{
							Translation[Axis] = N[Axis] + D[Axis];
						}
						if ((Written & (0x080 << Axis)) != 0)
						{
							Scale[Axis] = N[7 + Axis] + D[7 + Axis];
						}
					}
					Transform.SetTranslation(Translation);
					Transform.SetScale3D(Scale);
					if ((Written & 0x078) != 0)
					{
						Transform.SetRotation(FQuat(N[3], N[4], N[5], N[6]) * FQuat(D[3], D[4], D[5], D[6]));
					}
					Transform.NormalizeRotation();
				}
				for (int32 Channel = 0; Channel < FAuthoredRig::NumControls; ++Channel)
				{
					bRead = bRead && ValueOf(rl5::AddressSpace::BlendShapeWeight, Rigs[Index].ChannelIds[Channel], Expected.Channels[Channel]);
				}
				bRead = bRead && ValueOf(rl5::AddressSpace::AnimatedMap, Rigs[Index].AnimatedMapId, Expected.AnimatedMap);
			}
			return bRead;
		}

		// Every bone and every rig curve the component holds against the expected values, bit for bit.
		void TestIsExpected(FAutomationTestBase& Test, const TCHAR* What, const FExpected& Expected) const
		{
			const TArray<FTransform>& ReferencePose = Mesh->GetRefSkeleton().GetRefBonePose();
			if (!Test.TestEqual(FString::Printf(TEXT("%s: the rigs expected are the rigs the mesh was built of"), What), Expected.Rigs.Num(), Prefixes.Num()))
			{
				return;
			}
			for (int32 Index = 0; Index < Expected.Rigs.Num(); ++Index)
			{
				const FExpected::FRig& Of = Expected.Rigs[Index];
				for (int32 Joint = 0; Joint < FAuthoredRig::NumJoints; ++Joint)
				{
					const int32 Bone = Index * FAuthoredRig::NumJoints + Joint;
					FTransform Wanted = Of.Joints[Joint];
					if (!Of.bEvaluated)
					{
						Wanted = ReferencePose[Bone];
						Wanted.NormalizeRotation();
					}
					const FTransform& Actual = BoneSpace[Bone];
					Test.TestTrue(FString::Printf(TEXT("%s: joint %d of rig %d has the rig's translation"), What, Joint, Index), Actual.GetTranslation() == Wanted.GetTranslation());
					Test.TestTrue(FString::Printf(TEXT("%s: joint %d of rig %d has the rig's rotation"), What, Joint, Index), Actual.GetRotation() == Wanted.GetRotation());
					Test.TestTrue(FString::Printf(TEXT("%s: joint %d of rig %d has the rig's scale"), What, Joint, Index), Actual.GetScale3D() == Wanted.GetScale3D());
				}
				for (int32 Channel = 0; Channel < FAuthoredRig::NumControls; ++Channel)
				{
					const UE::Anim::FCurveElement* Curve = FindCurve(FAuthoredRig::MorphTargetCurve(Prefixes[Index], Channel));
					if (!Of.bMeshActive)
					{
						Test.TestTrue(FString::Printf(TEXT("%s: morph target curve %d of rig %d, its mesh not active, is not written"), What, Channel, Index), Curve == nullptr);
						continue;
					}
					Test.TestTrue(FString::Printf(TEXT("%s: morph target curve %d of rig %d is written as a morph target curve"), What, Channel, Index),
						Curve != nullptr && EnumHasAnyFlags(Curve->Flags, UE::Anim::ECurveElementFlags::MorphTarget));
					Test.TestTrue(FString::Printf(TEXT("%s: morph target curve %d of rig %d has the rig's weight"), What, Channel, Index), Curve != nullptr && Curve->Value == Of.Channels[Channel]);
				}
				const UE::Anim::FCurveElement* Curve = FindCurve(FAuthoredRig::AnimatedMapCurve(Prefixes[Index]));
				if (!Of.bEvaluated)
				{
					Test.TestTrue(FString::Printf(TEXT("%s: the animated map curve of rig %d, not evaluated, is not written"), What, Index), Curve == nullptr);
					continue;
				}
				Test.TestTrue(FString::Printf(TEXT("%s: the animated map curve of rig %d is written as a material curve"), What, Index),
					Curve != nullptr && EnumHasAnyFlags(Curve->Flags, UE::Anim::ECurveElementFlags::Material));
				Test.TestTrue(FString::Printf(TEXT("%s: the animated map curve of rig %d has the rig's value"), What, Index), Curve != nullptr && Curve->Value == Of.AnimatedMap);
			}
		}

		// Whether the component holds Other's bone-space pose, each bone's translation, rotation and scale bit for bit, and
		// Other's curves, each curve's value bit for bit and its flags, no curve more or fewer; and how many curves it holds.
		// The parts are compared by value: an FTransform's registers carry a lane that is no part of the pose.
		bool HoldsThePoseAndCurvesOf(const FAnimNodeFixture& Other, int32& OutNumCurves) const
		{
			bool bSame = BoneSpace.Num() == Other.BoneSpace.Num() && BoneSpace.Num() > 0;
			for (int32 Bone = 0; bSame && Bone < BoneSpace.Num(); ++Bone)
			{
				const FVector Translation = BoneSpace[Bone].GetTranslation();
				const FVector OtherTranslation = Other.BoneSpace[Bone].GetTranslation();
				const FQuat Rotation = BoneSpace[Bone].GetRotation();
				const FQuat OtherRotation = Other.BoneSpace[Bone].GetRotation();
				const FVector Scale = BoneSpace[Bone].GetScale3D();
				const FVector OtherScale = Other.BoneSpace[Bone].GetScale3D();
				bSame = FMemory::Memcmp(&Translation, &OtherTranslation, sizeof(FVector)) == 0 && FMemory::Memcmp(&Rotation, &OtherRotation, sizeof(FQuat)) == 0
					&& FMemory::Memcmp(&Scale, &OtherScale, sizeof(FVector)) == 0;
			}
			OutNumCurves = 0;
			Curves.ForEachElement([&Other, &bSame, &OutNumCurves](const UE::Anim::FCurveElement& Element)
			{
				const UE::Anim::FCurveElement* OfOther = Other.FindCurve(Element.Name);
				bSame &= OfOther != nullptr && FMemory::Memcmp(&OfOther->Value, &Element.Value, sizeof(Element.Value)) == 0 && OfOther->Flags == Element.Flags;
				++OutNumCurves;
			});
			int32 NumOtherCurves = 0;
			Other.Curves.ForEachElement([&NumOtherCurves](const UE::Anim::FCurveElement&) { ++NumOtherCurves; });
			return bSame && OutNumCurves == NumOtherCurves;
		}

		// The rig BuildMesh authors.
		FAuthoredRig Rig;
		// Of the rigs the mesh was built of.
		TArray<FString> Prefixes;
		TStrongObjectPtr<USkeleton> Skeleton;
		TStrongObjectPtr<USkeletalMesh> Mesh;
		TStrongObjectPtr<UDNA3Asset> Asset;
		TStrongObjectPtr<USkeletalMeshComponent> Component;
		TStrongObjectPtr<UAnimInstance> AnimInstance;
		TArray<FTransform> ComponentSpace;
		TArray<FTransform> BoneSpace;
		FBlendedHeapCurve Curves;
	};

	// The proxy's own initialization and required-bones pass, without a registered component or a world.
	struct FTestAnimInstanceProxy : public FAnimInstanceProxy
	{
		using FAnimInstanceProxy::FAnimInstanceProxy;
		using FAnimInstanceProxy::Initialize;
		using FAnimInstanceProxy::RecalcRequiredBones;
		using FAnimInstanceProxy::InitializeObjects;
		using FAnimInstanceProxy::ClearObjects;
	};

	// A node's source: one pose, in compact pose order, and the control curves.
	struct FPoseAndCurves : public FAnimNode_Base
	{
		virtual void Evaluate_AnyThread(FPoseContext& Output) override
		{
			Output.ResetToRefPose();
			if (Pose.Num() == Output.Pose.GetNumBones())
			{
				for (const FCompactPoseBoneIndex Bone : Output.Pose.ForEachBoneIndex())
				{
					Output.Pose[Bone] = Pose[Bone.GetInt()];
				}
			}
			for (const TPair<FName, float>& Curve : Curves)
			{
				Output.Curve.Set(Curve.Key, Curve.Value);
			}
		}

		TArray<FTransform> Pose;
		TArray<TPair<FName, float>> Curves;
	};

	// The proxy and the node of the native host: an anim instance hands its proxy to its own class alone.
	struct FNativeHost : public URL5AnimInstance
	{
		static FRL5AnimInstanceProxy& ProxyOf(URL5AnimInstance& Instance)
		{
			FRL5AnimInstanceProxy& (UAnimInstance::*Proxy)() = &FNativeHost::GetProxyOnGameThread<FRL5AnimInstanceProxy>;
			return (Instance.*Proxy)();
		}

		static FAnimNode_RL5& NodeOf(URL5AnimInstance& Instance)
		{
			return ProxyOf(Instance).Node;
		}
	};

	// Holds the first evaluation that reaches it off the game thread, once armed, on the thread running it, until Release
	// or HoldMilliseconds: OnHeld, the test's, runs on the game thread, handed there by the held thread, and releases it.
	// The task that hands it holds the gate, so a hold that ran out leaves nothing dangling.
	class FEvaluationGate : public TSharedFromThis<FEvaluationGate>
	{
	public:
		static constexpr uint32 HoldMilliseconds = 30000;

		// Game thread, no evaluation of the component in flight.
		void Arm(TUniqueFunction<void()>&& InOnHeld)
		{
			OnHeld = MoveTemp(InOnHeld);
			bArmed = true;
		}

		// The evaluating thread. On the game thread it holds nothing: nothing would release it.
		void HoldHere()
		{
			if (IsInGameThread())
			{
				bReachedOnTheGameThread = true;
				return;
			}
			bReachedOnAWorker = true;
			bool bWasArmed = true;
			if (!bArmed.compare_exchange_strong(bWasArmed, false))
			{
				return;
			}
			bHolding = true;
			AsyncTask(ENamedThreads::GameThread, [Gate = AsShared()]()
			{
				Gate->RunOnHeld();
			});
			bReleasedInTime = Released->Wait(HoldMilliseconds);
			bHolding = false;
		}

		void Release()
		{
			Released->Trigger();
		}

		std::atomic<bool> bReachedOnAWorker{false};
		std::atomic<bool> bReachedOnTheGameThread{false};
		// Whether OnHeld ran while the evaluation was held; false where it ran behind a hold that ran out.
		std::atomic<bool> bOnHeldRanInTheHold{false};
		std::atomic<bool> bReleasedInTime{false};

	private:
		void RunOnHeld()
		{
			bOnHeldRanInTheHold = bHolding.load();
			TUniqueFunction<void()> Run = MoveTemp(OnHeld);
			if (bOnHeldRanInTheHold && Run)
			{
				Run();
			}
			Release();
		}

		TUniqueFunction<void()> OnHeld;
		std::atomic<bool> bArmed{false};
		std::atomic<bool> bHolding{false};
		FEventRef Released{EEventMode::ManualReset};
	};

	// The native host's source in a world: the reference pose, and the gate every evaluation passes. Its update records
	// the thread it ran on and whether Node was bound then: the node updates its source ahead of its own let-go.
	struct FGatedSource : public FAnimNode_Base
	{
		virtual void Update_AnyThread(const FAnimationUpdateContext& Context) override
		{
			bUpdatedOnTheGameThread = IsInGameThread();
			bNodeBoundAtTheUpdate = Node != nullptr && Node->IsBound();
		}

		virtual void Evaluate_AnyThread(FPoseContext& Output) override
		{
			Output.ResetToRefPose();
			Gate->HoldHere();
		}

		const TSharedRef<FEvaluationGate> Gate = MakeShared<FEvaluationGate>();
		const FAnimNode_RL5* Node = nullptr;
		std::atomic<bool> bUpdatedOnTheGameThread{false};
		std::atomic<bool> bNodeBoundAtTheUpdate{false};
	};

	// A component as one a render measures for the scope: it holds a mesh object. The pointer is a stand-in at an address
	// that faults where it is read through; the anim instance's initialization and update, and the node's look, compare
	// it with null alone, so a LOD stays measured where a component with no mesh object, on a host that cannot render,
	// would be real at once.
	class FMeshObjectStandIn
	{
	public:
		explicit FMeshObjectStandIn(USkinnedMeshComponent& InComponent)
			: Component(InComponent)
		{
			Component.MeshObject = reinterpret_cast<FSkeletalMeshObject*>(static_cast<UPTRINT>(16));
		}

		~FMeshObjectStandIn()
		{
			Component.MeshObject = nullptr;
		}

		FMeshObjectStandIn(const FMeshObjectStandIn&) = delete;
		FMeshObjectStandIn& operator=(const FMeshObjectStandIn&) = delete;

	private:
		USkinnedMeshComponent& Component;
	};

	// Render data of NumLODs LODs, each requiring every bone and holding no buffers, made once a mesh: a transient mesh
	// holds none of its own.
	inline void MakeRenderData(USkeletalMesh& Mesh, int32 NumLODs)
	{
		if (Mesh.GetResourceForRendering() != nullptr)
		{
			return;
		}
		Mesh.AllocateResourceForRendering();
		const int32 NumBones = Mesh.GetRefSkeleton().GetNum();
		for (int32 Each = 0; Each < NumLODs; ++Each)
		{
			FSkeletalMeshLODRenderData* LOD = new FSkeletalMeshLODRenderData();
			for (int32 Bone = 0; Bone < NumBones; ++Bone)
			{
				LOD->RequiredBones.Add(static_cast<FBoneIndexType>(Bone));
				LOD->ActiveBoneIndices.Add(static_cast<FBoneIndexType>(Bone));
			}
			Mesh.GetResourceForRendering()->LODRenderData.Add(LOD);
			Mesh.AddLODInfo();
		}
	}

	// A draw of Component as the renderer records it: its render time moved one second past the last, and its on-screen
	// render time to the same where bOnScreen.
	inline void RecordDraw(UPrimitiveComponent& Component, bool bOnScreen = true)
	{
		Component.GetSceneData().SetLastRenderTime(Component.GetSceneData().GetLastRenderTime() + 1.0f, bOnScreen);
	}

	// A transient game world the test makes and destroys, as the engine's automation tests of components make theirs: one
	// skeletal mesh actor whose component, registered, begun play and hidden, runs the native host on a mesh, its mesh LOD
	// 0 made real by a forced LOD, ticked by Tick with a fixed delta under the engine's parallel evaluation, Source its
	// node's source. Its end destroys the world and collects it, and leaves GWorld as it found it. A mesh it is given is
	// given render data of two LODs, each requiring every bone and holding no buffers: the engine refreshes a registered
	// component's required bones from them, and a forced LOD clamps to the LODs they declare.
	class FWorldFixture
	{
	public:
		static constexpr float DeltaSeconds = 1.0f / 30.0f;

		FWorldFixture() = default;
		FWorldFixture(const FWorldFixture&) = delete;
		FWorldFixture& operator=(const FWorldFixture&) = delete;

		~FWorldFixture()
		{
			if (World != nullptr)
			{
				GEngine->DestroyWorldContext(World);
				World->DestroyWorld(false);
				World = nullptr;
				CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
			}
			if (GWorld.GetReference() != PreviousWorld)
			{
				GWorld = PreviousWorld;
			}
		}

		bool Build(FAutomationTestBase& Test, USkeletalMesh& Mesh)
		{
			World = UWorld::CreateWorld(EWorldType::Game, false);
			GEngine->CreateNewWorldContext(EWorldType::Game).SetCurrentWorld(World);
			World->InitializeActorsForPlay(FURL());
			World->BeginPlay();
			ASkeletalMeshActor* Actor = World->SpawnActor<ASkeletalMeshActor>();
			if (!Test.TestNotNull(TEXT("the world spawns a skeletal mesh actor"), Actor))
			{
				return false;
			}
			if (!Actor->HasActorBegunPlay())
			{
				Actor->DispatchBeginPlay();
			}
			USkeletalMeshComponent* Registered = Actor->GetSkeletalMeshComponent();
			// Nothing renders in a headless run, and the render data holds no buffers to render.
			Registered->VisibilityBasedAnimTickOption = EVisibilityBasedAnimTickOption::AlwaysTickPoseAndRefreshBones;
			Registered->SetVisibility(false);
			Component = Registered;
			SetMesh(Mesh);
			// Ahead of the anim instance: the node's first bind, at its initialization, reads the forced LOD.
			Registered->SetForcedLOD(1);
			Registered->SetAnimationMode(EAnimationMode::AnimationBlueprint);
			Registered->SetAnimInstanceClass(URL5AnimInstance::StaticClass());
			LinkSource();
			return Test.TestTrue(TEXT("the world's component is registered, forced to LOD 0 and runs the native host"),
				Registered->IsRegistered() && Registered->GetForcedLOD() == 1 && GetNative() != nullptr);
		}

		// Mesh as the component's: its anim instance is initialized again, so Source is linked again.
		void SetMesh(USkeletalMesh& Mesh)
		{
			MakeRenderData(Mesh, 2);
			Component->SetSkeletalMeshAsset(&Mesh);
			LinkSource();
		}

		// One engine frame of the world, behind the binds of the frame end ahead of it.
		void Tick()
		{
			FRL5SharedRigsTestSeam::BindAtFrameEnd();
			++GFrameCounter;
			World->Tick(LEVELTICK_All, DeltaSeconds);
		}

		USkeletalMeshComponent* GetComponent() const
		{
			return Component.Get();
		}

		URL5AnimInstance* GetNative() const
		{
			return Component.IsValid() ? Cast<URL5AnimInstance>(Component->GetAnimInstance()) : nullptr;
		}

		// The component's bone-space pose as it hands it out.
		TArray<FTransform> CaptureBoneSpace() const
		{
			return TArray<FTransform>(Component->GetBoneSpaceTransformsView());
		}

		TMap<FName, float> CaptureMorphTargetCurves() const
		{
			const URL5AnimInstance* Native = GetNative();
			return Native != nullptr ? Native->GetAnimationCurveList(EAnimCurveType::MorphTargetCurve) : TMap<FName, float>();
		}

		FGatedSource Source;

	private:
		void LinkSource()
		{
			if (URL5AnimInstance* Native = GetNative())
			{
				FAnimNode_RL5& Node = FNativeHost::NodeOf(*Native);
				Node.Source.SetLinkNode(&Source);
				Source.Node = &Node;
			}
		}

		FSetByCode ParallelEvaluation{TEXT("a.ParallelAnimEvaluation"), 1};
		UWorld* World = nullptr;
		UWorld* PreviousWorld = GWorld.GetReference();
		TWeakObjectPtr<USkeletalMeshComponent> Component;
	};

	// The node's own line of the anim node tree's debug data, from its opening bracket: what follows the
	// name and the weight every node's line starts with.
	inline FString DebugLineOf(FAnimNode_RL5& Node, const UAnimInstance* AnimInstance)
	{
		FNodeDebugData DebugData(AnimInstance);
		Node.GatherDebugData(DebugData);
		for (const FNodeDebugData::FFlattenedDebugData& Line : DebugData.GetFlattenedDebugData())
		{
			int32 Bracket = INDEX_NONE;
			if (Line.DebugLine.StartsWith(TEXT("AnimNode_RL5<")) && Line.DebugLine.FindChar(TEXT('('), Bracket))
			{
				return Line.DebugLine.RightChop(Bracket);
			}
		}
		return FString();
	}

	// The lines of LogCategory, the plugin's log unless given, that hold Containing while in scope, LogCategory shown down
	// to Verbose meanwhile.
	class FLoggedLines : public FOutputDevice
	{
	public:
		explicit FLoggedLines(const TCHAR* InContaining, FLogCategoryBase& InLogCategory = LogRL5)
			: Containing(InContaining)
			, LogCategory(InLogCategory)
			, ShownBefore(InLogCategory.GetVerbosity())
			, AsLogged(*this)
		{
			LogCategory.SetVerbosity(ELogVerbosity::Verbose);
			GLog->AddOutputDevice(this);
		}

		virtual ~FLoggedLines() override
		{
			GLog->RemoveOutputDevice(this);
			LogCategory.SetVerbosity(ShownBefore);
		}

		virtual void Serialize(const TCHAR* Text, ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			const FString Line(Text);
			if (Category == LogCategory.GetCategoryName() && Line.Contains(Containing))
			{
				const uint32 ThreadId = FPlatformTLS::GetCurrentThreadId();
				const FScopeLock Lock(&LinesGuard);
				const int32 Noted = NotedLines.IndexOfByPredicate([&Line, ThreadId](const FNotedLine& Each) { return Each.ThreadId == ThreadId && Each.Text.Equals(Line, ESearchCase::CaseSensitive); });
				Lines.Add(Line);
				if (Noted == INDEX_NONE)
				{
					Verbosities.Add(static_cast<ELogVerbosity::Type>(Verbosity & ELogVerbosity::VerbosityMask));
				}
				else
				{
					Verbosities.Add(NotedLines[Noted].Verbosity);
					NotedLines.RemoveAt(Noted);
				}
			}
		}

		// A line arrives on the thread that logs it, before the logging call returns.
		virtual bool CanBeUsedOnMultipleThreads() const override
		{
			return true;
		}

		TArray<FString> Lines;
		// The verbosity each of Lines was logged at, by its index: for a line GWarn takes, as noted ahead of the automation
		// filter, which hands an expected Warning or Error on to GLog as Verbose.
		TArray<ELogVerbosity::Type> Verbosities;

	private:
		struct FNotedLine
		{
			FString Text;
			ELogVerbosity::Type Verbosity;
			uint32 ThreadId;
		};

		// GWarn, for every thread, while the lines stand: notes each line it takes, then hands it on beneath itself.
		class FAsLogged final : public FFeedbackContext
		{
		public:
			explicit FAsLogged(FLoggedLines& InOwner)
				: Owner(InOwner)
				, Beneath(*this)
				, Scope(this, UE::EFeedbackContextThreads::All, UE::EFeedbackContextReplace::Output)
			{
			}

			virtual void Serialize(const TCHAR* Text, ELogVerbosity::Type Verbosity, const FName& Category) override
			{
				Serialize(Text, Verbosity, Category, -1.0);
			}

			virtual void Serialize(const TCHAR* Text, ELogVerbosity::Type Verbosity, const FName& Category, double Time) override
			{
				Owner.Note(Text, Verbosity, Category);
				Beneath.Serialize(Text, Verbosity, Category, Time);
			}

			virtual void SerializeRecord(const UE::FLogRecord& Record) override
			{
				TStringBuilder<512> Text;
				Record.FormatMessageTo(Text);
				Owner.Note(*Text, Record.GetVerbosity(), Record.GetCategoryName());
				Beneath.SerializeRecord(Record);
			}

			virtual bool CanBeUsedOnMultipleThreads() const override
			{
				return true;
			}

		private:
			FLoggedLines& Owner;
			FOutputDeviceBeneathFeedbackContext Beneath;
			UE::FFeedbackContextScope Scope;
		};

		// A noted line is taken by the one Serialize of GLog that receives the same text on the thread that noted it: two
		// threads logging one text at two verbosities keep each its own.
		void Note(const TCHAR* Text, ELogVerbosity::Type Verbosity, const FName& Category)
		{
			FString Line(Text);
			if (Category == LogCategory.GetCategoryName() && Line.Contains(Containing))
			{
				const uint32 ThreadId = FPlatformTLS::GetCurrentThreadId();
				const FScopeLock Lock(&LinesGuard);
				NotedLines.Add({MoveTemp(Line), static_cast<ELogVerbosity::Type>(Verbosity & ELogVerbosity::VerbosityMask), ThreadId});
			}
		}

		FString Containing;
		FLogCategoryBase& LogCategory;
		ELogVerbosity::Type ShownBefore;
		FCriticalSection LinesGuard;
		TArray<FNotedLine> NotedLines;
		// Last: its scope ends first, ahead of the members it notes into.
		FAsLogged AsLogged;
	};

	// The lines the nodes' outcomes log while in scope.
	class FBindLog final : public FLoggedLines
	{
	public:
		FBindLog()
			: FLoggedLines(TEXT("RigLogic 5 node"))
		{
		}
	};
}
