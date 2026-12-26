// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SaveContext.h"

#include "Algo/AnyOf.h"
#include "Algo/Find.h"
#include "Algo/Unique.h"
#include "Cooker/CookDependency.h"
#include "Interfaces/ITargetPlatform.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/PackageAccessTracking.h"
#include "Misc/Parse.h"
#include "Misc/PathViews.h"
#include "Serialization/PackageWriter.h"
#include "String/Find.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/PreloadDependencyWalker.h"
#include "UObject/UObjectGlobals.h"

TArray<ESaveRealm> FSaveContext::GetHarvestedRealmsToSave()
{
	TArray<ESaveRealm> HarvestedContextsToSave;
	if (IsCooking())
	{
		HarvestedContextsToSave.Add(ESaveRealm::Game);
		if (IsSaveOptional())
		{
			HarvestedContextsToSave.Add(ESaveRealm::Optional);
		}
	}
	else
	{
		HarvestedContextsToSave.Add(ESaveRealm::Editor);
	}
	return HarvestedContextsToSave;
}

UE::Cook::FTargetPlatformCapabilities::FTargetPlatformCapabilities(const ITargetPlatform* TargetPlatform)
{
	if (TargetPlatform)
	{
		bAllowsEditorObjects = TargetPlatform->AllowsEditorObjects();
		bServerOnly = TargetPlatform->IsServerOnly();
		bClientOnly = TargetPlatform->IsClientOnly();
	}
}

FSaveContext::FSaveContext(UPackage* InPackage, UObject* InAsset, const TCHAR* InFilename, const FSavePackageArgs& InSaveArgs)
	: Package(InPackage)
	, Asset(InAsset)
	, Filename(InFilename)
	, SaveArgs(InSaveArgs)
	, PackageWriter(InSaveArgs.SavePackageContext ? InSaveArgs.SavePackageContext->PackageWriter : nullptr)
	, ObjectSavePackageSerializeContext(ObjectSaveContext)
	, ArchiveSavePackageData(ObjectSavePackageSerializeContext, nullptr, nullptr)
	, TargetCapabilities(InSaveArgs.GetTargetPlatform())
{
	// Assumptions & checks
	check(InPackage);
	check(InFilename);
	// if we are cooking we should be doing it in the editor and with a PackageWriter
	check(!IsCooking() || WITH_EDITOR);
	checkf(!IsCooking() || PackageWriter, TEXT("Cook saves require an IPackageWriter"));

	// Store initial state
	InitialPackageFlags = Package->GetPackageFlags();

	SaveArgs.TopLevelFlags = UE::SavePackageUtilities::NormalizeTopLevelFlags(SaveArgs.TopLevelFlags, IsCooking());
	if (PackageWriter)
	{
		bIgnoreHeaderDiffs = SaveArgs.SavePackageContext->PackageWriterCapabilities.bIgnoreHeaderDiffs;
	}

	// if the asset wasn't provided, fetch it from the package
	if (Asset == nullptr)
	{
		Asset = InPackage->FindAssetInPackage();
	}

	TargetPackagePath = FPackagePath::FromLocalPath(InFilename);
	if (TargetPackagePath.GetHeaderExtension() == EPackageExtension::Unspecified)
	{
		TargetPackagePath.SetHeaderExtension(EPackageExtension::EmptyString);
	}

	const ITargetPlatform* TargetPlatform = SaveArgs.GetTargetPlatform();
	bCanUseUnversionedPropertySerialization = CanUseUnversionedPropertySerialization(TargetPlatform);
	bTextFormat = FString(Filename).EndsWith(FPackageName::GetTextAssetPackageExtension()) || FString(Filename).EndsWith(FPackageName::GetTextMapPackageExtension());
	static const IConsoleVariable* FixupStandaloneFlags = IConsoleManager::Get().FindConsoleVariable(TEXT("save.FixupStandaloneFlags"));
	if (FixupStandaloneFlags)
	{
		bIsFixupStandaloneFlags = FixupStandaloneFlags->GetInt() != 0;
	}
	bCacheLookups = UE::CoreUObject::Private::IsCookLookupCacheEnabled();
	if (IsCooking())
	{
		static const IConsoleVariable* CookDisplayMode = IConsoleManager::Get().FindConsoleVariable(TEXT("cook.displaymode"));
		if (CookDisplayMode)
		{
			CookProgressDisplayMode = CookDisplayMode->GetInt();
		}
	}

	ObjectSaveContext.Set(InPackage, TargetPlatform, TargetPackagePath, SaveArgs.SaveFlags);
	if (SaveArgs.ArchiveCookData)
	{
		ObjectSaveContext.CookType = SaveArgs.ArchiveCookData->CookContext.GetCookType();
		ObjectSaveContext.CookingDLC = SaveArgs.ArchiveCookData->CookContext.GetCookingDLC();
#if WITH_EDITOR
		ObjectSaveContext.CookInfo = SaveArgs.ArchiveCookData->CookContext.GetCookInfo();
#endif
	}
	ArchiveSavePackageData.TargetPlatform = ObjectSaveContext.TargetPlatform;
	ArchiveSavePackageData.CookContext = SaveArgs.ArchiveCookData ? &SaveArgs.ArchiveCookData->CookContext : nullptr;
	if (SaveArgs.InOutSaveOverrides)
	{
		ObjectSaveContext.SaveOverrides = MoveTemp(*SaveArgs.InOutSaveOverrides);
	}
	ObjectSaveContext.PackageWriter = PackageWriter;
	if (PackageWriter)
	{
		ObjectSaveContext.bDeterminismDebug = SaveArgs.SavePackageContext->PackageWriterCapabilities.bDeterminismDebug;
	}

	// Setup the harvesting flags and generate the context for harvesting the package
	SetupHarvestingRealms();
}

