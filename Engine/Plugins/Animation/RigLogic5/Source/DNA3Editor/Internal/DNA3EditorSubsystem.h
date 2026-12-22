// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "DNA3ScriptResult.h"
#include "EditorSubsystem.h"
#include "RL5ResidencyStats.h"
#include "RL5ScriptResult.h"
#include "UObject/ObjectMacros.h"

#include "DNA3EditorSubsystem.generated.h"

class UDNA3Asset;
class UDNA3ImportOptions;
class USkeletalMesh;

// The plugin's editor calls for scripts: unreal.get_editor_subsystem(unreal.DNA3EditorSubsystem). Every call runs on
// the game thread alone: off it the result says NotOnGameThread, an awaitable call returns null, and nothing is done. A reporting call returns a
// refused subject as its result and raises only for misuse; an operation raises every refusal, its message the
// status name first. Holds no member.
UCLASS(MinimalAPI)
class UDNA3EditorSubsystem : public UEditorSubsystem
{
	GENERATED_BODY()

public:
	// Validation and import: the file's bytes and the asset's image go through FDNA3Image::Import's gates.

	// Tiers empty: an import's (All, then Semantic); Semantic adds the structural mask. MaxNumIssues below 1 is
	// InvalidArgument, above 100000 held to 100000.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3ScriptResult ValidateFile(const FString& Filename, const TArray<EDNA3ValidationTier>& Tiers, int32 MaxNumIssues = 1000);

	// ValidateFile's tiers over the asset's image as it stands; a unit the tiers need that is not resident is
	// ImageStreamed.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3ScriptResult ValidateAsset(const UDNA3Asset* Asset, const TArray<EDNA3ValidationTier>& Tiers, int32 MaxNumIssues = 1000);

	// The one asset Options name (null: the defaults) imported from Filename at DestinationPath/AssetName, as the import
	// that asks nobody makes it, into the UDNA3Asset already there or a new one; the package is left dirty and unsaved.
	// The report is the validation of that asset's image as stored, or the coordinate system conversion's refusal, empty
	// where another step ahead of it refused: an Error in an asset not named refuses nothing.
	// Completed inside the call.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API UDNA3AsyncResult* ImportFile(const FString& Filename, const FString& DestinationPath, const FString& AssetName, const UDNA3ImportOptions* Options);

	// The import data and the image's header-level numbers; no typed read beyond those the asset's own gates passed.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3AssetMetadata GetMetadata(const UDNA3Asset* Asset);

	// A whole image's bytes as they stand, written to Filename, which an import reads back; the asset passes the
	// editor's export permission (IAssetTools::CanExportAssets) and an existing file is replaced only where it is
	// writable. An operation: every refusal raises; the result carries the status for a C++ caller.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3ScriptResult ExportImage(const UDNA3Asset* Asset, const FString& Filename);

	// The stats UE::RL5Module::GetResidencyStats hands out, AssetPath virtual; NoResidency where none of the asset stands
	// (none is made).
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FRL5ResidencyStatsResult GetResidencyStats(const UDNA3Asset* Asset);

	// The records a.RigLogic5.ListResidencies prints, of the residencies whose asset passes the folder permission list,
	// each AssetPath virtual.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FRL5ResidencyListResult ListResidencyStats();

	// Asset attached to Mesh by the conversion's attach step, the mesh's package left dirty and unsaved; Mesh must pass
	// the writable folder list and Asset the folder list. An operation: every refusal raises.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3ScriptResult AttachToSkeletalMesh(UDNA3Asset* Asset, USkeletalMesh* Mesh);

	// Mesh's DNA3 user data removed behind its Modify, its legacy user data left; a mesh carrying none is Ok and left
	// as it was. An operation: every refusal raises.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3ScriptResult DetachFromSkeletalMesh(USkeletalMesh* Mesh);

	// The DNA3 asset Mesh's user data names; a mesh carrying none is Ok. Mesh is not const: the engine's user data lookup
	// is not.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3AttachedAssetResult GetAttachedAsset(USkeletalMesh* Mesh);

	// The per-platform settings and the cook preflight. Platform names a platform or a platform group the engine's
	// platform registry holds, NAME_None the defaults. A write is the details panel's edit of the property, or the Project
	// Settings panel's, in one transaction; a value it refuses writes nothing. A write's result names the asset it
	// changed; one that finds nothing to change is Ok and names none.

	// The effective settings of Asset for Platform: UDNA3Asset::SettingsOf.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3SettingsResult GetSettings(const UDNA3Asset* Asset, FName Platform);

	// Override Residency on and the asset's own three policies for Platform. EagerEvictsNever for Eager beside WhenUnused.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3ScriptResult SetResidency(UDNA3Asset* Asset, FName Platform, EDNA3ResidencyPolicy ResidencyPolicy, EDNA3EvictionPolicy EvictionPolicy, EDNA3ReadAheadPolicy ReadAheadPolicy);

	// NAME_None: Override Residency off, the project's policies apply; a platform: its own three removed, the asset's
	// defaults apply to it, refused while the switch is off (the panel's rows are disabled then).
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3ScriptResult ClearResidency(UDNA3Asset* Asset, FName Platform);

	// Override LOD Limit on and the asset's own pair for Platform: each a LOD of the asset's rig or 255, its last;
	// LODLimitReversed where MinLOD is coarser than MaxLOD.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3ScriptResult SetLODLimit(UDNA3Asset* Asset, FName Platform, int32 MinLOD, int32 MaxLOD);

	// ClearResidency's two cases for the LOD limit.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3ScriptResult ClearLODLimit(UDNA3Asset* Asset, FName Platform);

	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3ScriptResult SetCookedContent(UDNA3Asset* Asset, FName Platform, EDNA3CookedContent CookedContent);

	// The project's settings for Platform, as an asset whose switches are off resolves them.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3SettingsResult GetProjectSettings(FName Platform);

	// The project's three residency policies for Platform, written to its default config file.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3ScriptResult SetProjectResidency(FName Platform, EDNA3ResidencyPolicy ResidencyPolicy, EDNA3EvictionPolicy EvictionPolicy, EDNA3ReadAheadPolicy ReadAheadPolicy);

	// The project's pair for Platform, each 0 to 255, written to its default config file.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3ScriptResult SetProjectLODLimit(FName Platform, int32 MinLOD, int32 MaxLOD);

	// What the import dialog lists of Filename under Options (null: the defaults), and whether an import of it may go
	// ahead; nothing is imported.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3SourceMetadata ReadFile(const FString& Filename, const UDNA3ImportOptions* Options);

	// The Content Browser's reimport of Asset from the file it records, asking nobody. Completed inside the call.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API UDNA3AsyncResult* Reimport(UDNA3Asset* Asset);

	// CookRefused, Message UDNA3Asset::PreflightCook's refusal, where a cook for the target platform Platform names
	// would fail Asset's save.
	UFUNCTION(meta = (PythonCallable), Category = "RigLogic 5")
	DNA3EDITOR_API FDNA3ScriptResult PreflightCook(UDNA3Asset* Asset, FName Platform);
};
