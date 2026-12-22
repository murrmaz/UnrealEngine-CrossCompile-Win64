// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "DNA3ImageExtension.h"
#include "RL5Configuration.h"
#if WITH_EDITOR
#include "Cooker/CookDependency.h"
#include "Cooker/CookDependencyContext.h"
#include "Serialization/CompactBinary.h"
#endif

#include <dna3/Filters.h>
#include <n2io/Filter.h>
#include <riglogic5/riglogic/CompiledUnits.h>
#include <riglogic5/riglogic/Filters.h>

namespace UE::RL5Module::Private
{
	// The one reader of a.RigLogic5.RepresentationPolicy: what a residency made from here on asks a window in, and
	// whether a cook dumps compiled units at all. Game thread.
	RL5MODULE_API rl5::UnitRepresentation RepresentationPolicy();
}

// RigLogic 5's image extension: a member of FRL5Module, registered with FDNA3Module in its StartupModule and
// unregistered in its ShutdownModule. Game thread.
class FRL5ImageExtension final : public IDNA3ImageExtension
{
public:
	// Reads every built-in module's metadata once: the extension's unit types are a table from then on. Game thread.
	RL5MODULE_API FRL5ImageExtension();
	RL5MODULE_API virtual const n2io::ImageFilter* GetInlineUnits() const override;
	// The compiled unit type of every built-in module that dumps one, and the compiled-metadata unit's: the one type the
	// inline units filter admits that DNA3 does not declare. Any thread.
	RL5MODULE_API virtual bool HoldsUnitType(n2io::UnitType Type) const override;
	// URL5Settings' LOD limit and residency pair for PlatformName.
	RL5MODULE_API virtual FDNA3AssetSettings GetProjectSettings(FName PlatformName) const override;
	// URL5SharedRigs::OnImageReplaced, where the engine holds the subsystem.
	RL5MODULE_API virtual void OnImageReplaced(const UDNA3Asset& Asset) const override;
#if WITH_EDITOR
	// The dump of the compiled units under Target's Configuration; NothingToAdd under Source.
	RL5MODULE_API virtual FDNA3CookedImage CookImage(const FDNA3Image& SourceImage, n2io::PersistentId Composition, const ITargetPlatform* Target) const override;
	// rl5::CompiledUnits::validate (Restore) of Cooked under GetDumpConfiguration(Composition, Target), read as stated,
	// passed on Ok with no module adapted: a restore under the cook's own configuration adapts none of its units. A game
	// restores what passes under every set it runs, adapted where the set lays another layout. No rig is made. Game
	// thread.
	RL5MODULE_API virtual FString ValidateCookedImage(const FDNA3Image& Cooked, n2io::PersistentId Composition, const ITargetPlatform* Target) const override;
	// FRL5ResidencyTask::MakeRigUnits of Cooked under the dump configuration, in Compiled, the names' units kept. Game
	// thread.
	RL5MODULE_API virtual TUniquePtr<const n2io::ImageFilter> MakeCompiledRigUnits(const FDNA3LockedImage& Cooked, n2io::PersistentId Composition, const ITargetPlatform* Target) const override;
	// The RigLogic 5 revision, the form of the configuration a cooked package carries, the representation policy and the
	// Configuration a cook for Target dumps by. Game thread.
	RL5MODULE_API virtual FString GetCookKey(const ITargetPlatform* Target) const override;
	// FRL5Configuration's platform configuration for Target, under either representation policy: what a cooked game's rig runs.
	RL5MODULE_API virtual TArray<uint8> GetCookedConfiguration(const ITargetPlatform* Target) const override;
	// What CookImage states for Target, the editor's running platform where Target is null: the platform configuration with the set
	// URL5Settings::GetCookedInstructionSet names, never Any, and the floating point model, which no compiled unit's bytes
	// depend on, at its default: neither the model nor the instruction set a game runs is in GetCookKey.
	static RL5MODULE_API FRL5Configuration GetDumpConfiguration(n2io::PersistentId Composition, const ITargetPlatform* Target);
	// Asset's whole image, locked for this read alone, its composition, the record's key (RecordKeyOf behind ValidateRigNamesHashes) and
	// Mesh's capture; null where the image is not whole, the gate refuses (one Log line) or no key is made. It reads no
	// cook level, policy or setting.
	RL5MODULE_API virtual TUniquePtr<const IDNA3MeshDataInputs> ReadMeshDataInputs(const USkeletalMesh& Mesh, const UDNA3Asset& Asset) const override;
	// The mesh's names record, FRL5MeshNames::ToCooked of Resolve over the image's names, read under a lock of its own,
	// and the mesh's capture under the record's key; empty where a curve's text is too long for a record.
	RL5MODULE_API virtual TArray<uint8> CookMeshData(const IDNA3MeshDataInputs& Inputs) const override;
	// The text HashMeshDataCookDependency hashes, then the record's key and the mesh's: "Rig=<RigDigest> LODs=<NumLODs>
	// Mesh=<MeshNamesDigestOf>", the digests in hex.
	RL5MODULE_API virtual FString GetMeshDataCookKey(const IDNA3MeshDataInputs& Inputs) const override;
	// FRL5MeshNames::FromCooked of Cooked under the record's key and the mesh's capture, the parse a cooked load runs, its
	// refusal as DescribeRecordRefusal states it.
	RL5MODULE_API virtual FString ValidateCookedMeshData(TConstArrayView<uint8> Cooked, const IDNA3MeshDataInputs& Inputs) const override;
	// What a cook of Output for Target depends on. Image: HashCookDependency over Target's platform name;
	// a.RigLogic5.RepresentationPolicy for Target and URL5Settings, which hold the policy and the per-platform values a
	// cooked package carries or dumps by: values a project or a platform sets. A change of a carried value alone saves the
	// package again under the same GetCookKey, its compiled units taken from the derived data cache. MeshData:
	// HashMeshDataCookDependency.
	RL5MODULE_API TArray<UE::Cook::FCookDependency, TInlineAllocator<3>> GetCookDependencies(const ITargetPlatform* Target, EDNA3CookOutput Output) const;
	// The cook dependency function of MeshData: the code a mesh's names record is made by, as the text "N2IO=<revision>
	// DNA3=<revision> Form=<FRL5MeshNames::CookedForm> Rules=<FRL5MeshNames::CookedRules>" (N2IO and DNA3 read the
	// names), the text GetMeshDataCookKey begins with: the cache key and the dependency name the same facts. Args unread.
	static RL5MODULE_API void HashMeshDataCookDependency(FCbFieldViewIterator Args, UE::Cook::FCookDependencyContext& Context);
	// The cook dependency function: the RigLogic 5 revision the compiled units are dumped by, the form of the configuration
	// the package carries, and HashCookResolution of what GetDumpConfiguration and FRL5Configuration's platform configuration resolve for
	// the target whose ITargetPlatform::PlatformName is Args' one string. An incremental cook runs it again over the
	// recorded Args, so a change of the resolution with the settings unchanged cooks the package again; a target the editor
	// does not hold is an error, which cooks it again. Game thread or a parallel game thread.
	static RL5MODULE_API void HashCookDependency(FCbFieldViewIterator Args, UE::Cook::FCookDependencyContext& Context);
	// The resolved values that decide a cooked package's bytes beside the settings: Dumped's floating point type and
	// instruction set (the joints layout), Carried's floating point model and instruction set (the game's).
	static RL5MODULE_API void HashCookResolution(const FRL5Configuration& Dumped, const FRL5Configuration& Carried, UE::Cook::FCookDependencyContext& Context);
	// Declares GetCookDependencies as the save's build dependencies: they change the cooked bytes the save writes, not
	// what a load of the package reads.
	RL5MODULE_API virtual void OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext, EDNA3CookOutput Output) const override;
#endif

private:
	const rl5::InlineUnitsFilter InlineUnits;
	const n2io::UnitTypeFilter DNA3Types;
	const TArray<rl5::UnitType> CompiledUnitTypes;
};