FSaveContext::~FSaveContext()
{
	if (bPostSaveRootRequired && Asset)
	{
		UE::SavePackageUtilities::CallPostSaveRoot(Asset, ObjectSaveContext, bNeedPreSaveCleanup);
	}

	// Move the SaveOverrides that we copied and/or modified onto our ObjectSaveContext back to the
	// InOut SaveOverrides parameter on the SaveArgs.
	if (SaveArgs.InOutSaveOverrides)
	{
		*SaveArgs.InOutSaveOverrides = MoveTemp(ObjectSaveContext.SaveOverrides);
	}
}
bool FSaveContext::IsUnsaveable(TObjectPtr<UObject> InObject, UE::SavePackageUtilities::FObjectStatus& ObjectStatus,
	bool bEmitWarning)
{
	if (!InObject)
	{
		return false;
	}
	UpdateSaveableStatus(InObject, ObjectStatus);
	check(ObjectStatus.bSaveableStatusValid);

	if (bEmitWarning && ObjectStatus.SaveableStatus != ESaveableStatus::Success)
	{
		// if this is a class default object being exported, make sure it's not unsaveable for any reason,
		// as we need it to be saved to disk (unless it's associated with a transient generated class)
#if WITH_EDITORONLY_DATA
		ensureAlways(!ObjectStatus.bAttemptedExport || !InObject->HasAllFlags(RF_ClassDefaultObject) ||
			(InObject->GetClass()->ClassGeneratedBy != nullptr && InObject->GetClass()->HasAnyFlags(RF_Transient)));
#endif

		if (ObjectStatus.SaveableStatus == ESaveableStatus::OuterUnsaveable
			&& (ObjectStatus.SaveableStatusCulpritStatus == ESaveableStatus::AbstractClass
				|| ObjectStatus.SaveableStatusCulpritStatus == ESaveableStatus::DeprecatedClass
				|| ObjectStatus.SaveableStatusCulpritStatus == ESaveableStatus::NewerVersionExistsClass)
			&& InObject.GetPackage() == GetPackage())
		{
			check(ObjectStatus.SaveableStatusCulprit);
			UE_LOGF(LogSavePackage, Warning, "%ls has unsaveable outer %ls (outer is %ls), so it will not be saved.",
				*InObject.GetFullName(), *ObjectStatus.SaveableStatusCulprit->GetFullName(),
				LexToString(ObjectStatus.SaveableStatusCulpritStatus));
		}
	}

	return ObjectStatus.SaveableStatus != ESaveableStatus::Success;
}

void FSaveContext::UpdateSaveableStatus(TObjectPtr<UObject> InObject, UE::SavePackageUtilities::FObjectStatus& ObjectStatus)
{
	if (ObjectStatus.bSaveableStatusValid)
	{
		return;
	}

	ObjectStatus.bSaveableStatusValid = true;
	ObjectStatus.SaveableStatus = ESaveableStatus::Success;

	ESaveableStatus StatusNoOuter = GetSaveableStatusNoOuter(InObject, ObjectStatus);
	if (StatusNoOuter != ESaveableStatus::Success)
	{
		check(StatusNoOuter != ESaveableStatus::OuterUnsaveable &&
			StatusNoOuter != ESaveableStatus::ClassUnsaveable);
		ObjectStatus.SaveableStatus = StatusNoOuter;
		return;
	}

	TObjectPtr<UObject> Outer = InObject.GetOuter();
	if (Outer)
	{
		UE::SavePackageUtilities::FObjectStatus& OuterStatus = GetCachedObjectStatus(Outer);
		UpdateSaveableStatus(Outer, OuterStatus);

		ObjectStatus.bSaveableStatusValid = true;
		ObjectStatus.SaveableStatus = ESaveableStatus::Success;
		if (OuterStatus.SaveableStatus != ESaveableStatus::Success)
		{
			ObjectStatus.SaveableStatus = ESaveableStatus::OuterUnsaveable;
			if (OuterStatus.SaveableStatus == ESaveableStatus::OuterUnsaveable)
			{
				check(OuterStatus.SaveableStatusCulprit);
				check(OuterStatus.SaveableStatusCulpritStatus != ESaveableStatus::Success);
				ObjectStatus.SaveableStatusCulprit = OuterStatus.SaveableStatusCulprit;
				ObjectStatus.SaveableStatusCulpritStatus = OuterStatus.SaveableStatusCulpritStatus;
			}
			else
			{
				ObjectStatus.SaveableStatusCulprit = Outer;
				ObjectStatus.SaveableStatusCulpritStatus = OuterStatus.SaveableStatus;
			}
		}
	}
}

