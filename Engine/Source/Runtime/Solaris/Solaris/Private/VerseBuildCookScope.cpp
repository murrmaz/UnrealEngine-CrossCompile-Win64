// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseBuildCookScope.h"

#if WITH_EDITOR && WITH_VERSE_COMPILER

#include "Containers/Set.h"
#include "Misc/RedirectCollector.h"
#include "SolarisLogging.h"
#include "UObject/Package.h"
#include "UObject/SoftObjectPath.h"
#include "UObject/UObjectHash.h"
#include "UObject/UObjectIterator.h"
#include "VerseAssetCookRequests.h"

namespace UE::Solaris::Private
{
	/** Number of active scopes; the outermost scope begins and ends the tracking. */
	int32 GVerseBuildCookScopeDepth = 0;
	/** The packages in memory when the outermost scope began. */
	TSet<FName> GPackagesBeforeVerseBuild;
	/** The packages of the SoftObjectPaths with no referencing package collected before the outermost scope began. */
	TSet<FName> GUnattributedSoftReferencesBeforeVerseBuild;

	/** Snapshots the packages in memory and the unattributed soft references collected so far, for EndVerseBuildCookScope to compare against and restore. */
	void BeginVerseBuildCookScope()
	{
		// Packages still loading count as before the scope: their soft references are not the Verse build's.
		GPackagesBeforeVerseBuild.Reset();
		ForEachObjectOfClass(UPackage::StaticClass(), [](UObject* Package) -> void
		{
			GPackagesBeforeVerseBuild.Add(Package->GetFName());
		}, false, RF_NoFlags, EInternalObjectFlags::None);

		// The collector keeps no collection time: snapshot the non-editor-only unattributed paths now to restore at scope end.
		GUnattributedSoftReferencesBeforeVerseBuild.Reset();
		GRedirectCollector.ProcessSoftObjectPathPackageList(NAME_None, false, GUnattributedSoftReferencesBeforeVerseBuild);
	}

	/**
	 * Drops from GRedirectCollector the soft references of packages loaded since BeginVerseBuildCookScope and the
	 * unattributed ones collected since, so the cook does not add them as startup soft references; restores the
	 * unattributed ones collected before.
	 */
	void EndVerseBuildCookScope()
	{
		TSet<FName> DroppedSoftReferences;
		int32 NumPackagesLoaded = 0;
		for (TObjectIterator<UPackage> It; It; ++It)
		{
			const FName PackageName = It->GetFName();
			if (It->GetOuter() == nullptr && !GPackagesBeforeVerseBuild.Contains(PackageName))
			{
				++NumPackagesLoaded;
				GRedirectCollector.ProcessSoftObjectPathPackageList(PackageName, true, DroppedSoftReferences);
				if (UE_LOG_ACTIVE(LogSolaris, Verbose))
				{
					const UObject* Asset = It->FindAssetInPackage();
					const UClass* AssetClass = nullptr;
					if (Asset != nullptr)
					{
						AssetClass = Asset->GetClass();
					}
					UE_LOGF(LogSolaris, Verbose, "Loaded by the Verse build: %ls (%ls)", *PackageName.ToString(), *GetNameSafe(AssetClass));
				}
			}
		}
		const int32 NumFromLoadedPackages = DroppedSoftReferences.Num();
		TSet<FName> DroppedUnattributedSoftReferences;
		// The collector does not record who collected an unattributed path, so all of them are dropped.
		GRedirectCollector.ProcessSoftObjectPathPackageList(NAME_None, true, DroppedUnattributedSoftReferences);
		DroppedSoftReferences.Append(DroppedUnattributedSoftReferences);

		for (const FName PackageName : GUnattributedSoftReferencesBeforeVerseBuild)
		{
			const FTopLevelAssetPath AssetPath(PackageName, NAME_None);
			const FSoftObjectPath SoftObjectPath(AssetPath);
			GRedirectCollector.OnSoftObjectPathLoaded(SoftObjectPath, nullptr);
		}

		UE_LOGF(LogSolaris, Display, "The Verse build loaded %d packages; the cook will not cook the %d packages they soft reference for having been loaded (%d from the loaded packages, %d unattributed).",
			NumPackagesLoaded, DroppedSoftReferences.Num(), NumFromLoadedPackages, DroppedUnattributedSoftReferences.Num());

		GPackagesBeforeVerseBuild.Empty();
		GUnattributedSoftReferencesBeforeVerseBuild.Empty();
	}
}

FVerseBuildCookScope::FVerseBuildCookScope()
	: CookLoadScope(Verse::AssetReflection::IsCookingDLCPlugin() ? ECookLoadType::EditorOnly : FCookLoadScope::GetCurrentValue())
{
	if (Verse::AssetReflection::IsCookingDLCPlugin())
	{
		check(IsInGameThread());
		if (UE::Solaris::Private::GVerseBuildCookScopeDepth++ == 0)
		{
			UE::Solaris::Private::BeginVerseBuildCookScope();
		}
	}
}

FVerseBuildCookScope::~FVerseBuildCookScope()
{
	if (Verse::AssetReflection::IsCookingDLCPlugin())
	{
		check(IsInGameThread());
		if (--UE::Solaris::Private::GVerseBuildCookScopeDepth == 0)
		{
			UE::Solaris::Private::EndVerseBuildCookScope();
		}
	}
}

#endif // WITH_EDITOR && WITH_VERSE_COMPILER
