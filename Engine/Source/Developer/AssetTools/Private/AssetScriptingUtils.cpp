// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AssetScriptingUtils.h"

#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Blueprint/BlueprintSupport.h"
#include "ContentBrowserDataFilter.h"
#include "ContentBrowserDataSubsystem.h"
#include "ContentBrowserItem.h"
#include "Editor.h"
#include "Editor/AssetReferenceFilter.h"
#include "EditorScriptingHelpers.h"
#include "IAssetTools.h"
#include "IContentBrowserDataModule.h"
#include "Internationalization/Regex.h"
#include "Misc/AssetRegistryInterface.h"
#include "Misc/NamePermissionList.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/StringBuilder.h"
#include "Subsystems/EditorAssetSubsystem.h"
#include "UObject/CoreRedirects.h"
#include "UObject/IsSavingPackageIgnoreScope.h"
#include "UObject/NameTypes.h"
#include "UObject/Package.h"
#include "UObject/SoftObjectPath.h"
#include "UObject/TopLevelAssetPath.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

namespace AssetScriptingUtils
{
	namespace Private
	{
		/** Replaces each package path of Text by what Convert returns for it, unless that is empty. */
		FString ConvertPackagePathsInText(const FString& Text, TFunctionRef<FString(const FString& PackagePath)> Convert)
		{
			if (!Text.Contains(TEXT("/")))
			{
				return Text;
			}
			static const FRegexPattern PackagePathPattern(TEXT("(?<![A-Za-z0-9_.])/[A-Za-z0-9_\\-]+(/[A-Za-z0-9_\\-]+)+"));
			FRegexMatcher Matcher(PackagePathPattern, Text);
			FString Result;
			int32 Copied = 0;
			while (Matcher.FindNext())
			{
				const int32 Begin = Matcher.GetMatchBeginning();
				const int32 End = Matcher.GetMatchEnding();
				const FString Converted = Convert(Text.Mid(Begin, End - Begin));
				if (!Converted.IsEmpty())
				{
					Result += Text.Mid(Copied, Begin - Copied) + Converted;
					Copied = End;
				}
			}
			return Copied == 0 ? Text : Result + Text.Mid(Copied);
		}

		/**
		 * Calls Visit for each reference a value holds, at any depth of its structs and containers, until it returns false:
		 * the object of an object or interface reference, or the path of a soft reference (which may not be loaded).
		 */
		bool ForEachReference(const FProperty& Property, const void* Value, TFunctionRef<bool(const UObject* Object, const FSoftObjectPath& SoftPath)> Visit)
		{
			if (const FSoftObjectProperty* SoftObjectProperty = CastField<FSoftObjectProperty>(&Property))
			{
				return Visit(nullptr, SoftObjectProperty->GetPropertyValue(Value).ToSoftObjectPath());
			}
			if (const FObjectPropertyBase* ObjectProperty = CastField<FObjectPropertyBase>(&Property))
			{
				return Visit(ObjectProperty->GetObjectPropertyValue(Value), FSoftObjectPath());
			}
			if (const FInterfaceProperty* InterfaceProperty = CastField<FInterfaceProperty>(&Property))
			{
				return Visit(InterfaceProperty->GetPropertyValue(Value).GetObject(), FSoftObjectPath());
			}
			if (const FStructProperty* StructProperty = CastField<FStructProperty>(&Property))
			{
				for (TFieldIterator<FProperty> It(StructProperty->Struct); It; ++It)
				{
					for (int32 Index = 0; Index < It->ArrayDim; ++Index)
					{
						if (!ForEachReference(**It, It->ContainerPtrToValuePtr<void>(Value, Index), Visit))
						{
							return false;
						}
					}
				}
				return true;
			}
			if (const FArrayProperty* ArrayProperty = CastField<FArrayProperty>(&Property))
			{
				FScriptArrayHelper Array(ArrayProperty, Value);
				for (int32 Index = 0; Index < Array.Num(); ++Index)
				{
					if (!ForEachReference(*ArrayProperty->Inner, Array.GetRawPtr(Index), Visit))
					{
						return false;
					}
				}
				return true;
			}
			if (const FSetProperty* SetProperty = CastField<FSetProperty>(&Property))
			{
				FScriptSetHelper Set(SetProperty, Value);
				for (FScriptSetHelper::FIterator It(Set); It; ++It)
				{
					if (!ForEachReference(*SetProperty->ElementProp, Set.GetElementPtr(It), Visit))
					{
						return false;
					}
				}
				return true;
			}
			if (const FMapProperty* MapProperty = CastField<FMapProperty>(&Property))
			{
				FScriptMapHelper Map(MapProperty, Value);
				for (FScriptMapHelper::FIterator It(Map); It; ++It)
				{
					if (!ForEachReference(*MapProperty->KeyProp, Map.GetKeyPtr(It), Visit)
						|| !ForEachReference(*MapProperty->ValueProp, Map.GetValuePtr(It), Visit))
					{
						return false;
					}
				}
			}
			return true;
		}

