// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "USDAnimSequencerMenus.h"

#include "Algo/AnyOf.h"
#include "Algo/Count.h"
#include "DesktopPlatformModule.h"
#include "EditorDirectories.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "Framework/MultiBox/MultiBoxExtender.h"
#include "Framework/Notifications/NotificationManager.h"
#include "HAL/PlatformProcess.h"
#include "IDesktopPlatform.h"
#include "ISequencer.h"
#include "ISequencerModule.h"
#include "LevelSequence.h"
#include "LevelSequenceEditorBlueprintLibrary.h"
#include "Misc/MessageDialog.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "MovieScene.h"
#include "Toolkits/AssetEditorToolkit.h"
#include "USDAnimDialogs.h"
#include "USDAnimExporter.h"
#include "USDAnimImporter.h"
#include "USDAnimOptions.h"
#include "USDAnimReader.h"
#include "USDAnimTypes.h"
#include "USDErrorUtils.h"
#include "Widgets/Notifications/SNotificationList.h"

#define LOCTEXT_NAMESPACE "SequencerAnimUSDMenus"

namespace UE::SequencerAnimUSD
{
	namespace MenusPrivate
	{
		bool EndsWithUsdExtension(const FString& Name, FString& OutWithoutExtension)
		{
			for (const TCHAR* Extension : { TEXT(".usda"), TEXT(".usdc"), TEXT(".usd") })
			{
				if (Name.EndsWith(Extension, ESearchCase::IgnoreCase))
				{
					OutWithoutExtension = Name.LeftChop(FCString::Strlen(Extension));
					return true;
				}
			}
			return false;
		}

		/** Removes trailing USD extensions, such as the one of a remembered "Hero.usdc". */
		FString StripUsdExtensions(FString Name)
		{
			FString Stripped;
			while (EndsWithUsdExtension(Name, Stripped))
			{
				Name = MoveTemp(Stripped);
			}
			return Name;
		}

		/** Collapses doubled extensions such as "Hero.usdc.usda" to the last one, or adds the default when there's none. */
		FString NormalizeExportPath(const FString& PickedPath, const TCHAR* DefaultExtension)
		{
			FString WithoutLast;
			if (!EndsWithUsdExtension(PickedPath, WithoutLast))
			{
				return PickedPath + DefaultExtension;
			}
			const FString Extension = PickedPath.RightChop(WithoutLast.Len());
			return StripUsdExtensions(WithoutLast) + Extension;
		}

		void NotifyExport(const FUSDAnimResult& Result)
		{
			const FText FileName = FText::FromString(FPaths::GetCleanFilename(Result.FilePath));
			const FText FirstError = FText::FromString(Result.Messages.Errors.IsEmpty() ? FString(TEXT("unknown error")) : Result.Messages.Errors[0]);
			FNotificationInfo Info(Result.bSuccess
				? FText::Format(LOCTEXT("ExportSucceeded", "Exported {0}"), FileName)
				: FText::Format(LOCTEXT("ExportFailed", "USD animation export failed: {0}"), FirstError));
			Info.ExpireDuration = Result.bSuccess ? 5.f : 10.f;
			if (Result.bSuccess)
			{
				Info.SubText = FText::Format(LOCTEXT("ExportDetails", "{0} characters, {1} channels, {2} baked controls, {3} warnings (see the Output Log)"),
					FText::AsNumber(Result.Header.CharacterNames.Num()), FText::AsNumber(Result.NumChannels), FText::AsNumber(Result.NumBakedControls),
					FText::AsNumber(Result.Messages.Warnings.Num()));
				const FString Folder = FPaths::GetPath(Result.FilePath);
				Info.Hyperlink = FSimpleDelegate::CreateLambda([Folder]()
				{
					FPlatformProcess::ExploreFolder(*Folder);
				});
				Info.HyperlinkText = LOCTEXT("OpenFolder", "Open Folder");
			}
			if (const TSharedPtr<SNotificationItem> Notification = FSlateNotificationManager::Get().AddNotification(Info))
			{
				Notification->SetCompletionState(Result.bSuccess ? SNotificationItem::CS_Success : SNotificationItem::CS_Fail);
			}
		}

