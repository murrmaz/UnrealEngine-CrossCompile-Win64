// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseReadOnlyDomains.h"

#include "VerseAssetUtils.h"
#include "VerseFileUtils.h"

#include "ContentSources/Columns/ContentSourcesColumns.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Misc/Paths.h"
#include "TedsVersePathRegistry.h"

#if WITH_VERSE_COMPILER
#include "Interfaces/IPluginManager.h"
#include "ISolarisModule.h"
#include "VerseProjectTypes.h"
#include "VerseVM/VVMPackageTypes.h"
#endif

namespace VerseContentBrowser
{
	TArray<FVersePackagePath> FindVersePackagePaths()
	{
		TArray<FVersePackagePath> Packages;
#if WITH_VERSE_COMPILER
		if (!ISolarisModule::IsAvailable())
		{
			return Packages;
		}
		FVerseProjectContainer Project;
		ISolarisModule::Get().GetVersePackages(Project, [](FVersePackageContainer& Package)
		{
			return !Package.Settings.VersePath.IsEmpty();
		});
		for (const FVersePackageContainer& Package : Project.Packages)
		{
			const EVersePackageScope Scope = Package.Settings.VerseScope;
			const bool bIsAPI = Scope == EVersePackageScope::PublicAPI || Scope == EVersePackageScope::InternalAPI;
			Packages.Add({
				.VersePath = Package.Settings.VersePath,
				.bIsReadOnly = Package.Settings.VerseRole != EVersePackageRole::Source || bIsAPI,
				.DirPath = Package.DirPath,
				.Name = Package.Name });
		}
#endif
		return Packages;
	}

#if WITH_VERSE_COMPILER
	static TArray<FVersePackagePath> MakeVersePluginPaths(TConstArrayView<TSharedRef<IPlugin>> Plugins)
	{
		TArray<FVersePackagePath> PluginPaths;
		for (const TSharedRef<IPlugin>& Plugin : Plugins)
		{
			if (!Plugin->GetVersePath().IsEmpty() && Plugin->IsMounted())
			{
				const EVerseScope::Type Scope = Plugin->GetDescriptor().VerseScope;
				PluginPaths.Add({
					.VersePath = Plugin->GetVersePath(),
					.bIsReadOnly = Scope == EVerseScope::PublicAPI || Scope == EVerseScope::InternalAPI,
					.DirPath = FPaths::ConvertRelativePathToFull(Plugin->GetContentDir()),
					.Name = Plugin->GetName() });
			}
		}
		return PluginPaths;
	}
#endif

	TArray<FVersePackagePath> FindVersePluginPaths()
	{
#if WITH_VERSE_COMPILER
		return MakeVersePluginPaths(IPluginManager::Get().GetEnabledPluginsWithContent());
#else
		return {};
#endif
	}

	TArray<FVersePackagePath> FindVerseCodePluginPaths()
	{
#if WITH_VERSE_COMPILER
		// As the Verse compiler, which builds the Verse files of these plugins only
		return MakeVersePluginPaths(IPluginManager::Get().GetEnabledPluginsWithVerse());
#else
		return {};
#endif
	}

	TArray<FVersePackagePath> FindVersePluginsWithNoPackage(TConstArrayView<FVersePackagePath> Packages, TConstArrayView<FVersePackagePath> Plugins)
	{
		TArray<FVersePackagePath> PluginsWithNoPackage;
		for (const FVersePackagePath& Plugin : Plugins)
		{
			// The Verse compiler gives the package of a plugin the content folder of the plugin, and plugins can share a Verse path
			FString PluginDir = Plugin.DirPath;
			FPaths::NormalizeDirectoryName(PluginDir);
			const bool bHasPackage = Packages.ContainsByPredicate([&PluginDir](const FVersePackagePath& Package)
			{
				FString PackageDir = Package.DirPath;
				FPaths::NormalizeDirectoryName(PackageDir);
				return !PackageDir.IsEmpty() && FPaths::IsSamePath(PackageDir, PluginDir);
			});
			if (!bHasPackage)
			{
				FVersePackagePath& Added = PluginsWithNoPackage.Add_GetRef(Plugin);
				Added.bIsReadOnly = IsReadOnlyVersePlugin(Plugin, Packages);
			}
		}
		return PluginsWithNoPackage;
	}

