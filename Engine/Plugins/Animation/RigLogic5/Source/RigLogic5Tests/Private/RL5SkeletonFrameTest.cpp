// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "AnimNode_RL5.h"
#include "DNA3Asset.h"
#include "DNA3AssetUserData.h"
#include "DNA3Image.h"
#include "RL5AnimNodeFixture.h"
#include "RL5AuthoredRig.h"
#include "RL5MeshMapping.h"
#include "RL5Module.h"
#include "RL5Residency.h"
#include "RL5ResidencyStats.h"
#include "RL5SharedRig.h"
#include "RL5StreamedImage.h"

#include "CoreMinimal.h"
#include "Animation/AnimInstance.h"
#include "Animation/AnimInstanceProxy.h"
#include "Animation/AnimNodeBase.h"
#include "Animation/Skeleton.h"
#include "Async/TaskGraphInterfaces.h"
#include "BoneContainer.h"
#include "BoneIndices.h"
#include "Components/SkeletalMeshComponent.h"
#include "Containers/ArrayView.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "HAL/CriticalSection.h"
#include "IMessageLogListing.h"
#include "Logging/LogVerbosity.h"
#include "Logging/MessageLog.h"
#include "Logging/TokenizedMessage.h"
#include "MessageLogModule.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/MemStack.h"
#include "Misc/OutputDevice.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/ScopeLock.h"
#include "Misc/UObjectToken.h"
#include "Modules/ModuleManager.h"
#include "ReferenceSkeleton.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"

#include <dna3/Fragment.h>
#include <dna3/types/Aliases.h>

namespace UE::RL5Module::SkeletonFrameTests
{
	using namespace UE::RL5Module::Tests;

	struct FFrameJoint
	{
		const TCHAR* Name;
		int32 Parent;
		FVector3f Translation;
		FQuat4f Rotation;
	};

	static constexpr int32 NumJoints = 8;
	static constexpr int32 HandJoint = 5;

	// The curve the node reads the rig's one raw control from.
	static FName ReachCurve()
	{
		return TEXT("CTRL_expressions_reach");
	}

	// A rig authored here, so no data fixture is needed: a root and seven joints under it whose neutral
	// rotations are of every kind a change of joint frame meets - turns about Z, about Y and about a
	// diagonal, which it moves, and a turn about X and no turn, which it keeps. One raw control moves the
	// hand along X by half its value.
	static TConstArrayView<FFrameJoint> Joints()
	{
		static const FFrameJoint Table[NumJoints] = {
			{TEXT("root"), 0, FVector3f(0.0f, 0.0f, 0.0f), FQuat4f(0.0f, 0.0f, 0.0f, 1.0f)},
			{TEXT("spine"), 0, FVector3f(0.0f, 10.0f, 0.0f), FQuat4f(0.0f, 0.0f, 0.6f, 0.8f)},
			{TEXT("neck"), 1, FVector3f(0.0f, 20.0f, 1.0f), FQuat4f(0.0f, 0.6f, 0.0f, 0.8f)},
			{TEXT("head"), 2, FVector3f(0.0f, 5.0f, 0.0f), FQuat4f(0.6f, 0.0f, 0.0f, 0.8f)},
			{TEXT("arm"), 1, FVector3f(8.0f, 15.0f, 0.0f), FQuat4f(0.5f, 0.5f, 0.5f, 0.5f)},
			{TEXT("hand"), 4, FVector3f(25.0f, 0.0f, 0.0f), FQuat4f(0.0f, 0.0f, -0.6f, 0.8f)},
			{TEXT("leg"), 0, FVector3f(6.0f, -5.0f, 0.0f), FQuat4f(0.0f, 0.8f, 0.0f, 0.6f)},
			{TEXT("foot"), 6, FVector3f(0.0f, -40.0f, 3.0f), FQuat4f(0.0f, 0.0f, 0.0f, 1.0f)},
		};
		return Table;
	}

	// The same joints with neutral rotations a change of joint frame keeps, every one of them: no turn, or a
	// turn about X.
	static TConstArrayView<FFrameJoint> TwistJoints()
	{
		static const FFrameJoint Table[NumJoints] = {
			{TEXT("root"), 0, FVector3f(0.0f, 0.0f, 0.0f), FQuat4f(0.0f, 0.0f, 0.0f, 1.0f)},
			{TEXT("spine"), 0, FVector3f(0.0f, 10.0f, 0.0f), FQuat4f(0.6f, 0.0f, 0.0f, 0.8f)},
			{TEXT("neck"), 1, FVector3f(0.0f, 20.0f, 1.0f), FQuat4f(0.0f, 0.0f, 0.0f, 1.0f)},
			{TEXT("head"), 2, FVector3f(0.0f, 5.0f, 0.0f), FQuat4f(0.8f, 0.0f, 0.0f, 0.6f)},
			{TEXT("arm"), 1, FVector3f(8.0f, 15.0f, 0.0f), FQuat4f(-0.6f, 0.0f, 0.0f, 0.8f)},
			{TEXT("hand"), 4, FVector3f(25.0f, 0.0f, 0.0f), FQuat4f(0.0f, 0.0f, 0.0f, 1.0f)},
			{TEXT("leg"), 0, FVector3f(6.0f, -5.0f, 0.0f), FQuat4f(1.0f, 0.0f, 0.0f, 0.0f)},
			{TEXT("foot"), 6, FVector3f(0.0f, -40.0f, 3.0f), FQuat4f(0.70710678f, 0.0f, 0.0f, 0.70710678f)},
		};
		return Table;
	}

	// The same data in the joint frame a quarter turn about X away: x stays, y goes to -z and z to y, in
	// every joint's own space alike.
	static FQuat4f Reframed(const FQuat4f& Rotation)
	{
		return FQuat4f(Rotation.X, Rotation.Z, -Rotation.Y, Rotation.W);
	}

	static FVector3f Reframed(const FVector3f& Translation)
	{
		return FVector3f(Translation.X, Translation.Z, -Translation.Y);
	}

	// What the median of the turns between the two frames' rotations is over the seven joints under the
	// root: 0, 0, three of 2 acos(0.64), 120 and 2 acos(0.36) degrees.
	static constexpr double ReframedAngle = 100.416361;