		FAssetData FindAssetData(IAssetRegistry& AssetRegistry, const FString& RequestedPackageName, const FString& PackageName, const FString& AssetName, bool bScanUnregisteredPackage)
		{
			const FSoftObjectPath ResolvedPath(FString::Printf(TEXT("%s.%s"), *PackageName, *AssetName));
			FAssetData Asset = AssetRegistry.GetAssetByObjectPath(AssetRegistry.GetRedirectedObjectPath(ResolvedPath));
			if (!Asset.IsValid())
			{
				// The requested package may be an alias folder, which only the Content Browser item knows about.
				// An alias item is keyed by its own object path (AliasFolder/Name_Hash.Name_Hash), not by the asset it stands for.
				if (const UContentBrowserDataSubsystem* ContentBrowserData = IContentBrowserDataModule::Get().GetSubsystem())
				{
					const FString RequestedItemPath = FString::Printf(TEXT("%s.%s"), *RequestedPackageName, *AssetName);
					for (const FString& ItemPath : { RequestedItemPath, ConvertToVirtualPath(ResolvedPath.ToString()) })
					{
						FSoftObjectPath AliasedPath;
						if (ContentBrowserData->GetItemAtPath(FName(*ItemPath), EContentBrowserItemTypeFilter::IncludeFiles).GetItemAliasedPath(AliasedPath))
						{
							Asset = AssetRegistry.GetAssetByObjectPath(AliasedPath);
							break;
						}
					}
				}
			}
			// The package exists on disk but the registry has not scanned it yet.
			FString PackageFilename;
			if (bScanUnregisteredPackage && !Asset.IsValid() && FPackageName::DoesPackageExist(PackageName, &PackageFilename))
			{
				AssetRegistry.ScanFilesSynchronous({ PackageFilename });
				Asset = AssetRegistry.GetAssetByObjectPath(AssetRegistry.GetRedirectedObjectPath(ResolvedPath));
			}
			return Asset;
		}

		/** Whether a user could see the asset Asset describes, and edit it if bRequireWritable, in the content browser. */
		EAssetAccess GetAssetDataAccess(const FAssetData& Asset, bool bRequireWritable)
		{
			const IAssetTools& AssetTools = IAssetTools::Get();
			if (!AssetTools.IsAssetVisible(Asset))
			{
				return EAssetAccess::NotVisible;
			}
			if (bRequireWritable && AssetTools.IsAssetReadOnly(Asset))
			{
				return EAssetAccess::ReadOnly;
			}
			return EAssetAccess::Allowed;
		}

