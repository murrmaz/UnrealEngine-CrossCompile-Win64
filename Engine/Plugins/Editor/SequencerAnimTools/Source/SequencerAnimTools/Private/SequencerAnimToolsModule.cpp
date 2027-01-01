// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SequencerAnimToolsModule.h"
#include "SequencerAnimEditPivotTool.h"
#include "SequencerAnimToolsEditorLibrary.h"

#include "EditorModeManager.h"
#include "ILevelEditor.h"
#include "LevelEditor.h"
#include "Tools/EdModeInteractiveToolsContext.h"
#include "InteractiveToolManager.h"
#include "LevelEditorSequencerIntegration.h"

#include "Modules/ModuleManager.h"
#include "MotionTrailInteraction.h"
#include "Tools/MotionTrailOptions.h"
#include "Ghosts/GhostMenuHelpers.h"
#include "Ghosts/SequencerGhostManager.h"


#include "ToolMenus.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

#include "CurveEditor.h"
#include "ICurveEditorModule.h"
#include "ICurveEditorToolExtension.h"
#include "ISequencer.h"
#include "MVVM/CurveEditorExtension.h"
#include "MVVM/ViewModels/SequencerEditorViewModel.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "Framework/MultiBox/MultiBoxExtender.h"
#include "Sequencer/EditModeAnimationUtil.h"
#include "Toolkits/AssetEditorToolkit.h"

#include "ISequencerModule.h"
#include "SimpleView/SequencerSimpleViewExtender.h"
#include "TimePosing/TimePosingCommands.h"
#include "TimePosing/TimePosingToggle.h"
#include "TimePosing/TimePosingViewportMenu.h"
#include "TimePosing/CurveEditor/CurveEditorTimePosingToolExtension.h"
#include "TimePosing/Sequencer/STimePosingSequencerOverlay.h"
#include "TimePosing/Sequencer/TimePosingSequencerExtension.h"

#define LOCTEXT_NAMESPACE "FSequencerAnimToolsModule"

namespace UE::AIE::TimePosing::Private
{
	/** Factory used by FCurveEditorModule's registry to create the per-CurveEditor extension. */
	static TUniquePtr<ICurveEditorToolExtension> CreateTimePosingToolExtension(TWeakPtr<FCurveEditor> InCurveEditor)
	{
		return MakeUnique<FCurveEditorTimePosingToolExtension>(InCurveEditor);
	}

	/** Adds the Time Posing menu entry to the curve editor toolbar's "Tools" section. */
	static TSharedRef<FExtender> ExtendCurveEditorToolBarMenu(const TSharedRef<FUICommandList> CommandList)
	{
		TSharedRef<FExtender> Extender = MakeShared<FExtender>();
		Extender->AddMenuExtension(
			TEXT("Tools"),
			EExtensionHook::After,
			CommandList,
			FMenuExtensionDelegate::CreateLambda([](FMenuBuilder& MenuBuilder)
			{
				MenuBuilder.AddMenuEntry(FTimePosingCommands::Get().ActivateTimePosingTool);
			}));
		return Extender;
	}

	/** Adds FTimePosingSequencerExtension to every newly-created Sequencer view model. */
	static void RegisterTimePosingExtension(TSharedRef<::UE::Sequencer::FSequencerEditorViewModel> InViewModel)
	{
		InViewModel->AddDynamicExtension<FTimePosingSequencerExtension>();
	}

	/** Creates STimePosingSequencerOverlay for SSequencer's section-area overlay container. */
	static TSharedPtr<SWidget> CreateTimePosingSequencerOverlay(TSharedRef<ISequencer> InSequencer)
	{
		return SNew(STimePosingSequencerOverlay)
			.WeakSequencer(TWeakPtr<ISequencer>(InSequencer));
	}
}

