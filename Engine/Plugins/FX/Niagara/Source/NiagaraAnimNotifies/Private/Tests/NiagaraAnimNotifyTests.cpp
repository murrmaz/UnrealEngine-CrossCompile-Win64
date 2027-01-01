// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "AnimNotify_PlayNiagaraEffect.h"
#include "AnimNotifyState_TimedNiagaraEffect.h"

#include "Animation/AnimNotifyQueue.h"
#include "Animation/AnimSequence.h"
#include "Animation/Skeleton.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkeletalMeshSocket.h"
#include "NiagaraComponent.h"
#include "NiagaraEmitterHandle.h"
#include "NiagaraSystem.h"
#include "PreviewScene.h"
#include "ReferenceSkeleton.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "SkeletalMeshEngineData.h"
#include "Stateless/NiagaraStatelessEmitter.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"

namespace NiagaraAnimNotifyTests
{
	// Lightweight templates are used because their loop behaviour is plain emitter data that a test can
	// check independently of UNiagaraSystem::IsLooping, so a template change cannot make a case vacuous.
	const TCHAR* OneShotTemplatePath = TEXT("/Niagara/DefaultAssets/Templates/Systems/DirectionalBurstLightweight.DirectionalBurstLightweight");
	const TCHAR* LoopingTemplatePath = TEXT("/Niagara/DefaultAssets/Templates/Systems/FountainLightweight.FountainLightweight");

	const FName RootBoneName(TEXT("Root"));
	const FName FxSocketName(TEXT("FxSocket"));

	// The socket sits 50 units above the root bone, whose reference pose is the identity.
	const FVector SocketRelativeLocation(0.0, 0.0, 50.0);

	// The mesh component is placed at (100, 0, 0) and yawed by 90 degrees, so the socket's world transform
	// is location (100, 0, 50) with yaw 90. A yaw of 90 degrees maps +X onto +Y.
	const FVector MeshWorldLocation(100.0, 0.0, 0.0);
	const FRotator MeshWorldRotation(0.0, 90.0, 0.0);

	constexpr double Tolerance = 1.e-3;

	UNiagaraSystem* LoadTemplate(const TCHAR* Path)
	{
		return LoadObject<UNiagaraSystem>(nullptr, Path);
	}

	// Returns true when any lightweight emitter of the system uses the given loop behaviour.
	bool HasLightweightEmitterWithLoopBehavior(const UNiagaraSystem* System, ENiagaraLoopBehavior LoopBehavior)
	{
		if (System == nullptr)
		{
			return false;
		}
		for (const FNiagaraEmitterHandle& Handle : System->GetEmitterHandles())
		{
			if (const UNiagaraStatelessEmitter* Emitter = Handle.GetStatelessEmitter())
			{
				if (Emitter->GetEmitterState().LoopBehavior == LoopBehavior)
				{
					return true;
				}
			}
		}
		return false;
	}

	// One-bone skeletal mesh with one socket, built from scratch so that socket and bone lookups resolve.
	USkeletalMesh* CreateOneBoneMesh()
	{
		USkeleton* Skeleton = NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient);
		{
			FReferenceSkeletonModifier Modifier(Skeleton);
			Modifier.Add(FMeshBoneInfo(RootBoneName, RootBoneName.ToString(), INDEX_NONE), FTransform::Identity);
		}

		FReferenceSkeleton RefSkeleton;
		{
			FReferenceSkeletonModifier Modifier(RefSkeleton, Skeleton);
			Modifier.Add(FMeshBoneInfo(RootBoneName, RootBoneName.ToString(), INDEX_NONE), FTransform::Identity);
		}

		USkeletalMesh* Mesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		FSkeletalMeshEngineData& MeshEngineData = Mesh->GetPartial<FSkeletalMeshEngineData>();
		MeshEngineData.SetSkeleton(Skeleton);
		Mesh->SetRefSkeleton(RefSkeleton);
		Mesh->CalculateInvRefMatrices();

		USkeletalMeshSocket* Socket = NewObject<USkeletalMeshSocket>(Mesh, NAME_None, RF_Transient);
		Socket->SocketName = FxSocketName;
		Socket->BoneName = RootBoneName;
		Socket->RelativeLocation = SocketRelativeLocation;
		Socket->RelativeRotation = FRotator::ZeroRotator;
		Socket->RelativeScale = FVector::OneVector;
		MeshEngineData.AddSocket(Socket);

