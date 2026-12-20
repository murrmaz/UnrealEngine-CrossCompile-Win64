// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "CurveEditor.h"
#include "CurveEditorCommands.h"
#include "CurveEditorFilterCommands.h"
#include "CurveEditorTypes.h"
#include "Curves/RichCurve.h"
#include "Editor.h"
#include "Editor/EditorEngine.h"
#include "Editor/TransBuffer.h"
#include "Editor/Transactor.h"
#include "Framework/Commands/InputBindingManager.h"
#include "Framework/Commands/UICommandInfo.h"
#include "Framework/Commands/UICommandList.h"
#include "ICurveEditorModule.h"
#include "Internationalization/Text.h"
#include "MarkingMenusSequencerNames.h"
#include "RichCurveEditorModel.h"
#include "Templates/SharedPointer.h"
#include "Templates/UniquePtr.h"
#include "UObject/Class.h"
#include "UObject/Object.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/TopLevelAssetPath.h"
#include "UObject/UObjectGlobals.h"

namespace UE::MarkingMenus::SequencerMenus::Tests::FilterCommands
{
	/** The engine's filters that the Curve Editor gives no command of its own. Their classes are not exported. */
	static constexpr const TCHAR* UnpromotedFilterClassPaths[] =
	{
		TEXT("/Script/CurveEditor.CurveEditorReduceFilter"),
		TEXT("/Script/CurveEditor.CurveEditorSmartReduceFilter"),
		TEXT("/Script/CurveEditor.CurveEditorGaussianFilter"),
	};

	static constexpr const TCHAR* GaussianFilterClassPath = TEXT("/Script/CurveEditor.CurveEditorGaussianFilter");

	/**
	 * Gives the editor a transaction buffer of the test's own for as long as this lives, which keeps the test's applies, and
	 * the curve they hold, out of the editor's undo history. Create it only while the editor has no transaction open, since
	 * the first one recorded here would take GUndo from it.
	 */
	class FScopedTestTransactionBuffer final
	{
	public:
		FScopedTestTransactionBuffer()
			: EditorBuffer(GEditor->Trans.Get())
			, TestBuffer(NewObject<UTransBuffer>(GetTransientPackage()))
		{
			TestBuffer->Initialize(MaxMemory);
			GEditor->Trans = TestBuffer.Get();
		}

		~FScopedTestTransactionBuffer()
		{
			GEditor->Trans = EditorBuffer.Get();
			TestBuffer->Reset(FText::FromString(TEXT("Marking menus test buffer")));
		}

		/** The number of transactions recorded in this buffer. */
		int32 GetNumTransactions() const
		{
			return TestBuffer->GetQueueLength();
		}

		UE_NONCOPYABLE(FScopedTestTransactionBuffer)

	private:
		static constexpr SIZE_T MaxMemory = 1024 * 1024;