	// With bTwoUnits the root, the spine, the leg and the foot are stored in a second unit, where the root's
	// entry is the first as the neck's is in the first unit.
	static TSharedPtr<FDNA3Image> AuthorJoints(FAutomationTestBase& Test, bool bReframed, TConstArrayView<FFrameJoint> Table = Joints(), bool bTwoUnits = false)
	{
		pma::MemoryResource* MemRes = FDNA3ImageTestSeam::GetMemoryResources()->Get(EDNA3MemoryCategory::Scratch);
		auto Fragment = pma::makeScoped<dna3::Fragment>(n2io::DatabaseId{0u}, n2io::AssetId{1u}, n2io::FragmentId{0u}, MemRes);

		verify(dna3algo::setLODRanges(Fragment.get(), bTwoUnits ? 2u : 1u).status == dna3algo::Status::Ok);
		{
			auto Descriptor = Fragment->descriptor();
			SetText(Descriptor.assetName(), TEXT("skeleton frame test rig"));
			Descriptor.setTranslationMeasure(dna3::TranslationMeasure::CM);
			Descriptor.setRotationMeasure(dna3::RotationMeasure::Degree);
			Descriptor.setCoordinateSystem(tdm::coord_sys{tdm::axis_dir::right, tdm::axis_dir::up, tdm::axis_dir::front});
			Descriptor.setRotationSequence(tdm::rot_seq::xyz);
			Descriptor.setRotationSigns(tdm::rot_sign{tdm::rot_dir::positive, tdm::rot_dir::positive, tdm::rot_dir::positive});
			Descriptor.setFaceWindingOrder(dna3::FaceWinding::CCW);
		}

		n2io::PersistentId JointIds[NumJoints];
		{
			static constexpr uint32 SecondUnit[NumJoints] = {1u, 1u, 0u, 0u, 0u, 0u, 1u, 1u};
			n2io::LengthType Slots[NumJoints];
			n2io::LengthType NumStored[2] = {0u, 0u};
			for (int32 Index = 0; Index < NumJoints; ++Index)
			{
				Slots[Index] = NumStored[bTwoUnits ? SecondUnit[Index] : 0u]++;
			}
			for (uint32 Unit = 0; Unit < (bTwoUnits ? 2u : 1u); ++Unit)
			{
				Fragment->joints(Unit).ids().resize(NumStored[Unit]);
			}
			for (int32 Index = 0; Index < NumJoints; ++Index)
			{
				JointIds[Index] = Fragment->joints(bTwoUnits ? SecondUnit[Index] : 0u).ids()[Slots[Index]];
			}
			for (int32 Index = 0; Index < NumJoints; ++Index)
			{
				auto Stored = Fragment->joints(bTwoUnits ? SecondUnit[Index] : 0u);
				const FFrameJoint& Joint = Table[Index];
				const FVector3f Translation = bReframed ? Reframed(Joint.Translation) : Joint.Translation;
				const FQuat4f Rotation = bReframed ? Reframed(Joint.Rotation) : Joint.Rotation;
				const n2io::LengthType Slot = Slots[Index];
				SetText(Stored.names()[Slot], Joint.Name);
				Stored.parentIds()[Slot] = JointIds[Joint.Parent];
				Stored.neutralTranslations()[Slot] = tdm::fvec3{Translation.X, Translation.Y, Translation.Z};
				Stored.neutralTranslationAttributes()[Slot] = dna3::JointAttribute3{dna3::JointAttribute::TranslationX, dna3::JointAttribute::TranslationY, dna3::JointAttribute::TranslationZ};
				Stored.neutralRotations()[Slot] = tdm::fvec4{Rotation.X, Rotation.Y, Rotation.Z, Rotation.W};
				Stored.neutralRotationAttributes()[Slot] = dna3::JointAttribute4{dna3::JointAttribute::QuaternionX, dna3::JointAttribute::QuaternionY, dna3::JointAttribute::QuaternionZ, dna3::JointAttribute::QuaternionW};
				Stored.neutralScales()[Slot] = tdm::fvec3{1.0f, 1.0f, 1.0f};
				Stored.neutralScaleAttributes()[Slot] = dna3::JointAttribute3{dna3::JointAttribute::ScaleX, dna3::JointAttribute::ScaleY, dna3::JointAttribute::ScaleZ};
			}
		}

		n2io::PersistentId ControlIds[1];
		{
			auto Controls = Fragment->rawControls(0u);
			Controls.ids().resize(1u);
			ControlIds[0] = Controls.ids()[0];
			SetText(Controls.names()[0], TEXT("CTRL_expressions.reach"));
		}

		{
			auto Groups = Fragment->deltaGroups();
			Groups.ids().resize(1u);
			const n2io::PersistentId RowJoints[] = {JointIds[HandJoint]};
			const dna3::JointAttribute RowAttributes[] = {dna3::JointAttribute::TranslationX};
			const float Deltas[] = {0.5f};
			auto Blocks = Fragment->deltaBlocks(0u).blocks();
			Blocks.resize(1u);
			Blocks[0].deltaGroupId() = Groups.ids()[0];
			SetList(Blocks[0].jointIds(), RowJoints);
			SetList(Blocks[0].attributes(), RowAttributes);
			SetList(Blocks[0].controlIds(), ControlIds);
			SetList(Blocks[0].deltas(), Deltas);
		}

		return ToImage(Test, std::move(Fragment));
	}

	// The joints' neutral as a mesh's bone-space reference pose.
	static TArray<FTransform> NeutralPose(bool bReframed, TConstArrayView<FFrameJoint> Table = Joints())
	{
		TArray<FTransform> Pose;
		for (const FFrameJoint& Joint : Table)
		{
			Pose.Add(FTransform(FQuat(bReframed ? Reframed(Joint.Rotation) : Joint.Rotation), FVector(bReframed ? Reframed(Joint.Translation) : Joint.Translation)));
		}
		return Pose;
	}

	// A bone turned in its own frame, as a pose turns it.
	static void Turn(FTransform& Bone, const FVector& Axis, double Degrees)
	{
		Bone.SetRotation(Bone.GetRotation() * FQuat(Axis, FMath::DegreesToRadians(Degrees)));
	}

