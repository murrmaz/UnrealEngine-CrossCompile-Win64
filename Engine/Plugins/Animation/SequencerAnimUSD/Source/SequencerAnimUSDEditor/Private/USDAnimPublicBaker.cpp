// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "USDAnimPublicBaker.h"

#include "Animation/AnimCurveTypes.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "USDAnimWriter.h"
#include "USDMemory.h"
#include "USDSkeletalDataConversion.h"
#include "UsdWrappers/SdfPath.h"
#include "UsdWrappers/UsdPrim.h"

#if USE_USD_SDK
#include "USDPrimConversion.h"
#endif // USE_USD_SDK

namespace UE::SequencerAnimUSD
{
	struct FPublicBaker::FBakers
	{
#if USE_USD_SDK
		TArray<UnrealToUsd::FComponentBaker> Skeletal;
#endif // USE_USD_SDK
	};

	FPublicBaker::FPublicBaker(const UE::FUsdStage& InStage, const FUSDAnimHeader& InHeader)
		: Stage(InStage)
		, Header(InHeader)
		, Bakers(MakeUnique<FBakers>())
	{
	}

	FPublicBaker::~FPublicBaker()
	{
		// Releases the bakers' USD objects with the USD allocator
		FScopedUsdAllocs UsdAllocs;
		Bakers.Reset();
	}

	void FPublicBaker::AddTransform(const FString& PrimPath, const USceneComponent& Component, const USceneComponent* RelativeTo)
	{
		FTransformSource& Source = Transforms.AddDefaulted_GetRef();
		Source.PrimPath = PrimPath;
		Source.Component = &Component;
		Source.RelativeTo = RelativeTo;
		Source.Transforms.Init(FTransform::Identity, Header.BakeFrameCount);
	}

	void FPublicBaker::AddSkeletalMesh(const FString& HostPrimPath, USkeletalMeshComponent& Component, bool bJoints, bool bCurves, FUSDAnimMessages& OutMessages)
	{
		const USkeletalMesh* Mesh = Component.GetSkeletalMeshAsset();
		if (!Mesh || (!bJoints && !bCurves))
		{
			return;
		}

		UE::FUsdPrim SkeletonPrim;
		UE::FUsdPrim AnimationPrim;
		if (!DefineSkeleton(Stage, HostPrimPath, bJoints ? &Mesh->GetRefSkeleton() : nullptr, SkeletonPrim, AnimationPrim, OutMessages))
		{
			return;
		}

		FSkeletalSource& Source = SkeletalMeshes.AddDefaulted_GetRef();
		Source.Component = &Component;
		Source.AnimationPrimPath = AnimationPrim.GetPrimPath().GetString();
		Source.bCurves = bCurves;
#if USE_USD_SDK
		if (bJoints)
		{
			UnrealToUsd::FComponentBaker Baker;
			if (UnrealToUsd::CreateSkeletalAnimationBaker(SkeletonPrim, AnimationPrim, Component, Baker))
			{
				Source.BakerIndex = Bakers->Skeletal.Add(MoveTemp(Baker));
			}
			else
			{
				OutMessages.Warnings.Add(FString::Printf(TEXT("Couldn't bake the joints of skeletal mesh component '%s'"), *Component.GetName()));
			}
		}
#endif // USE_USD_SDK
	}

	void FPublicBaker::Sample(int32 SampleIndex)
	{
		const double TimeCode = Header.GetBakeTime(SampleIndex).AsDecimal();
		for (FSkeletalSource& Source : SkeletalMeshes)
		{
			USkeletalMeshComponent* Component = Source.Component.Get();
			if (!Component)
			{
				continue;
			}
#if USE_USD_SDK
			if (Source.BakerIndex != INDEX_NONE)
			{
				// Also refreshes the component's pose and curves
				Bakers->Skeletal[Source.BakerIndex].BakerFunction(TimeCode);
			}
#endif // USE_USD_SDK
			if (Source.bCurves)
			{
				if (Source.BakerIndex == INDEX_NONE)
				{
					UsdUtils::RefreshSkeletalMeshComponent(*Component);
				}
				SampleCurves(Source, *Component, SampleIndex);
			}
		}

		for (FTransformSource& Source : Transforms)
		{
			const USceneComponent* Component = Source.Component.Get();
			if (!Component || !Source.Transforms.IsValidIndex(SampleIndex))
			{
				continue;
			}
			const USceneComponent* RelativeTo = Source.RelativeTo.Get();
			Source.Transforms[SampleIndex] = RelativeTo
				? Component->GetComponentTransform().GetRelativeTransform(RelativeTo->GetComponentTransform())
				: Component->GetComponentTransform();
		}
	}

	void FPublicBaker::SampleCurves(FSkeletalSource& Source, const USkeletalMeshComponent& Component, int32 SampleIndex)
	{
		const int32 NumSamples = Header.BakeFrameCount;
		const auto StoreValue = [&Source, SampleIndex, NumSamples](FName Name, float Value)
		{
			TArray<float>* Values = Source.Curves.Find(Name);
			if (!Values)
			{
				Values = &Source.Curves.Add(Name);
				Values->SetNumZeroed(NumSamples);
			}
			if (Values->IsValidIndex(SampleIndex))
			{
				(*Values)[SampleIndex] = Value;
			}
		};

		const FBlendedHeapCurve& AnimationCurves = Component.GetAnimationCurves();
		AnimationCurves.ForEachElement([&StoreValue](const UE::Anim::FCurveElement& Element)
		{
			StoreValue(Element.Name, Element.Value);
		});
		// Morph target overrides win over the animation curve of the same name
		for (const TPair<FName, float>& MorphTargetCurve : Component.GetMorphTargetCurves())
		{
			StoreValue(MorphTargetCurve.Key, MorphTargetCurve.Value);
		}
	}

	void FPublicBaker::Author(FUSDAnimMessages& OutMessages)
	{
		for (const FTransformSource& Source : Transforms)
		{
			WriteBakedTransform(Stage, Source.PrimPath, Header, Source.Transforms, OutMessages);
		}
		for (const FSkeletalSource& Source : SkeletalMeshes)
		{
			TArray<FBakedCurve> Curves;
			for (const TPair<FName, TArray<float>>& Curve : Source.Curves)
			{
				Curves.Add({ Curve.Key, Curve.Value });
			}
			Curves.Sort([](const FBakedCurve& A, const FBakedCurve& B)
			{
				return A.Name.LexicalLess(B.Name);
			});
			WriteBakedCurves(Stage, Source.AnimationPrimPath, Header, Curves, OutMessages);
		}
	}
}
