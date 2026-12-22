// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Engine/DeveloperSettings.h"
#include "UObject/PerPlatformProperties.h"

#include "DNA3Asset.h"
#include "RL5Configuration.h"

#include "RL5Settings.generated.h"

class UEnum;

namespace UE::RL5Module::Private
{
	// The value of Enum's enumerator Name names; INDEX_NONE for an empty name and, logged, for one that names none: what
	// a console variable taking an enumerator's name overrides by.
	RL5MODULE_API int64 EnumeratorValueOf(const UEnum& Enum, const FString& Name);
}

UENUM()
enum class ERL5RepresentationPolicy : uint8
{
	// A cook writes compiled units beside the source units; a rig restores its modules from them where they are accepted.
	Compiled UMETA(DisplayName = "Compiled"),
	// A cook writes the source units alone; a rig compiles every module from them.
	Source UMETA(DisplayName = "Source"),
};

UENUM()
enum class ERL5CookedFloatingPointType : uint8
{
	// Half float on a platform outside the Desktop group whose build holds half floats, float on every other.
	Auto UMETA(DisplayName = "Auto"),
	Float UMETA(DisplayName = "Float"),
	HalfFloat UMETA(DisplayName = "Half Float"),
};

// An ERL5CookedFloatingPointType by platform.
USTRUCT()
struct FPerPlatformRL5FloatingPointType : public FPerPlatformInt
{
	GENERATED_BODY()

	FPerPlatformRL5FloatingPointType()
		: FPerPlatformInt(static_cast<int32>(ERL5CookedFloatingPointType::Auto))
	{
	}
};

// An ERL5FloatingPointModel by platform; Precise where it names none.
USTRUCT()
struct FPerPlatformRL5FloatingPointModel : public FPerPlatformInt
{
	GENERATED_BODY()

	FPerPlatformRL5FloatingPointModel()
		: FPerPlatformInt(static_cast<int32>(ERL5FloatingPointModel::Precise))
	{
	}
};

// An ERL5InstructionSet by platform.
USTRUCT()
struct FPerPlatformRL5InstructionSet : public FPerPlatformInt
{
	GENERATED_BODY()

	FPerPlatformRL5InstructionSet()
		: FPerPlatformInt(static_cast<int32>(ERL5InstructionSet::Any))
	{
	}
};

UENUM()
enum class ERL5CookedJointsLayout : uint8
{
	// The set of the platform's processor family stated.
	Auto UMETA(DisplayName = "Automatic"),
	// AVX stated.
	SixteenRows UMETA(DisplayName = "16 Rows"),
	// SSE stated, NEON on an Arm platform.
	EightRows UMETA(DisplayName = "8 Rows"),
	// The set a rig made on the cooking machine runs stated: its platform's Instruction Set, else its family's.
	FollowTheCookingMachine UMETA(DisplayName = "Follow the Cooking Machine"),
};

// What RL5Lib's build for a target platform holds, as its module rules decide: RL5Lib.Build.cs and a platform
// extension's RL5Lib_<platform or group>.Build.cs.
struct FRL5TargetBuild
{
	// RL5_BUILD_WITH_HALF_FLOATS. A build without them restores float units alone: it resolves a half-float request to float.
	bool bHalfFloats = false;
	// Its architectures run x86 or x64 (SSE, AVX, AVX512).
	bool bX86 = false;
	// Its architectures run Arm (NEON). Neither family: Scalar alone.
	bool bArm = false;
};

// An ERL5CookedJointsLayout by platform.
USTRUCT()
struct FPerPlatformRL5JointsLayout : public FPerPlatformInt
{
	GENERATED_BODY()

	FPerPlatformRL5JointsLayout()
		: FPerPlatformInt(static_cast<int32>(ERL5CookedJointsLayout::Auto))
	{
	}
};