	// A mesh whose skeleton holds NumBones of the joints from FirstJoint on, by the names and parents the two
	// tables share, at their transforms of ReferencePose - under one more bone of no joint's name with
	// bUnderAnotherBone - carrying the asset of Image, and a proxy a node is driven through directly.
	struct FMeshOfTheJoints
	{
		bool Build(FAutomationTestBase& Test, const TSharedPtr<FDNA3Image>& Image, const TArray<FTransform>& ReferencePose, int32 FirstJoint = 0, int32 NumBones = NumJoints, bool bUnderAnotherBone = false)
		{
			if (!Image.IsValid())
			{
				return false;
			}
			const int32 FirstBone = bUnderAnotherBone ? 1 : 0;
			Skeleton.Reset(NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient));
			{
				FReferenceSkeletonModifier Modifier(Skeleton.Get());
				if (bUnderAnotherBone)
				{
					Modifier.Add(FMeshBoneInfo(TEXT("scene"), TEXT("scene"), INDEX_NONE), FTransform::Identity);
				}
				for (int32 Index = 0; Index < NumBones; ++Index)
				{
					const FFrameJoint& Joint = Joints()[FirstJoint + Index];
					const int32 Parent = Index == 0 ? FirstBone - 1 : FirstBone + FMath::Max(Joint.Parent - FirstJoint, 0);
					Modifier.Add(FMeshBoneInfo(Joint.Name, Joint.Name, Parent), ReferencePose[FirstJoint + Index]);
				}
			}
			Mesh.Reset(NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient));
			Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton.Get());
			Mesh->SetRefSkeleton(Skeleton->GetReferenceSkeleton());

			Asset.Reset(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
			if (!Test.TestTrue(TEXT("the asset takes the authored image"), Asset->Import(Image.ToSharedRef())))
			{
				return false;
			}
			UserData.Reset(NewObject<UDNA3AssetUserData>(Mesh.Get(), NAME_None, RF_Transient));
			UserData->DNA3Asset = Asset.Get();
			Mesh->AddAssetUserData(UserData.Get());
			UE::RL5Module::Tests::TakeRigAhead(Test, *Asset, *Mesh);

			Component.Reset(NewObject<USkeletalMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient));
			Component->SetSkinnedAssetAndUpdate(Mesh.Get(), true);
			for (int32 Bone = 0; Bone < Mesh->GetRefSkeleton().GetNum(); ++Bone)
			{
				Component->RequiredBones.Add(static_cast<FBoneIndexType>(Bone));
			}
			AnimInstance.Reset(NewObject<UAnimInstance>(Component.Get(), UAnimInstance::StaticClass(), NAME_None, RF_Transient));
			Proxy.Initialize(AnimInstance.Get());
			Proxy.RecalcRequiredBones(Component.Get(), Mesh.Get());
			return Test.TestTrue(TEXT("the required bones"), Proxy.GetRequiredBones().IsValid());
		}

		// A node as an anim instance brings one up, reading Source.
		void Start(FAnimNode_RL5& Node, FPoseAndCurves& Source)
		{
			Node.Source.SetLinkNode(&Source);
			const FAnimationInitializeContext Initialize(&Proxy);
			Node.Initialize_AnyThread(Initialize);
			Node.OnInitializeAnimInstance(&Proxy, AnimInstance.Get());
			const FAnimationCacheBonesContext CacheBones(&Proxy);
			Node.CacheBones_AnyThread(CacheBones);
		}

		TArray<FTransform> Evaluate(FAnimNode_RL5& Node)
		{
			TArray<FTransform> Pose;
			FPoseContext Output(&Proxy);
			Node.Evaluate_AnyThread(Output);
			for (const FCompactPoseBoneIndex Bone : Output.Pose.ForEachBoneIndex())
			{
				Pose.Add(Output.Pose[Bone]);
			}
			return Pose;
		}

		// The mapping the node binds through, as the shared rig of the asset holds it for the mesh.
		TSharedPtr<const FRL5MeshMapping> Mapping(FAutomationTestBase& Test) const
		{
			URL5SharedRigs* Rigs = GEngine->GetEngineSubsystem<URL5SharedRigs>();
			const TSharedPtr<FRL5SharedRig> Shared = Rigs != nullptr ? FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Asset).Rig : nullptr;
			return Shared.IsValid() ? PublishedMappingOf(Test, *Shared, *Asset, *Mesh, ERL5NameCheck::Compare) : nullptr;
		}

		// The reference pose with every bone turned and moved off it: a source pose no bone of which is the
		// reference pose's or the neutral's.
		TArray<FTransform> PosedSource() const
		{
			TArray<FTransform> Pose = Mesh->GetRefSkeleton().GetRefBonePose();
			for (int32 Bone = 0; Bone < Pose.Num(); ++Bone)
			{
				Turn(Pose[Bone], FVector::YAxisVector, 7.0 + Bone);
				Pose[Bone].AddToTranslation(FVector(0.25, 0.5, 0.75));
			}
			return Pose;
		}

		TStrongObjectPtr<USkeleton> Skeleton;
		TStrongObjectPtr<USkeletalMesh> Mesh;
		TStrongObjectPtr<UDNA3Asset> Asset;
		TStrongObjectPtr<UDNA3AssetUserData> UserData;
		TStrongObjectPtr<USkeletalMeshComponent> Component;
		TStrongObjectPtr<UAnimInstance> AnimInstance;
		FTestAnimInstanceProxy Proxy;
	};

	static bool SameBits(const FTransform& A, const FTransform& B)
	{
		return A.GetTranslation() == B.GetTranslation() && A.GetRotation() == B.GetRotation() && A.GetScale3D() == B.GetScale3D();
	}

	// The refusal in the words the debug line and the log share.
	static FString Refusal(int32 NumCompared, double Angle)
	{
		return FString::Printf(TEXT("passing the source pose through: the skeleton is not in the rig's joint frame: in the reference pose more than half of the %d bones compared are turned %.3f degrees or more from their joints' neutral rotations, past the bound of %.2f"),
			NumCompared, Angle, FRL5SkeletonFrame::MaxReferenceAngle);
	}

	// A bound node's outcome in the debug line's words, the hand on a bone or not: the rig writes its translation X alone.
	static FString BoundLine(bool bHand)
	{
		return FString::Printf(TEXT("bound: rig LOD 0 of 1 writes %d joints, 0 morph target curves, 0 animated map curves; joints by attributes written: 0 all, 0 translation and rotation, 0 rotation alone, %d other, 0 none"), bHand ? 1 : 0, bHand ? 1 : 0);
	}

	static FString BoundLogged(bool bHand)
	{
		return FString::Printf(TEXT("bound: rig LOD count 1; LOD 0 writes %d joints, 0 morph target curves, 0 animated map curves; joints by attributes written: 0 all, 0 translation and rotation, 0 rotation alone, %d other, 0 none"), bHand ? 1 : 0, bHand ? 1 : 0);
	}

	// One pair through a node of its own: the mapping's finding, the node's outcome in its debug line and, from
	// the first of two evaluations over a posed source with the control at 1, in exactly one log line over three
	// binds; the second evaluation - a bound node moves the hand, where the skeleton has it, along X by the rig's half and keeps everything
	// else of the source pose, a node passing through hands the source pose on bit for bit.
	static void TestPair(FAutomationTestBase& Test, const TCHAR* What, FMeshOfTheJoints& Fixture, int32 NumCompared, double Angle, bool bBound)
	{
		const TSharedPtr<const FRL5MeshMapping> Mapping = Fixture.Mapping(Test);
		if (!Test.TestTrue(*FString::Printf(TEXT("%s: the rig maps onto the mesh"), What), Mapping.IsValid()))
		{
			return;
		}
		Test.AddInfo(FString::Printf(TEXT("%s: %d joints compared, %.6f degrees"), What, Mapping->GetSkeletonFrame().NumComparedJoints, Mapping->GetSkeletonFrame().ReferenceAngle));
		Test.TestEqual(*FString::Printf(TEXT("%s: the joints compared"), What), Mapping->GetSkeletonFrame().NumComparedJoints, NumCompared);
		Test.TestTrue(*FString::Printf(TEXT("%s: the angle more than half of them reach"), What), FMath::IsNearlyEqual(Mapping->GetSkeletonFrame().ReferenceAngle, Angle, 1.0e-4));
		Test.TestEqual(*FString::Printf(TEXT("%s: the skeleton is in the rig's joint frame"), What), Mapping->GetSkeletonFrame().IsSkeletonInRigFrame(), bBound);

		FPoseAndCurves Source;
		Source.Pose = Fixture.PosedSource();
		Source.Curves.Emplace(ReachCurve(), 1.0f);
		FAnimNode_RL5 Node;
		FBindLog Log;
		Fixture.Start(Node, Source);
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		FRL5SharedRigsTestSeam::BindAtFrameEnd();
		Test.TestTrue(*FString::Printf(TEXT("%s: the node is bound exactly when it should be, and its binds make no rig instance"), What), Node.IsBound() == bBound && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr);
		const int32 Hand = Fixture.Mesh->GetRefSkeleton().FindBoneIndex(Joints()[HandJoint].Name);
		const FString Line = bBound ? BoundLine(Hand != INDEX_NONE) : Refusal(NumCompared, Angle);
		const FString Logged = bBound ? BoundLogged(Hand != INDEX_NONE) : Refusal(NumCompared, Angle);
		Test.TestEqualSensitive(*FString::Printf(TEXT("%s: the debug line"), What), DebugLineOf(Node, Fixture.AnimInstance.Get()), TEXT("(") + Line + TEXT(")"));
		Test.TestEqual(*FString::Printf(TEXT("%s: no log line from a bind"), What), Log.Lines.Num(), 0);
		Fixture.Evaluate(Node);
		Test.TestTrue(*FString::Printf(TEXT("%s: behind its evaluation the node holds a rig instance exactly when bound"), What), (FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr) == bBound);
		const TArray<FTransform> Pose = Fixture.Evaluate(Node);
		if (Test.TestEqual(*FString::Printf(TEXT("%s: one log line, however often the node binds and evaluates"), What), Log.Lines.Num(), 1))
		{
			Test.TestEqualSensitive(*FString::Printf(TEXT("%s: the log line"), What), Log.Lines.Last(), Fixture.Mesh->GetName() + TEXT(": RigLogic 5 node ") + Logged);
		}

		if (!Test.TestEqual(*FString::Printf(TEXT("%s: bone count"), What), Pose.Num(), Source.Pose.Num()))
		{
			return;
		}
		for (int32 Bone = 0; Bone < Pose.Num(); ++Bone)
		{
			FTransform Expected = Source.Pose[Bone];
			if (bBound && Bone == Hand)
			{
				// The neutral's 25 and the delta's half, whatever the source pose holds there.
				Expected.SetTranslation(FVector(25.5, Expected.GetTranslation().Y, Expected.GetTranslation().Z));
			}
			Test.TestTrue(*FString::Printf(TEXT("%s: bone %d is %s"), What, Bone, bBound && Bone == Hand ? TEXT("the source pose's with the rig's translation along X") : TEXT("the source pose's, bit for bit")), SameBits(Pose[Bone], Expected));
		}
	}

	// The two-unit rig of Image on Fixture's mesh through a streamed image of it whose reads the test holds, evicted by
	// Eviction; Fixture.Asset keeps the whole image, the twin.
	struct FStreamedJoints
	{
		bool Build(FAutomationTestBase& Test, const TSharedPtr<FDNA3Image>& Image, const TArray<FTransform>& ReferencePose, EDNA3EvictionPolicy Eviction)
		{
			Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
			if (Rigs == nullptr || !Fixture.Build(Test, Image, ReferencePose))
			{
				return false;
			}
			const TArray<uint8> Bytes(Image->GetBytes());
			Streamed.Reset(MakeHeldAsset(Image.ToSharedRef(), Bytes, Held));
			if (!Test.TestTrue(TEXT("a streamed asset of the two-unit rig"), Streamed.IsValid()))
			{
				return false;
			}
			Streamed->bOverrideResidency = true;
			Streamed->EvictionPolicy = FPerPlatformDNA3EvictionPolicy(Eviction);
			Fixture.UserData->DNA3Asset = Streamed.Get();
			Residency = Rigs->GetResidency(*Streamed);
			return Test.TestTrue(TEXT("its residency"), Residency.IsValid());
		}

		// Frame ends at NowSeconds, each behind MeshLOD reported with the mesh and the held reads landed, until Done.
		void EndFrames(int32 MeshLOD, double NowSeconds, TFunctionRef<bool()> Done)
		{
			for (int32 Frame = 0; Frame < 8 && !Done(); ++Frame)
			{
				Residency->KeepAlive(FRL5MeshLOD{MeshLOD}, nullptr, Fixture.Mesh.Get());
				if (const TSharedPtr<FRL5SharedRig> Rig = Residency->GetRig().Rig; Rig.IsValid() && !bAsked)
				{
					Rig->GetMapping(*Fixture.Mesh, ERL5NameCheck::Compare);
					bAsked = true;
				}
				Held->Release([](int32) { return n2io::ReadResult::Status::Done; });
				FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
				Residency->WaitForTask();
				FRL5SharedRigsTestSeam::AdvanceFrameEnd(*Rigs, NowSeconds);
			}
		}

		// The rig stands from FirstLOD, the mesh's mapping published from it, nothing in flight: reported as a node at that
		// mesh LOD reports it.
		bool StandFrom(FAutomationTestBase& Test, uint32 FirstLOD, double NowSeconds)
		{
			EndFrames(static_cast<int32>(FirstLOD), NowSeconds, [this, FirstLOD]() { return IsStandingFrom(FirstLOD); });
			return Test.TestTrue(*FString::Printf(TEXT("the rig stands from LOD %u, the mesh's mapping published from it, nothing in flight"), FirstLOD), IsStandingFrom(FirstLOD));
		}

		bool IsStandingFrom(uint32 FirstLOD) const
		{
			const TSharedPtr<FRL5SharedRig> Rig = Residency->GetRig().Rig;
			const FRL5PublishedMapping Holder = GetHolder();
			return Rig.IsValid() && Rig->GetFirstLOD().Value == FirstLOD && Holder.Mapping.IsValid() && Holder.Mapping->GetFirstLOD().Value == FirstLOD
				&& !Residency->HasTaskInFlight();
		}

		// The mesh's holder on the rig as it stands, empty until EndFrames asked for it as a Bind asks.
		FRL5PublishedMapping GetHolder() const
		{
			const TSharedPtr<FRL5SharedRig> Rig = Residency->GetRig().Rig;
			return Rig.IsValid() && bAsked ? Rig->GetMapping(*Fixture.Mesh, ERL5NameCheck::Compare) : FRL5PublishedMapping();
		}

		// The whole image's holder of the mesh, empty where no rig is made: its verdict is made by the first use's mapping.
		FRL5PublishedMapping WholeHolder() const
		{
			const TSharedPtr<FRL5SharedRig> Whole = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *Fixture.Asset).Rig;
			return Whole.IsValid() ? Whole->GetMapping(*Fixture.Mesh, ERL5NameCheck::Skip) : FRL5PublishedMapping();
		}

		FMeshOfTheJoints Fixture;
		TStrongObjectPtr<UDNA3Asset> Streamed;
		FHeldByteSource* Held = nullptr;
		TSharedPtr<FRL5Residency> Residency;
		bool bAsked = false;
		URL5SharedRigs* Rigs = nullptr;
	};

	static bool IsVerdict(const FRL5PublishedMapping& Holder, int32 NumCompared, double Angle)
	{
		return Holder.SkeletonFrame.IsSet() && Holder.SkeletonFrame->NumComparedJoints == NumCompared && FMath::IsNearlyEqual(Holder.SkeletonFrame->ReferenceAngle, Angle, 1.0e-4);
	}
}