	bool IsReadOnlyVersePlugin(const FVersePackagePath& Plugin, TConstArrayView<FVersePackagePath> Packages)
	{
		// A plugin of Epic with no Verse scope is editable, and its domain of read-only packages, such as /Fortnite.com, tells that it is
		// not the user's
		FStringView Domain(Plugin.VersePath);
		int32 DomainEnd = INDEX_NONE;
		if (Domain.RightChop(1).FindChar(TEXT('/'), DomainEnd))
		{
			Domain.LeftInline(DomainEnd + 1);
		}
		// The package of a plugin with Verse code has the folder of the plugin, and is read-only with only a digest
		FString PluginDir = Plugin.DirPath;
		FPaths::NormalizeDirectoryName(PluginDir);
		const bool bHasReadOnlyPackage = Packages.ContainsByPredicate([&PluginDir](const FVersePackagePath& Package)
		{
			FString PackageDir = Package.DirPath;
			FPaths::NormalizeDirectoryName(PackageDir);
			return Package.bIsReadOnly && !PackageDir.IsEmpty() && IsSameFolder(PackageDir, PluginDir);
		});
		return Plugin.bIsReadOnly || bHasReadOnlyPackage || IsReadOnlyVerseDomain(Domain, Packages);
	}

	bool IsReadOnlyVerseDomain(FStringView VersePath, TConstArrayView<FVersePackagePath> Packages)
	{
		auto IsAtOrBelow = [](FStringView Path, FStringView Prefix)
		{
			Prefix.TrimEndInline();
			if (Prefix.EndsWith(TEXT('/')))
			{
				Prefix.LeftChopInline(1);
			}
			return Path.StartsWith(Prefix, ESearchCase::IgnoreCase) && (Path.Len() == Prefix.Len() || Path[Prefix.Len()] == TEXT('/'));
		};
		bool bHasPackage = false;
		for (const FVersePackagePath& Package : Packages)
		{
			if (IsAtOrBelow(Package.VersePath, VersePath) || IsAtOrBelow(VersePath, Package.VersePath))
			{
				if (!Package.bIsReadOnly)
				{
					return false;
				}
				bHasPackage = true;
			}
		}
		return bHasPackage;
	}

	void UpdateReadOnlyDomains(UE::Editor::DataStorage::ICoreProvider& Storage, TConstArrayView<FVersePackagePath> Packages,
		TConstArrayView<FVersePackagePath> Plugins, TConstArrayView<UE::Editor::DataStorage::RowHandle> ExtraDomainRows,
		TSet<UE::Editor::DataStorage::RowHandle>& InOutTaggedRows)
	{
		using namespace UE::Editor::DataStorage;

		const RowHandle RootRow = GetVersePathRootRow(Storage).GetValueOr(FTedsRowHandle{});
		if ((Packages.IsEmpty() && Plugins.IsEmpty()) || !Storage.IsRowAvailable(RootRow))
		{
			ClearReadOnlyDomains(Storage, InOutTaggedRows);
			return;
		}

		TSet<RowHandle> ReadOnlyRows;
		const TArray<RowHandle> DomainRows = GetVersePathChildRows(Storage, RootRow).GetValueOr(TArray<RowHandle>());
		// A domain of the registry has packages, which tell its state. A plugin of Epic with no Verse code and no API scope, such as one
		// at /Fortnite.com/Season44_BRLobby, is editable, so it would make such a domain editable
		for (const RowHandle Row : DomainRows)
		{
			const FString VersePath = GetVersePathStringForRow(Storage, Row).GetValueOr(FString());
			if (!VersePath.IsEmpty() && IsReadOnlyVerseDomain(VersePath, Packages))
			{
				ReadOnlyRows.Add(Row);
			}
		}
		for (const RowHandle Row : ExtraDomainRows)
		{
			const FString VersePath = GetItemVersePath(Storage, Row);
			if (!VersePath.IsEmpty() && IsReadOnlyVerseDomain(VersePath, Plugins))
			{
				ReadOnlyRows.Add(Row);
			}
		}
		// The tag of a domain which is not in DomainRows or ExtraDomainRows stays, as the virtual modules of the extra items of a test
		// are not the ones of the open views
		for (TSet<RowHandle>::TIterator It = InOutTaggedRows.CreateIterator(); It; ++It)
		{
			if (!Storage.IsRowAvailable(*It))
			{
				It.RemoveCurrent();
			}
			else if (!ReadOnlyRows.Contains(*It) && (DomainRows.Contains(*It) || ExtraDomainRows.Contains(*It)))
			{
				Storage.RemoveColumn<FReadOnlyNavigableRowTag>(*It);
				It.RemoveCurrent();
			}
		}
		for (const RowHandle Row : ReadOnlyRows)
		{
			if (!InOutTaggedRows.Contains(Row) && !Storage.HasColumns<FReadOnlyNavigableRowTag>(Row))
			{
				Storage.AddColumn<FReadOnlyNavigableRowTag>(Row);
				InOutTaggedRows.Add(Row);
			}
		}
	}

	void ClearReadOnlyDomains(UE::Editor::DataStorage::ICoreProvider& Storage, TSet<UE::Editor::DataStorage::RowHandle>& InOutTaggedRows)
	{
		for (const UE::Editor::DataStorage::RowHandle Row : InOutTaggedRows)
		{
			if (Storage.IsRowAvailable(Row))
			{
				Storage.RemoveColumn<FReadOnlyNavigableRowTag>(Row);
			}
		}
		InOutTaggedRows.Reset();
	}
}
