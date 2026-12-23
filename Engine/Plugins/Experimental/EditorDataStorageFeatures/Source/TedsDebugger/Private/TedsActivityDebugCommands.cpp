// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "DataStorage/Features.h"
#include "Elements/Columns/ActivityColumns.h"
#include "Elements/Columns/TypedElementLabelColumns.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "HAL/IConsoleManager.h"
#include "Math/UnrealMathUtility.h"

#define LOCTEXT_NAMESPACE "TedsActivityDebugCommands"

namespace UE::Editor::DataStorage::Debug::Private
{
	static constexpr int32 TestActivityStepCount = 100;
	static RowHandle TestActivity = InvalidRowHandle;

	static void SetTestActivityProgress(ICoreProvider& Storage, int32 CompletedSteps)
	{
		const FActivityProgressColumn Progress{
			.Completed = FMath::Min(CompletedSteps, TestActivityStepCount), .Total = TestActivityStepCount };
		if (Storage.IsRowAssigned(TestActivity))
		{
			if (FActivityProgressColumn* Column = Storage.GetColumn<FActivityProgressColumn>(TestActivity))
			{
				*Column = Progress;
			}
			return;
		}

		// Added again if something other than this command removed it.
		TestActivity = InvalidRowHandle;
		const TableHandle ActivityTable = Storage.FindTable(ActivityTableName);
		if (ActivityTable != InvalidTableHandle)
		{
			// The columns are set while the row is being created, so the activity's observers see the label and progress.
			TestActivity = Storage.AddRow(ActivityTable, [&Storage, &Progress](RowHandle Row)
				{
					Storage.ChangeColumns(Row)
						.AddData(FTypedElementLabelColumn{ .Label = LOCTEXT("TestActivity", "Test activity").ToString() },
							FActivityProgressColumn(Progress))
						.Commit();
				});
		}
	}

	static void RemoveTestActivity(ICoreProvider& Storage)
	{
		if (TestActivity != InvalidRowHandle)
		{
			Storage.RemoveRow(TestActivity);
			TestActivity = InvalidRowHandle;
		}
	}

	static TAutoConsoleVariable<int32> CVarTestActivityProgress(
		TEXT("TEDS.Debug.Activity.TestActivityProgress"),
		-1,
		TEXT("Adds a test row to the activity table with this many of its 100 steps completed, for checking how ongoing work is shown. ")
		TEXT("Setting it again updates the progress of the same row, and a negative value removes it."),
		FConsoleVariableDelegate::CreateLambda(
			[](IConsoleVariable* Variable)
			{
				if (ICoreProvider* Storage = GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName))
				{
					const int32 CompletedSteps = Variable->GetInt();
					if (CompletedSteps >= 0)
					{
						SetTestActivityProgress(*Storage, CompletedSteps);
					}
					else
					{
						RemoveTestActivity(*Storage);
					}
				}
			}));
} // namespace UE::Editor::DataStorage::Debug::Private

#undef LOCTEXT_NAMESPACE