		/** Whether the user can see Folder, and write in it if bRequireWritable, for a path the asset registry has no asset for. */
		EAssetAccess GetFolderAccess(const FString& Folder, bool bRequireWritable)
		{
			IAssetTools& AssetTools = IAssetTools::Get();
			if (!AssetTools.GetFolderPermissionList()->PassesStartsWithFilter(Folder))
			{
				return EAssetAccess::NotVisible;
			}
			if (bRequireWritable && !AssetTools.AllPassWritableFolderFilter({ Folder }))
			{
				return EAssetAccess::ReadOnly;
			}
			return EAssetAccess::Allowed;
		}

		/** Whether AssetName is the name of Asset, or of the class Asset generates when it is a Blueprint. */
		bool IsAssetNamed(const FAssetData& Asset, const FString& AssetName)
		{
			// A Blueprint class (Foo.Foo_C) is judged through its Blueprint, the only one of the two the permission lists know.
			const FString GeneratedClassPath = FPackageName::ExportTextPathToObjectPath(Asset.GetTagValueRef<FString>(FBlueprintTags::GeneratedClassPath));
			return Asset.AssetName.ToString() == AssetName || FPackageName::ObjectPathToObjectName(GeneratedClassPath) == AssetName;
		}

		/** GetAssetDataAccess for Asset. A redirector also needs its own folder to be visible, and is judged as the asset it leads to. */
		EAssetAccess GetAssetOrRedirectionAccess(IAssetRegistry& AssetRegistry, const FAssetData& Asset, bool bRequireWritable)
		{
			if (!Asset.IsRedirector())
			{
				return GetAssetDataAccess(Asset, bRequireWritable);
			}
			// A redirector is not an asset type the user sees, so its own folder stands in for it.
			if (!IAssetTools::Get().GetFolderPermissionList()->PassesStartsWithFilter(Asset.PackagePath))
			{
				return EAssetAccess::NotVisible;
			}
			// While the registry is gathering, following a redirect scans for its destination, and the scan broadcasts the
			// registry's asset events to their listeners, which must not run during a save; the redirector's folder then decides.
			if (UE::IsSavingPackage() && (AssetRegistry.IsGathering() || !AssetRegistry.IsSearchAllAssets()))
			{
				return GetFolderAccess(Asset.PackageName.ToString(), bRequireWritable);
			}
			// A redirector that leads to a sub-object or to a Blueprint class is judged as the asset that holds it.
			FSoftObjectPath DestinationPath;
			{
				// The redirector can be in memory, and the registry finds that one by object.
				UE::FIsSavingPackageIgnoreScope IsSavingPackageIgnoreScope;
				DestinationPath = AssetRegistry.GetRedirectedObjectPath(Asset.GetSoftObjectPath());
			}
			const FString DestinationName = DestinationPath.GetAssetName();
			TArray<FAssetData> DestinationAssets;
			{
				// The registry also reports in-memory assets, which it finds by object.
				UE::FIsSavingPackageIgnoreScope IsSavingPackageIgnoreScope;
				AssetRegistry.GetAssetsByPackageName(DestinationPath.GetLongPackageFName(), DestinationAssets);
			}
			const FAssetData* Destination = DestinationAssets.FindByPredicate([&DestinationName](const FAssetData& Candidate)
			{
				return IsAssetNamed(Candidate, DestinationName);
			});
			if (!Destination || Destination->IsRedirector())
			{
				return GetFolderAccess(DestinationPath.GetLongPackageName(), bRequireWritable);
			}
			return GetAssetDataAccess(*Destination, bRequireWritable);
		}
	}

	EAssetAccess GetAssetAccess(const UObject& Asset, bool bRequireWritable)
	{
		// Visibility and writability only consult the class and package path, so registry tags are not needed
		const FAssetData AssetData(&Asset, FAssetData::ECreationFlags::SkipAssetRegistryTagsGathering);
		return Private::GetAssetDataAccess(AssetData, bRequireWritable);
	}