		// GEditor stops referencing its own buffer while the test's is installed, so it is kept alive here
		const TStrongObjectPtr<UTransactor> EditorBuffer;
		const TStrongObjectPtr<UTransBuffer> TestBuffer;
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMarkingMenusSequencerEveryCurveEditorFilterHasCommandTest, "Editor.MarkingMenus.Sequencer.EveryCurveEditorFilterHasCommand", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMarkingMenusSequencerEveryCurveEditorFilterHasCommandTest::RunTest(const FString& Parameters)
{
	if (!FCurveEditorCommands::IsRegistered())
	{
		AddWarning(TEXT("Requires Curve Editor commands, which are not registered without rendering"));
		return true;
	}

	using namespace UE::MarkingMenus::SequencerMenus;
	using namespace UE::MarkingMenus::SequencerMenus::Tests::FilterCommands;

	const TArray<UClass*> FilterClasses = GetCurveEditorFilterClasses();
	for (const TCHAR* ClassPath : UnpromotedFilterClassPaths)
	{
		const UClass* FilterClass = FindObject<UClass>(FTopLevelAssetPath(ClassPath));
		TestTrue(FString::Printf(TEXT("%ls is one of the filters"), ClassPath), FilterClass != nullptr && FilterClasses.Contains(FilterClass));
	}

	const FName FilterCommandContextName = CurveEditorFilterCommandContextName.Resolve();
	for (const UClass* FilterClass : FilterClasses)
	{
		const FString ClassName = FilterClass->GetName();

		// Without it, UCurveEditorFilterBase::GetLabel labels the filter's command "Filter".
		TestTrue(FString::Printf(TEXT("%ls has a CurveEditorLabel"), *ClassName), FilterClass->HasMetaData(TEXT("CurveEditorLabel")));

		const TSharedPtr<FUICommandInfo> Command = FindCurveEditorFilterCommand(FilterClass);
		TestTrue(FString::Printf(TEXT("%ls has a command"), *ClassName), Command.IsValid());
		if (!Command.IsValid())
		{
			continue;
		}

		// A filter the Curve Editor promotes keeps the Curve Editor's command, and a second one would list it twice.
		if (Command->GetBindingContext() != FilterCommandContextName)
		{
			const TSharedPtr<FUICommandInfo> SecondCommand = FInputBindingManager::Get().FindCommandInContext(FilterCommandContextName, FilterClass->GetDefaultObject()->GetFName());
			TestFalse(FString::Printf(TEXT("%ls has one command"), *ClassName), SecondCommand.IsValid());
		}
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMarkingMenusSequencerCurveEditorAppliesFilterCommandsTest, "Editor.MarkingMenus.Sequencer.CurveEditorAppliesFilterCommands", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMarkingMenusSequencerCurveEditorAppliesFilterCommandsTest::RunTest(const FString& Parameters)
{
	if (!FCurveEditorCommands::IsRegistered())
	{
		AddWarning(TEXT("Requires Curve Editor commands, which are not registered without rendering"));
		return true;
	}

	using namespace UE::MarkingMenus::SequencerMenus;
	using namespace UE::MarkingMenus::SequencerMenus::Tests::FilterCommands;

	if (GEditor == nullptr)
	{
		AddError(TEXT("Requires the editor."));
		return false;
	}
	if (!TestFalse(TEXT("The editor has no transaction open"), GEditor->Trans->IsActive()))
	{
		return false;
	}

	// Its settings can't stop it from changing a spike, whatever the Filter window last set them to.
	const TSharedPtr<FUICommandInfo> GaussianCommand = FindCurveEditorFilterCommand(FindObject<UClass>(FTopLevelAssetPath(GaussianFilterClassPath)));
	if (!GaussianCommand.IsValid())
	{
		AddError(TEXT("The Gaussian filter has no command."));
		return false;
	}

	// Declared before the Curve Editor, which keeps a pointer to it
	FRichCurve Spike;
	Spike.AddKey(0.f, 0.f);
	Spike.AddKey(1.f, 0.f);
	Spike.AddKey(2.f, 10.f);
	Spike.AddKey(3.f, 0.f);
	Spike.AddKey(4.f, 0.f);

	// The commands apply to the Curve Editor's model, so this opens no Sequencer or panel.
	const TSharedRef<FCurveEditor> CurveEditor = MakeShared<FCurveEditor>();
	CurveEditor->InitCurveEditor(FCurveEditorInitParams());
	CurveEditor->BindCommands();
	const TSharedPtr<FUICommandList> Commands = CurveEditor->GetCommands();
	if (!Commands.IsValid())
	{
		AddError(TEXT("The Curve Editor has no command list."));
		return false;
	}

	// The Curve Editor maps the filters it promotes itself in its panel's command list, not in this one.
	const FName FilterCommandContextName = CurveEditorFilterCommandContextName.Resolve();
	for (const UClass* FilterClass : GetCurveEditorFilterClasses())
	{
		const TSharedPtr<FUICommandInfo> Command = FindCurveEditorFilterCommand(FilterClass);
		if (Command.IsValid() && Command->GetBindingContext() == FilterCommandContextName)
		{
			TestTrue(FString::Printf(TEXT("The Curve Editor maps the %ls command"), *FilterClass->GetName()), Commands->IsActionMapped(Command));
		}
	}

	const TSharedRef<const FUICommandInfo> GaussianCommandRef = GaussianCommand.ToSharedRef();
	TestFalse(TEXT("Gaussian can't apply without a curve"), Commands->CanExecuteAction(GaussianCommandRef));

	// No key is selected, so the filter applies to every curve.
	const FCurveModelID SpikeID = CurveEditor->AddCurve(MakeUnique<FRichCurveEditorModelRaw>(&Spike, GetTransientPackage()));
	{
		FScopedTestTransactionBuffer TransactionBuffer;
		TestTrue(TEXT("Gaussian can apply to a curve"), Commands->CanExecuteAction(GaussianCommandRef));
		TestTrue(TEXT("Gaussian applies"), Commands->ExecuteAction(GaussianCommandRef));
		TestEqual(TEXT("Applying Gaussian is one undo step"), TransactionBuffer.GetNumTransactions(), 1);
	}

	const float SmoothedPeak = Spike.Eval(2.f);
	TestTrue(FString::Printf(TEXT("Gaussian lowers the spike's peak of 10 (to %f)"), SmoothedPeak), SmoothedPeak > 0.f && SmoothedPeak < 10.f);

	CurveEditor->RemoveCurve(SpikeID);
	return true;
}

#endif