// RigLogic 5's project settings: the defaults its console variables override, and every value a cook reads.
// A console variable set by an ini's [ConsoleVariables], the command line, code or the console keeps its value over
// the setting.
UCLASS(MinimalAPI, config = Engine, defaultconfig, meta = (DisplayName = "RigLogic 5"))
class URL5Settings : public UDeveloperSettings
{
	GENERATED_BODY()

public:
	/**
	 * Whether a cook writes compiled units into each DNA3 asset beside its source units, and whether a rig restores its
	 * modules from them. Overridden by the console variable a.RigLogic5.RepresentationPolicy.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Cook")
	ERL5RepresentationPolicy RepresentationPolicy = ERL5RepresentationPolicy::Compiled;

	/**
	 * The floating point type compiled units are cooked in, by platform: Auto, half float on platforms outside the desktop
	 * group whose build holds half floats and float on the others; Float; Half Float, float on a platform whose build holds
	 * none. Of the compiled units only Joints and ML hold values of the type: a game that runs floats restores them
	 * widened from half floats, one that runs half floats narrowed from floats; the others restore as cooked.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Cook")
	FPerPlatformRL5FloatingPointType FloatingPointType;

	/**
	 * The instruction set a cook states for the compiled units, by platform: Automatic, the set of the platform's processor
	 * family, NEON where its build runs Arm (Mac, Android), AVX on x86 and x64, Scalar where it runs neither (Wasm); 16
	 * Rows, AVX; 8 Rows, SSE, NEON on Arm platforms; Follow the Cooking Machine, the set a rig made on the cooking machine
	 * runs, for a cook on the machine that runs the game. A cooking machine that cannot lay the units for that set, or
	 * write them in the floating point type, cooks no compiled unit and says why. A machine whose resolved set lays
	 * another layout restores the Joints units laid again, at every load; the set a platform's machines mostly run
	 * restores them as cooked.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Cook")
	FPerPlatformRL5JointsLayout JointsLayout;

	/**
	 * Seconds a mesh LOD stays in use behind the last frame a node's update reported it in, and a rig no LOD is in use for
	 * stays resident. Overridden by the console variable a.RigLogic5.ResidencyEvictionDelay.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Residency", meta = (Units = "s"))
	float ResidencyEvictionDelay = 2.0f;

	/**
	 * Seconds behind a fetch that did not bring every unit it asked before it is issued again, while a LOD of the rig is
	 * in use; the residency rests through the wait. 0 or less: never issued again, and the residency rests. A change of
	 * the value is read at the residency's next visit: at the latest the first frame end an eviction delay behind the
	 * change. Overridden by the console variable a.RigLogic5.ResidencyRetryDelay.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Residency", meta = (ClampMin = "0", Units = "s"))
	float ResidencyRetryDelay = 5.0f;

	/**
	 * Which LODs of a streamed rig are resident, by platform, of every DNA3 asset whose Override Residency is off: On
	 * Demand, the LOD in use and every coarser one; Eager, every LOD. A cook writes its target's value into each such
	 * asset. Overridden for every asset by the console variable a.RigLogic5.ResidencyPolicy.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Residency")
	FPerPlatformDNA3ResidencyPolicy ResidencyPolicy;

	/**
	 * Under On Demand, by platform, whether finer LODs no character uses are evicted (When Unused) or stay (Never), of
	 * every DNA3 asset whose Override Residency is off; a platform whose Residency Policy is Eager ignores it. Overridden
	 * for every asset by the console variable a.RigLogic5.EvictionPolicy.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Residency")
	FPerPlatformDNA3EvictionPolicy EvictionPolicy;

	/**
	 * Under On Demand, by platform, whether a streamed rig follows the streaming of its meshes, of every DNA3 asset whose
	 * Override Residency is off. When Mesh Streams: while the rig lacks the finest LOD its limit allows, every frame end
	 * reads the streaming state of each mesh holding it and asks the rig LOD of a finer mesh LOD the mesh is streaming in,
	 * so the rig LOD stands when the mesh LOD arrives. Never, the default: no frame end reads it; the finer rig LOD is
	 * asked by the first update at the finer mesh LOD, and until it arrives the character evaluates the coarser rig LOD
	 * it holds. A platform whose Residency Policy is Eager ignores it. A cook writes its target's value into each such
	 * asset. Overridden for every asset by the console variable a.RigLogic5.ReadAheadPolicy.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Residency")
	FPerPlatformDNA3ReadAheadPolicy ReadAheadPolicy;

	/**
	 * Whether an editor hands out a DNA3 asset's image streamed, as a game does. Overridden by the console variable
	 * a.RigLogic5.StreamInEditor.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Residency")
	bool bStreamInEditor = false;

	/**
	 * The widest CPU instruction set a rig's kernels run, by platform: Any, the set of the platform's processor family,
	 * NEON where its build runs Arm, AVX on x86 and x64, Scalar where it runs neither, a wider set run only where it is
	 * named; Scalar; SSE; AVX; AVX512; NEON. A set of a family the platform's build does not run is taken as Any. A game
	 * reads its own platform's; a change cooks no compiled unit again, but the running platform's cooks again every
	 * platform whose Joints Layout follows the cooking machine.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Rig")
	FPerPlatformRL5InstructionSet InstructionSet;

	/**
	 * The minimum rig LOD a platform evaluates, of every DNA3 asset whose Override LOD Limit is off: LOD 0, the default, is
	 * the finest. A cook writes its target's value into each such asset.
	 */
	UPROPERTY(config, EditAnywhere, Category = "LODs", meta = (DisplayName = "Minimum LOD"))
	FPerPlatformInt MinLOD = FPerPlatformInt(FDNA3AssetSettings().MinLOD);