	EAssetAccess GetAssetAccess(const FSoftObjectPath& ObjectPath, bool bRequireWritable)
	{
		TStringBuilder<FName::StringBufferSize> ObjectPathString;
		ObjectPath.ToString(ObjectPathString);
		const UObject* LoadedAsset;
		{
			// The filter can also look up classes on first use. Keep permission checks outside this scope.
			UE::FIsSavingPackageIgnoreScope IsSavingPackageIgnoreScope;
			LoadedAsset = FindObject<UObject>(nullptr, *ObjectPathString);
			if (LoadedAsset && UE::AssetRegistry::FFiltering::ShouldSkipAsset(LoadedAsset))
			{
				return EAssetAccess::Allowed;
			}
		}
		if (LoadedAsset)
		{
			return GetAssetAccess(*LoadedAsset, bRequireWritable);
		}

		const FAssetData AssetData = IAssetRegistry::GetChecked().GetAssetByObjectPath(ObjectPath, /*bIncludeOnlyOnDiskAssets=*/true);
		return AssetData.IsValid() ? Private::GetAssetDataAccess(AssetData, bRequireWritable) : EAssetAccess::Allowed;
	}

	EAssetAccess GetPathAccess(const UObject* Outer, const FString& Name, bool bRequireWritable)
	{
		if (Name.Len() >= NAME_SIZE)
		{
			return EAssetAccess::NotVisible;
		}

		// 1. Package: The one the engine loaders resolve Name to
		const FString ObjectPath = FPackageName::ExportTextPathToObjectPath(Name);
		FStringView FirstNameView;
		FStringView NameAfterFirst;
		FPackageName::ObjectPathSplitFirstName(FStringView(ObjectPath), FirstNameView, NameAfterFirst);
		const FString FirstName(FirstNameView);
		FString PackageName = FirstName;
		// With no outer, a short first name followed by more is the name of any object in memory, which then stands as the outer.
		if (!Outer && FPackageName::IsShortPackageName(FirstName) && FirstName.Len() < ObjectPath.Len() && !FPackageName::FindScriptPackageName(*FirstName))
		{
			// The lookups in steps 1-3 only read, so they also run while a package is saving. Keep permission checks outside these scopes.
			UE::FIsSavingPackageIgnoreScope IsSavingPackageIgnoreScope;
			Outer = StaticFindFirstObject(UObject::StaticClass(), FirstName, EFindFirstObjectOptions::NativeFirst, ELogVerbosity::NoLogging);
		}
		const bool bIsRelativeToOuter = Outer && FPackageName::IsShortPackageName(FirstName);
		if (bIsRelativeToOuter)
		{
			PackageName = Outer->GetPackage()->GetName();
		}
		// A short script package name ("Engine.Actor") stands for its long name.
		else if (const FName* ScriptPackageName = FPackageName::IsShortPackageName(FirstName) ? FPackageName::FindScriptPackageName(*FirstName) : nullptr)
		{
			PackageName = ScriptPackageName->ToString();
		}
		else
		{
			// A name that is the path of a package file is judged as the package of that file.
			FString MountedPackageName;
			if (FPackageName::TryConvertToMountedPath(ObjectPath, nullptr, &MountedPackageName, nullptr, nullptr, nullptr))
			{
				PackageName = MoveTemp(MountedPackageName);
			}
			PackageName = FCoreRedirects::GetRedirectedName(ECoreRedirectFlags::Type_Package, FCoreRedirectObjectName(NAME_None, NAME_None, FName(*PackageName))).PackageName.ToString();
		}

		// 2. Not content: Code and objects in memory are always visible, code is never writable, and the folder lists decide the rest
		if (FPackageName::IsScriptPackage(PackageName))
		{
			return bRequireWritable ? EAssetAccess::ReadOnly : EAssetAccess::Allowed;
		}
		// A name the loaders resolve to no package is judged as a folder, like any unknown path.
		if (!PackageName.StartsWith(TEXT("/")))
		{
			return Private::GetFolderAccess(PackageName, bRequireWritable);
		}
		if (FPackageName::IsMemoryPackage(PackageName) || FPackageName::IsTempPackage(PackageName) || FPackageName::IsInEngineTransientPackages(PackageName))
		{
			return bRequireWritable ? Private::GetFolderAccess(PackageName, bRequireWritable) : EAssetAccess::Allowed;
		}
		// A package of types generated at runtime (e.g. by Python) is not under /Script, and holds no asset either.
		const UPackage* LoadedPackage;
		{
			UE::FIsSavingPackageIgnoreScope IsSavingPackageIgnoreScope;
			LoadedPackage = FindPackage(nullptr, *PackageName);
		}
		if (LoadedPackage && LoadedPackage->HasAnyPackageFlags(PKG_ContainsScript))
		{
			return bRequireWritable ? EAssetAccess::ReadOnly : EAssetAccess::Allowed;
		}

		// 3. Assets: The ones the registry has for the package, and the name of the one Name refers to
		IAssetRegistry& AssetRegistry = IAssetRegistry::GetChecked();
		TArray<FAssetData> PackageAssets;
		// Waiting broadcasts the registry's asset events to their listeners, which must not run during a save, so a package
		// still being gathered is judged from what the registry already has.
		if (!UE::IsSavingPackage())
		{
			AssetRegistry.WaitForPackage(PackageName);
		}
		{
			// The registry also reports in-memory assets, which it finds by object.
			UE::FIsSavingPackageIgnoreScope IsSavingPackageIgnoreScope;
			AssetRegistry.GetAssetsByPackageName(FName(*PackageName), PackageAssets);
		}

		const FString FullObjectPath = bIsRelativeToOuter ? FPackageName::ObjectPathCombine(Outer->GetPathName(), ObjectPath) : ObjectPath;
		const FString AssetName = FSoftObjectPath(FullObjectPath).GetAssetName();

		// 4. Decision: The asset Name refers to, or is a sub-object of, decides.
		// With none in the registry (a package path, an object that is not an asset), the main asset of the package does,
		// and the folder when the package has no asset.
		TArray<const FAssetData*> Assets;
		for (const FAssetData& Asset : PackageAssets)
		{
			// An external object (an actor saved in its own package) is not an asset type, so its folder decides.
			if (!Asset.GetOptionalOuterPathName().IsNone())
			{
				continue;
			}
			if (!AssetName.IsEmpty() && Private::IsAssetNamed(Asset, AssetName))
			{
				return Private::GetAssetOrRedirectionAccess(AssetRegistry, Asset, bRequireWritable);
			}
			Assets.Add(&Asset);
		}
		const FAssetData* MainAsset = UE::AssetRegistry::GetMostImportantAsset(Assets);
		return MainAsset ? Private::GetAssetOrRedirectionAccess(AssetRegistry, *MainAsset, bRequireWritable) : Private::GetFolderAccess(PackageName, bRequireWritable);
	}

