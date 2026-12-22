// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "DNA3Asset.h"
#include "Containers/ArrayView.h"
#include "Containers/IndirectArray.h"
#include "Misc/Optional.h"
#include "Serialization/BulkData.h"
#include "Templates/SharedPointer.h"

#include <dna3/DNA.h>
#include <n2io/Filter.h>
#include <n2io/Image.h>

class FArchive;
class FDNA3Image;
class IDNA3ImageExtension;
class UObject;

// The image's bytes from ImageOffset to the next range's, held from PayloadOffset on by the bulk payload of the LOD
// Payload, or by the inline data where Payload is INDEX_NONE; where Payload is NoBytes, held by nothing: a range a cook
// for a game left out, or an inline range released, which no read reaches.
struct FDNA3StoredRange
{
	enum : int32
	{
		NoBytes = INDEX_NONE - 1
	};

	uint64 ImageOffset = 0;
	uint64 PayloadOffset = 0;
	int32 Payload = INDEX_NONE;
};

namespace UE::DNA3Module
{
	// The (mesh, channel) pairs a rig names its morph targets by: of the schema's geometry, the one type outside the
	// runtime preset a game reads.
	inline constexpr n2io::UnitType MeshChannelsUnitType = dna3::units::meshBlendShapeChannelMapping;

	// The unit types a game's rig reads: DNA3's runtime preset, MeshChannelsUnitType, and a type the extension states as
	// its own (null: none). A type DNA3 does not declare is a rig's only there. By type alone. The presets are read once,
	// at the making: a filter asked per unit holds one. The maker hands the extension, so any thread asks.
	class FRigUnitTypes
	{
	public:
		DNA3MODULE_API explicit FRigUnitTypes(const IDNA3ImageExtension* InExtension);
		DNA3MODULE_API bool Holds(n2io::UnitType Type) const;

	private:
		const n2io::UnitTypeFilter DNA3Types;
		const n2io::UnitTypeFilter RuntimeTypes;
		const IDNA3ImageExtension* const Extension;
	};

	// Whether a cook for a target giving these ITargetPlatform answers reads what an editor reads, and so keeps everything
	// whatever its CookedContent names: an editor platform's target requires no cooked data; a cooked editor's requires it
	// and allows editor objects.
	constexpr bool ReadsWhatAnEditorReads(bool bRequiresCookedData, bool bAllowsEditorObjects)
	{
		return !bRequiresCookedData || bAllowsEditorObjects;
	}
}

// The range holding an image byte, and the bytes it holds from that byte on.
struct FDNA3FoundRange
{
	const FDNA3StoredRange* Range = nullptr;
	uint64 Size = 0;
};

// The stored layout: the inline data (the manifest and every inline unit), one bulk payload per LOD N (the units whose
// coarsest LOD active, by the fragment's stated LOD sets, is N; the last LOD's also those active at none), and ranges covering the image once, in order, each payload's bytes one behind
// another, a range with no bytes holding none. The one other shape is the image of no bytes. A payload's length is the
// engine's bulk data header's, untrusted.
class FDNA3ImageBulkData
{
public:
	DNA3MODULE_API FDNA3ImageBulkData();

	// Null for a streamed image, an image of no bytes, and one whose layout a load would refuse. Every unit Kept does not
	// keep, an inline one apart, lies in a range with no bytes; no residency fetches one. CompiledRigUnits: under Compiled,
	// the units kept beside the rig unit types, asked of each fragment as fetch asks it; null under Compiled: no layout is
	// made. Every entry stays in the manifest. Game thread.
	static DNA3MODULE_API TSharedPtr<FDNA3ImageBulkData> Create(const FDNA3Image& Image, EDNA3CookedContent Kept = EDNA3CookedContent::Everything, const n2io::ImageFilter* CompiledRigUnits = nullptr);

	// A load judges the layout's own bytes here; against the image's manifest, which only the gated first inline range
	// gives, the layout is refused once, by GateUnitExtents at the streaming load that gates it, and nowhere else: every
	// reader presumes the layout the class states. Each read is held to what the archive says it holds, ahead of any
	// allocation; where it says nothing, buffers grow with what it gives.
	// A refused load leaves no bytes and GetLoadError, the archive in error but for Owner's linker, left at the export's end.
	// Layout is the asset's FDNA3AssetCustomVersion as its caller read it: a cooked load of any but LatestVersion, an
	// editor's of any outside InitialVersion to LatestVersion, refuses ahead of every read. A save writes the latest and
	// reads no Layout.
	DNA3MODULE_API void Serialize(FArchive& Ar, UObject* Owner, int32 Layout);
	// A sentence that names what fixes it; empty where the layout stands.
	DNA3MODULE_API const FString& GetLoadError() const;
	// The end of a sentence refusing a stored image: "cook it again" where the build requires cooked data, "import or
	// convert the asset again" in an editor.
	static DNA3MODULE_API const TCHAR* WhatFixesIt();

