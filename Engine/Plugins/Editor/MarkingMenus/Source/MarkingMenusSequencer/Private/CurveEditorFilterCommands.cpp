// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CurveEditorFilterCommands.h"

#include "CurveEditor.h"
#include "Filters/CurveEditorFilterBase.h"
#include "Filters/PromotedFilterCommandBinder.h"
#include "Filters/PromotedFilterContainer.h"
#include "Framework/Commands/InputBindingManager.h"
#include "Framework/Commands/UICommandInfo.h"
#include "Framework/Commands/UICommandList.h"
#include "ICurveEditorExtension.h"
#include "ICurveEditorModule.h"
#include "MarkingMenusSequencerNames.h"
#include "Modules/ModuleManager.h"
#include "Templates/UniquePtr.h"
#include "UObject/Class.h"
#include "UObject/Object.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"

namespace UE::MarkingMenus::SequencerMenus::Private::FilterCommands
{
	/** Binds the filter commands in one Curve Editor's command list for as long as that Curve Editor lives. */
	class FFilterCommandsCurveEditorExtension : public ICurveEditorExtension
	{
	public:
		FFilterCommandsCurveEditorExtension(TWeakPtr<FCurveEditor> InWeakCurveEditor, TWeakPtr<UE::CurveEditor::FPromotedFilterContainer> InWeakFilters)
			: WeakCurveEditor(MoveTemp(InWeakCurveEditor))
			, WeakFilters(MoveTemp(InWeakFilters))
		{
		}

		virtual void BindCommands(TSharedRef<FUICommandList> CommandBindings) override
		{
			// Destroying the previous binder unmaps what it mapped.
			Binder.Reset();

			const TSharedPtr<FCurveEditor> CurveEditor = WeakCurveEditor.Pin();
			const TSharedPtr<UE::CurveEditor::FPromotedFilterContainer> Filters = WeakFilters.Pin();
			if (CurveEditor.IsValid() && Filters.IsValid())
			{
				Binder = MakeUnique<UE::CurveEditor::FPromotedFilterCommandBinder>(Filters.ToSharedRef(), CommandBindings, CurveEditor.ToSharedRef());
			}
		}

	private:
		TWeakPtr<FCurveEditor> WeakCurveEditor;
		TWeakPtr<UE::CurveEditor::FPromotedFilterContainer> WeakFilters;
		TUniquePtr<UE::CurveEditor::FPromotedFilterCommandBinder> Binder;
	};

	/** The command InContainer has for InFilterClass, or null. */
	static TSharedPtr<FUICommandInfo> FilterCommands_FindPromotedCommand(UE::CurveEditor::FPromotedFilterContainer& InContainer, const UClass* InFilterClass)
	{
		TSharedPtr<FUICommandInfo> Command;
		InContainer.ForEachFilter([InFilterClass, &Command](UCurveEditorFilterBase& InFilter, const TSharedRef<FUICommandInfo>& InCommand)
		{
			if (InFilter.GetClass() == InFilterClass)
			{
				Command = InCommand;
			}
		});
		return Command;
	}
}

namespace UE::MarkingMenus::SequencerMenus
{
	FCurveEditorFilterCommands::FCurveEditorFilterCommands()
		: Filters(MakeShared<UE::CurveEditor::FPromotedFilterContainer>(CurveEditorFilterCommandContextName.Resolve()))
	{
		using namespace UE::MarkingMenus::SequencerMenus::Private::FilterCommands;

		ICurveEditorModule& CurveEditorModule = ICurveEditorModule::Get();

		// A filter the Curve Editor promotes already has a command, and a second one would list it twice.
		const TSharedPtr<UE::CurveEditor::FPromotedFilterContainer> CurveEditorFilters = CurveEditorModule.GetGlobalToolbarPromotedFilters();
		for (UClass* FilterClass : GetCurveEditorFilterClasses())
		{
			if (!CurveEditorFilters.IsValid() || !FilterCommands_FindPromotedCommand(*CurveEditorFilters, FilterClass).IsValid())
			{
				Filters->AddInstance(*GetMutableDefault<UCurveEditorFilterBase>(FilterClass));
			}
		}

		EditorExtensionHandle = CurveEditorModule.RegisterEditorExtension(FOnCreateCurveEditorExtension::CreateLambda(
			[WeakFilters = Filters.ToWeakPtr()](TWeakPtr<FCurveEditor> InWeakCurveEditor) -> TSharedRef<ICurveEditorExtension>
			{
				return MakeShared<FFilterCommandsCurveEditorExtension>(MoveTemp(InWeakCurveEditor), WeakFilters);
			}));
	}

	FCurveEditorFilterCommands::~FCurveEditorFilterCommands()
	{
		if (ICurveEditorModule* CurveEditorModule = FModuleManager::GetModulePtr<ICurveEditorModule>(TEXT("CurveEditor")))
		{
			CurveEditorModule->UnregisterEditorExtension(EditorExtensionHandle);
		}
	}

	TArray<UClass*> GetCurveEditorFilterClasses()
	{
		TArray<UClass*> FilterClasses;
		GetDerivedClasses(UCurveEditorFilterBase::StaticClass(), FilterClasses);

		// A Blueprint filter can be unloaded or recompiled at any time, which would leave its command applying a stale class default object.
		FilterClasses.RemoveAll([](const UClass* InClass)
		{
			return !InClass->HasAnyClassFlags(CLASS_Native) || InClass->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists);
		});

		// GetDerivedClasses returns them in no particular order.
		FilterClasses.Sort([](const UClass& InLeft, const UClass& InRight)
		{
			return InLeft.GetName() < InRight.GetName();
		});
		return FilterClasses;
	}

	TSharedPtr<FUICommandInfo> FindCurveEditorFilterCommand(const UClass* InFilterClass)
	{
		using namespace UE::MarkingMenus::SequencerMenus::Private::FilterCommands;

		if (InFilterClass == nullptr)
		{
			return nullptr;
		}

		const TSharedPtr<UE::CurveEditor::FPromotedFilterContainer> CurveEditorFilters = ICurveEditorModule::Get().GetGlobalToolbarPromotedFilters();
		if (CurveEditorFilters.IsValid())
		{
			if (TSharedPtr<FUICommandInfo> Command = FilterCommands_FindPromotedCommand(*CurveEditorFilters, InFilterClass))
			{
				return Command;
			}
		}

		// FPromotedFilterContainer names each command after the filter object it promotes, here the class default object.
		return FInputBindingManager::Get().FindCommandInContext(CurveEditorFilterCommandContextName.Resolve(), InFilterClass->GetDefaultObject()->GetFName());
	}
}
