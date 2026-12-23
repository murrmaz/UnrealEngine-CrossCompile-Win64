// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SInterchangeImportDialogPresetSection.h"

#include "InterchangeAssetImportData.h"
#include "InterchangeEditorUtilitiesBase.h"
#include "InterchangeImportDialogLog.h"
#include "InterchangeImportDialogStyle.h"
#include "InterchangeImportDialogUtils.h"
#include "InterchangeImportPresetAsset.h"
#include "InterchangeImportPresetUtilities.h"
#include "InterchangeManager.h"
#include "InterchangePipelineBase.h"
#include "InterchangePipelineUtilities.h"
#include "SInterchangeImportDialogWithPreset.h"
#include "SInterchangeImportPresetSaveAsDialog.h"

#include "AssetRegistry/IAssetRegistry.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSourceData.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "Framework/Notifications/NotificationManager.h"
#include "StaticMeshEditorData.h"
#include "StructUtils/InstancedStruct.h"
#include "Styling/SlateIconFinder.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Notifications/SNotificationList.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/STextBlock.h"

namespace UE::Interchange::ImportDialog
{
	constexpr float ImageSize = 16.0f;
	// Spacing between the Save / Save As / Reset text buttons.
	constexpr float ButtonPadding = 4.0f;

	namespace
	{
		static UInterchangeImportPresetAsset* CreateTransientPreset(const TArray<UObject*>& Pipelines, const UInterchangeTranslatorSettings* TranslatorSettings, const UInterchangeTranslatorBase& Translator, bool bIsSceneImport, bool bIsOverride)
		{
			UInterchangeImportPresetAsset* Preset = NewObject<UInterchangeImportPresetAsset>(GetTransientPackageAsObject(), NAME_None, RF_Transient);
			if (!Preset->SetTranslatorClass(Translator.GetClass()))
			{
				return nullptr;
			}

			if (TranslatorSettings)
			{
				if(!Preset->SetTranslatorSettings(TranslatorSettings))
				{
					UE_LOGF(LogInterchangeImportDialog, Warning, "CreateTransientPreset: Translator settings do not match translator %ls, using its defaults.", *Translator.GetClass()->GetName());
				}
			}

			for (UObject* PipelineObject : Pipelines)
			{
				const UInterchangePipelineBase* Pipeline = FInterchangePipelineUtilities::GetPipelineBase(PipelineObject);
				if (Pipeline && (bIsOverride || Pipeline->SupportReimport()))
				{
					Preset->AddPipelineObject(PipelineObject);
				}
			}

			if (Preset->GetPipelineObjectCount() == 0)
			{
				Preset->MarkAsGarbage();
				return nullptr;
			}

			Preset->ImportType = bIsSceneImport ? EImportPresetType::LevelImport : EImportPresetType::AssetImport;
			return Preset;
		}

		/**
		 * A reimport keeps the build settings of the mesh, not those of any preset, so the reimport preset shows them
		 * instead of the defaults it was created with.
		 */
		static void SetBuildSettingsFromMesh(UInterchangeImportPresetAsset& Preset, const UObject* ReimportObject)
		{
			if (const UStaticMesh* StaticMesh = Cast<UStaticMesh>(ReimportObject))
			{
				if (Preset.HasBuildSettings(UStaticMesh::StaticClass()) && StaticMesh->GetPartial<FStaticMeshEditorData>().IsSourceModelValid(0))
				{
					FInterchangeStaticMeshBuildSettings MeshSettings;
					MeshSettings.BuildSettings = StaticMesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings;
					MeshSettings.NaniteSettings = StaticMesh->GetNaniteSettings();
					Preset.SetBuildSettings(UStaticMesh::StaticClass(), FInstancedStruct::Make(MeshSettings));
				}
			}
			else if (const USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(ReimportObject))
			{
				const FSkeletalMeshLODInfo* LODInfo = SkeletalMesh->GetLODInfo(0);
				if (Preset.HasBuildSettings(USkeletalMesh::StaticClass()) && LODInfo)
				{
					FInterchangeSkeletalMeshBuildSettings MeshSettings;
					MeshSettings.BuildSettings = LODInfo->BuildSettings;
					MeshSettings.NaniteSettings = SkeletalMesh->GetNaniteSettings();
					Preset.SetBuildSettings(USkeletalMesh::StaticClass(), FInstancedStruct::Make(MeshSettings));
				}
			}
		}
	}