	// Releases the inline ranges holding inline units alone, which the committed fetch copied and no unload drops: each
	// holds no bytes from then on, and the layout is no longer the one its package stores. The asset's alone, where no package of it is saved
	// (a cooked game), ahead of its image's hand-out, and only behind a streaming load handed GetFirstInlineRange, whose
	// gate the walk of the manifest's entries stands behind. Game thread.
	DNA3MODULE_API void ReleaseInlineData();
	// The refusal of a layout no Create writes: a listed unit of a Required type that does not lie whole in the first
	// inline range, or else one that is not inline and does not lie whole in one range; empty where the layout stands.
	// Asked behind the gate of the first inline range a streaming load was handed, ahead of ReleaseInlineData; empty
	// behind it. Game thread.
	FString GateUnitExtents() const;
	// False where a listed unit of a rig unit type (FRigUnitTypes of Extension) that is not inline lies in a range with no
	// bytes: a cook kept Compiled units only. Asked behind GateUnitExtents' pass, which makes the range of a unit's first
	// byte the unit's, ahead of ReleaseInlineData; true behind it. Game thread.
	DNA3MODULE_API bool HoldsEveryRigUnit(const IDNA3ImageExtension* Extension) const;

	DNA3MODULE_API int64 GetImageSize() const;
	// False where a range holds no bytes: the image does not read whole from the layout.
	DNA3MODULE_API bool HoldsEveryByte() const;
	// The image's bytes from its first to the end of range 0, where range 0 is inline data not released: what a streaming
	// load is handed, which gates the manifest they start with itself. Create's range 0 holds the manifest and every
	// Required unit (the index orders units by type, the schema's Required types lowest, an extension's above the
	// schema's). Empty for an image of no bytes and behind ReleaseInlineData.
	DNA3MODULE_API TConstArrayView<uint8> GetFirstInlineRange() const;
	DNA3MODULE_API TConstArrayView<uint8> GetInlineData() const;
	DNA3MODULE_API int32 GetNumPayloads() const;
	// Payload is a range's, never INDEX_NONE.
	DNA3MODULE_API const FByteBulkData& GetPayload(int32 Payload) const;
	DNA3MODULE_API TConstArrayView<FDNA3StoredRange> GetRanges() const;
	// None at and past the image's end.
	DNA3MODULE_API TOptional<FDNA3FoundRange> FindRange(uint64 ImageOffset) const;
	// False where the payload runs past the end of the file holding it, or the load knows no length of that file: the
	// engine completes such a read as done with the bytes never written, so none is issued. Payload is never INDEX_NONE.
	DNA3MODULE_API bool IsHeldToItsFile(int32 Payload) const;

private:
	// For ReadWhole alone; a class's friendship is no narrower.
	friend class UDNA3Asset;
	friend struct FDNA3AssetTestSeam;

	// None where the payloads do not sum to the image, a range holds no bytes or a read fails. Blocks its caller (an
	// editor's PostLoad) until the reads land: the image is handed out whole.
	TOptional<TArray<uint8>> ReadWhole() const;

	static FString LoadErrorOf(const TCHAR* Fault);

	// Visit(Entry, bInline, Found) for each entry of the manifest in range 0, bInline whether its type is inline, Found
	// FindRange of its first byte. Over range 0 alone, which the streaming load was handed and gated.
	template <typename FVisit>
	void ForEachEntry(FVisit&& Visit) const;

	// Validates the layout as an untrusted package holds it, ImageSize as it was read, and derives ImageSize and
	// FirstInlineRangeSize: the first fault's sentence, empty where the layout stands. What the inline data's bytes say is
	// the streaming load's to gate.
	FString Validate();

	TArray<uint8> InlineData;
	TIndirectArray<FByteBulkData> Payloads;
	TArray<FDNA3StoredRange> Ranges;
	FString LoadError;
	// Stored behind the ranges.
	int64 ImageSize = 0;
	int32 FirstInlineRangeSize = 0;
	// A payload's own file's length (the package's file, a separate file or an I/O store chunk), as its read handle gave
	// it at the load; below zero where it gave none or the payload has no file. Indexed as Payloads. Not stored.
	TArray<int64> FileLengths;
};
