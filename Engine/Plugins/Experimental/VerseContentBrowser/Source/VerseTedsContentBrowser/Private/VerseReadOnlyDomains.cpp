// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseReadOnlyDomains.h"

#include "ContentSources/Columns/ContentSourcesColumns.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "TedsVersePathRegistry.h"

#if WITH_VERSE_COMPILER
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
				.DirPath = Package.DirPath });
		}
#endif
		return Packages;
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
		TSet<UE::Editor::DataStorage::RowHandle>& InOutTaggedRows)
	{
		using namespace UE::Editor::DataStorage;

		const RowHandle RootRow = GetVersePathRootRow(Storage).GetValueOr(FTedsRowHandle{});
		if (Packages.IsEmpty() || !Storage.IsRowAvailable(RootRow))
		{
			ClearReadOnlyDomains(Storage, InOutTaggedRows);
			return;
		}

		TSet<RowHandle> ReadOnlyRows;
		for (const RowHandle Row : GetVersePathChildRows(Storage, RootRow).GetValueOr(TArray<RowHandle>()))
		{
			const FString VersePath = GetVersePathStringForRow(Storage, Row).GetValueOr(FString());
			if (!VersePath.IsEmpty() && IsReadOnlyVerseDomain(VersePath, Packages))
			{
				ReadOnlyRows.Add(Row);
			}
		}
		for (TSet<RowHandle>::TIterator It = InOutTaggedRows.CreateIterator(); It; ++It)
		{
			if (!Storage.IsRowAvailable(*It))
			{
				It.RemoveCurrent();
			}
			else if (!ReadOnlyRows.Contains(*It))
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