// A skeleton in the rig's joint frame binds, whatever else differs: the rig's neutral itself, in either frame;
// other proportions, since translations are not compared; a root bone a quarter turn off, as older skeletons
// hold theirs, and the rig's root joint on a bone under another, since no root is compared from either side;
// a skeleton without some of the joints, which are skipped; a pose turning three of the seven compared bones
// a quarter turn, fewer than half, or three of six, exactly half; quaternions of the other sign. With nothing to compare - a skeleton of the
// root alone, or of no joint's bone - the node binds whatever frame the rig is in.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SkeletonFrameASkeletonInTheRigsJointFrameBinds,
	"RigLogic5.RL5.SkeletonFrame.ASkeletonInTheRigsJointFrameBinds",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SkeletonFrameASkeletonInTheRigsJointFrameBinds::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::SkeletonFrameTests;

	FMemMark MemMark(FMemStack::Get());
	const TSharedPtr<FDNA3Image> Rig = AuthorJoints(*this, false);
	const TSharedPtr<FDNA3Image> ReframedRig = AuthorJoints(*this, true);
	if (!Rig.IsValid() || !ReframedRig.IsValid())
	{
		return false;
	}

	{
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, Rig, NeutralPose(false)))
		{
			TestPair(*this, TEXT("the rig's neutral as the reference pose"), Fixture, 7, 0.0, true);
		}
	}
	{
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, ReframedRig, NeutralPose(true)))
		{
			TestPair(*this, TEXT("rig and skeleton both in the other frame"), Fixture, 7, 0.0, true);
		}
	}
	{
		TArray<FTransform> Pose = NeutralPose(false);
		for (FTransform& Bone : Pose)
		{
			Bone.SetTranslation(Bone.GetTranslation() * 1.5);
		}
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, Rig, Pose))
		{
			TestPair(*this, TEXT("a skeleton of other proportions"), Fixture, 7, 0.0, true);
		}
	}
	{
		TArray<FTransform> Pose = NeutralPose(false);
		Turn(Pose[0], FVector::XAxisVector, 90.0);
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, Rig, Pose))
		{
			TestPair(*this, TEXT("a root bone a quarter turn off"), Fixture, 7, 0.0, true);
		}
	}
	{
		TArray<FTransform> Pose = NeutralPose(false);
		Turn(Pose[0], FVector::XAxisVector, 90.0);
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, Rig, Pose, 0, NumJoints, true))
		{
			TestPair(*this, TEXT("the rig's root joint, a quarter turn off, on a bone under another"), Fixture, 7, 0.0, true);
		}
	}
	{
		// From the spine on: the spine is the skeleton's root bone, a quarter turn off, and three of the six
		// bones under it are too. Compared with them the spine would make four of seven.
		TArray<FTransform> Pose = NeutralPose(false);
		for (const int32 Joint : {1, 2, 4, 6})
		{
			Turn(Pose[Joint], FVector::ZAxisVector, 90.0);
		}
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, Rig, Pose, 1, NumJoints - 1))
		{
			TestPair(*this, TEXT("a joint on the skeleton's root bone, a quarter turn off"), Fixture, 6, 0.0, true);
		}
	}
	{
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, Rig, NeutralPose(false), 0, NumJoints - 2))
		{
			TestPair(*this, TEXT("a skeleton without two of the joints"), Fixture, 5, 0.0, true);
			const TSharedPtr<const FRL5MeshMapping> Mapping = Fixture.Mapping(*this);
			TestTrue(TEXT("a skeleton without two of the joints: six of the eight joints are on bones"), Mapping.IsValid() && FRL5SharedRigsTestSeam::GetSummary(*Mapping).MappedJoints == 6 && FRL5SharedRigsTestSeam::GetSummary(*Mapping).Joints == 8);
		}
	}
	{
		TArray<FTransform> Pose = NeutralPose(false);
		for (const int32 Joint : {2, 4, 6})
		{
			Turn(Pose[Joint], FVector::ZAxisVector, 90.0);
		}
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, Rig, Pose))
		{
			TestPair(*this, TEXT("three of seven bones a quarter turn off"), Fixture, 7, 0.0, true);
		}
	}
	{
		// A quaternion and its negative are one rotation.
		TArray<FTransform> Pose = NeutralPose(false);
		for (FTransform& Bone : Pose)
		{
			const FQuat Rotation = Bone.GetRotation();
			Bone.SetRotation(FQuat(-Rotation.X, -Rotation.Y, -Rotation.Z, -Rotation.W));
		}
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, Rig, Pose))
		{
			TestPair(*this, TEXT("every bone's quaternion of the other sign"), Fixture, 7, 0.0, true);
		}
	}
	{
		// Without the foot: six compared, three of them off.
		TArray<FTransform> Pose = NeutralPose(false);
		for (const int32 Joint : {1, 2, 4})
		{
			Turn(Pose[Joint], FVector::ZAxisVector, 90.0);
		}
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, Rig, Pose, 0, NumJoints - 1))
		{
			TestPair(*this, TEXT("exactly half, three of six bones, a quarter turn off"), Fixture, 6, 0.0, true);
		}
	}
	{
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, ReframedRig, NeutralPose(false), 0, 1))
		{
			TestPair(*this, TEXT("a skeleton of the root alone, under the rig in the other frame"), Fixture, 0, 0.0, true);
		}
	}
	{
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, ReframedRig, NeutralPose(false), 0, 0, true))
		{
			TestPair(*this, TEXT("a skeleton of no joint's bone"), Fixture, 0, 0.0, true);
			const TSharedPtr<const FRL5MeshMapping> Mapping = Fixture.Mapping(*this);
			TestTrue(TEXT("a skeleton of no joint's bone: none of the eight joints is on a bone"), Mapping.IsValid() && FRL5SharedRigsTestSeam::GetSummary(*Mapping).MappedJoints == 0 && FRL5SharedRigsTestSeam::GetSummary(*Mapping).Joints == 8);
		}
	}
	return true;
}

