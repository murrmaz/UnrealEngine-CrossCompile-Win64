// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ToolsetRegistry/SoftObjectPathSafe.h"
#include "ToolsetRegistry/ObjectAccess.h"
#include "SoftObjectPathSafePrivate.h"

#include "Misc/PackageName.h"
#include "UObject/GarbageCollection.h"
#include "UObject/IsSavingPackageIgnoreScope.h"
#include "UObject/Object.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

namespace UE::ToolsetRegistry
{
	FString MakeNotLoadedError(const FString& Path)
	{
		return MakeUnsafeReadError(FString::Printf(TEXT("%s is not loaded and"), *Path), TEXT("loaded"));
	}

	TValueOrError<UObject*, FString> ResolveObjectSafe(const FSoftObjectPath& Path)
	{
		if (IsGarbageCollectingAndLockingUObjectHashTables())
		{
			return MakeError(MakeUnsafeReadError(Path.ToString(), TEXT("resolved")));
		}

		UObject* Object = nullptr;
		{
			FIsSavingPackageIgnoreScope IsSavingPackageIgnoreScope;
			Object = Path.ResolveObject();
		}

		// PreSave may have changed objects in the saving package.
		if (Object && UE::IsSavingPackage(Object))
		{
			return MakeError(MakeUnsafeReadError(
				FString::Printf(TEXT("%s in package %s"), *Path.ToString(), *Object->GetPackage()->GetName()), TEXT("used")));
		}

		return MakeValue(Object);
	}

	TValueOrError<UObject*, FString> TryLoadSafe(const FSoftObjectPath& Path)
	{
		TValueOrError<UObject*, FString> Resolved = ResolveObjectSafe(Path);
		if (Resolved.HasError() || Path.IsNull())
		{
			return Resolved;
		}
		if (UObject* Object = Resolved.GetValue(); Object && !Object->HasAnyFlags(IncompleteLoadFlags))
		{
			return Resolved;
		}
		if (UE::IsSavingPackage())
		{
			return MakeError(MakeNotLoadedError(Path.ToString()));
		}
		return MakeValue(Path.TryLoad());
	}

	TValueOrError<UObject*, FString> TryLoadSafe(const FString& InPath)
	{
		const FString Path = FPackageName::ExportTextPathToObjectPath(InPath);
		// Mirrors ResolveName2 (UObjectGlobals.cpp), which maps a short script package name to its long name.
		int32 DotIndex = INDEX_NONE;
		if (!Path.StartsWith(TEXT("/")) && Path.FindChar(TEXT('.'), DotIndex))
		{
			if (const FName* ScriptPackageName = FPackageName::FindScriptPackageName(FName(FStringView(Path).Left(DotIndex))))
			{
				return TryLoadSafe(FSoftObjectPath(ScriptPackageName->ToString() + Path.Mid(DotIndex)));
			}
		}
		return TryLoadSafe(FSoftObjectPath(Path));
	}
}
