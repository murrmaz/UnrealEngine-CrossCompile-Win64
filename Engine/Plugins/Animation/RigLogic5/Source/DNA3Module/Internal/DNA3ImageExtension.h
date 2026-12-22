// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "DNA3Asset.h"
#if WITH_EDITOR
#include "Cooker/CookEvents.h"
#endif

#include <n2io/Filter.h>
#include <n2io/Image.h>
#include <n2io/PersistentId.h>

class FDNA3Image;
class FDNA3LockedImage;
class ITargetPlatform;
class USkeletalMesh;

#if WITH_EDITOR
// What an image extension made of a cook's image.
enum class EDNA3CookStatus : uint8
{
	// Bytes is the image to store, the extension's units written into it.
	Cooked,
	// The extension adds nothing for the target: the source image is stored.
	NothingToAdd,
	// Error says why: the source image is stored.
	Refused,
	// The source image fails the extension's own gates, Message the refusal: the image is not cooked, its save fails
	// with it.
	ImageRefused,
};

// What a cook writes that an image extension's cook dependencies are declared for.
enum class EDNA3CookOutput : uint8
{
	// A DNA3 asset's cooked image: CookImage's bytes, GetCookedConfiguration's.
	Image,
	// A skeletal mesh's cooked DNA3 user data: CookMeshData's bytes.
	MeshData,
};

struct FDNA3CookedImage
{
	EDNA3CookStatus Status = EDNA3CookStatus::NothingToAdd;
	// Empty but where Status is Cooked.
	TArray<uint8> Bytes;
	// Refused, ImageRefused: why; empty under the other statuses.
	FString Message;
};

// What an image extension reads of a mesh and its DNA3 asset once a cook of the mesh's data, opaque to DNA3: the one
// value the key, the check and the build of that data are made from, held for that cook alone and handed back to the
// extension that made it.
class IDNA3MeshDataInputs
{
public:
	virtual ~IDNA3MeshDataInputs() = default;
};
#endif

// What the asset asks of a module that adds its own units to a DNA3 image. One stands at a time, registered through FDNA3Module::RegisterImageExtension.
class IDNA3ImageExtension
{
public:
	virtual ~IDNA3ImageExtension() = default;
	// The whole inline set, by unit type alone: the one filter asked, so it admits DNA3's Required units as well as the extension's own;
	// never null, held by the extension. Game thread.
	virtual const n2io::ImageFilter* GetInlineUnits() const = 0;
	// Whether Type is one of the extension's own unit types, by type alone: a rig's unit where DNA3 does not declare it.
	// Any thread.
	virtual bool HoldsUnitType(n2io::UnitType Type) const = 0;
	// The project's values for PlatformName (its defaults' for NAME_None) of the pairs a DNA3 asset whose override switch
	// is off takes; the class defaults where the extension holds none. Game thread.
	virtual FDNA3AssetSettings GetProjectSettings(FName PlatformName) const
	{
		return FDNA3AssetSettings();
	}
	// Asset replaced the image GetImage hands out, or wrote its composition: what was made of either is stale. Game thread.
	virtual void OnImageReplaced(const UDNA3Asset& Asset) const
	{
	}
#if WITH_EDITOR
	// The cook's image for Target: SourceImage, a whole image, with the extension's units written into each fragment. Game thread.
	virtual FDNA3CookedImage CookImage(const FDNA3Image& SourceImage, n2io::PersistentId Composition, const ITargetPlatform* Target) const = 0;
	// Empty where Cooked, a whole cooked image for Target that the derived data cache held or CookImage built, holds the
	// extension's units as a game of this build restores them; else why not. The one check of the extension's units that
	// both pass ahead of their store: a cached image it refuses is cooked again, a built one is not stored. Game thread.
	virtual FString ValidateCookedImage(const FDNA3Image& Cooked, n2io::PersistentId Composition, const ITargetPlatform* Target) const
	{
		return FString();
	}
	// The units a rig over Cooked restoring its compiled units reads for Target at every LOD of the rig, each fragment at
	// the own LODs those pair under Composition; null where the extension states none. It does not outlive Cooked. Game thread.
	virtual TUniquePtr<const n2io::ImageFilter> MakeCompiledRigUnits(const FDNA3LockedImage& Cooked, n2io::PersistentId Composition, const ITargetPlatform* Target) const
	{
		return nullptr;
	}
	// Everything CookImage's bytes for Target depend on beside the image and the composition, as text: a part of the
	// derived data cache's key of the cooked image. Game thread.
	virtual FString GetCookKey(const ITargetPlatform* Target) const = 0;
	// What the extension resolved for Target that a cooked game cannot resolve itself, at most 255 bytes, empty for
	// nothing: the cooked asset stores it, in its cooked package alone, whatever CookImage made;
	// UDNA3Asset::GetCookedConfiguration hands it back. Game thread.
	virtual TArray<uint8> GetCookedConfiguration(const ITargetPlatform* Target) const
	{
		return TArray<uint8>();
	}
	// What the extension reads of Mesh, which carries Asset in its DNA3 user data, and of Asset's whole image for one cook
	// of the mesh's data; null where it makes none for them: no key is made and no cache asked. Game thread.
	virtual TUniquePtr<const IDNA3MeshDataInputs> ReadMeshDataInputs(const USkeletalMesh& Mesh, const UDNA3Asset& Asset) const
	{
		return nullptr;
	}
	// What the extension makes of Inputs, ReadMeshDataInputs' of this extension, that a cooked game reads beside the
	// cooked image: the mesh's cooked package stores it, in its user data's cooked form alone; empty for nothing. The
	// same bytes for every target. Game thread.
	virtual TArray<uint8> CookMeshData(const IDNA3MeshDataInputs& Inputs) const
	{
		return TArray<uint8>();
	}
	// Everything CookMeshData's bytes of Inputs depend on, as text: the derived data cache's key of the cooked mesh
	// data. Empty: no cache is asked. Game thread.
	virtual FString GetMeshDataCookKey(const IDNA3MeshDataInputs& Inputs) const
	{
		return FString();
	}
	// Empty where Cooked, mesh data the derived data cache held or CookMeshData built, is what a cooked game takes for the
	// mesh and asset Inputs were read of; else why not. The one check both pass ahead of their store: a cached one it
	// refuses is cooked again, a built one is neither put nor written. Game thread.
	virtual FString ValidateCookedMeshData(TConstArrayView<uint8> Cooked, const IDNA3MeshDataInputs& Inputs) const
	{
		return FString();
	}
	// Declares what Output's bytes depend on - the code they are made by, the settings and console variables read for
	// the cook's target - as the package's own cook dependencies: a change of one cooks again the packages it reaches, on
	// the platforms it reaches.
	virtual void OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext, EDNA3CookOutput Output) const
	{
	}
#endif
};