	EAssetAccess GetPathAccess(const FString& Path, bool bRequireWritable)
	{
		FString NormalizedPath;
		if (Path.Len() >= NAME_SIZE || !TryConvertToInternalPath(Path, NormalizedPath))
		{
			return EAssetAccess::NotVisible;
		}
		return GetPathAccess(nullptr, NormalizedPath, bRequireWritable);
	}

	bool DoesPathExist(const FString& Path)
	{
		UEditorAssetSubsystem* Assets = GEditor ? GEditor->GetEditorSubsystem<UEditorAssetSubsystem>() : nullptr;
		check(Assets);
		// A trailing slash leaves no asset name for DoesAssetExist to check, which makes it log an
		// engine error rather than just returning false.
		const bool bHasAssetName = !Path.EndsWith(TEXT("/"));
		bool bExists = Assets->DoesDirectoryExist(Path) || (bHasAssetName && Assets->DoesAssetExist(Path));
		FString InternalPath;
		if (!bExists && bHasAssetName && TryConvertToInternalPath(Path, InternalPath))
		{
			// DoesAssetExist reads only the asset registry, which may not have gathered a package written or synced since it was
			// populated. IAssetTools::FindAssetByObjectPath also finds those.
			FString FailureReason;
			bExists = IAssetTools::Get().FindAssetByObjectPath(FSoftObjectPath(EditorScriptingHelpers::ConvertAnyPathToObjectPath(InternalPath, FailureReason))).IsValid();
		}
		return bExists && GetPathAccess(Path, /* bRequireWritable */ false) != EAssetAccess::NotVisible;
	}

