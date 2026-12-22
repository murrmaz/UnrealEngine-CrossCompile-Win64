// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Containers/ArrayView.h"
#include "DNA3AssetFactory.h"
#include "DNA3CoordinateSystem.h"
#include "Misc/Optional.h"
#include "UObject/ObjectMacros.h"
#include "UObject/PerPlatformProperties.h"

#include "DNA3LegacyDNAConverter.generated.h"

class FFeedbackContext;
class UDNA3Asset;
class USkeletalMesh;
struct FDNAConfig;

namespace dna3tools
{
	class Report;
}

// What a conversion of one legacy object is to make, as Preflight found it; finding it made and changed no package.
struct FDNA3LegacyPreflight
{
	// The object converted from: the UDNA asset a mesh's UDNAAssetUserData names, else the object itself (a UDNA, or
	// a mesh carrying the older UDNAAsset). Null where it holds no legacy DNA.
	UObject* ConvertedFrom = nullptr;
	// <ConvertedFrom's name>_DNA3, and its long package name beside ConvertedFrom.
	FString Name;
	FString PackageName;
	// The conversion of ConvertedFrom that bears the name already, in memory or loaded from disk; null where none stands.
	UDNA3Asset* Earlier = nullptr;
	// The meshes Attach takes: for a UDNA asset, the mesh preflighted where it names it and, under bAttachEveryMesh,
	// each skeletal mesh whose UDNAAssetUserData names it among the registry's referencers of its package, each
	// loaded; for a mesh carrying the older UDNAAsset, that mesh.
	TArray<USkeletalMesh*> Meshes;
	// The legacy DNA converted in memory, past the load and structural gates: the semantic validation judges the import's
	// image as stored.
	FDNA3ImportSource Source;
	// The system ConvertedFrom's legacy configuration names; unset where it names none.
	TOptional<FDNA3CoordinateSystem> Configured;
	// The line of the check that refused, as logged; empty where every check passed.
	FString Refusal;
};

// A legacy configuration's per-platform LOD limit as a DNA3 asset's, platform by platform. The legacy reader loads from
// "Max LOD" (0 loads LOD 0, the finest) to "Min LOD" (the coarsest): MaxLODPerPlatform is MinLOD ("Minimum LOD"),
// MinLODPerPlatform MaxLOD ("Maximum LOD"). A value the legacy reader's 16 bits take past 254, -1 among them, is
// 255: every rig's last LOD.
struct FDNA3LegacyLODLimit
{
	FPerPlatformInt MinLOD;
	FPerPlatformInt MaxLOD;
};

namespace UE::DNA3Converter
{
	DNA3CONVERTER_API FDNA3LegacyLODLimit LODLimitOf(const FDNAConfig& Config);
	// "Minimum LOD <default>[, <platform> <value>...], Maximum LOD ...", platforms by name; empty where Limit is a new
	// DNA3 asset's own.
	DNA3CONVERTER_API FString DescribeCarried(const FDNA3LegacyLODLimit& Limit);
	// A legacy conversion's Report as the import of Source says it: each entry of a type stating that the image holds
	// other than the file - Content, Repair, Loss - one Warning line through Warn naming Source.Filename, the entry's type,
	// code and text; each other entry, a form of what the file states or a finding the import's own validation reports,
	// one Verbose log line; the entries counted by type into Source.Conversion. The import goes ahead either way.
	DNA3CONVERTER_API void LogConversionReport(FDNA3ImportSource& Source, const dna3tools::Report& Report, FFeedbackContext* Warn = nullptr);
}

// How a legacy DNA is converted and attached.
USTRUCT(BlueprintType)
struct FDNA3LegacyConversionConfig
{
	GENERATED_BODY()

	DNA3CONVERTER_API FDNA3LegacyConversionConfig();

	// The tolerance, in the rig's own units, of the half-rotation rewrite the conversion runs; 0 or more.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "RigLogic 5")
	float HalfRotationTolerance;

	// Runs dna3algo's PruneDeltas at zero thresholds over the converted image.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "RigLogic 5")
	bool bPruneDeltas = false;

	// Attach leaves a mesh's legacy user data beside the DNA3 user data it adds; unset, it removes it, and a legacy
	// node or control rig unit on that mesh finds no DNA from then on.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "RigLogic 5")
	bool bKeepLegacyUserData = false;

	// A file is checked out, and a new one marked for add, through the editor's revision control provider where one
	// is enabled; unset, or with none enabled, a read-only file is refused and nothing is made writable.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "RigLogic 5")
	bool bUseSourceControl = true;