// What the comparison cannot see, where one joint decides and where a root is read, as behaviour. Rotations alone are checked: a rig
// whose neutral rotations are all no turn or a turn about X reads the same in both joint frames, so its skeleton
// binds under the rig in either, its translations a quarter turn apart or not. And a skeleton with one compared
// bone is checked on that bone: in the rig's frame it binds, a quarter turn off it is refused.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SkeletonFrameOnlyRotationsAChangeOfFrameMovesAreSeen,
	"RigLogic5.RL5.SkeletonFrame.OnlyRotationsAChangeOfFrameMovesAreSeen",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SkeletonFrameOnlyRotationsAChangeOfFrameMovesAreSeen::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::SkeletonFrameTests;

	FMemMark MemMark(FMemStack::Get());
	// The verdict's warning of each refused pair.
	AddExpectedError(TEXT("the skeleton is not in the rig's joint frame"), EAutomationExpectedErrorFlags::Contains, 0);
	const TSharedPtr<FDNA3Image> Rig = AuthorJoints(*this, false);
	const TSharedPtr<FDNA3Image> TwistRig = AuthorJoints(*this, false, TwistJoints());
	const TSharedPtr<FDNA3Image> ReframedTwistRig = AuthorJoints(*this, true, TwistJoints());
	if (!Rig.IsValid() || !TwistRig.IsValid() || !ReframedTwistRig.IsValid())
	{
		return false;
	}

	{
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, TwistRig, NeutralPose(false, TwistJoints())))
		{
			TestPair(*this, TEXT("a rig of turns about X alone on its skeleton"), Fixture, 7, 0.0, true);
		}
	}
	{
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, ReframedTwistRig, NeutralPose(false, TwistJoints())))
		{
			TestPair(*this, TEXT("a rig of turns about X alone, in the other frame than its skeleton"), Fixture, 7, 0.0, true);
			TestFalse(TEXT("premise of the rig of turns about X alone in the other frame: its translations are not its skeleton's"),
				NeutralPose(true, TwistJoints())[1].GetTranslation().Equals(NeutralPose(false, TwistJoints())[1].GetTranslation(), 1.0));
		}
	}
	{
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, Rig, NeutralPose(false), 0, 2))
		{
			TestPair(*this, TEXT("one compared bone, in the rig's frame"), Fixture, 1, 0.0, true);
		}
	}
	{
		// A root is known by its own entry, wherever that is stored: on a bone under another, the root joint whose
		// entry is the first of a second unit is left out - read at that position of the first unit it would
		// be the neck's, a joint with a parent, and make eight.
		const TCHAR* What = TEXT("a root joint stored in a second unit, on a bone under another");
		TArray<FTransform> Pose = NeutralPose(false);
		Turn(Pose[0], FVector::XAxisVector, 90.0);
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, AuthorJoints(*this, false, Joints(), true), Pose, 0, NumJoints, true))
		{
			const TSharedPtr<const FRL5MeshMapping> Mapping = Fixture.Mapping(*this);
			if (TestTrue(*FString::Printf(TEXT("%s: the rig maps onto the mesh"), What), Mapping.IsValid()))
			{
				TestEqual(*FString::Printf(TEXT("%s: the joints on bones"), What), FRL5SharedRigsTestSeam::GetSummary(*Mapping).MappedJoints, 8);
				TestEqual(*FString::Printf(TEXT("%s: the joints compared"), What), Mapping->GetSkeletonFrame().NumComparedJoints, 7);
				TestTrue(*FString::Printf(TEXT("%s: the skeleton is in the rig's joint frame"), What), Mapping->GetSkeletonFrame().ReferenceAngle <= 1.0e-4 && Mapping->GetSkeletonFrame().IsSkeletonInRigFrame());
			}
		}
	}
	{
		TArray<FTransform> Pose = NeutralPose(false);
		Turn(Pose[1], FVector::ZAxisVector, 90.0);
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, Rig, Pose, 0, 2))
		{
			TestPair(*this, TEXT("one compared bone, a quarter turn off"), Fixture, 1, 90.0, false);
		}
	}
	return true;
}

