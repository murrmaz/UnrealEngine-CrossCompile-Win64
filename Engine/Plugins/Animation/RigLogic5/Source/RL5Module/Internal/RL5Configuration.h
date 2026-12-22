// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Misc/Optional.h"
#include "UObject/ObjectMacros.h"

#include <n2io/PersistentId.h>
#include <riglogic5/riglogic/Configuration.h>

#include "RL5Configuration.generated.h"

class ITargetPlatform;
class UDNA3Asset;

// The CPU kernel variant, a ceiling: Any picks the widest set the build and the machine support,
// a set either lacks runs the widest one below it that both support.
UENUM(BlueprintType)
enum class ERL5InstructionSet : uint8
{
	Any,
	Scalar,
	SSE,
	AVX,
	AVX512,
	NEON,
};

UENUM(BlueprintType)
enum class ERL5FloatingPointType : uint8
{
	Float,
	HalfFloat,
};

// The model a rig requests and a cook carries. RL5Lib compiles one kernel set, under the target's floating point
// flags: every request evaluates with it, and rl5::Configuration::active answers Default.
UENUM(BlueprintType)
enum class ERL5FloatingPointModel : uint8
{
	Default UMETA(Hidden),
	Precise,
	Fast,
};

// What a rig is created with, read once at FRL5RigLogic::Create; default-constructed it is the library's default
// configuration, each member initialized from it. No shipped rig runs one: OfAsset sets the floating point type, model
// and instruction set from the cooked bytes or the settings.
struct FRL5Configuration
{
	// The first byte of ToCookedConfiguration's bytes, the form of the rest: stepped on any change of what they carry or
	// of their order. OfAsset reads no other form; the cook key and the cook's record hold it, so a step cooks again.
	enum : uint8
	{
		CookedConfigurationForm = 1
	};

	FRL5Configuration() = default;
	// URL5Settings' project-wide values (the pruning thresholds) and Composition, each value URL5Settings sets by platform
	// at its default.
	explicit RL5MODULE_API FRL5Configuration(n2io::PersistentId Composition);
#if WITH_EDITOR
	// The settings' configuration of Composition with URL5Settings' values for Target, the platform the editor runs on
	// where Target is null: the floating point type, model and instruction set a rig for Target runs, which a cook for
	// Target carries in the asset.
	RL5MODULE_API FRL5Configuration(n2io::PersistentId Composition, const ITargetPlatform* Target);
#endif
	// The configuration a rig of Asset runs: the settings' configuration of its composition with the values its cooked
	// package carries in CookedConfigurationForm; else the platform configuration for Running where Running is named (an
	// editor names the platform it runs on, a build without the editor none); else unset, and no rig of Asset is made: no
	// build macro stands in for the platform's setting. A named function, not a constructor: it may make none.
	static RL5MODULE_API TOptional<FRL5Configuration> OfAsset(const UDNA3Asset& Asset, const ITargetPlatform* Running);
	// CookedConfigurationForm, then the floating point type, model and instruction set, one byte each in that order: what
	// a cooked asset carries.
	RL5MODULE_API TArray<uint8> ToCookedConfiguration() const;
	// This configuration with the instruction set, floating point type and model a rig under it runs on this machine and
	// build (rl5::Configuration::active): no rig is made.
	RL5MODULE_API FRL5Configuration Resolved() const;

	float TranslationPruningThreshold = rl5::Configuration().translationPruningThreshold;
	float RotationPruningThreshold = rl5::Configuration().rotationPruningThreshold;
	float ScalePruningThreshold = rl5::Configuration().scalePruningThreshold;
	// Default-constructed, raw controls are the inputs; the id of a GUI-to-raw mapping set makes GUI controls the inputs.
	n2io::PersistentId GUIMapping;
	// Default-constructed, the image's fragments are on one LOD axis; the id of a composition the image holds
	// makes the rig's axis the composing asset's, each other asset evaluated at the LOD the composition
	// pairs with the rig's.
	n2io::PersistentId Composition;
	ERL5InstructionSet InstructionSet = static_cast<ERL5InstructionSet>(rl5::Configuration().cpu.instructionSet);
	ERL5FloatingPointType FloatingPointType = static_cast<ERL5FloatingPointType>(rl5::Configuration().cpu.floatingPointType);
	ERL5FloatingPointModel FloatingPointModel = static_cast<ERL5FloatingPointModel>(rl5::Configuration().cpu.floatingPointModel);
	bool bPrefetch = rl5::Configuration().cpu.prefetch;
};
