// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Cooker/CookGlobalDependencies.h"

#include "Cooker/CookCommandLine.h"
#include "Cooker/CookDirector.h"
#include "Cooker/CookTypes.h"
#include "CookOnTheSide/CookLog.h"
#include "CoreGlobals.h"
#include "Hash/Blake3.h"
#include "Interfaces/ITargetPlatform.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigAccessTracking.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Guid.h"
#include "Misc/StringBuilder.h"
#include "Serialization/UnversionedPropertySerializationInternal.h"
#include "UObject/CoreRedirects.h"

namespace UE::Cook
{
	// This hash is calculated per platform from different settings and guids
	static TMap<const ITargetPlatform*, FBlake3Hash> GlobalHash;

	/**
	 * Commandline arguments that change the output of SavePackage for packages of any class, so changing them must
	 * invalidate incremental cook results. Names are given without the leading '-'.
	 * Arguments that change the output of only some classes belong in those classes' AppendToClassSchema instead.
	 * Projects add their own with +GlobalDependencyCommandLineArguments=<Name> in [CookSettings] of the Editor ini.
	 */
	static constexpr FStringView GlobalDependencyCommandLineArguments[] =
	{
		// Adds SAVE_CookSoftPackageReferences to SaveFlags
		TEXTVIEW("CookSoftPackageReferences"),
		// ECookInitializationFlags::CookEditorOptional: adds SAVE_Optional to SaveFlags
		TEXTVIEW("EditorOptional"),
		// ECookInitializationFlags::SkipEditorContent: /Engine/Editor and /Engine/VREditor packages are not saved
		TEXTVIEW("SkipEditorContent"),
		// Projects strip content during PreSave and serialization when cooking with -FastCook
		TEXTVIEW("FastCook"),
		// Select which device profile's CVars are applied while cooking the platform
		TEXTVIEW("DeviceProfile"),
		TEXTVIEW("CookCVarControl"),
		// Lazy pointer GUIDs are reassigned on load and then saved
		TEXTVIEW("AssignNewMapGuids"),
	};