// Rig data in another joint frame than the skeleton's is refused, from either side: the node passes its source
// pose through, bit for bit, and names the finding once. So is a skeleton four of whose seven compared bones
// are a quarter turn off, or four of six: more than half - on rotations no step of the rig writes or reads,
// which count as every other. The refused mesh binds once it is rebuilt in the rig's frame and its anim
// instance initializes again, and once its asset holds the rig in the mesh's frame.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SkeletonFrameASkeletonInAnotherJointFrameIsRefused,
	"RigLogic5.RL5.SkeletonFrame.ASkeletonInAnotherJointFrameIsRefused",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SkeletonFrameASkeletonInAnotherJointFrameIsRefused::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::SkeletonFrameTests;

	FMemMark MemMark(FMemStack::Get());
	// The verdict's warning of each refused pair.
	AddExpectedError(TEXT("the skeleton is not in the rig's joint frame"), EAutomationExpectedErrorFlags::Contains, 0);
	const TSharedPtr<FDNA3Image> Rig = AuthorJoints(*this, false);
	const TSharedPtr<FDNA3Image> ReframedRig = AuthorJoints(*this, true);
	if (!Rig.IsValid() || !ReframedRig.IsValid())
	{
		return false;
	}

	{
		// The root bone a quarter turn off as well, as a skeleton older than its rig data holds it.
		TArray<FTransform> Pose = NeutralPose(false);
		Turn(Pose[0], FVector::XAxisVector, -90.0);
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, ReframedRig, Pose))
		{
			TestPair(*this, TEXT("the rig in the other frame than its skeleton"), Fixture, 7, ReframedAngle, false);

			FPoseAndCurves Source;
			FAnimNode_RL5 Node;
			Fixture.Start(Node, Source);
			TestFalse(TEXT("the rig in the other frame than its skeleton: not bound"), Node.IsBound());
			const FString Bound = TEXT("(") + BoundLine(true) + TEXT(")");

			// The mesh rebuilt in place in the rig's frame: a bind that reads names and rotations, as the one of
			// an anim instance's initialization does, makes its new holder, validated at the first bind behind the frame
			// ends that publish its mapping; the binds between them do not look.
			const FString Pending = TEXT("(passing the source pose through: the mesh's mapping is being made)");
			{
				FReferenceSkeletonModifier Modifier(Fixture.Mesh->GetRefSkeleton(), Fixture.Skeleton.Get());
				const TArray<FTransform> InTheRigsFrame = NeutralPose(true);
				for (int32 Bone = 0; Bone < NumJoints; ++Bone)
				{
					Modifier.UpdateRefPoseTransform(Bone, InTheRigsFrame[Bone]);
				}
			}
			FRL5SharedRigsTestSeam::BindAtFrameEnd();
			TestFalse(TEXT("the mesh rebuilt in the rig's frame, before its anim instance initializes again: not bound"), Node.IsBound());
			Node.OnInitializeAnimInstance(&Fixture.Proxy, Fixture.AnimInstance.Get());
			TestEqualSensitive(TEXT("the mesh rebuilt in the rig's frame, its anim instance initialized again: its new holder's mapping is being made"), DebugLineOf(Node, Fixture.AnimInstance.Get()), Pending);
			TestTrue(TEXT("the mesh rebuilt in the rig's frame: the frame ends behind its bind publish its mapping"), Fixture.Mapping(*this).IsValid());
			{
				FBindLog Log;
				FRL5SharedRigsTestSeam::BindAtFrameEnd();
				TestTrue(TEXT("the mesh rebuilt in the rig's frame: bound"), Node.IsBound());
				TestEqualSensitive(TEXT("the mesh rebuilt in the rig's frame: the debug line"), DebugLineOf(Node, Fixture.AnimInstance.Get()), Bound);
				Fixture.Evaluate(Node);
				TestTrue(TEXT("the mesh rebuilt in the rig's frame: its evaluation makes a rig instance and logs one line"), FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && Log.Lines.Num() == 1);
			}

			// The mesh back in its own frame and its asset replaced by the rig in that frame: the bind behind the node's next
			// CacheBones finds it.
			{
				FReferenceSkeletonModifier Modifier(Fixture.Mesh->GetRefSkeleton(), Fixture.Skeleton.Get());
				for (int32 Bone = 0; Bone < NumJoints; ++Bone)
				{
					Modifier.UpdateRefPoseTransform(Bone, Pose[Bone]);
				}
			}
			Node.OnInitializeAnimInstance(&Fixture.Proxy, Fixture.AnimInstance.Get());
			TestEqualSensitive(TEXT("the mesh back in its own frame, its anim instance initialized again: its new holder's mapping is being made"), DebugLineOf(Node, Fixture.AnimInstance.Get()), Pending);
			TestTrue(TEXT("the mesh back in its own frame: the frame ends behind its bind publish its mapping"), Fixture.Mapping(*this).IsValid());
			FRL5SharedRigsTestSeam::BindAtFrameEnd();
			TestTrue(TEXT("the mesh back in its own frame: not bound, no rig instance"), !Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) == nullptr);
			const TStrongObjectPtr<UDNA3Asset> InTheSkeletonsFrame(NewObject<UDNA3Asset>(GetTransientPackage(), NAME_None, RF_Transient));
			if (TestTrue(TEXT("an asset takes the rig in the skeleton's frame"), InTheSkeletonsFrame->Import(Rig.ToSharedRef())))
			{
				UE::RL5Module::Tests::TakeRigAhead(*this, *InTheSkeletonsFrame, *Fixture.Mesh);
				FBindLog Log;
				Fixture.UserData->DNA3Asset = InTheSkeletonsFrame.Get();
				Node.CacheBones_AnyThread(FAnimationCacheBonesContext(&Fixture.Proxy));
				FRL5SharedRigsTestSeam::BindAtFrameEnd();
				FRL5SharedRigsTestSeam::BindAtFrameEnd();
				TestTrue(TEXT("the rig in the skeleton's frame on the same mesh: bound"), Node.IsBound());
				TestEqualSensitive(TEXT("the rig in the skeleton's frame on the same mesh: the debug line"), DebugLineOf(Node, Fixture.AnimInstance.Get()), Bound);
				Fixture.Evaluate(Node);
				TestTrue(TEXT("the rig in the skeleton's frame on the same mesh: its evaluation makes a rig instance and logs one line"), FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr && Log.Lines.Num() == 1);
			}
		}
	}
	{
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, Rig, NeutralPose(true)))
		{
			TestPair(*this, TEXT("the skeleton in the other frame than its rig"), Fixture, 7, ReframedAngle, false);
		}
	}
	{
		TArray<FTransform> Pose = NeutralPose(false);
		for (const int32 Joint : {1, 2, 4, 6})
		{
			Turn(Pose[Joint], FVector::ZAxisVector, 90.0);
		}
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, Rig, Pose))
		{
			TestPair(*this, TEXT("four of seven bones a quarter turn off"), Fixture, 7, 90.0, false);
		}
	}
	{
		// Without the foot: six compared, one more than half of them off.
		TArray<FTransform> Pose = NeutralPose(false);
		for (const int32 Joint : {1, 2, 4, 6})
		{
			Turn(Pose[Joint], FVector::ZAxisVector, 90.0);
		}
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, Rig, Pose, 0, NumJoints - 1))
		{
			TestPair(*this, TEXT("four of six bones a quarter turn off"), Fixture, 6, 90.0, false);
		}
	}
	return true;
}