namespace UE
{
namespace SequencerAnimTools
{

void FSequencerAnimToolsModule::StartupModule()
{
	UMotionTrailToolOptions* MotionTrailOptions = GetMutableDefault<UMotionTrailToolOptions>();
	if (MotionTrailOptions)
	{
		MotionTrailOptions->OnDisplayPropertyChanged.AddRaw(this, &FSequencerAnimToolsModule::OnMotionTralOptionChanged);
	}
	FEditPivotCommands::Register();
	FMotionTrailCommands::Register();

	EditorLibraryToolsetRegistration.Emplace(USequencerAnimToolsEditorLibrary::StaticClass());

	// Toggle Ghosts: lifecycle manager plus the viewport toolbar entry next to Motion Paths.
	GhostManager = MakeUnique<FSequencerGhostManager>();
	UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateRaw(
		this, &FSequencerAnimToolsModule::RegisterGhostMenus));

	// Time Posing: register commands, the per-Sequencer MVVM extension, the curve editor adapter,
	// and the viewport toolbar entry.
	UE::AIE::TimePosing::FTimePosingCommands::Register();

	UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateRaw(
		this, &FSequencerAnimToolsModule::RegisterTimePosingMenus));

	TimePosingViewModelExtensionHandle = ::UE::Sequencer::FSequencerEditorViewModel::OnRegisterDynamicExtensions()
		.AddStatic(&::UE::AIE::TimePosing::Private::RegisterTimePosingExtension);

	ISequencerModule& SequencerModule = FModuleManager::LoadModuleChecked<ISequencerModule>(TEXT("Sequencer"));
	TimePosingSequencerOverlayHandle = SequencerModule.RegisterSequencerOverlayWidget(
		FOnCreateSequencerOverlayWidget::CreateStatic(&::UE::AIE::TimePosing::Private::CreateTimePosingSequencerOverlay));

	// Reuse the same widget for the SimpleView timeline - both query their owning Sequencer for the
	// view range so paint adapts to whichever host shows them.
	TimePosingSimpleViewOverlayHandle = ::UE::Sequencer::SimpleView::FSequencerSimpleViewExtender::RegisterOverlayWidget(
		FOnCreateSimpleViewOverlayWidget::CreateStatic(&::UE::AIE::TimePosing::Private::CreateTimePosingSequencerOverlay));

	ICurveEditorModule& CurveEditorModule = FModuleManager::LoadModuleChecked<ICurveEditorModule>(TEXT("CurveEditor"));
	TimePosingCurveEditorToolHandle = CurveEditorModule.RegisterToolExtension(
		FOnCreateCurveEditorToolExtension::CreateStatic(&::UE::AIE::TimePosing::Private::CreateTimePosingToolExtension));

	{
		ICurveEditorModule::FCurveEditorMenuExtender MenuExtender = ICurveEditorModule::FCurveEditorMenuExtender::CreateStatic(&::UE::AIE::TimePosing::Private::ExtendCurveEditorToolBarMenu);
		TimePosingCurveEditorMenuExtenderHandle = MenuExtender.GetHandle();
		CurveEditorModule.GetAllToolBarMenuExtenders().Add(MoveTemp(MenuExtender));
	}

}

void FSequencerAnimToolsModule::RegisterTimePosingMenus()
{
	::UE::AIE::TimePosing::ViewportMenu::RegisterTimePosingToolbarEntry();
}

void FSequencerAnimToolsModule::RegisterGhostMenus()
{
	GhostMenu::RegisterGhostsToolbarEntry();
}