ESaveableStatus FSaveContext::GetSaveableStatusNoOuter(TObjectPtr<UObject> ObjPtr,
	UE::SavePackageUtilities::FObjectStatus& ObjectStatus)
{
	UObject* Obj = ResolveForSave(ObjPtr, ObjectStatus);

	// pending kill objects are unsaveable
	if (!IsValidChecked(Obj))
	{
		return ESaveableStatus::PendingKill;
	}

	// transient objects are unsaveable if non-native
	if (!Obj->IsNative())
	{
		if (ObjectStatus.HasTransientFlag(Obj))
		{
			return ESaveableStatus::TransientFlag;
		}
		if (ObjectStatus.bSaveOverrideForcedTransient)
		{
			return ESaveableStatus::TransientOverride;
		}
	}

	UClass* Class = Obj->GetClass();
	// if the object class is abstract, has been marked as deprecated, there is a newer version that exist, or the class is marked transient, then the object is unsaveable
	// @note: Although object instances of a transient class should definitely be unsaveable, it results in discrepancies with the old save algorithm and currently load problems
	if (Class->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists /*| CLASS_Transient*/)
		&& !Obj->HasAnyFlags(RF_ClassDefaultObject))
	{
		// There used to be a check for reference if the class had the CLASS_HasInstancedReference,
		// but we don't need it because those references are outer-ed to the object being flagged as unsaveable, making them unsaveable as well without having to look for them
		return Class->HasAnyClassFlags(CLASS_Abstract) ? ESaveableStatus::AbstractClass :
			Class->HasAnyClassFlags(CLASS_Deprecated) ? ESaveableStatus::DeprecatedClass :
			ESaveableStatus::NewerVersionExistsClass;
	}

	return ESaveableStatus::Success;
}

UObject* FSaveContext::ResolveForSave(TObjectPtr<UObject> InObject, UE::SavePackageUtilities::FObjectStatus& Status)
{
	using namespace UE::Cook;


	if (
		// SavePackage Build dependencies are only added when cooking. Build dependencies in editor saves mean
		// management propagation dependencies and are only added from system-specific OnCookEvent overrides.
		IsCooking()
		// No need to consider build dependencies when resolving an export; the package and class of the export
		// are already present as dependencies.
		&& !Status.IsInSavePackage(InObject, GetPackage())
		)
	{
		UObject* Object = nullptr;
		{
			// Disable the automated tracking of the resolve with the cooker.
			UE_COOK_RESULTPROJECTION_SCOPED(UE::Cook::ResultProjection::None);
			Object = InObject.Get();
		}
		if (!Status.bDeclaredSaveBuildDependency && Object)
		{
			// Declare the build dependencies necessary for our use of the object.
#if WITH_EDITOR
			TArray<FCookDependency>& SaveDependencies = ObjectSaveContext.BuildResultDependencies.FindOrAdd(BuildResult::NAME_Save);
			SaveDependencies.Add(FCookDependency::Package(Object->GetPackage()->GetFName()));
			SaveDependencies.Add(FCookDependency::NativeClass(Object->GetClass()));
#endif
			Status.bDeclaredSaveBuildDependency = true;
		}
		return Object;
	}
	else
	{
		return InObject.Get();
	}
}

bool FSaveContext::IsTransient(TObjectPtr<UObject> InObject)
{
	return IsTransient(InObject, GetCachedObjectStatus(InObject));
}

bool FSaveContext::IsTransient(TObjectPtr<UObject> InObject, UE::SavePackageUtilities::FObjectStatus& Status)
{
	if (!InObject)
	{
		return false;
	}

	UObject* ObjectPtr = ResolveForSave(InObject, Status);
	if (ObjectPtr->HasAnyFlags(RF_Transient))
	{
		return true;
	}

	if (Status.bSaveOverrideForcedTransient)
	{
		return true;
	}
	if (Status.bAttemptedExport && Status.bSaveableStatusValid && Status.SaveableStatus != ESaveableStatus::Success)
	{
		// Exports found to be unsaveable are treated the same as transient objects for all the calls to IsTransient
		// in SavePackage.
		return true;
	}

	return false;
}

UObject* FSaveContext::GetArchetypeForSave(const UObject* InObject)
{
	// GetArchetype caches archetypes itself only under UE_CACHE_ARCHETYPE (UObjectArchetype.cpp: !WITH_EDITORONLY_DATA);
	// otherwise it takes the UObject hash lock. An archetype depends only on class, name, flags and outer, which don't
	// change after PreSave.
	// SavePackage needs only the archetype's package and class. Every lookup records that, so the recorded dependency
	// does not depend on which lookup reads first when the result is cached.
	UE_COOK_RESULTPROJECTION_SCOPED(UE::Cook::ResultProjection::PackageAndClass);
#if WITH_EDITORONLY_DATA
	if (bCacheLookups)
	{
		if (UObject** CachedArchetype = ArchetypeCache.Find(InObject))
		{
			return *CachedArchetype;
		}
		UObject* Archetype = InObject->GetArchetype();
		ArchetypeCache.Add(InObject, Archetype);
		return Archetype;
	}
#endif
	return InObject->GetArchetype();
}

