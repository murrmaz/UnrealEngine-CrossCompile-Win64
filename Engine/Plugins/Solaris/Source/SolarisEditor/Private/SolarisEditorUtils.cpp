// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SolarisEditorUtils.h"

#include "AssetRegistry/IAssetRegistry.h"
#include "HAL/PlatformFileManager.h"
#include "ISolarisEditorModule.h"
#include "Logging/LogMacros.h"
#include "Misc/FileHelper.h"
#include "Misc/MessageDialog.h"
#include "Misc/Paths.h"
#include "Misc/PathViews.h"
#include "SolarisLoadCompilerModule.h"
#include "SolEditorSettings.h"
#include "SourceControlHelpers.h"
#include "uLang/SourceProject/SourceProjectUtils.h"
#include "ULangUEUtils.h"

#define LOCTEXT_NAMESPACE "SolarisEditorUtils"

DEFINE_LOG_CATEGORY_STATIC(LogSolarisEditorUtils, Log, All);

bool FSolarisEditorUtils::CopyVerseTemplateFile(const TCHAR* SrcFileName, const TCHAR* DestFileName, const TCHAR* TemplateName, const TCHAR* DestName)
{
	check(SrcFileName);
	check(DestFileName);

	FString FileContent;
	if (FFileHelper::LoadFileToString(FileContent, SrcFileName))
	{
		if (TemplateName && ensure(DestName))
		{
			FileContent.ReplaceInline(TemplateName, DestName);
		}

		const bool bSuccess = FFileHelper::SaveStringToFile(FileContent, DestFileName, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
		if (bSuccess)
		{
			// Notify the asset registry that a new file has been written to disk
			ensure(IAssetRegistry::GetChecked().VerseCreated(DestFileName));
		}
		return bSuccess;
	}
	return false;
}

bool FSolarisEditorUtils::SaveVerseFileToDisk(const TCHAR* InPath, const TCHAR* FileName, const TCHAR* Body, FString& OutFilePathCreated)
{
	check(InPath);
	check(FileName);
	check(Body);

	if (!FPaths::DirectoryExists(InPath))
	{
		IFileManager::Get().MakeDirectory(InPath);
	}

	FString NewVerseFilePath = FPaths::Combine(InPath, FileName) + FULangConversionUtils::ULangStrToFString(uLang::SnippetExt);
	if (FPaths::FileExists(NewVerseFilePath))
	{
		const FText DialogTitle = LOCTEXT("FileExistsErrorHeader", "File already exists!");
		const FText ContentText = FText::Format(LOCTEXT("CouldNotWriteToPathError", "Could not write to {0}"), FText::FromString(NewVerseFilePath));
		FMessageDialog::Open(EAppMsgType::Ok, ContentText, DialogTitle);
		return false;
	}

	if (FFileHelper::SaveStringToFile(Body, *NewVerseFilePath))
	{
		IAssetRegistry& AssetRegistry = IAssetRegistry::GetChecked();

		if (!AssetRegistry.VerseCreated(NewVerseFilePath))
		{
			const FText DialogTitle = LOCTEXT("VerseCreatedFailed", "Failed to register Verse file");
			const FText ContentText = FText::Format(LOCTEXT("VerseCreatedFailedBody", "There was an issue adding {0} to the asset registry, it will be unable to build. Confirm its save location is within a Verse enabled plugin"), FText::FromString(NewVerseFilePath));
			FMessageDialog::Open(EAppMsgType::Ok, ContentText, DialogTitle);
			return false;
		}

		OutFilePathCreated = NewVerseFilePath;
		if (USourceControlHelpers::IsEnabled())
		{
			const bool bWasCheckedOut = USourceControlHelpers::MarkFileForAdd(NewVerseFilePath, false);

			if (!bWasCheckedOut)
			{
				// Checking file's state only after a failure as this call takes a long time
				const FSourceControlState FileState = USourceControlHelpers::QueryFileState(NewVerseFilePath);
				if (FileState.bIsSourceControlled)
				{
					const FText DialogTitle = LOCTEXT("CheckoutFailure", "Mark For Add Failed");
					const FText ContentText = FText::Format(LOCTEXT("CheckoutFailureBody", "There was an issue checking out {0}, check if revision control is properly configured"), FText::FromString(FileName));
					FMessageDialog::Open(EAppMsgType::Ok, ContentText, DialogTitle);
				}
			}
		}
		return true;
	}
	else
	{
		const FText DialogTitle = LOCTEXT("FileCreationFailure", "File Creation Failure!");
		const FText ContentText = FText::Format(LOCTEXT("FileCreationFailureBody", "Could not write to {0}"), FText::FromString(FileName));
		FMessageDialog::Open(EAppMsgType::Ok, ContentText, DialogTitle);
		return false;
	}
}

TArray<FString> FSolarisEditorUtils::FindVerseTemplateFiles()
{
	TArray<FString> VerseFilePaths;
	for (const FString& TemplateDir : USolEditorUserSettings::GetScriptTemplateDirectories())
	{
		TArray<FString> VerseFileNames;
		IFileManager::Get().FindFiles(VerseFileNames, *TemplateDir, TEXT(".verse"));

		for (const FString& VerseFileName : VerseFileNames)
		{
			VerseFilePaths.Add(FPaths::Combine(TemplateDir, VerseFileName));
		}
	}
	return VerseFilePaths;
}

TArray<FVerseTemplateItem> FSolarisEditorUtils::GetAvailableVerseTemplates(bool bComponentsOnly)
{
	ISolarisEditorModule& SolarisEditorModule = ISolarisEditorModule::Get();
	const TSet<FString> ValidPermissionRoles = SolarisEditorModule.GetValidPermissionRoles();
	const bool bShouldEnforcePermissionRoleChecks = SolarisEditorModule.GetVKRestrictiveModeEnabled();

	TArray<FVerseTemplateItem> Templates;
	for (FString& TemplateFilePath : FindVerseTemplateFiles())
	{
		FVerseTemplateDescriptor Descriptor;
		if (!Descriptor.ReadFromFile(*(TemplateFilePath + TEXT(".json"))))
		{
			Descriptor.Title = FPaths::GetBaseFilename(TemplateFilePath);
			Descriptor.Description = TemplateFilePath;
		}

		if (bShouldEnforcePermissionRoleChecks && !Descriptor.RequiredEntitlements.IsEmpty())
		{
			const bool bHasValidEntitlement = Descriptor.RequiredEntitlements.ContainsByPredicate([&ValidPermissionRoles](const FString& Entitlement)
			{
				return ValidPermissionRoles.Contains(Entitlement);
			});
			if (!bHasValidEntitlement)
			{
				continue;
			}
		}

		if (!bComponentsOnly || Descriptor.IsComponent)
		{
			Templates.Add({ .TemplateFilePath = MoveTemp(TemplateFilePath), .Descriptor = MoveTemp(Descriptor) });
		}
	}

	Templates.StableSort([](const FVerseTemplateItem& A, const FVerseTemplateItem& B)
	{
		return A.Descriptor.SortPriority < B.Descriptor.SortPriority;
	});
	return Templates;
}

bool FSolarisEditorUtils::ShouldShowEpicDeveloperModeForCurrentProject()
{
	const TSharedPtr<ISolIdeSourceProject>& SourceProject = ISolarisLoadCompilerModule::Get().GetSourceProject();
	const bool bRequiresInternalAPI = SourceProject.IsValid() ? SourceProject->RequiresInternalAPI() : false;
	const bool bHasEpicDeveloperPermission = ISolarisEditorModule::Get().GetHasEpicDeveloperPermission();
	return bRequiresInternalAPI && bHasEpicDeveloperPermission;
}

#undef LOCTEXT_NAMESPACE