	EAssetAccess GetNewAssetAccess(const FString& ObjectPath)
	{
		IAssetTools& AssetTools = IAssetTools::Get();
		const FString PackageName = FPackageName::ObjectPathToPackageName(ObjectPath);
		if (!AssetTools.AllPassWritableFolderFilter({ PackageName }))
		{
			return EAssetAccess::ReadOnly;
		}
		if (!AssetTools.IsObjectPathAllowed(ObjectPath))
		{
			return EAssetAccess::PathNotAllowed;
		}
		if (!AssetTools.GetFolderPermissionList()->PassesStartsWithFilter(FPackageName::GetLongPackagePath(PackageName)))
		{
			return EAssetAccess::NotVisible;
		}
		return EAssetAccess::Allowed;
	}

	ENewAssetPath ResolveNewAssetPath(const FString& Path, FString& OutPackageName, FText* OutInvalidReason)
	{
		if (!TryConvertToInternalPath(Path, OutPackageName)
			|| !FPackageName::IsValidLongPackageName(OutPackageName, /* bIncludeReadOnlyRoots */ false, OutInvalidReason))
		{
			return ENewAssetPath::Invalid;
		}
		// A package can be in memory without an asset, e.g. after a failed load probing for a free name
		UPackage* LoadedPackage = FindPackage(nullptr, *OutPackageName);
		if ((LoadedPackage && FindObject<UObject>(LoadedPackage, *FPackageName::GetLongPackageAssetName(OutPackageName)))
			|| FPackageName::DoesPackageExist(OutPackageName))
		{
			return ENewAssetPath::AlreadyExists;
		}
		switch (GetNewAssetAccess(OutPackageName + TEXT(".") + FPackageName::GetLongPackageAssetName(OutPackageName)))
		{
		case EAssetAccess::PathNotAllowed:
			return ENewAssetPath::PathNotAllowed;
		case EAssetAccess::NotVisible:
			return ENewAssetPath::NotVisible;
		case EAssetAccess::ReadOnly:
			return ENewAssetPath::ReadOnly;
		default:
			return ENewAssetPath::Valid;
		}
	}