	// Preflight lists every mesh naming the legacy asset; unset, the mesh preflighted alone, as the Content Browser
	// entry converts what was selected.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "RigLogic 5")
	bool bAttachEveryMesh = false;
};

// What ConvertAndAttach did with one preflighted legacy object.
struct FDNA3LegacyConversion
{
	FDNA3ImportResult Imported;
	// Imported.Asset's package saved: no mesh is attached otherwise.
	bool bSaved = false;
	// Of the preflight's meshes, those attached, in their order; a mesh Attach refused is left out.
	TArray<USkeletalMesh*> Attached;
};

namespace UE::DNA3Converter
{
	// A factory whose import asks nobody, in the transient package: under a commandlet or a script no dialog opens.
	DNA3CONVERTER_API UDNA3AssetFactory* MakeFactoryAskingNobody();
}

// A legacy DNA of the RigLogic plugin converted through DNA3Tools and imported as a file's image is, saved, and
// attached to the meshes that name it: Preflight, then Convert and Save, then Attach a mesh at a time.
class FDNA3LegacyDNAConverter
{
public:
	FDNA3LegacyConversionConfig ConversionConfig;

	// A UDNA asset, or a skeletal mesh carrying one in its asset user data (UDNAAssetUserData, or the older UDNAAsset).
	DNA3CONVERTER_API static bool HasLegacyDNA(UObject* LegacyObject);
	// The system the configuration names under the Transform policy, with every axis a direction, every rotation
	// a direction and a winding: the system the legacy rig evaluates in, not always the one its reader declares.
	// Axes that span no system are named as they stand, for the conversion's own verdict.
	DNA3CONVERTER_API static TOptional<FDNA3CoordinateSystem> ConfiguredSystemOf(const FDNAConfig& Config);
	// LegacyDNA, as its binary stream writer gives it, converted with the half-rotation rewrite whatever the
	// library's default, then validated as ReadSource validates an image; Name names it in the log.
	DNA3CONVERTER_API FDNA3ImportSource ConvertSource(const FString& Name, TConstArrayView<uint8> LegacyDNA, FFeedbackContext* Warn = nullptr) const;

	// Every check of a conversion of LegacyObject ahead of any change: its legacy DNA and reader; the name beside
	// ConvertedFrom free, or borne by an earlier conversion of the same object, in memory or in a package standing on
	// disk; the conversion and the validation in memory; the earlier conversion's file and each mesh's writable, or
	// open for check-out. The first refusal is logged to Warn and stops the checks.
	DNA3CONVERTER_API FDNA3LegacyPreflight Preflight(UObject* LegacyObject, FFeedbackContext* Warn = nullptr) const;
	// The preflight's source through Factory.ImportInteractive into its name beside ConvertedFrom, offered in the
	// system the configuration names, else the one the DNA declares. No asset, and no package made or changed, for a
	// refused preflight. Saves nothing; the asset's package is left dirty.
	DNA3CONVERTER_API FDNA3ImportResult Convert(const FDNA3LegacyPreflight& Checked, UDNA3AssetFactory& Factory, FFeedbackContext* Warn = nullptr) const;
	// Preflight of LegacyObject, then Convert.
	DNA3CONVERTER_API FDNA3ImportResult Convert(UObject* LegacyObject, UDNA3AssetFactory& Factory, FFeedbackContext* Warn = nullptr) const;
	// Asset's package saved to its file where the package is dirty or the file absent, an existing file checked out
	// first; then the file marked for add where revision control does not hold it. False, one line to Warn, where the
	// check-out, the save or the add failed.
	DNA3CONVERTER_API bool Save(UDNA3Asset& Asset, FFeedbackContext* Warn = nullptr) const;
	// Mesh's file checked out, a UDNA3AssetUserData naming Asset added, the legacy user data removed unless
	// bKeepLegacyUserData, and the mesh's package saved; a mesh carrying all that already is left as it is. False, one
	// line to Warn and the mesh's user data in memory as it was, where the check-out or the save failed.
	DNA3CONVERTER_API bool Attach(UDNA3Asset& Asset, USkeletalMesh& Mesh, FFeedbackContext* Warn = nullptr) const;
	// Convert of a preflight, Save, then Attach of each of its meshes behind the save: what the Content Browser entry
	// does with each object selected, and a script's conversion. Nothing for a refused preflight.
	DNA3CONVERTER_API FDNA3LegacyConversion ConvertAndAttach(const FDNA3LegacyPreflight& Checked, UDNA3AssetFactory& Factory, FFeedbackContext* Warn = nullptr) const;
};