	/**
	 * The maximum rig LOD a platform evaluates, of every DNA3 asset whose Override LOD Limit is off: 255, the default, is
	 * every rig's last LOD. A cook writes its target's value into each such asset, and refuses one coarser than Maximum.
	 */
	UPROPERTY(config, EditAnywhere, Category = "LODs", meta = (DisplayName = "Maximum LOD"))
	FPerPlatformInt MaxLOD = FPerPlatformInt(FDNA3AssetSettings().MaxLOD);

	/**
	 * The floating point model a cook carries and a game requests, by platform: Precise; Fast. This build compiles one
	 * kernel set, which every model runs. A change cooks no compiled unit again.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Rig")
	FPerPlatformRL5FloatingPointModel FloatingPointModel;

	/**
	 * The joint translation a compile from source (an editor's rig, a cook) leaves out below; 0: none. A cooked asset's
	 * restored units keep the thresholds they were cooked at.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Rig", meta = (ClampMin = "0"))
	float TranslationPruningThreshold = 0.0f;

	/**
	 * The joint rotation a compile from source (an editor's rig, a cook) leaves out below; 0: none. A cooked asset's
	 * restored units keep the thresholds they were cooked at.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Rig", meta = (ClampMin = "0"))
	float RotationPruningThreshold = 0.0f;

	/**
	 * The joint scale a compile from source (an editor's rig, a cook) leaves out below; 0: none. A cooked asset's
	 * restored units keep the thresholds they were cooked at.
	 */
	UPROPERTY(config, EditAnywhere, Category = "Rig", meta = (ClampMin = "0"))
	float ScalePruningThreshold = 0.0f;

	virtual FName GetCategoryName() const override;
#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	// The floating point type and model have one value each: a cook writes units in the type and model the game runs. The
	// instruction set has two: one joints layout is restored by more than one set, so the set a cook lays for
	// (GetCookedInstructionSet) is chosen apart from the set the game states (GetInstructionSet).
	// Each value below is of the target platform whose ini platform name is Platform (ITargetPlatform::IniPlatformName).
	// The floating point type a cook for Platform writes compiled units in: Platform's value, Auto resolved by its platform group.
	RL5MODULE_API ERL5FloatingPointType GetFloatingPointType(FName Platform) const;
	// Platform's floating point model; Precise for a value that names no model.
	RL5MODULE_API ERL5FloatingPointModel GetFloatingPointModel(FName Platform) const;
	// The instruction set Platform's rigs are stated to run, never Any: Platform's Instruction Set where that names Scalar or
	// a set of a family its build runs, else the set of its processor family.
	RL5MODULE_API ERL5InstructionSet GetInstructionSet(FName Platform) const;
	// The instruction set a cook for Platform states to the library, never Any: Platform's Joints Layout, Automatic the set
	// of its processor family, Follow the Cooking Machine the set a rig made on this machine runs. The library lays the
	// units for it or refuses.
	RL5MODULE_API ERL5InstructionSet GetCookedInstructionSet(FName Platform) const;
	// What the build of Platform holds, by its entry; a name no entry holds: no half floats and both families. The one
	// statement the storage, the sets and the Joints Layout a cook states read,
	// and through them the cook's Restore check.
	static RL5MODULE_API FRL5TargetBuild OfTargetBuild(FName Platform);
	// Platform's entry, for every platform the engine names; unset where none names it.
	static RL5MODULE_API TOptional<FRL5TargetBuild> FindTargetBuild(FName Platform);
#endif

	// Each setting a console variable overrides becomes that variable's value at the project setting's priority, an
	// enumerator by its name: a setter of higher priority keeps its own. Game thread.
	RL5MODULE_API void SetConsoleVariableDefaults() const;

private:
#if WITH_EDITOR
	// The set of Platform's processor family: NEON where its build runs Arm; else AVX on x86 and x64; else Scalar.
	static ERL5InstructionSet OfProcessorFamily(FName Platform);
#endif
};