		return Mesh;
	}

	// Preview world holding one skeletal mesh component that uses the one-bone mesh.
	struct FNotifyWorld
	{
		TUniquePtr<FPreviewScene> Scene;
		TStrongObjectPtr<USkeletalMesh> Mesh;
		TStrongObjectPtr<USkeletalMeshComponent> MeshComponent;
		TStrongObjectPtr<UAnimSequence> Animation;

		void Create()
		{
			Scene = MakeUnique<FPreviewScene>(FPreviewScene::ConstructionValues());
			Mesh.Reset(CreateOneBoneMesh());

			MeshComponent.Reset(NewObject<USkeletalMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient));
			MeshComponent->SetSkeletalMeshAsset(Mesh.Get());
			Scene->AddComponent(MeshComponent.Get(), FTransform(MeshWorldRotation, MeshWorldLocation));

			Animation.Reset(NewObject<UAnimSequence>(GetTransientPackage(), NAME_None, RF_Transient));
			Animation->RateScale = 1.0f;
		}

		void Destroy()
		{
			if (MeshComponent.IsValid())
			{
				TArray<USceneComponent*> Children;
				MeshComponent->GetChildrenComponents(false, Children);
				for (USceneComponent* Child : Children)
				{
					if (IsValid(Child))
					{
						Child->DestroyComponent();
					}
				}
				if (Scene.IsValid())
				{
					Scene->RemoveComponent(MeshComponent.Get());
				}
			}
			Scene.Reset();
			MeshComponent.Reset();
			Mesh.Reset();
			Animation.Reset();
		}

		int32 NumChildren() const
		{
			TArray<USceneComponent*> Children;
			MeshComponent->GetChildrenComponents(false, Children);
			return Children.Num();
		}
	};

	// The fixture mesh has a skeleton and sockets but no render data, which the skeletal mesh component reports
	// when it computes required bones. That warning describes the fixture, not the behaviour under test.
	void ExpectFixtureMeshWarnings(FAutomationTestBase& Test)
	{
		Test.AddExpectedMessage(TEXT("has no render data"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 0, false);
	}

	void NotifyRotationOffsetEdited(UObject* Notify, UClass* Class, FName PropertyName)
	{
		FProperty* Property = FindFProperty<FProperty>(Class, PropertyName);
		check(Property);
		FPropertyChangedEvent Event(Property);
		Notify->PostEditChangeProperty(Event);
	}

	bool GetAutoDestroy(const UNiagaraComponent* Component)
	{
		const FBoolProperty* Property = FindFProperty<FBoolProperty>(UNiagaraComponent::StaticClass(), TEXT("bAutoDestroy"));
		check(Property);
		return Property->GetPropertyValue_InContainer(Component);
	}
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////

BEGIN_DEFINE_SPEC(FNiagaraAnimNotifyPlayEffectSpec, "Niagara.AnimNotifies.PlayEffect",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
	NiagaraAnimNotifyTests::FNotifyWorld World;
	TStrongObjectPtr<UAnimNotify_PlayNiagaraEffect> Notify;
	UNiagaraSystem* OneShotTemplate = nullptr;

	UFXSystemComponent* Fire()
	{
		Notify->Notify(World.MeshComponent.Get(), World.Animation.Get(), FAnimNotifyEventReference());
		return Notify->GetSpawnedEffect();
	}
END_DEFINE_SPEC(FNiagaraAnimNotifyPlayEffectSpec)

void FNiagaraAnimNotifyPlayEffectSpec::Define()
{
	using namespace NiagaraAnimNotifyTests;

	BeforeEach([this]()
	{
		ExpectFixtureMeshWarnings(*this);
		World.Create();
		OneShotTemplate = LoadTemplate(OneShotTemplatePath);
		Notify.Reset(NewObject<UAnimNotify_PlayNiagaraEffect>(World.Animation.Get(), NAME_None, RF_Transient));
		Notify->Template = OneShotTemplate;
	});

	AfterEach([this]()
	{
		Notify.Reset();
		World.Destroy();
	});

	It("Fixture: the one-shot template is loaded and plays once", [this]()
	{
		if (TestNotNull(TEXT("One-shot template loads from /Niagara content"), OneShotTemplate))
		{
			TestTrue(TEXT("One-shot template has a lightweight emitter that plays once"), HasLightweightEmitterWithLoopBehavior(OneShotTemplate, ENiagaraLoopBehavior::Once));
			TestFalse(TEXT("One-shot template has no infinitely looping lightweight emitter"), HasLightweightEmitterWithLoopBehavior(OneShotTemplate, ENiagaraLoopBehavior::Infinite));
		}
		const FTransform SocketWorld = World.MeshComponent->GetSocketTransform(FxSocketName);
		TestTrue(TEXT("Socket world location is the mesh location plus the socket offset"), SocketWorld.GetLocation().Equals(FVector(100.0, 0.0, 50.0), Tolerance));
		TestTrue(TEXT("Socket world rotation is the mesh rotation"), SocketWorld.Rotator().Equals(FRotator(0.0, 90.0, 0.0), Tolerance));
	});

	It("Attached: spawns the template attached to the mesh at SocketName with relative offsets, scale and absolute-scale flag", [this]()
	{
		Notify->Attached = true;
		Notify->SocketName = FxSocketName;
		Notify->LocationOffset = FVector(10.0, 20.0, 30.0);
		Notify->RotationOffset = FRotator(5.0, 15.0, 25.0);
		Notify->Scale = FVector(2.0, 3.0, 4.0);
		Notify->bAbsoluteScale = true;

		UNiagaraComponent* Component = Cast<UNiagaraComponent>(Fire());
		if (!TestNotNull(TEXT("Notify spawns a Niagara component and GetSpawnedEffect returns it"), Component))
		{
			return;
		}
		TestTrue(TEXT("Spawned component plays the notify's template"), Component->GetAsset() == OneShotTemplate);
		TestTrue(TEXT("Spawned component is attached to the mesh component"), Component->GetAttachParent() == World.MeshComponent.Get());
		TestEqual(TEXT("Spawned component is attached at SocketName"), Component->GetAttachSocketName(), FxSocketName);
		TestTrue(TEXT("LocationOffset is the relative location"), Component->GetRelativeLocation().Equals(FVector(10.0, 20.0, 30.0), Tolerance));
		TestTrue(TEXT("RotationOffset is the relative rotation"), Component->GetRelativeRotation().Equals(FRotator(5.0, 15.0, 25.0), Tolerance));
		TestTrue(TEXT("Scale is the relative scale"), Component->GetRelativeScale3D().Equals(FVector(2.0, 3.0, 4.0), Tolerance));
		TestTrue(TEXT("bAbsoluteScale is applied"), Component->IsUsingAbsoluteScale());
	});

	It("Not attached: spawns at the socket world transform combined with the offsets, not attached to the mesh", [this]()
	{
		Notify->Attached = false;
		Notify->SocketName = FxSocketName;
		Notify->LocationOffset = FVector(10.0, 0.0, 0.0);
		Notify->RotationOffset = FRotator(0.0, 30.0, 0.0);
		Notify->Scale = FVector(2.0, 2.0, 2.0);
		Notify->bAbsoluteScale = false;
		NotifyRotationOffsetEdited(Notify.Get(), UAnimNotify_PlayNiagaraEffect::StaticClass(), GET_MEMBER_NAME_CHECKED(UAnimNotify_PlayNiagaraEffect, RotationOffset));

		UNiagaraComponent* Component = Cast<UNiagaraComponent>(Fire());
		if (!TestNotNull(TEXT("Notify spawns a Niagara component and GetSpawnedEffect returns it"), Component))
		{
			return;
		}
		TestTrue(TEXT("Spawned component plays the notify's template"), Component->GetAsset() == OneShotTemplate);
		TestTrue(TEXT("Spawned component is not attached to the mesh component"), Component->GetAttachParent() != World.MeshComponent.Get());
		// Socket at (100, 0, 50) yawed 90: the (10, 0, 0) offset becomes (0, 10, 0) in world space.
		TestTrue(TEXT("World location is the socket location plus the offset rotated by the socket"), Component->GetComponentLocation().Equals(FVector(100.0, 10.0, 50.0), Tolerance));
		TestTrue(TEXT("World rotation is the socket rotation followed by RotationOffset"), Component->GetComponentRotation().Equals(FRotator(0.0, 120.0, 0.0), Tolerance));
		TestTrue(TEXT("Scale is the relative scale"), Component->GetRelativeScale3D().Equals(FVector(2.0, 2.0, 2.0), Tolerance));
		TestFalse(TEXT("bAbsoluteScale false is applied"), Component->IsUsingAbsoluteScale());
	});

	It("Rotation cache: the not-attached spawn uses RotationOffset as rebuilt by PostLoad", [this]()
	{
		Notify->Attached = false;
		Notify->SocketName = FxSocketName;
		Notify->RotationOffset = FRotator(0.0, 45.0, 0.0);
		Notify->PostLoad();

		UFXSystemComponent* Component = Fire();
		if (TestNotNull(TEXT("Notify spawns a component"), Component))
		{
			TestTrue(TEXT("World rotation after PostLoad is the socket yaw 90 plus the offset yaw 45"), Component->GetComponentRotation().Equals(FRotator(0.0, 135.0, 0.0), Tolerance));
		}
	});

	It("Rotation cache: an edit of RotationOffset after load is used by the next not-attached spawn", [this]()
	{
		Notify->Attached = false;
		Notify->SocketName = FxSocketName;
		Notify->RotationOffset = FRotator(0.0, 30.0, 0.0);
		Notify->PostLoad();

		Notify->RotationOffset = FRotator(0.0, 60.0, 0.0);
		NotifyRotationOffsetEdited(Notify.Get(), UAnimNotify_PlayNiagaraEffect::StaticClass(), GET_MEMBER_NAME_CHECKED(UAnimNotify_PlayNiagaraEffect, RotationOffset));

		UFXSystemComponent* Component = Fire();
		if (TestNotNull(TEXT("Notify spawns a component"), Component))
		{
			TestTrue(TEXT("World rotation reflects the edited offset (yaw 90 + 60), not the stale one (yaw 90 + 30)"), Component->GetComponentRotation().Equals(FRotator(0.0, 150.0, 0.0), Tolerance));
		}
	});

	It("Each notify spawns one new component and GetSpawnedEffect returns the latest", [this]()
	{
		Notify->Attached = true;
		const int32 ChildrenBefore = World.NumChildren();
		UFXSystemComponent* First = Fire();
		UFXSystemComponent* Second = Fire();
		TestNotNull(TEXT("First notify spawns"), First);
		TestNotNull(TEXT("Second notify spawns"), Second);
		TestTrue(TEXT("Each notify spawns its own component"), First != Second);
		TestEqual(TEXT("Two notifies add two attached components"), World.NumChildren(), ChildrenBefore + 2);
		TestTrue(TEXT("GetSpawnedEffect returns the latest component"), Notify->GetSpawnedEffect() == Second);
	});
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////

BEGIN_DEFINE_SPEC(FNiagaraAnimNotifyTimedEffectSpec, "Niagara.AnimNotifies.TimedEffect",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
	NiagaraAnimNotifyTests::FNotifyWorld World;
	UNiagaraSystem* LoopingTemplate = nullptr;
	TArray<TStrongObjectPtr<UAnimNotifyState_TimedNiagaraEffect>> Notifies;

	UAnimNotifyState_TimedNiagaraEffect* MakeNotify()
	{
		UAnimNotifyState_TimedNiagaraEffect* NewNotify = NewObject<UAnimNotifyState_TimedNiagaraEffect>(World.Animation.Get(), NAME_None, RF_Transient);
		NewNotify->Template = LoopingTemplate;
		NewNotify->SocketName = NiagaraAnimNotifyTests::FxSocketName;
		Notifies.Emplace(NewNotify);
		return NewNotify;
	}

	void Begin(UAnimNotifyState_TimedNiagaraEffect* InNotify)
	{
		InNotify->NotifyBegin(World.MeshComponent.Get(), World.Animation.Get(), 1.0f, FAnimNotifyEventReference());
	}

	void End(UAnimNotifyState_TimedNiagaraEffect* InNotify)
	{
		InNotify->NotifyEnd(World.MeshComponent.Get(), World.Animation.Get(), FAnimNotifyEventReference());
	}
END_DEFINE_SPEC(FNiagaraAnimNotifyTimedEffectSpec)

void FNiagaraAnimNotifyTimedEffectSpec::Define()
{
	using namespace NiagaraAnimNotifyTests;

	BeforeEach([this]()
	{
		ExpectFixtureMeshWarnings(*this);
		World.Create();
		LoopingTemplate = LoadTemplate(LoopingTemplatePath);
	});

	AfterEach([this]()
	{
		Notifies.Reset();
		World.Destroy();
	});

	It("Fixture: the looping template is loaded and loops", [this]()
	{
		if (TestNotNull(TEXT("Looping template loads from /Niagara content"), LoopingTemplate))
		{
			TestTrue(TEXT("Looping template has an infinitely looping lightweight emitter"), HasLightweightEmitterWithLoopBehavior(LoopingTemplate, ENiagaraLoopBehavior::Infinite));
		}
		TestTrue(TEXT("Mesh component resolves the socket"), World.MeshComponent->DoesSocketExist(FxSocketName));
	});

	It("NotifyBegin spawns a tagged component attached at the socket that GetSpawnedEffect finds", [this]()
	{
		UAnimNotifyState_TimedNiagaraEffect* Notify = MakeNotify();
		Notify->LocationOffset = FVector(1.0, 2.0, 3.0);
		Notify->RotationOffset = FRotator(10.0, 20.0, 30.0);
		Notify->Scale = FVector(3.0, 3.0, 3.0);
		const int32 ChildrenBefore = World.NumChildren();

		Begin(Notify);

		TestEqual(TEXT("NotifyBegin attaches one component to the mesh"), World.NumChildren(), ChildrenBefore + 1);
		UNiagaraComponent* Component = Cast<UNiagaraComponent>(Notify->GetSpawnedEffect(World.MeshComponent.Get()));
		if (!TestNotNull(TEXT("GetSpawnedEffect finds the component spawned by NotifyBegin"), Component))
		{
			return;
		}
		TestTrue(TEXT("Spawned component plays the notify's template"), Component->GetAsset() == LoopingTemplate);
		TestTrue(TEXT("Spawned component is attached to the mesh component"), Component->GetAttachParent() == World.MeshComponent.Get());
		TestEqual(TEXT("Spawned component is attached at SocketName"), Component->GetAttachSocketName(), FxSocketName);
		TestTrue(TEXT("LocationOffset is the relative location"), Component->GetRelativeLocation().Equals(FVector(1.0, 2.0, 3.0), Tolerance));
		TestTrue(TEXT("RotationOffset is the relative rotation"), Component->GetRelativeRotation().Equals(FRotator(10.0, 20.0, 30.0), Tolerance));
		TestTrue(TEXT("Scale is the relative scale"), Component->GetRelativeScale3D().Equals(FVector(3.0, 3.0, 3.0), Tolerance));
		TestEqual(TEXT("Spawned component carries one notify tag"), Component->ComponentTags.Num(), 1);
	});

	It("NotifyEnd with bDestroyAtEnd removes the tag and destroys the component", [this]()
	{
		UAnimNotifyState_TimedNiagaraEffect* Notify = MakeNotify();
		Notify->bDestroyAtEnd = true;
		Begin(Notify);
		UFXSystemComponent* Component = Notify->GetSpawnedEffect(World.MeshComponent.Get());
		if (!TestNotNull(TEXT("NotifyBegin spawns a component"), Component))
		{
			return;
		}
		const int32 ChildrenAfterBegin = World.NumChildren();

		End(Notify);

		TestTrue(TEXT("Component is destroyed at the end"), !IsValid(Component) || Component->IsBeingDestroyed());
		TestEqual(TEXT("Tag is removed at the end"), Component->ComponentTags.Num(), 0);
		TestEqual(TEXT("Component is detached from the mesh at the end"), World.NumChildren(), ChildrenAfterBegin - 1);
		TestNull(TEXT("GetSpawnedEffect finds nothing after the end"), Notify->GetSpawnedEffect(World.MeshComponent.Get()));
	});

	It("NotifyEnd without bDestroyAtEnd removes the tag and deactivates the component, leaving it to auto-destroy", [this]()
	{
		UAnimNotifyState_TimedNiagaraEffect* Notify = MakeNotify();
		Notify->bDestroyAtEnd = false;
		Begin(Notify);
		UNiagaraComponent* Component = Cast<UNiagaraComponent>(Notify->GetSpawnedEffect(World.MeshComponent.Get()));
		if (!TestNotNull(TEXT("NotifyBegin spawns a component"), Component))
		{
			return;
		}
		TestTrue(TEXT("Component is requested active after NotifyBegin"), Component->GetRequestedExecutionState() == ENiagaraExecutionState::Active);

		End(Notify);

		// A soft deactivation lets the live particles finish; the component stays active until the system completes.
		TestTrue(TEXT("Component is not destroyed at the end"), IsValid(Component) && !Component->IsBeingDestroyed());
		TestTrue(TEXT("Component is requested inactive at the end"), Component->GetRequestedExecutionState() == ENiagaraExecutionState::Inactive);
		TestTrue(TEXT("Component auto-destroys once its systems finish"), GetAutoDestroy(Component));
		TestEqual(TEXT("Tag is removed at the end"), Component->ComponentTags.Num(), 0);
		TestNull(TEXT("GetSpawnedEffect finds nothing after the end"), Notify->GetSpawnedEffect(World.MeshComponent.Get()));
	});

	It("Two notify instances on one mesh each find and clean up only their own component", [this]()
	{
		UAnimNotifyState_TimedNiagaraEffect* First = MakeNotify();
		UAnimNotifyState_TimedNiagaraEffect* Second = MakeNotify();
		First->bDestroyAtEnd = true;
		Second->bDestroyAtEnd = true;
		Begin(First);
		Begin(Second);

		UFXSystemComponent* FirstComponent = First->GetSpawnedEffect(World.MeshComponent.Get());
		UFXSystemComponent* SecondComponent = Second->GetSpawnedEffect(World.MeshComponent.Get());
		if (!TestNotNull(TEXT("First notify finds its component"), FirstComponent) || !TestNotNull(TEXT("Second notify finds its component"), SecondComponent))
		{
			return;
		}
		TestTrue(TEXT("Each notify finds a different component"), FirstComponent != SecondComponent);

		End(First);

		TestTrue(TEXT("The first notify's component is destroyed"), !IsValid(FirstComponent) || FirstComponent->IsBeingDestroyed());
		TestTrue(TEXT("The second notify's component survives the first notify's end"), IsValid(SecondComponent) && !SecondComponent->IsBeingDestroyed());
		TestTrue(TEXT("The second notify still finds its own component"), Second->GetSpawnedEffect(World.MeshComponent.Get()) == SecondComponent);
	});

	It("Validation: no spawn when the socket or bone does not exist on the mesh", [this]()
	{
		UAnimNotifyState_TimedNiagaraEffect* Notify = MakeNotify();
		Notify->SocketName = FName(TEXT("NoSuchSocket"));
		const int32 ChildrenBefore = World.NumChildren();
		Begin(Notify);
		TestEqual(TEXT("No component is attached for a missing socket"), World.NumChildren(), ChildrenBefore);
		TestNull(TEXT("GetSpawnedEffect is null for a missing socket"), Notify->GetSpawnedEffect(World.MeshComponent.Get()));
		End(Notify);
	});

	It("Validation: a bone name is accepted in place of a socket", [this]()
	{
		UAnimNotifyState_TimedNiagaraEffect* Notify = MakeNotify();
		Notify->SocketName = RootBoneName;
		Notify->bDestroyAtEnd = true;
		Begin(Notify);
		TArray<USceneComponent*> Children;
		World.MeshComponent->GetChildrenComponents(false, Children);
		if (TestEqual(TEXT("A bone name spawns one attached component"), Children.Num(), 1))
		{
			TestEqual(TEXT("Component is attached at the bone"), Children[0]->GetAttachSocketName(), RootBoneName);
		}
		End(Notify);
	});

	It("Rate scale: with bApplyRateScaleAsTimeDilation the component's time dilation is the animation RateScale", [this]()
	{
		World.Animation->RateScale = 2.0f;
		UAnimNotifyState_TimedNiagaraEffect* Dilated = MakeNotify();
		Dilated->bApplyRateScaleAsTimeDilation = true;
		Dilated->bDestroyAtEnd = true;
		UAnimNotifyState_TimedNiagaraEffect* Plain = MakeNotify();
		Plain->bApplyRateScaleAsTimeDilation = false;
		Plain->bDestroyAtEnd = false;
		Begin(Dilated);
		Begin(Plain);

		UNiagaraComponent* DilatedComponent = Cast<UNiagaraComponent>(Dilated->GetSpawnedEffect(World.MeshComponent.Get()));
		UNiagaraComponent* PlainComponent = Cast<UNiagaraComponent>(Plain->GetSpawnedEffect(World.MeshComponent.Get()));
		if (!TestNotNull(TEXT("Dilated notify spawns"), DilatedComponent) || !TestNotNull(TEXT("Plain notify spawns"), PlainComponent))
		{
			return;
		}
		TestEqual(TEXT("Time dilation equals RateScale when applied"), DilatedComponent->GetCustomTimeDilation(), 2.0f);
		TestEqual(TEXT("Time dilation stays 1 when not applied"), PlainComponent->GetCustomTimeDilation(), 1.0f);
		TestFalse(TEXT("bDestroyAtEnd true spawns a component that does not auto-destroy"), GetAutoDestroy(DilatedComponent));
		TestTrue(TEXT("bDestroyAtEnd false spawns a component that auto-destroys"), GetAutoDestroy(PlainComponent));
	});
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////

BEGIN_DEFINE_SPEC(FNiagaraAnimNotifyTimedEffectAdvancedSpec, "Niagara.AnimNotifies.TimedEffectAdvanced",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI)
	NiagaraAnimNotifyTests::FNotifyWorld World;
	TStrongObjectPtr<UAnimNotifyState_TimedNiagaraEffectAdvanced> Notify;

	void Begin(float TotalDuration)
	{
		Notify->NotifyBegin(World.MeshComponent.Get(), World.Animation.Get(), TotalDuration, FAnimNotifyEventReference());
	}

	void Tick(float DeltaTime)
	{
		Notify->NotifyTick(World.MeshComponent.Get(), World.Animation.Get(), DeltaTime, FAnimNotifyEventReference());
	}

	void End()
	{
		Notify->NotifyEnd(World.MeshComponent.Get(), World.Animation.Get(), FAnimNotifyEventReference());
	}

	float Progress()
	{
		return Notify->GetNotifyProgress(World.MeshComponent.Get());
	}
END_DEFINE_SPEC(FNiagaraAnimNotifyTimedEffectAdvancedSpec)

void FNiagaraAnimNotifyTimedEffectAdvancedSpec::Define()
{
	using namespace NiagaraAnimNotifyTests;

	BeforeEach([this]()
	{
		ExpectFixtureMeshWarnings(*this);
		World.Create();
		Notify.Reset(NewObject<UAnimNotifyState_TimedNiagaraEffectAdvanced>(World.Animation.Get(), NAME_None, RF_Transient));
		Notify->Template = LoadTemplate(LoopingTemplatePath);
		Notify->SocketName = FxSocketName;
		Notify->bDestroyAtEnd = true;
	});

	AfterEach([this]()
	{
		Notify.Reset();
		World.Destroy();
	});

	It("Progress is elapsed time scaled by RateScale over the notify duration", [this]()
	{
		World.Animation->RateScale = 2.0f;
		Notify->bApplyRateScaleToProgress = true;
		Begin(1.0f);
		TestNotNull(TEXT("NotifyBegin spawns a component"), Notify->GetSpawnedEffect(World.MeshComponent.Get()));
		TestEqual(TEXT("Progress starts at 0"), Progress(), 0.0f, 1.e-4f);
		Tick(0.125f);
		TestEqual(TEXT("0.125 s at RateScale 2 of a 1 s notify is 0.25"), Progress(), 0.25f, 1.e-4f);
		Tick(0.125f);
		TestEqual(TEXT("0.25 s at RateScale 2 of a 1 s notify is 0.5"), Progress(), 0.5f, 1.e-4f);
		UNiagaraComponent* Component = Cast<UNiagaraComponent>(Notify->GetSpawnedEffect(World.MeshComponent.Get()));
		if (!TestNotNull(TEXT("The notify owns a Niagara component"), Component))
		{
			return;
		}
		bool bProgressValid = false;
		const float ForwardedProgress = Component->GetVariableFloat(Notify->NotifyProgressUserParameter, bProgressValid);
		TestTrue(TEXT("NotifyTick forwards a valid user progress parameter"), bProgressValid);
		TestEqual(TEXT("The component receives the notify progress"), ForwardedProgress, 0.5f, 1.e-4f);
		Tick(1.0f);
		TestEqual(TEXT("Progress is clamped to 1"), Progress(), 1.0f, 1.e-4f);
		End();
	});

	It("Progress ignores RateScale when bApplyRateScaleToProgress is false", [this]()
	{
		World.Animation->RateScale = 2.0f;
		Notify->bApplyRateScaleToProgress = false;
		Begin(2.0f);
		Tick(0.5f);
		TestEqual(TEXT("0.5 s of a 2 s notify is 0.25 regardless of RateScale"), Progress(), 0.25f, 1.e-4f);
		End();
	});

	It("Progress advances for a reversed animation (negative RateScale)", [this]()
	{
		World.Animation->RateScale = -2.0f;
		Notify->bApplyRateScaleToProgress = true;
		Begin(1.0f);
		Tick(0.125f);
		TestEqual(TEXT("0.125 s at RateScale -2 of a 1 s notify is 0.25"), Progress(), 0.25f, 1.e-4f);
		End();
	});

	It("Progress is tracked per mesh component and dropped at NotifyEnd", [this]()
	{
		USkeletalMeshComponent* OtherMesh = NewObject<USkeletalMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient);
		OtherMesh->SetSkeletalMeshAsset(World.Mesh.Get());
		World.Scene->AddComponent(OtherMesh, FTransform::Identity);

		Notify->bApplyRateScaleToProgress = false;
		Begin(1.0f);
		Notify->NotifyBegin(OtherMesh, World.Animation.Get(), 1.0f, FAnimNotifyEventReference());
		Tick(0.5f);
		Notify->NotifyTick(OtherMesh, World.Animation.Get(), 0.25f, FAnimNotifyEventReference());

		TestEqual(TEXT("First mesh progress is its own elapsed time"), Progress(), 0.5f, 1.e-4f);
		TestEqual(TEXT("Second mesh progress is its own elapsed time"), Notify->GetNotifyProgress(OtherMesh), 0.25f, 1.e-4f);

		End();
		TestEqual(TEXT("Progress entry is removed at NotifyEnd"), Progress(), 0.0f, 1.e-4f);
		TestEqual(TEXT("Ending one mesh leaves the other mesh's progress"), Notify->GetNotifyProgress(OtherMesh), 0.25f, 1.e-4f);

		Notify->NotifyEnd(OtherMesh, World.Animation.Get(), FAnimNotifyEventReference());
		World.Scene->RemoveComponent(OtherMesh);
	});
}

/////////////////////////////////////////////////////////////////////////////////////////////////////////

BEGIN_DEFINE_SPEC(FNiagaraAnimNotifyLoadUpgradeSpec, "Niagara.AnimNotifies.LoadUpgrade",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

	// Saves Source with the current versions and loads it into Target, reporting the given
	// FFortniteMainBranchObjectVersion to the loading code.
	void SaveAndLoad(UObject* Source, UObject* Target, int32 FortniteMainBranchVersion)
	{
		TArray<uint8> Bytes;
		{
			FMemoryWriter Writer(Bytes);
			FObjectAndNameAsStringProxyArchive Archive(Writer, false);
			Source->Serialize(Archive);
		}
		FMemoryReader Reader(Bytes);
		FObjectAndNameAsStringProxyArchive Archive(Reader, true);
		Archive.SetCustomVersion(FFortniteMainBranchObjectVersion::GUID, FortniteMainBranchVersion, TEXT("FortniteMainBranchObjectVersion"));
		Target->Serialize(Archive);
	}
END_DEFINE_SPEC(FNiagaraAnimNotifyLoadUpgradeSpec)

void FNiagaraAnimNotifyLoadUpgradeSpec::Define()
{
	It("Data saved before AnimNotifyAddRateScale loads with bApplyRateScaleToProgress false", [this]()
	{
		UAnimNotifyState_TimedNiagaraEffectAdvanced* Source = NewObject<UAnimNotifyState_TimedNiagaraEffectAdvanced>(GetTransientPackage(), NAME_None, RF_Transient);
		Source->bApplyRateScaleToProgress = true;

		UAnimNotifyState_TimedNiagaraEffectAdvanced* Old = NewObject<UAnimNotifyState_TimedNiagaraEffectAdvanced>(GetTransientPackage(), NAME_None, RF_Transient);
		SaveAndLoad(Source, Old, FFortniteMainBranchObjectVersion::AnimNotifyAddRateScale - 1);
		TestFalse(TEXT("Older data does not apply RateScale to progress"), Old->bApplyRateScaleToProgress);

		UAnimNotifyState_TimedNiagaraEffectAdvanced* Current = NewObject<UAnimNotifyState_TimedNiagaraEffectAdvanced>(GetTransientPackage(), NAME_None, RF_Transient);
		SaveAndLoad(Source, Current, FFortniteMainBranchObjectVersion::AnimNotifyAddRateScale);
		TestTrue(TEXT("Data at AnimNotifyAddRateScale keeps bApplyRateScaleToProgress"), Current->bApplyRateScaleToProgress);
		Source->bApplyRateScaleToProgress = false;
		Current->bApplyRateScaleToProgress = true;
		SaveAndLoad(Source, Current, FFortniteMainBranchObjectVersion::AnimNotifyAddRateScale);
		TestFalse(TEXT("Current-version data preserves a saved false value"), Current->bApplyRateScaleToProgress);
	});

	It("PostLoad maps the deprecated bEnableNormalizedNotifyProgress false to progress type None", [this]()
	{
		UAnimNotifyState_TimedNiagaraEffectAdvanced* Disabled = NewObject<UAnimNotifyState_TimedNiagaraEffectAdvanced>(GetTransientPackage(), NAME_None, RF_Transient);
		Disabled->NotifyProgressType = ENiagaraAnimNotifyProgressType::Forward;
		Disabled->bEnableNormalizedNotifyProgress_DEPRECATED = false;
		Disabled->PostLoad();
		TestTrue(TEXT("Deprecated flag false becomes progress type None"), Disabled->NotifyProgressType == ENiagaraAnimNotifyProgressType::None);

		UAnimNotifyState_TimedNiagaraEffectAdvanced* Enabled = NewObject<UAnimNotifyState_TimedNiagaraEffectAdvanced>(GetTransientPackage(), NAME_None, RF_Transient);
		Enabled->NotifyProgressType = ENiagaraAnimNotifyProgressType::Reverse;
		Enabled->bEnableNormalizedNotifyProgress_DEPRECATED = true;
		Enabled->PostLoad();
		TestTrue(TEXT("Deprecated flag true keeps the progress type"), Enabled->NotifyProgressType == ENiagaraAnimNotifyProgressType::Reverse);
	});
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