	UObject* LoadAccessibleObject(const FSoftObjectPath& Path, UClass* Class, EAssetAccess* OutAccess)
	{
		EAssetAccess LocalAccess = EAssetAccess::Allowed;
		EAssetAccess& Access = OutAccess ? *OutAccess : LocalAccess;
		Access = EAssetAccess::Allowed;
		auto IfOfClass = [Class](UObject* Object) -> UObject*
		{
			return Object && (!Class || Object->IsA(Class)) ? Object : nullptr;
		};

		if (Path.IsNull())
		{
			return nullptr;
		}
		const FString RequestedPackageName = Path.GetLongPackageName();
		FString PackageName;
		if (!TryConvertToInternalPath(RequestedPackageName, PackageName))
		{
			return nullptr;
		}
		// 1. Script: Always allowed
		if (FPackageName::IsScriptPackage(PackageName))
		{
			return IfOfClass(Path.TryLoad());
		}

		IAssetRegistry& AssetRegistry = IAssetRegistry::GetChecked();
		const FString AssetName = Path.GetAssetName().IsEmpty() ? FPackageName::GetShortName(PackageName) : Path.GetAssetName();

		// A Blueprint class name (Foo_C) is looked up as its Blueprint.
		FAssetData Asset;
		FSoftObjectPath GeneratedClassPath;
		const bool bIsClassName = AssetName.EndsWith(TEXT("_C"), ESearchCase::IgnoreCase);
		auto ResolveBlueprint = [&AssetRegistry, &RequestedPackageName, &PackageName, &AssetName, &Asset, &GeneratedClassPath]()
		{
			const FAssetData Blueprint = Private::FindAssetData(AssetRegistry, RequestedPackageName, PackageName, AssetName.LeftChop(2), /*bScanUnregisteredPackage=*/ false);
			const FSoftObjectPath TaggedClassPath(FPackageName::ExportTextPathToObjectPath(Blueprint.GetTagValueRef<FString>(FBlueprintTags::GeneratedClassPath)));
			if (Blueprint.IsValid() && !TaggedClassPath.IsNull())
			{
				Asset = Blueprint;
				GeneratedClassPath = TaggedClassPath;
			}
		};
		if (bIsClassName)
		{
			ResolveBlueprint();
		}
		if (!Asset.IsValid())
		{
			Asset = Private::FindAssetData(AssetRegistry, RequestedPackageName, PackageName, AssetName, /*bScanUnregisteredPackage=*/ true);
			// That scan registers a Blueprint package the registry had not seen, which the first probe could not find.
			if (!Asset.IsValid() && bIsClassName)
			{
				ResolveBlueprint();
			}
		}
		// 2. Missing or hidden: Refused
		if (!Asset.IsValid())
		{
			return nullptr;
		}
		if (GetPathAccess(nullptr, FTopLevelAssetPath(Asset.PackageName, Asset.AssetName).ToString(), /* bRequireWritable */ false) == EAssetAccess::NotVisible)
		{
			Access = EAssetAccess::NotVisible;
			return nullptr;
		}
		// 3. Visible Blueprint class, loaded from the Blueprint that passed, or visible asset
		UObject* Loaded = GeneratedClassPath.IsNull() ? Asset.GetAsset() : GeneratedClassPath.TryLoad();
		if (!Loaded || Path.GetSubPathUtf8String().IsEmpty())
		{
			return IfOfClass(Loaded);
		}
		// 4. Visible sub-object inside the class or the asset
		return IfOfClass(FSoftObjectPath(FSoftObjectPath(Loaded).GetAssetPath(), Path.GetSubPathUtf8String()).ResolveObject());
	}

	UObject* LoadAccessibleObject(const FString& Path, UClass* Class, EAssetAccess* OutAccess)
	{
		// Checked as text first: FSoftObjectPath rejects a path that still holds "..", and FName asserts on NAME_SIZE characters or more.
		FString InternalPath;
		if (!TryConvertToInternalPath(Path, InternalPath) || InternalPath.Len() >= NAME_SIZE)
		{
			if (OutAccess)
			{
				*OutAccess = EAssetAccess::Allowed;
			}
			return nullptr;
		}
		return LoadAccessibleObject(FSoftObjectPath(InternalPath), Class, OutAccess);
	}

	const UObject* GetOwningAsset(const UObject* Object)
	{
		while (Object && !Object->IsAsset())
		{
			Object = Object->GetOuter();
		}
		return Object;
	}

	bool PassesAssetReferenceFilter(const UObject* ReferencingAsset, const FAssetData& ReferencedAsset, FText* OutFailureReason)
	{
		if (!GEditor)
		{
			return true;
		}
		FAssetReferenceFilterContext FilterContext;
		FilterContext.AddReferencingAsset(ReferencingAsset);
		const TSharedPtr<IAssetReferenceFilter> Filter = GEditor->MakeAssetReferenceFilter(FilterContext);
		return !Filter || Filter->PassesFilter(ReferencedAsset, OutFailureReason);
	}