		void ExportWithDialog(const TSharedPtr<ISequencer>& Sequencer, const TArray<FGuid>& Bindings)
		{
			ULevelSequence* Sequence = Sequencer.IsValid() ? Cast<ULevelSequence>(Sequencer->GetFocusedMovieSceneSequence()) : nullptr;
			IDesktopPlatform* DesktopPlatform = FDesktopPlatformModule::Get();
			if (!Sequence || !DesktopPlatform || Bindings.IsEmpty())
			{
				return;
			}

			// One character is named after its binding and several after the sequence; the dialog adds the extension
			UMovieScene* MovieScene = Sequence->GetMovieScene();
			TArray<FGuid> Roots;
			for (const FGuid& Binding : Bindings)
			{
				Roots.AddUnique(FindCharacterRootBinding(*MovieScene, Binding));
			}
			const FString BaseName = Roots.Num() == 1 ? MovieScene->GetObjectDisplayName(Roots[0]).ToString() : Sequence->GetName();
			const FString DefaultName = StripUsdExtensions(FPaths::MakeValidFileName(BaseName));

			USequencerAnimUSDExportSettings* Settings = GetMutableDefault<USequencerAnimUSDExportSettings>();
			const TCHAR* TextFilter = TEXT("USD text (*.usda)|*.usda");
			const TCHAR* BinaryFilter = TEXT("USD binary (*.usdc)|*.usdc");
			const FString FileTypes = Settings->bLastExportWasText
				? FString::Printf(TEXT("%s|%s"), TextFilter, BinaryFilter)
				: FString::Printf(TEXT("%s|%s"), BinaryFilter, TextFilter);

			TArray<FString> FileNames;
			const bool bPicked = DesktopPlatform->SaveFileDialog(
				FSlateApplication::Get().FindBestParentWindowHandleForDialogs(nullptr),
				LOCTEXT("ExportTitle", "Export USD Animation").ToString(),
				FEditorDirectories::Get().GetLastDirectory(ELastDirectory::GENERIC_EXPORT),
				DefaultName,
				FileTypes,
				EFileDialogFlags::None,
				FileNames);
			if (!bPicked || FileNames.IsEmpty())
			{
				return;
			}

			const FString PickedPath = FPaths::ConvertRelativePathToFull(FileNames[0]);
			const FString FilePath = NormalizeExportPath(PickedPath, Settings->bLastExportWasText ? TEXT(".usda") : TEXT(".usdc"));
			if (FilePath != PickedPath && FPaths::FileExists(FilePath))
			{
				const FText Message = FText::Format(LOCTEXT("ReplaceNormalizedFile", "The export writes to {0} instead of the picked {1}. Replace the existing {0}?"),
					FText::FromString(FPaths::GetCleanFilename(FilePath)), FText::FromString(FPaths::GetCleanFilename(PickedPath)));
				if (FMessageDialog::Open(EAppMsgType::YesNo, Message, LOCTEXT("ExportTitle", "Export USD Animation")) != EAppReturnType::Yes)
				{
					return;
				}
			}

			FExportDialogInfo Info;
			Info.FilePath = FilePath;
			Info.SequenceName = Sequence->GetName();
			for (const FGuid& Root : Roots)
			{
				Info.CharacterNames.Add(MovieScene->GetObjectDisplayName(Root).ToString());
			}
			Info.DisplayRate = MovieScene->GetDisplayRate();
			const TRange<FFrameNumber> PlaybackRange = MovieScene->GetPlaybackRange();
			Info.PlaybackStart = FFrameRate::TransformTime(FFrameTime(PlaybackRange.GetLowerBoundValue()), MovieScene->GetTickResolution(), Info.DisplayRate).FloorToFrame();
			// The bake includes the frame the playback range ends on
			Info.PlaybackEnd = FFrameRate::TransformTime(FFrameTime(PlaybackRange.GetUpperBoundValue()), MovieScene->GetTickResolution(), Info.DisplayRate).FloorToFrame();
			// Cancel puts back the options the dialog edited
			const FUSDAnimExportOptions PreviousOptions = Settings->Options;
			if (!ShowExportDialog(Info, *Settings))
			{
				Settings->Options = PreviousOptions;
				return;
			}

			FEditorDirectories::Get().SetLastDirectory(ELastDirectory::GENERIC_EXPORT, FPaths::GetPath(FilePath));
			Settings->bLastExportWasText = FilePath.EndsWith(TEXT(".usda"), ESearchCase::IgnoreCase);
			Settings->SaveConfig();

			FExportRequest Request;
			Request.World = Sequencer->GetPlaybackContext() ? Sequencer->GetPlaybackContext()->GetWorld() : nullptr;
			Request.Sequence = Sequence;
			Request.Bindings = Bindings;
			Request.Options = Settings->Options;

			const FUSDAnimResult Result = ExportToFile(Request, FilePath);
			LogResult(TEXT("Export"), Result);
			NotifyExport(Result);
		}