void FSequencerAnimToolsModule::ShutdownModule()
{
	/* can't do this for some reason the object is already dead (but not nullptr so can't check)
	UMotionTrailToolOptions* MotionTrailOptions = GetMutableDefault<UMotionTrailToolOptions>();
	if (MotionTrailOptions)
	{
		MotionTrailOptions->OnDisplayPropertyChanged.RemoveAll(this);
	}
	*/
	StopTrailInteraction();
	FEditPivotCommands::Unregister();
	FMotionTrailCommands::Unregister();
	EditorLibraryToolsetRegistration.Reset();

	// Time Posing teardown - reverse of StartupModule. Withdraw the startup callback first: when the
	// module unloads before OnPostEngineInit it is still queued in UToolMenus, holding a pointer into
	// a module that is about to go away. This also withdraws the Ghosts menu callback.
	UToolMenus::UnRegisterStartupCallback(this);
	::UE::AIE::TimePosing::ViewportMenu::UnregisterTimePosingToolbarEntry();

	GhostManager.Reset();
	GhostMenu::UnregisterGhostsToolbarEntry();

	if (ICurveEditorModule* CurveEditorModule = FModuleManager::GetModulePtr<ICurveEditorModule>(TEXT("CurveEditor")))
	{
		if (TimePosingCurveEditorToolHandle.IsValid())
		{
			CurveEditorModule->UnregisterToolExtension(TimePosingCurveEditorToolHandle);
			TimePosingCurveEditorToolHandle.Reset();
		}

		if (TimePosingCurveEditorMenuExtenderHandle.IsValid())
		{
			const FDelegateHandle HandleToRemove = TimePosingCurveEditorMenuExtenderHandle;
			CurveEditorModule->GetAllToolBarMenuExtenders().RemoveAll(
				[HandleToRemove](const ICurveEditorModule::FCurveEditorMenuExtender& Existing)
				{
					return Existing.GetHandle() == HandleToRemove;
				});
			TimePosingCurveEditorMenuExtenderHandle.Reset();
		}
	}

	if (TimePosingViewModelExtensionHandle.IsValid())
	{
		::UE::Sequencer::FSequencerEditorViewModel::OnRegisterDynamicExtensions().Remove(TimePosingViewModelExtensionHandle);
		TimePosingViewModelExtensionHandle.Reset();
	}

	if (TimePosingSequencerOverlayHandle.IsValid())
	{
		if (ISequencerModule* SequencerModule = FModuleManager::GetModulePtr<ISequencerModule>(TEXT("Sequencer")))
		{
			SequencerModule->UnRegisterSequencerOverlayWidget(TimePosingSequencerOverlayHandle);
		}
		TimePosingSequencerOverlayHandle.Reset();
	}

	if (TimePosingSimpleViewOverlayHandle.IsValid())
	{
		::UE::Sequencer::SimpleView::FSequencerSimpleViewExtender::UnregisterOverlayWidget(TimePosingSimpleViewOverlayHandle);
		TimePosingSimpleViewOverlayHandle.Reset();
	}

	UE::AIE::TimePosing::FTimePosingCommands::Unregister();
}

void FSequencerAnimToolsModule::OnMotionTralOptionChanged(FName PropertyName)
{
	FLevelEditorModule* LevelEditorModule = FModuleManager::GetModulePtr<FLevelEditorModule>(TEXT("LevelEditor"));
	UMotionTrailToolOptions* MotionTrailOptions = GetMutableDefault<UMotionTrailToolOptions>();
	if (MotionTrailOptions && LevelEditorModule)
	{
		TWeakPtr<ILevelEditor> LevelEditorPtr = LevelEditorModule->GetLevelEditorInstance();
		if (PropertyName == FName("bShowTrails") && LevelEditorPtr.IsValid())
		{
			static bool bIsChangingTrail = false;

			if (bIsChangingTrail == false)
			{
				bIsChangingTrail = true;
				if (!MotionTrailOptions->bShowTrails)
				{
					StopTrailInteraction();
				}
				else if (FLevelEditorSequencerIntegration::Get().GetSequencers().Num() > 0)
				{
					// An interaction that could not hook the tools context is started again.
					if (TrailInteraction.IsValid() && !TrailInteraction->IsRunning())
					{
						StopTrailInteraction();
					}
					if (!TrailInteraction.IsValid())
					{
						TrailInteraction.Reset(NewObject<UMotionTrailInteraction>(GetTransientPackage()));
						TrailInteraction->Initialize();
					}
				}
				else
				{
					MotionTrailOptions->bShowTrails = false;
					StopTrailInteraction();
				}
				bIsChangingTrail = false;
			}
		}
	}
}

UMotionTrailInteraction* FSequencerAnimToolsModule::GetTrailInteraction() const
{
	return TrailInteraction.Get();
}

void FSequencerAnimToolsModule::StopTrailInteraction()
{
	if (TrailInteraction.IsValid())
	{
		if (UObjectInitialized())
		{
			TrailInteraction->Shutdown();
		}
		TrailInteraction.Reset();
	}
}

} // namespace SequencerAnimTools
} // namespace UE

#undef LOCTEXT_NAMESPACE

IMPLEMENT_MODULE(UE::SequencerAnimTools::FSequencerAnimToolsModule, SequencerAnimTools)