void FSaveContext::GetExportPreloadDependencies(UObject* Export, TArray<UObject*>& OutDeps)
{
	check(OutDeps.IsEmpty());

	// The harvester calls this first for each export, right after serializing it; the preload dependency table reuses
	// that result. Identical unless a later export's serialization changes what this export's GetPreloadDependencies reads.
	if (bCacheLookups)
	{
		if (const TArray<UObject*>* CachedDeps = PreloadDependenciesByExport.Find(Export))
		{
			OutDeps.Append(*CachedDeps);
			return;
		}
	}

	Export->GetPreloadDependencies(OutDeps);

	if (bCacheLookups)
	{
		PreloadDependenciesByExport.Add(Export, OutDeps);
	}
}

namespace UE::SavePackageUtilities
{

/**
 * Tests the GetName() of the given object and all of its Outers (except for its package) for invalid characters
 * that prevent us from representing it as a SoftObjectPath. If it finds one, returns the nearest Outer that has
 * a valid path (possibly the outermost package, guaranteed not null), and provides the object with the bad name.
 * If it doesn't find one, OutNearestValidOuter is set to the input Object.
 * 
 * Due to lack of validation during object creation and save, some UObjects can have invalid names that can
 * not be represented as SoftObjectPaths. We require SoftObjectPath representation for CookImportChecker imports.
 * If any of the imports have such an invalid path, we report an import of their outer instead.
 */
static void FindInvalidObjectNameForImport(UObject* Object, UObject*& OutNearestValidOuter, UObject*& OutInvalidWitness)
{
	check(Object);
	OutNearestValidOuter = Object;
	OutInvalidWitness = nullptr;

	for (UObject* Current = Object; Current;)
	{
		UObject* Next = Current->GetOuter();
		if (!Next)
		{
			// Don't check the OuterMost name for validity; (1) PackageNames can have some extra characters not in
			// ObjectNames, and (2) we don't want to skip checking ContentIsMissingFromCook on the entire Package.
			break;
		}
		// This FindFirstOfAnyChar is equivalent to FName::IsValidXName(".:"), but is a bit cheaper.
		// We can't handle . and : in an object name because that makes the SoftObjectPath ambiguous. None of the other
		// characters from INVALID_OBJECTNAME_CHARACTERS are currently a problem for CookImportChecker.
		if (UE::String::FindFirstOfAnyChar(WriteToString<256>(Current->GetFName()), { '.', ':' }) != INDEX_NONE)
		{
			OutInvalidWitness = OutInvalidWitness ? OutInvalidWitness : Current;
			OutNearestValidOuter = Next;
		}
		Current = Next;
	}
}

} // namespace UE::SavePackageUtilities

void FSaveContext::MoveCookDependenciesToResult(FSavePackageResultStruct& ResultData)
{
#if WITH_EDITOR
	for (const FSoftObjectPath& RuntimeDependency : ObjectSaveContext.CookRuntimeDependencies)
	{
		FName PackageDependency = RuntimeDependency.GetLongPackageFName();
		if (!PackageDependency.IsNone())
		{
			ResultData.SoftPackageReferences.Add(PackageDependency);
		}
	}
	ResultData.BuildResultDependencies = MoveTemp(ObjectSaveContext.BuildResultDependencies);
#endif
}