	void CalculateGlobalDependenciesHash(const ITargetPlatform* Platform, ERequiredReachability RequiredReachability,
		bool bUnversioned, bool bEnableLogging)
	{
		UE::ConfigAccessTracking::FIgnoreScope Ignore;

		FBlake3 Hasher;

		UE_CLOGF(bEnableLogging, LogCook, Display, "CalculateGlobalDependenciesHash(%ls):", *Platform->PlatformName());

		{
			Hasher.Update(&CookIncrementalVersion, sizeof(CookIncrementalVersion));
			UE_CLOGF(bEnableLogging, LogCook, Display, "\tFGuid CookIncrementalVersion = %ls", *WriteToString<64>(CookIncrementalVersion));
		}

		{
			Hasher.Update(&ProjectCookIncrementalVersion, sizeof(ProjectCookIncrementalVersion));
			UE_CLOGF(bEnableLogging, LogCook, Display, "\t[Editor]:CookSettings.ProjectCookIncrementalVersion = %ls", *WriteToString<64>(ProjectCookIncrementalVersion));
		}

		{
			bool bValue = false;
			GConfig->GetBool(TEXT("Core.System"), TEXT("CanStripEditorOnlyExportsAndImports"), bValue, GEngineIni);
			Hasher.Update(&bValue, sizeof(bValue));
			UE_CLOGF(bEnableLogging, LogCook, Display, "\t[Engine]:Core.System.CanStripEditorOnlyExportsAndImports = %ls", bValue ? TEXT("True") : TEXT("False"));
		}

		// Defaults and platform conditions must match UE::SavePackageUtilities::CanStripUncookableSoftObjectPaths
		if (!Platform->AllowsEditorObjects() && !Platform->IsClientOnly())
		{
			bool bValue = true;
			GConfig->GetBool(TEXT("CookSettings"), TEXT("bStripUncookableSoftObjectPathsOnServer"), bValue, GEditorIni);
			Hasher.Update(&bValue, sizeof(bValue));
			UE_CLOGF(bEnableLogging, LogCook, Display, "\t[Editor]:CookSettings.bStripUncookableSoftObjectPathsOnServer = %ls", bValue ? TEXT("True") : TEXT("False"));
		}

		if (!Platform->AllowsEditorObjects() && !Platform->IsServerOnly())
		{
			bool bValue = true;
			GConfig->GetBool(TEXT("CookSettings"), TEXT("bStripUncookableSoftObjectPathsOnClient"), bValue, GEditorIni);
			Hasher.Update(&bValue, sizeof(bValue));
			UE_CLOGF(bEnableLogging, LogCook, Display, "\t[Editor]:CookSettings.bStripUncookableSoftObjectPathsOnClient = %ls", bValue ? TEXT("True") : TEXT("False"));
		}

#if !WITH_ENGINE
		{
			// A cooker without Engine doesn't leave out the classes ITargetPlatform::AllowObjectsOfClass disallows, so it can save
			// other packages than a cooker with Engine. Change the value when only the packages of cookers without Engine change.
			const FGuid CookWithoutEngineVersion(0x6B1F0C52, 0x93D84E7A, 0x8A25C1F6, 0x40E97B3D);
			Hasher.Update(&CookWithoutEngineVersion, sizeof(CookWithoutEngineVersion));
			UE_CLOGF(bEnableLogging, LogCook, Display, "\tFGuid CookWithoutEngineVersion = %ls", *WriteToString<64>(CookWithoutEngineVersion));
		}
#endif

		{
			bool bCanUseUnversionedPropertySerialization = CanUseUnversionedPropertySerialization(Platform);
			Hasher.Update(&bCanUseUnversionedPropertySerialization, sizeof(bCanUseUnversionedPropertySerialization));
			UE_CLOGF(bEnableLogging, LogCook, Display, "\tCanUseUnversionedPropertySerialization = %ls", bCanUseUnversionedPropertySerialization ? TEXT("True") : TEXT("False"));
		}

		{
			TArray<FString> AssetList;
			GConfig->GetArray(TEXT("CookSettings"), TEXT("AutomaticOptionalInclusionAssetType"), AssetList, GEditorIni);
			for (const FString& AssetType : AssetList)
			{
				Hasher.Update(*AssetType, AssetType.NumBytesWithoutNull());
			}
			UE_CLOGF(bEnableLogging, LogCook, Display, "\t[Editor]:CookSettings.AutomaticOptionalInclusionAssetType = %ls", *FString::Join(AssetList, TEXT(", ")));
		}

		{
			// FEditorBulkData reads this only on load-order-dependent BulkData ID collisions, so it is a global input.
			// Hashed only when non-default, so the default keeps existing incremental cooks valid.
			bool bSuppressWarning = true;
			GConfig->GetBool(TEXT("CookSettings"), TEXT("BulkDataRegistrySuppressDuplicateWarning"), bSuppressWarning, GEditorIni);
			if (!bSuppressWarning)
			{
				Hasher.Update(&bSuppressWarning, sizeof(bSuppressWarning));
			}
			UE_CLOGF(bEnableLogging, LogCook, Display, "\t[Editor]:CookSettings.BulkDataRegistrySuppressDuplicateWarning = %ls", bSuppressWarning ? TEXT("True") : TEXT("False"));
		}

		{
			// The metadata a package commits in FPackageArtifacts::GetRuntimeDependencies depends on this setting
			Hasher.Update(&RequiredReachability, sizeof(RequiredReachability));
			UE_CLOGF(bEnableLogging, LogCook, Display, "\tRequiredReachability = %ls", LexToString(RequiredReachability));
		}

		{
			Hasher.Update(&bUnversioned, sizeof(bUnversioned));
			UE_CLOGF(bEnableLogging, LogCook, Display, "\tIsCookFlagSet(ECookInitializationFlags::Unversioned) = %ls", bUnversioned ? TEXT("True") : TEXT("False"));
		}

		{
			FBlake3 GlobalRedirectHasher;
			FCoreRedirects::AppendHashOfGlobalRedirects(GlobalRedirectHasher);

			FBlake3Hash GlobalRedirectHash = GlobalRedirectHasher.Finalize();
			Hasher.Update(&GlobalRedirectHash, sizeof(GlobalRedirectHash));

			FString GlobalRedirectHashString = LexToString(GlobalRedirectHash);
			UE_CLOGF(bEnableLogging, LogCook, Display, "\tFCoreRedirects::AppendHashOfGlobalRedirects = %ls", *GlobalRedirectHashString);
		}

		{
			// No package is active here, so automatic config access tracking would record nothing; the value is hashed
			// explicitly instead.
			TArray<FString> ProjectArgumentNames;
			{
				UE::ConfigAccessTracking::FIgnoreScope IgnoreConfigAccess;
				GConfig->GetArray(TEXT("CookSettings"), TEXT("GlobalDependencyCommandLineArguments"), ProjectArgumentNames, GEditorIni);
			}
			FString ProjectArgumentNamesString = FString::Join(ProjectArgumentNames, TEXT(","));
			Hasher.Update(*ProjectArgumentNamesString, ProjectArgumentNamesString.NumBytesWithoutNull());
			UE_CLOGF(bEnableLogging, LogCook, Display, "\t[Editor]:CookSettings.GlobalDependencyCommandLineArguments = %ls",
				*ProjectArgumentNamesString);

			TArray<FStringView> ArgumentNames(GlobalDependencyCommandLineArguments, UE_ARRAY_COUNT(GlobalDependencyCommandLineArguments));
			for (const FString& ProjectArgumentName : ProjectArgumentNames)
			{
				ArgumentNames.Add(ProjectArgumentName);
			}
			FString StrippedCommandLine = GetStrippedCommandLine(FCommandLine::Get(), ArgumentNames);
			Hasher.Update(*StrippedCommandLine, StrippedCommandLine.NumBytesWithoutNull());
			UE_CLOGF(bEnableLogging, LogCook, Display, "\tCommandLine(%ls) = %ls",
				*FString::Join(ArgumentNames, TEXT(", ")), *StrippedCommandLine);
		}

		FBlake3Hash Hash = Hasher.Finalize();
		UE_CLOGF(bEnableLogging, LogCook, Display, "\tGlobalDependenciesHash(%ls) = %ls", *Platform->PlatformName(), *LexToString(Hash));
		GlobalHash.Add(Platform, Hash);
	}

	FBlake3Hash GetGlobalDependenciesHash(const ITargetPlatform* Platform)
	{
		FBlake3Hash* Hash = GlobalHash.Find(Platform);
		if (!Hash)
		{
			UE_LOGF(LogCook, Error, "CalculateGlobalDependenciesHash was not called for platform %ls", *Platform->PlatformName());
			return FBlake3Hash();
		}

		return *Hash;
	}
}