	bool SInterchangeImportDialogPresetSection::InitializeFromTranslator(UInterchangeTranslatorBase* Translator, bool bIsSceneImport)
	{
		using namespace UE::Interchange;
		using namespace UE::Interchange::PresetAsset;

		if (!Translator)
		{
			return false;
		}

		FString SelectedPresetName = FPresetAssetUtilities::GetPresetAssetsForTranslator(*Translator, bIsSceneImport, DefaultPresets, EditablePresets);

		if ((DefaultPresets.IsEmpty() && EditablePresets.IsEmpty()))
		{
			return false;
		}

		// If no default preset selected for this translator, then the fallbacks will pick the 1st editable one
		const FString* SelectedPresetNamePtr = !SelectedPresetName.IsEmpty() ? &SelectedPresetName : nullptr;

		auto FindEditablePreset = [](const TArray<FAssetData>& AssetDataList, const FString* PresetName)
		{
			return AssetDataList.IndexOfByPredicate(
				[PresetName](const FAssetData& AssetData)
				{
					if (!AssetData.IsValid())
					{
						return false;
					}

					if (PresetName)
					{
						FString PresetDiplayName;
						AssetData.GetTagValue(FRegistryTags::DisplayNameTag, PresetDiplayName);
						if (PresetDiplayName != *PresetName)
						{
							return false;
						}
					}

					const UInterchangeImportPresetAsset* Asset = Cast<UInterchangeImportPresetAsset>(AssetData.GetAsset());
					return Asset && Asset->IsEditable();
				});
		};

		bool bAssetDataIsDefault = true;
		int32 SelectionIndex = FindEditablePreset(DefaultPresets, SelectedPresetNamePtr);
		if (SelectionIndex == INDEX_NONE)
		{
			bAssetDataIsDefault = false;
			SelectionIndex = FindEditablePreset(EditablePresets, SelectedPresetNamePtr);
		}

		if (SelectionIndex == INDEX_NONE)
		{
			bAssetDataIsDefault = true;
			SelectionIndex = FindEditablePreset(DefaultPresets, nullptr);
		}

		if (SelectionIndex == INDEX_NONE)
		{
			bAssetDataIsDefault = false;
			SelectionIndex = FindEditablePreset(EditablePresets, nullptr);
		}

		if (SelectionIndex == INDEX_NONE)
		{
			UE_LOGF(LogInterchangeImportDialog, Warning, "Import dialog: no editable import preset found for translator '%ls'", *Translator->GetName());
			return false;
		}

		OnSelectedPresetChanged(SelectionIndex, bAssetDataIsDefault);
		if (!ensure(PresetAsset.IsValid()))
		{
			return false;
		}

		if (FImportDialogWithPresetPtr OwnerWidget = OwnerWidgetWeakPtr.Pin())
		{
			CurrentSelection.bIsDirty = OwnerWidget->WasPresetRestoredFromCache();
		}

		return true;
	}

	bool SInterchangeImportDialogPresetSection::InitializeForReimport(const UE::Interchange::FImportAsyncHelper& AsyncHelper, bool bIsSceneImport)
	{
		using namespace UE::Interchange;
		if (AsyncHelper.Translators.IsEmpty() || !AsyncHelper.Translators[0])
		{
			return false;
		}

		UInterchangeAssetImportData* ImportData = UInterchangeAssetImportData::GetFromObject(AsyncHelper.TaskData.ReimportObject);
		if (!ImportData)
		{
			return false;
		}

		const UInterchangeTranslatorBase* Translator = AsyncHelper.Translators[0];
		UInterchangeImportPresetAsset* Preset = CreateTransientPreset(ImportData->GetPipelines(), ImportData->GetTranslatorSettings(), *Translator, bIsSceneImport, /*bIsOverride*/false);
		if (!Preset)
		{
			return false;
		}

		SetBuildSettingsFromMesh(*Preset, AsyncHelper.TaskData.ReimportObject);

		// Init the Reimport Preset
		TransientPreset.Reset(Preset);
		TransientPresetType = ETransientPresetType::Reimport;
		TransientPresetLabelText = FText::Format(NSLOCTEXT("ImportDialogPresetSection", "ReimportPresetLabel", "Reimport Settings ({0})"),
												FText::FromString(AsyncHelper.TaskData.ReimportObject->GetName()));

		DefaultPresets.Reset();
		EditablePresets.Reset();
		FPresetAssetUtilities::GetPresetAssetsForTranslator(*Translator, bIsSceneImport, DefaultPresets, EditablePresets);

		OnTransientPresetSelected();

		if (!ensure(PresetAsset.IsValid()))
		{
			// Leave the section as it was so the caller can fall back to InitializeFromTranslator
			TransientPreset.Reset();
			TransientPresetType = ETransientPresetType::None;
			TransientPresetLabelText = FText::GetEmpty();
			DefaultPresets.Reset();
			EditablePresets.Reset();
			CurrentSelection = FSelectionData{};
			return false;
		}

		// Nothing is restored from the settings cache on reimport, so what is shown matches the asset's import data.
		CurrentSelection.bIsDirty = false;

		return true;
	}