FSavePackageResultStruct FSaveContext::GetFinalResult()
{
	using namespace UE::SavePackageUtilities;

	if (Result == ESavePackageResult::ContainsEditorOnlyDataButUsedInGameReferences)
	{
		// Nothing is saved, but the caller still needs the references that are used in game and the dependencies
		// that determined them.
		FSavePackageResultStruct ResultData(Result);
		ResultData.SoftPackageReferences = MoveTemp(*UsedInGameReferencesOfExcludedObjects);
		MoveCookDependenciesToResult(ResultData);
		return ResultData;
	}
	if (Result != ESavePackageResult::Success)
	{
		return Result;
	}

	ESavePackageResult FinalResult = IsStubRequested() ? ESavePackageResult::GenerateStub : ESavePackageResult::Success;
	FSavePackageResultStruct ResultData(FinalResult, TotalPackageSizeUncompressed, SerializedPackageFlags);

	ResultData.SavedAssets = MoveTemp(SavedAssets);
	UClass* PackageClass = UPackage::StaticClass();
	for (TObjectPtr<UObject> Import : GetImports())
	{
		if (Import.IsA(PackageClass))
		{
			ResultData.ImportPackages.Add(Import.GetFName());
		}
	}
	TSet<FName>& SoftPackageReferenceList = GetSoftPackageReferenceList();
	ResultData.SoftPackageReferences = SoftPackageReferenceList.Array();
	const TSet<FName>& UntrackedPackageReferenceList = GetUntrackedSoftPackageReferenceList();
	ResultData.UntrackedSoftPackageReferences = UntrackedPackageReferenceList.Array();
	MoveCookDependenciesToResult(ResultData);

#if WITH_EDITOR
	if (IsCooking())
	{
		UE_COOK_RESULTPROJECTION_SCOPED(UE::Cook::ResultProjection::PackageAndClass);
		// Add the imports, exports, and PreloadDependencies for the CookImportsChecker

		// the package isn't actually in the export map, but that is ok, we add it as export anyway for error checking
		ResultData.Exports.Reserve(GetExports().Num() + 1);
		ResultData.Exports.Add(GetPackage());
		for (const TPair<TObjectPtr<UObject>, FExportData>& ExportPair : GetExports())
		{
			UObject* Export = ExportPair.Key.Get();
			check(Export);
			ResultData.Exports.Add(Export);
		}

		// Merge hard imports and bRequestCookOfTarget soft object path references into a single AllImports list,
		// identified by object path so soft targets need not be loaded. IsScriptPackage is precomputed so consumers do
		// not need the UObject or a package-name lookup. A target that is both a hard import and a soft reference is
		// recorded once, as a hard reference.
		const TSet<TObjectPtr<UObject>>& HardImports = GetImports();
		ResultData.AllImports.Reserve(HardImports.Num() + SoftObjectStatusCache.Num());
		TMap<FSoftObjectPath, EImportedObjectFlags> AllImportsMap;
		AllImportsMap.Reserve(HardImports.Num() + SoftObjectStatusCache.Num());

		for (TObjectPtr<UObject> ImportPtr : HardImports)
		{
			UObject* OriginalImport = ImportPtr.Get();
			check(OriginalImport);
			UObject* Import;
			UObject* InvalidWitness;
			FindInvalidObjectNameForImport(OriginalImport, Import, InvalidWitness);
			check(Import);
			if (Import != OriginalImport)
			{
				check(InvalidWitness);
				UE_LOGF(LogSavePackage, Display,
					"InvalidImportObjectName: Package %ls has an import of object '%ls' %lswith invalid characters in its leafname '%ls'. "
					"We will not test this object for Content is Missing from Cook errors, and will instead test its outer: '%ls'.",
					*Package->GetName(), *OriginalImport->GetPathName(),
					InvalidWitness == OriginalImport ? TEXT("") : TEXT("which has an outer "),
					*InvalidWitness->GetName(), *Import->GetPathName());
			}

			EImportedObjectFlags Flags = EImportedObjectFlags::HardReference | EImportedObjectFlags::ReportToCookImportChecker;
			if (Import->GetOutermost()->HasAnyPackageFlags(PKG_CompiledIn))
			{
				Flags |= EImportedObjectFlags::IsScriptPackage;
			}
			FSoftObjectPath Path(Import);
			AllImportsMap.Add(Path, Flags); // Overwrite any existing entry, they will have the same Flags
		}

		// SoftObjectPaths map themselves to their package, so may have duplicates. Accumulate their flags
		// into AllImportsMap.
		for (const TPair<FSoftObjectPath, FSoftObjectStatus>& SoftPair : SoftObjectStatusCache)
		{
			if (!SoftPair.Value.bRequestCookOfTarget)
			{
				continue; // Culled from the cook because it is !NeedsCookForTarget object
			}

			// For cook imports of SoftObjectPaths, we currently only track the import of their top-level package; we do
			// this to avoid the cost of adding the imports to the CookImportChecker, and we don't yet need the per-object
			// information for anything since the runtime loader can handle SoftObjectPaths that are missing.
			FSoftObjectPath SoftPath = FSoftObjectPath(FTopLevelAssetPath(SoftPair.Key.GetLongPackageFName(), NAME_None));

			EImportedObjectFlags& ExistingFlags = AllImportsMap.FindOrAdd(SoftPath, EImportedObjectFlags::None);
			if (EnumHasAnyFlags(ExistingFlags, EImportedObjectFlags::HardReference))
			{
				continue; // Already a hard import; ignore the soft reference to the same object.
			}

			if (FPackageName::IsScriptPackage(WriteToString<256>(SoftPath.GetLongPackageFName())))
			{
				ExistingFlags |= EImportedObjectFlags::IsScriptPackage;
			}
			if (SoftPair.Value.bReportToCookImportChecker)
			{
				ExistingFlags |= EImportedObjectFlags::ReportToCookImportChecker;
			}
		}

		// Write the accumulated Imports into ResultData.AllImports.
		for (const TPair<FSoftObjectPath, EImportedObjectFlags>& AllImportPair : AllImportsMap)
		{
			ResultData.AllImports.Add(FSavePackageImport{ AllImportPair.Key, AllImportPair.Value });
		}

		ResultData.PreloadDependencies = MoveTemp(GetPreloadDependencies());
	}
#endif
	return ResultData;
}

UE::SavePackageUtilities::EEditorOnlyObjectFlags FSaveContext::GetEditorOnlyObjectFlags() const
{
	using namespace UE::SavePackageUtilities;

	// If doing an editor save, HasNonEditorOnlyReferences=true overrides explicit IsEditorOnly function
	// as well as implicit IsEditorOnly due to (1) (both NotForClient and NotForServer) and (2) recursive
	// IsEditorOnly tests on class and archetype.
	// 
	// This function is only used during validation. It is only called for validations of the gamerealm.
	bool bApplyHasNonEditorOnlyReferences = ShouldApplyHasNonEditorOnlyReferences(ESaveRealm::Game);
	return
		EEditorOnlyObjectFlags::CheckRecursive |
		(bApplyHasNonEditorOnlyReferences
			? EEditorOnlyObjectFlags::ApplyHasNonEditorOnlyReferences
			: EEditorOnlyObjectFlags::None);
}

bool FSaveContext::ShouldApplyHasNonEditorOnlyReferences(ESaveRealm SaveRealm) const
{
	return SaveRealm == ESaveRealm::Game && GetTargetPlatform() == nullptr;
}