// The bound from both sides: every compared bone turned from its joint's neutral by a hundredth of a degree
// less than the bound binds, by a hundredth more is refused.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SkeletonFrameTheBoundIsTheLastAngleThatBinds,
	"RigLogic5.RL5.SkeletonFrame.TheBoundIsTheLastAngleThatBinds",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SkeletonFrameTheBoundIsTheLastAngleThatBinds::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::SkeletonFrameTests;

	FMemMark MemMark(FMemStack::Get());
	// The verdict's warning of each refused pair.
	AddExpectedError(TEXT("the skeleton is not in the rig's joint frame"), EAutomationExpectedErrorFlags::Contains, 0);
	const TSharedPtr<FDNA3Image> Rig = AuthorJoints(*this, false);
	if (!Rig.IsValid())
	{
		return false;
	}
	struct FCase
	{
		const TCHAR* What;
		double Angle;
		bool bBound;
	};
	const FCase Cases[] = {
		{TEXT("every bone a hundredth of a degree inside the bound"), FRL5SkeletonFrame::MaxReferenceAngle - 0.01, true},
		{TEXT("every bone a hundredth of a degree past the bound"), FRL5SkeletonFrame::MaxReferenceAngle + 0.01, false},
	};
	for (const FCase& Case : Cases)
	{
		TArray<FTransform> Pose = NeutralPose(false);
		for (int32 Joint = 1; Joint < NumJoints; ++Joint)
		{
			Turn(Pose[Joint], FVector(0.6, 0.0, 0.8), Case.Angle);
		}
		FMeshOfTheJoints Fixture;
		if (Fixture.Build(*this, Rig, Pose))
		{
			TestPair(*this, Case.What, Fixture, 7, Case.Angle, Case.bBound);
		}
	}
	return true;
}

// The gate's verdict is the whole rig's: a streamed rig standing from its coarsest LOD alone binds a mesh whose reference
// pose turns two of the three bones that LOD compares a quarter turn - two of the seven the whole rig compares - and its
// node evaluates; LOD 0 arrived, the verdict is made, in the frame, and the node stays bound. The whole image's twin holds
// the same verdict.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SkeletonFrameTheVerdictIsTheWholeRigs,
	"RigLogic5.RL5.SkeletonFrame.TheVerdictIsTheWholeRigsAtEveryResidentLOD",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SkeletonFrameTheVerdictIsTheWholeRigs::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::SkeletonFrameTests;

	FMemMark MemMark(FMemStack::Get());
	TArray<FTransform> Pose = NeutralPose(false);
	for (const int32 Joint : {1, 6})
	{
		Turn(Pose[Joint], FVector::ZAxisVector, 90.0);
	}
	FStreamedJoints On;
	const double Now = FApp::GetCurrentTime();
	if (!On.Build(*this, AuthorJoints(*this, false, Joints(), true), Pose, EDNA3EvictionPolicy::Never) || !On.StandFrom(*this, 1u, Now))
	{
		return false;
	}
	TestTrue(TEXT("premise: the coarsest LOD's mapping compares three bones, two of them a quarter turn off"),
		On.GetHolder().Mapping->GetSkeletonFrame().NumComparedJoints == 3 && !On.GetHolder().Mapping->GetSkeletonFrame().IsSkeletonInRigFrame());
	TestFalse(TEXT("a mapping of the coarsest LOD makes no verdict"), On.GetHolder().SkeletonFrame.IsSet());
	FPoseAndCurves Source;
	Source.Pose = On.Fixture.PosedSource();
	FAnimNode_RL5 Node;
	On.Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("with the coarsest LOD alone resident the node binds"), Node.IsBound());
	On.Fixture.Evaluate(Node);
	TestTrue(TEXT("with the coarsest LOD alone resident the node evaluates the rig"), FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr);

	if (!On.StandFrom(*this, 0u, Now))
	{
		return false;
	}
	TestTrue(TEXT("LOD 0 arrived: the verdict is the whole rig's, seven bones compared, in the frame"), IsVerdict(On.GetHolder(), 7, 0.0) && On.GetHolder().IsSkeletonInRigFrame());
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	On.Fixture.Evaluate(Node);
	TestTrue(TEXT("LOD 0 arrived: the node stays bound and evaluates"), Node.IsBound() && FRL5SharedRigsTestSeam::GetRigInstance(Node) != nullptr);
	const FRL5PublishedMapping Whole = On.WholeHolder();
	TestTrue(TEXT("the whole image's twin holds the same verdict"), Whole.Mesh.IsValid() && IsVerdict(Whole, 7, 0.0));
	return true;
}