		void NotifyImport(const FUSDAnimResult& Result)
		{
			const FText FileName = FText::FromString(FPaths::GetCleanFilename(Result.FilePath));
			const FText FirstError = FText::FromString(Result.Messages.Errors.IsEmpty() ? FString(TEXT("unknown error")) : Result.Messages.Errors[0]);
			FNotificationInfo Info(Result.bSuccess
				? FText::Format(LOCTEXT("ImportSucceeded", "Imported {0}"), FileName)
				: FText::Format(LOCTEXT("ImportFailed", "USD animation import failed: {0}"), FirstError));
			Info.ExpireDuration = Result.bSuccess ? 5.f : 10.f;
			if (Result.bSuccess)
			{
				const int32 NumPaired = Algo::CountIf(Result.Match.Characters, [](const FUSDAnimCharacterMatch& Match)
				{
					return Match.TargetBinding.IsValid();
				});
				Info.SubText = FText::Format(LOCTEXT("ImportDetails", "{0} of {1} characters, {2} channels, {3} baked controls, {4} warnings (see the Output Log)"),
					FText::AsNumber(NumPaired), FText::AsNumber(Result.Match.Characters.Num()), FText::AsNumber(Result.NumChannels),
					FText::AsNumber(Result.NumBakedControls), FText::AsNumber(Result.Messages.Warnings.Num()));
			}
			if (const TSharedPtr<SNotificationItem> Notification = FSlateNotificationManager::Get().AddNotification(Info))
			{
				Notification->SetCompletionState(Result.bSuccess ? SNotificationItem::CS_Success : SNotificationItem::CS_Fail);
			}
		}

		void ImportWithDialog(const TSharedPtr<ISequencer>& Sequencer, const TArray<FGuid>& Bindings)
		{
			ULevelSequence* Sequence = Sequencer.IsValid() ? Cast<ULevelSequence>(Sequencer->GetFocusedMovieSceneSequence()) : nullptr;
			IDesktopPlatform* DesktopPlatform = FDesktopPlatformModule::Get();
			if (!Sequence || !DesktopPlatform || Bindings.IsEmpty())
			{
				return;
			}

			TArray<FString> FileNames;
			const bool bPicked = DesktopPlatform->OpenFileDialog(
				FSlateApplication::Get().FindBestParentWindowHandleForDialogs(nullptr),
				LOCTEXT("ImportTitle", "Import USD Animation").ToString(),
				FEditorDirectories::Get().GetLastDirectory(ELastDirectory::GENERIC_IMPORT),
				FString(),
				TEXT("USD files (*.usda;*.usdc;*.usd)|*.usda;*.usdc;*.usd"),
				EFileDialogFlags::None,
				FileNames);
			if (!bPicked || FileNames.IsEmpty())
			{
				return;
			}
			const FString FilePath = FPaths::ConvertRelativePathToFull(FileNames[0]);
			FEditorDirectories::Get().SetLastDirectory(ELastDirectory::GENERIC_IMPORT, FPaths::GetPath(FilePath));

			FUSDAnimFile File;
			FUSDAnimMessages ReadMessages;
			bool bRead = false;
			{
				// USD SDK errors go to the Message Log, as in Epic's USD importers
				FScopedUsdMessageLog UsdMessageLog;
				bRead = ReadFile(FilePath, File, ReadMessages);
			}
			if (!bRead)
			{
				FUSDAnimResult Failed;
				Failed.FilePath = FilePath;
				Failed.Messages = MoveTemp(ReadMessages);
				LogResult(TEXT("Import"), Failed);
				NotifyImport(Failed);
				return;
			}

			USequencerAnimUSDImportSettings* Settings = GetMutableDefault<USequencerAnimUSDImportSettings>();
			FImportRequest Request;
			Request.World = Sequencer->GetPlaybackContext() ? Sequencer->GetPlaybackContext()->GetWorld() : nullptr;
			Request.Sequence = Sequence;
			Request.TargetBindings = Bindings;
			// Cancel puts back the options the dialog edited
			const FUSDAnimImportOptions PreviousOptions = Settings->Options;
			if (!ShowImportDialog(FilePath, File, Request, *Settings))
			{
				Settings->Options = PreviousOptions;
				return;
			}
			Settings->SaveConfig();
			Request.Options = Settings->Options;
			Request.Options.ControlNameMap = GetDefault<USequencerAnimUSDControlNameMap>()->Entries;

			const FUSDAnimResult Result = ImportFile(Request, File, FilePath, ReadMessages);
			LogResult(TEXT("Import"), Result);
			NotifyImport(Result);
		}