void FSaveContext::AddObjectToPostSaveSerialization(UObject* Object)
{
	PostSaveObjectsToSerialize.Add(Object);
}

const TSet<UObject*>& FSaveContext::GetPostSaveObjectsToSerialize() const
{
	return PostSaveObjectsToSerialize;
}

namespace
{
	struct FAutomaticOptionalInclusionEntry
	{
		// Use Soft Class Ptr to gather all asset types even if they are not yet loaded.
		TSoftClassPtr<UObject> AssetType;
		// Package paths the asset type is restricted to; empty allows every package.
		TArray<FString> PackagePaths;
	};

	TArray<FAutomaticOptionalInclusionEntry> AutomaticOptionalInclusionAssetTypeList;

	bool ParseAutomaticOptionalInclusionEntry(const FString& InEntryString, FAutomaticOptionalInclusionEntry& OutEntry)
	{
		// Clear potential previous data.
		OutEntry.PackagePaths.SetNum(0, EAllowShrinking::No);

		const FString EntryString = InEntryString.TrimStartAndEnd();
		FString ClassPath = EntryString;

		// Structured entries restrict the asset type to a set of package paths,
		// ie. (Class=/Script/Module.Class, PackagePaths=("/PluginA", "/PluginB")).
		// Plain entries are a class path alone and apply to every package.
		if (EntryString.StartsWith(TEXT("(")))
		{
			if (!FParse::Value(*EntryString, TEXT("Class="), ClassPath))
			{
				return false;
			}

			const int32 PathsKeyIndex = EntryString.Find(TEXT("PackagePaths="));
			if (PathsKeyIndex != INDEX_NONE)
			{
				const int32 OpenParenIndex = EntryString.Find(TEXT("("), ESearchCase::CaseSensitive, ESearchDir::FromStart, PathsKeyIndex);
				const int32 CloseParenIndex = OpenParenIndex != INDEX_NONE
					? EntryString.Find(TEXT(")"), ESearchCase::CaseSensitive, ESearchDir::FromStart, OpenParenIndex)
					: INDEX_NONE;
				if (CloseParenIndex == INDEX_NONE)
				{
					return false;
				}

				TArray<FString> RawPaths;
				EntryString.Mid(OpenParenIndex + 1, CloseParenIndex - OpenParenIndex - 1).ParseIntoArray(RawPaths, TEXT(","));
				for (FString& RawPath : RawPaths)
				{
					FString PackagePath = RawPath.TrimStartAndEnd().TrimQuotes();
					if (!PackagePath.IsEmpty())
					{
						OutEntry.PackagePaths.Add(MoveTemp(PackagePath));
					}
				}
			}
		}

		OutEntry.AssetType = TSoftClassPtr<UObject>(ClassPath);
		return !OutEntry.AssetType.IsNull();
	}
}

void FSaveContext::SetupHarvestingRealms()
{
	// Create the different harvesting realms
	HarvestedRealms.AddDefaulted((uint32)ESaveRealm::RealmCount);

	// if cooking the default harvesting context is Game, otherwise it's the editor context
	CurrentHarvestingRealm = IsCooking() ? ESaveRealm::Game : ESaveRealm::Editor;

	// Generate the automatic optional context inclusion asset list
	static bool bAssetListGenerated = [](TArray<FAutomaticOptionalInclusionEntry>& OutAssetList)
		{
			UE::ConfigAccessTracking::FIgnoreScope IgnoreScope;

			TArray<FString> AssetList;
			GConfig->GetArray(TEXT("CookSettings"), TEXT("AutomaticOptionalInclusionAssetType"), AssetList, GEditorIni);
			for (const FString& AssetType : AssetList)
			{
				FAutomaticOptionalInclusionEntry Entry;
				if (ParseAutomaticOptionalInclusionEntry(AssetType, Entry))
				{
					OutAssetList.Add(MoveTemp(Entry));
				}
				else
				{
					UE_LOGF(LogSavePackage, Warning, "The asset type '%ls' found while building the allowlist for automatic optional data inclusion list is not a valid class path or (Class=..., PackagePaths=(...)) entry.", *AssetType);
				}
			}
			return true;
		}(AutomaticOptionalInclusionAssetTypeList);

	if (bAssetListGenerated && Asset)
	{
		// if the asset type itself is a class (ie. BP) use that to check for auto optional
		UClass* AssetType = Cast<UClass>(Asset);
		AssetType = AssetType ? AssetType : Asset->GetClass();
		bool bAllowedClass = Algo::FindByPredicate(AutomaticOptionalInclusionAssetTypeList,
			[this, AssetType](const FAutomaticOptionalInclusionEntry& InEntry)
			{
				const UClass* AssetClass = nullptr;
				{
					// Untracked: whether a listed class is loaded depends on cook order.
					UE_COOK_DISABLE_PACKAGE_ACCESS_TRACKING_SCOPED();
					AssetClass = InEntry.AssetType.Get();
				}
				if (!AssetClass || !AssetType->IsChildOf(AssetClass))
				{
					return false;
				}
				// Record the dependency on the matching listed class.
				(void)InEntry.AssetType.Get();

				if (InEntry.PackagePaths.IsEmpty())
				{
					return true;
				}

				// Only compute the package name if there is a package filter.
				const FString PackageName = GetPackage()->GetName();

				return Algo::AnyOf(InEntry.PackagePaths, [&PackageName](const FString& PackagePath)
					{
						return FPathViews::IsParentPathOf(PackagePath, PackageName);
					});
			}) != nullptr;
		bIsSaveAutoOptional = IsCooking() && IsSaveOptional() && bAllowedClass;
	}
}

