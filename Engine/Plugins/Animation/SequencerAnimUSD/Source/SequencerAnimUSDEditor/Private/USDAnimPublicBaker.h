// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Containers/UnrealString.h"
#include "Math/Transform.h"
#include "Templates/UniquePtr.h"
#include "UObject/NameTypes.h"
#include "UObject/WeakObjectPtr.h"
#include "USDAnimTypes.h"
#include "UsdWrappers/UsdStage.h"

class USceneComponent;
class USkeletalMeshComponent;

namespace UE::SequencerAnimUSD
{
	/**
	 * Bakes the public data that isn't in the FUSDAnimFile model into an export stage: character and component transforms,
	 * skeletons through Epic's skeletal animation baker, and skeletal mesh curves. Add the sources once the file's prims are
	 * written, call Sample after the sequence is evaluated at each baked frame, then Author.
	 */
	class FPublicBaker
	{
	public:
		FPublicBaker(const UE::FUsdStage& InStage, const FUSDAnimHeader& InHeader);
		~FPublicBaker();

		FPublicBaker(const FPublicBaker&) = delete;
		FPublicBaker& operator=(const FPublicBaker&) = delete;

		/** Bakes the component's transform onto the prim, relative to RelativeTo, or in world space without it. */
		void AddTransform(const FString& PrimPath, const USceneComponent& Component, const USceneComponent* RelativeTo);

		/**
		 * Bakes a skeletal mesh under the host prim: with bJoints, Skel and Anim with its joints and morph target weights
		 * (Epic's skeletal animation baker); with bCurves, every curve it evaluates as an attribute of Anim.
		 */
		void AddSkeletalMesh(const FString& HostPrimPath, USkeletalMeshComponent& Component, bool bJoints, bool bCurves, FUSDAnimMessages& OutMessages);

		bool IsEmpty() const
		{
			return Transforms.IsEmpty() && SkeletalMeshes.IsEmpty();
		}

		/** Reads every source, once the sequence has been evaluated at the baked sample. */
		void Sample(int32 SampleIndex);

		/** Authors the buffered transforms and curves into the stage. */
		void Author(FUSDAnimMessages& OutMessages);

	private:
		struct FTransformSource
		{
			FString PrimPath;
			TWeakObjectPtr<const USceneComponent> Component;
			TWeakObjectPtr<const USceneComponent> RelativeTo;
			TArray<FTransform> Transforms;
		};

		struct FSkeletalSource
		{
			TWeakObjectPtr<USkeletalMeshComponent> Component;
			FString AnimationPrimPath;
			bool bCurves = false;
			/** Index in the Epic bakers, or INDEX_NONE when the joints aren't baked. */
			int32 BakerIndex = INDEX_NONE;
			TMap<FName, TArray<float>> Curves;
		};

		/** Epic's bakers, which hold USD objects. */
		struct FBakers;

		void SampleCurves(FSkeletalSource& Source, const USkeletalMeshComponent& Component, int32 SampleIndex);

		UE::FUsdStage Stage;
		FUSDAnimHeader Header;
		TArray<FTransformSource> Transforms;
		TArray<FSkeletalSource> SkeletalMeshes;
		TUniquePtr<FBakers> Bakers;
	};
}