		/** The bindings the menu acts on: the selection when the clicked binding is in it, else the clicked binding. */
		TArray<FGuid> GetMenuBindings(ISequencer& Sequencer, UObject* ClickedObject)
		{
			TArray<FGuid> Selected;
			Sequencer.GetSelectedObjects(Selected);
			if (!ClickedObject)
			{
				return Selected;
			}
			// The selection, when one of its bindings resolves to the clicked object
			for (const FGuid& Binding : Selected)
			{
				for (const TWeakObjectPtr<>& BoundObject : Sequencer.FindObjectsInCurrentSequence(Binding))
				{
					if (BoundObject.Get() == ClickedObject)
					{
						return Selected;
					}
				}
			}
			// Nothing for an object this Sequencer doesn't bind
			const FGuid Clicked = Sequencer.FindObjectId(*ClickedObject, Sequencer.GetFocusedTemplateID());
			if (!Clicked.IsValid())
			{
				return TArray<FGuid>();
			}
			return Selected.Contains(Clicked) ? Selected : TArray<FGuid>{ Clicked };
		}

		void BuildBindingMenu(FMenuBuilder& MenuBuilder, TWeakObjectPtr<UObject> WeakClickedObject)
		{
			const TSharedPtr<ISequencer> Sequencer = ULevelSequenceEditorBlueprintLibrary::GetCurrentSequencer();
			ULevelSequence* Sequence = Sequencer.IsValid() ? Cast<ULevelSequence>(Sequencer->GetFocusedMovieSceneSequence()) : nullptr;
			UMovieScene* MovieScene = Sequence ? Sequence->GetMovieScene() : nullptr;
			if (!MovieScene)
			{
				return;
			}

			const TArray<FGuid> Bindings = GetMenuBindings(*Sequencer, WeakClickedObject.Get());
			if (Bindings.IsEmpty())
			{
				return;
			}
			const bool bCanExport = Algo::AnyOf(Bindings, [MovieScene](const FGuid& Binding)
			{
				return HasExportableTracks(*MovieScene, Binding);
			});

			const TWeakPtr<ISequencer> WeakSequencer = Sequencer;
			MenuBuilder.BeginSection("SequencerAnimUSD", LOCTEXT("MenuSection", "USD Animation"));
			if (bCanExport)
			{
				MenuBuilder.AddMenuEntry(
					LOCTEXT("Export", "Export USD Animation..."),
					LOCTEXT("ExportTooltip", "Export the Control Rig, Transform and Attach animation of the selected bindings' characters to a USD file, with baked transforms, skeletons, curves and controls that other USD tools can play."),
					FSlateIcon(),
					FUIAction(FExecuteAction::CreateLambda([WeakSequencer, Bindings]()
					{
						ExportWithDialog(WeakSequencer.Pin(), Bindings);
					})));
			}
			MenuBuilder.AddMenuEntry(
				LOCTEXT("Import", "Import USD Animation..."),
				LOCTEXT("ImportTooltip", "Import a USD animation file onto the selected bindings' characters. The options dialog previews where each character, track and control goes."),
				FSlateIcon(),
				FUIAction(FExecuteAction::CreateLambda([WeakSequencer, Bindings]()
				{
					ImportWithDialog(WeakSequencer.Pin(), Bindings);
				})));
			MenuBuilder.EndSection();
		}

		TSharedRef<FExtender> ExtendBindingMenu(const TSharedRef<FUICommandList> CommandList, const TArray<UObject*> ContextObjects)
		{
			const TWeakObjectPtr<UObject> WeakClickedObject = ContextObjects.IsEmpty() ? nullptr : ContextObjects[0];
			TSharedRef<FExtender> Extender = MakeShared<FExtender>();
			Extender->AddMenuExtension("ObjectBindingActions", EExtensionHook::After, CommandList, FMenuExtensionDelegate::CreateStatic(&BuildBindingMenu, WeakClickedObject));
			return Extender;
		}
	}

	void FSequencerMenus::Register()
	{
		ISequencerModule& SequencerModule = FModuleManager::LoadModuleChecked<ISequencerModule>(TEXT("Sequencer"));
		const FAssetEditorExtender Extender = FAssetEditorExtender::CreateStatic(&MenusPrivate::ExtendBindingMenu);
		BindingMenuExtenderHandle = Extender.GetHandle();
		SequencerModule.GetObjectBindingContextMenuExtensibilityManager()->GetExtenderDelegates().Add(Extender);
	}

	void FSequencerMenus::Unregister()
	{
		if (!BindingMenuExtenderHandle.IsValid())
		{
			return;
		}
		if (ISequencerModule* SequencerModule = FModuleManager::GetModulePtr<ISequencerModule>(TEXT("Sequencer")))
		{
			const FDelegateHandle Handle = BindingMenuExtenderHandle;
			SequencerModule->GetObjectBindingContextMenuExtensibilityManager()->GetExtenderDelegates().RemoveAll([Handle](const FAssetEditorExtender& Delegate)
			{
				return Delegate.GetHandle() == Handle;
			});
		}
		BindingMenuExtenderHandle.Reset();
	}
}

#undef LOCTEXT_NAMESPACE