	bool SInterchangeImportDialogPresetSection::InitializeForOverride(UE::Interchange::FImportAsyncHelper& AsyncHelper, bool bIsSceneImport)
	{
		using namespace UE::Interchange;
		if (AsyncHelper.Translators.IsEmpty() || !AsyncHelper.Translators[0])
		{
			return false;
		}

		// The override pipelines are instances generated from the import parameters. Python ones cannot be stored
		// in a preset as they are, the original pipelines wrap them in assets that can.
		AsyncHelper.UpdateOriginalPipelines();

		const UInterchangeTranslatorBase* Translator = AsyncHelper.Translators[0];
		UInterchangeImportPresetAsset* Preset = CreateTransientPreset(AsyncHelper.OriginalPipelines, Translator->GetSettings(), *Translator, bIsSceneImport, /*bIsOverride*/true);
		if (!Preset)
		{
			return false;
		}

		// Init the Override Preset
		// The registry presets are not listed: the caller asked for these pipelines and nothing else.
		TransientPreset.Reset(Preset);
		TransientPresetType = ETransientPresetType::Override;
		TransientPresetLabelText = NSLOCTEXT("ImportDialogPresetSection", "OverridePresetLabel", "Override Settings");

		OnTransientPresetSelected();

		if (!ensure(PresetAsset.IsValid()))
		{
			// Leave the section as it was so the caller can fall back to InitializeFromTranslator
			TransientPreset.Reset();
			TransientPresetType = ETransientPresetType::None;
			TransientPresetLabelText = FText::GetEmpty();
			CurrentSelection = FSelectionData{};
			return false;
		}

		// The settings cache is not applied on top of override pipelines, so what is shown matches what the caller passed in.
		CurrentSelection.bIsDirty = false;

		return true;
	}