bool FSaveContext::RealmIncludesObject_BaseCase(ESaveRealm SaveRealm, UObject* Object)
{
	using namespace UE::SavePackageUtilities;

	switch (SaveRealm)
	{
	case ESaveRealm::Game:
	{
		if (Object && Object->HasAnyFlags(RF_ClassDefaultObject))
		{
			// CDOs must be included if and only if their classes are, so do not exclude them; defer exclusion to
			// their outer and class.
			return true;
		}

		const ITargetPlatform* TargetPlatform = GetTargetPlatform();
		if (!TargetPlatform)
		{
			return ComputeNeedsMarkAsUsedInGame_BaseCase(Object);
		}
		else
		{
			const bool bLogDisallowedObjects = CookProgressDisplayMode != 0; // ECookProgressDisplayMode::Nothing
			return Object && ComputeNeedsCook_BaseCase(Object->GetClass(), Object, TargetCapabilities, TargetPlatform,
				bLogDisallowedObjects) != UE::Cook::ENeedsCook::No;
		}
	}
	case ESaveRealm::Optional:
		return true;
	case ESaveRealm::Editor:
		return true;
	default:
		checkNoEntry();
		return false;
	}
}

void FSaveContext::UpdateEditorRealmPackageBuildDependencies()
{
	using namespace UE::Cook;

	PackageBuildDependencies.Empty();

	// PackageBuildDependencies are only recorded for non-cooked packages
	if (IsCooking())
	{
		return;
	}

#if WITH_EDITOR
	for (const TPair<FName, TArray<FCookDependency>>& BuildResultPair : ObjectSaveContext.BuildResultDependencies)
	{
		// Only consider Load and Save BuildResults; other BuildResults on the package do not contribute to the runtime references
		// of the cooked package (or if they do, then they are also added to the Save result), so we don't need to report them to
		// the AssetManager's chunk assignment graph traversal.
		if (BuildResultPair.Key != UE::Cook::BuildResult::NAME_Load && BuildResultPair.Key != UE::Cook::BuildResult::NAME_Save)
		{
			continue;
		}
		for (const UE::Cook::FCookDependency& CookDependency : BuildResultPair.Value)
		{
			FName PackageName = NAME_None;
			switch (CookDependency.GetType())
			{
			case ECookDependency::Package: [[fallthrough]];
			case ECookDependency::TransitiveBuild:
				PackageName = CookDependency.GetPackageName();
				break;
			default:
				break;
			}
			if (PackageName.IsNone())
			{
				continue;
			}
			PackageBuildDependencies.Add(PackageName);
		}
	}
	PackageBuildDependencies.Sort(FNameLexicalLess());
	PackageBuildDependencies.SetNum(Algo::Unique(PackageBuildDependencies));

	FHarvestedRealm& HarvestedRealm = GetHarvestedRealm(ESaveRealm::Editor);
	TSet<FNameEntryId>& NamesReferencedFromPackageHeader = HarvestedRealm.GetNamesReferencedFromPackageHeader();
	for (FName PackageBuildDependency : PackageBuildDependencies)
	{
		NamesReferencedFromPackageHeader.Add(PackageBuildDependency.GetDisplayIndex());
	}
#endif
}

void FSaveContext::AddExportedClassesToDependencies()
{
#if WITH_EDITOR
	using namespace UE::SavePackageUtilities;

	//first find the list of the existing class in the editor package
	FName PackageName = GetPackage()->GetFName();
	FAssetPackageData AssetPackageData;
	IAssetRegistryInterface::GetPtr()->TryGetAssetPackageData(PackageName, AssetPackageData);

	//Retrieve all the UObjects saved in the package
	const TMap<TObjectPtr<UObject>, FExportData>& ExportsMap = GetHarvestedRealm(ESaveRealm::Game).GetExports();

	//Make a list of unique class saved in the cooked package but not present in the editor package.
	//Those are the one I want to add as dependencies.
	TStringBuilder<256> ClassPathName;
	TSet<FName> ImportedClassesSet(AssetPackageData.ImportedClasses);
	TSet<const UClass*> UniqueClassesToAdd;
	for (const TPair<TObjectPtr<UObject>, FExportData>& ExportPair : ExportsMap)
	{
		const UClass* ClassToExport = ExportPair.Key->GetClass();

		ClassPathName.Reset();
		ClassToExport->GetPathName(nullptr, ClassPathName);
		bool AlreadyInEditorPackage = ImportedClassesSet.Find(FName(ClassPathName)) != nullptr;
		if (!AlreadyInEditorPackage)
		{
			UniqueClassesToAdd.Add(ClassToExport);
		}
	}

	//Finally add those missing class to the dependencies
	if (!UniqueClassesToAdd.IsEmpty())
	{
		TArray<UE::Cook::FCookDependency>& CookSaveDependencies
			= GetObjectSaveContext().BuildResultDependencies.FindOrAdd(UE::Cook::BuildResult::NAME_Save);
		for (const UClass* Class : UniqueClassesToAdd)
		{
			CookSaveDependencies.Add(UE::Cook::FCookDependency::NativeClass(Class));
		}
	}
#endif // WITH_EDITOR
}