// A refusal once made stands at every LOD: the rig in the other frame than its skeleton, streamed and evicted when
// unused, binds with its coarsest LOD alone, is refused once LOD 0 arrives - seven bones, the angle of the change of
// frame, as its whole image's twin - and stays refused with the same numbers behind the eviction of LOD 0.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SkeletonFrameARefusalOnceMadeStands,
	"RigLogic5.RL5.SkeletonFrame.ARefusalOnceMadeStandsAtEveryLOD",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SkeletonFrameARefusalOnceMadeStands::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::SkeletonFrameTests;

	FMemMark MemMark(FMemStack::Get());
	// The verdict's warning and the node's line at the refusal's evaluation.
	AddExpectedError(TEXT("the skeleton is not in the rig's joint frame"), EAutomationExpectedErrorFlags::Contains, 0);
	FStreamedJoints On;
	const double Now = FApp::GetCurrentTime();
	if (!On.Build(*this, AuthorJoints(*this, true, Joints(), true), NeutralPose(false), EDNA3EvictionPolicy::WhenUnused) || !On.StandFrom(*this, 1u, Now))
	{
		return false;
	}
	FPoseAndCurves Source;
	FAnimNode_RL5 Node;
	On.Fixture.Start(Node, Source);
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("with the coarsest LOD alone resident the node binds"), Node.IsBound() && !On.GetHolder().SkeletonFrame.IsSet());

	if (!On.StandFrom(*this, 0u, Now))
	{
		return false;
	}
	const FString Refused = TEXT("(") + Refusal(7, ReframedAngle) + TEXT(")");
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("LOD 0 arrived: refused, seven bones compared at the angle of the change of frame"), !Node.IsBound() && IsVerdict(On.GetHolder(), 7, ReframedAngle));
	TestEqualSensitive(TEXT("LOD 0 arrived: the debug line"), DebugLineOf(Node, On.Fixture.AnimInstance.Get()), Refused);
	const FRL5PublishedMapping Whole = On.WholeHolder();
	TestTrue(TEXT("the whole image's twin holds the same verdict"), Whole.Mesh.IsValid() && IsVerdict(Whole, 7, ReframedAngle));

	// The binds reported LOD 0: a frame end at Now stamps that report, then LOD 1 alone is reported, far behind the eviction
	// delay: LOD 0 is evicted.
	FRL5SharedRigsTestSeam::AdvanceFrameEnd(*On.Rigs, Now);
	const double Later = Now + 1000.0;
	On.EndFrames(1, Later, [&On]() { return On.Residency->GetStats().FirstResidentRigLOD == 1 && !On.Residency->HasTaskInFlight(); });
	if (!TestTrue(TEXT("premise: LOD 0 is evicted, the rig resident from LOD 1"), On.Residency->GetStats().FirstResidentRigLOD == 1))
	{
		return false;
	}
	FRL5SharedRigsTestSeam::BindAtFrameEnd();
	TestTrue(TEXT("behind the eviction: still refused, the same numbers"), !Node.IsBound() && IsVerdict(On.GetHolder(), 7, ReframedAngle));
	TestEqualSensitive(TEXT("behind the eviction: the debug line"), DebugLineOf(Node, On.Fixture.AnimInstance.Get()), Refused);
	return true;
}

// A refusal is one warning a pair of an asset and a mesh, naming both by path, and one message to the editor's load
// errors behind both tokens: two nodes on one mesh and a node on a second mesh driven by the same asset, bound and
// evaluated twice each, leave two warnings and two messages, one a mesh.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRL5SkeletonFrameARefusalIsOneWarningAPair,
	"RigLogic5.RL5.SkeletonFrame.ARefusalIsOneWarningAndOneLoadErrorsMessageAPairNamingBothPaths",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRL5SkeletonFrameARefusalIsOneWarningAPair::RunTest(const FString& Parameters)
{
	using namespace UE::RL5Module::SkeletonFrameTests;

	FMemMark MemMark(FMemStack::Get());
	// The verdicts' warnings and the nodes' lines at the refusals' evaluations.
	AddExpectedError(TEXT("the skeleton is not in the rig's joint frame"), EAutomationExpectedErrorFlags::Contains, 0);
	FLoggedLines Verdicts(TEXT("the nodes on the mesh pass the source pose through"));
	// From ahead of the mappings: each verdict, and its message, is made where its mapping is taken.
	FMessageLog LoadErrors(TEXT("LoadErrors"));
	const int32 NumBefore = LoadErrors.NumMessages(EMessageSeverity::Warning);
	URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr;
	FMeshOfTheJoints First;
	FMeshOfTheJoints Second;
	// The second mesh binds its own asset, in its frame, ahead of taking the first's.
	if (!TestNotNull(TEXT("the shared rigs"), Rigs) || !First.Build(*this, AuthorJoints(*this, true), NeutralPose(false)) || !Second.Build(*this, AuthorJoints(*this, false), NeutralPose(false)))
	{
		return false;
	}
	Second.UserData->DNA3Asset = First.Asset.Get();
	const TSharedPtr<FRL5SharedRig> Shared = FRL5SharedRigsTestSeam::TakeRig(*Rigs, *First.Asset).Rig;
	if (!TestTrue(TEXT("the second mesh mapped on the first asset's rig"), Shared.IsValid() && PublishedMappingOf(*this, *Shared, *First.Asset, *Second.Mesh, ERL5NameCheck::Compare).IsValid()))
	{
		return false;
	}
	FPoseAndCurves Sources[3];
	FAnimNode_RL5 Nodes[3];
	FMeshOfTheJoints* const Meshes[3] = {&First, &First, &Second};
	for (int32 Index = 0; Index < 3; ++Index)
	{
		Meshes[Index]->Start(Nodes[Index], Sources[Index]);
	}
	for (int32 Pass = 0; Pass < 2; ++Pass)
	{
		for (int32 Each = 0; Each < 3; ++Each)
		{
			FRL5SharedRigsTestSeam::BindAtFrameEnd();
			Meshes[Each]->Evaluate(Nodes[Each]);
		}
	}
	TestTrue(TEXT("no node is bound"), !Nodes[0].IsBound() && !Nodes[1].IsBound() && !Nodes[2].IsBound());
	if (TestEqual(TEXT("one warning a pair"), Verdicts.Lines.Num(), 2))
	{
		const FString AssetPath = First.Asset->GetPathName();
		TestTrue(TEXT("the first pair's warning names its mesh and the asset by path"), Verdicts.Lines[0].Contains(First.Mesh->GetPathName()) && Verdicts.Lines[0].Contains(AssetPath));
		TestTrue(TEXT("the second pair's warning names its mesh and the asset by path"), Verdicts.Lines[1].Contains(Second.Mesh->GetPathName()) && Verdicts.Lines[1].Contains(AssetPath));
	}
	if (!TestEqual(TEXT("one load errors message a pair"), LoadErrors.NumMessages(EMessageSeverity::Warning), NumBefore + 2))
	{
		return true;
	}
	const TArray<TSharedRef<FTokenizedMessage>>& Messages = FModuleManager::LoadModuleChecked<FMessageLogModule>(TEXT("MessageLog")).GetLogListing(TEXT("LoadErrors"))->GetFilteredMessages();
	if (!TestTrue(TEXT("the listing holds the two messages"), Messages.Num() >= 2))
	{
		return true;
	}
	const USkeletalMesh* const PairMeshes[2] = {First.Mesh.Get(), Second.Mesh.Get()};
	for (int32 Pair = 0; Pair < 2; ++Pair)
	{
		bool bMeshToken = false;
		bool bAssetToken = false;
		for (const TSharedRef<IMessageToken>& Token : Messages[Messages.Num() - 2 + Pair]->GetMessageTokens())
		{
			const UObject* Named = Token->GetType() == EMessageToken::Object ? StaticCastSharedRef<FUObjectToken>(Token)->GetObject().Get() : nullptr;
			bMeshToken = bMeshToken || Named == PairMeshes[Pair];
			bAssetToken = bAssetToken || Named == First.Asset.Get();
		}
		TestTrue(TEXT("each pair's message holds its mesh's token and the asset's"), bMeshToken && bAssetToken);
	}
	return true;
}

#endif