	void SInterchangeImportDialogPresetSection::Construct(const FArguments& InArgs, FImportDialogWithPresetWeak& InOwnerWidgetWeakPtr, UInterchangeImportPresetAsset* InPresetAsset)
	{
		using namespace UE::Interchange;
		using namespace UE::Interchange::PresetAsset;

		SImportDialogSectionBase::Construct(SImportDialogSectionBase::FArguments(), InOwnerWidgetWeakPtr, InPresetAsset);
		if (!OwnerWidgetWeakPtr.IsValid())
		{
			return;
		}

		const bool bIsSceneImport = InArgs._ImportType == EImportType::ImportType_Scene;
		bool bReimportOrOverride = false;

		// Override and reimport are mutually exclusive, override has precedence
		if (FImportDialogWithPresetPtr OwnerWidget = OwnerWidgetWeakPtr.Pin())
		{
			FImportAsyncHelperPtr AsyncHelper = OwnerWidget->GetAsyncHelper();
			if (AsyncHelper.IsValid())
			{
				if (AsyncHelper->TaskData.bIsOverride)
				{
					bReimportOrOverride = InitializeForOverride(*AsyncHelper, bIsSceneImport);
				}
				else if (AsyncHelper->TaskData.bIsReimport)
				{
					bReimportOrOverride = InitializeForReimport(*AsyncHelper, bIsSceneImport);
				}
			}
		}

		if (!bReimportOrOverride)
		{
			if (!InitializeFromTranslator(InArgs._Translator, bIsSceneImport))
			{
				return;
			}
		}

		ChildSlot
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot()
			.AutoHeight()
			.HAlign(HAlign_Fill)
			.Padding(0.f, 0.f, 0.f, 0.f)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				.Padding(0.f, 0.f, Layout::LabelPadding, 0.f)
				[
					// Reserve the shared label column width so the dropdown lines up with the import source path.
					SNew(SBox)
					.MinDesiredWidth(Layout::LabelColumnWidth)
					.VAlign(VAlign_Center)
					[
						SNew(STextBlock)
						.Font(FInterchangeImportDialogStyle::Get().GetFontStyle("FontStyle.NormalFont"))
						.Text(NSLOCTEXT("ImportDialogPresetSection", "PresetLabel", "Preset"))
					]
				]
				+ SHorizontalBox::Slot()
				.FillWidth(1.0f)
				.VAlign(VAlign_Center)
				.HAlign(HAlign_Fill)
				.Padding(0.f, 0.f, 0.f, 0.f)
				[
					GetComboButtonWidget()
				]
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				.HAlign(HAlign_Right)
				.Padding(0.f, 0.f, 0.f, 0.f)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.VAlign(VAlign_Center)
					.HAlign(HAlign_Center)
					.Padding(ButtonPadding, 0.f, 0.f, 0.f)
					[
						GetSaveButtonWidget()
					]
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.VAlign(VAlign_Center)
					.HAlign(HAlign_Center)
					.Padding(ButtonPadding, 0.f, 0.f, 0.f)
					[
						GetSaveAsButtonWidget()
					]
					+ SHorizontalBox::Slot()
					.AutoWidth()
					.VAlign(VAlign_Center)
					.HAlign(HAlign_Center)
					.Padding(ButtonPadding, 0.f, 0.f, 0.f)
					[
						GetResetButtonWidget()
					]
				]
			]
		];
	}

	TSharedRef<SWidget> SInterchangeImportDialogPresetSection::GetComboButtonWidget()
	{
		static const FSlateIcon SlateIcon = FSlateIconFinder::FindIcon("PipelineConfigurationIcon.PipelineStackPreset");

		return SNew(SComboButton)
		.OnGetMenuContent(this, &SInterchangeImportDialogPresetSection::GetMenuContent)
		.HasDownArrow(true)
		.ButtonContent()
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot()
			.AutoWidth()
			.VAlign(VAlign_Center)
			.Padding(0.f, 0.f, 0.f, 0.f)
			[
				SNew(SBox)
				.WidthOverride(ImageSize)
				.HeightOverride(ImageSize)
				[
					SNew(SImage)
					.Image(SlateIcon.GetOptionalIcon())
				]
			]
			+ SHorizontalBox::Slot()
			.FillWidth(1.0)
			.VAlign(VAlign_Center)
			.Padding(Layout::LabelPadding, 0.f, 0.f, 0.f)
			[
				SNew(STextBlock)
				.Text(this, &SInterchangeImportDialogPresetSection::GetSelectedPresetDisplayLabelText)
				.Font(FInterchangeImportDialogStyle::Get().GetFontStyle("FontStyle.NormalFont"))
			]
		];
	}

	FText SInterchangeImportDialogPresetSection::GetSelectedPresetDisplayLabelText() const
	{
		using namespace UE::Interchange::PresetAsset;

		static const FText NoSelection = NSLOCTEXT("ImportDialogPresetSection", "NoPresetSelected", "No Selection");

		if (CurrentSelection.bIsTransient)
		{
			return GetTransientPresetLabelText();
		}

		if (const FAssetData* AssetData = GetAssetDataFromSelection())
		{
			FString PresetDisplayName;
			AssetData->GetTagValue(FRegistryTags::DisplayNameTag, PresetDisplayName);
			return FText::FromString(PresetDisplayName);
		}

		return NoSelection;
	}

	const FText& SInterchangeImportDialogPresetSection::GetTransientPresetLabelText() const
	{
		return TransientPresetLabelText;
	}

	TSharedRef<SWidget> SInterchangeImportDialogPresetSection::GetSaveButtonWidget()
	{
		return SNew(SButton)
		.IsEnabled_Lambda([this]() { return IsSelectionValid() && !CurrentSelection.bIsTransient && !CurrentSelection.bIsDefault && CurrentSelection.bIsDirty; })
		.ToolTipText_Lambda(
			[this]()
			{
				if (CurrentSelection.bIsTransient)
				{
					return TransientPresetType == ETransientPresetType::Override
						? NSLOCTEXT("ImportDialogPresetSection", "SaveTooltip_Override", "Save is disabled for an override.")
						: NSLOCTEXT("ImportDialogPresetSection", "SaveTooltip_Reimport", "Save is disabled for a reimport.");
				}

				return NSLOCTEXT("ImportDialogPresetSection", "SaveTooltip", "Save the changes made to the preset.");
			})
		.OnClicked(this, &SInterchangeImportDialogPresetSection::OnSavePreset)
		.VAlign(VAlign_Center)
		.HAlign(HAlign_Center)
		[
			SNew(STextBlock)
				.Text(NSLOCTEXT("ImportDialogPresetSection", "SaveLabel", "Save"))
				.Font(FInterchangeImportDialogStyle::Get().GetFontStyle("FontStyle.NormalFont"))
		];
	}

	TSharedRef<SWidget> SInterchangeImportDialogPresetSection::GetSaveAsButtonWidget()
	{
		return SNew(SButton)
		.IsEnabled_Lambda([this]() { return IsSelectionValid() && !CurrentSelection.bIsTransient && CurrentSelection.bIsDirty; })
			.ToolTipText_Lambda(
				[this]()
				{
					if (CurrentSelection.bIsTransient)
					{
						return TransientPresetType == ETransientPresetType::Override
							? NSLOCTEXT("ImportDialogPresetSection", "SaveAsTooltip_Override", "Save As is disabled for an override.")
							: NSLOCTEXT("ImportDialogPresetSection", "SaveAsTooltip_Reimport", "Save As is disabled for a reimport.");
					}

					return NSLOCTEXT("ImportDialogPresetSection", "SaveAsTooltip", "Save the changes made to the current preset as a new preset.");
				})
		.OnClicked(this, &SInterchangeImportDialogPresetSection::OnSavePresetAs)
		.VAlign(VAlign_Center)
		.HAlign(HAlign_Center)
		[
			SNew(STextBlock)
			.Text(NSLOCTEXT("ImportDialogPresetSection", "SaveAsLabel", "Save As"))
			.Font(FInterchangeImportDialogStyle::Get().GetFontStyle("FontStyle.NormalFont"))
		];
	}

	TSharedRef<SWidget> SInterchangeImportDialogPresetSection::GetResetButtonWidget()
	{
		return SNew(SButton)
		.IsEnabled_Lambda([this]() { return IsSelectionValid() && CurrentSelection.bIsDirty; })
		.ToolTipText(NSLOCTEXT("ImportDialogPresetSection", "ResetTooltip", "Reset all pipelines' properties and translator settings to original values."))
		.OnClicked(this, &SInterchangeImportDialogPresetSection::OnResetPreset)
		.VAlign(VAlign_Center)
		.HAlign(HAlign_Center)
		[
			SNew(STextBlock)
			.Text(NSLOCTEXT("ImportDialogPresetSection", "ResetLabel", "Reset"))
			.Font(FInterchangeImportDialogStyle::Get().GetFontStyle("FontStyle.NormalFont"))
		];
	}

	TSharedRef<SWidget> SInterchangeImportDialogPresetSection::GetMenuContent()
	{
		using namespace UE::Interchange::PresetAsset;

		static const FSlateIcon PipelineStackIcon = FSlateIconFinder::FindIcon("PipelineConfigurationIcon.PipelineStackPreset");

		constexpr bool bInShouldCloseWindowAfterMenuSelection = true;
		constexpr bool bCloseSelfOnly = true;
		constexpr bool bSearchable = false;
		FMenuBuilder MenuBuilder(bInShouldCloseWindowAfterMenuSelection, nullptr, nullptr, bCloseSelfOnly, &FCoreStyle::Get(), bSearchable);

		TSharedRef<SInterchangeImportDialogPresetSection> ThisSharedRef(StaticCastSharedRef<SInterchangeImportDialogPresetSection>(AsShared()));

		auto AddEntry = [&MenuBuilder](const FText& Label, const FExecuteAction& ExecuteAction)
		{
			FUIAction EntryAction;
			EntryAction.ExecuteAction = ExecuteAction;

			// Use the custom-widget overload rather than passing the icon to AddMenuEntry: the default
			// menu entry layout leaves the label almost flush against the icon, so we lay out the icon
			// and the label ourselves to control the spacing between them.
			MenuBuilder.AddMenuEntry(
				EntryAction,
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				[
					SNew(SBox)
						.WidthOverride(ImageSize)
						.HeightOverride(ImageSize)
						[
							SNew(SImage)
								.Image(PipelineStackIcon.GetOptionalIcon())
						]
				]
			+ SHorizontalBox::Slot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				.Padding(Layout::LabelPadding, 0.f, 0.f, 0.f)
				[
					SNew(STextBlock)
						.Text(Label)
						.Font(FInterchangeImportDialogStyle::Get().GetFontStyle("FontStyle.NormalFont"))
				]
				);
		};

		auto AddPresetEntry = [&ThisSharedRef, &AddEntry](const FAssetData* AssetData, int32 Index, bool bIsDefault)
		{
			if (AssetData && AssetData->IsValid())
			{
				FString PresetDisplayName;
				AssetData->GetTagValue(FRegistryTags::DisplayNameTag, PresetDisplayName);
				AddEntry(FText::FromString(PresetDisplayName), FExecuteAction::CreateSP(ThisSharedRef, &SInterchangeImportDialogPresetSection::OnSelectedPresetChanged, Index, bIsDefault));
			}
		};

		// Reimport or Override Section
		if (TransientPreset.IsValid())
		{
			const FText HeadingText = TransientPresetType == ETransientPresetType::Override
				? NSLOCTEXT("ImportDialogPresetSection", "OverridePresetsLabel", "Override")
				: NSLOCTEXT("ImportDialogPresetSection", "ReimportPresetsLabel", "Reimport");
			MenuBuilder.BeginSection(NAME_None, HeadingText);
			AddEntry(GetTransientPresetLabelText(), FExecuteAction::CreateSP(ThisSharedRef, &SInterchangeImportDialogPresetSection::OnTransientPresetSelected));
			MenuBuilder.EndSection();
		}

		// Default Section
		// On reimport there may be no registry preset at all, so an empty header is not shown.
		if (!DefaultPresets.IsEmpty())
		{
			MenuBuilder.BeginSection(NAME_None, NSLOCTEXT("ImportDialogPresetSection", "DefaultPresetsLabel", "Default Presets"));
			for (int32 Index = 0; Index < DefaultPresets.Num(); ++Index)
			{
				AddPresetEntry(&DefaultPresets[Index], Index, true);
			}
			MenuBuilder.EndSection();
		}

		// Custom Section
		if (EditablePresets.Num() > 0)
		{
			MenuBuilder.BeginSection(NAME_None, NSLOCTEXT("ImportDialogPresetSection", "CustomPresetsLabel", "Custom Presets"));
			for (int32 Index = 0; Index < EditablePresets.Num(); ++Index)
			{
				AddPresetEntry(&EditablePresets[Index], Index, false);
			}
			MenuBuilder.EndSection();
		}

		return MenuBuilder.MakeWidget();
	}

	void SInterchangeImportDialogPresetSection::OnSelectedPresetChanged(int32 NewIndex, bool bIsDefault)
	{
		if (!CurrentSelection.bIsTransient && CurrentSelection.bIsDefault == bIsDefault && CurrentSelection.Index == NewIndex)
		{
			return;
		}

		if (FImportDialogWithPresetPtr OwnerWidget = OwnerWidgetWeakPtr.Pin())
		{
			const FAssetData* AssetData = GetAssetDataFromIndex(NewIndex, bIsDefault);
			if (AssetData == nullptr)
			{
				return;
			}

			UInterchangeImportPresetAsset* SelectedPresetAsset = Cast<UInterchangeImportPresetAsset>(AssetData->GetAsset());
			if (!ensure(SelectedPresetAsset && SelectedPresetAsset->IsEditable()))
			{
				return;
			}

			FSelectionData PreviousSelection = CurrentSelection;

			CurrentSelection.Index = NewIndex;
			CurrentSelection.bIsDefault = bIsDefault;
			CurrentSelection.bIsDirty = false;
			CurrentSelection.bIsTransient = false;

			PresetAsset = OwnerWidget->SetPresetAsset(SelectedPresetAsset);
			if (!ensure(PresetAsset.IsValid()))
			{
				CurrentSelection = MoveTemp(PreviousSelection);
			}
		}
	}

	void SInterchangeImportDialogPresetSection::OnTransientPresetSelected()
	{
		if (FImportDialogWithPresetPtr OwnerWidget = OwnerWidgetWeakPtr.Pin())
		{
			if (!TransientPreset.IsValid() || CurrentSelection.bIsTransient)
			{
				return;
			}

			FSelectionData PreviousSelection = CurrentSelection;
			CurrentSelection.Index = INDEX_NONE;
			CurrentSelection.bIsDefault = false;
			CurrentSelection.bIsDirty = false;
			CurrentSelection.bIsTransient = true;

			PresetAsset = OwnerWidget->SetPresetAsset(TransientPreset.Get());
			if (!ensure(PresetAsset.IsValid()))
			{
				CurrentSelection = MoveTemp(PreviousSelection);
			}
		}
	}

	bool SInterchangeImportDialogPresetSection::IsSelectionValid() const
	{
		return
			CurrentSelection.bIsTransient ? TransientPreset.IsValid() :
			CurrentSelection.bIsDefault ? DefaultPresets.IsValidIndex(CurrentSelection.Index) : EditablePresets.IsValidIndex(CurrentSelection.Index);
	}

	const FAssetData* SInterchangeImportDialogPresetSection::GetAssetDataFromSelection() const
	{
		if (CurrentSelection.bIsTransient || !IsSelectionValid())
		{
			return nullptr;
		}

		return IsSelectionValid() ? (CurrentSelection.bIsDefault ? &DefaultPresets[CurrentSelection.Index] : &EditablePresets[CurrentSelection.Index]) : nullptr;
	}

	FReply SInterchangeImportDialogPresetSection::OnSavePreset()
	{
		if (CurrentSelection.bIsTransient)
		{
			return FReply::Handled();
		}

		const FAssetData* AssetData = GetAssetDataFromSelection();
		FImportDialogWithPresetPtr OwnerWidget = OwnerWidgetWeakPtr.Pin();
		if (AssetData && PresetAsset.IsValid() && OwnerWidget.IsValid())
		{
			if (UInterchangeEditorUtilitiesBase* EditorUtilities = UInterchangeManager::GetInterchangeManager().GetEditorUtilities())
			{
				if (UInterchangeImportPresetAsset* OriginalAsset = Cast<UInterchangeImportPresetAsset>(AssetData->GetAsset()))
				{
					if (!OwnerWidget->ApplyPipelinesToPresetAsset())
					{
						return FReply::Handled();
					}

					if (OriginalAsset == PresetAsset.Get())
					{
						if (EditorUtilities->SaveAsset(PresetAsset.Get()))
						{
							CurrentSelection.bIsDirty = false;
						}

						return FReply::Handled();
					}

					UPackage* OriginalPackage = OriginalAsset->GetPackage();
					const FString OriginalName = OriginalAsset->GetName();

					constexpr ERenameFlags DiscardRenameFlags = REN_DoNotDirty | REN_DontCreateRedirectors | REN_NonTransactional | REN_AllowPackageLinkerMismatch;

					// Standalone keeps a garbage asset alive, see DiscardNewPresetAsset in OnSavePresetAs
					auto DiscardPresetAsset = [](UInterchangeImportPresetAsset* Asset)
					{
						Asset->ClearFlags(RF_Standalone | RF_Public);
						Asset->MarkAsGarbage();
					};

					FName NewName = MakeUniqueObjectName(GetTransientPackage(), UInterchangeImportPresetAsset::StaticClass(), TEXT("PresetAsset_Deleted"));
					OriginalAsset->Rename(*NewName.ToString(), GetTransientPackage(), DiscardRenameFlags);
					const EObjectFlags OrigCachedFlags = OriginalAsset->GetFlags();
					OriginalAsset->SetFlags(RF_Transient);

					// Saved from a copy so that PresetAsset stays the dialog's transient working copy.
					// Handing PresetAsset itself over would otherwise let a Reset reads back from the live asset (saved or not).					
					const EObjectFlags CopiedFlags = OrigCachedFlags & (RF_Public | RF_Standalone | RF_Transactional);
					UInterchangeImportPresetAsset* SavedAsset = NewObject<UInterchangeImportPresetAsset>(OriginalPackage, *OriginalName, CopiedFlags);

					if (ensure(SavedAsset->DeepCopy(PresetAsset.Get())) && EditorUtilities->SaveAsset(SavedAsset))
					{
						DiscardPresetAsset(OriginalAsset);
						CurrentSelection.bIsDirty = false;
					}
					else
					{
						// Restore original asset's path
						NewName = MakeUniqueObjectName(GetTransientPackage(), UInterchangeImportPresetAsset::StaticClass(), TEXT("PresetAsset_Deleted"));
						SavedAsset->Rename(*NewName.ToString(), GetTransientPackage(), DiscardRenameFlags);
						DiscardPresetAsset(SavedAsset);

						OriginalAsset->Rename(*OriginalName, OriginalPackage);
						if (!(OrigCachedFlags & RF_Transient))
						{
							OriginalAsset->ClearFlags(RF_Transient);
						}
					}
				}
			}
		}

		return FReply::Handled();
	}

	FReply SInterchangeImportDialogPresetSection::OnSavePresetAs()
	{
		using namespace UE::Interchange::PresetAsset;

		if (CurrentSelection.bIsTransient)
		{
			return FReply::Handled();
		}

		FImportDialogWithPresetPtr OwnerWidget = OwnerWidgetWeakPtr.Pin();
		if (OwnerWidget.IsValid() && PresetAsset.IsValid())
		{
			if (UInterchangeEditorUtilitiesBase* EditorUtilities = UInterchangeManager::GetInterchangeManager().GetEditorUtilities())
			{
				// Presets are picked by display name when the dialog opens, see InitializeFromTranslator
				TSet<FString> UsedDisplayNames;
				for (const TArray<FAssetData>* AssetDataArray : { &DefaultPresets, &EditablePresets })
				{
					for (const FAssetData& AssetData : *AssetDataArray)
					{
						FString PresetDisplayName;
						if (AssetData.IsValid() && AssetData.GetTagValue(FRegistryTags::DisplayNameTag, PresetDisplayName))
						{
							UsedDisplayNames.Add(MoveTemp(PresetDisplayName));
						}
					}
				}

				const TOptional<FPresetSaveAsResult> SaveAsResult = SInterchangeImportPresetSaveAsDialog::ShowModal(AsShared(), PresetAsset->DisplayName.ToString(), MoveTemp(UsedDisplayNames));
				if (SaveAsResult.IsSet())
				{
					if (!OwnerWidget->ApplyPipelinesToPresetAsset())
					{
						return FReply::Handled();
					}

					if (UPackage* Package = CreatePackage(*SaveAsResult->PackageName))
					{
						Package->FullyLoad();

						UInterchangeImportPresetAsset* NewPresetAsset = NewObject<UInterchangeImportPresetAsset>(Package, *SaveAsResult->AssetName, RF_Standalone | RF_Public | RF_Transactional);

						// Standalone keeps it alive, and it would stay at that path for the next Save As to run into
						auto DiscardNewPresetAsset = [NewPresetAsset]()
						{
							NewPresetAsset->ClearFlags(RF_Standalone | RF_Public);
							NewPresetAsset->MarkAsGarbage();
						};

						if (!ensure(NewPresetAsset->DeepCopy(PresetAsset.Get())))
						{
							DiscardNewPresetAsset();
							return FReply::Handled();
						}

						NewPresetAsset->DisplayName = *SaveAsResult->DisplayName;

						if (EditorUtilities->SaveAsset(NewPresetAsset))
						{
							IAssetRegistry& AssetRegistry = IAssetRegistry::GetChecked();
							AssetRegistry.AssetCreated(NewPresetAsset);

							FAssetData NewAssetData = AssetRegistry.GetAssetByObjectPath(FSoftObjectPath(NewPresetAsset));

							auto IsPresetAssetInternalOnly = []()
							{
								const IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(TEXT("Interchange.FeatureFlags.PresetAsset.InternalOnly"));
								return CVar && CVar->GetBool();
							};

							// Hide the notification for UEFN
							if (!IsPresetAssetInternalOnly())
							{
								FNotificationInfo Info(FText::Format(
									NSLOCTEXT("ImportDialogPresetSection", "PresetSavedNotification", "Preset saved: {0}"),
									FText::FromString(NewPresetAsset->GetPathName())));
								Info.ExpireDuration = 5.0f;
								FSlateNotificationManager::Get().AddNotification(Info);
							}

							OwnerWidget->SavedPresetAssets.Add(NewAssetData);

							int32 SelectionIndex = EditablePresets.Add(MoveTemp(NewAssetData));
							OnSelectedPresetChanged(SelectionIndex, false);
						}
						else
						{
							DiscardNewPresetAsset();
						}
					}
				}
			}
		}

		return FReply::Handled();
	}

	FReply SInterchangeImportDialogPresetSection::OnResetPreset()
	{
		FImportDialogWithPresetPtr OwnerWidget = OwnerWidgetWeakPtr.Pin();
		if (!OwnerWidget)
		{
			return FReply::Handled();
		}

		UInterchangeImportPresetAsset* SourcePreset = nullptr;
		if (CurrentSelection.bIsTransient)
		{
			SourcePreset = TransientPreset.Get();
		}

		else if (const FAssetData* AssetData = GetAssetDataFromSelection())
		{
			// Dropped as well, otherwise resetting would only last until the dialog is reopened and the settings
			// the user just discarded were applied again.
			OwnerWidget->ClearCachedPreset();
			SourcePreset = Cast<UInterchangeImportPresetAsset>(AssetData->GetAsset());
		}

		if (SourcePreset)
		{
			// On failure the owner keeps its previous preset, so this section keeps pointing at it too
			UInterchangeImportPresetAsset* NewPresetAsset = OwnerWidget->SetPresetAsset(SourcePreset);
			if (ensure(NewPresetAsset))
			{
				PresetAsset = NewPresetAsset;
				CurrentSelection.bIsDirty = false;
			}
		}

		return FReply::Handled();
	}
}