void FSaveContext::GetSoftObjectPathListAndIndexMap(TArray<FSoftObjectPath>& OutList,
	TMap<FSoftObjectPath, int32>& OutIndexMap, ESaveRealm SaveRealm) const
{
	using namespace UE::SavePackageUtilities;

	SaveRealm = (SaveRealm == ESaveRealm::None) ? CurrentHarvestingRealm : SaveRealm;
	if (SaveRealm == ESaveRealm::None)
	{
		OutList.Empty();
		OutIndexMap.Empty();
		return;
	}

	OutList.Reset(SoftObjectStatusCache.Num());
	OutIndexMap.Reset();
	OutIndexMap.Reserve(SoftObjectStatusCache.Num());

	bool bHasNull = false;
	for (const TPair<FSoftObjectPath, FSoftObjectStatus>& Pair : SoftObjectStatusCache)
	{
		const FSoftObjectStatus& Status = Pair.Value;
		if (!Status.bIncludedInRealmIsSet)
		{
			continue;
		}
		if (Pair.Key.IsNull() || !Status.IsIncludedInRealm(SaveRealm))
		{
			bHasNull = true;
			break;
		}
	}
	if (bHasNull)
	{
		OutIndexMap.Add(FSoftObjectPath(), OutList.Num());
		OutList.Add(FSoftObjectPath());
	}

	for (const TPair<FSoftObjectPath, FSoftObjectStatus>& Pair : SoftObjectStatusCache)
	{
		const FSoftObjectStatus& Status = Pair.Value;
		if (!Status.bIncludedInRealmIsSet)
		{
			// This is a SoftObjectPath for which we cached unrelated data, but it was not encountered during
			// Serialize on the PackageHarvester. Do not include it as a valid FSoftObjectPath for serialization;
			// LinkerSave should give an error if it is encountered.
			continue;
		}
		int32& ExistingIndex = OutIndexMap.FindOrAdd(Pair.Key, INDEX_NONE);
		if (ExistingIndex != INDEX_NONE)
		{
			continue;
		}
		if (Status.IsIncludedInRealm(SaveRealm))
		{
			ExistingIndex = OutList.Num();
			OutList.Add(Pair.Key);
		}
		else
		{
			check(bHasNull);
			ExistingIndex = 0; // Index of Null FSoftObjectPath
		}
	}
}

void FSaveContext::GetSoftObjectPathInclusionMap(TMap<FSoftObjectPath, int32>& OutInclusionMap,
	ESaveRealm SaveRealm) const
{
	using namespace UE::SavePackageUtilities;

	SaveRealm = (SaveRealm == ESaveRealm::None) ? CurrentHarvestingRealm : SaveRealm;
	if (SaveRealm == ESaveRealm::None)
	{
		OutInclusionMap.Empty();
		return;
	}

	OutInclusionMap.Reset();
	OutInclusionMap.Reserve(SoftObjectStatusCache.Num());

	for (const TPair<FSoftObjectPath, FSoftObjectStatus>& Pair : SoftObjectStatusCache)
	{
		const FSoftObjectStatus& Status = Pair.Value;
		if (!Status.bIncludedInRealmIsSet)
		{
			// This is a SoftObjectPath for which we cached unrelated data, but it was not encountered during
			// Serialize on the PackageHarvester. Do not include it as a valid FSoftObjectPath for serialization;
			// LinkerSave should give an error if it is encountered.
			continue;
		}
		int32& ExistingIndex = OutInclusionMap.FindOrAdd(Pair.Key, INDEX_NONE);
		if (ExistingIndex != INDEX_NONE)
		{
			continue;
		}
		ExistingIndex = Status.IsIncludedInRealm(SaveRealm) ? 1 : 0;
	}
}

const TCHAR* LexToString(ESaveableStatus Status)
{
	static_assert(static_cast<int32>(ESaveableStatus::__Count) == 10);
	switch (Status)
	{
	case ESaveableStatus::Success: return TEXT("is saveable");
	case ESaveableStatus::PendingKill: return TEXT("is pendingkill");
	case ESaveableStatus::TransientFlag: return TEXT("is transient");
	case ESaveableStatus::TransientOverride: return TEXT("is Overriden as transient");
	case ESaveableStatus::AbstractClass: return TEXT("has a Class with CLASS_Abstract");
	case ESaveableStatus::DeprecatedClass: return TEXT("has a Class with CLASS_Deprecated");
	case ESaveableStatus::NewerVersionExistsClass: return TEXT("has a Class with CLASS_NewerVersionExists");
	case ESaveableStatus::OuterUnsaveable: return TEXT("has an unsaveable Outer");
	case ESaveableStatus::ClassUnsaveable: return TEXT("has an unsaveable Class");
	case ESaveableStatus::ExcludedByPlatform: return TEXT("is excluded by TargetPlatform");
	default: return TEXT("Unknown");
	}
}