	bool PassesAssetReferenceFilter(const UObject* ReferencingAsset, const FProperty& Property, const void* Value, FText* OutFailureReason, FAssetData* OutRefusedAsset)
	{
		if (!GEditor || !Value)
		{
			return true;
		}
		FAssetReferenceFilterContext FilterContext;
		FilterContext.AddReferencingAsset(ReferencingAsset);
		const TSharedPtr<IAssetReferenceFilter> Filter = GEditor->MakeAssetReferenceFilter(FilterContext);
		if (!Filter)
		{
			return true;
		}
		const FName ReferencingPackageName = ReferencingAsset ? ReferencingAsset->GetPackage()->GetFName() : NAME_None;
		return Private::ForEachReference(Property, Value, [&Filter, ReferencingPackageName, OutFailureReason, OutRefusedAsset](const UObject* Object, const FSoftObjectPath& SoftPath)
		{
			FAssetData AssetData;
			if (const UObject* Asset = GetOwningAsset(Object))
			{
				AssetData = FAssetData(Asset);
			}
			else if (!SoftPath.IsNull())
			{
				// A soft reference to an asset the registry does not know passes, as the editor's pickers cannot refuse it either
				AssetData = IAssetRegistry::GetChecked().GetAssetByObjectPath(SoftPath.GetWithoutSubPath());
			}
			if (!AssetData.IsValid() || AssetData.PackageName == ReferencingPackageName || Filter->PassesFilter(AssetData, OutFailureReason))
			{
				return true;
			}
			if (OutRefusedAsset)
			{
				*OutRefusedAsset = AssetData;
			}
			return false;
		});
	}

	bool TryConvertToInternalPath(const FString& Path, FString& OutInternalPath)
	{
		OutInternalPath = Path;
		// A stray "//" left behind by collapsing ".." can dodge a permission list's exact-prefix match
		FPaths::RemoveDuplicateSlashes(OutInternalPath);
		// An uncollapsed ".." can hide a real mount boundary from the virtual path resolver below
		const bool bCollapsed = FPaths::CollapseRelativeDirectories(OutInternalPath);
		if (UContentBrowserDataSubsystem* ContentBrowserData = IContentBrowserDataModule::Get().GetSubsystem())
		{
			FString InternalPath;
			if (ContentBrowserData->TryConvertVirtualPath(OutInternalPath, InternalPath) == EContentBrowserPathType::Internal)
			{
				OutInternalPath = MoveTemp(InternalPath);
			}
		}
		return bCollapsed;
	}

	FString ConvertToVirtualPath(const FString& InternalPath)
	{
		if (UContentBrowserDataSubsystem* ContentBrowserData = IContentBrowserDataModule::Get().GetSubsystem())
		{
			FName VirtualPath;
			ContentBrowserData->ConvertInternalPathToVirtual(InternalPath, VirtualPath);
			if (!VirtualPath.IsNone())
			{
				return VirtualPath.ToString();
			}
		}
		return InternalPath;
	}

	FString ConvertToVirtualPath(const UObject& Asset)
	{
		return ConvertToVirtualPath(Asset.GetPackage()->GetName());
	}

	FString ConvertToVirtualPathsInText(const FString& Text)
	{
		return Private::ConvertPackagePathsInText(Text, [](const FString& PackagePath) -> FString
		{
			// Only the paths of packages: classes and transient objects have no content browser path, and text can hold any path-like word
			if (FPackageName::IsScriptPackage(PackagePath) || PackagePath.StartsWith(GetTransientPackage()->GetName())
				|| !FPackageName::IsValidLongPackageName(PackagePath) || (!FindPackage(nullptr, *PackagePath) && !FPackageName::DoesPackageExist(PackagePath)))
			{
				return FString();
			}
			const FString VirtualPath = ConvertToVirtualPath(PackagePath);
			return VirtualPath == PackagePath ? FString() : VirtualPath;
		});
	}

	FString ConvertToInternalPathsInText(const FString& Text)
	{
		return Private::ConvertPackagePathsInText(Text, [](const FString& Path) -> FString
		{
			FString InternalPath;
			TryConvertToInternalPath(Path, InternalPath);
			return InternalPath != Path && FPackageName::IsValidLongPackageName(InternalPath) ? InternalPath : FString();
		});
	}
}
