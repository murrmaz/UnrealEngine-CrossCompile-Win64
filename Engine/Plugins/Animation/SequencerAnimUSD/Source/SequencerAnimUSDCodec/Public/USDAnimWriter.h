// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Math/Transform.h"
#include "UObject/NameTypes.h"
#include "UsdWrappers/UsdPrim.h"
#include "UsdWrappers/UsdStage.h"

struct FReferenceSkeleton;
struct FUSDAnimFile;
struct FUSDAnimHeader;
struct FUSDAnimMessages;

#define UE_API SEQUENCERANIMUSDCODEC_API

namespace UE::SequencerAnimUSD
{
	struct FWriteOptions
	{
		/** False authors the baked control attributes without samples, for WriteBakedSamples to fill once they are baked. */
		bool bWriteBakedSamples = true;
	};

	/** Where WriteToStage put the characters, components and baked controls of a file, in model order. Empty paths weren't written. */
	struct FStageLayout
	{
		struct FComponent
		{
			/** The component's public prim; the character prim for the actor root. */
			FString PublicPrim;

			/** The prim of each baked rig. */
			TArray<FString> BakedRigPrims;

			/** Per baked rig, the prim of each baked control. */
			TArray<TArray<FString>> BakedControlPrims;
		};

		struct FCharacter
		{
			FString Prim;
			TArray<FComponent> Components;
		};

		TArray<FCharacter> Characters;
	};

	/** One skeletal mesh curve, with a value per baked frame. */
	struct FBakedCurve
	{
		FName Name;
		TArray<float> Values;
	};

	/** Creates an empty in-memory stage to export into; SaveStage writes it to a file. */
	[[nodiscard]] UE_API UE::FUsdStage CreateExportStage();

	/**
	 * Authors the file's header, prims, source channels and baked controls into the stage's root layer, and sets the stage
	 * metadata: Z up, centimeters, tick-resolution time codes and display-rate frames. Problems go into OutMessages.
	 */
	UE_API bool WriteToStage(const FUSDAnimFile& File, const UE::FUsdStage& Stage, FUSDAnimMessages& OutMessages, const FWriteOptions& Options = FWriteOptions(), FStageLayout* OutLayout = nullptr);

	/** Authors the samples of every baked control and rig component transform into the attributes WriteToStage made with bWriteBakedSamples off. */
	UE_API bool WriteBakedSamples(const FUSDAnimFile& File, const UE::FUsdStage& Stage, const FStageLayout& Layout, FUSDAnimMessages& OutMessages);

	/** Authors a matrix transform op on an Xformable prim: one sample per baked frame, or only a default when every sample is the same. */
	UE_API void WriteBakedTransform(const UE::FUsdStage& Stage, const FString& PrimPath, const FUSDAnimHeader& Header, const TArray<FTransform>& Transforms, FUSDAnimMessages& OutMessages);

	/** Authors each curve as a float sequencerAnim:curves:* attribute on the prim, keeping its name in the attribute's custom data. */
	UE_API void WriteBakedCurves(const UE::FUsdStage& Stage, const FString& PrimPath, const FUSDAnimHeader& Header, const TArray<FBakedCurve>& Curves, FUSDAnimMessages& OutMessages);

	/** Defines a SkelRoot prim under the parent, named after Name and made unique among its children; returns its path, or an empty string. */
	UE_API FString DefineSkelRoot(const UE::FUsdStage& Stage, const FString& ParentPrimPath, const FString& Name);

	/**
	 * Defines Anim (SkelAnimation) under the host prim. With a RefSkeleton it also defines Skel, a Skeleton with the
	 * joints, rest and bind transforms of RefSkeleton, and binds Anim as Skel's animation source.
	 */
	UE_API bool DefineSkeleton(const UE::FUsdStage& Stage, const FString& HostPrimPath, const FReferenceSkeleton* RefSkeleton, UE::FUsdPrim& OutSkeleton, UE::FUsdPrim& OutAnimation, FUSDAnimMessages& OutMessages);

	/** Saves the stage's root layer; the extension picks text (.usda) or binary (.usdc, .usd). */
	UE_API bool SaveStage(const UE::FUsdStage& Stage, const FString& FilePath, FUSDAnimMessages& OutMessages);

	/** CreateExportStage, WriteToStage and SaveStage. */
	UE_API bool WriteFile(const FUSDAnimFile& File, const FString& FilePath, FUSDAnimMessages& OutMessages);
}

#undef UE_API
